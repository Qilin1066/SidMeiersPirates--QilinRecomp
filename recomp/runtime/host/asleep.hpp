// How long the computer has slept since it was started. Its clock of the day doesn't say: that is set, by the player or
// over the network, and a game held for a while by its window being dragged isn't asleep.
#pragma once

#include <chrono>
#include <cstdint>
#include <optional>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach/mach_time.h>
#else
#include <ctime>
#endif

namespace qilin::host {

inline std::optional<std::chrono::nanoseconds> time_asleep() {
#if defined(_WIN32)
    using Ask = void(WINAPI*)(ULONGLONG*);  // (Windows 10; not in every import library)
    static const Ask whole = [] {
        const HMODULE base = GetModuleHandleW(L"kernelbase.dll");
        return base ? reinterpret_cast<Ask>(reinterpret_cast<void*>(GetProcAddress(base, "QueryInterruptTime"))) : nullptr;
    }();
    ULONGLONG with = 0, without = 0;
    if (!whole || !QueryUnbiasedInterruptTime(&without)) return std::nullopt;
    whole(&with);
    return std::chrono::nanoseconds(with > without ? int64_t(with - without) * 100 : 0);
#elif defined(__APPLE__)
    mach_timebase_info_data_t unit{};
    if (mach_timebase_info(&unit) != KERN_SUCCESS || !unit.denom) return std::nullopt;
    const uint64_t without = mach_absolute_time(), with = mach_continuous_time();
    return std::chrono::nanoseconds(int64_t(double(with - without) * unit.numer / unit.denom));
#elif defined(CLOCK_BOOTTIME)
    timespec with{}, without{};
    if (clock_gettime(CLOCK_MONOTONIC, &without) != 0 || clock_gettime(CLOCK_BOOTTIME, &with) != 0) return std::nullopt;
    return std::chrono::nanoseconds(int64_t(with.tv_sec - without.tv_sec) * 1000000000 + (with.tv_nsec - without.tv_nsec));
#else
    return std::nullopt;
#endif
}

}  // namespace qilin::host
