#pragma once

#include <cstdint>
#include <filesystem>
#include <vector>

namespace pirates::smoke {

struct ReplayFrame {
    std::uint32_t width;
    std::uint32_t height;
    std::vector<std::uint8_t> rgba;
};

// Renders a deterministic diagnostic frame from guest state. No window or guest D3D adapter is needed.
[[nodiscard]] ReplayFrame capture_replay_frame(std::uint32_t frame_state);

// FNV-1a over the row-major RGBA bytes read back from the Vulkan image.
[[nodiscard]] std::uint64_t hash_replay_frame(const ReplayFrame& frame) noexcept;
void write_replay_ppm(const std::filesystem::path& path, const ReplayFrame& frame);

} // namespace pirates::smoke
