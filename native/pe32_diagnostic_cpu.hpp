#pragma once

#include "guest_harness.hpp"

#include <nlohmann/json_fwd.hpp>

#include <array>
#include <functional>
#include <optional>
#include <vector>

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
    DiagnosticCpu(const Pe32Image& image, std::span<const Pe32ImportThunk> imports, std::uint64_t instruction_limit,
                  bool vulkan_d3d9, bool instruction_budget_only, std::uint32_t crt_heap_capacity,
                  std::uint32_t worker_capacity);
    // Maps DLLs, already bound and placed inside module_window, next to the main image. The images can be
    // released afterwards. The process heap capacity must be page-aligned and between 4 and 64 MiB.
    DiagnosticCpu(const Pe32Image& image, std::span<const Pe32ImportThunk> imports, std::uint64_t instruction_limit,
                  bool vulkan_d3d9, bool instruction_budget_only, std::uint32_t crt_heap_capacity,
                  std::uint32_t worker_capacity, std::span<const Pe32Image* const> modules,
                  std::uint32_t process_heap_capacity, bool full_d3d9 = false);
    ~DiagnosticCpu();

    // No stack, heap, file view or worker uses this range.
    static constexpr Pe32AddressWindow module_window{0x18000000, 0x20000000};
    // Runs each module's entry point with DLL_PROCESS_ATTACH in load order, then continues at the thread's EIP.
    // Call before the first step. An entry point that returns FALSE ends the run.
    void begin_module_startup(X86ThreadState& thread, const X86Memory& memory);

    struct ExportCall {
        std::uint32_t target;
        std::uint32_t return_address;
        std::uint32_t result;
        std::uint64_t instructions; // Without the worker slices that ran during the call.
        std::array<std::uint32_t, 11> arguments;
    };
    // Reports each main-thread call from outside a module to one of these targets, after it returns.
    void trace_module_calls(std::vector<std::uint32_t> targets, std::function<void(const ExportCall&)> report);

    struct WorkerStart {
        std::size_t slot;
        X86ThreadState thread;
    };
    struct WorkerSlice {
        GuestStep step;
        std::uint32_t exit_code;
        std::optional<ExecutionStop> stop;
    };

    [[nodiscard]] bool worker_slice_available() const noexcept;
    enum class WorkerImportResult { completed, pending, exited };
    using WorkerImport = std::function<WorkerImportResult(X86ThreadState&, const X86Memory&)>;

    // The caller serializes worker operations. A supplied thunk runs with the worker's registers active.
    // The thunk must not wait or start another guest execution. A pending import leaves its frame in place
    // for the caller to complete before the next step. An exiting thread leaves its exit code in EAX.
    [[nodiscard]] WorkerStart create_worker(std::uint32_t entry, std::uint32_t argument, std::uint32_t guest_id);
    [[nodiscard]] WorkerSlice step_worker(WorkerStart& worker, const WorkerImport& dispatch = {});

    [[nodiscard]] X86Memory memory() const;
    [[nodiscard]] std::uint32_t map_read_only_file(std::span<const std::byte> contents);
    [[nodiscard]] bool unmap_file_view(std::uint32_t address);
    // VirtualAlloc-style regions of zeroed, writable pages. A zero address reserves a new region. Commits must
    // start inside or directly after the committed prefix. Both return a Win32 error, or ERROR_SUCCESS.
    [[nodiscard]] std::uint32_t allocate_pages(std::uint32_t& address, std::uint32_t size, bool commit);
    [[nodiscard]] std::uint32_t release_pages(std::uint32_t address);
    [[nodiscard]] X86ThreadState initial_state() const noexcept;
    [[nodiscard]] std::uint32_t media_address() const noexcept;
    [[nodiscard]] std::uint32_t graphics_address() const noexcept;
    [[nodiscard]] std::uint32_t com_address() const noexcept;
    [[nodiscard]] std::uint32_t exit_code() const noexcept;
    [[nodiscard]] std::optional<ExecutionStop> execution_stop() const noexcept;
    // The next step of the main thread halts before it runs guest code.
    void request_halt() noexcept;
    [[nodiscard]] bool halt_requested() const noexcept;
    [[nodiscard]] std::uint64_t instructions_executed() const noexcept;
    [[nodiscard]] std::uint32_t guest_ecx() const;
    [[nodiscard]] std::uint32_t crt_data_address() const noexcept;
    [[nodiscard]] std::uint32_t crt_arguments_address() const noexcept;
    [[nodiscard]] std::uint32_t control_fp(std::uint32_t value, std::uint32_t mask);
    [[nodiscard]] X87Return push_x87_return(double value);
    [[nodiscard]] X87Power evaluate_x87_power();
    // Pops ST(0), truncates it toward zero, and returns the 64-bit FISTP result.
    [[nodiscard]] std::int64_t pop_x87_integer();
    // Replaces one or two x87 operands with a binary64 result. With two operands, ST(1) comes first.
    void apply_x87_unary(double (*function)(double));
    void apply_x87_binary(double (*function)(double, double));
    void set_guest_edx(std::uint32_t value);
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
    // The callback receives these stack arguments, in order.
    void begin_stdcall_callback(X86ThreadState& thread, const X86Memory& memory, std::uint32_t target,
                                std::span<const std::uint32_t> arguments, CallbackCompletion completion);
    [[nodiscard]] nlohmann::json x87_operands() const;
    [[nodiscard]] nlohmann::json snapshot() const;
    static GuestStep step(void* instance, X86ThreadState& thread, const X86Memory& memory);
    static constexpr std::uint32_t media_size = 8 * 1024 * 1024;
    static constexpr std::uint32_t heap_size = 4 * 1024 * 1024;
    static constexpr std::uint32_t crt_heap_size = 4 * 1024 * 1024;
    static constexpr std::uint32_t max_crt_heap_size = 64 * 1024 * 1024;
    static constexpr std::uint32_t crt_arguments_size = 64 * 1024;
    // Reserve room for two locked 2048x1024 BGRA textures plus COM objects.
    static constexpr std::uint32_t graphics_size = 32 * 1024 * 1024;
    // The full D3D9 front end also keeps every vertex and index buffer here.
    static constexpr std::uint32_t full_graphics_size = 160 * 1024 * 1024;
    static constexpr std::uint32_t com_size = 4 * 1024;
    [[nodiscard]] std::uint32_t heap_address() const noexcept { return media_address() + media_size; }
    [[nodiscard]] std::uint32_t crt_heap_address() const noexcept { return heap_address() + heap_capacity(); }
    [[nodiscard]] std::uint32_t heap_capacity() const noexcept;
    [[nodiscard]] std::uint32_t crt_heap_capacity() const noexcept;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pirates
