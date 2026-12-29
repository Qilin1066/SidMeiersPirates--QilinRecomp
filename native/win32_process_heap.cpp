#include "win32_process_heap.hpp"
#include "x86_abi.hpp"

#include <windows.h>

#include <array>

namespace pirates {
namespace {

constexpr std::uint32_t thunk_base = 0xf2900000;
constexpr std::uint32_t thunk_stride = 16;
constexpr std::uint32_t heap_handle = 0xf2901000;
constexpr std::string_view kernel32 = "kernel32.dll";

enum class HeapApi { process_heap, allocate, reallocate, free };

constexpr std::array import_table{
    Pe32ImportThunk{kernel32, std::string_view{"GetProcessHeap"}, thunk_base},
    Pe32ImportThunk{kernel32, std::string_view{"HeapAlloc"}, thunk_base + thunk_stride},
    Pe32ImportThunk{kernel32, std::string_view{"HeapReAlloc"}, thunk_base + 2 * thunk_stride},
    Pe32ImportThunk{kernel32, std::string_view{"HeapFree"}, thunk_base + 3 * thunk_stride},
};
constexpr std::array<std::size_t, import_table.size()> arities{0, 3, 4, 3};

std::optional<std::size_t> import_slot(std::uint32_t address) noexcept {
    if (address < thunk_base) {
        return std::nullopt;
    }
    const auto offset = address - thunk_base;
    const auto slot = offset / thunk_stride;
    if (offset % thunk_stride != 0 || slot >= import_table.size()) {
        return std::nullopt;
    }
    return slot;
}

} // namespace

Win32ProcessHeap::Win32ProcessHeap(std::span<std::byte> arena, std::uint32_t guest_base) : heap_(arena, guest_base) {}

std::span<const Pe32ImportThunk> Win32ProcessHeap::imports() noexcept {
    return import_table;
}

std::optional<Win32ThunkDescription> Win32ProcessHeap::describe(std::uint32_t address) noexcept {
    if (const auto slot = import_slot(address)) {
        const auto& thunk = import_table[*slot];
        return Win32ThunkDescription{thunk.module, thunk.symbol};
    }
    return std::nullopt;
}

bool Win32ProcessHeap::invoke(X86ThreadState& thread, const X86Memory& memory) {
    const auto slot = import_slot(thread.eip);
    if (!slot) {
        return false;
    }
    const auto api = static_cast<HeapApi>(*slot);
    x86_abi::stdcall(thread, memory, arities[*slot], [&](auto arguments) -> std::uint32_t {
        if (api == HeapApi::process_heap) {
            return heap_handle;
        }

        const auto flags = arguments[1];
        if (api == HeapApi::free) {
            if (arguments[0] != heap_handle || flags) {
                thread.last_error = ERROR_INVALID_PARAMETER;
                return FALSE;
            }
            if (!arguments[2]) {
                return TRUE;
            }
            const auto status = heap_.free(arguments[2]);
            if (status == GuestHeapStatus::ok) {
                return TRUE;
            }
            thread.last_error = status == GuestHeapStatus::corrupted_guard ? ERROR_INVALID_DATA : ERROR_INVALID_ADDRESS;
            return FALSE;
        }

        // These APIs report failure through the null result without changing LastError.
        const auto allowed = api == HeapApi::allocate ? DWORD{HEAP_ZERO_MEMORY}
                                                     : DWORD{HEAP_ZERO_MEMORY | HEAP_REALLOC_IN_PLACE_ONLY};
        if (arguments[0] != heap_handle || (flags & ~allowed)) {
            return 0;
        }
        const bool zero_memory = (flags & HEAP_ZERO_MEMORY) != 0;
        const auto result = api == HeapApi::allocate
            ? heap_.allocate(arguments[2], zero_memory)
            : heap_.reallocate(arguments[2], arguments[3], zero_memory, (flags & HEAP_REALLOC_IN_PLACE_ONLY) != 0);
        return result.status == GuestHeapStatus::ok ? result.address : 0;
    });
    return true;
}

} // namespace pirates
