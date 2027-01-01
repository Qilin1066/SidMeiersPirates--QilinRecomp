// d3d9.dll for the game: Direct3DCreate9 and its objects, whose methods are
// natives over gfx/d3d9's front end, drawing with Vulkan 1.3 on the
// presenter's device (gfx/d3d9_device.hpp).
//
//   d3d9_options().dump_dir = ...;   // before the game runs
//   register_d3d9();                 // the import
//
// The graphics device is made when the game asks for Direct3D. Without a
// window every frame is still drawn, and kept to be read back.
#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string_view>

#include "present.hpp"
#include "win32_window.hpp"

namespace qilin::host::win {

struct D3D9Options {
    // The presenter's configuration: its surface for a window (none: no window), the graphics card.
    std::function<void(gfx::Config&)> configure;
    // The presenter was made, or made again after a lost device (its overlay is to be set again).
    std::function<void(gfx::Presenter&)> made;
    // Called with each finished frame in place of Presenter::present.
    std::function<void(gfx::Presenter&, const gfx::Frame&)> present;
    // Where the game moves by steps longer than a picture is shown (docs/timing.md, "Between two steps"): a picture
    // between two of them, and, once for each step, whatever else present does.
    std::function<void(gfx::Presenter&, const gfx::Frame&)> present_between;
    std::function<void(gfx::Presenter&)> step_over;
    // The graphics device was lost: whatever else is on it has to go, before the presenter is renewed.
    std::function<void(gfx::Presenter&)> lost;
    // None is there again yet, `seconds` after that, and why: called each time before another try. False: the run
    // ends, with the reason. Without one it does after a minute.
    std::function<bool(double seconds, const std::string& why)> waiting;
    uint32_t desktop_width = 1920, desktop_height = 1080;  // the display mode the game finds
    // Direct3D's own pointer (IDirect3DDevice9::SetCursorProperties, ShowCursor); null: none.
    std::function<void(std::shared_ptr<const CursorImage>)> cursor;
    std::filesystem::path cache_dir;    // where compiled pipelines are kept between runs; empty: nowhere
    std::filesystem::path dump_dir;     // every picture shown written there as frame_NNNNNN.png; empty: none
    uint32_t dump_every = 1;
    std::filesystem::path state_log;    // a line for each of the game's frames: its memory's hash; empty: none
    std::atomic<bool> over{false};      // the game ends at its next call (--seconds)
    uint32_t max_frames = 0;            // the game ends after so many; 0: it runs on
    std::function<bool(uint64_t)> record;  // whether a frame's Direct3D calls are recorded (record_d3d9); null: none are
    std::filesystem::path record_dir;   // where, as frame_NNNNNN.p3d9
    bool times = false;                 // how long frames took, and what of it drawing was, said at the end
};
D3D9Options& d3d9_options();
gfx::Presenter* d3d9_presenter();  // null until the game asks for Direct3D
void register_d3d9();
// For developers: the Direct3D calls of chosen frames written to `folder` (gfx/d3d9/d3d9_record.hpp), "140,400-403" or
// "500-9000/500". False for a list that can't be read. Before the game runs.
bool record_d3d9(std::string_view frames, const std::filesystem::path& folder);
// The run is over: pictures still to be written are, for ten seconds, and the timings said. The game's thread.
void finish_d3d9();

}  // namespace qilin::host::win
