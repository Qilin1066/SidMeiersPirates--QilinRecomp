// When the pictures between two steps of the game are due, and how far between each is (between.hpp).
//
// What is shown trails the game by as long as a step takes, and no more: the step before is shown as the last one is
// finished, and the last one when the next should be. Steps that come unevenly are followed by their own times.
#pragma once

#include <algorithm>
#include <chrono>

#include "clock.hpp"

namespace qilin::host {

class BetweenClock {
public:
    using Time = clock::Clock::time_point;
    using Span = clock::Clock::duration;

    // Pictures a second; below 0 as many as can be.
    void set_rate(float rate) {
        period_ = std::chrono::duration_cast<Span>(std::chrono::duration<double>(1.0 / double(rate > 0 ? rate : kMost)));
    }
    void reset() { steps_ = 0, next_ = {}; }

    // A step is finished at `over`; `taken`: when the game took its time.
    void step(Time taken, Time over) {
        if (steps_ && taken <= last_) taken = std::max(last_ + std::chrono::milliseconds(1), over);
        if (steps_) {
            // Shown from now until the next is finished: as late as the slowest of late, closer again bit by bit.
            const Span needed = over - last_;
            lag_ = steps_ == 1 ? needed : std::max(needed, lag_ - (lag_ - needed) / 16);
            before_ = last_;
        }
        last_ = taken;
        steps_ = std::min(steps_ + 1, 2);
        if (next_ == Time{} || next_ + period_ < over) next_ = over;
    }
    // Of the way from the step before to the last one. A step done sooner than those before it is there before its time:
    // what is shown goes on evenly, a little back on the same way, and doesn't stand until then.
    float at(Time now) const {
        if (steps_ < 2) return 1;
        const double whole = std::chrono::duration<double>(last_ - before_).count();
        return float(std::clamp(std::chrono::duration<double>(now - lag_ - before_).count() / whole, double(-kBack), 1.0));
    }
    static constexpr float kBack = 0.3f;
    Time due() const { return next_; }
    // The moment a picture begun now is to show: the one it was due at, where that is less than a picture's time ago. The
    // screen shows them evenly, however late the computer comes round to each; what moves has to be as even.
    Time moment(Time now) const { return now > next_ && now - next_ < period_ ? next_ : now; }
    void drawn(Time now) {
        next_ += period_;
        // Behind: what is missed isn't made up for, least of all by the same picture at once again. The next one is due in
        // step with those before, half a picture's time from now or later.
        if (next_ < now) next_ += ((now + period_ / 2 - next_) / period_ + 1) * period_;
    }

private:
    static constexpr float kMost = 500;
    Span period_ = std::chrono::milliseconds(16), lag_{};
    Time before_{}, last_{}, next_{};
    int steps_ = 0;
};

}  // namespace qilin::host
