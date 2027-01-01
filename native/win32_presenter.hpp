#pragma once

#include "graphics_debug.hpp"
#include "host_window_message.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace pirates::d3d9 { struct Frame; }
namespace pirates { using Win32D3d9Frame = d3d9::Frame; }

namespace pirates::smoke {

struct PresentationOptions {
    std::uint32_t frames_in_flight = 3;
    std::uint32_t max_fps = 0;
    bool histogram = false;
    // Runs on the presenter thread. Captured state must outlive finish().
    std::function<void(const HostWindowMessage&)> input_sink{};
    bool bgra_upload = false;
};

struct PresentationExtent {
    std::uint32_t width;
    std::uint32_t height;
};

struct PresentationFrame {
    std::array<float, 4> clear{0.0f, 0.22f, 0.38f, 1.0f};
    GuestDrawLabel guest{};
};

struct PresenterStats {
    std::uint64_t presented{};
    std::uint64_t coalesced{};
    std::uint64_t bgra_presented{};
    std::uint64_t bgra_discarded{};
    std::uint64_t recreations{};
    std::uint32_t slot_mask{};
    std::uint32_t histogram_samples{};
    std::uint64_t min_frame_interval_us{};
    std::uint32_t width{};
    std::uint32_t height{};
    bool drawable{};
    bool closed{};
    std::string device_name;
};

enum class WsiRecoveryMode { all, present_fences_allowed, core_wsi };
void run_swapchain_recovery_diagnostic(WsiRecoveryMode mode);

class Win32Presenter {
public:
    explicit Win32Presenter(PresentationOptions options);
    // Sets the initial client size in physical pixels before showing the window.
    Win32Presenter(PresentationOptions options, PresentationExtent initial_client);
    ~Win32Presenter();

    Win32Presenter(const Win32Presenter&) = delete;
    Win32Presenter& operator=(const Win32Presenter&) = delete;

    // Publishes the latest frame and returns without waiting for a GPU operation.
    bool present(PresentationFrame frame);
    // Publishes an immutable BGRA frame for the upload profile. Stale extents are discarded.
    bool present_bgra(std::shared_ptr<const Win32D3d9Frame> frame);
    void resize(std::uint32_t width, std::uint32_t height);
    void minimize();
    void restore();
    // Post a close request on the owner thread so the input sink receives WM_CLOSE.
    void close();
    PresenterStats stats() const;
    void check_failure() const;
    // Shut down presentation and report failures observed during teardown.
    void finish();

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pirates::smoke
