// The game's own texts in other words: texts.txt in the data folder, and each mod's (platform/mods.hpp), has a line
// "its text = the new one" for each. What changes in a text, a name or a number, stands as {0} to {9} in both; \n breaks
// a line, and a line that begins with ; is a note. A text without a line of its own is looked up sentence by sentence.
//
// The game's letters are those of western Europe; others are written without their accents (its fonts can be replaced by a
// mod, with other letters in the places of these).
#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace qilin::platform {

class TextTable {
public:
    void add(std::string_view file);  // UTF-8; what an earlier one said already stands
    void clear() { *this = {}; }
    bool empty() const { return whole_.empty() && patterns_.empty(); }
    size_t size() const { return whole_.size() + patterns_.size(); }
    // In the game's letters, both. Empty: as it is.
    const std::string& say(std::string_view text);
    // Each line and sentence of a text, as `say` has it.
    static std::string each_sentence(std::string_view text, const std::function<std::string(std::string_view)>& say);
    static std::string unbroken(std::string_view text, size_t* width);
    static std::string broken(std::string_view text, size_t width);
    static std::string pattern_of(std::string_view text);
    // A side of a line as it stands in the file, and read.
    static std::string line_of(std::string_view text);
    static std::string side(std::string_view written);

private:
    struct Pattern {
        std::vector<std::string> words;  // around the holes: one more than there are of these
        std::vector<size_t> holes;       // the number of each
        std::string to;
        size_t letters = 0;
    };
    std::string find(std::string_view text) const;
    std::string part(std::string_view text) const;
    std::unordered_map<std::string, std::string> whole_;
    std::vector<Pattern> patterns_;  // the one with the most words of its own first
    std::unordered_map<std::string, std::string> said_;
};

// UTF-8 as the game writes it (Windows-1252), and back.
std::string game_letters(std::string_view utf8);
std::string from_game_letters(std::string_view text);

}  // namespace qilin::platform
