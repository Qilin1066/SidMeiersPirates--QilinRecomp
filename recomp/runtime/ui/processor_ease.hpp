// What a processor too slow for the pictures asked of it is spared without the player's doing: those above sixty a second,
// where the rate is the display's. Each picture between two of the game's steps costs it work, and where there wasn't the
// time for it the steps came late: a small computer with a fast screen stuttered, where sixty would have been smooth.
// Judged by the second: only where pictures are missed and the game's thread was at work all the while (card_ease.hpp has
// the graphics card's). Taken back once the work would long have fitted the whole rate; each time it has to be lowered
// after all, that takes longer.
#pragma once

#include <algorithm>
#include <cstdint>

namespace qilin::ui {

class ProcessorEase {
public:
    // A second of `pictures` shown in `ms`, `cpu_ms` of which the game's thread worked, where `target` a second were asked
    // for and `wish` would be without what is spared here. True: what is spared has changed.
    bool second(uint32_t pictures, double ms, double cpu_ms, double target, double wish) {
        if (!pictures || ms <= 0 || wish <= 60) return false;
        if (settling_) return --settling_, false;
        const bool late = target > 0 && double(pictures) * 1000 < 0.9 * target * ms;
        if (sixty_) {
            roomy_ = !late && cpu_ms * wish < 650.0 * double(pictures) ? roomy_ + 1 : 0;
            if (roomy_ < long_) return false;
            long_ = std::min(long_ * 4, kLongest);
        } else {
            slow_ = late && target > 60 && cpu_ms > 0.9 * ms ? slow_ + 1 : 0;
            if (slow_ < kSlow) return false;
        }
        sixty_ = !sixty_, slow_ = roomy_ = 0, settling_ = 2;
        return true;
    }
    void restart() { *this = {}; }
    bool sixty() const { return sixty_; }

private:
    static constexpr uint32_t kSlow = 5, kRoomy = 30, kLongest = 1920;  // seconds in a row
    bool sixty_ = false;
    uint32_t slow_ = 0, roomy_ = 0, long_ = kRoomy, settling_ = 0;
};

}  // namespace qilin::ui
