// user32 and the little of gdi32 the game asks for: its window, messages, the keyboard, the mouse and its pointer.
//
// The host posts what happens (win32_window.hpp); it becomes messages here, in the order Windows has them: what is
// sent (the focus) goes to the window's procedure as soon as the game looks for messages, what is posted (keys, the
// mouse) waits in the queue, and WM_QUIT comes when that is empty.
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <utility>

#include "clock.hpp"
#include "game_addresses.hpp"
#include "path.hpp"
#include "sched.hpp"
#include "strf.hpp"
#include "typed_letters.hpp"
#include "win32_window.hpp"
#include "winhost.hpp"

namespace qilin::host::win {
namespace {

constexpr uint32_t kCreate = 0x01, kDestroy = 0x02, kMove = 0x03, kSize = 0x05, kActivate = 0x06, kSetFocus = 0x07,
                   kKillFocus = 0x08, kPaint = 0x0F, kClose = 0x10, kQuit = 0x12, kEraseBackground = 0x14,
                   kShowWindow = 0x18, kActivateApp = 0x1C, kSetCursor = 0x20, kNcCreate = 0x81, kNcDestroy = 0x82,
                   kNcActivate = 0x86, kKeyDown = 0x100, kKeyUp = 0x101, kChar = 0x102, kSysKeyDown = 0x104,
                   kSysKeyUp = 0x105, kSysChar = 0x106, kSysCommand = 0x112, kMouseMove = 0x200, kLeftDown = 0x201,
                   kMouseWheel = 0x20A, kXDown = 0x20B;
constexpr uint32_t kShift = 0x10, kControlKey = 0x11, kAlt = 0x12, kCapsLock = 0x14, kNumLock = 0x90,
                   kScrollLock = 0x91;
constexpr uint32_t kStyleVisible = 0x10000000u, kStyleChild = 0x40000000u, kStyleMinimized = 0x20000000u;

struct Rect {
    int32_t left = 0, top = 0, right = 0, bottom = 0;
};
Rect rect_at(const rt::Context& c, uint32_t at) {
    return {int32_t(ld32(c, at)), int32_t(ld32(c, at + 4)), int32_t(ld32(c, at + 8)), int32_t(ld32(c, at + 12))};
}
void put_rect(rt::Context& c, uint32_t at, const Rect& r) {
    st32(c, at, uint32_t(r.left)), st32(c, at + 4, uint32_t(r.top));
    st32(c, at + 8, uint32_t(r.right)), st32(c, at + 12, uint32_t(r.bottom));
}
// A window's frame around its client area: Windows' classic measures.
Rect with_frame(Rect r, uint32_t style, bool menu, uint32_t extended) {
    const bool caption = (style & 0x00C00000u) == 0x00C00000u;
    int32_t edge = 0;
    if (style & 0x00040000u) edge = 4;                                  // WS_THICKFRAME
    else if (caption || (style & 0x00400000u) || (extended & 1)) edge = 3;  // a dialog's
    else if (style & 0x00800000u) edge = 1;                             // WS_BORDER
    if (extended & 0x200) edge += 2;                                    // WS_EX_CLIENTEDGE
    r.left -= edge, r.top -= edge, r.right += edge, r.bottom += edge;
    if (caption) r.top -= extended & 0x80 ? 16 : 19;
    if (menu) r.top -= 19;
    return r;
}

struct WindowClass {
    std::string name;
    uint32_t atom = 0, style = 0, procedure = 0, extra = 0, instance = 0, icon = 0, cursor = 0, background = 0;
    std::vector<uint32_t> extra_words;
};
struct Window {
    uint32_t handle = 0, atom = 0, style = 0, extended = 0, procedure = 0, instance = 0, user = 0, thread = 0,
             parent = 0;
    std::string title;
    Rect outer;  // on the screen
    bool shown = false, main = false;
    Rect client() const {
        const Rect frame = with_frame({}, style, false, extended);
        return {outer.left - frame.left, outer.top - frame.top,
                std::max(outer.left - frame.left, outer.right - frame.right),
                std::max(outer.top - frame.top, outer.bottom - frame.bottom)};
    }
    Size size() const {
        const Rect r = client();
        return {uint32_t(r.right - r.left), uint32_t(r.bottom - r.top)};
    }
};

struct Message {
    uint32_t window = 0, message = 0, wparam = 0, lparam = 0, time = 0;
    int32_t x = 0, y = 0;  // the mouse on the screen
};

std::vector<WindowClass> g_classes;
std::map<uint32_t, Window> g_windows;
uint32_t g_main = 0, g_focus = 0;  // windows
bool g_active = false;
WindowHooks g_hooks;
Size g_desktop{1920, 1080};

// What the host posts, from any thread, under the lock.
struct HostEvent {
    enum Kind { key, text, move, button, wheel, active, close } kind;
    uint32_t a = 0, b = 0;
    bool down = false, extended = false;
    int32_t x = 0, y = 0;
};
std::mutex g_lock;
std::deque<HostEvent> g_events;

// The game's side: only guest threads, one at a time.
std::deque<Message> g_posted;
bool g_quitting = false;
uint32_t g_quit_code = 0;
bool g_paint = false;
std::array<uint8_t, 256> g_now{};      // 0x80 down, 1 toggled: as the keys are
std::array<uint8_t, 256> g_pressed{};  // since GetAsyncKeyState last said so
std::array<uint8_t, 256> g_seen{};     // as of the last message taken: GetKeyState
int32_t g_mouse_x = 0, g_mouse_y = 0;  // in the main window's picture

// ------------------------------------------------------------ pointers
std::map<uint32_t, std::shared_ptr<const CursorImage>> g_cursors;
uint32_t g_cursor = 0, g_cursor_told = 0xFFFFFFFFu;
int32_t g_cursor_count = 0;
uint32_t add_cursor(std::shared_ptr<const CursorImage> image) {
    static uint32_t next = 0x00020001;
    next += 2;
    g_cursors[next] = std::move(image);
    return next;
}
uint32_t stock_cursor(uint32_t number) {
    static std::map<uint32_t, uint32_t> handles;
    uint32_t& h = handles[number];
    if (!h) {
        auto image = std::make_shared<CursorImage>();
        image->stock = number;
        h = add_cursor(std::move(image));
    }
    return h;
}
void tell_cursor() {
    const uint32_t shown = g_cursor_count >= 0 ? g_cursor : 0;
    if (shown == g_cursor_told || !g_hooks.cursor || !sched::on_main_thread()) return;
    g_cursor_told = shown;
    const auto it = g_cursors.find(shown);
    g_hooks.cursor(it == g_cursors.end() ? nullptr : it->second);
}

// ------------------------------------------------------------ keys: a US keyboard
struct Typed {
    uint8_t key;
    char plain, shifted;
};
constexpr Typed kTyped[] = {{0x20, ' ', ' '},  {0x30, '0', ')'},  {0x31, '1', '!'}, {0x32, '2', '@'}, {0x33, '3', '#'},
                            {0x34, '4', '$'},  {0x35, '5', '%'},  {0x36, '6', '^'}, {0x37, '7', '&'}, {0x38, '8', '*'},
                            {0x39, '9', '('},  {0xBA, ';', ':'},  {0xBB, '=', '+'}, {0xBC, ',', '<'}, {0xBD, '-', '_'},
                            {0xBE, '.', '>'},  {0xBF, '/', '?'},  {0xC0, '`', '~'}, {0xDB, '[', '{'}, {0xDC, '\\', '|'},
                            {0xDD, ']', '}'},  {0xDE, '\'', '"'}, {0x0D, 13, 13},   {0x08, 8, 8},     {0x09, 9, 9},
                            {0x1B, 27, 27}};
struct Pad {
    uint8_t key;
    char typed;
};
constexpr Pad kPad[] = {{0x60, '0'}, {0x61, '1'}, {0x62, '2'}, {0x63, '3'}, {0x64, '4'},
                        {0x65, '5'}, {0x66, '6'}, {0x67, '7'}, {0x68, '8'}, {0x69, '9'},
                        {0x6A, '*'}, {0x6B, '+'}, {0x6D, '-'}, {0x6E, '.'}, {0x6F, '/'}};
// Scan code to key, from 1 on.
constexpr uint8_t kScans[] = {0x1B, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x30, 0xBD, 0xBB, 0x08, 0x09,
                              0x51, 0x57, 0x45, 0x52, 0x54, 0x59, 0x55, 0x49, 0x4F, 0x50, 0xDB, 0xDD, 0x0D, 0x11, 0x41,
                              0x53, 0x44, 0x46, 0x47, 0x48, 0x4A, 0x4B, 0x4C, 0xBA, 0xDE, 0xC0, 0x10, 0xDC, 0x5A, 0x58,
                              0x43, 0x56, 0x42, 0x4E, 0x4D, 0xBC, 0xBE, 0xBF, 0xA1, 0x6A, 0x12, 0x20, 0x14, 0x70, 0x71,
                              0x72, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x90, 0x91, 0x24, 0x26, 0x21, 0x6D, 0x25,
                              0x0C, 0x27, 0x6B, 0x23, 0x28, 0x22, 0x2D, 0x2E, 0x2C, 0x00, 0xE2, 0x7A, 0x7B};
// What the number pad's keys are without Num Lock: 0 to 9, and the point.
constexpr uint8_t kUnlocked[11] = {0x2D, 0x23, 0x28, 0x22, 0x25, 0x0C, 0x27, 0x24, 0x26, 0x21, 0x2E};
uint32_t scan_of(uint32_t key) {
    if (key == 0xA0) key = 0x10;
    if (key == 0xA2 || key == 0xA3) key = 0x11;
    if (key == 0xA4 || key == 0xA5) key = 0x12;
    if (key == 0x6F) return 0x35;
    // The number pad's digits have the scan codes of those.
    if (key >= 0x60 && key <= 0x69) key = kUnlocked[key - 0x60];
    if (key == 0x6E) key = kUnlocked[10];
    for (uint32_t i = 0; i < std::size(kScans); ++i)
        if (kScans[i] == key && key) return i + 1;
    return 0;
}
// What a key types with the other keys as they are; 0: nothing.
uint32_t typed_by(uint32_t key, const std::array<uint8_t, 256>& state) {
    const bool shift = (state[kShift] & 0x80) != 0, control = (state[kControlKey] & 0x80) != 0;
    if (key >= 'A' && key <= 'Z') {
        if (control) return key - 'A' + 1;
        return shift != ((state[kCapsLock] & 1) != 0) ? key : key + 32;
    }
    if (control)
        return key == 0x0D ? 10 : key == 0xDB ? 27 : key == 0xDC ? 28 : key == 0xDD ? 29 : key == 0x08 ? 127 : 0;
    for (const Typed& t : kTyped)
        if (t.key == key) return uint32_t(shift ? t.shifted : t.plain);
    for (const Pad& p : kPad)
        if (p.key == key) return uint32_t(p.typed);
    return 0;
}

// ------------------------------------------------------------ messages
Window* find(uint32_t handle) {
    const auto it = g_windows.find(handle);
    return it == g_windows.end() ? nullptr : &it->second;
}
uint32_t send(rt::Context& c, uint32_t window, uint32_t message, uint32_t wparam, uint32_t lparam) {
    const Window* w = find(window);
    return w && w->procedure ? call_guest(c, w->procedure, {window, message, wparam, lparam}) : 0;
}
uint32_t pair(int32_t low, int32_t high) { return uint32_t(low & 0xFFFF) | uint32_t(high) << 16; }
bool (*g_letter_hook)(uint32_t) = nullptr;
bool (*g_key_hook)(uint32_t, bool) = nullptr;
bool wanted_letter(uint32_t letter) { return !g_letter_hook || g_letter_hook(letter); }
void post(uint32_t window, uint32_t message, uint32_t wparam, uint32_t lparam) {
    Message m{window, message, wparam, lparam, tick_count(), g_mouse_x, g_mouse_y};
    if (const Window* w = find(window)) m.x += w->client().left, m.y += w->client().top;
    // The mouse's way isn't kept, only where it is.
    if (message == kMouseMove && !g_posted.empty() && g_posted.back().message == kMouseMove) g_posted.back() = m;
    else g_posted.push_back(m);
}
uint32_t held_buttons() {
    constexpr uint32_t kHeld[][2] = {{1, 1}, {2, 2}, {kShift, 4}, {kControlKey, 8}, {4, 0x10}, {5, 0x20}, {6, 0x40}};
    uint32_t flags = 0;
    for (const auto& [key, flag] : kHeld)
        if (g_now[key] & 0x80) flags |= flag;
    return flags;
}
void change_key(uint32_t key, bool down) {
    if (down && !(g_now[key] & 0x80)) g_now[key] ^= 1, g_pressed[key] = 1;
    g_now[key] = uint8_t((g_now[key] & 1) | (down ? 0x80 : 0));
}

// The window gets the focus or loses it, as Windows tells it.
void activate(rt::Context& c, bool active) {
    if (active == g_active || !find(g_main)) return;
    g_active = active;
    if (active) {
        send(c, g_main, kActivateApp, 1, 0);
        send(c, g_main, kNcActivate, 1, 0);
        send(c, g_main, kActivate, 1, 0);
        g_focus = g_main;
        send(c, g_main, kSetFocus, 0, 0);
        return;
    }
    // A key let go of elsewhere would stay down for ever.
    for (uint8_t& k : g_now) k &= 1;
    send(c, g_main, kNcActivate, 0, 0);
    send(c, g_main, kActivate, 0, 0);
    send(c, g_main, kActivateApp, 0, 0);
    g_focus = 0;
    send(c, g_main, kKillFocus, 0, 0);
}

void take_event(rt::Context& c, const HostEvent& e) {
    const uint32_t window = g_main;
    switch (e.kind) {
    case HostEvent::key: {
        uint32_t key = e.a & 0xFF;
        // The number pad by the game's own Num Lock, whatever the player's is: it turns that off and reads the pad as
        // arrows, Home, Page Up ... (A key goes up as what it went down as.)
        if ((key >= 0x60 && key <= 0x69) || key == 0x6E) {
            static std::array<uint8_t, 11> down_as{};
            const size_t k = key == 0x6E ? 10 : key - 0x60;
            if (e.down && !down_as[k]) down_as[k] = (g_now[kNumLock] & 1) ? uint8_t(key) : kUnlocked[k];
            key = e.down ? down_as[k] : down_as[k] ? std::exchange(down_as[k], uint8_t(0)) : key;
        }
        const bool was = (g_now[key] & 0x80) != 0, alt = (g_now[kAlt] & 0x80) != 0;
        change_key(key, e.down);
        // Both sides' keys are the one key's as well.
        if (key == kShift || key == kControlKey || key == kAlt) {
            const uint32_t side =
                key == kShift ? (e.b == 0x36 ? 0xA1 : 0xA0) : 0xA2 + 2 * (key - kControlKey) + e.extended;
            change_key(side, e.down);
            const uint32_t other = side ^ 1;
            if (!e.down && (g_now[other] & 0x80)) g_now[key] |= 0x80;
        }
        if (!window) return;
        // Alt alone, or anything with it but not Control, is the system's.
        const bool control = (g_now[kControlKey] & 0x80) != 0;
        if (e.down && !control && !alt && g_key_hook && g_key_hook(key, (g_now[kShift] & 0x80) != 0)) return;
        const bool system = (key == kAlt && !control) || (alt && !control) || key == 0x79;
        const uint32_t scan = e.b ? e.b : scan_of(key);
        uint32_t lparam =
            1 | (scan & 0xFF) << 16 | (e.extended ? 1u << 24 : 0) | (alt ? 1u << 29 : 0) | (was ? 1u << 30 : 0);
        if (!e.down) lparam |= 1u << 31;
        post(window, e.down ? (system ? kSysKeyDown : kKeyDown) : (system ? kSysKeyUp : kKeyUp), key, lparam);
        if (e.down && e.x && !system && g_hooks.sends_text)
            if (const uint32_t typed = typed_by(key, g_now); typed >= 32 && typed != 127 && wanted_letter(typed)) post(window, kChar, typed, lparam);
        return;
    }
    case HostEvent::text:
        if (window && wanted_letter(e.a)) post(window, kChar, e.a, 1);
        return;
    case HostEvent::move:
        g_mouse_x = e.x, g_mouse_y = e.y;
        if (window) post(window, kMouseMove, held_buttons(), pair(e.x, e.y));
        return;
    case HostEvent::button: {
        constexpr uint32_t kKeys[5] = {1, 2, 4, 5, 6};
        constexpr uint32_t kDown[5] = {kLeftDown, 0x204, 0x207, kXDown, kXDown};
        // A second press in time and place is a double click, for a class that asks for them.
        static uint32_t last_button = 99, last_time = 0;
        static int32_t last_x = 0, last_y = 0;
        change_key(kKeys[e.a], e.down);
        const Window* w = find(window);
        if (!w) return;
        if (e.down && e.a >= 3 && g_key_hook && g_key_hook(kKeys[e.a], false)) return;
        uint32_t message = kDown[e.a] + (e.down ? 0 : 1);
        if (e.down) {
            const uint32_t time = tick_count();
            const bool twice = last_button == e.a && time - last_time <= 500 && std::abs(last_x - g_mouse_x) <= 2 &&
                               std::abs(last_y - g_mouse_y) <= 2;
            last_button = twice ? 99 : e.a, last_time = time, last_x = g_mouse_x, last_y = g_mouse_y;
            const bool wanted = std::any_of(g_classes.begin(), g_classes.end(),
                                            [&](const WindowClass& k) { return k.atom == w->atom && (k.style & 8); });
            if (twice && wanted) message += 2;
        }
        post(window, message, held_buttons() | (e.a >= 3 ? (e.a - 2) << 16 : 0), pair(g_mouse_x, g_mouse_y));
        return;
    }
    case HostEvent::wheel:
        if (const Window* w = find(window))
            post(window, kMouseWheel, held_buttons() | uint32_t(e.x) << 16,
                 pair(g_mouse_x + w->client().left, g_mouse_y + w->client().top));
        return;
    case HostEvent::active: return activate(c, e.down);
    case HostEvent::close:
        if (window) post(window, kSysCommand, 0xF060, 0);  // SC_CLOSE
        return;
    }
}
clock::Clock::time_point g_pumped{};
void pump(rt::Context& c) {
    if (sched::on_main_thread()) {
        g_pumped = clock::now();
        if (g_hooks.pump) g_hooks.pump();
        tell_cursor();
    }
    while (true) {
        HostEvent e;
        {
            const std::lock_guard lock(g_lock);
            if (g_events.empty()) return;
            e = g_events.front();
            g_events.pop_front();
        }
        take_event(c, e);
    }
}
// For loops that look at the keys and never at the messages.
void pump_if_late(rt::Context& c) {
    if (sched::on_main_thread() && clock::now() - g_pumped > std::chrono::milliseconds(15)) pump(c);
}

// The next message in the range, taken from the queue if asked to.
std::optional<Message> next_message(rt::Context& c, uint32_t window, uint32_t low, uint32_t high, bool remove) {
    const auto in_range = [&](uint32_t m) { return (!low && !high) || (m >= low && m <= high); };
    pump(c);
    for (auto it = g_posted.begin(); it != g_posted.end(); ++it) {
        if ((window && it->window != window) || !in_range(it->message)) continue;
        const Message m = *it;
        if (remove) {
            g_posted.erase(it);
            if (m.message >= kKeyDown && m.message <= kSysKeyUp && m.message != kChar) g_seen = g_now;
            // Windows asks for the pointer before the mouse's message.
            if (m.message == kMouseMove) send(c, m.window, kSetCursor, m.window, 1 | kMouseMove << 16);
        }
        return m;
    }
    if (g_quitting) {
        if (remove) g_quitting = false;
        return Message{0, kQuit, g_quit_code, 0, tick_count(), 0, 0};
    }
    if (g_paint && g_main && (!window || window == g_main) && in_range(kPaint)) {
        if (remove) g_paint = false;
        return Message{g_main, kPaint, 0, 0, tick_count(), 0, 0};
    }
    return std::nullopt;
}
bool anything_waits() {
    const std::lock_guard lock(g_lock);
    return !g_posted.empty() || !g_events.empty() || g_quitting || g_paint;
}
void put_message(rt::Context& c, uint32_t at, const Message& m) {
    const uint32_t words[] = {m.window, m.message, m.wparam, m.lparam, m.time, uint32_t(m.x), uint32_t(m.y)};
    for (uint32_t i = 0; i < 7; ++i) st32(c, at + 4 * i, words[i]);
}

// Whether this look for a message is that of a loop which takes a name (game_addresses.hpp).
struct {
    const game::at::NameField* field = nullptr;
    std::chrono::steady_clock::time_point seen{};
    TypedName name;
    bool asked = false;  // by this look
} g_typing;
// A name's loop comes by many times a second; one that hasn't for a while is over.
bool typing() {
    return g_typing.field && std::chrono::steady_clock::now() - g_typing.seen <= std::chrono::milliseconds(400);
}
void note_typing(rt::Context& c) {
    g_typing.asked = false;
    if (ld32(c, c.esp) != game::at::kInputLooked) return;
    const uint32_t caller = ld32(c, c.esp + game::at::kInputCaller);
    const auto* const field = std::ranges::find(game::at::kNameFields, caller, &game::at::NameField::asked);
    if (field == std::ranges::end(game::at::kNameFields)) return;
    // The name as it stands now: both loops keep it in the same place above their call.
    const uint32_t at = ld32(c, c.esp + game::at::kInputCaller + game::at::kInputName);
    std::string name;
    if (guest_readable(at - 4, 4))
        if (const uint32_t size = ld32(c, at - 4); size <= 64 && guest_readable(at, size + 1))
            name.assign(reinterpret_cast<const char*>(c.mem + at), size);
    if (!typing() || g_typing.field != field) g_typing.name.begin(name);
    else g_typing.name.look(name);
    g_typing.field = field, g_typing.seen = std::chrono::steady_clock::now(), g_typing.asked = true;
}
// What a name's loop is about to get. False for a Backspace that is for a character the name never took.
bool tell_typing(const Message& m) {
    if (!g_typing.asked || !g_hooks.sends_text) return true;
    if (m.message == kKeyDown && m.wparam == 8) return g_typing.name.backspace();
    if (m.message == kChar) g_typing.name.character(m.wparam);
    return true;
}

// What the game is at, by the keys each of its looks is for; and its controller's state, which it reads and sets itself.
struct {
    platform::Scene scene = platform::Scene::Any;
    std::chrono::steady_clock::time_point named{}, looked{};
    float helm = 0;           // as wanted
    int16_t across = 0;       // as the game has it
    uint32_t quiet = 0;       // looks that find no message
    uint16_t left = 0, right = 0;
    bool map = false;  // what looked last was the map
    // A question that came up in the middle of play: since when, and how often it has looked for its answer.
    bool playing = false;
    uint32_t questions = 0;
    std::chrono::steady_clock::time_point asked{};
    PointerOver over;
} g_play;

// What the port itself has the motors do.
struct {
    uint16_t heavy = 0, light = 0;
    std::chrono::steady_clock::time_point until{};
} g_shake;

int16_t helm_as_stick(float helm) {
    if (helm == 0) return 0;
    const float push = game::at::kPadDeadZone + (1 - game::at::kPadDeadZone) * std::min(std::abs(helm) * 1.2f, 1.0f);  // (clear of the half)
    return int16_t((helm < 0 ? -1 : 1) * std::lround(push * 32767.0f));
}

// What was pressed as the question came up was meant for the ship: a question of half a second's age doesn't hear of it.
// (Its first two looks find nothing and leave it where it is: in the middle of play a scene looks for any key too.)
bool g_calm_questions = false;
bool too_early(bool playing, std::chrono::steady_clock::time_point now) {
    if (playing) return g_play.playing = true, g_play.questions = 0, false;
    if (!g_play.playing || !g_calm_questions) return false;
    if (!g_play.questions++) g_play.asked = now;
    if (g_play.questions <= 2) return true;
    if (now - g_play.asked > std::chrono::milliseconds(600)) return g_play.playing = false;
    std::erase_if(g_posted, [](const Message& m) {
        return m.message == kKeyDown || m.message == kSysKeyDown || m.message == kChar || m.message == kLeftDown || m.message == kLeftDown + 2;
    });
    return false;
}

// False: this look is to find nothing. The game answers one thing a look, and a stick that leaves its middle is one: the
// key that came with it was lost.
bool note_play(rt::Context& c) {
    namespace at = game::at;
    if (ld32(c, c.esp) != at::kInputLooked) return true;
    const auto now = std::chrono::steady_clock::now();
    g_play.looked = now;
    const uint32_t name = ld32(c, c.esp + at::kInputCaller + at::kInputKeys);
    g_play.map = name == at::kMapKeys;
    if (const auto* const keys = std::ranges::find(at::kKeysFor, name, &at::KeysFor::name); keys != std::ranges::end(at::kKeysFor))
        g_play.scene = platform::Scene(keys->scene), g_play.named = now;
    else if (now - g_play.named > std::chrono::milliseconds(250))  // (a scene asks for any key too, for a moment)
        g_play.scene = platform::Scene::Screens;
    const auto* const named = std::ranges::find(at::kKeysFor, name, &at::KeysFor::name);
    if (too_early(named != std::ranges::end(at::kKeysFor) && platform::Scene(named->scene) != platform::Scene::Screens, now)) return false;
    const auto words = [&](uint32_t where, void* to, bool write) {
        write ? std::memcpy(c.mem + where, to, 2) : std::memcpy(to, c.mem + where, 2);
    };
    g_play.over.world = g_play.scene == platform::Scene::Sailing  ? ld32(c, at::kSeaPanel) == ~0u && ld32(c, at::kSeaUnderPointer) != 1
                        : g_play.scene == platform::Scene::Battle && ld32(c, at::kBattlePanel) == ~0u;
    g_play.over.page = c.mem[at::kWheelScrolls] != 0;
    words(at::kPadMotors, &g_play.left, false), words(at::kPadMotors + 2, &g_play.right, false);
    if (int16_t across = helm_as_stick(g_play.helm); across != g_play.across && ld32(c, at::kPadThere) != 0) {
        if (!g_play.across) g_play.quiet = 2;
        words(at::kPadLeftAcross, &across, true);
        g_play.across = across;
    }
    if (!g_play.quiet) return true;
    --g_play.quiet;
    return false;
}

void peek_message(rt::Context& c) {
    note_typing(c);
    if (!note_play(c)) {
        pump(c);
        return ret(c, 0, 20);
    }
    const uint32_t out = arg(c, 0);
    const bool remove = (arg(c, 4) & 1) != 0;
    auto m = next_message(c, arg(c, 1), arg(c, 2), arg(c, 3), remove);
    while (m && remove && !tell_typing(*m)) m = next_message(c, arg(c, 1), arg(c, 2), arg(c, 3), remove);
    if (m) put_message(c, out, *m);
    ret(c, m.has_value(), 20);
}
void wait_a_little() { sched::wait_on(sched::current_id(), 4); }
void get_message(rt::Context& c) {
    while (true) {
        if (const auto m = next_message(c, arg(c, 1), arg(c, 2), arg(c, 3), true)) {
            put_message(c, arg(c, 0), *m);
            return ret(c, m->message != kQuit, 16);
        }
        wait_a_little();
    }
}
void wait_message(rt::Context& c) {
    while (pump(c), !anything_waits()) wait_a_little();
    ret(c, 1, 0);
}
// A key's message makes the one of the character it types, which comes next.
void translate_message(rt::Context& c) {
    const uint32_t m = arg(c, 0), message = ld32(c, m + 4), key = ld32(c, m + 8);
    if (message != kKeyDown && message != kSysKeyDown) return ret(c, message == kKeyUp || message == kSysKeyUp, 4);
    const uint32_t typed = typed_by(key, g_seen);
    // Printable text comes from the host, which knows the player's keyboard.
    const bool ours = !g_hooks.sends_text || message == kSysKeyDown || typed < 32 || typed == 127;
    if (typed && ours) {
        Message made{ld32(c, m), message == kKeyDown ? kChar : kSysChar, typed, ld32(c, m + 12), ld32(c, m + 16), 0, 0};
        made.x = int32_t(ld32(c, m + 20)), made.y = int32_t(ld32(c, m + 24));
        g_posted.push_front(made);
    }
    ret(c, 1, 4);
}
void dispatch_message(rt::Context& c) {
    const uint32_t m = arg(c, 0);
    ret(c, send(c, ld32(c, m), ld32(c, m + 4), ld32(c, m + 8), ld32(c, m + 12)), 4);
}
void post_quit_message(rt::Context& c) {
    g_quitting = true;
    g_quit_code = arg(c, 0);
    if (g_hooks.ending) g_hooks.ending();
    ret(c, c.eax, 4);
}
void send_message(rt::Context& c) { ret(c, send(c, arg(c, 0), arg(c, 1), arg(c, 2), arg(c, 3)), 16); }
void post_message(rt::Context& c) {
    if (arg(c, 0) && !find(arg(c, 0))) return fail(c, kErrorInvalidWindowHandle, 16);
    post(arg(c, 0), arg(c, 1), arg(c, 2), arg(c, 3));
    ret(c, 1, 16);
}

// ------------------------------------------------------------ classes and windows
WindowClass* class_of(const rt::Context& c, uint32_t name) {
    const std::string text = name >= 0x10000 ? guest_string(c, name) : std::string();
    for (WindowClass& k : g_classes)
        if (name < 0x10000 ? k.atom == name : same_name(k.name, text)) return &k;
    return nullptr;
}
void register_class(rt::Context& c, uint32_t at, uint32_t arg_bytes) {  // from its style on, the same in both forms
    const uint32_t name = ld32(c, at + 36);
    if (class_of(c, name)) return fail(c, kErrorClassAlreadyExists, arg_bytes);
    static uint32_t next = 0xC000;
    WindowClass k;
    k.name = name >= 0x10000 ? guest_string(c, name) : strf("#%u", name);
    k.atom = name >= 0x10000 ? ++next : name;
    k.style = ld32(c, at), k.procedure = ld32(c, at + 4), k.extra = ld32(c, at + 8), k.instance = ld32(c, at + 16);
    k.icon = ld32(c, at + 20), k.cursor = ld32(c, at + 24), k.background = ld32(c, at + 28);
    g_classes.push_back(k);
    ret(c, k.atom, arg_bytes);
}
void register_class_a(rt::Context& c) { register_class(c, arg(c, 0), 4); }
void register_class_ex(rt::Context& c) {
    if (ld32(c, arg(c, 0)) != 48) return fail(c, kErrorInvalidParameter, 4);
    register_class(c, arg(c, 0) + 4, 4);
}
void unregister_class(rt::Context& c) {
    const WindowClass* k = class_of(c, arg(c, 0));
    if (!k) return fail(c, kErrorClassNotFound, 8);
    const uint32_t atom = k->atom;
    std::erase_if(g_classes, [&](const WindowClass& one) { return one.atom == atom; });
    ret(c, 1, 8);
}
uint32_t* class_word(WindowClass& k, int32_t index) {
    switch (index) {
    case -26: return &k.style;
    case -24: return &k.procedure;
    case -16: return &k.instance;
    case -14: return &k.icon;
    case -12: return &k.cursor;
    case -10: return &k.background;
    default: return nullptr;
    }
}
void class_long(rt::Context& c, bool set, uint32_t arg_bytes) {
    const Window* w = find(arg(c, 0));
    if (!w) return fail(c, kErrorInvalidWindowHandle, arg_bytes);
    for (WindowClass& k : g_classes) {
        if (k.atom != w->atom) continue;
        uint32_t* word = class_word(k, int32_t(arg(c, 1)));
        if (!word) stop(c, strf("a window class's value %d isn't implemented", int32_t(arg(c, 1))));
        const uint32_t before = *word;
        if (set) *word = arg(c, 2);
        return ret(c, before, arg_bytes);
    }
    fail(c, kErrorClassNotFound, arg_bytes);
}
void set_class_long(rt::Context& c) { class_long(c, true, 12); }
void get_class_long(rt::Context& c) { class_long(c, false, 8); }

// (extended, class, title, style, x, y, width, height, parent, menu, instance, argument)
void create_window(rt::Context& c) {
    const WindowClass* k = class_of(c, arg(c, 1));
    if (!k) return fail(c, kErrorClassNotFound, 48);
    static uint32_t next = 0x00010100;
    Window w;
    w.handle = next += 2;
    w.atom = k->atom;
    w.procedure = k->procedure;
    w.extended = arg(c, 0);
    w.title = guest_string(c, arg(c, 2));
    w.style = arg(c, 3);
    w.parent = arg(c, 8);
    w.instance = arg(c, 10);
    w.thread = sched::current_id();
    constexpr int32_t kDefault = INT32_MIN;
    int32_t x = int32_t(arg(c, 4)), y = int32_t(arg(c, 5)), width = int32_t(arg(c, 6)), height = int32_t(arg(c, 7));
    if (x == kDefault) x = y = 0;
    if (width == kDefault) width = int32_t(g_desktop.width) * 3 / 4, height = int32_t(g_desktop.height) * 3 / 4;
    w.outer = {x, y, x + width, y + height};
    const bool visible = (w.style & kStyleVisible) != 0;
    w.main = !g_main && !(w.style & kStyleChild);
    const uint32_t handle = w.handle;
    if (w.main) g_main = handle;
    g_windows[handle] = w;

    // CREATESTRUCT: the arguments from the last on.
    c.esp -= 48;
    const uint32_t info = c.esp;
    const uint32_t from = c.esp + 48 + 4;
    for (uint32_t i = 0; i < 12; ++i) st32(c, info + 4 * i, ld32(c, from + 4 * (11 - i)));
    st32(c, info + 16, uint32_t(height)), st32(c, info + 20, uint32_t(width));
    st32(c, info + 24, uint32_t(y)), st32(c, info + 28, uint32_t(x));
    const bool made = send(c, handle, kNcCreate, 0, info) && send(c, handle, kCreate, 0, info) != 0xFFFFFFFFu;
    c.esp += 48;
    if (!made) {
        g_windows.erase(handle);
        if (g_main == handle) g_main = 0;
        return ret(c, 0, 48);
    }
    const Size size = w.size();
    if (w.main && g_hooks.created) g_hooks.created(utf8_of_ansi(w.title), size.width, size.height);
    if (visible) {
        if (Window* now = find(handle)) now->shown = true;
        send(c, handle, kShowWindow, 1, 0);
        if (w.main) activate(c, true);
        g_paint = w.main;
    }
    send(c, handle, kSize, 0, pair(int32_t(size.width), int32_t(size.height)));
    send(c, handle, kMove, 0, pair(w.client().left, w.client().top));
    ret(c, find(handle) ? handle : 0, 48);
}
void destroy(rt::Context& c, uint32_t handle) {
    if (handle == g_main) activate(c, false);
    send(c, handle, kDestroy, 0, 0);
    send(c, handle, kNcDestroy, 0, 0);
    std::erase_if(g_posted, [&](const Message& m) { return m.window == handle; });
    g_windows.erase(handle);
    if (handle != g_main) return;
    g_main = 0;
    g_paint = false;
    if (g_hooks.destroyed) g_hooks.destroyed();
}
void destroy_window(rt::Context& c) {
    const uint32_t handle = arg(c, 0);
    if (!find(handle)) return fail(c, kErrorInvalidWindowHandle, 4);
    destroy(c, handle);
    ret(c, 1, 4);
}
void show_window(rt::Context& c) {
    const uint32_t handle = arg(c, 0), how = arg(c, 1);
    Window* w = find(handle);
    if (!w) return fail(c, kErrorInvalidWindowHandle, 8);
    const bool before = w->shown, minimized = how == 2 || how == 6 || how == 7, shown = how != 0;
    w->shown = shown;
    // (The main one: the game minimises it for its page of the web, and the player's own never was. It isn't either.)
    if (w->main && how == 6 && before) return ret(c, before, 8);
    w->style = (w->style & ~(kStyleVisible | kStyleMinimized)) | (shown ? kStyleVisible : 0) |
               (minimized ? kStyleMinimized : 0);
    const Size size = w->size();
    const bool main = w->main;
    if (before != shown) send(c, handle, kShowWindow, shown, 0);
    if (minimized) {
        send(c, handle, kSize, 1, 0);
    } else if (shown && !before) {
        if (main) activate(c, true), g_paint = true;
        send(c, handle, kSize, 0, pair(int32_t(size.width), int32_t(size.height)));
    }
    ret(c, before, 8);
}
void move_window(rt::Context& c) {
    const uint32_t handle = arg(c, 0);
    Window* w = find(handle);
    if (!w) return fail(c, kErrorInvalidWindowHandle, 24);
    const Rect before = w->client();
    const Size old = w->size();
    const int32_t x = int32_t(arg(c, 1)), y = int32_t(arg(c, 2));
    w->outer = {x, y, x + int32_t(arg(c, 3)), y + int32_t(arg(c, 4))};
    const Rect now = w->client();
    const Size size = w->size();
    const bool main = w->main;
    if (now.left != before.left || now.top != before.top) send(c, handle, kMove, 0, pair(now.left, now.top));
    if (size.width != old.width || size.height != old.height) {
        if (main && g_hooks.resized) g_hooks.resized(size.width, size.height);
        send(c, handle, kSize, 0, pair(int32_t(size.width), int32_t(size.height)));
    }
    ret(c, 1, 24);
}
void adjust_window_rect(rt::Context& c) {
    put_rect(c, arg(c, 0), with_frame(rect_at(c, arg(c, 0)), arg(c, 1), arg(c, 2) != 0, arg(c, 3)));
    ret(c, 1, 16);
}
void def_window_proc(rt::Context& c) {
    const uint32_t handle = arg(c, 0), message = arg(c, 1), wparam = arg(c, 2), lparam = arg(c, 3);
    uint32_t result = 0;
    switch (message) {
    case kNcCreate:
    case kNcActivate:
    case kEraseBackground:
    case 0x13: result = 1; break;  // WM_QUERYOPEN
    case kClose:
        if (find(handle)) destroy(c, handle);
        break;
    case kSysCommand:
        if ((wparam & 0xFFF0) == 0xF060) send(c, handle, kClose, 0, 0);
        break;
    case kSysKeyDown:
        if (wparam == 0x73) post(handle, kSysCommand, 0xF060, 0);  // Alt and F4
        break;
    case kSetCursor:
        if ((lparam & 0xFFFF) == 1)
            if (const Window* w = find(handle))
                for (const WindowClass& k : g_classes)
                    if (k.atom == w->atom && k.cursor) g_cursor = k.cursor, result = 1;
        tell_cursor();
        break;
    default: break;
    }
    ret(c, result, 16);
}
void find_window(rt::Context& c) {
    const uint32_t name = arg(c, 0), title = arg(c, 1);
    const WindowClass* k = name ? class_of(c, name) : nullptr;
    for (const auto& [handle, w] : g_windows)
        if ((!name || (k && k->atom == w.atom)) && (!title || same_name(w.title, guest_string(c, title))))
            return ret(c, handle, 8);
    ret(c, 0, 8);
}
void is_iconic(rt::Context& c) {
    const Window* w = find(arg(c, 0));
    ret(c, w && (w->style & kStyleMinimized), 4);
}
void is_window_visible(rt::Context& c) {
    const Window* w = find(arg(c, 0));
    ret(c, w && w->shown, 4);
}
void is_window(rt::Context& c) { ret(c, find(arg(c, 0)) != nullptr, 4); }
// The host's window is brought to the front by the player, never by the game.
void set_foreground_window(rt::Context& c) { ret(c, find(arg(c, 0)) != nullptr, 4); }
void get_active_window(rt::Context& c) { ret(c, g_active ? g_main : 0, 0); }
void get_focus(rt::Context& c) { ret(c, g_focus, 0); }
void get_top_window(rt::Context& c) { ret(c, arg(c, 0) ? 0 : g_main, 4); }
void get_window(rt::Context& c) { ret(c, 0, 8); }  // it has neither children nor neighbours
void get_window_thread(rt::Context& c) {
    const Window* w = find(arg(c, 0));
    if (!w) return fail(c, kErrorInvalidWindowHandle, 8);
    if (arg(c, 1)) st32(c, arg(c, 1), 0x6A4);  // GetCurrentProcessId's
    ret(c, w->thread, 8);
}
void get_window_long(rt::Context& c) {
    const Window* w = find(arg(c, 0));
    if (!w) return fail(c, kErrorInvalidWindowHandle, 8);
    switch (int32_t(arg(c, 1))) {
    case -4: return ret(c, w->procedure, 8);
    case -6: return ret(c, w->instance, 8);
    case -8: return ret(c, w->parent, 8);
    case -16: return ret(c, w->style, 8);
    case -20: return ret(c, w->extended, 8);
    case -21: return ret(c, w->user, 8);
    default: stop(c, strf("a window's value %d isn't implemented", int32_t(arg(c, 1))));
    }
}
void get_window_rect(rt::Context& c) {
    const Window* w = find(arg(c, 0));
    if (!w) return fail(c, kErrorInvalidWindowHandle, 8);
    put_rect(c, arg(c, 1), w->outer);
    ret(c, 1, 8);
}
void get_client_rect(rt::Context& c) {
    const Window* w = find(arg(c, 0));
    if (!w) return fail(c, kErrorInvalidWindowHandle, 8);
    const Size size = w->size();
    put_rect(c, arg(c, 1), {0, 0, int32_t(size.width), int32_t(size.height)});
    ret(c, 1, 8);
}
void move_point(rt::Context& c, int32_t sign) {
    const Window* w = find(arg(c, 0));
    if (!w) return fail(c, kErrorInvalidWindowHandle, 8);
    const uint32_t p = arg(c, 1);
    st32(c, p, ld32(c, p) + uint32_t(sign * w->client().left));
    st32(c, p + 4, ld32(c, p + 4) + uint32_t(sign * w->client().top));
    ret(c, 1, 8);
}
void screen_to_client(rt::Context& c) { move_point(c, -1); }
void client_to_screen(rt::Context& c) { move_point(c, 1); }
void begin_paint(rt::Context& c) {
    const Window* w = find(arg(c, 0));
    if (!w) return fail(c, kErrorInvalidWindowHandle, 8);
    const uint32_t out = arg(c, 1);
    std::memset(range(c, out, 64), 0, 64);
    st32(c, out, 0x01010001);
    put_rect(c, out + 8, {0, 0, int32_t(w->size().width), int32_t(w->size().height)});
    g_paint = false;
    ret(c, 0x01010001, 8);
}
void end_paint(rt::Context& c) { ret(c, 1, 8); }

// ------------------------------------------------------------ the pointer
void load_cursor(rt::Context& c) {
    const uint32_t name = arg(c, 1);
    if (arg(c, 0) || name >= 0x10000)
        stop(c, name < 0x10000 ? strf("LoadCursorA of the program's pointer %u isn't implemented", name)
                               : "LoadCursorA of \"" + guest_string(c, name) + "\" isn't implemented");
    ret(c, stock_cursor(name), 8);
}
void load_cursor_from_file(rt::Context& c) {
    const std::string name = guest_string(c, arg(c, 0));
    static std::map<std::string, uint32_t> loaded;
    uint32_t& h = loaded[full_path(name)];
    if (!h) {
        std::vector<uint8_t> bytes;
        const std::filesystem::path path = host_file(name);
        if (path.empty()) return fail(c, kErrorFileNotFound, 4);
        if (std::FILE* f = open_file(path, "rb")) {
            uint8_t block[4096];
            for (size_t n; (n = std::fread(block, 1, sizeof block, f)) > 0;)
                bytes.insert(bytes.end(), block, block + n);
            std::fclose(f);
        }
        auto image = read_cursor(bytes);
        if (!image) {
            warn("%s isn't a mouse pointer this can read\n", name.c_str());
            return fail(c, kErrorResourceNotFound, 4);
        }
        h = add_cursor(std::move(image));
    }
    ret(c, h, 4);
}
void set_cursor(rt::Context& c) {
    const uint32_t before = g_cursor, h = arg(c, 0);
    if (h && !g_cursors.contains(h)) return fail(c, kErrorInvalidCursorHandle, 4);
    g_cursor = h;
    tell_cursor();
    ret(c, before, 4);
}
void get_cursor(rt::Context& c) { ret(c, g_cursor, 0); }
void show_cursor(rt::Context& c) {
    g_cursor_count += arg(c, 0) ? 1 : -1;
    tell_cursor();
    ret(c, uint32_t(g_cursor_count), 4);
}
void get_cursor_pos(rt::Context& c) {
    pump_if_late(c);
    const Window* w = find(g_main);
    const Rect at = w ? w->client() : Rect{};
    st32(c, arg(c, 0), uint32_t(g_mouse_x + at.left));
    st32(c, arg(c, 0) + 4, uint32_t(g_mouse_y + at.top));
    ret(c, 1, 4);
}
void load_icon(rt::Context& c) { ret(c, 0x00030001 + 2 * (arg(c, 1) & 0xFFFF), 8); }  // never drawn

// ------------------------------------------------------------ the keyboard
void get_async_key_state(rt::Context& c) {
    pump_if_late(c);
    const uint32_t key = arg(c, 0) & 0xFF;
    const uint32_t state = (g_now[key] & 0x80 ? 0x8000u : 0u) | std::exchange(g_pressed[key], uint8_t(0));
    ret(c, state & 0x8000 ? state | 0xFFFF0000u : state, 4);
}
void get_key_state(rt::Context& c) {
    const uint8_t state = g_seen[arg(c, 0) & 0xFF];
    ret(c, (state & 0x80 ? 0xFFFFFF80u : 0u) | (state & 1), 4);
}
void get_keyboard_state(rt::Context& c) {
    std::memcpy(range(c, arg(c, 0), 256), g_seen.data(), 256);
    ret(c, 1, 4);
}
void set_keyboard_state(rt::Context& c) {
    std::memcpy(g_seen.data(), range(c, arg(c, 0), 256), 256);
    // The locks are the keyboard's, whoever turns them.
    for (const uint32_t key : {kCapsLock, kNumLock, kScrollLock})
        g_now[key] = uint8_t((g_now[key] & 0x80) | (g_seen[key] & 1));
    ret(c, 1, 4);
}
// The game turns Num Lock on and off with this. Only its own keyboard hears of it.
void send_input(rt::Context& c) {
    const uint32_t count = arg(c, 0), list = arg(c, 1), size = arg(c, 2);
    if (size != 28) return fail(c, kErrorInvalidParameter, 12);
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t at = list + 28 * i;
        if (ld32(c, at) != 1) stop(c, strf("SendInput of the kind %u isn't implemented", ld32(c, at)));
        const uint32_t flags = ld32(c, at + 8);
        post_key(ld16(c, at + 4), ld16(c, at + 6), (flags & 1) != 0, !(flags & 2));
    }
    ret(c, count, 12);
}
void map_virtual_key(rt::Context& c) {
    const uint32_t code = arg(c, 0), kind = arg(c, 1);
    uint32_t result = 0;
    if (kind == 0) {
        result = scan_of(code);
    } else if (kind == 1 || kind == 3) {
        result = code >= 1 && code <= std::size(kScans) ? kScans[code - 1] : 0;
        if (kind == 3 && result == kShift) result = code == 0x36 ? 0xA1 : 0xA0;
        if (kind == 3 && code == 0x36) result = 0xA1;
        if (kind == 1 && code == 0x36) result = kShift;
    } else if (kind == 2) {
        if (code >= 'A' && code <= 'Z') result = code;
        for (const Typed& t : kTyped)
            if (t.key == code) result = uint32_t(t.plain);
        for (const Pad& p : kPad)
            if (p.key == code) result = uint32_t(p.typed);
    } else {
        stop(c, strf("MapVirtualKeyA of the kind %u isn't implemented", kind));
    }
    ret(c, result, 8);
}
void vk_key_scan(rt::Context& c) {
    const uint8_t ch = uint8_t(arg(c, 0));
    uint32_t result = 0xFFFFFFFFu;
    if (ch >= 'a' && ch <= 'z') result = ch - 32u;
    else if (ch >= 'A' && ch <= 'Z') result = ch | 0x100u;
    else if (ch >= 1 && ch <= 26 && ch != 8 && ch != 9 && ch != 13) result = (ch + 64u) | 0x200u;
    else
        for (const Typed& t : kTyped) {
            if (uint8_t(t.plain) == ch) result = t.key;
            else if (uint8_t(t.shifted) == ch) result = t.key | 0x100u;
            else continue;
            break;
        }
    ret(c, result, 4);
}

// ------------------------------------------------------------ the system
void system_parameters_info(rt::Context& c) {
    // The keyboard's helps for the disabled: none is on, and what the game switches off stays as the player has it.
    const uint32_t what = arg(c, 0), size = arg(c, 1), at = arg(c, 2);
    switch (what) {
    case 0x32:                   // SPI_GETFILTERKEYS
    case 0x34:                   // SPI_GETTOGGLEKEYS
    case 0x36:                   // SPI_GETMOUSEKEYS
    case 0x3A:                   // SPI_GETSTICKYKEYS
        if (size < 8 || size > 64 || ld32(c, at) != size) return fail(c, kErrorInvalidParameter, 16);
        std::memset(range(c, at, size) + 4, 0, size - 4);
        break;
    case 0x33:
    case 0x35:
    case 0x37:
    case 0x3B: break;
    default: stop(c, strf("SystemParametersInfoA of %X isn't implemented", what));
    }
    ret(c, 1, 16);
}
void get_system_metrics(rt::Context& c) {
    uint32_t v = 0;
    switch (arg(c, 0)) {
    case 0: v = g_desktop.width; break;
    case 1: v = g_desktop.height; break;
    case 4: v = 19; break;   // SM_CYCAPTION
    case 5:
    case 6: v = 1; break;
    case 7:
    case 8: v = 3; break;
    case 13:
    case 14: v = 32; break;  // a pointer's
    case 15: v = 19; break;
    case 16: v = g_desktop.width; break;
    case 17: v = g_desktop.height - 19; break;
    case 19: v = 1; break;   // SM_MOUSEPRESENT
    case 32:
    case 33: v = 4; break;
    case 43: v = 5; break;   // its buttons
    case 75: v = 1; break;   // its wheel
    case 78: v = g_desktop.width; break;
    case 79: v = g_desktop.height; break;
    case 80: v = 1; break;
    default: stop(c, strf("GetSystemMetrics of %u isn't implemented", arg(c, 0)));
    }
    ret(c, v, 4);
}
void message_box(rt::Context& c) {
    const std::string text = utf8_of_ansi(guest_string(c, arg(c, 1))), title = utf8_of_ansi(guest_string(c, arg(c, 2)));
    const uint32_t type = arg(c, 3);
    warn("the game says \"%s\": %s\n", title.c_str(), text.c_str());
    if (g_hooks.message_box) return ret(c, g_hooks.message_box(title, text, type), 16);
    // Only a message: nobody need answer. A question can't be answered for the player.
    if (type & 15) stop(c, "the game asks \"" + text + "\", and there is nobody to answer");
    ret(c, 1, 16);
}

// ------------------------------------------------------------ gdi32
constexpr uint32_t kScreen = 0x01010001;  // the one device context, which nothing can be drawn to
void get_dc(rt::Context& c) { ret(c, kScreen, 4); }
void release_dc(rt::Context& c) { ret(c, 1, 8); }
void get_device_caps(rt::Context& c) {
    uint32_t v = 0;
    switch (arg(c, 1)) {
    case 2: v = 1; break;            // a raster display
    case 4: v = 508; break;
    case 6: v = 286; break;
    case 8: v = g_desktop.width; break;
    case 10: v = g_desktop.height; break;
    case 12: v = 32; break;          // bits a pixel
    case 14: v = 1; break;
    case 24: v = 0xFFFFFFFFu; break;
    case 38: v = 0x7E99; break;
    case 88:
    case 90: v = 96; break;
    case 104:
    case 106: v = 0; break;
    case 108: v = 24; break;
    case 116: v = 60; break;
    case 117: v = g_desktop.height; break;
    case 118: v = g_desktop.width; break;
    default: stop(c, strf("GetDeviceCaps of %u isn't implemented", arg(c, 1)));
    }
    ret(c, v, 8);
}
void get_stock_object(rt::Context& c) { ret(c, arg(c, 0) < 20 ? 0x01900010 + arg(c, 0) : 0, 4); }
void delete_object(rt::Context& c) { ret(c, arg(c, 0) != 0, 4); }

void add_event(const HostEvent& e) {
    const std::lock_guard lock(g_lock);
    g_events.push_back(e);
}

}  // namespace

void set_window_hooks(const WindowHooks& hooks) { g_hooks = hooks; }
const WindowHooks& window_hooks() { return g_hooks; }
void set_desktop_size(Size size) { g_desktop = size; }
bool window_exists() { return g_main != 0; }
void post_key(uint32_t key, uint32_t scan, bool extended, bool down, bool types) {
    // A Shift, Control or Alt key by its side is the one key with its side's scan code (take_event tells them apart).
    if (key >= 0xA0 && key <= 0xA5) {
        const bool right = (key & 1) != 0;
        key = kShift + (key - 0xA0) / 2;
        scan = key == kShift ? (right ? 0x36u : 0x2Au) : scan_of(key);
        extended = right && key != kShift;
    }
    add_event({HostEvent::key, key, scan, down, extended, types, 0});
}
void post_text(const char* utf8) {
    for (const char ch : ansi_of_utf8(utf8))
        if (uint8_t(ch) >= 32 && ch != 127) add_event({HostEvent::text, uint8_t(ch), 0, true, false, 0, 0});
}
void post_mouse_move(int32_t x, int32_t y) { add_event({HostEvent::move, 0, 0, false, false, x, y}); }
void post_mouse_button(MouseButton button, bool down) {
    add_event({HostEvent::button, uint32_t(button), 0, down, false, 0, 0});
}
void post_mouse_wheel(int32_t delta) { add_event({HostEvent::wheel, 0, 0, false, false, delta, 0}); }
void post_active(bool active) { add_event({HostEvent::active, 0, 0, active, false, 0, 0}); }
void post_close() { add_event({HostEvent::close, 0, 0, false, false, 0, 0}); }

platform::Scene scene() { return g_play.scene; }
void set_calm_questions(bool on) { g_calm_questions = on; }
void set_letter_hook(bool (*hook)(uint32_t)) { g_letter_hook = hook; }
void set_key_hook(bool (*hook)(uint32_t, bool)) { g_key_hook = hook; }
void press_again(uint32_t key) {
    if (g_main) post(g_main, kKeyDown, key, 1 | (scan_of(key) & 0xFF) << 16);
}
bool on_map() { return g_play.map; }
PointerOver pointer_over() { return g_play.over; }
void steer(float helm) { g_play.helm = helm; }
void shake(uint16_t heavy, uint16_t light, uint32_t ms) { g_shake = {heavy, light, std::chrono::steady_clock::now() + std::chrono::milliseconds(ms)}; }
std::pair<uint16_t, uint16_t> motors() {
    // (A game that stands still, as in a film, would leave them running.)
    if (std::chrono::steady_clock::now() - g_play.looked > std::chrono::milliseconds(500)) return {};
    const bool shakes = std::chrono::steady_clock::now() < g_shake.until;
    return {std::max(g_play.left, shakes ? g_shake.heavy : uint16_t(0)), std::max(g_play.right, shakes ? g_shake.light : uint16_t(0))};
}

std::optional<TypingField> typing_field() {
    if (!typing()) return {};
    const auto& f = *g_typing.field;
    constexpr float w = game::at::kLayoutWidth, h = game::at::kLayoutHeight;
    return TypingField{f.left / w, f.top / h, f.width / w, f.height / h, utf8_of_ansi(g_typing.name.name()), g_typing.name.changes()};
}

void register_user() {
    static constexpr Import user[] = {
        {"PeekMessageA", peek_message},
        {"GetMessageA", get_message},
        {"WaitMessage", wait_message},
        {"TranslateMessage", translate_message},
        {"DispatchMessageA", dispatch_message},
        {"PostQuitMessage", post_quit_message},
        {"PostMessageA", post_message},
        {"SendMessageA", send_message},
        {"RegisterClassA", register_class_a},
        {"RegisterClassExA", register_class_ex},
        {"UnregisterClassA", unregister_class},
        {"SetClassLongA", set_class_long},
        {"GetClassLongA", get_class_long},
        {"CreateWindowExA", create_window},
        {"DestroyWindow", destroy_window},
        {"ShowWindow", show_window},
        {"MoveWindow", move_window},
        {"AdjustWindowRectEx", adjust_window_rect},
        {"DefWindowProcA", def_window_proc},
        {"FindWindowA", find_window},
        {"IsIconic", is_iconic},
        {"IsWindowVisible", is_window_visible},
        {"IsWindow", is_window},
        {"SetForegroundWindow", set_foreground_window},
        {"GetActiveWindow", get_active_window},
        {"GetFocus", get_focus},
        {"GetTopWindow", get_top_window},
        {"GetWindow", get_window},
        {"GetWindowThreadProcessId", get_window_thread},
        {"GetWindowLongA", get_window_long},
        {"GetWindowRect", get_window_rect},
        {"GetClientRect", get_client_rect},
        {"ScreenToClient", screen_to_client},
        {"ClientToScreen", client_to_screen},
        {"BeginPaint", begin_paint},
        {"EndPaint", end_paint},
        {"LoadCursorA", load_cursor},
        {"LoadCursorFromFileA", load_cursor_from_file},
        {"SetCursor", set_cursor},
        {"GetCursor", get_cursor},
        {"ShowCursor", show_cursor},
        {"GetCursorPos", get_cursor_pos},
        {"LoadIconA", load_icon},
        {"GetAsyncKeyState", get_async_key_state},
        {"GetKeyState", get_key_state},
        {"GetKeyboardState", get_keyboard_state},
        {"SetKeyboardState", set_keyboard_state},
        {"SendInput", send_input},
        {"MapVirtualKeyA", map_virtual_key},
        {"VkKeyScanA", vk_key_scan},
        {"SystemParametersInfoA", system_parameters_info},
        {"GetSystemMetrics", get_system_metrics},
        {"MessageBoxA", message_box},
        {"GetDC", get_dc},
        {"ReleaseDC", release_dc},
    };
    register_imports("user32.dll", user);
    static constexpr Import gdi[] = {
        {"GetDeviceCaps", get_device_caps},
        {"GetStockObject", get_stock_object},
        {"DeleteObject", delete_object},
    };
    register_imports("gdi32.dll", gdi);
}

}  // namespace qilin::host::win
