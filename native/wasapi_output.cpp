#include "wasapi_output.hpp"

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <atomic>
#include <condition_variable>
#include <cwchar>
#include <future>
#include <mutex>
#include <new>
#include <thread>
#include <utility>

namespace pirates {
namespace {

using Microsoft::WRL::ComPtr;
using wasapi::AcquiredPacket;
using wasapi::AcquireStatus;
using wasapi::OpenStatus;
using wasapi::PumpStatus;
using wasapi::StreamState;

constexpr auto render_flow = eRender;
constexpr auto render_role = eConsole;

class DefaultEndpointNotification final : public IMMNotificationClient {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) noexcept override {
        if (!out) { return E_POINTER; }
        *out = nullptr;
        if (id != __uuidof(IUnknown) && id != __uuidof(IMMNotificationClient)) { return E_NOINTERFACE; }
        *out = static_cast<IMMNotificationClient*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() noexcept override {
        const auto remaining = --references_;
        if (!remaining) { delete this; }
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) noexcept override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) noexcept override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) noexcept override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) noexcept override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) noexcept override {
        if (flow == render_flow && role == render_role) { changes.notify(); }
        return S_OK;
    }

    wasapi::DefaultEndpointChanges changes;

private:
    std::atomic<ULONG> references_{1};
};

using EndpointId = std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)>;

EndpointId endpoint_id(IMMDevice& endpoint) {
    LPWSTR string{};
    const auto status = endpoint.GetId(&string);
    EndpointId id(string, &CoTaskMemFree);
    if (FAILED(status)) { id.reset(); }
    return id;
}

struct ComApartment {
    HRESULT status = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~ComApartment() { if (SUCCEEDED(status)) { CoUninitialize(); } }
};

PumpStatus classify_failure(HRESULT result) {
    switch (result) {
    case AUDCLNT_E_DEVICE_INVALIDATED:
    case AUDCLNT_E_RESOURCES_INVALIDATED:
    case AUDCLNT_E_SERVICE_NOT_RUNNING:
        return PumpStatus::reopen;
    default:
        return PumpStatus::failed;
    }
}

OpenStatus classify_open(HRESULT result) {
    if (SUCCEEDED(result)) { return OpenStatus::opened; }
    return classify_failure(result) == PumpStatus::reopen ? OpenStatus::retry : OpenStatus::failed;
}

struct RenderStream {
    RenderStream(std::uint64_t& generation, const WasapiOutput::ObservePadding& observe,
                 const WasapiOutput::ObserveEndpointOpen& on_open)
        : generation_source(generation), observe_padding(observe), observe_open(on_open) {
        notice.Attach(new (std::nothrow) DefaultEndpointNotification);
    }

    ComPtr<DefaultEndpointNotification> notice;
    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> renderer;
    wasapi::RenderPackets packets;
    std::uint64_t& generation_source;
    const WasapiOutput::ObservePadding& observe_padding;
    const WasapiOutput::ObserveEndpointOpen& observe_open;
    UINT32 capacity{};
    EndpointId selected_id{nullptr, &CoTaskMemFree};
    bool started{};
    bool watching{};

    OpenStatus open() {
        const auto status = connect();
        started = status == OpenStatus::opened;
        if (started) {
            packets.begin_stream(++generation_source);
            if (observe_open) {
                try {
                    observe_open(generation_source, selected_id ? std::wstring_view(selected_id.get()) : std::wstring_view{});
                } catch (...) {
                    return OpenStatus::failed;
                }
            }
        }
        return status;
    }

    void close() {
        if (watching) {
            // Registration does not own a reference. Keep notice alive until after unregistering and releasing the enumerator.
            enumerator->UnregisterEndpointNotificationCallback(notice.Get());
            watching = false;
        }
        if (started) {
            stop();
            started = false;
        }
        renderer.Reset();
        client.Reset();
        enumerator.Reset();
        selected_id.reset();
    }

    PumpStatus pump(const WasapiOutput::RenderAndSubmit& render) {
        const auto replace = watching && notice.Get()->changes.needs_reopen([&] { return default_matches(); });
        const auto status = packets.pump(*this, capacity, render, [&](std::uint32_t padding, std::uint64_t generation) {
            if (observe_padding) { observe_padding(padding, generation); }
        }, replace);
        if (status == PumpStatus::reopen && observe_padding) {
            packets.stop_and_observe(*this, capacity, observe_padding);
        }
        return status;
    }

    bool stop() {
        if (FAILED(client->Stop())) { return false; }
        started = false;
        return true;
    }

    PumpStatus read_padding(std::uint32_t& padding) {
        const auto position = client->GetCurrentPadding(&padding);
        return SUCCEEDED(position) ? PumpStatus::active : classify_failure(position);
    }

    AcquiredPacket acquire(std::uint32_t frames) {
        BYTE* bytes{};
        const auto acquired = renderer->GetBuffer(frames, &bytes);
        switch (acquired) {
        case AUDCLNT_E_BUFFER_ERROR:
        case AUDCLNT_E_BUFFER_OPERATION_PENDING:
        case AUDCLNT_E_BUFFER_TOO_LARGE:
            return {AcquireStatus::retry};
        default:
            break;
        }
        if (FAILED(acquired)) {
            return {classify_failure(acquired) == PumpStatus::reopen ? AcquireStatus::reopen : AcquireStatus::failed};
        }
        if (!bytes) {
            renderer->ReleaseBuffer(0, 0);
            return {AcquireStatus::failed};
        }
        return {AcquireStatus::ready, {reinterpret_cast<std::int16_t*>(bytes),
                                      static_cast<std::size_t>(frames) * WasapiOutput::channels}};
    }

    PumpStatus release(std::uint32_t frames, bool silence) {
        const auto submitted = renderer->ReleaseBuffer(frames, silence ? AUDCLNT_BUFFERFLAGS_SILENT : 0);
        return SUCCEEDED(submitted) ? PumpStatus::active : classify_failure(submitted);
    }

private:
    bool default_matches() {
        if (!selected_id) { return false; }
        ComPtr<IMMDevice> endpoint;
        if (FAILED(enumerator->GetDefaultAudioEndpoint(render_flow, render_role, &endpoint))) { return false; }
        const auto id = endpoint_id(*endpoint.Get());
        return id && std::wcscmp(id.get(), selected_id.get()) == 0;
    }

    OpenStatus connect() {
        auto result = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(&enumerator));
        if (FAILED(result)) { return classify_open(result); }
        // A failed optional subscription leaves normal HRESULT-driven endpoint recovery available.
        watching = notice && SUCCEEDED(enumerator->RegisterEndpointNotificationCallback(notice.Get()));
        if (watching) { notice.Get()->changes.before_lookup(); }
        ComPtr<IMMDevice> endpoint;
        result = enumerator->GetDefaultAudioEndpoint(render_flow, render_role, &endpoint);
        if (result == HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) { return OpenStatus::retry; }
        if (FAILED(result)) { return classify_open(result); }
        if (watching || observe_open) { selected_id = endpoint_id(*endpoint.Get()); }
        result = endpoint->Activate(__uuidof(IAudioClient), CLSCTX_INPROC_SERVER, nullptr,
                                    reinterpret_cast<void**>(client.GetAddressOf()));
        if (FAILED(result)) { return classify_open(result); }

        WAVEFORMATEX format{};
        format.wFormatTag = WAVE_FORMAT_PCM;
        format.nChannels = WasapiOutput::channels;
        format.nSamplesPerSec = WasapiOutput::sample_rate;
        format.wBitsPerSample = 16;
        format.nBlockAlign = format.nChannels * sizeof(std::int16_t);
        format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;
        constexpr DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        result = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 400000, 0, &format, nullptr);
        if (result == AUDCLNT_E_ENDPOINT_CREATE_FAILED || result == AUDCLNT_E_DEVICE_IN_USE) {
            return OpenStatus::retry;
        }
        if (FAILED(result)) { return classify_open(result); }
        result = client->GetBufferSize(&capacity);
        if (FAILED(result)) { return classify_open(result); }
        if (!capacity) { return OpenStatus::failed; }
        result = client->GetService(IID_PPV_ARGS(&renderer));
        if (FAILED(result)) { return classify_open(result); }
        return classify_open(client->Start());
    }
};

} // namespace

class WasapiOutput::Impl final : public PcmOutput {
public:
    Impl(RenderAndSubmit render, ObservePadding observe, ObserveEndpointOpen observe_open = {})
        : render_(std::move(render)), observe_(std::move(observe)), observe_open_(std::move(observe_open)) {}

    bool start() override {
        const std::lock_guard lock(start_mutex_);
        if (const auto state = state_.load(); state != StreamState::stopped) {
            return wasapi::accepts_playback(state);
        }
        if (thread_.joinable()) {
            thread_.join();
        }
        std::promise<bool> opened;
        auto result = opened.get_future();
        thread_ = std::jthread([this, opened = std::move(opened)](std::stop_token stop) mutable {
            const ComApartment apartment;
            if (FAILED(apartment.status)) {
                opened.set_value(false);
                return;
            }

            RenderStream stream(generation_, observe_, observe_open_);
            bool reported = false;
            const auto publish = [&](StreamState state) {
                state_ = state;
                if (!reported && (state == StreamState::running || state == StreamState::stopped)) {
                    reported = true;
                    opened.set_value(state == StreamState::running);
                }
            };
            std::condition_variable_any wake;
            std::mutex wait_mutex;
            const auto wait = [&](std::chrono::milliseconds delay) {
                std::unique_lock lock(wait_mutex);
                wake.wait_for(lock, stop, delay, [] { return false; });
                return !stop.stop_requested();
            };
            wasapi::run_stream_worker(stream, render_, publish, wait, stop);
        });
        return result.get();
    }

private:
    RenderAndSubmit render_;
    ObservePadding observe_;
    ObserveEndpointOpen observe_open_;
    std::mutex start_mutex_;
    std::atomic<StreamState> state_{StreamState::stopped};
    // Only the current worker changes the generation. Start joins the old worker before creating another.
    std::uint64_t generation_{};
    std::jthread thread_;
};

WasapiOutput::WasapiOutput(Render render)
    : WasapiOutput(TransactionalTag{}, wasapi::submit_after_render(std::move(render)), {}) {}

WasapiOutput WasapiOutput::with_submit(RenderAndSubmit render, ObservePadding observe) {
    return WasapiOutput(TransactionalTag{}, std::move(render), std::move(observe));
}

WasapiOutput WasapiOutput::with_submit(RenderAndSubmit render, ObservePadding observe, ObserveEndpointOpen observe_open) {
    return WasapiOutput(TransactionalTag{}, std::move(render), std::move(observe), std::move(observe_open));
}

std::unique_ptr<PcmOutput> WasapiOutput::create_backend(PcmOutputCallbacks callbacks) {
    return std::make_unique<Impl>(
        [render = std::move(callbacks.render)](std::span<std::int16_t> samples, std::uint32_t padding, const Submit& submit) {
            const PcmOutputPacket packet(samples, padding, submit.stream_generation(), &submit,
                [](const void* pending) { return (*static_cast<const Submit*>(pending))(); });
            render(packet);
        },
        std::move(callbacks.observe_padding));
}

WasapiOutput::WasapiOutput(TransactionalTag, RenderAndSubmit render, ObservePadding observe, ObserveEndpointOpen observe_open)
    : impl_(std::make_unique<Impl>(std::move(render), std::move(observe), std::move(observe_open))) {}
WasapiOutput::~WasapiOutput() = default;
bool WasapiOutput::start() { return impl_->start(); }

} // namespace pirates
