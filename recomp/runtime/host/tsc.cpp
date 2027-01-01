// The time-stamp counter lifted code reads (rt::rdtsc): a processor of
// 1 GHz, exactly, by the runtime's clock, so that the speed the game and its
// video library measure is the same on every computer, and follows virtual
// time where that is on. (The sisters keep the Xbox's 733 MHz the same way.)
#include <atomic>

#include "clock.hpp"
#include "guest.hpp"

namespace qilin::rt {

uint64_t rdtsc(uint32_t at) {
    (void)at;
    using namespace host;
    static const auto start = clock::now() - std::chrono::seconds(1);  // (never 0)
    if (clock::is_virtual()) clock::spend(clock::kRdtscCost);
    const auto ticks = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - start).count());
    // Each reading is later than the one before, as the hardware's: the
    // host's clock may stand still for 100 ns, and a guest divides by the difference.
    static std::atomic<uint64_t> last{0};
    uint64_t was = last.load(std::memory_order_relaxed), now = 0;
    do now = ticks > was ? ticks : was + 1;
    while (!last.compare_exchange_weak(was, now, std::memory_order_relaxed));
    return now;
}

}  // namespace qilin::rt
