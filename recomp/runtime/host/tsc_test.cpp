// The time-stamp counter under virtual time: 1 GHz exactly, and later at every reading.
#include <chrono>
#include <cstdio>

#include "clock.hpp"
#include "guest.hpp"

int main() {
    using namespace std::chrono_literals;
    using namespace qilin;
    host::clock::use_virtual();
    const uint64_t first = rt::rdtsc(0);
    host::clock::spend(1ms);
    const uint64_t second = rt::rdtsc(0);
    if (second - first != 1'000'000 + uint64_t(host::clock::kRdtscCost.count())) return 1;
    uint64_t last = second;
    for (int k = 0; k < 1000; ++k) {
        const uint64_t now = rt::rdtsc(0);
        if (now <= last) return 2;
        last = now;
    }
    std::puts("tsc_test: passed");
}
