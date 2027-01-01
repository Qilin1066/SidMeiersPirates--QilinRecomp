#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace pirates {

struct Pe32AnalysisSection {
    std::string name;
    std::uint32_t rva;
    std::span<const std::byte> bytes;
    bool executable;
    std::uint32_t virtual_size;
    bool writable;
};

struct Pe32AnalysisExport {
    std::uint32_t rva;
    std::string name;
};

struct Pe32AnalysisImport {
    std::uint32_t iat_rva;
    std::string module;
    std::string symbol;
    std::optional<std::uint16_t> ordinal;
};

struct Pe32AnalysisTls {
    std::uint32_t index_rva;
    std::uint32_t initial_rva;
    std::uint32_t initial_size;
    std::uint32_t zero_fill;
    std::uint32_t alignment;
    std::vector<std::uint32_t> callbacks;
};

class Pe32AnalysisImage {
public:
    // Views refer to the original file. Keep the backing bytes alive for the analysis.
    explicit Pe32AnalysisImage(std::span<const std::byte> file);

    std::uint32_t image_base{};
    std::uint32_t entry_rva{};
    std::uint32_t image_size{};
    bool is_dll{};
    std::uint32_t resource_rva{};
    std::uint32_t resource_size{};
    std::optional<Pe32AnalysisTls> static_tls;
    std::vector<Pe32AnalysisSection> sections;
    std::vector<Pe32AnalysisExport> exports;
    std::vector<Pe32AnalysisImport> imports;

    [[nodiscard]] std::span<const std::byte> bytes_at(std::uint32_t rva) const noexcept;

private:
    std::span<const std::byte> headers_;
};

} // namespace pirates
