#pragma once

#include <vulkan/vulkan_core.h>

#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <string>

namespace pirates::smoke::detail {

enum class WsiAcquire { ready, retry, rebuild, failed };

struct WsiFrameContext {
    std::uint64_t generation;
    std::uint64_t active_revision;
    std::uint64_t requested_revision;
    std::uint64_t submitted_frames;
    std::uint32_t next_slot;
    std::size_t slots;
    std::uint32_t used_slots;
    std::uint32_t submitted_slots;
    std::size_t retired_chains;
    bool present_fences;
    bool stale;
    std::optional<std::size_t> slot;
    std::optional<std::size_t> image;
};

struct WsiProgress {
    std::uint64_t rebuild_retries{};
    std::uint64_t slot_busy{};

    WsiAcquire acquire(VkResult result) noexcept {
        switch (result) {
        case VK_SUCCESS: return WsiAcquire::ready;
        case VK_SUBOPTIMAL_KHR:
            ++acquire_suboptimal_;
            return WsiAcquire::ready;
        case VK_NOT_READY:
            ++acquire_not_ready_;
            return WsiAcquire::retry;
        case VK_TIMEOUT:
            ++acquire_timeout_;
            return WsiAcquire::retry;
        case VK_ERROR_OUT_OF_DATE_KHR:
            ++acquire_out_of_date_;
            return WsiAcquire::rebuild;
        default: return WsiAcquire::failed;
        }
    }

    void present(VkResult result) noexcept {
        if (result == VK_ERROR_OUT_OF_DATE_KHR) { ++present_out_of_date_; }
        if (result == VK_SUBOPTIMAL_KHR) { ++present_suboptimal_; }
    }

    [[nodiscard]] std::string describe(const WsiFrameContext& frame) const {
        const auto index = [](const std::optional<std::size_t>& value) {
            return value ? std::to_string(*value) : std::string("none");
        };
        return std::format(
            "WSI generation={} active_revision={} requested_revision={} submitted_frames={} next_slot={} slots={} "
            "used_slots={:#x} submitted_slots={:#x} retired_chains={} present_fences={} stale={} slot={} image={} "
            "rebuild_retries={} slot_busy={} acquire_not_ready={} acquire_timeout={} acquire_out_of_date={} "
            "acquire_suboptimal={} present_out_of_date={} present_suboptimal={}",
            frame.generation, frame.active_revision, frame.requested_revision, frame.submitted_frames, frame.next_slot,
            frame.slots, frame.used_slots, frame.submitted_slots, frame.retired_chains, frame.present_fences,
            frame.stale, index(frame.slot), index(frame.image),
            rebuild_retries, slot_busy, acquire_not_ready_, acquire_timeout_, acquire_out_of_date_, acquire_suboptimal_,
            present_out_of_date_, present_suboptimal_);
    }

private:
    std::uint64_t acquire_not_ready_{};
    std::uint64_t acquire_timeout_{};
    std::uint64_t acquire_out_of_date_{};
    std::uint64_t acquire_suboptimal_{};
    std::uint64_t present_out_of_date_{};
    std::uint64_t present_suboptimal_{};
};

} // namespace pirates::smoke::detail
