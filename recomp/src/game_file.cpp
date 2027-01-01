#include "game_file.hpp"

#include <algorithm>
#include <fstream>

#include "build.hpp"
#include "path.hpp"

namespace qilin {

namespace fs = std::filesystem;

std::expected<std::vector<uint8_t>, std::string> read_module_file(const fs::path& p) {
    std::error_code ec;
    if (!fs::is_regular_file(p, ec) || ec) return std::unexpected("not a readable regular file: " + utf8_path(p));
    const auto size = fs::file_size(p, ec);
    if (ec) return std::unexpected("cannot read the size of " + utf8_path(p));
    if (!size) return std::unexpected("empty file: " + utf8_path(p));
    if (size > kMaxModuleBytes) return std::unexpected("file exceeds 64 MB: " + utf8_path(p));
    std::ifstream f(p, std::ios::binary);
    if (!f) return std::unexpected("cannot open " + utf8_path(p));
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    if (!f.read(reinterpret_cast<char*>(bytes.data()), std::streamsize(bytes.size())) ||
        f.peek() != std::char_traits<char>::eof() || f.bad())
        return std::unexpected("cannot read the complete file: " + utf8_path(p));
    return bytes;
}

std::expected<fs::path, std::string> find_in_folder(const fs::path& folder, std::string_view name) {
    const auto lower = [](std::string s) {
        std::ranges::transform(s, s.begin(), [](char ch) { return ch >= 'A' && ch <= 'Z' ? char(ch - 'A' + 'a') : ch; });
        return s;
    };
    const std::string wanted = lower(std::string(name));
    std::error_code ec;
    fs::path found;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        if (lower(utf8_path(it->path().filename())) != wanted) continue;
        std::error_code status_error;
        if (!it->is_regular_file(status_error)) continue;
        if (!found.empty()) return std::unexpected(utf8_path(folder) + " holds more than one file named " + std::string(name));
        found = it->path();
    }
    if (ec) return std::unexpected("cannot list " + utf8_path(folder) + ": " + ec.message());
    return found;
}

std::expected<fs::path, std::string> find_executable(const fs::path& given) {
    const fs::path p = existing_any_case(given);
    std::error_code ec;
    if (!fs::exists(p, ec)) return std::unexpected("no such file or folder: " + utf8_path(given));
    if (!fs::is_directory(p, ec)) return p;
    auto found = find_in_folder(p, game::kExecutable);
    if (found && found->empty()) {
        std::vector<fs::path> below;
        for (fs::directory_iterator it(p, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code entry;
            if (!it->is_directory(entry)) continue;
            if (const auto in = find_in_folder(it->path(), game::kExecutable); in && !in->empty()) below.push_back(*in);
        }
        if (below.size() == 1) return below[0];
        if (below.size() > 1) return std::unexpected(utf8_path(p) + " holds more than one folder with " + std::string(game::kExecutable));
    }
    if (found && found->empty()) return std::unexpected(utf8_path(p) + " doesn't hold " + std::string(game::kExecutable));
    return found;
}

}  // namespace qilin
