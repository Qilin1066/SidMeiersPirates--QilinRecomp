#include "pe32_diagnostic_capture.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
#include <format>
#include <fstream>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace pirates {
namespace {

namespace fs = std::filesystem;

void append_be32(std::vector<std::byte>& output, std::uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8) { output.push_back(static_cast<std::byte>(value >> shift)); }
}

std::uint32_t crc32(std::span<const std::byte> bytes) {
    static const auto table = [] {
        std::array<std::uint32_t, 256> result{};
        for (std::uint32_t index = 0; index < result.size(); ++index) {
            auto value = index;
            for (int bit = 0; bit < 8; ++bit) { value = (value >> 1) ^ (value & 1 ? 0xedb88320u : 0u); }
            result[index] = value;
        }
        return result;
    }();
    auto crc = ~0u;
    for (const auto byte : bytes) { crc = table[(crc ^ std::to_integer<std::uint32_t>(byte)) & 0xffu] ^ (crc >> 8); }
    return ~crc;
}

std::uint32_t adler32(std::span<const std::byte> bytes) {
    std::uint32_t low = 1, high = 0;
    for (const auto byte : bytes) {
        low = (low + std::to_integer<std::uint32_t>(byte)) % 65521;
        high = (high + low) % 65521;
    }
    return (high << 16) | low;
}

void append_chunk(std::vector<std::byte>& output, std::string_view type, std::span<const std::byte> data) {
    append_be32(output, static_cast<std::uint32_t>(data.size()));
    const auto begin = output.size();
    for (const auto character : type) { output.push_back(static_cast<std::byte>(character)); }
    output.insert(output.end(), data.begin(), data.end());
    append_be32(output, crc32(std::span(output).subspan(begin)));
}

// One fixed-Huffman deflate block with greedy matches against the last position of each hashed triple.
class Deflate {
public:
    explicit Deflate(std::vector<std::byte>& output) : output_(output) {}

    void write(std::span<const std::byte> input) {
        constexpr std::size_t window = 32768, minimum = 3, maximum = 258;
        bits(3, 3); // Final block, fixed codes.
        std::vector<std::size_t> heads(1 << 15, SIZE_MAX);
        for (std::size_t position = 0; position < input.size();) {
            std::size_t length = 0, distance = 0;
            if (input.size() - position >= minimum) {
                auto& head = heads[hash(input, position)];
                if (head != SIZE_MAX && position - head <= window) {
                    const auto limit = std::min(maximum, input.size() - position);
                    while (length < limit && input[head + length] == input[position + length]) { ++length; }
                    distance = position - head;
                }
                head = position;
            }
            if (length < minimum) {
                literal(std::to_integer<std::uint32_t>(input[position++]));
                continue;
            }
            match(static_cast<std::uint32_t>(length), static_cast<std::uint32_t>(distance));
            position += length;
        }
        literal(256);
        if (used_) { output_.push_back(static_cast<std::byte>(buffer_)); }
    }

private:
    static std::size_t hash(std::span<const std::byte> input, std::size_t at) {
        const auto byte = [&](std::size_t offset) { return std::to_integer<std::uint32_t>(input[at + offset]); };
        const auto value = byte(0) | (byte(1) << 8) | (byte(2) << 16);
        return (value * 2654435761u) >> 17;
    }

    void bits(std::uint32_t value, unsigned count) {
        buffer_ |= std::uint64_t{value} << used_;
        for (used_ += count; used_ >= 8; used_ -= 8, buffer_ >>= 8) {
            output_.push_back(static_cast<std::byte>(buffer_));
        }
    }

    // Huffman codes are packed from their most significant bit.
    void code(std::uint32_t value, unsigned count) {
        std::uint32_t reversed = 0;
        for (unsigned bit = 0; bit < count; ++bit) { reversed |= ((value >> bit) & 1u) << (count - 1 - bit); }
        bits(reversed, count);
    }

    void literal(std::uint32_t symbol) {
        if (symbol < 144) { code(0x30 + symbol, 8); }
        else if (symbol < 256) { code(0x190 + symbol - 144, 9); }
        else if (symbol < 280) { code(symbol - 256, 7); }
        else { code(0xc0 + symbol - 280, 8); }
    }

    void match(std::uint32_t length, std::uint32_t distance) {
        if (length == 258) {
            literal(285);
        } else {
            const auto value = length - 3;
            const auto extra = value < 8 ? 0u : static_cast<unsigned>(std::bit_width(value)) - 3;
            literal(257 + 4 * extra + (value >> extra));
            bits(value & ((1u << extra) - 1), extra);
        }
        const auto value = distance - 1;
        const auto extra = value < 4 ? 0u : static_cast<unsigned>(std::bit_width(value)) - 2;
        code(2 * extra + (value >> extra), 5);
        bits(value & ((1u << extra) - 1), extra);
    }

    std::vector<std::byte>& output_;
    std::uint64_t buffer_{};
    unsigned used_{};
};

} // namespace

std::vector<std::byte> encode_png(std::uint32_t width, std::uint32_t height, std::span<const std::byte> bgra) {
    constexpr std::uint32_t channels = 3;
    if (!width || !height || width > 16384 || height > 16384 || bgra.size() != std::size_t{width} * height * 4) {
        throw std::invalid_argument("PNG input does not match its dimensions");
    }
    const auto stride = std::size_t{width} * channels;
    std::vector<std::byte> rows;
    rows.reserve((stride + 1) * height);
    std::vector<std::byte> above(stride), current(stride);
    for (std::uint32_t y = 0; y < height; ++y) {
        const auto source = bgra.subspan(std::size_t{y} * width * 4, std::size_t{width} * 4);
        for (std::size_t x = 0; x < width; ++x) {
            for (std::size_t channel = 0; channel < channels; ++channel) {
                current[x * channels + channel] = source[x * 4 + 2 - channel];
            }
        }
        rows.push_back(std::byte{2}); // Up filter.
        for (std::size_t index = 0; index < stride; ++index) {
            rows.push_back(static_cast<std::byte>(std::to_integer<unsigned>(current[index]) -
                                                  std::to_integer<unsigned>(above[index])));
        }
        std::swap(above, current);
    }

    std::vector<std::byte> output;
    for (const auto value : {0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a}) {
        output.push_back(static_cast<std::byte>(value));
    }
    std::vector<std::byte> header;
    append_be32(header, width);
    append_be32(header, height);
    for (const auto value : {8, 2, 0, 0, 0}) { header.push_back(static_cast<std::byte>(value)); } // 8-bit RGB.
    append_chunk(output, "IHDR", header);
    std::vector<std::byte> data{std::byte{0x78}, std::byte{0x01}};
    Deflate(data).write(rows);
    append_be32(data, adler32(rows));
    append_chunk(output, "IDAT", data);
    append_chunk(output, "IEND", {});
    return output;
}

DiagnosticCapture::DiagnosticCapture(DiagnosticCaptureOptions options, const fs::path& data_directory)
    : options_(std::move(options)) {
    const auto data = fs::canonical(data_directory);
    // Resolve links in the existing part of the path before anything is created.
    options_.directory = fs::weakly_canonical(fs::absolute(options_.directory));
    for (auto path = options_.directory;; path = path.parent_path()) {
        if (fs::exists(path) && fs::equivalent(path, data)) {
            throw std::invalid_argument("The capture directory must be outside the guest data directory");
        }
        if (path == path.parent_path()) { break; }
    }
    fs::create_directories(options_.directory);
}

std::optional<DiagnosticCapture::Entry> DiagnosticCapture::frame(std::uint64_t number, const Win32D3d9Frame& frame) {
    if (captured_ == options_.limit || (number - 1) % options_.every) { return std::nullopt; }
    const std::span<const std::byte> pixels(frame.bgra);
    Entry entry{options_.directory / std::format("frame-{:06}.png", number), 0xcbf29ce484222325u};
    for (const auto byte : pixels) {
        entry.hash = (entry.hash ^ std::to_integer<std::uint64_t>(byte)) * 0x100000001b3u;
    }
    const auto png = encode_png(frame.width, frame.height, pixels);
    std::ofstream stream(entry.file, std::ios::binary | std::ios::trunc);
    stream.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
    stream.close();
    if (!stream) { throw std::runtime_error("Could not write captured frame " + entry.file.string()); }
    ++captured_;
    return entry;
}

} // namespace pirates
