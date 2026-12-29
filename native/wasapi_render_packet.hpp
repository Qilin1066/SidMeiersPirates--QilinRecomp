#pragma once

#include "wasapi_stream_worker.hpp"

#include <cstdint>
#include <optional>
#include <span>

namespace pirates::wasapi {

enum class AcquireStatus { ready, retry, reopen, failed };

struct AcquiredPacket {
    AcquireStatus status;
    std::span<std::int16_t> samples{};
};

class SubmitPacket {
public:
    SubmitPacket(const SubmitPacket&) = delete;
    SubmitPacket& operator=(const SubmitPacket&) = delete;
    [[nodiscard]] bool operator()() const { return submit_(state_); }

private:
    friend class RenderPackets;
    SubmitPacket(void* state, bool (*submit)(void*)) : state_(state), submit_(submit) {}

    void* state_;
    bool (*submit_)(void*);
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
        struct Release {
            Endpoint& endpoint;
            std::uint32_t frames;
            std::optional<PumpStatus> status{};
        } release{endpoint, frames};
        const SubmitPacket submit(&release, [](void* state) {
            auto& pending = *static_cast<Release*>(state);
            if (!pending.status) {
                pending.status = PumpStatus::failed;
                pending.status = pending.endpoint.release(pending.frames, false);
            }
            return *pending.status == PumpStatus::active;
        });
        try {
            render(packet.samples, padding, submit);
        } catch (...) {
            if (!release.status) { endpoint.release(frames, true); }
            return PumpStatus::failed;
        }
        if (!release.status) {
            endpoint.release(frames, true);
            return PumpStatus::failed;
        }
        return *release.status;
    }

private:
    unsigned unavailable_{};
};

} // namespace pirates::wasapi
