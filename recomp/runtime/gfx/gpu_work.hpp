// What the graphics card is given to do, counted where it is recorded: for --times. Tiled cards (phones, the Raspberry
// Pi, Apple's) pay for what passes load and store and for where one ends, more than for what is drawn.
#pragma once

#include <cstdint>

namespace qilin::gfx {

struct GpuWork {
    std::uint64_t passes = 0;      // rendering passes begun
    std::uint64_t full_screen = 0; // of them: one triangle over all of the target
    std::uint64_t loaded = 0;      // bytes that passes read from their targets as they begin
    std::uint64_t stored = 0;      // and write as they end
    std::uint64_t barriers = 0;    // barrier commands
    std::uint64_t copies = 0;      // image copies and blits
    std::uint64_t copied = 0;      // the bytes they write
    std::uint64_t clears = 0;      // of images, outside a pass
    std::uint64_t dispatches = 0;  // FSR 1's; not those of FSR 3

    GpuWork& operator+=(const GpuWork& o) {
        passes += o.passes, full_screen += o.full_screen, loaded += o.loaded, stored += o.stored, barriers += o.barriers;
        copies += o.copies, copied += o.copied, clears += o.clears, dispatches += o.dispatches;
        return *this;
    }
    GpuWork operator-(const GpuWork& o) const {
        return {passes - o.passes, full_screen - o.full_screen, loaded - o.loaded, stored - o.stored, barriers - o.barriers,
                copies - o.copies, copied - o.copied, clears - o.clears, dispatches - o.dispatches};
    }
};

}  // namespace qilin::gfx
