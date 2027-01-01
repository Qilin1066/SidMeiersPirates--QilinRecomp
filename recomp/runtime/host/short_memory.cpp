#include "short_memory.hpp"
#include "spare_memory.hpp"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <new>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#if defined(__APPLE__)
#include <malloc/malloc.h>
#elif defined(__ANDROID__) || defined(__GLIBC__)
#include <malloc.h>
#endif
#endif

namespace qilin::host {
namespace {

// (Not touched: it counts against what the system has promised, and takes no
// memory of the other programs'.)
constexpr size_t kReserve = size_t{16} << 20;
constexpr auto kPause = std::chrono::milliseconds(50);
constexpr int64_t kLongestMs = 2000, kGivenUpMs = 10000;

std::atomic<bool> g_watching{false}, g_short{false};
std::atomic<void*> g_reserve{nullptr};
std::atomic<int64_t> g_reserve_asked{0};  // in now_ms (0: never)
thread_local bool t_may_fail = false;
thread_local int64_t t_since = 0, t_last = 0;  // this thread's present wait: its beginning and its last pause's end
// When this thread gave up last. (Its own: a picture too large for a worker,
// which goes on without it, ended the run on the game's thread, whose next
// allocation then failed at once.)
thread_local int64_t t_given_up = 0;

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() + 1;
}

// (operator new calls it again and again until it throws.)
void refused() {
    if (t_may_fail || !wait_for_memory()) throw std::bad_alloc();
}

}  // namespace

void watch_memory() {
    if (g_watching.exchange(true)) return;
    g_reserve = std::malloc(kReserve);
    std::set_new_handler(refused);
}

bool wait_for_memory() {
    g_short = true;
    if (void* const reserve = g_reserve.exchange(nullptr)) {
        g_reserve_asked = now_ms();
        std::free(reserve);
        return true;
    }
    const int64_t now = now_ms();
    if (t_given_up && now - t_given_up < kGivenUpMs) return false;
    if (!t_last || now - t_last > 4 * kPause.count()) t_since = now;  // (another allocation than the last one waited for)
    if (now - t_since >= kLongestMs) {
        t_given_up = now, t_last = 0;
        return false;
    }
    std::this_thread::sleep_for(kPause);
    t_last = now_ms();
    return true;
}

bool take_short() {
    if (g_watching.load(std::memory_order_relaxed) && !g_reserve.load(std::memory_order_relaxed)) {
        const int64_t now = now_ms();
        if (now - g_reserve_asked.load() >= kGivenUpMs) {
            g_reserve_asked = now;
            void* none = nullptr;
            if (void* const again = std::malloc(kReserve); again && !g_reserve.compare_exchange_strong(none, again)) std::free(again);
        }
    }
    return g_short.load(std::memory_order_relaxed) && g_short.exchange(false);
}

void trim_heap() {
#if defined(_WIN32)
    HeapCompact(GetProcessHeap(), 0);
#elif defined(__APPLE__)
    malloc_zone_pressure_relief(nullptr, 0);
#elif defined(__ANDROID__)
    mallopt(M_PURGE, 0);
#elif defined(__GLIBC__)
    malloc_trim(0);
#endif
}

uint64_t computer_memory() {
#if defined(_WIN32)
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof m;
    return GlobalMemoryStatusEx(&m) ? uint64_t(m.ullTotalPhys) : 0;
#else
    const long pages = sysconf(_SC_PHYS_PAGES), size = sysconf(_SC_PAGESIZE);
    return pages > 0 && size > 0 ? uint64_t(pages) * uint64_t(size) : 0;
#endif
}

MayFail::MayFail() : was_(t_may_fail) { t_may_fail = true; }
MayFail::~MayFail() { t_may_fail = was_; }

}  // namespace qilin::host
