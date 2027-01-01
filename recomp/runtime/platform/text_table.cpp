#include "text_table.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>

namespace qilin::platform {
namespace {
// What Windows-1252 has at 0x80 to 0x9F.
constexpr uint16_t kSigns[32] = {0x20AC, 0, 0x201A, 0x192, 0x201E, 0x2026, 0x2020, 0x2021, 0x2C6, 0x2030, 0x160, 0x2039, 0x152, 0, 0x17D, 0,
                                 0, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x2DC, 0x2122, 0x161, 0x203A, 0x153, 0, 0x17E, 0x178};
// U+0100 to U+017F without their accents.
constexpr std::string_view kPlain =
    "AaAaAaCcCcCcCcDdDdEeEeEeEeEeGgGgGgGgHhHhIiIiIiIiIiIiJjKkkLlLlLlLlLlNnNnNnnNnOoOoOoOoRrRrRrSsSsSsSsTtTtTtUuUuUuUuUuUuWwYyYZzZzZzs";
static_assert(kPlain.size() == 128);
// (These aren't in the game's fonts.)
char drawable(uint8_t ch) {
    switch (ch) {
    case 0x82: return '\'';
    case 0x84: return '"';
    case 0x95:
    case 0x96:
    case 0x97: return '-';
    default: return char(ch);
    }
}

bool digit(char ch) { return ch >= '0' && ch <= '9'; }
std::string_view trimmed(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}
// A full stop, or the like, with a new sentence after it: none of "St. Kitts" or of "Pirates! are".
bool ends_sentence(std::string_view text, size_t at) {
    if ((text[at] != '.' && text[at] != '!' && text[at] != '?') || at + 1 >= text.size() || text[at + 1] != ' ') return false;
    const size_t next = text.find_first_not_of(' ', at + 1);
    if (next != std::string_view::npos && text[next] >= 'a' && text[next] <= 'z') return false;
    const std::string_view before = text.substr(0, at), word = before.substr(before.find_last_of(" \n") + 1);
    return text[at] != '.' || (word != "St" && word != "Mr" && word != "Mrs" && word != "Dr");
}
// The words between the holes, each where it comes first, the last at the end.
bool fits(const std::vector<std::string>& words, std::string_view text, std::vector<std::string_view>& filled) {
    if (!text.starts_with(words.front())) return false;
    size_t from = words.front().size();
    filled.clear();
    for (size_t k = 1; k < words.size(); ++k) {
        const bool last = k + 1 == words.size();
        size_t found = from;
        if (last) {
            if (text.size() < from + words[k].size() || !text.ends_with(words[k])) return false;
            found = text.size() - words[k].size();
        } else if (found = text.find(words[k], from + 1); found == std::string_view::npos) {
            return false;
        }
        if (found == from) return false;  // (a hole is filled with something)
        filled.push_back(text.substr(from, found - from));
        from = found + words[k].size();
    }
    return true;
}
}  // namespace

// A side of a line: \n breaks a line, \\ is one \, and \= an = that belongs to the text.
std::string TextTable::side(std::string_view written) {
    std::string out;
    for (size_t k = 0; k < written.size(); ++k) {
        if (written[k] != '\\' || k + 1 == written.size()) out += written[k];
        else out += written[++k] == 'n' ? '\n' : written[k];
    }
    return out;
}
std::string TextTable::line_of(std::string_view text) {
    std::string out;
    for (const char ch : text) {
        if (ch == '\n') out += "\\n";
        else if (ch == '\\' || ch == '=') out += '\\', out += ch;
        else if (ch != '\r') out += ch;
    }
    return out;
}

std::string game_letters(std::string_view utf8) {
    std::string out;
    for (size_t k = 0; k < utf8.size();) {
        const uint8_t first = uint8_t(utf8[k++]);
        const int more = first < 0xC0 ? 0 : first < 0xE0 ? 1 : first < 0xF0 ? 2 : 3;
        uint32_t letter = more ? first & (0x3Fu >> more) : first;
        for (int n = 0; n < more && k < utf8.size() && (uint8_t(utf8[k]) & 0xC0) == 0x80; ++n) letter = letter << 6 | (uint8_t(utf8[k++]) & 0x3F);
        if (letter < 0x80 || (letter >= 0xA0 && letter < 0x100)) out += char(letter == 0xA0 ? ' ' : letter);
        else if (letter == 0x150 || letter == 0x170) out += letter == 0x150 ? '\xD6' : '\xDC';  // (Hungarian's are nearest to Ö and Ü)
        else if (letter == 0x151 || letter == 0x171) out += letter == 0x151 ? '\xF6' : '\xFC';
        else if (const auto* sign = std::ranges::find(kSigns, letter); sign != std::end(kSigns)) out += drawable(uint8_t(0x80 + (sign - kSigns)));
        else if (letter >= 0x100 && letter < 0x180) out += kPlain[letter - 0x100];
        else if (letter == 0x218 || letter == 0x219) out += letter == 0x218 ? 'S' : 's';
        else if (letter == 0x21A || letter == 0x21B) out += letter == 0x21A ? 'T' : 't';
        else out += '?';
    }
    return out;
}
std::string from_game_letters(std::string_view text) {
    std::string out;
    for (const char ch : text) {
        const uint8_t byte = uint8_t(ch);
        const uint32_t letter = byte >= 0x80 && byte < 0xA0 && kSigns[byte - 0x80] ? kSigns[byte - 0x80] : byte;
        if (letter < 0x80) out += char(letter);
        else if (letter < 0x800) out += char(0xC0 | letter >> 6), out += char(0x80 | (letter & 63));
        else out += char(0xE0 | letter >> 12), out += char(0x80 | (letter >> 6 & 63)), out += char(0x80 | (letter & 63));
    }
    return out;
}

void TextTable::add(std::string_view file) {
    said_.clear();
    for (size_t from = 0; from < file.size();) {
        const size_t end = std::min(file.find('\n', from), file.size());
        const std::string_view line = trimmed(file.substr(from, end - from));
        from = end + 1;
        if (line.empty() || line.front() == ';') continue;
        size_t equals = 0;
        while (equals < line.size() && line[equals] != '=') equals += line[equals] == '\\' ? 2 : 1;
        if (equals >= line.size()) continue;
        const std::string text = game_letters(side(trimmed(line.substr(0, equals)))), to = game_letters(side(trimmed(line.substr(equals + 1))));
        if (text.empty() || to.empty()) continue;  // (a list of texts not yet filled in)
        Pattern p;
        p.words.emplace_back();
        for (size_t k = 0; k < text.size(); ++k) {
            if (text[k] == '{' && k + 2 < text.size() && digit(text[k + 1]) && text[k + 2] == '}') p.holes.push_back(size_t(text[k + 1] - '0')), p.words.emplace_back(), k += 2;
            else p.words.back() += text[k], ++p.letters;
        }
        if (p.holes.empty()) {
            whole_.try_emplace(text, to);
        } else if (p.letters && std::ranges::none_of(patterns_, [&](const Pattern& other) { return other.words == p.words; })) {
            p.to = to;
            patterns_.push_back(std::move(p));
        }
    }
    std::ranges::stable_sort(patterns_, std::greater{}, &Pattern::letters);
}

std::string TextTable::find(std::string_view text) const {
    if (const auto it = whole_.find(std::string(text)); it != whole_.end()) return it->second;
    std::vector<std::string_view> filled;
    for (const Pattern& p : patterns_) {
        if (!fits(p.words, text, filled)) continue;
        std::string out;
        for (size_t k = 0; k < p.to.size(); ++k) {
            const auto hole = p.to[k] == '{' && k + 2 < p.to.size() && digit(p.to[k + 1]) && p.to[k + 2] == '}'
                                  ? std::ranges::find(p.holes, size_t(p.to[k + 1] - '0')) : p.holes.end();
            if (hole == p.holes.end()) {
                out += p.to[k];
                continue;
            }
            const std::string word(filled[size_t(hole - p.holes.begin())]);
            const auto other = whole_.find(word);  // (the name of a town or a ship)
            out += other == whole_.end() ? word : other->second;
            k += 2;
        }
        return out;
    }
    return {};
}

// A text's lines and sentences, each for itself. Empty: none has other words.
std::string TextTable::part(std::string_view text) const {
    bool any = false;
    std::string out = each_sentence(text, [&](std::string_view piece) {
        std::string said = find(piece);
        any |= !said.empty();
        return said.empty() ? std::string(piece) : said;
    });
    return any ? out : std::string();
}

std::string TextTable::each_sentence(std::string_view text, const std::function<std::string(std::string_view)>& say) {
    std::string out;
    for (size_t from = 0; from < text.size();) {
        size_t end = from;
        while (end < text.size() && text[end] != '\n' && !ends_sentence(text, end)) ++end;
        if (end < text.size() && text[end] != '\n') ++end;
        std::string_view piece = text.substr(from, end - from);
        size_t lead = 0;
        while (lead < piece.size() && piece[lead] == ' ') ++lead;
        out += piece.substr(0, lead), piece.remove_prefix(lead);
        size_t tail = piece.size();
        while (tail && piece[tail - 1] == ' ') --tail;
        if (tail) out += say(piece.substr(0, tail));
        out += piece.substr(tail);
        if (end < text.size() && text[end] == '\n') out += '\n', ++end;
        from = end;
    }
    return out;
}

// The game breaks long texts into lines before they are drawn: a line's end is none of the text's own where the next
// line's first word had no room in it. `width`: of the longest line, 0 for a text that wasn't broken.
std::string TextTable::unbroken(std::string_view text, size_t* width) {
    *width = 0;
    size_t longest = 0;
    for (size_t from = 0, end = 0; from <= text.size(); from = end + 1) end = std::min(text.find('\n', from), text.size()), longest = std::max(longest, end - from);
    std::string out;
    if (longest < 24) return std::string(text);
    for (size_t from = 0; from <= text.size();) {
        const size_t end = std::min(text.find('\n', from), text.size());
        const std::string_view line = text.substr(from, end - from);
        out += line;
        if (end == text.size()) break;
        const std::string_view rest = text.substr(end + 1), next = rest.substr(0, rest.find_first_of(" \n"));
        // (Letters differ in width: a fifth of a line is between one that is full and one that isn't.)
        const bool broken = !next.empty() && line.size() + 1 + next.size() + longest / 5 > longest;
        if (broken) *width = longest;
        out += !broken ? "\n" : line.ends_with(' ') ? "" : " ";
        from = end + 1;
    }
    return out;
}
std::string TextTable::broken(std::string_view text, size_t width) {
    std::string out;
    size_t line = 0;
    for (size_t from = 0; from < text.size();) {
        size_t end = text.find_first_of(" \n", from);
        if (end == std::string_view::npos) end = text.size();
        if (line && line + 1 + (end - from) > width) out += '\n', line = 0;
        else if (line) out += ' ', ++line;
        out += text.substr(from, end - from), line += end - from;
        if (end < text.size() && text[end] == '\n') out += '\n', line = 0;
        from = end + 1;
    }
    return out;
}

// A text as a line of a file to fill in: each number in it a hole.
std::string TextTable::pattern_of(std::string_view text) {
    std::string out;
    char hole = '0';
    for (size_t k = 0; k < text.size();) {
        if (!digit(text[k]) || hole > '9') {
            out += text[k++];
            continue;
        }
        while (k < text.size() && (digit(text[k]) || ((text[k] == ',' || text[k] == '.') && k + 1 < text.size() && digit(text[k + 1])))) ++k;
        out += '{', out += hole++, out += '}';
    }
    return out;
}

const std::string& TextTable::say(std::string_view text) {
    if (said_.size() > 4096) said_.clear();
    const auto [it, first] = said_.try_emplace(std::string(text));
    if (!first || text.empty() || empty()) return it->second;
    size_t width = 0;
    const std::string whole = unbroken(text, &width);
    for (const std::string_view each : {text, std::string_view(whole)})
        if (it->second.empty()) it->second = find(each);
    if (it->second.empty()) it->second = part(whole);
    if (width && !it->second.empty()) it->second = broken(it->second, width);
    return it->second;
}

}  // namespace qilin::platform
