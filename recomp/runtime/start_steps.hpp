// The start by steps, for a developer: QILIN_START_STEPS=1 logs each of them
// as it is reached, with the milliseconds since the program began and since
// the step before. Without it a step costs one test.
#pragma once

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>

namespace qilin {

inline bool start_steps() {
    static const bool on = [] {
        const char* e = std::getenv("QILIN_START_STEPS");
        return e && *e && *e != '0';
    }();
    return on;
}

// The milliseconds the program had been there before main
// (start_began.hpp), where the system says; and main's time.
inline double g_start_before = 0;
inline std::chrono::steady_clock::time_point g_start_main = std::chrono::steady_clock::now();

// The milliseconds since the program began.
inline double start_ms() {
    return g_start_before +
           std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - g_start_main).count();
}

inline void start_step(const char* name) {
    if (!start_steps()) return;
    static std::mutex lock;
    const std::lock_guard<std::mutex> hold(lock);
    static double last = 0;
    const double at = start_ms();
    std::fprintf(stderr, "qilin: start: %8.1f ms (+%.1f) %s\n", at, at - last, name);
    last = at;
}

}  // namespace qilin
