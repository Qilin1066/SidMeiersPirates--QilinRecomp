// Where the signs over the game go (the clock, the counter, the notices, what a captain's help says): each where it
// belongs, but not on top of one that is there already.
#pragma once

#include <algorithm>
#include <cstddef>
#include <vector>

namespace qilin::ui {

class SignPlaces {
public:
    struct Box {
        float x = 0, y = 0, wide = 0, high = 0;
        bool operator==(const Box&) const = default;
    };
    // A new picture, of a room that high from `top` on.
    void begin(float top, float height) { top_ = top, foot_ = top + height, boxes_.clear(); }
    // How far down (up: below 0) `box` has to go to be clear of the others, tried upwards or downwards first; where there
    // is no room for it either way, it stays. It counts for those that come after it.
    float add(Box box, bool upwards) {
        if (box.wide <= 0 || box.high <= 0) return 0;
        float moved = 0;
        for (const bool up : {upwards, !upwards})
            if (const float y = clear(box, up); y >= top_ && y + box.high <= foot_) {
                moved = y - box.y;
                break;
            }
        box.y += moved;
        boxes_.push_back(box);
        return moved;
    }

private:
    static constexpr float kApart = 4;
    float clear(Box box, bool up) const {
        for (size_t tries = 0; tries <= boxes_.size(); ++tries) {
            const auto hit = std::ranges::find_if(boxes_, [&](const Box& b) { return box.x < b.x + b.wide && b.x < box.x + box.wide && box.y < b.y + b.high && b.y < box.y + box.high; });
            if (hit == boxes_.end()) break;
            box.y = up ? hit->y - box.high - kApart : hit->y + hit->high + kApart;
        }
        return box.y;
    }
    float top_ = 0, foot_ = 0;
    std::vector<Box> boxes_;
};

}  // namespace qilin::ui
