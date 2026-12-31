#pragma once

#include "guest_harness.hpp"

#include <nlohmann/json_fwd.hpp>

#include <functional>
#include <optional>

namespace pirates {

inline constexpr std::uint32_t diagnostic_exit_thunk = 0xf1100000;
inline constexpr std::uint32_t diagnostic_return = 0xf1100010;
inline constexpr std::uint32_t diagnostic_crt_data_exports = 0xf1400000;

class DiagnosticCpu {
public:
    enum class X87Return { pushed, stack_full, pending_exception };
    enum class X87Power { completed, stack_underflow, pending_exception, control_profile, numeric_profile };

    struct ExecutionStop {
        enum class Reason { instruction_budget, slice_timeout };
        Reason reason;
        std::uint64_t instructions_remaining;
        std::uint32_t last_executed_eip;
    };

    DiagnosticCpu(const Pe32Image& image, std::span<const Pe32ImportThunk> imports, std::uint64_t instruction_limit,
                  bool vulkan_d3d9 = false, bool instruction_budget_only = false,
                  std::uint32_t crt_heap_capacity = crt_heap_size);
    ~DiagnosticCpu();

    [[nodiscard]] X86Memory memory() const;
    [[nodiscard]] std::uint32_t map_read_only_file(std::span<const std::byte> contents);
    [[nodiscard]] bool unmap_file_view(std::uint32_t address);
    [[nodiscard]] X86ThreadState initial_state() const noexcept;
    [[nodiscard]] std::uint32_t media_address() const noexcept;
    [[nodiscard]] std::uint32_t graphics_address() const noexcept;
    [[nodiscard]] std::uint32_t com_address() const noexcept;
    [[nodiscard]] std::uint32_t exit_code() const noexcept;
    [[nodiscard]] std::optional<ExecutionStop> execution_stop() const noexcept;
    [[nodiscard]] std::uint32_t guest_ecx() const;
    [[nodiscard]] std::uint32_t crt_data_address() const noexcept;
    [[nodiscard]] std::uint32_t crt_arguments_address() const noexcept;
    [[nodiscard]] std::uint32_t control_fp(std::uint32_t value, std::uint32_t mask);
    [[nodiscard]] X87Return push_x87_return(double value);
    [[nodiscard]] X87Power evaluate_x87_power();
    void begin_initializers(X86ThreadState& thread, const X86Memory& memory);
    [[nodiscard]] std::uint32_t register_exit_callback(std::uint32_t target);
    void begin_exit_callbacks(X86ThreadState& thread, const X86Memory& memory, bool terminate = false);
    void begin_qsort(X86ThreadState& thread, const X86Memory& memory);
    using CallbackCompletion = std::function<void(X86ThreadState&, const X86Memory&)>;
    void begin_stdcall_callback(X86ThreadState& thread, const X86Memory& memory, std::uint32_t target,
                                std::uint32_t argument, CallbackCompletion completion);
    // The callback receives a pointer to the guest stack copy, followed by argument.
    void begin_stdcall_callback(X86ThreadState& thread, const X86Memory& memory, std::uint32_t target,
                                std::span<const std::byte> first_argument, std::uint32_t argument,
                                CallbackCompletion completion);
    [[nodiscard]] nlohmann::json x87_operands() const;
    [[nodiscard]] nlohmann::json snapshot() const;
    static GuestStep step(void* instance, X86ThreadState& thread, const X86Memory& memory);
    static constexpr std::uint32_t media_size = 8 * 1024 * 1024;
    static constexpr std::uint32_t heap_size = 4 * 1024 * 1024;
    static constexpr std::uint32_t crt_heap_size = 4 * 1024 * 1024;
    static constexpr std::uint32_t max_crt_heap_size = 64 * 1024 * 1024;
    static constexpr std::uint32_t crt_arguments_size = 64 * 1024;
    // Reserve room for two 800x600 BGRA buffers plus COM objects.
    static constexpr std::uint32_t graphics_size = 4 * 1024 * 1024;
    static constexpr std::uint32_t com_size = 4 * 1024;
    [[nodiscard]] std::uint32_t heap_address() const noexcept { return media_address() + media_size; }
    [[nodiscard]] std::uint32_t crt_heap_address() const noexcept { return heap_address() + heap_size; }
    [[nodiscard]] std::uint32_t crt_heap_capacity() const noexcept;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pirates
