// The port's own keyboard on the screen, for a name typed where the system has none to show: with a controller, a
// finger or the mouse. What is here needs no window: its keys, where they are, and what is typed on them. The menu draws
// it (name_keys.inc), the shell says when it is there (host/text_field.hpp) and gives the game what was typed.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace qilin::ui {

class NameKeys {
public:
    enum class Kind : uint8_t { Letter, Shift, Delete, Accents, Space, Done };
    struct Key {
        Kind kind = Kind::Letter;
        char32_t small = 0, big = 0;
        float x = 0, y = 0, w = 1;  // in keys, each row one high
    };
    static constexpr float kAcross = 10, kDown = 5;
    // Where it lies in the window, and how large a key is.
    struct Place {
        float x = 0, y = 0, key_w = 0, key_h = 0;
        bool operator==(const Place&) const = default;
    };
    // At the foot of left, top, width and height, clear of what ends at `below` (the name).
    static Place place_in(float left, float top, float width, float height, float below) {
        const float foot = top + height * 0.985f;
        // (Never so low that its keys couldn't be hit: a name further down than any of the game's is covered then.)
        const float room = std::max(foot - std::max(below + height * 0.02f, top), height * 0.35f);
        const float key_h = std::min(room / kDown, height * 0.105f), key_w = std::min(width * 0.97f / kAcross, key_h * 1.45f);
        return {left + (width - key_w * kAcross) / 2, foot - key_h * kDown, key_w, key_h};
    }

    // What the controller does, as it is now: the steps come from the cross or the left stick.
    struct Pad {
        int across = 0, down = 0;  // -1, 0, 1
        bool press = false, erase = false, space = false, shift = false, accents = false, done = false;
        bool operator==(const Pad&) const = default;
    };
    struct Typed {
        enum class Kind : uint8_t { Letter, Delete, Done } kind = Kind::Letter;
        char32_t letter = 0;
        bool operator==(const Typed&) const = default;
    };

    bool shown() const { return shown_; }
    // `held`: what the controller holds as it comes up, which presses nothing until it is let go.
    void show(const Pad& held) {
        if (shown_) return;
        shown_ = true, accents_ = turned_ = false, finger_ = kNoKey, by_pad_ = false;
        was_ = held;
        typed_.clear();
        chosen_ = index_of('g');
    }
    void hide() { shown_ = false, finger_ = kNoKey, typed_.clear(); }
    void put(const Place& place) { place_ = place; }
    const Place& place() const { return place_; }
    // A capital comes by itself at the start of each word.
    void word_begins(bool is) { word_begins_ = is; }

    std::span<const Key> keys() const { return accents_ ? page(true) : page(false); }
    std::size_t chosen() const { return chosen_; }
    bool by_pad() const { return by_pad_; }  // the chosen key is worth showing
    bool capitals() const { return word_begins_ != turned_; }
    bool accents() const { return accents_; }
    bool pressed(std::size_t key, uint64_t now) const { return key == finger_ || (key == lit_ && now < lit_until_); }
    char32_t letter_on(const Key& key) const { return capitals() ? key.big : key.small; }

    // Once a frame while it is shown; milliseconds.
    void pad(const Pad& now, uint64_t ms) {
        const Pad was = std::exchange(was_, now);
        if (now != Pad{}) by_pad_ = true;
        const auto steps = [&](bool held, bool before, uint64_t* next) {
            if (!held) return false;
            if (!before) return *next = ms + kFirstRepeat, true;
            if (ms < *next) return false;
            return *next = ms + kRepeat, true;
        };
        const bool same = now.across == was.across && now.down == was.down;
        if (steps(now.across || now.down, same, &step_next_)) step(now.across, now.down);
        if (now.press && !was.press) press(chosen_, ms);
        if (now.space && !was.space) press(index_of(Kind::Space), ms);
        if (now.shift && !was.shift) press(index_of(Kind::Shift), ms);
        if (now.accents && !was.accents) press(index_of(Kind::Accents), ms);
        if (steps(now.erase || finger_erases(), was.erase || finger_erased_, &erase_next_)) press(index_of(Kind::Delete), ms);
        finger_erased_ = finger_erases();
        if (now.done && !was.done) press(index_of(Kind::Done), ms);
    }
    // A finger or the mouse's button, in the window: true if it is the keyboard's.
    bool down(float x, float y, uint64_t ms) {
        if (!shown_ || !over(x, y)) return false;
        by_pad_ = false;
        finger_ = key_at(x, y);
        if (finger_ == kNoKey) return true;
        chosen_ = finger_;
        // (A page turned has other keys: this one isn't held on it.)
        const Kind kind = keys()[finger_].kind;
        press(finger_, ms);
        if (kind == Kind::Accents) finger_ = kNoKey;
        if (kind == Kind::Delete) finger_erased_ = true, erase_next_ = ms + kFirstRepeat;  // (pad repeats it)
        return true;
    }
    void up() { finger_ = kNoKey; }
    // A key of a television's remote.
    void go(int across, int down) { by_pad_ = true, step(across, down); }
    void press_chosen(uint64_t ms) { by_pad_ = true, press(chosen_, ms); }

    std::vector<Typed> take() { return std::exchange(typed_, {}); }

private:
    static constexpr std::size_t kNoKey = std::size_t(-1);
    static constexpr uint64_t kFirstRepeat = 400, kRepeat = 90, kLit = 120;

    static std::vector<Key> make(bool accents) {
        std::vector<Key> out;
        const auto row = [&](float x, float y, float w, std::u32string_view small, std::u32string_view big) {
            for (std::size_t k = 0; k < small.size(); ++k) out.push_back({Kind::Letter, small[k], big[k], x + float(k) * w, y, w});
        };
        const auto own = [&](Kind kind, float x, float y, float w) { out.push_back({kind, 0, 0, x, y, w}); };
        if (!accents) {
            row(0, 0, 1, U"1234567890", U"1234567890");
            row(0, 1, 1, U"qwertyuiop", U"QWERTYUIOP");
            row(0, 2, 1, U"asdfghjkl", U"ASDFGHJKL");
        } else {
            row(0, 0, 1, U"\u00E1\u00E0\u00E2\u00E4\u00E3\u00E5\u00E6\u00E7\u00E9\u00E8", U"\u00C1\u00C0\u00C2\u00C4\u00C3\u00C5\u00C6\u00C7\u00C9\u00C8");
            row(0, 1, 1, U"\u00EA\u00EB\u00ED\u00EC\u00EE\u00EF\u00F1\u00F3\u00F2\u00F4", U"\u00CA\u00CB\u00CD\u00CC\u00CE\u00CF\u00D1\u00D3\u00D2\u00D4");
            row(0, 2, 1, U"\u00F6\u00F5\u00F8\u00FA\u00F9\u00FB\u00FC\u00FD\u00DF", U"\u00D6\u00D5\u00D8\u00DA\u00D9\u00DB\u00DC\u00DD\u00DF");
        }
        own(Kind::Delete, 9, 2, 1);
        own(Kind::Shift, 0, 3, 1.5f);
        if (!accents) row(1.5f, 3, 1, U"zxcvbnm", U"ZXCVBNM");
        else row(1.5f, 3, 3.5f, U"\u00F0\u00FE", U"\u00D0\u00DE");
        own(Kind::Accents, 8.5f, 3, 1.5f);
        own(Kind::Space, 0, 4, 7);
        own(Kind::Done, 7, 4, 3);
        return out;
    }
    static std::span<const Key> page(bool accents) {
        static const std::vector<Key> plain = make(false), marked = make(true);
        return accents ? marked : plain;
    }
    std::size_t index_of(Kind kind) const {
        const auto all = keys();
        return std::size_t(std::ranges::find(all, kind, &Key::kind) - all.begin());
    }
    std::size_t index_of(char32_t letter) const {
        const auto all = keys();
        return std::size_t(std::ranges::find(all, letter, &Key::small) - all.begin());
    }
    bool over(float x, float y) const {  // (and a little beside it)
        const float u = (x - place_.x) / std::max(place_.key_w, 1.0f), v = (y - place_.y) / std::max(place_.key_h, 1.0f);
        return u >= -0.3f && u <= kAcross + 0.3f && v >= -0.2f && v <= kDown + 0.5f;
    }
    std::size_t key_at(float x, float y) const {
        const float u = std::clamp((x - place_.x) / std::max(place_.key_w, 1.0f), 0.0f, kAcross - 0.001f),
                    v = std::clamp((y - place_.y) / std::max(place_.key_h, 1.0f), 0.0f, kDown - 0.001f);
        const auto all = keys();
        for (std::size_t k = 0; k < all.size(); ++k)
            if (u >= all[k].x && u < all[k].x + all[k].w && v >= all[k].y && v < all[k].y + 1) return k;
        return kNoKey;
    }
    bool finger_erases() const { return finger_ != kNoKey && keys()[finger_].kind == Kind::Delete; }
    // To the next key that way, round at the edges. Up and down go to the one over or under the chosen one's middle.
    void step(int across, int down) {
        const auto all = keys();
        if (across) {
            const float row = all[chosen_].y;
            std::size_t next = chosen_ + std::size_t(across);  // (rows lie one behind the other)
            if (next >= all.size() || all[next].y != row) {
                next = chosen_;
                while (next - std::size_t(across) < all.size() && all[next - std::size_t(across)].y == row) next -= std::size_t(across);
            }
            chosen_ = next;
            middle_ = all[chosen_].x + all[chosen_].w / 2;
        }
        if (!down) return;
        const Key& from = all[chosen_];
        if (middle_ < from.x || middle_ > from.x + from.w) middle_ = from.x + from.w / 2;
        const float y = float((int(from.y) + down + int(kDown)) % int(kDown));
        const auto off = [&](const Key& k) { return std::max({k.x - middle_, middle_ - (k.x + k.w), 0.0f}); };
        std::size_t best = chosen_;
        for (std::size_t k = 0; k < all.size(); ++k)
            if (all[k].y == y && (all[best].y != y || off(all[k]) < off(all[best]))) best = k;
        chosen_ = best;
    }
    void press(std::size_t which, uint64_t ms) {
        const Key key = keys()[which];
        lit_ = which, lit_until_ = ms + kLit;
        switch (key.kind) {
            case Kind::Shift: turned_ = !turned_; return;
            case Kind::Accents: {
                const Key from = keys()[chosen_];
                accents_ = !accents_;
                // The chosen key stays where it was.
                const auto all = keys();
                for (std::size_t k = 0; k < all.size(); ++k)
                    if (all[k].y == from.y && from.x + from.w / 2 >= all[k].x && from.x + from.w / 2 < all[k].x + all[k].w) chosen_ = k;
                lit_ = index_of(Kind::Accents);
                return;
            }
            case Kind::Letter: typed_.push_back({Typed::Kind::Letter, letter_on(key)}); break;
            case Kind::Space: typed_.push_back({Typed::Kind::Letter, U' '}); break;
            case Kind::Delete: typed_.push_back({Typed::Kind::Delete, 0}); break;
            case Kind::Done: typed_.push_back({Typed::Kind::Done, 0}); break;
        }
        turned_ = false;
    }

    bool shown_ = false, accents_ = false, turned_ = false, word_begins_ = true, by_pad_ = false, finger_erased_ = false;
    std::size_t chosen_ = 0, finger_ = kNoKey, lit_ = kNoKey;
    float middle_ = 5;
    uint64_t step_next_ = 0, erase_next_ = 0, lit_until_ = 0;
    Place place_;
    Pad was_;
    std::vector<Typed> typed_;
};

}  // namespace qilin::ui
