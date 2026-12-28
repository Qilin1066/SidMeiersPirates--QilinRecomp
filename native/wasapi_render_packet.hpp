#pragma once

#include "wasapi_stream_worker.hpp"

#include <cstdint>
#include <span>

namespace pirates::wasapi {

enum class AcquireStatus { ready, retry, reopen, failed };

struct AcquiredPacket {
    AcquireStatus status;
    std::span<std::int16_t> samples{};
};

class RenderPackets {
public:
    void reset() noexcept { unavailable_ = 0; }

    template<class Endpoint, class Render>
    PumpStatus pump(Endpoint& endpoint, std::uint32_t capacity, const Render& render) {
        std::uint32_t padding{};
        const auto position = endpoint.read_padding(padding);
        if (position != PumpStatus::active) { return position; }
        if (padding > capacity) { return PumpStatus::failed; }
        if (padding == capacity) {
            reset();
            return PumpStatus::active;
        }

        const auto frames = capacity - padding;
        const auto packet = endpoint.acquire(frames);
        switch (packet.status) {
        case AcquireStatus::retry:
            // Give the shared engine several regular polls before replacing the stream.
            return ++unavailable_ < 8 ? PumpStatus::active : PumpStatus::reopen;
        case AcquireStatus::reopen: return PumpStatus::reopen;
        case AcquireStatus::failed: return PumpStatus::failed;
        case AcquireStatus::ready: break;
        }
        reset();
        try {
            render(packet.samples, padding);
        } catch (...) {
            endpoint.release(frames, true);
            return PumpStatus::failed;
        }
        return endpoint.release(frames, false);
    }

private:
    unsigned unavailable_{};
};

} // namespace pirates::wasapi
