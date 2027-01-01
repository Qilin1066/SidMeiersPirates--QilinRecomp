#pragma once

#include "win32_clock.hpp"
#include "win32_thunks.hpp"

#include <map>
#include <mutex>

namespace pirates {

enum class WinmmTimer : std::uint32_t { get_time, begin_period, end_period, capabilities };

class Win32Timing {
public:
    explicit Win32Timing(std::shared_ptr<Win32Clock> clock = {});
    [[nodiscard]] std::uint64_t counter() const noexcept;
    [[nodiscard]] std::uint32_t tick_count() const noexcept;
    // An injected clock starts at 1970-01-01 00:00:00 UTC for FILETIME queries.
    [[nodiscard]] std::uint64_t system_file_time() const noexcept;
    static constexpr std::uint64_t frequency = 1'000'000'000;
    void sleep(std::uint32_t milliseconds);
    static constexpr std::uint32_t token(WinmmTimer timer) noexcept {
        // Existing WinMM slots 2 through 5 in the multimedia export table.
        return 0xf2000020 + static_cast<std::uint32_t>(timer) * 16;
    }
    std::uint32_t timer_call(WinmmTimer timer, std::span<const std::uint32_t> args, const X86Memory& memory);
    bool invoke_winmm(X86ThreadState& thread, const X86Memory& memory, Win32Trace* trace = nullptr);

private:
    [[nodiscard]] std::uint32_t elapsed_milliseconds() const noexcept;
    const bool custom_clock_;
    std::shared_ptr<Win32Clock> clock_;
    std::mutex mutex_;
    std::map<std::uint32_t, unsigned> periods_;
};

} // namespace pirates
