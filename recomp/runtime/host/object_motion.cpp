#include "object_motion.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <span>
#include <utility>

#include "d3d9_program_keys.hpp"

namespace qilin::host {

namespace d3d9 = pirates::d3d9;
using d3d9::detail::Slot;

namespace {

constexpr uint32_t kMotionFormat = 113;   // D3DFMT_A16B16G16R16F
constexpr uint32_t kCoverFormat = 21;     // D3DFMT_A8R8G8B8
constexpr uint32_t kClearTarget = 1;      // D3DCLEAR_TARGET
constexpr uint32_t kOne = 2, kSourceAlpha = 5, kInverseSourceAlpha = 6;  // D3DBLEND
constexpr uint32_t kLessEqual = 4;        // D3DCMPFUNC
constexpr uint32_t kColour = 7, kAlpha = 8;  // D3DCOLORWRITEENABLE
constexpr uint32_t kFloat3 = 2, kFloat4 = 3;  // D3DDECLTYPE
constexpr float kFarthest = 0.25f;        // of the picture's width: further back than that is no motion, but a jump
constexpr size_t kMostDraws = 8000;       // in a picture

uint64_t key_of(const ObjectMotion::Facts& facts, const d3d9::DrawCall& call) {
    uint64_t h = 0xCBF29CE484222325ull;
    const auto add = [&](uint64_t v) { h = (h ^ v) * 0x100000001B3ull, h ^= h >> 29; };
    add(facts.object);
    add(call.vertex_program->identity);
    add(facts.particles ? 0 : call.vertex_count);
    // (Without an object it has to be the same buffer.)
    if (!facts.object) add(call.streams[0].identity);
    return h;
}

bool covers(const d3d9::OutputState& o) { return !o.blend || (o.source_blend == kSourceAlpha && o.destination_blend == kInverseSourceAlpha); }

// The block of a program's variant from the program's own. A part that the variant has twice is this picture's first, and
// then the last one's.
bool repack(std::vector<std::byte>& to, const d3d9::Program& program, const d3d9::Program& variant,
            std::span<const std::byte> now, std::span<const std::byte> before, const std::array<float, 4>& scale) {
    to.assign(variant.constant_bytes, std::byte{});
    for (size_t k = 0; k < variant.layout.size(); ++k) {
        const auto& part = variant.layout[k];
        if (Slot(part.slot) == Slot::motion_scale) {
            std::memcpy(to.data() + part.offset, scale.data(), sizeof scale);
            continue;
        }
        const auto same = [&](const d3d9::ConstantSlot& s) { return s.slot == part.slot && s.first == part.first; };
        const auto from = std::ranges::find_if(program.layout, same);
        if (from == program.layout.end() || from->count != part.count) return false;
        const bool again = std::any_of(variant.layout.begin(), variant.layout.begin() + std::ptrdiff_t(k), same);
        const auto bytes = again ? before : now;
        if (from->offset + size_t(part.count) * 16 > bytes.size()) return false;
        std::memcpy(to.data() + part.offset, bytes.data() + from->offset, size_t(part.count) * 16);
    }
    return true;
}

}  // namespace

void ObjectMotion::Picture::clear() {
    for (size_t k = 0; k < count; ++k) items[k].call = {};  // (what it drew with is let go of)
    count = 0;
    store.clear();
    places.clear(), ordinals.clear();
}

void ObjectMotion::clear() {
    for (Picture& p : pictures_) p.clear();
    buffers_.clear();
    images_ = {}, depth_ = {};
    ready_ = false;
}

void ObjectMotion::picture_done() {
    depth_ = {};
    ++turn_;
    current_ = 1 - current_;
    now().clear();
    ready_ = false;
}

void ObjectMotion::drawn(const d3d9::DrawCall& call) {
    if (!std::exchange(ready_, false) || !call.vertex_program || !call.pixel_program) return;
    Picture& picture = now();
    if (picture.count == kMostDraws) return;
    if (picture.count == picture.items.size()) picture.items.emplace_back();
    Item& item = picture.items[picture.count];
    item.facts = facts_;
    item.key = key_of(facts_, call);
    item.surface = surface_of(facts_, call);  // (before its vertices are copied)
    item.ordinal = picture.ordinals[item.key]++;
    item.call = call;
    draw_copy::keep_numbers(item.call, picture.store);
    item.copied = buffers_.changing(item.call, turn_);
    item.range = item.copied ? draw_copy::detach(item.call, picture.store) : draw_copy::Range{};
    picture.places.emplace(Place{item.key, item.ordinal}, picture.count++);
}

void ObjectMotion::forgotten(uint64_t identity) noexcept {
    if (!buffers_.forget(identity, turn_)) return;
    for (Picture& p : pictures_)
        for (size_t k = 0; k < p.count; ++k) {
            Item& item = p.items[k];
            if (item.copied || !draw_copy::reads(item.call, identity)) continue;
            item.range = draw_copy::detach(item.call, p.store);
            item.copied = true;
        }
}

// The triangles it is made of, and whose they are. 0: not known, without a buffer.
uint64_t ObjectMotion::surface_of(const Facts& facts, const d3d9::DrawCall& call) {
    if (!call.streams[0].identity) return 0;
    uint64_t h = 0xCBF29CE484222325ull;
    for (const uint64_t v : {uint64_t(facts.object), call.streams[0].identity, call.index_identity, uint64_t(call.first),
                             uint64_t(call.vertex_count), uint64_t(uint32_t(call.base_vertex))})
        h = (h ^ v) * 0x100000001B3ull, h ^= h >> 29;
    return h;
}

const ObjectMotion::Item* ObjectMotion::partner(const Item& item) {
    Picture& old = before();
    const auto found = old.places.find(Place{item.key, item.ordinal});
    return found == old.places.end() ? nullptr : &old.items[found->second];
}

// The depth and the camera tell its motion.
bool ObjectMotion::stands(const Item& item, const Item* old, const scene_motion::Mat& camera) const {
    const auto& o = item.call.output;
    if (!o.depth_test || !o.depth_write || !item.facts.fixed || item.facts.clip != camera) return false;
    if (!old) return true;
    if (item.facts.moving || old->facts.moving || item.facts.world != old->facts.world) return false;
    return std::ranges::equal(item.call.streams, old->call.streams, [](const d3d9::VertexStream& a, const d3d9::VertexStream& b) {
        return a.stride == b.stride && a.identity == b.identity && a.revision == b.revision && a.bytes.size() == b.bytes.size() &&
               (a.identity || a.bytes.empty() || !std::memcmp(a.bytes.data(), b.bytes.data(), a.bytes.size()));
    });
}

bool ObjectMotion::draw_moved(d3d9::Renderer& renderer, const Item& item, const Item& old, float farthest) {
    const auto& o = item.call.output;
    if (old.call.vertex_constants.size() != item.call.vertex_constants.size()) return false;
    const bool covering = o.blend && !o.depth_write;
    const auto& program = *item.call.vertex_program;
    const auto vertex = program.motion ? program.motion(false) : nullptr;
    const auto pixel = item.call.pixel_program->motion ? item.call.pixel_program->motion(covering) : nullptr;
    if (!vertex || !pixel || !item.call.placement) return false;

    d3d9::DrawCall call = item.call;
    call.targets = {};
    call.targets.color[0] = images_.motion, call.targets.depth = depth_;
    call.vertex_program = vertex, call.pixel_program = pixel;
    call.output = {};
    call.output.depth_write = false, call.output.depth_compare = kLessEqual;
    call.output.cull = o.cull;
    call.output.depth_bias = o.depth_bias, call.output.slope_scale_depth_bias = o.slope_scale_depth_bias;
    const std::array<float, 4> scale{call.placement->width / 2, call.placement->height / -2, farthest * farthest, 0};
    if (!repack(vertex_constants_, program, *vertex, item.call.vertex_constants, old.call.vertex_constants, scale) ||
        !repack(pixel_constants_, *item.call.pixel_program, *pixel, item.call.pixel_constants, {}, scale))
        return false;
    call.vertex_constants = vertex_constants_, call.pixel_constants = pixel_constants_;

    // Where its vertices were: in the last picture's own copy, if it is of as many; else where they are.
    const auto* const place = draw_copy::element_at(item.call, 0);
    if (!place) return false;
    if (vertex->place_before < 16) {
        elements_.assign(call.elements.begin(), call.elements.end());
        auto last = *place;
        last.location = vertex->place_before;
        const auto* const was = draw_copy::element_at(old.call, 0);
        const auto& stream = item.call.streams[place->stream];
        if (item.copied && old.copied && was && *was == *place && item.range.count == old.range.count &&
            (place->type == kFloat3 || place->type == kFloat4) && !item.facts.particles) {
            const auto& then = old.call.streams[was->stream];
            const auto spare = std::ranges::find_if(call.streams, [](const d3d9::VertexStream& s) { return s.bytes.empty(); });
            if (then.stride == stream.stride && then.bytes.size() == stream.bytes.size() && spare != call.streams.end()) {
                *spare = then;
                last.stream = uint8_t(spare - call.streams.begin());
            }
        }
        elements_.push_back(last);
        call.elements = elements_;
    }
    return renderer.draw(call) == 0;
}

void ObjectMotion::draw_cover(d3d9::Renderer& renderer, const Item& item) {
    d3d9::DrawCall call = item.call;
    const bool light = item.call.output.source_blend == kOne;  // (its alpha says nothing)
    call.targets.color = {};
    call.targets.color[0] = images_.cover, call.targets.depth = depth_;
    auto& o = call.output;
    o.depth_write = false, o.stencil = false;
    o.separate_alpha_blend = true, o.blend_op = o.blend_op_alpha = 1;
    o.source_blend = o.destination_blend = kOne;
    o.source_blend_alpha = kOne, o.destination_blend_alpha = kInverseSourceAlpha;
    o.color_write = light ? kColour : kAlpha;
    if (renderer.draw(call)) ++counts_.refused;
}

ObjectMotion::Images ObjectMotion::draw(d3d9::Renderer& renderer, const d3d9::Targets& scene, uint32_t width,
                                        uint32_t height, const scene_motion::Mat& camera) {
    const auto make = [&](d3d9::ImageView& view, uint32_t format) {
        if (view.image && view.image->description().width == width && view.image->description().height == height) return true;
        view.image = renderer.create_image({.width = width, .height = height, .format = format, .render_target = true});
        return bool(view.image);
    };
    if (!make(images_.motion, kMotionFormat) || !make(images_.cover, kCoverFormat)) {
        images_ = {};
        return {};
    }
    depth_ = scene.depth;
    d3d9::Targets targets;
    const d3d9::Rect whole{0, 0, int32_t(width), int32_t(height)};
    for (const auto& view : {images_.motion, images_.cover}) {
        targets.color[0] = view;
        if (renderer.clear(targets, {&whole, 1}, kClearTarget, 0, 1, 0)) return {};
    }
    ++counts_.pictures;
    const auto start = std::chrono::steady_clock::now();
    const Picture& picture = now();
    const float farthest = kFarthest * float(width);
    bool covered = false;
    // (Land is drawn a texture at a time, each added to what the same triangles have put there: no light over it, but a
    // surface as solid as any.)
    solid_.clear();
    for (size_t k = 0; k < picture.count; ++k)
        if (const Item& item = picture.items[k]; item.surface && item.call.output.depth_write && !item.facts.particles) solid_.insert(item.surface);
    const auto cover = [&](const Item& item) {
        const auto& o = item.call.output;
        return item.facts.particles || (o.blend && !o.depth_write && o.destination_blend == kOne && !solid_.contains(item.surface));
    };
    for (size_t k = 0; k < picture.count; ++k) {
        const Item& item = picture.items[k];
        const auto& o = item.call.output;
        if (!(item.call.targets.depth == scene.depth) || !(item.call.targets.color[0] == scene.color[0])) continue;
        if (o.stencil || !(o.color_write & kColour)) continue;
        ++counts_.draws;
        if (cover(item)) {
            covered = true;
            continue;
        }
        if (!covers(o) && !o.depth_write) continue;
        const Item* const old = partner(item);
        if (stands(item, old, camera)) ++counts_.still;
        else if (!old) ++counts_.alone;
        else if (draw_moved(renderer, item, *old, farthest)) ++counts_.moved;
        else ++counts_.refused;
    }
    if (covered)
        for (size_t k = 0; k < picture.count; ++k) {
            const Item& item = picture.items[k];
            if (!cover(item) || !(item.call.targets.depth == scene.depth) || !(item.call.targets.color[0] == scene.color[0])) continue;
            if (!item.call.output.stencil && (item.call.output.color_write & kColour)) draw_cover(renderer, item), ++counts_.covers;
        }
    counts_.ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    Images done = images_;
    if (!covered) done.cover = {};
    return done;
}

}  // namespace qilin::host
