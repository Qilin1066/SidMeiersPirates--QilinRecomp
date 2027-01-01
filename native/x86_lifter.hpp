#pragma once

#include "pe32_analysis_image.hpp"
#include "x86_call_abi.hpp"

#include <nlohmann/json_fwd.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace pirates {

// Emits a self-contained declaration header for the selected CFG and x86 runtime.
void lift_pe32(const Pe32AnalysisImage& image, const nlohmann::json& cfg, std::ostream& output,
               std::optional<std::uint32_t> root = {});

struct LiftOverride {
    std::uint32_t rva;
    std::uint16_t stack_bytes;
    std::uint32_t eax;
    std::filesystem::path body{};
};

struct LiftFunctionAbi {
    std::uint32_t rva;
    x86::CallSignature signature;
};

struct LiftShard {
    std::string filename;
    std::string contents;
    std::filesystem::path replacement_body{};
};

// Emits bounded helpers and routing sources. blocks_per_shard can lower the helper cap.
[[nodiscard]] std::vector<LiftShard> lift_pe32_shards(const Pe32AnalysisImage& image, const nlohmann::json& cfg,
                                                   std::optional<std::uint32_t> root, std::size_t blocks_per_shard,
                                                   std::span<const LiftOverride> overrides = {},
                                                   std::span<const LiftFunctionAbi> abi = {},
                                                   std::span<const std::uint32_t> startup_entries = {});

} // namespace pirates
