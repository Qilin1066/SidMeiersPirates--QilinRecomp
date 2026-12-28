#include "wasapi_output.hpp"
#include "wasapi_stream_worker.hpp"

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <atomic>
#include <condition_variable>
#include <future>
#include <mutex>
#include <thread>
#include <utility>

namespace pirates {
namespace {

using Microsoft::WRL::ComPtr;
using wasapi::OpenStatus;
using wasapi::PumpStatus;
using wasapi::StreamState;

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
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> renderer;
    UINT32 capacity{};
    bool started{};

    OpenStatus open() {
        const auto status = connect();
        started = status == OpenStatus::opened;
        return status;
    }

    void close() {
        if (started) {
            client->Stop();
            started = false;
        }
        renderer.Reset();
        client.Reset();
    }

    PumpStatus pump(const WasapiOutput::Render& render) {
        UINT32 padding{};
        const auto position = client->GetCurrentPadding(&padding);
        if (FAILED(position)) {
            return classify_failure(position);
        }
        if (padding > capacity) {
            return PumpStatus::failed;
        }
        const auto frames = capacity - padding;
        if (!frames) {
            return PumpStatus::active;
        }

        BYTE* bytes{};
        const auto acquired = renderer->GetBuffer(frames, &bytes);
        if (FAILED(acquired)) {
            return classify_failure(acquired);
        }
        const std::span samples(reinterpret_cast<std::int16_t*>(bytes),
                                static_cast<std::size_t>(frames) * WasapiOutput::channels);
        try {
            render(samples, padding);
        } catch (...) {
            renderer->ReleaseBuffer(frames, AUDCLNT_BUFFERFLAGS_SILENT);
            return PumpStatus::failed;
        }
        const auto submitted = renderer->ReleaseBuffer(frames, 0);
        return SUCCEEDED(submitted) ? PumpStatus::active : classify_failure(submitted);
    }

private:
    OpenStatus connect() {
        ComPtr<IMMDeviceEnumerator> enumerator;
        auto result = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(&enumerator));
        if (FAILED(result)) { return classify_open(result); }
        ComPtr<IMMDevice> endpoint;
        result = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &endpoint);
        if (result == HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) { return OpenStatus::retry; }
        if (FAILED(result)) { return classify_open(result); }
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

class WasapiOutput::Impl {
public:
    explicit Impl(Render render) : render_(std::move(render)) {}

    bool start() {
        const std::lock_guard lock(start_mutex_);
        if (const auto state = state_.load(); state != StreamState::stopped) {
            return state == StreamState::running;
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

            RenderStream stream;
            bool reported = false;
            const auto publish = [&](StreamState state) {
                state_ = state;
                if (!reported && state != StreamState::recovering) {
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
            wasapi::run_stream_worker(stream, render_, publish, wait);
        });
        return result.get();
    }

private:
    Render render_;
    std::mutex start_mutex_;
    std::atomic<StreamState> state_{StreamState::stopped};
    std::jthread thread_;
};

WasapiOutput::WasapiOutput(Render render) : impl_(std::make_unique<Impl>(std::move(render))) {}
WasapiOutput::~WasapiOutput() = default;
bool WasapiOutput::start() { return impl_->start(); }

} // namespace pirates
