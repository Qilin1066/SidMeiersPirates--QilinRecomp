#include "win32_timing.hpp"
#include "guest_harness.hpp"
#include "x86_abi.hpp"

#include <windows.h>
#include <mmsystem.h>

#include <array>
#include <condition_variable>
#include <limits>
#include <thread>
#include <utility>

namespace pirates {
namespace {

using namespace std::chrono;

class SteadyWin32Clock final : public Win32Clock {
public:
    nanoseconds elapsed() const noexcept override {
        return duration_cast<nanoseconds>(steady_clock::now() - start_);
    }

    void sleep(std::uint32_t delay) override {
        if (delay == INFINITE) {
            std::mutex mutex;
            std::condition_variable never;
            std::unique_lock lock(mutex);
            never.wait(lock, [] { return false; });
        } else if (delay == 0) {
            std::this_thread::yield();
        } else {
            std::this_thread::sleep_for(milliseconds(delay));
        }
    }

private:
    steady_clock::time_point start_{steady_clock::now()};
};

constexpr std::uint32_t min_period = 1;
constexpr std::uint32_t max_period = 1000;

} // namespace

ManualWin32Clock::ManualWin32Clock(nanoseconds initial) : ticks_(initial.count()) {
    if (initial < nanoseconds::zero()) {
        throw std::invalid_argument("A guest clock cannot start before its epoch");
    }
}

nanoseconds ManualWin32Clock::elapsed() const noexcept {
    return nanoseconds(ticks_.load(std::memory_order_relaxed));
}

void ManualWin32Clock::advance(nanoseconds duration) {
    if (duration < nanoseconds::zero()) {
        throw std::invalid_argument("A guest clock cannot run backwards");
    }
    auto elapsed = ticks_.load(std::memory_order_relaxed);
    for (;;) {
        if (duration.count() > nanoseconds::max().count() - elapsed) {
            throw std::overflow_error("Guest clock exceeded its counter range");
        }
        if (ticks_.compare_exchange_weak(elapsed, elapsed + duration.count(), std::memory_order_relaxed)) {
            return;
        }
    }
}

void ManualWin32Clock::sleep(std::uint32_t delay) {
    if (delay == INFINITE) {
        throw std::invalid_argument("Infinite Sleep requires a real guest scheduler");
    }
    advance(milliseconds(delay));
}

Win32Timing::Win32Timing(std::shared_ptr<Win32Clock> clock)
    : custom_clock_(static_cast<bool>(clock)),
      clock_(clock ? std::move(clock) : std::make_shared<SteadyWin32Clock>()) {}

std::uint64_t Win32Timing::counter() const noexcept {
    return static_cast<std::uint64_t>(clock_->elapsed().count());
}

std::uint32_t Win32Timing::elapsed_milliseconds() const noexcept {
    return static_cast<std::uint32_t>(duration_cast<milliseconds>(clock_->elapsed()).count());
}

std::uint32_t Win32Timing::tick_count() const noexcept {
    return custom_clock_ ? elapsed_milliseconds() : ::GetTickCount();
}

std::uint64_t Win32Timing::system_file_time() const noexcept {
    if (custom_clock_) {
        using FileTimeTicks = duration<std::int64_t, std::ratio<1, 10'000'000>>;
        constexpr std::int64_t unix_epoch = 116'444'736'000'000'000; // 100 ns ticks since 1601-01-01 UTC.
        return static_cast<std::uint64_t>(unix_epoch + duration_cast<FileTimeTicks>(clock_->elapsed()).count());
    }
    FILETIME output{};
    ::GetSystemTimeAsFileTime(&output);
    return (std::uint64_t{output.dwHighDateTime} << 32) | output.dwLowDateTime;
}

void Win32Timing::sleep(std::uint32_t delay) {
    clock_->sleep(delay);
}

std::uint32_t Win32Timing::timer_call(WinmmTimer timer, std::span<const std::uint32_t> args,
                                      const X86Memory& memory) {
    switch (timer) {
    case WinmmTimer::get_time:
        return elapsed_milliseconds();
    case WinmmTimer::capabilities: {
        if (args[1] < 8) {
            return TIMERR_STRUCT;
        }
        const auto output = memory.write(args[0], 8);
        x86_abi::write32(output, 0, min_period);
        x86_abi::write32(output, 4, max_period);
        return TIMERR_NOERROR;
    }
    case WinmmTimer::begin_period:
    case WinmmTimer::end_period: {
        const auto period = args[0];
        if (period < min_period || period > max_period) {
            return TIMERR_NOCANDO;
        }
        const std::lock_guard lock(mutex_);
        if (timer == WinmmTimer::begin_period) {
            auto& count = periods_[period];
            if (count == std::numeric_limits<unsigned>::max()) {
                return TIMERR_NOCANDO;
            }
            ++count;
            return TIMERR_NOERROR;
        }
        const auto request = periods_.find(period);
        if (request == periods_.end()) {
            return TIMERR_NOCANDO;
        }
        if (--request->second == 0) {
            periods_.erase(request);
        }
        return TIMERR_NOERROR;
    }
    }
    return TIMERR_NOCANDO;
}

bool Win32Timing::invoke_winmm(X86ThreadState& thread, const X86Memory& memory, Win32Trace* trace) {
    constexpr std::array<std::size_t, 4> arities{0, 1, 1, 2};
    constexpr std::array<std::string_view, 4> names{
        "winmm.dll!timeGetTime", "winmm.dll!timeBeginPeriod", "winmm.dll!timeEndPeriod", "winmm.dll!timeGetDevCaps",
    };
    constexpr auto first = token(WinmmTimer::get_time);
    if (thread.eip < first) {
        return false;
    }
    const auto offset = thread.eip - first;
    const auto index = offset / 16;
    if (offset % 16 || index >= arities.size()) {
        return false;
    }
    x86_abi::stdcall(thread, memory, arities[index], [&](std::span<const std::uint32_t> args) -> std::uint32_t {
        const auto timer = static_cast<WinmmTimer>(index);
        const auto live = [&]() -> std::uint32_t {
            try {
                return timer_call(timer, args, memory);
            } catch (const X86MemoryFault& fault) {
                trace_guest_memory_fault(thread, fault);
                return TIMERR_STRUCT;
            } catch (const std::bad_alloc&) {
                return TIMERR_NOCANDO;
            }
        };
        if (trace) {
            return x86_abi::observe(*trace, names[index], args, thread, memory, live,
                [&](std::uint32_t eax) -> std::optional<x86_abi::TraceOutput> {
                    if (timer == WinmmTimer::capabilities && eax == TIMERR_NOERROR) {
                        if (args[1] < 8) {
                            throw std::runtime_error("Unexpected WinMM capabilities output size in trace");
                        }
                        return x86_abi::TraceOutput{args[0], 8};
                    }
                    return std::nullopt;
                });
        }
        return live();
    });
    return true;
}

} // namespace pirates
