// The game's address space: 4 GB of the host's, reserved and inaccessible,
// whose start is the guest's address 0. Pages become memory as the loader,
// the runtime or the game commits them (VirtualMemory, host.cpp); the rest,
// with everything below 64 KB and above 2 GB, never does.
//
// Lifted code adds a register and a displacement (below rt::kDispMax either
// way) in 64 bits, and where the x86's 32-bit sum would wrap to the bottom or
// the top of memory, the host's lands just past the 4 GB or just before them.
// Both are reserved too, and inaccessible as the first 64 KB and the last
// 2 GB are: all are faults.
//
// Lifted code doesn't check its accesses (unless built with
// QILIN_CHECKED_MEMORY): every guest address is inside the reservation, and
// what isn't committed there faults. The fault handler here turns such a
// fault into the runtime's stop, naming the guest address, as a checked
// access would; a fault anywhere else goes on to whatever handled it before.
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <memory>
#include <string>
#include <string_view>

#include "build_line.hpp"
#include "fatal.hpp"
#include "host.hpp"
#include "kept_report.hpp"
#include "short_memory.hpp"
#include "spare_memory.hpp"
#include "trouble.hpp"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <io.h>
#include <psapi.h>
#else
#include <csignal>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <unistd.h>
#endif
#if defined(__APPLE__)
#include <mach-o/ldsyms.h>
#endif

// Where the program's image begins, for a code address as an offset in it.
#if defined(_WIN32)
extern "C" IMAGE_DOS_HEADER __ImageBase;
#elif !defined(__APPLE__)
extern "C" __attribute__((weak, visibility("hidden"))) const char __ehdr_start[];
#endif

namespace qilin::host {
namespace {

// The computer has no memory left for the game's: a stop like the others,
// with the build and a save being written kept (an abort said and kept neither).
[[noreturn]] void commit_failed(size_t bytes, const std::string& why) {
    qilin::finish_log();
    qilin::say_build_line(stderr);
    std::fprintf(stderr, "qilin: stopped: the computer has no %zu KB of memory left for the game (%s): close other programs\n", bytes >> 10, why.c_str());
    const std::string_view report = trouble_report();
    std::fwrite(report.data(), 1, report.size(), stderr);
    run_at_stop("the computer has no memory left for the game");  // (before the stop is shown, which waits for the player)
    qilin::report_fatal("The computer has no memory left for the game.");  // shown on iPadOS (fatal.hpp)
    std::_Exit(3);
}

constexpr uint64_t k4G = uint64_t(1) << 32;
// Room past the 4 GB, and before them, for every access a register plus a displacement below
// rt::kDispMax can make there, 16 bytes wide at most: a whole number of host
// pages on every host (4, 16 or 64 KB).
constexpr uint64_t kWrap = 0x10000;
static_assert(rt::kDispMax + 16 <= kWrap, "the reservation must cover register + displacement past 4 GB and below 0");
constexpr uint64_t kReservation = kWrap + k4G + kWrap;  // (the guest's address 0 is kWrap into it)

#if defined(_WIN32)
// A file can be mapped only where the address space is a placeholder, which
// memory can't be committed in: the files' part (kViewsLo) stays one. Windows
// has had them since 10 1803; before, files are copied (win32_files.cpp).
struct Placeholders {
    using Alloc = void*(WINAPI*)(HANDLE, void*, SIZE_T, ULONG, ULONG, void*, ULONG);
    using MapView = void*(WINAPI*)(HANDLE, HANDLE, void*, ULONG64, SIZE_T, ULONG, ULONG, void*, ULONG);
    using Unmap = BOOL(WINAPI*)(HANDLE, void*, ULONG);
    static constexpr DWORD kPlaceholder = 0x40000, kReplace = 0x4000, kPreserve = 2, kCoalesce = 1;
    Alloc alloc = nullptr;
    MapView map_view = nullptr;
    Unmap unmap = nullptr;
    bool made = false;

    template <typename F>
    static F find(HMODULE in, const char* name) {
        return reinterpret_cast<F>(reinterpret_cast<void*>(GetProcAddress(in, name)));
    }
    uint8_t* reserve() {
        const HMODULE in = GetModuleHandleW(L"kernelbase.dll");
        if (!in) return nullptr;
        alloc = find<Alloc>(in, "VirtualAlloc2");
        map_view = find<MapView>(in, "MapViewOfFile3");
        unmap = find<Unmap>(in, "UnmapViewOfFile2");
        if (!alloc || !map_view || !unmap) return nullptr;
        auto* const base = static_cast<uint8_t*>(
            alloc(nullptr, nullptr, kReservation, MEM_RESERVE | kPlaceholder, PAGE_NOACCESS, nullptr, 0));
        if (!base) return nullptr;
        const auto plain = [&](uint8_t* at, size_t n) {
            return alloc(nullptr, at, n, MEM_RESERVE | kReplace, PAGE_NOACCESS, nullptr, 0) == at;
        };
        constexpr size_t lo = size_t(kWrap) + kViewsLo, hi = size_t(kWrap) + kViewsHi;
        made = VirtualFree(base, lo, MEM_RELEASE | kPreserve) && VirtualFree(base + lo, hi - lo, MEM_RELEASE | kPreserve) &&
               plain(base, lo) && plain(base + hi, size_t(kReservation) - hi);
        if (made) return base;
        for (const size_t at : {size_t(0), lo, hi}) VirtualFree(base + at, 0, MEM_RELEASE);
        return nullptr;
    }
} g_placeholders;

uint8_t* map(std::string* error) {
    if (uint8_t* const base = g_placeholders.reserve()) return base;
    auto* base = static_cast<uint8_t*>(VirtualAlloc(nullptr, kReservation, MEM_RESERVE, PAGE_NOACCESS));
    if (!base) *error = "can't reserve 4 GB of address space (error " + std::to_string(GetLastError()) + ")";
    return base;
}

void host_commit(uint8_t* p, size_t n) {
    while (!VirtualAlloc(p, n, MEM_COMMIT, PAGE_READWRITE)) {
        const DWORD error = GetLastError();
        if (!wait_for_memory()) commit_failed(n, "error " + std::to_string(error));
    }
}
void host_free(uint8_t* p, size_t n) { VirtualFree(p, n, MEM_DECOMMIT); }
// Kept: still the process's, but no access (committed pages only).
void host_keep(uint8_t* p, size_t n) {
    DWORD was = 0;
    if (!VirtualProtect(p, n, PAGE_NOACCESS, &was)) VirtualFree(p, n, MEM_DECOMMIT);
}
void host_take_back(uint8_t* p, size_t n) {
    DWORD was = 0;
    if (!VirtualProtect(p, n, PAGE_READWRITE, &was)) host_commit(p, n);
}
size_t host_page() { return 0x1000; }
// n: whole pages; bytes: to where the file may end in the last. [lo, hi): the free space around it, one placeholder.
bool host_map_file(uint8_t* p, size_t n, size_t bytes, uint8_t* lo, uint8_t* hi, std::FILE* f, uint64_t offset) {
    if (!g_placeholders.made) return false;
    const auto file = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(f)));
    const HANDLE section = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!section) return false;
    const bool split = n == size_t(hi - lo) || VirtualFree(p, n, MEM_RELEASE | Placeholders::kPreserve);
    const bool good = split && g_placeholders.map_view(section, nullptr, p, offset, bytes, Placeholders::kReplace,
                                                       PAGE_READONLY, nullptr, 0) == p;
    if (split && !good && n != size_t(hi - lo)) VirtualFree(lo, size_t(hi - lo), MEM_RELEASE | Placeholders::kCoalesce);
    CloseHandle(section);
    return good;
}
void host_unmap_file(uint8_t* p, size_t n, uint8_t* lo, uint8_t* hi) {
    g_placeholders.unmap(GetCurrentProcess(), p, Placeholders::kPreserve);
    if (size_t(hi - lo) != n) VirtualFree(lo, size_t(hi - lo), MEM_RELEASE | Placeholders::kCoalesce);
}
bool host_read_only(uint8_t* p, size_t n, std::string* error) {
    DWORD old = 0;
    if (VirtualProtect(p, n, PAGE_READONLY, &old)) return true;
    *error = "VirtualProtect failed (" + std::to_string(GetLastError()) + ")";
    return false;
}
#else
uint8_t* map(std::string* error) {
    void* r = mmap(nullptr, kReservation, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (r == MAP_FAILED) {
        *error = std::string("can't reserve 4 GB of address space: ") + std::strerror(errno);
        return nullptr;
    }
    return static_cast<uint8_t*>(r);
}

size_t host_page() {
    static const size_t page = size_t(sysconf(_SC_PAGESIZE));
    return page;
}
void host_commit(uint8_t* p, size_t n) {
    while (mprotect(p, n, PROT_READ | PROT_WRITE) != 0) {
        const int error = errno;
        if (error != ENOMEM || !wait_for_memory()) commit_failed(n, std::strerror(error));
    }
}
void host_free(uint8_t* p, size_t n) {  // fresh inaccessible pages, the old ones returned to the host
    // (Without room for another mapping, the same pages, cleared: what is committed again must be zeros.)
    constexpr int kFlags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE;
    if (mmap(p, n, PROT_NONE, kFlags, -1, 0) == MAP_FAILED && mprotect(p, n, PROT_READ | PROT_WRITE) == 0)
        std::memset(p, 0, n);
}
void host_keep(uint8_t* p, size_t n) {  // the same pages, no access
    if (mprotect(p, n, PROT_NONE) != 0) host_free(p, n);
}
void host_take_back(uint8_t* p, size_t n) { host_commit(p, n); }
bool host_map_file(uint8_t* p, size_t n, size_t, uint8_t*, uint8_t*, std::FILE* f, uint64_t offset) {
    if (mmap(p, n, PROT_READ, MAP_PRIVATE | MAP_FIXED, fileno(f), off_t(offset)) != MAP_FAILED) return true;
    host_free(p, n);  // (a failed one may have taken what was there)
    return false;
}
void host_unmap_file(uint8_t* p, size_t n, uint8_t*, uint8_t*) { host_free(p, n); }
bool host_read_only(uint8_t* p, size_t n, std::string* error) {
    if (mprotect(p, n, PROT_READ) == 0) return true;
    *error = std::string("mprotect failed: ") + std::strerror(errno);
    return false;
}
#endif

uint8_t* g_base = nullptr;

// What each host page is: read by the fault handler, so no lock.
enum PageState : uint8_t { kNone, kCommitted, kKept, kReadOnly };
std::unique_ptr<std::atomic<uint8_t>[]> g_pages;  // by host page, to 4 GB
uint8_t state_of(size_t page) { return g_pages[page].load(std::memory_order_relaxed); }
void set_states(size_t first, size_t n, PageState state) {
    for (size_t k = first; k < first + n; ++k) g_pages[k].store(state, std::memory_order_relaxed);
}

// The stop for an access to guest memory that isn't mapped: written with
// nothing but write(2)-like calls, as it runs in a fault handler. Past the
// 4 GB, or before them, the access was a register plus a displacement that wrapped: the
// address named is the wrapped one, the x86's.
// Then where the code was (describe_fault): the address alone, of a bad
// pointer, doesn't say which of the game's functions used it.
[[noreturn]] void stop_at(uintptr_t host_address, uintptr_t pc) {
    static std::atomic<bool> stopping{false};
    if (stopping.exchange(true)) std::_Exit(3);  // a fault in this report: what's written stands
    qilin::finish_log(true);
    const bool past_4g = uint64_t(host_address - uintptr_t(g_base)) >= k4G;  // (before them too: it wraps)
    const uint32_t guest = uint32_t(host_address - uintptr_t(g_base));
    const bool read_only = !past_4g && state_of(guest / host_page()) == kReadOnly;
    char plain[] = "qilin: stopped: guest memory access at 00000000, which isn't mapped (or is read-only)\n";
    char wrapped[] = "qilin: stopped: guest memory access at 00000000 (register + displacement past 4 GB, wrapped), which isn't mapped (or is read-only)\n";
    char written_ro[] =
        "qilin: stopped: the game wrote to read-only data at 00000000 (a section of the program's that isn't writable)\n";
    char* const line = past_4g ? wrapped : read_only ? written_ro : plain;
    const size_t n = past_4g ? sizeof wrapped - 1 : read_only ? sizeof written_ro - 1 : sizeof plain - 1;
    char* digits = std::strchr(line, '0');  // the eight digits
    for (int k = 7; k >= 0; --k) digits[7 - k] = "0123456789ABCDEF"[(guest >> (4 * k)) & 0xF];
    const auto log = [](std::string_view text) {
#if defined(_WIN32)
        DWORD written = 0;
        WriteFile(GetStdHandle(STD_ERROR_HANDLE), text.data(), DWORD(text.size()), &written, nullptr);
#else
        [[maybe_unused]] const ssize_t written = write(2, text.data(), text.size());
#endif
    };
    const auto say = [&](std::string_view text) { log(text), kept_report::add(text); };
    // The build's line first (build_line.hpp), with its end; the kept file has it.
    kept_report::begin();
    if (qilin::g_build_line_size) log({qilin::g_build_line, qilin::g_build_line_size}), log("\n");
    say({line, n});
    char where[512];
    say({where, describe_fault(where, sizeof where, pc)});
    say(trouble_report());
    qilin::keep_stop(line + 16, n - 17);  // shown at the next start where nobody sees the log (fatal.hpp): from "guest memory", less the line's end
    run_at_stop(line + 16);  // (a save the game was writing is finished, as at rt::trap's stops)
    std::fflush(stdout);  // the log's last lines, which _Exit drops
    std::_Exit(3);
}

bool in_reservation(uintptr_t a) { return g_base && a - (uintptr_t(g_base) - kWrap) < kReservation; }

#if defined(_WIN32)
LONG CALLBACK on_fault(EXCEPTION_POINTERS* e) {
    const EXCEPTION_RECORD* r = e->ExceptionRecord;
    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2 && in_reservation(uintptr_t(r->ExceptionInformation[1])))
        stop_at(uintptr_t(r->ExceptionInformation[1]), uintptr_t(r->ExceptionAddress));
    return EXCEPTION_CONTINUE_SEARCH;
}
void install_fault_handler() {
    // Mapping again must not accumulate vectored handlers.
    static void* const installed = AddVectoredExceptionHandler(1, on_fault);
    (void)installed;
}
#else
struct sigaction g_previous_segv{}, g_previous_bus{};
void on_fault(int sig, siginfo_t* info, void* context) {
    if (in_reservation(uintptr_t(info->si_addr))) stop_at(uintptr_t(info->si_addr), fault_pc(context));
    // Not guest memory: as before this handler was installed.
    const struct sigaction& previous = sig == SIGBUS ? g_previous_bus : g_previous_segv;
    if (previous.sa_flags & SA_SIGINFO) {
        if (previous.sa_sigaction) return previous.sa_sigaction(sig, info, context);
    } else if (previous.sa_handler != SIG_DFL && previous.sa_handler != SIG_IGN && previous.sa_handler) {
        return previous.sa_handler(sig);
    }
    signal(sig, SIG_DFL);  // the fault happens again on return, and ends the process as it would have
}
void install_fault_handler() {
    // Capturing our own handler as "previous" on a second mapping would
    // recurse forever when a fault outside guest memory needs forwarding.
    static const bool installed = [] {
        struct sigaction a{};
        a.sa_sigaction = on_fault;
        a.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&a.sa_mask);
        sigaction(SIGSEGV, &a, &g_previous_segv);
        sigaction(SIGBUS, &a, &g_previous_bus);  // macOS protection faults
        return true;
    }();
    (void)installed;
}
#endif

// How far into the program's own image `pc` is, or 0 if it isn't in it.
uintptr_t image_offset(uintptr_t pc) {
#if defined(_WIN32)
    const auto image = reinterpret_cast<uintptr_t>(&__ImageBase);
    const auto* headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(image + uintptr_t(__ImageBase.e_lfanew));
    const uintptr_t size = headers->OptionalHeader.SizeOfImage;
#else
#if defined(__APPLE__)
    const auto image = reinterpret_cast<uintptr_t>(&_mh_execute_header);
#else
    const auto image = reinterpret_cast<uintptr_t>(__ehdr_start);
#endif
    const uintptr_t size = uintptr_t(1) << 28;  // (its size isn't at hand: far beyond any build's)
#endif
    return image && pc > image && pc - image < size ? pc - image : 0;
}

}  // namespace

size_t describe_fault(char* out, size_t size, uintptr_t pc) {
    size_t n = 0;
    const auto text = [&](const char* t) {
        while (*t && n < size) out[n++] = *t++;
    };
    const auto hex = [&](uint64_t v, int digits) {
        while (digits < 16 && v >> (4 * digits)) ++digits;
        for (int k = digits - 1; k >= 0 && n < size; --k) out[n++] = "0123456789ABCDEF"[(v >> (4 * k)) & 15u];
    };
    if (pc) {
        text("  in the code at ");
        hex(pc, 8);
        if (const uintptr_t offset = image_offset(pc)) text(" (the program +0x"), hex(offset, 1), text(")");
        uintptr_t past = 0;
        if (const uint32_t fn = g_lifted_function_at ? g_lifted_function_at(pc, &past) : 0)
            text(", in or just after the game's function "), hex(fn, 8), text(" (+0x"), hex(past, 1), text(")");
        text("\n");
    }
    // The guest's side, as rt::trap gives it (a register the lifted code was
    // holding in a local may be a few instructions old).
    if (const rt::Context* c = current_context()) {
        const struct { const char* name; uint32_t value; } registers[] = {
            {"  eax ", c->eax}, {" ecx ", c->ecx}, {" edx ", c->edx}, {" ebx ", c->ebx},
            {" esp ", c->esp},  {" ebp ", c->ebp}, {" esi ", c->esi}, {" edi ", c->edi}};
        for (const auto& r : registers) text(r.name), hex(r.value, 8);
        text("\n");
        // Its thread's number, from its TIB.
        if (c->fs_base && c->mem && guest_readable(c->fs_base + 0x24, 4)) {
            uint32_t id = 0;
            std::memcpy(&id, c->mem + c->fs_base + 0x24, 4);
            char digits[11];
            size_t at = sizeof digits - 1;
            digits[at] = 0;
            do digits[--at] = char('0' + id % 10);
            while (id /= 10);
            text("  on guest thread "), text(digits + at), text("\n");
        }
    }
    return n;
}

#if !defined(_WIN32)
uintptr_t fault_pc(const void* context) {
    if (!context) return 0;
    [[maybe_unused]] const auto& machine = static_cast<const ucontext_t*>(context)->uc_mcontext;
#if defined(__APPLE__) && defined(__x86_64__)
    return uintptr_t(machine->__ss.__rip);
#elif defined(__APPLE__) && defined(__aarch64__)
    return uintptr_t(__darwin_arm_thread_state64_get_pc(machine->__ss));
#elif defined(__linux__) && defined(__x86_64__)
    return uintptr_t(machine.gregs[REG_RIP]);
#elif defined(__linux__) && defined(__aarch64__)
    return uintptr_t(machine.pc);
#else
    return 0;
#endif
}
#endif

uint8_t* map_guest_ram(std::string* error) {
    uint8_t* base = map(error);
    if (!base) return nullptr;
    base += kWrap;
    g_pages = std::make_unique<std::atomic<uint8_t>[]>(size_t(k4G / host_page()));
    g_base = base;
    install_fault_handler();
    return base;
}

bool guest_readable(uint32_t at, uint32_t size) {
    if (!g_base || !size) return false;
    const size_t page = host_page();
    for (size_t k = at / page, last = (size_t(at) + size - 1) / page; k <= last; ++k)
        if (k >= k4G / page || (state_of(k) != kCommitted && state_of(k) != kReadOnly)) return false;
    return true;
}

// The host pages under guest pages [at, at + size) of the virtual memory:
// committing makes every host page they touch accessible (a host page
// may be larger than the guest's 4 KB); freeing takes only the host
// pages they cover whole, as others may hold committed guest pages too.
//
// Freed pages aren't handed back to the host at once: up to kKeep bytes of
// them stay the process's, with no access (a stray read still faults), and
// are given out again as they are when the game next commits them. The
// game's heap decommits and commits megabytes as scenes change, and pages
// fresh from the host cost a fault and a zeroing each as they're first
// touched, in the frame that loads the scene: 50 ms of it in one, measured.
// What the game reads in a page it commits is zeros either way
// (VirtualMemory::commit clears it). Not a thread's stack (keep false): a megabyte of which a page or two was used, and
// over a hundred of them for a scene. To clear it all takes far longer than to have those two new.
namespace {
constexpr size_t kKeep = size_t(64) << 20;
size_t g_kept_bytes = 0;
// Calls f(first, count) for each run of pages in [lo, hi) for which is(page) holds.
template <typename Is, typename F>
void runs(size_t lo, size_t hi, Is is, F f) {
    for (size_t k = lo; k < hi;) {
        if (!is(k)) {
            ++k;
            continue;
        }
        size_t end = k + 1;
        while (end < hi && is(end)) ++end;
        f(k, end - k);
        k = end;
    }
}
}  // namespace

bool guest_page_new(uint32_t at) { return g_base && state_of(at / host_page()) == kNone; }

void commit_guest_pages(uint32_t at, uint32_t size) {
    if (!g_base || !size) return;
    const size_t page = host_page(), lo = at / page, hi = (size_t(at) + size + page - 1) / page;
    runs(lo, hi, [](size_t k) { return state_of(k) == kKept; }, [&](size_t first, size_t n) {
        host_take_back(g_base + first * page, n * page);
        g_kept_bytes -= n * page;
        set_states(first, n, kCommitted);
    });
    runs(lo, hi, [](size_t k) { return state_of(k) == kNone; }, [&](size_t first, size_t n) {
        host_commit(g_base + first * page, n * page);
        set_states(first, n, kCommitted);
    });
}
void free_guest_pages(uint32_t at, uint32_t size, bool keep) {
    if (!g_base || !size) return;
    const size_t page = host_page(), lo = (size_t(at) + page - 1) / page, hi = (size_t(at) + size) / page;
    // The ones in use until now: kept while there's room, else handed back.
    runs(lo, hi, [](size_t k) { return state_of(k) == kCommitted || state_of(k) == kReadOnly; }, [&](size_t first, size_t n) {
        if (keep && g_kept_bytes + n * page <= kKeep) {
            host_keep(g_base + first * page, n * page);
            g_kept_bytes += n * page;
            set_states(first, n, kKept);
        } else {
            host_free(g_base + first * page, n * page);
            set_states(first, n, kNone);
        }
    });
}

size_t let_kept_pages_go() {
    if (!g_base || !g_kept_bytes) return 0;
    const size_t page = host_page();
    runs(0, size_t(k4G / page), [](size_t k) { return state_of(k) == kKept; }, [&](size_t first, size_t n) {
        host_free(g_base + first * page, n * page);
        set_states(first, n, kNone);
    });
    return std::exchange(g_kept_bytes, 0);
}

namespace {
std::map<uint32_t, uint32_t> g_files_at;  // the files mapped: start to end, in whole host pages
}
uint32_t map_guest_file(std::FILE* f, uint64_t offset, uint32_t size) {
    constexpr uint32_t kAlign = VirtualMemory::kGranularity;
    if (!g_base || !f || !size || offset % kAlign || size > kViewsHi - kViewsLo) return 0;
    const uint32_t page = uint32_t(host_page()), n = (size + page - 1) / page * page;
    uint32_t free = kViewsLo;  // the end of the file before the gap
    for (auto next = g_files_at.begin();; ++next) {
        const uint32_t end = next == g_files_at.end() ? kViewsHi : next->first;
        if (const uint32_t at = (free + kAlign - 1) / kAlign * kAlign; at <= end && end - at >= n) {
            if (!host_map_file(g_base + at, n, size, g_base + free, g_base + end, f, offset)) return 0;
            g_files_at[at] = at + n;
            set_states(at / page, n / page, kReadOnly);
            return at;
        }
        if (next == g_files_at.end()) return 0;
        free = next->second;
    }
}
bool unmap_guest_file(uint32_t at) {
    const auto it = g_files_at.find(at);
    if (it == g_files_at.end()) return false;
    const uint32_t page = uint32_t(host_page()), n = it->second - at;
    const auto after = std::next(it);
    const uint32_t lo = it == g_files_at.begin() ? kViewsLo : std::prev(it)->second;
    const uint32_t hi = after == g_files_at.end() ? kViewsHi : after->first;
    set_states(at / page, n / page, kNone);
    host_unmap_file(g_base + at, n, g_base + lo, g_base + hi);
    g_files_at.erase(it);
    return true;
}

// Only whole host pages (16 KB on Apple's ARM): a page the range shares with
// a writable neighbour stays writable.
bool protect_guest_pages(uint32_t at, uint32_t size, std::string* error) {
    const size_t page = host_page(), lo = (size_t(at) + page - 1) / page, hi = (size_t(at) + size) / page;
    if (!g_base || !guest_readable(at, size)) {
        *error = "not committed";
        return false;
    }
    if (hi <= lo) return true;
    if (!host_read_only(g_base + lo * page, (hi - lo) * page, error)) return false;
    set_states(lo, hi - lo, kReadOnly);
    return true;
}

bool write_guest_memory(std::FILE* f) {
    const size_t page = host_page();
    bool good = true;
    runs(0, size_t(k4G / page), [](size_t k) { return state_of(k) == kCommitted || state_of(k) == kReadOnly; }, [&](size_t first, size_t n) {
        const uint32_t head[2] = {uint32_t(first * page), uint32_t(n * page)};
        good = good && std::fwrite(head, 4, 2, f) == 2 && std::fwrite(g_base + first * page, 1, head[1], f) == head[1];
    });
    return good;
}

// The calling thread's CPU time, in milliseconds: its work, not its waits.
double thread_cpu_ms() {
#if defined(_WIN32)
    FILETIME created, exited, kernel, user;
    if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) return 0;
    auto ms = [](FILETIME f) { return double(uint64_t(f.dwHighDateTime) << 32 | f.dwLowDateTime) / 1e4; };
    return ms(kernel) + ms(user);
#else
    timespec t{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return double(t.tv_sec) * 1e3 + double(t.tv_nsec) / 1e6;
#endif
}

uint64_t process_memory() {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS_EX m{};
    m.cb = sizeof m;
    return K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&m), sizeof m)
               ? m.PrivateUsage
               : 0;
#elif defined(__linux__)
    unsigned long long total = 0, resident = 0, shared = 0;
    std::FILE* f = std::fopen("/proc/self/statm", "r");
    if (!f) return 0;
    const bool good = std::fscanf(f, "%llu %llu %llu", &total, &resident, &shared) == 3;
    std::fclose(f);
    return good ? (resident - shared) * uint64_t(sysconf(_SC_PAGESIZE)) : 0;
#else
    return 0;
#endif
}

}  // namespace qilin::host
