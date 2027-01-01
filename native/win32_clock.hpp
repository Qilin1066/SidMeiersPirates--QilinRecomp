#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

namespace pirates {

class Win32Clock {
public:
    virtual ~Win32Clock() = default;
    [[nodiscard]] virtual std::chrono::nanoseconds elapsed() const noexcept = 0;
    virtual void sleep(std::uint32_t milliseconds) = 0;
};

class ManualWin32Clock final : public Win32Clock {
public:
    explicit ManualWin32Clock(std::chrono::nanoseconds initial = {});
    [[nodiscard]] std::chrono::nanoseconds elapsed() const noexcept override;
    void sleep(std::uint32_t milliseconds) override;
    void advance(std::chrono::nanoseconds duration);

private:
    std::atomic<std::chrono::nanoseconds::rep> ticks_;
};

} // namespace pirates
