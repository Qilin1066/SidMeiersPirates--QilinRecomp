#pragma once

#include "graphics_debug.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace pirates::d3d9 { struct Frame; }
namespace pirates { using Win32D3d9Frame = d3d9::Frame; }

namespace pirates::smoke {

class VulkanValidationLog;

enum class WsiResultInjection {
    acquire_not_ready,
    acquire_timeout,
    acquire_out_of_date,
    acquire_suboptimal,
    present_out_of_date,
    present_suboptimal,
};

struct FrameOutcome {
    bool presented;
    std::uint64_t recreations;
    std::uint32_t slot_mask;
    std::optional<std::uint32_t> submission_slot;
    bool discarded = false;
};

class WindowSwapchain {
public:
    WindowSwapchain(void* hwnd, std::uint32_t frames_in_flight, VulkanValidationLog& validation,
                    bool allow_present_fences = true, bool bgra_upload = false);
    ~WindowSwapchain();
    WindowSwapchain(const WindowSwapchain&) = delete;
    WindowSwapchain& operator=(const WindowSwapchain&) = delete;

    FrameOutcome render(std::uint32_t width, std::uint32_t height, std::uint64_t revision,
                        const std::array<float, 4>& clear, std::span<const std::uint32_t> bins,
                        const GuestDrawLabel& guest, std::optional<WsiResultInjection>* injection = nullptr,
                        const Win32D3d9Frame* bgra = nullptr);
    [[nodiscard]] std::string_view device_name() const noexcept;
    [[nodiscard]] bool uses_present_fences() const noexcept;
    [[nodiscard]] std::size_t retired_chain_count() const noexcept;
    [[nodiscard]] std::string diagnostics() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pirates::smoke
