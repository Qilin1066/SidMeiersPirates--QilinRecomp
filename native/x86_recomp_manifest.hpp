#pragma once

#include "pe32_cfg.hpp"
#include "x86_lifter.hpp"

#include <filesystem>
#include <map>
#include <string_view>

namespace pirates::recomp {

struct BytePatch {
    std::uint32_t rva;
    std::vector<std::byte> bytes;
};

struct LiftMap {
    std::string entry;
    std::map<std::string, std::uint32_t, std::less<>> symbols;
    std::vector<LiftOverride> overrides;
    std::vector<LiftFunctionAbi> functions;
    std::vector<std::uint32_t> roots;
    std::vector<std::uint32_t> seh_handlers;
    std::vector<BytePatch> patches;
    std::vector<Pe32JumpTableOverride> jump_tables;
};

void require_code(const Pe32AnalysisImage& image, std::uint32_t rva);
[[nodiscard]] LiftMap read_map(const std::filesystem::path& path, const Pe32AnalysisImage& image);

// image must describe the same backing allocation as file. Validate the entire patch set before writing.
void apply_byte_patches(std::span<std::byte> file, const Pe32AnalysisImage& image,
                        std::span<const BytePatch> patches);

} // namespace pirates::recomp
