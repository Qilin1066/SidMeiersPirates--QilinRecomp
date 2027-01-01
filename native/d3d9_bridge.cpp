#include "d3d9_bridge.hpp"

namespace pirates::d3d9 {

std::shared_ptr<Win32D3d9> make_guest_d3d9(std::uint32_t arena_address, std::uint32_t arena_size,
                                           std::shared_ptr<Renderer> renderer, GuestConfig config) {
    return std::make_shared<Win32D3d9>(
        make_guest_engine(arena_address, arena_size, std::move(renderer), std::move(config)));
}

} // namespace pirates::d3d9
