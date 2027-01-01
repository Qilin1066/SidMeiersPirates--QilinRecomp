#pragma once

#include "win32_thunks.hpp"
#include "win32_replay.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <string>
#include <utility>

namespace pirates::x86_abi {

constexpr std::uint64_t address_limit = std::uint64_t{1} << 32;

inline std::uint32_t read32(std::span<const std::byte> bytes, std::size_t offset = 0) {
    static_assert(std::endian::native == std::endian::little);
    std::uint32_t value{};
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}

inline void write32(std::span<std::byte> bytes, std::size_t offset, std::uint32_t value) {
    std::memcpy(bytes.data() + offset, &value, sizeof(value));
}

template<class Call>
void call_frame(X86ThreadState& thread, const X86Memory& memory, std::size_t arity,
                bool callee_cleanup, Call&& call) {
    std::array<std::uint32_t, 12> args{};
    if (arity > args.size()) {
        throw std::logic_error("Unsupported x86 thunk arity");
    }
    const auto frame_size = (arity + 1) * sizeof(std::uint32_t);
    if (std::uint64_t{thread.esp} + frame_size >= address_limit) {
        throw X86MemoryFault("Guest thunk frame wraps the address space",
                             {X86MemoryAccess::read, thread.esp, frame_size});
    }
    const auto stack = memory.read(thread.esp, frame_size);
    const auto return_address = read32(stack);
    for (std::size_t index = 0; index < arity; ++index) {
        args[index] = read32(stack, (index + 1) * sizeof(std::uint32_t));
    }
    thread.eax = call(std::span<const std::uint32_t>(args).first(arity));
    thread.esp += static_cast<std::uint32_t>(callee_cleanup ? frame_size : sizeof(std::uint32_t));
    thread.eip = return_address;
}

template<class Call>
void stdcall(X86ThreadState& thread, const X86Memory& memory, std::size_t arity, Call&& call) {
    call_frame(thread, memory, arity, true, std::forward<Call>(call));
}

template<class Call>
void cdecl_call(X86ThreadState& thread, const X86Memory& memory, std::size_t arity, Call&& call) {
    call_frame(thread, memory, arity, false, std::forward<Call>(call));
}

struct TraceOutput {
    std::uint32_t address;
    std::size_t size;
};

// The trace describes results, never which guest address a thunk is allowed to write.
// The thunk's own output shape is authoritative on both recording and playback.
template<class Live, class Output>
std::uint32_t observe(Win32Trace& trace, std::string_view api, std::span<const std::uint32_t> args,
                      X86ThreadState& thread, const X86Memory& memory, Live&& live, Output&& output) {
    const bool playback = trace.playback();
    const auto result = trace.observe(api, args, [&] {
        if (playback) {
            throw std::logic_error("Replay requested a live thunk");
        }
        const auto eax = live();
        TraceResult captured{eax, thread.last_error, {}};
        if (const auto write = output(eax)) {
            const auto bytes = memory.read(write->address, write->size);
            captured.writes.push_back({write->address, {bytes.begin(), bytes.end()}});
        }
        return captured;
    });
    if (playback) {
        const auto expected = output(result.eax);
        if (result.writes.size() != (expected ? 1u : 0u)) {
            throw std::runtime_error("Unexpected replay output count for " + std::string(api));
        }
        if (expected) {
            const auto& write = result.writes.front();
            if (write.address != expected->address || write.bytes.size() != expected->size) {
                throw std::runtime_error("Unexpected replay output range for " + std::string(api));
            }
            const auto bytes = memory.write(expected->address, expected->size);
            std::memcpy(bytes.data(), write.bytes.data(), bytes.size());
        }
    }
    thread.last_error = result.last_error;
    return result.eax;
}

} // namespace pirates::x86_abi
