#pragma once

#include <chrono>
#include <stop_token>

namespace pirates::wasapi {

enum class StreamState { stopped, running, recovering };
enum class OpenStatus { opened, retry, failed };
enum class PumpStatus { active, reopen, failed };

// The endpoint and its COM interfaces are owned by the worker for its entire lifetime.
template<class Stream, class Render, class Publish, class Wait>
void run_stream_worker(Stream& stream, const Render& render, Publish publish, Wait wait, std::stop_token stop = {}) {
    using namespace std::chrono_literals;
    bool recovering = false;
    bool has_opened = false;
    while (!stop.stop_requested()) {
        const auto open_status = stream.open();
        if (stop.stop_requested()) {
            stream.close();
            break;
        }
        if (open_status == OpenStatus::opened) {
            has_opened = true;
            recovering = false;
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
            if (open_status == OpenStatus::failed || (!has_opened && recovering)) {
                break;
            }
        }
        if (stop.stop_requested()) { break; }
        if (!recovering) {
            recovering = true;
            publish(StreamState::recovering);
        }
        if (stop.stop_requested() || !wait(250ms)) {
            break;
        }
    }
    publish(StreamState::stopped);
}

} // namespace pirates::wasapi
