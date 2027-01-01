#include "game_picture.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <thread>
#include <utility>

#include "d3d9_one_thread.hpp"
#include "d3d9_state.hpp"
#include "film_bars.hpp"
#include "game_addresses.hpp"
#include "host.hpp"
#include "log.hpp"

namespace qilin::host {

namespace d3d9 = pirates::d3d9;

namespace {

constexpr uint32_t kFloat3 = 2, kFloat4 = 3;     // D3DDECLTYPE
constexpr uint32_t kMostVertices = 6000;         // past that a draw is no part of a HUD
constexpr uint32_t kPainted = 64;                // nor a painted backdrop past that
constexpr uint32_t kFilmWrites = 8;              // a texture written so often is a film's
constexpr uint32_t kPlain = 8;                   // a texture this small is a colour
constexpr uint32_t kClearTarget = 1, kClearDepth = 2;  // D3DCLEAR_TARGET and _ZBUFFER
constexpr uint32_t kLargest = 16384;             // an image's side

float float_at(std::span<const std::byte> bytes, size_t at) {
    float v;
    std::memcpy(&v, bytes.data() + at, sizeof v);
    return v;
}

d3d9::PictureView view_of(const View& v) { return {v.x, v.y, v.width, v.height}; }

// Whether a piece of the 2D shows its texture, or a part of it, and doesn't repeat it.
bool shown_once(const d3d9::DrawCall& call) {
    constexpr uint8_t kFloat2 = 1, kTexture0 = 7;
    const auto element = std::ranges::find(call.elements, kTexture0, &d3d9::VertexElement::location);
    if (element == call.elements.end() || element->type != kFloat2 || call.vertex_count > 6) return false;
    const d3d9::VertexStream& stream = call.streams[element->stream];
    for (uint32_t k = 0; k < call.vertex_count; ++k) {
        int64_t index = int64_t(call.first) + k;
        if (!call.indices.empty()) {
            const size_t size = call.indices_32 ? 4 : 2, from = size_t(index) * size;
            if (from + size > call.indices.size()) return false;
            uint32_t i = 0;
            std::memcpy(&i, call.indices.data() + from, size);
            index = int64_t(i) + call.base_vertex;
        }
        const int64_t at = index * stream.stride + element->offset;
        if (at < 0 || uint64_t(at) + 8 > stream.bytes.size()) return false;
        for (const size_t part : {size_t(at), size_t(at) + 4})
            if (const float t = float_at(stream.bytes, part); !(t >= 0 && t <= 1)) return false;
    }
    return true;
}

bool spans(float from, float to) { return from <= 0.004f && to >= 0.996f; }
bool covers(const Box& b) { return spans(b.left, b.right) && spans(b.top, b.bottom); }

// A picture the world's camera sees, as large as the original's view and no larger: a town's, behind its page. `box` is
// in the widened picture.
bool painted(const std::optional<Box>& box) {
    if (!box) return false;
    const auto fits = [](float from, float to, float more) {
        const float side = 0.5f * (more - 1), first = (from - 0.5f) * more + 0.5f, last = (to - 0.5f) * more + 0.5f;
        return spans(first, last) && (more <= 1 || (first > -0.9f * side && last < 1 + 0.9f * side));
    };
    return fits(box->left, box->right, game_view().across()) && fits(box->top, box->bottom, game_view().along());
}

// The engine's object a draw is for: among the arguments of its functions that led to Direct3D.
uint32_t drawn_object(bool* particles) {
    const rt::Context* const c = current_context();
    if (!c) return 0;
    for (uint32_t k = 0; k < 0x100; k += 4) {
        const uint32_t at = ld32(*c, c->esp + k);
        if (at < 0x10000 || at >= kUserHi - 4 || at & 3) continue;
        // (Nothing that isn't memory is read.)
        if (!vm().committed(at)) continue;
        const uint32_t type = ld32(*c, at);
        if (type == game::at::kTriShape || type == game::at::kTriStrips) return at;
        if (type == game::at::kParticles) return *particles = true, at;
    }
    return 0;
}

}  // namespace

GamePicture& game_picture() {
    static auto* const picture = new GamePicture;  // never destroyed: the process ends with the game
    return *picture;
}

void GamePicture::connect(ui::GameHooks& hooks) {
    hooks_ = &hooks;
    if (width_) hooks.width = width_, hooks.height = height_;
    hooks.aspect = [](float aspect) { game_view().set_shape(aspect); };
    hooks.resolution = [this](uint32_t x, uint32_t y) { set_scale(x, y); };
    hooks.hud = [](platform::Settings::Hud hud) {
        using Hud = platform::Settings::Hud;
        using Side = HudOptions::Side;
        game_view().set_hud(hud == Hud::Edges ? Side::Edges : hud == Hud::Middle ? Side::Middle : Side::Stretched);
    };
    hooks.hud_placement = [](bool custom, uint32_t x, uint32_t y) { game_view().set_insets(custom, float(x) / 100, float(y) / 100); };
    hooks.beside_pages = [this](platform::Settings::BesidePages beside) {
        between_.wait();
        blurred_sides_ = beside == platform::Settings::BesidePages::Blurred;
    };
    hooks.open_view = [](uint32_t percent) { game_view().set_open_view(float(percent) / 100); };
    hooks.hud_size = [](uint32_t percent) { game_view().set_hud_size(float(percent) / 100); };
    hooks.hud_clear = [](float left, float top, float right, float bottom) { game_view().set_clear({left, top, right, bottom}); };
    // (The shell waits for a frame's time; here it is what the game's clock counts.)
    hooks.frame_rate = [this, wait = std::move(hooks.frame_rate)](float rate) {
        game_view().set_even_clock(rate != 0);
        rate_ = rate;
        if (wait) wait(rate);
    };
    hooks.anisotropy = [this](uint32_t most) { anisotropy_ = most; };
    hooks.texture_filter = [this](bool levels, float finer, platform::Settings::TextureEnlarging enlarging) {
        between_.wait();
        levels_.use(levels), finer_ = finer, enlarging_ = enlarging;
    };
    hooks.hide_2d = [this](bool hide) { hide_2d_ = hide; };
    // (The presenter has the setting itself: Picture::fsr3.)
    hooks.scene = [this](platform::Settings::Fsr3 fsr3) {
        between_.wait();
        fsr3_ = fsr3 != platform::Settings::Fsr3::Off;
        keep_depth();
    };
    hooks.scene_effects = [this](float shade, float glow) {
        between_.wait();
        shade_ = shade, glow_ = glow;
        if (shade <= 0) corners_.clear();
        if (glow <= 0) light_.clear();
        keep_depth();
    };
    hooks.fine_colours = [this](bool fine) { fine_ = fine; };
    hooks.films = [this](platform::Settings::Films films) {
        between_.wait();
        if (films == films_) return;
        films_ = films;
        if (films == platform::Settings::Films::Original) enlarger_.clear();
        if (renderer_) enlarge_films();
    };
    hooks.textures = [this](bool use, bool save) { between_.wait(), textures_.configure(folder_, use, save); };
    hooks.spare_memory = [this] { between_.wait(), textures_.spare_memory(); };
    hooks.reload_textures = [this] { between_.wait(), textures_.reload(); };
}

d3d9::Renderer& GamePicture::start(gfx::D3D9Device& device, gfx::Presenter& presenter) {
    device_ = &device, presenter_ = &presenter;
    keep_depth();
    renderer_ = std::make_unique<d3d9::PictureRenderer>(device.renderer());
    if (width_) renderer_->set_picture(width_, height_);
    renderer_->set_anisotropy(anisotropy_);
    renderer_->set_copies([] { return game_view().copying(); });
    // (The game stretches a film over its picture without a draw.)
    renderer_->set_films([](const d3d9::Image& film) {
        if (game_view().widen() == 1) return d3d9::PictureView{};
        const auto view = game_view().layout().place(Box{0, 0, 1, 1}, barred(film) ? Piece::BarredFilm : Piece::Film);
        return view ? view_of(*view) : d3d9::PictureView{};
    });
    enlarge_films();
    renderer_->set_frozen([this](const d3d9::ImageView& image) {
        if (!game_view().freezing() || copy_.image != image.image) return 0.0f;
        finish_copy();
        return game_view().widen();
    });
    textures_.update(*renderer_);
    levels_.update(*renderer_);
    refused_x_ = refused_y_ = 0;
    renderer_->set_tap(&motion_);
    between_.start(*renderer_);
    d3d9::one_thread::wait_for_loan = [] { game_picture().wait(); };
    between_.set_before_draw([this](const Between::Facts& facts, const d3d9::DrawCall& call, const scene_motion::Mat& clip) {
        scene_draw(facts, call, clip);
    });
    between_.set_before_clear([this](const d3d9::Targets& targets, std::span<const d3d9::Rect> rects, uint32_t flags) {
        before_clear(targets, rects, flags);
    });
    return between_;
}

void GamePicture::stop() {
    between_.wait();
    beside_ = {}, beside_time_.reset();
    scene_targets_ = {};
    motion_.clear();
    between_.stop();
    step_color_ = {}, step_depth_.reset(), sides_.reset();
    copy_ = {}, copy_sides_.reset();
    levels_.stop();
    corners_.clear(), light_.clear(), enlarger_.clear();
    renderer_.reset();
    scene_open_ = scene_over_ = scene_expected_ = false;
    scene_draws_ = 0, scene_cameras_.clear();
    clip_.reset(), screen_before_.reset();
    device_ = nullptr, presenter_ = nullptr;
}

void GamePicture::picture_size(uint32_t width, uint32_t height) {
    between_.wait();
    width_ = width, height_ = height;
    scene_targets_ = {};
    clip_.reset(), screen_before_.reset();
    motion_.clear();
    between_.keep(false);
    step_color_ = {}, step_depth_.reset(), sides_.reset();
    copy_ = {}, copy_sides_.reset();
    renderer_->release_call();
    renderer_->set_picture(width, height);
    if (hooks_) hooks_->width = width, hooks_->height = height;
}

// The part of the game's plane a draw covers, from its vertices; its viewport for a camera of another shape.
std::optional<Box> GamePicture::bounds(const d3d9::DrawCall& call, const d3d9::DrawFacts& facts, uint32_t width, uint32_t height) const {
    const float w = float(width), h = float(height);
    const auto& v = call.viewport;
    const Box port{float(v.x) / w, float(v.y) / h, float(v.x + v.width) / w, float(v.y + v.height) / h};
    const bool whole = covers(port);
    if (!facts.pretransformed && (facts.vertex_shader || (!whole && game_view().camera().kind != DrawingCamera::Kind::Plane)))
        return whole ? std::nullopt : std::optional(port);
    const auto element = std::ranges::find_if(call.elements, [](const d3d9::VertexElement& e) { return e.location == 0; });
    if (element == call.elements.end() || (element->type != kFloat3 && element->type != kFloat4) || call.vertex_count > kMostVertices) return std::nullopt;
    const d3d9::VertexStream& stream = call.streams[element->stream];
    std::array<float, 16> m{};  // rows, for row vectors
    if (!facts.pretransformed) {
        std::array<float, 16> wv{};
        for (size_t r = 0; r < 4; ++r)
            for (size_t c = 0; c < 4; ++c)
                for (size_t k = 0; k < 4; ++k) wv[r * 4 + c] += facts.world[r * 4 + k] * facts.view[k * 4 + c];
        for (size_t r = 0; r < 4; ++r)
            for (size_t c = 0; c < 4; ++c)
                for (size_t k = 0; k < 4; ++k) m[r * 4 + c] += wv[r * 4 + k] * facts.projection[k * 4 + c];
    }
    Box box{INFINITY, INFINITY, -INFINITY, -INFINITY};
    const size_t index_size = call.indices_32 ? 4 : 2;
    for (uint32_t k = 0; k < call.vertex_count; ++k) {
        int64_t index = int64_t(call.first) + k;
        if (!call.indices.empty()) {
            const size_t at = size_t(index) * index_size;
            if (at + index_size > call.indices.size()) return std::nullopt;
            uint32_t i = 0;
            std::memcpy(&i, call.indices.data() + at, index_size);
            index = int64_t(i) + call.base_vertex;
        }
        const int64_t at = index * stream.stride + element->offset;
        if (at < 0 || uint64_t(at) + 12 > stream.bytes.size()) return std::nullopt;
        const float x = float_at(stream.bytes, size_t(at)), y = float_at(stream.bytes, size_t(at) + 4), z = float_at(stream.bytes, size_t(at) + 8);
        float px = x / w, py = y / h;
        if (!facts.pretransformed) {
            const float cw = x * m[3] + y * m[7] + z * m[11] + m[15];
            if (!(cw > 1e-6f)) return std::nullopt;
            const float cx = (x * m[0] + y * m[4] + z * m[8] + m[12]) / cw, cy = (x * m[1] + y * m[5] + z * m[9] + m[13]) / cw;
            px = port.left + (0.5f + 0.5f * cx) * port.width(), py = port.top + (0.5f - 0.5f * cy) * port.height();
        }
        box = {std::min(box.left, px), std::min(box.top, py), std::max(box.right, px), std::max(box.bottom, py)};
    }
    if (!std::isfinite(box.left + box.top + box.right + box.bottom)) return std::nullopt;
    return box;
}

Piece GamePicture::piece(const d3d9::DrawCall& call, const std::optional<Box>& box) const {
    if (!box) return Piece::Part;
    bool film = false, bars = false, colour = true, scene = false;  // scene: or a picture of it, of this one's shape
    const uint32_t sampled = call.pixel_program ? call.pixel_program->sampler_mask : 0;
    for (uint32_t k = 0; k < d3d9::pixel_samplers; ++k) {
        if (!(sampled >> k & 1) || !call.textures[k]) continue;
        const auto& d = call.textures[k]->description();
        if (d3d9::PictureRenderer::writes(call.textures[k]) > kFilmWrites) film = true, bars = barred(call, *call.textures[k]);
        scene |= d.render_target || d3d9::PictureRenderer::frozen(call.textures[k]) == game_view().widen();
        colour &= d.width <= kPlain && d.height <= kPlain;
    }
    if (film && box->width() >= 0.5f) return bars ? Piece::BarredFilm : Piece::Film;
    // (A black bar over a scene, too, goes from side to side.)
    const bool across = box->left <= 0.004f && box->right >= 0.996f;
    return (across && colour) || (covers(*box) && scene) ? Piece::Cover : Piece::Part;
}

void GamePicture::scene_draw(const Between::Facts& facts, const d3d9::DrawCall& call, const scene_motion::Mat& clip) {
    if (!watches_scene()) return;
    const auto kind = facts.kind;
    if (fsr3_ && !scene_open_ && !scene_over_ && scene_expected_) open_scene();
    if (kind == DrawingCamera::Kind::Scene) {
        ++scene_draws_;
        // (A sky has a camera of its own, which doesn't move: the scene's is the one most is drawn with.)
        auto seen = std::ranges::find(scene_cameras_, clip, &SceneCamera::clip);
        if (seen == scene_cameras_.end()) seen = scene_cameras_.insert(seen, {clip, 0, facts.projection});
        ++seen->draws;
        if (call.targets.depth) scene_targets_ = call.targets;
        if (scene_open_) motion_.next({facts.object, facts.particles, facts.between, !facts.vertex_shader, facts.world, clip});
    } else if (kind == DrawingCamera::Kind::Plane && !scene_over_ && scene_draws_) {
        end_scene();
    }
}

// The game empties the depth under its 2D before it draws any of that: FSR 3 needs it as the scene left it.
void GamePicture::before_clear(const d3d9::Targets& targets, std::span<const d3d9::Rect> rects, uint32_t flags) {
    if (!watches_scene() || scene_over_ || !scene_draws_ || !(flags & kClearDepth) || targets.depth.image != scene_targets_.depth.image) return;
    const bool whole = std::ranges::any_of(rects, [&](const d3d9::Rect& r) {
        return r.left <= 0 && r.top <= 0 && r.right >= int32_t(width_) && r.bottom >= int32_t(height_);
    });
    if (whole) end_scene();
}

// What a copy of the picture shows beside a page is as in the picture.
void GamePicture::finish_copy() {
    const d3d9::ImageView copy = std::exchange(copy_, {});
    const auto sides = std::exchange(copy_sides_, {});
    if (!copy.image || !sides) return;
    if (!between_.keeping()) return renderer_->copy_sides(copy.image, view_of(*sides), blurred_sides_);
    const auto& size = copy.image->description();
    const auto at = [](float part, uint32_t whole) { return int32_t(std::lround(part * float(whole))); };
    const int32_t w = int32_t(size.width), h = int32_t(size.height);
    const bool tall = sides->height < 1;
    const std::array rects{tall ? d3d9::Rect{0, 0, w, at(sides->y, size.height)} : d3d9::Rect{0, 0, at(sides->x, size.width), h},
                           tall ? d3d9::Rect{0, at(sides->y + sides->height, size.height), w, h}
                                : d3d9::Rect{at(sides->x + sides->width, size.width), 0, w, h}};
    d3d9::Targets targets;
    targets.color[0] = copy;
    (void)between_.clear(targets, rects, kClearTarget, 0xFF000000u, 1, 0);
}

void GamePicture::before_draw(const d3d9::DrawCall& call, const d3d9::DrawFacts& facts) {
    GameView& game = game_view();
    const bool kept = between_.keeping(), picture = renderer_->draws_picture(call);
    const bool copy = !picture && game.copying() && call.targets.color[0].image;
    if (copy_.image && (!copy || copy_.image != call.targets.color[0].image)) finish_copy();
    if (copy) game.layout().begin_copy();
    else if (picture) game.layout().end_copy();
    if (!picture && !copy && !kept) return;
    const auto kind = facts.pretransformed ? DrawingCamera::Kind::Other : game.camera().kind;
    Between::Facts& more = between_.next();
    if (kept || (watches_scene() && kind == DrawingCamera::Kind::Scene)) {
        more.view = facts.view, more.projection = facts.projection, more.world = facts.world;
        more.kind = kind, more.picture = picture;
        more.pretransformed = facts.pretransformed, more.vertex_shader = facts.vertex_shader;
        more.object = drawn_object(&more.particles);
        more.made_coords = facts.made_coords;
    }
    if (!picture && !copy) return;
    const bool scene = kind == DrawingCamera::Kind::Scene;
    if (picture && !kept && watches_scene()) more.kind = kind, scene_draw(more, call, scene_motion::clip_matrix(facts.view, facts.projection));
    if (scene) game.layout().world();
    const auto& drawn = picture ? d3d9::ImageDesc{.width = width_, .height = height_} : call.targets.color[0].image->description();
    if (scene && game.widen() != 1 && call.vertex_count <= kPainted && call.textures[0] && painted(bounds(call, facts, drawn.width, drawn.height)))
        game.layout().painted();
    d3d9::DrawPlan plan;
    plan.refine = scene;
    plan.exact = facts.pretransformed;
    using Enlarging = platform::Settings::TextureEnlarging;
    plan.enlarge = enlarging_ == Enlarging::All || (enlarging_ == Enlarging::Flat && !scene);
    if (picture && scene) scene_seen_ = true;
    const HudOptions& hud = game.layout().options();
    const bool moved = game.widen() != 1 || !hud.plain();
    if (!scene && (moved || renderer_->scale_x() * renderer_->scale_y() > 1)) {
        const auto box = bounds(call, facts, drawn.width, drawn.height);
        const auto view = moved ? game.layout().place(box, piece(call, box)) : View{};
        plan.skip = !view;
        if (view) plan.view = view_of(*view);
        plan.spills = moved;
        // (What is as wide as the plane or wider has nothing there to show.)
        if (box && moved && (box->left < 0 || box->right > 1) && (box->width() < 0.9f || game.layout().over_map())) plan.slide = 0.5f - 0.5f * (box->left + box->right);
        if (box && game.widen() < 1 && moved && (box->top < 0 || box->bottom > 1) && box->height() < 0.9f) plan.drop = 0.5f - 0.5f * (box->top + box->bottom);
        if (box) plan.fills_x = spans(box->left, box->right), plan.fills_y = spans(box->top, box->bottom);
        plan.edged = (plan.fills_x || plan.fills_y) && shown_once(call);
        const auto& v = call.viewport;
        if (view && picture && (v.width < width_ || v.height < height_)) between_.set_part_view(plan.view);
    }
    if (copy) {
        copy_ = call.targets.color[0];
        copy_sides_ = game.layout().sides() ? std::optional(game.layout().kept()) : std::nullopt;
    }
    if (hide_2d_ && picture && !scene && scene_seen_) plan.skip = true;
    if (!kept) return renderer_->plan(plan);
    more.plan = plan;
}

void GamePicture::open_scene() {
    const auto asked = presenter_->scene();
    if (!asked.active || !asked.width || !asked.height) return;
    renderer_->set_scene(d3d9::SceneTarget{asked.width, asked.height, asked.jitter_x, asked.jitter_y, asked.lod_bias});
    scene_open_ = true;
    scene_width_ = asked.width, scene_height_ = asked.height;
}

void GamePicture::add_effects() {
    const auto most = std::ranges::max_element(scene_cameras_, {}, &SceneCamera::draws);
    if ((shade_ <= 0 && glow_ <= 0) || most == scene_cameras_.end() || !scene_targets_.color[0].image) return;
    d3d9::Targets inner;
    inner.color[0] = d3d9::PictureRenderer::inner(scene_targets_.color[0]), inner.depth = d3d9::PictureRenderer::inner(scene_targets_.depth);
    const uint32_t width = scene_open_ ? scene_width_ : width_ * renderer_->scale_x(), height = scene_open_ ? scene_height_ : height_ * renderer_->scale_y();
    if (shade_ > 0) (void)corners_.draw(device_->renderer(), inner, width, height, most->projection, 16, shade_);
    if (glow_ > 0) (void)light_.draw(device_->renderer(), inner.color[0], width, height, glow_);
}

void GamePicture::end_scene() {
    add_effects();
    if (!fsr3_) {
        scene_over_ = true;
        scene_cameras_.clear();
        return;
    }
    const bool drawn_small = scene_open_;
    scene_open_ = false, scene_over_ = true;
    renderer_->set_scene(std::nullopt);
    gfx::Presenter::SceneEnd end;
    const double w = width_, h = height_;
    const auto most = std::ranges::max_element(scene_cameras_, {}, &SceneCamera::draws);
    clip_.reset();
    if (most != scene_cameras_.end()) clip_ = most->clip;
    scene_cameras_.clear();
    if (clip_) {
        const auto screen = scene_motion::screen_matrix(*clip_, w, h);
        scene_motion::Camera camera;
        if (screen_before_) camera = scene_motion::find_camera(*screen_before_, screen, *clip_, w, h);
        else scene_motion::lens(*clip_, &camera), camera.cut = true;
        end.camera = camera.found, end.cut = camera.cut;
        std::copy(camera.reproject.begin(), camera.reproject.end(), end.reproject);
        end.fov_y = camera.fov_y, end.near_plane = camera.near_plane, end.far_plane = camera.far_plane;
        screen_before_ = screen;
    }
    end.between = between_.keeping();
    const auto time = beside_time_.value_or(clock::now());
    if (scene_time_ != clock::Clock::time_point{}) end.elapsed_ms = std::chrono::duration<float, std::milli>(time - scene_time_).count();
    scene_time_ = time;
    ObjectMotion::Images moved;
    if (drawn_small && end.camera && !end.cut) {
        d3d9::Targets inner;
        inner.color[0] = d3d9::PictureRenderer::inner(scene_targets_.color[0]), inner.depth = d3d9::PictureRenderer::inner(scene_targets_.depth);
        if (inner.depth) moved = motion_.draw(device_->renderer(), inner, scene_width_, scene_height_, *clip_);
    }
    const auto frame = device_->finish(d3d9::PictureRenderer::inner(scene_targets_.color[0]),
                                       d3d9::PictureRenderer::inner(scene_targets_.depth.image), renderer_->scale_x(), renderer_->scale_y(), moved.motion, moved.cover);
    if (frame.image) presenter_->end_scene(frame, end);
}

void GamePicture::enlarge_films() {
    using Films = platform::Settings::Films;
    if (films_ == Films::Original) return renderer_->set_film_drawing(nullptr);
    renderer_->set_film_drawing([this](d3d9::Renderer& renderer, const d3d9::ImageView& film, const d3d9::Rect& part,
                                       const d3d9::ImageView& picture, const d3d9::Rect& place) {
        return enlarger_.draw(renderer, film, part, picture, place, films_ == Films::Cleaner);
    });
}

bool GamePicture::scale_settled() const {
    if (width_ && renderer_->fine_colors() != fine_) return false;
    return !width_ || (wanted_x_ == renderer_->scale_x() && wanted_y_ == renderer_->scale_y()) || (wanted_x_ == refused_x_ && wanted_y_ == refused_y_);
}
// The resolution asked for, or the most the card gives of it.
void GamePicture::rescale() {
    if (scale_settled()) return;
    if (!renderer_->set_fine_colors(fine_)) {
        log_error("qilin_run: no video memory for a picture with finer steps of colour\n");
        fine_ = renderer_->fine_colors();
    }
    if (scale_settled()) return;
    const uint32_t asked_x = wanted_x_, asked_y = wanted_y_;
    uint32_t x = std::clamp(asked_x, 1u, std::max(kLargest / width_, 1u)), y = std::clamp(asked_y, 1u, std::max(kLargest / height_, 1u));
    using Why = gfx::Presenter::Refusals::Why;
    Why why = x != asked_x || y != asked_y ? Why::Device : Why::No;
    while (!renderer_->set_scale(x, y)) {
        why = Why::Memory;
        if (x == 1 && y == 1) break;
        if (x >= y && x > 1) --x;
        else --y;
    }
    refused_x_ = why == Why::No ? 0 : asked_x, refused_y_ = why == Why::No ? 0 : asked_y;
    presenter_->refuse_scale(asked_x, asked_y, why);
}

gfx::Frame GamePicture::finish(const d3d9::ImageView& color, const std::shared_ptr<d3d9::Image>& depth) {
    return hand_over(color, depth, false);
}

// (Beside the game's thread the size stays: a setting for it may come at any time.)
gfx::Frame GamePicture::hand_over(const d3d9::ImageView& color, const std::shared_ptr<d3d9::Image>& depth, bool beside) {
    // Also a scene drawn as large as ever: the presenter begins with FSR 3 in the frame after one it was told of.
    if (scene_open_ || (watches_scene() && scene_draws_ && !scene_over_)) end_scene();
    if (sides_) renderer_->black_sides(color.image, *sides_, blurred_sides_);
    if (!beside) rescale();
    const auto behind = d3d9::PictureRenderer::inner(depth);
    // (The depth is FSR 3's alone: without it, it need never leave a tiled card.)
    gfx::Frame frame = device_->finish(d3d9::PictureRenderer::inner(color), fsr3_ ? behind : nullptr, renderer_->scale_x(), renderer_->scale_y(),
                                       {}, {}, fsr3_ ? nullptr : behind);
    if (frame.again) frame.again = [this, again = std::move(frame.again)] {
        if (!d3d9::one_thread::borrowed) between_.wait();
        return again();
    };
    return frame;
}

gfx::Frame GamePicture::finish(const d3d9::FinishedFrame& frame) {
    sides_.reset();
    if (game_view().layout().sides()) sides_ = view_of(game_view().layout().kept());
    return finish(frame.color, frame.depth);
}

void GamePicture::keep_steps(bool keep) {
    if (!renderer_ || keep == between_.keeping()) return;
    between_.keep(keep);
    step_color_ = {}, step_depth_.reset();
}

bool GamePicture::end_step(const d3d9::FinishedFrame& frame) {
    step_scene_ = scene_seen_;
    if (!between_.end_step()) return false;
    step_color_ = frame.color, step_depth_ = frame.depth;
    sides_.reset();
    if (game_view().layout().sides()) sides_ = view_of(game_view().layout().kept());
    next_layout();
    return true;
}

void GamePicture::want_photo(bool want) {
    photo_wanted_ = want;
    game_view().see_around(want);
    if (want) keep_steps(true);
    else end_photo();
}
bool GamePicture::photo_there() const { return photo_wanted_ && between_.ready() && step_scene_ && step_color_; }

// (Any other picture of the step is the game's again: what it drew last stays in the window until then.)
void GamePicture::end_photo() { between_.set_photo(std::nullopt); }

gfx::Frame GamePicture::draw_photo(const ui::PhotoSight& sight) {
    if (!renderer_ || !step_color_) return {};
    between_.set_photo(sight);
    between_.replay(1);
    return finish(step_color_, step_depth_);
}

gfx::Frame GamePicture::draw_between(float at) {
    if (!renderer_ || !step_color_) return {};
    between_.replay(at);
    return finish(step_color_, step_depth_);
}

bool GamePicture::can_start_between() const {
    static const bool beside = std::thread::hardware_concurrency() > 2;
    return beside && renderer_ && step_color_ && !textures_.in_use() && scale_settled();
}

void GamePicture::start_between(float at) {
    between_.wait();
    beside_ = {}, beside_time_ = clock::now();
    between_.start_replay(at, [this] { beside_ = hand_over(step_color_, step_depth_, true); });
}

// (None where the game had something read of its step meanwhile: that was drawn over it, and is shown next.)
gfx::Frame GamePicture::finish_between() {
    between_.wait();
    beside_time_.reset();
    if (!between_.end_replay() || !renderer_ || !step_color_) return {};
    return std::exchange(beside_, {});
}

void GamePicture::frame_done() {
    if (!renderer_) return;
    picture_done();
    next_layout();
}

void GamePicture::picture_done() {
    if (!renderer_) return;
    scene_expected_ = scene_draws_ > 0;
    if (!scene_expected_) screen_before_.reset();
    if (fsr3_ && scene_expected_) motion_.picture_done();
    else motion_.clear();
    scene_draws_ = 0, scene_over_ = false, scene_cameras_.clear();
    clip_.reset();
    scene_targets_ = {};
}

void GamePicture::next_layout() {
    renderer_->set_anisotropy(anisotropy_);
    renderer_->set_detail(-finer_);
    scene_seen_ = false;
    GameView& game = game_view();
    game.layout().next_frame();
    game.layout().set_fine(renderer_->scale_x() * renderer_->scale_y() > 1);
    between_.set_part_view(view_of(game.layout().middle()));
    textures_.update(*renderer_);
    levels_.update(*renderer_);
}

}  // namespace qilin::host
