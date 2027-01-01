#include "parity_cases.hpp"
#include "x86_lift_runtime.hpp"
#include PIRATES_LIFTED_HEADER

#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <stdexcept>

namespace {

using pirates::x86::GuestContext;

bool write_case(std::uint32_t value, std::uint32_t salt) {
    constexpr std::uint32_t stack_base = 0x00100000;
    constexpr std::uint32_t entry_sp = stack_base + 224;
    constexpr std::uint32_t return_address = 0x7fff0000;
    std::array<std::byte, 256> stack{};
    const std::array frame{return_address, value, salt};
    static_assert(std::endian::native == std::endian::little);
    std::memcpy(stack.data() + (entry_sp - stack_base), frame.data(), sizeof(frame));

    GuestContext context{};
    context.gpr = {0x10203040u, 0x11223344u, 0x22334455u, 0x33445566u,
                   entry_sp, 0x55667788u, 0x66778899u, 0x778899aau};
    context.eip = pirates::lifted::entry_va;
    context.eflags = 0x202;
    context.memory = stack;
    context.memory_base = stack_base;
    for (unsigned steps = 0; context.eip != return_address; ++steps) {
        if (steps == 100 || !pirates::lifted::step(context)) {
            throw std::runtime_error("Lifted pilot did not return through its guest stack");
        }
    }
    const auto& regs = context.gpr;
    return std::printf("%08lX %08lX %08lX %08lX %08lX %08lX %08lX %08lX %08lX\n",
                       static_cast<unsigned long>(regs[0]), static_cast<unsigned long>(regs[1]),
                       static_cast<unsigned long>(regs[2]), static_cast<unsigned long>(regs[3]),
                       static_cast<unsigned long>(regs[4] - entry_sp), static_cast<unsigned long>(regs[5]),
                       static_cast<unsigned long>(regs[6]), static_cast<unsigned long>(regs[7]),
                       static_cast<unsigned long>(context.eflags)) == 81;
}

} // namespace

int main() {
    try {
        return for_each_parity_case(write_case) && std::fflush(stdout) != EOF ? 0 : 1;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
