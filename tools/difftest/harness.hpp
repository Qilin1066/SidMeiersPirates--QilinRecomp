// What the differential test's engine (engine.cpp) sets in the runtime the
// lifted functions are linked with there (harness.cpp).
#pragma once

#include "guest.hpp"

namespace qd {
// Asked at every call: before a lifted function's body (known) and for a
// target with none. tail: reached by a jump, so that [esp] is the return
// address of a function further out.
enum class Reply {
    run,       // known only: the function's body
    answered,  // the call is over, the Context as its return leaves it
    ends,      // a call that doesn't return: the trial ends here
    trap,
};
using CallHook = Reply (*)(qilin::rt::Context&, uint32_t target, bool known, bool tail);
extern CallHook g_call_hook;

// Asked where hooks.py has put a question into the lifted code: a branch's
// condition, a jump table's index. What it answers is done.
using ChoiceHook = uint32_t (*)(uint32_t at, uint32_t natural);
extern ChoiceHook g_choice_hook;
// Told of every stretch that ran to its end in single precision.
using StretchHook = void (*)(uint32_t first, uint32_t last);
extern StretchHook g_stretch_hook;

// In a trial that forces its way, on both sides alike: a repeated movs or stos
// with a made-up count gets a short one, and a division the processor would
// fault at leaves these instead.
extern bool g_forcing;
constexpr uint32_t few(uint32_t count) { return count > 1024 ? count % 61 + 1 : count; }
constexpr uint32_t kNoQuotient = 1, kNoRemainder = 0;
constexpr bool divide_faults(uint32_t eax, uint32_t edx, uint32_t divisor, bool is_signed) {
    if (!divisor) return true;
    if (!is_signed) return edx >= divisor;
    const int64_t n = int64_t(uint64_t(edx) << 32 | eax), d = int32_t(divisor);
    if (d == -1) return n <= -0x80000000ll || n > 0x80000000ll;
    return n / d > 0x7FFFFFFFll || n / d < -0x80000000ll;
}

// How a lifted function's run ended.
enum Ended { kReturned = 0, kNoFunction = 1, kTrapped = 2, kRanAway = 4, kNoReturn = 5 };
}  // namespace qd
