// The rate an Android phone's or tablet's screen is asked to refresh at (GameActivity.java's askFrameRate): that of the
// pictures shown. Left to itself a 90 Hz screen shows 60 pictures a second unevenly, one for a refresh and the next for two,
// and one at 120 Hz refreshes twice for each. Nothing elsewhere.
#pragma once

#include <atomic>

#include "phone.hpp"

namespace qilin::platform {

// `rate`: whole pictures a second; 0, no wish (the system's own choice). Any thread, as often as wanted: only a change is told.
inline void ask_picture_rate([[maybe_unused]] int rate) {
#if defined(__ANDROID__)
    static std::atomic<int> told{0};
    if (rate != told.load(std::memory_order_relaxed) && phone::say(phone::Say::PictureRate, rate)) told.store(rate, std::memory_order_relaxed);
#endif
}

}  // namespace qilin::platform
