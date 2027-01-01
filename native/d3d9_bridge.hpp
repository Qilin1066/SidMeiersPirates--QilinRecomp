#pragma once

#include "d3d9_guest.hpp"
#include "win32_d3d9.hpp"

namespace pirates::d3d9 {

// A bridge over make_guest_engine, ready for Win32ThunkOptions.
[[nodiscard]] std::shared_ptr<Win32D3d9> make_guest_d3d9(std::uint32_t arena_address, std::uint32_t arena_size,
                                                         std::shared_ptr<Renderer> renderer, GuestConfig config);

} // namespace pirates::d3d9
