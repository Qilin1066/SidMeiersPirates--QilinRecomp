#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <vector>

namespace pirates::smoke {

struct ReplayFrame {
    std::uint32_t width;
    std::uint32_t height;
    std::vector<std::uint8_t> rgba;
};

struct ReplayPipelineCacheStats {
    std::size_t seed_bytes{};
    std::size_t stored_bytes{};
    std::size_t pipelines_created{};
};

// Renders a deterministic diagnostic frame from guest state. No window or guest D3D adapter is needed.
[[nodiscard]] ReplayFrame capture_replay_frame(std::uint32_t frame_state, ReplayPipelineCacheStats* cache_stats = nullptr);
// A sequence shares a Vulkan device and graphics pipeline. Each guest state controls the draw's push constants.
[[nodiscard]] std::vector<ReplayFrame> capture_replay_frames(std::span<const std::uint32_t> frame_states,
                                                            ReplayPipelineCacheStats* cache_stats = nullptr);

// Renders the same histogram commands as the presenter into a fixed UNORM image for readback.
[[nodiscard]] ReplayFrame capture_frame_histogram(std::span<const std::uint32_t> bins);

// Reads a 2x nearest-filter blit from BGRA8 UNORM into RGBA8 UNORM.
[[nodiscard]] ReplayFrame capture_scaled_histogram(std::span<const std::uint32_t> bins);

// Reads an inset linear BGRA8-to-RGBA8 blit with a precleared border.
[[nodiscard]] ReplayFrame capture_linear_histogram(std::span<const std::uint32_t> bins);
// Reads a linear BGRA8-to-RGBA8 blit clipped by both image bounds.
[[nodiscard]] ReplayFrame capture_clipped_histogram(std::span<const std::uint32_t> bins);
// Reads a clipped linear blit with the source X and destination Y axes reversed.
[[nodiscard]] ReplayFrame capture_flipped_histogram(std::span<const std::uint32_t> bins);
// Reads a linear blit through scratch storage when clipping would shift its sampling phase.
[[nodiscard]] ReplayFrame capture_fractional_histogram(std::span<const std::uint32_t> bins);
// Reads a fractional source clip using a padded source with replicated edges.
[[nodiscard]] ReplayFrame capture_padded_histogram(std::span<const std::uint32_t> bins);
// Reads a clipped linear blit that overlaps its source, or an empty in-place clip.
[[nodiscard]] ReplayFrame capture_in_place_histogram(std::span<const std::uint32_t> bins, bool fully_clipped = false);

// FNV-1a over the row-major RGBA bytes read back from the Vulkan image.
[[nodiscard]] std::uint64_t hash_replay_frame(const ReplayFrame& frame) noexcept;
void write_replay_ppm(const std::filesystem::path& path, const ReplayFrame& frame);

} // namespace pirates::smoke
