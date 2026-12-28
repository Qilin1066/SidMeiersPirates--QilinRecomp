#pragma once

#include "graphics_debug.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

namespace pirates::smoke {

class VulkanValidationLog;

struct FrameOutcome {
    bool presented;
    std::uint64_t recreations;
    std::uint32_t slot_mask;
};

class WindowSwapchain {
public:
    WindowSwapchain(void* hwnd, std::uint32_t frames_in_flight, VulkanValidationLog& validation);
    ~WindowSwapchain();
    WindowSwapchain(const WindowSwapchain&) = delete;
    WindowSwapchain& operator=(const WindowSwapchain&) = delete;

    FrameOutcome render(std::uint32_t width, std::uint32_t height, std::uint64_t revision,
                        const std::array<float, 4>& clear, std::span<const std::uint32_t> bins,
                        const GuestDrawLabel& guest);
    [[nodiscard]] std::string_view device_name() const noexcept;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pirates::smoke
