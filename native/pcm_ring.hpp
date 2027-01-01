#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <span>
#include <vector>

namespace pirates {

inline constexpr std::uint32_t pcm_output_rate = 48000;

struct PcmFormat {
    std::uint32_t rate{48000};
    std::uint16_t channels{2};
    std::uint16_t bits{16};

    [[nodiscard]] std::uint32_t frame_bytes() const noexcept { return channels * (bits / 8); }
};

struct RingWindow {
    std::uint32_t offset;
    std::uint32_t first;
    std::uint32_t second;
};

class PcmRing {
public:
    struct RenderCheckpoint {
        std::size_t submitted;
        std::uint64_t phase;
        bool rendering;
    };

    PcmRing(PcmFormat format, std::uint32_t bytes);
    [[nodiscard]] std::uint32_t size() const noexcept;
    [[nodiscard]] RingWindow split(std::uint32_t offset, std::uint32_t bytes) const;
    void write(RingWindow window, std::span<const std::byte> first, std::span<const std::byte> second);
    void play(bool loop) noexcept;
    void stop() noexcept;
    void seek(std::uint32_t bytes);
    void retire(std::uint64_t played_frames) noexcept;
    // Forget an endpoint's unconfirmed output and resume from the first pending source frame.
    void discard_unretired() noexcept;
    // Save or restore speculative mix state while leaving earlier retirement intact.
    // Only mix may mutate the ring between checkpoint and restore.
    [[nodiscard]] RenderCheckpoint checkpoint_render() const noexcept;
    void restore_render(RenderCheckpoint checkpoint) noexcept;
    std::uint32_t mix(std::span<float> stereo, std::uint64_t first_output_frame);
    [[nodiscard]] std::uint32_t play_cursor() const noexcept;
    [[nodiscard]] std::uint32_t write_cursor() const noexcept;
    [[nodiscard]] std::uint64_t played_bytes() const noexcept;
    [[nodiscard]] bool playing() const noexcept { return rendering_ || !submitted_.empty(); }
    [[nodiscard]] bool looping() const noexcept { return looping_; }

    PcmFormat format;
    std::uint32_t frequency;
    std::int32_t volume{};
    std::int32_t pan{};

private:
    struct Submitted {
        std::uint64_t first;
        std::uint64_t sequence_start;
        std::uint64_t sequence_end;
        std::uint32_t frames;
        std::uint32_t frequency;
    };

    std::uint32_t cursor(std::uint64_t sequence) const noexcept;
    std::vector<std::byte> bytes_;
    std::deque<Submitted> submitted_;
    std::uint64_t render_phase_{};
    std::uint64_t played_phase_{};
    bool rendering_{};
    bool looping_{};
};

} // namespace pirates
