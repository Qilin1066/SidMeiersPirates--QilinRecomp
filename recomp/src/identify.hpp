// `qilin identify <folder> --json [--build <title>]`: what the player's game
// data is, for the downloads' launcher (tools/player-kit/launcher), as the
// contract every Qilin project's recompiler keeps (ADOPTING.md there). One
// JSON object on standard output:
//
//   {"ok": true|false, "title": "...", "id": "...", "version": "...", "build": "...", "checked": true|false, "message": "..."}
//
// and the exit code: 0 when it is the supported build, 3 when it can be read
// but isn't (another program or release: the message names what it is and
// what's needed), 2 when it can't be read at all (missing, not the game's
// folder, damaged, incomplete). The message is a plain sentence for the
// player, shown as it is. `build` is the release build.hpp's kBuilds names
// it as, and `checked` whether its SHA-256 is that release's.
//
// Here the data is the installed game's folder: it holds Pirates!.exe, the
// library modules game.hpp lifts, and the folders Assets and miles. Only the
// program and the lifted libraries are read, and nothing is written.
#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace qilin {

struct Identity {
    int code = 2;  // 0, 3 or 2, as above
    bool ok = false;
    std::string title, id, version, message;
    std::string build;     // kBuilds' name of the release it is; empty: none
    bool checked = false;  // the supported build, by its SHA-256
};

// `input` is the game's folder (or the Pirates!.exe in it); `want` the title
// the launcher asks for (optional).
Identity identify(const std::filesystem::path& input, std::string_view want = {});

std::string to_json(const Identity& identity);

}  // namespace qilin
