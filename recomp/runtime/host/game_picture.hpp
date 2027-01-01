// What the settings menu's picture options do to this game
// (docs/graphics.md): its aspect ratio, the HUD, the render resolution, FSR 3,
// anisotropic filtering, texture packs and the frame rate.
//
// Between Direct3D's front end and its renderer, which host/d3d9_game.cpp
// makes: each draw is looked at, by the camera Direct3D was given for it
// (aspect.hpp), and told where it goes (gfx/d3d9/d3d9_picture_renderer.hpp).
// With every option at its default each call reaches the renderer as it came.
//
//   game_picture().connect(hooks);          // the menu's (ui/game_hooks.hpp)
//   game_picture().set_data_dir(folder);
//
// The hooks are called on the game's thread, between two frames.
#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "aspect.hpp"
#include "between.hpp"
#include "clock.hpp"
#include "d3d9_scene_effects.hpp"
#include "d3d9_device.hpp"
#include "d3d9_guest.hpp"
#include "d3d9_picture_renderer.hpp"
#include "game_hooks.hpp"
#include "game_textures.hpp"
#include "object_motion.hpp"
#include "present.hpp"
#include "scene_motion.hpp"
#include "texture_levels.hpp"

namespace qilin::host {

class GamePicture {
public:
    // Fills in the hooks of what acts here, and keeps the picture's size in them. `hooks` has to stay. What is in
    // frame_rate already still gets the rate.
    void connect(ui::GameHooks& hooks);
    void set_data_dir(const std::filesystem::path& folder) { folder_ = folder; }

    // ---- host/d3d9_game.cpp: a renderer for the front end over the device's, until stop
    pirates::d3d9::Renderer& start(gfx::D3D9Device& device, gfx::Presenter& presenter);
    void stop();
    void picture_size(uint32_t width, uint32_t height);
    void before_draw(const pirates::d3d9::DrawCall& call, const pirates::d3d9::DrawFacts& facts);
    // The frame's work given to the card: what the presenter shows. No image: it failed.
    gfx::Frame finish(const pirates::d3d9::FinishedFrame& frame);
    // It was shown: the next one is set up.
    void frame_done();

    // ---- Pictures between two steps of the game (between.hpp)
    // The rate asked for; 0: the game's own.
    float rate() const { return rate_; }
    // What the game draws from now on is kept, and drawn by draw_between alone; false ends that.
    void keep_steps(bool keep);
    bool keeps_steps() const { return between_.keeping(); }
    void set_kept(std::function<void()> kept) { between_.set_kept(std::move(kept)); }
    // The game's frame is over. False: it was drawn after all, and is to be shown as any other.
    bool end_step(const pirates::d3d9::FinishedFrame& frame);
    bool two_steps() const { return between_.ready(); }
    // The picture that far from the step before to the last one, drawn: what the presenter shows, or no image.
    gfx::Frame draw_between(float at);
    // The same beside this thread, which goes on with the game: what the presenter shows is asked for when it is drawn,
    // or waited for. It is given to the card there too: presenting it is what is left. Not for what this thread has to do
    // its part of while the picture is drawn.
    bool can_start_between() const;
    void start_between(float at);
    bool between_drawn() const { return !between_.replaying(); }
    gfx::Frame finish_between();
    double between_ms() const { return between_.replay_ms(); }
    void wait() const { between_.wait(); }  // for the renderer, before it is used by another way
    void picture_done();  // and shown

    // ---- The photo mode: the game stands still, and its last step is seen by another camera (photo.hpp)
    // Steps are kept, and what stands beside the picture is drawn too, until false.
    void want_photo(bool want);
    bool photo_wanted() const { return photo_wanted_; }
    bool photo_there() const;  // there is a step with a scene in it
    gfx::Frame draw_photo(const ui::PhotoSight& sight);
    void end_photo();
    const Between::Seen& photo_seen() const { return between_.photo_seen(); }
    const Between::Counts& between_counts() const { return between_.counts(); }
    const ObjectMotion::Counts& motion_counts() const { return motion_.counts(); }

private:
    // (Of a picture of that size: the game's own, or a texture it draws its picture into again.)
    std::optional<Box> bounds(const pirates::d3d9::DrawCall& call, const pirates::d3d9::DrawFacts& facts, uint32_t width, uint32_t height) const;
    void finish_copy();
    Piece piece(const pirates::d3d9::DrawCall& call, const std::optional<Box>& box) const;
    // What FSR 3 has to be told as the picture is drawn.
    void scene_draw(const Between::Facts& facts, const pirates::d3d9::DrawCall& call, const scene_motion::Mat& clip);
    void before_clear(const pirates::d3d9::Targets& targets, std::span<const pirates::d3d9::Rect> rects, uint32_t flags);
    gfx::Frame finish(const pirates::d3d9::ImageView& color, const std::shared_ptr<pirates::d3d9::Image>& depth);
    gfx::Frame hand_over(const pirates::d3d9::ImageView& color, const std::shared_ptr<pirates::d3d9::Image>& depth, bool beside);
    void next_layout();
    void open_scene();
    void end_scene();
    void add_effects();
    void enlarge_films();
    bool watches_scene() const { return fsr3_ || shade_ > 0 || glow_ > 0; }
    void keep_depth() { if (device_) device_->sample_depth(watches_scene()); }
    bool scale_settled() const;
    void rescale();
    void set_scale(uint32_t x, uint32_t y) { wanted_x_ = x, wanted_y_ = y; }

    gfx::D3D9Device* device_ = nullptr;
    gfx::Presenter* presenter_ = nullptr;
    std::unique_ptr<pirates::d3d9::PictureRenderer> renderer_;
    Between between_;
    // The last step's picture.
    pirates::d3d9::ImageView step_color_;
    std::shared_ptr<pirates::d3d9::Image> step_depth_;
    std::optional<pirates::d3d9::PictureView> sides_;  // black beside that
    bool blurred_sides_ = false;                       // ... or the page itself, blurred
    // The texture the game drew its picture into again, and where the page is that it shows, if it doesn't fill it.
    pirates::d3d9::ImageView copy_;
    std::optional<View> copy_sides_;
    gfx::Frame beside_;  // the picture start_between began
    std::optional<clock::Clock::time_point> beside_time_;  // when it did, while it is drawn
    float rate_ = 0;
    bool photo_wanted_ = false, step_scene_ = false;  // step_scene_: the last step has one
    ui::GameHooks* hooks_ = nullptr;
    std::filesystem::path folder_;
    GameTextures textures_;
    TextureLevels levels_;
    platform::Settings::TextureEnlarging enlarging_ = platform::Settings::TextureEnlarging::Off;
    float finer_ = 0;
    bool hide_2d_ = false, scene_seen_ = false;  // scene_seen_: in the picture drawn now
    uint32_t width_ = 0, height_ = 0;
    uint32_t wanted_x_ = 1, wanted_y_ = 1, refused_x_ = 0, refused_y_ = 0, anisotropy_ = 1;
    // The 3D scene of this frame, for FSR 3.
    bool fsr3_ = false, scene_open_ = false, scene_over_ = false, scene_expected_ = false;
    uint32_t scene_draws_ = 0;
    struct SceneCamera {
        scene_motion::Mat clip{};
        uint32_t draws = 0;
        pirates::d3d9::Matrix projection{};
    };
    std::vector<SceneCamera> scene_cameras_;
    ObjectMotion motion_;
    pirates::d3d9::CornerShade corners_;
    pirates::d3d9::SceneGlow light_;
    pirates::d3d9::FilmEnlarger enlarger_;
    platform::Settings::Films films_ = platform::Settings::Films::Original;
    bool fine_ = false;  // finer colours asked for
    float shade_ = 0, glow_ = 0;  // 0: none
    uint32_t scene_width_ = 0, scene_height_ = 0;  // as it is drawn
    clock::Clock::time_point scene_time_{};
    pirates::d3d9::Targets scene_targets_;
    std::optional<scene_motion::Mat> clip_, screen_before_;
};

GamePicture& game_picture();

}  // namespace qilin::host
