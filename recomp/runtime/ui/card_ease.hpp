// What a graphics card too slow for what it is asked is spared without the player's doing: first the pictures above sixty
// a second, where the rate is the display's, then a multiple of the render resolution at a time, where that is
// automatic. A rate or a resolution the player chose stays. Judged by the second: only where pictures are missed and the
// card was busy all the while, so never for a slow processor.
#pragma once

#include <cstdint>

namespace qilin::ui {

class CardEase {
public:
    struct Asked {
        double target = 0;     // pictures a second; 0: as many as there can be, and nothing is missed
        bool rate = false;     // the rate may be lowered to 60
        uint32_t lines = 1;    // the multiple of the game's lines drawn now, of which
        bool size = false;     // some may be taken
    };

    // A picture shown `ms` after the last, the card's work for it `card_ms`. True: something is spared from now on that wasn't.
    bool picture(double ms, double card_ms, const Asked& asked) {
        if (ms > kPause) return now_ = {}, false;  // (a page loading, the menu)
        ++now_.pictures, now_.ms += ms, now_.card_ms += card_ms;
        if (now_.ms < 1000) return false;
        const Second s = now_;
        now_ = {};
        if (settling_) return --settling_, false;
        const bool late = asked.target > 0 && double(s.pictures) * 1000 < 0.9 * asked.target * s.ms;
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

    bool sixty() const { return sixty_; }
    uint32_t less() const { return less_; }  // multiples taken off the automatic resolution

private:
    static constexpr double kPause = 500;
    static constexpr uint32_t kSlow = 5;  // seconds in a row
    struct Second {
        uint32_t pictures = 0;
        double ms = 0, card_ms = 0;
    } now_;
    uint32_t slow_ = 0, settling_ = 0, less_ = 0;
    bool sixty_ = false;
};

}  // namespace qilin::ui
