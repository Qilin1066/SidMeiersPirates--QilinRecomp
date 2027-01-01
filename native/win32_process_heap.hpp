#pragma once

#include "guest_heap.hpp"
#include "win32_thunks.hpp"

#include <list>
#include <mutex>
#include <unordered_map>

namespace pirates {

// A default heap and bounded private heaps in one writable guest mapping.
class Win32ProcessHeap {
public:
    Win32ProcessHeap(std::span<std::byte> arena, std::uint32_t guest_base);

    [[nodiscard]] static std::span<const Pe32ImportThunk> imports() noexcept;
    [[nodiscard]] static std::optional<Win32ThunkDescription> describe(std::uint32_t address) noexcept;
    bool invoke(X86ThreadState& thread, const X86Memory& memory);

private:
    enum class Reservation { private_heap, global_fixed, local_fixed };

    struct Segment {
        Segment(std::span<std::byte> arena, std::uint32_t address)
            : backing_address(address), capacity(static_cast<std::uint32_t>(arena.size())), heap(arena, address) {}

        std::uint32_t backing_address;
        std::uint32_t capacity;
        GuestHeap heap;
    };
    // A heap without a maximum size gains segments from the arena when its current ones are full.
    struct PrivateHeap {
        std::list<Segment> segments;
        bool growable;
    };

    [[nodiscard]] GuestHeap* select_heap(std::uint32_t handle, std::uint32_t address);
    [[nodiscard]] std::uint32_t default_segment_size() const noexcept;
    bool add_segment(PrivateHeap& heap, std::uint32_t capacity);
    [[nodiscard]] GuestHeapResult allocate(std::uint32_t handle, std::uint32_t bytes, bool zero);
    [[nodiscard]] GuestHeapResult relocate(std::uint32_t handle, GuestHeap& source, std::uint32_t address,
                                           std::uint32_t bytes, bool zero);
    [[nodiscard]] GuestHeapResult reserve(std::uint32_t bytes, bool zero, Reservation kind);
    std::uint32_t create_private(std::span<const std::uint32_t> args, X86ThreadState& thread);
    std::uint32_t destroy_private(std::uint32_t handle, X86ThreadState& thread);
    std::uint32_t alloc_fixed(std::span<const std::uint32_t> args, Reservation kind, X86ThreadState& thread);
    std::uint32_t free_fixed(std::uint32_t address, Reservation kind, X86ThreadState& thread);

    std::span<std::byte> arena_;
    std::uint32_t guest_base_;
    GuestHeap heap_;
    std::mutex mutex_;
    std::uint32_t next_private_handle_ = 1;
    std::unordered_map<std::uint32_t, PrivateHeap> private_heaps_;
    std::unordered_map<std::uint32_t, Reservation> reservations_;
};

} // namespace pirates
