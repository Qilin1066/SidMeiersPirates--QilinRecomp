#include "wasapi_render_packet.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <initializer_list>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string_view>
#include <type_traits>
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

void playback_while_reconnecting() {
    using enum OpenStatus;
    using enum StreamState;
    constexpr std::array opens{retry, opened, retry, opened, OpenStatus::failed};
    constexpr std::array pumps{PumpStatus::active, PumpStatus::reopen, PumpStatus::active, PumpStatus::reopen};
    FixtureStream stream{opens, pumps};
    unsigned accepted{};
    unsigned pending{};
    unsigned rendered{};
    unsigned rejected{};
    run_stream_worker(stream,
        [&](std::span<const short>) {
            rendered += pending;
            pending = 0;
        },
        [&](StreamState state) {
            if (state == running) { return; }
            if (accepts_playback(state)) {
                check(state == recovering, "Startup accepted playback before any endpoint was established");
                ++accepted;
                ++pending;
            } else {
                check(state == starting || state == stopped, "An established stream refused playback while reconnecting");
                ++rejected;
            }
        }, [](std::chrono::milliseconds) { return true; });
    check(accepted == 2 && rendered == 1 && pending == 1 && rejected == 2,
          "Playback requests were not accepted through recovery and resumed with the next endpoint");
    check(!accepts_playback(stopped) && !accepts_playback(starting) && accepts_playback(running),
          "The endpoint start decision accepted initial or terminal failure");
}

void default_endpoint_changes() {
    DefaultEndpointChanges changes;
    std::string_view selected = "old";
    std::string_view reported = selected;
    unsigned lookups{};
    const auto default_matches = [&] {
        ++lookups;
        return reported == selected;
    };
    changes.before_lookup();
    check(!changes.needs_reopen(default_matches) && !lookups, "Unchanged endpoint was queried during normal polling");
    changes.notify();
    changes.notify();
    check(!changes.needs_reopen(default_matches) && !changes.needs_reopen(default_matches) && lookups == 1,
          "A duplicate notification reopened the current endpoint or repeated its lookup");

    changes.before_lookup();
    changes.notify(); // Arrives while opening the endpoint selected before the notification.
    reported = "new";
    check(changes.needs_reopen(default_matches) && lookups == 2, "Default change during open was lost");
    selected = reported;
    changes.notify();
    check(!changes.needs_reopen([&] {
        changes.notify();
        return default_matches();
    }), "A notification that still resolves to the current endpoint requested early reopening");
    reported = {}; // No endpoint is available for the selected role.
    check(changes.needs_reopen(default_matches) && lookups == 4, "A change during lookup was lost when the default went away");
}

enum class CancelWhen { before_open, opening, starting, running, pumping, poll_wait, recovering, retry_wait };

void cancel_worker(CancelWhen when, OpenStatus opened, PumpStatus pumped,
                   unsigned expected_opens, unsigned expected_pumps,
                   std::initializer_list<StreamState> expected_states,
                   std::initializer_list<std::chrono::milliseconds> expected_waits) {
    struct Endpoint {
        CancelWhen when;
        OpenStatus opened;
        PumpStatus pumped;
        std::stop_source stop{};
        unsigned opens{};
        unsigned pumps{};
        unsigned closes{};

        void reach(CancelWhen event) {
            if (when == event) { stop.request_stop(); }
        }
        OpenStatus open() {
            check(!opens, "Cancelled worker opened another endpoint");
            ++opens;
            reach(CancelWhen::opening);
            return opened;
        }
        PumpStatus pump(const void*) {
            check(opens == 1 && !closes && !pumps, "Cancelled worker pumped another packet");
            ++pumps;
            reach(CancelWhen::pumping);
            return pumped;
        }
        void close() {
            check(opens == 1 && !closes, "Cancelled worker closed more than one endpoint");
            ++closes;
        }
    } endpoint{when, opened, pumped};
    std::vector<StreamState> states;
    std::vector<std::chrono::milliseconds> waits;
    endpoint.reach(CancelWhen::before_open);
    run_stream_worker(endpoint, nullptr,
        [&](StreamState state) {
            states.push_back(state);
            if (state == StreamState::starting) { endpoint.reach(CancelWhen::starting); }
            if (state == StreamState::running) { endpoint.reach(CancelWhen::running); }
            if (state == StreamState::recovering) { endpoint.reach(CancelWhen::recovering); }
        },
        [&](std::chrono::milliseconds delay) {
            waits.push_back(delay);
            endpoint.reach(delay == 4ms ? CancelWhen::poll_wait : CancelWhen::retry_wait);
            return true; // The wait may complete just as a different thread requests stop.
        }, endpoint.stop.get_token());
    check(endpoint.stop.stop_requested() && endpoint.opens == expected_opens && endpoint.pumps == expected_pumps &&
          endpoint.closes == expected_opens && states == std::vector<StreamState>(expected_states) &&
          waits == std::vector<std::chrono::milliseconds>(expected_waits),
          "Cancellation did not stop at the expected worker boundary");
}

void packet_transactions() {
    static_assert(!std::is_copy_constructible_v<SubmitPacket> && !std::is_move_constructible_v<SubmitPacket>);
    constexpr std::uint32_t capacity = 8;
    struct Endpoint {
        std::uint32_t padding{};
        PumpStatus position{PumpStatus::active};
        AcquireStatus acquisition{AcquireStatus::ready};
        PumpStatus submission{PumpStatus::active};
        std::array<std::int16_t, capacity * 2> samples{};
        std::uint32_t held{};
        unsigned acquires{};
        unsigned releases{};
        bool released_silence{};

        PumpStatus read_padding(std::uint32_t& frames) {
            check(!held, "Read endpoint padding with an outstanding packet");
            frames = padding;
            return position;
        }
        AcquiredPacket acquire(std::uint32_t frames) {
            check(!held && frames && frames == capacity - padding, "Acquisition ignored available endpoint space");
            ++acquires;
            if (acquisition != AcquireStatus::ready) { return {acquisition}; }
            held = frames;
            return {acquisition, std::span(samples).first(frames * 2)};
        }
        PumpStatus release(std::uint32_t frames, bool silence) {
            check(held && held == frames, "Release did not match its acquisition");
            held = 0;
            ++releases;
            released_silence = silence;
            return submission;
        }
    } endpoint;
    RenderPackets packets;
    std::uint64_t generation = 7;
    packets.begin_stream(generation);
    unsigned rendered{};
    unsigned observations{};
    const auto render = [&](std::span<std::int16_t> samples, std::uint32_t padding, const SubmitPacket& submit) {
        check(samples.data() == endpoint.samples.data() && samples.size() == endpoint.held * 2 &&
              padding == endpoint.padding && submit.stream_generation() == generation,
              "Render did not receive the acquired packet, matching padding and endpoint generation");
        ++rendered;
        const auto accepted = submit();
        check(!endpoint.held && accepted == (endpoint.submission == PumpStatus::active) && submit() == accepted,
              "Submit did not synchronously report a single release result");
    };
    const auto observe = [&](std::uint32_t padding, std::uint64_t observed_generation) {
        check(!endpoint.held && padding == endpoint.padding && observed_generation == generation,
              "Padding-only observation reported the wrong endpoint or acquired a packet");
        ++observations;
    };
    const auto pump = [&] { return packets.pump(endpoint, capacity, render, observe); };
    using enum PumpStatus;

    endpoint.padding = capacity;
    check(pump() == active && !endpoint.acquires && !endpoint.releases && !rendered && !observations,
          "A full endpoint should be polled again without acquiring or rendering");
    endpoint.padding = capacity + 1;
    check(pump() == failed && !endpoint.acquires && !observations, "Invalid padding reached the mixer");
    endpoint.padding = 5;
    endpoint.position = reopen;
    check(pump() == reopen && !endpoint.acquires && !observations, "Position invalidation reached the mixer");
    endpoint.position = active;
    endpoint.acquisition = AcquireStatus::reopen;
    check(pump() == reopen && endpoint.acquires == 1 && !endpoint.releases && !rendered && observations == 1,
          "Acquisition invalidation touched the render cursor");
    endpoint.acquisition = AcquireStatus::failed;
    check(pump() == failed && endpoint.acquires == 2 && !endpoint.releases && !rendered && observations == 2,
          "Fatal acquisition failure entered the render transaction");
    endpoint.acquisition = AcquireStatus::retry;
    for (unsigned attempt = 0; attempt < 7; ++attempt) {
        check(pump() == active && !endpoint.releases && !rendered && observations == attempt + 3,
              "Temporary unavailability did not report valid padding without rendering");
    }
    endpoint.acquisition = AcquireStatus::ready;
    endpoint.padding = 3;
    check(pump() == active && rendered == 1 && endpoint.releases == 1 && !endpoint.released_silence && observations == 9,
          "The first available packet was not rendered and released once");

    endpoint.acquisition = AcquireStatus::retry;
    for (unsigned attempt = 0; attempt < 7; ++attempt) {
        check(pump() == active && endpoint.releases == 1 && rendered == 1,
              "A successful packet did not reset the temporary failure budget");
    }
    check(pump() == reopen && endpoint.releases == 1 && rendered == 1,
          "Repeated acquisition failure did not request stream recovery");
    packets.begin_stream(++generation);
    check(pump() == active && rendered == 1, "A replacement stream inherited the old retry budget");
    const auto observations_before_render = observations;

    endpoint.acquisition = AcquireStatus::ready;
    endpoint.submission = reopen;
    check(pump() == reopen && rendered == 2 && endpoint.releases == 2 && !endpoint.held,
          "Packet release invalidation was not propagated to the worker");
    endpoint.submission = failed;
    check(pump() == failed && rendered == 3 && endpoint.releases == 3 && !endpoint.held,
          "Fatal packet release failure was not propagated to the worker");
    check(packets.pump(endpoint, capacity, [](std::span<std::int16_t>, std::uint32_t, const SubmitPacket&) {
              throw std::runtime_error("Injected render failure");
          }, observe) == failed && endpoint.releases == 4 && endpoint.released_silence && !endpoint.held,
          "Render exception did not release the packet as silence");
    check(packets.pump(endpoint, capacity, [](std::span<std::int16_t>, std::uint32_t, const SubmitPacket& submit) {
              static_cast<void>(submit());
              throw std::runtime_error("Injected failure after ReleaseBuffer");
          }, observe) == failed && endpoint.releases == 5 && !endpoint.released_silence && !endpoint.held,
          "An exception after submission released a packet twice");
    check(packets.pump(endpoint, capacity, [](std::span<std::int16_t>, std::uint32_t, const SubmitPacket&) {}, observe) == failed &&
          endpoint.releases == 6 && endpoint.released_silence && !endpoint.held,
          "A callback that omitted submission leaked the packet");
    endpoint.submission = active;
    const auto legacy = submit_after_render([&](std::span<std::int16_t> samples, std::uint32_t padding) {
        check(endpoint.held && padding == endpoint.padding && samples.data() == endpoint.samples.data(),
              "Legacy callback did not run before the endpoint released its packet");
        ++rendered;
    });
    check(packets.pump(endpoint, capacity, legacy, observe) == active && rendered == 4 &&
          endpoint.releases == 7 && !endpoint.released_silence && !endpoint.held && observations == observations_before_render,
          "Legacy two-argument callback did not release exactly once");
    const auto previous_acquisitions = endpoint.acquires;
    check(packets.pump(endpoint, capacity, render, observe, true) == reopen &&
          endpoint.acquires == previous_acquisitions && endpoint.releases == 7 && rendered == 4 &&
          observations == observations_before_render + 1,
          "Default replacement failed to preserve valid old padding without acquiring another packet");
    endpoint.position = failed;
    check(packets.pump(endpoint, capacity, render, observe, true) == reopen &&
          endpoint.acquires == previous_acquisitions && observations == observations_before_render + 1,
          "A stale old endpoint blocked its announced replacement or published invalid padding");
}


void final_endpoint_padding() {
    constexpr std::uint32_t capacity = 8;
    struct Endpoint {
        bool can_stop = true;
        bool stopped{};
        std::uint32_t padding = 2;
        unsigned reads{};
        PumpStatus position = PumpStatus::active;

        bool stop() { return stopped = can_stop; }
        PumpStatus read_padding(std::uint32_t& frames) {
            ++reads;
            frames = padding;
            return position;
        }
    } endpoint;
    RenderPackets packets;
    packets.begin_stream(12);
    std::vector<std::pair<std::uint32_t, std::uint64_t>> observations;
    bool observed_before_stop{};
    const auto observe = [&](std::uint32_t padding, std::uint64_t generation) {
        observed_before_stop |= !endpoint.stopped;
        observations.emplace_back(padding, generation);
    };
    packets.stop_and_observe(endpoint, capacity, observe);
    check(endpoint.stopped && !observed_before_stop && endpoint.reads == 1 &&
          observations == std::vector<std::pair<std::uint32_t, std::uint64_t>>{{2, 12}},
          "Replacement did not sample the final old-generation padding after Stop");

    endpoint.can_stop = false;
    packets.stop_and_observe(endpoint, capacity, observe);
    check(endpoint.reads == 1 && observations.size() == 1, "Failed Stop produced a retirement sample");
    endpoint.can_stop = true;
    endpoint.position = PumpStatus::reopen;
    packets.stop_and_observe(endpoint, capacity, observe);
    check(endpoint.reads == 2 && observations.size() == 1, "Invalidated stopped stream produced a retirement sample");
    endpoint.position = PumpStatus::active;
    endpoint.padding = capacity + 1;
    packets.stop_and_observe(endpoint, capacity, observe);
    check(endpoint.reads == 3 && observations.size() == 1, "Impossible final padding reached the mixer");

    packets.begin_stream(13);
    endpoint.padding = 0;
    packets.stop_and_observe(endpoint, capacity, observe);
    check(observations.size() == 2 && observations.back() == std::pair<std::uint32_t, std::uint64_t>{0, 13},
          "Replacement-generation zero padding was not published");
    packets.stop_and_observe(endpoint, capacity, [](std::uint32_t, std::uint64_t) {
        throw std::runtime_error("Injected final padding callback error");
    });
}

} // namespace

int main() {
    using Open = OpenStatus;
    using enum PumpStatus;
    using enum StreamState;
    try {
        exercise({Open::failed}, {}, {stopped}, {}, 0);
        exercise({Open::retry, Open::opened}, {active}, {starting, running, stopped}, {250ms, 4ms}, 1, true);
        exercise({Open::retry, Open::retry}, {}, {starting, stopped}, {250ms}, 0);
        exercise({Open::retry, Open::failed}, {}, {starting, stopped}, {250ms}, 0);
        exercise({Open::retry}, {}, {starting, stopped}, {250ms}, 0, true);
        exercise({Open::opened}, {failed}, {running, stopped}, {}, 0);
        exercise({Open::opened}, {active}, {running, stopped}, {4ms}, 1, true);
        exercise({Open::opened}, {reopen}, {running, recovering, stopped}, {250ms}, 0, true);
        exercise({Open::opened, Open::failed}, {reopen}, {running, recovering, stopped}, {250ms}, 0);
        exercise({Open::opened, Open::retry, Open::failed}, {reopen}, {running, recovering, stopped}, {250ms, 250ms}, 0);
        exercise({Open::opened, Open::retry, Open::retry, Open::opened, Open::opened},
                 {active, reopen, active, reopen, active, failed},
                 {running, recovering, running, recovering, running, stopped},
                 {4ms, 250ms, 250ms, 250ms, 4ms, 250ms, 4ms}, 3);
        cancel_worker(CancelWhen::before_open, Open::opened, active, 0, 0, {stopped}, {});
        cancel_worker(CancelWhen::opening, Open::opened, active, 1, 0, {stopped}, {});
        cancel_worker(CancelWhen::opening, Open::retry, active, 1, 0, {stopped}, {});
        cancel_worker(CancelWhen::starting, Open::retry, active, 1, 0, {starting, stopped}, {});
        cancel_worker(CancelWhen::running, Open::opened, active, 1, 0, {running, stopped}, {});
        cancel_worker(CancelWhen::pumping, Open::opened, active, 1, 1, {running, stopped}, {});
        cancel_worker(CancelWhen::pumping, Open::opened, reopen, 1, 1, {running, stopped}, {});
        cancel_worker(CancelWhen::poll_wait, Open::opened, active, 1, 1, {running, stopped}, {4ms});
        cancel_worker(CancelWhen::recovering, Open::opened, reopen, 1, 1, {running, recovering, stopped}, {});
        cancel_worker(CancelWhen::retry_wait, Open::opened, reopen, 1, 1, {running, recovering, stopped}, {250ms});
        packet_transactions();
        final_endpoint_padding();
        playback_while_reconnecting();
        default_endpoint_changes();
        std::puts("PASS: WASAPI startup, repeated endpoint recovery, fatal errors and ten stop-token boundaries");
        std::puts("PASS: established WASAPI streams accept queued playback while reconnecting");
        std::puts("PASS: changes to the default WASAPI endpoint coalesce and trigger confirmed-padding handoff");
        std::puts("PASS: stopped WASAPI endpoints report final confirmed padding in their original generation");
        std::puts("PASS: WASAPI packet backpressure, bounded acquisition retry and release ordering");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "WASAPI recovery test failed: %s\n", error.what());
        return 1;
    }
}
