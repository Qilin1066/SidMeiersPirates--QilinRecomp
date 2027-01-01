#include "pe32_diagnostic_cpu.hpp"
#include "win32_d3d9.hpp"
#include "x86_abi.hpp"
#include "x86_lift_runtime.hpp"

#include <windows.h>

#include <nlohmann/json.hpp>
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4505) // Unicorn defines an unused Windows usleep shim.
#endif
#include <unicorn/unicorn.h>
#include <unicorn/x86.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <exception>
#include <format>
#include <limits>
#include <map>
#include <set>
#include <system_error>
#include <utility>
#include <vector>

namespace pirates {
namespace {

using x86_abi::read32;
using x86_abi::write32;
using Json = nlohmann::json;
constexpr std::uint32_t page_size = 4096;
constexpr std::uint32_t file_view_alignment = 64 * 1024;
constexpr std::size_t max_file_views = 64;
constexpr std::uint32_t page_window_size = 128 * 1024 * 1024;
constexpr std::size_t max_page_regions = 1024;
constexpr std::chrono::seconds default_slice_timeout{5};
constexpr std::uint32_t timeout_check_interval = 1024; // Hook calls between clock reads, a power of two.
// Blocks are charged whole until this many instructions remain. The rest run with one hook per instruction,
// so budgets stay exact. The margin exceeds the 512 instructions that one translated block can hold.
constexpr std::uint64_t precise_budget = 2048;
constexpr std::size_t block_cache_size = 1 << 16;
constexpr std::uint32_t stack_size = 256 * 1024;
constexpr std::uint32_t worker_slot_size = stack_size + 4 * page_size;
constexpr std::uint32_t max_worker_slots = 64;
constexpr std::uint32_t first_thunk_page = 0xf1000000;
constexpr std::uint32_t media_thunk_base = 0xf2000000;
constexpr std::uint32_t callback_return = 0xf1100070;
constexpr std::size_t max_callback_depth = 64;
constexpr std::size_t max_callback_entries = 65536;
constexpr std::uint32_t max_sort_records = 1024;
constexpr std::uint32_t max_sort_bytes = 1024 * 1024;
constexpr std::uint32_t comparator_frame_size = 3 * sizeof(std::uint32_t);
constexpr std::uint16_t x87_exception_mask = 0x003f;
constexpr std::uint16_t x87_condition_c1 = 0x0200;
constexpr std::uint16_t x87_top_mask = 0x3800;
constexpr unsigned x87_top_shift = 11;
constexpr auto binary64_fraction_mask = (std::uint64_t{1} << 52) - 1;
constexpr std::uint32_t mxcsr_status_mask = 0x003f;
constexpr std::uint32_t mxcsr_precision = 0x0020;

struct NormalizedByteInputs {
    std::array<double, 254> divided{};
    std::array<double, 254> rounded_product{};
    std::array<double, 255> unrounded_product{};
};

constexpr auto normalized_byte_inputs = [] {
    NormalizedByteInputs values;
    constexpr float reciprocal = 1.0f / 255.0f;
    for (std::size_t index = 0; index < values.unrounded_product.size(); ++index) {
        const auto byte = static_cast<float>(index + 1);
        const auto product = static_cast<double>(byte) * static_cast<double>(reciprocal);
        values.unrounded_product[index] = product;
        if (index < values.divided.size()) {
            values.divided[index] = static_cast<double>(byte / 255.0f);
            values.rounded_product[index] = static_cast<double>(static_cast<float>(product));
        }
    }
    return values;
}();

using X87Bytes = std::array<std::byte, 10>;
static_assert(sizeof(double) == 8 && std::numeric_limits<double>::is_iec559 &&
              std::endian::native == std::endian::little);

struct X87Environment {
    std::uint16_t status{};
    std::uint16_t tag{};
    std::uint16_t control{};

    [[nodiscard]] bool pending() const noexcept { return (status & x87_exception_mask & ~control) != 0; }
    [[nodiscard]] unsigned top() const noexcept {
        return static_cast<unsigned>((status & x87_top_mask) >> x87_top_shift);
    }
};

struct FreePages {
    void operator()(std::byte* address) const noexcept { VirtualFree(address, 0, MEM_RELEASE); }
};

struct CloseCpu {
    void operator()(uc_engine* engine) const noexcept { uc_close(engine); }
};

void checked(uc_err error, std::string_view operation) {
    if (error != UC_ERR_OK) {
        throw std::runtime_error(std::format("{}: {}", operation, uc_strerror(error)));
    }
}

struct FreeContext {
    void operator()(uc_context* context) const noexcept { uc_context_free(context); }
};

using CpuContext = std::unique_ptr<uc_context, FreeContext>;

CpuContext allocate_context(uc_engine* engine) {
    uc_context* raw{};
    checked(uc_context_alloc(engine, &raw), "Allocate x86 register context");
    return CpuContext(raw);
}

class RegisterContextSwitch {
public:
    RegisterContextSwitch(uc_engine* engine, uc_context* suspended, uc_context* target)
        : engine_(engine), suspended_(suspended) {
        checked(uc_context_save(engine_, suspended_), "Save current x86 register context");
        if (const auto result = uc_context_restore(engine_, target); result != UC_ERR_OK) {
            restore();
            checked(result, "Activate x86 register context");
        }
    }

    ~RegisterContextSwitch() { restore(); }
    RegisterContextSwitch(const RegisterContextSwitch&) = delete;
    RegisterContextSwitch& operator=(const RegisterContextSwitch&) = delete;

private:
    void restore() const noexcept {
        if (uc_context_restore(engine_, suspended_) != UC_ERR_OK) {
            std::terminate();
        }
    }

    uc_engine* engine_;
    uc_context* suspended_;
};

X87Environment read_x87_environment(uc_engine* engine) {
    X87Environment environment;
    constexpr std::array<int, 3> read_ids{UC_X86_REG_FPSW, UC_X86_REG_FPTAG, UC_X86_REG_FPCW};
    std::array<void*, 3> read_values{&environment.status, &environment.tag, &environment.control};
    checked(uc_reg_read_batch(engine, read_ids.data(), read_values.data(), 3), "Read guest x87 state");
    return environment;
}

X87Bytes encode_binary64(double value) {
    const auto bits = std::bit_cast<std::uint64_t>(value);
    const auto fraction = bits & binary64_fraction_mask;
    const auto exponent = (bits >> 52) & 0x7ff;
    if (exponent == 0x7ff || (!exponent && fraction)) {
        throw std::invalid_argument("Expected a finite normal or zero x87 return value");
    }
    const auto mantissa = exponent ? ((fraction | (std::uint64_t{1} << 52)) << 11) : 0;
    const auto sign = (bits >> 48) & 0x8000;
    const auto sign_and_exponent = static_cast<std::uint16_t>(sign | (exponent ? exponent + (16383 - 1023) : 0));
    X87Bytes extended{};
    std::memcpy(extended.data(), &mantissa, sizeof(mantissa));
    std::memcpy(extended.data() + sizeof(mantissa), &sign_and_exponent, sizeof(sign_and_exponent));
    return extended;
}

struct X87Parts {
    std::uint64_t significand{};
    int exponent{};
    bool negative{};
    bool special{};

    explicit X87Parts(const X87Bytes& bytes) {
        std::uint16_t head{};
        std::memcpy(&significand, bytes.data(), sizeof(significand));
        std::memcpy(&head, bytes.data() + sizeof(significand), sizeof(head));
        negative = (head & 0x8000u) != 0;
        special = (head & 0x7fffu) == 0x7fffu;
        exponent = (head & 0x7fffu) - 16383 - 63;
    }

    // Rounds the 64-bit significand once, to nearest.
    [[nodiscard]] double rounded() const {
        const auto magnitude = !special ? std::ldexp(static_cast<double>(significand), exponent) :
                               significand << 1 ? std::numeric_limits<double>::quiet_NaN() :
                                                  std::numeric_limits<double>::infinity();
        return negative ? -magnitude : magnitude;
    }

    [[nodiscard]] std::int64_t truncated() const {
        constexpr auto indefinite = std::numeric_limits<std::int64_t>::min();
        if (special || exponent > 0 || (!exponent && significand >> 63)) {
            return indefinite;
        }
        const auto magnitude = exponent <= -64 ? 0 : static_cast<std::int64_t>(significand >> -exponent);
        return negative ? -magnitude : magnitude;
    }
};

std::optional<double> decode_exact_binary64(const X87Bytes& extended) {
    std::uint64_t mantissa{};
    std::uint16_t sign_and_exponent{};
    std::memcpy(&mantissa, extended.data(), sizeof(mantissa));
    std::memcpy(&sign_and_exponent, extended.data() + sizeof(mantissa), sizeof(sign_and_exponent));
    const auto sign = (std::uint64_t{sign_and_exponent} & 0x8000u) << 48;
    const auto extended_exponent = sign_and_exponent & 0x7fff;
    if (!extended_exponent && !mantissa) {
        return std::bit_cast<double>(sign);
    }
    const auto exponent = extended_exponent - (16383 - 1023);
    constexpr auto integer_bit = std::uint64_t{1} << 63;
    constexpr auto discarded_bits = (std::uint64_t{1} << 11) - 1;
    if (exponent <= 0 || exponent >= 0x7ff || !(mantissa & integer_bit) || (mantissa & discarded_bits)) {
        return std::nullopt;
    }
    const auto fraction = (mantissa & ~integer_bit) >> 11;
    return std::bit_cast<double>(sign | (static_cast<std::uint64_t>(exponent) << 52) | fraction);
}

std::optional<double> exact_binary64_power(double base, double exponent) {
    if (exponent == 0.0) {
        return 1.0;
    }
    constexpr int max_exponent = std::numeric_limits<double>::max_exponent;
    constexpr int min_exponent = std::numeric_limits<double>::min_exponent;
    if (exponent < -max_exponent || exponent > max_exponent) {
        return std::nullopt;
    }

    const auto integer = static_cast<int>(exponent);
    const bool integral = exponent == integer;
    const bool negative_base = std::signbit(base);
    const bool negative_result = negative_base && integral && integer % 2 != 0;
    if (base == 0.0 && integral && integer > 0) {
        return negative_result ? -0.0 : 0.0;
    }

    // Restrict the general case to exact power-of-two results verified against the CRT's SSE status behavior.
    const auto base_bits = std::bit_cast<std::uint64_t>(base);
    if (base == 0.0 || (base_bits & binary64_fraction_mask)) {
        return std::nullopt;
    }
    const auto base_power = static_cast<int>((base_bits >> 52) & 0x7ff) - 1023;
    int result_power{};
    if (integral) {
        result_power = base_power * integer;
    } else if (!negative_base && exponent == 0.5 && base_power % 2 == 0) {
        result_power = base_power / 2;
    } else {
        return std::nullopt;
    }
    if (result_power < min_exponent - 1 || result_power >= max_exponent) {
        return std::nullopt;
    }
    const auto sign = static_cast<std::uint64_t>(negative_result) << 63;
    return std::bit_cast<double>(sign | (static_cast<std::uint64_t>(result_power + 1023) << 52));
}

std::uint32_t permissions(DWORD protection) {
    switch (protection & 0xff) {
    case PAGE_READONLY: return UC_PROT_READ;
    case PAGE_READWRITE: return UC_PROT_READ | UC_PROT_WRITE;
    case PAGE_EXECUTE_READ: return UC_PROT_READ | UC_PROT_EXEC;
    default: return 0;
    }
}

std::string hex32(std::uint32_t value) { return std::format("0x{:08x}", value); }

std::string hex_bytes(std::span<const std::byte> bytes) {
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(bytes.size() * 2);
    for (const auto byte : bytes) {
        const auto value = std::to_integer<unsigned>(byte);
        result.push_back(hex[value >> 4]);
        result.push_back(hex[value & 15]);
    }
    return result;
}

Json x87_snapshot(uc_engine* engine, int count) {
    const auto environment = read_x87_environment(engine);
    Json values{{"fpcw", hex32(environment.control)}, {"fpsw", hex32(environment.status)},
                {"fptag", hex32(environment.tag)}};
    for (int index = 0; index < count; ++index) {
        alignas(std::uint64_t) X87Bytes st{};
        checked(uc_reg_read(engine, UC_X86_REG_ST0 + index, st.data()), "Read x87 register");
        values[std::format("st{}", index)] = hex_bytes(st);
    }
    return values;
}

std::uint64_t segment(std::uint32_t base, std::uint8_t access) {
    return (std::uint64_t{base & 0xff000000} << 32) | 0x00cf00000000ffffull |
           (std::uint64_t{access} << 40) | (std::uint64_t{base & 0x00ffffff} << 16);
}

} // namespace

class DiagnosticCpu::Impl {
public:
    Impl(const Pe32Image& image, std::span<const Pe32ImportThunk> imports, std::uint64_t instruction_limit,
         bool vulkan_d3d9, bool instruction_budget_only, std::uint32_t crt_heap_capacity,
         std::uint32_t worker_capacity, std::span<const Pe32Image* const> modules, std::uint32_t heap_capacity,
         bool full_d3d9);

    X86Memory memory() const { return X86Memory(regions_, file_views_); }
    std::uint32_t map_read_only_file(std::span<const std::byte> contents);
    bool unmap_file_view(std::uint32_t address);
    std::uint32_t allocate_pages(std::uint32_t& address, std::uint32_t size, bool commit);
    std::uint32_t release_pages(std::uint32_t address);
    X86ThreadState initial_state() const noexcept { return initial_; }
    std::uint32_t media_address() const noexcept { return media_address_; }
    std::uint32_t graphics_address() const noexcept { return graphics_address_; }
    std::uint32_t heap_capacity() const noexcept { return heap_capacity_; }
    std::uint32_t crt_heap_capacity() const noexcept { return crt_heap_capacity_; }
    std::uint32_t com_address() const noexcept { return stack_base_ + 0x180000; }
    std::uint32_t exit_code() const noexcept { return progress_.exit_code; }
    void request_halt() noexcept { halt_requested_ = true; }
    bool halt_requested() const noexcept { return halt_requested_; }
    std::uint64_t instructions_executed() const noexcept { return instruction_limit_ - remaining_; }
    std::optional<ExecutionStop> execution_stop() const noexcept { return progress_.execution_stop; }
    std::uint32_t guest_ecx() const { return reg(UC_X86_REG_ECX); }
    std::uint32_t crt_data_address() const noexcept { return teb_address_ + 3 * page_size; }
    std::uint32_t crt_arguments_address() const noexcept { return crt_data_address() + page_size; }
    std::uint32_t control_fp(std::uint32_t value, std::uint32_t mask);
    X87Return push_x87_return(double value);
    X87Power evaluate_x87_power();
    X87Bytes read_x87_operand(unsigned index) const;
    void pop_x87(unsigned count, std::optional<double> result);
    void set_edx(std::uint32_t value) { reg(UC_X86_REG_EDX, value); }
    void begin_initializers(X86ThreadState& thread, const X86Memory& memory);
    std::uint32_t register_exit_callback(std::uint32_t target);
    void begin_exit_callbacks(X86ThreadState& thread, const X86Memory& memory, bool terminate);
    void begin_qsort(X86ThreadState& thread, const X86Memory& memory);
    void begin_stdcall_callback(X86ThreadState& thread, const X86Memory& memory, std::uint32_t target,
                                std::span<const std::byte> first_argument, std::uint32_t argument,
                                CallbackCompletion completion);
    void begin_stdcall_callback(X86ThreadState& thread, const X86Memory& memory, std::uint32_t target,
                                std::span<const std::uint32_t> arguments, CallbackCompletion completion);
    void attach_module(X86ThreadState& thread, const X86Memory& memory, std::size_t index, X86ThreadState entry);
    void trace_module_calls(std::vector<std::uint32_t> targets, std::function<void(const ExportCall&)> report);
    Json x87_operands() const { return x87_snapshot(engine_.get(), 2); }
    Json snapshot() const;
    GuestStep step(X86ThreadState& thread, const X86Memory& memory, std::uint32_t teb_address = 0);
    WorkerStart create_worker(std::uint32_t entry, std::uint32_t argument, std::uint32_t guest_id);
    WorkerSlice step_worker(WorkerStart& worker, const WorkerImport& dispatch);
    bool worker_slice_available() const noexcept {
        return !worker_active_ && callback_frames_.empty() && !crt_exit_completed_;
    }

private:
    struct CallbackFrame;
    // A straight run of guest instructions. A count of zero means that none ran, and one is a single instruction.
    struct Block {
        std::uint32_t address{};
        std::uint16_t size{};
        std::uint16_t count{};
    };
    static void block(uc_engine* engine, std::uint64_t address, std::uint32_t size, void* opaque) noexcept;
    bool stop_before(uc_engine* engine, std::uint32_t address) noexcept;
    void enter_precise_mode();
    std::uint32_t last_address(const Block& executed);
    static void instruction(uc_engine* engine, std::uint64_t address, std::uint32_t size, void* opaque) noexcept;
    static bool bad_access(uc_engine*, uc_mem_type type, std::uint64_t address, int size,
                           std::int64_t, void* opaque) noexcept;
    std::span<std::byte> map(std::uint32_t address, std::size_t size, std::uint32_t flags);
    std::size_t committed_regions() const;
    void insert_dynamic_region(const X86MemoryRegion& region);
    void watch_module_call(std::uint32_t address) noexcept;
    void map_image(const Pe32Image& image);
    void map_environment(const Pe32Image& image, bool vulkan_d3d9);
    void map_worker_environments(std::uint32_t capacity);
    void set_segments(std::span<std::byte> gdt_pages, std::uint32_t gdt, std::uint32_t teb);
    void map_traps(std::span<const Pe32ImportThunk> imports, std::span<const Pe32UnimplementedImport> unresolved);
    void require_main_callback_context() const;
    void advance_callbacks(X86ThreadState& thread, const X86Memory& memory);
    void advance_qsort(CallbackFrame& frame, X86ThreadState& thread, const X86Memory& memory);
    void finish_callback(X86ThreadState& thread);
    void require_executable_target(std::uint32_t target,
        const char* detail = "Diagnostic CRT callback is outside executable image memory") const;
    std::uint32_t reg(int id) const;
    void reg(int id, std::uint32_t value);

    std::vector<std::unique_ptr<std::byte, FreePages>> allocations_;
    std::unique_ptr<uc_engine, CloseCpu> engine_;
    std::vector<X86MemoryRegion> regions_;
    std::vector<X86MemoryRegion> file_views_;
    std::uint32_t file_view_base_{};
    struct PageRegion {
        std::uint32_t reserved;
        std::uint32_t committed;
        std::unique_ptr<std::byte, FreePages> backing;
    };
    std::map<std::uint32_t, PageRegion> page_regions_;
    std::uint32_t page_window_{};
    struct ExecutableRange {
        std::uint32_t base;
        std::size_t size;
    };
    std::vector<ExecutableRange> executable_image_;
    std::set<std::uint32_t> traps_;
    X86ThreadState initial_{};
    const std::uint64_t instruction_limit_;
    std::uint64_t remaining_;
    const bool timed_slices_;
    std::chrono::steady_clock::time_point slice_deadline_{};
    std::uint32_t hook_calls_{};
    std::vector<Block> block_cache_ = std::vector<Block>(block_cache_size);
    uc_hook step_hook_{};
    bool precise_{};
    std::optional<std::uint32_t> probed_size_; // Engaged while the engine only decodes instruction sizes.
    bool halt_requested_{};
    const std::uint32_t crt_heap_capacity_;
    const std::uint32_t heap_capacity_;
    struct Module {
        std::uint32_t base;
        std::uint32_t size;
        std::uint32_t entry;
    };
    std::vector<Module> modules_;
    struct PendingCall {
        ExportCall call;
        std::uint32_t esp;
        std::uint64_t remaining;
        std::uint64_t worker_instructions;
    };
    std::vector<std::uint32_t> module_targets_;
    std::vector<PendingCall> pending_calls_;
    std::vector<ExportCall> finished_calls_;
    std::function<void(const ExportCall&)> report_call_;
    std::uint64_t worker_instructions_{};
    std::uint32_t stack_base_{};
    std::uint32_t media_address_{};
    const bool full_d3d9_;
    std::uint32_t graphics_address_{};
    std::uint32_t teb_address_{};
    struct SliceProgress {
        std::uint32_t exit_code{};
        Block last{};
        Block last_prior_slice{};
        bool hit_trap{};
        bool exhausted{};
        bool timed_out{};
        bool needs_precise_mode{};
        std::optional<X86FaultAccess> memory_fault;
        X86ThreadState fault_state{};
        std::optional<ExecutionStop> execution_stop;
    };
    struct WorkerEnvironment {
        std::uint32_t stack_base;
        std::uint32_t teb_address;
        std::uint32_t gdt_address;
        std::span<std::byte> stack;
        std::span<std::byte> teb;
        std::span<std::byte> gdt;
        CpuContext context{};
        SliceProgress progress{};
        bool complete{};
    };
    SliceProgress progress_;
    std::vector<WorkerEnvironment> workers_;
    CpuContext initial_registers_;
    CpuContext suspended_registers_;
    bool worker_active_{};
    struct SortState {
        std::uint32_t base;
        std::uint32_t width;
        std::uint32_t count;
        std::uint32_t comparator;
        std::uint32_t index{1};
        std::uint32_t position{1};
    };
    struct CallbackFrame {
        std::uint32_t cursor{};
        std::uint32_t end{};
        std::uint32_t return_address;
        std::uint32_t entry_esp;
        std::uint32_t entry_eax;
        std::uint32_t active_target{};
        bool exit_callbacks{};
        std::optional<std::uint32_t> exit_status{};
        std::optional<SortState> sort{};
        CallbackCompletion completion{};
        std::uint32_t callback_return_esp{};
    };
    std::vector<CallbackFrame> callback_frames_;
    std::vector<std::uint32_t> exit_callbacks_;
    bool exit_callbacks_drained_{};
    bool crt_exit_completed_{};
};

DiagnosticCpu::Impl::Impl(const Pe32Image& image, std::span<const Pe32ImportThunk> imports,
                          std::uint64_t instruction_limit, bool vulkan_d3d9, bool instruction_budget_only,
                          std::uint32_t crt_heap_capacity, std::uint32_t worker_capacity,
                          std::span<const Pe32Image* const> modules, std::uint32_t heap_capacity, bool full_d3d9)
    : instruction_limit_(instruction_limit), remaining_(instruction_limit), timed_slices_(!instruction_budget_only),
      crt_heap_capacity_(crt_heap_capacity), heap_capacity_(heap_capacity), full_d3d9_(full_d3d9) {
    if (!remaining_) {
        throw std::invalid_argument("Instruction budget must be positive");
    }
    if (crt_heap_capacity_ < crt_heap_size || crt_heap_capacity_ > max_crt_heap_size ||
        crt_heap_capacity_ % page_size) {
        throw std::invalid_argument("CRT heap capacity must be page-aligned and between 4 and 64 MiB");
    }
    if (heap_capacity_ < heap_size || heap_capacity_ > max_crt_heap_size || heap_capacity_ % page_size) {
        throw std::invalid_argument("Process heap capacity must be page-aligned and between 4 and 64 MiB");
    }
    uc_engine* raw{};
    checked(uc_open(UC_ARCH_X86, UC_MODE_32, &raw), "Open x86 emulator");
    engine_.reset(raw);
    map_image(image);
    map_environment(image, vulkan_d3d9);
    map_traps(imports, image.unimplemented_imports());
    for (const auto* module : modules) {
        if (module->base() < module_window.begin || std::uint64_t{module->base()} + module->size() > module_window.end) {
            throw std::invalid_argument("A guest module is outside the diagnostic module window");
        }
        map_image(*module);
        map_traps({}, module->unimplemented_imports());
        const auto entry = module->entry_rva() ? module->base() + module->entry_rva() : 0;
        modules_.push_back({module->base(), module->size(), entry});
    }
    constexpr std::array file_view_bases{0x10000000u, 0xa0000000u, 0xc0000000u};
    const auto file_view_base = std::ranges::find_if(file_view_bases, [&](std::uint32_t base) {
        return base + Win32Thunks::file_view_limit <= image.base() ||
               base >= std::uint64_t{image.base()} + image.size();
    });
    if (file_view_base != file_view_bases.end()) {
        file_view_base_ = *file_view_base;
        file_views_.reserve(max_file_views + max_page_regions);
    }

    if (worker_capacity) {
        // X86Memory borrows the static region descriptors. Map all worker slots before publishing that view.
        map_worker_environments(worker_capacity);
        initial_registers_ = allocate_context(raw);
        suspended_registers_ = allocate_context(raw);
        checked(uc_context_save(raw, initial_registers_.get()), "Save initial x86 registers");
    }
    constexpr std::array page_windows{0x04000000u, 0x48000000u, 0xb0000000u};
    const auto page_window = std::ranges::find_if(page_windows, [&](std::uint32_t base) {
        return (base + page_window_size <= image.base() || base >= std::uint64_t{image.base()} + image.size()) &&
               std::ranges::none_of(regions_, [&](const X86MemoryRegion& region) {
                   return base + page_window_size > region.address && region.address + region.bytes.size() > base;
               });
    });
    page_window_ = page_window == page_windows.end() ? 0 : *page_window;
    std::ranges::sort(regions_, {}, &X86MemoryRegion::address);

    uc_hook memory_hook{};
    checked(uc_hook_add(raw, &step_hook_, UC_HOOK_BLOCK, reinterpret_cast<void*>(block), this, 1, 0),
            "Install block trace boundary");
    checked(uc_hook_add(raw, &memory_hook, UC_HOOK_MEM_INVALID, reinterpret_cast<void*>(bad_access), this, 1, 0),
            "Install guest memory diagnostics");
}

std::span<std::byte> DiagnosticCpu::Impl::map(std::uint32_t address, std::size_t size, std::uint32_t flags) {
    auto allocation = std::unique_ptr<std::byte, FreePages>(
        static_cast<std::byte*>(VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    if (!allocation) {
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "Allocate guest backing pages");
    }
    const std::span bytes(allocation.get(), size);
    allocations_.push_back(std::move(allocation));
    checked(uc_mem_map_ptr(engine_.get(), address, size, flags, bytes.data()), "Map guest pages");
    regions_.push_back({address, bytes, (flags & UC_PROT_WRITE) != 0});
    return bytes;
}

std::uint32_t DiagnosticCpu::Impl::map_read_only_file(std::span<const std::byte> contents) {
    if (!file_view_base_ || contents.empty() || contents.size() > Win32Thunks::file_view_limit ||
        file_views_.size() - committed_regions() == max_file_views) {
        return 0;
    }
    const auto rounded_size = (contents.size() + page_size - 1) / page_size * page_size;
    std::uint32_t address = file_view_base_;
    auto position = file_views_.begin();
    for (; position != file_views_.end(); ++position) {
        if (page_regions_.contains(position->address)) {
            continue;
        }
        if (address + rounded_size <= position->address) {
            break;
        }
        const auto end = position->address + static_cast<std::uint32_t>(position->bytes.size());
        address = (end + file_view_alignment - 1) / file_view_alignment * file_view_alignment;
    }
    if (address + rounded_size > file_view_base_ + Win32Thunks::file_view_limit) {
        return 0;
    }

    auto allocation = std::unique_ptr<std::byte, FreePages>(static_cast<std::byte*>(
        VirtualAlloc(nullptr, rounded_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    if (!allocation) {
        return 0;
    }
    // VirtualAlloc leaves zero padding beyond the logical view. Only checked file bytes are copied.
    std::ranges::copy(contents, allocation.get());
    const std::span bytes(allocation.get(), rounded_size);
    allocations_.push_back(std::move(allocation));
    const auto error = uc_mem_map_ptr(engine_.get(), address, bytes.size(), UC_PROT_READ, bytes.data());
    if (error != UC_ERR_OK) {
        allocations_.pop_back();
        if (error == UC_ERR_NOMEM) {
            return 0;
        }
        checked(error, "Map guest read-only file view");
    }
    insert_dynamic_region({address, bytes, false});
    return address;
}

bool DiagnosticCpu::Impl::unmap_file_view(std::uint32_t address) {
    const auto view = std::ranges::lower_bound(file_views_, address, {}, &X86MemoryRegion::address);
    if (view == file_views_.end() || view->address != address || page_regions_.contains(address)) {
        return false;
    }
    const auto allocation = std::ranges::find_if(allocations_, [&](const auto& entry) {
        return entry.get() == view->bytes.data();
    });
    if (allocation == allocations_.end()) {
        throw std::logic_error("Guest file view has no backing allocation");
    }
    checked(uc_mem_unmap(engine_.get(), address, view->bytes.size()), "Unmap guest file view");
    allocations_.erase(allocation);
    file_views_.erase(view);
    return true;
}

std::size_t DiagnosticCpu::Impl::committed_regions() const {
    return static_cast<std::size_t>(
        std::ranges::count_if(page_regions_, [](const auto& entry) { return entry.second.committed != 0; }));
}

void DiagnosticCpu::Impl::insert_dynamic_region(const X86MemoryRegion& region) {
    file_views_.insert(std::ranges::lower_bound(file_views_, region.address, {}, &X86MemoryRegion::address), region);
}

std::uint32_t DiagnosticCpu::Impl::allocate_pages(std::uint32_t& address, std::uint32_t size, bool commit) {
    if (!size) {
        return ERROR_INVALID_PARAMETER;
    }
    if (size > page_window_size || !page_window_) {
        return ERROR_NOT_ENOUGH_MEMORY;
    }
    auto base = address;
    if (!base) {
        const auto reserved = (size + page_size - 1) & ~(page_size - 1);
        base = page_window_;
        for (const auto& [start, region] : page_regions_) {
            if (reserved <= start - base) {
                break;
            }
            base = (start + region.reserved + file_view_alignment - 1) & ~(file_view_alignment - 1);
        }
        if (page_regions_.size() == max_page_regions || reserved > page_window_ + page_window_size - base) {
            return ERROR_NOT_ENOUGH_MEMORY;
        }
        auto backing = std::unique_ptr<std::byte, FreePages>(
            static_cast<std::byte*>(VirtualAlloc(nullptr, reserved, MEM_RESERVE, PAGE_READWRITE)));
        if (!backing) {
            return ERROR_NOT_ENOUGH_MEMORY;
        }
        page_regions_.emplace(base, PageRegion{reserved, 0, std::move(backing)});
    }
    if (commit) {
        auto position = page_regions_.upper_bound(base);
        if (position == page_regions_.begin()) {
            return ERROR_INVALID_ADDRESS;
        }
        --position;
        auto& [start, region] = *position;
        const auto begin = (base - start) & ~(page_size - 1);
        const auto end = (std::uint64_t{base - start} + size + page_size - 1) & ~std::uint64_t{page_size - 1};
        if (base - start >= region.reserved || end > region.reserved) {
            return ERROR_INVALID_ADDRESS;
        }
        if (begin > region.committed) {
            throw std::runtime_error("Diagnostic VirtualAlloc requires commits to extend the committed prefix");
        }
        if (end > region.committed) {
            const auto added = static_cast<std::uint32_t>(end) - region.committed;
            auto* const pages = region.backing.get() + region.committed;
            if (!VirtualAlloc(pages, added, MEM_COMMIT, PAGE_READWRITE)) {
                return ERROR_NOT_ENOUGH_MEMORY;
            }
            checked(uc_mem_map_ptr(engine_.get(), start + region.committed, added, UC_PROT_READ | UC_PROT_WRITE, pages),
                    "Commit guest pages");
            const std::span bytes(region.backing.get(), static_cast<std::size_t>(end));
            if (region.committed) {
                std::ranges::lower_bound(file_views_, start, {}, &X86MemoryRegion::address)->bytes = bytes;
            } else {
                insert_dynamic_region({start, bytes, true});
            }
            region.committed = static_cast<std::uint32_t>(end);
        }
        base = start + begin;
    }
    address = base;
    return ERROR_SUCCESS;
}

std::uint32_t DiagnosticCpu::Impl::release_pages(std::uint32_t address) {
    const auto region = page_regions_.find(address);
    if (region == page_regions_.end()) {
        return ERROR_INVALID_ADDRESS;
    }
    if (region->second.committed) {
        checked(uc_mem_unmap(engine_.get(), address, region->second.committed), "Release guest pages");
        file_views_.erase(std::ranges::lower_bound(file_views_, address, {}, &X86MemoryRegion::address));
    }
    page_regions_.erase(region);
    return ERROR_SUCCESS;
}

void DiagnosticCpu::Impl::map_image(const Pe32Image& image) {
    std::size_t offset = 0;
    while (offset < image.size()) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(image.data() + offset, &info, sizeof(info))) {
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "Query mapped PE32 pages");
        }
        const auto end = reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize;
        const auto size = std::min<std::size_t>(end - reinterpret_cast<std::uintptr_t>(image.data() + offset),
                                               image.size() - offset);
        if (const auto flags = permissions(info.Protect); info.State == MEM_COMMIT && flags) {
            const auto base = image.base() + static_cast<std::uint32_t>(offset);
            const auto bytes = map(base, size, flags);
            if (flags & UC_PROT_EXEC) {
                executable_image_.push_back({base, size});
            }
            std::memcpy(bytes.data(), image.data() + offset, size);
        }
        offset += size;
    }
}

void DiagnosticCpu::Impl::map_environment(const Pe32Image& image, bool vulkan_d3d9) {
    const auto standard_size = 0x200000u + media_size + heap_capacity_ + crt_heap_capacity_;
    const auto graphics_capacity = vulkan_d3d9 ? (full_d3d9_ ? full_graphics_size : graphics_size) : 0;
    const auto environment_size = standard_size + graphics_capacity;
    constexpr std::array candidates{0x70000000u, 0x60000000u, 0x50000000u, 0x30000000u};
    const auto candidate = std::ranges::find_if(candidates, [&](auto base) {
        return std::uint64_t{base} + environment_size <= image.base() ||
               base >= std::uint64_t{image.base()} + image.size();
    });
    if (candidate == candidates.end()) {
        throw std::runtime_error("No address range is available for the diagnostic stack and arena");
    }
    stack_base_ = *candidate;
    media_address_ = stack_base_ + 0x200000;
    teb_address_ = stack_base_ + 0x100000;
    const auto peb = teb_address_ + page_size;
    const auto gdt = peb + page_size;
    constexpr auto rw = UC_PROT_READ | UC_PROT_WRITE;
    const auto stack = map(stack_base_, stack_size, rw);
    const auto teb = map(teb_address_, page_size, rw);
    const auto peb_pages = map(peb, page_size, rw);
    const auto gdt_pages = map(gdt, page_size, UC_PROT_READ);
    map(crt_data_address(), page_size, rw);
    map(diagnostic_crt_data_exports, page_size, rw);
    map(crt_arguments_address(), crt_arguments_size, rw);
    map(com_address(), com_size, rw);
    map(media_address_, media_size, rw);
    map(media_address_ + media_size, heap_capacity_, rw);
    map(media_address_ + media_size + heap_capacity_, crt_heap_capacity_, rw);
    if (vulkan_d3d9) {
        graphics_address_ = stack_base_ + standard_size;
        map(graphics_address_, graphics_capacity, rw);
    }

    const auto frame = stack_size - (image.is_dll() ? 16 : 4);
    write32(stack, frame, diagnostic_return);
    if (image.is_dll()) {
        write32(stack, frame + 4, image.base());
        write32(stack, frame + 8, DLL_PROCESS_ATTACH);
    }
    write32(teb, 0, 0xffffffff);
    write32(teb, 4, stack_base_ + stack_size);
    write32(teb, 8, stack_base_);
    write32(teb, 0x18, teb_address_);
    write32(teb, 0x30, peb);
    write32(peb_pages, 8, image.base());

    set_segments(gdt_pages, gdt, teb_address_);
    reg(UC_X86_REG_EFLAGS, 0x202);
    constexpr x86::X87State x87_reset{};
    reg(UC_X86_REG_FPCW, x87_reset.control);
    reg(UC_X86_REG_FPSW, x87_reset.status);
    reg(UC_X86_REG_FPTAG, x87_reset.tag);
    reg(UC_X86_REG_MXCSR, x86::SseState{}.mxcsr);

    initial_.esp = stack_base_ + static_cast<std::uint32_t>(frame);
    initial_.eip = image.base() + image.entry_rva();
    if (!image.entry_rva()) {
        initial_.eip = diagnostic_return;
    }
}

void DiagnosticCpu::Impl::set_segments(std::span<std::byte> gdt_pages, std::uint32_t gdt,
                                       std::uint32_t teb) {
    const std::array<std::uint64_t, 4> descriptors{0, segment(0, 0x9b), segment(0, 0x93), segment(teb, 0x93)};
    std::memcpy(gdt_pages.data(), descriptors.data(), sizeof(descriptors));
    uc_x86_mmr gdtr{};
    gdtr.base = gdt;
    gdtr.limit = sizeof(descriptors) - 1;
    checked(uc_reg_write(engine_.get(), UC_X86_REG_GDTR, &gdtr), "Set x86 descriptor table");
    reg(UC_X86_REG_CS, 8);
    reg(UC_X86_REG_DS, 16);
    reg(UC_X86_REG_ES, 16);
    reg(UC_X86_REG_SS, 16);
    reg(UC_X86_REG_FS, 24);
}

void DiagnosticCpu::Impl::map_worker_environments(std::uint32_t capacity) {
    if (capacity > max_worker_slots) {
        throw std::invalid_argument("The diagnostic worker capacity must be at most 64");
    }
    const auto extent = capacity * worker_slot_size;
    constexpr std::array candidates{0x20000000u, 0x40000000u, 0x80000000u, 0xe0000000u};
    const auto overlaps = [extent](std::uint32_t base, std::uint32_t other, std::size_t size) {
        return std::uint64_t{base} + extent > other && std::uint64_t{other} + size > base;
    };
    const auto available = std::ranges::find_if(candidates, [&](std::uint32_t base) {
        return !std::ranges::any_of(regions_, [&](const X86MemoryRegion& region) {
            return overlaps(base, region.address, region.bytes.size());
        }) && (!file_view_base_ || !overlaps(base, file_view_base_, Win32Thunks::file_view_limit));
    });
    if (available == candidates.end()) {
        throw std::runtime_error("No address range is available for diagnostic workers");
    }

    workers_.reserve(capacity);
    constexpr auto rw = UC_PROT_READ | UC_PROT_WRITE;
    for (std::uint32_t slot = 0; slot < capacity; ++slot) {
        // Unmapped pages on both sides of the stack catch boundary accesses.
        const auto stack_address = *available + slot * worker_slot_size + page_size;
        const auto teb_address = stack_address + stack_size + page_size;
        const auto gdt_address = teb_address + page_size;
        workers_.push_back({stack_address, teb_address, gdt_address, map(stack_address, stack_size, rw),
                            map(teb_address, page_size, rw), map(gdt_address, page_size, UC_PROT_READ)});
    }
}

DiagnosticCpu::WorkerStart DiagnosticCpu::Impl::create_worker(
    std::uint32_t entry, std::uint32_t argument, std::uint32_t guest_id) {
    if (worker_active_) {
        throw std::logic_error("Cannot create a worker during worker dispatch");
    }
    if (!guest_id) {
        throw std::invalid_argument("A diagnostic worker requires a guest thread ID");
    }
    require_executable_target(entry, "Diagnostic worker entry is outside executable image memory");
    const auto unused = std::ranges::find_if(workers_, [](const auto& worker) {
        return !worker.context || worker.complete;
    });
    if (unused == workers_.end()) {
        throw std::runtime_error("No diagnostic worker slot is available");
    }
    auto& worker = *unused;
    // A finished worker releases its slot. The next one starts with a clean stack and TEB.
    worker.progress = {};
    worker.complete = false;
    std::ranges::fill(worker.stack, std::byte{});
    std::ranges::fill(worker.teb, std::byte{});
    const auto frame = stack_size - 8;
    write32(worker.stack, frame, diagnostic_return);
    write32(worker.stack, frame + 4, argument);
    write32(worker.teb, 0, UINT32_MAX);
    write32(worker.teb, 4, worker.stack_base + stack_size);
    write32(worker.teb, 8, worker.stack_base);
    write32(worker.teb, 0x18, worker.teb_address);
    write32(worker.teb, 0x24, guest_id);
    write32(worker.teb, 0x30, teb_address_ + page_size);

    auto context = allocate_context(engine_.get());
    {
        const RegisterContextSwitch activate(engine_.get(), suspended_registers_.get(), initial_registers_.get());
        set_segments(worker.gdt, worker.gdt_address, worker.teb_address);
        reg(UC_X86_REG_ESP, worker.stack_base + frame);
        reg(UC_X86_REG_EIP, entry);
        checked(uc_context_save(engine_.get(), context.get()), "Save diagnostic worker registers");
    }
    worker.context = std::move(context);

    X86ThreadState entry_state{};
    entry_state.eip = entry;
    entry_state.esp = worker.stack_base + frame;
    return {static_cast<std::size_t>(unused - workers_.begin()), entry_state};
}

DiagnosticCpu::WorkerSlice DiagnosticCpu::Impl::step_worker(WorkerStart& worker, const WorkerImport& dispatch) {
    auto& active = workers_.at(worker.slot);
    if (worker_active_ || !active.context || active.complete || !callback_frames_.empty() || crt_exit_completed_) {
        throw std::logic_error("Diagnostic worker context is unavailable");
    }
    if (worker.thread.esp < active.stack_base || worker.thread.esp > active.stack_base + stack_size) {
        throw X86MemoryFault("Diagnostic worker ESP is outside its stack",
                             {X86MemoryAccess::read, worker.thread.esp, 0});
    }
    const RegisterContextSwitch activate(engine_.get(), suspended_registers_.get(), active.context.get());
    struct ActiveWorker {
        Impl& cpu;
        SliceProgress& worker_progress;
        ActiveWorker(Impl& engine, SliceProgress& progress) : cpu(engine), worker_progress(progress) {
            cpu.worker_active_ = true;
            std::swap(cpu.progress_, worker_progress);
        }
        ~ActiveWorker() {
            std::swap(cpu.progress_, worker_progress);
            cpu.worker_active_ = false;
        }
    } activity(*this, active.progress);

    try {
        const auto guest = memory();
        auto next = step(worker.thread, guest, active.teb_address);
        if (dispatch && next.kind == GuestStepKind::import_call) {
            const auto import = worker.thread.eip;
            switch (dispatch(worker.thread, guest)) {
            case WorkerImportResult::completed:
                if (worker.thread.eip == import) {
                    throw std::logic_error("Diagnostic worker thunk did not advance its guest frame");
                }
                next = {GuestStepKind::advance};
                break;
            case WorkerImportResult::pending:
                break;
            case WorkerImportResult::exited:
                progress_.exit_code = worker.thread.eax;
                next = {GuestStepKind::halt};
                break;
            }
        }
        checked(uc_context_save(engine_.get(), active.context.get()), "Save diagnostic worker registers");
        active.complete = next.kind == GuestStepKind::halt;
        return {next, progress_.exit_code, progress_.execution_stop};
    } catch (...) {
        active.complete = true;
        throw;
    }
}

void DiagnosticCpu::Impl::map_traps(std::span<const Pe32ImportThunk> imports,
                                    std::span<const Pe32UnimplementedImport> unresolved) {
    traps_.insert(diagnostic_return & ~(page_size - 1));
    for (const auto& entry : imports) {
        traps_.insert(entry.guest_address & ~(page_size - 1));
    }
    for (const auto& entry : unresolved) {
        traps_.insert(entry.guest_address & ~(page_size - 1));
    }
    for (std::uint32_t table = 1; table <= 4; ++table) {
        traps_.insert(media_thunk_base + table * page_size);
    }
    if (graphics_address_) {
        const auto pages = full_d3d9_ ? Win32D3d9::full_thunk_pages() : Win32D3d9::thunk_pages();
        traps_.insert(pages.begin(), pages.end());
    }
    for (const auto page : traps_) {
        if (std::ranges::find(regions_, page, &X86MemoryRegion::address) != regions_.end()) {
            continue;
        }
        const auto bytes = map(page, page_size, UC_PROT_READ | UC_PROT_EXEC);
        std::ranges::fill(bytes, std::byte{0xcc});
    }
}

// Import traps come first, so an import that follows the last budgeted instruction still dispatches.
bool DiagnosticCpu::Impl::stop_before(uc_engine* engine, std::uint32_t address) noexcept {
    if (address >= first_thunk_page && traps_.contains(address & ~(page_size - 1))) {
        progress_.hit_trap = true;
    } else if (timed_slices_ && (++hook_calls_ & (timeout_check_interval - 1)) == 0 &&
               std::chrono::steady_clock::now() >= slice_deadline_) {
        progress_.timed_out = true;
    } else {
        return false;
    }
    uc_emu_stop(engine);
    return true;
}

// Guest code pages are never writable, so a block's instruction count depends only on its address and size.
void DiagnosticCpu::Impl::block(uc_engine* engine, std::uint64_t address, std::uint32_t size, void* opaque) noexcept {
    auto& self = *static_cast<Impl*>(opaque);
    const auto start = static_cast<std::uint32_t>(address);
    // The engine finishes a block after a rejected store. Nothing beyond the fault counts as executed.
    if (self.progress_.memory_fault || self.stop_before(engine, start)) {
        return;
    }
    auto& known = self.block_cache_[(start ^ (start >> 16)) % block_cache_size];
    if (!known.count || known.address != start || known.size != size) {
        // The running block is already translated, so this only looks it up.
        uc_tb translated{};
        if (uc_ctl_request_cache(engine, address, &translated) != UC_ERR_OK || translated.pc != address ||
            translated.size != size || !translated.icount) {
            self.progress_.needs_precise_mode = true;
            uc_emu_stop(engine);
            return;
        }
        known = {start, translated.size, translated.icount};
    }
    if (self.remaining_ < known.count + precise_budget) {
        self.progress_.needs_precise_mode = true;
        uc_emu_stop(engine);
        return;
    }
    // Call targets and return addresses always start a block.
    if (self.report_call_ && !self.worker_active_) {
        self.watch_module_call(start);
    }
    self.progress_.last = known;
    self.remaining_ -= known.count;
    self.worker_instructions_ += self.worker_active_ ? known.count : 0;
}

void DiagnosticCpu::Impl::instruction(uc_engine* engine, std::uint64_t address, std::uint32_t size,
                                      void* opaque) noexcept {
    auto& self = *static_cast<Impl*>(opaque);
    if (self.probed_size_) {
        self.probed_size_ = size;
        uc_emu_stop(engine);
        return;
    }
    const auto start = static_cast<std::uint32_t>(address);
    if (self.progress_.memory_fault || self.stop_before(engine, start)) {
        return;
    }
    if (!self.remaining_) {
        self.progress_.exhausted = true;
        uc_emu_stop(engine);
        return;
    }
    if (self.report_call_ && !self.worker_active_) {
        self.watch_module_call(start);
    }
    self.progress_.last = {start, static_cast<std::uint16_t>(size), 1};
    --self.remaining_;
    self.worker_instructions_ += self.worker_active_;
}

void DiagnosticCpu::Impl::enter_precise_mode() {
    if (precise_) {
        return;
    }
    checked(uc_hook_del(engine_.get(), step_hook_), "Remove block trace boundary");
    checked(uc_hook_add(engine_.get(), &step_hook_, UC_HOOK_CODE, reinterpret_cast<void*>(instruction), this, 1, 0),
            "Install instruction trace boundary");
    checked(uc_ctl_flush_tb(engine_.get()), "Discard translated guest blocks");
    precise_ = true;
}

// Finds the last instruction of an executed block by decoding its predecessors. Only stop reports need it.
std::uint32_t DiagnosticCpu::Impl::last_address(const Block& executed) {
    auto address = executed.address;
    if (executed.count <= 1) {
        return address;
    }
    enter_precise_mode();
    const auto saved_eip = reg(UC_X86_REG_EIP);
    for (std::uint32_t index = 1; index < executed.count; ++index) {
        probed_size_ = 0;
        checked(uc_emu_start(engine_.get(), address, 0, 0, 0), "Decode guest instruction");
        address += *probed_size_;
    }
    probed_size_.reset();
    reg(UC_X86_REG_EIP, saved_eip);
    return address;
}

void DiagnosticCpu::Impl::attach_module(X86ThreadState& thread, const X86Memory& memory, std::size_t index,
                                        X86ThreadState entry) {
    while (index < modules_.size() && !modules_[index].entry) {
        ++index;
    }
    if (index == modules_.size()) {
        thread.eax = entry.eax;
        thread.eip = entry.eip;
        return;
    }
    // A nonzero reserved argument marks a load-time attach.
    const std::array<std::uint32_t, 3> arguments{modules_[index].base, DLL_PROCESS_ATTACH, 1};
    begin_stdcall_callback(thread, memory, modules_[index].entry, arguments,
                           [this, index, entry](X86ThreadState& attached, const X86Memory& guest) {
        if (!attached.eax) {
            throw std::runtime_error(std::format("The guest module at {} refused DLL_PROCESS_ATTACH",
                                                 hex32(modules_[index].base)));
        }
        attach_module(attached, guest, index + 1, entry);
    });
}

void DiagnosticCpu::Impl::trace_module_calls(std::vector<std::uint32_t> targets,
                                             std::function<void(const ExportCall&)> report) {
    std::ranges::sort(targets);
    module_targets_ = std::move(targets);
    report_call_ = std::move(report);
}

void DiagnosticCpu::Impl::watch_module_call(std::uint32_t address) noexcept {
    const auto inside = [this](std::uint32_t value) {
        return std::ranges::any_of(modules_, [value](const Module& module) {
            return value - module.base < module.size;
        });
    };
    const bool returning = !pending_calls_.empty() && pending_calls_.back().call.return_address == address;
    if (!returning && (!inside(address) || !std::ranges::binary_search(module_targets_, address))) {
        return;
    }
    std::uint32_t esp{};
    uc_reg_read(engine_.get(), UC_X86_REG_ESP, &esp);
    if (returning) {
        auto& pending = pending_calls_.back();
        if (esp <= pending.esp) {
            return;
        }
        uc_reg_read(engine_.get(), UC_X86_REG_EAX, &pending.call.result);
        pending.call.instructions = pending.remaining - remaining_ -
                                    (worker_instructions_ - pending.worker_instructions);
        finished_calls_.push_back(pending.call);
        pending_calls_.pop_back();
        return;
    }
    std::array<std::uint32_t, 12> frame{};
    for (std::size_t index = 0; index < frame.size(); ++index) {
        uc_mem_read(engine_.get(), esp + 4 * index, &frame[index], sizeof(frame[index]));
    }
    if (inside(frame[0])) {
        return;
    }
    PendingCall pending{{address, frame[0], 0, 0, {}}, esp, remaining_, worker_instructions_};
    std::ranges::copy(std::span(frame).subspan(1), pending.call.arguments.begin());
    pending_calls_.push_back(pending);
}

bool DiagnosticCpu::Impl::bad_access(uc_engine*, uc_mem_type type, std::uint64_t address, int size,
                                      std::int64_t, void* opaque) noexcept {
    auto& self = *static_cast<Impl*>(opaque);
    if (self.progress_.memory_fault) {
        return false;
    }
    const auto access = type == UC_MEM_FETCH_UNMAPPED || type == UC_MEM_FETCH_PROT ? X86MemoryAccess::execute :
                        type == UC_MEM_WRITE_UNMAPPED || type == UC_MEM_WRITE_PROT ? X86MemoryAccess::write :
                        X86MemoryAccess::read;
    self.progress_.memory_fault = X86FaultAccess{access, static_cast<std::uint32_t>(address), static_cast<std::size_t>(size)};
    // The rest of a faulting block may still run. Keep the registers of the rejected access.
    auto& state = self.progress_.fault_state;
    uc_reg_read(self.engine_.get(), UC_X86_REG_EIP, &state.eip);
    uc_reg_read(self.engine_.get(), UC_X86_REG_EAX, &state.eax);
    uc_reg_read(self.engine_.get(), UC_X86_REG_ESP, &state.esp);
    return false;
}

std::uint32_t DiagnosticCpu::Impl::reg(int id) const {
    std::uint32_t result{};
    checked(uc_reg_read(engine_.get(), id, &result), "Read x86 register");
    return result;
}

void DiagnosticCpu::Impl::reg(int id, std::uint32_t value) {
    checked(uc_reg_write(engine_.get(), id, &value), "Write x86 register");
}

std::uint32_t DiagnosticCpu::Impl::control_fp(std::uint32_t value, std::uint32_t mask) {
    struct Field {
        std::uint32_t crt_mask, x87_mask, crt, x87;
    };
    constexpr std::array fields{
        Field{0x00030000, 0x0300, 0x00000000, 0x0300}, Field{0x00030000, 0x0300, 0x00010000, 0x0200},
        Field{0x00030000, 0x0300, 0x00020000, 0x0000}, Field{0x00000300, 0x0c00, 0x00000000, 0x0000},
        Field{0x00000300, 0x0c00, 0x00000100, 0x0400}, Field{0x00000300, 0x0c00, 0x00000200, 0x0800},
        Field{0x00000300, 0x0c00, 0x00000300, 0x0c00},
    };
    constexpr std::uint32_t crt_all_exceptions_masked = 0x0008001f;
    constexpr std::uint32_t crt_supported = crt_all_exceptions_masked | 0x00030300;
    const auto control = reg(UC_X86_REG_FPCW);
    const auto crt_field = [](std::uint32_t word, const Field& field) { return (word & field.x87_mask) == field.x87; };
    const auto mxcsr_controls = reg(UC_X86_REG_MXCSR) & ~mxcsr_status_mask;
    if ((control & ~std::uint32_t{0x0f00}) != (x86::X87State{}.control & ~std::uint32_t{0x0f00}) ||
        mxcsr_controls != x86::SseState{}.mxcsr) {
        throw std::runtime_error("Diagnostic _controlfp supports the default exception and SSE controls");
    }
    std::uint32_t result = crt_all_exceptions_masked;
    for (const auto& field : fields) {
        if (crt_field(control, field)) {
            result |= field.crt;
        }
    }
    result = (result & ~mask) | (value & mask & crt_supported);
    // The engine cannot deliver the faults that an unmasked x87 exception would raise.
    if ((result & crt_all_exceptions_masked) != crt_all_exceptions_masked || (value & mask & ~crt_supported) ||
        (result & 0x00030000) == 0x00030000) {
        throw std::runtime_error("Unsupported diagnostic _controlfp mask or precision");
    }
    auto updated = control;
    for (const auto& field : fields) {
        if ((result & field.crt_mask) == field.crt) {
            updated = (updated & ~field.x87_mask) | field.x87;
        }
    }
    reg(UC_X86_REG_FPCW, updated);
    return result;
}

DiagnosticCpu::X87Return DiagnosticCpu::Impl::push_x87_return(double value) {
    const auto environment = read_x87_environment(engine_.get());
    if (environment.pending()) {
        return X87Return::pending_exception;
    }
    const auto slot = (environment.top() + 7u) & 7u;
    const auto slot_tag = 3u << (2u * slot);
    if ((environment.tag & slot_tag) != slot_tag) {
        return X87Return::stack_full;
    }

    // FP registers are physical; the tag write only changes whether a slot is empty.
    alignas(std::uint64_t) auto extended = encode_binary64(value);
    auto status = static_cast<std::uint16_t>((environment.status & ~(x87_top_mask | x87_condition_c1)) |
                                             (slot << x87_top_shift));
    auto tag = static_cast<std::uint16_t>(environment.tag & ~slot_tag);
    const std::array<int, 3> write_ids{UC_X86_REG_FP0 + static_cast<int>(slot), UC_X86_REG_FPTAG, UC_X86_REG_FPSW};
    const std::array<void*, 3> write_values{extended.data(), &tag, &status};
    checked(uc_reg_write_batch(engine_.get(), write_ids.data(), write_values.data(), 3), "Push guest x87 return value");
    return X87Return::pushed;
}

DiagnosticCpu::X87Power DiagnosticCpu::Impl::evaluate_x87_power() {
    const auto environment = read_x87_environment(engine_.get());
    if (environment.pending()) {
        return X87Power::pending_exception;
    }
    const auto exponent_slot = environment.top();
    const auto base_slot = (exponent_slot + 1u) & 7u;
    const auto exponent_tag = 3u << (2u * exponent_slot);
    const auto base_tag = 3u << (2u * base_slot);
    if ((environment.tag & exponent_tag) == exponent_tag || (environment.tag & base_tag) == base_tag) {
        return X87Power::stack_underflow;
    }
    // The diagnostic profile uses masked exceptions and nearest rounding with either CRT precision setting.
    auto mxcsr = reg(UC_X86_REG_MXCSR);
    if ((environment.control != 0x027f && environment.control != 0x037f) ||
        (mxcsr & ~mxcsr_status_mask) != x86::SseState{}.mxcsr) {
        return X87Power::control_profile;
    }

    alignas(std::uint64_t) X87Bytes exponent_bytes{};
    alignas(std::uint64_t) X87Bytes base_bytes{};
    const auto exponent_id = UC_X86_REG_FP0 + static_cast<int>(exponent_slot);
    const auto base_id = UC_X86_REG_FP0 + static_cast<int>(base_slot);
    const std::array<int, 2> operand_ids{exponent_id, base_id};
    std::array<void*, 2> operands{exponent_bytes.data(), base_bytes.data()};
    checked(uc_reg_read_batch(engine_.get(), operand_ids.data(), operands.data(), 2), "Read guest x87 power operands");
    const auto exponent = decode_exact_binary64(exponent_bytes);
    const auto base = decode_exact_binary64(base_bytes);
    if (!base || !exponent) {
        return X87Power::numeric_profile;
    }
    // MSVCR71 returns these normalized values unchanged at exponent one and raises SSE precision.
    const bool normalized_identity = *exponent == 1.0 &&
        (std::ranges::binary_search(normalized_byte_inputs.divided, *base) ||
         std::ranges::binary_search(normalized_byte_inputs.rounded_product, *base) ||
         std::ranges::binary_search(normalized_byte_inputs.unrounded_product, *base));
    const auto result = normalized_identity ? base : exact_binary64_power(*base, *exponent);
    if (!result) {
        return X87Power::numeric_profile;
    }

    // Pop the exponent and replace the base, which becomes the new logical ST(0).
    alignas(std::uint64_t) auto extended = encode_binary64(*result);
    auto tag = static_cast<std::uint16_t>((environment.tag | exponent_tag) & ~base_tag);
    auto status = static_cast<std::uint16_t>((environment.status & ~(x87_top_mask | x87_condition_c1)) |
                                             (base_slot << x87_top_shift));
    mxcsr |= mxcsr_precision;
    const std::array<int, 4> write_ids{base_id, UC_X86_REG_FPTAG, UC_X86_REG_FPSW, UC_X86_REG_MXCSR};
    const std::array<void*, 4> write_values{extended.data(), &tag, &status, &mxcsr};
    checked(uc_reg_write_batch(engine_.get(), write_ids.data(), write_values.data(), normalized_identity ? 4 : 3),
            "Commit guest x87 power result");
    return X87Power::completed;
}

X87Bytes DiagnosticCpu::Impl::read_x87_operand(unsigned index) const {
    const auto environment = read_x87_environment(engine_.get());
    const auto slot = (environment.top() + index) & 7u;
    if (environment.pending()) {
        throw std::runtime_error("The guest x87 unit has a pending exception");
    }
    if (((environment.tag >> (2u * slot)) & 3u) == 3u) {
        throw std::runtime_error("The guest x87 stack has too few operands");
    }
    alignas(std::uint64_t) X87Bytes bytes{};
    checked(uc_reg_read(engine_.get(), UC_X86_REG_FP0 + static_cast<int>(slot), bytes.data()), "Read guest x87 operand");
    return bytes;
}

void DiagnosticCpu::Impl::pop_x87(unsigned count, std::optional<double> result) {
    const auto environment = read_x87_environment(engine_.get());
    std::uint32_t tag = environment.tag;
    for (unsigned index = 0; index < count; ++index) {
        tag |= 3u << (2u * ((environment.top() + index) & 7u));
    }
    const auto top = (environment.top() + count) & 7u;
    auto new_tag = static_cast<std::uint16_t>(tag);
    auto status = static_cast<std::uint16_t>((environment.status & ~(x87_top_mask | x87_condition_c1)) |
                                             (top << x87_top_shift));
    checked(uc_reg_write(engine_.get(), UC_X86_REG_FPTAG, &new_tag), "Pop guest x87 operands");
    checked(uc_reg_write(engine_.get(), UC_X86_REG_FPSW, &status), "Pop guest x87 operands");
    if (result && push_x87_return(*result) != X87Return::pushed) {
        throw std::logic_error("The guest x87 result has no free register");
    }
}

void DiagnosticCpu::Impl::begin_initializers(X86ThreadState& thread, const X86Memory& memory) {
    require_main_callback_context();
    const auto frame = memory.read(thread.esp, 3 * sizeof(std::uint32_t));
    const auto begin = read32(frame, 4);
    const auto end = read32(frame, 8);
    if (end < begin || ((begin | end) % sizeof(std::uint32_t)) != 0 ||
        (end - begin) / sizeof(std::uint32_t) > max_callback_entries) {
        throw std::runtime_error("Invalid diagnostic _initterm initializer table");
    }
    if (callback_frames_.size() == max_callback_depth) {
        throw std::runtime_error("Diagnostic _initterm nesting limit exceeded");
    }
    callback_frames_.push_back({begin, end, read32(frame), thread.esp, thread.eax});
    advance_callbacks(thread, memory);
}

std::uint32_t DiagnosticCpu::Impl::register_exit_callback(std::uint32_t target) {
    require_main_callback_context();
    if (!target || exit_callbacks_.size() == max_callback_entries) {
        return 0;
    }
    require_executable_target(target);
    if (!exit_callbacks_drained_) {
        exit_callbacks_.push_back(target);
    }
    return target;
}

void DiagnosticCpu::Impl::begin_exit_callbacks(X86ThreadState& thread, const X86Memory& memory, bool terminate) {
    require_main_callback_context();
    if (callback_frames_.size() == max_callback_depth ||
        std::ranges::any_of(callback_frames_, &CallbackFrame::exit_callbacks)) {
        throw std::runtime_error("Unsupported recursive diagnostic CRT exit callback traversal");
    }
    const auto call = memory.read(thread.esp, terminate ? 8 : 4);
    const auto return_address = read32(call);
    const auto exit_status = terminate ? std::optional{read32(call, 4)} : std::nullopt;
    if (exit_callbacks_drained_) {
        if (exit_status) {
            progress_.exit_code = *exit_status;
            crt_exit_completed_ = true;
        } else {
            thread.esp += 4;
            thread.eip = return_address;
        }
        return;
    }
    callback_frames_.push_back({.return_address = return_address, .entry_esp = thread.esp, .entry_eax = thread.eax,
                                .exit_callbacks = true, .exit_status = exit_status});
    advance_callbacks(thread, memory);
}

void DiagnosticCpu::Impl::begin_qsort(X86ThreadState& thread, const X86Memory& memory) {
    require_main_callback_context();
    constexpr std::uint32_t entry_size = 5 * sizeof(std::uint32_t);
    const auto entry_end = std::uint64_t{thread.esp} + entry_size;
    if (entry_end > x86_abi::address_limit) {
        throw X86MemoryFault("Guest qsort frame wraps the address space",
                             {X86MemoryAccess::read, thread.esp, entry_size});
    }
    const auto entry = memory.read(thread.esp, entry_size);
    const auto continuation = read32(entry);
    const auto base = read32(entry, 4);
    const auto count = read32(entry, 8);
    const auto width = read32(entry, 12);
    const auto comparator = read32(entry, 16);
    if (count < 2 || !width) {
        thread.eip = continuation;
        thread.esp += 4;
        return;
    }
    const auto bytes = std::uint64_t{count} * width;
    if (bytes > x86_abi::address_limit - base) {
        throw X86MemoryFault("Guest qsort record range wraps the address space",
                             {X86MemoryAccess::write, base, static_cast<std::size_t>(bytes)});
    }
    if (count > max_sort_records || bytes > max_sort_bytes) {
        throw std::runtime_error("Diagnostic qsort exceeds record count or byte limit");
    }
    if (callback_frames_.size() == max_callback_depth) {
        throw std::runtime_error("Diagnostic qsort nesting limit exceeded");
    }
    if (thread.esp < comparator_frame_size) {
        throw X86MemoryFault("Guest qsort comparator frame wraps the address space",
                             {X86MemoryAccess::write, thread.esp, comparator_frame_size});
    }
    if (base < entry_end && std::uint64_t{base} + bytes > thread.esp - comparator_frame_size) {
        throw std::runtime_error("Diagnostic qsort record range overlaps its call frame");
    }
    static_cast<void>(memory.write(base, static_cast<std::size_t>(bytes)));
    callback_frames_.push_back({.return_address = continuation, .entry_esp = thread.esp, .entry_eax = thread.eax,
                                .sort = SortState{base, width, count, comparator}});
    advance_callbacks(thread, memory);
}

void DiagnosticCpu::Impl::begin_stdcall_callback(X86ThreadState& thread, const X86Memory& memory,
                                                 std::uint32_t target, std::span<const std::byte> first_argument,
                                                 std::uint32_t argument,
                                                 CallbackCompletion completion) {
    require_main_callback_context();
    const auto argument_frame_size = (first_argument.empty() ? 2u : 3u) * sizeof(std::uint32_t);
    require_executable_target(target, first_argument.empty()
        ? "Diagnostic CRT callback is outside executable image memory"
        : "Diagnostic stdcall callback is outside executable image memory");
    if (callback_frames_.size() == max_callback_depth || !completion ||
        first_argument.size() % sizeof(std::uint32_t) ||
        first_argument.size() >= x86_abi::address_limit - argument_frame_size) {
        throw std::logic_error("Invalid diagnostic stdcall callback request");
    }
    const auto frame_size = static_cast<std::uint32_t>(argument_frame_size + first_argument.size());
    if (thread.esp < frame_size) {
        throw X86MemoryFault("Guest stdcall callback frame wraps the address space",
                             {X86MemoryAccess::write, thread.esp, frame_size});
    }
    if (std::uint64_t{thread.esp} + sizeof(std::uint32_t) >= x86_abi::address_limit) {
        throw X86MemoryFault("Guest stdcall caller frame wraps the address space",
                             {X86MemoryAccess::read, thread.esp, sizeof(std::uint32_t)});
    }
    const auto caller_return = read32(memory.read(thread.esp, sizeof(std::uint32_t)));
    const auto callback_esp = thread.esp - frame_size;
    const auto return_esp = thread.esp - static_cast<std::uint32_t>(first_argument.size());
    const auto stack = memory.write(callback_esp, frame_size);
    callback_frames_.push_back({.return_address = caller_return, .entry_esp = thread.esp, .entry_eax = thread.eax,
                                .active_target = target, .completion = std::move(completion),
                                .callback_return_esp = return_esp});
    write32(stack, 0, callback_return);
    if (!first_argument.empty()) {
        write32(stack, sizeof(std::uint32_t), return_esp);
        std::ranges::copy(first_argument, stack.subspan(argument_frame_size).begin());
    }
    write32(stack, argument_frame_size - sizeof(std::uint32_t), argument);
    thread.esp = callback_esp;
    thread.eip = target;
}

void DiagnosticCpu::Impl::begin_stdcall_callback(X86ThreadState& thread, const X86Memory& memory,
                                                 std::uint32_t target, std::span<const std::uint32_t> arguments,
                                                 CallbackCompletion completion) {
    require_main_callback_context();
    require_executable_target(target, "Diagnostic stdcall callback is outside executable image memory");
    if (callback_frames_.size() == max_callback_depth || !completion || arguments.size() > 16) {
        throw std::logic_error("Invalid diagnostic stdcall callback request");
    }
    const auto frame_size = static_cast<std::uint32_t>((arguments.size() + 1) * sizeof(std::uint32_t));
    if (thread.esp < frame_size) {
        throw X86MemoryFault("Guest stdcall callback frame wraps the address space",
                             {X86MemoryAccess::write, thread.esp, frame_size});
    }
    const auto caller_return = read32(memory.read(thread.esp, sizeof(std::uint32_t)));
    const auto stack = memory.write(thread.esp - frame_size, frame_size);
    callback_frames_.push_back({.return_address = caller_return, .entry_esp = thread.esp, .entry_eax = thread.eax,
                                .active_target = target, .completion = std::move(completion),
                                .callback_return_esp = thread.esp});
    write32(stack, 0, callback_return);
    for (std::size_t index = 0; index < arguments.size(); ++index) {
        write32(stack, (index + 1) * sizeof(std::uint32_t), arguments[index]);
    }
    thread.esp -= frame_size;
    thread.eip = target;
}

void DiagnosticCpu::Impl::require_executable_target(std::uint32_t target, const char* detail) const {
    if (std::ranges::none_of(executable_image_, [target](const auto& range) {
            return target >= range.base && target - range.base < range.size;
        })) {
        throw X86MemoryFault(detail,
                             {X86MemoryAccess::execute, target, 1});
    }
}

void DiagnosticCpu::Impl::require_main_callback_context() const {
    if (worker_active_) {
        throw std::logic_error("Diagnostic worker thunk cannot start a guest callback");
    }
}

void DiagnosticCpu::Impl::advance_callbacks(X86ThreadState& thread, const X86Memory& memory) {
    if (callback_frames_.empty()) {
        throw std::runtime_error("Invalid diagnostic CRT callback stack");
    }
    auto& frame = callback_frames_.back();
    if (frame.completion) {
        if (frame.callback_return_esp != thread.esp) {
            throw std::runtime_error("Diagnostic stdcall callback did not return with callee stack balance");
        }
        if (read32(memory.read(frame.entry_esp, sizeof(std::uint32_t))) != frame.return_address) {
            throw std::runtime_error("Diagnostic stdcall callback changed its outer return address");
        }
        auto completion = std::move(frame.completion);
        thread.esp = frame.entry_esp;
        callback_frames_.pop_back();
        completion(thread, memory);
        return;
    }
    if (frame.sort) {
        advance_qsort(frame, thread, memory);
        return;
    }
    if (frame.entry_esp != thread.esp) {
        throw std::runtime_error("Invalid diagnostic CRT callback stack");
    }
    while (frame.exit_callbacks ? !exit_callbacks_.empty() : frame.cursor < frame.end) {
        std::uint32_t target{};
        if (frame.exit_callbacks) {
            target = exit_callbacks_.back();
            exit_callbacks_.pop_back();
        } else {
            target = read32(memory.read(frame.cursor, 4));
            frame.cursor += 4;
            if (!target) {
                continue;
            }
            require_executable_target(target);
        }
        if (thread.esp < sizeof(std::uint32_t)) {
            throw X86MemoryFault("Guest CRT callback push wraps the address space",
                                 {X86MemoryAccess::write, thread.esp, sizeof(std::uint32_t)});
        }
        const auto callback_esp = thread.esp - static_cast<std::uint32_t>(sizeof(std::uint32_t));
        write32(memory.write(callback_esp, 4), 0, callback_return);
        frame.active_target = target;
        thread.esp = callback_esp;
        thread.eip = target;
        return;
    }
    if (frame.exit_callbacks) {
        exit_callbacks_drained_ = true;
    }
    finish_callback(thread);
}

void DiagnosticCpu::Impl::advance_qsort(CallbackFrame& frame, X86ThreadState& thread, const X86Memory& memory) {
    auto& sort = *frame.sort;
    const auto record = [&](std::uint32_t index) { return sort.base + index * sort.width; };
    const auto comparator_esp = frame.entry_esp - comparator_frame_size;
    if (frame.active_target) {
        if (thread.esp != comparator_esp + sizeof(std::uint32_t)) {
            throw std::runtime_error("Diagnostic qsort comparator did not return with cdecl stack balance");
        }
        // Incremental insertion sort compares adjacent records. Equal records stay in their current order.
        // The qsort contract leaves comparator call order and the ordering of equal elements unspecified.
        const bool swap = std::bit_cast<std::int32_t>(thread.eax) > 0;
        if (swap) {
            std::ranges::swap_ranges(memory.write(record(sort.position - 1), sort.width),
                                     memory.write(record(sort.position), sort.width));
            --sort.position;
        }
        if (!swap || !sort.position) {
            sort.position = ++sort.index;
        }
    }
    if (sort.index == sort.count) {
        finish_callback(thread);
        return;
    }
    require_executable_target(sort.comparator);
    const auto stack = memory.write(comparator_esp, comparator_frame_size);
    write32(stack, 0, callback_return);
    write32(stack, 4, record(sort.position - 1));
    write32(stack, 8, record(sort.position));
    frame.active_target = sort.comparator;
    thread.esp = comparator_esp;
    thread.eip = sort.comparator;
}

void DiagnosticCpu::Impl::finish_callback(X86ThreadState& thread) {
    const auto& frame = callback_frames_.back();
    if (frame.exit_status) {
        progress_.exit_code = *frame.exit_status;
        crt_exit_completed_ = true;
    } else {
        thread.esp = frame.entry_esp + 4;
        thread.eip = frame.return_address;
        thread.eax = frame.entry_eax;
    }
    callback_frames_.pop_back();
}

GuestStep DiagnosticCpu::Impl::step(X86ThreadState& thread, const X86Memory& memory, std::uint32_t worker_teb) {
    if (worker_active_ && !worker_teb) {
        throw std::logic_error("Cannot execute the main guest during worker dispatch");
    }
    const auto teb = worker_teb ? worker_teb : teb_address_;
    if (crt_exit_completed_ || (halt_requested_ && !worker_active_)) {
        return {GuestStepKind::halt};
    }
    const auto return_from_entry = [&] {
        if (!callback_frames_.empty()) {
            throw std::runtime_error("Guest entry returned with pending diagnostic CRT callbacks");
        }
        progress_.exit_code = thread.eax;
        return GuestStep{GuestStepKind::halt};
    };
    const auto stop_execution = [&](ExecutionStop::Reason reason) {
        const auto last_eip = last_address(progress_.last.count ? progress_.last : progress_.last_prior_slice);
        progress_.execution_stop = ExecutionStop{reason, remaining_, last_eip};
        return GuestStep{GuestStepKind::halt};
    };
    if (thread.eip == diagnostic_return) {
        return return_from_entry();
    }
    reg(UC_X86_REG_EAX, thread.eax);
    reg(UC_X86_REG_ESP, thread.esp);
    write32(memory.write(teb + 0x34, 4), 0, thread.last_error);
    progress_.hit_trap = progress_.exhausted = progress_.timed_out = false;
    progress_.memory_fault.reset();
    if (progress_.last.count) {
        progress_.last_prior_slice = progress_.last;
    }
    progress_.last = {};
    // The hooks watch the slice deadline. Unicorn's own timeout would start and join a thread for every slice.
    if (timed_slices_) {
        slice_deadline_ = std::chrono::steady_clock::now() + default_slice_timeout;
    }
    auto begin = thread.eip;
    uc_err status{};
    for (;;) {
        status = uc_emu_start(engine_.get(), begin, 0, 0, 0);
        if (!std::exchange(progress_.needs_precise_mode, false)) {
            break;
        }
        checked(status, "Execute guest x86 instructions");
        begin = reg(UC_X86_REG_EIP);
        enter_precise_mode();
    }
    for (const auto& call : std::exchange(finished_calls_, {})) {
        report_call_(call);
    }
    thread.eip = reg(UC_X86_REG_EIP);
    thread.eax = reg(UC_X86_REG_EAX);
    thread.esp = reg(UC_X86_REG_ESP);
    thread.last_error = read32(memory.read(teb + 0x34, 4));

    if (progress_.memory_fault) {
        thread.eip = progress_.fault_state.eip;
        thread.eax = progress_.fault_state.eax;
        thread.esp = progress_.fault_state.esp;
        throw X86MemoryFault("The x86 emulator rejected a guest memory access", *progress_.memory_fault);
    }
    if (status == UC_ERR_INSN_INVALID || status == UC_ERR_EXCEPTION) {
        return {GuestStepKind::unsupported_instruction, uc_strerror(status)};
    }
    checked(status, "Execute guest x86 instructions");
    if (progress_.exhausted) {
        return stop_execution(ExecutionStop::Reason::instruction_budget);
    }
    if (!progress_.hit_trap) {
        if (progress_.timed_out) {
            return stop_execution(ExecutionStop::Reason::slice_timeout);
        }
        if (!thread.eip) {
            // Unicorn treats its zero end address as a successful stop before fetching from null.
            const auto detail = progress_.last.count
                ? std::format("Guest control flow reached address zero from guest PC {}",
                              hex32(last_address(progress_.last)))
                : "Guest control flow reached address zero";
            throw X86MemoryFault(detail.c_str(), {X86MemoryAccess::execute, 0, 1});
        }
        throw std::runtime_error("Guest execution stopped before an import or entry-point return");
    }
    if (thread.eip == callback_return) {
        advance_callbacks(thread, memory);
        return {GuestStepKind::advance};
    }
    if (thread.eip == diagnostic_exit_thunk) {
        progress_.exit_code = read32(memory.read(thread.esp, 8), 4);
        return {GuestStepKind::halt};
    }
    if (thread.eip == diagnostic_return) {
        return return_from_entry();
    }
    return {GuestStepKind::import_call};
}

Json DiagnosticCpu::Impl::snapshot() const {
    struct Register { const char* name; int id; };
    constexpr std::array registers{
        Register{"eax", UC_X86_REG_EAX}, Register{"ebx", UC_X86_REG_EBX}, Register{"ecx", UC_X86_REG_ECX},
        Register{"edx", UC_X86_REG_EDX}, Register{"esi", UC_X86_REG_ESI}, Register{"edi", UC_X86_REG_EDI},
        Register{"ebp", UC_X86_REG_EBP}, Register{"esp", UC_X86_REG_ESP}, Register{"eip", UC_X86_REG_EIP},
        Register{"eflags", UC_X86_REG_EFLAGS}, Register{"cs", UC_X86_REG_CS}, Register{"ds", UC_X86_REG_DS},
        Register{"es", UC_X86_REG_ES}, Register{"fs", UC_X86_REG_FS}, Register{"gs", UC_X86_REG_GS},
        Register{"ss", UC_X86_REG_SS}, Register{"mxcsr", UC_X86_REG_MXCSR},
    };
    Json result = Json::object();
    for (const auto& frame : callback_frames_) {
        const auto category = frame.completion ? "guest_stdcall_callbacks" :
                              frame.sort ? "crt_qsort_callbacks" :
                              frame.exit_callbacks ? "crt_exit_callbacks" : "crt_initializers";
        auto& callbacks = result[category];
        callbacks.push_back({{"target", hex32(frame.active_target)}, {"caller_return", hex32(frame.return_address)}});
    }
    auto& values = result["registers"] = Json::object();
    for (const auto& [name, id] : registers) {
        values[name] = hex32(reg(id));
    }
    for (int index = 0; index < 8; ++index) {
        std::array<std::uint64_t, 2> xmm{};
        checked(uc_reg_read(engine_.get(), UC_X86_REG_XMM0 + index, xmm.data()), "Read x86 SIMD register");
        values[std::format("xmm{}", index)] = hex_bytes(std::as_bytes(std::span(xmm)));
    }
    values.update(x87_snapshot(engine_.get(), 8));
    const auto esp = reg(UC_X86_REG_ESP);
    const auto region = std::ranges::find_if(regions_, [&](const X86MemoryRegion& entry) {
        return esp >= entry.address && esp - entry.address < entry.bytes.size();
    });
    auto& stack = result["stack"] = Json{{"address", hex32(esp)}, {"mapped", region != regions_.end()}};
    if (region != regions_.end()) {
        const auto available = region->bytes.subspan(esp - region->address);
        const auto limit = region->address == stack_base_ ? available.size() : std::min<std::size_t>(available.size(), 4096);
        stack["size"] = limit;
        stack["truncated"] = limit != available.size();
        stack["bytes"] = hex_bytes(available.first(limit));
    }
    return result;
}

DiagnosticCpu::DiagnosticCpu(const Pe32Image& image, std::span<const Pe32ImportThunk> imports,
                             std::uint64_t instruction_limit, bool vulkan_d3d9, bool instruction_budget_only,
                             std::uint32_t crt_heap_capacity)
    : DiagnosticCpu(image, imports, instruction_limit, vulkan_d3d9, instruction_budget_only, crt_heap_capacity, 0) {}

DiagnosticCpu::DiagnosticCpu(const Pe32Image& image, std::span<const Pe32ImportThunk> imports,
                             std::uint64_t instruction_limit, bool vulkan_d3d9, bool instruction_budget_only,
                             std::uint32_t crt_heap_capacity, std::uint32_t worker_capacity)
    : DiagnosticCpu(image, imports, instruction_limit, vulkan_d3d9, instruction_budget_only, crt_heap_capacity,
                    worker_capacity, {}, heap_size) {}

DiagnosticCpu::DiagnosticCpu(const Pe32Image& image, std::span<const Pe32ImportThunk> imports,
                             std::uint64_t instruction_limit, bool vulkan_d3d9, bool instruction_budget_only,
                             std::uint32_t crt_heap_capacity, std::uint32_t worker_capacity,
                             std::span<const Pe32Image* const> modules, std::uint32_t process_heap_capacity,
                             bool full_d3d9)
    : impl_(std::make_unique<Impl>(image, imports, instruction_limit, vulkan_d3d9, instruction_budget_only,
                                  crt_heap_capacity, worker_capacity, modules, process_heap_capacity, full_d3d9)) {}

void DiagnosticCpu::begin_module_startup(X86ThreadState& thread, const X86Memory& memory) {
    impl_->attach_module(thread, memory, 0, thread);
}

void DiagnosticCpu::trace_module_calls(std::vector<std::uint32_t> targets,
                                       std::function<void(const ExportCall&)> report) {
    impl_->trace_module_calls(std::move(targets), std::move(report));
}

DiagnosticCpu::WorkerStart DiagnosticCpu::create_worker(
    std::uint32_t entry, std::uint32_t argument, std::uint32_t guest_id) {
    return impl_->create_worker(entry, argument, guest_id);
}

bool DiagnosticCpu::worker_slice_available() const noexcept { return impl_->worker_slice_available(); }

DiagnosticCpu::WorkerSlice DiagnosticCpu::step_worker(WorkerStart& worker, const WorkerImport& dispatch) {
    return impl_->step_worker(worker, dispatch);
}

DiagnosticCpu::~DiagnosticCpu() = default;
X86Memory DiagnosticCpu::memory() const { return impl_->memory(); }

std::uint32_t DiagnosticCpu::map_read_only_file(std::span<const std::byte> contents) {
    return impl_->map_read_only_file(contents);
}

std::uint32_t DiagnosticCpu::allocate_pages(std::uint32_t& address, std::uint32_t size, bool commit) {
    return impl_->allocate_pages(address, size, commit);
}

std::uint32_t DiagnosticCpu::release_pages(std::uint32_t address) { return impl_->release_pages(address); }

bool DiagnosticCpu::unmap_file_view(std::uint32_t address) { return impl_->unmap_file_view(address); }
X86ThreadState DiagnosticCpu::initial_state() const noexcept { return impl_->initial_state(); }
std::uint32_t DiagnosticCpu::media_address() const noexcept { return impl_->media_address(); }
std::uint32_t DiagnosticCpu::graphics_address() const noexcept { return impl_->graphics_address(); }
std::uint32_t DiagnosticCpu::heap_capacity() const noexcept { return impl_->heap_capacity(); }
std::uint32_t DiagnosticCpu::crt_heap_capacity() const noexcept { return impl_->crt_heap_capacity(); }
std::uint32_t DiagnosticCpu::com_address() const noexcept { return impl_->com_address(); }
std::uint32_t DiagnosticCpu::exit_code() const noexcept { return impl_->exit_code(); }

std::optional<DiagnosticCpu::ExecutionStop> DiagnosticCpu::execution_stop() const noexcept {
    return impl_->execution_stop();
}
void DiagnosticCpu::request_halt() noexcept { impl_->request_halt(); }
bool DiagnosticCpu::halt_requested() const noexcept { return impl_->halt_requested(); }
std::uint64_t DiagnosticCpu::instructions_executed() const noexcept { return impl_->instructions_executed(); }
std::uint32_t DiagnosticCpu::guest_ecx() const { return impl_->guest_ecx(); }
std::uint32_t DiagnosticCpu::crt_data_address() const noexcept { return impl_->crt_data_address(); }
std::uint32_t DiagnosticCpu::crt_arguments_address() const noexcept { return impl_->crt_arguments_address(); }
Json DiagnosticCpu::snapshot() const { return impl_->snapshot(); }

std::uint32_t DiagnosticCpu::control_fp(std::uint32_t value, std::uint32_t mask) {
    return impl_->control_fp(value, mask);
}

DiagnosticCpu::X87Return DiagnosticCpu::push_x87_return(double value) { return impl_->push_x87_return(value); }
std::int64_t DiagnosticCpu::pop_x87_integer() {
    const auto value = X87Parts(impl_->read_x87_operand(0)).truncated();
    impl_->pop_x87(1, std::nullopt);
    return value;
}

void DiagnosticCpu::apply_x87_unary(double (*function)(double)) {
    impl_->pop_x87(1, function(X87Parts(impl_->read_x87_operand(0)).rounded()));
}

void DiagnosticCpu::apply_x87_binary(double (*function)(double, double)) {
    const auto second = X87Parts(impl_->read_x87_operand(0)).rounded();
    impl_->pop_x87(2, function(X87Parts(impl_->read_x87_operand(1)).rounded(), second));
}

void DiagnosticCpu::set_guest_edx(std::uint32_t value) { impl_->set_edx(value); }
DiagnosticCpu::X87Power DiagnosticCpu::evaluate_x87_power() { return impl_->evaluate_x87_power(); }
Json DiagnosticCpu::x87_operands() const { return impl_->x87_operands(); }

void DiagnosticCpu::begin_initializers(X86ThreadState& thread, const X86Memory& memory) {
    impl_->begin_initializers(thread, memory);
}

std::uint32_t DiagnosticCpu::register_exit_callback(std::uint32_t target) {
    return impl_->register_exit_callback(target);
}

void DiagnosticCpu::begin_exit_callbacks(X86ThreadState& thread, const X86Memory& memory, bool terminate) {
    impl_->begin_exit_callbacks(thread, memory, terminate);
}

void DiagnosticCpu::begin_qsort(X86ThreadState& thread, const X86Memory& memory) {
    impl_->begin_qsort(thread, memory);
}

void DiagnosticCpu::begin_stdcall_callback(X86ThreadState& thread, const X86Memory& memory,
                                            std::uint32_t target, std::uint32_t argument,
                                            CallbackCompletion completion) {
    impl_->begin_stdcall_callback(thread, memory, target, {}, argument, std::move(completion));
}

void DiagnosticCpu::begin_stdcall_callback(X86ThreadState& thread, const X86Memory& memory,
                                            std::uint32_t target, std::span<const std::byte> first_argument,
                                            std::uint32_t argument, CallbackCompletion completion) {
    impl_->begin_stdcall_callback(thread, memory, target, first_argument, argument, std::move(completion));
}

void DiagnosticCpu::begin_stdcall_callback(X86ThreadState& thread, const X86Memory& memory,
                                            std::uint32_t target, std::span<const std::uint32_t> arguments,
                                            CallbackCompletion completion) {
    impl_->begin_stdcall_callback(thread, memory, target, arguments, std::move(completion));
}

GuestStep DiagnosticCpu::step(void* instance, X86ThreadState& thread, const X86Memory& memory) {
    return static_cast<DiagnosticCpu*>(instance)->impl_->step(thread, memory);
}

} // namespace pirates
