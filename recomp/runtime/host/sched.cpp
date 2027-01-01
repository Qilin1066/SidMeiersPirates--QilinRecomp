// Windows' threads, waits and the objects waited on (see sched.hpp).
//
// One mutex guards the scheduler. The guest thread holding the processor
// runs lifted code without it; it takes it to wait, signal, yield or be
// preempted. A clock thread ends waits whose time is up and the running
// thread's quantum, and sleeps until the next of those.
//
// With virtual time (clock.hpp) there is no clock thread: the thread that
// leaves the processor idle moves the time on to the next wait's end and
// does the clock's work itself, and lifted code's preemption points, which
// then always call preempt(), spend time and do it when something is due.
// Everything happens in an order the guest decides.
//
// Runtime code: no std::format.
#include "sched.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#if !defined(_WIN32)
#include <functional>
#include <pthread.h>
#endif

#include "clock.hpp"
#include "fine_condition.hpp"
#include "guest_unwind.hpp"
#include "host.hpp"
#include "kept_report.hpp"
#include "profiler.hpp"
#include "short_memory.hpp"
#include "strf.hpp"
#include "threads.hpp"
#include "trouble.hpp"

namespace qilin::host::sched {
namespace {

// A quantum on a processor shared with other threads: 20 ms, two of NT's
// clock ticks.
constexpr auto kQuantum = std::chrono::milliseconds(20);
// How long a ready thread goes without the processor before it is given one
// quantum at the top priority (NT's balance set manager: 3 to 4 seconds).
constexpr auto kStarved = std::chrono::seconds(3);
constexpr uint32_t kMaxWaitObjects = 64;
constexpr uint32_t kStillActive = 259;
constexpr int kNormal = 8;  // a normal process's base priority

// Whether another guest thread's calls fit above the ones already on the calling thread's stack: the first thread's is
// the system's, 1 MB on iPadOS and for an Android app's.
bool has_large_stack() {
#if defined(_WIN32)
    return true;  // the program's own size, for every thread
#else
    constexpr size_t kEnough = size_t(6) << 20;
#if defined(__APPLE__)
    return pthread_get_stacksize_np(pthread_self()) >= kEnough;
#else
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) != 0) return false;
    size_t bytes = 0;
    const bool known = pthread_attr_getstacksize(&attr, &bytes) == 0;
    pthread_attr_destroy(&attr);
    return known && bytes >= kEnough;
#endif
#endif
}

// A guest thread's host thread, detached. Lifted calls nest as deeply as
// the guest's, so off Windows it has a 16 MB stack (on Windows every thread
// has the program's, as large): a std::thread gets the system's default,
// 512 KB on macOS, which the game's deepest calls can outgrow.
template <class F>
void start_host_thread(F body) {
#if !defined(_WIN32)
    auto* fn = new std::function<void()>(std::move(body));
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, size_t(16) << 20);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t id;
    const auto start = [](void* p) -> void* {
        std::unique_ptr<std::function<void()>> f(static_cast<std::function<void()>*>(p));
        guard_thread_stack();
        game_thread();
        (*f)();
        return nullptr;
    };
    int r = 0;
    do r = pthread_create(&id, &attr, start, fn);
    while (r == EAGAIN && wait_for_memory());
    pthread_attr_destroy(&attr);
    if (r != 0) {
        delete fn;
        std::fprintf(stderr, "qilin_run: can't start a thread (%s)\n", std::strerror(r));
        std::fflush(nullptr);
        std::abort();
    }
#else
    needed_thread([body = std::make_shared<F>(std::move(body))] {
        guard_thread_stack();
        (*body)();
    }).detach();
#endif
}

struct ThreadExit {};  // unwinds an ended thread's host stack

struct Thread;
enum class Kind : uint8_t { Event, Mutex, Semaphore, Thread };
struct Object {
    Kind kind;
    bool manual = false;     // an event that stays set
    bool abandoned = false;  // a mutex whose owner ended
    int32_t state = 0;       // above 0: signalled. A mutex: 1 free, else 1 less each time its owner took it
    int32_t maximum = 0;     // a semaphore's
    uint32_t awaited = 0;    // how many threads' waits name it (Thread::objects)
    Thread* owner = nullptr;
    Thread* thread = nullptr;  // a thread object's (there as long as the object is)
};
using ObjectRef = std::shared_ptr<Object>;
const char* name_of(Kind k) {
    constexpr const char* names[] = {"event", "mutex", "semaphore", "thread"};
    return names[size_t(k)];
}

struct Thread {
    uint32_t id = 0, entry = 0;
    int base = kNormal, priority = kNormal;  // priority: the base, with a boost for what ended a wait
    bool rescued = false;                    // (the boost is the one a starved thread gets)
    Clock::time_point decayed_at{};          // the quantum whose end last lowered a boosted priority
    Clock::time_point ready_since{};
    bool running = false, terminated = false, ready = false, killed = false;
    bool pacing = false;  // in pace_until: its wait's end takes the processor from its own priority
    int suspend = 0;
    std::condition_variable cv;
    bool hosted = false;       // a host thread runs it, or is to
    bool left = false;         // over, and its host thread is out of it
    Thread* guest = nullptr;   // the thread it waits for, to be run on its own host thread (can_host)
    uint32_t argument = 0;     // its entry's
    // A wait: the objects, any or all, until when; what it ends with.
    bool waiting = false, wait_all = false, alertable = false;
    uint32_t key = 0;  // wait_on's
    std::array<ObjectRef, kMaxWaitObjects> objects;
    size_t object_count = 0;
    Clock::time_point deadline = Clock::time_point::max();
    uint32_t result = 0;
    uint32_t exit_code = kStillActive;
    std::vector<ObjectRef> owned_mutexes;
    std::deque<std::array<uint32_t, 4>> apcs;  // {routine, three arguments}
    ObjectRef object;
    uint32_t stack = 0, stack_top = 0;  // its reservation, and where its stack begins
    rt::Context* context = nullptr;
    rt::Context own{};  // a created thread's registers (the main thread's are the runtime's)
};

struct State {
    std::mutex mu;
    FineCondition clock_cv;
    Clock::time_point clock_until = Clock::time_point::min();  // what the clock thread waits for (min while it doesn't)
    std::vector<std::unique_ptr<Thread>> threads;  // the first one's is the game's first
    std::vector<Thread*> over;                     // of these, the ones that ended (forget_threads)
    std::set<uint32_t> entries;                    // where threads began: the log names each once
    Thread* current = nullptr;  // holding the processor
    Thread* prompt = nullptr;   // a frame's wait just over (pace_until): next at its priority
    std::deque<Thread*> ready[32];
    std::vector<Thread*> waiting;
    Clock::time_point quantum_end;
    uint32_t next_id = 1, next_handle = 0x10000;
    std::unordered_map<uint32_t, ObjectRef> handles;
    std::map<std::string, std::weak_ptr<Object>> names;
    std::thread::id main_host;
    bool started = false;
    bool idling = false;  // idle_advance is moving virtual time on
    bool still = false;   // stand_still
    Clock::time_point still_at{};
    std::vector<void (*)()> soon;  // run_soon's
    std::vector<void (*)(rt::Context&)> exit_hooks;
    // Host threads whose guest thread is over, for the next ones (host_thread).
    std::condition_variable parked_cv;
    std::deque<Thread*> to_host;
    uint32_t parked = 0;
    bool first_hosts = false;  // the first thread's host thread has the stack for another
    uint8_t* mem = nullptr;
    uint64_t mem_size = 0;
};
State& s() {
    static State* st = new State;  // never destroyed: threads may still wait on it at exit
    return *st;
}
thread_local Thread* t_self = nullptr;
using Lock = std::unique_lock<std::mutex>;

// Virtual time: when the running thread next has something to do in
// preempt() (a wait's end, the quantum), and whether a switch is wanted
// before then (a thread readied).
std::atomic<Clock::rep> g_due{Clock::time_point::max().time_since_epoch().count()};
std::atomic<bool> g_switch{false};
void note_due(Clock::time_point t) {
    Clock::rep cur = g_due.load(std::memory_order_relaxed);
    const Clock::rep v = t.time_since_epoch().count();
    while (v < cur && !g_due.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {
    }
}
void request_preempt() {
    rt::g_preempt.store(true);
    g_switch.store(true, std::memory_order_relaxed);
}

// ------------------------------------------------------------ the processor
Thread* best_ready() {
    for (int p = 31; p >= 0; --p)
        if (!s().ready[p].empty()) return s().ready[p].front();
    return nullptr;
}
Clock::time_point next_wait_end() {
    Clock::time_point next = Clock::time_point::max();
    for (const Thread* w : s().waiting) next = std::min(next, w->deadline);
    return next;
}
// What the clock thread has to do next: a wait's end, or the quantum of a
// thread others wait behind; and a look at the whole each second.
Clock::time_point next_clock_work() {
    const Clock::time_point now = clock::now();
    Clock::time_point next = std::min(next_wait_end(), now + std::chrono::seconds(1));
    // (A quantum that is over already: the running thread has been asked to
    // give way, and does at its next preemption point, which needs the lock.)
    if (s().current && best_ready()) next = std::min(next, std::max(s().quantum_end, now + std::chrono::milliseconds(1)));
    return next;
}
void wake_clock() {
    if (clock::is_virtual() || s().clock_until == Clock::time_point::min()) return;
    if (next_clock_work() < s().clock_until) s().clock_cv.notify_one();
}

void find_host(Thread* t);

// Gives the processor to `t` (ready).
void run(Thread* t) {
    auto& q = s().ready[t->priority];
    q.erase(std::find(q.begin(), q.end(), t));
    t->ready = false;
    s().current = t;
    t->running = true;
    // One that runs because a thread above it gave way has it for a
    // millisecond: the other is still ready.
    const Thread* above = best_ready();
    s().quantum_end = clock::now() + (above && above->priority > t->priority ? std::chrono::milliseconds(1) : kQuantum);
    note_due(s().quantum_end);
    if (t->hosted) t->cv.notify_one();
    else find_host(t);
}
void dispatch() {
    s().current = nullptr;
    if (Thread* n = best_ready()) run(n);
}
void enqueue(Thread* t) {
    s().ready[t->priority].push_back(t);
    t->ready = true;
    t->ready_since = clock::now();
}
void make_ready(Thread* t) {
    if (t->terminated || t->ready || t->running || t->waiting || (t->suspend && !t->killed)) return;
    enqueue(t);
    if (!s().current) {
        if (!s().idling) dispatch();
    } else if (t->priority > s().current->priority) {
        request_preempt();
    }
}

void idle_advance(Lock& lk);

void run_thread(Thread* t);

// Until it is `me`'s turn. A thread another one ended unwinds from here.
void wait_for_turn(Thread* me, Lock& lk) {
    for (;;) {
        me->cv.wait(lk, [me] { return me->running || me->guest; });
        Thread* const guest = std::exchange(me->guest, nullptr);
        if (!guest) break;
        lk.unlock();
        run_thread(guest);
        t_self = me;
        lk.lock();
        guest->left = true;
    }
    set_current(me->context);
    profiler::on_processor();
    if (me->killed && !me->terminated) throw ThreadExit{};
}
// The running thread gives up the processor; returns when it has it again.
void switch_out(Thread* me, Lock& lk) {
    me->running = false;
    if (s().current == me) dispatch();
    if (clock::is_virtual() && !s().current) idle_advance(lk);
    wake_clock();
    wait_for_turn(me, lk);
}

// ------------------------------------------------------------ priorities
// NT's boost: a thread whose wait something satisfies runs at its base
// priority plus one, up to 15, if that's higher than it has; each quantum it
// then ends running takes one step off. So a thread woken by another of its
// own priority runs at once.
void boost(Thread* t) {
    const int p = std::min(t->base + 1, 15);
    if (p > t->priority) t->priority = p;
}
void decay(Thread* t) {
    if (t->decayed_at == s().quantum_end || t->priority <= t->base) return;
    t->decayed_at = s().quantum_end;
    t->priority = std::exchange(t->rescued, false) ? t->base : t->priority - 1;
}
void rescue_starved(Clock::time_point now) {
    for (int p = 0; p < 15; ++p)
        for (Thread* t : s().ready[p]) {
            if (now - t->ready_since < kStarved) continue;
            auto& q = s().ready[p];
            q.erase(std::find(q.begin(), q.end(), t));
            t->priority = 15;
            t->rescued = true;
            s().ready[15].push_back(t);
            t->ready_since = now;
            if (s().current && s().current->priority < 15) request_preempt();
            return;
        }
}

// ------------------------------------------------------------ objects
bool signalled(const Object& o, const Thread* t) { return o.state > 0 || (o.kind == Kind::Mutex && o.owner == t); }
// What a satisfied wait does to the object: an abandoned mutex reports it.
uint32_t acquire(const ObjectRef& o, Thread* t) {
    switch (o->kind) {
        case Kind::Event:
            if (!o->manual) o->state = 0;
            break;
        case Kind::Semaphore: --o->state; break;
        case Kind::Mutex:
            if (o->state-- > 0) o->owner = t, t->owned_mutexes.push_back(o);
            if (std::exchange(o->abandoned, false)) return kWaitAbandoned0;
            break;
        case Kind::Thread: break;  // stays signalled
    }
    return 0;
}
// A wait is satisfied: any, the first signalled (its index); all, every one.
std::optional<uint32_t> try_satisfy(Thread* t) {
    const auto objects = std::span(t->objects).first(t->object_count);
    if (t->wait_all) {
        for (const ObjectRef& o : objects)
            if (!signalled(*o, t)) return std::nullopt;
        uint32_t extra = 0;
        for (const ObjectRef& o : objects) extra |= acquire(o, t);
        return objects.empty() ? std::nullopt : std::optional<uint32_t>(extra);
    }
    for (size_t i = 0; i < objects.size(); ++i)
        if (signalled(*objects[i], t)) return acquire(objects[i], t) + uint32_t(i);
    return std::nullopt;
}
void end_wait(Thread* t, uint32_t result) {
    std::erase(s().waiting, t);
    t->waiting = false;
    t->key = 0;
    t->result = result;
}
// Something was signalled: waits it satisfies end, in the order they began.
// A suspended waiter takes nothing; it looks again when it goes on. (Most often nobody waits: the game's archives are
// read some bytes at a time with a mutex around each, and the clock has nothing new to look at then.)
void signalled_changed() {
    bool any = false;
    for (bool again = true; again;) {
        again = false;
        for (Thread* t : s().waiting) {
            if (t->suspend) continue;
            if (const auto r = try_satisfy(t)) {
                end_wait(t, *r);
                boost(t);
                make_ready(t);
                any = again = true;
                break;
            }
        }
    }
    if (any) wake_clock();
}

// The calling guest thread waits for what its objects and key say.
uint32_t wait_locked(Lock& lk, std::optional<Clock::time_point> until, bool alertable) {
    Thread* me = t_self;
    if (const auto r = try_satisfy(me)) return *r;
    if (alertable && !me->apcs.empty()) return kWaitIoCompletion;
    if (until && *until <= clock::now()) return kWaitTimeout;
    me->alertable = alertable;
    me->waiting = true;
    me->deadline = until.value_or(Clock::time_point::max());
    s().waiting.push_back(me);
    note_due(me->deadline);
    switch_out(me, lk);
    me->alertable = false;
    return me->result;
}
Thread* self(const char* what) {
    if (!t_self) rt::trap(0, what);
    return t_self;
}
std::optional<Clock::time_point> end_of(uint32_t ms) {
    if (ms == kInfinite) return std::nullopt;
    return clock::now() + std::chrono::milliseconds(ms);
}
void clear_objects(Thread* me) {
    for (size_t k = 0; k < me->object_count; ++k) --me->objects[k]->awaited, me->objects[k].reset();
    me->object_count = 0;
}
// The calling thread's queued APCs, run in order on its own registers, then
// the wait's answer.
uint32_t deliver_apcs(rt::Context& c, uint32_t status) {
    if (status != kWaitIoCompletion) return status;
    for (Thread* me = t_self;;) {
        std::array<uint32_t, 4> apc;
        {
            const std::lock_guard lk(s().mu);
            if (me->apcs.empty()) return status;
            apc = me->apcs.front();
            me->apcs.pop_front();
        }
        call_guest(c, apc[0], {apc[1], apc[2], apc[3]});
    }
}

// ------------------------------------------------------------ the clock
// The clock's work at `now`: waits whose time is up, the quantum, then
// whoever is ready.
void process_time(Clock::time_point now) {
    for (size_t k = 0; k < s().waiting.size();) {
        Thread* t = s().waiting[k];
        if (t->deadline > now) {
            ++k;
            continue;
        }
        end_wait(t, kWaitTimeout);
        make_ready(t);
        if (t->pacing && t->ready) {  // first of its priority
            auto& q = s().ready[t->priority];
            q.erase(std::find(q.begin(), q.end(), t));
            q.push_front(t);
            s().prompt = t;
            if (s().current && t->priority >= s().current->priority) request_preempt();
        }
    }
    rescue_starved(now);
    if (Thread* cur = s().current; cur && now >= s().quantum_end) {
        decay(cur);
        if (const Thread* r = best_ready(); r && r->priority >= cur->priority) request_preempt();
        else s().quantum_end = now + kQuantum;
    }
    if (!s().current) dispatch();
}

// Virtual time: when preempt() next has work (see g_due).
void update_due() {
    Clock::time_point t = next_wait_end();
    if (s().current) t = std::min(t, s().quantum_end);
    g_due.store(t.time_since_epoch().count(), std::memory_order_relaxed);
}
// Virtual time, the processor idle: on to the next wait's end, doing the
// clock's work there, until a thread has the processor.
void idle_advance(Lock&) {
    if (s().idling) return;
    s().idling = true;
    while (!s().current) {
        const Clock::time_point next = next_wait_end();
        if (next == Clock::time_point::max()) rt::trap(0, "every guest thread waits with nothing to wake it (virtual time)");
        clock::advance_to(next);
        process_time(clock::now());
    }
    s().idling = false;
    update_due();
}

std::string what_threads_do() {
    std::string out;
    for (const auto& t : s().threads) {
        if (t->terminated) continue;
        std::string doing = t.get() == s().current ? "runs" : t->suspend ? "suspended" : t->ready ? "ready" : t->waiting ? "waits for" : "starts";
        for (size_t k = 0; t->waiting && k < t->object_count; ++k)
            doing += strf(" %s (state %d)", name_of(t->objects[k]->kind), int(t->objects[k]->state));
        if (t->waiting && t->key) doing += strf(" %08X", unsigned(t->key));
        else if (t->waiting && !t->object_count) doing += " a time";
        if (t->waiting && t->deadline != Clock::time_point::max())
            doing += strf(", %lld ms left",
                          static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(t->deadline - clock::now()).count()));
        out += strf("  thread %u (%08X), priority %d: %s\n", unsigned(t->id), unsigned(t->entry), t->priority, doing.c_str());
        // Where it is in the game. (One that waits stands still; the running one's stack is read as it goes.)
        char calls[1024];
        if (t->context) out.append(calls, describe_calls(calls, sizeof calls, *t->context, t->context->esp, t->stack_top));
    }
    return out;
}

// A game that has stopped drawing (a hang players can only describe as "it
// froze"): what each guest thread is doing, once for each time, in the log.
// Looked at each second, from the first frame on.
void watch_frames(Clock::time_point now, std::chrono::seconds most) {
    static uint64_t frames = 0;
    static Clock::time_point changed = now, looked = now;
    static bool said = false;
    if (now - looked < std::chrono::seconds(1)) return;
    const bool slept = now - looked > std::chrono::seconds(5);  // the computer did, or this thread was held up
    looked = now;
    if (const uint64_t shown = frames_shown(); shown != frames || !shown || slept) {
        if (said && shown != frames) std::fprintf(stderr, "qilin: the game draws again\n"), kept_report::end_freeze();
        if (shown != frames) said = false;
        frames = shown;
        changed = now;
        return;
    }
    if (said || now - changed < most) return;
    said = true;
    // (Kept as well: a player ends it by force, and without the launcher the log goes with it.)
    kept_report::begin_freeze();
    const auto say = [](std::string_view text) { std::fwrite(text.data(), 1, text.size(), stderr), kept_report::add(text); };
    say(strf("qilin: no frame for %d seconds. The game's threads:\n", int(most.count())));
    say(what_threads_do());
    char more[8192];
    size_t n = describe_run(more, sizeof more);
    n += describe_events(more + n, sizeof more - n);
    say({more, n});
}

void clock_thread() {
    name_thread("guest clock");
    run_on_time();
    Lock lk(s().mu);
    for (;;) {
        s().clock_until = s().still ? clock::now() + std::chrono::seconds(1) : next_clock_work();
        s().clock_cv.wait_until(lk, s().clock_until - std::chrono::duration_cast<Clock::duration>(clock::ahead()));
        s().clock_until = Clock::time_point::min();
        if (s().still) continue;
        const Clock::time_point now = clock::now();
        process_time(now);
        watch_frames(now, std::chrono::seconds(15));  // (sooner than players end it by force)
    }
}

// ------------------------------------------------------------ threads
// The object a handle names.
ObjectRef object_of(uint32_t h) {
    if (h == kCurrentThread) return t_self ? t_self->object : nullptr;
    const auto it = s().handles.find(h);
    return it == s().handles.end() ? nullptr : it->second;
}
ObjectRef object_of(uint32_t h, Kind kind) {
    ObjectRef o = object_of(h);
    return o && o->kind == kind ? o : nullptr;
}
uint32_t new_handle(ObjectRef o) {
    const uint32_t h = s().next_handle;
    s().next_handle += 4;
    s().handles.emplace(h, std::move(o));
    return h;
}

// The guest thread is over: its entry returned or unwound.
void finish(Thread* me, uint32_t code) {
    try {
        for (const auto hook : s().exit_hooks) hook(*me->context);
    } catch (const ThreadExit&) {
    }
    Lock lk(s().mu);
    me->terminated = true;
    s().over.push_back(me);
    me->exit_code = me->killed ? me->exit_code : code;
    me->apcs.clear();
    clear_objects(me);
    for (const ObjectRef& m : std::exchange(me->owned_mutexes, {})) {  // every level dropped
        m->state = 1;
        m->owner = nullptr;
        m->abandoned = true;
    }
    vm().release(me->stack, false);
    me->context = nullptr;
    me->object->state = 1;
    signalled_changed();
    me->running = false;
    if (s().current == me) dispatch();
    if (clock::is_virtual() && !s().current) idle_advance(lk);
    wake_clock();
}

// From its first turn to its end, on the calling host thread.
void run_thread(Thread* me) {
    t_self = me;
    rt::ResumableFrame* const under = std::exchange(rt::g_resumable, nullptr);  // (the functions of another thread)
    uint32_t code = 0;
    try {
        {
            Lock lk(s().mu);
            wait_for_turn(me, lk);
        }
        code = call_guest(*me->context, me->entry, {me->argument});
    } catch (const ThreadExit&) {
        code = me->exit_code;
    }
    finish(me, code);
    rt::g_resumable = under;
}

// The game makes a thread for each file it loads, over a hundred for a scene, and waits for it. A host thread made and
// switched to for each takes longer than most of the files, on a phone most of all. So:
// - one that the first thread waits for, and for nothing else, without an end, is run by the first's own host thread,
//   which has nothing to do until it is over (where its stack is large enough);
// - the others get the host thread of one that is over, if there is one.
// Which guest thread runs when stays the same: a host thread is looked for when the processor is given to it.
bool can_host(const Thread* waiting, const Thread* t) {
    return s().first_hosts && waiting->waiting && !waiting->alertable && !waiting->guest && !waiting->key && !waiting->suspend &&
           waiting->object_count == 1 && waiting->objects[0] == t->object && waiting->deadline == Clock::time_point::max();
}
void host_thread(Thread* t) {
    constexpr uint32_t kParked = 4;
    name_thread("guest thread");
    for (;;) {
        run_thread(t);
        Lock lk(s().mu);
        t->left = true;
        t_self = nullptr;
        if (s().parked == kParked) return;
        ++s().parked;
        s().parked_cv.wait(lk, [] { return !s().to_host.empty(); });
        t = s().to_host.front();
        s().to_host.pop_front();
    }
}
void find_host(Thread* t) {
    t->hosted = true;
    // (The first thread is never ended by another one, which would need its host thread.)
    if (Thread* const first = s().threads.front().get(); can_host(first, t)) {
        first->guest = t;
        first->cv.notify_one();
    } else if (s().parked) {
        --s().parked;
        s().to_host.push_back(t);
        s().parked_cv.notify_one();
    } else {
        start_host_thread([t] { host_thread(t); });
    }
}

}  // namespace

// ------------------------------------------------------------ the API
void init_main(rt::Context& c) {
    State& st = s();
    auto t = std::make_unique<Thread>();
    t->id = st.next_id++;
    t->running = t->hosted = true;
    t->context = &c;
    t->stack_top = ld32(c, c.fs_base + 4);
    st32(c, c.fs_base + 0x24, t->id);
    t->object = std::make_shared<Object>(Object{.kind = Kind::Thread, .thread = t.get()});
    t_self = t.get();
    st.main_host = std::this_thread::get_id();
    st.first_hosts = has_large_stack();
    st.mem = c.mem;
    st.mem_size = c.mem_size;
    st.current = t.get();
    st.quantum_end = clock::now() + kQuantum;
    st.threads.push_back(std::move(t));
    st.started = true;
    if (clock::is_virtual()) {
        rt::g_preempt.store(true);  // every preemption point counts (preempt())
        const std::lock_guard lk(st.mu);
        update_due();
    } else {
        needed_thread(clock_thread).detach();
    }
}
bool started() { return s().started; }
bool on_main_thread() {
    return !started() || (std::this_thread::get_id() == s().main_host && t_self == s().threads.front().get());
}

uint32_t create_event(bool manual_reset, bool set) {
    const std::lock_guard lk(s().mu);
    return new_handle(std::make_shared<Object>(Object{.kind = Kind::Event, .manual = manual_reset, .state = set ? 1 : 0}));
}
uint32_t create_mutex(bool owned) {
    Thread* me = self("a mutex made outside a guest thread");
    const std::lock_guard lk(s().mu);
    auto o = std::make_shared<Object>(Object{.kind = Kind::Mutex, .state = 1});
    if (owned) acquire(o, me);
    return new_handle(std::move(o));
}
uint32_t create_semaphore(int32_t count, int32_t maximum) {
    const std::lock_guard lk(s().mu);
    return new_handle(std::make_shared<Object>(Object{.kind = Kind::Semaphore, .state = count, .maximum = maximum}));
}

// Threads that are over and that no handle names any more. (The game makes one for each file: thousands in a long
// session, each with two kilobytes, and every new one looked through them all.)
static void forget_threads() {
    std::erase_if(s().over, [](Thread* t) {
        if (!t->left || t->object.use_count() != 1) return false;
        if (s().prompt == t) s().prompt = nullptr;
        std::erase_if(s().threads, [t](const auto& each) { return each.get() == t; });
        return true;
    });
}

uint32_t create_thread(rt::Context& c, uint32_t entry, uint32_t argument, uint32_t stack_bytes, bool suspended, uint32_t* id) {
    auto made = std::make_unique<Thread>();
    Thread* t = made.get();
    t->context = &t->own;
    t->own.mem = c.mem;
    t->own.mem_size = c.mem_size;
    t->entry = entry;
    t->argument = argument;
    t->suspend = suspended ? 1 : 0;
    t->object = std::make_shared<Object>(Object{.kind = Kind::Thread, .thread = t});
    uint32_t handle = 0;
    bool first = false;
    {
        const std::lock_guard lk(s().mu);
        t->id = s().next_id++;
        t->stack = init_thread_block(t->own, stack_bytes ? stack_bytes : 0x100000u, t->id);
        t->stack_top = ld32(t->own, t->own.fs_base + 4);
        handle = new_handle(t->object);
        forget_threads();
        first = s().entries.insert(entry).second;
        s().threads.push_back(std::move(made));
    }
    {
        const std::lock_guard lk(s().mu);
        if (!t->suspend) make_ready(t);
        wake_clock();
    }
    // (Once for each kind: the game starts thousands for its files.)
    if (first) std::printf("qilin_run: thread %u started (%08X)\n", unsigned(t->id), unsigned(entry));
    if (id) *id = t->id;
    return handle;
}

bool is_handle(uint32_t handle) {
    const std::lock_guard lk(s().mu);
    return object_of(handle) != nullptr;
}
bool duplicate(uint32_t handle, uint32_t* copy) {
    const std::lock_guard lk(s().mu);
    ObjectRef o = object_of(handle);
    if (!o) return false;
    *copy = new_handle(std::move(o));
    return true;
}
void name_object(uint32_t handle, const std::string& name) {
    const std::lock_guard lk(s().mu);
    s().names[name] = object_of(handle);
}
uint32_t open_named(const std::string& name) {
    const std::lock_guard lk(s().mu);
    const auto it = s().names.find(name);
    ObjectRef o = it == s().names.end() ? nullptr : it->second.lock();
    return o ? new_handle(std::move(o)) : 0;
}
bool close_handle(uint32_t handle) {
    const std::lock_guard lk(s().mu);
    return handle == kCurrentThread || s().handles.erase(handle) != 0;
}

bool set_event(uint32_t handle) {
    const std::lock_guard lk(s().mu);
    const ObjectRef o = object_of(handle, Kind::Event);
    if (!o) return false;
    o->state = 1;
    signalled_changed();
    return true;
}
bool reset_event(uint32_t handle) {
    const std::lock_guard lk(s().mu);
    const ObjectRef o = object_of(handle, Kind::Event);
    if (o) o->state = 0;
    return o != nullptr;
}
bool pulse_event(uint32_t handle) {
    const std::lock_guard lk(s().mu);
    const ObjectRef o = object_of(handle, Kind::Event);
    if (!o) return false;
    o->state = 1;
    signalled_changed();
    o->state = 0;
    return true;
}
// (The game takes one and lets it go again for each few bytes it reads of its
// archives: a third of a loading picture's reads were spent here.)
bool release_mutex(uint32_t handle) {
    const std::lock_guard lk(s().mu);
    const auto it = s().handles.find(handle);
    if (it == s().handles.end() || it->second->kind != Kind::Mutex || !t_self || it->second->owner != t_self) return false;
    Object& o = *it->second;
    if (++o.state > 0) {
        o.owner = nullptr;
        auto& owned = t_self->owned_mutexes;
        if (!owned.empty() && owned.back() == it->second) owned.pop_back();
        else std::erase(owned, it->second);
        if (o.awaited) signalled_changed();
    }
    return true;
}
bool release_semaphore(uint32_t handle, int32_t count, int32_t* previous) {
    const std::lock_guard lk(s().mu);
    const ObjectRef o = object_of(handle, Kind::Semaphore);
    if (!o || count <= 0 || count > o->maximum - o->state) return false;
    if (previous) *previous = o->state;
    o->state += count;
    signalled_changed();
    return true;
}

uint32_t wait(rt::Context& c, std::span<const uint32_t> handles, bool all, uint32_t ms, bool alertable) {
    Thread* me = self("a wait outside a guest thread");
    if (handles.empty() || handles.size() > kMaxWaitObjects) return kWaitFailed;
    uint32_t r = 0;
    {
        Lock lk(s().mu);
        if (handles.size() == 1 && handles[0] != kCurrentThread) {  // most often it is free: nothing to wait for
            const auto it = s().handles.find(handles[0]);
            if (it == s().handles.end()) return kWaitFailed;
            if (signalled(*it->second, me)) return acquire(it->second, me);
        }
        clear_objects(me);
        for (const uint32_t h : handles) {
            ObjectRef o = object_of(h);
            if (!o) {
                clear_objects(me);
                return kWaitFailed;
            }
            ++o->awaited;
            me->objects[me->object_count++] = std::move(o);
        }
        me->wait_all = all && handles.size() > 1;
        r = wait_locked(lk, end_of(ms), alertable);
        clear_objects(me);
    }
    return deliver_apcs(c, r);
}
uint32_t sleep(rt::Context& c, uint32_t ms, bool alertable) {
    Thread* me = self("a sleep outside a guest thread");
    uint32_t r = kWaitTimeout;
    if (!ms && !alertable) {
        yield();
        return 0;
    }
    {
        Lock lk(s().mu);
        clear_objects(me);
        r = wait_locked(lk, end_of(ms), alertable);
    }
    return deliver_apcs(c, r) == kWaitIoCompletion ? kWaitIoCompletion : 0;
}
void sleep_until(Clock::time_point t) {
    if (!t_self) {
        std::this_thread::sleep_until(t - std::chrono::duration_cast<Clock::duration>(clock::ahead()));
        return;
    }
    Lock lk(s().mu);
    clear_objects(t_self);
    wait_locked(lk, t, false);
}
// Any other ready thread goes first, one of a lower priority too: on the
// computers of the time with more than one processor it ran beside this one,
// and a loop of Sleep(0) for its work ended. The caller, still ready, has the
// processor back within a millisecond (run()) from a lower one.
void yield() {
    Thread* me = self("a yield outside a guest thread");
    Lock lk(s().mu);
    Thread* r = best_ready();
    if (!r) {
        if (clock::is_virtual()) clock::spend(clock::kPollCost);
        return;
    }
    me->running = false;
    s().current = nullptr;
    enqueue(me);
    run(r);
    if (clock::is_virtual()) update_due();
    wake_clock();
    wait_for_turn(me, lk);
}

bool others_ready() {
    const std::lock_guard lk(s().mu);
    return best_ready() != nullptr;
}
// (Without the lock: handles and what they name change on guest threads alone, one of which runs at a time.)
bool would_get(uint32_t handle) {
    const auto it = s().handles.find(handle);
    return it != s().handles.end() && t_self && signalled(*it->second, t_self);
}
void leap(std::chrono::nanoseconds d) {
    if (clock::is_virtual()) return;
    {
        const std::lock_guard lk(s().mu);
        clock::leap(d);
        process_time(clock::now());
    }
    s().clock_cv.notify_one();
}

bool wait_on(uint32_t key, uint32_t ms) {
    Thread* me = self("a wait outside a guest thread");
    Lock lk(s().mu);
    clear_objects(me);
    me->key = key;
    const uint32_t r = wait_locked(lk, end_of(ms), false);
    me->key = 0;
    return r == kWaitObject0;
}
void wake(uint32_t key, bool all) {
    const std::lock_guard lk(s().mu);
    for (size_t k = 0; k < s().waiting.size();) {
        Thread* t = s().waiting[k];
        if (t->key != key || !key) {
            ++k;
            continue;
        }
        end_wait(t, kWaitObject0);
        boost(t);
        make_ready(t);
        if (!all) break;
    }
    wake_clock();
}

bool queue_apc(uint32_t thread_handle, uint32_t routine, uint32_t a1, uint32_t a2, uint32_t a3) {
    const std::lock_guard lk(s().mu);
    const ObjectRef o = object_of(thread_handle, Kind::Thread);
    if (!o || o->thread->terminated) return false;
    Thread* t = o->thread;
    t->apcs.push_back({routine, a1, a2, a3});
    if (t->waiting && t->alertable) {
        end_wait(t, kWaitIoCompletion);
        make_ready(t);
        wake_clock();
    }
    return true;
}

uint32_t current_id() { return t_self ? t_self->id : 0; }

int32_t suspend_thread(uint32_t handle) {
    Lock lk(s().mu);
    const ObjectRef o = object_of(handle, Kind::Thread);
    if (!o || o->thread->terminated) return -1;
    Thread* t = o->thread;
    const int32_t before = t->suspend++;
    if (t->ready) {
        std::erase(s().ready[t->priority], t);
        t->ready = false;
    }
    if (t == t_self) switch_out(t, lk);
    return before;
}
int32_t resume_thread(uint32_t handle) {
    const std::lock_guard lk(s().mu);
    const ObjectRef o = object_of(handle, Kind::Thread);
    if (!o || o->thread->terminated) return -1;
    Thread* t = o->thread;
    const int32_t before = t->suspend;
    if (before && !--t->suspend) {
        if (t->waiting) signalled_changed();
        else make_ready(t), wake_clock();
    }
    return before;
}
bool set_priority(uint32_t handle, int32_t priority) {
    const std::lock_guard lk(s().mu);
    const ObjectRef o = object_of(handle, Kind::Thread);
    if (!o || priority < -15 || priority > 15) return false;
    Thread* t = o->thread;
    const int base = priority <= -15 ? 1 : priority >= 15 ? 15 : std::clamp(kNormal + priority, 1, 15);
    if (t->ready) std::erase(s().ready[t->priority], t);
    t->base = t->priority = base;
    if (t->ready) s().ready[base].push_back(t);
    const Thread* r = best_ready();
    if (r && s().current && r->priority > s().current->priority) request_preempt();
    return true;
}
int32_t priority(uint32_t handle) {
    const std::lock_guard lk(s().mu);
    const ObjectRef o = object_of(handle, Kind::Thread);
    if (!o) return 0x7FFFFFFF;
    const int base = o->thread->base;
    return base <= 1 ? -15 : base >= 15 ? 15 : base - kNormal;
}
bool exit_code(uint32_t handle, uint32_t* code) {
    const std::lock_guard lk(s().mu);
    const ObjectRef o = object_of(handle, Kind::Thread);
    if (!o) return false;
    *code = o->thread->terminated ? o->thread->exit_code : kStillActive;
    return true;
}
bool terminate_thread(uint32_t handle, uint32_t code) {
    const std::lock_guard lk(s().mu);
    const ObjectRef o = object_of(handle, Kind::Thread);
    if (!o) return false;
    Thread* t = o->thread;
    if (t->terminated) return true;
    if (t == s().threads.front().get()) rt::trap(0, "TerminateThread on the game's first thread");
    t->killed = true;
    t->exit_code = code;
    if (t == t_self) throw ThreadExit{};
    if (t->waiting) end_wait(t, kWaitFailed);
    make_ready(t);  // its host stack unwinds at its next turn
    wake_clock();
    return true;
}
void exit_thread(uint32_t code) {
    Thread* me = self("ExitThread outside a guest thread");
    if (me == s().threads.front().get()) rt::trap(0, "ExitThread on the game's first thread");
    me->exit_code = code;
    throw ThreadExit{};
}
void at_thread_exit(void (*hook)(rt::Context&)) { s().exit_hooks.push_back(hook); }

// From the bottom: 64 KB never committed (a stack overflow is a fault, named
// by its address), the stack, and the block in the last page.
uint32_t init_thread_block(rt::Context& c, uint32_t stack_bytes, uint32_t id) {
    constexpr uint32_t kGuard = 0x10000, kBlock = VirtualMemory::kPage;
    const uint64_t stack = std::max<uint64_t>((uint64_t(stack_bytes) + 0xFFF) & ~uint64_t(0xFFF), 0x10000);
    const uint64_t total = kGuard + stack + kBlock;
    const uint32_t base = total < 0x40000000u ? vm().reserve(0, uint32_t(total), 4, false) : 0;
    if (!base || !vm().commit(base + kGuard, uint32_t(stack) + kBlock, 4)) rt::trap(0, "no room in the address space for a thread's stack");
    const uint32_t top = base + kGuard + uint32_t(stack);
    c.fs_base = top;
    c.esp = top - 16;
    c.fpcw = 0x027F;  // (Windows' for a new thread: 53-bit precision, exceptions masked)
    c.ftop = c.ftag = c.fpsw = 0;
    st32(c, top + 0x00, 0xFFFFFFFFu);  // the end of the exception chain
    st32(c, top + 0x04, top);
    st32(c, top + 0x08, base + kGuard);
    st32(c, top + 0x18, top);
    st32(c, top + 0x20, 4);  // the process's number, any but 0
    st32(c, top + 0x24, id);
    return base;
}

void run_soon(void (*work)()) {
    const std::lock_guard lk(s().mu);
    s().soon.push_back(work);
    request_preempt();
}

// Under virtual time this is the plain wait: time moves only as the guest
// does, so there's no late wake-up to correct.
void pace_until(Clock::time_point t) {
    Thread* me = t_self;
    if (!me || clock::is_virtual()) return sleep_until(t);
    {
        const std::lock_guard lk(s().mu);
        me->pacing = true;
    }
    sleep_until(t);
    const std::lock_guard lk(s().mu);
    me->pacing = false;
    if (s().prompt == me) s().prompt = nullptr;
}

void stand_still(bool still) {
    {
        const std::lock_guard lk(s().mu);
        if (still == s().still) return;
        s().still = still;
        if (still) {
            s().still_at = clock::now();
            return;
        }
        clock::take_back(clock::now() - s().still_at);
    }
    s().clock_cv.notify_one();
}

bool all_wait() {
    const Lock lk(s().mu, std::try_to_lock);
    return lk && !s().current;
}

size_t describe_threads(char* out, size_t size) {
    const Lock lk(s().mu, std::try_to_lock);
    const std::string text = lk ? what_threads_do() : std::string("  (the scheduler is busy)\n");
    const size_t n = std::min(size, text.size());
    std::memcpy(out, text.data(), n);
    return n;
}

}  // namespace qilin::host::sched

// The preemption point lifted code reaches at its backward branches (and
// QILIN_TICK's callers): a higher-priority thread goes first, or one of the
// same priority when the quantum is over.
namespace qilin::rt {
using namespace qilin::host::sched;
void preempt() {
    Thread* me = t_self;
    if (!me) return;
    const bool virt = host::clock::is_virtual();
    if (virt) {  // a little work done; on only when something is due
        host::clock::spend(host::clock::kPollCost);
        if (!g_switch.load(std::memory_order_relaxed) &&
            host::clock::now().time_since_epoch().count() < g_due.load(std::memory_order_relaxed))
            return;
    }
    State& S = s();
    Lock lk(S.mu);
    if (virt) {
        g_switch.store(false, std::memory_order_relaxed);
        process_time(host::clock::now());
        update_due();
    } else {
        g_preempt.store(false);
    }
    if (!S.soon.empty())
        for (const auto work : std::exchange(S.soon, {})) work();
    const bool over = host::clock::now() >= S.quantum_end;
    if (over) decay(me);
    Thread* r = best_ready();
    if (!r || S.current != me) return;
    if (r->priority < me->priority || (r->priority == me->priority && !over && r != S.prompt)) return;
    me->running = false;
    S.current = nullptr;
    enqueue(me);
    dispatch();
    wake_clock();
    wait_for_turn(me, lk);
}
}  // namespace qilin::rt
