// winmm: RIFF files (mmio), the joystick, and the millisecond clock.
#include <cstring>
#include <map>

#include "strf.hpp"
#include "win32_files.hpp"
#include "win32_window.hpp"
#include "winhost.hpp"

namespace qilin::host::win {
namespace {

void (*g_time_hook)(rt::Context&) = nullptr;
void time_get_time(rt::Context& c) {
    if (g_time_hook) g_time_hook(c);
    ret(c, polled_tick_count(c), 0);
}
// The clock here is always as fine as it gets.
void time_period(rt::Context& c) { ret(c, 0, 4); }

// ------------------------------------------------------------ mmio: a handle is the file's own
constexpr uint32_t kChunkNotFound = 265, kInvalidHandle = 5, kCannotSeek = 263;
constexpr uint32_t kRiff = 0x46464952u, kList = 0x5453494Cu;

void mmio_open(rt::Context& c) {
    const uint32_t name = arg(c, 0), info = arg(c, 1), flags = arg(c, 2);
    if (!name || (flags & ~0x10000u & ~0x70u)) stop(c, strf("mmioOpenA with flags %X isn't implemented", flags));
    uint32_t error = 0;
    const uint32_t h = open_guest_file(text_at(c, name), true, false, Disposition::open_existing, &error);
    if (info) st32(c, info + 12, h ? 0 : 257);  // MMIOERR_FILENOTFOUND
    ret(c, h, 12);
}
void mmio_close(rt::Context& c) { ret(c, close_open_file(arg(c, 0)) ? 0 : kInvalidHandle, 8); }
void mmio_read(rt::Context& c) {
    const uint32_t bytes = arg(c, 2);
    uint32_t done = 0;
    const bool good = read_open_file(arg(c, 0), range(c, arg(c, 1), bytes), bytes, &done);
    ret(c, good ? done : 0xFFFFFFFFu, 12);
}
void mmio_seek(rt::Context& c) { ret(c, uint32_t(seek_open_file(arg(c, 0), int32_t(arg(c, 1)), int(arg(c, 2)))), 12); }
void mmio_string_to_fourcc(rt::Context& c) {
    const uint32_t flags = arg(c, 1);
    std::string four = guest_string(c, arg(c, 0)).substr(0, 4);
    four.resize(4, ' ');
    if (flags & 0x10)  // MMIO_TOUPPER
        for (char& ch : four) ch = char(upper_ansi(uint8_t(ch)));
    uint32_t v = 0;
    std::memcpy(&v, four.data(), 4);
    ret(c, v, 8);
}
// mmioDescend(file, chunk, parent, flags): MMCKINFO is {name, size, type, where its data begins, flags}
void mmio_descend(rt::Context& c) {
    const uint32_t file = arg(c, 0), chunk = arg(c, 1), parent = arg(c, 2), flags = arg(c, 3);
    constexpr uint32_t kFindChunk = 0x10, kFindRiff = 0x20, kFindList = 0x40;
    if (!is_open_file(file)) return ret(c, kInvalidHandle, 16);
    const uint32_t wanted = flags & kFindRiff ? kRiff : flags & kFindList ? kList : ld32(c, chunk);
    const uint32_t type = ld32(c, chunk + 8);
    const int64_t end = parent ? int64_t(ld32(c, parent + 12)) + ld32(c, parent + 4) : open_file_size(file);
    while (true) {
        uint32_t head[3] = {}, done = 0;
        const int64_t at = seek_open_file(file, 0, 1);
        if (at < 0) return ret(c, kCannotSeek, 16);
        if (at + 8 > end || !read_open_file(file, head, 8, &done) || done != 8) return ret(c, kChunkNotFound, 16);
        const bool list = head[0] == kRiff || head[0] == kList;
        if (list) read_open_file(file, head + 2, 4, &done);
        const bool any = !(flags & (kFindChunk | kFindRiff | kFindList));
        if (any || (head[0] == wanted && (flags & kFindChunk || head[2] == type))) {
            const uint32_t words[5] = {head[0], head[1], list ? head[2] : 0, uint32_t(at + 8), 0};
            for (uint32_t i = 0; i < 5; ++i) st32(c, chunk + 4 * i, words[i]);
            return ret(c, 0, 16);
        }
        seek_open_file(file, at + 8 + int64_t(head[1]) + (head[1] & 1), 0);
    }
}

// ------------------------------------------------------------ joysticks: JOYINFOEX
bool (*g_read)(uint32_t, JoystickState*) = nullptr;
void joy_get_pos_ex(rt::Context& c) {
    const uint32_t id = arg(c, 0), out = arg(c, 1);
    if (ld32(c, out) != 52) return ret(c, 165, 8);  // JOYERR_PARMS
    JoystickState s;
    if (!g_read || !g_read(id, &s)) return ret(c, 167, 8);  // JOYERR_UNPLUGGED
    uint32_t pressed = 0;
    for (uint32_t b = s.buttons; b; b &= b - 1) ++pressed;
    const uint32_t words[] = {s.x, s.y, s.z, s.r, s.u, s.v, s.buttons, pressed, s.hat < 0 ? 0xFFFFu : uint32_t(s.hat),
                              0,   0};
    for (uint32_t i = 0; i < 11; ++i) st32(c, out + 8 + 4 * i, words[i]);
    ret(c, 0, 8);
}

}  // namespace

void set_time_hook(void (*hook)(rt::Context&)) { g_time_hook = hook; }

void set_joystick_source(bool (*read)(uint32_t, JoystickState*)) { g_read = read; }

void register_miles();         // miles.cpp
void register_direct_sound();  // win32_dsound.cpp

void register_multimedia() {
    static constexpr Import winmm[] = {
        {"timeGetTime", time_get_time},
        {"timeBeginPeriod", time_period},
        {"timeEndPeriod", time_period},
        {"mmioOpenA", mmio_open},
        {"mmioClose", mmio_close},
        {"mmioRead", mmio_read},
        {"mmioSeek", mmio_seek},
        {"mmioDescend", mmio_descend},
        {"mmioStringToFOURCCA", mmio_string_to_fourcc},
        {"joyGetPosEx", joy_get_pos_ex},
    };
    register_imports("winmm.dll", winmm);
    register_miles();
    register_direct_sound();
}

}  // namespace qilin::host::win
