#include "vulkan_replay_capture.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <stdexcept>

int main() {
    using namespace pirates::smoke;
    try {
        constexpr std::uint32_t fixture = 0x12345678;
        constexpr auto reference_hash = 0xbcab5869f672b325ull;
        constexpr std::array<std::uint8_t, 4> left{0x78, 0x56, 0x34, 255};
        constexpr std::array<std::uint8_t, 4> right{0x12, 0x34, 0xa9, 255};

        ReplayPipelineCacheStats cold{};
        const auto frame = capture_replay_frame(fixture, &cold);
        if (frame.width != 64 || frame.height != 64 || frame.rgba.size() != 64 * 64 * 4) {
            throw std::runtime_error("Unexpected Vulkan replay screenshot dimensions");
        }
        for (std::size_t pixel = 0; pixel < frame.rgba.size() / 4; ++pixel) {
            const auto& expected = pixel % 64 < 32 ? left : right;
            if (!std::equal(expected.begin(), expected.end(), frame.rgba.data() + pixel * 4)) {
                throw std::runtime_error("Vulkan replay screenshot pixels differ from the reference");
            }
        }
        if (hash_replay_frame(frame) != reference_hash) {
            throw std::runtime_error("Vulkan replay screenshot hash differs from the reference");
        }
        ReplayPipelineCacheStats warm{};
        const auto repeat = capture_replay_frame(fixture, &warm);
        if (repeat.rgba != frame.rgba || cold.seed_bytes != 0 || warm.seed_bytes != cold.stored_bytes ||
            (warm.seed_bytes && warm.stored_bytes != 0)) {
            throw std::runtime_error("Vulkan pipeline cache reuse changed the frame or lost the seed");
        }
        ReplayPipelineCacheStats variant{};
        const auto mismatch = capture_replay_frame(fixture ^ 0x01000000u, &variant);
        if (hash_replay_frame(mismatch) == reference_hash || mismatch.rgba == frame.rgba) {
            throw std::runtime_error("A changed guest frame state did not change the Vulkan screenshot");
        }
        if (cold.stored_bytes && variant.seed_bytes != cold.stored_bytes) {
            throw std::runtime_error("A push-constant change discarded the compatible Vulkan pipeline cache");
        }
        ReplayPipelineCacheStats sequence{};
        const std::array states{fixture, fixture ^ 0x01000000u, fixture};
        const auto frames = capture_replay_frames(states, &sequence);
        if (sequence.pipelines_created != 1 || frames.size() != states.size() ||
            frames[0].rgba != frame.rgba || frames[1].rgba != mismatch.rgba || frames[2].rgba != frame.rgba) {
            throw std::runtime_error("Replay frame sequence failed to share a pipeline or reproduce its pixels");
        }
        if (!capture_replay_frames({}, &sequence).empty() || sequence.pipelines_created) {
            throw std::runtime_error("An empty replay frame sequence performed GPU work");
        }
        std::puts("PASS: three replay frames reuse one graphics pipeline and match their independent captures");
        std::printf("PASS: replay pipeline cache seeded later captures with %zu bytes\n", warm.seed_bytes);
        std::printf("PASS: headless Vulkan screenshot reference and mismatch detection (%016llx)\n", reference_hash);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
