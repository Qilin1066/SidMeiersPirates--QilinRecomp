// kernel32 but for its files and heaps: modules, threads and what they wait on, thread storage, time, the system's
// version and its languages.
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <utility>

#include "clock.hpp"
#include "crt.hpp"
#include "game_addresses.hpp"
#include "sched.hpp"
#include "strf.hpp"
#include "winhost.hpp"

namespace qilin::host::win {
namespace {

// ------------------------------------------------------------ errors, interlocked, critical sections
void get_last_error(rt::Context& c) { ret(c, last_error(c), 0); }
void set_last_error_import(rt::Context& c) {
    set_last_error(c, arg(c, 0));
    ret(c, c.eax, 4);
}
void interlocked_exchange(rt::Context& c) {
    const uint32_t at = arg(c, 0), before = ld32(c, at);
    st32(c, at, arg(c, 1));
    ret(c, before, 8);
}
void interlocked_compare_exchange(rt::Context& c) {
    const uint32_t at = arg(c, 0), before = ld32(c, at);
    if (before == arg(c, 2)) st32(c, at, arg(c, 1));
    ret(c, before, 12);
}
void interlocked_add(rt::Context& c, uint32_t by) {
    const uint32_t at = arg(c, 0), after = ld32(c, at) + by;
    st32(c, at, after);
    ret(c, after, 4);
}
void interlocked_increment(rt::Context& c) { interlocked_add(c, 1); }
void interlocked_decrement(rt::Context& c) { interlocked_add(c, 0xFFFFFFFFu); }

// CRITICAL_SECTION: debug info, lock count (-1 when free), recursion, owner, semaphore, spin count. One guest thread
// runs at a time and isn't preempted in here, so the fields are the lock.
void initialize_critical_section(rt::Context& c) {
    const uint32_t s = arg(c, 0);
    std::memset(range(c, s, 24), 0, 24);
    st32(c, s + 4, 0xFFFFFFFFu);
    ret(c, c.eax, 4);
}
void enter_critical_section(rt::Context& c) {
    const uint32_t s = arg(c, 0), me = sched::current_id();
    uint32_t owner = ld32(c, s + 12);
    st32(c, s + 4, ld32(c, s + 4) + 1);
    while (owner && owner != me) {
        sched::wait_on(s, sched::kInfinite);
        owner = ld32(c, s + 12);
    }
    st32(c, s + 12, me);
    st32(c, s + 8, ld32(c, s + 8) + 1);
    ret(c, c.eax, 4);
}
void leave_critical_section(rt::Context& c) {
    const uint32_t s = arg(c, 0), count = ld32(c, s + 8);
    if (ld32(c, s + 12) != sched::current_id()) {
        // Windows' own would corrupt the section here; the game would hang later, somewhere else.
        stop(c, strf("LeaveCriticalSection(%08X) by a thread that isn't in it", s));
    }
    st32(c, s + 4, ld32(c, s + 4) - 1);
    st32(c, s + 8, count - 1);
    if (count == 1) {
        st32(c, s + 12, 0);
        if (ld32(c, s + 4) != 0xFFFFFFFFu) sched::wake(s, false);
    }
    ret(c, c.eax, 4);
}
void delete_critical_section(rt::Context& c) {
    std::memset(range(c, arg(c, 0), 24), 0, 24);
    ret(c, c.eax, 4);
}

// ------------------------------------------------------------ threads and waits
void create_thread(rt::Context& c) {
    constexpr uint32_t kSuspended = 4, kReservation = 0x10000;
    const uint32_t stack = arg(c, 1), entry = arg(c, 2), argument = arg(c, 3), flags = arg(c, 4), out = arg(c, 5);
    if (flags & ~(kSuspended | kReservation)) return fail(c, kErrorInvalidParameter, 24);
    uint32_t id = 0;
    const uint32_t h =
        sched::create_thread(c, entry, argument, std::max(stack, 0x100000u), (flags & kSuspended) != 0, &id);
    if (!h) return fail(c, kErrorNotEnoughMemory, 24);
    if (out) st32(c, out, id);
    ret(c, h, 24);
}
void exit_thread(rt::Context& c) { sched::exit_thread(arg(c, 0)); }
void get_exit_code_thread(rt::Context& c) {
    uint32_t code = 0;
    if (!sched::exit_code(arg(c, 0), &code)) return fail(c, kErrorInvalidHandle, 8);
    st32(c, arg(c, 1), code);
    ret(c, 1, 8);
}
void suspend_thread(rt::Context& c) {
    const int32_t before = sched::suspend_thread(arg(c, 0));
    if (before < 0) set_last_error(c, kErrorInvalidHandle);
    ret(c, uint32_t(before), 4);
}
void resume_thread(rt::Context& c) {
    const int32_t before = sched::resume_thread(arg(c, 0));
    if (before < 0) set_last_error(c, kErrorInvalidHandle);
    ret(c, uint32_t(before), 4);
}
void set_thread_priority(rt::Context& c) {
    if (!sched::set_priority(arg(c, 0), int32_t(arg(c, 1)))) return fail(c, kErrorInvalidHandle, 8);
    ret(c, 1, 8);
}
void get_current_thread(rt::Context& c) { ret(c, sched::kCurrentThread, 0); }
void get_current_thread_id(rt::Context& c) { ret(c, sched::current_id(), 0); }
void get_current_process(rt::Context& c) { ret(c, sched::kCurrentProcess, 0); }
constexpr uint32_t kProcessId = 0x6A4;
void get_current_process_id(rt::Context& c) { ret(c, kProcessId, 0); }

void close_handle(rt::Context& c) {
    const uint32_t h = arg(c, 0);
    if (!close_file_handle(h) && !sched::close_handle(h)) return fail(c, kErrorInvalidHandle, 4);
    ret(c, 1, 4);
}

// Objects by name: there is no other program, so a name already used is one of the game's own.
template <typename Create>
uint32_t create_named(rt::Context& c, uint32_t name, Create create) {
    const std::string key = name ? guest_string(c, name) : std::string();
    set_last_error(c, 0);
    if (!key.empty()) {
        if (const uint32_t there = sched::open_named(key)) {
            set_last_error(c, kErrorAlreadyExists);
            return there;
        }
    }
    const uint32_t h = create();
    if (!key.empty()) sched::name_object(h, key);
    return h;
}
void create_event(rt::Context& c) {
    const bool manual = arg(c, 1) != 0, set = arg(c, 2) != 0;
    ret(c, create_named(c, arg(c, 3), [&] { return sched::create_event(manual, set); }), 16);
}
void create_mutex(rt::Context& c) {
    const bool owned = arg(c, 1) != 0;
    ret(c, create_named(c, arg(c, 2), [&] { return sched::create_mutex(owned); }), 12);
}
void create_semaphore(rt::Context& c) {
    const int32_t count = int32_t(arg(c, 1)), most = int32_t(arg(c, 2));
    if (count < 0 || most <= 0 || count > most) return fail(c, kErrorInvalidParameter, 16);
    ret(c, create_named(c, arg(c, 3), [&] { return sched::create_semaphore(count, most); }), 16);
}
void set_event(rt::Context& c) {
    if (!sched::set_event(arg(c, 0))) return fail(c, kErrorInvalidHandle, 4);
    ret(c, 1, 4);
}
void reset_event(rt::Context& c) {
    if (!sched::reset_event(arg(c, 0))) return fail(c, kErrorInvalidHandle, 4);
    ret(c, 1, 4);
}
void pulse_event(rt::Context& c) {
    if (!sched::pulse_event(arg(c, 0))) return fail(c, kErrorInvalidHandle, 4);
    ret(c, 1, 4);
}
void release_mutex(rt::Context& c) {
    const uint32_t h = arg(c, 0);
    if (!sched::release_mutex(h)) return fail(c, sched::is_handle(h) ? kErrorNotOwner : kErrorInvalidHandle, 4);
    ret(c, 1, 4);
}
void release_semaphore(rt::Context& c) {
    const uint32_t h = arg(c, 0);
    int32_t before = 0;
    const int32_t count = int32_t(arg(c, 1));
    if (count <= 0) return fail(c, kErrorInvalidParameter, 12);
    if (!sched::release_semaphore(h, count, &before))
        return fail(c, sched::is_handle(h) ? kErrorTooManyPosts : kErrorInvalidHandle, 12);
    if (arg(c, 2)) st32(c, arg(c, 2), uint32_t(before));
    ret(c, 1, 12);
}
// The threads that load a map look for work, then nap: 100 ms and 30 ms. What is asked of one just after was left lying
// that long, with the game standing still for it. Whoever waits for one wakes it instead (load_wait); to the thread its
// nap is over, as by the clock. Virtual time keeps the game's own.
struct Nap {
    uint32_t woken = 0;  // an event, made by the first nap: pulsed, so that it ends the naps of now and no later one
    uint32_t wait(rt::Context& c, uint32_t h, uint32_t ms) {
        if (!woken) woken = sched::create_event(true, false);
        const std::array<uint32_t, 2> either{h, woken};
        const uint32_t result = sched::wait(c, either, false, ms);
        if (result == sched::kWaitFailed) set_last_error(c, kErrorInvalidHandle);
        return result == 1 ? sched::kWaitTimeout : result;
    }
    void end() const {
        if (woken) sched::pulse_event(woken);
    }
};
Nap g_land_nap, g_queue_nap;
Nap* nap_of(uint32_t from) {
    if (clock::is_virtual()) return nullptr;
    if (from == game::at::kQueueNap) return &g_queue_nap;
    return from == game::at::kLandNaps[0] || from == game::at::kLandNaps[1] ? &g_land_nap : nullptr;
}
void wait_for_single_object(rt::Context& c) {
    const uint32_t h = arg(c, 0), from = ld32(c, c.esp);
    if (Nap* const nap = nap_of(from)) return ret(c, nap->wait(c, h, arg(c, 1)), 8);
    if (from == game::at::kThreadEnd) g_land_nap.end(), g_queue_nap.end();
    const uint32_t result = sched::wait(c, {&h, 1}, false, arg(c, 1));
    if (result == sched::kWaitFailed) set_last_error(c, kErrorInvalidHandle);
    ret(c, result, 8);
}
void wait_for_multiple_objects(rt::Context& c) {
    const uint32_t count = arg(c, 0), list = arg(c, 1);
    if (!count || count > 64) return fail(c, kErrorInvalidParameter, 16, sched::kWaitFailed);
    std::array<uint32_t, 64> handles{};
    for (uint32_t i = 0; i < count; ++i) handles[i] = ld32(c, list + 4 * i);
    const uint32_t result = sched::wait(c, {handles.data(), count}, arg(c, 2) != 0, arg(c, 3));
    if (result == sched::kWaitFailed) set_last_error(c, kErrorInvalidHandle);
    ret(c, result, 16);
}
// A new map's land comes from a thread of the game's own, in some hundredths of a second now. The game asks for it up to
// 30 times with a second's sleep after each (counted in esi), and so stood still for one to two seconds at every change
// to or from the sea; for each further piece it sleeps 10 ms. Each time round such a loop it takes what is done, so it
// goes round once a millisecond instead and goes on as soon as all is there. Of the loop with an end every thousandth
// time is counted: it gives up as late as before. Virtual time keeps the game's own.
bool land_wait(rt::Context& c) {
    const uint32_t from = ld32(c, c.esp);
    const bool first = from == game::at::kLandWait && arg(c, 0) == 1000;
    if (!first && std::ranges::find(game::at::kPieceWaits, from) == std::end(game::at::kPieceWaits)) return false;
    g_land_nap.end();
    sched::sleep(c, 1);
    static uint32_t asked = 0;
    if (first && ++asked % 1000) --c.esi;
    return true;
}
// The same for the queue: on as soon as it is empty, and never later than the game's own sleep.
bool queue_wait(rt::Context& c) {
    const uint32_t ms = arg(c, 0);
    if (ld32(c, c.esp) == game::at::kMusicWait) {  // (it ends by the time of day or the music, not by its rounds)
        g_queue_nap.end();
        sched::sleep(c, 1);
        return true;
    }
    const auto waiting = [&c] { return ld32(c, game::at::kQueueIn) != ld32(c, game::at::kQueueOut); };
    if (ms != 40 && (ms != 1 || !waiting())) return false;
    const auto end = clock::now() + std::chrono::milliseconds(ms);
    do {
        g_queue_nap.end();
        sched::sleep(c, 1);
    } while (waiting() && clock::now() < end);
    return true;
}
// The sleep of a frame that loads is for the threads that do it, one of which each such frame begins: on as soon as
// they are through, and the next has its turn.
bool frame_load_wait(rt::Context& c) {
    if (ld32(c, c.esp) != game::at::kFrameLoads) return false;
    const auto end = clock::now() + std::chrono::milliseconds(arg(c, 0));
    while (sched::others_ready() && clock::now() < end) sched::yield();
    return true;
}
bool load_wait(rt::Context& c) { return !clock::is_virtual() && (land_wait(c) || queue_wait(c) || frame_load_wait(c)); }
uint32_t (*g_nap_length)(uint32_t) = nullptr;
// The pages and the cuts sleep 10 or 5 ms after each picture, to leave the processor to others. With more than sixty
// pictures a second, or on a slow processor, the next one came late for it: no longer than there is time to spare.
uint32_t sleep_length(const rt::Context& c) {
    const uint32_t ms = arg(c, 0);
    if (!g_nap_length || (ms != 10 && ms != 5) || clock::is_virtual() || !sched::on_main_thread()) return ms;
    return std::ranges::find(game::at::kFrameNaps, ld32(c, c.esp)) == std::end(game::at::kFrameNaps) ? ms : g_nap_length(ms);
}
bool (*g_sleep_hook)(rt::Context&, uint32_t) = nullptr;
void sleep(rt::Context& c) {
    if (!load_wait(c)) {
        const uint32_t ms = sleep_length(c);
        const bool nap = ms != arg(c, 0);
        if (!g_sleep_hook || !g_sleep_hook(c, ms)) {
            // (The next picture's time has come then: before the thread that makes the land, which has a turn of 20 ms.)
            if (nap) sched::pace_until(clock::now() + std::chrono::milliseconds(ms));
            else sched::sleep(c, ms);
        }
    }
    ret(c, 0, 4);
}
void sleep_ex(rt::Context& c) {
    const bool round = ld32(c, c.esp) == game::at::kRoundWait && !clock::is_virtual();
    if (round) g_land_nap.end();
    ret(c, sched::sleep(c, round ? 1 : arg(c, 0), arg(c, 1) != 0), 8);
}

// ------------------------------------------------------------ thread storage: 64 slots in the thread's block
std::array<bool, 64> g_slots{};
constexpr uint32_t kSlots = 0xE10;
void tls_alloc(rt::Context& c) {
    for (uint32_t i = 0; i < g_slots.size(); ++i) {
        if (g_slots[i]) continue;
        g_slots[i] = true;
        st32(c, c.fs_base + kSlots + 4 * i, 0);
        return ret(c, i, 0);
    }
    fail(c, kErrorNoMoreItems, 0, 0xFFFFFFFFu);
}
void tls_free(rt::Context& c) {
    const uint32_t i = arg(c, 0);
    if (i >= g_slots.size() || !g_slots[i]) return fail(c, kErrorInvalidParameter, 4);
    g_slots[i] = false;
    ret(c, 1, 4);
}
void tls_get_value(rt::Context& c) {
    const uint32_t i = arg(c, 0);
    if (i >= g_slots.size()) return fail(c, kErrorInvalidParameter, 4);
    set_last_error(c, 0);
    ret(c, ld32(c, c.fs_base + kSlots + 4 * i), 4);
}
void tls_set_value(rt::Context& c) {
    const uint32_t i = arg(c, 0);
    if (i >= g_slots.size()) return fail(c, kErrorInvalidParameter, 8);
    st32(c, c.fs_base + kSlots + 4 * i, arg(c, 1));
    ret(c, 1, 8);
}

// ------------------------------------------------------------ modules
std::string with_dll(std::string_view name) {
    const size_t cut = name.find_last_of("\\/");
    std::string out(cut == std::string_view::npos ? name : name.substr(cut + 1));
    if (out.find('.') == std::string::npos) out += ".dll";
    for (char& ch : out) ch = char(lower_ansi(uint8_t(ch)));
    return out;
}
// The handles of the modules the runtime is in place of: an address of their own each, with nothing behind it.
std::map<std::string, uint32_t>& native_modules() {
    static std::map<std::string, uint32_t> all;
    return all;
}
uint32_t module_handle(std::string_view name) {
    const std::string file = with_dll(name);
    if (const Module* m = module_named(file)) return m->base;
    if (!module_known(file)) return 0;
    uint32_t& at = native_modules()[file];
    if (!at) at = vm().reserve(0, 0x10000, 2, true);
    return at;
}
std::optional<std::string> module_name(uint32_t handle) {
    for (const Module& m : modules())
        if (m.base == handle) return m.name;
    for (const auto& [name, at] : native_modules())
        if (at == handle) return name;
    return std::nullopt;
}
void get_module_handle(rt::Context& c) {
    const uint32_t name = arg(c, 0);
    if (!name) {
        const Module* program = module_named("");
        return ret(c, program ? program->base : 0, 4);
    }
    const uint32_t h = module_handle(text_at(c, name));
    if (!h) return fail(c, kErrorModNotFound, 4);
    ret(c, h, 4);
}
void load_library(rt::Context& c) {
    const std::string name(text_at(c, arg(c, 0)));
    const uint32_t h = module_handle(name);
    if (!h) {
        warn("LoadLibrary: there is no %s\n", name.c_str());
        return fail(c, kErrorModNotFound, 4);
    }
    ret(c, h, 4);
}
void free_library(rt::Context& c) {
    if (!module_name(arg(c, 0))) return fail(c, kErrorInvalidHandle, 4);
    ret(c, 1, 4);
}
void get_proc_address(rt::Context& c) {
    const uint32_t name = arg(c, 1);
    const auto module = arg(c, 0) ? module_name(arg(c, 0)) : module_name(module_named("") ? module_named("")->base : 0);
    if (!module) return fail(c, kErrorInvalidHandle, 8);
    const std::string asked = name < 0x10000 ? strf("#%u", name) : std::string(text_at(c, name));
    const uint32_t at = import_address(*module, asked);
    if (!at) {
        static std::set<std::string> said;  // (the game asks for some of them at every shader it makes)
        if (said.insert(*module + asked).second) warn("GetProcAddress: %s has no %s\n", module->c_str(), asked.c_str());
        return fail(c, kErrorProcNotFound, 8);
    }
    ret(c, at, 8);
}
void get_module_file_name(rt::Context& c) {
    const uint32_t h = arg(c, 0), out = arg(c, 1), size = arg(c, 2);
    const Module* program = module_named("");
    std::string path;
    if (!h || (program && h == program->base)) path = program_path();
    else if (const auto name = module_name(h); !name) return fail(c, kErrorInvalidHandle, 12);
    else if (module_named(*name)) path = program_path().substr(0, program_path().rfind('\\') + 1) + *name;
    else path = "C:\\WINDOWS\\system32\\" + *name;
    if (!size) return fail(c, kErrorInsufficientBuffer, 12);
    // Windows XP cuts a name that is too long and doesn't end it.
    const uint32_t n = std::min(size, uint32_t(path.size()));
    std::memcpy(range(c, out, size), path.data(), n);
    if (n < size) st8(c, out + n, 0);
    ret(c, n, 12);
}

uint32_t text_once(const std::string& text) {
    const uint32_t at = guest_alloc(uint32_t(text.size() + 1), 4);
    std::memcpy(current_context()->mem + at, text.data(), text.size() + 1);
    return at;
}
void get_command_line(rt::Context& c) {
    static uint32_t at = 0;
    if (!at) at = text_once(command_line());
    ret(c, at, 0);
}
void get_startup_info(rt::Context& c) {
    const uint32_t out = arg(c, 0);
    std::memset(range(c, out, 68), 0, 68);
    st32(c, out, 68);
    ret(c, c.eax, 4);
}
std::string environment() {
    std::string s;
    for (const std::string& one :
         {std::string("SystemRoot=C:\\WINDOWS"), "TEMP=" + temp_path().substr(0, temp_path().size() - 1),
          "TMP=" + temp_path().substr(0, temp_path().size() - 1), std::string("windir=C:\\WINDOWS")})
        s += one + '\0';
    return s + '\0';
}
void get_environment_strings(rt::Context& c) {
    static uint32_t at = 0;
    if (!at) at = text_once(environment());
    ret(c, at, 0);
}
void get_environment_strings_w(rt::Context& c) {
    static uint32_t at = 0;
    if (!at) {
        const std::string s = environment();
        at = guest_alloc(uint32_t(2 * s.size()), 4);
        for (size_t i = 0; i < s.size(); ++i) st16(c, at + uint32_t(2 * i), wide_of(uint8_t(s[i])));
    }
    ret(c, at, 0);
}
void free_environment_strings(rt::Context& c) { ret(c, 1, 4); }
void get_environment_variable(rt::Context& c) {
    const std::string_view name = text_at(c, arg(c, 0));
    const std::string all = environment();
    for (size_t at = 0; all[at]; at += std::strlen(all.data() + at) + 1) {
        const std::string_view one(all.data() + at);
        const size_t equals = one.find('=');
        if (!same_name(one.substr(0, equals), name)) continue;
        const std::string_view value = one.substr(equals + 1);
        if (arg(c, 2) <= value.size()) return ret(c, uint32_t(value.size() + 1), 12);
        put_text(c, arg(c, 1), value);
        return ret(c, uint32_t(value.size()), 12);
    }
    fail(c, 203, 12);  // ERROR_ENVVAR_NOT_FOUND
}

void exit_process(rt::Context& c) { end_process(arg(c, 0)); }
void terminate_process(rt::Context& c) {
    if (arg(c, 0) != sched::kCurrentProcess) return fail(c, kErrorInvalidHandle, 8);
    end_process(arg(c, 1));
}
void output_debug_string(rt::Context& c) {
    const std::string text = utf8_of_ansi(text_at(c, arg(c, 0)));
    std::fprintf(stderr, "game: %s%s", text.c_str(), text.ends_with('\n') ? "" : "\n");
    ret(c, c.eax, 4);
}
void set_error_mode(rt::Context& c) {
    static uint32_t mode = 0;
    ret(c, std::exchange(mode, arg(c, 0)), 4);
}
void set_handle_count(rt::Context& c) { ret(c, arg(c, 0), 4); }

// ------------------------------------------------------------ the system: Windows XP with its second service pack, on
// the processor cpuid names (a Pentium III: MMX and SSE)
void get_version_ex(rt::Context& c) {
    const uint32_t out = arg(c, 0), size = ld32(c, out);
    if (size != 148 && size != 156) return fail(c, kErrorInsufficientBuffer, 4);
    std::memset(range(c, out, size) + 4, 0, size - 4);
    st32(c, out + 4, 5);
    st32(c, out + 8, 1);
    st32(c, out + 12, 2600);
    st32(c, out + 16, 2);  // VER_PLATFORM_WIN32_NT
    put_text(c, out + 20, "Service Pack 2");
    if (size == 156) {
        st16(c, out + 148, 2);      // service pack 2.0
        st16(c, out + 152, 0x100);  // VER_SUITE_SINGLEUSERTS
        st8(c, out + 154, 1);       // VER_NT_WORKSTATION
    }
    ret(c, 1, 4);
}
void get_version(rt::Context& c) { ret(c, 0x0A280105u, 0); }
void get_system_info(rt::Context& c) {
    const uint32_t out = arg(c, 0);
    const uint32_t words[9] = {0,   VirtualMemory::kPage,        kUserLo,    kUserHi - 1, 1, 1,
                               586, VirtualMemory::kGranularity, 0x0B010006u};
    for (uint32_t i = 0; i < 9; ++i) st32(c, out + 4 * i, words[i]);
    ret(c, c.eax, 4);
}
void is_processor_feature_present(rt::Context& c) {
    const uint32_t f = arg(c, 0);
    ret(c, f == 2 || f == 3 || f == 6 || f == 8, 4);  // cmpxchg8b, MMX, SSE, rdtsc
}
void directory_name(rt::Context& c, std::string_view name) {
    if (arg(c, 1) <= name.size()) return ret(c, uint32_t(name.size() + 1), 8);
    put_text(c, arg(c, 0), name);
    ret(c, uint32_t(name.size()), 8);
}
void get_windows_directory(rt::Context& c) { directory_name(c, "C:\\WINDOWS"); }
void get_system_directory(rt::Context& c) { directory_name(c, "C:\\WINDOWS\\system32"); }

// ------------------------------------------------------------ time
using Ticks = clock::Clock::duration;
clock::Clock::time_point g_start;
clock::Clock::time_point g_paused_at;
Ticks g_paused_for{};
bool g_paused = false;
std::chrono::nanoseconds host_since_start() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>((g_paused ? g_paused_at : clock::now()) - g_start -
                                                                g_paused_for);
}
// The game's own time may go faster or slower than that (set_game_speed): from g_speed_from on, where it was g_speed_at.
uint32_t g_speed = 100;
std::chrono::nanoseconds g_speed_from{}, g_speed_at{};
std::chrono::nanoseconds since_start() {
    const auto now = host_since_start();
    return g_speed == 100 ? g_speed_at + (now - g_speed_from) : g_speed_at + (now - g_speed_from) * int64_t(g_speed) / 100;
}

// Days since 1970-01-01 of a date in the Gregorian calendar, and back.
int64_t days_of(int64_t y, int64_t m, int64_t d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400, year = y - era * 400;
    const int64_t day = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    return era * 146097 + year * 365 + year / 4 - year / 100 + day - 719468;
}
constexpr uint64_t kSecond = 10000000ull;
constexpr int64_t kDaysFrom1601 = 134774;

void get_tick_count(rt::Context& c) { ret(c, polled_tick_count(c), 0); }
// The ACPI timer's rate, as Windows XP gives it on most machines.
constexpr uint64_t kCounterRate = 3579545;
void query_performance_counter(rt::Context& c) {
    const uint64_t ns = uint64_t(since_start().count()) + 30'000'000'000ull;
    put64(c, arg(c, 0), ns / 1'000'000'000 * kCounterRate + ns % 1'000'000'000 * kCounterRate / 1'000'000'000);
    ret(c, 1, 4);
}
void query_performance_frequency(rt::Context& c) {
    put64(c, arg(c, 0), kCounterRate);
    ret(c, 1, 4);
}
void put_system_time(rt::Context& c, uint32_t out, const SystemTime& t) {
    static_assert(sizeof(SystemTime) == 16);
    const uint16_t fields[8] = {t.year, t.month, t.weekday, t.day, t.hour, t.minute, t.second, t.millisecond};
    for (uint32_t i = 0; i < 8; ++i) st16(c, out + 2 * i, fields[i]);
}
SystemTime get_system_time_at(const rt::Context& c, uint32_t at) {
    return {ld16(c, at),     ld16(c, at + 2),  ld16(c, at + 4),  ld16(c, at + 6),
            ld16(c, at + 8), ld16(c, at + 10), ld16(c, at + 12), ld16(c, at + 14)};
}
void get_system_time(rt::Context& c) {
    put_system_time(c, arg(c, 0), to_system_time(system_file_time()));
    ret(c, c.eax, 4);
}
void get_local_time(rt::Context& c) {
    put_system_time(c, arg(c, 0), to_system_time(local_file_time(system_file_time())));
    ret(c, c.eax, 4);
}
void get_system_time_as_file_time(rt::Context& c) {
    put64(c, arg(c, 0), system_file_time());
    ret(c, c.eax, 4);
}
void file_time_to_local_file_time(rt::Context& c) {
    put64(c, arg(c, 1), local_file_time(get64(c, arg(c, 0))));
    ret(c, 1, 8);
}
void file_time_to_system_time(rt::Context& c) {
    const uint64_t t = get64(c, arg(c, 0));
    if (t >> 63) return fail(c, kErrorInvalidParameter, 8);
    put_system_time(c, arg(c, 1), to_system_time(t));
    ret(c, 1, 8);
}
void compare_file_time(rt::Context& c) {
    const uint64_t a = get64(c, arg(c, 0)), b = get64(c, arg(c, 1));
    ret(c, a < b ? 0xFFFFFFFFu : a > b, 8);
}

// ------------------------------------------------------------ languages
struct Locale {
    uint8_t language;  // primary language
    const char* short_date;
    const char* long_date;
    const char* time;
    const char* days[7];
    const char* months[12];
};
// In code page 1252.
constexpr Locale kLocales[] = {
    {0x09,
     "M/d/yyyy",
     "dddd, MMMM dd, yyyy",
     "h:mm:ss tt",
     {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"},
     {"January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November",
      "December"}},
    {0x07,
     "dd.MM.yyyy",
     "dddd, d. MMMM yyyy",
     "HH:mm:ss",
     {"Sonntag", "Montag", "Dienstag", "Mittwoch", "Donnerstag", "Freitag", "Samstag"},
     {"Januar", "Februar", "M\xE4rz", "April", "Mai", "Juni", "Juli", "August", "September", "Oktober", "November",
      "Dezember"}},
    {0x0C,
     "dd/MM/yyyy",
     "dddd d MMMM yyyy",
     "HH:mm:ss",
     {"dimanche", "lundi", "mardi", "mercredi", "jeudi", "vendredi", "samedi"},
     {"janvier", "f\xE9vrier", "mars", "avril", "mai", "juin", "juillet", "ao\xFBt", "septembre", "octobre", "novembre",
      "d\xE9"
      "cembre"}},
    {0x10,
     "dd/MM/yyyy",
     "dddd d MMMM yyyy",
     "H.mm.ss",
     {"domenica", "luned\xEC", "marted\xEC", "mercoled\xEC", "gioved\xEC", "venerd\xEC", "sabato"},
     {"gennaio", "febbraio", "marzo", "aprile", "maggio", "giugno", "luglio", "agosto", "settembre", "ottobre",
      "novembre", "dicembre"}},
    {0x0A,
     "dd/MM/yyyy",
     "dddd, dd' de 'MMMM' de 'yyyy",
     "H:mm:ss",
     {"domingo", "lunes", "martes", "mi\xE9rcoles", "jueves", "viernes",
      "s\xE1"
      "bado"},
     {"enero", "febrero", "marzo", "abril", "mayo", "junio", "julio", "agosto", "septiembre", "octubre", "noviembre",
      "diciembre"}},
};
const Locale& locale_of(uint32_t lcid) {
    const uint32_t language = (lcid == 0 || lcid == 0x400 || lcid == 0x800 ? config().language : lcid) & 0x3FF;
    for (const Locale& l : kLocales)
        if (l.language == language) return l;
    return kLocales[0];
}

// A date or a time by its picture: a run of a letter is a field, text in apostrophes is itself.
std::string by_picture(const Locale& l, std::string_view picture, const SystemTime& t, bool date) {
    std::string out;
    for (size_t i = 0; i < picture.size();) {
        const char ch = picture[i];
        if (ch == '\'') {
            for (++i; i < picture.size(); ++i) {
                if (picture[i] != '\'') out += picture[i];
                else if (i + 1 < picture.size() && picture[i + 1] == '\'') out += '\'', ++i;
                else break;
            }
            ++i;
            continue;
        }
        size_t n = 1;
        while (i + n < picture.size() && picture[i + n] == ch) ++n;
        i += n;
        const auto number = [&](uint32_t v) { out += n == 1 ? strf("%u", v) : strf("%02u", v); };
        // The short names are the first three letters in these languages.
        if (date && ch == 'd') {
            const char* name = l.days[t.weekday % 7];
            if (n <= 2) number(t.day);
            else out += n == 3 ? std::string(name).substr(0, l.language == 7 ? 2 : 3) : std::string(name);
        } else if (date && ch == 'M') {
            const std::string name = l.months[(t.month + 11) % 12];
            if (n <= 2) number(t.month);
            else out += n == 3 ? name.substr(0, 3) : name;
        } else if (date && ch == 'y') {
            if (n <= 2) number(t.year % 100u);
            else out += strf("%04u", unsigned(t.year));
        } else if (date && ch == 'g') {
            continue;  // no era
        } else if (!date && (ch == 'h' || ch == 'H')) {
            number(ch == 'H' ? t.hour : (t.hour + 11u) % 12 + 1);
        } else if (!date && ch == 'm') {
            number(t.minute);
        } else if (!date && ch == 's') {
            number(t.second);
        } else if (!date && ch == 't') {
            // Of these languages only English has the half of the day in words.
            if (l.language == 9) out += std::string(t.hour < 12 ? "AM" : "PM").substr(0, n == 1 ? 1 : 2);
        } else {
            out.append(n, ch);
        }
    }
    return out;
}
void date_or_time(rt::Context& c, bool date) {
    const Locale& l = locale_of(arg(c, 0));
    const uint32_t flags = arg(c, 1), when = arg(c, 2), picture = arg(c, 3), out = arg(c, 4), size = arg(c, 5);
    const SystemTime t = when ? get_system_time_at(c, when) : to_system_time(local_file_time(system_file_time()));
    if (!date && (flags & ~0x80000000u)) stop(c, strf("GetTimeFormatA with flags %X isn't implemented", flags));
    if (date && (flags & ~0x80000003u)) stop(c, strf("GetDateFormatA with flags %X isn't implemented", flags));
    if (t.hour > 23 || t.minute > 59 || t.second > 59 ||
        (date && (t.month < 1 || t.month > 12 || t.day < 1 || t.day > 31)))
        return fail(c, kErrorInvalidParameter, 24);
    SystemTime with_day = t;
    with_day.weekday = uint16_t((days_of(t.year, t.month ? t.month : 1, t.day ? t.day : 1) + 4 + 7 * 400000) % 7);
    const std::string text = by_picture(l,
                                        picture ? text_at(c, picture)
                                                : std::string_view(!date       ? l.time
                                                                   : flags & 2 ? l.long_date
                                                                               : l.short_date),
                                        with_day, date);
    if (size && size <= text.size()) return fail(c, kErrorInsufficientBuffer, 24);
    if (size) put_text(c, out, text);
    ret(c, uint32_t(text.size() + 1), 24);
}
void get_date_format(rt::Context& c) { date_or_time(c, true); }
void get_time_format(rt::Context& c) { date_or_time(c, false); }
void get_user_default_lang_id(rt::Context& c) { ret(c, config().language, 0); }
void get_acp(rt::Context& c) { ret(c, 1252, 0); }
void get_oemcp(rt::Context& c) { ret(c, 437, 0); }
void get_cp_info(rt::Context& c) {
    const uint32_t page = arg(c, 0), out = arg(c, 1);
    if (page > 1 && page != 1252 && page != 437) return fail(c, kErrorInvalidParameter, 8);
    std::memset(range(c, out, 20), 0, 18);
    st32(c, out, 1);
    st8(c, out + 4, '?');
    ret(c, 1, 8);
}
void get_locale_info(rt::Context& c) {
    const uint32_t what = arg(c, 1) & 0xFFFF, out = arg(c, 2), size = arg(c, 3);
    std::string text;
    switch (what) {
    case 0x1004: text = "1252"; break;  // LOCALE_IDEFAULTANSICODEPAGE
    case 0x000B: text = "437"; break;   // LOCALE_IDEFAULTCODEPAGE
    case 0x0001: text = strf("%04x", unsigned(config().language)); break;
    case 0x000E: text = "."; break;
    case 0x000F: text = ","; break;
    default: stop(c, strf("GetLocaleInfoA of %X isn't implemented", what));
    }
    if (size && size <= text.size()) return fail(c, kErrorInsufficientBuffer, 16);
    if (size) put_text(c, out, text);
    ret(c, uint32_t(text.size() + 1), 16);
}

void check_code_page(const rt::Context& c, uint32_t page) {
    if (page > 3 && page != 1252) stop(c, strf("code page %u isn't implemented", page));
}
// WideCharToMultiByte(page, flags, wide, count, out, size, default, used)
void wide_char_to_multi_byte(rt::Context& c) {
    check_code_page(c, arg(c, 0));
    const uint32_t from = arg(c, 2), out = arg(c, 4), size = arg(c, 5), other = arg(c, 6), used = arg(c, 7);
    const uint32_t count = arg(c, 3) == 0xFFFFFFFFu ? uint32_t(guest_wide(c, from).size() + 1) : arg(c, 3);
    if (size && size < count) return fail(c, kErrorInsufficientBuffer, 32);
    bool replaced = false;
    for (uint32_t i = 0; size && i < count; ++i) {
        const auto a = ansi_of(ld16(c, from + 2 * i));
        replaced = replaced || !a;
        st8(c, out + i, a ? *a : other ? ld8(c, other) : uint8_t('?'));
    }
    if (used) st32(c, used, replaced);
    ret(c, count, 32);
}
// MultiByteToWideChar(page, flags, text, count, out, size)
void multi_byte_to_wide_char(rt::Context& c) {
    check_code_page(c, arg(c, 0));
    const uint32_t from = arg(c, 2), out = arg(c, 4), size = arg(c, 5);
    const uint32_t count = arg(c, 3) == 0xFFFFFFFFu ? uint32_t(text_at(c, from).size() + 1) : arg(c, 3);
    if (size && size < count) return fail(c, kErrorInsufficientBuffer, 24);
    for (uint32_t i = 0; size && i < count; ++i) st16(c, out + 2 * i, wide_of(ld8(c, from + i)));
    ret(c, count, 24);
}

// GetStringTypeA(locale, kind, text, count, out), GetStringTypeW(kind, text, count, out)
void string_type(rt::Context& c, uint32_t kind, uint32_t from, uint32_t count, uint32_t out, bool wide,
                 uint32_t arg_bytes) {
    if (kind != 1) stop(c, strf("GetStringType of kind %u isn't implemented", kind));
    if (count == 0xFFFFFFFFu) count = uint32_t(wide ? guest_wide(c, from).size() : text_at(c, from).size()) + 1;
    for (uint32_t i = 0; i < count; ++i) {
        const auto a = wide ? ansi_of(ld16(c, from + 2 * i)) : std::optional(ld8(c, from + i));
        st16(c, out + 2 * i, a ? character_type(*a) : uint16_t(0));
    }
    ret(c, 1, arg_bytes);
}
void get_string_type_a(rt::Context& c) { string_type(c, arg(c, 1), arg(c, 2), arg(c, 3), arg(c, 4), false, 20); }
void get_string_type_w(rt::Context& c) { string_type(c, arg(c, 0), arg(c, 1), arg(c, 2), arg(c, 3), true, 16); }
// LCMapString(locale, flags, from, count, out, size)
void map_string(rt::Context& c, bool wide) {
    const uint32_t flags = arg(c, 1), from = arg(c, 2), out = arg(c, 4), size = arg(c, 5);
    if (flags & ~0x01000300u) stop(c, strf("LCMapString with flags %X isn't implemented", flags));
    uint32_t count = arg(c, 3);
    if (count == 0xFFFFFFFFu) count = uint32_t(wide ? guest_wide(c, from).size() : text_at(c, from).size()) + 1;
    if (size && size < count) return fail(c, kErrorInsufficientBuffer, 24);
    const auto map = [&](uint8_t a) { return flags & 0x100 ? lower_ansi(a) : flags & 0x200 ? upper_ansi(a) : a; };
    for (uint32_t i = 0; size && i < count; ++i) {
        if (!wide) {
            st8(c, out + i, map(ld8(c, from + i)));
            continue;
        }
        const char16_t w = ld16(c, from + 2 * i);
        const auto a = ansi_of(w);
        st16(c, out + 2 * i, a ? wide_of(map(*a)) : w);
    }
    ret(c, count, 24);
}
void lc_map_string_a(rt::Context& c) { map_string(c, false); }
void lc_map_string_w(rt::Context& c) { map_string(c, true); }

void lstrcmpi(rt::Context& c) {
    // Windows compares by its sorting tables. What the game asks is whether two names are the same; for the order,
    // letters come after digits and those after the rest, without regard to case.
    const std::string_view a = text_at(c, arg(c, 0)), b = text_at(c, arg(c, 1));
    const auto weight = [](char ch) {
        const uint8_t l = lower_ansi(uint8_t(ch));
        const uint16_t type = character_type(l);
        return (type & 256 ? 0x200 : type & 4 ? 0x100 : 0) + l;
    };
    int order = 0;
    for (size_t i = 0; !order && i < std::min(a.size(), b.size()); ++i) order = weight(a[i]) - weight(b[i]);
    if (!order) order = a.size() < b.size() ? -1 : a.size() > b.size();
    ret(c, uint32_t(order < 0 ? -1 : order > 0), 8);
}

void (*g_process_end)(uint32_t) = nullptr;

}  // namespace

uint16_t character_type(uint8_t a) {
    if (a == ' ') return kSpace | kBlank;
    if (a == '\t') return kSpace | kBlank | kControl;
    if (a >= 10 && a <= 13) return kSpace | kControl;
    if (a < 32 || a == 127) return kControl;
    if (a >= '0' && a <= '9') return kDigit | kHex;
    if (a == 0xA0) return kSpace | kBlank;
    if (a == 0x80 || a == 0x88 || a == 0x98 || a == 0x99) return 0;  // the euro, two accents and the trademark
    if (a == 0xB2 || a == 0xB3 || a == 0xB9) return kPunct | kDigit;
    if (a == 0xAA || a == 0xB5 || a == 0xBA) return kPunct | kLower | kLetter;
    const uint16_t hex = (a >= 'A' && a <= 'F') || (a >= 'a' && a <= 'f') ? kHex : 0;
    if (lower_ansi(a) != a) return uint16_t(kUpper | kLetter | hex);
    if (upper_ansi(a) != a || a == 0xDF || a == 0x83) return uint16_t(kLower | kLetter | hex);
    if (a == 0x81 || a == 0x8D || a == 0x8F || a == 0x90 || a == 0x9D) return kControl;
    return kPunct;
}
std::string command_line() {
    return "\"" + program_path() + "\"" + (config().arguments.empty() ? "" : " " + config().arguments);
}
uint64_t system_file_time() { return uint64_t(clock::system_time()); }
void set_sleep_hook(bool (*hook)(rt::Context&, uint32_t)) { g_sleep_hook = hook; }
void set_nap_length(uint32_t (*length)(uint32_t ms)) { g_nap_length = length; }

// The engine reads its archives through this some bytes at a time, each time with a wait for a mutex, two calls through
// a table and the mutex let go again. Done here in one piece, where the file lies in memory and nobody has the mutex: only
// one of the game's threads runs at a time, and this one isn't made to give way in the middle. All else, and virtual
// time, which counts that work, is left to the game's own.
bool read_archive(rt::Context& c) {
    using namespace game::at;
    if (clock::is_virtual()) return false;
    const uint32_t archive = c.edi, entry = c.esi, to = arg(c, 0);
    if (!entry || !to) return false;
    const uint32_t table = ld32(c, archive);
    if (ld32(c, table + kFileSeekSlot) != kFileSeek || ld32(c, table + kFileReadSlot) != kFileRead) return false;
    if (!ld32(c, archive + kFileOpen) || !ld32(c, archive + kFileInMemory)) return false;
    if (const uint32_t slot = ld32(c, kThreadSlot); slot < g_slots.size())
        if (const uint32_t thread = ld32(c, c.fs_base + kSlots + 4 * slot)) {
            const uint32_t state = ld32(c, thread + kThreadState);
            if (state != 0 && state != 3 && sched::would_get(ld32(c, thread + kThreadStop))) return false;
        }
    if (!sched::would_get(ld32(c, archive + kArchiveMutex))) return false;
    const uint32_t at = ld32(c, entry + kEntryAt), size = ld32(c, entry + kEntrySize);
    if (at > size) return false;
    uint32_t bytes = c.eax ? c.eax : size;
    if (at + bytes > size) bytes = size - at;
    if (bytes) {
        const uint32_t first = ld32(c, archive + kFileFirst), last = ld32(c, archive + kFileLast);
        const uint32_t from = std::min(std::max(first + ld32(c, entry + kEntryPlace) + at, first), last);
        std::memcpy(c.mem + to, c.mem + from, bytes);
        st32(c, archive + kFileAt, from + bytes);
        st32(c, entry + kEntryAt, at + bytes);
    }
    ret(c, bytes, 4);
    return true;
}

uint32_t tick_count() {
    // As if Windows had been running for half a minute: a count of 0 is "never" in many programs.
    return uint32_t(uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(since_start()).count()) + 30000);
}
uint32_t polled_tick_count(const rt::Context& c) {
    constexpr int kPolls = 200;  // some 20 microseconds of them here, 200 on a small processor
    static uint32_t last = 0, stack = 0;
    static int polls = 0;
    const uint32_t now = tick_count();
    if (now != last || c.esp != stack) {
        last = now, stack = c.esp, polls = 0;
    } else if (++polls >= kPolls && !clock::is_virtual()) {
        polls = 0;
        const auto part = since_start() % std::chrono::milliseconds(1);
        sched::sleep_until(clock::now() + std::chrono::duration_cast<Ticks>((std::chrono::milliseconds(1) - part) * 100 / int64_t(g_speed)));
        return last = tick_count();
    }
    return now;
}
void set_game_speed(uint32_t percent) {
    const auto at = since_start();
    g_speed_from = host_since_start(), g_speed_at = at, g_speed = std::max(percent, 1u);
}
void pause_clock(bool paused) {
    if (paused == g_paused) return;
    if (paused) g_paused_at = clock::now();
    sched::stand_still(paused);
    if (!paused) g_paused_for += clock::now() - g_paused_at;  // (virtual time, which went on with the menu's own waits)
    g_paused = paused;
}
SystemTime to_system_time(uint64_t file_time) {
    const int64_t day = int64_t(file_time / (kSecond * 86400)) - kDaysFrom1601;  // since 1970
    const uint64_t rest = file_time % (kSecond * 86400), seconds = rest / kSecond;
    const int64_t z = day + 719468, era = z / 146097, n = z - era * 146097;
    const int64_t year = (n - n / 1460 + n / 36524 - n / 146096) / 365, left = n - (365 * year + year / 4 - year / 100);
    const int64_t m = (5 * left + 2) / 153, month = m < 10 ? m + 3 : m - 9;
    return {uint16_t(year + era * 400 + (month <= 2)),
            uint16_t(month),
            uint16_t((day + kDaysFrom1601 + 1) % 7),  // 1601-01-01 was a Monday
            uint16_t(left - (153 * m + 2) / 5 + 1),
            uint16_t(seconds / 3600),
            uint16_t(seconds / 60 % 60),
            uint16_t(seconds % 60),
            uint16_t(rest % kSecond / 10000)};
}
uint64_t to_file_time(const SystemTime& t) {
    const uint64_t seconds = uint64_t(t.hour) * 3600 + uint64_t(t.minute) * 60 + t.second;
    return (uint64_t(days_of(t.year, t.month, t.day) + kDaysFrom1601) * 86400 + seconds) * kSecond +
           uint64_t(t.millisecond) * 10000;
}
uint64_t local_file_time(uint64_t utc) {
    const std::time_t at = std::time_t(int64_t(system_file_time() / kSecond) - kDaysFrom1601 * 86400);
    std::tm local{};
#if defined(_WIN32)
    if (localtime_s(&local, &at) != 0) return utc;
#else
    if (!localtime_r(&at, &local)) return utc;
#endif
    const int64_t there = days_of(local.tm_year + 1900, local.tm_mon + 1, local.tm_mday) * 86400 +
                          local.tm_hour * 3600 + local.tm_min * 60 + local.tm_sec;
    return utc + uint64_t((there - int64_t(at)) * int64_t(kSecond));
}

void at_process_exit(void (*end)(uint32_t)) { g_process_end = end; }
void end_process(uint32_t code) {
    finish();
    std::fflush(nullptr);
    if (g_process_end) g_process_end(code);
    std::_Exit(int(code));
}

void register_kernel() {
    g_start = clock::now();
    static constexpr Import kernel[] = {
        {"GetLastError", get_last_error},
        {"SetLastError", set_last_error_import},
        {"InterlockedExchange", interlocked_exchange},
        {"InterlockedCompareExchange", interlocked_compare_exchange},
        {"InterlockedIncrement", interlocked_increment},
        {"InterlockedDecrement", interlocked_decrement},
        {"InitializeCriticalSection", initialize_critical_section},
        {"EnterCriticalSection", enter_critical_section},
        {"LeaveCriticalSection", leave_critical_section},
        {"DeleteCriticalSection", delete_critical_section},
        {"CreateThread", create_thread},
        {"ExitThread", exit_thread},
        {"GetExitCodeThread", get_exit_code_thread},
        {"SuspendThread", suspend_thread},
        {"ResumeThread", resume_thread},
        {"SetThreadPriority", set_thread_priority},
        {"GetCurrentThread", get_current_thread},
        {"GetCurrentThreadId", get_current_thread_id},
        {"GetCurrentProcess", get_current_process},
        {"GetCurrentProcessId", get_current_process_id},
        {"CloseHandle", close_handle},
        {"CreateEventA", create_event},
        {"CreateMutexA", create_mutex},
        {"CreateSemaphoreA", create_semaphore},
        {"SetEvent", set_event},
        {"ResetEvent", reset_event},
        {"PulseEvent", pulse_event},
        {"ReleaseMutex", release_mutex},
        {"ReleaseSemaphore", release_semaphore},
        {"WaitForSingleObject", wait_for_single_object},
        {"WaitForMultipleObjects", wait_for_multiple_objects},
        {"Sleep", sleep},
        {"SleepEx", sleep_ex},
        {"TlsAlloc", tls_alloc},
        {"TlsFree", tls_free},
        {"TlsGetValue", tls_get_value},
        {"TlsSetValue", tls_set_value},
        {"GetModuleHandleA", get_module_handle},
        {"LoadLibraryA", load_library},
        {"FreeLibrary", free_library},
        {"GetProcAddress", get_proc_address},
        {"GetModuleFileNameA", get_module_file_name},
        {"GetCommandLineA", get_command_line},
        {"GetStartupInfoA", get_startup_info},
        {"GetEnvironmentStrings", get_environment_strings},
        {"GetEnvironmentStringsA", get_environment_strings},
        {"GetEnvironmentStringsW", get_environment_strings_w},
        {"FreeEnvironmentStringsA", free_environment_strings},
        {"FreeEnvironmentStringsW", free_environment_strings},
        {"GetEnvironmentVariableA", get_environment_variable},
        {"ExitProcess", exit_process},
        {"TerminateProcess", terminate_process},
        {"OutputDebugStringA", output_debug_string},
        {"SetErrorMode", set_error_mode},
        {"SetHandleCount", set_handle_count},
        {"GetVersion", get_version},
        {"GetVersionExA", get_version_ex},
        {"GetSystemInfo", get_system_info},
        {"IsProcessorFeaturePresent", is_processor_feature_present},
        {"GetWindowsDirectoryA", get_windows_directory},
        {"GetSystemDirectoryA", get_system_directory},
        {"GetTickCount", get_tick_count},
        {"QueryPerformanceCounter", query_performance_counter},
        {"QueryPerformanceFrequency", query_performance_frequency},
        {"GetSystemTime", get_system_time},
        {"GetLocalTime", get_local_time},
        {"GetSystemTimeAsFileTime", get_system_time_as_file_time},
        {"FileTimeToLocalFileTime", file_time_to_local_file_time},
        {"FileTimeToSystemTime", file_time_to_system_time},
        {"CompareFileTime", compare_file_time},
        {"GetDateFormatA", get_date_format},
        {"GetTimeFormatA", get_time_format},
        {"GetUserDefaultLangID", get_user_default_lang_id},
        {"GetACP", get_acp},
        {"GetOEMCP", get_oemcp},
        {"GetCPInfo", get_cp_info},
        {"GetLocaleInfoA", get_locale_info},
        {"WideCharToMultiByte", wide_char_to_multi_byte},
        {"MultiByteToWideChar", multi_byte_to_wide_char},
        {"GetStringTypeA", get_string_type_a},
        {"GetStringTypeW", get_string_type_w},
        {"LCMapStringA", lc_map_string_a},
        {"LCMapStringW", lc_map_string_w},
        {"lstrcmpiA", lstrcmpi},
    };
    register_imports("kernel32.dll", kernel);
}

}  // namespace qilin::host::win
