#include "pcm_ring.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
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
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Queued rate change, seek, and stop: %s\n", error.what());
        return 1;
    }
    std::printf("PASS: %u PCM compatibility scenarios and queued rate change, seek, and stop\n", passed);
    return 0;
}
