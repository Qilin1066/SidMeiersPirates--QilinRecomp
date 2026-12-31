#include "guest_heap.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <span>
#include <stdexcept>
#include <thread>

namespace {

using pirates::GuestHeap;
using pirates::GuestHeapStatus;

void check(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void check_allocation_and_reuse() {
    constexpr std::uint32_t base = 0x10003;
    std::array<std::byte, 128> arena{};
    GuestHeap heap(arena, base);
    std::ranges::fill(arena, std::byte{0x99});

    const auto first = heap.allocate(13, true);
    const auto zero = heap.allocate(0, true);
    check(first.status == GuestHeapStatus::ok && zero.status == GuestHeapStatus::ok,
          "Could not allocate a payload and a zero-size block");
    check(first.address % 8 == 0 && zero.address % 8 == 0 && first.address != zero.address,
          "Guest addresses must be aligned and distinct even for a zero-size allocation");
    check(heap.allocation_size(first.address) == 13u && heap.allocation_size(zero.address) == 0u &&
              !heap.allocation_size(first.address + 1) && !heap.allocation_size(base - 1),
          "Heap size query must report requested sizes for exact live allocation starts");
    const auto payload = std::span(arena).subspan(first.address - base, 13);
    check(std::ranges::all_of(payload, [](std::byte b) { return b == std::byte{}; }),
          "Zero-memory allocation leaked old arena contents");
    check(heap.free(base - 1) == GuestHeapStatus::invalid_pointer &&
          heap.free(first.address + 1) == GuestHeapStatus::invalid_pointer &&
          heap.free(0) == GuestHeapStatus::invalid_pointer &&
          heap.reallocate(base + 127, 4).status == GuestHeapStatus::invalid_pointer,
          "Heap accepted an interior, null or foreign address");
    check(heap.free(first.address) == GuestHeapStatus::ok &&
          heap.free(first.address) == GuestHeapStatus::invalid_pointer && !heap.allocation_size(first.address),
          "Heap failed to release a valid block or accepted a double free");
    const auto reused = heap.allocate(13, true);
    check(reused.status == GuestHeapStatus::ok && reused.address == first.address,
          "A free gap was not reused");
    check(heap.free(reused.address) == GuestHeapStatus::ok && heap.free(zero.address) == GuestHeapStatus::ok,
          "Could not free reused and zero-size blocks");
}

void check_resize_and_exhaustion() {
    constexpr std::uint32_t base = 0x20000;
    std::array<std::byte, 112> arena{};
    GuestHeap heap(arena, base);
    const auto first = heap.allocate(8, true);
    const auto neighbor = heap.allocate(8);
    check(first.status == GuestHeapStatus::ok && neighbor.status == GuestHeapStatus::ok,
          "Could not allocate both resize fixtures");
    const auto payload = std::span(arena).subspan(first.address - base, 8);
    std::ranges::fill(payload, std::byte{0x42});

    const auto restricted = heap.reallocate(first.address, 24, true, true);
    const auto exhausted = heap.reallocate(first.address, std::numeric_limits<std::uint32_t>::max(), true);
    check(restricted.status == GuestHeapStatus::out_of_memory && exhausted.status == GuestHeapStatus::out_of_memory,
          "An in-place collision or an oversized allocation was accepted");
    check(std::ranges::all_of(payload, [](std::byte b) { return b == std::byte{0x42}; }),
          "An unsuccessful resize changed the old payload");
    const auto moved = heap.reallocate(first.address, 24, true);
    check(moved.status == GuestHeapStatus::ok && moved.address != first.address &&
          heap.free(first.address) == GuestHeapStatus::invalid_pointer,
          "Moving resize did not retire the old address");
    const auto replacement = std::span(arena).subspan(moved.address - base, 24);
    check(std::ranges::all_of(replacement.first<8>(), [](std::byte b) { return b == std::byte{0x42}; }) &&
          std::ranges::all_of(replacement.last<16>(), [](std::byte b) { return b == std::byte{}; }),
          "Moving resize did not preserve the old bytes and clear the new bytes");

    const auto shrunk = heap.reallocate(moved.address, 4);
    const auto grown = heap.reallocate(moved.address, 12, true, true);
    check(shrunk.status == GuestHeapStatus::ok && shrunk.address == moved.address &&
          grown.status == GuestHeapStatus::ok && grown.address == moved.address,
          "A shrink or gap growth needlessly relocated a block");
    check(heap.allocation_size(grown.address) == 12u && !heap.allocation_size(first.address),
          "Heap size query did not track reallocation and retirement");
    check(std::ranges::all_of(replacement.first<4>(), [](std::byte b) { return b == std::byte{0x42}; }) &&
          std::ranges::all_of(replacement.subspan(4, 8), [](std::byte b) { return b == std::byte{}; }),
          "Growth after a shrink did not preserve live bytes and clear the expanded tail");
    check(heap.free(moved.address) == GuestHeapStatus::ok && heap.free(neighbor.address) == GuestHeapStatus::ok,
          "Resize damaged the guards or a neighboring block");
}

void check_guards_and_address_limit() {
    constexpr std::uint32_t base = 0xffffffc0;
    std::array<std::byte, 64> arena{};
    GuestHeap heap(arena, base);
    const auto first = heap.allocate(16);
    const auto second = heap.allocate(16);
    check(first.status == GuestHeapStatus::ok && second.status == GuestHeapStatus::ok &&
          heap.allocate(0).status == GuestHeapStatus::out_of_memory, "Incorrect high guest address capacity");

    auto& leading = arena[first.address - base - 1];
    const auto original = leading;
    leading ^= std::byte{0x01};
    arena[second.address - base + 16] ^= std::byte{0x01};
    check(!heap.allocation_size(first.address) && !heap.allocation_size(second.address) &&
          heap.free(first.address) == GuestHeapStatus::corrupted_guard &&
          heap.reallocate(second.address, 4).status == GuestHeapStatus::corrupted_guard,
          "Guest heap failed to report a damaged leading or trailing guard");
    leading = original;
    check(heap.free(first.address) == GuestHeapStatus::corrupted_guard &&
          heap.allocate(1).status == GuestHeapStatus::out_of_memory,
          "A block with observed corruption was made available for reuse");

    try {
        GuestHeap invalid(arena, base + 1);
    } catch (const std::invalid_argument&) {
        return;
    }
    throw std::runtime_error("Guest heap accepted an arena that wraps the guest address space");
}

void check_address_order_after_resize_and_coalescing() {
    constexpr std::uint32_t base = 0x60003;
    std::array<std::byte, 160> arena{};
    GuestHeap heap(arena, base);
    const auto first = heap.allocate(25);
    const auto second = heap.allocate(8);
    const auto third = heap.allocate(1);
    check(first.address == base + 13 && second.address == base + 61 && third.address == base + 85,
          "Alignment padding changed first-fit guest addresses");
    check(heap.reallocate(first.address, 1, false, true).address == first.address,
          "In-place shrink could not make a usable aligned gap");
    const auto room = heap.allocate(0);
    check(room.address == base + 37 && heap.free(room.address) == GuestHeapStatus::ok &&
              heap.reallocate(first.address, 25, false, true).address == first.address,
          "First-fit lost the freed space or could not reclaim it during growth");
    const auto fourth = heap.allocate(1);
    check(fourth.address == base + 109 && heap.free(second.address) == GuestHeapStatus::ok &&
              heap.free(third.address) == GuestHeapStatus::ok,
          "Heap reused an unusable padding sliver or could not coalesce neighbors");
    const auto coalesced = heap.allocate(30);
    check(coalesced.address == second.address, "Coalescing omitted alignment padding or changed address order");
}

void check_concurrent_allocations() {
    constexpr std::uint32_t base = 0x50000;
    std::array<std::byte, 512> arena{};
    GuestHeap heap(arena, base);
    std::atomic_bool failed = false;
    std::array<std::jthread, 4> workers;
    for (auto& worker : workers) {
        worker = std::jthread([&] {
            for (unsigned iteration = 0; iteration < 100; ++iteration) {
                const auto allocation = heap.allocate(16, true);
                if (allocation.status != GuestHeapStatus::ok) {
                    failed = true;
                    return;
                }
                auto payload = std::span(arena).subspan(allocation.address - base, 16);
                std::ranges::fill(payload, std::byte{0xb2});
                const auto resized = heap.reallocate(allocation.address, 30, true);
                if (resized.status != GuestHeapStatus::ok || heap.free(resized.address) != GuestHeapStatus::ok) {
                    failed = true;
                    return;
                }
            }
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    check(!failed && heap.allocate(496).status == GuestHeapStatus::ok,
          "Concurrent allocation, resize and free left an invalid or unreclaimed block");
}

} // namespace

int main() {
    try {
        check_allocation_and_reuse();
        check_resize_and_exhaustion();
        check_guards_and_address_limit();
        check_address_order_after_resize_and_coalescing();
        check_concurrent_allocations();
        std::cout << "Guest heap alignment, reuse, resize, guards and concurrent ownership passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
