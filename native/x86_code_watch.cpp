#include "x86_code_watch.hpp"

#include <windows.h>

#include <algorithm>
#include <bit>
#include <cstdio>
#include <format>
#include <limits>
#include <stdexcept>
#include <system_error>

namespace pirates::recomp {
namespace {

constexpr std::uint64_t address_limit = std::uint64_t{1} << 32;
constexpr std::size_t max_instruction_bytes = 15;

} // namespace

std::size_t CodeWatch::host_page_size() {
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    if (!std::has_single_bit(info.dwPageSize)) {
        throw std::runtime_error("Invalid Windows page size for guest write-watch");
    }
    return info.dwPageSize;
}

void CodeWatch::Release::operator()(std::byte* address) const noexcept {
    static_cast<void>(VirtualFree(address, 0, MEM_RELEASE));
}

CodeWatch::CodeWatch(std::uint32_t memory_base, std::size_t memory_size)
    : memory_base_(memory_base), memory_size_(memory_size), page_size_(host_page_size()),
      page_base_(static_cast<std::uint32_t>(memory_base & ~(page_size_ - 1))),
      watched_first_(std::numeric_limits<std::size_t>::max()) {
    if (!memory_size_ || memory_size_ > address_limit - memory_base_) {
        throw std::invalid_argument("Invalid guest backing size for write-watch");
    }

    const auto covered = std::uint64_t{memory_base_ - page_base_} + memory_size_;
    const auto page_count = static_cast<std::size_t>((covered + page_size_ - 1) / page_size_);
    allocation_.reset(static_cast<std::byte*>(VirtualAlloc(nullptr, page_count * page_size_,
                                                           MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE)));
    if (!allocation_) {
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(),
                                "Could not reserve guest write-watch memory");
    }
    pages_.resize(page_count);
    writes_.resize(page_count);
}

std::span<std::byte> CodeWatch::memory() const {
    return {allocation_.get() + (memory_base_ - page_base_), memory_size_};
}

void CodeWatch::protect_guard_page(std::uint32_t address) {
    if (address < memory_base_ || address % page_size_ != 0 ||
        std::uint64_t{address} + page_size_ > std::uint64_t{memory_base_} + memory_size_) {
        throw std::invalid_argument("Guest stack guard is not a complete backing page");
    }
    DWORD previous{};
    if (!VirtualProtect(memory().data() + (address - memory_base_), page_size_, PAGE_NOACCESS, &previous)) {
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(),
                                "Could not protect the guest stack guard page");
    }
}

std::size_t CodeWatch::page_index(std::uint64_t address) const {
    return static_cast<std::size_t>((address - page_base_) / page_size_);
}

void CodeWatch::add_executable(std::uint32_t address, std::size_t size) {
    if (address < memory_base_ || !size || size > address_limit - address ||
        std::uint64_t{address} + size > std::uint64_t{memory_base_} + memory_size_) {
        throw std::invalid_argument("Executable range is outside guest write-watch memory");
    }

    Range range{address, std::uint64_t{address} + size};
    const auto first_page = page_index(range.start);
    const auto last_page = page_index(range.end - 1);
    for (auto page = first_page; page <= last_page; ++page) {
        pages_[page].executable = true;
    }
    watched_first_ = std::min(watched_first_, first_page);
    watched_limit_ = std::max(watched_limit_, last_page + 1);

    const auto first_range = std::ranges::lower_bound(ranges_, range.start, {}, &Range::end);
    auto next = first_range;
    while (next != ranges_.end() && next->start <= range.end) {
        range.start = std::min(range.start, next->start);
        range.end = std::max(range.end, next->end);
        ++next;
    }
    ranges_.insert(ranges_.erase(first_range, next), range);
}

const CodeWatch::Range* CodeWatch::region_at(std::uint32_t address) const {
    const auto range = std::ranges::upper_bound(ranges_, std::uint64_t{address}, {}, &Range::end);
    return range != ranges_.end() && address >= range->start ? &*range : nullptr;
}

bool CodeWatch::executable(std::uint32_t address) const {
    return region_at(address) != nullptr;
}

std::span<const std::byte> CodeWatch::instruction_bytes(std::uint32_t address) const {
    const auto* range = region_at(address);
    if (!range) {
        return {};
    }
    const auto available = static_cast<std::size_t>(range->end - address);
    return memory().subspan(address - memory_base_, std::min(available, max_instruction_bytes));
}

bool CodeWatch::invalidated(std::uint32_t start, std::uint32_t exclusive_end) const {
    if (start >= exclusive_end || exclusive_end <= page_base_ || watched_limit_ == 0) {
        return false;
    }

    const auto first = std::max(watched_first_, page_index(std::max(start, page_base_)));
    const auto limit = std::min(watched_limit_, page_index(exclusive_end - 1u) + 1);
    for (auto page = first; page < limit; ++page) {
        if (pages_[page].dirty) {
            return true;
        }
    }
    return false;
}

void CodeWatch::record(std::uint32_t pc, std::uint32_t address, std::size_t size, bool precise) {
    events_.push_back({pc, address, size, precise});
    std::fprintf(stderr, "Guest code write at PC=0x%08X %s=0x%08X size=%zu\n",
                 static_cast<unsigned>(pc), precise ? "address" : "watched_page", static_cast<unsigned>(address), size);
}

bool CodeWatch::notify_write(std::uint32_t pc, std::uint32_t address, std::size_t size) {
    if (!size || watched_limit_ == 0) {
        return false;
    }
    if (size > address_limit - address) {
        throw std::invalid_argument("Guest write span wraps the 32-bit address space");
    }

    const auto end = std::uint64_t{address} + size;
    auto found = false;
    for (auto range = std::ranges::upper_bound(ranges_, std::uint64_t{address}, {}, &Range::end);
         range != ranges_.end() && range->start < end; ++range) {
        const auto first = std::max(range->start, std::uint64_t{address});
        const auto last = std::min(range->end, end);
        for (auto page = page_index(first); page <= page_index(last - 1); ++page) {
            pages_[page].dirty = true;
            pages_[page].reported = true;
        }
        record(pc, static_cast<std::uint32_t>(first), static_cast<std::size_t>(last - first), true);
        found = true;
    }
    return found;
}

void CodeWatch::clear_reported() {
    for (auto page = watched_first_; page < watched_limit_; ++page) {
        pages_[page].reported = false;
    }
}

void CodeWatch::reset() {
    if (!watched_limit_) {
        return;
    }
    const auto status = ResetWriteWatch(allocation_.get() + watched_first_ * page_size_,
                                        (watched_limit_ - watched_first_) * page_size_);
    if (status != 0) {
        throw std::runtime_error(std::format("Could not reset guest write-watch (status {})", status));
    }
    clear_reported();
}

bool CodeWatch::poll(std::uint32_t pc) {
    if (!watched_limit_) {
        return false;
    }

    ULONG_PTR count = watched_limit_ - watched_first_;
    DWORD granularity = 0;
    const auto status = GetWriteWatch(WRITE_WATCH_FLAG_RESET, allocation_.get() + watched_first_ * page_size_,
                                      count * page_size_, writes_.data(), &count, &granularity);
    if (status != 0 || granularity != page_size_ || count > watched_limit_ - watched_first_) {
        throw std::runtime_error(std::format("Could not query guest write-watch (status {})", status));
    }

    const auto base = reinterpret_cast<std::uintptr_t>(allocation_.get());
    auto found = false;
    for (std::size_t index = 0; index < count; ++index) {
        const auto address = reinterpret_cast<std::uintptr_t>(writes_[index]);
        if (address < base || (address - base) % page_size_ != 0) {
            throw std::runtime_error("Windows returned an invalid guest write-watch address");
        }
        const auto page = (address - base) / page_size_;
        if (page < watched_first_ || page >= watched_limit_) {
            throw std::runtime_error("Windows returned a guest page outside the watched range");
        }
        if (pages_[page].executable) {
            pages_[page].dirty = true;
            if (!pages_[page].reported) {
                const auto guest_page = std::uint64_t{page_base_} + page * page_size_;
                record(pc, static_cast<std::uint32_t>(guest_page), page_size_, false);
                found = true;
            }
        }
    }
    clear_reported();
    return found;
}

} // namespace pirates::recomp
