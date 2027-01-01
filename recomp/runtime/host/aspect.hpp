// The game's cameras and its pointer on a picture of another shape than 4:3
// (docs/graphics.md, "The picture's shape").
//
// The game goes on drawing a 4:3 picture of its own size, which is shown
// wider: so its cameras see as much more at the sides as the picture is wider
// (Hor+), or above and below where it is narrower (Vert+), while nothing of
// the game's own data says so. Each camera's frustum
// is widened around the few functions that read it, and put back after. The
// 2D is laid out as ever, and drawn narrower (hud_layout.hpp); the pointer
// and what the game asks about places between its world and its 2D go through
// the same layout. At 4:3 nothing is touched.
//
// Everything here runs on the thread that draws.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <utility>

#include "clock.hpp"
#include "guest.hpp"
#include "hud_layout.hpp"

namespace qilin::host {

// The camera Direct3D was given last.
struct DrawingCamera {
    enum class Kind : uint8_t {
        None,      // none yet
        Scene,     // it fills the picture, whatever its shape
        Plane,     // the 2D's: it sees the 640x480 plane
        Other,     // a shape of its own: a portrait, a shadow, a parallel one
    } kind = Kind::None;
    float fov_y = 1, near_plane = 1, far_plane = 1000;
};

class GameView {
public:
    // The picture's shape and where the 2D goes, from the next frame on.
    void set_shape(float aspect);  // width over height; 4:3: as the game has it
    void set_hud(HudOptions::Side side);
    void set_insets(bool custom, float x, float y);
    void set_hud_size(float size);
    void set_clear(const Box& sides);  // what of the picture has to stay free of the HUD
    void set_even_clock(bool even) { even_clock_ = even; }

    float widen() const { return widen_; }
    // How much more the cameras see across and along: one of them is 1.
    float across() const { return std::max(widen_, 1.0f); }
    float along() const { return 1 / std::min(widen_, 1.0f); }
    // The loop of a battle on land asked for the time: the pointer at the picture's rim moves its view.
    void land_battle() { scrolls_ = 2; }
    // So does the map's, where it is wider than the 2D's plane (wide_map.hpp).
    void scrolling_page() { scrolls_ = 2; }
    // The pointer's place on that, if the game asks for the one it was given.
    std::optional<std::pair<int32_t, int32_t>> pointer_on_map(int32_t x, int32_t y) const;
    // Sailing, or a battle at sea or on land, did: the cameras may see `more` of it, 1 as the game has it.
    void open_scene() { opens_ = 2; }
    void set_open_view(float more) { open_view_ = more; }
    float view() const { return view_; }
    // The cameras see the same, but what stands around their picture is drawn too, for the photo mode to turn to.
    void see_around(bool around) { if (std::exchange(around_, around) != around) stale_ = true; }
    HudLayout& layout() { return layout_; }
    const DrawingCamera& camera() const { return camera_; }
    // The game draws its whole picture into a texture that is laid over the picture: it has to look the same.
    bool copying() const { return copies_ > 0; }
    // ... and reads it back, for what stands still behind a question.
    bool freezing() const { return freezes_; }
    // When the game last took a frame's time.
    clock::Clock::time_point clocked() const { return clocked_; }

    // rt::before_entry and rt::after_return for the functions game_addresses.hpp names.
    void before(rt::Context& c, uint32_t function);
    void after(rt::Context& c, uint32_t function);

private:
    using Frustum = std::array<float, 6>;
    // Words of the game's put back when the function returns.
    struct Kept {
        uint32_t function = 0, address = 0;
        std::array<uint32_t, 4> words{};
        uint32_t count = 0;
    };
    void keep(rt::Context& c, uint32_t function, uint32_t address, uint32_t count);
    void put_back(rt::Context& c, uint32_t function);
    void widen_frustum(rt::Context& c, uint32_t function, uint32_t frustum, float times_more = 1);
    void set_camera(rt::Context& c);
    void input(rt::Context& c);
    void input_done(rt::Context& c);
    void place(rt::Context& c);
    void place_done(rt::Context& c);
    void text(rt::Context& c);
    void clock(rt::Context& c);
    void restore_background(rt::Context& c);
    void set_background(rt::Context& c, uint32_t colour);
    void clear_black(rt::Context& c);
    void refresh_cameras(rt::Context& c);

    float widen_ = 1;
    HudOptions options_;
    HudLayout layout_;
    DrawingCamera camera_;
    std::array<Kept, 16> kept_{};
    size_t kept_count_ = 0;
    uint32_t place_x_ = 0, place_y_ = 0;  // where kPlaceOf puts what it finds; 0: as the game has it
    float more_x_ = 0, more_y_ = 0;       // what its last place had beyond whole units of the 2D
    int scrolls_ = 0;       // a battle on land is fought (frames)
    int opens_ = 0;         // such a scene is played (frames)
    bool around_ = false;
    float open_view_ = 1, view_ = 1;  // what is asked for there, and what is in force
    int mirrors_ = 0;       // inside kReflection
    int copies_ = 0;        // inside kDissolve, kGlow or kFreeze
    bool freezes_ = false;  // inside kFreeze
    bool division_ = false; // the plunder is divided
    bool moved_ = false;    // this message's place was changed: the game's copies are set to the exact one
    bool pointer_ = false;  // and it moves the pointer
    int32_t plane_x_ = 0, plane_y_ = 0;
    int32_t shown_x_ = 0, shown_y_ = 0;  // what the game was told instead
    int rim_x_ = 0, rim_y_ = 0;  // ... and it is at the picture's own rim
    uint32_t shift_x_ = 0, shift_y_ = 0;  // how far the last one was moved, for the wheel
    uint32_t clicks_x_ = 0, clicks_y_ = 0;
    bool stale_ = false;    // the cameras' planes are of another shape
    bool even_clock_ = false;
    double left_over_ = 0;  // of a millisecond
    clock::Clock::time_point clocked_{};
};

GameView& game_view();

// What a frustum is the camera of, and its left and right for a wider picture.
bool plane_frustum(const std::array<float, 6>& frustum, bool parallel);
bool picture_frustum(const std::array<float, 6>& frustum, bool parallel);

}  // namespace qilin::host
