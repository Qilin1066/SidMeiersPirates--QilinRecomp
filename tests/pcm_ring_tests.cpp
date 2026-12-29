#include "pcm_ring.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <deque>
#include <random>
#include <stdexcept>

namespace {

constexpr unsigned host_rate = 48000;
constexpr unsigned output_frames = 96;
constexpr std::uint64_t submission_start = 113;
constexpr float previous_mix = 0.125f;

struct Gain {
    int volume;
    int pan;
    double left;
    double right;
};

struct Scenario {
    unsigned bits;
    unsigned channels;
    unsigned rate;
    unsigned frames;
    bool loop;
    Gain gain;
};

void check(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

int signed_sample(unsigned frame, unsigned channel) {
    constexpr std::array values{-128, 127, -32, 0, 80};
    return values[(frame + channel * 3) % values.size()];
}

void fill(pirates::PcmRing& ring, const Scenario& scenario) {
    // Start the write at the final frame to exercise both spans of a circular lock.
    const auto frame_bytes = ring.format.frame_bytes();
    const auto tail = ring.split(ring.size() - frame_bytes, ring.size());
    check(tail.first == frame_bytes && tail.second == ring.size() - frame_bytes, "Wrong circular lock spans");
    std::vector<std::byte> bytes;
    for (unsigned index = 0; index < scenario.frames; ++index) {
        const auto frame = (scenario.frames - 1 + index) % scenario.frames;
        for (unsigned channel = 0; channel < scenario.channels; ++channel) {
            const auto value = signed_sample(frame, channel);
            if (scenario.bits == 8) {
                bytes.push_back(std::byte(value + 128));
            } else {
                unsigned encoded = static_cast<std::uint16_t>(value * 256 + 19);
                bytes.push_back(std::byte(encoded & 255));
                bytes.push_back(std::byte(encoded >> 8));
            }
        }
    }
    const std::span<const std::byte> data(bytes);
    ring.write(tail, data.first(tail.first), data.subspan(tail.first));
}

double reference_sample(const Scenario& scenario, double position, unsigned channel) {
    if (scenario.loop) {
        position = std::fmod(position, scenario.frames);
    } else {
        position = std::min(position, static_cast<double>(scenario.frames - 1));
    }
    const auto frame = static_cast<unsigned>(position);
    const auto following = (frame + 1) % scenario.frames;
    const auto weight = position - frame;
    const auto source_channel = scenario.channels == 1 ? 0 : channel;
    const auto first = signed_sample(frame, source_channel);
    const auto last = signed_sample(following, source_channel);
    const double bias = scenario.bits == 16 ? 19.0 / 32768 : 0.0;
    const auto gain = channel == 0 ? scenario.gain.left : scenario.gain.right;
    return previous_mix + ((first * (1.0 - weight) + last * weight) / 128.0 + bias) * gain;
}

void verify(const Scenario& scenario) {
    const auto bytes_per_frame = scenario.channels * scenario.bits / 8;
    pirates::PcmRing ring({scenario.rate, static_cast<std::uint16_t>(scenario.channels),
                          static_cast<std::uint16_t>(scenario.bits)}, scenario.frames * bytes_per_frame);
    fill(ring, scenario);
    ring.volume = scenario.gain.volume;
    ring.pan = scenario.gain.pan;
    const auto first_frame = scenario.frames / 2;
    ring.seek(first_frame * bytes_per_frame);
    ring.play(scenario.loop);

    std::array<float, 2 * output_frames> audio;
    audio.fill(previous_mix);
    unsigned rendered = 0;
    for (unsigned block_start = 0; block_start < output_frames;) {
        const auto block_frames = std::min(7u, output_frames - block_start);
        rendered += ring.mix(std::span(audio).subspan(2 * block_start, 2 * block_frames),
                             submission_start + block_start);
        block_start += block_frames;
    }
    const auto until_end = (scenario.frames - first_frame) * host_rate;
    const auto expected_frames = scenario.loop ? output_frames : (until_end + scenario.rate - 1) / scenario.rate;
    check(rendered == expected_frames, "Wrong number of submitted output frames");
    check(ring.playing() && ring.looping() == scenario.loop, "Wrong state while submitted audio is pending");
    check(ring.play_cursor() == first_frame * bytes_per_frame, "Submitted frames advanced the play cursor");
    for (unsigned output = 0; output < output_frames; ++output) {
        const double position = first_frame + static_cast<double>(output) * scenario.rate / host_rate;
        for (unsigned channel = 0; channel < 2; ++channel) {
            const auto expected = output < expected_frames ? reference_sample(scenario, position, channel) : previous_mix;
            if (std::abs(audio[2 * output + channel] - expected) > 0.00001) {
                std::fprintf(stderr, "Output frame %u channel %u expected %.7f, got %.7f\n",
                             output, channel, expected, static_cast<double>(audio[2 * output + channel]));
                throw std::runtime_error("PCM interpolation or mixing mismatch");
            }
        }
    }

    ring.retire(submission_start);
    check(ring.play_cursor() == first_frame * bytes_per_frame, "Playback advanced before the first output frame retired");
    for (unsigned retired = 1; retired <= output_frames; ++retired) {
        ring.retire(submission_start + retired);
        const auto phase = first_frame * host_rate + retired * scenario.rate;
        const auto position = scenario.loop ? phase : std::min(phase, scenario.frames * host_rate);
        const auto played = position / host_rate;
        check(ring.play_cursor() == (played % scenario.frames) * bytes_per_frame &&
              ring.played_bytes() == played * bytes_per_frame, "Retired frames reported the wrong playback position");
        check(ring.playing() == (scenario.loop || retired < expected_frames), "Wrong playback state after retirement");
    }
    if (scenario.loop) {
        check(ring.write_cursor() == ring.play_cursor(), "Playback did not catch up with the write cursor");
    }
    ring.stop();
    check(!ring.playing() && !ring.looping() && ring.write_cursor() == ring.play_cursor(),
          "Stopping did not reset render state to the playback cursor");
}

void verify_rate_change() {
    pirates::PcmRing ring({24000, 1, 8}, 4);
    constexpr std::array samples{std::byte{64}, std::byte{192}, std::byte{160}, std::byte{96}};
    ring.write(ring.split(0, ring.size()), samples, {});
    ring.play(true);
    std::array<float, 6> first{};
    check(ring.mix(first, 100) == 3 && first == std::array{-0.5f, -0.5f, 0.0f, 0.0f, 0.5f, 0.5f},
          "The initial rate produced the wrong output");

    ring.frequency = 96000;
    std::array<float, 4> second{};
    check(ring.mix(second, 103) == 2 && second == std::array{0.375f, 0.375f, -0.375f, -0.375f},
          "A rate change lost the fractional source position");
    ring.retire(102);
    check(ring.play_cursor() == 1 && ring.played_bytes() == 1, "A rate change affected already submitted frames");
    ring.retire(104);
    check(ring.play_cursor() == 3 && ring.played_bytes() == 3, "Retirement used the wrong rate for new frames");

    ring.seek(2);
    ring.retire(105);
    check(ring.play_cursor() == 2 && ring.write_cursor() == 2, "A stale submission moved the cursor after a seek");
    second.fill(0);
    check(ring.mix(second, 105) == 2 && second == std::array{0.25f, 0.25f, -0.5f, -0.5f},
          "Looping did not resume from the new cursor");
    ring.stop();
    ring.retire(107);
    check(!ring.playing() && ring.play_cursor() == 2 && ring.write_cursor() == 2,
          "A stale submission moved the cursor after stopping");
}

void verify_stale_retirement() {
    pirates::PcmRing ring({48000, 1, 8}, 8);
    constexpr std::array samples{std::byte{0}, std::byte{32}, std::byte{64}, std::byte{96},
                                 std::byte{128}, std::byte{160}, std::byte{192}, std::byte{224}};
    ring.write(ring.split(0, ring.size()), samples, {});
    ring.play(true);
    std::array<float, 8> first{};
    check(ring.mix(first, 100) == 4, "The initial packet was not queued");
    ring.frequency = 24000;
    std::array<float, 10> second{};
    check(ring.mix(second, 110) == 5, "The packet after the underrun gap was not queued");

    ring.retire(103);
    check(ring.played_bytes() == 3, "The first packet did not retire partially");
    ring.retire(101);
    check(ring.played_bytes() == 3 && ring.play_cursor() == 3, "A stale estimate rewound a partial packet");
    ring.retire(109);
    check(ring.played_bytes() == 4, "Source position advanced into the underrun gap");
    ring.retire(113);
    check(ring.played_bytes() == 5 && ring.write_cursor() == 6, "Retirement lost the new packet's rate");
    ring.retire(111);
    check(ring.played_bytes() == 5 && ring.play_cursor() == 5, "A stale estimate rewound the post-gap packet");

    ring.stop();
    ring.play(true);
    std::array<float, 2> resumed{};
    check(ring.mix(resumed, 115) == 1 && resumed == std::array{0.375f, 0.375f},
          "Stop/Play after a stale reading repeated audio instead of resuming the last heard fractional frame");
}

void verify_discarded_endpoint() {
    constexpr std::array source{std::byte{128}, std::byte{144}, std::byte{160}, std::byte{192}};
    pirates::PcmRing fractional({24000, 1, 8}, 4);
    fractional.write(fractional.split(0, fractional.size()), source, {});
    fractional.play(false);
    std::array<float, 12> old{};
    check(fractional.mix(old, 100) == 6, "Could not submit fractional-rate fixture");
    fractional.retire(103);
    fractional.discard_unretired();
    check(fractional.played_bytes() == 1 && fractional.write_cursor() == 1 && fractional.playing(),
          "Endpoint replacement rewound confirmed fractional playback");
    std::array<float, 4> partial{};
    check(fractional.mix(partial, 0) == 2 && partial == std::array<float, 4>{0.1875f, 0.1875f, 0.25f, 0.25f},
          "Endpoint replacement lost the unconfirmed fractional phase");
    fractional.retire(2);
    check(fractional.played_bytes() == 2, "Replacement interval did not retire on its own timeline");

    pirates::PcmRing loop({48000, 1, 8}, 4);
    loop.write(loop.split(0, loop.size()), source, {});
    loop.play(true);
    std::array<float, 18> looped{};
    check(loop.mix(looped, 200) == 9, "Could not submit looping fixture");
    loop.retire(207);
    loop.play(false);
    loop.discard_unretired();
    check(loop.play_cursor() == 3 && loop.write_cursor() == 3 && !loop.looping(),
          "Replacement failed to respect transition from looping to one-shot playback");
    std::array<float, 4> final{};
    check(loop.mix(final, 0) == 1 && final == std::array<float, 4>{0.5f, 0.5f, 0.f, 0.f},
          "Replacement did not resume the correct last frame of the current one-shot");
    loop.retire(1);
    check(!loop.playing() && loop.play_cursor() == 0, "Replacement did not retire the last frame of the one-shot");
}

struct StressTotals {
    unsigned bursts{};
    unsigned wrapped_writes{};
    unsigned output_frames{};
    unsigned seeks{};
};

void verify_seeded_bursts(StressTotals& totals) {
    constexpr unsigned seed = 0x50434d30;
    constexpr unsigned bursts = 256;
    constexpr float guard = -42.5f;
    constexpr std::array rates{8000u, 11025u, 22050u, 44100u, 48000u, 96000u, 192000u};
    struct Retirement {
        std::uint64_t host_frame;
        std::uint64_t source_ticks;
    };

    for (const auto bits : {8u, 16u}) {
        for (const auto channels : {1u, 2u}) {
            const auto ring_frames = 19u + bits + channels;
            const auto sample_bytes = bits / 8;
            const auto frame_bytes = sample_bytes * channels;
            const auto ring_bytes = ring_frames * frame_bytes;
            pirates::PcmRing ring({host_rate, static_cast<std::uint16_t>(channels),
                                  static_cast<std::uint16_t>(bits)}, ring_bytes);
            ring.play(true);
            std::mt19937 random(seed);
            const auto choose = [&](unsigned limit) { return static_cast<unsigned>(random() % limit); };

            // A circular byte image models Lock/Unlock and independent per-frame records model retirement.
            std::vector<unsigned> source(ring_bytes, bits == 8 ? 128u : 0u);
            std::deque<Retirement> timeline;
            std::uint64_t source_ticks = 0;
            std::uint64_t played_ticks = 0;
            std::uint64_t host_end = 100;
            std::uint64_t host_played = 100;
            const auto decode = [&](unsigned frame, unsigned channel) {
                const auto byte = frame * frame_bytes + (channel % channels) * sample_bytes;
                if (bits == 8) {
                    return (static_cast<int>(source[byte]) - 128) / 128.0;
                }
                const auto packed = static_cast<int>(source[byte] + source[byte + 1] * 256);
                return (packed < 32768 ? packed : packed - 65536) / 32768.0;
            };

            for (unsigned burst = 0; burst < bursts; ++burst) {
                try {
                    const auto offset = choose(ring_bytes);
                    const auto length = choose(ring_bytes + 1);
                    std::vector<std::byte> payload(length);
                    for (unsigned byte = 0; byte < length; ++byte) {
                        const auto value = choose(256);
                        payload[byte] = std::byte(value);
                        source[(offset + byte) % ring_bytes] = value;
                    }
                    const auto lock = ring.split(offset, length);
                    const auto first_count = std::min(length, ring_bytes - offset);
                    check(lock.offset == offset && lock.first == first_count && lock.second == length - first_count,
                          "Incorrect seeded lock spans");
                    const std::span<const std::byte> data(payload);
                    ring.write(lock, data.first(first_count), data.subspan(first_count));
                    totals.wrapped_writes += lock.second != 0;

                    if (choose(17) == 0) {
                        const auto frame = choose(ring_frames);
                        ring.seek(frame * frame_bytes);
                        source_ticks = played_ticks = std::uint64_t{frame} * host_rate;
                        timeline.clear();
                        ++totals.seeks;
                    }

                    const auto rate = rates[choose(static_cast<unsigned>(rates.size()))];
                    const auto count = choose(32);
                    const auto leading = 1 + choose(11);
                    const auto trailing_channel = choose(2);
                    const auto host_start = host_end + choose(5);
                    host_end = host_start + count;
                    ring.frequency = rate;
                    std::array<float, 80> output;
                    output.fill(guard);
                    auto window = std::span(output).subspan(leading, 2 * count + trailing_channel);
                    std::ranges::fill(window.first(2 * count), previous_mix);
                    check(ring.mix(window, host_start) == count, "Incorrect seeded burst size");
                    check(std::ranges::all_of(std::span(output).first(leading),
                                              [](float sample) { return sample == guard; }) &&
                          std::ranges::all_of(std::span(output).subspan(leading + 2 * count),
                                              [](float sample) { return sample == guard; }),
                          "PCM mix changed an out-of-window sentinel or an unpaired stereo sample");

                    for (unsigned index = 0; index < count; ++index) {
                        const auto position = static_cast<double>(source_ticks % (ring_frames * host_rate)) / host_rate;
                        const auto frame = static_cast<unsigned>(position);
                        const auto weight = position - frame;
                        const auto next = (frame + 1) % ring_frames;
                        for (unsigned channel = 0; channel < 2; ++channel) {
                            const auto expected = previous_mix + decode(frame, channel) * (1.0 - weight) +
                                                  decode(next, channel) * weight;
                            if (!(std::abs(window[2 * index + channel] - expected) <= 0.00001)) {
                                std::fprintf(stderr, "Frame %u channel %u expected %.7f, got %.7f\n",
                                             index, channel, expected, static_cast<double>(window[2 * index + channel]));
                                throw std::runtime_error("Seeded burst sample mismatch");
                            }
                        }
                        source_ticks += rate;
                        timeline.push_back({host_start + index + 1, source_ticks});
                    }

                    if (choose(4) != 0) {
                        host_played += choose(static_cast<unsigned>(host_end - host_played + 1));
                        ring.retire(host_played);
                        while (!timeline.empty() && timeline.front().host_frame <= host_played) {
                            played_ticks = timeline.front().source_ticks;
                            timeline.pop_front();
                        }
                    }
                    const auto played_frames = played_ticks / host_rate;
                    check(ring.play_cursor() == (played_frames % ring_frames) * frame_bytes &&
                          ring.played_bytes() == played_frames * frame_bytes &&
                          ring.write_cursor() == (source_ticks / host_rate % ring_frames) * frame_bytes &&
                          ring.playing() && ring.looping(), "Seeded retirement order or cursor differs from the timeline");
                    ++totals.bursts;
                    totals.output_frames += count;
                } catch (const std::exception& error) {
                    std::fprintf(stderr, "Seed 0x%08x, %u-bit, %u channels, burst %u: %s\n",
                                 seed, bits, channels, burst, error.what());
                    throw;
                }
            }
        }
    }
}

} // namespace

int main() {
    constexpr std::array rates{8000u, 11025u, 22050u, 32000u, 44100u, 48000u, 96000u, 192000u};
    constexpr std::array ring_lengths{1u, 2u, 5u, 13u};
    constexpr std::array gains{
        Gain{0, 0, 1.0, 1.0},
        Gain{-2000, 0, 0.1, 0.1},
        Gain{0, 2000, 0.1, 1.0},
        Gain{-2000, -2000, 0.1, 0.01},
    };
    unsigned passed = 0;
    for (const auto bits : {8u, 16u}) {
        for (const auto channels : {1u, 2u}) {
            for (const auto rate : rates) {
                for (const auto frames : ring_lengths) {
                    for (const bool loop : {false, true}) {
                        for (const auto gain : gains) {
                            try {
                                verify({bits, channels, rate, frames, loop, gain});
                            } catch (const std::exception& error) {
                                std::fprintf(stderr, "%u-bit, %u channels, %u Hz, %u frames, loop %d, "
                                                     "volume %d, pan %d: %s\n",
                                             bits, channels, rate, frames, static_cast<int>(loop),
                                             gain.volume, gain.pan, error.what());
                                return 1;
                            }
                            ++passed;
                        }
                    }
                }
            }
        }
    }
    try {
        verify_rate_change();
        verify_stale_retirement();
        verify_discarded_endpoint();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "PCM retirement, rate change, seek, and stop: %s\n", error.what());
        return 1;
    }
    StressTotals stress;
    try {
        verify_seeded_bursts(stress);
    } catch (const std::exception&) {
        return 1;
    }
    std::printf("PASS: %u PCM compatibility scenarios, queued rate changes, and stale retirement across an underrun gap\n",
                passed);
    std::puts("PASS: PCM endpoint replacement preserves fractional and wrapped source positions");
    std::printf("PASS: seeded PCM stress, %u bursts, %u wrapped writes, %u output frames, %u seeks\n",
                stress.bursts, stress.wrapped_writes, stress.output_frames, stress.seeks);
    return 0;
}
