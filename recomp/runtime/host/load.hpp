// The Windows loader's part: the game's program and the libraries lifted
// with it, put into guest memory at the bases they were lifted for.
#pragma once

#include <filesystem>
#include <span>
#include <string>

#include "host.hpp"

namespace qilin::host {

// Reads each module from the game's folder (the first is the program),
// checks that it is the file the lifted code was made from, puts its sections
// in place, and fills in every import table from the registry and the
// modules' own exports (import_slot: one nobody provides stops the game by
// name when it is called). Then what isn't writable is made so. `program`:
// the executable; the others are beside it. False with the reason.
bool load_modules(rt::Context& c, std::span<const gen::BuildModule> modules, const std::filesystem::path& program, std::string* error);

// The libraries' DllMain(base, DLL_PROCESS_ATTACH, 0), in the order Windows
// runs them: before the program's own entry. False, with the library's name:
// it refused.
bool start_libraries(rt::Context& c, std::string* error);

}  // namespace qilin::host
