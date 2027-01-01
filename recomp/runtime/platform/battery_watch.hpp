// When the player hears that the battery runs out. In full screen the system's own word is nowhere to be seen, and a
// handheld or a laptop went out in the middle of a voyage. Pure arithmetic, tested.
#pragma once

namespace qilin::platform {

class BatteryWatch {
public:
    static constexpr int kLow = 15, kLast = 5;  // percent
    enum class Word { None, Low, Last };
    // `percent` -1: not known. Each word once, until the battery was charged again.
    Word look(bool on_battery, int percent) {
        if (!on_battery || percent < 0 || percent > kLow + 5) return said_ = Word::None;
        const Word now = percent <= kLast ? Word::Last : percent <= kLow ? Word::Low : Word::None;
        return int(now) > int(said_) ? said_ = now : Word::None;
    }

private:
    Word said_ = Word::None;
};

}  // namespace qilin::platform
