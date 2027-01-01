#include "identify.hpp"

#include <algorithm>
#include <format>

#include "game.hpp"
#include "game_file.hpp"
#include "image.hpp"
#include "json.hpp"
#include "path.hpp"
#include "sha256.hpp"

namespace qilin {
namespace {

namespace fs = std::filesystem;

Identity unreadable(std::string message) {
    Identity id;
    id.message = std::move(message);
    return id;
}

}  // namespace

Identity identify(const fs::path& input, std::string_view want) {
    if (!want.empty() && want != game::kTitle) {
        bool known = false;
        for (const auto& b : game::kBuilds) known |= want == b.title;
        if (!known) return unreadable(std::format("This recompiler doesn't know a build called {}.", want));
    }
    const auto executable = find_executable(input);
    if (!executable) {
        std::error_code ec;
        if (fs::is_directory(input, ec) && executable.error().find("more than one") != std::string::npos)
            return unreadable(std::format("There is more than one {} there. Choose the folder of the one to play.", game::kExecutable));
        if (fs::is_directory(input, ec))
            return unreadable(std::format("This folder doesn't hold {}. Choose the folder the game is installed in.", game::kExecutable));
        return unreadable(std::format("Can't read the game: {}.", executable.error()));
    }
    const auto bytes = read_module_file(*executable);
    if (!bytes) return unreadable(std::format("Can't read the game: {}.", bytes.error()));
    const auto image = Image::parse(*bytes);
    if (!image) return unreadable(std::format("{} isn't the game's program: {}.", utf8_path(executable->filename()), image.error()));

    Identity id;
    id.code = 3;
    const std::string hash = sha256_hex(*bytes);
    const game::BuildDescription* build = game::find_build(hash);
    if (!build) {
        id.title = utf8_path(executable->filename());
        id.version = std::format("{:08X}", image->timestamp);
        // What the player has instead, where its file says so.
        const auto has = [&](std::string_view name) {
            return std::ranges::any_of(image->sections, [&](const Section& s) { return s.name.starts_with(name); });
        };
        const auto lower = [](std::string s) {
            for (char& c : s)
                if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
            return s;
        };
        if (lower(id.title) != lower(std::string(game::kExecutable))) {
            id.message = std::format("{} isn't the game's program. Choose {}, or the folder the game is installed in. An installer has to be run first.",
                                     id.title, game::kExecutable);
            return id;
        }
        if (has(".bind") || has("stxt")) {
            id.message = has(".bind") ? std::format("This is the Steam release, whose program is locked and can't be read. Needed: {}. Its SHA-256 is {}.",
                                                    game::kBuilds[0].title, hash)
                                      : std::format("This is a disc release, whose program is locked and can't be read. Needed: {}. Its SHA-256 is {}.",
                                                    game::kBuilds[0].title, hash);
            return id;
        }
        id.message = std::format("This is another release of the game, or a changed {}. Needed: {}. Its SHA-256 is {}.",
                                 game::kExecutable, game::kBuilds[0].title, hash);
        return id;
    }
    id.title = build->title;
    id.id = build->name;
    id.version = std::format("{:08X}", image->timestamp);
    id.build = build->name;
    if (!want.empty() && want != game::kTitle && want != build->title) {
        id.message = std::format("This is {}, not {}.", build->title, want);
        return id;
    }
    const fs::path folder = executable->parent_path();
    for (const game::ModuleFacts& m : game::modules()) {
        if (m.file == game::kExecutable) continue;
        const auto path = find_in_folder(folder, m.file);
        if (!path || path->empty()) {
            id.code = 2;
            id.message = std::format("The game's folder is incomplete: {} is missing.", m.file);
            return id;
        }
        const auto library = read_module_file(*path);
        if (!library) {
            id.code = 2;
            id.message = std::format("Can't read the game: {}.", library.error());
            return id;
        }
        if (sha256_hex(*library) != m.sha256) {
            id.message = std::format("{} isn't the one {} comes with. Install the game again to get it back.", m.file, build->title);
            return id;
        }
    }
    for (const char* name : {"Assets", "miles"}) {
        std::error_code ec;
        if (!fs::is_directory(existing_any_case(folder / name), ec)) {
            id.code = 2;
            id.message = std::format("The game's folder is incomplete: {} is missing.", name);
            return id;
        }
    }
    id.code = 0;
    id.ok = id.checked = true;
    id.message = std::format("{} found.", build->title);
    return id;
}

// (spaced as the contract shows it, which the launcher's test looks for)
std::string to_json(const Identity& i) {
    const auto text = [](const std::string& value) {
        JsonWriter j;
        j.value(std::string_view(value));
        return j.str();
    };
    return std::format("{{\"ok\": {}, \"title\": {}, \"id\": {}, \"version\": {}, \"build\": {}, \"checked\": {}, \"message\": {}}}\n", i.ok,
                       text(i.title), text(i.id), text(i.version), text(i.build), i.checked, text(i.message));
}

}  // namespace qilin
