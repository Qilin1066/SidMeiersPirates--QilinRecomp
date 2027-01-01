// QILIN_PROFILE: a sampling profiler of the game's threads, of which one runs at a time.
//
// QILIN_PROFILE=1 (or =<file>) records every frame's time and, about a
// thousand times a second, the call stack of the guest thread that has the processor, each sample with the
// frame it fell in. At the end it writes a report (profile.txt in the working
// folder, or the file named): the run's average and lows, the slowest frames,
// and where the slowest 1% of frames spent their time compared with the rest,
// by function, leaf and inclusive; <file>.folded has the stacks for flame
// graphs, <file>.frames.csv every frame's times. Lifted functions are ordinary
// C++ calls, so the host's stack is the guest's as well. The stacks are
// Windows only, and their names need the build's PDB (without it, lifted
// functions have the nearest one's name); elsewhere there are the times.
// QILIN_PROFILE_FROM and _TO: only the frames from one to before the other.
// From GBTGhoulies--QilinRecomp.
#pragma once

namespace qilin::host::profiler {

// The game's first thread, once a frame: the whole frame's time, and the part before presenting.
void frame(double total_ms, double game_ms);
// QILIN_PROFILE_START=1: the start as well, from Direct3D on (the driver is loaded by then: a thread stopped while it
// loads a library would hold what the sampler needs), as part of the first frame.
void at_start();
void first_frame(double total_ms);
// The calling guest thread has the processor now (the scheduler's): it is the one to sample.
void on_processor();
// The report, at the end of the run: from any thread, once.
void finish();

}  // namespace qilin::host::profiler
