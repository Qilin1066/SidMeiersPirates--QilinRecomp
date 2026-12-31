#pragma once

#include "wasapi_stream_worker.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <utility>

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
    [[nodiscard]] std::uint64_t stream_generation() const noexcept { return generation_; }

private:
    friend class RenderPackets;
    SubmitPacket(void* state, bool (*submit)(void*), std::uint64_t generation)
        : state_(state), submit_(submit), generation_(generation) {}

    void* state_;
    bool (*submit_)(void*);
    std::uint64_t generation_;
};

template<class Render>
auto submit_after_render(Render render) {
    return [render = std::move(render)](std::span<std::int16_t> samples, std::uint32_t padding, const SubmitPacket& submit) {
        render(samples, padding);
        static_cast<void>(submit());
    };
}

class RenderPackets {
public:
    void reset() noexcept { unavailable_ = 0; }
    void begin_stream(std::uint64_t generation) noexcept {
        generation_ = generation;
        reset();
    }

    // A successful stop freezes the old stream before sampling its remaining queued frames.
    template<class Endpoint, class ObservePadding>
    void stop_and_observe(Endpoint& endpoint, std::uint32_t capacity, const ObservePadding& observe) {
        if (!endpoint.stop()) { return; }
        std::uint32_t padding{};
        if (endpoint.read_padding(padding) == PumpStatus::active && padding <= capacity) {
            static_cast<void>(report_padding(padding, observe));
        }
    }

    template<class Endpoint, class Render, class ObservePadding>
    PumpStatus pump(Endpoint& endpoint, std::uint32_t capacity, const Render& render, const ObservePadding& observe,
                    bool replace_endpoint = false) {
        std::uint32_t padding{};
        const auto position = endpoint.read_padding(padding);
        if (replace_endpoint) {
            if (position == PumpStatus::active && padding <= capacity && !report_padding(padding, observe)) { return PumpStatus::failed; }
            return PumpStatus::reopen;
        }
        if (position != PumpStatus::active) { return position; }
        if (padding > capacity) { return PumpStatus::failed; }
        if (padding == capacity) {
            reset();
            return PumpStatus::active;
        }

        const auto frames = capacity - padding;
        const auto packet = endpoint.acquire(frames);
        if (packet.status != AcquireStatus::ready && !report_padding(padding, observe)) { return PumpStatus::failed; }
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
        }, generation_);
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
    template<class ObservePadding>
    bool report_padding(std::uint32_t padding, const ObservePadding& observe) const noexcept {
        try {
            observe(padding, generation_);
            return true;
        } catch (...) {
            return false;
        }
    }

    unsigned unavailable_{};
    std::uint64_t generation_{};
};

} // namespace pirates::wasapi
