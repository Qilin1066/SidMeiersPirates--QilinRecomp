#pragma once

#include <cstdint>
#include <optional>

namespace pirates::smoke {

// Values are supplied by the guest graphics caller and survive queued presentation.
struct GuestDrawLabel {
    std::optional<std::uint32_t> eip{};
    std::optional<std::uint64_t> draw_id{};
    std::optional<std::uint64_t> state_key{};
};

} // namespace pirates::smoke
