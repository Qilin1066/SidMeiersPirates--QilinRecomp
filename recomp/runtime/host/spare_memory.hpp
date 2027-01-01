// What this program only keeps for later, given back: the system says that memory runs short, or a phone's app goes to the
// background, where the largest are ended first and the game would have to start anew.
#pragma once

#include <cstddef>

namespace qilin::host {

void let_small_files_go();    // win32_files.cpp: the game's small files read before (read_ahead.hpp)
size_t let_kept_pages_go();   // guest_ram.cpp: pages the game has freed; their bytes
void trim_heap();             // short_memory.cpp: what the C library holds of what was freed

}  // namespace qilin::host
