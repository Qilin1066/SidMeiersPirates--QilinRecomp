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
#include <cmath>
#include <cstring>
#include <format>
#include <limits>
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
constexpr std::uint64_t default_slice_timeout_us = 5'000'000;
constexpr std::uint32_t stack_size = 256 * 1024;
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
         bool vulkan_d3d9, bool instruction_budget_only, std::uint32_t crt_heap_capacity);

    X86Memory memory() const { return X86Memory(regions_, file_views_); }
    std::uint32_t map_read_only_file(std::span<const std::byte> contents);
    bool unmap_file_view(std::uint32_t address);
    X86ThreadState initial_state() const noexcept { return initial_; }
    std::uint32_t media_address() const noexcept { return media_address_; }
    std::uint32_t graphics_address() const noexcept { return graphics_address_; }
    std::uint32_t crt_heap_capacity() const noexcept { return crt_heap_capacity_; }
    std::uint32_t com_address() const noexcept { return stack_base_ + 0x180000; }
    std::uint32_t exit_code() const noexcept { return exit_code_; }
    std::optional<ExecutionStop> execution_stop() const noexcept { return execution_stop_; }
    std::uint32_t guest_ecx() const { return reg(UC_X86_REG_ECX); }
    std::uint32_t crt_data_address() const noexcept { return teb_address_ + 3 * page_size; }
    std::uint32_t crt_arguments_address() const noexcept { return crt_data_address() + page_size; }
    std::uint32_t control_fp(std::uint32_t value, std::uint32_t mask);
    X87Return push_x87_return(double value);
    X87Power evaluate_x87_power();
    void begin_initializers(X86ThreadState& thread, const X86Memory& memory);
    std::uint32_t register_exit_callback(std::uint32_t target);
    void begin_exit_callbacks(X86ThreadState& thread, const X86Memory& memory, bool terminate);
    void begin_qsort(X86ThreadState& thread, const X86Memory& memory);
    void begin_stdcall_callback(X86ThreadState& thread, const X86Memory& memory, std::uint32_t target,
                                std::span<const std::byte> first_argument, std::uint32_t argument,
                                CallbackCompletion completion);
    Json x87_operands() const { return x87_snapshot(engine_.get(), 2); }
    Json snapshot() const;
    GuestStep step(X86ThreadState& thread, const X86Memory& memory);

private:
    struct CallbackFrame;
    static void instruction(uc_engine* engine, std::uint64_t address, std::uint32_t size, void* opaque) noexcept;
    static bool bad_access(uc_engine*, uc_mem_type type, std::uint64_t address, int size,
                           std::int64_t, void* opaque) noexcept;
    std::span<std::byte> map(std::uint32_t address, std::size_t size, std::uint32_t flags);
    void map_image(const Pe32Image& image);
    void map_environment(const Pe32Image& image, bool vulkan_d3d9);
    void map_traps(std::span<const Pe32ImportThunk> imports, std::span<const Pe32UnimplementedImport> unresolved);
    void advance_callbacks(X86ThreadState& thread, const X86Memory& memory);
    void advance_qsort(CallbackFrame& frame, X86ThreadState& thread, const X86Memory& memory);
    void finish_callback(X86ThreadState& thread);
    void require_executable_callback(std::uint32_t target,
        const char* detail = "Diagnostic CRT callback is outside executable image memory") const;
    std::uint32_t reg(int id) const;
    void reg(int id, std::uint32_t value);

    std::vector<std::unique_ptr<std::byte, FreePages>> allocations_;
    std::unique_ptr<uc_engine, CloseCpu> engine_;
    std::vector<X86MemoryRegion> regions_;
    std::vector<X86MemoryRegion> file_views_;
    std::uint32_t file_view_base_{};
    struct ExecutableRange {
        std::uint32_t base;
        std::size_t size;
    };
    std::vector<ExecutableRange> executable_image_;
    std::set<std::uint32_t> traps_;
    X86ThreadState initial_{};
    std::uint64_t remaining_;
    const std::uint64_t slice_timeout_us_;
    const std::uint32_t crt_heap_capacity_;
    std::uint32_t stack_base_{};
    std::uint32_t media_address_{};
    std::uint32_t graphics_address_{};
    std::uint32_t teb_address_{};
    std::uint32_t exit_code_{};
    std::uint32_t last_instruction_{};
    std::uint32_t last_prior_slice_instruction_{};
    bool hit_trap_{};
    bool exhausted_{};
    std::optional<X86FaultAccess> memory_fault_;
    std::optional<ExecutionStop> execution_stop_;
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
                          std::uint32_t crt_heap_capacity)
    : remaining_(instruction_limit), slice_timeout_us_(instruction_budget_only ? 0 : default_slice_timeout_us),
      crt_heap_capacity_(crt_heap_capacity) {
    if (!remaining_) {
        throw std::invalid_argument("Instruction budget must be positive");
    }
    if (crt_heap_capacity_ < crt_heap_size || crt_heap_capacity_ > max_crt_heap_size ||
        crt_heap_capacity_ % page_size) {
        throw std::invalid_argument("CRT heap capacity must be page-aligned and between 4 and 64 MiB");
    }
    uc_engine* raw{};
    checked(uc_open(UC_ARCH_X86, UC_MODE_32, &raw), "Open x86 emulator");
    engine_.reset(raw);
    map_image(image);
    map_environment(image, vulkan_d3d9);
    map_traps(imports, image.unimplemented_imports());
    std::ranges::sort(regions_, {}, &X86MemoryRegion::address);
    constexpr std::array file_view_bases{0x10000000u, 0xa0000000u, 0xc0000000u};
    const auto file_view_base = std::ranges::find_if(file_view_bases, [&](std::uint32_t base) {
        return base + Win32Thunks::file_view_limit <= image.base() ||
               base >= std::uint64_t{image.base()} + image.size();
    });
    if (file_view_base != file_view_bases.end()) {
        file_view_base_ = *file_view_base;
        file_views_.reserve(max_file_views);
    }

    uc_hook code_hook{}, memory_hook{};
    checked(uc_hook_add(raw, &code_hook, UC_HOOK_CODE, reinterpret_cast<void*>(instruction), this, 1, 0),
            "Install instruction trace boundary");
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
        file_views_.size() == max_file_views) {
        return 0;
    }
    const auto rounded_size = (contents.size() + page_size - 1) / page_size * page_size;
    std::uint32_t address = file_view_base_;
    auto position = file_views_.begin();
    for (; position != file_views_.end(); ++position) {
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
    file_views_.insert(position, X86MemoryRegion{address, bytes, false});
    return address;
}

bool DiagnosticCpu::Impl::unmap_file_view(std::uint32_t address) {
    const auto view = std::ranges::lower_bound(file_views_, address, {}, &X86MemoryRegion::address);
    if (view == file_views_.end() || view->address != address) {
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
    const auto standard_size = 0x200000u + media_size + heap_size + crt_heap_capacity_;
    const auto environment_size = standard_size + (vulkan_d3d9 ? graphics_size : 0);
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
    map(media_address_ + media_size, heap_size, rw);
    map(media_address_ + media_size + heap_size, crt_heap_capacity_, rw);
    if (vulkan_d3d9) {
        graphics_address_ = stack_base_ + standard_size;
        map(graphics_address_, graphics_size, rw);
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

    const std::array<std::uint64_t, 4> descriptors{0, segment(0, 0x9b), segment(0, 0x93), segment(teb_address_, 0x93)};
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
        const auto pages = Win32D3d9::thunk_pages();
        traps_.insert(pages.begin(), pages.end());
    }
    for (const auto page : traps_) {
        const auto bytes = map(page, page_size, UC_PROT_READ | UC_PROT_EXEC);
        std::ranges::fill(bytes, std::byte{0xcc});
    }
}

void DiagnosticCpu::Impl::instruction(uc_engine* engine, std::uint64_t address, std::uint32_t, void* opaque) noexcept {
    auto& self = *static_cast<Impl*>(opaque);
    if (address >= first_thunk_page && self.traps_.contains(static_cast<std::uint32_t>(address) & ~(page_size - 1))) {
        self.hit_trap_ = true;
        uc_emu_stop(engine);
    } else if (!self.remaining_) {
        self.exhausted_ = true;
        uc_emu_stop(engine);
    } else {
        self.last_instruction_ = static_cast<std::uint32_t>(address);
        --self.remaining_;
    }
}

bool DiagnosticCpu::Impl::bad_access(uc_engine*, uc_mem_type type, std::uint64_t address, int size,
                                      std::int64_t, void* opaque) noexcept {
    auto& self = *static_cast<Impl*>(opaque);
    const auto access = type == UC_MEM_FETCH_UNMAPPED || type == UC_MEM_FETCH_PROT ? X86MemoryAccess::execute :
                        type == UC_MEM_WRITE_UNMAPPED || type == UC_MEM_WRITE_PROT ? X86MemoryAccess::write :
                        X86MemoryAccess::read;
    self.memory_fault_ = X86FaultAccess{access, static_cast<std::uint32_t>(address), static_cast<std::size_t>(size)};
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
    constexpr auto default_x87 = x86::X87State{}.control;
    constexpr std::uint32_t x87_precision_mask = 0x0300;
    constexpr std::uint32_t x87_precision_53 = 0x0200;
    constexpr std::uint32_t crt_precision_mask = 0x00030000;
    constexpr std::uint32_t crt_precision_53 = 0x00010000;
    constexpr std::uint32_t crt_all_exceptions_masked = 0x0008001f;
    const auto control = reg(UC_X86_REG_FPCW);
    const auto precision = control & x87_precision_mask;
    const auto mxcsr_controls = reg(UC_X86_REG_MXCSR) & ~mxcsr_status_mask;
    if ((control & ~x87_precision_mask) != (default_x87 & ~x87_precision_mask) ||
        (precision != x87_precision_mask && precision != x87_precision_53) ||
        mxcsr_controls != x86::SseState{}.mxcsr) {
        throw std::runtime_error("Diagnostic _controlfp supports the default exception and rounding controls");
    }
    if (mask == crt_precision_mask && value == crt_precision_53) {
        reg(UC_X86_REG_FPCW, (control & ~x87_precision_mask) | x87_precision_53);
        return crt_all_exceptions_masked | crt_precision_53;
    }
    if (mask == 0) {
        return crt_all_exceptions_masked | (precision == x87_precision_53 ? crt_precision_53 : 0);
    }
    throw std::runtime_error("Unsupported diagnostic _controlfp mask or precision");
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

void DiagnosticCpu::Impl::begin_initializers(X86ThreadState& thread, const X86Memory& memory) {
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
    if (!target || exit_callbacks_.size() == max_callback_entries) {
        return 0;
    }
    require_executable_callback(target);
    if (!exit_callbacks_drained_) {
        exit_callbacks_.push_back(target);
    }
    return target;
}

void DiagnosticCpu::Impl::begin_exit_callbacks(X86ThreadState& thread, const X86Memory& memory, bool terminate) {
    if (callback_frames_.size() == max_callback_depth ||
        std::ranges::any_of(callback_frames_, &CallbackFrame::exit_callbacks)) {
        throw std::runtime_error("Unsupported recursive diagnostic CRT exit callback traversal");
    }
    const auto call = memory.read(thread.esp, terminate ? 8 : 4);
    const auto return_address = read32(call);
    const auto exit_status = terminate ? std::optional{read32(call, 4)} : std::nullopt;
    if (exit_callbacks_drained_) {
        if (exit_status) {
            exit_code_ = *exit_status;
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
    const auto argument_frame_size = (first_argument.empty() ? 2u : 3u) * sizeof(std::uint32_t);
    require_executable_callback(target, first_argument.empty()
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

void DiagnosticCpu::Impl::require_executable_callback(std::uint32_t target, const char* detail) const {
    if (std::ranges::none_of(executable_image_, [target](const auto& range) {
            return target >= range.base && target - range.base < range.size;
        })) {
        throw X86MemoryFault(detail,
                             {X86MemoryAccess::execute, target, 1});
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
            require_executable_callback(target);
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
    require_executable_callback(sort.comparator);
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
        exit_code_ = *frame.exit_status;
        crt_exit_completed_ = true;
    } else {
        thread.esp = frame.entry_esp + 4;
        thread.eip = frame.return_address;
        thread.eax = frame.entry_eax;
    }
    callback_frames_.pop_back();
}

GuestStep DiagnosticCpu::Impl::step(X86ThreadState& thread, const X86Memory& memory) {
    if (crt_exit_completed_) {
        return {GuestStepKind::halt};
    }
    const auto return_from_entry = [&] {
        if (!callback_frames_.empty()) {
            throw std::runtime_error("Guest entry returned with pending diagnostic CRT callbacks");
        }
        exit_code_ = thread.eax;
        return GuestStep{GuestStepKind::halt};
    };
    const auto stop_execution = [&](ExecutionStop::Reason reason) {
        const auto last_eip = last_instruction_ ? last_instruction_ : last_prior_slice_instruction_;
        execution_stop_ = ExecutionStop{reason, remaining_, last_eip};
        return GuestStep{GuestStepKind::halt};
    };
    if (thread.eip == diagnostic_return) {
        return return_from_entry();
    }
    reg(UC_X86_REG_EAX, thread.eax);
    reg(UC_X86_REG_ESP, thread.esp);
    write32(memory.write(teb_address_ + 0x34, 4), 0, thread.last_error);
    hit_trap_ = exhausted_ = false;
    memory_fault_.reset();
    if (last_instruction_) {
        last_prior_slice_instruction_ = last_instruction_;
    }
    last_instruction_ = 0;
    // Unicorn skips its per-slice timer thread when the timeout is zero. The instruction hook still runs.
    const auto status = uc_emu_start(engine_.get(), thread.eip, 0, slice_timeout_us_, 0);
    thread.eip = reg(UC_X86_REG_EIP);
    thread.eax = reg(UC_X86_REG_EAX);
    thread.esp = reg(UC_X86_REG_ESP);
    thread.last_error = read32(memory.read(teb_address_ + 0x34, 4));

    if (memory_fault_) {
        throw X86MemoryFault("The x86 emulator rejected a guest memory access", *memory_fault_);
    }
    if (status == UC_ERR_INSN_INVALID || status == UC_ERR_EXCEPTION) {
        return {GuestStepKind::unsupported_instruction, uc_strerror(status)};
    }
    checked(status, "Execute guest x86 instructions");
    if (exhausted_) {
        return stop_execution(ExecutionStop::Reason::instruction_budget);
    }
    if (!hit_trap_) {
        std::size_t timed_out{};
        checked(uc_query(engine_.get(), UC_QUERY_TIMEOUT, &timed_out), "Query guest execution timeout");
        if (timed_out) {
            return stop_execution(ExecutionStop::Reason::slice_timeout);
        }
        if (!thread.eip) {
            // Unicorn treats its zero end address as a successful stop before fetching from null.
            const auto detail = last_instruction_
                ? std::format("Guest control flow reached address zero from guest PC {}", hex32(last_instruction_))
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
        exit_code_ = read32(memory.read(thread.esp, 8), 4);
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
    : impl_(std::make_unique<Impl>(image, imports, instruction_limit, vulkan_d3d9, instruction_budget_only,
                                   crt_heap_capacity)) {}

DiagnosticCpu::~DiagnosticCpu() = default;
X86Memory DiagnosticCpu::memory() const { return impl_->memory(); }

std::uint32_t DiagnosticCpu::map_read_only_file(std::span<const std::byte> contents) {
    return impl_->map_read_only_file(contents);
}

bool DiagnosticCpu::unmap_file_view(std::uint32_t address) { return impl_->unmap_file_view(address); }
X86ThreadState DiagnosticCpu::initial_state() const noexcept { return impl_->initial_state(); }
std::uint32_t DiagnosticCpu::media_address() const noexcept { return impl_->media_address(); }
std::uint32_t DiagnosticCpu::graphics_address() const noexcept { return impl_->graphics_address(); }
std::uint32_t DiagnosticCpu::crt_heap_capacity() const noexcept { return impl_->crt_heap_capacity(); }
std::uint32_t DiagnosticCpu::com_address() const noexcept { return impl_->com_address(); }
std::uint32_t DiagnosticCpu::exit_code() const noexcept { return impl_->exit_code(); }

std::optional<DiagnosticCpu::ExecutionStop> DiagnosticCpu::execution_stop() const noexcept {
    return impl_->execution_stop();
}
std::uint32_t DiagnosticCpu::guest_ecx() const { return impl_->guest_ecx(); }
std::uint32_t DiagnosticCpu::crt_data_address() const noexcept { return impl_->crt_data_address(); }
std::uint32_t DiagnosticCpu::crt_arguments_address() const noexcept { return impl_->crt_arguments_address(); }
Json DiagnosticCpu::snapshot() const { return impl_->snapshot(); }

std::uint32_t DiagnosticCpu::control_fp(std::uint32_t value, std::uint32_t mask) {
    return impl_->control_fp(value, mask);
}

DiagnosticCpu::X87Return DiagnosticCpu::push_x87_return(double value) { return impl_->push_x87_return(value); }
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

GuestStep DiagnosticCpu::step(void* instance, X86ThreadState& thread, const X86Memory& memory) {
    return static_cast<DiagnosticCpu*>(instance)->impl_->step(thread, memory);
}

} // namespace pirates
