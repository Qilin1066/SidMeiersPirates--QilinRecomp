#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

namespace pirates {

enum class GuestHeapStatus {
    ok,
    out_of_memory,
    invalid_pointer,
    corrupted_guard,
};

struct GuestHeapResult {
    GuestHeapStatus status = GuestHeapStatus::out_of_memory;
    std::uint32_t address = 0;
};

// The caller owns the writable arena and keeps its guest mapping stable for
// this object's lifetime. Metadata is host-only. Operations serialize metadata
// and their arena writes; callers synchronize access to the payloads they use.
class GuestHeap {
public:
    GuestHeap(std::span<std::byte> arena, std::uint32_t guest_base);
    GuestHeap(const GuestHeap&) = delete;
    GuestHeap& operator=(const GuestHeap&) = delete;

    [[nodiscard]] GuestHeapResult allocate(std::uint32_t bytes, bool zero_memory = false);
    [[nodiscard]] GuestHeapResult reallocate(std::uint32_t address, std::uint32_t bytes,
                                             bool zero_memory = false, bool in_place_only = false);
    [[nodiscard]] std::optional<std::uint32_t> allocation_size(std::uint32_t address);
    [[nodiscard]] GuestHeapStatus free(std::uint32_t address);

private:
    struct Block {
        std::uint32_t bytes;
        bool guard_failed = false;
    };

    using Blocks = std::map<std::size_t, Block>;
    struct FreeRange {
        std::size_t begin;
        std::size_t limit;
    };

    Blocks::iterator reserve(std::uint32_t bytes);
    [[nodiscard]] std::optional<std::size_t> fit(std::size_t begin, std::size_t limit,
                                                 std::size_t payload_bytes) const noexcept;
    void resize_gap(std::size_t old_begin, std::size_t begin, std::size_t limit);
    Blocks::iterator find(std::uint32_t address);
    bool guards_intact(Blocks::iterator block);
    void write_guards(Blocks::const_iterator block);
    void release(Blocks::iterator block);
    [[nodiscard]] std::uint32_t address_of(Blocks::const_iterator block) const;

    std::span<std::byte> arena_;
    std::uint32_t guest_base_;
    std::mutex mutex_;
    Blocks blocks_;
    // Only gaps that can fit an aligned payload and both guards enter this index.
    // Allocation reserves capacity for every possible gap at the new live block count.
    std::vector<FreeRange> free_ranges_;
};

} // namespace pirates
