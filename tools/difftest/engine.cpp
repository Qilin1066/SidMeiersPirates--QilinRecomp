// The differential test's engine: one trial runs the original bytes of a
// function in Unicorn and its lifted C++ on the same state, and compares them.
// difftest.py loads this library, gives it the tables below and chooses the
// trials; docs/recompiler-core.md describes the whole.
//
// Memory. Each side has the guest's whole 4 GB. Nothing is there when a trial
// starts: a page comes to be when the original first touches it, the same on
// both sides, from the module's image or from the trial's seed. So no pointer
// is wild. The lifted side may touch only the pages the original did, and at
// the end every one of them is compared whole.
//
// Calls. In a shallow trial every call is answered by a stand-in, on both
// sides alike: registers from the seed in those the callee can change, a
// number on the x87 stack where the caller goes on to use one, and the
// arguments popped as the call site expects. In a deep trial calls to known
// functions run. Calls through a pointer to no function, and the imports',
// are always answered.
//
// Forced trials (Trial::force). Made-up data doesn't meet every condition, so
// there the engine picks where each conditional jump and jump table of the
// function under test goes: towards code that has run in too few trials, then
// to a return. The jump's own condition is worked out on both sides and
// compared first; flags and registers stay as they are. The lifted code asks
// for the same way through what hooks.py put into it.
//
// Unicorn is loaded at run time, from the path the driver gives: only the
// calls declared here are used.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <queue>
#include <utility>
#include <vector>

#include "harness.hpp"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#define EXPORT extern "C" __declspec(dllexport)
#else
#include <dlfcn.h>
#include <sys/mman.h>
#define EXPORT extern "C" __attribute__((visibility("default")))
#endif

extern "C" int qd_call(uint32_t addr, qilin::rt::Context* c, char* err, int errlen);

namespace {
using qilin::rt::Context;

// ---------------------------------------------------------------- Unicorn
struct uc_engine;
constexpr int kArchX86 = 4, kMode32 = 4;
constexpr uint32_t kProtRead = 1, kProtWrite = 2, kProtExec = 4;
constexpr int kHookIntr = 1, kHookCode = 4, kHookMemRead = 1 << 10, kHookMemWrite = 1 << 11;
constexpr int kErrFetchProt = 14;
constexpr int kMemWrite = 17;  // a hook's access type
constexpr int kCtlFlush = 1 << 30 | 10;  // UC_CTL_WRITE(UC_CTL_TB_FLUSH, 0)
struct Api {
    int (*open)(int, int, uc_engine**);
    int (*mem_map_ptr)(uc_engine*, uint64_t, uint64_t, uint32_t, void*);
    int (*mem_protect)(uc_engine*, uint64_t, uint64_t, uint32_t);
    int (*hook_add)(uc_engine*, size_t*, int, void*, void*, uint64_t, uint64_t, ...);
    int (*reg_read)(uc_engine*, int, void*);
    int (*reg_write)(uc_engine*, int, const void*);
    int (*emu_start)(uc_engine*, uint64_t, uint64_t, uint64_t, size_t);
    int (*emu_stop)(uc_engine*);
    int (*ctl)(uc_engine*, int, ...);
    const char* (*strerror)(int);
} uc{};
uc_engine* g_uc = nullptr;
// Register numbers, from the driver (unicorn.x86_const), in this order.
enum Reg { R_EAX, R_ECX, R_EDX, R_EBX, R_ESP, R_EBP, R_ESI, R_EDI, R_EIP, R_EFLAGS, R_FPCW, R_FPSW, R_FPTAG, R_MXCSR,
    R_CR0, R_CR4,
           R_GDTR, R_CS, R_SS, R_DS, R_ES, R_FS, R_XMM0, R_FP0, R_COUNT };
int g_reg[R_COUNT];

uint32_t reg(int r, int k = 0) {
    uint32_t v = 0;
    uc.reg_read(g_uc, g_reg[r] + k, &v);
    return v;
}
void set_reg(int r, uint32_t v, int k = 0) { uc.reg_write(g_uc, g_reg[r] + k, &v); }
struct X80 {  // as Unicorn keeps an x87 register
    uint64_t mant = 0;
    uint16_t se = 0;
};
X80 fp(unsigned p) {
    uint8_t b[16]{};
    uc.reg_read(g_uc, g_reg[R_FP0] + int(p & 7), b);
    X80 v;
    std::memcpy(&v.mant, b, 8);
    std::memcpy(&v.se, b + 8, 2);
    return v;
}
void set_fp(unsigned p, X80 v) {
    uint8_t b[16]{};
    std::memcpy(b, &v.mant, 8);
    std::memcpy(b + 8, &v.se, 2);
    uc.reg_write(g_uc, g_reg[R_FP0] + int(p & 7), b);
}
qilin::rt::Xmm xmm(int k) {
    qilin::rt::Xmm v{};
    uc.reg_read(g_uc, g_reg[R_XMM0] + k, v.u);
    return v;
}
void set_xmm(int k, const qilin::rt::Xmm& v) { uc.reg_write(g_uc, g_reg[R_XMM0] + k, v.u); }

// ---- doubles as 80-bit values, and back to the nearest double.
X80 x80_of(double d) {
    const uint64_t b = std::bit_cast<uint64_t>(d);
    const uint16_t sign = uint16_t(b >> 63 << 15);
    const unsigned e = unsigned(b >> 52) & 0x7FF;
    const uint64_t m = b & 0xFFFFFFFFFFFFFull;
    if (e == 0x7FF) return {1ull << 63 | m << 11, uint16_t(sign | 0x7FFF)};
    if (e) return {1ull << 63 | m << 11, uint16_t(sign | (e - 1023 + 16383))};
    if (!m) return {0, sign};
    const int sh = std::countl_zero(m);
    return {m << sh, uint16_t(sign | (15372 - sh))};
}
double double_of(X80 v, bool* exact = nullptr) {
    const int e = v.se & 0x7FFF;
    double r;
    if (e == 0x7FFF) {
        r = v.mant << 1 ? std::bit_cast<double>(0x7FF0000000000000ull | (v.mant >> 11 & 0xFFFFFFFFFFFFFull)) : HUGE_VAL;
    } else if (!v.mant) {
        r = 0.0;
    } else {  // to nearest even in two exact halves would round twice: on the integer
        int shift = 11;
        const int unbiased = e - 16383;  // of the top bit
        if (unbiased < -1022) shift += std::min(60, -1022 - unbiased);
        if (shift > 63) {
            r = 0.0;
        } else {
            uint64_t q = v.mant >> shift;
            const uint64_t rest = v.mant & ((1ull << shift) - 1), half = 1ull << (shift - 1);
            if (rest > half || (rest == half && (q & 1))) ++q;
            r = std::ldexp(double(q), unbiased - 63 + shift);
        }
    }
    if (v.se >> 15) r = -r;
    if (exact) {
        const X80 back = x80_of(r);
        *exact = back.mant == v.mant && back.se == v.se;
    }
    return r;
}

// ---------------------------------------------------------------- the tables
enum : uint16_t {  // g_flags, per byte of the module's code
    kInsn = 1,           // an instruction starts here
    kEntry = 2,          // a function does (one without a lifted body too)
    kCall = 4,           // a call
    kThroughPointer = 8, // an indirect call, or an indirect jump out of the function
    kJump = 16,          // a jump, conditional or not
    kRet = 32,
    kSpecial = 64,       // g_special_at has corrections for it
    kCond = 128,         // a conditional jump, g_special_at says which,
    kTable = 256,        // and a jump through a table or a register to the function's own code
    kSetsCarry = 512, kSetsFlags = 1024,  // the flags it writes: CF, and the others
    kAsksCarry = 2048, kAsksFlags = 4096, // and reads
    kX87 = 8192,
    kAnswered = 0x8000,  // (Original::last only: a call that was answered)
};
enum : uint32_t {  // Special::what
    kRdtsc = 1, kCpuid = 2, kFcomi = 4, kFstReg = 8, kFnsave = 0x10, kAligned = 0x20, kSseArith = 0x40,
        kTranscendental = 0x80, kFprem = 0x100,
    kFnstsw = 0x200, kFyl2x = 0x400, kTrig = 0x800, kWide = 0x1000, kReciprocal = 0x2000, kRange = 0x4000,
    kRep = 0x8000, kSteer = 0x10000, kDivide = 0x20000, kDouble = 0x40000,
    kQuiet = 0x80000,
};
struct Special {
    uint32_t what, next, disp;  // (next: the address after it, for those skipped)
    int8_t base, index, scale;  // the memory operand's registers, or -1
    int8_t dst, src;            // xmm registers; src -1: the memory operand
    uint8_t lanes, arg, bytes;  // (bytes: the size of what a steered load reads)
    uint32_t wanted;            // the values the code after it asks for: first in g_wanted << 8 | how many
};
struct Function {
    uint32_t addr, touched;
    int32_t pops;      // argument bytes its ret drops, or -1
    // 0: in a deep trial, 1: always (but only so often in a forced one), 2: never (an import, or code that isn't
    // lifted), 3: always, without the lifted code asking or with the stack left otherwise
    uint32_t runs;
    uint32_t ranges, nranges;  // its code, in g_ranges
};
struct Site {
    uint32_t ret;      // the address after the call
    int32_t pops;      // argument bytes the callee is expected to drop, or -1
    uint8_t indirect, no_return, st, pad;  // st: x87 values the code after it reads before loading any
    uint32_t wanted;   // the values of eax the code after it asks for, as Special::wanted
};
struct Range {
    uint32_t lo, hi;
};
uint32_t g_lo, g_hi, g_code_lo, g_code_hi;
std::vector<uint8_t> g_image;
std::vector<uint16_t> g_flags;
std::vector<uint32_t> g_special_at;
std::vector<Special> g_specials;
std::vector<Function> g_functions;
std::vector<Range> g_ranges, g_writable;
std::vector<Site> g_sites;
std::vector<uint32_t> g_wanted;
std::vector<uint32_t> g_vtables, g_words;  // g_words: constants the function compares with
int (*g_transcendental)(int which, const X80* x, const X80* y, double* r) = nullptr;

// The function under test as blocks, for forced trials.
struct Node {
    uint32_t first, last;   // its instructions
    uint32_t edges, nedges; // in g_edges: a conditional jump's are what follows it and its target
};
constexpr int32_t kLeaves = -1;  // an edge out of the function (below it: of one that a call doesn't come back to)
std::vector<Node> g_nodes;
std::vector<int32_t> g_edges;
std::vector<std::vector<uint32_t>> g_into;  // the nodes that lead to each
std::vector<uint32_t> g_exit_node;          // a node's own way out: 0 none, 1 a return, 2 a call that doesn't
std::vector<int32_t> g_node_at;             // per byte of code, or -1
std::vector<uint32_t> g_way_out;            // per byte of code, at a jump: where the nearest return lies
uint32_t g_want = 1;                        // matching trials an instruction should have run in
std::vector<uint16_t> g_script;             // the way a replayed trial went

uint16_t flags_at(uint32_t a) { return a >= g_code_lo && a < g_code_hi ? g_flags[a - g_code_lo] : uint16_t(0); }
const Function* function_at(uint32_t a) {
    const auto it = std::ranges::lower_bound(g_functions, a, {}, &Function::addr);
    return it != g_functions.end() && it->addr == a ? &*it : nullptr;
}
const Site* site_at(uint32_t ret) {
    const auto it = std::ranges::lower_bound(g_sites, ret, {}, &Site::ret);
    return it != g_sites.end() && it->ret == ret ? &*it : nullptr;
}
bool inside(const Function& f, uint32_t a) {
    const Range* r = g_ranges.data() + f.ranges;
    return std::any_of(r, r + f.nranges, [a](const Range& x) { return a >= x.lo && a < x.hi; });
}

// ---------------------------------------------------------------- memory
constexpr uint32_t kTib = 0x10100000, kGdt = 0x7FFF1000, kStackTop = 0x10008000, kSentinel = 0x7FFFFFF0;
constexpr uint32_t kObjects = 0x20000000, kObjectPages = 128, kObjectSize = 1024, kStrings = 0x20100000,
    kStringPages = 16;
constexpr size_t kPages = 1u << 20;
uint8_t *g_mem = nullptr, *g_lifted = nullptr;  // the original's memory, and the lifted code's
std::vector<uint8_t> g_present(kPages), g_committed(kPages);
std::vector<uint32_t> g_touched, g_held;  // the trial's pages, and those with memory behind them

uint8_t* reserve() {  // (with a page more, for a word read at the very top)
#if defined(_WIN32)
    auto* const p = static_cast<uint8_t*>(VirtualAlloc(nullptr, (1ull << 32) + 4096, MEM_RESERVE, PAGE_READWRITE));
    return p && VirtualAlloc(p + (1ull << 32), 4096, MEM_COMMIT, PAGE_READWRITE) ? p : nullptr;
#else
    void* p = mmap(nullptr, (1ull << 32) + 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
        -1, 0);
    return p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
#endif
}
void commit(uint32_t page) {
    if (g_committed[page]) return;
#if defined(_WIN32)
    for (uint8_t* m : {g_mem, g_lifted})
        if (!VirtualAlloc(m + size_t(page) * 4096, 4096, MEM_COMMIT, PAGE_READWRITE)) {
            std::fprintf(stderr, "difftest: out of memory\n");
            std::abort();
        }
#endif
    g_committed[page] = 1;
    g_held.push_back(page);
}
#if defined(_WIN32)
// Once a hook has ended a trial, Unicorn still runs to the end of the block it
// is in, without asking the hooks: the memory that touches only has to exist.
LONG CALLBACK on_violation(EXCEPTION_POINTERS* e) {
    const EXCEPTION_RECORD& r = *e->ExceptionRecord;
    if (r.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r.NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    const uintptr_t at = uintptr_t(r.ExceptionInformation[1]) - uintptr_t(g_mem);
    if (at >> 32 || g_committed[at >> 12]) return EXCEPTION_CONTINUE_SEARCH;
    commit(uint32_t(at >> 12));
    return EXCEPTION_CONTINUE_EXECUTION;
}
#endif
void release_pages() {  // between trials, once wild pointers have spread over too many
    for (const uint32_t page : g_held) {
        const uint32_t a = page << 12;
        if ((a >= g_lo && a < g_hi) || (a >= kObjects && a < kStrings + kStringPages * 4096)
            || page == kGdt >> 12) continue;
        for (uint8_t* m : {g_mem, g_lifted}) {
#if defined(_WIN32)
            VirtualFree(m + size_t(page) * 4096, 4096, MEM_DECOMMIT);
#else
            madvise(m + size_t(page) * 4096, 4096, MADV_DONTNEED);
#endif
        }
        g_committed[page] = 0;
    }
    std::erase_if(g_held, [](uint32_t page) { return !g_committed[page]; });
}

// ---- what a trial's memory and registers hold, all from its seed
struct Trial {
    uint32_t fn, deep;
    uint64_t seed;
    uint32_t fpcw, budget;
    uint32_t x87;              // values on the x87 stack at entry
    uint32_t glue;             // words under the return address (a shared epilogue pops them)
    uint8_t heap[12];          // weights of the kinds of words (word()), of 256 in all: memory's,
    uint8_t argument[12];      // the arguments' and registers',
    uint8_t answer[12];        // and what calls return
    // of 256: objects that begin with a virtual table; zero words of the program's data that get a value
    uint32_t vtables, data;
    uint32_t steer;            // of 256: first loads that get a value the code asks for
    uint32_t frame;            // ebp is a frame for sure (an exception handler's code)
    // From the at[k]-th instruction on, what is made up comes from seeds[k]:
    // a trial that got far, gone on with in another way.
    uint32_t turns, force, at[8];
    uint64_t seeds[8];
};
struct Result {
    int32_t status;
    // reached: instructions no trial got to before; fresh: instructions no matching trial ran before
    uint32_t insns, pages, calls, fresh, reached;
    uint32_t regs[8];
    char detail[480];
};
enum Status { kPass, kPassNan, kPassWide, kPassNoReturn, kFail, kFaultBoth, kBudget, kQuirk, kStray };
Trial t{};

struct Rng {
    uint64_t s;
    explicit Rng(uint64_t a, uint64_t b)
        : s(a * 0x9E3779B97F4A7C15ull ^ (b + 0x632BE59BD9B4E019ull) * 0xD6E8FEB86659FD93ull) { next(), next(); }
    uint64_t next() {
        uint64_t z = s += 0x9E3779B97F4A7C15ull;
        z = (z ^ z >> 30) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ z >> 27) * 0x94D049BB133111EBull;
        return z ^ z >> 31;
    }
};
uint32_t bits_of(float f) { return std::bit_cast<uint32_t>(f); }
uint32_t word(Rng& rng, const uint8_t* weights) {
    static constexpr float kNice[] = {0.0f, 1.0f, -1.0f, 0.5f, 2.0f, 3.14159f, -100.25f, 1e-3f, 1e10f, -1e10f, 1e-30f,
        65536.0f, 0.1f, 255.0f, 0.25f, 10.0f};
    const uint64_t r = rng.next();
    unsigned k = r & 0xFF, kind = 0;
    while (kind < 11 && k >= weights[kind]) k -= weights[kind++];
    const uint32_t v = uint32_t(r >> 32), w = uint32_t(r >> 8) & 0xFFFFFF;
    const uint32_t object = kObjects + v % (kObjectPages * 4096 / kObjectSize) * kObjectSize;
    switch (kind) {
        case 0: return 0;
        case 1: return v % 9;
        case 2: return v & 0xFF;
        case 3: return object;
        case 4: return object + (w % 64) * 4;
        case 5: return bits_of(kNice[v % 16]);
        case 6: return bits_of((float(int32_t(v)) * 0x1p-31f) * ((w & 3) == 0 ? 1.0f : (w & 3) == 1 ? 1000.0f : 10.0f));
        case 7: return v;
        case 8: return g_words.empty() ? v % 33 : g_words[v % g_words.size()];
        case 9: return kStrings + v % (kStringPages * 64) * 64;
        case 10: return 0xFFFFFFFFu - (w & 1);
        default: return g_words.empty() ? 1u : (g_words[v % g_words.size()] + (w & 1 ? 1u : 0xFFFFFFFFu));
    }
}
uint64_t seed_now();
void fill_page(uint32_t page) {
    const uint32_t a = page << 12;
    uint8_t* const p = g_mem + a;
    Rng rng(seed_now(), page);
    if (a < g_hi && a + 4095 >= g_lo) {  // (modules start and end at pages)
        std::memcpy(p, g_image.data() + (a - g_lo), 4096);
        if (t.data)
            for (const Range& r : g_writable)
                for (uint32_t b = std::max(a, r.lo); b + 4 <= std::min(a + 4096, r.hi); b += 4) {
                    uint32_t v;
                    std::memcpy(&v, g_mem + b, 4);
                    if (v || (rng.next() & 0xFF) >= t.data) continue;
                    v = word(rng, t.heap);
                    std::memcpy(g_mem + b, &v, 4);
                }
    } else if (a == kTib) {
        std::memset(p, 0, 4096);
        const uint32_t tib[] = {kStackTop + 0x200, kStackTop + 0x4000, kStackTop - 0x7000, 0, 0, 0, kTib};
        std::memcpy(p, tib, sizeof tib);
        const uint32_t tls = kObjects;
        std::memcpy(p + 0x2C, &tls, 4);
    } else if (a == kGdt) {
        return;  // (set up once, and no page of the trial's)
    } else if (a >= kStrings && a < kStrings + kStringPages * 4096) {
        std::memset(p, 0, 4096);
        for (uint32_t k = 0; k < 4096; k += 64) {
            static constexpr char kText[] = "abcdefgxyzABCXYZ0123456789 ._-/\\:%=,";
            const unsigned n = unsigned(rng.next() % 16);
            for (unsigned j = 0; j < n; ++j) p[k + j] = uint8_t(kText[rng.next() % (sizeof kText - 1)]);
        }
    } else {
        for (uint32_t k = 0; k < 4096; k += 4) {
            const uint32_t v = word(rng, t.heap);
            std::memcpy(p + k, &v, 4);
        }
        if (a >= kObjects && a < kObjects + kObjectPages * 4096 && !g_vtables.empty())
            for (uint32_t k = 0; k < 4096; k += kObjectSize)
                if ((rng.next() & 0xFF) < t.vtables) std::memcpy(p + k, &g_vtables[rng.next() % g_vtables.size()], 4);
    }
    std::memcpy(g_lifted + a, p, 4096);
}
void touch(uint32_t a, uint32_t n) {
    for (uint32_t page = a >> 12;; page = (page + 1) & 0xFFFFF) {
        if (!g_present[page]) {
            commit(page);
            g_present[page] = 1;
            g_touched.push_back(page);
            fill_page(page);
        }
        if (page == uint32_t(a + n - 1) >> 12) return;
    }
}
uint32_t load(const uint8_t* m, uint32_t a) {
    uint32_t v;
    std::memcpy(&v, m + a, 4);
    return v;
}

// ---------------------------------------------------------------- the calls' answers, the same for both sides
struct Answer {
    bool run = false, ends = false, pushes = false;
    uint32_t touched = 0, pops = 0;
    uint32_t value[3]{};
    double st = 0;
};
bool g_trace = false;
uint32_t one_wanted(Rng& rng, uint32_t wanted) { return g_wanted[(wanted >> 8) + rng.next() % (wanted & 0xFF)]; }
Answer answer(uint64_t seed, uint32_t& calls, uint32_t& ran, uint32_t target, uint32_t ret, bool tail,
    unsigned on_stack) {
    Answer r;
    const Function* f = function_at(target);
    const Site* site = tail ? nullptr : site_at(ret);
    const bool direct = f && (tail || (site && !site->indirect));
    // (deep 2: only what is jumped to, which may take over a stack the caller has pushed something on)
    if (direct && f->runs != 2 && (t.deep == 1 || (t.deep && tail) || f->runs)) r.run = true;
    if (!direct && f && f->runs != 2 && site && t.deep == 1) r.run = f->pops < 0 || site->pops < 0
        || f->pops == site->pops;
    // (Code whose callees are answered may go round and round, through a pointer a callee should have set.)
    if (r.run && t.force && f->runs != 3 && ++ran > 100) r.run = false;
    if (r.run) return r;
    r.ends = site && site->no_return;
    r.touched = direct ? f->touched : ~0u;
    const bool import = f && f->runs == 2 && f->pops >= 0;  // (its own number, however it was reached)
    r.pops = direct || import ? uint32_t(std::max(f->pops, 0)) : site && site->pops > 0 ? uint32_t(site->pops) : 0u;
    Rng rng(seed, 0xCA11000000ull + calls++);
    for (uint32_t& v : r.value) v = word(rng, t.answer);
    if (site && site->wanted && (rng.next() & 0xFF) < t.steer) r.value[0] = one_wanted(rng, site->wanted);
    r.pushes = site && site->st > on_stack && (r.touched & 1u << 16);
    if (r.pushes) {
        const uint64_t v = rng.next();
        r.st = (v & 3) == 0 ? double(v >> 2 & 7) : double(float(int32_t(v >> 32)) * 0x1p-31f) * ((v & 4) ? 100.0 : 1.0);
    }
    if (g_trace) std::printf("  call %u to %08X, back to %08X: eax %08X, drops %u\n", calls, target, ret, r.value[0],
        r.pops);
    return r;
}

// ---------------------------------------------------------------- the original
struct Original {
    uint32_t insns, calls, ran;
    int status;  // -1: running
    uint32_t now;     // the instruction running
    uint32_t rep, flags;  // the repeated instruction under way, and the flags before it
    uint32_t back;    // where the function returned to
    uint32_t astray;  // where the first return went that did not go back to its call, or 0
    uint16_t last;  // the flags of the instruction before
    uint64_t tsc;
    const Special* pending;
    uint32_t ea;
    unsigned top;
    double value, second;  // (second: fsincos's cosine)
    uint32_t quotient;
    int armed;  // what after() has to do beyond the plain kinds
    struct Frame {
        const Function* f;
        uint32_t ret;
    };
    std::vector<Frame> frames;
    std::vector<uint64_t> call_seeds;  // the seed in force at each call answered
    std::vector<uint32_t> path;  // the instructions run, each once
    struct Choice {
        uint32_t at, natural, taken;  // (a condition, or an index)
    };
    std::vector<Choice> choices;      // every jump's, in order
    std::vector<uint16_t> script;     // the edges taken by the function under test's own
    uint32_t low_read[2], low_written[2];  // the bytes from 0 on used directly, and by accesses across the top
    uint32_t aside;  // jumps in other code than the function's own
    bool forced;                      // something went another way than it would have
    uint32_t carry_from, flags_from;  // what wrote the flags last
    std::vector<uint32_t> observed;   // and those whose flags something read
    char why[200];
} o{};
std::vector<uint32_t> g_stamp;  // per byte of code: the trial that last ran it
uint32_t g_trial = 0;
std::vector<uint8_t> g_covered;  // matching trials it ran in: bit k for more than k
enum : uint16_t {  // g_marks, of matching trials only
    kNaturally = 1, kForced = 2,      // in one that went its own way, in one that was forced somewhere
    kAt24 = 4, kAt53 = 8, kSingle = 16,  // the x87's precision, and a stretch that stayed in single precision
    kObserved = 32,                   // something read the flags it wrote
    kHeld = 64, kFailed = 128,        // a jump's condition, as both sides worked it out
    kReturned = 256,                  // the function returned: registers were compared too
};
std::vector<uint16_t> g_marks;
std::vector<uint8_t> g_reached;  // the same for every trial, finished or not
enum : int { kSetValue = 1, kSetQuotient = 2, kIndefinite = 4, kSseNan = 8 };
qilin::rt::Xmm g_sse_fix, g_sse_mask;

void finish(int status, const char* form, ...) {
    if (o.status >= 0) return;
    o.status = status;
    va_list v;
    va_start(v, form);
    std::vsnprintf(o.why, sizeof o.why, form, v);
    va_end(v);
    uc.emu_stop(g_uc);
}
unsigned fp_valid() {  // bit p: register p holds a value
    const uint32_t tag = reg(R_FPTAG);
    unsigned v = 0;
    for (unsigned p = 0; p < 8; ++p)
        if ((tag >> (2 * p) & 3) != 3) v |= 1u << p;
    return v;
}
unsigned fp_top() { return reg(R_FPSW) >> 11 & 7; }

// What the processor does and Unicorn doesn't (QEMU 5), and the two places
// where the lifted code's registers, doubles, are specified to differ from
// the x87's 64-bit ones: values loaded wider than a double, and the
// transcendentals, are the nearest double on both sides (kWide,
// kTranscendental). difftest.py's EmuFixups names each.
bool is_nan32(uint32_t v) { return (v & 0x7FFFFFFF) > 0x7F800000; }
uint64_t seed_now() {
    uint64_t seed = t.seed;
    for (uint32_t k = 0; k < t.turns && t.at[k] <= o.insns; ++k) seed = t.seeds[k];
    return seed;
}
// Which words of a page the original has used in this trial.
struct Used {
    uint32_t trial = 0;
    uint64_t bits[16]{};
};
std::vector<Used> g_used(1 << 20);
bool is_used(uint32_t a) {
    const Used& u = g_used[a >> 12];
    return u.trial == g_trial && (u.bits[(a & 0xFFF) >> 8] >> ((a >> 2) & 63) & 1);
}
void use(uint32_t a, uint32_t n) {
    const uint32_t last = (a + n - 1) >> 2;
    for (uint32_t w = a >> 2;; w = (w + 1) & 0x3FFFFFFF) {  // (an access may go on at address 0)
        Used& u = g_used[w >> 10];
        if (u.trial != g_trial) u = {g_trial, {}};
        u.bits[(w & 1023) >> 6] |= 1ull << (w & 63);
        if (w == last) return;
    }
}
// What a trial starts from is made up, so a word nothing has used yet may as
// well hold a value that the code about to load it compares it with.
void steer(const Special& s, uint32_t at) {
    Rng rng(seed_now(), uint64_t(at) << 32 | o.ea);
    const uint32_t a = o.ea, n = s.bytes;
    if ((rng.next() & 0xFF) >= t.steer || (a & 3) + n > 4 || a >= kSentinel - 4096 || is_used(a)) return;
    if (a < g_hi && a >= g_lo && std::ranges::none_of(g_writable,
        [&](const Range& r) { return a >= r.lo && a + n <= r.hi; })) return;
    touch(a, n);
    if (a < g_hi && a >= g_lo && load(g_mem, a & ~3u)) return;  // (the program's own data stays as it is)
    const uint32_t v = one_wanted(rng, s.wanted);
    for (uint8_t* m : {g_mem, g_lifted}) std::memcpy(m + a, &v, n);
}
// ---- the way a forced trial goes
constexpr uint32_t kFar = 1u << 30;
struct Way {
    std::vector<uint8_t> wanted;             // nodes it is to run
    std::vector<uint32_t> cost, to_wanted, to_exit;
    bool stale = false, any = false;
} g_way;
// From every node: what the cheapest way to one of the wanted, or out, costs.
void measure(std::vector<uint32_t>& costs, bool exits) {
    using Item = std::pair<uint32_t, uint32_t>;
    std::priority_queue<Item, std::vector<Item>, std::greater<>> work;
    costs.assign(g_nodes.size(), kFar);
    for (uint32_t n = 0; n < g_nodes.size(); ++n) {
        if (exits ? g_exit_node[n] != 0 : g_way.wanted[n] != 0) {
            costs[n] = exits && g_exit_node[n] == 2 ? 100 : 0;
            work.push({costs[n], n});
        }
    }
    while (!work.empty()) {
        const auto [d, n] = work.top();
        work.pop();
        if (d != costs[n]) continue;
        for (const uint32_t p : g_into[n])
            if (const uint32_t v = d + g_way.cost[p]; v < costs[p]) work.push({costs[p] = v, p});
    }
}
// Whether the instruction at a should run in more trials: x87's at either precision.
uint16_t precision_mark(uint32_t fpcw) { return uint16_t((fpcw & 0x300) ? kAt53 : kAt24); }
bool lacks(uint32_t a, uint16_t precisions) {
    const uint16_t f = flags_at(a);
    return (f & kInsn) && (std::popcount(g_covered[a - g_code_lo]) < int(g_want) ||
                           ((f & kX87) && (g_marks[a - g_code_lo] & precisions) != precisions));
}
void plan_way() {
    Rng rng(t.seed, 0x3A7);
    const size_t n = g_nodes.size();
    std::vector<uint32_t> lacking;
    g_way.wanted.assign(n, 0);
    g_way.cost.resize(n);
    for (uint32_t k = 0; k < n; ++k) {
        const uint64_t r = rng.next();
        g_way.cost[k] = 1 + ((r & 3) ? 0 : uint32_t(r >> 2 & 15));
        for (uint32_t a = g_nodes[k].first; a <= g_nodes[k].last; ++a)
            if (lacks(a, precision_mark(t.fpcw))) {
                lacking.push_back(k);
                break;
            }
    }
    // All that lacks trials, or some of it, or one block: a long way has more places to go wrong.
    const uint32_t part = uint32_t(rng.next() & 3);
    for (const uint32_t k : lacking)
        if (part == 0 || (rng.next() & 15) < (part == 1 ? 8u : 1u)) g_way.wanted[k] = 1;
    if (part == 3 || std::ranges::none_of(g_way.wanted, [](uint8_t w) { return w; })) {
        std::ranges::fill(g_way.wanted, uint8_t(0));
        if (!lacking.empty()) g_way.wanted[lacking[rng.next() % lacking.size()]] = 1;
        else g_way.wanted[rng.next() % n] = 1;
    }
    measure(g_way.to_exit, true);
    g_way.stale = true;
}
int node_at(uint32_t a) { return a >= g_code_lo && a < g_code_hi ? g_node_at[a - g_code_lo] : -1; }
// The edge to take at the end of node n, where natural is the one it would (or -1).
int32_t pick(uint32_t n, int32_t natural) {
    const Node& node = g_nodes[n];
    if (!g_script.empty()) return o.script.size() < g_script.size() ? int32_t(g_script[o.script.size()]) : natural;
    if (g_way.stale) {
        g_way.any = std::ranges::any_of(g_way.wanted, [](uint8_t w) { return w; });
        if (g_way.any) measure(g_way.to_wanted, false);
        g_way.stale = false;
    }
    const auto cost = [&](uint32_t k, bool out) -> uint32_t {
        const int32_t e = g_edges[node.edges + k];
        if (e < 0) return !out ? kFar : e == kLeaves ? 0u : 100u;
        return out ? g_way.to_exit[uint32_t(e)] : g_way.to_wanted[uint32_t(e)];
    };
    const auto best = [&](bool out) {
        int32_t b = natural;
        for (uint32_t k = 0; k < node.nedges; ++k)
            if (b < 0 || cost(k, out) < cost(uint32_t(b), out)) b = int32_t(k);
        return b;
    };
    Rng rng(t.seed ^ 0x9137, o.insns);
    if (g_way.any && o.insns < t.budget / 4 * 3) {
        const int32_t b = best(false);
        if (b >= 0 && cost(uint32_t(b), false) < kFar)
            return natural >= 0 && !(rng.next() & 15) && cost(uint32_t(natural), false) < kFar ? natural : b;
    }
    return best(true);
}
bool holds(unsigned code) {
    if (code >= 16) return (reg(R_ECX) & (code == 16 ? 0xFFFFu : ~0u)) == 0;  // jcxz, jecxz
    const uint32_t f = reg(R_EFLAGS);
    const bool cf = f & 1, pf = f >> 2 & 1, zf = f >> 6 & 1, sf = f >> 7 & 1, of = f >> 11 & 1;
    const bool all[] = {of, cf, zf, cf || zf, sf, pf, sf != of, zf || sf != of};
    return all[code >> 1] != bool(code & 1);
}
// In a callee that runs, or a function jumped to: its own way for a while, then out.
uint32_t way_out(uint32_t a) { return t.force && o.frames.size() + (o.frames[0].f->addr != t.fn) > 1 && ++o.aside > 200
    ? g_way_out[a - g_code_lo] : 0; }
void jump(const Special& s, uint32_t a, bool table) {
    const int n = t.force && o.frames.size() == 1 && o.frames.back().f && o.frames.back().f->addr == t.fn ? node_at(a)
        : -1;
    if (!table) {
        const uint32_t natural = holds(s.arg);
        uint32_t taken = natural;
        if (n >= 0) {
            taken = uint32_t(pick(uint32_t(n), int32_t(natural)));
            o.script.push_back(uint16_t(taken));
        }
        else if (const uint32_t out = way_out(a)) taken = out == s.disp;
        o.choices.push_back({a, natural, taken});
        if (taken != natural) {
            o.forced = true;
            set_reg(R_EIP, taken ? s.disp : s.next);
        }
        return;
    }
    // (s.arg: the register holds the target itself)
    const uint32_t natural = reg(R_EAX + (s.arg ? s.base : s.index));
    uint32_t taken = natural;
    const auto entry = [&](uint32_t index) {
        const uint32_t at = s.disp + 4 * index;
        uint32_t v = 0;
        if (at >= g_lo && at < g_hi - 3) std::memcpy(&v, g_image.data() + (at - g_lo), 4);
        return v;
    };
    const auto go = [&](uint32_t target) {
        taken = target;
        if (!s.arg) {
            taken = 0;
            while (taken < 1024 && entry(taken) != target) ++taken;
            if (taken == 1024)
                for (taken = ~0u; taken > ~64u && entry(taken) != target;) --taken;
        }
        o.forced = true;
        set_reg(R_EIP, target);
    };
    if (n >= 0) {
        const Node& node = g_nodes[uint32_t(n)];
        const uint32_t goes = s.arg ? natural : entry(natural);
        int32_t edge = -1;
        for (uint32_t k = 0; k < node.nedges && edge < 0; ++k)
            if (const int32_t e = g_edges[node.edges + k]; e >= 0
                && g_nodes[uint32_t(e)].first == goes) edge = int32_t(k);
        if (!s.arg && natural > 1024) edge = -1;
        const int32_t to = pick(uint32_t(n), edge);
        o.script.push_back(uint16_t(to));
        if (to != edge) {
            const int32_t e = g_edges[node.edges + uint32_t(to)];
            go(g_nodes[uint32_t(e)].first);
        }
    } else if (const uint32_t out = way_out(a)) {
        if (out != (s.arg ? natural : entry(natural))) go(out);
    }
    o.choices.push_back({a, natural, taken});
}
// Two made-up words are a double of any size at all, and a few multiplications on outside the range of the lifted
// code's registers. One nothing has used yet is mostly an ordinary one.
void ordinary_double() {
    const uint32_t a = o.ea;
    Rng rng(seed_now(), uint64_t(a) << 8 | 0xD0);
    if ((rng.next() & 7) == 0 || a >= kSentinel - 4096 || is_used(a) || is_used(a + 4) || is_used(a + 7)) return;
    if (a < g_hi && a + 8 > g_lo) return;
    touch(a, 8);
    static constexpr uint8_t kFloats[12] = {16, 0, 0, 0, 0, 90, 150};
    const double v = double(std::bit_cast<float>(word(rng, kFloats)));
    for (uint8_t* m : {g_mem, g_lifted}) std::memcpy(m + a, &v, 8);
}
void before(const Special& s, uint32_t at) {
    o.pending = &s;
    o.armed = 0;
    if (s.what & kRep) {  // asked before each repetition
        if (o.rep != at) {
            o.flags = reg(R_EFLAGS);
            if (const uint32_t n = reg(R_ECX); t.force && qd::few(n) != n) set_reg(R_ECX, qd::few(n)), o.forced = true;
        }
        o.rep = at;
        return;
    }
    o.ea = s.disp;
    if (s.base >= 0) o.ea += reg(R_EAX + s.base);
    if (s.index >= 0) o.ea += reg(R_EAX + s.index) * uint32_t(s.scale);
    if (s.what & kDouble) ordinary_double();
    if (s.what & kSteer) {
        steer(s, at);
        if (s.what == kSteer) o.pending = nullptr;
        return;
    }
    if (s.what & kDivide) {
        o.pending = nullptr;
        if (!t.force) return;
        uint32_t divisor;
        if (s.dst >= 0) divisor = reg(R_EAX + s.dst);
        else touch(o.ea, 4), use(o.ea, 4), divisor = load(g_mem, o.ea);
        if (!qd::divide_faults(reg(R_EAX), reg(R_EDX), divisor, s.arg != 0)) return;
        set_reg(R_EAX, qd::kNoQuotient), set_reg(R_EDX, qd::kNoRemainder);
        set_reg(R_EIP, s.next);
        o.forced = true;
        if (!o.path.empty() && o.path.back() == at) o.path.pop_back();  // (it didn't run)
        return;
    }
    if (s.what & kRdtsc) {
        o.tsc += 1000;
        set_reg(R_EAX, uint32_t(o.tsc));
        set_reg(R_EDX, uint32_t(o.tsc >> 32));
        set_reg(R_EIP, s.next);
        o.pending = nullptr;
        return;
    }
    if (s.what & kCpuid) {
        uint32_t a = reg(R_EAX), b = reg(R_EBX), c = reg(R_ECX), d = reg(R_EDX);
        qilin::rt::cpuid(a, b, c, d);
        set_reg(R_EAX, a), set_reg(R_EBX, b), set_reg(R_ECX, c), set_reg(R_EDX, d);
        set_reg(R_EIP, s.next);
        o.pending = nullptr;
        return;
    }
    if ((s.what & kAligned) && (o.ea & 15)) return finish(kFaultBoth, "misaligned SSE operand %08X at %08X", o.ea, at);
    if (s.what & (kFstReg | kTranscendental | kFprem | kFyl2x | kTrig)) o.top = fp_top();
    if (s.what & kFyl2x) {
        const X80 x = fp(o.top);
        if (!(double_of(x) > 0)) {  // Unicorn doesn't pop there
            const double r = qilin::rt::fyl2x(double_of(fp(o.top + 1)), double_of(x));
            set_fp(o.top + 1, x80_of(r));
            set_reg(R_FPTAG, (reg(R_FPTAG) | 3u << (2 * o.top)) & ~(3u << (2 * ((o.top + 1) & 7))));
            set_reg(R_FPSW, (reg(R_FPSW) & ~0x3800u) | ((o.top + 1) & 7) << 11);
            set_reg(R_EIP, s.next);
            o.pending = nullptr;
            return;
        }
    }
    if (s.what & kTrig) {
        const X80 x = fp(o.top);
        if ((x.se & 0x7FFF) == 0x7FFF && !(x.mant << 1)) o.armed |= kIndefinite;
    }
    if ((s.what & kTranscendental) && !o.armed) {
        const X80 x = fp(o.top), y = fp(o.top + 1);
        if (g_transcendental && g_transcendental(s.arg == 5 ? 0 : s.arg, &x, &y, &o.value) &&
            (s.arg != 5 || g_transcendental(1, &x, &y, &o.second)))
            o.armed |= kSetValue;
        // fpatan, fyl2x: the result is left in ST(1), before the pop
        if (s.arg == 3 || s.arg == 4) o.top = (o.top + 1) & 7;
    }
    if (s.what & kFprem) {
        const X80 x = fp(o.top), y = fp(o.top + 1);
        const double a = double_of(x), b = double_of(y);
        if (std::isfinite(a) && std::isfinite(b) && b != 0) {
            if (!std::isfinite(8 * b)) return finish(kQuirk,
                "fprem by a number near the top of double's range at %08X", at);
            o.value = std::fmod(a, b);
            o.quotient = uint32_t(std::llround((std::fabs(std::fmod(a,
                8 * b)) - std::fabs(o.value)) / std::fabs(b))) & 7;
            o.armed |= kSetValue | kSetQuotient;
        }
    }
    if (s.what & (kSseArith | kReciprocal)) {
        const qilin::rt::Xmm d = xmm(s.dst);
        qilin::rt::Xmm v{};
        if (s.src >= 0) {
            v = xmm(s.src);
        } else {
            touch(o.ea, 4u * s.lanes);
            std::memcpy(v.u, g_mem + o.ea, std::min<size_t>(4u * s.lanes, (1ull << 32) - o.ea));
        }
        g_sse_mask = {};
        for (int k = 0; k < s.lanes; ++k) {
            if (s.what & kReciprocal) {
                if (!(v.u[k] & 0x7F800000) || (v.u[k] & 0x7FFFFFFF) >= 0x7E800000)
                    return finish(kQuirk, "a reciprocal of or near a subnormal at %08X", at);
            } else if (is_nan32(d.u[k]) && is_nan32(v.u[k])) {
                g_sse_mask.u[k] = ~0u;
                g_sse_fix.u[k] = d.u[k] | 0x00400000;
                o.armed |= kSseNan;
            }
        }
    }
}
void after(const Special& s, uint32_t at) {
    if (s.what & kFcomi) set_reg(R_EFLAGS, reg(R_EFLAGS) & ~0x890u);  // OF, SF, AF
    if (s.what & kFstReg) set_reg(R_FPTAG, reg(R_FPTAG) & ~(3u << (2 * ((o.top + s.arg) & 7))));
    if (s.what & kFnsave) {
        touch(o.ea + 12, 16);
        std::memset(g_mem + o.ea + 12, 0, 16);
    }
    if (s.what & kFnstsw) {  // (the sticky exception bits aren't kept)
        if (s.arg) {
            set_reg(R_EAX, reg(R_EAX) & ~0x3Fu);
        } else {
            g_mem[o.ea] &= 0xC0;
        }
    }
    if (o.armed & kSetValue) {
        set_fp(o.top, x80_of(o.value));
        if (s.what & kTrig && s.arg == 5) set_fp(o.top - 1, x80_of(o.second));
    }
    if (o.armed & kSetQuotient)
        set_reg(R_FPSW,
            (reg(R_FPSW) & ~0x4700u) | (o.quotient >> 2 & 1) << 8 | (o.quotient >> 1 & 1) << 14 |
                (o.quotient & 1) << 9);
    if (o.armed & kIndefinite) {
        const X80 indefinite{0xC000000000000000ull, 0xFFFF};
        set_fp(o.top, indefinite);
        uint32_t sw = reg(R_FPSW) & ~0x400u;
        if (s.arg == 5) {  // fsincos pushes a second
            const unsigned top = (o.top - 1) & 7;
            set_reg(R_FPTAG, reg(R_FPTAG) & ~(3u << (2 * top)));
            sw = (sw & ~0x3800u) | top << 11;
            set_reg(R_FPSW, sw);
            set_fp(top, indefinite);
        } else {
            set_reg(R_FPSW, sw);
        }
    }
    if (o.armed & kSseNan) {
        qilin::rt::Xmm d = xmm(s.dst);
        for (int k = 0; k < 4; ++k) d.u[k] = (d.u[k] & ~g_sse_mask.u[k]) | (g_sse_fix.u[k] & g_sse_mask.u[k]);
        set_xmm(s.dst, d);
    }
    if (s.what & kQuiet) {  // (the processor makes a signalling NaN quiet as it loads it, Unicorn doesn't)
        const unsigned top = fp_top();
        if (X80 v = fp(top); (v.se & 0x7FFF) == 0x7FFF && v.mant << 1 && !(v.mant >> 62 & 1)) {
            v.mant |= 1ull << 62;
            set_fp(top, v);
        }
    }
    if (s.what & kWide) {
        const unsigned top = fp_top();
        set_fp(top, x80_of(double_of(fp(top))));
    }
    if (s.what & kRange) {
        const unsigned valid = fp_valid();
        for (unsigned p = 0; p < 8; ++p) {
            if (!(valid >> p & 1)) continue;
            const X80 v = fp(p);
            const int e = v.se & 0x7FFF;
            if (!v.mant || e == 0x7FFF || (e >= 16383 - 1022 && e <= 16383 + 1023)) continue;
            // (At 53 bits a subnormal double is the same number in both: loaded, or what a result rounds to. At 24 the
            // lifted code's has fewer bits.)
            if (const X80 same = x80_of(double_of(v));
                (reg(R_FPCW) & 0x300) != 0x200 || same.mant != v.mant || same.se != v.se)
                return finish(kQuirk, "an x87 value outside double's range at %08X", at);
        }
    }
}

// The function's own ret, to the sentinel or, its stack not being what a caller
// would have given it, to something else: the lifted one has to return there too.
void came_back(uint32_t a) {
    o.back = a;
    finish(kPass, "");
}
// Before the instruction at a: whether it runs at all (a call's target whose
// answer the engine gives doesn't).
bool arrive(uint32_t a, uint16_t flags) {
    const uint16_t last = o.last;
    if (last & kAnswered) return true;
    if (last & kRet) {
        if (o.frames.size() == 1) return came_back(a), false;
        if (o.frames.back().ret == a) o.frames.pop_back();
        else if (!o.astray) o.astray = a;
        return true;
    }
    const bool call = (last & kCall) != 0;
    if (!call && !(last & kThroughPointer)) {
        if (!(flags & kEntry) || inside(*o.frames.back().f, a)) return true;
    }
    const uint32_t esp = reg(R_ESP);
    touch(esp, 4);
    const uint32_t ret = load(g_mem, esp);
    const uint64_t seed = seed_now();
    const Answer r = answer(seed, o.calls, o.ran, a, ret, !call, unsigned(std::popcount(fp_valid())));
    if (r.run) {
        const Function* f = function_at(a);
        if (call) o.frames.push_back({f, ret});
        else o.frames.back().f = f;
        return true;
    }
    o.call_seeds.push_back(seed);
    if (r.ends) {
        finish(kPassNoReturn, "a call that doesn't return, before %08X", ret);
        return false;
    }
    for (int k = 0; k < 3; ++k)
        if (r.touched >> k & 1) set_reg(R_EAX + k, r.value[k]);
    set_reg(R_ESP, esp + 4 + r.pops);
    if (r.pushes) {
        const unsigned top = (fp_top() - 1) & 7;
        set_reg(R_FPSW, (reg(R_FPSW) & ~0x3800u) | top << 11);
        set_reg(R_FPTAG, reg(R_FPTAG) & ~(3u << (2 * top)));
        set_fp(top, x80_of(r.st));
    }
    o.last = call ? kAnswered : kRet;  // (after a jump, the return of the function that jumped)
    set_reg(R_EIP, ret);
    return false;
}
void on_code(uc_engine*, uint64_t address, uint32_t, void*) {
    const uint32_t a = uint32_t(address);
    if (o.status >= 0) return;
    if (o.pending) {
        const Special& s = *o.pending;
        o.pending = nullptr;
        // Unicorn loses the flags over a repeated movs or stos, which leaves them alone.
        if (!(s.what & kRep)) after(s, a);
        else if (o.rep != a) set_reg(R_EFLAGS, o.flags), o.rep = 0;
        if (o.status >= 0) return;
    }
    if (++o.insns > t.budget) return finish(kBudget, "%u instructions", t.budget);
    o.now = a;
    const uint16_t flags = flags_at(a);
    if (o.last && !arrive(a, flags)) return;
    if (!(flags & kInsn)) return finish(kStray, "ran on into no instruction of the program's at %08X", a);
    uint32_t& stamp = g_stamp[a - g_code_lo];
    if (stamp != g_trial) {
        stamp = g_trial;
        o.path.push_back(a);
        if (t.force && o.frames.size() == 1)
            if (const int n = node_at(a); n >= 0 && g_way.wanted[size_t(n)]) g_way.wanted[size_t(n)] = 0,
                g_way.stale = true;
    }
    if (flags & (kAsksCarry | kAsksFlags)) {
        if (flags & kAsksCarry) o.observed.push_back(o.carry_from);
        if (flags & kAsksFlags) o.observed.push_back(o.flags_from);
    }
    if (flags & kSetsCarry) o.carry_from = a;
    if (flags & kSetsFlags) o.flags_from = a;
    o.last = flags & (kCall | kThroughPointer | kJump | kRet);
    const Special& s = g_specials[g_special_at[a - g_code_lo]];
    if (flags & kSpecial) before(s, a);
    else if (flags & (kCond | kTable)) jump(s, a, (flags & kTable) != 0);
}
void on_memory(uc_engine*, int type, uint64_t address, int size, int64_t, void*) {
    const uint32_t a = uint32_t(address);
    if (o.status >= 0) return;
    // (A process has nothing above 2 GB, but both sides do here: a made-up
    // number used as a pointer then still gives something to compare.)
    // (In a forced trial, where a test for -1 may have been passed, it goes on at 0: to_bottom.)
    if (uint64_t(a) + uint32_t(size) > 1ull << 32 && !t.force) return finish(kFaultBoth,
        "an access across the top of memory at %08X", a);
    if (t.force && (a < 16 || a > 0xFFFFFFF0u)) {  // the lifted side has those bytes twice
        const bool round = a >= 16;
        const uint32_t end = round ? uint32_t(a + uint32_t(size)) & 31 : std::min(a + uint32_t(size), 16u);
        const uint32_t bytes = ((1u << end) - 1) & ~(round ? 0u : (1u << a) - 1);
        if (!round || end < 16) {
            (type == kMemWrite ? o.low_written : o.low_read)[round] |= bytes;
            if ((o.low_written[0] & (o.low_read[1] | o.low_written[1])) | (o.low_written[1] & o.low_read[0]))
                return finish(kStray, "address 0 written and used from both ends of memory at %08X", a);
        }
    }
    if (type == kMemWrite && a < g_hi && a + uint32_t(size) > g_lo &&
        std::ranges::none_of(g_writable, [&](const Range& r) { return a >= r.lo && a + uint32_t(size) <= r.hi; }))
        return finish(kStray, "a write to the program's read-only memory at %08X", a);
    if (g_trace) std::printf("  %08X %s %08X+%d\n", o.now, type == kMemWrite ? "writes" : "reads", a, size);
    touch(a, uint32_t(size));
    use(a, uint32_t(size));
}
void on_interrupt(uc_engine*, uint32_t number, void*) {
    finish(kFaultBoth, "interrupt %u at %08X", number, reg(R_EIP));
}

void run_original(const Context& c) {
    o.calls = o.ran = 0;
    o.status = -1;
    o.last = 0;
    o.tsc = 0;
    o.pending = nullptr;
    o.frames.assign(1, {function_at(t.fn), 0});
    o.path.clear();
    o.call_seeds.clear();
    o.choices.clear();
    o.script.clear();
    o.observed.clear();
    o.forced = false;
    o.aside = 0;
    std::ranges::fill(o.low_read, 0u), std::ranges::fill(o.low_written, 0u);
    o.carry_from = o.flags_from = 0;
    if (t.force && g_script.empty()) plan_way();
    else g_way.wanted.assign(g_nodes.size(), 0);
    o.astray = o.rep = 0;
    o.why[0] = 0;
    const uint32_t gprs[] = {c.eax, c.ecx, c.edx, c.ebx, c.esp, c.ebp, c.esi, c.edi};
    for (int k = 0; k < 8; ++k) set_reg(R_EAX + k, gprs[k]);
    set_reg(R_EFLAGS, 0x202);
    set_reg(R_MXCSR, 0x1F80);
    for (int k = 0; k < 8; ++k) set_xmm(k, c.xmm[k]);
    set_reg(R_FPCW, c.fpcw);
    set_reg(R_FPSW, c.ftop << 11);
    uint32_t tag = 0;
    for (unsigned k = 0; k < 8; ++k) {
        tag |= (c.ftag >> k & 1 ? 0u : 3u) << (2 * ((c.ftop + k) & 7));
        set_fp(k, x80_of(c.st[k]));
    }
    set_reg(R_FPTAG, tag);
    for (uint32_t at = t.fn;;) {
        const int e = uc.emu_start(g_uc, at, kSentinel, 0, 0);
        if (o.status >= 0) return;
        const uint32_t eip = reg(R_EIP);
        if (eip == kSentinel) {
            if (o.last & kCall) return finish(kStray, "a call to the trial's own return address");
            o.back = eip;
            o.status = kPass;
            // (an exception handler, called: it returns for the frame it finds)
            if (o.frames.size() > 1 && !o.astray) o.astray = eip;
            return;
        }
        if (e == kErrFetchProt && (o.last & kRet) && o.frames.size() == 1 && !o.astray) return came_back(eip);
        if (e == kErrFetchProt && (o.last & (kCall | kThroughPointer))) {
            // A call to what isn't code: answered, and on from there.
            if (arrive(eip, 0) || o.status >= 0) return;
            at = reg(R_EIP);
            if (at == kSentinel) {
                o.back = at;
                o.status = kPass;
                return;
            }
            continue;
        }
        o.status = kFaultBoth;
        std::snprintf(o.why, sizeof o.why, "%s at %08X", uc.strerror(e), eip);
        return;
    }
}

// ---------------------------------------------------------------- the lifted code
uint32_t g_lifted_calls = 0, g_lifted_ran = 0;
std::vector<uint8_t> g_mem_start(4096);  // the page at 0 as the trial found it
size_t g_asked = 0;      // jumps the lifted code has asked about
char g_parted[160];      // where it asked something else than the original's trial had
std::vector<std::pair<uint32_t, uint32_t>> g_stretches;
uint32_t on_choice(uint32_t at, uint32_t natural) {
    if (g_parted[0]) return natural;
    if (g_asked >= o.choices.size()) {
        if (o.status != kFaultBoth) std::snprintf(g_parted, sizeof g_parted,
            "a jump more than the original, at %08X; ", at);
        return natural;
    }
    const Original::Choice& c = o.choices[g_asked++];
    if (c.at != at)
        std::snprintf(g_parted, sizeof g_parted, "jump %zu is at %08X, the original's at %08X; ", g_asked, at, c.at);
    else if (c.natural != natural)
        std::snprintf(g_parted, sizeof g_parted, "jump %zu, at %08X, is on %X, the original's on %X; ", g_asked, at,
            natural, c.natural);
    return c.at == at ? c.taken : natural;
}
void on_stretch(uint32_t first, uint32_t last) { g_stretches.push_back({first, last}); }
qd::Reply on_call(Context& c, uint32_t target, bool known, bool tail) {
    if (!g_present[c.esp >> 12] || !g_present[uint32_t(c.esp + 3) >> 12]) return qd::Reply::trap;
    const uint32_t ret = load(g_lifted, c.esp);
    // (the same seed for the same call as the original's)
    const uint64_t seed = g_lifted_calls < o.call_seeds.size() ? o.call_seeds[g_lifted_calls] : t.seed;
    const Answer r = answer(seed, g_lifted_calls, g_lifted_ran, target, ret, tail, unsigned(std::popcount(c.ftag)));
    if (r.run) return known ? qd::Reply::run : qd::Reply::trap;
    if (r.ends) return qd::Reply::ends;
    uint32_t* const gprs[] = {&c.eax, &c.ecx, &c.edx};
    for (int k = 0; k < 3; ++k)
        if (r.touched >> k & 1) *gprs[k] = r.value[k];
    c.esp += 4 + r.pops;
    c.ret_to = ret;
    if (r.pushes) {
        c.ftop = (c.ftop - 1) & 7;
        c.ftag = qilin::rt::tag_rotl(c.ftag, 1) | 1u;
        c.st[c.ftop] = r.st;
    }
    return qd::Reply::answered;
}

// The lifted side's page behind the top of memory stands for the one at 0.
void to_bottom(bool before_run) {
    uint8_t* const top = g_lifted + (1ull << 32);
    if (!g_present[0]) return;
    if (before_run) std::memcpy(top, g_mem_start.data(), 4096);
    else
        for (size_t k = 0; k < 4096; ++k)
            if (top[k] != g_mem_start[k]) g_lifted[k] = top[k];
}

// ---------------------------------------------------------------- comparing
struct Differences {
    char* out;
    size_t size, used = 0;
    int count = 0;
    bool nan = false, wide = false;
    void add(const char* form, ...) {
        if (count++ >= 4 || used + 1 >= size) return;
        va_list v;
        va_start(v, form);
        const int n = std::vsnprintf(out + used, size - used, form, v);
        va_end(v);
        used = std::min(size - 1, used + size_t(std::max(n, 0)));
    }
};
void compare_registers(const Context& c, Differences& d) {
    static constexpr const char* kNames[] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"};
    const uint32_t gprs[] = {c.eax, c.ecx, c.edx, c.ebx, c.esp, c.ebp, c.esi, c.edi};
    for (int k = 0; k < 8; ++k)
        if (const uint32_t v = reg(R_EAX + k); v != gprs[k]) d.add("%s: original %08X lifted %08X; ", kNames[k], v,
            gprs[k]);
    for (int k = 0; k < 8; ++k) {
        const qilin::rt::Xmm v = xmm(k);
        for (int j = 0; j < 4; ++j) {
            if (v.u[j] == c.xmm[k].u[j]) continue;
            if (is_nan32(v.u[j]) && is_nan32(c.xmm[k].u[j])) d.nan = true;
            else d.add("xmm%d[%d]: original %08X lifted %08X; ", k, j, v.u[j], c.xmm[k].u[j]);
        }
    }
    const unsigned top = fp_top(), valid = fp_valid();
    const unsigned tags = qilin::rt::ftag_phys(c.ftag, c.ftop);
    if (c.ftop != top || tags != valid) {
        d.add("x87 top/tags: original %u/%02X lifted %u/%02X; ", top, valid, c.ftop, tags);
    } else {
        // All in use from register 0: MMX code without its emms. The MMX
        // registers are the mantissas there; here they are apart. (Or eight
        // x87 values: then they are compared as those.)
        const bool mmx = top == 0 && valid == 0xFF;
        for (unsigned p = 0; p < 8; ++p) {
            if (!(valid >> p & 1)) continue;
            const X80 v = fp(p);
            if (mmx && v.mant == c.mm[p]) continue;
            bool exact = true;
            const double was = double_of(v, &exact);
            if (was != was && c.st[p] != c.st[p]) {
                const X80 l = x80_of(c.st[p]);
                d.nan |= l.mant != v.mant || l.se != v.se;
            } else if (std::bit_cast<uint64_t>(was) != std::bit_cast<uint64_t>(c.st[p])) {
                d.add("st register %u: original %a lifted %a; ", p, was, c.st[p]);
            } else if (!exact) {
                d.wide = true;
            }
        }
    }
    if (const uint32_t cw = reg(R_FPCW); (cw ^ c.fpcw) & 0xFFFF) d.add("x87 control word: original %04X lifted %04X; ",
        cw, c.fpcw);
}
// Whether every byte that differs of the word at a belongs to a float, at any
// alignment, that is a NaN on both sides: Unicorn's fld leaves a signalling
// one as it is, the processor and the lifted code make it quiet.
bool in_nan(uint32_t a, uint32_t differ) {
    for (uint32_t k = 0; k < 4; ++k) {
        if (!(differ >> (8 * k) & 0xFF)) continue;
        bool covered = false;
        for (uint32_t back = 0; back < 4 && !covered; ++back) {
            const uint32_t at = a + k - back;
            if (at >> 12 != a >> 12 || (at & 0xFFF) > 0xFFC) continue;
            covered = is_nan32(load(g_mem, at)) && is_nan32(load(g_lifted, at));
        }
        if (!covered) return false;
    }
    return true;
}
void compare_memory(Differences& d) {
    for (const uint32_t page : g_touched) {
        const uint32_t a = page << 12;
        if (a == kGdt || !std::memcmp(g_mem + a, g_lifted + a, 4096)) continue;
        for (uint32_t k = 0; k < 4096; k += 4) {
            const uint32_t v = load(g_mem, a + k), l = load(g_lifted, a + k);
            if (v == l) continue;
            if ((is_nan32(v) && is_nan32(l)) || in_nan(a + k, v ^ l)) d.nan = true;
            else d.add("memory %08X: original %08X lifted %08X; ", a + k, v, l);
        }
    }
}
}  // namespace

// ---------------------------------------------------------------- the driver's side
EXPORT int qe_open(const char* unicorn, const int* registers, int count) {
    if (count != R_COUNT) return -1;
    std::copy(registers, registers + count, g_reg);
#if defined(_WIN32)
    const HMODULE lib = LoadLibraryA(unicorn);
    if (!lib) return -2;
    const auto find = [&](const char* name) { return reinterpret_cast<void*>(GetProcAddress(lib, name)); };
#else
    void* const lib = dlopen(unicorn, RTLD_NOW);
    if (!lib) return -2;
    const auto find = [&](const char* name) { return dlsym(lib, name); };
#endif
    bool ok = true;
    const auto bind = [&]<class F>(F& f, const char* name) {
        f = reinterpret_cast<F>(find(name));
        ok &= f != nullptr;
    };
    bind(uc.open, "uc_open"), bind(uc.mem_map_ptr, "uc_mem_map_ptr"), bind(uc.mem_protect, "uc_mem_protect"),
        bind(uc.hook_add, "uc_hook_add");
    bind(uc.reg_read, "uc_reg_read"), bind(uc.reg_write, "uc_reg_write"), bind(uc.emu_start, "uc_emu_start"),
        bind(uc.emu_stop, "uc_emu_stop");
    bind(uc.strerror, "uc_strerror"), bind(uc.ctl, "uc_ctl");
    if (!ok) return -3;
    g_mem = reserve();
    g_lifted = reserve();
#if defined(_WIN32)
    AddVectoredExceptionHandler(1, on_violation);
#endif
    return g_mem && g_lifted ? 0 : -4;
}
EXPORT int qe_module(const uint8_t* image, uint32_t lo, uint32_t hi, uint32_t code_lo, uint32_t code_hi,
    const uint16_t* flags, const uint32_t* special_at) {
    g_lo = lo, g_hi = hi, g_code_lo = code_lo, g_code_hi = code_hi;
    g_image.assign(image, image + (hi - lo));
    g_flags.assign(flags, flags + (code_hi - code_lo));
    g_special_at.assign(special_at, special_at + (code_hi - code_lo));
    g_stamp.assign(code_hi - code_lo, 0);
    g_covered.assign(code_hi - code_lo, 0);
    g_marks.assign(code_hi - code_lo, 0);
    g_node_at.assign(code_hi - code_lo, -1);
    g_reached.assign(code_hi - code_lo, 0);
    int e = uc.open(kArchX86, kMode32, &g_uc);
    if (!e) e = uc.mem_map_ptr(g_uc, 0, 1ull << 32, kProtRead | kProtWrite, g_mem);
    if (!e) e = uc.mem_protect(g_uc, code_lo, code_hi - code_lo, kProtRead | kProtExec);
    if (e) return e;
    for (uint32_t a = code_lo; a < code_hi; a += 4096) {  // there from the start, for good
        commit(a >> 12);
        for (uint8_t* m : {g_mem, g_lifted}) std::memcpy(m + a, image + (a - lo), 4096);
        g_present[a >> 12] = 1;
    }
    // Flat segments, and fs at the thread's information block.
    const auto segment = [](uint64_t base, uint64_t limit, uint64_t access, uint64_t how) {
        return (limit & 0xFFFF) | (base & 0xFFFFFF) << 16 | access << 40 | (limit >> 16 & 0xF) << 48 | how << 52 |
               (base >> 24) << 56;
    };
    const uint64_t gdt[] = {0, segment(0, 0xFFFFF, 0x9B, 0xC), segment(0, 0xFFFFF, 0x93, 0xC),
        segment(kTib, 0xFFF, 0x93, 0x4)};
    commit(kGdt >> 12);
    std::memcpy(g_mem + kGdt, gdt, sizeof gdt);
    struct {
        uint16_t selector;
        uint64_t base;
        uint32_t limit, flags;
    } const gdtr{0, kGdt, sizeof gdt - 1, 0};
    uc.reg_write(g_uc, g_reg[R_GDTR], &gdtr);
    set_reg(R_CS, 0x08), set_reg(R_SS, 0x10), set_reg(R_DS, 0x10), set_reg(R_ES, 0x10), set_reg(R_FS, 0x18);
    set_reg(R_CR0, (reg(R_CR0) & ~4u) | 2u);
    set_reg(R_CR4, reg(R_CR4) | 0x600u);
    size_t hook = 0;
    e = uc.hook_add(g_uc, &hook, kHookCode, reinterpret_cast<void*>(on_code), nullptr, 1, 0);
    if (!e) e = uc.hook_add(g_uc, &hook, kHookMemRead | kHookMemWrite, reinterpret_cast<void*>(on_memory), nullptr, 1,
        0);
    if (!e) e = uc.hook_add(g_uc, &hook, kHookIntr, reinterpret_cast<void*>(on_interrupt), nullptr, 1, 0);
    qilin::rt::g_pages = g_present.data();
    qd::g_call_hook = on_call;
    qd::g_choice_hook = on_choice;
    qd::g_stretch_hook = on_stretch;
    return e;
}
EXPORT int qe_sizes() {
    return int(sizeof(Special) | sizeof(Function) << 8 | sizeof(Site) << 16 | sizeof(Range) << 24);
}
EXPORT int qe_trial_sizes() { return int(sizeof(Trial) | sizeof(Result) << 16); }
EXPORT void qe_tables(const Special* specials, int nspecials, const Function* functions, int nfunctions,
    const Range* ranges, int nranges, const Site* sites,
                      int nsites, const Range* writable, int nwritable, const uint32_t* vtables, int nvtables,
                          const uint32_t* wanted, int nwanted) {
    g_specials.assign(specials, specials + nspecials);
    g_functions.assign(functions, functions + nfunctions);
    g_ranges.assign(ranges, ranges + nranges);
    g_sites.assign(sites, sites + nsites);
    g_writable.assign(writable, writable + nwritable);
    g_vtables.assign(vtables, vtables + nvtables);
    g_wanted.assign(wanted, wanted + nwanted);
}
EXPORT void qe_transcendental(int (*f)(int, const X80*, const X80*, double*)) { g_transcendental = f; }
// The constants the function under test compares with, for the words that make memory and arguments.
EXPORT void qe_words(const uint32_t* words, int n) { g_words.assign(words, words + n); }
// A word of either side's memory after a trial (--replay --show-memory).
EXPORT uint32_t qe_word(uint32_t a, int lifted) { return g_present[a >> 12] && (a & 0xFFF) < 0xFFD
    ? load(lifted ? g_lifted : g_mem, a) : 0; }
EXPORT void qe_trace(int on) { g_trace = on != 0; }  // every access of the original's, to stdout
// The function under test's blocks, and how many trials each instruction should have run in.
EXPORT void qe_graph(const Node* nodes, int nnodes, const int32_t* edges, int nedges, uint32_t want) {
    for (const Node& n : g_nodes) std::fill(&g_node_at[n.first - g_code_lo], &g_node_at[n.last - g_code_lo] + 1, -1);
    g_nodes.assign(nodes, nodes + nnodes);
    g_edges.assign(edges, edges + nedges);
    g_want = want;
    g_into.assign(g_nodes.size(), {});
    g_exit_node.assign(g_nodes.size(), 0);
    for (uint32_t k = 0; k < g_nodes.size(); ++k) {
        const Node& n = g_nodes[k];
        for (uint32_t a = n.first; a <= n.last; ++a)
            if (flags_at(a) & kInsn) g_node_at[a - g_code_lo] = int32_t(k);
        for (uint32_t e = 0; e < n.nedges; ++e) {
            const int32_t to = g_edges[n.edges + e];
            if (to >= 0) g_into[size_t(to)].push_back(k);
            else if (to == kLeaves) g_exit_node[k] = 1;
            else if (!g_exit_node[k]) g_exit_node[k] = 2;
        }
    }
}
// How many of its instructions should still run in more.
EXPORT int qe_lacking() {
    int n = 0;
    for (const Node& b : g_nodes)
        for (uint32_t a = b.first; a <= b.last; ++a) n += lacks(a, kAt24 | kAt53);
    return n;
}
EXPORT void qe_ways_out(const uint32_t* pairs, int n) {  // a jump's address, and where it is to go
    g_way_out.assign(g_code_hi - g_code_lo, 0);
    for (int k = 0; k < n; ++k) g_way_out[pairs[2 * k] - g_code_lo] = pairs[2 * k + 1];
}
EXPORT void qe_script(const uint16_t* edges, int n) { g_script.assign(edges, edges + n); }
EXPORT int qe_went(const uint16_t** edges) {  // the last trial's, for qe_script
    *edges = o.script.data();
    return int(o.script.size());
}
EXPORT const uint16_t* qe_marks() { return g_marks.data(); }
EXPORT const uint8_t* qe_covered() { return g_covered.data(); }
EXPORT int qe_path(const uint32_t** path) {
    *path = o.path.data();
    return int(o.path.size());
}

EXPORT void qe_run(const Trial* trial, Result* r) {
    t = *trial;
    if (++g_trial == 0) {
        std::ranges::fill(g_stamp, 0u);
        g_trial = 1;
    }
    for (const uint32_t page : g_touched) g_present[page] = 0;
    g_touched.clear();
    if (g_held.size() > 12000) release_pages();
    if (g_trial % 2000 == 0) uc.ctl(g_uc, kCtlFlush);  // (its buffer for translated code, 1 GB, runs over otherwise)
    *r = {};
    o.insns = 0;

    Context c{};
    Rng rng(t.seed, 0xA11CE);
    uint32_t* const gprs[] = {&c.eax, &c.ecx, &c.edx, &c.ebx, &c.esp, &c.ebp, &c.esi, &c.edi};
    for (uint32_t* g : gprs) *g = word(rng, t.argument);
    c.esp = kStackTop;
    // A frame, as an exception's handler or funclet gets: a return address in
    // it, and where a handler finds its esp.
    const bool frame = t.frame || (rng.next() & 1);
    if (frame) c.ebp = kStackTop + 0x200;
    for (int k = 0; k < 8; ++k) r->regs[k] = *gprs[k];
    static constexpr uint8_t kFloats[12] = {32, 0, 0, 0, 0, 72, 144, 8};
    for (auto& x : c.xmm)
        for (uint32_t& u : x.u) u = word(rng, kFloats);
    touch(kStackTop, 4);
    uint32_t at = kStackTop;
    const auto put = [&](uint32_t v) {
        touch(at, 4);
        std::memcpy(g_mem + at, &v, 4);
        std::memcpy(g_lifted + at, &v, 4);
        at += 4;
    };
    for (uint32_t k = 0; k < t.glue; ++k) put(word(rng, t.argument));
    use(at, 4);
    put(kSentinel);
    for (int k = 0; k < 16; ++k) put(word(rng, t.argument));
    if (frame) {
        use(c.ebp - 0x18, 32);
        at = c.ebp + 4, put(kSentinel);
        at = c.ebp - 0x18, put(kStackTop + 0x100);
        at = c.ebp - 0x0C, put(0xFFFFFFFFu);  // the end of the handlers' list
    }
    for (uint32_t k = 0; k < t.x87; ++k) {
        c.ftop = (c.ftop - 1) & 7;
        c.ftag = qilin::rt::tag_rotl(c.ftag, 1) | 1u;
        c.st[c.ftop] = double(std::bit_cast<float>(word(rng, kFloats)));
        if (c.st[c.ftop] != c.st[c.ftop]) c.st[c.ftop] = 1.5;
    }
    for (int p = 0; p < 8; ++p) c.mm[p] = x80_of(c.st[p]).mant;
    c.fpcw = t.fpcw;
    c.fs_base = kTib;
    c.mem = g_lifted;
    c.mem_size = 1ull << 32;

    run_original(c);
    r->insns = o.insns;
    r->calls = o.calls;
    r->pages = uint32_t(g_touched.size());
    r->status = o.status;
    for (const uint32_t a : o.path)
        if (!std::exchange(g_reached[a - g_code_lo], uint8_t(1)) && !g_covered[a - g_code_lo]) ++r->reached;
    if (o.status == kBudget || o.status == kQuirk || o.status == kStray) {
        std::snprintf(r->detail, sizeof r->detail, "%s", o.why);
        return;
    }
    g_lifted_calls = g_lifted_ran = 0;
    g_asked = 0;
    g_parted[0] = 0;
    g_stretches.clear();
    qd::g_forcing = t.force != 0;
    char error[256] = "";
    if (t.force) {
        c.mem_size += 4096;
        if (g_present[0]) std::memcpy(g_mem_start.data(), g_lifted, 4096);
        to_bottom(true);
    }
    const int end = qd_call(t.fn, &c, error, sizeof error);
    if (t.force) to_bottom(false);
    Differences d{r->detail, sizeof r->detail};
    if (o.status == kFaultBoth) {
        // (A return to a made-up address: the original faults there, the lifted
        // function returns and its caller would stop.)
        if (!g_parted[0] && (end == qd::kTrapped || (end == qd::kReturned && c.ret_to != kSentinel))) {
            std::snprintf(r->detail, sizeof r->detail, "%s; lifted %s", o.why, error);
            return;
        }
        d.add("the original faulted (%s), the lifted code did not", o.why);
    } else if (end == qd::kNoReturn || o.status == kPassNoReturn) {
        if (end != qd::kNoReturn) d.add("only the original reached %s; lifted: %s", o.why, error);
        else if (o.status != kPassNoReturn) d.add("only the lifted code reached a call that doesn't return");
        else compare_memory(d);
    } else if (end == qd::kTrapped && o.astray && std::strstr(error, "returned somewhere other")) {
        // Made-up pointers led to a callee that dropped other arguments than it was given.
        r->status = kStray;
        std::snprintf(r->detail, sizeof r->detail, "the original returned to %08X; lifted %s", o.astray, error);
        return;
    } else if (end == qd::kTrapped && std::strstr(error, "wraps the 4 GB")) {
        r->status = kStray;
        std::snprintf(r->detail, sizeof r->detail, "lifted %s", error);
        return;
    } else if (end != qd::kReturned) {
        d.add("the original returned, the lifted code: %s; %s", error, g_parted);
        compare_memory(d);  // (where they parted shows there, often)
    } else if (c.ret_to != o.back) {
        d.add("returned to %08X, the original to %08X", c.ret_to, o.back);
    } else {
        compare_registers(c, d);
        compare_memory(d);
    }
    if (g_parted[0] && (!d.count || !std::strstr(r->detail, g_parted))) d.add("%s", g_parted);
    if (!d.count && g_asked != o.choices.size()) d.add("%zu jumps, the original %zu", g_asked, o.choices.size());
    if (!d.count && g_lifted_calls != o.calls) d.add("%u calls, the original %u", g_lifted_calls, o.calls);
    if (d.count) {
        r->status = kFail;
        return;
    }
    if (r->status == kPass) r->status = d.nan ? kPassNan : d.wide ? kPassWide : kPass;
    const uint16_t mark = uint16_t((o.forced ? kForced : kNaturally) | precision_mark(t.fpcw) |
                                   (o.status == kPass ? kReturned : 0));
    for (const uint32_t a : o.path) {
        uint8_t& trials = g_covered[a - g_code_lo];
        r->fresh += lacks(a, mark & (kAt24 | kAt53));
        trials = uint8_t(trials << 1 | 1);
        g_marks[a - g_code_lo] |= mark;
    }
    for (const Original::Choice& x : o.choices)
        if (flags_at(x.at) & kCond) g_marks[x.at - g_code_lo] |= x.natural ? kHeld : kFailed;
    for (const uint32_t a : o.observed)
        if (a) g_marks[a - g_code_lo] |= kObserved;
    for (const auto& [first, last] : g_stretches)
        for (uint32_t a = first; a <= last; ++a)
            if (g_stamp[a - g_code_lo] == g_trial) g_marks[a - g_code_lo] |= kSingle;
}
