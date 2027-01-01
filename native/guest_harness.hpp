#pragma once

#include "win32_thunks.hpp"

#include <cstdint>
#include <iosfwd>
#include <mutex>
#include <optional>

namespace pirates {

struct NativeGuestFault {
    struct MemoryAccess {
        std::uintptr_t address;
        std::uintptr_t operation;

        [[nodiscard]] std::string_view name() const noexcept;
    };

    std::uint32_t code{};
    std::uintptr_t host_ip{};
    std::optional<MemoryAccess> memory{};
};

class NativeGuestFaultGuard {
public:
    NativeGuestFaultGuard();
    ~NativeGuestFaultGuard();
    NativeGuestFaultGuard(const NativeGuestFaultGuard&) = delete;
    NativeGuestFaultGuard& operator=(const NativeGuestFaultGuard&) = delete;

    // The leaf must publish its faultable state and keep host resources outside this boundary.
    [[nodiscard]] std::optional<NativeGuestFault> invoke(void (*leaf)(void*), void* context) const;

private:
    void* handle_;
};

enum class GuestStepKind { advance, halt, import_call, unsupported_instruction };

struct GuestStep {
    GuestStepKind kind;
    std::string_view instruction{};
};

// The executor publishes guest registers at each faultable instruction boundary.
// A native exception aborts the leaf, so the leaf must not hold host resources across it.
using GuestExecutor = GuestStep (*)(void*, X86ThreadState&, const X86Memory&);

enum class GuestRunResult : int { completed = 0, fault = 1 };

struct GuestTraceOptions {
    bool trace_import_calls = false;
    std::span<const Pe32ImportThunk> extra_symbols{};
    std::span<const Pe32UnimplementedImport> unimplemented_imports{};
    // Return true after explicitly marshaling a replacement return. False terminates the run.
    std::function<bool(X86ThreadState&, const X86Memory&)> handle_unimplemented_import{};
    // A callback may suspend the import before normal thunk stack cleanup.
    std::function<bool(X86ThreadState&, const X86Memory&)> begin_import_callback{};
};

class GuestHarness {
public:
    GuestHarness(Win32Thunks& thunks, std::ostream& output, GuestTraceOptions options = {});
    [[nodiscard]] GuestRunResult run(X86ThreadState& thread, const X86Memory& memory,
                                     GuestExecutor executor, void* context = nullptr);

private:
    struct Event;
    void emit(const X86ThreadState& thread, const Event& event) noexcept;

    friend void trace_guest_memory_fault(const X86ThreadState&, const X86MemoryFault&) noexcept;
    friend void trace_unimplemented_thunk(const X86ThreadState&) noexcept;

    Win32Thunks& thunks_;
    std::ostream& output_;
    GuestTraceOptions options_;
    std::mutex output_mutex_;
};

// Thunks can report recoverable failures through the trace active on their calling thread.
void trace_guest_memory_fault(const X86ThreadState& thread, const X86MemoryFault& fault) noexcept;
void trace_unimplemented_thunk(const X86ThreadState& thread) noexcept;

} // namespace pirates
