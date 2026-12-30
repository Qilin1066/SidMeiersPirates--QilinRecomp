#pragma once

#include "x86_lift_runtime.hpp"

namespace pirates {

class X86Memory;

namespace recomp {

// First-pass dispatch of a modeled exception in one lifted guest thread.
class ExceptionDispatch {
public:
    static constexpr std::uint32_t handler_return = 0xf4000001;
    enum class Disposition { resume, search, noncontinuable };
    struct TargetUnwind {};

    ExceptionDispatch(x86::GuestContext& guest, const X86Memory& memory);
    ExceptionDispatch(x86::GuestContext& guest, const X86Memory& memory, const x86::GuestIllegalInstruction&);
    ExceptionDispatch(x86::GuestContext& guest, const X86Memory& memory, TargetUnwind);
    bool dispatch_next(x86::GuestContext& guest);
    Disposition handler_returned(x86::GuestContext& guest, const X86Memory& memory);

    [[nodiscard]] std::uint32_t code() const noexcept { return code_; }
    [[nodiscard]] bool is_unwind() const noexcept { return unwind_target_.has_value(); }
    [[nodiscard]] std::optional<std::uint32_t> thunk_esp() const noexcept {
        return resume_esp_ == interrupted_esp_ ? std::nullopt : std::optional{interrupted_esp_};
    }
    [[nodiscard]] std::uint32_t continuation() const noexcept { return continuation_; }

private:
    explicit ExceptionDispatch(const x86::GuestContext& guest);
    void write_frame(x86::GuestContext& guest, const X86Memory& memory,
                     std::span<const std::byte> parameters = {}, std::uint32_t supplied_record = 0);
    void restore_registers(x86::GuestContext& guest) const;

    std::array<std::uint32_t, 8> registers_;
    x86::X87State x87_;
    x86::SseState sse_;
    std::uint32_t eflags_;
    std::uint32_t last_control_pc_;
    std::uint32_t dispatch_site_;
    std::uint32_t head_;
    std::uint32_t next_;
    std::uint32_t interrupted_esp_;
    std::uint32_t resume_esp_;
    std::uint32_t continuation_{};
    std::uint32_t code_{};
    std::uint32_t scratch_{};
    std::uint32_t record_{};
    std::uint32_t context_{};
    unsigned dispatched_{};
    bool noncontinuable_{};
    std::optional<std::uint32_t> unwind_target_;
};

} // namespace recomp
} // namespace pirates
