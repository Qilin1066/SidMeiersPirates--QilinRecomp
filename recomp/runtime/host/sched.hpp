// Windows threads and what they wait on. One guest thread runs at a time, as
// on the single processor this game was written for: the highest-priority
// ready one, preempted when its quantum ends with another of its priority
// ready, or at once by a higher one. Each guest thread has a host thread and
// its own registers; the one that holds the processor runs, the others
// block. (One the first thread waits for may run on the first's host thread.) So lifted code needs no atomics, and a run under virtual time takes
// the same course every time. Switches happen where lifted code ticks (its
// backward branches, QILIN_TICK), in waits and when a thread gives way.
//
// The sisters' scheduler (GBTGhoulies' sched.cpp) with Windows' objects in
// place of the Xbox kernel's: they live here, by handle, not in guest memory.
#pragma once

#include <chrono>
#include <cstdint>
#include <span>
#include <string>

#include "guest.hpp"

namespace qilin::host::sched {

using Clock = std::chrono::steady_clock;

// What a wait ends with.
inline constexpr uint32_t kWaitObject0 = 0, kWaitAbandoned0 = 0x80, kWaitIoCompletion = 0xC0, kWaitTimeout = 0x102,
                          kWaitFailed = 0xFFFFFFFFu, kInfinite = 0xFFFFFFFFu;

// The main thread: the host thread that calls this, already holding the
// processor. Starts the clock. `c` has its stack and TIB (init_thread_block).
void init_main(rt::Context& c);
bool started();
// The game's first thread, on the host thread the runtime started on (SDL's events go there), which at times runs
// others as well.
bool on_main_thread();

// ---- Objects, by handle. Handles are multiples of 4 from 0x10000; files and
// whatever else winhost hands out should stay below that. Create functions
// return the handle; all are called on the running guest thread.
uint32_t create_event(bool manual_reset, bool set);
uint32_t create_mutex(bool owned);
uint32_t create_semaphore(int32_t count, int32_t maximum);
// A thread: its stack (0: 1 MB), entry point with one argument (__stdcall, as
// CreateThread's and _beginthreadex's), suspended or not. *id gets its
// number. Started, it runs when its turn comes.
uint32_t create_thread(rt::Context& c, uint32_t entry, uint32_t argument, uint32_t stack_bytes, bool suspended, uint32_t* id);
bool is_handle(uint32_t handle);
bool duplicate(uint32_t handle, uint32_t* copy);
bool close_handle(uint32_t handle);  // false: not one of these

bool set_event(uint32_t handle);     // false: not an event
bool reset_event(uint32_t handle);
bool pulse_event(uint32_t handle);
bool release_mutex(uint32_t handle);  // false: not one, or not the caller's
bool release_semaphore(uint32_t handle, int32_t count, int32_t* previous);

// The calling guest thread waits for one or all of the objects, at most
// `ms` (kInfinite: for ever); kWaitFailed if one isn't an object.
// Alertable: a queued APC ends it (kWaitIoCompletion) once it has run.
uint32_t wait(rt::Context& c, std::span<const uint32_t> handles, bool all, uint32_t ms, bool alertable = false);
uint32_t sleep(rt::Context& c, uint32_t ms, bool alertable = false);  // Sleep(0) gives way
void sleep_until(Clock::time_point t);
void yield();
// Another of the game's threads has something to do and waits for the processor.
bool others_ready();
// Whether the calling guest thread would have the object at once (WaitForSingleObject(handle, 0), taking nothing).
bool would_get(uint32_t handle);
// The clock moved on, and the waits that are over by then ended: for a time in which nothing happens. Not in virtual time.
void leap(std::chrono::nanoseconds d);
// Ends as soon as `wake` is called for the same key, or at the deadline: for
// critical sections (the section's address) and a message queue (the window
// thread's number), which have no handle. True: woken.
bool wait_on(uint32_t key, uint32_t ms);
void wake(uint32_t key, bool all);

// An APC for a thread (QueueUserAPC, a file's completion routine): run in its
// next alertable wait as routine(a1, a2, a3).
bool queue_apc(uint32_t thread_handle, uint32_t routine, uint32_t a1, uint32_t a2, uint32_t a3);

// ---- Threads.
inline constexpr uint32_t kCurrentThread = 0xFFFFFFFEu, kCurrentProcess = 0xFFFFFFFFu;  // the pseudo handles
uint32_t current_id();
int32_t suspend_thread(uint32_t handle);  // the count before, -1: not a thread
int32_t resume_thread(uint32_t handle);
bool set_priority(uint32_t handle, int32_t priority);  // THREAD_PRIORITY_*: -15, -2 … 2, 15
int32_t priority(uint32_t handle);                     // 0x7FFFFFFF: not a thread
bool exit_code(uint32_t handle, uint32_t* code);       // 259 while it runs
bool terminate_thread(uint32_t handle, uint32_t code);
[[noreturn]] void exit_thread(uint32_t code);          // the calling one; its native frames unwind
// Called on a thread as it ends, before it is signalled (the C runtime's
// per-thread data, DllMain's THREAD_DETACH).
void at_thread_exit(void (*hook)(rt::Context&));

// A thread's block (TIB) at fs:[0]: the exception chain, the stack's bounds,
// the thread's number (+0x24), its own address (+0x18), the TLS pointer
// (+0x2C), its last error (+0x34) and the 64 TLS slots (+0xE10), as Windows
// lays them out. Returns its address and sets esp, fs_base and the x87.
uint32_t init_thread_block(rt::Context& c, uint32_t stack_bytes, uint32_t id);

// An object's name, as long as any handle to it is open; a further handle to the one of a name, or 0.
void name_object(uint32_t handle, const std::string& name);
uint32_t open_named(const std::string& name);

// `work` run on a guest thread at its next preemption point: how a host
// thread's result gets into guest memory in order with what the game reads
// there. Under the scheduler's lock: it may not call the scheduler.
// What a host thread wakes a waiting guest thread with is set_event.
void run_soon(void (*work)());

// Waits on the host until `t`, holding the processor, to within a few
// microseconds (precise_wait.cpp).
void precise_wait_until(Clock::time_point t);
// Gives up the processor until `t`, then takes it from a thread of the same
// priority at once: a frame's wait.
void pace_until(Clock::time_point t);
// The player's menu is open, or the system holds the game: no wait ends, no
// thread gets the processor by time and no frame is missed until it goes on,
// with the clock where it stopped. From the guest thread that has the
// processor, which keeps it meanwhile.
void stand_still(bool still);

// How long before its time a wait stops sleeping and looks at the clock: from
// the last, which ended `late` (precise_wait.cpp).
std::chrono::microseconds next_spin(std::chrono::microseconds was, std::chrono::microseconds late, std::chrono::microseconds least);
void spare_processor(bool spare);  // short looks rather than punctual ones
void run_above_background();       // the process (or its main thread) above other programs' work
void run_on_time();                // the calling thread: the clock's

// A game that has stopped (every thread and what it waits for), as text.
size_t describe_threads(char* out, size_t size);
// None of the game's threads runs: each waits for another, an event or the time. From any thread.
bool all_wait();

}  // namespace qilin::host::sched
