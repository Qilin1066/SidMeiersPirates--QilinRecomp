#include "guest_heap.hpp"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <new>
#include <optional>
#include <stdexcept>

namespace pirates {
namespace {

constexpr std::size_t guard_bytes = 8;
constexpr std::uint64_t alignment = 8;
constexpr std::uint64_t guest_limit = std::uint64_t{1} << 32;
constexpr std::byte front_guard{0xa5};
constexpr std::byte back_guard{0x5a};
constexpr std::byte released{0xdd};
constexpr std::byte uninitialized{0xcd};

std::size_t physical_size(std::uint32_t bytes) {
    return std::max<std::uint32_t>(bytes, 1);
}

} // namespace

GuestHeap::GuestHeap(std::span<std::byte> arena, std::uint32_t guest_base)
    : arena_(arena), guest_base_(guest_base) {
    if (arena.size() > guest_limit - guest_base) {
        throw std::invalid_argument("Guest heap arena extends beyond the 32-bit address space");
    }
}

GuestHeap::Blocks::iterator GuestHeap::reserve(std::uint32_t bytes) {
    const auto needed = static_cast<std::uint64_t>(physical_size(bytes)) + guard_bytes;
    const auto fit = [&](std::size_t begin, std::size_t limit) -> std::optional<std::size_t> {
        const auto after_guard = static_cast<std::uint64_t>(guest_base_) + begin + guard_bytes;
        const auto payload = ((after_guard + alignment - 1) & ~(alignment - 1)) - guest_base_;
        if (payload <= limit && needed <= limit - payload) {
            return static_cast<std::size_t>(payload);
        }
        return std::nullopt;
    };
    std::size_t begin = 0;
    try {
        for (auto block = blocks_.begin(); block != blocks_.end(); ++block) {
            if (const auto offset = fit(begin, block->first - guard_bytes)) {
                return blocks_.emplace_hint(block, *offset, Block{bytes});
            }
            begin = block->first + physical_size(block->second.bytes) + guard_bytes;
        }
        if (const auto offset = fit(begin, arena_.size())) {
            return blocks_.emplace_hint(blocks_.end(), *offset, Block{bytes});
        }
    } catch (const std::bad_alloc&) {
        return blocks_.end();
    }
    return blocks_.end();
}

GuestHeap::Blocks::iterator GuestHeap::find(std::uint32_t address) {
    return address >= guest_base_ ? blocks_.find(address - guest_base_) : blocks_.end();
}

bool GuestHeap::guards_intact(Blocks::iterator block) {
    if (block->second.guard_failed) {
        return false;
    }
    const auto front = arena_.subspan(block->first - guard_bytes, guard_bytes);
    const auto back = arena_.subspan(block->first + physical_size(block->second.bytes), guard_bytes);
    const bool intact = std::ranges::all_of(front, [](std::byte value) { return value == front_guard; }) &&
                        std::ranges::all_of(back, [](std::byte value) { return value == back_guard; });
    // Exclude a block from reuse after any observed corruption.
    block->second.guard_failed = !intact;
    return intact;
}

void GuestHeap::write_guards(Blocks::const_iterator block) {
    std::ranges::fill(arena_.subspan(block->first - guard_bytes, guard_bytes), front_guard);
    std::ranges::fill(arena_.subspan(block->first + physical_size(block->second.bytes), guard_bytes), back_guard);
}

void GuestHeap::release(Blocks::iterator block) {
    std::ranges::fill(arena_.subspan(block->first - guard_bytes, physical_size(block->second.bytes) + 2 * guard_bytes),
                      released);
    blocks_.erase(block);
}

std::uint32_t GuestHeap::address_of(Blocks::const_iterator block) const {
    return guest_base_ + static_cast<std::uint32_t>(block->first);
}

GuestHeapResult GuestHeap::allocate(std::uint32_t bytes, bool zero_memory) {
    const std::lock_guard lock(mutex_);
    const auto block = reserve(bytes);
    if (block == blocks_.end()) {
        return {};
    }
    std::ranges::fill(arena_.subspan(block->first, physical_size(bytes)), zero_memory ? std::byte{} : uninitialized);
    write_guards(block);
    return {GuestHeapStatus::ok, address_of(block)};
}

GuestHeapResult GuestHeap::reallocate(std::uint32_t address, std::uint32_t bytes, bool zero_memory,
                                      bool in_place_only) {
    const std::lock_guard lock(mutex_);
    const auto old = find(address);
    if (old == blocks_.end()) {
        return {GuestHeapStatus::invalid_pointer, 0};
    }
    if (!guards_intact(old)) {
        return {GuestHeapStatus::corrupted_guard, 0};
    }
    const auto next = std::next(old);
    const auto limit = next == blocks_.end() ? arena_.size() : next->first - guard_bytes;
    if (static_cast<std::uint64_t>(physical_size(bytes)) + guard_bytes <= limit - old->first) {
        const auto old_size = physical_size(old->second.bytes);
        const auto new_size = physical_size(bytes);
        if (new_size < old_size) {
            std::ranges::fill(arena_.subspan(old->first + new_size, old_size - new_size + guard_bytes), released);
        }
        if (bytes > old->second.bytes) {
            std::ranges::fill(arena_.subspan(old->first + old->second.bytes, bytes - old->second.bytes),
                              zero_memory ? std::byte{} : uninitialized);
        }
        old->second.bytes = bytes;
        write_guards(old);
        return {GuestHeapStatus::ok, address};
    }
    if (in_place_only) {
        return {};
    }

    const auto replacement = reserve(bytes);
    if (replacement == blocks_.end()) {
        return {};
    }
    const auto preserved = std::min(bytes, old->second.bytes);
    auto destination = arena_.subspan(replacement->first, physical_size(bytes));
    std::memcpy(destination.data(), arena_.data() + old->first, preserved);
    std::ranges::fill(destination.subspan(preserved), zero_memory ? std::byte{} : uninitialized);
    write_guards(replacement);
    release(old);
    return {GuestHeapStatus::ok, address_of(replacement)};
}

GuestHeapStatus GuestHeap::free(std::uint32_t address) {
    const std::lock_guard lock(mutex_);
    const auto block = find(address);
    if (block == blocks_.end()) {
        return GuestHeapStatus::invalid_pointer;
    }
    if (!guards_intact(block)) {
        return GuestHeapStatus::corrupted_guard;
    }
    release(block);
    return GuestHeapStatus::ok;
}

} // namespace pirates
