// The scheduler by itself: guest threads whose entries are natives, in real
// time or, with `virtual`, in virtual time.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "clock.hpp"
#include "host.hpp"
#include "sched.hpp"

using namespace qilin;
using namespace qilin::host;

// Nothing is lifted here.
namespace qilin::gen {
const Entry* lookup(uint32_t) { return nullptr; }
}  // namespace qilin::gen

namespace {
int g_failures = 0;
void check(bool good, const char* what, int line) {
    if (good) return;
    ++g_failures;
    std::printf("line %d: %s\n", line, what);
}
#define CHECK(x) check((x), #x, __LINE__)

std::string g_order;  // (one guest thread runs at a time: no lock)
uint32_t g_event = 0, g_mutex = 0, g_count = 0, g_apcs = 0;
bool g_stop = false;

uint32_t thread(rt::Context& c, const char* name, HleFn fn, uint32_t argument = 0, bool suspended = false) {
    uint32_t id = 0;
    const uint32_t h = sched::create_thread(c, native_callback(name, fn), argument, 0, suspended, &id);
    check(h && id, name, 0);
    return h;
}
uint32_t wait(rt::Context& c, uint32_t handle, uint32_t ms = 5000) { return sched::wait(c, {&handle, 1}, false, ms); }

void letter(rt::Context& c) {
    g_order += char(arg(c, 0));
    ret(c, arg(c, 0), 4);
}
void counter(rt::Context& c) {
    for (int k = 0; k < 1000; ++k) {
        check(wait(c, g_mutex) == 0, "the mutex", __LINE__);
        const uint32_t was = g_count;
        if (k % 100 == 0) sched::yield();
        g_count = was + 1;
        check(sched::release_mutex(g_mutex), "released", __LINE__);
    }
    ret(c, 0, 4);
}
void abandons(rt::Context& c) {
    wait(c, g_mutex);
    ret(c, 7, 4);
}
void spins(rt::Context& c) {  // lifted code's backward branch, for ever
    while (!g_stop) {
        ++g_count;
        QILIN_TICK();
    }
    ret(c, 0, 4);
}
void apc(rt::Context& c) {
    g_apcs += arg(c, 0);
    ret(c, 0, 12);
}
void leaves(rt::Context&) { sched::exit_thread(42); }
std::thread::id g_host;
void on_host(rt::Context& c) {  // whether it runs on g_host, as a thread of its own
    ret(c, std::this_thread::get_id() == g_host && !sched::on_main_thread(), 4);
}
void waits_for_another(rt::Context& c) {  // whose thread runs beside it, and the first thread can't yet
    const uint32_t inner = thread(c, "inner", letter, 'i');
    check(wait(c, inner) == 0 && sched::close_handle(inner), "the inner thread", __LINE__);
    wait(c, g_event, 5);
    g_order += 'o';
    sched::exit_thread(43);
}
}  // namespace

int main(int argc, char** argv) {
    const bool virtually = argc > 1 && std::string(argv[1]) == "virtual";
    if (virtually) clock::use_virtual();
    std::thread([] {
        std::this_thread::sleep_for(std::chrono::seconds(30));
        std::puts("sched_test: stuck");
        std::fflush(nullptr);
        std::_Exit(3);
    }).detach();
    std::string error;
    rt::Context c{};
    c.mem = map_guest_ram(&error);
    c.mem_size = uint64_t(1) << 32;
    if (!c.mem) return std::puts(error.c_str()), 2;
    vm().init(c.mem, kUserLo, kUserHi, true);
    set_current(&c);
    sched::init_thread_block(c, 0x100000, 0);
    sched::init_main(c);

    // A timed wait ends at its time; what isn't an object can't be waited for.
    g_event = sched::create_event(false, false);
    const auto before = clock::now();
    CHECK(wait(c, g_event, 30) == sched::kWaitTimeout);
    const auto took = clock::now() - before;
    CHECK(took >= std::chrono::milliseconds(29) && took < std::chrono::milliseconds(virtually ? 31 : 500));
    CHECK(wait(c, 0x12340000) == sched::kWaitFailed);

    // Automatic events let one waiter through, manual ones all; semaphores count.
    CHECK(sched::set_event(g_event) && wait(c, g_event, 0) == 0 && wait(c, g_event, 0) == sched::kWaitTimeout);
    const uint32_t manual = sched::create_event(true, true);
    CHECK(wait(c, manual, 0) == 0 && wait(c, manual, 0) == 0 && sched::reset_event(manual) && wait(c, manual, 0) == sched::kWaitTimeout);
    const uint32_t semaphore = sched::create_semaphore(1, 2);
    int32_t previous = -1;
    CHECK(wait(c, semaphore, 0) == 0 && wait(c, semaphore, 0) == sched::kWaitTimeout);
    CHECK(sched::release_semaphore(semaphore, 2, &previous) && previous == 0 && !sched::release_semaphore(semaphore, 1, nullptr));
    const uint32_t both[] = {semaphore, manual};
    CHECK(sched::wait(c, both, true, 10) == sched::kWaitTimeout && sched::wait(c, both, false, 0) == 0);
    sched::set_event(manual);
    CHECK(sched::wait(c, both, true, 0) == 0);

    // The higher priority first; equals in turn; a suspended thread not before it is resumed.
    const uint32_t a = thread(c, "a", letter, 'a', true), b = thread(c, "b", letter, 'b', true), d = thread(c, "d", letter, 'd', true);
    CHECK(sched::set_priority(a, -2) && sched::set_priority(b, 1) && sched::priority(b) == 1 && g_order.empty());
    for (const uint32_t h : {a, d, b}) CHECK(sched::resume_thread(h) == 1);
    const uint32_t three[] = {a, b, d};
    CHECK(sched::wait(c, three, true, 5000) == 0 && g_order == "bda");
    uint32_t code = 0;
    CHECK(sched::exit_code(d, &code) && code == 'd');
    const uint32_t gone = thread(c, "leaves", leaves);
    CHECK(wait(c, gone) == 0 && sched::exit_code(gone, &code) && code == 42);

    // One that the first thread waits for alone and without an end runs on its host thread; with an end, on another.
    g_host = std::this_thread::get_id();
    for (const uint32_t ms : {0xFFFFFFFFu, 5000u}) {
        const uint32_t h = thread(c, "on host", on_host);
        CHECK(wait(c, h, ms) == 0 && sched::exit_code(h, &code) && (code == 1) == (ms == 0xFFFFFFFFu && code) && sched::on_main_thread());
        CHECK(sched::close_handle(h));
    }
    g_order.clear();
    for (int k = 0; k < 50; ++k) {
        const uint32_t h = thread(c, "waits", waits_for_another);
        CHECK(wait(c, h, 0xFFFFFFFFu) == 0 && sched::exit_code(h, &code) && code == 43 && sched::close_handle(h));
    }
    CHECK(g_order.size() == 100 && g_order.starts_with("ioio") && g_order.ends_with("io"));

    // A mutex over a read and a write with a switch between; then one left owned.
    g_mutex = sched::create_mutex(false);
    uint32_t workers[4];
    for (uint32_t& h : workers) h = thread(c, "counter", counter);
    CHECK(sched::wait(c, workers, true, 20000) == 0 && g_count == 4000);
    CHECK(wait(c, thread(c, "abandons", abandons)) == 0 && wait(c, g_mutex) == sched::kWaitAbandoned0);

    // One that never waits is preempted, and one below it is not starved for ever.
    g_count = 0;
    const uint32_t busy = thread(c, "spins", spins);
    sched::sleep(c, 50);
    CHECK(g_count > 0);
    const uint32_t ran = g_count;
    CHECK(sched::suspend_thread(busy) == 0);
    sched::sleep(c, 20);
    const uint32_t held = g_count;
    sched::sleep(c, 20);
    CHECK(held >= ran && g_count == held && sched::resume_thread(busy) == 1);
    const uint32_t low = thread(c, "low", letter, 'l', true);
    sched::set_priority(low, -1);
    sched::resume_thread(low);
    CHECK(wait(c, low, 15000) == 0);
    g_stop = true;
    CHECK(wait(c, busy) == 0);

    // An APC runs in an alertable wait alone.
    CHECK(sched::queue_apc(sched::kCurrentThread, native_callback("apc", apc), 5, 0, 0));
    sched::sleep(c, 1);
    CHECK(g_apcs == 0 && sched::sleep(c, 1000, true) == sched::kWaitIoCompletion && g_apcs == 5);

    // A host thread wakes a guest one. (In virtual time nothing outside the guest does.)
    if (!virtually) {
        std::thread host([] {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            sched::set_event(g_event);
        });
        CHECK(wait(c, g_event) == 0);
        host.join();

        // The machine stands still: the clock goes on from where it was, and waits are as long as ever.
        const auto stood = clock::now();
        sched::stand_still(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        sched::stand_still(false);
        CHECK(clock::now() - stood < std::chrono::milliseconds(150));
        const auto host_before = std::chrono::steady_clock::now();
        CHECK(wait(c, g_event, 50) == sched::kWaitTimeout);
        const auto waited = std::chrono::steady_clock::now() - host_before;
        CHECK(waited >= std::chrono::milliseconds(49) && waited < std::chrono::milliseconds(500));
    }
    for (const uint32_t h : {a, b, d, busy, g_event}) CHECK(sched::close_handle(h) && !sched::is_handle(h));

    std::printf("sched_test%s: %d failed\n", virtually ? " in virtual time" : "", g_failures);
    std::fflush(nullptr);
    std::_Exit(g_failures ? 1 : 0);
}
