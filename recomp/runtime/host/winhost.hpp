// What the game and its lifted libraries import from Windows and Microsoft's
// C runtime, as native code: kernel32, user32, gdi32, advapi32, shell32,
// ole32, oleaut32, winmm, version, wtsapi32, msvcr71, msvcp71, and Miles
// (mss32). One file per group (win32_*.cpp, crt_*.cpp, miles_*.cpp); each
// registers its functions with the host's import registry (host.hpp).
//
// Nothing here reaches outside the player's own folder: no program, browser,
// shortcut or registry key of the host's is ever touched. What isn't
// implemented stops the game by name, as an unregistered import does.
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "host.hpp"

namespace qilin::host::win {

// ---- What the start-up gives the library.
struct Config {
    std::filesystem::path game;      // the game's folder, never written to
    std::filesystem::path user;      // the player's folder: saves, settings, the registry, files the game changes
    std::string program = "Pirates!.exe";
    std::string arguments;           // after the program's name on its command line
    uint16_t language = 0x0409;      // GetUserDefaultLangID
    uint32_t memory_mb = 1024;       // what GlobalMemoryStatus would report; the heap isn't limited to it
};
// Registers everything. Before the program is loaded.
void register_all(const Config& config);
const Config& config();
// The files written and the registry saved: at the program's orderly end, and when it stops with an error.
void finish();

// ---- Registration, one call per group (register_all makes them all).
void register_heap();        // win32_heap.cpp: Heap*, Virtual*, malloc, operator new
void register_files();       // win32_files.cpp
void register_registry();    // win32_registry.cpp
void register_kernel();      // win32_kernel.cpp: modules, threads, waits, time, locale
void register_user();        // win32_user.cpp: windows, messages, input, GDI
void register_com();         // win32_com.cpp: COM, OLE strings, the shell, version resources
void register_multimedia();  // win32_multimedia.cpp: mmio, joysticks, timeGetTime
void register_crt_text();    // crt_text.cpp: strings, characters, conversions
void register_crt_format();  // crt_format.cpp: printf and scanf
void register_crt_stdio();   // crt_stdio.cpp
void register_crt_math();    // crt_math.cpp
void register_crt_runtime(); // crt_runtime.cpp: start, exit, qsort, setjmp, C++ exceptions, SEH, std::string

struct Import {
    const char* name;
    HleFn fn;
};
void register_imports(const char* module, std::span<const Import> imports);

// ---- Small helpers.
[[noreturn]] void stop(const rt::Context& c, const std::string& why);  // rt::trap, naming the caller
// A line on stderr.
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 1, 2)))
#endif
void warn(const char* pattern, ...);
inline uint32_t u32(int32_t v) { return uint32_t(v); }
inline uint8_t* at(const rt::Context& c, uint32_t address) { return c.mem + address; }
// Guest bytes [address, address + size), checked against the address space's end.
uint8_t* range(const rt::Context& c, uint32_t address, uint64_t size);
std::string_view text_at(const rt::Context& c, uint32_t address);  // to its NUL, in guest memory
void put_text(rt::Context& c, uint32_t address, std::string_view text);  // with its NUL
void put64(rt::Context& c, uint32_t address, uint64_t v);
uint64_t get64(const rt::Context& c, uint32_t address);

// The thread's last error (its block's +0x34).
inline uint32_t last_error(const rt::Context& c) { return ld32(c, c.fs_base + 0x34); }
inline void set_last_error(rt::Context& c, uint32_t error) { st32(c, c.fs_base + 0x34, error); }
inline constexpr uint32_t kErrorFileNotFound = 2, kErrorPathNotFound = 3, kErrorAccessDenied = 5,
                          kErrorInvalidHandle = 6, kErrorNotEnoughMemory = 8, kErrorNoMoreFiles = 18,
                          kErrorSharingViolation = 32, kErrorHandleEof = 38, kErrorNotSupported = 50,
                          kErrorFileExists = 80, kErrorInvalidParameter = 87, kErrorInsufficientBuffer = 122,
                          kErrorInvalidName = 123, kErrorModNotFound = 126, kErrorProcNotFound = 127,
                          kErrorDirNotEmpty = 145, kErrorAlreadyExists = 183, kErrorMoreData = 234,
                          kErrorNoMoreItems = 259, kErrorDirectory = 267, kErrorNoToken = 1008,
                          kErrorInvalidFlags = 1004, kErrorNotOwner = 288, kErrorInvalidWindowHandle = 1400,
                          kErrorInvalidCursorHandle = 1402, kErrorClassAlreadyExists = 1410, kErrorClassNotFound = 1411,
                          kErrorTooManyPosts = 298, kErrorResourceNotFound = 1814;
// BOOL functions' failure: 0 with the error.
void fail(rt::Context& c, uint32_t error, uint32_t arg_bytes, uint32_t result = 0);

// Code page 1252, the game's: to and from UTF-8 and UTF-16. A character it hasn't is '?'.
char16_t wide_of(uint8_t ansi);
std::optional<uint8_t> ansi_of(char16_t wide);
std::string utf8_of_ansi(std::string_view ansi);
std::string ansi_of_utf8(std::string_view utf8);
// ASCII and 1252 letters without regard to case, as lstrcmpi and file names are compared.
uint8_t lower_ansi(uint8_t c);
uint8_t upper_ansi(uint8_t c);
bool same_name(std::string_view a, std::string_view b);

// ---- The heap (win32_heap.cpp), for natives that return allocated memory.
uint32_t heap_alloc(uint32_t bytes);  // 0: no room
void heap_free(uint32_t address);
uint32_t heap_realloc(rt::Context& c, uint32_t address, uint32_t bytes);
std::optional<uint32_t> heap_size(uint32_t address);

// ---- Files (win32_files.cpp): the guest's paths over the game's folder, which is only read, and the player's, where
// everything the game writes goes.
std::string full_path(std::string_view guest);  // "C:\\Pirates\\Assets\\x.wav": against the current directory
// The host's file for a guest path as it is now (the player's own copy first); empty if there's none.
std::filesystem::path host_file(std::string_view guest);
// Where a guest path is written: in the player's folder, its folders made and the game's file copied there when
// `keep` is set. Empty, with a Windows error, if it can't be.
std::filesystem::path host_file_for_writing(std::string_view guest, bool keep, uint32_t* error);
uint32_t delete_guest_file(std::string_view guest);  // 0 or the error
std::string program_path();                           // "C:\\Pirates\\Pirates!.exe"
// Told as the game begins to write a save, before anything of it is there.
void set_save_hook(void (*hook)(rt::Context& c));
std::string documents_path();                         // the guest's documents folder
std::string temp_path();                              // with its closing backslash
bool close_file_handle(uint32_t handle);              // files, mappings; false: not one of these
void finish_files();
// Tries once more to write the saves the disk had no room for: the name of one that still has none, or "".
std::string save_without_room();

void finish_registry();

// ---- Time (win32_kernel.cpp).
// Asked first when the game sleeps; true: it has waited so long already.
void set_sleep_hook(bool (*hook)(rt::Context& c, uint32_t ms));
// How long the sleep is to last that ends a round of a page or a cut, of `ms` in the game.
void set_nap_length(uint32_t (*length)(uint32_t ms));
// The game's function at game::at::kArchiveRead, whole. False: nothing was done, and its own is to run.
bool read_archive(rt::Context& c);
// Told when the game asks for the time (win32_multimedia.cpp).
void set_time_hook(void (*hook)(rt::Context& c));
uint64_t system_file_time();       // 100 ns since 1601, UTC
uint32_t tick_count();             // milliseconds since the start, plus a little
// How fast the time the game asks for goes on from now, in percent of the clock's; its sleeps stay as long. Its thread.
void set_game_speed(uint32_t percent);
// The same for the game's own question. Some of its loops (the tavern's, the
// dance's) wait for their time by asking and asking, without a Sleep: one
// that has the same answer 200 times in a row, from the same place in the
// stack, sleeps until the next. Not in virtual time, where asking costs time.
uint32_t polled_tick_count(const rt::Context& c);
struct SystemTime {
    uint16_t year, month, weekday, day, hour, minute, second, millisecond;
};
SystemTime to_system_time(uint64_t file_time);
uint64_t to_file_time(const SystemTime& t);
uint64_t local_file_time(uint64_t utc);  // by the host's zone now, as Windows does
// The clock stands still while the settings menu is open.
void pause_clock(bool paused);

// ---- Guest text formatting (crt_format.cpp): printf's with the arguments at `args` in guest memory.
std::string format(const rt::Context& c, std::string_view pattern, uint32_t args);
std::u16string format_wide(const rt::Context& c, std::u16string_view pattern, uint32_t args);

// The number at the start of `text`, as MSVCR71's atof and scanf read it; `used` is how many characters.
double parse_double(std::string_view text, size_t* used);

// ---- The C runtime's own state.
uint32_t errno_address(rt::Context& c);  // this thread's
void set_errno(rt::Context& c, uint32_t value);
[[noreturn]] void leave_process(rt::Context& c, uint32_t code);  // exit: atexit functions first
std::string command_line();                                       // the program's, quoted path and arguments
[[noreturn]] void end_process(uint32_t code);                     // ExitProcess: the files and the registry kept
// What ends the process, once the guest has: run.cpp's orderly end. Without one, std::exit.
void at_process_exit(void (*end)(uint32_t code));

}  // namespace qilin::host::win
