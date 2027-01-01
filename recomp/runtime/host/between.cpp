#include "between.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <new>
#include <type_traits>
#include <utility>

#include "between_clock.hpp"
#include "d3d9_one_thread.hpp"
#include "d3d9_program_keys.hpp"
#include "mixing.hpp"
#include "turning.hpp"

namespace qilin::host {

namespace d3d9 = pirates::d3d9;
using scene_motion::Mat;
using Kind = DrawingCamera::Kind;
using d3d9::detail::Slot;
using draw_copy::element_at;

namespace {

using mixing::kRegister;
constexpr uint32_t kTries = 400;            // draws looked at for where a program keeps its matrix
constexpr double kRounding = 4e-6;          // of a sum of products of floats, the numbers in them rounded before
constexpr double kPlaceRounding = 1e-6;     // of how far away the places are
constexpr float kFarJump = 0.25f;           // of the way to the camera
constexpr float kPlaneJump = 40;            // of the 2D's units
constexpr float kLayer = 0.005f;            // half of what the 2D's layers are apart
constexpr float kFlow = 0.06f;               // what flows moves less in a step; the crew's strip of twelve poses 1/12
constexpr float kTextureStep = 0.25f;       // further a texture's place doesn't go in a step: it has wrapped
constexpr float kLabelStep = 0.004f;        // of the picture: what stands between two of the game's own units goes on by less
constexpr uint32_t kFloat2 = 1, kFloat3 = 2, kFloat4 = 3, kColour = 4;  // D3DDECLTYPE
constexpr uint8_t kPosition = 0, kNormal = 3, kColours = 5, kTexcoord = 7, kTexcoords = 8;  // attribute_location

float float_at(const std::byte* at) {
    float v;
    std::memcpy(&v, at, sizeof v);
    return v;
}
void put_float(std::byte* at, float v) { std::memcpy(at, &v, sizeof v); }
float mixed(float a, float b, float at) { return a + (b - a) * at; }

// Row vectors, in Direct3D's order.
Mat wide(const d3d9::Matrix& m) {
    Mat r{};
    for (size_t k = 0; k < 16; ++k) r[k] = double(m[k]);
    return r;
}
Mat product(const Mat& a, const Mat& b) {
    Mat r;
    d3d9::four::multiply(a.data(), b.data(), r.data());
    return r;
}
Mat between(const Mat& a, const Mat& b, double at) {
    Mat r;
    d3d9::four::mix(a.data(), b.data(), at, r.data());
    return r;
}
// Registers as the program builder packs a matrix: each a column.
void put_columns(std::byte* out, const Mat& m, size_t columns) {
    for (size_t c = 0; c < columns; ++c)
        for (size_t r = 0; r < 4; ++r) put_float(out + (c * 4 + r) * 4, float(m[r * 4 + c]));
}

// Three such columns as a matrix.
Mat from_columns(const std::byte* from) {
    Mat m{};
    m[15] = 1;
    for (size_t c = 0; c < 3; ++c)
        for (size_t r = 0; r < 4; ++r) m[r * 4 + c] = double(float_at(from + (c * 4 + r) * 4));
    return m;
}
constexpr size_t kColumns = 3 * kRegister;
// Slots that hold matrices of three columns each, which keep their size on the way.
bool turned(const d3d9::ConstantSlot& s) { return Slot(s.slot) == Slot::world || Slot(s.slot) == Slot::normal; }

// A texture's matrix: moved on by whole turns it is the same one. Farther than a flow goes in a step it shows another
// picture of a sheet of them (the crew on deck, pose by pose), and nothing of use lies between two of those.
void mix_texture_matrix(std::byte* out, const std::byte* old, const std::byte* now, size_t size, float at) {
    constexpr size_t kMatrix = 4 * kRegister;
    const auto way = [&](size_t k) {
        const float a = float_at(old + k), b = float_at(now + k);
        return std::pair{a + (std::abs(b - a) > 0.5f ? std::round(b - a) : 0.0f), b};
    };
    for (size_t from = 0; from < size; from += kMatrix) {
        const size_t end = std::min(size, from + kMatrix);
        float turned_by = 0, moved_by = 0;  // (the first two of each register turn and scale, the others move)
        for (size_t k = from; k + 4 <= end; k += 4) {
            const auto [a, b] = way(k);
            float& most = k % kRegister < 8 ? turned_by : moved_by;
            most = std::max(most, std::abs(b - a));
        }
        const bool another = std::max(turned_by, moved_by) > kTextureStep || (turned_by < 1e-4f && moved_by > kFlow);
        for (size_t k = from; k + 4 <= end; k += 4) {
            const auto [a, b] = way(k);
            put_float(out + k, another ? b : mixed(a, b, at));
        }
    }
}

// Where a piece of the 2D goes, on its way from one place between the game's units to the next. Any further is a jump, to
// another side of the picture.
d3d9::PictureView between(const d3d9::PictureView& a, const d3d9::PictureView& b, float at) {
    if (a.width != b.width || a.height != b.height || std::abs(a.x - b.x) > kLabelStep || std::abs(a.y - b.y) > kLabelStep) return b;
    return {mixed(a.x, b.x, at), mixed(a.y, b.y, at), b.width, b.height};
}
// A D3DCOLOR's four parts.
void mix_colour(std::byte* out, const std::byte* old, const std::byte* now, float at) {
    for (size_t k = 0; k < 4; ++k) {
        const float a = float(std::to_integer<uint32_t>(old[k])), b = float(std::to_integer<uint32_t>(now[k]));
        out[k] = std::byte(uint8_t(std::clamp(mixed(a, b, at) + 0.5f, 0.0f, 255.0f)));
    }
}

bool is_position(const d3d9::VertexElement* e) { return e && (e->type == kFloat3 || e->type == kFloat4); }

std::array<float, 3> place_at(const d3d9::DrawCall& call, const d3d9::VertexElement& e, size_t vertex) {
    const auto& stream = call.streams[e.stream];
    std::array<float, 3> v{};
    std::memcpy(v.data(), stream.bytes.data() + vertex * stream.stride + e.offset, sizeof v);
    return v;
}
bool holds(const d3d9::DrawCall& call, const d3d9::VertexElement& e, size_t vertices, size_t size) {
    const auto& stream = call.streams[e.stream];
    return vertices && (vertices - 1) * stream.stride + e.offset + size <= stream.bytes.size();
}
float distance(const std::array<float, 3>& a, const std::array<float, 3>& b) {
    return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
}
bool same_bytes(std::span<const std::byte> a, std::span<const std::byte> b) {
    return a.size() == b.size() && (a.empty() || !std::memcmp(a.data(), b.data(), a.size()));
}

}  // namespace

// ------------------------------------------------------------ memory
void Between::Op::take(const d3d9::DrawCall& from) {
    const auto view = [](d3d9::ImageView& to, const d3d9::ImageView& v) {
        if (to.image != v.image) to.image = v.image;
        to.level = v.level, to.face = v.face;
    };
    for (size_t k = 0; k < d3d9::render_targets; ++k) view(call.targets.color[k], from.targets.color[k]);
    view(call.targets.depth, from.targets.depth);
    call.viewport = from.viewport, call.scissor = from.scissor, call.placement = from.placement;
    call.output = from.output;
    call.primitive = from.primitive, call.vertex_count = from.vertex_count;
    call.base_vertex = from.base_vertex, call.first = from.first;
    call.elements = from.elements;
    call.indices = from.indices, call.indices_32 = from.indices_32;
    call.index_identity = from.index_identity, call.index_revision = from.index_revision;
    if (call.vertex_program != from.vertex_program) call.vertex_program = from.vertex_program;
    if (call.pixel_program != from.pixel_program) call.pixel_program = from.pixel_program;
    call.vertex_constants = from.vertex_constants, call.pixel_constants = from.pixel_constants;
    const uint32_t read = d3d9::streams_of(from.elements);
    for (uint32_t left = read | streams; left; left &= left - 1) {
        const size_t k = size_t(std::countr_zero(left));
        call.streams[k] = read >> k & 1 ? from.streams[k] : d3d9::VertexStream{};
    }
    streams = read;
    const uint32_t sampled = from.pixel_program ? from.pixel_program->sampler_mask & 0xffff : 0;
    for (uint32_t left = sampled | textures; left; left &= left - 1) {
        const size_t k = size_t(std::countr_zero(left));
        if (!(sampled >> k & 1)) {
            call.textures[k].reset();
            continue;
        }
        if (call.textures[k] != from.textures[k]) call.textures[k] = from.textures[k];
        call.samplers[k] = from.samplers[k];
    }
    textures = sampled;
}
void Between::Op::let_go() {
    call = {};
    streams = textures = 0;
}

Between::Op& Between::Step::add() {
    if (count == ops.size()) ops.emplace_back();
    Op& op = ops[count++];
    held = std::max(held, count);
    keys.push_back(0);
    op.is_clear = op.copied = op.pixel_moves = op.ways_found = op.lost_before = false, op.source = 0;
    op.low = op.count = 0;
    op.partner = op.camera = -1;
    op.mix = Mix::Alone, op.vertices = Vertices::Own;
    op.ways = op.own_way = nullptr;
    return op;
}
void Between::Step::clear() {
    count = 0, drawn = false;
    store.clear();
    cameras.clear(), keys.clear(), readers.clear();
}
void Between::Step::trim() {
    for (size_t k = count; k < held; ++k) ops[k].let_go();
    held = count;
}
void Between::Step::let_go() {
    clear();
    trim();
}

// ------------------------------------------------------------ steps
Between::Between() { forgotten_.reserve(256); }

void Between::wait() const {
    aside_.wait();
    if (!inner_) return forgotten_.clear();
    for (const uint64_t identity : forgotten_) inner_->forget_buffer(identity);
    forgotten_.clear();
}

void Between::start_replay(float at, std::function<void()> then) {
    wait();
    spoilt_ = false, error_ = nullptr;
    d3d9::one_thread::lend();
    aside_.start([this, at, then = std::move(then)] {
        const d3d9::one_thread::Loan loan;
        const auto start = std::chrono::steady_clock::now();
        try {
            (void)replay_now(at);
            if (then) then();
        } catch (...) {
            error_ = std::current_exception();
        }
        replay_ms_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    });
    begun_ = true;
}
bool Between::end_replay() {
    wait();
    const bool begun = std::exchange(begun_, false);
    if (const auto error = std::exchange(error_, nullptr); begun && error) std::rethrow_exception(error);
    return begun && !spoilt_;
}

void Between::stop() {
    wait();
    forget_steps();
    buffers_.clear();
    keeping_ = settled_ = false;
    inner_ = nullptr;
}

void Between::forget_steps() {
    for (Step& s : kept_) s.let_go();
    steps_ = 0, cut_ = false, spoilt_ = true;
}

void Between::keep(bool on) {
    if (on == keeping_) return;
    wait();
    if (!on) {
        finish_textures();
        forget_steps();
        buffers_.clear();
        inner_->set_part_view(part_view_);
    }
    keeping_ = on, settled_ = false;
}

void Between::set_part_view(const d3d9::PictureView& view) {
    part_view_ = view;
    if (!keeping_ || settled_) inner_->set_part_view(view);
}

// A step that no picture was made of leaves its textures as the game drew them.
void Between::finish_textures() {
    if (steps_ && !last().drawn) run(last(), 1, true);
}

// Something has to be read of what was kept: it is drawn now, and the rest of the step as it comes.
void Between::settle() {
    if (!keeping_ || settled_) return;
    wait();
    spoilt_ = true;
    finish_textures();
    run(filling(), 1);
    inner_->set_part_view(part_view_);
    settled_ = true;
    ++counts_.settled;
}

bool Between::end_step() {
    if (!keeping_) return false;
    wait();
    ++step_;
    if (std::exchange(settled_, false)) {
        forget_steps();
        return false;
    }
    finish_textures();
    filling().trim();
    current_ = (current_ + 1) % 3;
    steps_ = std::min(steps_ + 1, 2);
    filling().clear();
    ++counts_.steps;
    if (steps_ == 2) pair();
    return true;
}

// ------------------------------------------------------------ what the front end calls
uint32_t Between::write_image(const d3d9::ImageView& to, const d3d9::ImageRegion& region,
                              std::span<const std::byte> bytes, uint32_t row_pitch, uint32_t slice_pitch) {
    if (to.image && to.image->description().render_target) settle();
    return idle()->write_image(to, region, bytes, row_pitch, slice_pitch);
}
uint32_t Between::read_image(const d3d9::ImageView& from, std::span<std::byte> bytes) {
    if (from.image && (from.image->description().render_target || from.image->description().depth_stencil)) settle();
    return idle()->read_image(from, bytes);
}
uint32_t Between::copy_image(const d3d9::ImageView& from, const d3d9::Rect& from_rect, const d3d9::ImageView& to,
                             const d3d9::Rect& to_rect, d3d9::CopyFilter filter) {
    settle();
    return idle()->copy_image(from, from_rect, to, to_rect, filter);
}
uint64_t Between::begin_occlusion() {
    settle();
    return idle()->begin_occlusion();
}

uint32_t Between::clear(const d3d9::Targets& targets, std::span<const d3d9::Rect> rects, uint32_t flags, uint32_t argb,
                        float z, uint32_t stencil) {
    if (!keeping_ || settled_) {
        if (before_clear_) before_clear_(targets, rects, flags);
        return inner_->clear(targets, rects, flags, argb, z, stencil);
    }
    Op& op = filling().add();
    op.is_clear = true;
    if (op.call.vertex_program) op.let_go();
    op.call.targets = targets;
    op.rects.assign(rects.begin(), rects.end());
    op.flags = flags, op.argb = argb, op.z = z, op.stencil = stencil;
    op.part_view = part_view_;
    op.facts = {};
    op.facts.picture = targets.color[0].image && inner_->draws_picture(op.call);
    return 0;
}

// The bytes a draw reads, its own from now on.
void Between::detach(Op& op, Step& step) {
    if (op.call.streams[0].identity) op.source = op.call.streams[0].identity;
    const auto range = draw_copy::detach(op.call, step.store);
    op.low = range.low, op.count = range.count;
    op.copied = true;
}

void Between::forget_buffer(uint64_t identity) noexcept {
    if (buffers_.forget(identity, step_)) {
        aside_.wait();  // (it may be reading that one)
        for (Step& s : kept_)
            for (const Step::Reader& r : s.readers)
                if (Op& op = s.ops[r.op]; r.buffer == identity && !op.copied) {
                    detach(op, s);
                    s.keys[r.op] = key_of(op);
                }
    }
    if (!inner_) return;
    if (aside_.busy() && forgotten_.size() < forgotten_.capacity()) return forgotten_.push_back(identity);
    wait();
    inner_->forget_buffer(identity);
}

int32_t Between::camera_of(Step& step, const Facts& facts, const d3d9::DrawCall& call) {
    // (The picture is drawn into one of several images in turn.)
    const auto* const image = facts.picture ? nullptr
                              : (call.targets.color[0].image ? call.targets.color[0].image : call.targets.depth.image).get();
    uint32_t ordinal = 0;
    for (size_t k = step.cameras.size(); k-- > 0;) {
        const Camera& c = step.cameras[k];
        if (c.target != image || c.kind != facts.kind) continue;
        if (c.view == facts.view && c.projection == facts.projection) return int32_t(k);
        ordinal = std::max(ordinal, c.ordinal + 1);
    }
    Camera c;
    c.target = image, c.kind = facts.kind, c.ordinal = ordinal;
    c.view = facts.view, c.projection = facts.projection;
    c.both = product(wide(facts.view), wide(facts.projection));
    c.clip = scene_motion::clip_matrix(facts.view, facts.projection);
    step.cameras.push_back(c);
    return int32_t(step.cameras.size()) - 1;
}

uint32_t Between::draw(const d3d9::DrawCall& call) {
    if (!keeping_) return inner_->draw(call);
    if (settled_) {
        if (before_ && facts_.picture)
            before_(facts_, call, scene_motion::clip_matrix(facts_.view, facts_.projection));
        inner_->plan(facts_.plan);
        return inner_->draw(call);
    }
    Step& step = filling();
    Op& op = step.add();
    op.facts = facts_;
    op.take(call);
    draw_copy::keep_numbers(op.call, step.store);
    const uint32_t index = uint32_t(step.count - 1);
    if (buffers_.changing(op.call, step_)) {
        detach(op, step);
    } else {
        if (!op.call.indices.empty()) step.readers.push_back({op.call.index_identity, index});
        for (uint32_t left = op.streams; left; left &= left - 1)
            if (const auto& stream = op.call.streams[size_t(std::countr_zero(left))]; !stream.bytes.empty())
                step.readers.push_back({stream.identity, index});
    }
    step.keys[index] = key_of(op);
    if (!op.facts.pretransformed) op.camera = camera_of(step, op.facts, op.call);
    if (kept_call_) kept_call_();
    return 0;
}

// ------------------------------------------------------------ two steps put side by side
// By the object, then by what is drawn of it and how, in order. Never zero, which a clear has.
uint64_t Between::key_of(const Op& op) {
    uint64_t h = 0xCBF29CE484222325ull;
    const auto add = [&](uint64_t v) { h = (h ^ v) * 0x100000001B3ull, h ^= h >> 29; };
    add(op.facts.object);
    add(op.call.vertex_program ? op.call.vertex_program->identity : 0);
    add(op.facts.particles ? 0 : op.call.vertex_count);
    add(uint64_t(op.facts.kind)), add(op.facts.picture);
    // (Without an object it has to be the same buffer.)
    if (!op.facts.object && !op.copied) add(op.call.streams[0].identity);
    return h ? h : 1;
}

void Between::pair() {
    Step &now = last(), &old = before_last();
    cut_ = false;
    bool seen = false, saw = false;
    for (const Camera& c : old.cameras) saw |= c.kind == Kind::Scene;
    for (Camera& c : now.cameras) {
        seen |= c.kind == Kind::Scene;
        const auto before = std::ranges::find_if(old.cameras, [&](const Camera& o) {
            return o.target == c.target && o.kind == c.kind && o.ordinal == c.ordinal;
        });
        if (before == old.cameras.end()) continue;
        c.partner = true;
        c.view_before = before->view, c.projection_before = before->projection;
        c.clip_before = before->clip;
        c.moves = c.view != c.view_before || c.projection != c.projection_before;
        Mat back{};
        if (!scene_motion::invert(c.clip, &back)) continue;
        c.back = back;
        c.invertible = scene_motion::invert(c.clip_before, &c.back_before);
        c.to_before = scene_motion::mul(before->clip, back);
        if (c.kind != Kind::Scene || !c.moves) continue;
        // The middle of the picture, far away: has the camera turned past a quarter of it?
        const Mat& m = c.to_before;
        const double z = 0.95, w = m[14] * z + m[15];
        if (!(w > 1e-9) || std::hypot((m[2] * z + m[3]) / w, (m[6] * z + m[7]) / w) > 0.5) cut_ = true;
    }
    if (seen != saw) cut_ = true;
    if (cut_) {
        ++counts_.cuts;
        return;
    }

    ++round_;
    if (places_.size() < old.count * 2) places_.assign(std::bit_ceil(std::max<size_t>(old.count * 2, 1024)), {});
    following_.assign(old.count, -1);
    const auto place = [&](uint64_t key) -> Place& {
        for (size_t k = size_t(key ^ key >> 32);; ++k)
            if (Place& p = places_[k & (places_.size() - 1)]; p.round != round_ || p.key == key) return p;
    };
    for (size_t k = 0; k < old.count; ++k) {
        if (!old.keys[k]) continue;
        Place& p = place(old.keys[k]);
        if (p.round != round_) p = {old.keys[k], round_, int32_t(k), int32_t(k)};
        else p.last = following_[size_t(p.last)] = int32_t(k);
    }
    for (size_t k = 0; k < now.count; ++k) {
        Op& op = now.ops[k];
        if (op.is_clear) continue;
        ++counts_.draws;
        Place& p = place(now.keys[k]);
        if (p.round != round_ || p.first < 0) {
            ++counts_.alone;
            continue;
        }
        op.partner = std::exchange(p.first, following_[size_t(p.first)]);
        Op& before = old.ops[size_t(op.partner)];
        even(op, now, before, old);
        compare(op, before, op.camera >= 0 ? &now.cameras[size_t(op.camera)] : nullptr, now);
        op.facts.between = op.mix == Mix::Moves && op.vertices != Vertices::Body && before.facts.world != op.facts.world;
        ++counts_.matched;
        counts_.moved += op.mix == Mix::Moves || op.vertices != Vertices::Own;
        counts_.vertices += op.vertices != Vertices::Own;
    }
}

// Where the program keeps what takes a point to the picture: the registers that hold the object's own matrices put
// together, or that changed as the camera alone moved. Each row has to agree to what floats can hold: other constants
// next to each other hardly change from step to step and are easily taken for a matrix.
void Between::learn_clip(const Op& op, const Op& old, const Camera& camera) {
    if (!op.facts.vertex_shader || !camera.partner || !camera.invertible || !camera.moves) return;
    Clip& clip = clip_registers_[op.call.vertex_program->identity];
    if (clip.at >= 0 || clip.tries >= kTries) return;
    ++clip.tries;
    const std::byte *a = old.call.vertex_constants.data(), *b = op.call.vertex_constants.data();
    const size_t registers = op.call.vertex_constants.size() / kRegister;
    const Mat world = wide(op.facts.world);
    double far_off = 0;  // the matrices are made from places this far away
    for (size_t k = 12; k < 15; ++k) far_off = std::max(far_off, std::abs(double(camera.view[k])));
    for (size_t first = 0; first + 4 <= registers; ++first) {
        const auto value = [&](const std::byte* from, size_t r, size_t c) {
            return double(float_at(from + (first + r) * kRegister + c * 4));
        };
        bool own = true, carried = true, changed = false;
        for (size_t r = 0; r < 4 && (own || carried); ++r) {
            double row = 0;
            for (size_t c = 0; c < 4; ++c) {
                double by_world = 0, by_camera = 0, world_size = 0, camera_size = 0;
                for (size_t k = 0; k < 4; ++k) {
                    const double w = camera.clip[r * 4 + k] * world[c * 4 + k], m = camera.to_before[r * 4 + k] * value(b, k, c);
                    by_world += w, by_camera += m;
                    world_size += std::abs(w), camera_size += std::abs(m);
                }
                const double was = value(a, r, c), is = value(b, r, c), rounding = c == 3 ? kPlaceRounding * far_off : 0;
                row = std::max(row, std::abs(is));
                own = own && std::abs(is - by_world) <= kRounding * world_size + rounding;
                const double slack = kRounding * camera_size + rounding;
                carried = carried && std::abs(was - by_camera) <= slack;
                changed |= std::abs(was - is) > 8 * slack;
            }
            own = own && row > 1e-6, carried = carried && row > 1e-6;
        }
        if (own || (carried && changed)) {
            clip.at = int32_t(first);
            return;
        }
    }
}

// Two steps' corners can only be put side by side where both are kept: of a buffer that changes now and then, or that is
// made anew, one step's may be and the other's not.
void Between::even(Op& op, Step& now, Op& before, Step& old) {
    if (op.copied == before.copied && (op.copied || op.call.streams[0].identity == before.call.streams[0].identity)) return;
    if (op.facts.kind == Kind::Plane || op.facts.vertex_shader || op.facts.pretransformed) return;
    if (!op.copied) detach(op, now);
    // (The same buffer, written since: what the step before drew of it is gone. Of another it still stands there.)
    op.lost_before = !before.copied && before.call.streams[0].identity == op.source;
    if (!before.copied && !op.lost_before) detach(before, old);
}

// What the game builds anew at each step in one of the scene's places, a body bent by its bones above all: it changes the
// corners and the matrix they stand in, and often the one takes back what the other does. So both are put together.
Between::Body Between::compare_body(Op& op, const Op& old, const Camera* camera, Step& step) {
    if (op.facts.kind == Kind::Plane || op.facts.vertex_shader || op.facts.pretransformed || op.facts.particles || !camera) return Body::None;
    if (op.lost_before && old.facts.world != op.facts.world) return Body::Stands;
    if (!op.copied || !old.copied) return Body::None;
    const auto* const place = element_at(op.call, kPosition);
    if (!is_position(place) || !std::ranges::equal(op.call.elements, old.call.elements)) return Body::None;
    const auto &was = old.call.streams[place->stream], &is = op.call.streams[place->stream];
    if (op.count == old.count && was.stride == is.stride && same_bytes(was.bytes, is.bytes)) return Body::None;
    // (A shadow's walls stand on the edges the light sees: others with each step, whatever their number. As the last has them.)
    if (op.call.output.stencil || op.count != old.count || was.stride != is.stride || !op.count) return Body::Stands;
    if (!holds(op.call, *place, op.count, 12) || !holds(old.call, *place, op.count, 12)) return Body::Stands;
    Mat back{};
    if (!body_way::invert(wide(op.facts.world), back)) return Body::Stands;
    const Mat carry = product(wide(old.facts.world), back);
    const auto fit = body_way::fit(op.count, carry, [&](size_t k) { return place_at(old.call, *place, k); }, [&](size_t k) { return place_at(op.call, *place, k); });
    if (!fit) return Body::Stands;
    const Mat view = product(wide(op.facts.world), wide(op.facts.view));
    const auto seen = [&](const std::array<double, 3>& p) {
        std::array<double, 3> r{};
        for (size_t k = 0; k < 3; ++k) r[k] = p[0] * view[k] + p[1] * view[4 + k] + p[2] * view[8 + k] + view[12 + k];
        return r;
    };
    const auto a = seen(fit->middle_before), b = seen(fit->middle);
    double camera_moved = 0;
    if (camera->partner)
        for (size_t k = 12; k < 15; ++k) camera_moved += std::abs(double(camera->view[k]) - double(camera->view_before[k]));
    if (std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]) > double(kFarJump) * std::hypot(b[0], b[1], b[2]) + 2 * camera_moved) return Body::Stands;
    static_assert(std::is_trivially_destructible_v<body_way::Fit> && alignof(body_way::Fit) <= 16);
    op.fit = ::new (static_cast<void*>(step.store.take(sizeof(body_way::Fit)).data())) body_way::Fit(*fit);
    return Body::Moves;
}

void Between::compare(Op& op, const Op& old, const Camera* camera, Step& step) {
    op.mix = Mix::Alone;
    if (old.call.vertex_constants.size() != op.call.vertex_constants.size()) return;
    const bool vertex = !same_bytes(old.call.vertex_constants, op.call.vertex_constants);
    const bool pixel = old.call.pixel_program == op.call.pixel_program &&
                       !same_bytes(old.call.pixel_constants, op.call.pixel_constants);
    if (camera) learn_clip(op, old, *camera);
    const auto &w0 = old.facts.world, &w1 = op.facts.world;
    const Body body = compare_body(op, old, camera, step);
    if (body == Body::Stands) {
        ++counts_.jumped;
        return;
    }
    if (body == Body::Moves) {
        op.mix = Mix::Moves, op.pixel_moves = pixel, op.vertices = Vertices::Body;
        return;
    }
    bool jumped = false;
    if (op.facts.kind == Kind::Plane) {
        // (The game makes some sheets anew at each step, where another stood in its memory before: a fade over all the signs
        // and one behind them. Halfway from the one to the other it lay behind some. Each has a layer of its own, -y.)
        jumped = std::hypot(w1[12] - w0[12], w1[13] - w0[13]) > kPlaneJump || std::abs(w1[13] - w0[13]) > kLayer;
    } else if (!op.facts.vertex_shader && !op.facts.pretransformed && vertex) {
        const auto& v = op.facts.view;
        const auto seen = [&](float x, float y, float z) {
            return std::array<float, 3>{x * v[0] + y * v[4] + z * v[8] + v[12], x * v[1] + y * v[5] + z * v[9] + v[13],
                                        x * v[2] + y * v[6] + z * v[10] + v[14]};
        };
        const auto at = seen(w1[12], w1[13], w1[14]), was = seen(w0[12], w0[13], w0[14]);
        // (A sky goes with the camera.)
        float camera_moved = 0;
        if (camera && camera->partner)
            for (size_t k = 12; k < 15; ++k) camera_moved += std::abs(camera->view[k] - camera->view_before[k]);
        jumped = distance(at, was) > kFarJump * std::hypot(at[0], at[1], at[2]) + 2 * camera_moved;
    } else if (op.facts.vertex_shader && vertex && camera && camera->partner && camera->invertible) {
        const auto clip = clip_registers_.find(op.call.vertex_program->identity);
        if (clip != clip_registers_.end() && clip->second.at >= 0) {
            const size_t first = size_t(clip->second.at) * kRegister;
            const std::byte *a = old.call.vertex_constants.data() + first, *b = op.call.vertex_constants.data() + first;
            const auto off = [&](size_t r) {
                double expected = 0;
                for (size_t k = 0; k < 4; ++k)
                    expected += camera->to_before[r * 4 + k] * double(float_at(b + k * kRegister + 12));
                return std::abs(double(float_at(a + r * kRegister + 12)) - expected);
            };
            const double w = std::abs(double(float_at(b + 3 * kRegister + 12)));
            jumped = std::max(off(0), off(1)) > 0.5 * w + 1e-3;
        }
    }
    if (jumped) {
        ++counts_.jumped;
        return;
    }
    op.mix = vertex || pixel ? Mix::Moves : Mix::Still;
    op.pixel_moves = pixel;
    op.vertices = compare_vertices(op, old);
}

// Whether a draw's vertices, where the game writes them anew, are on their way from one place to the next.
Between::Vertices Between::compare_vertices(const Op& op, const Op& old) {
    if (!op.copied || !old.copied || !std::ranges::equal(op.call.elements, old.call.elements)) return Vertices::Own;
    const auto* const place = element_at(op.call, kPosition);
    if (!is_position(place)) return Vertices::Own;
    bool same = op.count == old.count;
    for (uint32_t left = op.streams; left; left &= left - 1) {
        const size_t k = size_t(std::countr_zero(left));
        const auto &a = old.call.streams[k], &b = op.call.streams[k];
        if (a.stride != b.stride || a.bytes.empty() != b.bytes.empty()) return Vertices::Own;
        same = same && same_bytes(a.bytes, b.bytes);
    }
    if (same || (!op.facts.particles && op.count != old.count)) return Vertices::Own;
    const size_t vertices = std::min(op.count, old.count);
    if (!holds(op.call, *place, vertices, 12) || !holds(old.call, *place, vertices, 12)) return Vertices::Own;
    if (op.facts.particles) return Vertices::Quads;
    std::array<float, 3> least{INFINITY, INFINITY, INFINITY}, most{-INFINITY, -INFINITY, -INFINITY}, first{};
    float far = 0, apart = 0;
    for (size_t k = 0; k < vertices; ++k) {
        const auto a = place_at(old.call, *place, k), b = place_at(op.call, *place, k);
        const std::array<float, 3> moved{b[0] - a[0], b[1] - a[1], b[2] - a[2]};
        if (!k) first = moved;
        far = std::max(far, distance(a, b)), apart = std::max(apart, distance(moved, first));
        for (size_t i = 0; i < 3; ++i) least[i] = std::min(least[i], b[i]), most[i] = std::max(most[i], b[i]);
    }
    if (!std::isfinite(far)) return Vertices::Own;
    if (op.facts.kind != Kind::Plane) return far <= 0.3f * distance(least, most) ? Vertices::Between : Vertices::Own;
    // The same characters or picture, moved as one piece; anything else is another text.
    if (apart > 0.01f || far > kPlaneJump) return Vertices::Own;
    for (uint8_t set = 0; set < kTexcoords; ++set) {
        const auto* const uv = element_at(op.call, uint8_t(kTexcoord + set));
        if (!uv || uv->type != kFloat2 || !holds(op.call, *uv, vertices, 8) || !holds(old.call, *uv, vertices, 8)) continue;
        const auto &a = old.call.streams[uv->stream], &b = op.call.streams[uv->stream];
        for (size_t k = 0; k < vertices; ++k) {
            const size_t byte = k * a.stride + uv->offset;
            if (std::memcmp(a.bytes.data() + byte, b.bytes.data() + byte, 8)) return Vertices::Own;
        }
    }
    return Vertices::Between;
}

// ------------------------------------------------------------ a picture between
const Mat& Between::clip_at(const Camera& camera, int32_t index, float at) {
    if (at >= 1 || !camera.partner) return camera.clip;
    Sight& s = sights_[size_t(index)];
    if (!std::exchange(s.seen, true)) s.clip = between(camera.clip_before, camera.clip, double(at));
    return s.clip;
}

// The view and the lens of a draw with a way of its own, or of one alone, and both in one.
const Between::Sight& Between::sight(const Op& op, const Op* old, const Camera& camera, float at) {
    const int32_t from = old ? old->camera : kPartner;
    Sight& s = from == -1 ? other_sight_ : sights_[size_t(op.camera)];  // (-1: it had none)
    if (from != -1 && s.looks && s.old == from) return s;
    const auto& view_before = old ? old->facts.view : camera.view_before;
    const auto& lens_before = old ? old->facts.projection : camera.projection_before;
    const Mat view = wide(view_before), lens = wide(lens_before);
    s.looks = true, s.old = from;
    s.view = between(view, wide(op.facts.view), double(at)), s.lens = between(lens, wide(op.facts.projection), double(at));
    s.both = between(product(view, lens), camera.both, double(at));
    return s;
}

// About where the middle of a draw's corners is, by some of them.
std::array<double, 3> Between::middle_of(const Op& op) {
    std::array<double, 3> middle{};
    const auto* const place = element_at(op.call, kPosition);
    if (!is_position(place)) return middle;
    const auto& stream = op.call.streams[place->stream];
    const size_t corners = stream.stride ? stream.bytes.size() / stream.stride : 0;
    if (!corners || !holds(op.call, *place, corners, 12)) return middle;
    const size_t step = std::max<size_t>(1, corners / 64);
    size_t count = 0;
    for (size_t n = 0; n < corners; n += step, ++count) {
        const auto p = place_at(op.call, *place, n);
        for (size_t k = 0; k < 3; ++k) middle[k] += double(p[k]);
    }
    for (double& k : middle) k /= double(count);
    return std::isfinite(middle[0] + middle[1] + middle[2]) ? middle : std::array<double, 3>{};
}

void Between::find_ways(Op& op, const Op& old, const Camera* camera, Step& step) {
    const auto now = op.call.vertex_constants, was = old.call.vertex_constants;
    const auto& layout = op.call.vertex_program->layout;
    size_t count = 1;
    for (const auto& s : layout) count += turned(s) ? s.count * kRegister / kColumns : 0;
    static_assert(std::is_trivially_destructible_v<turning::Way> && alignof(turning::Way) <= 16);
    auto* next = reinterpret_cast<turning::Way*>(step.store.take(count * sizeof(turning::Way)).data());
    const auto keep = [&](const Mat& a, const Mat& b) { return ::new (static_cast<void*>(next++)) turning::Way(a, b); };
    op.ways = next;
    std::optional<std::array<double, 3>> middle;
    const auto about_middle = [&](turning::Way* way) {
        if (!middle) middle = middle_of(op);
        way->about(*middle);
        return way;
    };
    for (const auto& s : layout) {
        if (!turned(s)) continue;
        for (size_t k = 0; k < s.count * kRegister / kColumns; ++k) {
            const size_t from = s.offset + k * kColumns;
            auto* const way = keep(from_columns(was.data() + from), from_columns(now.data() + from));
            if (Slot(s.slot) == Slot::world && op.vertices != Vertices::Body && std::memcmp(was.data() + from, now.data() + from, kColumns)) about_middle(way);
        }
    }
    if (op.facts.pretransformed) return;
    if (!op.facts.vertex_shader) {
        if (op.vertices != Vertices::Body && old.facts.world != op.facts.world) op.own_way = about_middle(keep(wide(old.facts.world), wide(op.facts.world)));
        return;
    }
    if (!camera || !camera->partner || !camera->invertible) return;
    const auto clip = clip_registers_.find(op.call.vertex_program->identity);
    if (clip == clip_registers_.end() || clip->second.at < 0) return;
    // The object's own way, out of the two matrices. (Numbers mixed one by one will do for what hardly turns.)
    const size_t first = size_t(clip->second.at) * kRegister;
    const auto world_in = [&](std::span<const std::byte> constants, const Mat& back) {
        Mat world{};
        for (size_t r = 0; r < 4; ++r)
            for (size_t c = 0; c < 4; ++c)
                for (size_t k = 0; k < 4; ++k)
                    world[c * 4 + r] += back[r * 4 + k] * double(float_at(constants.data() + first + (k * 4 + c) * 4));
        return world;
    };
    const Mat a = world_in(was, camera->back_before), b = world_in(now, camera->back);
    if (turning::turns(a, b)) op.own_way = about_middle(keep(a, b));
}

// (The pixel program's are mixed by themselves, where they move at all.)
void Between::mix_constants(Op& op, const Op* old, const Camera* camera, Step& step, float at) {
    const auto now = op.call.vertex_constants;
    vertex_constants_.resize(now.size());
    const auto& layout = op.call.vertex_program->layout;
    if (old) {
        if (!op.ways_found) find_ways(op, *old, camera, step), op.ways_found = true;
        const auto was = old->call.vertex_constants;
        mixing::registers(vertex_constants_.data(), was.data(), now.data(), now.size(), at);
        const turning::Way* way = op.ways;
        for (const auto& s : layout)
            if (Slot(s.slot) == Slot::texture_matrix) {
                mix_texture_matrix(vertex_constants_.data() + s.offset, was.data() + s.offset, now.data() + s.offset,
                                   s.count * kRegister, at);
            } else if (turned(s) && op.vertices == Vertices::Body) {
                std::memcpy(vertex_constants_.data() + s.offset, now.data() + s.offset, s.count * kRegister);
            } else if (turned(s)) {
                for (size_t k = 0; k < s.count * kRegister / kColumns; ++k, ++way) {
                    const size_t from = s.offset + k * kColumns;
                    if (std::memcmp(was.data() + from, now.data() + from, kColumns))
                        put_columns(vertex_constants_.data() + from, way->at(double(at)), 3);
                }
            }
    } else if (!now.empty()) {
        std::memcpy(vertex_constants_.data(), now.data(), now.size());
    }
    const bool lone = !old && camera && camera->partner && camera->moves;
    if (op.facts.vertex_shader) {
        if (old) {
            if (!op.own_way) return;
            const Mat world = op.own_way->at(double(at));
            Mat columns;
            for (size_t r = 0; r < 4; ++r)
                for (size_t c = 0; c < 4; ++c) columns[r * 4 + c] = world[c * 4 + r];
            const Mat placed = product(clip_at(*camera, op.camera, at), columns);
            const size_t first = size_t(clip_registers_.find(op.call.vertex_program->identity)->second.at) * kRegister;
            for (size_t k = 0; k < 16; ++k) put_float(vertex_constants_.data() + first + k * 4, float(placed[k]));
            return;
        }
        if (!camera || !camera->partner || !camera->invertible || !lone) return;
        const auto clip = clip_registers_.find(op.call.vertex_program->identity);
        if (clip == clip_registers_.end() || clip->second.at < 0) return;
        const size_t first = size_t(clip->second.at) * kRegister;
        // Seen by the camera between: its place in the picture carried back by a part of the camera's way.
        for (size_t r = 0; r < 4; ++r)
            for (size_t c = 0; c < 4; ++c) {
                double was = 0;
                for (size_t k = 0; k < 4; ++k)
                    was += camera->to_before[r * 4 + k] * double(float_at(now.data() + first + k * kRegister + c * 4));
                const double is = double(float_at(now.data() + first + r * kRegister + c * 4));
                put_float(vertex_constants_.data() + first + r * kRegister + c * 4, float(was + (is - was) * double(at)));
            }
        return;
    }
    if (op.facts.pretransformed || (!lone && !op.own_way && op.vertices != Vertices::Body)) return;
    // The fixed function's own matrices, from a world that keeps its size and the camera between.
    const Mat world = op.own_way ? op.own_way->at(double(at)) : wide(op.facts.world);
    const Sight& seen = sight(op, old, *camera, at);
    for (const auto& s : layout) {
        std::byte* const out = vertex_constants_.data() + s.offset;
        switch (Slot(s.slot)) {
        case Slot::world_view_projection: put_columns(out, product(world, seen.both), 4); break;
        case Slot::world_view: put_columns(out, product(world, seen.view), 3); break;
        case Slot::view: put_columns(out, seen.view, 3); break;
        case Slot::projection: put_columns(out, seen.lens, 4); break;
        default: break;
        }
    }
}

// A body's corners in the last step's matrix: turned as the whole of it turns, and bent a part of the way.
void Between::mix_body(const Op& op, const Op& old, float at) {
    const auto* const place = element_at(op.call, kPosition);
    const auto& stream = op.call.streams[place->stream];
    mixed_.assign(stream.bytes.begin(), stream.bytes.end());
    const body_way::Fit::At way = op.fit->at(double(at));
    const auto put = [&](size_t byte, const std::array<double, 3>& p) {
        for (size_t k = 0; k < 3; ++k) put_float(mixed_.data() + byte + k * 4, float(p[k]));
    };
    for (size_t k = 0; k < op.count; ++k) put(k * stream.stride + place->offset, way.place(place_at(old.call, *place, k), place_at(op.call, *place, k)));
    for (const auto& e : op.call.elements) {
        if (e.stream != place->stream || e.location != kNormal || e.type != kFloat3 || !holds(op.call, e, op.count, 12) || !holds(old.call, e, op.count, 12)) continue;
        for (size_t k = 0; k < op.count; ++k) put(k * stream.stride + e.offset, way.direction(place_at(old.call, e, k), place_at(op.call, e, k)));
    }
}

// The stream that holds the places; what the game keeps in others stays the last step's.
void Between::mix_vertices(const Op& op, const Op& old, float at) {
    const auto* const place = element_at(op.call, kPosition);
    const auto& stream = op.call.streams[place->stream];
    const auto& was = old.call.streams[place->stream];
    mixed_.assign(stream.bytes.begin(), stream.bytes.end());
    const size_t vertices = std::min(op.count, old.count);
    const auto floats = [&](const d3d9::VertexElement& e, size_t vertex, size_t count) {
        for (size_t k = 0; k < count; ++k) {
            const size_t byte = vertex * stream.stride + e.offset + k * 4;
            put_float(mixed_.data() + byte, mixed(float_at(was.bytes.data() + byte), float_at(stream.bytes.data() + byte), at));
        }
    };
    const auto colours = [&](size_t first, size_t count) {
        for (const auto& e : op.call.elements) {
            if (e.stream != place->stream || e.type != kColour || e.location < kColours || e.location >= kTexcoord) continue;
            if (!holds(op.call, e, vertices, 4) || !holds(old.call, e, vertices, 4)) continue;
            for (size_t k = first; k < first + count; ++k) {
                const size_t byte = k * stream.stride + e.offset;
                mix_colour(mixed_.data() + byte, was.bytes.data() + byte, stream.bytes.data() + byte, at);
            }
        }
    };
    if (op.vertices == Vertices::Quads) {
        const auto middle = [](const std::array<float, 3>& a, const std::array<float, 3>& b) {
            return std::array<float, 3>{(a[0] + b[0]) / 2, (a[1] + b[1]) / 2, (a[2] + b[2]) / 2};
        };
        for (size_t quad = 0; quad + 4 <= vertices; quad += 4) {
            const auto a0 = place_at(old.call, *place, quad), a2 = place_at(old.call, *place, quad + 2);
            const auto b0 = place_at(op.call, *place, quad), b2 = place_at(op.call, *place, quad + 2);
            const float size = distance(b0, b2), before = distance(a0, a2);
            // Another particle has this one's place now: too far away, or of another size.
            if (!(distance(middle(a0, a2), middle(b0, b2)) <= 2 * size) || before < 0.5f * size || before > 2 * size) continue;
            colours(quad, 4);
            // Each corner goes round the middle: a quad that turns doesn't shrink on the way.
            const auto m0 = middle(a0, a2), m1 = middle(b0, b2);
            for (size_t k = 0; k < 4; ++k) {
                const auto p = place_at(old.call, *place, quad + k), q = place_at(op.call, *place, quad + k);
                std::array<double, 3> from{}, to{}, way{};
                for (size_t i = 0; i < 3; ++i) {
                    from[i] = double(p[i]) - double(m0[i]), to[i] = double(q[i]) - double(m1[i]);
                    way[i] = from[i] + (to[i] - from[i]) * double(at);
                }
                const double f = std::sqrt(turning::dot(from.data(), from.data())), t = std::sqrt(turning::dot(to.data(), to.data()));
                const double has = std::sqrt(turning::dot(way.data(), way.data())), wanted = f + (t - f) * double(at);
                const bool stands = turning::dot(from.data(), to.data()) < turning::kLargest * f * t || has < 1e-12;
                for (size_t i = 0; i < 3; ++i) {
                    const double off = stands ? (t > 0 ? to[i] * (wanted / t) : 0) : way[i] * (wanted / has);
                    put_float(mixed_.data() + (quad + k) * stream.stride + place->offset + i * 4,
                              float(double(mixed(m0[i], m1[i], at)) + off));
                }
            }
        }
        return;
    }
    colours(0, vertices);
    for (const auto& e : op.call.elements) {
        if (e.stream != place->stream) continue;
        const bool texture = e.location >= kTexcoord && e.location < kTexcoord + kTexcoords && e.type == kFloat2;
        const size_t count = e.location == kPosition || (e.location == kNormal && e.type == kFloat3) ? 3 : texture ? 2 : 0;
        if (!count || !holds(op.call, e, vertices, count * 4) || !holds(old.call, e, vertices, count * 4)) continue;
        for (size_t k = 0; k < vertices; ++k) {
            const size_t byte = k * stream.stride + e.offset;
            const auto step = [&](size_t n) {
                return std::abs(float_at(stream.bytes.data() + byte + n) - float_at(was.bytes.data() + byte + n));
            };
            if (!texture || (step(0) <= kFlow && step(4) <= kFlow)) floats(e, k, count);
        }
    }
}

uint32_t Between::replay(float at) {
    wait();
    return replay_now(at);
}
uint32_t Between::replay_now(float at) {
    if (!steps_) return 0;
    const uint32_t result = run(last(), steps_ == 2 && !cut_ ? std::clamp(at, -BetweenClock::kBack, 1.0f) : 1.0f);
    last().drawn = true;
    return result;
}

// ------------------------------------------------------------ the photo mode
void Between::set_photo(const std::optional<ui::PhotoSight>& sight) {
    wait();
    photo_ = sight;
    if (!sight) photo_cameras_.clear(), photo_seen_ = {};
}

// Where a program keeps the matrix to the picture, told by a single step: registers that, taken back out of the picture,
// place an object in the world: nothing else there does.
void Between::find_clip(const Op& op, const Camera& camera) {
    Clip& clip = clip_registers_[op.call.vertex_program->identity];
    if (clip.at >= 0 || clip.tries >= kTries) return;
    Mat back{};
    if (!scene_motion::invert(camera.clip, &back)) return;
    const size_t registers = op.call.vertex_constants.size() / kRegister;
    for (size_t first = 0; first + 4 <= registers; ++first) {
        const std::byte* const from = op.call.vertex_constants.data() + first * kRegister;
        Mat m{};
        for (size_t k = 0; k < 16; ++k) m[k] = double(float_at(from + k * 4));
        // (w grows with the way ahead alone: a third of what one of these has to be, and looked at before the rest.)
        if (!(std::abs(m[12]) + std::abs(m[13]) + std::abs(m[14]) > 1e-6)) continue;
        const Mat world = scene_motion::mul(back, m);  // for column vectors
        std::array<double, 3> length{};
        for (size_t c = 0; c < 3; ++c) length[c] = std::hypot(world[c], world[4 + c], world[8 + c]);
        const double least = std::min({length[0], length[1], length[2]}), most = std::max({length[0], length[1], length[2]});
        if (!(least > 1e-5) || !(most < 1e5) || most > 50 * least) continue;
        const auto across = [&](size_t a, size_t b) {
            return std::abs(world[a] * world[b] + world[4 + a] * world[4 + b] + world[8 + a] * world[8 + b]) / (length[a] * length[b]);
        };
        if (across(0, 1) > 0.01 || across(0, 2) > 0.01 || across(1, 2) > 0.01) continue;
        if (std::abs(world[12]) + std::abs(world[13]) + std::abs(world[14]) > 1e-3 * most || std::abs(world[15] - 1) > 0.02) continue;
        clip.at = int32_t(first);
        return;
    }
}

void Between::begin_photo(const Step& step) {
    photo_seen_ = {};
    photo_cameras_.assign(step.cameras.size(), {});
    photo_views_.clear();
    // The scene's own camera is the one most of it is drawn with; a sky's gives directions alone.
    std::vector<uint32_t> draws(step.cameras.size());
    std::vector<double> away;
    for (size_t n = 0; n < step.count; ++n) {
        const Op& op = step.ops[n];
        // (A texture that something is drawn into as a camera sees it, the farther the smaller.)
        if (!op.is_clear && !op.facts.picture && !op.facts.pretransformed && op.facts.projection[11] != 0)
            if (const d3d9::Image* const into = op.call.targets.color[0].image.get(); into && std::ranges::find(photo_views_, into) == photo_views_.end())
                photo_views_.push_back(into);
        if (op.is_clear || !op.facts.picture || op.facts.kind != Kind::Scene || op.camera < 0) continue;
        ++draws[size_t(op.camera)];
        if (op.facts.vertex_shader) find_clip(op, step.cameras[size_t(op.camera)]);
    }
    const auto most = std::ranges::max_element(draws);
    if (most == draws.end() || !*most) return;
    const size_t main = size_t(most - draws.begin());
    for (size_t n = 0; n < step.count; ++n) {
        const Op& op = step.ops[n];
        if (op.is_clear || !op.facts.picture || op.camera != int32_t(main) || op.facts.vertex_shader || op.facts.pretransformed) continue;
        const auto &w = op.facts.world, &v = op.facts.view;
        const double z = std::abs(double(w[12] * v[2] + w[13] * v[6] + w[14] * v[10] + v[14]));
        if (std::isfinite(z) && z > 1e-3) away.push_back(z);
    }
    double distance = 10 * std::max(1.0, std::abs(double(step.cameras[main].projection[14])));  // (many times the near plane)
    if (!away.empty()) {
        const auto middle = away.begin() + std::ptrdiff_t(away.size() / 2);
        std::ranges::nth_element(away, middle);
        distance = *middle;
    }
    const Mat view = wide(step.cameras[main].view), lens = wide(step.cameras[main].projection);
    for (size_t k = 0; k < step.cameras.size(); ++k) {
        const Camera& c = step.cameras[k];
        if (!draws[k]) continue;
        PhotoCamera& p = photo_cameras_[k];
        p.scene = true;
        p.change = photo::change(*photo_, view, lens, distance, c.view != step.cameras[main].view);
        p.view = photo::product(wide(c.view), p.change.turn);
        p.lens = photo::product(wide(c.projection), p.change.lens);
        p.both = photo::product(p.view, p.lens);
        Mat back{};
        if (!scene_motion::invert(wide(c.projection), &back)) {
            p.scene = false;
            continue;
        }
        p.carry = photo::product(photo::product(back, p.change.turn), p.lens);
        if (!scene_motion::invert(p.carry, &p.carry_back)) p.scene = false;
        for (size_t i = 0; i < 16; ++i) p.projection[i] = float(p.lens[i]);
        for (size_t r = 0; r < 4; ++r)
            for (size_t col = 0; col < 4; ++col) p.clip[r * 4 + col] = p.both[col * 4 + r];
    }
}

// The draw's numbers as the photo's camera has them. False: they stay.
bool Between::turn_photo(Op& op, int32_t index) {
    const PhotoCamera& p = photo_cameras_[size_t(index)];
    if (!p.scene || op.facts.pretransformed) return false;
    const auto now = op.call.vertex_constants;
    vertex_constants_.resize(now.size());
    if (!now.empty()) std::memcpy(vertex_constants_.data(), now.data(), now.size());
    const auto& layout = op.call.vertex_program->layout;
    if (op.facts.vertex_shader) {
        const auto clip = clip_registers_.find(op.call.vertex_program->identity);
        if (clip == clip_registers_.end() || clip->second.at < 0) {
            ++photo_seen_.stuck;
            return false;
        }
        Mat carry{};
        for (size_t r = 0; r < 4; ++r)
            for (size_t c = 0; c < 4; ++c) carry[r * 4 + c] = p.carry[c * 4 + r];
        photo::carry_rows(vertex_constants_.data() + size_t(clip->second.at) * kRegister, carry);
        for (const auto& s : layout)
            if (Slot(s.slot) == Slot::clip_planes)
                for (size_t k = 0; k < s.count; ++k) photo::turn_plane(vertex_constants_.data() + s.offset + k * kRegister, p.carry_back);
        ++photo_seen_.turned;
        return true;
    }
    const Mat world = wide(op.facts.world);
    for (const auto& s : layout) {
        std::byte* const out = vertex_constants_.data() + s.offset;
        switch (Slot(s.slot)) {
        case Slot::world_view_projection: put_columns(out, product(world, p.both), 4); break;
        case Slot::world_view: put_columns(out, product(world, p.view), 3); break;
        case Slot::view: put_columns(out, p.view, 3); break;
        case Slot::projection: put_columns(out, p.lens, 4); break;
        case Slot::normal: photo::turn_normals(out, p.change); break;
        case Slot::eye_planes:
            for (size_t k = 0; k < s.count; ++k) photo::turn_plane(out + k * kRegister, p.change.back);
            break;
        case Slot::lighting:
            for (size_t light = 0; light < d3d9::detail::lighting_registers / d3d9::detail::light_registers - 1; ++light) {
                std::byte* const at = out + (6 + light * d3d9::detail::light_registers) * kRegister;
                photo::turn_point(at + 3 * kRegister, p.change.turn, true);
                photo::turn_point(at + 4 * kRegister, p.change.rotation, false);
            }
            break;
        case Slot::texture_matrix:
            // (What lies on the world by where the camera sees it, a shore's foam or a shadow: it stays there.)
            if (op.facts.made_coords >> s.first & 1) put_columns(out, photo::product(p.change.back, photo::from_columns(out, 4)), 4);
            break;
        default: break;
        }
    }
    ++photo_seen_.turned;
    return true;
}

uint32_t Between::run(Step& step, float at, bool textures_only) {
    uint32_t result = 0;
    const bool photo = photo_ && !textures_only && at >= 1;
    if (photo) begin_photo(step);
    const Step& old = before_last();
    const bool whole = at >= 1;
    sights_.resize(step.cameras.size());
    for (Sight& s : sights_) s.seen = s.looks = false;
    bool scene_drawn = false;
    for (size_t n = 0; n < step.count; ++n) {
        Op& op = step.ops[n];
        if (textures_only && op.facts.picture) continue;
        uint32_t status = 0;
        if (op.is_clear) {
            if (before_clear_) before_clear_(op.call.targets, op.rects, op.flags);
            inner_->set_part_view(op.part_view);
            status = inner_->clear(op.call.targets, op.rects, op.flags, op.argb, op.z, op.stencil);
            result = result ? result : status;
            continue;
        }
        const Camera* const camera = op.camera >= 0 ? &step.cameras[size_t(op.camera)] : nullptr;
        const bool seen = photo && op.facts.picture && op.facts.kind == Kind::Scene && camera && photo_cameras_[size_t(op.camera)].scene;
        if (before_ && op.facts.picture) {
            static constexpr Mat kNone{};
            if (seen) {
                Facts facts = op.facts;
                facts.projection = photo_cameras_[size_t(op.camera)].projection;
                before_(facts, op.call, photo_cameras_[size_t(op.camera)].clip);
            } else {
                before_(op.facts, op.call, camera ? clip_at(*camera, op.camera, at) : kNone);
            }
        }
        auto plan = op.facts.plan;
        if (photo && op.facts.picture && op.facts.kind != Kind::Scene && !photo_->signs && scene_drawn) plan.skip = true;
        scene_drawn |= op.facts.picture && op.facts.kind == Kind::Scene;
        if (!whole && op.facts.kind == Kind::Plane && op.partner >= 0 && op.mix != Mix::Alone)
            plan.view = between(old.ops[size_t(op.partner)].facts.plan.view, plan.view, at);
        inner_->plan(plan);
        // (Its own again whatever happens: a draw may throw, and the next picture starts from these.)
        struct Kept {
            d3d9::DrawCall& call;
            std::span<const std::byte> vertex = call.vertex_constants, pixel = call.pixel_constants, places = {};
            d3d9::VertexStream* moved = nullptr;
            std::optional<std::array<d3d9::SamplerState, d3d9::pixel_samplers>> samplers = {};
            ~Kept() {
                if (samplers) call.samplers = *samplers;
                call.vertex_constants = vertex, call.pixel_constants = pixel;
                if (moved) moved->bytes = places;
            }
        } kept{op.call};
        const auto pixel = kept.pixel;
        if (seen && turn_photo(op, op.camera)) {
            op.call.vertex_constants = vertex_constants_;
            // (What the game drew of the world for the water to mirror ends with its own camera's picture, and a broad
            // dark wedge lay on the sea beyond: there it goes on the other way round. Begun anew instead, its sky
            // would meet its black foot in a line of dark dots; a pattern that is no view of the world does begin anew.)
            for (size_t k = 0; op.facts.vertex_shader && k < op.call.textures.size(); ++k) {
                constexpr uint32_t kWrap = 1, kMirror = 2, kClamp = 3, kBorder = 4;
                const auto& image = op.call.textures[k];
                if (!image || !image->description().render_target) continue;
                if (!kept.samplers) kept.samplers = op.call.samplers;
                const bool view = std::ranges::find(photo_views_, image.get()) != photo_views_.end();
                for (uint32_t* const each : {&op.call.samplers[k].address_u, &op.call.samplers[k].address_v})
                    if (*each == kClamp || *each == kBorder || (view && *each == kWrap)) *each = kMirror;
            }
        }
        const Op* const partner = op.partner >= 0 && op.mix == Mix::Moves ? &old.ops[size_t(op.partner)] : nullptr;
        if (!whole && op.mix != Mix::Still) {
            mix_constants(op, partner, camera, step, at);
            op.call.vertex_constants = vertex_constants_;
            if (partner && op.pixel_moves) {
                pixel_constants_.resize(pixel.size());
                mixing::registers(pixel_constants_.data(), partner->call.pixel_constants.data(), pixel.data(), pixel.size(), at);
                op.call.pixel_constants = pixel_constants_;
            }
        }
        if (!whole && op.vertices != Vertices::Own) {
            auto& stream = op.call.streams[element_at(op.call, kPosition)->stream];
            if (op.vertices == Vertices::Body) mix_body(op, old.ops[size_t(op.partner)], at);
            else mix_vertices(op, old.ops[size_t(op.partner)], at);
            kept.places = std::exchange(stream.bytes, std::span<const std::byte>(mixed_)), kept.moved = &stream;
        }
        status = inner_->draw(op.call);
        result = result ? result : status;
    }
    return result;
}

}  // namespace qilin::host
