// What a name can be given of what a keyboard types, and what became of it. The game takes a letter, a digit or a space
// of code page 1252 and leaves anything else, and it cuts a name that grows too long. The keyboard of a phone isn't told:
// it takes back every character it typed, so the ones the game never had would cost the name as many of its own.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace qilin::host::win {

// Part of the character before it (an accent by itself, a joiner, an emoji's colour): keyboards take both back at once.
// (TypedText.java has the same.)
constexpr bool joins_the_last(char32_t c) {
    return (c >= 0x300 && c <= 0x36F) || (c >= 0x200B && c <= 0x200F) || (c >= 0xFE00 && c <= 0xFE0F) ||
           (c >= 0x1F3FB && c <= 0x1F3FF) || c >= 0xE0000;
}

// The letter itself where the code page has it, else the one it is made from: a Polish, Turkish or Vietnamese name
// without its marks, not with holes. '?', which no name takes, for what has none.
constexpr char16_t nearest_letter(char32_t c) {
    constexpr std::string_view kExtendedA =
        "AaAaAaCcCcCcCcDd"
        "DdEeEeEeEeEeGgGg"
        "GgGgHhHhIiIiIiIi"
        "IiIiJjKkkLlLlLlL"
        "lLlNnNnNnnNnOoOo"
        "OoOoRrRrRrSsSsSs"
        "SsTtTtTtUuUuUuUu"
        "UuUuWwYyYZzZzZzs";
    static_assert(kExtendedA.size() == 0x80);
    if (c < 0x100) return char16_t(c);
    if (c == 0x152 || c == 0x153 || c == 0x160 || c == 0x161 || c == 0x178 || c == 0x17D || c == 0x17E || c == 0x192)
        return char16_t(c);  // (1252's own)
    if (c < 0x180) return char16_t(kExtendedA[c - 0x100]);
    const auto by_case = [&](char big) { return char16_t(big + (c & 1 ? 'a' - 'A' : 0)); };
    if (c == 0x1A0 || c == 0x1A1) return by_case('O');
    if (c == 0x1AF || c == 0x1B0) return c == 0x1AF ? u'U' : u'u';
    if (c == 0x218 || c == 0x219) return by_case('S');
    if (c == 0x21A || c == 0x21B) return by_case('T');
    if (c >= 0x1EA0 && c <= 0x1EF9) return by_case(c < 0x1EB8 ? 'A' : c < 0x1EC8 ? 'E' : c < 0x1ECC ? 'I' : c < 0x1EE4 ? 'O' : c < 0x1EF2 ? 'U' : 'Y');
    return c < 0x10000 ? char16_t(c) : u'?';
}

// Beside the loop that takes a name: which of the characters it was given it took.
class TypedName {
public:
    void begin(std::string_view name) {
        name_ = name, sent_ = Sent::nothing;
        taken_.clear();
        ++changes_;
    }
    // The loop looks for its next message: the name is what it made of the last.
    void look(std::string_view name) {
        if (sent_ == Sent::letter) {
            taken_.push_back(name != name_);
        } else if (sent_ == Sent::nothing && name != name_) {
            taken_.clear();  // (Escape emptied it, or it was empty at Return and the old one is back)
            ++changes_;
        }
        name_ = name, sent_ = Sent::nothing;
    }
    // The Backspace key goes down: false if it takes back a character the name never had, and isn't the game's.
    bool backspace() {
        if (taken_.empty() || taken_.back()) return true;
        taken_.pop_back();
        return false;
    }
    // The loop gets this character now.
    void character(uint32_t c) {
        if (c == 8) {
            if (!taken_.empty()) taken_.pop_back();
            sent_ = Sent::backspace;
        } else if (c >= 32 && c != 127) {
            sent_ = Sent::letter;
        }
    }
    const std::string& name() const { return name_; }
    uint32_t changes() const { return changes_; }  // how often it became another without a letter or a Backspace

private:
    enum class Sent : uint8_t { nothing, letter, backspace } sent_ = Sent::nothing;
    std::string name_;
    std::vector<bool> taken_;
    uint32_t changes_ = 0;
};

}  // namespace qilin::host::win
