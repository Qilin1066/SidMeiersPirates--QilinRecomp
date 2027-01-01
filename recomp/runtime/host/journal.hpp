// The journal's two lists (the menu's Journal page): what was said at sea, and what a captain was told. Kept in a file,
// every captain's together, and shown for one of them by name.
#pragma once

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../platform/file_store.hpp"

namespace qilin::host {

// What somebody says ends where the answers to choose from begin, a line each that starts with a space.
inline std::string before_the_answers(std::string_view letters) { return std::string(letters.substr(0, letters.find("\n "))); }

// The game's letters, which are Windows' Latin ones, as UTF-8 in one line.
inline std::string journal_text(std::string_view letters) {
    std::string text;
    for (const char each : letters) {
        const unsigned ch = static_cast<unsigned char>(each);
        if (ch == 0x92) text += '\'';  // (the one of its quotation marks that Latin 1 hasn't)
        else if (ch < 0x80) text += ch < 0x20 || ch == '|' ? ' ' : char(ch);
        else text += char(0xC0 | ch >> 6), text += char(0x80 | (ch & 63));
    }
    text.erase(text.find_last_not_of(' ') + 1);
    text.erase(0, std::min(text.find_first_not_of(' '), text.size()));
    return text;
}

class Journal {
public:
    void read(std::filesystem::path file) {
        file_ = std::move(file);
        entries_.clear();
        std::string text;
        if (!platform::read_file(file_, text)) return;
        for (std::size_t from = 0; from < text.size() && entries_.size() < kMost;) {
            const std::size_t end = std::min(text.find('\n', from), text.size());
            const std::string line = text.substr(from, end - from);
            from = end + 1;
            const std::size_t first = line.find('\t'), second = first == std::string::npos ? first : line.find('\t', first + 1);
            if (second != std::string::npos) entries_.push_back({line.substr(first + 1, second - first - 1), line.substr(second + 1), line.starts_with("told")});
        }
    }
    const std::filesystem::path& file() const { return file_; }

    void show(const std::string& captain) {
        if (captain == captain_ && shown_ == entries_.size()) return;
        captain_ = captain, shown_ = entries_.size();
        sea_.clear(), told_.clear();
        for (const Entry& each : entries_)
            if (each.captain == captain) (each.told ? told_ : sea_).push_back(each.text);
    }

    // False: it couldn't be written.
    bool note(const std::string& captain, const std::string& text, bool told) {
        const Entry entry{captain, text, told};
        // (A page drawn again says the same; so does an earlier save played on.)
        const std::size_t recent = entries_.size() > 40 ? entries_.size() - 40 : 0;
        const bool known = std::find(entries_.begin() + std::ptrdiff_t(recent), entries_.end(), entry) != entries_.end();
        if (!known) {
            if (entries_.size() >= kMost) entries_.erase(entries_.begin());
            entries_.push_back(entry);
            shown_ = kMost + 1;
        }
        show(captain);
        if (known) return true;
        std::string all;
        for (const Entry& each : entries_) all += (each.told ? "told\t" : "sea\t") + each.captain + "\t" + each.text + "\n";
        return platform::atomic_write(file_, all);
    }
    const std::vector<std::string>& sea() const { return sea_; }
    const std::vector<std::string>& told() const { return told_; }

private:
    static constexpr std::size_t kMost = 400;
    struct Entry {
        std::string captain, text;
        bool told = false;
        bool operator==(const Entry&) const = default;
    };
    std::filesystem::path file_;
    std::vector<Entry> entries_;
    std::string captain_;
    std::size_t shown_ = kMost + 1;
    std::vector<std::string> sea_, told_;
};

}  // namespace qilin::host
