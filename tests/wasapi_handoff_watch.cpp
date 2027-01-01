#include "pcm_ring.hpp"
#include "wasapi_output.hpp"

#include <windows.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;
using pirates::WasapiOutput;
using namespace std::chrono_literals;

struct AudioFailure {
    const char* phase;
    HRESULT status;
};

void check_hresult(const char* phase, HRESULT status) {
    if (FAILED(status)) { throw AudioFailure{phase, status}; }
}

void check(bool passed, const char* message) {
    if (!passed) { throw std::runtime_error(message); }
}

struct Snapshot {
    std::wstring endpoint_id;
    std::uint64_t generation{};
    std::uint64_t submitted{};
    std::uint64_t retired{};
    std::uint64_t total_retired{};
    std::uint64_t callbacks{};
    std::uint64_t observations{};
    std::uint64_t rejected{};
};

bool confirmed_on_endpoint(const Snapshot& state, std::uint64_t generation_before_transition,
                           std::wstring_view endpoint) {
    return !endpoint.empty() && state.endpoint_id == endpoint && state.generation > generation_before_transition &&
           state.retired != 0;
}

unsigned long long display(std::uint64_t value) { return static_cast<unsigned long long>(value); }

void print(const char* phase, const Snapshot& state) {
    std::printf("phase=%s generation=%llu submitted_frames=%llu confirmed_frames=%llu total_confirmed_frames=%llu"
                " render_callbacks=%llu padding_observations=%llu rejected_packets=%llu endpoint_identified=%d\n", phase,
                display(state.generation), display(state.submitted), display(state.retired), display(state.total_retired),
                display(state.callbacks), display(state.observations), display(state.rejected), !state.endpoint_id.empty());
    std::fflush(stdout);
}

class CursorCapture {
public:
    CursorCapture() { pcm_.play(true); }

    void opened(std::uint64_t generation, std::wstring_view endpoint) {
        const std::lock_guard lock(mutex_);
        check(generation > state_.generation, "WASAPI emitted a decreasing stream generation");
        if (state_.generation) { print("retiring_generation", state_); }
        pcm_.discard_unretired();
        retired_before_generation_ = state_.total_retired;
        state_.endpoint_id = endpoint;
        state_.generation = generation;
        state_.submitted = 0;
        state_.retired = 0;
        print("opened_generation", state_);
    }

    template<class Submit>
    void render(std::span<std::int16_t> samples, std::uint32_t padding, std::uint64_t generation, const Submit& submit) {
        const std::lock_guard lock(mutex_);
        ++state_.callbacks;
        try {
            observe_padding(padding, generation);
            std::ranges::fill(samples, std::int16_t{});
            mixed_.assign(samples.size(), 0.0f);
            const auto frames = samples.size() / WasapiOutput::channels;
            const auto checkpoint = pcm_.checkpoint_render();
            check(pcm_.mix(mixed_, state_.submitted) == frames, "PCM ring did not prepare the complete packet");
            if (submit()) {
                const bool first = state_.submitted == 0;
                state_.submitted += frames;
                if (first) { print("first_accepted_packet", state_); }
            } else {
                pcm_.restore_render(checkpoint);
                ++state_.rejected;
                print("rejected_packet", state_);
            }
        } catch (...) {
            failed_ = true;
            throw;
        }
    }

    void observe(std::uint32_t padding, std::uint64_t generation) {
        const std::lock_guard lock(mutex_);
        ++state_.observations;
        try {
            observe_padding(padding, generation);
            print("worker_padding_observation", state_);
        } catch (...) {
            failed_ = true;
            throw;
        }
    }

    Snapshot snapshot() {
        const std::lock_guard lock(mutex_);
        check(!failed_, "WASAPI cursor observation failed");
        return state_;
    }

private:
    void observe_padding(std::uint32_t padding, std::uint64_t generation) {
        check(generation == state_.generation, "WASAPI emitted padding without a matching endpoint open");
        check(padding <= state_.submitted, "Endpoint padding exceeded this generation's submissions");
        const auto retired = state_.submitted - padding;
        const bool first = !state_.retired && retired;
        pcm_.retire(retired);
        state_.retired = std::max(state_.retired, retired);
        state_.total_retired = pcm_.played_bytes() / frame_bytes;
        check(state_.total_retired == retired_before_generation_ + state_.retired &&
                  pcm_.play_cursor() == pcm_.played_bytes() % pcm_.size(),
              "Confirmed PCM cursor changed across generation or disagreed with padding");
        if (first) { print("first_retired_packet", state_); }
    }

    static constexpr auto frame_bytes = WasapiOutput::channels * sizeof(std::int16_t);
    pirates::PcmRing pcm_{{WasapiOutput::sample_rate, WasapiOutput::channels, 16},
                          WasapiOutput::sample_rate * frame_bytes};
    std::vector<float> mixed_;
    std::mutex mutex_;
    Snapshot state_;
    std::uint64_t retired_before_generation_{};
    bool failed_{};
};

void deterministic_control() {
    CursorCapture capture;
    std::array<std::int16_t, 4> frame{1, 1, 1, 1};
    capture.opened(1, L"first");
    capture.render(frame, 0, 1, [] { return true; });
    capture.render(frame, 1, 1, [] { return false; });
    capture.observe(1, 1);
    auto state = capture.snapshot();
    check(state.submitted == 2 && state.retired == 1 && state.total_retired == 1 && state.rejected == 1,
          "The first generation counted a rejected packet or unconfirmed suffix");
    capture.opened(2, L"first");
    capture.render(frame, 0, 2, [] { return true; });
    capture.observe(1, 2);
    state = capture.snapshot();
    check(state.submitted == 2 && state.retired == 1 && state.total_retired == 2 &&
              std::ranges::all_of(frame, [](std::int16_t value) { return value == 0; }),
          "Generation replacement dropped confirmed retirement or rendered non-silent PCM");
    check(!confirmed_on_endpoint(state, 1, L"target"),
          "An unrelated reopen passed as confirmed retirement on the target endpoint");
    capture.opened(3, {});
    capture.render(frame, 0, 3, [] { return true; });
    capture.observe(0, 3);
    check(!confirmed_on_endpoint(capture.snapshot(), 1, L"target"),
          "A reopen without endpoint identity passed as target recovery");
    capture.opened(4, L"target");
    check(!confirmed_on_endpoint(capture.snapshot(), 1, L"target"),
          "Target endpoint open passed before a packet retired");
    capture.render(frame, 0, 4, [] { return true; });
    capture.observe(0, 4);
    state = capture.snapshot();
    check(confirmed_on_endpoint(state, 1, L"target") && !confirmed_on_endpoint(state, 4, L"target"),
          "Target endpoint retirement did not require a newer generation");
    std::puts("PASS: deterministic endpoint identity, generation, rejection and PCM cursor diagnostic control");
}

class DefaultEndpointProbe {
public:
    DefaultEndpointProbe() {
        check_hresult("CoCreateInstance MMDeviceEnumerator",
                      CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(enumerator_.GetAddressOf())));
    }

    std::optional<std::wstring> current() const {
        ComPtr<IMMDevice> endpoint;
        const auto status = enumerator_->GetDefaultAudioEndpoint(eRender, eConsole, endpoint.GetAddressOf());
        if (status == HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) { return std::nullopt; }
        check_hresult("GetDefaultAudioEndpoint eRender/eConsole", status);
        LPWSTR raw{};
        const auto identified = endpoint->GetId(&raw);
        const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> id(raw, &CoTaskMemFree);
        check_hresult("IMMDevice::GetId", identified);
        check(id.get() != nullptr, "Default endpoint has no ID");
        return std::wstring(id.get());
    }

    UINT active_count() const {
        ComPtr<IMMDeviceCollection> renderers;
        check_hresult("EnumAudioEndpoints eRender/active",
                      enumerator_->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, renderers.GetAddressOf()));
        UINT count{};
        check_hresult("IMMDeviceCollection::GetCount", renderers->GetCount(&count));
        return count;
    }

private:
    ComPtr<IMMDeviceEnumerator> enumerator_;
};

int watch(std::chrono::seconds duration) {
    check_hresult("CoInitializeEx", CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    struct ComApartment { ~ComApartment() { CoUninitialize(); } } apartment;
    const DefaultEndpointProbe endpoints;
    auto previous_endpoint = endpoints.current();
    const auto initial_count = endpoints.active_count();
    std::printf("phase=hardware_inventory active_render_endpoints=%u default_present=%d seconds=%lld\n",
                initial_count, previous_endpoint.has_value(), static_cast<long long>(duration.count()));
    if (!previous_endpoint) {
        std::puts("SKIP: No active default console render endpoint is available");
        return 77;
    }

    CursorCapture capture;
    bool saw_transition = false;
    bool recovered = false;
    Snapshot previous{};
    std::uint64_t generation_before_transition{};
    {
        auto output = WasapiOutput::with_submit(
            [&](std::span<std::int16_t> samples, std::uint32_t padding, const WasapiOutput::Submit& submit) {
                capture.render(samples, padding, submit.stream_generation(), submit);
            },
            [&](std::uint32_t padding, std::uint64_t generation) { capture.observe(padding, generation); },
            [&](std::uint64_t generation, std::wstring_view endpoint) { capture.opened(generation, endpoint); });
        check(output.start(), "The production WASAPI worker could not start on the default endpoint");
        const auto deadline = std::chrono::steady_clock::now() + duration;
        while (std::chrono::steady_clock::now() < deadline) {
            const auto state = capture.snapshot();
            const auto endpoint = endpoints.current();
            if (endpoint != previous_endpoint) {
                saw_transition = true;
                generation_before_transition = std::max<std::uint64_t>(1, previous.generation);
                previous_endpoint = endpoint;
                print(endpoint ? "external_default_observed" : "external_default_unavailable", state);
            }
            if (saw_transition && endpoint && confirmed_on_endpoint(state, generation_before_transition, *endpoint)) {
                recovered = true;
                print("confirmed_after_external_transition", state);
                break;
            }
            previous = state;
            std::this_thread::sleep_for(25ms);
        }
    }
    const auto joined = capture.snapshot();
    print("worker_joined", joined);
    std::this_thread::sleep_for(25ms);
    const auto after_join = capture.snapshot();
    check(after_join.callbacks == joined.callbacks && after_join.observations == joined.observations &&
              after_join.generation == joined.generation,
          "The WASAPI worker emitted a callback after teardown");
    check(joined.total_retired != 0, "The production endpoint did not consume any silent PCM");
    if (!saw_transition) {
        std::puts("SKIP: No external default endpoint transition was observed during the passive watch");
        return 77;
    }
    check(recovered, "An external endpoint transition occurred without confirmed retirement on the selected endpoint");
    std::puts("PASS: Observed external WASAPI endpoint recovery and confirmed PCM retirement");
    return 0;
}

} // namespace

int run_wasapi_handoff_probe(std::string_view option) {
    try {
        if (option == "--handoff-self-test") {
            deterministic_control();
            return 0;
        }
        constexpr std::string_view watch_option = "--watch-handoff=";
        if (option.starts_with(watch_option)) {
            const auto argument = option.substr(watch_option.size());
            int seconds{};
            const auto parsed = std::from_chars(argument.data(), argument.data() + argument.size(), seconds);
            if (parsed.ec == std::errc{} && parsed.ptr == argument.data() + argument.size() && seconds >= 1 && seconds <= 120) {
                return watch(std::chrono::seconds(seconds));
            }
        }
        std::fprintf(stderr, "Usage: PiratesWasapiHardwareProbe [--handoff-self-test | --watch-handoff=<1..120>]\n");
        return 2;
    } catch (const AudioFailure& error) {
        std::fprintf(stderr, "FAIL: %s returned HRESULT 0x%08lx\n", error.phase, static_cast<unsigned long>(error.status));
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
    }
    return 1;
}
