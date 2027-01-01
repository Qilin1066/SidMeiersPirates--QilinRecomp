#include "win32_process_heap.hpp"
#include "x86_abi.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <new>

namespace pirates {
namespace {

constexpr std::uint32_t thunk_base = 0xf2900000;
constexpr std::uint32_t thunk_stride = 16;
constexpr std::uint32_t heap_handle = 0xf2901000;
constexpr std::uint32_t private_handle_count = 0xffff;
constexpr std::uint32_t default_private_size = 64 * 1024;
constexpr std::string_view kernel32 = "kernel32.dll";

enum class HeapApi { process_heap, allocate, reallocate, free, create, destroy,
                     global_alloc, global_free, local_alloc, local_free, size };

constexpr std::array import_table{
    Pe32ImportThunk{kernel32, std::string_view{"GetProcessHeap"}, thunk_base},
    Pe32ImportThunk{kernel32, std::string_view{"HeapAlloc"}, thunk_base + thunk_stride},
    Pe32ImportThunk{kernel32, std::string_view{"HeapReAlloc"}, thunk_base + 2 * thunk_stride},
    Pe32ImportThunk{kernel32, std::string_view{"HeapFree"}, thunk_base + 3 * thunk_stride},
    Pe32ImportThunk{kernel32, std::string_view{"HeapCreate"}, thunk_base + 4 * thunk_stride},
    Pe32ImportThunk{kernel32, std::string_view{"HeapDestroy"}, thunk_base + 5 * thunk_stride},
    Pe32ImportThunk{kernel32, std::string_view{"GlobalAlloc"}, thunk_base + 6 * thunk_stride},
    Pe32ImportThunk{kernel32, std::string_view{"GlobalFree"}, thunk_base + 7 * thunk_stride},
    Pe32ImportThunk{kernel32, std::string_view{"LocalAlloc"}, thunk_base + 8 * thunk_stride},
    Pe32ImportThunk{kernel32, std::string_view{"LocalFree"}, thunk_base + 9 * thunk_stride},
    Pe32ImportThunk{kernel32, std::string_view{"HeapSize"}, thunk_base + 10 * thunk_stride},
};
constexpr std::array<std::size_t, import_table.size()> arities{0, 3, 4, 3, 3, 1, 2, 1, 2, 1, 3};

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

std::uint32_t free_error(GuestHeapStatus status) {
    return status == GuestHeapStatus::corrupted_guard ? ERROR_INVALID_DATA : ERROR_INVALID_ADDRESS;
}

} // namespace

Win32ProcessHeap::Win32ProcessHeap(std::span<std::byte> arena, std::uint32_t guest_base)
    : arena_(arena), guest_base_(guest_base), heap_(arena, guest_base) {}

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

GuestHeap* Win32ProcessHeap::select_heap(std::uint32_t handle, std::uint32_t address) {
    if (handle == heap_handle) {
        // The private backing blocks and fixed allocations are host reservations
        // in the root allocator. Only their matching release path can free them.
        return reservations_.contains(address) ? nullptr : &heap_;
    }
    const auto found = private_heaps_.find(handle);
    if (found == private_heaps_.end()) {
        return nullptr;
    }
    auto& segments = found->second.segments;
    const auto owner = std::ranges::find_if(segments, [address](const Segment& segment) {
        return address >= segment.backing_address && address - segment.backing_address < segment.capacity;
    });
    return owner == segments.end() ? &segments.front().heap : &owner->heap;
}

std::uint32_t Win32ProcessHeap::default_segment_size() const noexcept {
    return static_cast<std::uint32_t>(std::min<std::size_t>(default_private_size, arena_.size() / 2));
}

bool Win32ProcessHeap::add_segment(PrivateHeap& heap, std::uint32_t capacity) {
    const auto backing = reserve(capacity, false, Reservation::private_heap);
    if (backing.status != GuestHeapStatus::ok) {
        return false;
    }
    try {
        heap.segments.emplace_back(arena_.subspan(backing.address - guest_base_, capacity), backing.address);
    } catch (const std::bad_alloc&) {
        reservations_.erase(backing.address);
        static_cast<void>(heap_.free(backing.address));
        return false;
    }
    return true;
}

GuestHeapResult Win32ProcessHeap::allocate(std::uint32_t handle, std::uint32_t bytes, bool zero) {
    if (handle == heap_handle) {
        return heap_.allocate(bytes, zero);
    }
    const auto found = private_heaps_.find(handle);
    if (found == private_heaps_.end()) {
        return {};
    }
    auto& heap = found->second;
    for (auto& segment : heap.segments) {
        if (const auto result = segment.heap.allocate(bytes, zero); result.status == GuestHeapStatus::ok) {
            return result;
        }
    }
    // The extra bytes cover the allocation guards and their alignment.
    constexpr std::uint32_t segment_overhead = 64;
    if (!heap.growable || bytes > UINT32_MAX - segment_overhead) {
        return {};
    }
    const auto needed = bytes + segment_overhead;
    if (!add_segment(heap, std::max(needed, default_segment_size())) && !add_segment(heap, needed)) {
        return {};
    }
    return heap.segments.back().heap.allocate(bytes, zero);
}

GuestHeapResult Win32ProcessHeap::relocate(std::uint32_t handle, GuestHeap& source, std::uint32_t address,
                                           std::uint32_t bytes, bool zero) {
    const auto size = source.allocation_size(address);
    const auto moved = size ? allocate(handle, bytes, zero) : GuestHeapResult{};
    if (moved.status == GuestHeapStatus::ok) {
        std::memcpy(arena_.data() + (moved.address - guest_base_), arena_.data() + (address - guest_base_),
                    std::min(*size, bytes));
        static_cast<void>(source.free(address));
    }
    return moved;
}

GuestHeapResult Win32ProcessHeap::reserve(std::uint32_t bytes, bool zero, Reservation kind) {
    const auto allocation = heap_.allocate(bytes, zero);
    if (allocation.status != GuestHeapStatus::ok) {
        return allocation;
    }
    try {
        reservations_.emplace(allocation.address, kind);
    } catch (const std::bad_alloc&) {
        static_cast<void>(heap_.free(allocation.address));
        return {};
    }
    return allocation;
}

std::uint32_t Win32ProcessHeap::create_private(std::span<const std::uint32_t> args, X86ThreadState& thread) {
    // Every heap is serialized, which also satisfies HEAP_NO_SERIALIZE.
    if (args[0] & ~DWORD{HEAP_NO_SERIALIZE}) {
        thread.last_error = ERROR_NOT_SUPPORTED;
        return 0;
    }
    const auto initial = args[1];
    const auto maximum = args[2];
    if (maximum && initial > maximum) {
        thread.last_error = ERROR_INVALID_PARAMETER;
        return 0;
    }
    // A zero maximum starts with one default segment, using at most half of a small arena.
    const auto capacity = maximum ? maximum : std::max(initial, default_segment_size());
    if (!capacity || next_private_handle_ > private_handle_count) {
        thread.last_error = ERROR_NOT_ENOUGH_MEMORY;
        return 0;
    }
    PrivateHeap heap{.segments = {}, .growable = !maximum};
    if (!add_segment(heap, capacity)) {
        thread.last_error = ERROR_NOT_ENOUGH_MEMORY;
        return 0;
    }
    const auto handle = heap_handle + next_private_handle_;
    const auto backing = heap.segments.front().backing_address;
    try {
        private_heaps_.try_emplace(handle, std::move(heap));
    } catch (const std::bad_alloc&) {
        reservations_.erase(backing);
        static_cast<void>(heap_.free(backing));
        thread.last_error = ERROR_NOT_ENOUGH_MEMORY;
        return 0;
    }
    ++next_private_handle_;
    return handle;
}

std::uint32_t Win32ProcessHeap::destroy_private(std::uint32_t handle, X86ThreadState& thread) {
    const auto found = private_heaps_.find(handle);
    if (found == private_heaps_.end()) {
        thread.last_error = ERROR_INVALID_HANDLE;
        return FALSE;
    }
    auto& segments = found->second.segments;
    while (!segments.empty()) {
        const auto address = segments.front().backing_address;
        const auto status = heap_.free(address);
        if (status != GuestHeapStatus::ok) {
            thread.last_error = free_error(status);
            return FALSE;
        }
        reservations_.erase(address);
        segments.pop_front();
    }
    private_heaps_.erase(found);
    return TRUE;
}

std::uint32_t Win32ProcessHeap::alloc_fixed(std::span<const std::uint32_t> args, Reservation kind,
                                           X86ThreadState& thread) {
    constexpr DWORD zero_init = GMEM_ZEROINIT;
    static_assert(GMEM_ZEROINIT == LMEM_ZEROINIT);
    if (args[0] & ~zero_init) {
        thread.last_error = ERROR_NOT_SUPPORTED;
        return 0;
    }
    const auto result = reserve(args[1], (args[0] & zero_init) != 0, kind);
    if (result.status != GuestHeapStatus::ok) {
        thread.last_error = ERROR_NOT_ENOUGH_MEMORY;
        return 0;
    }
    return result.address;
}

std::uint32_t Win32ProcessHeap::free_fixed(std::uint32_t address, Reservation kind, X86ThreadState& thread) {
    if (!address) {
        return 0;
    }
    const auto found = reservations_.find(address);
    if (found == reservations_.end() || found->second != kind) {
        thread.last_error = ERROR_INVALID_HANDLE;
        return address;
    }
    const auto status = heap_.free(address);
    if (status != GuestHeapStatus::ok) {
        thread.last_error = free_error(status);
        return address;
    }
    reservations_.erase(found);
    return 0;
}

bool Win32ProcessHeap::invoke(X86ThreadState& thread, const X86Memory& memory) {
    const auto slot = import_slot(thread.eip);
    if (!slot) {
        return false;
    }
    const auto api = static_cast<HeapApi>(*slot);
    x86_abi::stdcall(thread, memory, arities[*slot], [&](auto arguments) -> std::uint32_t {
        const std::lock_guard lock(mutex_);
        switch (api) {
        case HeapApi::process_heap:
            return heap_handle;
        case HeapApi::create:
            return create_private(arguments, thread);
        case HeapApi::destroy:
            return destroy_private(arguments[0], thread);
        case HeapApi::global_alloc:
            return alloc_fixed(arguments, Reservation::global_fixed, thread);
        case HeapApi::local_alloc:
            return alloc_fixed(arguments, Reservation::local_fixed, thread);
        case HeapApi::global_free:
            return free_fixed(arguments[0], Reservation::global_fixed, thread);
        case HeapApi::local_free:
            return free_fixed(arguments[0], Reservation::local_fixed, thread);
        default:
            break;
        }

        const auto flags = arguments[1];
        const auto address = api == HeapApi::allocate ? 0 : arguments[2];
        auto* heap = select_heap(arguments[0], address);
        if (api == HeapApi::free) {
            if (!heap || flags) {
                thread.last_error = ERROR_INVALID_PARAMETER;
                return FALSE;
            }
            if (!address) {
                return TRUE;
            }
            const auto status = heap->free(address);
            if (status == GuestHeapStatus::ok) {
                return TRUE;
            }
            thread.last_error = free_error(status);
            return FALSE;
        }
        if (api == HeapApi::size) {
            const bool valid = heap && !(flags & ~DWORD{HEAP_NO_SERIALIZE});
            const auto size = valid ? heap->allocation_size(address) : std::nullopt;
            return size.value_or(UINT32_MAX);
        }

        // These APIs report failure through the null result without changing LastError.
        const auto allowed = api == HeapApi::allocate ? DWORD{HEAP_ZERO_MEMORY}
                                                     : DWORD{HEAP_ZERO_MEMORY | HEAP_REALLOC_IN_PLACE_ONLY};
        if (!heap || (flags & ~allowed)) {
            return 0;
        }
        const bool zero_memory = (flags & HEAP_ZERO_MEMORY) != 0;
        auto result = api == HeapApi::allocate
            ? allocate(arguments[0], arguments[2], zero_memory)
            : heap->reallocate(address, arguments[3], zero_memory, (flags & HEAP_REALLOC_IN_PLACE_ONLY) != 0);
        if (api == HeapApi::reallocate && result.status == GuestHeapStatus::out_of_memory &&
            arguments[0] != heap_handle && !(flags & HEAP_REALLOC_IN_PLACE_ONLY)) {
            result = relocate(arguments[0], *heap, address, arguments[3], zero_memory);
        }
        return result.status == GuestHeapStatus::ok ? result.address : 0;
    });
    return true;
}

} // namespace pirates
