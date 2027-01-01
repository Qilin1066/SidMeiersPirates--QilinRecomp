#include "d3d9_scene_effects.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <utility>

#include "d3d9_code.hpp"

namespace pirates::d3d9 {

using namespace detail;
namespace op = spv::op;
namespace glsl = spv::glsl;

namespace {

constexpr std::uint32_t vertex_index = 42; // BuiltIn VertexIndex
constexpr std::uint32_t argb = 21;         // D3DFMT_A8R8G8B8
constexpr std::uint32_t zero = 1, one = 2, source_color = 3; // D3DBLEND
constexpr float reach = 0.06f;            // Of the picture's height: how far around a pixel is looked.

ProgramRef done(Code& code, Uniforms& block, ProgramStage stage, std::uint32_t samplers, std::uint64_t identity) {
    BuiltProgram result;
    result.program = std::make_shared<Program>();
    result.program->stage = stage;
    block.finish(result);
    result.program->spirv = code.finish();
    result.program->sampler_mask = samplers;
    result.program->identity = identity;
    return result.program;
}

// One triangle over the whole target.
ProgramRef make_vertex() {
    Code c(ProgramStage::vertex);
    Uniforms block(c, 0);
    const Id index = c.b.load(c.i32, c.builtin(spv::Storage::Input, c.i32, vertex_index));
    const auto corner = [&](int which, float there) {
        return c.select(c.b.op(op::IEqual, c.boolean, {index, c.b.c_int(which)}), c.num(there), c.num(-1));
    };
    c.store(c.builtin(spv::Storage::Output, c.v4, spv::builtin::Position),
            c.join({corner(1, 3), corner(2, 3), c.num(0), c.num(1)}));
    return done(c, block, ProgramStage::vertex, 0, 0x7368616465000001u);
}

// What both pixel programs need of the scene.
struct Scene {
    explicit Scene(Code& code) : c(code), block(code, 1) {
        member = block.add(Slot::floats, 3);
        depth = c.b.load(c.b.t_sampler2d(), c.b.sampler(c.b.t_sampler2d(), 0, 2));
        lens = block.load(member, 0);   // depth = x + y / distance; 1 / the scales across and down
        size = block.load(member, 1);   // Width and height; where the shade begins and ends to fade.
        amount = block.load(member, 2); // Strength; reach in pixels.
        at = c.xy(c.load(c.builtin(spv::Storage::Input, c.v4, spv::builtin::FragCoord), 4)); // (n + 0.5)
    }
    Val fetch(Id sampler, Val place) {
        const auto inside = c.call(glsl::FMax, c.call(glsl::FMin, place, c.sub(c.xy(size), c.num(0.5f))), c.num(0.5f, 2));
        const Id texel = c.b.op(op::ConvertFToS, c.b.t_ivec(2), {inside.id});
        return {c.b.op(op::ImageFetch, c.v4, {c.b.op(op::Image, c.b.t_image2d(), {sampler}), texel, 2, c.b.c_int(0)}), 4};
    }
    Val distance(Val place) {
        const auto there = c.lane(fetch(depth, place), 0);
        return c.div(c.lane(lens, 1), c.call(glsl::FMin, c.sub(there, c.lane(lens, 0)), c.num(-1e-7f)));
    }
    Val point(Val place, Val far_away) {
        const auto across = c.sub(c.mul(c.div(place, c.xy(size)), c.num(2)), c.num(1, 2));
        return c.join({c.mul(c.mul(across, c.pick(lens, 0x0e, 2)), far_away), far_away});
    }
    Val point(Val place) { return point(place, distance(place)); }

    Code& c;
    Uniforms block;
    std::uint32_t member{};
    Id depth{};
    Val lens, size, amount, at;
};

// How much of the half of space above each pixel is free, 0 to 1.
ProgramRef make_find(std::uint32_t samples) {
    Code c(ProgramStage::pixel);
    Scene s(c);
    const auto here = s.point(s.at);
    const auto z = c.lane(here, 2);
    // The surface's slope from the nearer neighbour of two each way: the other may lie on something else.
    const auto slope = [&](float x, float y) {
        const auto after = c.sub(s.point(c.add(s.at, c.vec({x, y}))), here);
        const auto before = c.sub(here, s.point(c.sub(s.at, c.vec({x, y}))));
        return c.select(c.compare(op::FOrdLessThan, c.call(glsl::FAbs, c.lane(after, 2)), c.call(glsl::FAbs, c.lane(before, 2))),
                        after, before);
    };
    const auto across = slope(1, 0), down = slope(0, 1);
    const auto facing = c.normalize({c.b.ext(glsl::Cross, c.v3, {across.id, down.id}), 3});
    const auto normal = c.select(c.compare(op::FOrdGreaterThan, c.lane(facing, 2), c.num(0)), c.neg(facing), facing);
    // Each pixel of four by four looks another way; laying it on takes the average of them.
    const auto cell = c.sub(s.at, c.mul(c.call(glsl::Floor, c.mul(s.at, c.num(0.25f))), c.num(4)));
    const auto turn = c.mul(c.add(c.mul(c.call(glsl::Floor, c.lane(cell, 0)), c.num(4)), c.call(glsl::Floor, c.lane(cell, 1))),
                            c.num(6.2831853f / 16));
    const auto pixels = c.lane(s.amount, 1);
    const auto world = c.mul(c.mul(c.mul(c.div(pixels, c.lane(s.size, 1)), c.num(2)), c.lane(s.lens, 3)), z);
    const auto world_squared = c.call(glsl::FMax, c.call(glsl::FAbs, c.mul(world, world)), c.num(1e-12f));
    Val sum = c.num(0);
    for (std::uint32_t i = 0; i < samples; ++i) {
        const float part = (static_cast<float>(i) + 0.5f) / static_cast<float>(samples);
        const auto angle = c.add(turn, c.num(2.3999632f * static_cast<float>(i)));
        const auto away = c.mul(c.join({c.call(glsl::Cos, angle), c.call(glsl::Sin, angle)}), c.mul(pixels, c.num(std::sqrt(part))));
        const auto to = c.sub(s.point(c.add(s.at, away)), here);
        const auto squared = c.dot(to, to);
        const auto near_by = c.saturate(c.sub(c.num(1), c.div(squared, world_squared)));
        const auto above = c.sub(c.dot(to, normal), c.mul(z, c.num(0.0015f)));
        const auto lean = c.saturate(c.mul(above, c.inverse_sqrt(c.max(squared, 1e-12f))));
        sum = c.add(sum, c.mul(near_by, lean));
    }
    const auto free_part = c.saturate(c.sub(c.num(1), c.mul(c.mul(sum, c.num(4.0f / static_cast<float>(samples))), c.lane(s.amount, 0))));
    // Nothing far away, where the game's haze lies over it all.
    const auto way = c.saturate(c.div(c.sub(z, c.lane(s.size, 2)), c.sub(c.lane(s.size, 3), c.lane(s.size, 2))));
    const auto shade = c.mix(free_part, c.num(1), way);
    c.store(c.output(0), c.splat(shade, 4));
    return done(c, s.block, ProgramStage::pixel, 1, 0x7368616465000100u + samples);
}

ProgramRef make_lay() {
    Code c(ProgramStage::pixel);
    Scene s(c);
    const Id shade = c.b.load(c.b.t_sampler2d(), c.b.sampler(c.b.t_sampler2d(), 0, 3));
    const auto z = s.distance(s.at);
    const auto least = c.div(c.num(40), c.max(c.call(glsl::FAbs, z), 1e-6f));
    Val sum = c.num(0), weights = c.num(1e-4f);
    for (int y = -2; y < 2; ++y) {
        for (int x = -2; x < 2; ++x) {
            const auto place = c.add(s.at, c.vec({static_cast<float>(x), static_cast<float>(y)}));
            const auto apart = c.call(glsl::FAbs, c.sub(s.distance(place), z));
            const auto weight = c.saturate(c.sub(c.num(1), c.mul(apart, least)));
            sum = c.add(sum, c.mul(weight, c.lane(s.fetch(shade, place), 0)));
            weights = c.add(weights, weight);
        }
    }
    c.store(c.output(0), c.splat(c.div(c.add(sum, c.num(1e-4f)), weights), 4));
    return done(c, s.block, ProgramStage::pixel, 3, 0x7368616465000002u);
}

// Nine texels in a row, each by how bright it is above a limit. Constants: the size; the step; the limit's start and slope.
ProgramRef make_spread() {
    Code c(ProgramStage::pixel);
    Uniforms block(c, 1);
    const auto member = block.add(Slot::floats, 2);
    const Id image = c.b.op(op::Image, c.b.t_image2d(), {c.b.load(c.b.t_sampler2d(), c.b.sampler(c.b.t_sampler2d(), 0, 2))});
    const auto where = block.load(member, 0);
    const auto limit = block.load(member, 1);
    const auto at = c.xy(c.load(c.builtin(spv::Storage::Input, c.v4, spv::builtin::FragCoord), 4));
    constexpr std::array<float, 5> parts{0.2042f, 0.1802f, 0.1238f, 0.0663f, 0.0276f};
    Val sum{};
    for (int i = -4; i <= 4; ++i) {
        const auto place = c.add(at, c.mul(c.pick(where, 0x0e, 2), c.num(static_cast<float>(i))));
        const auto inside = c.call(glsl::FMax, c.call(glsl::FMin, place, c.sub(c.xy(where), c.num(0.5f))), c.num(0.5f, 2));
        const Id texel = c.b.op(op::ConvertFToS, c.b.t_ivec(2), {inside.id});
        const auto color = c.xyz({c.b.op(op::ImageFetch, c.v4, {image, texel, 2, c.b.c_int(0)}), 4});
        const auto light = c.dot(color, c.vec({0.299f, 0.587f, 0.114f}));
        const auto much = c.saturate(c.add(c.lane(limit, 1), c.mul(light, c.lane(limit, 0))));
        const auto part = c.mul(c.mul(color, much), c.num(parts[static_cast<std::size_t>(std::abs(i))]));
        sum = sum.id ? c.add(sum, part) : part;
    }
    c.store(c.output(0), c.join({sum, c.num(1)}));
    return done(c, block, ProgramStage::pixel, 1, 0x7368616465000003u);
}

ProgramRef make_glow() {
    Code c(ProgramStage::pixel);
    Uniforms block(c, 1);
    const auto member = block.add(Slot::floats, 1);
    const Id image = c.b.load(c.b.t_sampler2d(), c.b.sampler(c.b.t_sampler2d(), 0, 2));
    const auto with = block.load(member, 0);
    const auto at = c.mul(c.xy(c.load(c.builtin(spv::Storage::Input, c.v4, spv::builtin::FragCoord), 4)), c.xy(with));
    const Val color{c.b.op(op::ImageSampleExplicitLod, c.v4, {image, at.id, 2, c.num(0).id}), 4};
    c.store(c.output(0), c.mul(color, c.lane(with, 2)));
    return done(c, block, ProgramStage::pixel, 1, 0x7368616465000004u);
}

// What is fetched of a film, held within it. Constants: its size and where its part begins in it; where that goes, and
// how many of its pixels one of the picture's is.
struct Film {
    explicit Film(Code& code) : c(code), block(code, 1) {
        const auto member = block.add(Slot::floats, 2);
        image = c.b.op(op::Image, c.b.t_image2d(), {c.b.load(c.b.t_sampler2d(), c.b.sampler(c.b.t_sampler2d(), 0, 2))});
        size = block.load(member, 0);
        where = block.load(member, 1);
        at = c.xy(c.load(c.builtin(spv::Storage::Input, c.v4, spv::builtin::FragCoord), 4));
    }
    Val fetch(Val place) {
        const auto inside = c.call(glsl::FMax, c.call(glsl::FMin, place, c.sub(c.xy(size), c.num(0.5f))), c.num(0.5f, 2));
        const Id texel = c.b.op(op::ConvertFToS, c.b.t_ivec(2), {inside.id});
        return c.xyz({c.b.op(op::ImageFetch, c.v4, {image, texel, 2, c.b.c_int(0)}), 4});
    }
    ProgramRef done(std::uint64_t identity) { return pirates::d3d9::done(c, block, ProgramStage::pixel, 1, identity); }

    Code& c;
    Uniforms block;
    Id image{};
    Val size, where, at;
};

ProgramRef make_clean() {
    Code c(ProgramStage::pixel);
    Film film(c);
    const auto here = film.fetch(film.at);
    // More at the sides of its squares of eight by eight.
    const auto in_square = c.sub(c.add(film.at, c.pick(film.size, 0x0e, 2)),
                                 c.mul(c.call(glsl::Floor, c.mul(c.add(film.at, c.pick(film.size, 0x0e, 2)), c.num(0.125f))), c.num(8)));
    const auto from_side = c.sub(c.num(4), c.call(glsl::FAbs, c.sub(in_square, c.num(4)))); // 0.5 at it, 3.5 in the middle
    const auto nearest = c.call(glsl::FMin, c.lane(from_side, 0), c.lane(from_side, 1));
    const auto beside = c.saturate(c.sub(c.num(1.75f), nearest));
    const auto least = c.div(c.num(1), c.mix(c.num(8.0f / 255), c.num(20.0f / 255), beside));
    Val sum = here;
    Val weights = c.num(1);
    for (int y = -2; y <= 2; ++y) {
        for (int x = -2; x <= 2; ++x) {
            if (!x && !y) {
                continue;
            }
            const auto there = film.fetch(c.add(film.at, c.vec({static_cast<float>(x), static_cast<float>(y)})));
            const auto apart = c.call(glsl::FAbs, c.sub(there, here));
            const auto most = c.call(glsl::FMax, c.lane(apart, 0), c.call(glsl::FMax, c.lane(apart, 1), c.lane(apart, 2)));
            const auto like = c.saturate(c.sub(c.num(1), c.mul(most, least)));
            const auto weight = c.mul(c.mul(like, like), c.num(std::exp(-static_cast<float>(x * x + y * y) / 4)));
            sum = c.add(sum, c.mul(weight, there));
            weights = c.add(weights, weight);
        }
    }
    c.store(c.output(0), c.join({c.div(sum, weights), c.num(1)}));
    return film.done(0x7368616465000005u);
}

ProgramRef make_enlarge() {
    Code c(ProgramStage::pixel);
    Film film(c);
    const auto place = c.sub(c.mul(c.sub(film.at, c.xy(film.where)), c.pick(film.where, 0x0e, 2)), c.num(0.5f));
    const auto first = c.call(glsl::Floor, place);
    const auto part = c.sub(place, first);
    // The cubic through its two middle values, with the slopes of their neighbours.
    const auto square = c.mul(part, part), cube = c.mul(square, part);
    const std::array<Val, 4> parts{
        c.mul(c.num(0.5f), c.sub(c.sub(c.mul(c.num(2), square), cube), part)),
        c.mul(c.num(0.5f), c.add(c.sub(c.mul(c.num(3), cube), c.mul(c.num(5), square)), c.num(2))),
        c.mul(c.num(0.5f), c.add(c.sub(c.mul(c.num(4), square), c.mul(c.num(3), cube)), part)),
        c.mul(c.num(0.5f), c.sub(cube, square))};
    Val sum{}, low{}, high{};
    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 4; ++x) {
            const auto texel = film.fetch(c.add(first, c.vec({static_cast<float>(x) - 0.5f, static_cast<float>(y) - 0.5f})));
            const auto weight = c.mul(c.lane(parts[static_cast<std::size_t>(x)], 0), c.lane(parts[static_cast<std::size_t>(y)], 1));
            const auto add = c.mul(weight, texel);
            sum = sum.id ? c.add(sum, add) : add;
            if ((x == 1 || x == 2) && (y == 1 || y == 2)) {
                low = low.id ? c.call(glsl::FMin, low, texel) : texel;
                high = high.id ? c.call(glsl::FMax, high, texel) : texel;
            }
        }
    }
    c.store(c.output(0), c.join({c.call(glsl::FMax, c.call(glsl::FMin, sum, high), low), c.num(1)}));
    return film.done(0x7368616465000006u);
}

// A draw of the one triangle into the first pixels of a target.
DrawCall over(const ImageView& target, std::uint32_t width, std::uint32_t height, const ProgramRef& vertex,
              const ProgramRef& pixel, std::span<const float> constants) {
    DrawCall call;
    call.targets.color[0] = target;
    call.viewport.width = width;
    call.viewport.height = height;
    call.scissor = Rect{0, 0, static_cast<std::int32_t>(width), static_cast<std::int32_t>(height)};
    call.output.depth_test = call.output.depth_write = false;
    call.output.cull = 1;
    call.primitive = 4;
    call.vertex_count = 3;
    call.vertex_program = vertex;
    call.pixel_program = pixel;
    call.pixel_constants = std::as_bytes(constants);
    return call;
}

} // namespace

bool CornerShade::draw(Renderer& renderer, const Targets& scene, std::uint32_t width, std::uint32_t height,
                       std::span<const float, 16> p, std::uint32_t samples, float strength) {
    const auto& color = scene.color[0];
    if (!color.image || !scene.depth.image || !width || !height) return false;
    // z' = z m22 + m32 and w' = z m23: nothing else is a camera's.
    if (std::abs(std::abs(p[11]) - 1) > 1e-3f || std::abs(p[15]) > 1e-3f || p[0] == 0 || p[5] == 0) return false;
    const float depth_far = p[10] * p[11], depth_near = p[14];
    if (!(depth_near < 0) || !(depth_far > 0.5f)) return false;
    const float farthest = depth_far > 1.000001f ? depth_near / (1 - depth_far) : 1e9f;

    samples = std::clamp(samples, 1u, 32u);
    if (!vertex_) vertex_ = make_vertex();
    if (!lay_) lay_ = make_lay();
    if (!find_ || samples_ != samples) find_ = make_find(samples), samples_ = samples;
    if (!shade_.image || shade_.image->description().width != width || shade_.image->description().height != height) {
        shade_.image = renderer.create_image({.width = width, .height = height, .format = argb, .render_target = true});
        if (!shade_.image) return false;
    }
    const std::array<float, 12> constants{depth_far, depth_near, 1 / std::abs(p[0]), 1 / std::abs(p[5]),
                                          static_cast<float>(width), static_cast<float>(height), farthest * 0.6f, farthest * 0.95f,
                                          strength, std::max(reach * static_cast<float>(height), 3.0f), 0, 0};
    auto call = over(shade_, width, height, vertex_, find_, constants);
    call.reads_depth = true;
    call.textures[0] = scene.depth.image;
    if (renderer.draw(call)) return false;
    call.targets.color[0] = color;
    call.pixel_program = lay_;
    call.textures[1] = shade_.image;
    call.output.blend = true;
    call.output.source_blend = zero;
    call.output.destination_blend = source_color;
    call.output.color_write = 7;
    return !renderer.draw(call);
}

bool SceneGlow::draw(Renderer& renderer, const ImageView& color, std::uint32_t width, std::uint32_t height, float strength) {
    if (!color.image || width < 16 || height < 16) return false;
    if (!vertex_) vertex_ = make_vertex();
    if (!spread_) spread_ = make_spread();
    if (!lay_) lay_ = make_glow();
    const auto w = [&](std::size_t i) { return width / (i ? 4 : 2); };
    const auto h = [&](std::size_t i) { return height / (i ? 4 : 2); };
    for (std::size_t i = 0; i < images_.size(); ++i) {
        auto& image = images_[i].image;
        if (image && image->description().width == w(i) && image->description().height == h(i)) continue;
        image = renderer.create_image({.width = w(i), .height = h(i), .format = argb, .render_target = true});
        if (!image) return false;
    }
    const auto whole = [](std::uint32_t across, std::uint32_t down) {
        return Rect{0, 0, static_cast<std::int32_t>(across), static_cast<std::int32_t>(down)};
    };
    if (renderer.copy_image(color, whole(width, height), images_[0], whole(w(0), h(0)), CopyFilter::linear) ||
        renderer.copy_image(images_[0], whole(w(0), h(0)), images_[1], whole(w(1), h(1)), CopyFilter::linear)) {
        return false;
    }
    const auto across = static_cast<float>(w(1)), down = static_cast<float>(h(1));
    // As wide at every size the scene is drawn at.
    const float step = std::max(down / 150, 1.0f);
    const std::array<float, 8> first{across, down, step, 0, 2.5f, -1.5f, 0, 0}, second{across, down, 0, step, 0, 1, 0, 0};
    auto call = over(images_[2], w(1), h(1), vertex_, spread_, first);
    call.textures[0] = images_[1].image;
    if (renderer.draw(call)) return false;
    call.targets.color[0] = images_[1];
    call.textures[0] = images_[2].image;
    call.pixel_constants = std::as_bytes(std::span(second));
    if (renderer.draw(call)) return false;
    const std::array<float, 4> last{1 / static_cast<float>(width), 1 / static_cast<float>(height), strength, 0};
    call = over(color, width, height, vertex_, lay_, last);
    call.textures[0] = images_[1].image;
    call.samplers[0].address_u = call.samplers[0].address_v = 3; // D3DTADDRESS_CLAMP
    call.samplers[0].magnify = call.samplers[0].minify = 2;      // D3DTEXF_LINEAR
    call.output.blend = true;
    call.output.source_blend = call.output.destination_blend = one;
    call.output.color_write = 7;
    return !renderer.draw(call);
}

bool FilmEnlarger::draw(Renderer& renderer, const ImageView& film, const Rect& part, const ImageView& picture, const Rect& place,
                        bool clean) {
    constexpr std::uint32_t solid = 22; // D3DFMT_X8R8G8B8
    const auto wide = part.right - part.left, high = part.bottom - part.top;
    const auto across = place.right - place.left, down = place.bottom - place.top;
    if (wide <= 0 || high <= 0 || across < wide || down < high || (across == wide && down == high && !clean)) return false;
    const auto width = static_cast<std::uint32_t>(wide), height = static_cast<std::uint32_t>(high);
    for (std::size_t i = 0; i < (clean ? 2u : 1u); ++i) {
        auto& image = images_[i].image;
        if (image && image->description().width == width && image->description().height == height) continue;
        image = renderer.create_image({.width = width, .height = height, .format = solid, .render_target = true});
        if (!image) return false;
    }
    if (renderer.copy_image(film, part, images_[0], {0, 0, wide, high}, CopyFilter::point)) return false;
    if (!vertex_) vertex_ = make_vertex();
    if (!enlarge_) enlarge_ = make_enlarge();
    const auto w = static_cast<float>(wide), h = static_cast<float>(high);
    if (clean) {
        if (!clean_) clean_ = make_clean();
        const std::array<float, 8> numbers{w, h, static_cast<float>(part.left), static_cast<float>(part.top), 0, 0, 1, 1};
        auto call = over(images_[1], width, height, vertex_, clean_, numbers);
        call.textures[0] = images_[0].image;
        if (renderer.draw(call)) return false;
    }
    const std::array<float, 8> numbers{w, h, 0, 0, static_cast<float>(place.left), static_cast<float>(place.top),
                                       w / static_cast<float>(across), h / static_cast<float>(down)};
    auto call = over(picture, static_cast<std::uint32_t>(across), static_cast<std::uint32_t>(down), vertex_, enlarge_, numbers);
    call.viewport.x = static_cast<std::uint32_t>(place.left);
    call.viewport.y = static_cast<std::uint32_t>(place.top);
    call.scissor = place;
    call.textures[0] = images_[clean ? 1 : 0].image;
    return !renderer.draw(call);
}

} // namespace pirates::d3d9
