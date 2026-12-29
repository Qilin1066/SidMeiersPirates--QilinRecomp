#pragma once

#include <atomic>
#include <chrono>
#include <stop_token>

namespace pirates::wasapi {

enum class StreamState { stopped, starting, running, recovering };
enum class OpenStatus { opened, retry, failed };
enum class PumpStatus { active, reopen, failed };

constexpr bool accepts_playback(StreamState state) noexcept {
    return state == StreamState::running || state == StreamState::recovering;
}

class DefaultEndpointChanges {
public:
    void notify() noexcept { ++revision_; }

    // Sample before querying the default endpoint so changes during open stay visible.
    void before_lookup() noexcept { observed_ = revision_.load(); }

    template<class DefaultIsCurrent>
    bool needs_reopen(const DefaultIsCurrent& default_is_current) {
        const auto current = revision_.load();
        if (current == observed_) { return false; }
        // Combine notifications already delivered. A change during the lookup is still pending on the next poll.
        observed_ = current;
        return !default_is_current();
    }

private:
    static_assert(std::atomic<unsigned>::is_always_lock_free);
    std::atomic<unsigned> revision_{};
    unsigned observed_{};
};

// The endpoint and its COM interfaces are owned by the worker for its entire lifetime.
template<class Stream, class Render, class Publish, class Wait>
void run_stream_worker(Stream& stream, const Render& render, Publish publish, Wait wait, std::stop_token stop = {}) {
    using namespace std::chrono_literals;
    bool retrying = false;
    bool has_opened = false;
    while (!stop.stop_requested()) {
        const auto open_status = stream.open();
        if (stop.stop_requested()) {
            stream.close();
            break;
        }
        if (open_status == OpenStatus::opened) {
            has_opened = true;
            retrying = false;
            publish(StreamState::running);
            auto status = PumpStatus::active;
            while (!stop.stop_requested()) {
                status = stream.pump(render);
                if (status != PumpStatus::active || stop.stop_requested() || !wait(4ms)) { break; }
            }
            stream.close();
            if (status != PumpStatus::reopen) {
                break;
            }
        } else {
            stream.close();
            // Give startup one retry after transient invalidation.
            if (open_status == OpenStatus::failed || (!has_opened && retrying)) {
                break;
            }
        }
        if (stop.stop_requested()) { break; }
        if (!retrying) {
            retrying = true;
            publish(has_opened ? StreamState::recovering : StreamState::starting);
        }
        if (stop.stop_requested() || !wait(250ms)) {
            break;
        }
    }
    publish(StreamState::stopped);
}

} // namespace pirates::wasapi
