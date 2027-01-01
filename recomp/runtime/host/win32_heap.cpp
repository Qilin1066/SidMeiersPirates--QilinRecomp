// The game's heap: HeapAlloc, VirtualAlloc, the C runtime's malloc and C++'s operator new over one allocator.
//
// The game allocates and frees some hundred thousand small blocks while it loads, so a small block costs a few host
// instructions: the address space is cut into 64 KB chunks, each of one block size, and a freed block goes on its
// size's list. What is known of a block is kept on the host, not beside it in guest memory, so a write past a block's
// end can't break the heap, and the size asked for is there for _msize. Larger blocks (from 32 KB) come from 16 MB
// arenas, best fit, neighbours joined when freed; the largest have reservations of their own.
//
// One guest thread runs at a time and natives aren't preempted, so nothing here locks.
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <utility>

#include "strf.hpp"
#include "winhost.hpp"

namespace qilin::host::win {
namespace {

constexpr uint32_t kChunk = 0x10000, kLargest = 0x8000, kArena = 0x1000000, kDirect = 0x800000;
constexpr uint32_t kFree = 0xFFFFFFFFu;
constexpr uint32_t kReadWrite = 4;

// Block sizes: by 16 up to 1 KB, then four to each doubling.
constexpr uint32_t kFine = 64, kClasses = kFine + 4 * 5;
constexpr std::array<uint32_t, kClasses> kSizes = [] {
    std::array<uint32_t, kClasses> s{};
    for (uint32_t i = 0; i < kFine; ++i) s[i] = 16 * (i + 1);
    for (uint32_t i = kFine; i < kClasses; ++i) {
        const uint32_t base = 1024u << ((i - kFine) / 4);
        s[i] = base + base / 4 * ((i - kFine) % 4 + 1);
    }
    return s;
}();
static_assert(kSizes.back() == kLargest);

constexpr uint32_t class_of(uint32_t bytes) {
    if (bytes <= 1024) return bytes ? (bytes - 1) / 16 : 0;
    const uint32_t octave = uint32_t(std::bit_width(bytes - 1)) - 11;  // 1025..2048: 0
    const uint32_t base = 1024u << octave;
    return kFine + 4 * octave + (bytes - base - 1) / (base / 4);
}
static_assert(class_of(1024) == 63 && class_of(1025) == 64 && class_of(2048) == 67 && class_of(2049) == 68 &&
              class_of(kLargest) == kClasses - 1);

struct Chunk {
    uint32_t block = 0;             // its block size
    uint32_t index = 0;             // the size's class
    std::vector<uint32_t> asked;    // each block's size as asked for, kFree when it isn't in use
};

struct Arena {
    uint32_t base = 0, committed = 0;  // bytes from the base
};

class Heap {
public:
    uint32_t allocate(uint32_t bytes) {
        if (bytes > kLargest) return allocate_large(bytes);
        const uint32_t k = class_of(bytes);
        std::vector<uint32_t>& list = free_[k];
        if (list.empty() && !refill(k)) return 0;
        const uint32_t at = list.back();
        list.pop_back();
        Chunk& chunk = *chunks_[at >> 16];
        chunk.asked[(at & 0xFFFF) / chunk.block] = bytes;
        return at;
    }

    // False: not a block in use.
    bool release(uint32_t at) {
        if (Chunk* chunk = chunks_[at >> 16].get()) {
            const uint32_t slot = (at & 0xFFFF) / chunk->block;
            if ((at & 0xFFFF) % chunk->block || slot >= chunk->asked.size() || chunk->asked[slot] == kFree)
                return false;
            chunk->asked[slot] = kFree;
            free_[chunk->index].push_back(at);
            return true;
        }
        const auto it = large_.find(at);
        if (it == large_.end()) return false;
        const Large block = it->second;
        large_.erase(it);
        if (block.direct) vm().release(at);
        else give_back(at, block.room);
        return true;
    }

    std::optional<uint32_t> size(uint32_t at) const {
        if (const Chunk* chunk = chunks_[at >> 16].get()) {
            const uint32_t slot = (at & 0xFFFF) / chunk->block;
            if ((at & 0xFFFF) % chunk->block || slot >= chunk->asked.size() || chunk->asked[slot] == kFree)
                return std::nullopt;
            return chunk->asked[slot];
        }
        const auto it = large_.find(at);
        return it == large_.end() ? std::nullopt : std::optional(it->second.asked);
    }

    // The block grown or shrunk where it is, if it has the room.
    bool resize(uint32_t at, uint32_t bytes) {
        if (Chunk* chunk = chunks_[at >> 16].get()) {
            if (bytes > chunk->block || (bytes < chunk->block / 2 && chunk->block > 64)) return false;
            chunk->asked[(at & 0xFFFF) / chunk->block] = bytes;
            return true;
        }
        const auto it = large_.find(at);
        if (it == large_.end() || bytes > it->second.room || bytes < it->second.room / 2) return false;
        it->second.asked = bytes;
        return true;
    }

private:
    struct Large {
        uint32_t asked, room;
        bool direct;
    };
    std::array<std::vector<uint32_t>, kClasses> free_;
    std::array<std::unique_ptr<Chunk>, 0x10000> chunks_;
    std::map<uint32_t, Large> large_;
    std::map<uint32_t, uint32_t> gaps_;                // arenas' free ranges: address to size
    std::set<std::pair<uint32_t, uint32_t>> by_size_;  // the same by size, then address
    std::vector<Arena> arenas_;
    uint32_t next_ = 0, end_ = 0;  // chunks still to cut from the last reservation

    bool refill(uint32_t k) {
        if (next_ == end_) {
            // 1 MB of address space at a time; its pages are committed chunk by chunk.
            constexpr uint32_t kRun = 16 * kChunk;
            next_ = vm().reserve(0, kRun, kReadWrite, false);
            end_ = next_ ? next_ + kRun : 0;
            if (!next_) return false;
        }
        const uint32_t base = next_;
        if (!vm().commit(base, kChunk, kReadWrite)) return false;
        next_ += kChunk;
        auto chunk = std::make_unique<Chunk>();
        chunk->block = kSizes[k];
        chunk->index = k;
        const uint32_t count = kChunk / chunk->block;
        chunk->asked.assign(count, kFree);
        // The lowest address first.
        for (uint32_t i = count; i-- > 0;) free_[k].push_back(base + i * chunk->block);
        chunks_[base >> 16] = std::move(chunk);
        return true;
    }

    void add_gap(uint32_t at, uint32_t size) {
        gaps_[at] = size;
        by_size_.insert({size, at});
    }
    void drop_gap(std::map<uint32_t, uint32_t>::iterator it) {
        by_size_.erase({it->second, it->first});
        gaps_.erase(it);
    }
    void give_back(uint32_t at, uint32_t size) {
        auto after = gaps_.upper_bound(at);
        if (after != gaps_.end() && after->first == at + size && (after->first & (kArena - 1))) {
            size += after->second;
            drop_gap(after);
            after = gaps_.upper_bound(at);
        }
        if (after != gaps_.begin()) {
            const auto before = std::prev(after);
            if (before->first + before->second == at && (at & (kArena - 1))) {
                at = before->first;
                size += before->second;
                drop_gap(before);
            }
        }
        add_gap(at, size);
    }
    bool committed(uint32_t at, uint32_t size) {
        for (Arena& a : arenas_) {
            if (at < a.base || at >= a.base + kArena) continue;
            const uint32_t need = at + size - a.base;
            if (need <= a.committed) return true;
            const uint32_t to = std::min(kArena, (need + 0x3FFFF) & ~0x3FFFFu);
            if (!vm().commit(a.base + a.committed, to - a.committed, kReadWrite)) return false;
            a.committed = to;
            return true;
        }
        return false;
    }
    uint32_t allocate_large(uint32_t bytes) {
        if (bytes > 0x7FFE0000u) return 0;
        const uint32_t room = (bytes + 0xFFF) & ~0xFFFu;
        if (room > kDirect) {
            const uint32_t at = vm().reserve(0, room, kReadWrite, false);
            if (!at) return 0;
            if (!vm().commit(at, room, kReadWrite)) {
                vm().release(at);
                return 0;
            }
            large_[at] = {bytes, room, true};
            return at;
        }
        auto fit = by_size_.lower_bound({room, 0});
        if (fit == by_size_.end()) {
            const uint32_t base = vm().reserve(0, kArena, kReadWrite, false, kArena);
            if (!base) return 0;
            arenas_.push_back({base, 0});
            add_gap(base, kArena);
            fit = by_size_.lower_bound({room, 0});
        }
        const auto [size, at] = *fit;
        if (!committed(at, room)) return 0;
        drop_gap(gaps_.find(at));
        if (size > room) add_gap(at + room, size - room);
        large_[at] = {bytes, room, false};
        return at;
    }
};

Heap& heap() {
    static Heap* h = new Heap;
    return *h;
}

void no_room(uint32_t bytes) {
    warn("no room in the game's memory for %u bytes (%llu KB in use)\n", bytes,
              static_cast<unsigned long long>(vm().committed_bytes() / 1024));
}

// A pointer that isn't a block in use: Windows XP's heap ignores most of these, and so does this one, but says so.
void not_a_block(const char* what, uint32_t at, uint32_t caller) {
    static int said = 0;
    if (said++ < 20) warn("%s of %08X, which isn't an allocated block, from %08X\n", what, at, caller);
}

void release_checked(rt::Context& c, const char* what, uint32_t at) {
    if (at && !heap().release(at)) not_a_block(what, at, ld32(c, c.esp));
}

// ---- kernel32
constexpr uint32_t kZeroMemory = 8, kReallocInPlace = 0x10, kGenerateExceptions = 4;
constexpr uint32_t kProcessHeap = 0x00140000;
uint32_t g_next_heap = kProcessHeap + 0x10000;
std::map<uint32_t, std::set<uint32_t>> g_private;  // heaps made with HeapCreate: their blocks, freed with them

void get_process_heap(rt::Context& c) { ret(c, kProcessHeap, 0); }
void heap_create(rt::Context& c) {
    const uint32_t h = g_next_heap;
    g_next_heap += 0x10000;
    g_private[h];
    ret(c, h, 12);
}
void heap_destroy(rt::Context& c) {
    const auto it = g_private.find(arg(c, 0));
    if (it == g_private.end()) return fail(c, kErrorInvalidHandle, 4);
    for (const uint32_t block : it->second) heap().release(block);
    g_private.erase(it);
    ret(c, 1, 4);
}
void heap_alloc_import(rt::Context& c) {
    const uint32_t h = arg(c, 0), flags = arg(c, 1), bytes = arg(c, 2);
    const uint32_t block = heap().allocate(bytes);
    if (!block) {
        no_room(bytes);
        if (flags & kGenerateExceptions) stop(c, "HeapAlloc: no memory, and the heap raises exceptions");
        return fail(c, kErrorNotEnoughMemory, 12);
    }
    if (flags & kZeroMemory) std::memset(at(c, block), 0, bytes);
    if (const auto it = g_private.find(h); it != g_private.end()) it->second.insert(block);
    ret(c, block, 12);
}
void heap_free_import(rt::Context& c) {
    const uint32_t block = arg(c, 2);
    if (const auto it = g_private.find(arg(c, 0)); it != g_private.end()) it->second.erase(block);
    release_checked(c, "HeapFree", block);
    ret(c, 1, 12);
}
void heap_realloc_import(rt::Context& c) {
    const uint32_t h = arg(c, 0), flags = arg(c, 1), old = arg(c, 2), bytes = arg(c, 3);
    const auto before = heap().size(old);
    if (!before) return fail(c, kErrorInvalidParameter, 16);
    uint32_t block = old;
    if (!heap().resize(old, bytes)) {
        if (flags & kReallocInPlace) return fail(c, kErrorNotEnoughMemory, 16);
        block = heap_realloc(c, old, bytes);
        if (!block) return fail(c, kErrorNotEnoughMemory, 16);
        if (const auto it = g_private.find(h); it != g_private.end()) it->second.erase(old), it->second.insert(block);
    }
    if ((flags & kZeroMemory) && bytes > *before) std::memset(at(c, block + *before), 0, bytes - *before);
    ret(c, block, 16);
}
void heap_size_import(rt::Context& c) {
    const auto size = heap().size(arg(c, 2));
    if (!size) return fail(c, kErrorInvalidParameter, 12, 0xFFFFFFFFu);
    ret(c, *size, 12);
}

void virtual_alloc(rt::Context& c) {
    const uint32_t address = arg(c, 0), size = arg(c, 1), type = arg(c, 2), protect = arg(c, 3);
    constexpr uint32_t kCommit = VirtualMemory::kMemCommit, kReserve = VirtualMemory::kMemReserve, kTopDown = 0x100000;
    if (!size || (type & ~(kCommit | kReserve | kTopDown)) || !(type & (kCommit | kReserve)))
        return fail(c, kErrorInvalidParameter, 16);
    uint32_t base = address & ~(VirtualMemory::kPage - 1);
    bool reserved = false;
    if ((type & kReserve) || !address) {
        base = vm().reserve(address, size, protect, (type & kTopDown) != 0);
        if (!base) return fail(c, address ? 487 : kErrorNotEnoughMemory, 16);  // ERROR_INVALID_ADDRESS
        reserved = true;
    }
    if ((type & kCommit) && !vm().commit(address ? address : base, size, protect)) {
        if (reserved) vm().release(base);
        return fail(c, 487, 16);
    }
    ret(c, base, 16);
}
void virtual_free(rt::Context& c) {
    const uint32_t address = arg(c, 0), size = arg(c, 1), type = arg(c, 2);
    bool done = false;
    if (type == 0x8000) done = !size && vm().release(address);  // MEM_RELEASE
    else if (type == 0x4000) done = vm().decommit(address, size);
    if (!done) return fail(c, kErrorInvalidParameter, 12);
    ret(c, 1, 12);
}
void virtual_query(rt::Context& c) {
    const uint32_t address = arg(c, 0), out = arg(c, 1), bytes = arg(c, 2);
    if (bytes < 28) return fail(c, 24, 12);  // ERROR_BAD_LENGTH
    if (address >= kViewsLo && address < kViewsHi) rt::trap(0, "VirtualQuery of a mapped file isn't implemented");
    VirtualMemory::Info i{};
    constexpr uint32_t kImage = 0x1000000;
    const Module* in = nullptr;
    for (const Module& m : modules())
        if (address - m.base < m.size) in = &m;
    if (in) {
        // A module's page: its section's protection, as the loader leaves it.
        const uint32_t page = address & ~0xFFFu;
        i = {page, in->base, 0x80, 0x1000, VirtualMemory::kMemCommit, 2, kImage};
        for (const Module::Section& s : in->sections)
            if (page >= s.lo && page < s.hi)
                i.protect = s.code ? 0x20 : s.writable ? 4 : 2, i.size = ((s.hi + 0xFFF) & ~0xFFFu) - page;
    } else if (const auto q = vm().query(address)) {
        i = *q;
    } else {
        return fail(c, kErrorInvalidParameter, 12);
    }
    const uint32_t words[] = {i.base, i.allocation_base, i.allocation_protect, i.size, i.state, i.protect, i.type};
    for (uint32_t k = 0; k < 7; ++k) st32(c, out + 4 * k, words[k]);
    ret(c, 28, 12);
}
// Lifted code isn't read from guest memory, so a page's protection is only what VirtualQuery says of it.
void virtual_protect(rt::Context& c) {
    const uint32_t address = arg(c, 0), old = arg(c, 3);
    uint32_t before = 4;
    if (const auto q = vm().query(address)) before = q->protect;
    if (!old) return fail(c, 998, 16);  // ERROR_NOACCESS
    st32(c, old, before);
    ret(c, 1, 16);
}

// ---- msvcr71
void crt_malloc(rt::Context& c) {
    const uint32_t bytes = arg(c, 0), block = bytes > 0xFFFFFFE0u ? 0 : heap().allocate(bytes);
    if (!block) {
        no_room(bytes);
        set_errno(c, 12);  // ENOMEM
    }
    ret(c, block, 0);
}
void crt_calloc(rt::Context& c) {
    const uint64_t bytes = uint64_t(arg(c, 0)) * arg(c, 1);
    const uint32_t block = bytes > 0x7FFE0000u ? 0 : heap().allocate(uint32_t(bytes));
    if (block) std::memset(at(c, block), 0, size_t(bytes));
    else no_room(uint32_t(bytes));
    ret(c, block, 0);
}
void crt_realloc(rt::Context& c) {
    const uint32_t old = arg(c, 0), bytes = arg(c, 1);
    if (old && !bytes) {
        release_checked(c, "realloc", old);
        return ret(c, 0, 0);
    }
    ret(c, heap_realloc(c, old, bytes), 0);
}
void crt_free(rt::Context& c) {
    release_checked(c, "free", arg(c, 0));
    ret(c, arg(c, 0), 0);
}
void crt_msize(rt::Context& c) {
    const auto size = heap().size(arg(c, 0));
    ret(c, size ? *size : 0xFFFFFFFFu, 0);
}
// operator new: the handler _set_new_handler installs isn't imported, so a failure is bad_alloc, which this game never
// expects; it stops here, where the size is known.
void operator_new(rt::Context& c) {
    const uint32_t bytes = arg(c, 0), block = heap().allocate(bytes ? bytes : 1);
    if (!block) {
        no_room(bytes);
        stop(c, strf("operator new: no room for %u bytes", bytes));
    }
    ret(c, block, 0);
}
void callnewh(rt::Context& c) { ret(c, 0, 0); }  // no handler: the caller gives up

}  // namespace

uint32_t heap_alloc(uint32_t bytes) { return heap().allocate(bytes); }
void heap_free(uint32_t address) {
    if (address) heap().release(address);
}
std::optional<uint32_t> heap_size(uint32_t address) { return heap().size(address); }
uint32_t heap_realloc(rt::Context& c, uint32_t old, uint32_t bytes) {
    if (!old) return heap().allocate(bytes);
    const auto before = heap().size(old);
    if (!before) {
        not_a_block("realloc", old, ld32(c, c.esp));
        return 0;
    }
    if (heap().resize(old, bytes)) return old;
    const uint32_t block = heap().allocate(bytes);
    if (!block) {
        no_room(bytes);
        return 0;
    }
    std::memcpy(at(c, block), at(c, old), std::min(*before, bytes));
    heap().release(old);
    return block;
}

void register_heap() {
    static constexpr Import kernel[] = {
        {"GetProcessHeap", get_process_heap}, {"HeapCreate", heap_create},       {"HeapDestroy", heap_destroy},
        {"HeapAlloc", heap_alloc_import},     {"HeapFree", heap_free_import},    {"HeapReAlloc", heap_realloc_import},
        {"HeapSize", heap_size_import},       {"VirtualAlloc", virtual_alloc},   {"VirtualFree", virtual_free},
        {"VirtualQuery", virtual_query},      {"VirtualProtect", virtual_protect},
    };
    static constexpr Import crt[] = {
        {"malloc", crt_malloc},          {"calloc", crt_calloc},
        {"realloc", crt_realloc},        {"free", crt_free},
        {"_msize", crt_msize},           {"??2@YAPAXI@Z", operator_new},
        {"??_U@YAPAXI@Z", operator_new}, {"??3@YAXPAX@Z", crt_free},
        {"??_V@YAXPAX@Z", crt_free},     {"_callnewh", callnewh},
    };
    register_imports("kernel32.dll", kernel);
    register_imports("msvcr71.dll", crt);
}

}  // namespace qilin::host::win
