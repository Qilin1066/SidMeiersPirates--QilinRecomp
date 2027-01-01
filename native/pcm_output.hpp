#pragma once

#include "pcm_ring.hpp"

#include <cstdint>
#include <functional>
#include <span>

namespace pirates {

// A borrowed interleaved S16 packet. Padding counts previously accepted frames
// still queued on the current stream. A replacement stream must use a new,
// nonzero generation so unconfirmed frames can be remixed.
class PcmOutputPacket {
public:
    PcmOutputPacket(std::span<std::int16_t> samples, std::uint32_t padding_frames,
                    std::uint64_t generation, const void* pending, bool (*submit)(const void*)) noexcept
        : samples(samples), padding_frames(padding_frames), generation(generation), pending_(pending), submit_(submit) {}
    PcmOutputPacket(const PcmOutputPacket&) = delete;
    PcmOutputPacket& operator=(const PcmOutputPacket&) = delete;

    // Fill samples before submitting. The callback may not retain the packet
    // or pass it to another thread. The span is invalid once submitted.
    [[nodiscard]] bool operator()() const { return submit_(pending_); }

    const std::span<std::int16_t> samples;
    const std::uint32_t padding_frames;
    const std::uint64_t generation;

private:
    const void* pending_;
    bool (*submit_)(const void*);
};

struct PcmOutputCallbacks {
    using Render = std::function<void(const PcmOutputPacket&)>;
    // Report valid padding when a render packet cannot be acquired or the
    // current stream is being replaced.
    using ObservePadding = std::function<void(std::uint32_t padding_frames, std::uint64_t generation)>;

    Render render;
    ObservePadding observe_padding;
};

class PcmOutput {
public:
    static constexpr std::uint32_t sample_rate = pcm_output_rate;
    static constexpr std::uint32_t channels = 2;

    // Destruction stops playback and waits for any callback to finish.
    virtual ~PcmOutput() = default;
    // An established backend may still accept playback while reconnecting.
    [[nodiscard]] virtual bool start() = 0;
};

} // namespace pirates
