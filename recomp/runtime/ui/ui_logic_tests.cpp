// The settings menu's logic that needs no window: the controller's Back and
// Start shortcut (menu_shortcut.hpp) and the frame-time overlay's figures
// (frame_times.hpp). Neither had a test; the shortcut's last fix (a release
// with no press tracked must not rearm it) is checked here.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "auto_choice.hpp"
#include "card_ease.hpp"
#include "career_story.hpp"
#include "careers.hpp"
#include "early_wait.hpp"
#include "processor_ease.hpp"
#include "frame_times.hpp"
#include "held_back.hpp"
#include "menu_layout.hpp"
#include "menu_shortcut.hpp"
#include "menu_touch.hpp"
#include "name_keys.hpp"
#include "refused_text.hpp"
#include "screenshot_name.hpp"
#include "sign_places.hpp"
#include "touch_controls.hpp"

namespace {

int failures = 0;
#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                                   \
        }                                                                                 \
    } while (0)

bool close_to(double a, double b) { return std::fabs(a - b) < 1e-3; }

constexpr bool kStart = true, kBack = false, kDown = true, kUp = false;

// The menu's text size: with the window, by its tighter side; readable on a
// dense screen where its lines still fit; never past its limits.
void menu_size() {
    using qilin::menu_scale;
    CHECK(close_to(menu_scale(1280, 720, 1), 1.25) && close_to(menu_scale(2560, 1440, 1), 2.5));
    CHECK(close_to(menu_scale(960, 2160, 1), 1.25));             // narrow and tall: by its width
    CHECK(close_to(menu_scale(320, 240, 1), 1.0) && close_to(menu_scale(7680, 4320, 1), 3.75));
    CHECK(menu_scale(1280, 720, 2) > 1.9 && menu_scale(1280, 720, 2) <= 2.0001);  // 200%: larger text in the same window
    CHECK(menu_scale(640, 480, 3) <= 1.0001);                    // too small for it: its lines first
    CHECK(close_to(menu_scale(0, 0, 0), 1.0));
    CHECK(close_to(menu_scale(1280, 720, 1, 140), 1.75) && close_to(menu_scale(1280, 720, 1, 80), 1.0));  // the player's own size
    CHECK(close_to(menu_scale(1280, 720, 1, 200), 2.0) && close_to(menu_scale(640, 480, 1, 200), 1.0));   // no more than there is room for
}

// Two screenshots in a second don't take each other's place.
void screenshot_names() {
    std::vector<std::string> there;
    const auto take = [&] {
        there.push_back(qilin::screenshot_name(2026, 3, 9, 7, 5, 1, [&](const std::string& n) { return std::ranges::find(there, n) != there.end(); }));
        return there.back();
    };
    CHECK(take() == "2026-03-09 07-05-01.png");
    CHECK(take() == "2026-03-09 07-05-01 (2).png" && take() == "2026-03-09 07-05-01 (3).png");
    CHECK(qilin::screenshot_name(2026, 3, 9, 7, 5, 1, [](const std::string&) { return true; }).empty());
}

// What the menu says of an option that isn't running.
void refused_options() {
    CHECK(qilin::refused_option("SMAA", true).starts_with("SMAA is off: the graphics card has too little free memory"));
    CHECK(qilin::refused_option("FSR 3", false) == "FSR 3 is off: this graphics card can't run it.");
    CHECK(qilin::refused_resolution(4, 4, 4, 4, true).empty());
    CHECK(qilin::refused_resolution(5, 4, 2, 2, true) == "In use: 1280x960. The graphics card has too little free memory for 3200x1920.");
    CHECK(qilin::refused_resolution(5, 4, 4, 4, false).starts_with("In use: 2560x1920. The graphics card's largest picture"));
}

// What the game sees of Back and Start meanwhile: neither on the way to the
// menu, a lone press a little late, a short tap not lost.
void menu_shortcut_in_the_game() {
    using qilin::MenuShortcut;
    constexpr unsigned back = MenuShortcut::kBack, start = MenuShortcut::kStart;
    {
        MenuShortcut m;
        CHECK(!m.button(1, true, true, false, true, 1000) && m.game_buttons(1, start, 1100) == 0);
        CHECK(m.button(1, false, true, false, true, 1120));
        CHECK(m.game_buttons(1, start | back, 1130) == 0 && m.game_buttons(1, start | back, 5000) == 0);
        m.button(1, true, false, true, true, 5100);
        CHECK(m.game_buttons(1, back, 5110) == 0);
        m.button(1, false, false, true, true, 5200);
        CHECK(m.game_buttons(1, 0, 5210) == 0 && m.game_buttons(1, start, 6000) == start);
    }
    {
        MenuShortcut m;
        m.button(2, true, true, false, true, 0);
        CHECK(m.game_buttons(2, start, 10) == 0 && m.game_buttons(2, start, MenuShortcut::kChordMs) == start);
        m.button(3, true, true, false, true, 2000);
        CHECK(m.game_buttons(3, start, 2010) == 0);
        m.button(3, true, false, false, true, 2040);
        CHECK(m.game_buttons(3, 0, 2050) == start && m.game_buttons(3, 0, 2040 + MenuShortcut::kTapMs) == 0);
    }
    {
        MenuShortcut m;
        CHECK(m.button(5, true, true, true, true, 0) && m.game_buttons(5, start, 1000) == 0);  // Start closed the menu: not the game's too
        m.button(6, true, true, false, false, 0);
        CHECK(m.game_buttons(6, start, 10) == start);  // the shortcut can't fire: nothing held back
    }
}

void menu_shortcut() {
    using qilin::MenuShortcut;
    // Back then Start on one controller: once, however long they're held
    // (SDL repeats no button presses, but a second press event must not count).
    {
        MenuShortcut m;
        CHECK(!m.button(1, kBack, kDown, false, true));
        CHECK(m.button(1, kStart, kDown, false, true));
        CHECK(!m.button(1, kStart, kDown, false, true));
        // Start let go and pressed again with Back still held: again.
        CHECK(!m.button(1, kStart, kUp, false, true));
        CHECK(m.button(1, kStart, kDown, false, true));
    }
    // Start then Back works the same.
    {
        MenuShortcut m;
        CHECK(!m.button(1, kStart, kDown, false, true));
        CHECK(m.button(1, kBack, kDown, false, true));
    }
    // Back on one controller and Start on another: no chord.
    {
        MenuShortcut m;
        CHECK(!m.button(1, kBack, kDown, false, true));
        CHECK(!m.button(2, kStart, kDown, false, true));
    }
    // With the menu open, Start alone closes it; Back alone doesn't.
    {
        MenuShortcut m;
        CHECK(m.button(1, kStart, kDown, true, true));
        CHECK(!m.button(2, kBack, kDown, true, true));
        CHECK(!m.button(3, kStart, kDown, false, true));  // closed: Start alone is the game's
    }
    // A press while the shortcut isn't allowed is used up: the chord it
    // starts doesn't fire until that button is let go and pressed again.
    {
        MenuShortcut m;
        CHECK(!m.button(1, kBack, kDown, false, false));
        CHECK(!m.button(1, kStart, kDown, false, true));
        CHECK(!m.button(1, kBack, kUp, false, true));
        CHECK(m.button(1, kBack, kDown, false, true));
    }
    // A release with no press tracked (its press came before a focus loss
    // cleared the state) doesn't rearm a used-up chord.
    {
        MenuShortcut m;
        CHECK(!m.button(1, kBack, kDown, false, false));
        CHECK(!m.button(1, kStart, kUp, false, true));  // unmatched
        CHECK(!m.button(1, kStart, kDown, false, true));
    }
    // clear() (focus lost) and remove() (controller gone) forget the presses.
    {
        MenuShortcut m;
        CHECK(!m.button(1, kBack, kDown, false, true));
        m.clear();
        CHECK(!m.button(1, kStart, kDown, false, true));
        CHECK(!m.button(2, kBack, kDown, false, true));
        m.remove(2);
        CHECK(!m.button(2, kStart, kDown, false, true));
    }
}

void frame_times() {
    using qilin::ui::FrameTimes;
    {
        FrameTimes t;
        CHECK(t.summary().frames == 0 && t.summary().fps == 0);
        // Nothing that isn't a positive, finite time is counted.
        t.add(0);
        t.add(-5);
        t.add(std::numeric_limits<double>::quiet_NaN());
        t.add(std::numeric_limits<double>::infinity());
        t.add(1e300);   // beyond a float
        t.add(1e-300);  // a float's zero
        CHECK(t.size() == 0);
    }
    // 1000 frames: 990 of 10 ms, 9 of 20 ms and one of 40 ms. The 1% low is
    // the mean of the slowest ten (22 ms), the 0.1% low the slowest one.
    {
        FrameTimes t;
        for (int i = 0; i < 1000; ++i) t.add(i == 500 ? 40.0 : (i % 100 == 7 && i < 900) ? 20.0 : 10.0);
        const auto s = t.summary();
        CHECK(s.frames == 1000);
        CHECK(close_to(s.average_ms, (990 * 10.0 + 9 * 20.0 + 40.0) / 1000));
        CHECK(close_to(s.fps, 1000 / s.average_ms));
        CHECK(close_to(s.worst_ms, 40));
        CHECK(close_to(s.low1_fps, 1000 / 22.0));
        CHECK(close_to(s.low01_fps, 1000 / 40.0));
    }
    // Fewer than 100 frames: the lows are the slowest frame.
    {
        FrameTimes t;
        for (double ms : {16.0, 17.0, 33.0, 16.0}) t.add(ms);
        const auto s = t.summary();
        CHECK(s.frames == 4 && close_to(s.worst_ms, 33) && close_to(s.low1_fps, 1000 / 33.0) && close_to(s.low01_fps, 1000 / 33.0));
    }
    // The window keeps the newest kWindow; recent() gives them oldest first.
    {
        FrameTimes t;
        for (size_t i = 1; i <= FrameTimes::kWindow + 100; ++i) t.add(double(i));
        CHECK(t.size() == FrameTimes::kWindow);
        const std::vector<float> last = t.recent(3);
        CHECK(last.size() == 3 && last[0] == float(FrameTimes::kWindow + 98) && last[2] == float(FrameTimes::kWindow + 100));
        CHECK(close_to(t.summary().worst_ms, double(FrameTimes::kWindow + 100)));
        CHECK(t.recent(FrameTimes::kWindow * 2).size() == FrameTimes::kWindow);
        t.clear();
        CHECK(t.size() == 0 && t.recent(5).empty());
    }
    // The summary is of the last 20 s by time, not a count of frames: at
    // 120 fps a slow frame 25 s ago is out of it, one 15 s ago in.
    {
        FrameTimes t;
        const double frame = 1000.0 / 120.0;
        for (int i = 0; i < 120 * 30; ++i) t.add(i == 120 * 5 ? 50.0 : i == 120 * 15 ? 30.0 : frame);
        CHECK(t.size() == 120 * 30);
        const auto s = t.summary();
        CHECK(s.frames >= 120 * 20 - 10 && s.frames <= 120 * 20);
        CHECK(close_to(s.worst_ms, 30));
    }
}

// The buttons moved by the player: where they were put, on either hand's side,
// and never past the screen's edges; everything else where it was.
void touch_moved_parts() {
    using namespace qilin::platform;
    const TouchArea safe{40, 0, 900, 420};
    for (const bool left : {false, true}) {
        const TouchLayout usual = touch_layout(safe, 1, 100, left);
        CHECK(touch_layout(safe, 1, 100, left, TouchMoves{}) == usual);
        for (size_t k = 0; k < kTouchParts; ++k) {
            const TouchPart part = TouchPart(k);
            const TouchSpot s = touch_part(usual, part);
            CHECK(touch_part_at(usual, s.x, s.y) == part && touch_moved_to(usual, part, s.x, s.y) == TouchMove{});
            TouchMoves moves{};
            const float x = 490 + 20 * usual.unit, y = 200;
            moves[k] = touch_moved_to(usual, part, x, y);
            const TouchLayout moved = touch_layout(safe, 1, 100, left, moves);
            CHECK(std::fabs(touch_part(moved, part).x - x) <= usual.unit && std::fabs(touch_part(moved, part).y - y) <= usual.unit);
            CHECK(moved.stick == usual.stick && moved.at(TouchKey::Start) == usual.at(TouchKey::Start));
            for (size_t other = 0; other < kTouchParts; ++other) CHECK(other == k || touch_part(moved, TouchPart(other)) == touch_part(usual, TouchPart(other)));
            for (const TouchMove far_off : {TouchMove{2000, 2000}, TouchMove{-2000, -2000}}) {
                moves[k] = far_off;
                const TouchSpot at = touch_part(touch_layout(safe, 1, 100, left, moves), part);
                CHECK(at.x - at.w >= safe.x - 0.01f && at.x + at.w <= safe.x + safe.w + 0.01f && at.y - at.h >= safe.y - 0.01f && at.y + at.h <= safe.y + safe.h + 0.01f);
            }
        }
        CHECK(!touch_part_at(usual, usual.middle, 200));
    }
}

// What the frame rate counter says holds the frames back.
void what_holds_back() {
    using namespace qilin::ui;
    const auto second = [](double ms, double card, double idle, double target) {
        HeldBackWatch w;
        for (double t = 0; t < 1100; t += ms) w.frame(ms, card, idle, target);
        return w.answer();
    };
    CHECK(second(16.7, 0, 8, 60) == HeldBack::Nothing);
    CHECK(second(16.7, 10, 0, 60) == HeldBack::Nothing);  // on time all the same
    CHECK(second(25, 12, 0, 60) == HeldBack::Card);
    CHECK(second(25, 1, 0, 60) == HeldBack::Processor);
    CHECK(second(33.4, 0, 20, 60) == HeldBack::Nothing);  // the game's own pace
    CHECK(second(5, 3, 0, 0) == HeldBack::Card && second(5, 0, 0, 0) == HeldBack::Processor);
}

// A card too slow for its pictures is spared the rate above 60, then resolution; a slow processor, a page that loads and
// what the player chose change nothing.
void card_easing() {
    using qilin::ui::CardEase;
    const auto run = [](CardEase& e, int seconds, double ms, double card, const CardEase::Asked& asked) {
        int steps = 0;
        for (double t = 0; t < seconds * 1000.0; t += ms) steps += e.picture(ms, card, asked);
        return steps;
    };
    const CardEase::Asked display{.target = 120, .rate = true, .lines = 3, .size = true}, chosen{.target = 120, .lines = 3};
    CardEase e;
    CHECK(run(e, 4, 20, 19.5, display) == 0);
    CHECK(run(e, 3, 20, 19.5, display) == 1 && e.sixty() && e.less() == 0);
    const CardEase::Asked sixty{.target = 60, .rate = true, .lines = 3, .size = true}, least{.target = 60, .lines = 1, .size = true};
    CHECK(run(e, 9, 25, 24.5, sixty) == 1 && e.less() == 1);
    CHECK(run(e, 30, 16.6, 16, sixty) == 0);  // it keeps up, if barely
    CHECK(run(e, 30, 25, 24.5, least) == 0 && e.less() == 1);
    e.restart();
    CHECK(!e.sixty() && e.less() == 0);
    CHECK(run(e, 30, 25, 5, display) == 0);    // the processor's doing
    CHECK(run(e, 30, 25, 24.5, chosen) == 0);  // the player's
    CHECK(run(e, 30, 800, 790, display) == 0);
    // Lowered, and the card has room: the whole rate again, later each time; not while the work wouldn't fit it.
    const CardEase::Asked eased{.target = 60, .wish = 144, .rate = true, .lines = 1}, whole{.target = 144, .wish = 144, .rate = true, .lines = 1};
    CHECK(run(e, 8, 10, 9.5, whole) == 1 && e.sixty());
    CHECK(run(e, 60, 16.6, 5, eased) == 0 && e.sixty());
    CHECK(run(e, 18, 16.6, 0.5, eased) == 1 && !e.sixty());
    CHECK(run(e, 9, 10, 9.5, whole) == 1 && e.sixty());
    CHECK(run(e, 50, 16.6, 0.5, eased) == 0 && e.sixty());
    CHECK(run(e, 20, 16.6, 0.5, eased) == 1 && !e.sixty());
    // A resolution lowered comes back, before the rate does, where the larger one's work would fit as well.
    CardEase f;
    CardEase::Asked full{.target = 60, .wish = 144, .rate = true, .lines = 3, .size = true}, lower = full;
    lower.lines = 2;
    CHECK(run(f, 7, 25, 24.5, CardEase::Asked{.target = 144, .wish = 144, .rate = true, .lines = 3, .size = true}) == 1 && f.sixty());
    CHECK(run(f, 9, 25, 24.5, full) == 1 && f.less() == 1);
    CHECK(run(f, 60, 16.6, 5, lower) == 0 && f.less() == 1);
    CHECK(run(f, 20, 16.6, 1, lower) == 1 && f.less() == 0 && f.sixty());
    // A card that failed twice is spared both, for long.
    f.spare(true);
    CHECK(f.sixty() && f.less() == 1 && run(f, 600, 16.6, 1, lower) == 0);
    f.spare(false);
    CHECK(f.sixty() && f.less() == 0);
}

// A processor too slow for more than sixty pictures a second is asked for sixty, and for all again once it has the time.
void processor_easing() {
    qilin::ui::ProcessorEase e;
    const auto run = [&](int seconds, uint32_t pictures, double cpu, double target, double wish) {
        int steps = 0;
        for (int k = 0; k < seconds; ++k) steps += e.second(pictures, 1000, cpu, target, wish);
        return steps;
    };
    CHECK(run(60, 45, 990, 60, 60) == 0);    // (nothing above sixty to spare)
    CHECK(run(60, 80, 500, 120, 120) == 0);  // late, but not for the processor
    CHECK(run(4, 80, 990, 120, 120) == 0 && run(1, 80, 990, 120, 120) == 1 && e.sixty());
    CHECK(run(100, 60, 800, 60, 120) == 0);
    CHECK(run(29, 60, 300, 60, 120) == 0 && run(1, 60, 300, 60, 120) == 1 && !e.sixty());
    CHECK(run(8, 80, 990, 120, 120) == 1 && run(60, 60, 300, 60, 120) == 0 && e.sixty());  // the next time it takes longer
}

// The wait for the screen comes first only where the game's turn and the card's work surely fit one refresh.
void waiting_early() {
    qilin::ui::EarlyWait w;
    const auto turns = [&](int count, double turn, double card) {
        for (int k = 0; k < count; ++k) w.turn(turn, card);
    };
    turns(10, 1, 1);
    CHECK(!w.fits(16.7));
    turns(30, 1, 1);
    CHECK(w.fits(16.7) && !w.fits(3));
    turns(1, 12, 1);
    CHECK(!w.fits(16.7));
    turns(20, 1, 1);
    CHECK(!w.fits(16.7));
    turns(120, 1, 1);
    CHECK(w.fits(16.7) && !w.fits(0));
}

// The controls on the screen: all of them inside the safe area and none over
// another, on phones, tablets and small or odd windows, at every size, for
// either hand; those the games drive with the largest.
void touch_layouts() {
    using namespace qilin::platform;
    struct Screen {
        float w, h, unit;
        TouchArea safe;
    };
    const Screen screens[] = {{2400, 1080, 2.625f, {90, 0, 2220, 1040}}, {844, 390, 1, {47, 0, 750, 369}}, {1024, 768, 1, {0, 0, 1024, 748}},
                              {2560, 1600, 2, {0, 0, 2560, 1600}},      {640, 480, 1, {0, 0, 640, 480}},  {320, 240, 1, {0, 0, 320, 240}},
                              {3440, 1440, 1, {0, 0, 3440, 1440}},      {1080, 1200, 2.6f, {20, 60, 1040, 1100}}};
    for (const Screen& screen : screens)
        for (const uint32_t size : {50u, 100u, 150u, 900u})
            for (const bool left : {false, true}) {
                const TouchLayout l = touch_layout(screen.safe, screen.unit, size, left);
                std::vector<TouchSpot> all(l.spots.begin(), l.spots.end());
                all.push_back(l.look);
                all.push_back(l.stick);
                bool inside = true, apart = true;
                for (size_t i = 0; i < all.size(); ++i) {
                    const TouchSpot& a = all[i];
                    inside &= a.w > 0 && a.x - a.w >= screen.safe.x && a.x + a.w <= screen.safe.x + screen.safe.w && a.y - a.h >= screen.safe.y &&
                              a.y + a.h <= screen.safe.y + screen.safe.h;
                    for (size_t j = i + 1; j < all.size(); ++j) {
                        const TouchSpot& b = all[j];
                        const bool both_round = i < 6 && j < 6;  // the face buttons, Black and White
                        apart &= both_round ? std::hypot(a.x - b.x, a.y - b.y) >= a.w + b.w
                                            : std::fabs(a.x - b.x) >= a.w + b.w || std::fabs(a.y - b.y) >= a.h + b.h;
                    }
                }
                CHECK(inside);
                CHECK(apart);
                CHECK(l.at(TouchKey::A).w > l.at(TouchKey::White).w && l.at(TouchKey::B).w > l.at(TouchKey::Start).w);
                CHECK((l.stick.x < l.middle) != left && (l.at(TouchKey::A).x > l.middle) != left);
                CHECK(l.at(TouchKey::X).x < l.at(TouchKey::B).x && l.at(TouchKey::Y).y < l.at(TouchKey::A).y);  // the diamond isn't turned round
            }
    // A phone's at 100%: A is 68 of a 160th of an inch across, about 11 mm.
    CHECK(close_to(touch_layout({0, 0, 2400, 1080}, 2.625f, 100, false).at(TouchKey::A).w, 34 * 2.625));
}

void touch_fingers() {
    using namespace qilin::platform;
    using Show = TouchControls::Show;
    using Mode = Settings::Touch;
    const TouchLayout l = touch_layout({0, 0, 900, 420}, 1, 100, false);
    const auto ready = [&](TouchControls& t) {
        t.place(l);
        t.update(Mode::Always, true, false, 0);
    };
    const auto on = [&](TouchControls& t, uint64_t id, TouchKey k) { t.down(id, l.at(k).x, l.at(k).y, 0); };
    {  // Each button is its own, and let go with its finger.
        constexpr std::pair<TouchKey, int> kAnalog[] = {{TouchKey::A, kPadA}, {TouchKey::B, kPadB}, {TouchKey::X, kPadX}, {TouchKey::Y, kPadY},
            {TouchKey::Black, kPadBlack}, {TouchKey::White, kPadWhite}, {TouchKey::LeftTrigger, kPadLeftTrigger}, {TouchKey::RightTrigger, kPadRightTrigger}};
        for (const auto& [k, a] : kAnalog) {
            TouchControls t;
            ready(t);
            on(t, 1, k);
            PadState want;
            want.analog[a] = 255;
            CHECK(t.state() == want);
            t.up(1, true, 0);
            CHECK(t.state() == PadState{});
        }
        TouchControls t;
        ready(t);
        on(t, 1, TouchKey::Start);
        CHECK(t.state().buttons == kPadStart);
        t.move(1, l.at(TouchKey::Back).x, l.at(TouchKey::Back).y);  // Start doesn't slide onto Back
        CHECK(t.state() == PadState{});
        t.up(1, true, 0);
        on(t, 1, TouchKey::Back);
        CHECK(t.state().buttons == kPadBack);
    }
    {  // Several at once: steering, the gas and the horn; then the gas slides over to the brake, by both.
        TouchControls t;
        ready(t);
        t.down(1, 120, 300, 0);
        on(t, 2, TouchKey::A);
        on(t, 3, TouchKey::LeftTrigger);
        CHECK(t.state().thumbs[0] == 0 && t.state().analog[kPadA] == 255 && t.state().analog[kPadLeftTrigger] == 255);
        t.move(1, 120 + l.stick.w, 300);
        CHECK(t.state().thumbs[0] == 32767 && t.state().thumbs[1] == 0);
        const auto &a = l.at(TouchKey::A), &b = l.at(TouchKey::B);
        t.move(2, (a.x + b.x) / 2, (a.y + b.y) / 2);
        CHECK(t.state().analog[kPadA] == 255 && t.state().analog[kPadB] == 255);
        t.move(2, b.x, b.y);
        CHECK(t.state().analog[kPadA] == 0 && t.state().analog[kPadB] == 255);
        t.move(2, l.face.x, l.face.y);  // among the four, off them all: the nearest
        CHECK(std::ranges::count(t.state().analog, 255) == 2);
        t.move(2, l.face.x - 300, l.face.y);
        CHECK(std::ranges::count(t.state().analog, 255) == 1);
        t.move(2, b.x, b.y);  // and back on
        CHECK(t.state().analog[kPadB] == 255 && t.state().thumbs[0] == 32767);
        t.up(2, false, 0);  // cancelled
        CHECK(t.state().analog[kPadB] == 0 && t.state().analog[kPadLeftTrigger] == 255);
        t.release();
        CHECK(t.state() == PadState{});
        t.move(1, 200, 200);  // still down: nobody's until it lands again
        CHECK(t.state() == PadState{});
    }
    {  // The stick: where the thumb lands is its middle; up is positive; a thumb gone too far turns back at once.
        TouchControls t;
        ready(t);
        t.down(1, 200, 250, 0);
        t.move(1, 200 + 2, 250);
        CHECK(t.state().thumbs[0] == 0);  // at rest
        t.move(1, 200, 250 - l.stick.w / 2);
        CHECK(t.state().thumbs[1] > 13000 && t.state().thumbs[1] < 16500);
        t.move(1, 200, 250 - 3 * l.stick.w);
        CHECK(t.state().thumbs[1] == 32767);
        t.move(1, 200, 250 - 2 * l.stick.w);
        CHECK(t.state().thumbs[1] == 0);
        t.down(2, 100, 200, 0);  // a second finger on that side doesn't take it
        t.move(2, 0, 200);
        CHECK(t.state().thumbs[0] == 0);
        // The other half is the camera's.
        t.down(3, 500, 150, 0);
        t.move(3, 500 - 2 * l.look.w, 150);
        CHECK(t.state().thumbs[2] == -32767 && t.state().thumbs[3] == 0);
    }
    {  // The mouse's click: a short tap on the picture, on either side; given once.
        const float x = l.look.x, y = l.look.y;
        const auto tap = [&](float at_x, float at_y, float moved, uint64_t ms, bool lifted) {
            TouchControls t;
            ready(t);
            t.down(1, at_x, at_y, 1000);
            CHECK(t.state().buttons == 0);
            t.move(1, at_x + moved, at_y);
            t.move(1, at_x, at_y);
            t.up(1, lifted, 1000 + ms);
            CHECK(t.state() == PadState{});
            const auto did = t.take_picture(5000);
            CHECK(t.take_picture(5000).empty() && (did.empty() || (did.size() == 1 && did[0] == (PictureTouch{PictureTouch::Kind::Tap, at_x, at_y}))));
            return !did.empty();
        };
        CHECK(tap(x, y, 0, 80, true) && tap(x, y, 4, TouchControls::kTapMs, true));
        CHECK(tap(120, 300, 0, 80, true));                      // the steering's side too
        CHECK(!tap(x, y, 0, TouchControls::kTapMs + 1, true));  // held: the stick's rest
        CHECK(!tap(x, y, 20, 80, true));                        // a flick of the stick
        CHECK(!tap(x, y, 0, 80, false));                        // cancelled
        const auto& white = l.at(TouchKey::White);
        CHECK(!tap(white.x - white.w - 15, white.y, 0, 80, true));  // the shoulder button, just missed
        TouchControls t;
        ready(t);
        t.down(1, x, y, 0);
        t.up(1, true, 50);
        t.release();  // the menu opened
        CHECK(t.state() == PadState{} && t.take_picture(60).empty());
    }
    {  // The D-pad: eight ways, and none in the middle.
        TouchControls t;
        ready(t);
        const auto& p = l.at(TouchKey::Pad);
        t.down(1, p.x, p.y, 0);
        CHECK(t.state().buttons == 0);
        t.move(1, p.x, p.y - 40);
        CHECK(t.state().buttons == kPadUp);
        t.move(1, p.x + 30, p.y + 30);
        CHECK(t.state().buttons == (kPadDown | kPadRight));
        t.move(1, p.x - 200, p.y + 10);  // slid well past its edge
        CHECK(t.state().buttons == kPadLeft);
    }
    {  // Steering on the right, for the left-handed.
        TouchControls t;
        t.place(touch_layout({0, 0, 900, 420}, 1, 100, true));
        t.update(Mode::Always, true, false, 0);
        t.down(1, 700, 300, 0);
        t.move(1, 600, 300);
        CHECK(t.state().thumbs[0] == -32767 && t.state().thumbs[2] == 0);
    }
    {  // By themselves: none until a phone is touched, by a touch that presses nothing; gone with a controller.
        TouchControls t;
        t.place(l);
        t.update(Mode::Auto, true, false, 0);
        CHECK(t.show() == Show::None);
        on(t, 1, TouchKey::A);
        CHECK(t.show() == Show::All && t.state() == PadState{});
        t.up(1, true, 0);
        t.update(Mode::Auto, true, false, 60000);
        CHECK(t.show() == Show::All);
        on(t, 1, TouchKey::A);
        CHECK(t.state().analog[kPadA] == 255);
        t.update(Mode::Auto, true, true, 60016);
        CHECK(t.show() == Show::None && t.state() == PadState{});
        // With one connected a touch brings up the settings button alone, for a while.
        t.down(2, 300, 300, 61000);
        t.update(Mode::Auto, true, true, 61016);
        CHECK(t.show() == Show::SettingsOnly && t.state() == PadState{});
        on(t, 3, TouchKey::A);
        CHECK(t.state() == PadState{} && !t.take_settings());
        t.down(4, l.at(TouchKey::Settings).x, l.at(TouchKey::Settings).y, 62000);
        CHECK(!t.take_settings());
        t.up(4, true, 0);
        CHECK(t.take_settings() && !t.take_settings());
        t.update(Mode::Auto, true, true, 70000);
        CHECK(t.show() == Show::None);
        // The controller gone, they wait for the next touch.
        t.update(Mode::Auto, true, false, 70016);
        CHECK(t.show() == Show::None);
        // Off: the settings button all the same, on a phone.
        t.update(Mode::Off, true, false, 80000);
        t.down(5, 300, 300, 80000);
        CHECK(t.show() == Show::SettingsOnly);
    }
    {  // No stick takes the picture where a controller is connected, they are off, or nobody has touched it yet: the mouse.
        using Kind = PictureTouch::Kind;
        using Did = std::vector<PictureTouch>;
        for (const auto& [mode, device, controller] : {std::tuple(Mode::Auto, true, true), std::tuple(Mode::Off, true, false), std::tuple(Mode::Auto, false, false)}) {
            TouchControls t;
            t.place(l);
            t.update(mode, device, controller, 0);
            for (const uint64_t at : {1000, 2000}) {  // a tap, the first and the next
                t.down(1, 300, 300, at);
                CHECK(t.take_picture(at + 200).empty() && t.state() == PadState{});
                t.up(1, true, at + 200);
                CHECK(t.take_picture(at + 200) == (Did{{Kind::Tap, 300, 300}}));
            }
            t.down(1, 300, 300, 3000);  // drawn along
            t.move(1, 305, 300);
            CHECK(t.take_picture(3010).empty());
            t.move(1, 320, 310);
            t.move(1, 400, 350);
            t.up(1, true, 3100);
            CHECK(t.take_picture(3100) == (Did{{Kind::Left, 300, 300}, {Kind::Move, 320, 310}, {Kind::Move, 400, 350}, {Kind::Up, 400, 350}}));
            t.down(1, 300, 300, 4000);  // resting, and a second finger too late
            CHECK(t.take_picture(4000 + TouchControls::kTapMs).empty() && t.take_picture(4300) == (Did{{Kind::Left, 300, 300}}));
            t.down(2, 500, 300, 4400);
            t.up(2, true, 4450);
            CHECK(t.take_picture(4500).empty());
            t.up(1, false, 4600);  // (taken by the system: let go all the same)
            CHECK(t.take_picture(4600) == (Did{{Kind::Up, 300, 300}}));
            t.down(1, 300, 300, 5000);  // two at once: the right button, let go by either, and no click of the other
            t.down(2, 500, 300, 5040);
            t.up(2, true, 5100);
            t.move(1, 350, 300);
            t.up(1, true, 5150);
            CHECK(t.take_picture(5150) == (Did{{Kind::Right, 300, 300}, {Kind::Up, 500, 300}}));
            t.down(1, 300, 300, 5500);  // two drawn apart: the wheel, and no button
            t.down(2, 400, 300, 5520);
            for (float x = 410; x <= 600; x += 10) t.move(2, x, 300);
            t.up(2, true, 5800);
            t.up(1, true, 5820);
            const Did apart = t.take_picture(5820);
            CHECK(!apart.empty() && std::ranges::all_of(apart, [](const PictureTouch& p) { return p.kind == Kind::Wheel && p.turn > 0; }));
            t.down(1, 300, 300, 6000);
            t.up(1, false, 6050);  // cancelled: no tap
            CHECK(t.take_picture(6050).empty());
            t.down(1, 300, 300, 7000);
            (void)t.take_picture(7300);
            t.release();  // the app left
            CHECK(t.take_picture(7300) == (Did{{Kind::Up, 0, 0}}));
            t.down(1, 300, 300, 8000, false);  // a pen is the mouse there already
            t.up(1, true, 8050);
            CHECK(t.take_picture(8050).empty());
        }
        TouchControls t;  // the settings button is no click
        t.place(l);
        t.update(Mode::Auto, true, true, 0);
        t.down(1, 300, 300, 1000);
        t.up(1, true, 1050);
        (void)t.take_picture(1050);
        on(t, 1, TouchKey::Settings);
        t.up(1, true, 1200);
        CHECK(t.take_settings() && t.take_picture(1200).empty());
    }
    {  // On a desktop: never by themselves, whatever touches it; there with Always.
        TouchControls t;
        t.place(l);
        for (const Mode mode : {Mode::Auto, Mode::Off}) {
            t.update(mode, false, false, 1000);
            on(t, 1, TouchKey::Settings);
            t.up(1, true, 0);
            CHECK(t.show() == Show::None && !t.take_settings());
        }
        t.update(Mode::Always, false, true, 2000);
        CHECK(t.show() == Show::All);
        on(t, 1, TouchKey::Settings);
        t.move(1, 300, 300);  // off it before it is let go
        t.up(1, true, 0);
        CHECK(!t.take_settings());
        on(t, 1, TouchKey::Settings);
        t.up(1, false, 0);  // cancelled
        CHECK(!t.take_settings());
    }
}

// The menu under a finger: taps press, drags up and down scroll and press
// nothing, drags sideways and long presses move sliders.
void menu_touch() {
    using qilin::MenuTouch;
    {
        MenuTouch t;
        t.down(1, 100, 100, 10, 1000);
        CHECK(!t.step(1000).pointer);
        t.move(1, 103, 104);
        t.up(1);
        auto s = t.step(1016);
        CHECK(s.pointer && s.button && close_to(s.x, 100) && close_to(s.y, 100));
        s = t.step(1032);
        CHECK(s.pointer && !s.button && close_to(s.x, 100) && close_to(s.y, 100));
        CHECK(t.step(1048).leave);
        s = t.step(1064);
        CHECK(!s.pointer && !s.leave && !s.scrolls);
    }
    {  // Scrolled, and running on after; another touch stops it and presses nothing.
        MenuTouch t;
        t.down(1, 100, 300, 10, 1000);
        uint64_t now = 1000;
        float moved = 0;
        for (int k = 1; k <= 10; ++k) {
            t.move(1, 100, 300 - 12.0f * float(k));
            const auto s = t.step(now += 16);
            CHECK(!s.pointer);
            moved += s.scroll;
        }
        CHECK(close_to(moved, -120));
        t.up(1);
        const auto s = t.step(now += 16);
        CHECK(s.scrolls && s.scroll < -3);
        t.down(2, 50, 50, 10, now);
        t.up(2);
        for (int k = 0; k < 4; ++k) {
            const auto after = t.step(now += 16);
            CHECK(!after.pointer && close_to(after.scroll, 0));
        }
        // Left alone, it ends by itself.
        t.down(1, 100, 300, 10, now);
        t.move(1, 100, 200);
        t.step(now += 16);
        t.up(1);
        for (int k = 0; k < 400; ++k) t.step(now += 16);
        CHECK(!t.step(now).scrolls);
    }
    {  // A slider: pressed where the finger landed, then dragged.
        MenuTouch t;
        t.down(1, 100, 100, 10, 1000);
        t.move(1, 130, 105);
        auto s = t.step(1016);
        CHECK(s.pointer && s.button && close_to(s.x, 100));
        s = t.step(1032);
        CHECK(s.button && close_to(s.x, 130));
        t.down(2, 500, 500, 10, 1040);  // a second finger does nothing
        t.move(2, 600, 500);
        CHECK(close_to(t.step(1048).x, 130));
        t.cancel();
        s = t.step(1064);  // taken by the system: let go where nothing is
        CHECK(s.pointer && !s.button && s.x < -1000);
        CHECK(t.step(1080).leave);
    }
    {  // Held still: pressed too.
        MenuTouch t;
        t.down(1, 100, 100, 10, 1000);
        CHECK(!t.step(1000 + MenuTouch::kHoldMs - 1).pointer && t.step(1000 + MenuTouch::kHoldMs).button);
    }
}

// The port's own keyboard for a name, worked by a controller, a finger and a remote.
void name_keys() {
    using Keys = qilin::ui::NameKeys;
    using Kind = Keys::Typed::Kind;
    Keys keys;
    uint64_t ms = 1000;
    std::u32string got;
    const auto took = [&] {
        for (const Keys::Typed& t : keys.take()) got += t.kind == Kind::Letter ? t.letter : t.kind == Kind::Delete ? U'<' : U'!';
        return std::exchange(got, {});
    };
    // Pressed for a frame and let go.
    const auto tap = [&](Keys::Pad pad, int times = 1) {
        for (; times; --times) keys.pad(pad, ms += 16), keys.pad({}, ms += 16);
    };
    const Keys::Pad left{.across = -1}, right{.across = 1}, up{.down = -1}, down{.down = 1}, a{.press = true};
    // The button held as it comes up types nothing until it is pressed again.
    keys.show(a);
    keys.pad(a, ms);
    CHECK(took().empty() && keys.shown());
    keys.pad({}, ms += 16);
    tap(a);
    CHECK(took() == U"G");  // a capital at a word's start
    keys.word_begins(false);
    tap(a), tap({.shift = true}), tap(a), tap(a);
    CHECK(took() == U"gGg");
    tap(left, 4), tap(a);
    CHECK(took() == U"a");
    tap(left), tap(a);  // round to the row's other end: Delete
    CHECK(took() == U"<");
    tap(up), tap(a), tap(right), tap(a);
    CHECK(took() == U"pq");
    tap(up), tap(a), tap(up), tap(a);  // round the top to the space
    CHECK(took() == U"1 ");
    tap(up), tap(right), tap(a), tap(down), tap(right), tap(a);
    CHECK(took() == U"z!");
    // Every letter can be reached, and up and down come back to the key they left.
    for (const bool accents : {false, true}) {
        if (accents) tap({.accents = true});
        for (std::size_t k = 0; k < keys.keys().size(); ++k) {
            for (int n = 0; n < 5 && keys.keys()[keys.chosen()].y != keys.keys()[k].y; ++n) tap(down);
            for (int n = 0; n < 10 && keys.chosen() != k; ++n) tap(right);
            CHECK(keys.chosen() == k);
            tap(down), tap(up);
            CHECK(keys.chosen() == k);
        }
    }
    took();
    // Held: steps and Delete repeat after a while.
    for (int n = 0; n < 60; ++n) keys.pad({.erase = true}, ms += 16);
    const std::size_t erased = took().size();
    CHECK(erased >= 5 && erased <= 9);
    tap({.accents = true}), tap({.space = true}), tap({.done = true});
    CHECK(took() == U" !");
    // Fingers: a 1280x720 window, the name ending at 280.
    const Keys::Place at = Keys::place_in(0, 0, 1280, 720, 280);
    CHECK(at.y > 280 && at.y + 5 * at.key_h <= 720 && at.x >= 0 && at.x + 10 * at.key_w <= 1280);
    keys.put(at);
    const auto touch = [&](float u, float v) { return keys.down(at.x + u * at.key_w, at.y + v * at.key_h, ms += 16); };
    CHECK(touch(0.5f, 1.5f) && took() == U"q");
    keys.up();
    CHECK(touch(9.5f, 2.5f) && took() == U"<");
    keys.pad({}, ms += 16);
    CHECK(took().empty());
    keys.pad({}, ms += 500);
    CHECK(took() == U"<");  // held on Delete
    keys.up();
    CHECK(touch(9.5f, 3.5f) && touch(0.5f, 0.5f) && took() == U"\u00E1");
    CHECK(!touch(5, -2) && took().empty());  // the picture's
    // Small and large screens: on the screen, and clear of the name where there is room.
    for (const auto& [w, h] : {std::pair{1024.0f, 768.0f}, std::pair{2400.0f, 1080.0f}, std::pair{640.0f, 480.0f}, std::pair{800.0f, 360.0f}, std::pair{600.0f, 900.0f}}) {
        const Keys::Place p = Keys::place_in(0, 0, w, h, h * 0.3875f);
        CHECK(p.x >= 0 && p.x + 10 * p.key_w <= w + 0.1f && p.y > h * 0.3875f && p.y + 5 * p.key_h <= h);
    }
    keys.hide();
    CHECK(!keys.down(at.x + 5, at.y + 5, ms));
}

}  // namespace

// The picture's settings found by trying them.
void settings_found() {
    using qilin::platform::Quality;
    using qilin::ui::AutoChoice;
    // The card's work for a picture with each of the three, in ms.
    const auto found = [](double best, double balanced, double light, double shown_ms, double target) {
        AutoChoice c;
        c.begin();
        int looks = 0;
        while (c.running() && ++looks < 10000) {
            const double work = c.quality() == Quality::Best ? best : c.quality() == Quality::Balanced ? balanced : light;
            (void)c.picture(shown_ms, work, target);
        }
        return std::pair(c.quality(), looks);
    };
    CHECK(found(3, 2, 1, 16.7, 60).first == Quality::Best && found(15, 7, 3, 16.7, 60).first == Quality::Balanced);
    CHECK(found(40, 20, 11, 20, 60).first == Quality::Light && found(40, 30, 25, 40, 60).first == Quality::Light);
    CHECK(found(3, 2, 1, 40, 60).first == Quality::Best);  // (slow, and not for the card)
    CHECK(found(0, 0, 0, 16.7, 60).first == Quality::Best && found(0, 0, 0, 40, 60).first == Quality::Light);  // (a card that doesn't tell)
    CHECK(found(40, 20, 11, 20, 60).second < 900);
    AutoChoice c;
    c.begin();
    for (int k = 0; k < 100; ++k) CHECK(c.picture(2000, 1, 60) == AutoChoice::Now::Goes);  // (pages loading)
    CHECK(c.running());
}

// What is kept of a career: written and read, taken back with an earlier save, its goals each once.
void careers() {
    using namespace qilin::ui;
    Career c;
    c.captain = "Ann Böe", c.first_year = 1660, c.kinds = 0x80001, c.seconds = 77;
    Counted some{};
    for (int32_t month = 0; month < 5; ++month) {
        some[size_t(Measure::Taken)] = month * 4, some[size_t(Measure::Leagues)] = c.leagues;
        c.count(month * kGameMonth + 10, some), c.count(month * kGameMonth + 20, some);
        c.sail({month * kGameMonth + 20, 100 + 10 * month, 100});
        CHECK(reach_goals(c, month * kGameMonth + 20, some).size() == (month == 1 || month == 3 ? 1u : 0u));
    }
    c.sail({5 * kGameMonth, 500, 100});  // (another save's place: no way sailed)
    CHECK(c.months.size() == 5 && c.track.size() == 6 && c.leagues == 200);
    c.events.push_back({9000, 47, 3, 4, "Sacked <Havana>"});
    Career back;
    CHECK(read_career(career_text(c), back) && career_text(back) == career_text(c) && back.events == c.events && back.track == c.track && back.goals == c.goals);
    CHECK(!read_career("something else", back));
    CHECK(read_career("pirates career 1\ncaptain\tX\nmonth\t12\tq\nat\t1\t2\n", back) && back.months.empty() && back.track.empty());
    const std::vector<Career> all{c};
    CHECK(best_of(all, Measure::Taken).value == 16 && !best_of(all, Measure::Sunk).career && best_of(all, Measure::Taken, &all[0]).value == 0);
    CHECK(c.at(2 * kGameMonth + 30) && of(*c.at(2 * kGameMonth + 30), Measure::Taken) == 8 && !c.at(0));
    c.go_back(2 * kGameMonth);
    CHECK(c.months.size() == 2 && c.track.size() == 2 && c.goals.size() == 1 && c.events.size() == 1 && c.leagues <= 50);
    CHECK(begins_anew(all[0], 0) == false && game_date(c, 13 * kGameMonth).year == 1661 && game_date(c, 13 * kGameMonth).month == 1);
    StoryWords words;
    words.title = "A & B";
    const std::string page = story_page(all[0], {}, {}, words);
    CHECK(page.find("A &amp; B") != page.npos && page.find("<Havana>") == page.npos && html_link("a b\xC3\xB6.png") == "a%20b%C3%B6.png");
    CHECK(page.find("class=\"land\"") == page.npos);
    // The coast: an island three places wide and two high, and one more place north of it. North is at the top.
    std::vector<int8_t> cells(10 * 6);
    for (const auto& [x, y] : {std::pair(2, 1), std::pair(3, 1), std::pair(4, 1), std::pair(2, 2), std::pair(3, 2), std::pair(4, 2), std::pair(3, 3)}) cells[size_t(x * 6 + y)] = 9;
    const Land land = land_of(cells, 10, 6);
    CHECK((land.pieces == std::vector<Land::Piece>{{2, 1, 3, 2}, {3, 3, 1, 1}}));
    CHECK(land_of(std::vector<int8_t>(60), 10, 6).pieces.empty() && land_of(std::vector<int8_t>(60, 1), 10, 6).pieces.empty() && land_of(cells, 9, 6).pieces.empty());
    Chart chart;
    chart.take(0, 0), chart.take(100, 50), chart.finish();
    CHECK(chart.down(50) < chart.down(0) && chart.across(0) < chart.across(100) && chart.down(50) > 0);
    const Chart::Box box = chart.box({2, 1, 3, 2}), off = chart.box({500, 1, 3, 2});
    CHECK(box.right - box.left == 3 && box.bottom - box.top == 2 && box.bottom == chart.down(0.5f) && off.empty());
}

// The signs over the game: where they belong, and past those that are there.
void sign_places() {
    qilin::ui::SignPlaces places;
    places.begin(0, 480);
    CHECK(places.add({8, 8, 100, 20}, false) == 0);           // the counter
    CHECK(places.add({200, 8, 100, 20}, false) == 0);         // beside it
    CHECK(places.add({8, 8, 60, 20}, false) == 24);           // the clock in the same corner: under it
    CHECK(places.add({50, 20, 200, 30}, false) == 32 + 4);    // under both the clock and the counter
    CHECK(places.add({8, 452, 60, 20}, true) == 0 && places.add({12, 440, 300, 28}, true) == -(440 - (452 - 28 - 4)));  // a notice over the clock
    CHECK(places.add({400, 100, 0, 0}, false) == 0);          // not known yet: nothing in the way of others
    CHECK(places.add({400, 100, 50, 50}, false) == 0);
    CHECK(places.add({400, 90, 50, 400}, false) == 0);        // no room at all: it stays
    places.begin(0, 480);
    CHECK(places.add({8, 8, 100, 20}, false) == 0);
    CHECK(places.add({8, 10, 100, 20}, true) == 22);          // none upwards: downwards
}

int main() {
    sign_places();
    touch_layouts();
    touch_moved_parts();
    what_holds_back();
    card_easing();
    processor_easing();
    settings_found();
    waiting_early();
    touch_fingers();
    menu_touch();
    menu_size();
    menu_shortcut();
    menu_shortcut_in_the_game();
    name_keys();
    refused_options();
    screenshot_names();
    frame_times();
    careers();
    if (failures) {
        std::fprintf(stderr, "qilin_ui_logic_tests: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("qilin_ui_logic_tests: all passed\n");
    return 0;
}
