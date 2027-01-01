// What a phone, a tablet or a computer without a fan is spared while it is too hot (power_saving.hpp says when): at sixty
// pictures a second, all that was lowered before, most of them went on as they were, until the system slowed them down and
// the game stuttered. Step by step, each only if the last didn't help: sixty pictures a second at most; a render resolution
// one lower, where that is automatic; thirty. All of it goes as soon as it has cooled down. Pure arithmetic, tested.
#pragma once

#include <cstdint>

namespace qilin::platform {

class Cooling {
public:
    static constexpr uint64_t kStep = 45'000;  // ms until a step that didn't help is followed by the next
    static constexpr int kMost = 3;

    // Asked every few seconds: the steps taken, 0 (none) to 3. `critical`: the system is about to do worse.
    int step(uint64_t now, bool hot, bool critical) {
        if (!hot) return step_ = 0;
        if (!step_) step_ = 1, since_ = now;
        if (critical && step_ < kMost) step_ = kMost, since_ = now;
        else if (step_ < kMost && now - since_ >= kStep) ++step_, since_ = now;
        return step_;
    }
    int step() const { return step_; }

private:
    int step_ = 0;
    uint64_t since_ = 0;
};

}  // namespace qilin::platform
