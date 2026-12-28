#pragma once

#include "x86_lift_runtime.hpp"

namespace pirates::recomp {

// Interprets one supported instruction from the executable range beginning at EIP.
// Unsupported or incomplete instructions leave guest state untouched.
[[nodiscard]] bool interpret_modified_code(x86::GuestContext& ctx, std::span<const std::byte> code);

} // namespace pirates::recomp
