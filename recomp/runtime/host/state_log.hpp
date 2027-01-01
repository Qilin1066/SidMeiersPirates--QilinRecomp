// Whether two runs are the same game (--state-log): a line for each frame the game shows, with its time and a hash of
// its data, and every 25th of all its memory but Direct3D's. For runs in virtual time.
#pragma once

#include <filesystem>

namespace qilin::host {

void log_state(const std::filesystem::path& file);

}  // namespace qilin::host
