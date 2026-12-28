#pragma once

#include <chrono>

namespace pirates::wasapi {

enum class StreamState { stopped, running, recovering };
enum class OpenStatus { opened, retry, failed };
enum class PumpStatus { active, reopen, failed };

// The endpoint and its COM interfaces are owned by the worker for its entire lifetime.
template<class Stream, class Render, class Publish, class Wait>
void run_stream_worker(Stream& stream, const Render& render, Publish publish, Wait wait) {
    using namespace std::chrono_literals;
    bool recovering = false;
    bool has_opened = false;
    for (;;) {
        const auto open_status = stream.open();
        if (open_status == OpenStatus::opened) {
            has_opened = true;
            recovering = false;
            publish(StreamState::running);
            PumpStatus status;
            do {
                status = stream.pump(render);
            } while (status == PumpStatus::active && wait(4ms));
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
        if (!recovering) {
            recovering = true;
            publish(StreamState::recovering);
        }
        if (!wait(250ms)) {
            break;
        }
    }
    publish(StreamState::stopped);
}

} // namespace pirates::wasapi
