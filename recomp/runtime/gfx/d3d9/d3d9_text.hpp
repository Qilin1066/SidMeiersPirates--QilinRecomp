#pragma once

#include "strf.hpp"

#include <concepts>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>

// Messages from a pattern whose every "{}" is the next value. std::format would raise the oldest macOS supported.
namespace pirates::d3d9 {
namespace detail {

template<class Value>
std::string piece(const Value& value) {
    if constexpr (std::convertible_to<const Value&, std::string_view>) {
        return std::string(std::string_view(value));
    } else if constexpr (std::same_as<Value, bool>) {
        return value ? "true" : "false";
    } else if constexpr (std::floating_point<Value>) {
        return qilin::strf("%g", static_cast<double>(value));
    } else if constexpr (std::is_enum_v<Value>) {
        return std::to_string(static_cast<std::underlying_type_t<Value>>(value));
    } else {
        return std::to_string(value);
    }
}

} // namespace detail

template<class... Values>
[[nodiscard]] std::string text(std::string_view pattern, const Values&... values) {
    std::string result;
    const auto upto = [&] {
        const auto at = pattern.find("{}");
        result += pattern.substr(0, at);
        pattern.remove_prefix(at == std::string_view::npos ? pattern.size() : at + 2);
    };
    ((upto(), result += detail::piece(values)), ...);
    result += pattern;
    return result;
}
[[nodiscard]] inline std::string hex(std::uint32_t value) { return qilin::strf("0x%x", static_cast<unsigned>(value)); }

} // namespace pirates::d3d9
