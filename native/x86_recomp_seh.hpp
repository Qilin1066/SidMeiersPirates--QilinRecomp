#pragma once

#include "x86_lift_runtime.hpp"

namespace pirates {

class X86Memory;

namespace recomp {

// First-pass dispatch of an explicit Win32 RaiseException in one lifted guest thread.
class SoftwareException {
public:
    static constexpr std::uint32_t handler_return = 0xf4000001;
    enum class Disposition { resume, search, noncontinuable };

    SoftwareException(x86::GuestContext& guest, const X86Memory& memory);
    bool dispatch_next(x86::GuestContext& guest);
    Disposition handler_returned(x86::GuestContext& guest, const X86Memory& memory);

    [[nodiscard]] std::uint32_t code() const noexcept { return code_; }
    [[nodiscard]] std::uint32_t raise_esp() const noexcept { return raise_esp_; }
    [[nodiscard]] std::uint32_t continuation() const noexcept { return continuation_; }

private:
    void restore_registers(x86::GuestContext& guest) const;

    std::array<std::uint32_t, 8> registers_;
    x86::X87State x87_;
    x86::SseState sse_;
    std::uint32_t eflags_;
    std::uint32_t call_site_;
    std::uint32_t head_;
    std::uint32_t next_;
    std::uint32_t raise_esp_;
    std::uint32_t continuation_{};
    std::uint32_t code_{};
    std::uint32_t record_{};
    std::uint32_t context_{};
    unsigned dispatched_{};
    bool noncontinuable_{};
};

} // namespace recomp
} // namespace pirates
