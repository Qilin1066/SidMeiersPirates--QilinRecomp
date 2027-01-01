// Test-build runtime for the differential tests: links the lifted functions
// into a shared library the Python driver calls through ctypes.
//
// Built with the lifted gen/*.cpp, engine.cpp and runtime/dispatch.cpp (the
// target qilin_difftest, with -DQILIN_CHECKED_MEMORY -DQILIN_TEST_HOOKS), and
// without the engine for recomp/tests/lifted_tests.cpp.
//
// The engine answers calls through g_call_hook; without one, every lifted
// function runs and a call to anything else traps.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <span>
#include <vector>

#include "harness.hpp"

namespace {
struct Trap {
    uint32_t addr;
    const char* why;
};
struct NoReturn {};  // a call that doesn't return was reached
struct Runaway {   // lifted code nested or called far beyond anything the original could do
    uint32_t fn;
};
int g_depth = 0;
long g_calls = 0, g_ticks = 0;
// The original's run is capped at 200k instructions, so a correct lifted run
// stays far below these.
constexpr int kMaxDepth = 4096;
constexpr long kMaxCalls = 2'000'000;
constexpr long kMaxTicks = 20'000'000;  // backward branches
constexpr auto kMaxTime = std::chrono::seconds(10);
std::chrono::steady_clock::time_point g_start;
void check_time(uint32_t fn) {
    if (std::chrono::steady_clock::now() - g_start > kMaxTime) throw Runaway{fn};
}
bool g_tail = false;     // set by QILIN_TAIL() just before a tail call
bool g_by_tail = false;  // the function just entered was reached by one

std::span<const qilin::gen::Entry> functions() { return {qilin::gen::kFunctions, qilin::gen::kFunctionCount}; }
}  // namespace

qd::CallHook qd::g_call_hook = nullptr;
qd::ChoiceHook qd::g_choice_hook = nullptr;
qd::StretchHook qd::g_stretch_hook = nullptr;
bool qd::g_forcing = false;

namespace qilin::rt {
bool branch(uint32_t at, bool condition);
uint32_t choice(uint32_t at, uint32_t index);
void few(uint32_t& count);
void any_div32(uint32_t& eax, uint32_t& edx, uint32_t divisor, uint32_t at);
void any_idiv32(uint32_t& eax, uint32_t& edx, uint32_t divisor, uint32_t at);
void singles(uint32_t first, uint32_t last);
const uint8_t* g_pages = nullptr;
void trap(uint32_t guest_addr, const char* why) { throw Trap{guest_addr, why}; }
// One thread here: nothing ever asks for a switch (g_preempt stays false).
void preempt() {}
// The runtime's hooks around the functions game.hpp names: none act here.
void before_entry(Context& c, uint32_t fn) { (void)c; (void)fn; }
void after_return(Context& c, uint32_t fn) { (void)c; (void)fn; }
bool instead_of(Context& c, uint32_t fn) { (void)c; (void)fn; return false; }
const gen::Entry* native_entry(uint32_t) { return nullptr; }  // every import goes back to the driver
// The reference's clock (EmuFixups' rdtsc: from 0 each trial, 1000 a read), so
// code that reads it compares instead of trapping.
uint64_t g_tsc = 0;
uint64_t rdtsc(uint32_t at) {
    (void)at;
    return g_tsc += 1000;
}
void check_pages(uint32_t a, uint64_t n, uint32_t at) {
    for (uint64_t p = a >> 12; p <= (a + n - 1) >> 12; ++p)
        if (!g_pages[p & 0xFFFFFu]) trap(at, "an access to a page of memory the original left alone");
}
void enter_frame(uint32_t fn, uint32_t entry_esp) {
    (void)entry_esp;
    g_by_tail = g_tail;
    g_tail = false;
    if (++g_depth > kMaxDepth || ++g_calls > kMaxCalls) throw Runaway{fn};
    if ((g_calls & 0xFFF) == 0) check_time(fn);
}
void leave_frame() { --g_depth; }
void tail_call() { g_tail = true; }
void tick() {
    if (++g_ticks > kMaxTicks) throw Runaway{0};
    if ((g_ticks & 0xFFFF) == 0) check_time(0);
}
bool stand_in(Context& c, uint32_t fn) {
    if (!qd::g_call_hook || g_depth == 1) return false;  // (1: the function under test itself)
    switch (qd::g_call_hook(c, fn, true, g_by_tail)) {
        case qd::Reply::run: return false;
        case qd::Reply::answered: return true;
        case qd::Reply::ends: throw NoReturn{};
        default: trap(fn, "a call the harness can't answer");
    }
}
void call_unlifted(Context& c, uint32_t target) {
    const bool tail = g_tail;
    g_tail = false;
    if (++g_calls > kMaxCalls) throw Runaway{target};
    if (!qd::g_call_hook) trap(target, "call into code that isn't lifted");
    switch (qd::g_call_hook(c, target, false, tail)) {
        case qd::Reply::answered: return;
        case qd::Reply::ends: throw NoReturn{};
        default: trap(target, "a call the harness can't answer");
    }
}
// What hooks.py makes the lifted code ask.
bool branch(uint32_t at, bool condition) {
    return qd::g_choice_hook ? qd::g_choice_hook(at, condition) != 0 : condition;
}
uint32_t choice(uint32_t at, uint32_t index) { return qd::g_choice_hook ? qd::g_choice_hook(at, index) : index; }
void few(uint32_t& count) {
    if (qd::g_forcing) count = qd::few(count);
}
void any_div32(uint32_t& eax, uint32_t& edx, uint32_t divisor, uint32_t at) {
    if (qd::g_forcing && qd::divide_faults(eax, edx, divisor, false)) eax = qd::kNoQuotient, edx = qd::kNoRemainder;
    else div32(eax, edx, divisor, at);
}
void any_idiv32(uint32_t& eax, uint32_t& edx, uint32_t divisor, uint32_t at) {
    if (qd::g_forcing && qd::divide_faults(eax, edx, divisor, true)) eax = qd::kNoQuotient, edx = qd::kNoRemainder;
    else idiv32(eax, edx, divisor, at);
}
void singles(uint32_t first, uint32_t last) {
    if (qd::g_stretch_hook) qd::g_stretch_hook(first, last);
}
void call_unlifted(Context& c, UnliftedSite& site) { call_unlifted(c, site.target); }
}  // namespace qilin::rt

#if defined(_WIN32)
#define EXPORT extern "C" __declspec(dllexport)
#else
#define EXPORT extern "C" __attribute__((visibility("default")))
#endif

EXPORT int qd_context_size() { return int(sizeof(qilin::rt::Context)); }
EXPORT int qd_function_count() { return int(qilin::gen::kFunctionCount); }
EXPORT uint32_t qd_function_addr(int i) { return functions()[size_t(i)].addr; }

// Returns a qd::Ended, with a trap's or a runaway's message in err.
EXPORT int qd_call(uint32_t addr, qilin::rt::Context* c, char* err, int errlen) {
    qilin::rt::g_tsc = 0;
    g_depth = 0;
    g_calls = g_ticks = 0;
    g_tail = g_by_tail = false;
    g_start = std::chrono::steady_clock::now();
    const auto fns = functions();
    const auto it = std::ranges::lower_bound(fns, addr, {}, &qilin::gen::Entry::addr);
    if (it == fns.end() || it->addr != addr) return qd::kNoFunction;
    try {
        it->fn(*c);
        return qd::kReturned;
    } catch (const Trap& t) {
        std::snprintf(err, size_t(errlen), "trap at %08X: %s", t.addr, t.why);
        return qd::kTrapped;
    } catch (const NoReturn&) {
        return qd::kNoReturn;
    } catch (const Runaway& r) {
        std::snprintf(err, size_t(errlen),
                      "lifted code ran away (call depth %d, %ld calls, %ld loop iterations) at %08X", g_depth, g_calls,
                          g_ticks, r.fn);
        return qd::kRanAway;
    }
}
