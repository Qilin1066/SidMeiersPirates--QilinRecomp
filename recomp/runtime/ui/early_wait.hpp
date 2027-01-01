// Whether the wait for the screen comes before the game's next turn and not after it. With vsync a frame waits for the one
// before it to be shown; waited for first, the game reads the player's input a whole refresh later, and what the player
// does is on the screen a refresh sooner. Only where a turn and the card's work for it fit one refresh with room to spare:
// side by side they may take a refresh each, one after the other they may not.
#pragma once

#include <algorithm>

namespace qilin::ui {

class EarlyWait {
public:
    // A turn of the game's took `turn_ms`, and the graphics card `card_ms` for the frame it made.
    void turn(double turn_ms, double card_ms) {
        const double now = std::max(turn_ms, 0.0) + std::max(card_ms, 0.0);
        most_ = std::max(now, most_ + (now - most_) / 64);  // (one long turn counts for a second)
        seen_ = std::min(seen_ + 1, kSeen);
    }
    bool fits(double refresh_ms) {
        fits_ = seen_ >= kSeen && refresh_ms > 0 && most_ < refresh_ms * (fits_ ? 0.65 : 0.5);
        return fits_;
    }
    void restart() { *this = {}; }

private:
    static constexpr int kSeen = 30;
    double most_ = 0;
    int seen_ = 0;
    bool fits_ = false;
};

}  // namespace qilin::ui
