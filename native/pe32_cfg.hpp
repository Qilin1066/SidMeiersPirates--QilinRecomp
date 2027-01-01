#pragma once

#include "pe32_analysis_image.hpp"

#include <nlohmann/json_fwd.hpp>

namespace pirates {

struct Pe32JumpTableOverride {
    std::uint32_t site_rva;
    std::vector<std::uint32_t> targets;
};

[[nodiscard]] nlohmann::json analyze_pe32(const Pe32AnalysisImage& image,
                                         std::span<const std::uint32_t> extra_roots = {},
                                         std::span<const Pe32JumpTableOverride> jump_overrides = {});

} // namespace pirates
