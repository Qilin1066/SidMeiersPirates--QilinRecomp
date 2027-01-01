// The natives by themselves, called as lifted code calls them, over the runtime's own guest memory and scheduler.
// `winhost_tests` runs the checks; `winhost_tests --cases FILE` writes what crt_cases.hpp's calls give.
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <span>
#include <string>
#include <thread>
#include <vector>
#if defined(_WIN32)
#include <io.h>
#include <sys/locking.h>
#endif

#include <SDL3/SDL.h>

#include "clock.hpp"
#include "crt_cases_print.hpp"
#include "game_addresses.hpp"
#include "game_events.hpp"
#include "guest_unwind.hpp"
#include "../audio/mp3.hpp"
#include "miles.hpp"
#include "miles_mixer.hpp"
#include "miles_names.hpp"
#include "miles_own.hpp"
#include "../audio/tone.hpp"
#include "../audio/limiter.hpp"
#include "mp3_test_data.inc"
#include "path.hpp"
#include "mesh_work.hpp"
#include "read_ahead.hpp"
#include "platform/file_store.hpp"
#include "platform/file_worker.hpp"
#include "saves.hpp"
#include "sched.hpp"
#include "win32_window.hpp"
#include "winhost.hpp"

using namespace qilin;
using namespace qilin::host;

// The generated table: here, the tests' own functions.
namespace {
std::map<uint32_t, gen::Entry>& lifted() {
    static std::map<uint32_t, gen::Entry> table;
    return table;
}
uint32_t lift(uint32_t address, void (*fn)(rt::Context&)) {
    lifted()[address] = {address, fn};
    return address;
}
}  // namespace
namespace qilin::gen {
const Entry* lookup(uint32_t address) {
    const auto it = lifted().find(address);
    return it == lifted().end() ? nullptr : &it->second;
}
}  // namespace qilin::gen

namespace {

int g_failed = 0, g_checked = 0;
void check(bool good, const char* what, int line) {
    ++g_checked;
    if (good) return;
    ++g_failed;
    std::printf("line %d: %s\n", line, what);
}
#define CHECK(x) check((x), #x, __LINE__)

rt::Context g_c{};
std::filesystem::path g_folder;

uint32_t call(const char* module, const char* name, std::initializer_list<uint32_t> args) {
    const uint32_t at = import_address(module, name);
    if (!at) {
        std::printf("%s has no %s\n", module, name);
        std::exit(2);
    }
    const uint32_t esp = g_c.esp, result = call_guest(g_c, at, args);
    g_c.esp = esp;  // a cdecl caller takes its arguments away
    return result;
}
uint32_t k32(const char* name, std::initializer_list<uint32_t> args) { return call("kernel32.dll", name, args); }
uint32_t crt(const char* name, std::initializer_list<uint32_t> args) { return call("msvcr71.dll", name, args); }
uint32_t usr(const char* name, std::initializer_list<uint32_t> args) { return call("user32.dll", name, args); }

// Guest memory for the tests' arguments.
uint32_t room(uint32_t bytes) {
    const uint32_t at = guest_alloc(bytes);
    std::memset(g_c.mem + at, 0, bytes);
    return at;
}
uint32_t text(const char* s) {
    const uint32_t at = room(uint32_t(std::strlen(s)) + 1);
    win::put_text(g_c, at, s);
    return at;
}
std::string string_at(uint32_t at) { return guest_string(g_c, at); }

// ------------------------------------------------------------ crt_cases.hpp
struct CaseApi {
    std::FILE* f;
    double zero() {
        static volatile double z = 0;
        return z;
    }
    uint32_t base = room(0x10000);
    void call(const char* name, cases::Gives gives, std::initializer_list<cases::Arg> args) {
        uint32_t words[16] = {}, n = 0, at = base;
        std::vector<std::pair<uint32_t, uint32_t>> buffers;
        const auto word = [&](uint32_t w) { words[n++] = w; };
        for (const cases::Arg& a : args) {
            if (a.kind == cases::Arg::word) {
                word(uint32_t(a.bits));
            } else if (a.kind == cases::Arg::wide || a.kind == cases::Arg::real) {
                const uint64_t v = a.kind == cases::Arg::real ? std::bit_cast<uint64_t>(a.d) : a.bits;
                word(uint32_t(v)), word(uint32_t(v >> 32));
            } else {
                const cases::Bytes b = cases::buffer(a);
                std::memcpy(g_c.mem + at, b.data(), b.size());
                buffers.emplace_back(at, uint32_t(b.size()));
                word(at);
                at += (uint32_t(b.size()) + 15) & ~15u;
            }
        }
        const uint32_t esp = g_c.esp;
        const uint32_t r = call_guest(g_c, import_address("msvcr71.dll", name),
                                      {words[0], words[1], words[2], words[3], words[4], words[5], words[6], words[7],
                                       words[8], words[9], words[10], words[11]});
        g_c.esp = esp;
        const double d = gives == cases::Gives::real ? pop_st0(g_c) : 0;
        const int place = gives == cases::Gives::place && r && !buffers.empty() ? int(r - buffers[0].first) : -1;
        std::vector<cases::Bytes> after;
        for (const auto& [from, size] : buffers) after.emplace_back(g_c.mem + from, g_c.mem + from + size);
        cases::print(f, name, gives, args, r, d, place, after);
    }
    void push(double v) {
        g_c.ftop = (g_c.ftop - 1) & 7;
        g_c.ftag = rt::tag_rotl(g_c.ftag, 1u) | 1u;
        g_c.st[g_c.ftop] = v;
    }
    double in_registers(const char* name) {
        call_guest(g_c, import_address("msvcr71.dll", name), {});
        return pop_st0(g_c);
    }
    void stack(const char* name, double a) {
        push(a);
        cases::print_real(f, name, a, 0, false, in_registers(name));
    }
    void stack2(const char* name, double a, double b) {
        push(a), push(b);
        cases::print_real(f, name, a, b, true, in_registers(name));
    }
    void ftol(double a) {
        push(a);
        const uint32_t low = crt("_ftol", {});
        cases::print_long(f, a, low, g_c.edx);
    }
    static inline int calls = 0;
    static void compare(rt::Context& c) {
        ++calls;
        ret(c, uint32_t(int(ld16(c, arg(c, 0))) - int(ld16(c, arg(c, 1)))), 0);
    }
    void sort(int n, int kind) {
        std::vector<unsigned> v = cases::sort_input(n, kind);
        if (n) std::memcpy(g_c.mem + base, v.data(), v.size() * 4);
        calls = 0;
        crt("qsort", {base, uint32_t(n), 4, native_callback("compare", compare)});
        if (n) std::memcpy(v.data(), g_c.mem + base, v.size() * 4);
        cases::print_sort(f, n, kind, v, calls);
    }
    void search(int key, int n) {
        for (int i = 0; i < n; ++i) st32(g_c, base + 16 + 4 * uint32_t(i), uint32_t(i * 2));
        st32(g_c, base, uint32_t(key));
        calls = 0;
        const uint32_t at = crt("bsearch", {base, base + 16, uint32_t(n), 4, native_callback("compare", compare)});
        cases::print_search(f, key, n, at ? int(at - base - 16) / 4 : -1, calls);
    }
};

// ------------------------------------------------------------ the groups
void test_text() {
    const uint32_t out = room(100);
    const auto printed = [&](const char* pattern, double v) {
        const uint64_t bits = std::bit_cast<uint64_t>(v);
        crt("sprintf", {out, text(pattern), uint32_t(bits), uint32_t(bits >> 32)});
        return string_at(out);
    };
    CHECK(printed("%.2f", 1.005) == "1.00");
    CHECK(printed("%.0f", 2.5) == "3");  // away from zero, where newer libraries round to even
    CHECK(printed("%e", 12345.678) == "1.234568e+004");
    CHECK(crt("atoi", {text("99999999999")}) == 1215752191);
    CHECK(int32_t(crt("_stricmp", {text("a_"), text("aZ")})) < 0);
}

void test_heap() {
    std::map<uint32_t, uint32_t> live;
    uint32_t x = 1;
    for (int i = 0; i < 20000; ++i) {
        x = x * 1664525 + 1013904223;
        const uint32_t size = (x >> 8) % ((x & 0xF0) ? 300 : 70000);
        if (live.size() > 500) {
            const auto it = live.begin();
            CHECK(crt("_msize", {it->first}) >= it->second);
            if (it->second)
                CHECK(ld8(g_c, it->first) == uint8_t(it->second) &&
                      ld8(g_c, it->first + it->second - 1) == uint8_t(it->second));
            crt("free", {it->first});
            live.erase(it);
        }
        const uint32_t at = crt("malloc", {size});
        CHECK(at && !(at & 7));
        const auto next = live.lower_bound(at);
        CHECK(next == live.end() || at + size <= next->first);
        CHECK(next == live.begin() || std::prev(next)->first + std::prev(next)->second <= at);
        std::memset(g_c.mem + at, uint8_t(size), size);
        live[at] = size;
    }
    for (const auto& [at, size] : live) crt("free", {at});
    const uint32_t big = k32("VirtualAlloc", {0, 0x30000, 0x3000, 4});
    CHECK(big && !(big & 0xFFFF));
    CHECK(k32("VirtualFree", {big, 0, 0x8000}) == 1);
}

void test_files() {
    const uint32_t done = room(4), buffer = room(600);
    const auto open = [&](const char* name, uint32_t access, uint32_t how) {
        return k32("CreateFileA", {text(name), access, 1, 0, how, 0x80, 0});
    };
    uint32_t h = open("assets\\HELLO.txt", 0x80000000u, 3);  // in the game's folder, by another case
    CHECK(h != 0xFFFFFFFFu);
    CHECK(k32("ReadFile", {h, buffer, 100, done, 0}) == 1 && ld32(g_c, done) == 5 && string_at(buffer) == "hello");
    CHECK(k32("GetFileSize", {h, 0}) == 5);
    CHECK(k32("CloseHandle", {h}) == 1);
    CHECK(open("none.txt", 0x80000000u, 3) == 0xFFFFFFFFu && win::last_error(g_c) == 2);
    CHECK(open("none\\none.txt", 0x80000000u, 3) == 0xFFFFFFFFu && win::last_error(g_c) == 3);

    // Writing to one of the game's own files writes the player's copy.
    h = open("C:\\Pirates\\Assets\\hello.txt", 0xC0000000u, 3);
    CHECK(h != 0xFFFFFFFFu);
    CHECK(k32("WriteFile", {h, text("J"), 1, done, 0}) == 1);
    k32("CloseHandle", {h});
    const uint32_t f = crt("fopen", {text("Assets/Hello.txt"), text("rb")});
    CHECK(f && crt("fread", {buffer, 1, 10, f}) == 5);
    st8(g_c, buffer + 5, 0);
    CHECK(string_at(buffer) == "Jello");
    crt("fclose", {f});
    std::FILE* original = open_file(g_folder / "game" / "Assets" / "hello.txt", "rb");
    char bytes[6] = {};
    CHECK(original && std::fread(bytes, 1, 5, original) == 5 && std::string(bytes) == "hello");
    if (original) std::fclose(original);

    const uint32_t out = crt("fopen", {text("C:\\My Documents\\log.txt"), text("w")});  // text: \n becomes \r\n
    CHECK(out != 0);
    crt("fwrite", {text("a\nb"), 1, 3, out});
    crt("fclose", {out});
    platform::file_writes().wait();
    CHECK(std::filesystem::file_size(g_folder / "user" / "documents" / "log.txt") == 4);

    const uint32_t found = room(320);
    const uint32_t search = k32("FindFirstFileA", {text("Assets\\*.txt"), found});
    CHECK(search != 0xFFFFFFFFu);
    CHECK(win::same_name(string_at(found + 44), "hello.txt"));
    CHECK(ld32(g_c, found + 32) == 5 && ld32(g_c, found + 24) != 0);  // its size and its time: the player's copy's
    CHECK(k32("FindNextFileA", {search, found}) == 0 && win::last_error(g_c) == 18);
    k32("FindClose", {search});
    // A name as macOS writes it, the accents after their letters: the letters of code page 1252, and found by them.
    const auto documents = g_folder / "user" / "documents" / "Mac";
    std::filesystem::create_directories(documents);
    std::ofstream(documents / native_path("Ju\xCC\x88rgen Nin\xCC\x83o.txt")) << "ahoy";
    const uint32_t accents = k32("FindFirstFileA", {text("C:\\My Documents\\Mac\\*.txt"), found});
    CHECK(accents != 0xFFFFFFFFu && string_at(found + 44) == "J\xFCrgen Ni\xF1o.txt");
    k32("FindClose", {accents});
    h = open("C:\\My Documents\\Mac\\J\xDCRGEN ni\xD1o.txt", 0x80000000u, 3);
    CHECK(h != 0xFFFFFFFFu && k32("GetFileSize", {h, 0}) == 4);
    k32("CloseHandle", {h});
    CHECK(k32("DeleteFileA", {text("Assets\\hello.txt")}) == 1);
    CHECK(k32("GetFileAttributesA", {text("Assets\\hello.txt")}) == 0xFFFFFFFFu);
    CHECK(std::filesystem::exists(g_folder / "game" / "Assets" / "hello.txt"));
}

void test_mesh_work() {
    // What turning by nothing leaves: a zero's sign only, and that by the rule of (0 z + 0 y) + x.
    float points[6] = {1.5f, -0.0f, -2, -0.0f, 0.0f, 3}, normals[6] = {-0.0f, -1, -0.0f, -0.0f, 1, 0};
    CHECK(mesh::turn_by_nothing(reinterpret_cast<uint8_t*>(points), reinterpret_cast<uint8_t*>(normals), 2));
    CHECK(points[0] == 1.5f && !std::signbit(points[1]) && points[2] == -2 && !std::signbit(points[3]));
    CHECK(std::signbit(normals[0]) && std::signbit(normals[2]) && !std::signbit(normals[3]));
    float sphere[4];
    const float box[9] = {-1, 0, 0, 3, 0, 0, 1, 2, 0};
    CHECK(mesh::sphere_around(reinterpret_cast<const uint8_t*>(box), 3, 0x003F, sphere));
    CHECK(sphere[0] == 1 && sphere[1] == 1 && sphere[2] == 0 && sphere[3] == std::sqrt(5.0f));
    CHECK(!mesh::sphere_around(reinterpret_cast<const uint8_t*>(box), 3, 0x027F, sphere));  // another precision
    points[4] = std::numeric_limits<float>::infinity();
    CHECK(!mesh::turn_by_nothing(reinterpret_cast<uint8_t*>(points), reinterpret_cast<uint8_t*>(normals), 2));
}

void test_read_ahead() {
    const std::filesystem::path folder = g_folder / "user" / "ahead";
    std::filesystem::create_directories(folder);
    std::vector<std::filesystem::path> files;
    for (const char* name : {"a", "b"}) {
        files.push_back(folder / name);
        std::FILE* const f = open_file(files.back(), "wb");
        CHECK(f && std::fwrite(name, 1, 1, f) == 1);
        if (f) std::fclose(f);
    }
    files.push_back(folder / "missing");
    ReadAhead ahead;
    ahead.wait();
    ahead.post({});
    ahead.post(files);
    ahead.wait();
    CHECK(ahead.files_read() == 2);
    CHECK(!ahead.kept(files[0], 1));
    ReadAhead two(1);  // room for one of them: the one asked for last
    two.post({files[0]}), two.wait();
    const auto a = two.kept(files[0], 1);
    CHECK(a && a->front() == 'a' && !two.kept(files[0], 2));
    two.post({files[1]}), two.wait();
    CHECK(two.kept(files[1], 1) && !two.kept(files[0], 1) && a->front() == 'a');
    // The large ones: to the end on a slow disk, no further than the first 24 MB on a fast one.
    if (std::FILE* const f = open_file(files[0], "wb")) {
        const std::vector<char> piece(size_t(25) << 20, 'x');
        CHECK(std::fwrite(piece.data(), 1, piece.size(), f) == piece.size());
        std::fclose(f);
    }
    const auto idle = [] { return std::chrono::milliseconds(1000); };
    CHECK(read_while_idle(files, idle, 1e15) == (uint64_t(25) << 20) + 1);
    CHECK(read_while_idle(files, idle, 1) == uint64_t(24) << 20);
    std::error_code error;
    std::filesystem::remove_all(folder, error);  // nothing holds them open
    CHECK(!error);
}

#if defined(_WIN32)
// A copy that fails part way leaves what was there: no part of a file where a whole one was or is looked for.
void test_failed_copies() {
    const auto game = g_folder / "game" / "Assets" / "large.bin";
    const uint32_t out = crt("fopen", {text("C:\\My Documents\\kept.txt"), text("wb")});
    crt("fwrite", {text("kept"), 1, 4, out});
    crt("fclose", {out});
    std::FILE* const held = open_file(game, "r+b");
    CHECK(held && _lseek(_fileno(held), 600000, SEEK_SET) == 600000 && _locking(_fileno(held), _LK_NBLCK, 10) == 0);
    CHECK(k32("CopyFileA", {text("Assets\\large.bin"), text("C:\\My Documents\\kept.txt"), 0}) == 0);
    CHECK(win::last_error(g_c) == 112);
    CHECK(std::filesystem::file_size(g_folder / "user" / "documents" / "kept.txt") == 4);
    CHECK(k32("CreateFileA", {text("Assets\\large.bin"), 0xC0000000u, 1, 0, 3, 0x80, 0}) == 0xFFFFFFFFu);
    if (held) _lseek(_fileno(held), 600000, SEEK_SET), _locking(_fileno(held), _LK_UNLCK, 10), std::fclose(held);
    CHECK(!std::filesystem::exists(g_folder / "user" / "files" / "Assets" / "large.bin"));
    CHECK(k32("CopyFileA", {text("Assets\\large.bin"), text("C:\\My Documents\\kept.txt"), 0}) == 1);
    CHECK(std::filesystem::file_size(g_folder / "user" / "documents" / "kept.txt") == 700000);
}
#endif

void test_registry() {
    const uint32_t key = room(4), type = room(4), size = room(4), data = room(64);
    const auto adv = [](const char* name, std::initializer_list<uint32_t> args) {
        return call("advapi32.dll", name, args);
    };
    CHECK(adv("RegOpenKeyExA", {0x80000002u, text("Software\\Nobody"), 0, 0x20019, key}) == 2);
    CHECK(adv("RegCreateKeyExA", {0x80000001u, text("Software\\Test"), 0, 0, 0, 0xF003F, 0, key, 0}) == 0);
    const uint32_t k = ld32(g_c, key);
    CHECK(adv("RegSetValueExA", {k, text("Name"), 0, 1, text("Ann"), 4}) == 0);
    st32(g_c, size, 64);
    CHECK(adv("RegQueryValueExA", {k, text("NAME"), 0, type, data, size}) == 0);
    CHECK(ld32(g_c, type) == 1 && ld32(g_c, size) == 4 && string_at(data) == "Ann");
    st32(g_c, size, 2);
    CHECK(adv("RegQueryValueExA", {k, text("Name"), 0, type, data, size}) == 234 && ld32(g_c, size) == 4);
    CHECK(adv("RegCloseKey", {k}) == 0);
}

uint32_t g_event = 0, g_section = 0, g_count = 0;
void other_thread(rt::Context& c) {
    for (int i = 0; i < 200; ++i) {
        call_guest(c, import_address("kernel32.dll", "EnterCriticalSection"), {g_section});
        const uint32_t was = ld32(c, g_count);
        if (i % 50 == 0) call_guest(c, import_address("kernel32.dll", "Sleep"), {0});
        st32(c, g_count, was + 1);
        call_guest(c, import_address("kernel32.dll", "LeaveCriticalSection"), {g_section});
    }
    if (ld32(c, g_count) == 600) call_guest(c, import_address("kernel32.dll", "SetEvent"), {g_event});
    ret(c, 77, 4);
}
void test_threads() {
    g_section = room(24), g_count = room(4);
    k32("InitializeCriticalSection", {g_section});
    g_event = k32("CreateEventA", {0, 0, 0, 0});
    CHECK(k32("WaitForSingleObject", {g_event, 5}) == 0x102);
    const uint32_t id = room(4), handles = room(12), code = room(4),
                   entry = native_callback("other thread", other_thread);
    for (uint32_t i = 0; i < 3; ++i) st32(g_c, handles + 4 * i, k32("CreateThread", {0, 0, entry, 0, 0, id}));
    CHECK(k32("WaitForSingleObject", {g_event, 5000}) == 0);
    CHECK(k32("WaitForMultipleObjects", {3, handles, 1, 5000}) == 0);
    CHECK(ld32(g_c, g_count) == 600);
    CHECK(k32("GetExitCodeThread", {ld32(g_c, handles), code}) == 1 && ld32(g_c, code) == 77);
    const uint32_t slot = k32("TlsAlloc", {});
    CHECK(k32("TlsSetValue", {slot, 99}) == 1 && k32("TlsGetValue", {slot}) == 99);
    const uint32_t mutex = k32("CreateMutexA", {0, 1, text("one")});
    const uint32_t again = k32("CreateMutexA", {0, 0, text("one")});
    CHECK(again != 0 && win::last_error(g_c) == 183);
    // The name lasts as long as any handle, not the first alone.
    const uint32_t gone = k32("CreateEventA", {0, 1, 1, text("two")});
    const uint32_t kept = k32("CreateEventA", {0, 1, 0, text("two")});
    k32("CloseHandle", {gone});
    const uint32_t third = k32("CreateEventA", {0, 1, 0, text("two")});
    CHECK(third && win::last_error(g_c) == 183 && k32("WaitForSingleObject", {third, 0}) == 0);
    k32("CloseHandle", {kept}), k32("CloseHandle", {third});
    const uint32_t anew = k32("CreateEventA", {0, 1, 0, text("two")});
    CHECK(anew && win::last_error(g_c) == 0 && k32("WaitForSingleObject", {anew, 0}) == 0x102);
    k32("CloseHandle", {anew}), k32("CloseHandle", {again});
    CHECK(k32("ReleaseMutex", {mutex}) == 1);
    const uint32_t before = k32("GetTickCount", {});
    k32("Sleep", {30});
    const uint32_t slept = k32("GetTickCount", {}) - before;
    CHECK(slept >= 25 && slept < 300);
}

// A call as the game's own code makes it at one place, with the address behind it on the stack.
uint32_t call_from(rt::Context& c, uint32_t behind, const char* name, std::initializer_list<uint32_t> args) {
    const uint32_t esp = c.esp;
    c.esp -= uint32_t(4 * args.size());
    for (uint32_t at = c.esp; const uint32_t a : args) st32(c, at, a), at += 4;
    c.esp -= 4;
    st32(c, c.esp, behind);
    rt::call_unlifted(c, import_address("kernel32.dll", name));
    CHECK(c.esp == esp);
    return c.eax;
}
// The threads that load a map nap between rounds (here as long as it takes): who waits for one ends its nap.
uint32_t g_nap_from = 0, g_naps = 0;
void napping_thread(rt::Context& c) {
    const uint32_t never = call_guest(c, import_address("kernel32.dll", "CreateEventA"), {0, 1, 0, 0});
    for (int i = 0; i < 3; ++i) {
        CHECK(call_from(c, g_nap_from, "WaitForSingleObject", {never, 20000}) == 0x102);
        st32(c, g_naps, ld32(c, g_naps) + 1);
    }
    ret(c, 0, 4);
}
// The notes that let a change under the menu be heard, while all else stands still.
void test_try_out() {
    static std::atomic<uint32_t> given, left, right;
    win::mixer::start_output([](const float* frames, uint32_t count) {
        for (uint32_t i = 0; i < count; ++i) {
            if (std::fabs(frames[2 * i]) > 0.05f) ++left;
            if (std::fabs(frames[2 * i + 1]) > 0.05f) ++right;
        }
        given += count;
    });
    win::mixer::pause(true);
    const uint32_t before = given;
    win::mixer::try_out();
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    const uint32_t played = given - before;
    CHECK(played >= win::mixer::kRate * 4 / 5 && played < win::mixer::kRate && left > 1000 && right > 1000);
    win::mixer::pause(false);
    win::mixer::stop_output();
}

void test_naps() {
    // (Where the game has its queue: there is no game here.)
    CHECK(vm().reserve(0x8E0000, 0x10000, 4, false) && vm().commit(0x8E0000, 0x10000, 4));
    g_naps = room(4);
    const uint32_t id = room(4), entry = native_callback("napping thread", napping_thread);
    const auto end_naps = [&](uint32_t nap, uint32_t wait, uint32_t ms) {
        g_nap_from = nap;
        st32(g_c, g_naps, 0);
        const uint32_t before = k32("GetTickCount", {}), thread = k32("CreateThread", {0, 0, entry, 0, 0, id});
        while (ld32(g_c, g_naps) < 3 && k32("GetTickCount", {}) - before < 10000) call_from(g_c, wait, "Sleep", {ms});
        CHECK(ld32(g_c, g_naps) == 3 && k32("WaitForSingleObject", {thread, 1000}) == 0);
        k32("CloseHandle", {thread});
    };
    end_naps(0x516DCE, 0x4E76A6, 10);
    end_naps(0x517CD2, 0x4E79FB, 1000);
    end_naps(0x497E19, 0x4A2508, 40);
    end_naps(0x497E19, 0x4A22C5, 5);
    // The queue isn't empty: as long as the game's own sleep, and no longer.
    st32(g_c, 0x8E8EC4, ld32(g_c, 0x8E8EC8) + 1);
    const uint32_t before = k32("GetTickCount", {});
    call_from(g_c, 0x4A2508, "Sleep", {40});
    const uint32_t slept = k32("GetTickCount", {}) - before;
    CHECK(slept >= 25 && slept < 300);
    st32(g_c, 0x8E8EC4, ld32(g_c, 0x8E8EC8));
}

// A window procedure that writes down what it is told.
std::vector<uint32_t> g_messages;
void window_procedure(rt::Context& c) {
    const uint32_t message = arg(c, 1);
    g_messages.push_back(message);
    if (message == 2) call_guest(c, import_address("user32.dll", "PostQuitMessage"), {3});
    ret(c, call_guest(c, import_address("user32.dll", "DefWindowProcA"), {arg(c, 0), message, arg(c, 2), arg(c, 3)}),
        16);
}
void test_windows() {
    const uint32_t info = room(48);
    st32(g_c, info, 48);
    st32(g_c, info + 8, native_callback("window procedure", window_procedure));
    st32(g_c, info + 40, text("Test"));
    CHECK(usr("RegisterClassExA", {info}) != 0);
    const uint32_t w =
        usr("CreateWindowExA", {0, text("TEST"), text("A title"), 0x90000000u, 0, 0, 640, 480, 0, 0, 0, 0});
    CHECK(w != 0);
    const std::vector<uint32_t> created = {0x81, 1, 0x18, 0x1C, 0x86, 6, 7, 5, 3};
    CHECK(g_messages == created);
    g_messages.clear();
    const uint32_t m = room(28);
    const auto take = [&] {
        std::vector<uint32_t> got;
        while (usr("PeekMessageA", {m, 0, 0, 0, 1})) {
            got.push_back(ld32(g_c, m + 4));
            if (got.back() == 0x12) break;
            usr("TranslateMessage", {m});
            usr("DispatchMessageA", {m});
        }
        return got;
    };
    CHECK(take() == std::vector<uint32_t>{0xF});
    win::post_key(0x10, 0x2A, false, true);
    win::post_key('A', 0x1E, false, true);
    win::post_mouse_move(5, 6);
    win::post_mouse_move(10, 20);
    win::post_mouse_button(win::MouseButton::left, true);
    const std::vector<uint32_t> expected = {0x100, 0x100, 0x102, 0x200, 0x201};
    CHECK(take() == expected);
    CHECK(ld32(g_c, m + 8) == 5 && ld32(g_c, m + 12) == (10 | 20 << 16));  // MK_LBUTTON and MK_SHIFT
    CHECK((usr("GetAsyncKeyState", {'A'}) & 0x8001) == 0x8001);
    CHECK((usr("GetAsyncKeyState", {'A'}) & 0x8001) == 0x8000);
    g_messages.clear();
    win::post_active(false);
    take();
    const std::vector<uint32_t> left = {0x86, 6, 0x1C, 8};
    CHECK(g_messages == left && !(usr("GetAsyncKeyState", {'A'}) & 0x8000));
    // The number pad without Num Lock: the left arrow, in both directions.
    win::post_active(true);
    win::post_key(0xA0, 0x2A, false, true);
    win::post_key('S', 0x1F, false, true);
    take();
    CHECK(ld32(g_c, m + 8) == 'S' && (usr("GetAsyncKeyState", {0x10}) & 0x8000));
    win::post_key('S', 0x1F, false, false);
    win::post_key(0xA0, 0x2A, false, false);
    take();
    CHECK(!(usr("GetAsyncKeyState", {0x10}) & 0x8000) && !(usr("GetAsyncKeyState", {0xA0}) & 0x8000));
    win::post_key(0x64, 0x4B, false, true);
    take();
    CHECK((usr("GetAsyncKeyState", {0x25}) & 0x8000) && !(usr("GetAsyncKeyState", {0x64}) & 0x8000));
    win::post_key(0x64, 0x4B, false, false);
    take();
    CHECK(ld32(g_c, m + 8) == 0x25 && !(usr("GetAsyncKeyState", {0x25}) & 0x8000));
    win::post_close();
    CHECK(take().back() == 0x12 && ld32(g_c, m + 8) == 3);
    CHECK(!win::window_exists());
}

// A captain's name typed on the keyboards phones have: the events SDL makes of them (SDL_androidkeyboard.c and
// SDL_uikitviewcontroller.m: text as it is, each Backspace a key down and up at once), the game's input, its window's
// messages, and a loop like the game's that takes one character at a time.
void test_names() {
    const uint32_t info = room(48);
    st32(g_c, info, 48);
    st32(g_c, info + 8, native_callback("name's window procedure", window_procedure));
    st32(g_c, info + 40, text("Names"));
    CHECK(usr("RegisterClassExA", {info}) != 0);
    CHECK(usr("CreateWindowExA", {0, text("NAMES"), text("A title"), 0x90000000u, 0, 0, 640, 480, 0, 0, 0, 0}) != 0);
    win::WindowHooks hooks;
    hooks.sends_text = true;
    win::set_window_hooks(hooks);

    const uint32_t m = room(28), name = room(80) + 4;
    std::string is = "Incognito";
    const auto put = [&] {
        st32(g_c, name - 4, uint32_t(is.size()));
        win::put_text(g_c, name, is);
    };
    // The game's look for a message, its stack as the loop for a captain's name has it there.
    const auto peek = [&] {
        put();
        const uint32_t esp = g_c.esp, at = (esp - 0x100) & ~15u;
        const uint32_t words[] = {game::at::kInputLooked, m, 0, 0, 0, 1};
        for (uint32_t k = 0; k < 6; ++k) st32(g_c, at + 4 * k, words[k]);
        st32(g_c, at + game::at::kInputCaller, game::at::kNameFields[0].asked);
        st32(g_c, at + game::at::kInputCaller + game::at::kInputName, name);
        g_c.esp = at;
        rt::call(g_c, import_address("user32.dll", "PeekMessageA"));
        g_c.esp = esp;
        return g_c.eax != 0;
    };
    const auto loop = [&] {
        while (peek()) {
            usr("TranslateMessage", {m});
            if (ld32(g_c, m + 4) != 0x102) continue;
            const uint32_t c = ld32(g_c, m + 8);
            if (c == 8 && !is.empty()) is.pop_back();
            else if (c == 27) is.clear();
            else if (c == 13 && is.empty()) is = "Incognito";
            else if (c >= 32 && (std::isalnum(int(c & 0x7F)) || c == ' ' || c >= 0xC0) && is.size() < 12) is += char(c);
        }
        peek();
    };
    platform::GameInput input;
    input.set_picture({0, 0, 640, 480, 640, 480});
    const auto send = [&] {
        win::post_game_events(input.take(), 640, 480);
    };
    const auto typed = [&](const char* utf8) {
        SDL_Event e;
        std::memset(&e, 0, sizeof e);
        e.type = SDL_EVENT_TEXT_INPUT, e.text.text = utf8;
        input.on_event(e);
        send();
    };
    const auto key = [&](SDL_Scancode code, int times = 1) {
        for (; times; --times)
            for (const bool down : {true, false}) {
                SDL_Event e;
                std::memset(&e, 0, sizeof e);
                e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP, e.key.scancode = code, e.key.down = down;
                input.on_event(e);
            }
        send();
    };
    loop();
    CHECK(win::typing_field() && win::typing_field()->name == "Incognito");
    const uint32_t changes = win::typing_field()->changes;
    key(SDL_SCANCODE_BACKSPACE, 9);  // all in one look of the game's
    typed("A");
    loop();
    CHECK(is == "A");
    // A word written again with each letter, and what follows it in the same look.
    key(SDL_SCANCODE_BACKSPACE), typed("An"), key(SDL_SCANCODE_BACKSPACE, 2), typed("Ann"), typed(" ");
    loop();
    CHECK(is == "Ann ");
    // Characters the name doesn't take, taken back with others: what the game has stays.
    typed("O'"), typed("\xF0\x9F\x98\x80");
    loop();
    CHECK(is == "Ann O");
    key(SDL_SCANCODE_BACKSPACE, 2);
    loop();
    CHECK(is == "Ann O");
    key(SDL_SCANCODE_BACKSPACE);
    loop();
    CHECK(is == "Ann ");
    // Past its end: the same.
    typed("Bonnyandmore");
    loop();
    CHECK(is == "Ann Bonnyand");
    key(SDL_SCANCODE_BACKSPACE, 7);
    loop();
    CHECK(is == "Ann Bonny");
    CHECK(win::typing_field()->changes == changes);
    // Accents: the code page's own, others without them, and one that came by itself.
    key(SDL_SCANCODE_BACKSPACE, 9);
    typed("Ren\xC3\xA9\xC5\x82\xC5\x9F\xE1\xBA\xBF"), typed("e\xCC\x81");
    loop();
    CHECK(win::typing_field()->name == "Ren\xC3\xA9lsee");
    // An empty name isn't taken: the old one is back, and the keyboard hears of it.
    key(SDL_SCANCODE_BACKSPACE, 8);
    loop();
    CHECK(is.empty());
    key(SDL_SCANCODE_RETURN);
    loop();
    CHECK(is == "Incognito" && win::typing_field()->changes == changes + 1);
    // Beside a name's loop every key is the game's.
    typed("'");
    key(SDL_SCANCODE_BACKSPACE);
    uint32_t keys = 0;
    while (usr("PeekMessageA", {m, 0, 0, 0, 1})) keys += ld32(g_c, m + 4) == 0x100;
    CHECK(keys == 1);
    win::set_window_hooks({});
    win::post_close();
    while (usr("PeekMessageA", {m, 0, 0, 0, 1}) && ld32(g_c, m + 4) != 0x12) usr("DispatchMessageA", {m});
}

// A C++ function with a try block, made by hand: `tried` calls `thrower`, which throws an int; the catch takes it by
// value and the function goes on after it.
constexpr uint32_t kTried = 0x401000, kAfter = 0x401080, kCatch = 0x401100, kCleanup = 0x401180, kHandler = 0x401200,
                   kThrower = 0x401300;
uint32_t g_function_info = 0, g_throw_info = 0;
int g_cleaned = 0, g_caught = 0;
bool g_rethrow = false;
void push(rt::Context& c, uint32_t v) { st32(c, c.esp -= 4, v); }
void handler_code(rt::Context& c) {
    c.eax = g_function_info;
    rt::call(c, import_address("msvcr71.dll", "__CxxFrameHandler"));
}
void open_frame(rt::Context& c, uint32_t state) {  // ebp; the registration under it; locals
    push(c, c.ebp);
    c.ebp = c.esp;
    push(c, state);
    push(c, kHandler);
    push(c, ld32(c, c.fs_base));
    st32(c, c.fs_base, c.esp);
    c.esp -= 32;
    st32(c, c.ebp - 16, c.esp);
}
void close_frame(rt::Context& c, uint32_t result) {
    st32(c, c.fs_base, ld32(c, c.ebp - 12));
    c.esp = c.ebp;
    c.ebp = ld32(c, c.esp);
    c.esp += 4;
    ret(c, result, 0);
}
void thrower_body(rt::Context& c) {
    const uint32_t object = c.esp - 64;
    c.esp -= 128;
    st32(c, object, 1234);
    call_guest(c, import_address("msvcr71.dll", "_CxxThrowException"), {object, g_throw_info});
    std::printf("the throw came back\n");
    std::exit(2);
}
void tried_body(rt::Context& c) {
    open_frame(c, 1);  // inside the try, with one object to clean up
    c.ebx = 42;
    st32(c, c.ebp - 24, c.ebx);
    rt::call(c, (push(c, 0), kThrower));
}
void tried(rt::Context& c) { rt::resumable<tried_body>(c); }
void after_catch(rt::Context& c) { close_frame(c, ld32(c, c.ebp - 20) + ld32(c, c.ebp - 24)); }
void catch_code(rt::Context& c) {
    ++g_caught;
    CHECK(ld32(c, c.ebp - 20) == 1234);
    if (g_rethrow) {
        g_rethrow = false;
        call_guest(c, import_address("msvcr71.dll", "_CxxThrowException"), {0, 0});
    }
    ret(c, kAfter, 0);
}
void cleanup_code(rt::Context& c) {
    ++g_cleaned;
    CHECK(ld32(c, c.ebp - 24) == 42);
    ret(c, 0, 0);
}
constexpr uint32_t kJumper = 0x401400, kLanded = 0x401480;
uint32_t g_buffer = 0;
void jumper_body(rt::Context& c) {
    push(c, c.ebp);
    c.ebp = c.esp;
    c.esi = 7;
    push(c, 0);
    push(c, g_buffer);
    push(c, kLanded);
    rt::call(c, import_address("msvcr71.dll", "_setjmp3"));
    rt::call(c, kLanded);
}
void landed(rt::Context& c) {  // where setjmp returns
    if (!c.eax) {
        c.esi = 0;
        call_guest(c, import_address("msvcr71.dll", "longjmp"), {g_buffer, 5});
    }
    const uint32_t result = c.eax * 100 + c.esi;
    c.esp = c.ebp;
    c.ebp = ld32(c, c.esp);
    c.esp += 4;
    ret(c, result, 0);
}
void jumper(rt::Context& c) { rt::resumable<jumper_body>(c); }

void test_exceptions() {
    lift(kTried, tried), lift(kAfter, after_catch), lift(kCatch, catch_code), lift(kCleanup, cleanup_code);
    lift(kHandler, handler_code), lift(kThrower, thrower_body), lift(kJumper, jumper), lift(kLanded, landed);
    const uint32_t type = room(16);  // type_info of int
    win::put_text(g_c, type + 8, ".H");
    const uint32_t one = room(28), types = room(8);
    st32(g_c, one, 1), st32(g_c, one + 4, type), st32(g_c, one + 12, 0xFFFFFFFFu), st32(g_c, one + 20, 4);
    st32(g_c, types, 1), st32(g_c, types + 4, one);
    g_throw_info = room(16);
    st32(g_c, g_throw_info + 12, types);
    const uint32_t unwind = room(24), block = room(20), handler = room(16);
    st32(g_c, unwind, 0xFFFFFFFFu);  // state 0: the try's start
    st32(g_c, unwind + 8, 0), st32(g_c, unwind + 12, kCleanup);
    st32(g_c, unwind + 16, 0xFFFFFFFFu);
    st32(g_c, block, 0), st32(g_c, block + 4, 1), st32(g_c, block + 8, 2), st32(g_c, block + 12, 1),
        st32(g_c, block + 16, handler);
    st32(g_c, handler + 4, type), st32(g_c, handler + 8, uint32_t(-20)), st32(g_c, handler + 12, kCatch);
    g_function_info = room(20);
    st32(g_c, g_function_info, 0x19930520), st32(g_c, g_function_info + 4, 3), st32(g_c, g_function_info + 8, unwind);
    st32(g_c, g_function_info + 12, 1), st32(g_c, g_function_info + 16, block);
    const uint32_t chain = ld32(g_c, g_c.fs_base), esp = g_c.esp, ebp = g_c.ebp;
    CHECK(call_guest(g_c, kTried, {}) == 1234 + 42);
    CHECK(g_caught == 1 && g_cleaned == 1);
    CHECK(ld32(g_c, g_c.fs_base) == chain && g_c.esp == esp && g_c.ebp == ebp);
    g_buffer = room(64);
    CHECK(call_guest(g_c, kJumper, {}) == 507);
    CHECK(ld32(g_c, g_c.fs_base) == chain && g_c.esp == esp && g_c.ebp == ebp);
}

std::vector<uint8_t> tone_file() {  // a tenth of a second at a quarter of full scale
    std::vector<uint8_t> file = {'R', 'I', 'F', 'F', 0xA4, 0x25, 0,    0,    'W', 'A', 'V', 'E', 'f', 'm', 't',
                                 ' ', 16,  0,   0,   0,    1,    0,    1,    0,   0x80, 0xBB, 0,  0,   0,   0x77,
                                 1,   0,   2,   0,   16,   0,    'd',  'a',  't', 'a', 0x80, 0x25, 0,  0};
    for (int i = 0; i < 4800; ++i) file.push_back(0), file.push_back(0x20);
    return file;
}

int g_ends = 0;
void end_of_sample(rt::Context& c) {
    ++g_ends;
    ret(c, 0, 4);
}
void test_miles() {
    const auto ail = [](const char* name, std::initializer_list<uint32_t> args) {
        return call("mss32.dll", name, args);
    };
    const auto bits = [](float v) { return std::bit_cast<uint32_t>(v); };
    CHECK(ail("_AIL_startup@0", {}) == 1);
    const uint32_t driver = ail("_AIL_open_digital_driver@16", {44100, 16, 2, 0});
    CHECK(driver != 0);
    CHECK(ail("_AIL_open_stream@12", {driver, text("Assets\\none.wav"), 0}) == 0);
    const uint32_t stream = ail("_AIL_open_stream@12", {driver, text("Assets\\Tone.wav"), 0});
    CHECK(stream != 0);
    const uint32_t total = room(4), now = room(4);
    ail("_AIL_stream_ms_position@12", {stream, total, now});
    CHECK(ld32(g_c, total) == 100 && ld32(g_c, now) == 0);
    ail("_AIL_register_stream_callback@8", {stream, native_callback("end of sample", end_of_sample)});
    ail("_AIL_set_stream_loop_count@8", {stream, 2});
    ail("_AIL_start_stream@4", {stream});
    k32("Sleep", {120});
    CHECK(ail("_AIL_stream_loop_count@4", {stream}) == 1 && g_ends == 0);
    k32("Sleep", {250});
    CHECK(g_ends == 1);
    ail("_AIL_close_stream@4", {stream});

    // (The game loses the last provider's answer: with a single one its audio settings read through a null pointer.)
    const uint32_t next = room(4), provider = room(4), name = room(4);
    uint32_t providers = 0;
    while (ail("_AIL_enumerate_3D_providers@12", {next, provider, name})) {
        ++providers;
        CHECK(ail("_AIL_open_3D_provider@4", {ld32(g_c, provider)}) == 0);
        ail("_AIL_close_3D_provider@4", {ld32(g_c, provider)});
    }
    CHECK(providers >= 2 && guest_string(g_c, ld32(g_c, name)) == "Miles Fast 2D Positional Audio");
    CHECK(ail("_AIL_open_3D_provider@4", {providers + 1}) != 0);

    const uint32_t sample = ail("_AIL_allocate_3D_sample_handle@4", {1});
    if (!sample) {  // the provider has to be open
        CHECK(ail("_AIL_open_3D_provider@4", {1}) == 0);
    }
    const uint32_t s3 = sample ? sample : ail("_AIL_allocate_3D_sample_handle@4", {1});
    CHECK(s3 != 0);
    const std::vector<uint8_t> tone = tone_file();
    const uint32_t data = room(uint32_t(tone.size()));
    std::memcpy(g_c.mem + data, tone.data(), tone.size());
    CHECK(ail("_AIL_set_3D_sample_file@8", {s3, data}) == 1);
    ail("_AIL_set_3D_sample_volume@8", {s3, bits(1)});
    CHECK(ail("_AIL_3D_sample_status@4", {s3}) == 2);
    ail("_AIL_start_3D_sample@4", {s3});
    CHECK(ail("_AIL_3D_sample_status@4", {s3}) == 4);
    ail("_AIL_stop_3D_sample@4", {s3});
    CHECK(ail("_AIL_3D_sample_status@4", {s3}) == 8);
    ail("_AIL_release_3D_sample_handle@4", {s3});
}

// A WAV file of 22050 Hz.
std::vector<uint8_t> wav_file(std::span<const int16_t> samples, uint32_t channels = 1) {
    std::vector<uint8_t> f;
    const auto words = [&f](std::initializer_list<uint32_t> v) {
        for (const uint32_t w : v)
            for (int k = 0; k < 4; ++k) f.push_back(uint8_t(w >> 8 * k));
    };
    const uint32_t bytes = uint32_t(samples.size() * 2);
    words({0x46464952, 36 + bytes, 0x45564157, 0x20746D66, 16, 1 | channels << 16, 22050, 44100 * channels});
    words({channels * 2 | 16 << 16, 0x61746164, bytes});
    for (const int16_t v : samples) f.push_back(uint8_t(v)), f.push_back(uint8_t(v >> 8));
    return f;
}
// What the mix is now, once it has settled: a block of a level sound.
std::pair<float, float> level_now() {
    float out[2 * 768];
    win::mixer::mix_for_test(out, 768);
    return {out[2 * 700], out[2 * 700 + 1]};
}

// Against what the game's own library gave in the emulator: how loud each side is, the handles, positions and answers
// without a handle.
void test_miles_laws() {
    const auto ail = [](const char* name, std::initializer_list<uint32_t> args) {
        return call("mss32.dll", name, args);
    };
    const auto f = [](double v) { return std::bit_cast<uint32_t>(float(v)); };
    const auto near_to = [](std::pair<float, float> got, double left, double right) {
        return std::abs(got.first - left) < 0.0006 && std::abs(got.second - right) < 0.0006;
    };
    const uint32_t driver = ail("_AIL_open_digital_driver@16", {44100, 16, 2, 0}), wav = text(".wav");
    const std::vector<uint8_t> level = wav_file(std::vector<int16_t>(20000, 16384));
    const uint32_t data = room(uint32_t(level.size())), out = room(8);
    std::memcpy(g_c.mem + data, level.data(), level.size());

    const uint32_t s = ail("_AIL_allocate_sample_handle@4", {driver});
    CHECK(s && ail("_AIL_sample_status@4", {s}) == 2);
    // A file cut short: its header has more than there is, and the memory after it isn't the game's.
    const uint32_t end = k32("VirtualAlloc", {0, 0x10000, 0x3000, 4});
    std::memcpy(g_c.mem + end + 0x10000 - 4096, level.data(), 4096);
    CHECK(ail("_AIL_set_named_sample_file@20", {s, wav, end + 0x10000 - 4096, 0, 0}) == 1);
    CHECK(ail("_AIL_set_named_sample_file@20", {s, wav, data, uint32_t(level.size()), 0}) == 1);
    ail("_AIL_set_sample_loop_count@8", {s, 0});
    ail("_AIL_start_sample@4", {s});
    struct Law {
        double volume, pan, left, right;
    };
    constexpr Law kLaws[] = {{1, 0.5, 0.812, 0.812},     {1, 0.1, 0.9688, 0.5011},   {0.9, 0.5, 0.6815, 0.6815},
                             {0.75, 0.1, 0.5997, 0.3102}, {0.5, 0.5, 0.2558, 0.2558}, {0.3, 0.1, 0.1303, 0.0674},
                             {0.1, 0.5, 0.0175, 0.0175},  {2, 0.5, 1, 1},             {1, 1.5, 0, 1},
                             {1, -0.5, 1, 0},             {-1, 0.5, 0, 0}};
    for (const Law& law : kLaws) {
        ail("_AIL_set_sample_volume_pan@12", {s, f(law.volume), f(law.pan)});
        const bool full = law.volume == 2;  // (louder than the library's own full volume it never is)
        CHECK(near_to(level_now(), law.left / 2 * (full ? 0.8123 : 1), law.right / 2 * (full ? 0.8123 : 1)));
        ail("_AIL_sample_volume_pan@12", {s, out, out + 4});
        CHECK(ld32(g_c, out) == f(law.volume) && ld32(g_c, out + 4) == f(law.pan));
    }

    // Rates of nothing and less change nothing; there is no highest.
    for (const auto& [asked, left] : {std::pair{0u, 22050u}, {0xFFFFFFFBu, 22050u}, {50u, 50u}, {2000000u, 2000000u}}) {
        ail("_AIL_set_sample_playback_rate@8", {s, asked});
        CHECK(ail("_AIL_sample_playback_rate@4", {s}) == left);
    }
    // To its end, where it stays; going on from there ends it again.
    ail("_AIL_end_sample@4", {s});
    CHECK(ail("_AIL_sample_loop_count@4", {s}) == 1);
    ail("_AIL_set_sample_playback_rate@8", {s, 22050});
    const auto ms = [&](uint32_t* total) {
        ail("_AIL_sample_ms_position@12", {s, out, out + 4});
        *total = ld32(g_c, out);
        return ld32(g_c, out + 4);
    };
    uint32_t total = 0;
    for (const auto& [asked, there, bytes] :
         {std::array{1u, 1u, 44u}, {3u, 3u, 132u}, {7u, 7u, 310u}, {333u, 333u, 14686u}, {906u, 906u, 39956u}}) {
        ail("_AIL_set_stream_ms_position@8", {s, asked});  // (the game has it for streams alone)
        CHECK(ms(&total) == there && total == 907 && ail("_AIL_sample_position@4", {s}) == bytes);
    }
    ail("_AIL_set_sample_position@8", {s, 1001});
    CHECK(ail("_AIL_sample_position@4", {s}) == 1002);
    ail("_AIL_set_sample_playback_rate@8", {s, 11025});
    CHECK(ms(&total) == 45 && total == 1814);
    ail("_AIL_set_sample_playback_rate@8", {s, 22050});
    const int ends = g_ends;
    ail("_AIL_register_EOS_callback@8", {s, native_callback("end of sample", end_of_sample)});
    ail("_AIL_start_sample@4", {s});
    k32("Sleep", {1000});
    CHECK(ail("_AIL_sample_status@4", {s}) == 2 && ail("_AIL_sample_position@4", {s}) == 40000 && g_ends == ends + 1);
    ail("_AIL_resume_sample@4", {s});
    k32("Sleep", {40});
    CHECK(ail("_AIL_sample_status@4", {s}) == 2 && ail("_AIL_sample_position@4", {s}) == 40000 && g_ends == ends + 2);
    // By the game's own word it is over at once, where it is, and so is its callback.
    ail("_AIL_start_sample@4", {s});
    k32("Sleep", {100});
    ail("_AIL_end_sample@4", {s});
    const uint32_t at = ail("_AIL_sample_position@4", {s});
    CHECK(at > 3000 && at < 6000 && g_ends == ends + 3);
    ail("_AIL_end_sample@4", {s});
    CHECK(g_ends == ends + 3);

    CHECK(ail("_AIL_open_3D_provider@4", {2}) == 0);
    const uint32_t ear = ail("_AIL_open_3D_listener@4", {2}), s3 = ail("_AIL_allocate_3D_sample_handle@4", {2});
    CHECK(ear && ail("_AIL_set_3D_sample_file@8", {s3, data}) == 1);
    ail("_AIL_set_3D_sample_loop_count@8", {s3, 0});
    ail("_AIL_start_3D_sample@4", {s3});
    struct Place {
        double x, z, volume, most, least, rolloff, left, right;
    };
    constexpr Place kPlaces[] = {{10, 0, 1, 200, 5, 1, 0, 0.5},
                                 {-3, 4, 0.5, 200, 1, 1, 0.0444, 0.01859},
                                 {0, -20, 1, 200, 5, 2, 0.05357, 0.05357},
                                 {0, 60, 1, 50, 5, 1, 0, 0}};
    for (const Place& p : kPlaces) {
        ail("_AIL_set_3D_rolloff_factor@8", {2, f(p.rolloff)});
        ail("_AIL_set_3D_sample_volume@8", {s3, f(p.volume)});
        ail("_AIL_set_3D_sample_distances@12", {s3, f(p.most), f(p.least)});
        ail("_AIL_set_3D_position@16", {s3, f(p.x), 0, f(p.z)});
        CHECK(near_to(level_now(), p.left / 2, p.right / 2));
    }
    ail("_AIL_set_3D_rolloff_factor@8", {2, f(1)});

    // Sixty-four in all, of whatever kind.
    std::vector<uint32_t> others;
    while (const uint32_t h = ail("_AIL_allocate_sample_handle@4", {driver})) others.push_back(h);
    CHECK(others.size() == 62 && ail("_AIL_allocate_3D_sample_handle@4", {2}) == 0);
    CHECK(ail("_AIL_open_stream@12", {driver, text("Assets\\Tone.wav"), 0}) == 0);
    CHECK(guest_string(g_c, ail("_AIL_last_error@0", {})) == "Out of sample handles.");
    for (const uint32_t h : others) ail("_AIL_release_sample_handle@4", {h});
    ail("_AIL_release_sample_handle@4", {s}), ail("_AIL_release_3D_sample_handle@4", {s3});

    CHECK(ail("_AIL_sample_status@4", {0}) == 0 && ail("_AIL_sample_playback_rate@4", {0}) == 0);
    CHECK(ail("_AIL_sample_loop_count@4", {0}) == 0xFFFFFFFFu && ail("_AIL_3D_sample_loop_count@4", {0}) == 0);
    CHECK(ail("_AIL_stream_loop_count@4", {0}) == 0xFFFFFFFFu);
    CHECK(ail("_AIL_stream_playback_rate@4", {0}) == 0xFFFFFFFFu);

    // A player's own MP3, as a stream and out of the memory.
    const uint32_t song = ail("_AIL_open_stream@12", {driver, text("Assets\\song.mp3"), 0});
    CHECK(song && ail("_AIL_stream_playback_rate@4", {song}) == 22050);
    ail("_AIL_stream_ms_position@12", {song, out, out + 4});
    CHECK(ld32(g_c, out) == 324 && ld32(g_c, out + 4) == 0);
    ail("_AIL_start_stream@4", {song});
    k32("Sleep", {200});
    ail("_AIL_stream_ms_position@12", {song, out, out + 4});
    CHECK(ld32(g_c, out + 4) >= 195 && ld32(g_c, out + 4) <= 205);
    ail("_AIL_close_stream@4", {song});

    // A long piece that comes again goes on where it was left, if the player wants that.
    for (const bool on : {true, false}) {
        win::set_music_goes_on(on);
        uint32_t last = 0;
        for (int again = 0; again < 2; ++again) {
            const uint32_t piece = ail("_AIL_open_stream@12", {driver, text("Assets\\long.wav"), 0});
            ail("_AIL_start_stream@4", {piece});
            k32("Sleep", {3000});
            ail("_AIL_stream_ms_position@12", {piece, out, out + 4});
            last = ld32(g_c, out + 4);
            ail("_AIL_close_stream@4", {piece});
        }
        CHECK(on ? last > 5900 && last < 6100 : last > 2900 && last < 3100);
    }
}

void test_direct_sound() {
    const uint32_t out = room(4);
    CHECK(call("dsound.dll", "DirectSoundCreate", {0, out, 0}) == 0);
    const uint32_t device = ld32(g_c, out);
    const auto method = [](uint32_t object, uint32_t index, std::initializer_list<uint32_t> args) {
        return call_guest(g_c, ld32(g_c, ld32(g_c, object) + 4 * index), args);
    };
    const uint32_t format = room(18), description = room(20), parts = room(16);
    st16(g_c, format, 1), st16(g_c, format + 2, 2), st32(g_c, format + 4, 48000), st32(g_c, format + 8, 192000);
    st16(g_c, format + 12, 4), st16(g_c, format + 14, 16);
    st32(g_c, description, 20), st32(g_c, description + 8, 19200), st32(g_c, description + 16, format);
    CHECK(method(device, 3, {device, description, out, 0}) == 0);
    const uint32_t buffer = ld32(g_c, out);
    CHECK(method(buffer, 11, {buffer, 19000, 400, parts, parts + 4, parts + 8, parts + 12, 0}) == 0);  // Lock, round
    CHECK(ld32(g_c, parts + 4) == 200 && ld32(g_c, parts + 12) == 200);
    CHECK(ld32(g_c, parts) == ld32(g_c, parts + 8) + 19000);
    CHECK(method(buffer, 12, {buffer, 0, 0, 1}) == 0);  // Play, looping
    k32("Sleep", {50});
    CHECK(method(buffer, 4, {buffer, parts, parts + 4}) == 0);
    const uint32_t played = ld32(g_c, parts);
    CHECK(played >= 40 * 192 && played <= 90 * 192 && !(played & 3));
    CHECK(method(buffer, 18, {buffer}) == 0);
    CHECK(method(buffer, 2, {buffer}) == 0);
}

void test_system() {
    // winmm's RIFF reading
    const auto mm = [](const char* name, std::initializer_list<uint32_t> args) {
        return call("winmm.dll", name, args);
    };
    const uint32_t file = mm("mmioOpenA", {text("Assets\\tone.wav"), 0, 0}), riff = room(20), chunk = room(20);
    CHECK(file != 0);
    st32(g_c, riff + 8, mm("mmioStringToFOURCCA", {text("WAVE"), 0}));
    CHECK(mm("mmioDescend", {file, riff, 0, 0x20}) == 0 && ld32(g_c, riff + 12) == 8);
    st32(g_c, chunk, mm("mmioStringToFOURCCA", {text("data"), 0}));
    CHECK(mm("mmioDescend", {file, chunk, riff, 0x10}) == 0 && ld32(g_c, chunk + 4) == 9600);
    CHECK(mm("mmioRead", {file, chunk, 2}) == 2 && ld16(g_c, chunk) == 0x2000);
    CHECK(mm("mmioClose", {file, 0}) == 0);
    const uint32_t joystick = room(52);
    st32(g_c, joystick, 52);
    CHECK(mm("joyGetPosEx", {0, joystick}) == 167);

    // DirectX's version as the game asks DxDiag for it, and no shortcuts
    const uint32_t out = room(4), id = room(16), variant = room(16);
    const uint32_t diagnosis[4] = {0xA65B8071u, 0x42133BFEu, 0x1D495B9Au, 0xA71C46A4u},
                   link[4] = {0x00021401u, 0, 0xC0, 0x46000000u};
    for (uint32_t i = 0; i < 4; ++i) st32(g_c, id + 4 * i, link[i]);
    CHECK(call("ole32.dll", "CoCreateInstance", {id, 0, 1, id, out}) == 0x80040154u);
    for (uint32_t i = 0; i < 4; ++i) st32(g_c, id + 4 * i, diagnosis[i]);
    CHECK(call("ole32.dll", "CoCreateInstance", {id, 0, 1, id, out}) == 0);
    const auto method = [](uint32_t object, uint32_t index, std::initializer_list<uint32_t> args) {
        return call_guest(g_c, ld32(g_c, ld32(g_c, object) + 4 * index), args);
    };
    const auto wide = [](const char* s) {
        const uint32_t at = room(2 * uint32_t(std::strlen(s)) + 2);
        for (uint32_t i = 0; s[i]; ++i) st16(g_c, at + 2 * i, uint8_t(s[i]));
        return at;
    };
    const uint32_t provider = ld32(g_c, out);
    CHECK(method(provider, 4, {provider, out}) == 0);
    const uint32_t root = ld32(g_c, out);
    CHECK(method(root, 5, {root, wide("DxDiag_SystemInfo"), out}) == 0);
    const uint32_t info = ld32(g_c, out);
    CHECK(method(info, 8, {info, wide("dwDirectXVersionMajor"), variant}) == 0 && ld32(g_c, variant + 8) == 9);
    CHECK(method(info, 8, {info, wide("szDirectXVersionLetter"), variant}) == 0 && ld16(g_c, variant) == 8);
    CHECK(call_guest(g_c, import_address("oleaut32.dll", "#7"), {ld32(g_c, variant + 8)}) == 1);
    CHECK(call_guest(g_c, import_address("oleaut32.dll", "#9"), {variant}) == 0);
    CHECK(method(info, 2, {info}) == 0 && method(root, 2, {root}) == 0 && method(provider, 2, {provider}) == 0);
    CHECK(call("shell32.dll", "ShellExecuteA", {0, 0, text("http://example.com"), 0, 0, 1}) <= 32);
}

void test_mixer() {
    namespace mixer = win::mixer;
    std::string why;
    const auto sound = mixer::read_wav(tone_file(), &why);
    CHECK(sound && sound->frames == 4800 && sound->rate == 48000);
    const mixer::Voice v = mixer::add_voice();
    mixer::set_sound(v, sound);
    mixer::set_rate(v, 48000);
    mixer::set_gains(v, 1, 0.5f);
    mixer::start(v);
    std::vector<float> mixed(2 * 6000);
    mixer::mix_for_test(mixed.data(), 6000);
    CHECK(std::abs(mixed[2 * 2000] - 0.25f) < 0.01f && std::abs(mixed[2 * 2000 + 1] - 0.125f) < 0.01f);
    CHECK(mixed[2 * 5900] == 0 && mixer::state(v) == mixer::State::done);
    CHECK(mixer::take_ended().size() == 1);
    CHECK(mixer::position(v) == 4800);

    // A kind of sound half as loud, until the voice has another; a song brought to the loudness of all, and back.
    mixer::set_kind(v, mixer::Kind::around), mixer::set_kind_volume(mixer::Kind::around, 0.5f);
    mixer::start(v);
    mixer::mix_for_test(mixed.data(), 6000);
    CHECK(std::abs(mixed[2 * 2000] - 0.125f) < 0.01f);
    mixer::set_kind_volume(mixer::Kind::around, 1);
    const auto song = mixer::read_wav(tone_file(), &why);
    mixer::make_even(song, true);
    CHECK(song->level < 0.9f || song->level > 1.1f);
    mixer::make_even(song, false);
    CHECK(song->level == 1);

    // Which file a sound in memory was, by its first bytes; and what is heard, on its side.
    {
        namespace sounds = win::sounds;
        const auto file = tone_file();
        sounds::file_read("x/Assets/Sounds/sbattle/CannonShotMany-002.wav", file);
        const auto known = sounds::about(std::span<const uint8_t>(file));
        CHECK(known.words && std::string_view(known.words) == "Cannon fire" && known.kind == mixer::Kind::plain);
        CHECK(sounds::about("Assets\\Sounds\\sailing\\OceanWaves.wav").kind == mixer::Kind::around && sounds::about("Assets\\Sounds\\Interface\\IFBack.wav").kind == mixer::Kind::sign);
        CHECK(sounds::about("Assets\\Sounds\\carib\\speech\\ChiefBuy-000.wav").kind == mixer::Kind::voice && sounds::of_a_port("C:\\P\\Assets\\Sounds\\Carib\\Music\\TownMain-001.wav"));
        sounds::want_captions(true);
        sounds::heard(known, 0.1f, 0.8f), sounds::heard(known, 0.1f, 0.7f), sounds::heard(known, 0.5f, 0.5f), sounds::heard({}, 1, 1);
        const auto said = sounds::captions();
        CHECK(said.size() == 2 && said[0].side == 1 && said[0].count == 2 && said[1].side == 0);
        sounds::want_captions(false);
    }
    // A note is on its side; and the player's own pieces are heard at sea after a while of quiet, and end with it.
    {
        namespace own = win::own_sounds;
        const auto loudest = [](size_t side) {
            std::vector<float> out(2 * 4800);
            mixer::mix_for_test(out.data(), 4800);
            float most = 0;
            for (size_t i = side; i < out.size(); i += 2) most = std::max(most, std::abs(out[i]));
            return most;
        };
        own::note(440, 100, -1);
        CHECK(loudest(0) > 0.05f);
        own::note(440, 100, -1);
        CHECK(loudest(1) < 0.01f);
        loudest(0);
        const std::filesystem::path folder = std::filesystem::temp_directory_path() / "qilin_winhost_sea_music";
        std::filesystem::create_directories(folder);
        std::vector<uint8_t> tone = tone_file();
        std::ofstream(folder / "one.wav", std::ios::binary).write(reinterpret_cast<const char*>(tone.data()), std::streamsize(tone.size()));
        own::choose_sea_music(platform::Settings::SeaMusic::Own, folder);
        own::at_sea(1);
        CHECK(loudest(0) < 0.001f);
        bool heard_it = false;
        for (int k = 0; k < 300 && !heard_it; ++k) {
            clock::advance_to(clock::now() + std::chrono::milliseconds(100));
            own::at_sea(1);
            heard_it = loudest(0) > 0.01f;
        }
        CHECK(heard_it);
        own::choose_sea_music(platform::Settings::SeaMusic::Off, {});
        for (int k = 0; k < 30; ++k) loudest(0);
        CHECK(loudest(0) < 0.001f);
        std::filesystem::remove_all(folder);
    }
    // Low notes louder leave the high ones alone, and the other way round.
    {
        const auto gain = [](float pitch, float bass, float treble) {
            audio::Tone tone;
            std::vector<float> wave(2 * 9600);
            for (size_t i = 0; i < 9600; ++i) wave[2 * i] = wave[2 * i + 1] = 0.1f * std::sin(6.2831853f * pitch * float(i) / 48000);
            tone.process(wave.data(), 9600, bass, treble);
            float most = 0;
            for (size_t i = 4800; i < 9600; ++i) most = std::max(most, std::abs(wave[2 * i]));
            return most / 0.1f;
        };
        CHECK(std::abs(gain(30, 6, 0) - 2) < 0.1f && std::abs(gain(3000, 6, 0) - 1) < 0.05f);
        CHECK(std::abs(gain(14000, 0, -6) - 0.5f) < 0.05f && std::abs(gain(300, 0, -6) - 1) < 0.05f);
    }

    // Twice round: no seam, every sample in its place.
    std::vector<int16_t> ramp(2000);
    for (size_t i = 0; i < ramp.size(); ++i) ramp[i] = int16_t(4 * i);
    const auto rising = mixer::read_wav(wav_file(ramp), &why);
    mixer::set_sound(v, rising);
    mixer::set_rate(v, 48000), mixer::set_gains(v, 1, 1), mixer::set_loops(v, 2);
    mixer::start(v);
    mixer::mix_for_test(mixed.data(), 4096);
    bool whole = true;
    for (size_t i = 0; i < 4096; ++i)
        whole = whole && (i < 4000 ? mixed[2 * i] == float(ramp[i % 2000]) / 32768.0f : mixed[2 * i] < mixed[2 * i - 2]);
    CHECK(whole);
    // (Its end is a loud one: let go of over 128 frames, into the next block.)
    mixer::mix_for_test(mixed.data(), 256);
    CHECK(mixed[0] > 0.02f && mixed[2 * 31] == 0 && mixed[2 * 200] == 0);

    // Broken off, it fades over a block, and comes in again the same way.
    const auto steepest = [&](size_t frames) {
        float most = 0;
        for (size_t i = 60; i < frames; ++i) most = std::max(most, std::abs(mixed[2 * i] - mixed[2 * i - 2]));  // (past its start)
        return most;
    };
    mixer::set_sound(v, sound), mixer::set_rate(v, 48000), mixer::set_loops(v, 0), mixer::start(v);
    mixer::mix_for_test(mixed.data(), 256);
    mixer::stop(v);
    mixer::mix_for_test(mixed.data() + 512, 512);
    mixer::resume(v);
    mixer::mix_for_test(mixed.data() + 1536, 512);
    CHECK(steepest(1280) < 0.0011f && mixed[2 * 600] == 0 && mixed[2 * 1279] == 0.25f);
    mixer::set_position(v, 100), mixer::set_gains(v, 0, 0);
    mixer::mix_for_test(mixed.data() + 2560, 768);
    CHECK(steepest(2048) < 0.0021f && mixed[2 * 2000] == 0);
    mixer::end(v), mixer::take_ended();
    mixer::mix_for_test(mixed.data(), 256);

    // Music with the soft ends on takes a second and a half to go, whatever becomes of its voice; gone on with, it is
    // there once.
    const std::vector<int16_t> flat(48000 * 4, 16384);
    const auto held = mixer::read_wav(wav_file(flat), &why);
    const auto play = [&](mixer::Voice which) {
        mixer::set_sound(which, held), mixer::set_rate(which, 48000), mixer::set_gains(which, 1, 1), mixer::set_loops(which, 0);
        mixer::set_music(which, true), mixer::start(which);
        mixer::mix_for_test(mixed.data(), 512);
    };
    const mixer::Voice brief = mixer::add_voice();
    mixer::set_soft_ends(true);
    play(brief), mixer::stop(brief), mixer::remove_voice(brief);
    std::vector<float> away(2 * 76800);
    mixer::mix_for_test(away.data(), 76800);
    CHECK(away[0] > 0.49f && away[2 * 36000] > 0.1f && away[2 * 36000] < 0.15f && away[2 * 72500] == 0);
    for (size_t i = 1; i < 76800; ++i) whole = whole && away[2 * i] <= away[2 * i - 2] + 1e-5f;
    CHECK(whole);
    play(v), mixer::stop(v), mixer::mix_for_test(mixed.data(), 512), mixer::resume(v), mixer::mix_for_test(mixed.data(), 1024);
    CHECK(mixed[2 * 900] == 0.5f);
    mixer::set_soft_ends(false);
    mixer::end(v), mixer::take_ended();
    mixer::mix_for_test(mixed.data(), 256);

    // A film's ring: what was written is heard once, and not again when the program is held up.
    std::vector<int16_t> ring(1024, 8192);
    mixer::set_ring(v, reinterpret_cast<const uint8_t*>(ring.data()), 2048, 1, 16);
    mixer::set_rate(v, 48000), mixer::set_gains(v, 1, 1), mixer::set_loops(v, 0);
    mixer::ring_written(v, 0, 1024);
    mixer::resume(v);
    mixer::mix_for_test(mixed.data(), 512);
    CHECK(mixed[2 * 400] == 0.25f);
    mixer::ring_written(v, 0, 256);  // (of the next round)
    mixer::mix_for_test(mixed.data(), 1536);
    CHECK(mixed[2 * 700] == 0.25f && mixed[2 * 800] == 0 && mixed[2 * 1500] == 0);
    mixer::ring_written(v, 0, 1024);
    mixer::mix_for_test(mixed.data(), 256);
    CHECK(mixed[2 * 200] == 0.25f);
    mixer::end(v), mixer::take_ended();
    mixer::mix_for_test(mixed.data(), 256);

    // A 22 kHz sound of 9 kHz comes out as loud as it is, with next to nothing of its mirror image at 13.05 kHz.
    std::vector<int16_t> high(8000);
    for (size_t i = 0; i < high.size(); ++i) high[i] = int16_t(std::lround(16384 * std::sin(2 * 3.14159265358979 * 9000 / 22050 * double(i))));
    mixer::set_sound(v, mixer::read_wav(wav_file(high), &why));
    mixer::set_rate(v, 22050), mixer::set_loops(v, 1), mixer::start(v);
    mixer::mix_for_test(mixed.data(), 5888);
    const auto level_at = [&](double hz) {
        double re = 0, im = 0;
        for (size_t i = 0; i < 4800; ++i) {
            const double a = 2 * 3.14159265358979 * hz * double(i) / 48000;
            re += mixed[2 * (i + 1000)] * std::cos(a), im += mixed[2 * (i + 1000)] * std::sin(a);
        }
        return std::sqrt(re * re + im * im) / 2400;
    };
    CHECK(level_at(9000) > 0.44 && level_at(9000) < 0.56 && level_at(13050) < 0.001);
    mixer::end(v), mixer::take_ended();
    mixer::mix_for_test(mixed.data(), 256);

    // Loud moments go down as a whole, before they come; the rest is as it was, 63 frames later.
    audio::Limiter limiter;
    std::vector<float> loud(2 * 4800);
    for (size_t i = 0; i < 4800; ++i) loud[2 * i] = i < 2000 ? 0.5f : i < 2100 ? 2.0f : 0.25f, loud[2 * i + 1] = loud[2 * i] / 2;
    limiter.process(loud.data(), 4800);
    bool within = true, steady = true;
    for (size_t i = 0; i < 4800; ++i) {
        within = within && std::abs(loud[2 * i]) <= 1.0f && loud[2 * i + 1] == loud[2 * i] / 2;
        if (i > 63 && i < 1999) steady = steady && loud[2 * i] == 0.5f;
    }
    CHECK(within && steady && loud[2 * 2100] > 0.95f);

    // What sound editors write today: 24 bits, and "extensible" floats; and a stereo sound for a place in the world.
    const auto wide = [](uint32_t tag, uint32_t bits, uint32_t sub, std::initializer_list<uint8_t> data) {
        std::vector<uint8_t> f = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 40, 0, 0, 0};
        const auto word = [&f](uint32_t w) { f.push_back(uint8_t(w)), f.push_back(uint8_t(w >> 8)); };
        word(tag), word(2), word(48000), word(0), word(0), word(0), word(bits / 4), word(bits), word(22), word(bits), word(3), word(0), word(sub);
        f.resize(20 + 40);
        for (const char ch : {'d', 'a', 't', 'a'}) f.push_back(uint8_t(ch));
        word(uint32_t(data.size())), word(0);
        f.insert(f.end(), data);
        return f;
    };
    const auto deep = mixer::read_wav(wide(1, 24, 0, {0, 0, 0x40, 0, 0, 0xC0}), &why);
    CHECK(deep && deep->frames == 1 && deep->bits == 16 && deep->bytes == (std::vector<uint8_t>{0, 0x40, 0, 0xC0}));
    const auto floats = mixer::read_wav(wide(0xFFFE, 32, 3, {0, 0, 0, 0x3F, 0, 0, 0, 0}), &why);
    CHECK(floats && floats->frames == 1 && floats->bytes == (std::vector<uint8_t>{0, 0x40, 0, 0}));
    if (floats) {
        const auto one = mixer::as_mono_pcm(floats);
        CHECK(one->channels == 1 && one->frames == 1 && one->bytes == (std::vector<uint8_t>{0, 0x20}));
    }

    // IMA ADPCM, worked out by hand: the steps 7, 16, 34, 73 and 157 and what they come to.
    std::vector<uint8_t> blocks = {'R', 'I', 'F', 'F', 72, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 20, 0, 0, 0,
                                   17,  0,   1,   0,   0x22, 0x56, 0, 0, 0x22, 0x2B, 0, 0, 8, 0, 4, 0, 2, 0, 9, 0,
                                   'f', 'a', 'c', 't', 4, 0, 0, 0, 7, 0, 0, 0, 'd', 'a', 't', 'a', 16, 0, 0, 0,
                                   0, 0, 0, 0, 0x77, 0x77, 0x0F, 0, 100, 0, 0, 0, 0x07, 0, 0, 0};
    const auto small = mixer::read_sound(blocks, &why);
    CHECK(small && small->adpcm && small->frames == 18);  // (whatever the file's "fact" says)
    int16_t samples[2 * 18] = {};
    if (small) mixer::decode(*small, 0, 18, samples);
    constexpr int kFirst[6] = {0, 11, 41, 104, 240, -53};
    for (int i = 0; i < 6; ++i) CHECK(samples[2 * i] == kFirst[i] && samples[2 * i + 1] == kFirst[i]);
    CHECK(samples[2 * 9] == 100 && samples[2 * 10] == 111);
    mixer::remove_voice(v);
}

// A FLAC file FFmpeg made, in blocks of 576: what went into it comes out, to the bit. And a sound mixed as loud as another.
constexpr uint8_t kFlacFile[] = {
    102, 76, 97, 67, 128, 0, 0, 34, 2, 64, 2, 64, 0, 2, 133, 0, 4, 37, 7, 208, 2, 240, 0, 0,
    5, 220, 103, 43, 168, 189, 31, 178, 10, 110, 204, 248, 93, 168, 46, 99, 163, 16, 255, 248, 40, 152, 0, 209,
    71, 130, 238, 3, 74, 131, 167, 4, 3, 243, 18, 162, 227, 8, 18, 119, 249, 204, 84, 105, 166, 154, 113, 199,
    28, 121, 231, 158, 120, 131, 96, 193, 131, 22, 44, 88, 177, 100, 200, 0, 107, 31, 144, 98, 195, 135, 22, 41,
    238, 255, 255, 250, 82, 148, 173, 107, 90, 218, 214, 154, 0, 110, 19, 83, 175, 90, 181, 106, 229, 203, 151, 47,
    94, 189, 122, 246, 6, 193, 131, 6, 44, 88, 177, 98, 201, 144, 0, 134, 36, 109, 147, 14, 28, 88, 167, 187,
    255, 255, 233, 74, 82, 181, 173, 107, 107, 90, 104, 1, 24, 175, 235, 21, 171, 86, 174, 92, 185, 114, 245, 235,
    215, 175, 96, 84, 8, 16, 34, 68, 137, 18, 36, 137, 0, 0, 14, 195, 78, 237, 142, 57, 101, 61, 223, 255,
    255, 74, 82, 149, 173, 107, 91, 90, 211, 64, 23, 152, 244, 100, 181, 106, 213, 203, 151, 46, 92, 189, 122, 245,
    236, 10, 129, 2, 4, 72, 145, 34, 68, 145, 32, 0, 3, 51, 233, 241, 142, 57, 101, 61, 221, 255, 255, 74,
    82, 149, 173, 107, 91, 90, 182, 128, 0, 54, 91, 162, 142, 186, 235, 207, 60, 243, 207, 190, 251, 228, 10, 129,
    2, 4, 72, 145, 34, 68, 145, 32, 0, 5, 106, 172, 214, 56, 229, 148, 247, 119, 255, 253, 41, 74, 86, 181,
    173, 109, 106, 218, 0, 1, 117, 16, 44, 235, 174, 188, 243, 207, 60, 251, 239, 190, 64, 168, 16, 32, 64, 137,
    18, 36, 73, 18, 0, 0, 142, 191, 185, 142, 57, 101, 61, 221, 255, 255, 74, 82, 148, 173, 107, 91, 90, 182,
    128, 0, 153, 230, 44, 58, 235, 175, 60, 243, 207, 62, 251, 239, 144, 42, 4, 8, 16, 34, 68, 137, 18, 68,
    128, 0, 236, 133, 151, 113, 199, 44, 167, 187, 191, 255, 233, 74, 82, 149, 173, 107, 107, 86, 208, 0, 124, 50,
    74, 211, 174, 186, 243, 207, 60, 243, 239, 190, 249, 2, 160, 64, 129, 2, 36, 72, 145, 36, 72, 0, 25, 141,
    73, 63, 142, 57, 101, 61, 221, 255, 255, 74, 82, 148, 173, 107, 91, 90, 182, 128, 6, 192, 153, 203, 142, 186,
    235, 207, 60, 243, 207, 190, 251, 228, 10, 129, 2, 4, 8, 145, 34, 68, 145, 32, 0, 172, 21, 156, 35, 142,
    57, 101, 61, 221, 255, 255, 74, 82, 148, 173, 107, 91, 90, 182, 128, 11, 128, 240, 173, 231, 93, 117, 231, 158,
    121, 231, 223, 125, 242, 5, 64, 129, 2, 4, 72, 145, 34, 72, 144, 0, 140, 15, 197, 137, 227, 142, 89, 79,
    119, 127, 255, 210, 148, 165, 43, 90, 214, 214, 173, 160, 4, 192, 25, 31, 144, 117, 215, 94, 121, 231, 158, 125,
    247, 223, 32, 84, 8, 16, 32, 68, 137, 18, 36, 137, 0, 59, 0, 212, 124, 174, 56, 229, 149, 31, 232, 147,
    214, 239, 185, 111, 137, 252, 196, 136, 249, 1, 5, 3, 125, 139, 21, 33, 75, 107, 200, 40, 195, 79, 16, 40,
    96, 211, 110, 229, 211, 199, 175, 200, 72, 137, 9, 128, 4, 17, 251, 254, 44, 87, 174, 88, 51, 10, 114, 145,
    149, 59, 235, 121, 38, 158, 44, 120, 75, 101, 0, 41, 31, 215, 35, 68, 141, 42, 117, 10, 149, 173, 94, 193,
    147, 70, 166, 221, 195, 167, 143, 95, 144, 145, 18, 18, 128, 22, 68, 205, 119, 49, 94, 185, 96, 204, 41, 204,
    70, 84, 239, 173, 164, 154, 120, 177, 225, 45, 148, 1, 168, 150, 145, 50, 36, 105, 83, 168, 84, 173, 106, 246,
    12, 154, 53, 54, 238, 29, 60, 122, 252, 132, 136, 144, 148, 1, 196, 177, 102, 182, 43, 215, 44, 25, 133, 57,
    136, 202, 157, 245, 180, 147, 79, 22, 60, 37, 82, 128, 0, 18, 28, 182, 202, 73, 170, 179, 13, 54, 235, 228,
    9, 19, 42, 109, 220, 58, 120, 245, 249, 1, 17, 33, 40, 2, 75, 52, 90, 24, 175, 92, 176, 103, 20, 230,
    35, 42, 111, 214, 210, 77, 60, 88, 208, 149, 74, 0, 1, 226, 84, 92, 69, 53, 86, 97, 166, 221, 120, 129,
    34, 101, 77, 187, 135, 78, 222, 191, 32, 34, 36, 37, 0, 195, 202, 100, 172, 88, 46, 88, 51, 138, 115, 17,
    213, 55, 235, 105, 37, 158, 44, 104, 74, 165, 0, 1, 165, 152, 125, 20, 213, 89, 134, 155, 117, 226, 4, 137,
    149, 54, 238, 29, 59, 122, 252, 128, 136, 144, 148, 7, 152, 24, 34, 98, 193, 114, 193, 156, 83, 152, 142, 169,
    191, 91, 73, 44, 241, 99, 66, 85, 40, 0, 22, 62, 141, 36, 83, 85, 102, 25, 109, 215, 136, 18, 38, 84,
    219, 56, 116, 237, 235, 242, 2, 34, 50, 80, 20, 121, 242, 131, 139, 5, 203, 6, 113, 68, 49, 29, 83, 126,
    150, 146, 89, 226, 198, 132, 170, 48, 0, 72, 50, 213, 84, 83, 81, 102, 25, 109, 215, 136, 17, 38, 84, 219,
    56, 116, 237, 235, 226, 2, 34, 50, 80, 52, 178, 163, 71, 197, 130, 229, 163, 56, 162, 24, 142, 168, 191, 75,
    73, 44, 241, 35, 66, 85, 24, 0, 240, 18, 41, 97, 20, 212, 89, 134, 91, 113, 226, 4, 73, 149, 54, 206,
    29, 59, 122, 248, 128, 136, 140, 148, 8, 37, 117, 137, 185, 48, 92, 180, 103, 20, 67, 21, 213, 23, 233, 105,
    37, 158, 36, 104, 74, 163, 0, 52, 3, 135, 173, 162, 154, 139, 48, 203, 110, 60, 64, 137, 50, 166, 217, 195,
    151, 111, 95, 16, 17, 17, 146, 130, 216, 150, 217, 79, 38, 11, 150, 140, 226, 136, 98, 186, 162, 253, 45, 121,
    103, 137, 26, 18, 168, 192, 22, 0, 84, 94, 242, 41, 168, 178, 236, 182, 227, 196, 8, 147, 40, 109, 156, 57,
    118, 245, 241, 1, 9, 25, 40, 115, 31, 95, 172, 228, 193, 114, 208, 108, 36, 255, 248, 40, 152, 1, 214, 71,
    137, 166, 9, 73, 136, 237, 8, 144, 243, 16, 191, 107, 223, 5, 61, 255, 252, 83, 90, 214, 214, 181, 175, 123,
    222, 73, 36, 181, 48, 176, 4, 140, 248, 48, 98, 197, 139, 22, 76, 153, 50, 102, 205, 155, 66, 168, 80, 161,
    82, 165, 74, 150, 44, 88, 2, 176, 0, 140, 146, 89, 231, 158, 115, 74, 82, 149, 173, 109, 107, 90, 247, 189,
    228, 146, 75, 83, 28, 0, 233, 183, 6, 12, 88, 177, 98, 201, 147, 38, 76, 217, 179, 104, 85, 10, 20, 42,
    84, 169, 82, 197, 139, 0, 140, 0, 23, 150, 75, 60, 243, 206, 105, 74, 82, 181, 173, 173, 107, 94, 247, 188,
    146, 73, 106, 34, 64, 12, 29, 112, 96, 197, 139, 22, 44, 153, 50, 100, 205, 155, 54, 102, 209, 163, 70, 173,
    90, 181, 108, 217, 176, 182, 2, 218, 148, 88, 241, 227, 199, 52, 165, 41, 90, 214, 182, 181, 175, 123, 222, 73,
    36, 181, 19, 0, 4, 207, 120, 48, 96, 197, 139, 22, 76, 153, 50, 102, 205, 155, 51, 104, 209, 163, 86, 173,
    90, 182, 108, 216, 230, 1, 29, 98, 44, 88, 241, 227, 154, 82, 148, 173, 107, 91, 90, 215, 189, 239, 36, 146,
    90, 139, 192, 7, 100, 28, 24, 48, 98, 197, 139, 38, 76, 153, 51, 102, 205, 153, 180, 104, 209, 171, 86, 173,
    91, 54, 108, 75, 0, 230, 193, 22, 44, 120, 241, 205, 41, 74, 86, 181, 173, 173, 107, 222, 247, 146, 73, 45,
    69, 64, 1, 137, 39, 6, 12, 24, 177, 98, 201, 147, 38, 76, 217, 179, 102, 109, 26, 52, 106, 213, 171, 86,
    205, 155, 49, 128, 47, 179, 69, 139, 30, 60, 115, 74, 82, 149, 173, 107, 107, 90, 247, 189, 228, 146, 75, 81,
    208, 0, 78, 79, 193, 131, 6, 44, 88, 178, 100, 201, 147, 54, 108, 217, 155, 70, 141, 26, 181, 106, 213, 179,
    102, 200, 128, 4, 150, 200, 177, 99, 199, 142, 105, 74, 82, 181, 173, 109, 107, 94, 247, 188, 146, 73, 106, 48,
    0, 15, 74, 184, 48, 96, 197, 139, 22, 76, 153, 50, 102, 205, 155, 51, 104, 209, 163, 70, 173, 90, 182, 108,
    217, 176, 0, 234, 229, 22, 44, 120, 241, 205, 41, 74, 86, 181, 173, 173, 107, 222, 247, 146, 73, 45, 70, 152,
    1, 241, 14, 230, 12, 24, 177, 98, 201, 147, 38, 76, 217, 179, 102, 109, 26, 52, 104, 213, 171, 86, 205, 155,
    54, 0, 19, 82, 32, 69, 143, 30, 57, 165, 41, 74, 214, 181, 181, 173, 107, 222, 242, 73, 37, 168, 211, 0,
    42, 87, 173, 131, 6, 44, 88, 177, 100, 201, 147, 54, 108, 217, 149, 66, 133, 10, 21, 42, 84, 177, 98, 197,
    128, 0, 2, 95, 38, 150, 121, 231, 63, 74, 82, 181, 173, 109, 107, 90, 247, 188, 146, 73, 92, 115, 0, 0,
    22, 105, 130, 4, 8, 145, 34, 68, 145, 34, 68, 201, 147, 38, 71, 135, 148, 13, 182, 24, 136, 43, 79, 49,
    5, 198, 200, 80, 109, 95, 203, 197, 76, 82, 81, 174, 122, 138, 172, 186, 68, 153, 117, 86, 3, 192, 1, 178,
    93, 164, 162, 204, 52, 219, 175, 145, 38, 84, 185, 147, 118, 245, 241, 1, 17, 33, 49, 65, 81, 96, 246, 11,
    234, 149, 52, 100, 193, 113, 24, 81, 14, 98, 210, 141, 115, 212, 85, 101, 215, 201, 151, 85, 96, 104, 0, 8,
    21, 241, 37, 22, 97, 150, 221, 124, 137, 50, 165, 204, 155, 183, 143, 136, 8, 137, 9, 138, 10, 139, 5, 80,
    36, 173, 82, 209, 147, 5, 196, 97, 68, 57, 171, 74, 53, 207, 81, 85, 150, 223, 38, 93, 85, 130, 192, 0,
    42, 99, 212, 148, 89, 118, 91, 117, 242, 36, 202, 151, 50, 110, 158, 62, 32, 34, 36, 38, 40, 42, 43, 54,
    129, 205, 138, 134, 140, 152, 46, 35, 10, 33, 237, 90, 81, 174, 122, 138, 171, 182, 249, 50, 234, 172, 36, 0,
    1, 163, 159, 36, 162, 171, 178, 219, 175, 145, 38, 84, 185, 131, 116, 241, 241, 1, 17, 33, 49, 65, 73, 89,
    20, 5, 214, 137, 218, 50, 96, 184, 140, 40, 151, 181, 105, 70, 185, 234, 41, 174, 219, 228, 203, 170, 179, 192,
    0, 15, 159, 253, 36, 213, 93, 150, 221, 124, 137, 50, 165, 140, 27, 167, 143, 136, 8, 137, 9, 137, 202, 74,
    215, 64, 35, 183, 76, 209, 147, 5, 196, 97, 100, 189, 171, 74, 53, 207, 126, 154, 237, 190, 76, 186, 171, 104,
    0, 0, 80, 74, 130, 41, 170, 187, 45, 186, 249, 18, 101, 11, 24, 55, 79, 31, 16, 17, 18, 18, 147, 148,
    149, 165, 0, 113, 118, 149, 163, 38, 11, 136, 210, 201, 123, 86, 148, 107, 157, 253, 53, 219, 124, 153, 117, 87,
    96, 0, 0, 200, 181, 20, 83, 85, 118, 91, 117, 242, 36, 138, 22, 48, 110, 158, 62, 32, 34, 35, 37, 39,
    41, 43, 114, 0, 91, 124, 145, 163, 38, 11, 200, 210, 201, 123, 86, 148, 107, 125, 253, 53, 219, 124, 153, 118,
    215, 100, 0, 184, 167, 146, 20, 105, 83, 169, 86, 181, 123, 6, 77, 27, 56, 55, 79, 31, 16, 16, 145, 146,
    147, 148, 149, 150, 128, 8, 164, 40, 218, 50, 98, 188, 141, 44, 151, 181, 105, 70, 119, 223, 211, 93, 183, 201,
    151, 109, 59, 64, 11, 200, 56, 162, 70, 149, 58, 149, 107, 87, 48, 100, 209, 179, 131, 116, 241, 243, 242, 18,
    50, 82, 114, 146, 178, 208, 2, 234, 196, 236, 217, 177, 94, 70, 150, 75, 218, 180, 161, 59, 239, 233, 174, 219,
    228, 202, 170, 149, 160, 0, 3, 109, 250, 154, 106, 174, 203, 110, 60, 64, 145, 66, 198, 13, 211, 199, 175, 200,
    72, 201, 73, 202, 74, 203, 64, 29, 119, 84, 201, 155, 21, 228, 105, 100, 189, 171, 82, 19, 190, 254, 154, 237,
    190, 68, 170, 169, 90, 0, 0, 93, 150, 147, 77, 85, 217, 105, 199, 136, 18, 40, 88, 192, 122, 233, 255, 248,
    120, 152, 2, 1, 91, 16, 71, 137, 6, 9, 98, 137, 191, 10, 27, 243, 20, 30, 219, 251, 29, 13, 244, 240,
    5, 68, 137, 18, 36, 137, 18, 0, 0, 19, 128, 177, 46, 113, 65, 4, 16, 195, 12, 49, 199, 28, 114, 203,
    44, 243, 207, 61, 52, 211, 72, 0, 1, 96, 51, 96, 195, 142, 58, 235, 175, 60, 243, 207, 190, 251, 228, 8,
    16, 34, 68, 137, 18, 68, 137, 0, 0, 63, 6, 19, 243, 20, 16, 65, 12, 48, 195, 28, 113, 199, 44, 178,
    207, 60, 243, 211, 77, 52, 128, 0, 36, 27, 228, 219, 142, 58, 235, 175, 60, 243, 207, 190, 251, 228, 8, 16,
    32, 68, 137, 18, 68, 137, 0, 0, 110, 52, 219, 248, 160, 130, 8, 97, 134, 24, 227, 142, 57, 101, 150, 121,
    231, 158, 154, 105, 164, 0, 7, 142, 233, 125, 199, 29, 117, 215, 158, 121, 231, 223, 125, 242, 4, 8, 16, 34,
    68, 137, 34, 68, 128, 0, 94, 217, 146, 120, 160, 130, 8, 97, 134, 24, 227, 142, 57, 101, 150, 89, 231, 158,
    154, 105, 164, 0, 13, 34, 78, 73, 199, 29, 117, 215, 94, 121, 231, 223, 125, 242, 4, 8, 16, 34, 68, 137,
    34, 68, 128, 0, 158, 83, 5, 177, 65, 4, 16, 67, 12, 49, 199, 28, 114, 203, 44, 179, 207, 61, 52, 211,
    72, 0, 44, 124, 74, 89, 199, 29, 117, 215, 94, 121, 231, 223, 125, 242, 4, 8, 16, 34, 68, 137, 34, 68,
    128, 3, 242, 17, 115, 88, 160, 130, 8, 33, 134, 24, 227, 142, 57, 101, 150, 89, 231, 158, 154, 105, 164, 0,
    36, 29, 8, 76, 184, 227, 174, 186, 235, 207, 60, 251, 239, 190, 64, 129, 2, 4, 72, 145, 36, 72, 144, 0,
    220, 126, 21, 59, 138, 8, 32, 130, 24, 97, 141, 30, 25, 80, 56, 104, 124, 97, 15, 252, 196, 209, 23, 173,
    6, 249, 124, 178, 1, 89, 54, 112, 241, 241, 17, 32, 0, 2, 80, 46, 75, 55, 157, 113, 166, 87, 89, 68,
    209, 65, 12, 179, 215, 110, 57, 239, 207, 127, 161, 0, 0, 100, 24, 186, 250, 74, 42, 179, 12, 182, 227, 207,
    145, 36, 76, 169, 99, 6, 77, 156, 60, 124, 64, 72, 0, 3, 208, 218, 184, 126, 235, 141, 50, 186, 202, 38,
    146, 8, 101, 158, 187, 113, 207, 94, 123, 253, 8, 0, 5, 70, 232, 19, 73, 69, 86, 97, 150, 220, 121, 242,
    36, 137, 149, 44, 96, 201, 179, 135, 143, 136, 9, 0, 0, 212, 251, 10, 126, 235, 141, 50, 186, 202, 38, 146,
    8, 101, 158, 187, 113, 207, 94, 123, 253, 8, 0, 8, 191, 145, 116, 147, 85, 102, 25, 109, 199, 159, 32, 72,
    153, 82, 198, 12, 155, 56, 116, 248, 128, 144, 0, 22, 166, 85, 143, 221, 113, 166, 87, 89, 84, 210, 65, 12,
    179, 215, 109, 249, 235, 207, 127, 161, 0, 7, 92, 106, 218, 73, 170, 179, 12, 182, 227, 175, 144, 36, 76, 169,
    99, 6, 77, 28, 58, 124, 64, 72, 0, 18, 230, 73, 207, 221, 113, 166, 88, 89, 84, 210, 65, 12, 179, 211,
    109, 249, 235, 207, 127, 161, 0, 13, 12, 23, 190, 146, 106, 172, 195, 45, 184, 235, 228, 9, 19, 42, 88, 193,
    147, 71, 14, 159, 16, 18, 0, 30, 149, 136, 16, 253, 215, 26, 101, 133, 149, 77, 36, 16, 203, 61, 54, 223,
    158, 188, 247, 250, 16, 1, 96, 84, 86, 77, 36, 213, 89, 134, 90, 113, 215, 200, 18, 38, 84, 177, 115, 38,
    142, 29, 62, 32, 36, 0, 106, 17, 142, 148, 253, 215, 27, 101, 133, 149, 76, 192, 42,
};
void test_flac() {
    namespace mixer = win::mixer;
    std::string why;
    const auto sound = mixer::read_sound(kFlacFile, &why);
    CHECK(sound && sound->flac && sound->channels == 2 && sound->rate == 32000 && sound->frames == 1500);
    if (!sound) return;
    std::vector<int16_t> all(3000);
    mixer::decode(*sound, 0, 1500, all.data());
    bool same = true;
    for (int n = 0; n < 1500; ++n) {
        const int t = n * 37 % 2000, v = (t < 1000 ? t : 2000 - t) * 20;
        same = same && all[size_t(2 * n)] == v && all[size_t(2 * n + 1)] == v / 2 - 3000;
    }
    CHECK(same);
    std::vector<uint8_t> bad(std::begin(kFlacFile), std::end(kFlacFile));
    for (size_t i = 60; i < bad.size(); i += 41) bad[i] = uint8_t(bad[i] * 7 + i);
    bad.resize(bad.size() - 30);
    if (const auto s = mixer::read_sound(bad, &why); s && s->frames) mixer::decode(*s, 0, s->frames, all.data());

    auto quiet = std::make_shared<mixer::Sound>(), loud = std::make_shared<mixer::Sound>();
    for (int n = 0; n < 4000; ++n) {
        const int v = n & 32 ? 1000 : -1000;
        for (const int w : {v, v >> 8}) quiet->bytes.push_back(uint8_t(w));
        for (const int w : {4 * v, (4 * v) >> 8}) loud->bytes.push_back(uint8_t(w));
    }
    quiet->frames = loud->frames = 4000;
    mixer::as_loud_as(loud, *quiet);
    CHECK(loud->level > 0.249f && loud->level < 0.251f && quiet->level == 1);
}

// MP3 files against what FFmpeg makes of them; and one decoded from the middle against the whole.
void test_mp3() {
    namespace mixer = win::mixer;
    std::string why;
    const auto compare = [&](std::span<const uint8_t> file, uint32_t channels, uint32_t rate, uint32_t frames,
                             std::span<const int16_t> heard) {
        const auto sound = mixer::read_sound(file, &why);
        CHECK(sound && sound->channels == channels && sound->rate == rate && sound->frames == frames);
        if (!sound) return;
        std::vector<int16_t> all(2 * size_t(frames)), part(2 * 700);
        mixer::decode(*sound, 0, frames, all.data());
        int worst = 0;
        for (size_t i = 0; i < heard.size(); ++i)
            worst = std::max(worst, std::abs(all[2 * 53 * (i / channels) + i % channels] - heard[i]));
        CHECK(worst <= 1);
        mixer::decode(*sound, frames / 2, 700, part.data());
        CHECK(std::equal(part.begin(), part.end(), all.begin() + 2 * std::ptrdiff_t(frames / 2)));
        // Damaged files give something, or nothing, but no more than that.
        std::vector<uint8_t> bad(file.begin(), file.end());
        for (size_t i = 200; i < bad.size(); i += 97) bad[i] = uint8_t(bad[i] * 7 + i);
        bad.resize(bad.size() - 50);
        if (const auto s = mixer::read_sound(bad, &why); s && s->frames)
            mixer::decode(*s, 0, s->frames / 2, all.data());
    };
    compare(kStereoFile, 2, 44100, kStereoFrames, kStereoHeard);
    compare(kMonoFile, 1, 22050, kMonoFrames, kMonoHeard);
    CHECK(!mixer::read_sound(std::vector<uint8_t>(5000, 0x41), &why) && why == "no MPEG layer III sound in it");
}

std::vector<float> recorded(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::vector<char> bytes((std::istreambuf_iterator<char>(f)), {});
    std::vector<float> v(bytes.size() > 56 ? (bytes.size() - 56) / 4 : 0);
    if (!v.empty()) std::memcpy(v.data(), bytes.data() + 56, v.size() * 4);
    return v;
}

// The sound of a run written down: the whole mix, and as the sum of its voices.
void test_recording() {
    namespace mixer = win::mixer;
    const auto file = g_folder / "sound.wav";
    std::string why;
    CHECK(mixer::record(file, true, &why));
    const auto sound = mixer::read_wav(tone_file(), &why);
    const mixer::Voice a = mixer::add_voice(), b = mixer::add_voice();
    for (const mixer::Voice v : {a, b})
        mixer::set_sound(v, sound), mixer::set_rate(v, 48000), mixer::set_gains(v, 1, 0.5f);
    mixer::start(a);
    k32("Sleep", {40});
    mixer::start(b);
    k32("Sleep", {40});
    mixer::pause(true);
    mixer::pause(false);
    k32("Sleep", {100});
    mixer::remove_voice(a), mixer::remove_voice(b);
    const mixer::Statistics s = mixer::finish_record();
    CHECK(s.peak > 0.49f && s.peak < 0.53f && !s.clipped);
    const std::vector<float> mix = recorded(file);
    CHECK(mix.size() / 2 >= 8000 && mix.size() / 2 <= 9000);
    CHECK(std::ranges::count(mix, 0.5f) > 500 && std::ranges::count(mix, 0.25f) > 2000);
    const std::vector<float> one = recorded(g_folder / ("sound-" + std::to_string(a) + ".wav"));
    CHECK(one.size() / 2 >= 4800 && one.size() / 2 < 5400 && one[2000] == 0.25f);
    std::ifstream f(g_folder / "sound.txt");
    const std::string log((std::istreambuf_iterator<char>(f)), {});
    CHECK(log.find("start " + std::to_string(a)) != std::string::npos && log.find("pause") != std::string::npos);
    CHECK(log.find("ended " + std::to_string(b)) != std::string::npos);
}

// What the settings menu does to the mix, and the game's driver closed and opened again: each by a fade, never a step.
void test_player_settings() {
    namespace mixer = win::mixer;
    const auto file = g_folder / "settings.wav";
    std::string why;
    CHECK(mixer::record(file, false, &why));
    std::vector<int16_t> sides(2 * 200000);
    for (size_t i = 0; i < sides.size(); i += 2) sides[i] = 16384, sides[i + 1] = -8192;
    const auto sound = mixer::read_wav(wav_file(sides, 2), &why);
    const mixer::Voice v = mixer::add_voice();
    mixer::set_sound(v, sound), mixer::set_rate(v, 48000), mixer::set_gains(v, 1, 1), mixer::start(v);
    const auto wait = [] { k32("Sleep", {50}), mixer::catch_up(); };
    wait();
    mixer::set_volume(0), wait();  // muted
    mixer::set_volume(0.5f), wait();
    mixer::set_volume(1), mixer::set_sides(true, 0), wait();
    mixer::set_sides(false, 0.5f), wait();
    mixer::set_sides(false, -1), wait();
    mixer::set_sides(false, 0), wait();
    mixer::pause(true), k32("Sleep", {500});
    mixer::pause(false), wait();
    mixer::remove_voice(v), wait();
    mixer::finish_record();
    const std::vector<float> mix = recorded(file);
    std::vector<std::pair<float, float>> levels;  // those that held for 20 ms
    size_t held = 0;
    for (size_t i = 2; i < mix.size(); i += 2) {
        held = mix[i] == mix[i - 2] && mix[i + 1] == mix[i - 1] ? held + 1 : 0;
        const std::pair now{mix[i], mix[i + 1]};
        if (held == 960 && (levels.empty() || levels.back() != now)) levels.push_back(now);
    }
    const std::vector<std::pair<float, float>> expected = {{0.5f, -0.25f},   {0.0f, 0.0f},  {0.25f, -0.125f},
                                                           {0.125f, 0.125f}, {0.25f, -0.25f}, {0.5f, 0.0f},
                                                           {0.5f, -0.25f},   {0.0f, 0.0f}};
    CHECK(levels.size() == expected.size());
    if (levels.size() == expected.size())
        for (size_t i = 0; i < levels.size(); ++i)
            CHECK(levels[i].first == expected[i].first && levels[i].second == expected[i].second);
    // (But where the sound itself starts.)
    float steepest = 0;
    for (size_t i = 2 * 512; i < mix.size(); ++i) steepest = std::max(steepest, std::abs(mix[i] - mix[i - 2]));
    CHECK(steepest < 0.003f);
}

}  // namespace

// A saved game: beside its place while it is written, in it once it is closed, and the one before kept.
void test_saves() {
    const auto folder = g_folder / "user" / "documents" / "My Games" / "Pirates" / "Game";
    const auto save = folder / "one.pirates_savegame";
    k32("CreateDirectoryA", {text("C:\\My Documents\\My Games"), 0});
    k32("CreateDirectoryA", {text("C:\\My Documents\\My Games\\Pirates"), 0});
    k32("CreateDirectoryA", {text("C:\\My Documents\\My Games\\Pirates\\Game"), 0});
    const auto write = [&](const char* words) {
        const uint32_t f = crt("fopen", {text("C:\\My Documents\\My Games\\Pirates\\Game\\one.pirates_savegame"), text("wb")});
        CHECK(f != 0);
        crt("fwrite", {text(words), 1, uint32_t(std::strlen(words)), f});
        crt("fflush", {f});
        return f;
    };
    const uint32_t first = write("first");
    CHECK(!std::filesystem::exists(save));
    crt("fclose", {first});
    // (The game sees it at once, whether or not it is in its place yet.)
    CHECK(k32("GetFileAttributesA", {text("C:\\My Documents\\My Games\\Pirates\\Game\\one.pirates_savegame")}) != 0xFFFFFFFFu);
    CHECK(std::filesystem::exists(save) && std::filesystem::file_size(save) == 5);
    const uint32_t second = write("the second");
    CHECK(std::filesystem::file_size(save) == 5);
    crt("fclose", {second});
    platform::file_writes().wait();
    CHECK(std::filesystem::file_size(save) == 10);
    size_t kept = 0;
    for (const auto& e : std::filesystem::recursive_directory_iterator(g_folder / "user" / "save-history"))
        if (e.is_regular_file() && e.file_size() == 5) ++kept;
    CHECK(kept == 1);
#if defined(_WIN32)
    // A save that can't be written (here a locked range): the one before stays.
    std::FILE* const held = open_file(platform::saves::being_written(save), "wb");
    CHECK(held && _locking(_fileno(held), _LK_NBLCK, 100) == 0);
    const uint32_t third =
        crt("fopen", {text("C:\\My Documents\\My Games\\Pirates\\Game\\one.pirates_savegame"), text("wb")});
    crt("fwrite", {text("the third one"), 1, 13, third});
    // (It stays in memory: the game hears of no failure, and it is written once it can be.)
    CHECK(int32_t(crt("fclose", {third})) == 0);
    platform::file_writes().wait();
    if (held) std::fclose(held);
    CHECK(std::filesystem::file_size(save) == 10 && platform::saves::take_notes().size() == 1);
    win::finish();
    CHECK(std::filesystem::file_size(save) == 13);
#endif
    platform::saves::take_notes();
    // One that is damaged isn't there to read, but is to write over.
    const auto open = [&](uint32_t access, uint32_t how) {
        return k32("CreateFileA", {text("C:\\My Documents\\My Games\\Pirates\\Game\\one.pirates_savegame"), access, 1, 0, how, 0x80, 0});
    };
    CHECK(open(0x80000000u, 3) == 0xFFFFFFFFu);
    CHECK(platform::saves::take_notes().size() == 1);
    {
        std::ofstream out(save, std::ios::binary);
        out << std::string("\x0F\0\0\0Anne|(x)|a|1660", 19) << std::string(1'000'000, '\1');
    }
    // The disk full part way through the next: the one there whole, the player told, and the new one written once there
    // is room.
    const auto whole = std::filesystem::file_size(save);
    platform::leave_room(1000);
    const uint32_t cut = open(0x40000000u, 2), block = room(4096), done = room(4);
    CHECK(cut != 0xFFFFFFFFu);
    CHECK(k32("WriteFile", {cut, block, 600, done, 0}) == 1 && ld32(g_c, done) == 600);
    CHECK(k32("WriteFile", {cut, block, 4096, done, 0}) == 1 && ld32(g_c, done) == 4096);
    k32("CloseHandle", {cut});
    win::finish();
    CHECK(std::filesystem::file_size(save) == whole && platform::saves::take_notes().size() == 1);
    std::string earlier;
    CHECK(platform::read_file(save, earlier));
    platform::leave_room({});
    win::finish();
    CHECK(std::filesystem::file_size(save) == 4696 && platform::saves::take_notes().size() == 1);
    CHECK(platform::atomic_write(save, earlier));
    size_t beside = 0;
    for (const auto& e : std::filesystem::directory_iterator(folder)) beside += e.is_regular_file();
    CHECK(beside == 1);
    // Names the game's letters don't have, and a Mac's file beside a save.
    for (const char8_t* name : {u8"\u0391\u03B2.pirates_savegame", u8"\u0393\u03B4.pirates_savegame", u8"._one.pirates_savegame"})
        CHECK(platform::atomic_write(folder / std::filesystem::path(name), earlier));
    const uint32_t data = room(320);
    const uint32_t search = k32("FindFirstFileA", {text("C:\\My Documents\\My Games\\Pirates\\Game\\*.pirates_savegame"), data});
    std::vector<std::string> names;
    do names.emplace_back(reinterpret_cast<const char*>(g_c.mem) + data + 44);
    while (k32("FindNextFileA", {search, data}));
    k32("FindClose", {search});
    std::ranges::sort(names);
    CHECK(names == (std::vector<std::string>{"__.pirates_savegame", "__~2.pirates_savegame", "one.pirates_savegame"}));
    const uint32_t greek = k32("CreateFileA", {text("C:\\My Documents\\My Games\\Pirates\\Game\\__.pirates_savegame"), 0x80000000u, 1, 0, 3, 0x80, 0});
    CHECK(greek != 0xFFFFFFFFu);
    k32("CloseHandle", {greek});
    const uint32_t good = open(0x80000000u, 3);
    CHECK(good != 0xFFFFFFFFu);
    k32("CloseHandle", {good});
}

// Under the menu the game's clock stands still, and goes on from there.
void test_pause() {
    const uint32_t before = k32("GetTickCount", {});
    win::pause_clock(true);
    sched::sleep_until(clock::now() + std::chrono::milliseconds(500));
    CHECK(k32("GetTickCount", {}) - before < 50);
    win::pause_clock(false);
    CHECK(k32("GetTickCount", {}) - before < 50);
    sched::sleep_until(clock::now() + std::chrono::milliseconds(100));
    CHECK(k32("GetTickCount", {}) - before >= 90);
}

// Committed pages are zeros, whether the host gives them new, kept or again.
void test_pages() {
    constexpr uint32_t kSmall = 0x20000, kLarge = 0x6000000;  // (over the 64 MB that are kept)
    for (const uint32_t size : {kSmall, kSmall, kLarge, kLarge}) {
        const uint32_t at = vm().reserve(0, size, 4, false);
        CHECK(at && vm().commit(at + 0x3000, 0x1000, 4));
        CHECK(vm().committed(at + 0x3FFF) && !vm().committed(at + 0x2FFF) && !vm().committed(at + 0x4000));
        st32(g_c, at + 0x3000, 7);
        CHECK(vm().commit(at, size, 4));  // around a page in use, which stays as it is
        CHECK(ld32(g_c, at + 0x3000) == 7u);
        for (uint32_t k = 0; k < size; k += 0x1000) {
            if (k != 0x3000) CHECK(ld32(g_c, at + k + 0x10) == 0u);
            st32(g_c, at + k + 0x10, 9);
        }
        CHECK(vm().decommit(at, 0x10000) && !vm().committed(at + 0x3000) && vm().committed(at + 0x10000));
        CHECK(vm().commit(at, 0x10000, 4));
        CHECK(ld32(g_c, at + 0x10) == 0u);
        CHECK(vm().release(at) && !vm().committed(at) && !vm().committed(at + size - 1));
    }
}

// Files as the host's mappings: what they hold, zeros after their end, and their places used again.
void test_mapped_files() {
    constexpr uint32_t kSize = 0x23456;
    const auto path = g_folder / "mapped.bin";
    std::vector<uint8_t> bytes(kSize);
    for (uint32_t k = 0; k < kSize; ++k) bytes[k] = uint8_t(k * 7 + (k >> 8));
    if (std::FILE* f = open_file(path, "wb")) std::fwrite(bytes.data(), 1, kSize, f), std::fclose(f);
    std::FILE* const f = open_file(path, "rb");
    CHECK(f != nullptr);
    if (!f) return;
    const auto holds = [&](uint32_t at, uint32_t from) {
        return at && std::memcmp(g_c.mem + at, bytes.data() + from, kSize - from) == 0 &&
               g_c.mem[at + kSize - from] == 0 && guest_readable(at, kSize - from);
    };
    std::array<uint32_t, 3> at{};
    for (int round = 0; round < 2; ++round) {
        for (uint32_t& a : at) a = map_guest_file(f, 0, kSize);
        if (!at[0]) break;  // (a Windows without them)
        CHECK(at[0] == kViewsLo && at[1] == kViewsLo + 0x30000 && at[2] == kViewsLo + 0x60000);
        for (const uint32_t a : at) CHECK(holds(a, 0));
        CHECK(unmap_guest_file(at[1]) && !unmap_guest_file(at[1]) && !guest_readable(at[1], 1));
        const uint32_t part = map_guest_file(f, 0x10000, kSize - 0x10000);
        CHECK(part == at[1] && holds(part, 0x10000) && holds(at[0], 0) && holds(at[2], 0));
        CHECK(unmap_guest_file(at[0]) && unmap_guest_file(at[2]) && unmap_guest_file(part));
    }
    CHECK(map_guest_file(f, 0x1000, 0x1000) == 0);
    std::fclose(f);
}

int main(int argc, char** argv) {
    // The same run every time, however busy the computer is; but the naps are ended in real time only.
    const bool naps = argc == 2 && std::string_view(argv[1]) == "--naps";
    if (!naps) clock::use_virtual();
    std::string error;
    g_c.mem = map_guest_ram(&error);
    g_c.mem_size = uint64_t(1) << 32;
    if (!g_c.mem) {
        std::printf("%s\n", error.c_str());
        return 2;
    }
    vm().init(g_c.mem, kUserLo, kUserHi, true);
    set_current(&g_c);
    g_folder = std::filesystem::temp_directory_path() /
               ("winhost_tests_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(g_folder / "game" / "Assets");
    std::filesystem::create_directories(g_folder / "user");
    if (std::FILE* f = open_file(g_folder / "game" / "Assets" / "large.bin", "wb")) {
        const std::vector<char> bytes(700000, 'a');
        std::fwrite(bytes.data(), 1, bytes.size(), f);
        std::fclose(f);
    }
    if (std::FILE* f = open_file(g_folder / "game" / "Assets" / "tone.wav", "wb")) {
        const std::vector<uint8_t> tone = tone_file();
        std::fwrite(tone.data(), 1, tone.size(), f);
        std::fclose(f);
    }
    if (std::FILE* f = open_file(g_folder / "game" / "Assets" / "long.wav", "wb")) {
        const std::vector<uint8_t> file = wav_file(std::vector<int16_t>(48000 * 12, 1000));
        std::fwrite(file.data(), 1, file.size(), f), std::fclose(f);
    }
    if (std::FILE* f = open_file(g_folder / "game" / "Assets" / "song.mp3", "wb"))
        std::fwrite(kMonoFile, 1, sizeof kMonoFile, f), std::fclose(f);
    if (std::FILE* f = open_file(g_folder / "game" / "Assets" / "hello.txt", "wb"))
        std::fputs("hello", f), std::fclose(f);
    win::Config config;
    config.game = g_folder / "game";
    config.user = g_folder / "user";
    win::register_all(config);
    sched::init_thread_block(g_c, 0x200000, 0);
    sched::init_main(g_c);
    if (argc == 3 && std::string_view(argv[1]) == "--cases") {
        std::FILE* f = std::fopen(argv[2], "wb");
        if (!f) return 2;
        CaseApi api{f};
        cases::run(api);
        std::fclose(f);
    } else if (naps) {
        test_naps();
        test_try_out();
    } else {
        test_pages();
        test_mapped_files();
        test_text();
        test_heap();
        test_mesh_work();
    test_read_ahead();
        test_files();
#if defined(_WIN32)
        test_failed_copies();
#endif
        test_saves();
        test_pause();
        test_registry();
        test_threads();
        test_windows();
        test_names();
        test_exceptions();
        test_miles();
        test_miles_laws();
        test_direct_sound();
        test_system();
        test_mixer();
        test_mp3();
    test_flac();
        test_recording();
        test_player_settings();
    }
    if (argc < 3) std::printf("%d checks, %d failed\n", g_checked, g_failed);
    win::finish();
    std::error_code ec;
    std::filesystem::remove_all(g_folder, ec);
    std::fflush(nullptr);
    std::_Exit(g_failed != 0);
}
