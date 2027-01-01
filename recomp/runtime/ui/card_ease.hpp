// What a graphics card too slow for what it is asked is spared without the player's doing: first the pictures above sixty
// a second, where the rate is the display's, then a multiple of the render resolution at a time, where that is
// automatic. A rate or a resolution the player chose stays. Judged by the second: only where pictures are missed and the
// card was busy all the while, so never for a slow processor. A rate lowered is raised again once the card's work for a
// picture has long fitted the whole rate with much to spare, and a resolution once the larger one's would; each time it
// has to be lowered after all, that takes longer.
#pragma once

#include <algorithm>
#include <cstdint>

namespace qilin::ui {

class CardEase {
public:
    struct Asked {
        double target = 0;     // pictures a second; 0: as many as there can be, and nothing is missed
        double wish = 0;       // the same before anything was spared
        bool rate = false;     // the rate may be lowered to 60
        uint32_t lines = 1;    // the multiple of the game's lines drawn now, of which
        bool size = false;     // some may be taken
    };

    struct Second {
        uint32_t pictures = 0;
        double ms = 0, card_ms = 0, showing_ms = 0;
    };

    // A picture shown `ms` after the last, the card's work for it `card_ms`, of it `showing_ms` for what comes after the
    // game's own drawing. True: what is spared has changed.
    bool picture(double ms, double card_ms, const Asked& asked, double showing_ms = 0) {
        if (ms > kPause) return now_ = {}, false;  // (a page loading, the menu)
        ++now_.pictures, now_.ms += ms, now_.card_ms += card_ms, now_.showing_ms += showing_ms;
        if (now_.ms < 1000) return false;
        const Second s = judged_ = now_;
        now_ = {};
        if (settling_) return --settling_, false;
        const bool late = asked.target > 0 && double(s.pictures) * 1000 < 0.9 * asked.target * s.ms;
        // The last thing spared comes back first: a multiple of the resolution, whose work goes by its area, then the rate.
        const bool larger = less_ && asked.size && asked.lines;
        const double area = larger ? double(asked.lines + 1) * (asked.lines + 1) / (double(asked.lines) * asked.lines) : 1.0;
        const double rate = larger ? asked.target : asked.wish;
        const bool roomy = (larger || (sixty_ && !less_ && asked.wish > 60)) && !late && rate > 0 &&
                           s.card_ms * area * rate < 500.0 * double(s.pictures);
        roomy_ = roomy ? roomy_ + 1 : 0;
        if (roomy_ >= long_) {
            roomy_ = 0, settling_ = 2;
            if (larger) --less_;
            else sixty_ = false;
            long_ = std::min(long_ * 4, kLongest);
            return true;
        }
        slow_ = late && s.card_ms > 0.85 * s.ms ? slow_ + 1 : 0;
        if (slow_ < kSlow) return false;
        slow_ = 0;
        if (asked.rate && !sixty_ && asked.target > 60) sixty_ = true;
        else if (asked.size && asked.lines > 1) ++less_;
        else return false;
        settling_ = 2;
        return true;
    }
    void restart() { *this = {}; }
    // The card failed twice in a short while: both, where the player left them to the computer, and for long.
    void spare(bool size) {
        *this = {};
        sixty_ = true, less_ = size ? 1 : 0, long_ = kLongest, settling_ = 2;
    }

    bool sixty() const { return sixty_; }
    uint32_t less() const { return less_; }  // multiples taken off the automatic resolution
    const Second& judged() const { return judged_; }  // the last whole second

private:
    static constexpr double kPause = 500;
    static constexpr uint32_t kSlow = 5, kRoomy = 15, kLongest = 960;  // seconds in a row
    Second now_, judged_;
    uint32_t slow_ = 0, roomy_ = 0, long_ = kRoomy, settling_ = 0, less_ = 0;
    bool sixty_ = false;
};

}  // namespace qilin::ui
