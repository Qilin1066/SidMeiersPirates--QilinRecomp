// The photo mode's camera, as the player has turned it from where the game's stands (host/photo.hpp, menu_photo.inc).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace qilin::ui {

struct PhotoSight {
    static constexpr float kMostTurn = 60, kMostTilt = 50, kMostWay = 0.9f, kLeastZoom = 0.6f, kMostZoom = 6;
    float turn = 0, tilt = 0, lean = 0;         // degrees: to the right, up, and over to the right
    float zoom = 1;
    float across = 0, up = 0, ahead = 0;        // moved by so much of the way to what is seen
    bool around = false;                        // it turns around what is in the middle, not where it stands
    bool signs = false;                         // the game's own 2D stays
    uint32_t parts = 1, part_x = 0, part_y = 0;  // one of parts x parts pieces that make the picture, for a poster
    bool operator==(const PhotoSight&) const = default;

    void keep_within() {
        turn = std::clamp(turn, -kMostTurn, kMostTurn), tilt = std::clamp(tilt, -kMostTilt, kMostTilt);
        lean = std::clamp(lean, -180.0f, 180.0f), zoom = std::clamp(zoom, kLeastZoom, kMostZoom);
        for (float* const way : {&across, &up, &ahead}) *way = std::clamp(*way, -kMostWay, kMostWay);
    }
    // Moved as it looks now: to its right, up and ahead.
    void move(float right, float higher, float on) {
        if (!around) {
            const float a = turn * 3.14159265f / 180;
            const float r = right * std::cos(a) + on * std::sin(a), o = on * std::cos(a) - right * std::sin(a);
            right = r, on = o;
        }
        across += right, up += higher, ahead += on;
        keep_within();
    }
};

}  // namespace qilin::ui
