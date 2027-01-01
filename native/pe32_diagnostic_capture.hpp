#pragma once

#include "win32_d3d9.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace pirates {

// Encodes opaque RGB from tightly packed, top-down BGRA rows.
[[nodiscard]] std::vector<std::byte> encode_png(std::uint32_t width, std::uint32_t height,
                                                std::span<const std::byte> bgra);

struct DiagnosticCaptureOptions {
    std::filesystem::path directory;
    std::uint64_t every = 1;
    std::uint64_t limit = 1000;
};

// Writes selected presented frames to a directory outside the guest's data.
class DiagnosticCapture {
public:
    struct Entry {
        std::filesystem::path file;
        std::uint64_t hash{}; // FNV-1a 64 of the BGRA pixels.
    };

    DiagnosticCapture(DiagnosticCaptureOptions options, const std::filesystem::path& data_directory);

    // Frames count from one. The first frame and every later interval are written until the limit.
    [[nodiscard]] std::optional<Entry> frame(std::uint64_t number, const Win32D3d9Frame& frame);
    [[nodiscard]] std::uint64_t captured() const noexcept { return captured_; }

private:
    DiagnosticCaptureOptions options_;
    std::uint64_t captured_{};
};

} // namespace pirates
