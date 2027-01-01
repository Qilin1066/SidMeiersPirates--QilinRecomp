#pragma once

#include <cstdint>

namespace pirates {

struct HostWindowMessage {
    std::uint32_t message;
    std::uint32_t wparam;
    std::int32_t lparam;
    std::uint32_t time;
    std::int32_t screen_x;
    std::int32_t screen_y;
};

} // namespace pirates
