#include "guest_harness.hpp"
#include "win32_media.hpp"

#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <iostream>
#include <memory>
#include <stdexcept>

namespace {

using namespace pirates;
constexpr std::uint32_t stack_base = 0x100000;
constexpr std::uint32_t entry = 0x401234;
constexpr std::uint32_t return_to = 0x401238;
constexpr std::uint32_t unmapped = 0x806000;
constexpr std::uint32_t trap = 0xf3000000;

enum class Mode { trace, iat, unknown, read, bad_stack, recoverable, stub, instruction, illegal, native_av, handled };

struct Context {
    Mode mode;
    std::uint32_t import{};
    const volatile std::byte* forbidden{};
};

void check(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

std::uint32_t import_address(std::string_view name) {
    const auto symbols = Win32Thunks::imports();
    const auto found = std::ranges::find_if(symbols, [&](const auto& symbol) {
        return symbol.symbol == Pe32ImportSymbol{name};
    });
    check(found != symbols.end(), "Missing synthetic fixture import");
    return found->guest_address;
}

void put(const X86Memory& mem, std::uint32_t address, std::uint32_t value) {
    std::memcpy(mem.write(address, 4).data(), &value, 4);
}

std::uint32_t get(const X86Memory& mem, std::uint32_t address) {
    std::uint32_t value{};
    std::memcpy(&value, mem.read(address, 4).data(), 4);
    return value;
}

void handled_native_exception() {
    __try {
        // Deliver the Windows exception explicitly so the inner handler is
        // exercised by both compilers. The unhandled modes still use UD2.
        RaiseException(EXCEPTION_ILLEGAL_INSTRUCTION, 0, 0, nullptr);
    } __except (GetExceptionCode() == EXCEPTION_ILLEGAL_INSTRUCTION ?
                EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        // A first-chance exception handled by the executor should never become a fatal trace.
    }
}

void check_guard_reuse() {
    const NativeGuestFaultGuard guard;
    struct Nested {
        const NativeGuestFaultGuard& guard;
        bool inner_caught{};
    } nested{guard};
    const auto fault = guard.invoke([](void* opaque) {
        auto& state = *static_cast<Nested*>(opaque);
        const auto inner = state.guard.invoke([](void*) { __ud2(); }, nullptr);
        state.inner_caught = inner && inner->code == EXCEPTION_ILLEGAL_INSTRUCTION &&
                             inner->host_ip != 0 && !inner->memory;
        RaiseException(EXCEPTION_INT_DIVIDE_BY_ZERO, 0, 0, nullptr);
    }, &nested);
    check(nested.inner_caught && fault && fault->code == EXCEPTION_INT_DIVIDE_BY_ZERO &&
          fault->host_ip != 0 && !fault->memory, "Native fault guard lost the outer capture after a nested invocation");
    check(!guard.invoke([](void*) { handled_native_exception(); }, nullptr),
          "Native fault guard returned a first-chance exception handled inside its leaf");
    try {
        static_cast<void>(guard.invoke([](void*) { throw std::runtime_error("synthetic C++ exception"); }, nullptr));
        check(false, "Native fault guard consumed a C++ exception");
    } catch (const std::runtime_error& error) {
        check(std::string_view(error.what()) == "synthetic C++ exception", "Native fault guard changed a C++ exception");
    }
    check(!guard.invoke([](void*) {}, nullptr), "Native fault guard retained a previous fault");
}

GuestStep step(void* arg, X86ThreadState& thread, const X86Memory& mem) {
    const auto& context = *static_cast<Context*>(arg);
    if (thread.eip == return_to) {
        return {GuestStepKind::halt};
    }
    switch (context.mode) {
    case Mode::trace:
    case Mode::iat:
    case Mode::unknown:
    case Mode::bad_stack:
    case Mode::recoverable:
    case Mode::stub:
        thread.eip = context.import;
        if (context.mode == Mode::bad_stack) {
            thread.esp = stack_base + 0xffc;
        }
        return {GuestStepKind::import_call};
    case Mode::read:
        static_cast<void>(mem.read(unmapped, 4));
        return {GuestStepKind::halt};
    case Mode::instruction:
        return {GuestStepKind::unsupported_instruction, "0f 0b \"UD2\"\n"};
    case Mode::illegal:
        thread.eax = 0x31415926;
        __ud2();
        return {GuestStepKind::halt};
    case Mode::native_av: {
        const auto observed = *context.forbidden;
        thread.eax = std::to_integer<std::uint32_t>(observed);
        return {GuestStepKind::halt};
    }
    case Mode::handled:
        handled_native_exception();
        return {GuestStepKind::halt};
    }
    throw std::logic_error("Unknown diagnostic test scenario");
}

Mode parse_mode(std::string_view name) {
    constexpr std::array modes{"trace", "iat", "unknown", "read", "bad_stack", "recoverable", "stub",
                               "instruction", "illegal", "native_av", "handled"};
    const auto found = std::ranges::find(modes, name);
    if (found == modes.end()) {
        throw std::invalid_argument("Invalid diagnostic scenario");
    }
    return static_cast<Mode>(found - modes.begin());
}

struct FreePage {
    void operator()(void* page) const noexcept { VirtualFree(page, 0, MEM_RELEASE); }
};

} // namespace

int main(int argc, char** argv) {
    SetErrorMode(SEM_NOGPFAULTERRORBOX);
    try {
        check(argc == 2, "Expected one diagnostic scenario");
        const auto mode = parse_mode(argv[1]);
        if (mode == Mode::handled) {
            check_guard_reuse();
        }
        Context context{mode};

        std::array<std::byte, 0x1000> stack{};
        std::array<std::byte, 0x1000> arena{};
        constexpr std::uint32_t arena_base = 0x200000;
        const std::array regions{X86MemoryRegion{stack_base, stack}, X86MemoryRegion{arena_base, arena}};
        const X86Memory memory(regions);
        put(memory, stack_base, return_to);
        X86ThreadState thread{0xa1b2c3d4, stack_base, entry, 0x54};

        const auto media = std::make_shared<Win32Media>(Win32MediaConfig{arena_base, 0x1000, true});
        Win32Thunks runtime(std::filesystem::temp_directory_path(), {}, media);
        const std::array missing{Pe32UnimplementedImport{trap, "fixture.dll", "#17"}};
        GuestHarness harness(runtime, std::cerr, GuestTraceOptions{.trace_import_calls = mode == Mode::trace,
                                                                 .unimplemented_imports = missing});

        std::unique_ptr<void, FreePage> forbidden;
        switch (mode) {
        case Mode::trace:
            context.import = import_address("GetLastError");
            break;
        case Mode::iat:
            context.import = trap;
            break;
        case Mode::unknown:
            context.import = 0xf3001000;
            break;
        case Mode::bad_stack:
            context.import = import_address("ReadFile");
            break;
        case Mode::recoverable:
            context.import = import_address("ReadFile");
            put(memory, stack_base + 16, unmapped);
            break;
        case Mode::stub: {
            constexpr auto out = stack_base + 0x100;
            put(memory, stack_base + 8, out);
            thread.eip = import_address("DirectSoundCreate8");
            check(runtime.invoke(thread, memory) && thread.eax == 0, "Could not create synthetic DirectSound");
            const auto sound = get(memory, out);
            context.import = get(memory, get(memory, sound) + 5 * 4);
            put(memory, stack_base + 4, sound);
            thread = X86ThreadState{0xa1b2c3d4, stack_base, entry, 0x54};
            break;
        }
        case Mode::native_av:
            forbidden.reset(VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_NOACCESS));
            check(forbidden != nullptr, "Could not reserve an inaccessible test page");
            context.forbidden = static_cast<volatile const std::byte*>(forbidden.get());
            break;
        default:
            break;
        }

        const auto result = harness.run(thread, memory, step, &context);
        if (mode == Mode::recoverable) {
            check(thread.eax == 0 && thread.last_error == ERROR_NOACCESS, "ReadFile failure semantics changed");
        } else if (mode == Mode::stub) {
            check(thread.eax == static_cast<std::uint32_t>(E_NOTIMPL), "COM stub failure semantics changed");
        }
        return static_cast<int>(result);
    } catch (const std::exception& error) {
        std::cerr << "Diagnostic fixture failed: " << error.what() << '\n';
        return 2;
    }
}
