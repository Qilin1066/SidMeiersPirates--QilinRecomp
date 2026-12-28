#include "edge_cases.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <format>
#include <span>
#include <stdexcept>
#include <string_view>

#if defined(_M_IX86)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include "lifted_edges.hpp"
#endif

namespace {

constexpr std::uint32_t initial_ebp = 0x4b6a1101;
constexpr std::uint32_t initial_edi = 0x7f155f02;
constexpr std::uint32_t arithmetic_flags = 0x8d5;

struct Snapshot {
    // EAX, ECX, EDX, EBX, ESP delta, EBP, ESI delta, EDI.
    std::array<std::uint32_t, 8> registers{};
    std::uint32_t flags{};
    std::uint16_t control{};
    std::uint16_t status{};
    std::uint16_t tag{};
    std::array<std::array<std::byte, 10>, 8> logical_stack{};
    std::array<std::uint8_t, 32> memory{};
};

#if defined(_M_IX86)

// The assembly uses only these static addresses while the guest owns the registers.
// This runner is single-threaded and each executable page contains a fixture's own bytes.
alignas(16) std::array<std::byte, 512> saved_fpu{};
alignas(16) std::array<std::byte, 512> result_fpu{};
alignas(16) std::array<std::byte, 28> result_environment{};
std::uint32_t native_input[4]{};
std::uint32_t native_registers[8]{};
std::uint32_t native_flags{};
std::uint32_t native_esp{};
std::uint32_t native_ebp_seed = initial_ebp;
std::uint32_t native_edi_seed = initial_edi;
const void* native_code{};
std::uint8_t* native_scratch{};

class ExecutableCode {
public:
    explicit ExecutableCode(std::span<const std::uint8_t> code) {
        if (code.empty() || code.back() != 0xc3) {
            throw std::invalid_argument("Expected a synthetic x86 fixture ending in RET");
        }
        memory_ = VirtualAlloc(nullptr, code.size(), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!memory_) {
            throw std::runtime_error("Could not allocate the native x86 fixture");
        }
        std::memcpy(memory_, code.data(), code.size());
        DWORD old_protection{};
        if (!VirtualProtect(memory_, code.size(), PAGE_EXECUTE_READ, &old_protection) ||
            !FlushInstructionCache(GetCurrentProcess(), memory_, code.size())) {
            VirtualFree(memory_, 0, MEM_RELEASE);
            throw std::runtime_error("Could not make the native x86 fixture executable");
        }
    }

    ExecutableCode(const ExecutableCode&) = delete;
    ExecutableCode& operator=(const ExecutableCode&) = delete;

    ~ExecutableCode() {
        VirtualFree(memory_, 0, MEM_RELEASE);
    }

    const void* address() const noexcept { return memory_; }

private:
    void* memory_{};
};

void invoke_native() {
    __asm {
        pushfd
        pushad
        mov dword ptr [native_esp], esp
        fxsave [saved_fpu]
        fninit

        mov eax, dword ptr [native_input]
        mov ecx, dword ptr [native_input + 4]
        mov edx, dword ptr [native_input + 8]
        mov ebx, dword ptr [native_input + 12]
        mov ebp, dword ptr [native_ebp_seed]
        mov esi, dword ptr [native_scratch]
        mov edi, dword ptr [native_edi_seed]
        push dword ptr [native_flags]
        popfd
        call dword ptr [native_code]

        mov dword ptr [native_registers], eax
        mov dword ptr [native_registers + 4], ecx
        mov dword ptr [native_registers + 8], edx
        mov dword ptr [native_registers + 12], ebx
        mov dword ptr [native_registers + 16], esp
        mov dword ptr [native_registers + 20], ebp
        mov dword ptr [native_registers + 24], esi
        mov dword ptr [native_registers + 28], edi
        pushfd
        pop dword ptr [native_flags]
        fxsave [result_fpu]
        fnstenv [result_environment]

        fxrstor [saved_fpu]
        mov esp, dword ptr [native_esp]
        popad
        popfd
    }
}

std::uint16_t load_word(const std::byte* bytes) {
    return static_cast<std::uint16_t>(std::to_integer<unsigned>(bytes[0]) |
                                      (std::to_integer<unsigned>(bytes[1]) << 8));
}

Snapshot execute(const EdgeCase& test) {
    const ExecutableCode code(test.code);
    Snapshot result;
    result.memory = test.data;
    for (std::size_t index = 0; index < test.input.size(); ++index) {
        native_input[index] = test.input[index];
    }
    native_code = code.address();
    native_scratch = result.memory.data();
    native_flags = (test.flags & arithmetic_flags) | 2u;
    invoke_native();

    std::memcpy(result.registers.data(), native_registers, sizeof(native_registers));
    result.registers[4] -= native_esp;
    result.registers[6] -= static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(native_scratch));
    result.flags = native_flags;
    result.control = load_word(result_fpu.data());
    result.status = load_word(result_fpu.data() + 2);
    // The protected-mode FNSTENV stores the full tag word. FXSAVE only stores occupied bits.
    result.tag = load_word(result_environment.data() + 8);
    for (std::size_t index = 0; index < result.logical_stack.size(); ++index) {
        std::memcpy(result.logical_stack[index].data(), result_fpu.data() + 32 + 16 * index, 10);
    }
    return result;
}

#else

Snapshot execute(const EdgeCase& test) {
    using namespace pirates::x86;
    constexpr std::uint32_t memory_base = 0x20000000u;
    constexpr std::uint32_t stack_bottom = memory_base + 128;
    constexpr std::uint32_t initial_esp = memory_base + 512;
    constexpr std::uint32_t return_eip = 0xffffffffu;
    constexpr std::size_t step_limit = 1024;

    std::array<std::byte, initial_esp - memory_base> memory{};
    std::memcpy(memory.data(), test.data.data(), test.data.size());
    GuestContext guest{};
    guest.memory = memory;
    guest.memory_base = memory_base;
    guest.eip = edge_image_base + test.rva;
    guest.eflags = (test.flags & arithmetic_flags) | 2u;
    guest.gpr = {test.input[0], test.input[1], test.input[2], test.input[3],
                 initial_esp, initial_ebp, memory_base, initial_edi};
    configure_stack(guest, stack_bottom, initial_esp);
    push(guest, Operand::imm(return_eip));

    std::size_t steps{};
    while (guest.eip != return_eip) {
        if (++steps > step_limit) {
            throw std::runtime_error(std::format("Step limit reached at guest EIP 0x{:08x}", guest.eip));
        }
        if (!pirates::lifted::step(guest)) {
            throw std::runtime_error(std::format("No lifted block at guest EIP 0x{:08x}", guest.eip));
        }
    }

    Snapshot result;
    result.registers = guest.gpr;
    result.registers[4] -= initial_esp;
    result.registers[6] -= memory_base;
    result.flags = guest.eflags;
    result.control = guest.x87.control;
    result.status = guest.x87.status;
    result.tag = guest.x87.tag;
    const auto top = (result.status >> 11) & 7u;
    for (std::size_t index = 0; index < result.logical_stack.size(); ++index) {
        result.logical_stack[index] = guest.x87.registers[(top + index) & 7u];
    }
    std::memcpy(result.memory.data(), memory.data(), result.memory.size());
    return result;
}

#endif

void json_string(std::string_view value) {
    std::putchar('"');
    for (const unsigned char character : value) {
        if (character == '"' || character == '\\') {
            std::putchar('\\');
        }
        if (character >= 32 && character < 127) {
            std::putchar(character);
        } else {
            std::printf("\\u%04x", static_cast<unsigned>(character));
        }
    }
    std::putchar('"');
}

void emit(const EdgeCase& test, const Snapshot& state) {
    constexpr std::array names{"EAX", "ECX", "EDX", "EBX", "ESP_delta", "EBP", "ESI_delta", "EDI"};
    std::fputs("{\"case\":", stdout);
    json_string(test.name);
    for (std::size_t index = 0; index < names.size(); ++index) {
        std::printf(",\"%s\":\"0x%08x\"", names[index], static_cast<unsigned>(state.registers[index]));
    }
    std::printf(",\"EFLAGS\":\"0x%08x\",\"x87.control\":\"0x%04x\","
                "\"x87.status\":\"0x%04x\",\"x87.tag\":\"0x%04x\"",
                static_cast<unsigned>(state.flags & test.flags_mask), static_cast<unsigned>(state.control),
                static_cast<unsigned>(state.status & test.status_mask), static_cast<unsigned>(state.tag));
    const auto top = (state.status >> 11) & 7u;
    for (std::size_t index = 0; index < state.logical_stack.size(); ++index) {
        const auto physical = (top + index) & 7u;
        if (((state.tag >> (physical * 2)) & 3u) == 3u) {
            continue;
        }
        std::printf(",\"x87.ST%zu\":\"0x", index);
        const auto& bytes = state.logical_stack[index];
        for (auto byte = bytes.rbegin(); byte != bytes.rend(); ++byte) {
            std::printf("%02x", std::to_integer<unsigned>(*byte));
        }
        std::putchar('"');
    }
    for (std::size_t index = 0; index < state.memory.size(); ++index) {
        std::printf(",\"memory[0x%02x]\":\"0x%02x\"", static_cast<unsigned>(index),
                    static_cast<unsigned>(state.memory[index]));
    }
    std::puts("}");
}

} // namespace

int main(int argc, char** argv) {
    if (argc > 2) {
        std::fputs("Usage: edge-state [CASE]\n", stderr);
        return 2;
    }
    bool ran_case = false;
    for (const auto& test : edge_cases) {
        if (argc == 2 && std::string_view(argv[1]) != test.name) {
            continue;
        }
        ran_case = true;
        try {
            emit(test, execute(test));
        } catch (const std::exception& error) {
            std::fputs("{\"case\":", stdout);
            json_string(test.name);
            std::fputs(",\"error\":", stdout);
            json_string(error.what());
            std::puts("}");
        }
    }
    if (!ran_case) {
        std::fputs("No matching differential test case\n", stderr);
        return 2;
    }
    return std::fflush(stdout) == EOF ? 1 : 0;
}
