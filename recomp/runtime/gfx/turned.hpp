// A picture drawn a quarter turn or more round, for a phone whose screen is built upright and held on its side: turned by
// the game, whose last pass writes every pixel anyway, it goes to the screen as it is. Left to the system, each picture is
// read and written once more by the graphics card, for which a phone gets hotter and the battery pays.
#pragma once

#include <cstdint>

#include "volk.h"

namespace qilin::gfx {

// Quarter turns clockwise the surface's transform asks for; -1: none of those (mirrored, or the system's affair).
constexpr int quarter_turns(VkSurfaceTransformFlagBitsKHR transform) {
    switch (transform) {
        case VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR: return 0;
        case VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR: return 1;
        case VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR: return 2;
        case VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR: return 3;
        default: return -1;
    }
}

constexpr VkExtent2D turned_extent(VkExtent2D upright, int turns) { return turns & 1 ? VkExtent2D{upright.height, upright.width} : upright; }

// Where a rectangle of a picture as large as `upright` is once that is turned.
constexpr VkRect2D turned_rect(VkRect2D r, VkExtent2D upright, int turns) {
    for (int k = 0; k < turns; ++k) {
        r = {{int32_t(upright.height) - r.offset.y - int32_t(r.extent.height), r.offset.x}, {r.extent.height, r.extent.width}};
        upright = {upright.height, upright.width};
    }
    return r;
}

// Of the turned picture's place (x, y), 0 to 1 (or beyond: a triangle's corner), the upright one's.
struct Place {
    float x = 0, y = 0;
};
constexpr Place upright_place(Place p, int turns) {
    for (int k = 0; k < turns; ++k) p = {p.y, 1 - p.x};
    return p;
}

}  // namespace qilin::gfx
