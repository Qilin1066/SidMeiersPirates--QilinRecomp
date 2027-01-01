#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <thread>

int run_wasapi_handoff_probe(std::string_view option);

namespace {

using Microsoft::WRL::ComPtr;
using namespace std::chrono_literals;

struct AudioFailure {
    const char* phase;
    HRESULT status;
};

void check(const char* phase, HRESULT status) {
    if (FAILED(status)) {
        throw AudioFailure{phase, status};
    }
}

UINT32 report_padding(IAudioClient& client, const char* phase, UINT32 submitted) {
    UINT32 queued{};
    check(phase, client.GetCurrentPadding(&queued));
    std::printf("phase=%s submitted_frames=%u padding_frames=%u\n", phase, submitted, queued);
    std::fflush(stdout);
    if (queued > submitted) {
        throw std::runtime_error("Endpoint padding exceeds the submitted frame count");
    }
    return queued;
}

struct ComApartment {
    ~ComApartment() { CoUninitialize(); }
};

struct RunningStream {
    IAudioClient& client;
    bool started{};
    ~RunningStream() {
        if (started) {
            client.Stop();
        }
    }
};

void probe_default_endpoint() {
    check("CoInitializeEx", CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    const ComApartment apartment;

    ComPtr<IMMDeviceEnumerator> enumerator;
    check("CoCreateInstance MMDeviceEnumerator",
          CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
                           IID_PPV_ARGS(enumerator.GetAddressOf())));
    ComPtr<IMMDevice> endpoint;
    check("GetDefaultAudioEndpoint eRender/eConsole",
          enumerator->GetDefaultAudioEndpoint(eRender, eConsole, endpoint.GetAddressOf()));
    ComPtr<IAudioClient> client;
    check("Activate IAudioClient",
          endpoint->Activate(__uuidof(IAudioClient), CLSCTX_INPROC_SERVER, nullptr,
                             reinterpret_cast<void**>(client.GetAddressOf())));

    constexpr WAVEFORMATEX pcm{WAVE_FORMAT_PCM, 2, 48000, 192000, 4, 16, 0};
    constexpr DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    constexpr REFERENCE_TIME buffer_duration = 1'000'000;  // 100 ms.
    check("Initialize shared PCM",
          client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, buffer_duration, 0, &pcm, nullptr));

    UINT32 capacity{};
    check("GetBufferSize", client->GetBufferSize(&capacity));
    if (!capacity || capacity == std::numeric_limits<UINT32>::max()) {
        throw std::runtime_error("Unexpected endpoint buffer capacity");
    }
    ComPtr<IAudioRenderClient> renderer;
    check("GetService IAudioRenderClient", client->GetService(IID_PPV_ARGS(renderer.GetAddressOf())));
    std::printf("phase=opened flow=eRender role=eConsole mode=shared format=PCM16 rate=48000 channels=2 capacity_frames=%u\n",
                capacity);
    report_padding(*client.Get(), "initial", 0);

    BYTE* data{};
    const auto oversized = renderer->GetBuffer(capacity + 1, &data);
    std::printf("phase=over_capacity requested_frames=%u hresult=0x%08lx\n",
                capacity + 1, static_cast<unsigned long>(oversized));
    std::fflush(stdout);
    if (SUCCEEDED(oversized)) {
        check("ReleaseBuffer unexpected oversized acquisition", renderer->ReleaseBuffer(0, 0));
        throw std::runtime_error("Endpoint accepted a frame request larger than its capacity");
    }
    if (oversized != AUDCLNT_E_BUFFER_TOO_LARGE) {
        throw AudioFailure{"GetBuffer over-capacity expected AUDCLNT_E_BUFFER_TOO_LARGE", oversized};
    }
    report_padding(*client.Get(), "after_rejection", 0);

    check("GetBuffer valid recovery", renderer->GetBuffer(capacity, &data));
    check("ReleaseBuffer silent recovery", renderer->ReleaseBuffer(capacity, AUDCLNT_BUFFERFLAGS_SILENT));
    const auto primed = report_padding(*client.Get(), "after_silent_release", capacity);
    if (primed != capacity) {
        throw std::runtime_error("Stopped endpoint did not queue the complete silent packet");
    }

    RunningStream stream{*client.Get()};
    check("Start", client->Start());
    stream.started = true;
    const auto deadline = std::chrono::steady_clock::now() + 750ms;
    UINT32 queued{};
    do {
        queued = report_padding(*client.Get(), "running", capacity);
        if (queued < primed) {
            break;
        }
        std::this_thread::sleep_for(5ms);
    } while (std::chrono::steady_clock::now() < deadline);
    if (queued == primed) {
        throw std::runtime_error("Running endpoint did not consume silent frames within 750 ms");
    }

    check("Stop", client->Stop());
    stream.started = false;
    const auto after_stop = report_padding(*client.Get(), "after_stop", capacity);
    std::this_thread::sleep_for(30ms);
    const auto settled = report_padding(*client.Get(), "after_stop_settled", capacity);
    if (after_stop > queued || settled > after_stop) {
        throw std::runtime_error("Endpoint padding grew without a new submission");
    }
}

}  // namespace

int main(int argc, char* argv[]) {
    if (argc != 1) { return run_wasapi_handoff_probe(argc == 2 ? std::string_view(argv[1]) : std::string_view{}); }
    try {
        probe_default_endpoint();
        std::puts("PASS: silent WASAPI packet recovery and post-Stop padding on the default render endpoint");
        return 0;
    } catch (const AudioFailure& failure) {
        const auto missing_endpoint = failure.status == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) &&
                                      std::string_view(failure.phase) == "GetDefaultAudioEndpoint eRender/eConsole";
        if (missing_endpoint || failure.status == AUDCLNT_E_SERVICE_NOT_RUNNING) {
            std::printf("SKIP: %s returned HRESULT 0x%08lx\n",
                        failure.phase, static_cast<unsigned long>(failure.status));
            return 77;
        }
        std::fprintf(stderr, "FAIL: %s returned HRESULT 0x%08lx\n",
                     failure.phase, static_cast<unsigned long>(failure.status));
    } catch (const std::exception& failure) {
        std::fprintf(stderr, "FAIL: %s\n", failure.what());
    }
    return 1;
}
