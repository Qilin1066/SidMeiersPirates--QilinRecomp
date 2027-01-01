// The picture's settings found by trying them: the best first, each for some seconds of the game as it is played, until
// one leaves the graphics card room at the frame rate asked for (quick_choice.hpp's three).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "quick_choice.hpp"

namespace qilin::ui {

class AutoChoice {
public:
    static constexpr std::array<platform::Quality, 3> kTried{platform::Quality::Best, platform::Quality::Balanced, platform::Quality::Light};
    enum class Now : uint8_t { Goes, Next, Done };  // Next: quality() has changed, and is to be used from here on

    void begin() { *this = {}, running_ = true; }
    void stop() { running_ = false; }
    bool running() const { return running_; }
    platform::Quality quality() const { return kTried[at_]; }
    double load() const { return load_; }  // the card's work for the pictures asked for, as a part of its time

    // A picture shown `ms` after the last, the card's work for it `card_ms`, of `target` a second (0: as many as there can be).
    Now picture(double ms, double card_ms, double target) {
        if (!running_ || ms > 500) return Now::Goes;  // (a page loading, the menu)
        ++pictures_, ms_ += ms, card_ms_ += card_ms;
        if (!settled_) {  // (images are made again and programs compiled for what was just chosen)
            if (ms_ < 1500) return Now::Goes;
            settled_ = true, pictures_ = 0, ms_ = card_ms_ = 0;
            return Now::Goes;
        }
        if (ms_ < 2500 || pictures_ < 20) return Now::Goes;
        const double wanted = target > 0 ? target : 60;
        load_ = card_ms_ / pictures_ * wanted / 1000;
        // (A card that doesn't tell its time is judged by the pictures alone. One that does, and is idle, isn't what is slow.)
        const bool fits = card_ms_ > 0 ? load_ < 0.75 : pictures_ * 1000.0 > 0.9 * wanted * ms_;
        if (fits || at_ + 1 == kTried.size()) return running_ = false, Now::Done;
        ++at_, settled_ = false, pictures_ = 0, ms_ = card_ms_ = 0;
        return Now::Next;
    }

private:
    size_t at_ = 0;
    uint32_t pictures_ = 0;
    double ms_ = 0, card_ms_ = 0, load_ = 0;
    bool running_ = false, settled_ = false;
};

}  // namespace qilin::ui
