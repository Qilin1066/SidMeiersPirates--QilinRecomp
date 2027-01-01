// Pictures between two steps of the game (docs/timing.md, "Between two steps").
//
// Some of the game's loops move by steps of about 32 ms whatever the display can show. While one runs, what the game
// draws is kept and not drawn: a step's draws with the numbers they were given. The step before and the last one then
// make any number of pictures, each draw with the numbers between its own in both. The game knows nothing of it: its
// work, its random numbers and its time are the same with and without.
//
// A draw of one step is the same thing's as one of the other's by the engine's own object it is made for. What has no
// partner (it has just come into view), and what has jumped, stands where the last step has it, seen by the camera
// between. What is drawn in the 2D and is rebuilt with other characters isn't mixed.
//
//   Between between;
//   between.start(renderer);              // what the front end draws with, over the picture's renderer
//   between.keep(true);                   // from the next draw on
//   ... between.next(facts); front end: between.draw(...) ...
//   between.end_step();                   // the two last steps are there
//   between.replay(0.25f, before_each);   // drawn
//
// All of it is called on the thread that draws. A picture may be made beside it, while it goes on with the next step:
//   between.start_replay(0.25f);          // on a thread of its own, which has the renderer until
//   if (!between.replaying()) ...         // it is there, or something that needs the renderer has waited for it
//   if (between.end_replay()) ...         // drawn, and what it was drawn into hasn't been drawn into since
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include "aside.hpp"
#include "aspect.hpp"
#include "body_way.hpp"
#include "d3d9_picture_renderer.hpp"
#include "d3d9_programs.hpp"
#include "draw_copy.hpp"
#include "photo.hpp"
#include "scene_motion.hpp"
#include "turning.hpp"

namespace qilin::host {

class Between final : public pirates::d3d9::Renderer {
public:
    // What is known of a draw beyond its call.
    struct Facts {
        pirates::d3d9::Matrix view{}, projection{}, world{};
        DrawingCamera::Kind kind = DrawingCamera::Kind::None;
        bool pretransformed = false, vertex_shader = false;
        bool picture = false;     // it goes to the picture, and not to a texture
        bool particles = false;   // its vertices are quads that come and go
        uint32_t object = 0;      // the engine's object, 0: not known
        uint8_t made_coords = 0;  // the texture coordinate sets made of what the camera sees, a bit each
        bool between = false;     // a replay's: its world is another's in the step before, and it stands between both
        pirates::d3d9::DrawPlan plan;
    };
    // Called before each draw of a replay: its facts, and what a point of the world is in the picture (the scene's).
    using BeforeDraw = std::function<void(const Facts&, const pirates::d3d9::DrawCall&, const scene_motion::Mat& clip)>;

    Between();
    void start(pirates::d3d9::PictureRenderer& inner) { stop(), inner_ = &inner; }
    void stop();

    // Draws are kept from now on, or go through as they come. What was kept is forgotten when it ends.
    void keep(bool on);
    bool keeping() const { return keeping_; }
    void next(const Facts& facts) { facts_ = facts; }
    Facts& next() { return facts_ = {}; }  // to be filled in
    void set_part_view(const pirates::d3d9::PictureView& view);
    // Called after each draw that was kept: a picture of the steps before may be made there.
    void set_kept(std::function<void()> kept) { kept_call_ = std::move(kept); }
    // Called before each draw, as it is drawn.
    void set_before_draw(BeforeDraw before) { before_ = std::move(before); }
    // Called before each clear, as it is done: where, and D3DCLEAR's flags.
    using BeforeClear = std::function<void(const pirates::d3d9::Targets&, std::span<const pirates::d3d9::Rect>, uint32_t flags)>;
    void set_before_clear(BeforeClear before) { before_clear_ = std::move(before); }

    // The step is over. False: it was drawn after all, as something had to be read of it, and nothing is kept.
    bool end_step();
    // There are two steps in a row to draw between.
    bool ready() const { return steps_ == 2; }
    bool cut() const { return cut_; }
    // The picture `at` of the way from the step before to the last one; 1: the last step as it was drawn.
    uint32_t replay(float at);
    // `then`: after it, on the same thread.
    void start_replay(float at, std::function<void()> then = {});
    bool replaying() const { return aside_.busy(); }
    bool end_replay();  // (throws here what was thrown there)
    // The last step seen by the photo mode's camera, as it was drawn but for that (photo.hpp); drawn by replay(1).
    void set_photo(const std::optional<ui::PhotoSight>& sight);
    struct Seen {
        uint32_t turned = 0, stuck = 0;  // the scene's draws that go with the photo's camera, and those nobody knows how to
    };
    const Seen& photo_seen() const { return photo_seen_; }
    double replay_ms() const { return replay_ms_; }  // what the last one that start_replay began took
    // Nothing is being drawn beside this thread any more. Whatever uses the renderer without this class calls it first.
    void wait() const;

    struct Counts {
        uint64_t steps = 0, draws = 0, matched = 0, moved = 0, jumped = 0, alone = 0, vertices = 0, settled = 0, cuts = 0;
    };
    const Counts& counts() const { return counts_; }

    // ---- The front end's
    bool supports_image(const pirates::d3d9::ImageDesc& d) const override { return idle()->supports_image(d); }
    std::shared_ptr<pirates::d3d9::Image> create_image(const pirates::d3d9::ImageDesc& d) override { return idle()->create_image(d); }
    uint32_t write_image(const pirates::d3d9::ImageView& to, const pirates::d3d9::ImageRegion& region, std::span<const std::byte> bytes,
                         uint32_t row_pitch, uint32_t slice_pitch) override;
    uint32_t read_image(const pirates::d3d9::ImageView& from, std::span<std::byte> bytes) override;
    uint32_t copy_image(const pirates::d3d9::ImageView& from, const pirates::d3d9::Rect& from_rect, const pirates::d3d9::ImageView& to,
                        const pirates::d3d9::Rect& to_rect, pirates::d3d9::CopyFilter filter) override;
    uint32_t clear(const pirates::d3d9::Targets& targets, std::span<const pirates::d3d9::Rect> rects, uint32_t flags, uint32_t argb, float z,
                   uint32_t stencil) override;
    uint32_t draw(const pirates::d3d9::DrawCall& call) override;
    void forget_buffer(uint64_t identity) noexcept override;
    void flush() override { idle()->flush(); }
    uint64_t mark() override { return idle()->mark(); }
    bool reached(uint64_t point) override { return idle()->reached(point); }
    uint64_t begin_occlusion() override;
    void end_occlusion(uint64_t query) override { idle()->end_occlusion(query); }
    std::optional<uint64_t> occlusion(uint64_t query) override { return idle()->occlusion(query); }
    void forget_occlusion(uint64_t query) noexcept override { idle()->forget_occlusion(query); }
    std::vector<std::byte> save_pipelines() const override { return idle()->save_pipelines(); }
    void prepare_pipelines(std::span<const std::byte> saved, const std::function<pirates::d3d9::ProgramRef(uint64_t)>& find) override {
        idle()->prepare_pipelines(saved, find);
    }

private:
    enum class Mix : uint8_t {
        Alone,   // no partner: its own numbers, with the camera between
        Still,   // the same numbers in both steps
        Moves,   // numbers between
    };
    enum class Vertices : uint8_t {
        Own,
        Between,  // each corner between its two places
        Quads,    // particles
        Body,     // the same in the world, whose matrix the game changes too: a body bent by its bones
    };
    struct Op {
        bool is_clear = false;
        Facts facts;
        pirates::d3d9::DrawCall call;
        uint32_t low = 0, count = 0;  // the vertices it reads, from where its streams begin (copied)
        bool copied = false, lost_before = false;  // (the second: what the step before drew is written over)
        uint64_t source = 0;                      // the buffer its corners were copied from
        uint32_t streams = 0, textures = 0;  // those of the call that are set, a bit each
        int32_t partner = -1;
        Mix mix = Mix::Alone;
        Vertices vertices = Vertices::Own;
        bool pixel_moves = false;     // the pixel program's numbers are others in the step before
        int32_t camera = -1;          // in the step's
        // What turns on the way from the partner's place to this one, found for the first picture: the matrices in
        // the constants, in order, and the object itself, if that has a way of its own.
        bool ways_found = false;
        turning::Way *ways = nullptr, *own_way = nullptr;
        const body_way::Fit* fit = nullptr;  // a body's, in the store
        // A clear's.
        pirates::d3d9::PictureView part_view;
        std::vector<pirates::d3d9::Rect> rects;
        uint32_t flags = 0, argb = 0, stencil = 0;
        float z = 1;

        // The call but for what it doesn't read: the arrays are the larger part of one. Of the draw that was here
        // before, mostly the same one some steps ago, each pointer that is the same stays: counting costs.
        void take(const pirates::d3d9::DrawCall& from);
        void let_go();
    };
    // The views and lenses of a step, each with its partner's in the step before.
    struct Camera {
        const pirates::d3d9::Image* target = nullptr;
        DrawingCamera::Kind kind = DrawingCamera::Kind::None;
        uint32_t ordinal = 0;
        pirates::d3d9::Matrix view{}, projection{}, view_before{}, projection_before{};
        bool partner = false, moves = false;
        scene_motion::Mat both{};  // view and projection
        scene_motion::Mat clip{}, clip_before{};
        scene_motion::Mat to_before{};  // clip places of this step's to the step's before, by the camera alone
        scene_motion::Mat back{}, back_before{};  // out of the picture into the world, in both
        bool invertible = false;
    };
    struct Step {
        std::deque<Op> ops;  // (kept between steps, for its memory)
        size_t count = 0;
        size_t held = 0;     // ops that hold on to something, from the first; no fewer than count
        std::vector<uint64_t> keys;  // for each op: what pair finds its partner by
        struct Reader {
            uint64_t buffer;
            uint32_t op;
        };
        std::vector<Reader> readers;  // of buffers that stay where they are
        draw_copy::Store store;
        std::vector<Camera> cameras;
        bool drawn = false;  // a replay has been over it
        Op& add();
        void clear();    // for another step
        void trim();     // it is whole: what only steps before it had is let go of
        void let_go();   // of all
    };
    Step& filling() { return kept_[current_]; }
    Step& last() { return kept_[(current_ + 2) % 3]; }
    Step& before_last() { return kept_[(current_ + 1) % 3]; }
    pirates::d3d9::PictureRenderer* idle() const { return wait(), inner_; }
    void settle();
    void finish_textures();
    void forget_steps();
    int32_t camera_of(Step& step, const Facts& facts, const pirates::d3d9::DrawCall& call);
    static std::array<double, 3> middle_of(const Op& op);
    void even(Op& op, Step& now, Op& before, Step& old);
    void pair();
    void compare(Op& op, const Op& old, const Camera* camera, Step& step);
    static uint64_t key_of(const Op& op);
    void learn_clip(const Op& op, const Op& old, const Camera& camera);
    Vertices compare_vertices(const Op& op, const Op& old);
    enum class Body : uint8_t { None, Moves, Stands };
    Body compare_body(Op& op, const Op& old, const Camera* camera, Step& step);
    void mix_body(const Op& op, const Op& old, float at);
    void find_ways(Op& op, const Op& old, const Camera* camera, Step& step);
    void mix_constants(Op& op, const Op* old, const Camera* camera, Step& step, float at);
    void mix_vertices(const Op& op, const Op& old, float at);
    uint32_t replay_now(float at);
    uint32_t run(Step& step, float at, bool textures_only = false);
    void detach(Op& op, Step& step);
    void begin_photo(const Step& step);
    void find_clip(const Op& op, const Camera& camera);
    bool turn_photo(Op& op, int32_t camera);

    pirates::d3d9::PictureRenderer* inner_ = nullptr;
    std::function<void()> kept_call_;
    std::array<Step, 3> kept_;  // one being filled, the last, the one before
    uint32_t current_ = 0;
    int steps_ = 0;             // in a row that are there, up to two
    uint64_t step_ = 1;
    bool keeping_ = false, settled_ = false, cut_ = false;
    Facts facts_;
    pirates::d3d9::PictureView part_view_;
    BeforeDraw before_;
    BeforeClear before_clear_;
    draw_copy::Buffers buffers_;
    // Where a vertex program keeps the matrix to the picture, by its identity: its first register, -1 for none known.
    struct Clip {
        int32_t at = -1;
        uint32_t tries = 0;
    };
    std::unordered_map<uint64_t, Clip> clip_registers_;
    std::vector<std::byte> vertex_constants_, pixel_constants_;
    // For each camera of the step a picture is drawn of, what its draws share: worked out for the first.
    struct Sight {
        bool seen = false, looks = false;
        int32_t old = -1;                // looks: from that camera of the step before, or kPartner
        scene_motion::Mat clip{};        // seen
        scene_motion::Mat view{}, lens{}, both{};
    };
    static constexpr int32_t kPartner = -2;
    const scene_motion::Mat& clip_at(const Camera& camera, int32_t index, float at);
    const Sight& sight(const Op& op, const Op* old, const Camera& camera, float at);
    std::vector<Sight> sights_;
    Sight other_sight_;
    // pair's: the draws of the step before by their keys, each key's in order.
    struct Place {
        uint64_t key = 0, round = 0;     // (of another round: free)
        int32_t first = -1, last = -1;
    };
    std::vector<Place> places_;
    std::vector<int32_t> following_;
    uint64_t round_ = 0;
    std::vector<std::byte> mixed_;
    Counts counts_;
    // The photo's camera for each of the step's.
    struct PhotoCamera {
        bool scene = false;
        photo::Change change;
        scene_motion::Mat view{}, lens{}, both{}, clip{};
        scene_motion::Mat carry{}, carry_back{};  // from the picture to the photo, row vectors, and back
        pirates::d3d9::Matrix projection{};
    };
    std::optional<ui::PhotoSight> photo_;
    std::vector<PhotoCamera> photo_cameras_;
    std::vector<const pirates::d3d9::Image*> photo_views_;  // what of the world was drawn for the water to mirror; only compared
    Seen photo_seen_;
    // What start_replay began. Buffers that go meanwhile are told to the renderer after it.
    bool begun_ = false, spoilt_ = false;
    std::exception_ptr error_;
    double replay_ms_ = 0;
    mutable std::vector<uint64_t> forgotten_;
    mutable Aside aside_;  // (the last: its thread has ended before the rest goes)
};

}  // namespace qilin::host
