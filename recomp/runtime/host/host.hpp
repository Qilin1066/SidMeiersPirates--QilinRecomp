// The runtime's host side: guest memory, the registry of native
// implementations of everything the game imports (Windows' libraries, the C
// runtime's DLLs, Miles, Direct3D's objects), and helpers for writing them.
//
// The game is a Windows program: it reaches other modules only through the
// addresses its import tables hold, and objects' virtual tables. Every native
// function therefore has an address of its own in a range no guest memory
// uses (kNativeLo..kNativeHi). The loader writes these into the import
// tables; lifted code calls them as it calls any address, its dispatcher
// doesn't know them (rt::call_unlifted), and the registered function runs.
// There is no fallback: an import nobody registered has an address too, and
// calling it stops the game with a report naming the module and the function.
//
// The same interface as the sisters' (GBTGhoulies, SimpsonsRoadRage): a
// native is `void fn(rt::Context& c)`, reads its arguments with arg(c, i) and
// ends with ret(c, value, argument bytes), or ret(c, value, 0) for __cdecl.
#pragma once

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <initializer_list>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "guest.hpp"

namespace qilin::host {

// ---- Guest memory: a Windows process's address space, flat at Context::mem.
// Nothing below 64 KB is ever mapped, so a null pointer stops the game with
// its address; the program is at its own base (0x400000), other lifted
// modules at theirs (game.hpp); the rest up to 2 GB is the game's to
// allocate. Above that only the natives' addresses are given out, and no
// memory is ever behind them.
inline constexpr uint32_t kUserLo = 0x00010000u, kUserHi = 0x7FFF0000u;
// Where files are mapped (map_guest_file); nothing else is ever there.
inline constexpr uint32_t kViewsLo = 0x30000000u, kViewsHi = 0x70000000u;
inline constexpr uint32_t kNativeLo = 0xF0000000u, kNativeHi = 0xF1000000u;
inline constexpr uint32_t kReturnSentinel = 0xFFFFFFF0u;  // return address of the outermost call

// ---- Natives.
using HleFn = void (*)(rt::Context&);

// A native at an address in the program (a function the lift leaves to the
// runtime: game.hpp's kNative).
void register_hle(uint32_t guest_addr, const char* name, HleFn fn);
size_t hle_count();

// An import, by its module and name ("kernel32.dll", "CreateFileA"; the name
// as the import table has it, decorations included: "_BinkOpen@8") or its
// ordinal. Modules compare without regard to case, and ".dll" may be left
// out. Before the program is loaded (load_imports). The names must outlive
// the registry (string literals).
void register_import(const char* module, const char* name, HleFn fn);
void register_import(const char* module, uint32_t ordinal, HleFn fn);
// An imported variable (msvcr71's _acmdln, _adjust_fdiv): `bytes` of guest
// memory, zeroed, which `init` (may be null) fills in when the program is
// loaded. Its address is what the import table then holds.
using DataInit = void (*)(rt::Context& c, uint32_t address);
void register_import_data(const char* module, const char* name, uint32_t bytes, DataInit init);

// The guest address of an import: a lifted module's export, a registered
// function or variable, or 0 when there is none (what GetProcAddress
// answers). Ordinals as "#8".
uint32_t import_address(std::string_view module, std::string_view name);
// The same for a loader's table: one that nobody provides gets an address
// that stops the game, named, when it is called.
uint32_t import_slot(std::string_view module, std::string_view name);
// A lifted module's export that a native stands before, for the tables of the modules that take it: the native finds
// the export itself with import_address. Before the program is loaded; not used under virtual time.
void register_wrap(const char* module, const char* name, HleFn fn);
// Whether any function of that module is registered or it is a lifted one.
bool module_known(std::string_view module);

// A native with a guest address, for what the game calls through a pointer
// the runtime hands it: a COM object's methods, a callback, a window
// procedure. The same function and name always give the same address. Any
// time, from any thread. `name` must outlive the registry.
uint32_t native_callback(const char* name, HleFn fn);
// The same with a word of the caller's own (an index, a pointer's number),
// which the function reads with native_tag while it runs.
uint32_t native_callback(const char* name, HleFn fn, uint32_t tag);
uint32_t native_tag();
// A virtual table in guest memory of natives made so, at most 256 of them
// (each an IUnknown's Release, a device's Present ...).
struct NativeMethod {
    const char* name;
    HleFn fn;
};
uint32_t native_vtable(rt::Context& c, const NativeMethod* methods, size_t count);

// stdcall, cdecl: argument i (from 0) is at [esp + 4 + 4i]. A thiscall's
// `this` is c.ecx, and its arguments start at 0. Returning pops the return
// address into ret_to and the callee's arguments, as `ret n` does (cdecl: 0).
uint32_t arg(const rt::Context& c, int i);
float arg_float(const rt::Context& c, int i);
double arg_double(const rt::Context& c, int i);  // at argument i and i + 1
void ret(rt::Context& c, uint32_t eax, uint32_t arg_bytes);
void ret64(rt::Context& c, uint64_t edx_eax, uint32_t arg_bytes);
// A floating-point result, pushed on the x87 stack (ST(0)), and the x87
// operands of the compiler's helpers (_CIpow, _ftol), popped from it.
void ret_float(rt::Context& c, double st0, uint32_t arg_bytes);
double pop_st0(rt::Context& c);

// Calls a guest function from the runtime, on the calling guest thread: a
// window procedure, qsort's comparison, an atexit function, a thread's entry,
// an enumeration's callback. Any convention: esp is put back afterwards.
// Returns eax; edx and ST(0) are in the context. The guest's other registers
// are as the callee leaves them (ebx, esi, edi, ebp kept, as any function).
uint32_t call_guest(rt::Context& c, uint32_t fn, std::initializer_list<uint32_t> args);
uint32_t call_guest_this(rt::Context& c, uint32_t fn, uint32_t ecx, std::initializer_list<uint32_t> args);

// Guest memory from native code: bounds are the address space's, and an
// unmapped page stops the game as it does in lifted code.
inline rt::Mem mem(const rt::Context& c) { return rt::Mem{c.mem, c.mem_size}; }
inline uint32_t ld32(const rt::Context& c, uint32_t a) { return rt::ld32(mem(c), a, 0); }
inline uint16_t ld16(const rt::Context& c, uint32_t a) { return rt::ld16(mem(c), a, 0); }
inline uint8_t ld8(const rt::Context& c, uint32_t a) { return rt::ld8(mem(c), a, 0); }
inline void st32(rt::Context& c, uint32_t a, uint32_t v) { rt::st32(mem(c), a, v, 0); }
inline void st16(rt::Context& c, uint32_t a, uint16_t v) { rt::st16(mem(c), a, v, 0); }
inline void st8(rt::Context& c, uint32_t a, uint8_t v) { rt::st8(mem(c), a, v, 0); }
std::string guest_string(const rt::Context& c, uint32_t a);      // to its NUL; "" for 0
std::u16string guest_wide(const rt::Context& c, uint32_t a);

// ---- Guest virtual memory (VirtualAlloc and the runtime's own guest
// objects): 4 KB pages, reservations on 64 KB boundaries, pages committed
// inside a reservation, committed pages zeroed.
class VirtualMemory {
public:
    static constexpr uint32_t kPage = 0x1000, kGranularity = 0x10000;
    static constexpr uint32_t kMemCommit = 0x1000, kMemReserve = 0x2000, kMemFree = 0x10000, kMemPrivate = 0x20000;
    struct Info {
        uint32_t base, allocation_base, allocation_protect, size, state, protect, type;
    };
    // lo, hi: 64 KB aligned. host_backed: the range's host pages are made
    // accessible on commit and given back on decommit and release
    // (commit_guest_pages, free_guest_pages).
    void init(uint8_t* ram, uint32_t lo, uint32_t hi, bool host_backed = false);
    // Reserves `size` bytes (rounded up to pages) at `base` (rounded down to
    // 64 KB, the reservation still covering every page of base..base+size),
    // or anywhere free if base is 0, lowest first or highest first, at
    // `align`. Returns the base, or 0 if that range isn't free (nothing is
    // changed then; a size of 0 or an alignment not a power of two is refused).
    uint32_t reserve(uint32_t base, uint32_t size, uint32_t protect, bool top_down, uint32_t align = kGranularity,
                     uint32_t lowest = 0, uint32_t highest = 0xFFFFFFFFu);
    bool commit(uint32_t base, uint32_t size, uint32_t protect);  // pages of one reservation
    bool decommit(uint32_t base, uint32_t size);
    // A whole reservation, by its base. keep: its pages stay the process's for a while (free_guest_pages).
    bool release(uint32_t base, bool keep = true);
    std::optional<Info> query(uint32_t addr) const;      // nullopt outside the managed range
    bool committed(uint32_t addr) const {                // query's state is kMemCommit, without the search
        const uint32_t page = addr / kPage;
        return page / 64 < committed_pages_.size() && (committed_pages_[page / 64] >> page % 64 & 1);
    }
    uint32_t region_size(uint32_t base) const;           // a reservation's size, 0 if base isn't one
    uint32_t lo() const { return lo_; }
    uint32_t hi() const { return hi_; }
    uint64_t committed_bytes() const { return committed_; }
    uint64_t reserved_bytes() const { return reserved_; }

private:
    struct Region {
        uint32_t size, protect;
        std::vector<uint32_t> page_protect;  // 0: reserved only
    };
    uint8_t* ram_ = nullptr;
    uint32_t lo_ = 0, hi_ = 0;
    bool host_backed_ = false;
    std::map<uint32_t, Region> regions_;
    std::map<uint32_t, uint32_t> used_;  // where reservations are, those that touch joined: start to end
    uint64_t reserved_ = 0, committed_ = 0;
    std::vector<uint64_t> committed_pages_;  // a bit for each page of the address space
    const std::pair<const uint32_t, Region>* find(uint32_t addr) const;
    void mark(uint64_t from, uint64_t to, bool committed);
};
// The game's address space. Only a guest thread holding the processor (or
// the start-up) may change it: the scheduler runs one at a time.
VirtualMemory& vm();
// Committed, zeroed guest memory of the runtime's own (a vtable, a thread's
// block), never given back: small pieces share pages. Stops when there's no room.
uint32_t guest_alloc(uint32_t bytes, uint32_t align = 16);

// ---- The address space on the host (guest_ram.cpp): 4 GB reserved, whose
// base is returned (the guest's address 0), nothing accessible until
// committed. Null with the reason in *error.
uint8_t* map_guest_ram(std::string* error);
// A file's `size` bytes from `offset` (a multiple of 64 KB), read-only, as
// the host's own mapping: read from the disk as they're touched, and no
// memory of the process's. Returns its address, or 0 if the host can't.
uint32_t map_guest_file(std::FILE* f, uint64_t offset, uint32_t size);
bool unmap_guest_file(uint32_t at);  // false: nothing is mapped there
bool guest_page_new(uint32_t at);  // not the process's yet: zeros once committed
void commit_guest_pages(uint32_t at, uint32_t size);
void free_guest_pages(uint32_t at, uint32_t size, bool keep = true);
// The host pages wholly inside [at, at + size) made read-only: a write there
// then stops the runtime, naming the address. False with the reason in *error.
bool protect_guest_pages(uint32_t at, uint32_t size, std::string* error);
// Whether the whole range is committed: for a fault handler too (no locks).
bool guest_readable(uint32_t at, uint32_t size);
// Writes the guest's committed memory to a file: {address, size, bytes} runs.
bool write_guest_memory(std::FILE* f);

// ---- Modules: the program and the lifted libraries, as the loader put them
// into guest memory. The first is the program.
struct Module {
    std::string name;      // "Pirates!.exe", "binkw32.dll"
    std::string path;      // as GetModuleFileNameA gives it; set by winhost
    uint32_t base = 0, size = 0, entry = 0;
    struct Export {
        std::string name;
        uint32_t ordinal, address;
    };
    std::vector<Export> exports;
    struct Section {
        std::string name;
        uint32_t lo, hi;
        bool code, writable;
    };
    std::vector<Section> sections;
};
const std::vector<Module>& modules();
const Module* module_named(std::string_view name);  // without regard to case or ".dll"; "" is the program
void add_module(Module m);                          // the loader's (load.cpp)

// ---- Reports.
std::string describe(uint32_t guest_addr);      // "kernel32.dll CreateFileA", "Pirates!.exe .text code at 004D1234"
rt::Context* current_context();
void set_current(rt::Context* c);               // the context trap() reports registers from
// What a stop with an error (rt::trap) still does before the process ends:
// files finished, the reason shown where nobody sees the log.
void at_stop(void (*action)(const char* why));
void run_at_stop(const char* why);  // does it, once
// The lifted function a host code address is in (its guest address, 0: none)
// and how far into it: run.cpp's, which has the generated table.
inline uint32_t (*g_lifted_function_at)(uintptr_t pc, uintptr_t* offset) = nullptr;
// Where a fault at `pc` was: the program's own offset, the game's function and
// the guest's registers. No allocation, no formatting: a signal handler's.
size_t describe_fault(char* out, size_t size, uintptr_t pc);
#if !defined(_WIN32)
uintptr_t fault_pc(const void* ucontext);
#endif
void announce_build(const char* title);  // the build's line on stdout and stderr, first of all (build_line.hpp)
void report_crashes();                   // a crash in native code said on stderr
void guard_thread_stack();
// The game has ended in order, its files written: from here on a fault in a
// driver's tear-down isn't a crash, and `watch`, one that hangs for 30 s is
// ended, with this exit code.
void begin_leaving(int exit_code, bool watch);
// The process gone now, with none of its libraries' ends run: once all is written. (On Windows an ordinary end stops the
// other threads first and then has each library end, and a graphics driver or an overlay can wait there for ever for a
// lock one of them held.)
[[noreturn]] void end_at_once(int exit_code);
// The game was asked to end, and no window is left to ask again: if it hasn't begun to leave after `limit` and `stands`
// (every one of its threads waits), or after three times that, `before` is called and the process ends. Both are called
// on a thread of the host's.
void expect_end(std::chrono::milliseconds limit, bool (*stands)(), void (*before)());
void leaving_at(const char* stage);  // what is being waited for from here on, for that report; kept by address
bool claim_report();
double thread_cpu_ms();
// The memory this process has in use, in bytes, its own alone; 0 where the system isn't asked.
uint64_t process_memory();

// ---- Frames and the time they take, for --frames, the scripts and the
// watch over a game that stops drawing. Present calls frame_shown().
uint64_t frames_shown();
void frame_shown();
// The host's housekeeping while the game waits without presenting, at most
// every 16 ms: what each library added (the window's events, the sound's mix).
void idle(rt::Context& c);
void add_idle_hook(void (*hook)(rt::Context&));

}  // namespace qilin::host
