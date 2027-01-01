// The controller drawn on the screen of a phone or tablet: where each control
// is, which finger is on what, and the Xbox controller's state they make.
// No window and no drawing here: the settings menu (ui/menu.cpp) passes the
// fingers in, gives the state to Input::set_touch and draws what this says.
//
// The sizes follow how often each is needed: the left stick, the four face
// buttons and the triggers large under the thumbs; the shoulder buttons and
// the D-pad smaller beside them; Start, Back and the settings small at the
// top, away from the thumbs. What each presses in the game is the settings'
// (game_input.hpp). A short tap anywhere else is the mouse's click there; where
// no stick takes the rest of the screen (a controller is connected, the controls
// are off, Android's app draws its own) a finger beside them is the mouse whole.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "input.hpp"

namespace qilin::platform {

enum class TouchKey : uint8_t { A, B, X, Y, Black, White, LeftTrigger, RightTrigger, Start, Back, Pad, Settings, Count };
inline constexpr size_t kTouchKeys = size_t(TouchKey::Count);

struct TouchArea {
    float x = 0, y = 0, w = 0, h = 0;
    bool operator==(const TouchArea&) const = default;
};

// A control's middle and half its size; round where the two halves are the same.
struct TouchSpot {
    float x = 0, y = 0, w = 0, h = 0;
    bool operator==(const TouchSpot&) const = default;
};

struct TouchLayout {
    std::array<TouchSpot, kTouchKeys> spots{};
    float unit = 1;            // a hundred and sixtieth of an inch, at 100%, in the window's units
    TouchSpot face;            // the four face buttons' circle: a finger in it is always on one of them
    TouchSpot stick, look;     // the two sticks' places while nobody holds them (w: how far they go)
    float middle = 0;          // the steering's side of the window ends here, the camera's begins
    bool left_handed = false;
    const TouchSpot& at(TouchKey k) const { return spots[size_t(k)]; }
    bool operator==(const TouchLayout&) const = default;
};

// The layout in `safe` (the window less its cut-out, rounded corners and the
// edges the system's gestures start from). `unit`: one of a 160th of an
// inch's in the window's units (Android's dp, iOS's point). `size`: the
// settings' percentage, as far as the whole still fits.
// `moved`: the parts the player has put elsewhere, never past the area's edges.
inline TouchLayout touch_layout(const TouchArea& safe, float unit, uint32_t size, bool left_handed, const TouchMoves& moved = {}) {
    TouchLayout l;
    l.left_handed = left_handed;
    // What the controls take at 1: 564 across, 312 down.
    const float u = std::max(0.05f, std::min({unit * float(std::clamp(size, 50u, 150u)) / 100.0f, safe.w / 564.0f, safe.h / 312.0f}));
    l.unit = u;
    l.middle = safe.x + safe.w / 2;
    // A tablet is held further up its sides than its corners.
    const float lift = std::clamp((safe.h / u - 420.0f) * 0.25f, 0.0f, 120.0f);
    const float bottom = safe.y + safe.h - lift * u;
    // From the steering's side (the left) or the other, in u; from the bottom.
    const auto put = [&](bool steering, float in, float up, float w, float h, TouchPart part = TouchPart::Count) {
        const bool left = steering != left_handed;
        const TouchMove by = part == TouchPart::Count ? TouchMove{} : moved[size_t(part)];
        if (by != TouchMove{}) in += float(by.in), up += float(by.up);
        TouchSpot s{left ? safe.x + in * u : safe.x + safe.w - in * u, bottom - up * u, w * u, h * u};
        if (by != TouchMove{}) {
            s.x = std::clamp(s.x, safe.x + s.w, std::max(safe.x + s.w, safe.x + safe.w - s.w));
            s.y = std::clamp(s.y, safe.y + s.h, std::max(safe.y + s.h, safe.y + safe.h - s.h));
        }
        return s;
    };
    const auto set = [&](TouchKey k, const TouchSpot& s) { l.spots[size_t(k)] = s; };
    l.face = put(false, 104, 104, 96, 96, TouchPart::Face);
    const auto face = [&](TouchKey k, float x, float y, float r) { set(k, {l.face.x + x * 60 * u, l.face.y + y * 60 * u, r * u, r * u}); };
    face(TouchKey::A, 0, 1, 34);
    face(TouchKey::B, 1, 0, 34);
    face(TouchKey::X, -1, 0, 31);
    face(TouchKey::Y, 0, -1, 31);
    set(TouchKey::RightTrigger, put(false, 60, 232, 50, 24, TouchPart::RightTrigger));
    set(TouchKey::LeftTrigger, put(true, 60, 232, 50, 24, TouchPart::LeftTrigger));
    set(TouchKey::White, put(false, 224, 82, 22, 22, TouchPart::White));
    set(TouchKey::Black, put(false, 224, 136, 22, 22, TouchPart::Black));
    set(TouchKey::Pad, put(true, 250, 56, 48, 48, TouchPart::Pad));
    l.stick = put(true, 104, 104, 54, 54);
    l.look = put(false, 232, 204, 40, 40);
    // At the top, in the middle: the settings, Back and Start.
    const float y = safe.y + 24 * u;
    set(TouchKey::Settings, {l.middle - 84 * u, y, 18 * u, 18 * u});
    set(TouchKey::Back, {l.middle - 26 * u, y, 30 * u, 16 * u});
    set(TouchKey::Start, {l.middle + 44 * u, y, 30 * u, 16 * u});
    return l;
}

// Where a part that can be moved is.
inline const TouchSpot& touch_part(const TouchLayout& l, TouchPart part) {
    constexpr TouchKey kKeys[] = {TouchKey::A, TouchKey::LeftTrigger, TouchKey::RightTrigger, TouchKey::White, TouchKey::Black, TouchKey::Pad};
    return part == TouchPart::Face ? l.face : l.at(kKeys[size_t(part)]);
}
// The part at a place (the nearest of those that reach it), if there is one.
inline std::optional<TouchPart> touch_part_at(const TouchLayout& l, float x, float y) {
    std::optional<TouchPart> found;
    float least = 0;
    for (size_t k = 0; k < kTouchParts; ++k) {
        const TouchSpot& s = touch_part(l, TouchPart(k));
        const float dx = std::fabs(x - s.x), dy = std::fabs(y - s.y), far_off = std::hypot(dx, dy);
        if (dx > s.w + 8 * l.unit || dy > s.h + 8 * l.unit || (found && far_off >= least)) continue;
        found = TouchPart(k), least = far_off;
    }
    return found;
}
// How far a part is moved with its middle at x, y; `usual`: the layout with nothing moved.
inline TouchMove touch_moved_to(const TouchLayout& usual, TouchPart part, float x, float y) {
    const TouchSpot& s = touch_part(usual, part);
    const bool left = (part == TouchPart::LeftTrigger || part == TouchPart::Pad) != usual.left_handed;
    const auto units = [&](float v) { return int16_t(std::lround(std::clamp(v / usual.unit, -2000.0f, 2000.0f))); };
    return {units(left ? x - s.x : s.x - x), units(s.y - y)};
}

class TouchControls {
public:
    using Mode = Settings::Touch;
    enum class Show : uint8_t { None, SettingsOnly, All };
    struct Stick {
        bool held = false;
        float x = 0, y = 0;    // its middle: where the finger landed
        float at_x = 0, at_y = 0;  // the finger, never further than it goes
        bool operator==(const Stick&) const = default;
    };
    static constexpr uint64_t kSettingsShownMs = 4000;
    static constexpr uint64_t kTapMs = 250;     // a finger down no longer than this, and still, is a tap

    void place(const TouchLayout& layout) { layout_ = layout; }
    const TouchLayout& layout() const { return layout_; }

    // Once a frame. `touch_device`: a phone or tablet; elsewhere they are
    // there only with Always. `controller`: one is connected.
    void update(Mode mode, bool touch_device, bool controller, uint64_t now) {
        mode_ = mode, touch_device_ = touch_device, controller_ = controller;
        if (mode != Mode::Auto || controller || !touch_device) touched_ = false;
        const Show was = show_;
        if (mode == Mode::Always || touched_) show_ = Show::All;
        else show_ = touch_device && now < settings_until_ ? Show::SettingsOnly : Show::None;
        if (was == Show::All && show_ != Show::All) release();
    }
    Show show() const { return show_; }
    // A real keyboard or mouse is used: the controls leave until the screen is touched again.
    void away() {
        if (fingers_.empty()) touched_ = false;
    }
    bool untouched(uint64_t now) const { return fingers_.empty() && now - std::min(last_, now) > 3000; }

    // A finger, in the window's units. The one that brings the controls up
    // presses none of them: nobody has seen yet where they are. It means the
    // picture, as every finger does while they aren't there. With a
    // controller connected, or the controls off, a touch brings up the
    // settings button alone for a moment, so the menu is never out of reach
    // (some phones list a controller that isn't one). `picture`: not a pen's,
    // which is the mouse there already.
    void down(uint64_t id, float x, float y, uint64_t now, bool picture = true) {
        up(id, false, now), last_ = now;
        if (show_ != Show::All) {
            const bool on_settings = show_ == Show::SettingsOnly && within(TouchKey::Settings, x, y, 14);
            if (touch_device_) {
                if (mode_ == Mode::Auto && !controller_) touched_ = true, show_ = Show::All;
                else settings_until_ = now + kSettingsShownMs, show_ = Show::SettingsOnly;
            }
            if (!on_settings) {
                if (picture) picture_down(id, x, y, now);
                return;
            }
            fingers_.push_back({id, Use::Alone, TouchKey::Settings, x, y, x, y, now, true});
            return;
        }
        Finger f{id, Use::None, TouchKey::Count, x, y, x, y, now, true};
        for (const TouchKey k : {TouchKey::Settings, TouchKey::Back, TouchKey::Start})
            if (within(k, x, y, 8)) f.use = Use::Alone, f.key = k;
        if (f.use == Use::None) {
            const TouchSpot& cross = layout_.at(TouchKey::Pad);
            if (buttons_under(x, y)) f.use = Use::Buttons;
            else if (std::fabs(x - cross.x) <= cross.w && std::fabs(y - cross.y) <= cross.h) f.use = Use::Pad;
            else {
                f.use = (x < layout_.middle) != layout_.left_handed ? Use::Stick : Use::Look;
                // (One finger a stick. A second that lands with the first, before that moved, makes the two the picture's: the
                // wheel and the right button. Later it is nobody's.)
                if (const auto other = std::ranges::find(fingers_, f.use, &Finger::use); other != fingers_.end()) {
                    if (picture && press_ == Press::None && other->still && now - other->since <= kTapMs) {
                        other->use = Use::Picture, press_ = Press::Waits;
                        picture_down(id, x, y, now);
                        return;
                    }
                    f.use = Use::None;
                }
            }
        }
        fingers_.push_back(f);
    }
    void move(uint64_t id, float x, float y) {
        for (Finger& f : fingers_) {
            if (f.id != id) continue;
            f.x = x, f.y = y;
            if ((f.use == Use::Picture || f.use == Use::Second) && (press_ == Press::Two || press_ == Press::Turns)) {
                two_moved();
                continue;
            }
            if (f.use == Use::Picture) {
                if (press_ == Press::Waits && std::hypot(x - f.from_x, y - f.from_y) > 8 * layout_.unit) hold(f);
                if (press_ == Press::Left || press_ == Press::Right) say(PictureTouch::Kind::Move, x, y);
                continue;
            }
            if (f.use != Use::Stick && f.use != Use::Look) continue;
            // Past the stick's edge its middle comes along, so turning back
            // answers at once however far the thumb has wandered.
            const float dx = x - f.from_x, dy = y - f.from_y, length = std::hypot(dx, dy), reach = travel(f.use);
            if (length > 8 * layout_.unit) f.still = false;
            if (length > reach) f.from_x = x - dx / length * reach, f.from_y = y - dy / length * reach;
        }
    }
    // `lifted`: by the player. Not lifted, it was cancelled (the system took
    // it for a gesture of its own): the settings button isn't pressed.
    void up(uint64_t id, bool lifted, uint64_t now) {
        last_ = now;
        for (const Finger& f : fingers_) {
            if (f.id != id) continue;
            if (f.use == Use::Picture || (f.use == Use::Second && (press_ == Press::Right || press_ == Press::Two || press_ == Press::Turns))) picture_up(f, lifted);
            if (!lifted) continue;
            if (f.key == TouchKey::Settings && within(f.key, f.x, f.y, 14)) settings_ = true;
            if ((f.use == Use::Look || f.use == Use::Stick) && f.still && now - f.since <= kTapMs && !beside_button(f.x, f.y)) say(PictureTouch::Kind::Tap, f.x, f.y);
        }
        std::erase_if(fingers_, [&](const Finger& f) { return f.id == id; });
    }
    // Everything let go: the app left, the menu open. A finger still down is
    // nobody's until it comes down again.
    void release() {
        fingers_.clear(), picture_.clear();
        if (press_ == Press::Left || press_ == Press::Right) say(PictureTouch::Kind::Up, 0, 0);
        press_ = Press::None;
    }
    // The settings button was pressed since the last call.
    bool take_settings() {
        const bool was = settings_;
        settings_ = false;
        return was;
    }

    // What the fingers did to the picture since the last call. Every frame, too: one that rests is a button held.
    std::vector<PictureTouch> take_picture(uint64_t now) {
        for (const Finger& f : fingers_)
            if (f.use == Use::Picture && press_ == Press::Waits && now - f.since > kTapMs) hold(f);
        if (press_ == Press::Two && now - two_since_ > kTapMs) hold_right();
        return std::exchange(picture_, {});
    }

    // Bit k: TouchKey k is pressed (the D-pad's: a finger is on it).
    uint32_t pressed() const {
        uint32_t bits = 0;
        for (const Finger& f : fingers_) {
            if (f.use == Use::Buttons) bits |= buttons_under(f.x, f.y);
            else if (f.use == Use::Pad) bits |= 1u << unsigned(TouchKey::Pad);
            else if (f.use == Use::Alone && within(f.key, f.x, f.y, 14)) bits |= 1u << unsigned(f.key);
        }
        return bits;
    }
    Stick left() const { return stick(Use::Stick); }
    Stick right() const { return stick(Use::Look); }
    // The D-pad's directions (PadButton's bits).
    uint16_t pad() const {
        uint16_t bits = 0;
        const TouchSpot& s = layout_.at(TouchKey::Pad);
        for (const Finger& f : fingers_) {
            if (f.use != Use::Pad) continue;
            const float dx = f.x - s.x, dy = f.y - s.y, ax = std::fabs(dx), ay = std::fabs(dy);
            if (std::max(ax, ay) < s.w * 0.2f) continue;
            // (Eight ways: both where neither is much the larger, 22.5 degrees either side of the slope.)
            if (ax > ay * 0.4142f) bits |= dx < 0 ? kPadLeft : kPadRight;
            if (ay > ax * 0.4142f) bits |= dy < 0 ? kPadUp : kPadDown;
        }
        return bits;
    }
    PadState state() const {
        PadState s;
        const uint32_t keys = pressed();
        const auto held = [&](TouchKey k) { return ((keys >> unsigned(k)) & 1u) != 0; };
        s.buttons = pad();
        if (held(TouchKey::Start)) s.buttons |= kPadStart;
        if (held(TouchKey::Back)) s.buttons |= kPadBack;
        constexpr std::array<std::pair<TouchKey, PadAnalog>, 8> analog = {{{TouchKey::A, kPadA}, {TouchKey::B, kPadB},
            {TouchKey::X, kPadX}, {TouchKey::Y, kPadY}, {TouchKey::Black, kPadBlack}, {TouchKey::White, kPadWhite},
            {TouchKey::LeftTrigger, kPadLeftTrigger}, {TouchKey::RightTrigger, kPadRightTrigger}}};
        for (const auto& [k, a] : analog) s.analog[a] = held(k) ? 255 : 0;
        push(left(), travel(Use::Stick), &s.thumbs[0]);
        push(right(), travel(Use::Look), &s.thumbs[2]);
        return s;
    }

private:
    // Alone: Start, Back, the settings: never slid onto. Picture: the mouse on the picture; Second: the finger beside it.
    enum class Use : uint8_t { None, Stick, Look, Buttons, Pad, Alone, Picture, Second };
    // The Picture finger's: a tap or more isn't known yet; the button it holds; let go by the other of the two.
    // Two: both are down, and neither a hold nor a turn of the wheel yet. Turns: they turn it.
    enum class Press : uint8_t { None, Waits, Left, Right, Over, Two, Turns };
    struct Finger {
        uint64_t id;
        Use use;
        TouchKey key;
        float x, y, from_x, from_y;
        uint64_t since;  // when it landed
        bool still;      // it hasn't moved since, but for a thumb's own trembling
    };

    uint64_t last_ = 0;  // a finger landed or left
    void say(PictureTouch::Kind kind, float x, float y) { picture_.push_back({kind, x, y}); }
    const Finger* using_as(Use use) const {
        const auto at = std::ranges::find(fingers_, use, &Finger::use);
        return at == fingers_.end() ? nullptr : &*at;
    }
    // Two fingers on the picture: further apart brings it nearer, and up or down together scrolls it.
    void two_moved() {
        const Finger* const a = using_as(Use::Picture);
        const Finger* const b = using_as(Use::Second);
        if (!a || !b) return;
        constexpr float kStep = 36, kBegins = 18;  // for a notch, and until it is meant
        const float apart = std::hypot(a->x - b->x, a->y - b->y), height = (a->y + b->y) / 2;
        if (press_ == Press::Two) {
            const float spread = std::abs(apart - apart_), drawn = std::abs(height - height_);
            if (std::max(spread, drawn) < kBegins * layout_.unit) return;
            press_ = Press::Turns, pinches_ = spread >= drawn;
        }
        const float way = pinches_ ? apart - apart_ : height - height_;
        const float notches = std::trunc(way / (kStep * layout_.unit));
        if (notches == 0) return;
        (pinches_ ? apart_ : height_) += notches * kStep * layout_.unit;
        picture_.push_back({PictureTouch::Kind::Wheel, (a->x + b->x) / 2, height, notches});
    }
    void hold_right() {
        if (const Finger* const f = using_as(Use::Picture)) press_ = Press::Right, say(PictureTouch::Kind::Right, f->from_x, f->from_y);
    }
    void hold(const Finger& f) { press_ = Press::Left, say(PictureTouch::Kind::Left, f.from_x, f.from_y); }
    void picture_down(uint64_t id, float x, float y, uint64_t now) {
        const auto first = std::ranges::find(fingers_, Use::Picture, &Finger::use);
        Use use = Use::Picture;
        if (first != fingers_.end()) {
            use = Use::Second;
            if (press_ == Press::Waits) {
                if (now - first->since > kTapMs) hold(*first);
                else press_ = Press::Two, apart_ = std::hypot(x - first->x, y - first->y), height_ = (y + first->y) / 2, two_since_ = now;
            }
        } else {
            press_ = Press::Waits;
        }
        fingers_.push_back({id, use, TouchKey::Count, x, y, x, y, now, true});
    }
    void picture_up(const Finger& f, bool lifted) {
        if (press_ == Press::Waits && lifted) say(PictureTouch::Kind::Tap, f.from_x, f.from_y);
        if (press_ == Press::Two && lifted) hold_right();  // (a short touch of both: the right button's click)
        if (press_ == Press::Left || press_ == Press::Right) say(PictureTouch::Kind::Up, f.x, f.y);
        press_ = f.use == Use::Picture ? Press::None : Press::Over;
    }

    float travel(Use use) const { return use == Use::Stick ? layout_.stick.w : layout_.look.w; }
    bool within(TouchKey k, float x, float y, float slack) const {
        const TouchSpot& s = layout_.at(k);
        return std::fabs(x - s.x) <= s.w + slack * layout_.unit && std::fabs(y - s.y) <= s.h + slack * layout_.unit;
    }
    // A tap here was more likely meant for a button it just missed.
    bool beside_button(float x, float y) const {
        constexpr float kMiss = 24;
        if (std::hypot(x - layout_.face.x, y - layout_.face.y) <= layout_.face.w + kMiss * layout_.unit) return true;
        for (size_t k = 0; k < kTouchKeys; ++k)
            if (within(TouchKey(k), x, y, kMiss)) return true;
        return false;
    }
    // The buttons a finger that slides over them presses there. Each reaches
    // a little past its edge, so a thumb between two presses both (two
    // keys at once).
    uint32_t buttons_under(float x, float y) const {
        const auto bit = [](TouchKey k) { return 1u << unsigned(k); };
        uint32_t bits = 0;
        TouchKey nearest = TouchKey::A;
        float least = 1e9f;
        for (const TouchKey k : {TouchKey::A, TouchKey::B, TouchKey::X, TouchKey::Y}) {
            const TouchSpot& s = layout_.at(k);
            const float past = std::hypot(x - s.x, y - s.y) - s.w;
            if (past <= 16 * layout_.unit) bits |= bit(k);
            if (past < least) least = past, nearest = k;
        }
        if (!bits && std::hypot(x - layout_.face.x, y - layout_.face.y) <= layout_.face.w) bits = bit(nearest);
        if (bits) return bits;
        for (const TouchKey k : {TouchKey::White, TouchKey::Black, TouchKey::LeftTrigger, TouchKey::RightTrigger})
            if (within(k, x, y, 5)) return bit(k);
        return 0;
    }
    Stick stick(Use use) const {
        for (const Finger& f : fingers_)
            if (f.use == use) return {true, f.from_x, f.from_y, f.x, f.y};
        return {};
    }
    // A finger never rests quite still: the first twelfth of the way is the middle.
    static void push(const Stick& s, float reach, int16_t* out) {
        const float dx = s.at_x - s.x, dy = s.at_y - s.y, length = std::hypot(dx, dy) / std::max(reach, 1e-3f);
        constexpr float kRest = 1.0f / 12;
        if (!s.held || length <= kRest) return;
        const float scale = std::min(1.0f, (length - kRest) / (1 - kRest)) / (length * reach);
        const auto axis = [&](float v) { return int16_t(std::lround(std::clamp(v * scale, -1.0f, 1.0f) * 32767.0f)); };
        out[0] = axis(dx), out[1] = axis(-dy);  // (the Xbox's y is positive up)
    }

    TouchLayout layout_;
    std::vector<Finger> fingers_;
    Mode mode_ = Mode::Auto;
    Show show_ = Show::None;
    bool touch_device_ = false, controller_ = false, touched_ = false, settings_ = false;
    uint64_t settings_until_ = 0;
    Press press_ = Press::None;
    float apart_ = 0, height_ = 0;  // two fingers': how far apart and how high when they began, or at the last notch
    uint64_t two_since_ = 0;
    bool pinches_ = false;          // ... and which of the two turns the wheel
    std::vector<PictureTouch> picture_;
};

}  // namespace qilin::platform
