#include "game_texts.hpp"

#include <algorithm>
#include <cstdlib>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "game_addresses.hpp"
#include "log.hpp"
#include "path.hpp"
#include "platform/file_store.hpp"
#include "platform/file_worker.hpp"
#include "platform/mods.hpp"
#include "platform/settings.hpp"
#include "platform/text_table.hpp"
#include "winhost.hpp"

namespace qilin::host {

// ---- This run's, on the game's thread (the menu is drawn there too)
namespace {
namespace at = game::at;
constexpr uint32_t kDrawnRoom = 1000, kWrittenRoom = 0x1000;  // what the game has room for: 0x434 bytes of its stack; its text
platform::TextTable& table() {
    static auto& t = *new platform::TextTable;
    return t;
}
std::optional<std::set<std::string, std::less<>>> g_listed;  // the texts seen, while they are written down
std::set<std::string, std::less<>> g_lines;                  // the lines of texts-seen.txt

void list(std::string_view text) {
    if (!g_listed || g_listed->contains(text)) return;
    g_listed->emplace(text);
    size_t width = 0;
    std::string lines;
    (void)platform::TextTable::each_sentence(platform::TextTable::unbroken(text, &width), [&](std::string_view sentence) {
        const std::string pattern = platform::TextTable::pattern_of(sentence);
        if (std::ranges::any_of(pattern, [](char ch) { return (ch | 32) >= 'a' && (ch | 32) <= 'z'; }) && g_lines.insert(pattern).second)
            lines += platform::TextTable::line_of(platform::from_game_letters(pattern)) + " =\n";
        return std::string();
    });
    if (lines.empty()) return;
    platform::file_writes().post([file = win::config().user / "texts-seen.txt", lines] {
        if (std::FILE* const f = qilin::open_file(file, "ab")) std::fwrite(lines.data(), 1, lines.size(), f), std::fclose(f);
        return std::string();
    });
}
}  // namespace

void load_game_texts() {
    if (static const bool list = std::getenv("QILIN_LIST_TEXTS") != nullptr; list && !g_listed) list_game_texts(true);
    table().clear();
    std::vector<std::filesystem::path> files{win::config().user / "texts.txt"};
    files.insert(files.end(), platform::mods::text_files().begin(), platform::mods::text_files().end());
    for (const auto& file : files)
        if (std::string text; platform::read_file(file, text)) table().add(platform::normalized_text(text));
    if (!table().empty()) log_out("qilin_run: %zu of the game's texts have other words\n", table().size());
}

void list_game_texts(bool on) {
    g_listed.reset(), g_lines.clear();
    if (!on) return;
    g_listed.emplace();
    (void)platform::file_writes().wait();
    std::string text;
    if (!platform::read_file(win::config().user / "texts-seen.txt", text)) return;
    for (size_t from = 0; from < text.size();) {
        const size_t end = std::min(text.find('\n', from), text.size());
        const std::string_view line = std::string_view(text).substr(from, end - from);
        if (const size_t cut = line.find(" ="); cut != std::string_view::npos) g_lines.insert(platform::game_letters(platform::TextTable::side(line.substr(0, cut))));
        from = end + 1;
    }
}

static void say_drawn_text(rt::Context& c) {
    if (table().empty() && !g_listed) return;
    const std::string_view text = win::text_at(c, arg(c, 0));
    if (text.empty()) return;
    list(text);
    if (table().empty()) return;
    const std::string& said = table().say(text);
    if (said.empty()) return;
    // (A few in turn: one is drawn before the next is asked for.)
    static uint32_t room = 0, turn = 0;
    if (!room && !(room = win::heap_alloc(4 * (kDrawnRoom + 1)))) return;
    const uint32_t to = room + (turn++ % 4) * (kDrawnRoom + 1), size = uint32_t(std::min<size_t>(said.size(), kDrawnRoom));
    for (uint32_t k = 0; k <= size; ++k) st8(c, to + k, k < size ? uint8_t(said[k]) : 0);
    st32(c, c.esp + 4, to);
}

static void say_written_text(rt::Context& c) {
    if (table().empty() && !g_listed) return;
    const std::string_view text = win::text_at(c, at::kTextWritten);
    if (text.empty()) return;
    list(text);
    if (table().empty()) return;
    const std::string& said = table().say(text);
    const uint32_t size = uint32_t(std::min<size_t>(said.size(), kWrittenRoom - 1));
    for (uint32_t k = 0; size && k <= size; ++k) st8(c, at::kTextWritten + k, k < size ? uint8_t(said[k]) : 0);
}

void say_game_text(rt::Context& c, uint32_t function) {
    if (function == at::kText) say_drawn_text(c);
    else if (function == at::kShowText) say_written_text(c);
}

}  // namespace qilin::host
