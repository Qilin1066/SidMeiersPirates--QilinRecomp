#include "wasapi_stream_worker.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <initializer_list>
#include <span>
#include <stdexcept>
#include <vector>

namespace {

using namespace pirates::wasapi;
using namespace std::chrono_literals;

void check(bool result, const char* message) {
    if (!result) {
        throw std::runtime_error(message);
    }
}

struct FixtureStream {
    std::span<const OpenStatus> opens;
    std::span<const PumpStatus> pumps;
    std::size_t attempts{};
    std::size_t packets{};
    std::size_t closes{};
    bool has_interfaces{};
    bool connected{};

    OpenStatus open() {
        check(!has_interfaces, "Endpoint reopened before releasing interfaces");
        check(attempts < opens.size(), "Unexpected endpoint open attempt");
        has_interfaces = true;
        const auto result = opens[attempts++];
        connected = result == OpenStatus::opened;
        return result;
    }

    template<class Render>
    PumpStatus pump(const Render& render) {
        check(connected && packets < pumps.size(), "Unexpected render callback");
        const auto status = pumps[packets++];
        if (status == PumpStatus::active) {
            constexpr std::array<short, 4> silence{};
            render(silence);
        }
        return status;
    }

    void close() {
        check(has_interfaces, "No interfaces to release");
        has_interfaces = connected = false;
        ++closes;
    }
};

void exercise(std::initializer_list<OpenStatus> opens, std::initializer_list<PumpStatus> pumps,
              std::initializer_list<StreamState> expected_states,
              std::initializer_list<std::chrono::milliseconds> expected_waits,
              std::size_t expected_renders, bool cancel_at_last_wait = false) {
    FixtureStream stream{{opens.begin(), opens.size()}, {pumps.begin(), pumps.size()}};
    std::vector<StreamState> states;
    std::vector<std::chrono::milliseconds> waits;
    std::size_t renders = 0;
    run_stream_worker(
        stream,
        [&](std::span<const short> samples) {
            check(samples.size() == 4 && samples.front() == 0, "Wrong synthetic audio packet");
            ++renders;
        },
        [&](StreamState state) { states.push_back(state); },
        [&](std::chrono::milliseconds delay) {
            waits.push_back(delay);
            return !cancel_at_last_wait || waits.size() < expected_waits.size();
        });
    check(states == std::vector<StreamState>(expected_states), "Unexpected worker state changes");
    check(waits == std::vector<std::chrono::milliseconds>(expected_waits), "Unexpected worker poll or retry waits");
    check(stream.attempts == opens.size() && stream.packets == pumps.size() &&
          stream.closes == opens.size() && !stream.has_interfaces, "Unexpected endpoint lifetime");
    check(renders == expected_renders, "Unexpected number of renders across reconnection");
}

} // namespace

int main() {
    using Open = OpenStatus;
    using enum PumpStatus;
    using enum StreamState;
    try {
        exercise({Open::failed}, {}, {stopped}, {}, 0);
        exercise({Open::retry, Open::opened}, {active}, {recovering, running, stopped}, {250ms, 4ms}, 1, true);
        exercise({Open::retry, Open::retry}, {}, {recovering, stopped}, {250ms}, 0);
        exercise({Open::retry, Open::failed}, {}, {recovering, stopped}, {250ms}, 0);
        exercise({Open::retry}, {}, {recovering, stopped}, {250ms}, 0, true);
        exercise({Open::opened}, {failed}, {running, stopped}, {}, 0);
        exercise({Open::opened}, {active}, {running, stopped}, {4ms}, 1, true);
        exercise({Open::opened}, {reopen}, {running, recovering, stopped}, {250ms}, 0, true);
        exercise({Open::opened, Open::failed}, {reopen}, {running, recovering, stopped}, {250ms}, 0);
        exercise({Open::opened, Open::retry, Open::failed}, {reopen}, {running, recovering, stopped}, {250ms, 250ms}, 0);
        exercise({Open::opened, Open::retry, Open::retry, Open::opened, Open::opened},
                 {active, reopen, active, reopen, active, failed},
                 {running, recovering, running, recovering, running, stopped},
                 {4ms, 250ms, 250ms, 250ms, 4ms, 250ms, 4ms}, 3);
        std::puts("PASS: WASAPI startup, repeated endpoint recovery, fatal errors and cancellation");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "WASAPI recovery test failed: %s\n", error.what());
        return 1;
    }
}
