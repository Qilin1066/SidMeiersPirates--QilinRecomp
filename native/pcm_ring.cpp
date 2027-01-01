#include "pcm_ring.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <stdexcept>

namespace pirates {
namespace {

constexpr auto output_rate = pcm_output_rate;

float read_sample(const std::byte* bytes, std::uint16_t bits) {
    if (bits == 8) {
        return (std::to_integer<int>(bytes[0]) - 128) / 128.0f;
    }
    const auto sample = static_cast<std::uint16_t>(std::to_integer<unsigned>(bytes[0]) |
                                                   (std::to_integer<unsigned>(bytes[1]) << 8));
    return std::bit_cast<std::int16_t>(sample) / 32768.0f;
}

} // namespace

PcmRing::PcmRing(PcmFormat pcm, std::uint32_t bytes)
    : format(pcm), frequency(format.rate) {
    if ((format.bits != 8 && format.bits != 16) || (format.channels != 1 && format.channels != 2) ||
        format.rate < 8000 || format.rate > 192000 || bytes == 0 || bytes % format.frame_bytes()) {
        throw std::invalid_argument("Invalid PCM ring format or buffer size");
    }
    bytes_.resize(bytes, format.bits == 8 ? std::byte{128} : std::byte{0});
}

std::uint32_t PcmRing::size() const noexcept { return static_cast<std::uint32_t>(bytes_.size()); }

RingWindow PcmRing::split(std::uint32_t offset, std::uint32_t bytes) const {
    if (offset >= size() || bytes > size()) {
        throw std::out_of_range("Sound buffer lock is out of range");
    }
    const auto first = std::min(size() - offset, bytes);
    return {offset, first, bytes - first};
}

void PcmRing::write(RingWindow window, std::span<const std::byte> first, std::span<const std::byte> second) {
    if (window.offset >= size() || first.size() != window.first || second.size() != window.second ||
        first.size() > size() - window.offset || second.size() > window.offset) {
        throw std::out_of_range("Sound buffer unlock is out of range");
    }
    std::ranges::copy(first, bytes_.begin() + window.offset);
    std::ranges::copy(second, bytes_.begin());
}

void PcmRing::play(bool loop) noexcept {
    const auto end = std::uint64_t{size() / format.frame_bytes()} * output_rate;
    if (!playing() && render_phase_ >= end) {
        render_phase_ = played_phase_ = 0;
    }
    if (looping_ && !loop) {
        render_phase_ %= end;
    }
    looping_ = loop;
    rendering_ = true;
}

void PcmRing::stop() noexcept {
    submitted_.clear();
    const auto end = std::uint64_t{size() / format.frame_bytes()} * output_rate;
    render_phase_ = played_phase_ %= end;
    rendering_ = false;
    looping_ = false;
}

void PcmRing::seek(std::uint32_t bytes) {
    if (bytes >= size() || bytes % format.frame_bytes()) {
        throw std::out_of_range("Invalid sound buffer position");
    }
    submitted_.clear();
    render_phase_ = played_phase_ = std::uint64_t{bytes / format.frame_bytes()} * output_rate;
}

void PcmRing::retire(std::uint64_t played_frames) noexcept {
    while (!submitted_.empty()) {
        auto& part = submitted_.front();
        if (played_frames <= part.first) {
            return;
        }
        const auto consumed = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(played_frames - part.first, part.frames));
        played_phase_ = std::min(part.sequence_start + std::uint64_t{consumed} * part.frequency, part.sequence_end);
        if (consumed != part.frames) {
            // Drop the consumed prefix so an older playback estimate cannot rewind this packet.
            part.first += consumed;
            part.sequence_start = played_phase_;
            part.frames -= consumed;
            return;
        }
        submitted_.pop_front();
    }
}

void PcmRing::discard_unretired() noexcept {
    if (submitted_.empty()) { return; }
    render_phase_ = submitted_.front().sequence_start;
    // The guest can disable looping with earlier looped output still queued.
    if (!looping_) {
        const auto limit = std::uint64_t{size() / format.frame_bytes()} * output_rate;
        render_phase_ %= limit;
    }
    rendering_ = true;
    submitted_.clear();
}

PcmRing::RenderCheckpoint PcmRing::checkpoint_render() const noexcept {
    return {submitted_.size(), render_phase_, rendering_};
}

void PcmRing::restore_render(RenderCheckpoint checkpoint) noexcept {
    while (submitted_.size() > checkpoint.submitted) { submitted_.pop_back(); }
    render_phase_ = checkpoint.phase;
    rendering_ = checkpoint.rendering;
}

std::uint32_t PcmRing::mix(std::span<float> stereo, std::uint64_t first_output_frame) {
    if (!rendering_) {
        return 0;
    }
    const auto start = render_phase_;
    const auto frame_bytes = format.frame_bytes();
    const auto frames = size() / frame_bytes;
    const auto limit = std::uint64_t{frames} * output_rate;
    const auto left_gain = std::pow(10.0f, (volume - std::max(pan, 0)) / 2000.0f);
    const auto right_gain = std::pow(10.0f, (volume + std::min(pan, 0)) / 2000.0f);
    const auto right_offset = frame_bytes - format.bits / 8;
    std::uint32_t output = 0;
    for (; output < stereo.size() / 2 && (looping_ || render_phase_ < limit); ++output) {
        const auto frame = static_cast<std::uint32_t>(render_phase_ / output_rate % frames);
        const auto fraction = render_phase_ % output_rate;
        const auto* source = bytes_.data() + static_cast<std::size_t>(frame) * frame_bytes;
        auto left = read_sample(source, format.bits);
        auto right = read_sample(source + right_offset, format.bits);
        if (fraction && (frame + 1 < frames || looping_)) {
            const auto next_frame = (frame + 1) % frames;
            const auto* next = bytes_.data() + static_cast<std::size_t>(next_frame) * frame_bytes;
            const auto weight = static_cast<float>(fraction) / output_rate;
            left = std::lerp(left, read_sample(next, format.bits), weight);
            right = std::lerp(right, read_sample(next + right_offset, format.bits), weight);
        }
        stereo[2 * output] += left * left_gain;
        stereo[2 * output + 1] += right * right_gain;
        render_phase_ += frequency;
    }
    if (!looping_ && render_phase_ >= limit) {
        render_phase_ = limit;
        rendering_ = false;
    }
    if (output) {
        submitted_.push_back({first_output_frame, start, render_phase_, output, frequency});
    }
    return output;
}

std::uint32_t PcmRing::cursor(std::uint64_t sequence) const noexcept {
    const auto frame = sequence / output_rate % (size() / format.frame_bytes());
    return static_cast<std::uint32_t>(frame) * format.frame_bytes();
}

std::uint64_t PcmRing::played_bytes() const noexcept {
    return (played_phase_ / output_rate) * format.frame_bytes();
}

std::uint32_t PcmRing::play_cursor() const noexcept { return cursor(played_phase_); }
std::uint32_t PcmRing::write_cursor() const noexcept { return cursor(render_phase_); }

} // namespace pirates
