// Pictures between two steps, without the game: what reaches the renderer for the draws that were kept.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <random>
#include <span>
#include <utility>
#include <vector>

#include "between.hpp"
#include "body_way.hpp"
#include "mixing.hpp"
#include "turning.hpp"
#include "between_clock.hpp"
#include "d3d9_program_keys.hpp"

using namespace qilin::host;
namespace d3d9 = pirates::d3d9;
using Kind = DrawingCamera::Kind;

// No hook of the game's is called here.
namespace qilin::gen {
const Entry* lookup(uint32_t) { return nullptr; }
}  // namespace qilin::gen

namespace {

int g_failed = 0;
void check(bool good, const char* what, int line) {
    if (!good) ++g_failed, std::printf("line %d: %s\n", line, what);
}
#define CHECK(...) check((__VA_ARGS__), #__VA_ARGS__, __LINE__)
bool near(float a, float b, float slack = 1e-3f) { return std::fabs(a - b) <= slack; }

struct Picture final : d3d9::Image {
    explicit Picture(const d3d9::ImageDesc& d) : desc(d) {}
    const d3d9::ImageDesc& description() const noexcept override { return desc; }
    d3d9::ImageDesc desc;
};
struct Seen {
    std::vector<float> constants, places;
    uint32_t across = 0, down = 0;  // how its second texture goes on past its edges
};
struct Renderer final : d3d9::Renderer {
    bool supports_image(const d3d9::ImageDesc&) const override { return true; }
    std::shared_ptr<d3d9::Image> create_image(const d3d9::ImageDesc& d) override { return std::make_shared<Picture>(d); }
    uint32_t write_image(const d3d9::ImageView&, const d3d9::ImageRegion&, std::span<const std::byte>, uint32_t, uint32_t) override { return 0; }
    uint32_t read_image(const d3d9::ImageView&, std::span<std::byte>) override { return 0; }
    uint32_t copy_image(const d3d9::ImageView&, const d3d9::Rect&, const d3d9::ImageView&, const d3d9::Rect&, d3d9::CopyFilter) override { return 0; }
    uint32_t clear(const d3d9::Targets&, std::span<const d3d9::Rect>, uint32_t, uint32_t, float, uint32_t) override { return ++clears, 0; }
    uint32_t draw(const d3d9::DrawCall& call) override {
        const auto floats = [](std::span<const std::byte> bytes) {
            std::vector<float> v(bytes.size() / 4);
            if (!v.empty()) std::memcpy(v.data(), bytes.data(), v.size() * 4);
            return v;
        };
        if (fails && !--fails) throw std::bad_alloc();
        draws.push_back({floats(call.vertex_constants), floats(call.streams[0].bytes), call.samplers[1].address_u, call.samplers[1].address_v});
        return 0;
    }
    void forget_buffer(uint64_t) noexcept override {}
    void flush() override {}
    std::vector<Seen> draws;
    int clears = 0;
    int fails = 0;  // at that draw from now, by throwing
};

constexpr d3d9::Matrix kOne{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
constexpr d3d9::Matrix kLens{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1.001f, 1, 0, 0, -1.001f, 0};
d3d9::Matrix at(float x, float y, float z) {
    auto m = kOne;
    m[12] = x, m[13] = y, m[14] = z;
    return m;
}

// Draws as the front end makes them, by the fixed function.
struct Game {
    Renderer inner;
    d3d9::PictureRenderer picture{inner};
    Between between;
    d3d9::DrawCall call;
    std::vector<float> vertices = std::vector<float>(9);
    std::array<d3d9::VertexElement, 1> elements{{{0, 0, 2, 0, 0}}};
    d3d9::Matrix view = at(0, 0, 10);
    uint64_t revision = 0;
    bool by_shader = false, particles = false, steady = false, elsewhere = false;
    float time = 0;

    Game() {
        picture.set_picture(640, 480);
        call.targets.color[0].image = picture.create_image({.width = 640, .height = 480, .format = 22, .render_target = true});
        call.targets.depth.image = picture.create_image({.width = 640, .height = 480, .format = 75, .depth_stencil = true});
        auto program = std::make_shared<d3d9::Program>();
        program->constant_bytes = 64, program->identity = 7;
        program->layout.push_back({uint8_t(d3d9::detail::Slot::world_view_projection), 0, 4, 0});
        call.vertex_program = program;
        auto pixel = std::make_shared<d3d9::Program>();
        pixel->stage = d3d9::ProgramStage::pixel, pixel->identity = 8;
        call.pixel_program = pixel;
        call.viewport = {0, 0, 640, 480, 0, 1};
        call.primitive = 4, call.vertex_count = 3;
        between.start(picture);
        between.keep(true);
    }
    void draw(uint32_t object, const d3d9::Matrix& world, Kind kind = Kind::Scene) {
        Between::Facts facts;
        facts.view = kind == Kind::Plane ? kOne : view, facts.projection = kind == Kind::Plane ? kOne : kLens;
        facts.world = world, facts.kind = kind, facts.picture = !elsewhere, facts.object = object;
        const auto clip = scene_motion::clip_matrix(facts.view, facts.projection);
        std::array<float, 16> constants{};
        for (size_t c = 0; c < 4; ++c)
            for (size_t r = 0; r < 4; ++r) {
                double sum = 0;
                for (size_t k = 0; k < 4; ++k) sum += double(world[r * 4 + k]) * clip[c * 4 + k];
                constants[c * 4 + r] = float(sum);
            }
        // As the game's have them: light, time and colours first, which hardly change.
        std::array<float, 32> shader{0.015f, 0.507f, -0.057f, 143.35f + 0.9f * time, 0, 0.02f, 5, 0.04f,
                                     1.3e-5f, 0.4f, 1.67f, 1, 0.459f, 0.694f, 0.851f, 1};
        std::ranges::copy(constants, shader.begin() + 16);
        facts.vertex_shader = by_shader, facts.particles = particles;
        call.vertex_constants = std::as_bytes(by_shader ? std::span<const float>(shader) : std::span<const float>(constants));
        call.elements = elements;
        call.streams[0] = {std::as_bytes(std::span(vertices)), 12, 99, steady ? 1 : ++revision, 0};
        between.next(facts);
        CHECK(between.draw(call) == 0);
        std::ranges::fill(constants, 0.0f), std::ranges::fill(shader, 0.0f);  // (only good for the call)
    }
    // Where the nth draw's middle is in the picture.
    float x(size_t n) const { return inner.draws[n].constants[3] / inner.draws[n].constants[15]; }
    float shader_x(size_t n) const { return inner.draws[n].constants[19] / inner.draws[n].constants[31]; }
    void show(float way) { inner.draws.clear(), (void)between.replay(way); }
};

void steps() {
    Game g;
    g.vertices = {0, 0, 0, 1, 0, 0, 0, 1, 0};
    g.draw(1, at(0, 0, 0)), g.draw(2, at(0, 0, 0)), g.draw(3, at(0, 0, 0));
    CHECK(g.inner.draws.empty());  // kept
    CHECK(g.between.end_step() && !g.between.ready());
    g.view = at(-1, 0, 10);  // the camera moves by one to the right
    g.draw(2, at(0, 0, 0)), g.draw(1, at(2, 0, 0)), g.draw(3, at(50, 0, 0)), g.draw(4, at(1, 0, 0));
    CHECK(g.between.end_step() && g.between.ready() && !g.between.cut());
    g.show(0.5f);
    CHECK(g.inner.draws.size() == 4);
    CHECK(near(g.x(0), -0.05f));  // what stands still, by the camera alone
    CHECK(near(g.x(1), 0.05f));   // halfway, found by its object in another order
    CHECK(near(g.x(2), 4.95f));   // jumped: where the last step has it
    CHECK(near(g.x(3), 0.05f));   // new: the same, the camera between
    g.show(1);
    CHECK(near(g.x(0), -0.1f) && near(g.x(1), 0.1f) && near(g.x(3), 0));
    g.show(0);
    CHECK(near(g.x(0), 0) && near(g.x(1), 0));
    g.show(-0.2f);  // the same way, a little back
    CHECK(near(g.x(0), 0.02f) && near(g.x(1), -0.02f));
}

// The picture is drawn into another image each step: the camera is the same one all the same.
void images_in_turn() {
    Game g;
    const auto other = g.picture.create_image({.width = 640, .height = 480, .format = 22, .render_target = true});
    g.draw(1, at(0, 0, 0));
    (void)g.between.end_step();
    g.call.targets.color[0].image = other;
    g.view = at(-1, 0, 10);
    g.draw(1, at(0, 0, 0)), g.draw(2, at(1, 0, 0));
    CHECK(g.between.end_step() && !g.between.cut());
    for (const float way : {0.25f, 0.5f, 0.75f}) {
        g.show(way);
        CHECK(near(g.x(0), -0.1f * way) && near(g.x(1), 0.1f - 0.1f * way));  // new, and seen by the same camera
    }
    g.call.targets.color[0].image = g.picture.create_image({.width = 640, .height = 480, .format = 22, .render_target = true});
    g.view = {0, 0, -1, 0, 0, 1, 0, 0, 1, 0, 0, 0, 0, 0, 10, 1};
    g.draw(1, at(0, 0, 0));
    (void)g.between.end_step();
    CHECK(g.between.cut());
}

// A vertex shader of the game's: its matrix is found behind constants that look like one, and only then is the camera
// between for what is new, and a jump seen.
void shader_matrices() {
    Game g;
    g.by_shader = true;
    g.draw(1, at(0, 0, 0)), g.draw(2, at(3, 0, 0));
    (void)g.between.end_step();
    g.view = at(-1, 0, 10);
    g.time = 1;
    g.draw(1, at(0, 0, 0)), g.draw(2, at(4, 0, 0)), g.draw(3, at(1, 0, 0));
    (void)g.between.end_step();
    g.show(0.5f);
    CHECK(near(g.shader_x(0), -0.05f) && near(g.shader_x(1), 0.3f) && near(g.shader_x(2), 0.05f));
    for (const Seen& s : g.inner.draws) CHECK(near(s.constants[7], 0.04f) && near(s.constants[14], 0.85f));
    CHECK(g.between.counts().jumped == 0);
    g.draw(1, at(0, 0, 0)), g.draw(2, at(40, 0, 0));
    (void)g.between.end_step();
    CHECK(g.between.counts().jumped == 1);
}

// The photo mode's camera looks past what the water mirrors: that goes on the other way round there, while a pattern
// painted by the game begins anew, as ever; and with the game's own camera nothing is changed.
void photo_water() {
    constexpr uint32_t kWrap = 1, kMirror = 2;
    for (const bool mirrors : {true, false})
        for (const bool photo : {true, false}) {
            Game g;
            g.by_shader = true;
            const auto sea = g.picture.create_image({.width = 512, .height = 512, .format = 22, .render_target = true});
            const auto pixel = std::make_shared<d3d9::Program>(*g.call.pixel_program);
            pixel->sampler_mask = 2;
            if (photo) g.between.set_photo(qilin::ui::PhotoSight{.turn = 30});
            const auto picture = std::exchange(g.call.targets.color[0].image, sea);
            g.elsewhere = true;
            if (mirrors) g.draw(5, at(0, 0, 0));
            g.elsewhere = false, g.call.targets.color[0].image = picture;
            g.call.pixel_program = pixel, g.call.textures[1] = sea;
            g.call.samplers[1].address_u = g.call.samplers[1].address_v = kWrap;
            g.draw(1, at(0, 0, 0));
            (void)g.between.end_step();
            g.show(1);
            const uint32_t expected = mirrors && photo ? kMirror : kWrap;
            CHECK(!g.inner.draws.empty() && g.inner.draws.back().across == expected && g.inner.draws.back().down == expected);
        }
}

// Turned by so many degrees about an axis, three times as large, and somewhere.
d3d9::Matrix turned(double degrees, std::array<double, 3> axis, float x = 0) {
    const double n = std::sqrt(turning::dot(axis.data(), axis.data())), a = degrees * 3.14159265358979 / 180;
    const double s = std::sin(a), c = std::cos(a), v = 1 - c, p = axis[0] / n, q = axis[1] / n, r = axis[2] / n;
    const std::array<double, 9> m{c + p * p * v,     p * q * v - r * s, p * r * v + q * s, p * q * v + r * s, c + q * q * v,
                                  q * r * v - p * s, p * r * v - q * s, q * r * v + p * s, c + r * r * v};
    d3d9::Matrix out = at(x, 0, 0);
    for (size_t i = 0; i < 3; ++i)
        for (size_t k = 0; k < 3; ++k) out[i * 4 + k] = float(3 * m[i * 3 + k]);
    return out;
}
turning::Mat wide(const d3d9::Matrix& m) {
    turning::Mat out{};
    std::ranges::copy(m, out.begin());
    return out;
}
double length_of(const turning::Mat& m, std::array<double, 3> p) {  // of a line in the thing, turned
    std::array<double, 3> out{};
    for (size_t k = 0; k < 3; ++k) out[k] = p[0] * m[k] + p[1] * m[4 + k] + p[2] * m[8 + k];
    return std::sqrt(turning::dot(out.data(), out.data()));
}

void turns() {
    const auto close = [](double a, double b, double slack) { return std::abs(a - b) <= slack; };
    for (const std::array<double, 3> axis : {std::array<double, 3>{0, 0, 1}, {1, 1, 1}, {1, -2, 0.3}})
        for (const double degrees : {0.5, 2.9, 3.1, 20.0, 89.0, 91.0, 119.0, 121.0, 179.0, 180.0, 200.0, 350.0}) {
            const auto a = wide(turned(10, axis)), b = wide(turned(10 + degrees, axis, 8));
            for (const double way : {0.0, 0.25, 0.5, 0.75, 1.0}) {
                const auto m = turning::between(a, b, way);
                for (const std::array<double, 3> line : {std::array<double, 3>{1, 0, 0}, {1, 1, 1}, {1, -1, 0}, {0.2, 3, -1}})
                    CHECK(close(length_of(m, line), 3 * std::sqrt(turning::dot(line.data(), line.data())), 0.02));
                CHECK(close(m[12], 8 * way, 1e-9));  // the place goes on, whatever turns
                const double round = degrees > 180 ? degrees - 360 : degrees;
                const auto expected = wide(turned(10 + (std::abs(round) > 120 ? round : round * way), axis));
                for (size_t k = 0; k < 11; ++k) CHECK(close(m[k], expected[k], 0.002));
            }
        }
    // Another size, a flat thing and a mirror image: nothing but numbers.
    const auto one = wide(kOne);
    auto flat = wide(turned(60, {0, 1, 0}));
    for (size_t k = 8; k < 11; ++k) flat[k] = 0;
    auto mirror = one;
    mirror[0] = -1;
    for (const auto& other : {flat, mirror})
        for (const double v : turning::between(one, other, 0.5)) CHECK(std::isfinite(v));
    CHECK(close(length_of(turning::between(one, mirror, 0.5), {1, 0, 0}), 1, 1e-9));
    CHECK(close(length_of(turning::between(one, wide(turned(60, {0, 1, 0})), 0.5), {1, 0, 0}), 2, 1e-6));

    // In the draws: by the fixed function, and by a shader whose matrix is known.
    for (const bool shader : {false, true}) {
        Game g;
        g.by_shader = shader;
        const size_t first = shader ? 16 : 0;
        float now = 0;
        for (const float x : {0.0f, -0.1f}) {
            g.view = at(x, 0, 10);
            g.draw(1, turned(double(now), {1, 1, 1})), now += 100;
            (void)g.between.end_step();
        }
        for (const float way : {0.25f, 0.5f, 0.75f}) {
            g.show(way);
            const auto& c = g.inner.draws[0].constants;
            for (size_t i = 0; i < 3; ++i) CHECK(near(std::hypot(c[first + i], c[first + 4 + i], c[first + 12 + i]), 3, 0.01f));
        }
        CHECK(g.between.counts().jumped == 0);
    }
}

// A particle that turns in its plane keeps its size.
void quads() {
    for (const float degrees : {5.0f, 90.0f, 119.0f, 180.0f}) {
        Game g;
        g.particles = true, g.call.vertex_count = 4;
        const auto corner = [&](float angle, float x) {
            g.vertices.clear();
            for (size_t k = 0; k < 4; ++k) {
                const float a = (angle + 90 * float(k)) * 3.14159265f / 180;
                g.vertices.insert(g.vertices.end(), {x + std::cos(a), std::sin(a), 0});
            }
            g.draw(1, kOne);
            (void)g.between.end_step();
        };
        corner(0, 0), corner(degrees, 1);
        for (const float way : {0.25f, 0.5f, 0.75f}) {
            g.show(way);
            const auto& p = g.inner.draws[0].places;
            CHECK(near((p[0] + p[6]) / 2, way));
            for (size_t k = 0; k < 4; ++k) CHECK(near(std::hypot(p[k * 3] - way, p[k * 3 + 1]), 1));
        }
    }
}

void plane() {
    Game g;
    g.vertices = {0, 0, 0, 1, 0, 0, 0, 1, 0};
    g.draw(1, kOne, Kind::Plane);
    (void)g.between.end_step();
    for (float& v : g.vertices) v += 2;  // moved as one piece
    g.draw(1, kOne, Kind::Plane);
    (void)g.between.end_step();
    g.show(0.5f);
    CHECK(near(g.inner.draws[0].places[0], 1) && near(g.inner.draws[0].places[3], 2));
    g.vertices[0] += 1;  // another text
    g.draw(1, kOne, Kind::Plane);
    (void)g.between.end_step();
    g.show(0.5f);
    CHECK(near(g.inner.draws[0].places[0], 3));

    // A sheet made where one of another layer stood isn't half way between the two: it lay behind what it covers.
    Game layers;
    layers.draw(1, at(0, -0.01f, 0), Kind::Plane);
    (void)layers.between.end_step();
    layers.draw(1, at(0, -0.45f, 0), Kind::Plane);
    (void)layers.between.end_step();
    layers.show(0.5f);
    const float y = layers.inner.draws[0].constants[7];
    layers.show(1);
    CHECK(near(y, layers.inner.draws[0].constants[7]));
}

// A part modelled far from its matrix's place, turned at once by 150 degrees about its own middle: it stays there.
void far_from_its_place() {
    Game g;
    g.steady = true;
    g.vertices = {100, 0, 0, 101, 0, 0, 102, 0, 0};
    const auto turned = [](float degrees) {
        const float a = degrees * 3.14159265f / 180, c = std::cos(a), s = std::sin(a);
        d3d9::Matrix m = kOne;
        m[0] = c, m[1] = s, m[4] = -s, m[5] = c, m[12] = -101 * c, m[13] = -101 * s;
        return m;
    };
    for (const float degrees : {60.0f, 150.0f}) {
        g.draw(1, turned(0)), (void)g.between.end_step();
        g.draw(1, turned(degrees)), (void)g.between.end_step();
        g.show(0.5f);
        const auto& m = g.inner.draws[0].constants;
        CHECK(std::abs(m[0] * 101 + m[3]) < 1e-3f && std::abs(m[4] * 101 + m[7]) < 1e-3f);
    }
}

// A weapon held still for a while, then swung: what the step before drew is written over, so nothing is mixed for once.
void written_over() {
    Game g;
    g.vertices = {0, 0, 0, 1, 0, 0, 0, 1, 0};
    g.steady = true;
    for (size_t k = 0; k < 12; ++k) g.draw(1, at(5, 0, 0)), (void)g.between.end_step();
    g.steady = false;
    for (float& v : g.vertices) v *= 20;
    auto small = kOne;
    small[0] = small[5] = small[10] = 0.05f, small[12] = 5;
    g.draw(1, small);
    (void)g.between.end_step();
    g.show(0.5f);
    const auto half = g.inner.draws[0];
    g.show(1);
    CHECK(near(half.places[3], 20) && near(half.constants[0], g.inner.draws[0].constants[0]) && near(half.constants[3], g.inner.draws[0].constants[3]));
}

void cuts_and_reads() {
    Game g;
    g.draw(1, at(0, 0, 0));
    (void)g.between.end_step();
    g.view = {0, 0, -1, 0, 0, 1, 0, 0, 1, 0, 0, 0, 0, 0, 10, 1};  // turned by a quarter
    g.draw(1, at(0, 0, 0));
    (void)g.between.end_step();
    CHECK(g.between.cut());
    // Something is read: all there is of the step is drawn at once and in full, and the rest as it comes.
    g.inner.draws.clear();
    g.draw(1, at(0, 0, 0));
    CHECK(g.inner.draws.empty());
    std::array<std::byte, 4> pixel{};
    (void)g.between.read_image(g.call.targets.color[0], pixel);
    CHECK(g.inner.draws.size() == 1);
    g.draw(2, at(0, 0, 0));
    CHECK(g.inner.draws.size() == 2);
    CHECK(!g.between.end_step() && !g.between.ready());
    g.between.keep(false);
    g.draw(1, at(0, 0, 0));
    CHECK(g.inner.draws.size() == 3);
}

void times() {
    using std::chrono::milliseconds;
    const BetweenClock::Time t0{milliseconds(1000)};
    BetweenClock c;
    c.set_rate(125);
    // Steps of 32 ms, each finished 4 ms after the game took its time.
    for (int n = 0; n < 4; ++n) c.step(t0 + milliseconds(32 * n), t0 + milliseconds(32 * n + 4));
    const auto shown = t0 + milliseconds(32 * 3 + 4);
    CHECK(near(c.at(shown), 0) && near(c.at(shown + milliseconds(16)), 0.5f) && near(c.at(shown + milliseconds(32)), 1));
    CHECK(near(c.at(shown + milliseconds(90)), 1));
    // One done 20 ms sooner than the slowest: on from there without a stop, not further back than a part of a step.
    BetweenClock uneven;
    uneven.step(t0, t0 + milliseconds(30)), uneven.step(t0 + milliseconds(40), t0 + milliseconds(70));
    const float last = uneven.at(t0 + milliseconds(77));
    uneven.step(t0 + milliseconds(80), t0 + milliseconds(84));
    const float first = uneven.at(t0 + milliseconds(110));
    CHECK(last > 0 && first < 0.3f && uneven.at(t0 + milliseconds(85)) < 0 && uneven.at(t0 + milliseconds(85)) >= -BetweenClock::kBack);
    CHECK(uneven.at(t0 + milliseconds(104)) < uneven.at(t0 + milliseconds(108)));
    c.drawn(shown);
    CHECK(c.due() == shown + milliseconds(8));
    // One begun a little late shows its own moment, one begun too late the present.
    CHECK(c.moment(shown + milliseconds(11)) == shown + milliseconds(8) && c.moment(shown + milliseconds(7)) == shown + milliseconds(7));
    CHECK(c.moment(shown + milliseconds(16)) == shown + milliseconds(16));
    c.drawn(shown + milliseconds(50));  // behind: nothing is made up for, and no picture comes twice
    CHECK(c.due() == shown + milliseconds(56));
    c.drawn(shown + milliseconds(70));  // (a moment before one would be due: the one after)
    CHECK(c.due() == shown + milliseconds(80));
}

// Four numbers at once give the bits that one by one do.
void four_at_once() {
    std::mt19937 random(7);
    std::uniform_real_distribution<float> any(-3, 3);
    const float odd[] = {0.0f, -0.0f, 1e-31f, -1e-38f, 3e-45f, 1e30f, std::numeric_limits<float>::infinity(),
                         std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::max(), 0.6f, -0.2f, 1.0f};
    const auto usual = [](float v) { return v == 0 || (std::isfinite(v) && std::abs(v) > 1e-30f); };
    for (int round = 0; round < 4000; ++round) {
        std::array<float, 8> a{}, b{}, out{}, wanted{};
        for (size_t k = 0; k < 8; ++k) {
            a[k] = random() % 3 ? any(random) : odd[random() % std::size(odd)];
            b[k] = random() % 3 ? any(random) : random() % 3 ? odd[random() % std::size(odd)] : a[k];
        }
        if (round % 4 == 0)
            for (size_t k = 1; k < 4; ++k) a[k] = b[k] = 0;  // a lone number, which may go round
        const float at = std::uniform_real_distribution<float>(-0.2f, 1)(random);
        for (size_t reg = 0; reg < 8; reg += 4) {
            bool lone = true;
            for (size_t k = 1; k < 4; ++k) lone = lone && a[reg + k] == 0 && b[reg + k] == 0;
            const bool wraps = lone && std::abs(a[reg]) <= 1.01f && std::abs(b[reg]) <= 1.01f && std::abs(b[reg] - a[reg]) > 0.5f;
            const bool same = !std::memcmp(&a[reg], &b[reg], 16);
            for (size_t k = reg; k < reg + 4; ++k)
                wanted[k] = !same && !wraps && usual(a[k]) && usual(b[k]) ? a[k] + (b[k] - a[k]) * at : b[k];
        }
        mixing::registers(reinterpret_cast<std::byte*>(out.data()), reinterpret_cast<const std::byte*>(a.data()),
                          reinterpret_cast<const std::byte*>(b.data()), 32, at);
        CHECK(!std::memcmp(out.data(), wanted.data(), 32));
    }
    for (int round = 0; round < 200; ++round) {
        std::array<float, 16> a{}, b{}, out{}, wanted{};
        std::array<double, 16> wide_a{}, wide_b{}, wide_out{}, wide_wanted{}, mixed{}, mixed_wanted{};
        for (size_t k = 0; k < 16; ++k) {
            wide_a[k] = a[k] = any(random), wide_b[k] = b[k] = any(random);
            wide_a[k] += 1e-9 * double(any(random));
            mixed_wanted[k] = wide_a[k] + (wide_b[k] - wide_a[k]) * 0.3;
        }
        for (size_t r = 0; r < 4; ++r)
            for (size_t c = 0; c < 4; ++c) {
                wanted[r * 4 + c] = a[r * 4] * b[c] + a[r * 4 + 1] * b[4 + c] + a[r * 4 + 2] * b[8 + c] + a[r * 4 + 3] * b[12 + c];
                for (size_t k = 0; k < 4; ++k) wide_wanted[r * 4 + c] += wide_a[r * 4 + k] * wide_b[k * 4 + c];
            }
        d3d9::four::multiply(a.data(), b.data(), out.data());
        d3d9::four::multiply(wide_a.data(), wide_b.data(), wide_out.data());
        d3d9::four::mix(wide_a.data(), wide_b.data(), 0.3, mixed.data());
        CHECK(out == wanted && wide_out == wide_wanted && mixed == mixed_wanted);
    }
}

// The same thing drawn several times is paired in order, also when one of them is gone; and a buffer that goes is read
// from a copy from then on.
void partners() {
    Game g;
    g.vertices = {0, 0, 0, 1, 0, 0, 0, 1, 0};
    for (const float x : {0.0f, 2.0f, 4.0f}) g.draw(5, at(x, 0, 0));
    CHECK(g.between.end_step());
    for (const float x : {1.0f, 3.0f}) g.draw(5, at(x, 0, 0));
    g.draw(6, at(7, 0, 0));
    CHECK(g.between.end_step());
    g.show(0.5f);
    CHECK(near(g.x(0), 0.05f) && near(g.x(1), 0.25f) && near(g.x(2), 0.7f));
    CHECK(g.between.counts().alone == 1 && g.between.counts().matched == 2);

    Game kept;
    kept.vertices = {0, 0, 0, 1, 0, 0, 0, 1, 0};
    kept.steady = true;
    for (int step = 0; step < 40; ++step) {  // (long enough for the buffer to count as one that stays)
        kept.draw(1, at(float(step) * 0.01f, 0, 0));
        CHECK(kept.between.end_step());
    }
    kept.between.forget_buffer(99);
    kept.vertices.assign(9, 77.0f);
    kept.show(0.5f);
    CHECK(kept.inner.draws.size() == 1 && kept.inner.draws[0].places.size() == 9 && kept.inner.draws[0].places[3] == 1);
}

// Drawn beside the thread that keeps the next step: the same picture, whatever the game does meanwhile.
void beside() {
    Game g;
    g.vertices = {0, 0, 0, 1, 0, 0, 0, 1, 0};
    for (int step = 0; step < 2; ++step) {
        for (uint32_t k = 1; k <= 200; ++k) g.draw(k, at(float(step) + float(k) * 0.01f, 0, 0));
        CHECK(g.between.end_step());
    }
    g.show(0.25f);
    const auto wanted = std::exchange(g.inner.draws, {});
    const auto same = [&] {
        bool equal = g.inner.draws.size() == wanted.size();
        for (size_t k = 0; equal && k < wanted.size(); ++k)
            equal = g.inner.draws[k].constants == wanted[k].constants && g.inner.draws[k].places == wanted[k].places;
        return equal;
    };
    for (int round = 0; round < 50; ++round) {
        g.inner.draws.clear();
        g.between.start_replay(0.25f);
        for (uint32_t k = 1; k <= 20; ++k) g.draw(k, at(5, 0, 0));
        g.between.forget_buffer(uint64_t(1000 + round));
        CHECK(g.between.end_replay() && !g.between.replaying() && same());
    }
    CHECK(!g.between.end_replay());  // (none was begun)
    // What is thrown there is caught here, and the next picture is as ever.
    for (const int nth : {1, 100, 200}) {
        g.inner.fails = nth;
        g.between.start_replay(0.25f);
        bool thrown = false;
        try {
            (void)g.between.end_replay();
        } catch (const std::bad_alloc&) {
            thrown = true;
        }
        CHECK(thrown);
        g.inner.draws.clear();
        g.between.start_replay(0.25f);
        CHECK(g.between.end_replay() && same());
    }
    // What comes after it does so there, and not after a picture that failed.
    int after = 0;
    const auto count = [&] { after += g.inner.draws.size() == wanted.size(); };
    g.inner.draws.clear();
    g.between.start_replay(0.25f, count);
    CHECK(g.between.end_replay() && after == 1);
    g.inner.fails = 1;
    g.between.start_replay(0.25f, count);
    g.between.wait();
    CHECK(after == 1);
    // And one nobody asks for is dropped.
    g.inner.fails = 1;
    g.between.start_replay(0.25f);
    g.between.wait();
    g.between.start_replay(0.25f);
    CHECK(g.between.end_replay());
    // Nothing above came to the renderer from two threads. This does.
    namespace one_thread = d3d9::one_thread;
    CHECK(one_thread::faults == 0 && one_thread::entries > 1000);
    one_thread::lend();
    g.picture.set_anisotropy(1);
    CHECK(one_thread::faults == 1);
    std::thread([&] {
        const one_thread::Loan loan;
        g.picture.set_anisotropy(1);
    }).join();
    g.picture.set_anisotropy(1);
    CHECK(one_thread::faults == 1);
    // Something reads the picture: the step is drawn over what was there.
    g.between.start_replay(0.25f);
    std::array<std::byte, 4> pixel{};
    (void)g.between.read_image(g.call.targets.color[0], pixel);
    CHECK(!g.between.end_replay() && !g.between.end_step());
    g.between.start_replay(0.25f);
    g.between.keep(false);
    CHECK(!g.between.end_replay());
}

}  // namespace

// A body whose matrix swings round while its corners go the other way: what is seen of it only turns a little.
void bodies() {
    std::mt19937 random(7);
    std::uniform_real_distribution<float> any(-1, 1);
    const auto placed = [](const body_way::Turn& turn, const body_way::Point& place) {
        turning::Mat m{};
        for (size_t r = 0; r < 3; ++r)
            for (size_t k = 0; k < 3; ++k) m[r * 4 + k] = turn[k][r];
        return m[12] = place[0], m[13] = place[1], m[14] = place[2], m[15] = 1, m;
    };
    const auto both = [](const turning::Mat& a, const turning::Mat& b) {
        turning::Mat m{};
        for (size_t r = 0; r < 4; ++r)
            for (size_t k = 0; k < 4; ++k)
                for (size_t i = 0; i < 4; ++i) m[r * 4 + k] += a[r * 4 + i] * b[i * 4 + k];
        return m;
    };
    const auto at = [](const turning::Mat& m, const body_way::Floats& p) { return body_way::Fit::carried(m, p, 1); };
    std::array<body_way::Floats, 40> body;
    for (auto& p : body) p = {any(random) * 3, any(random) * 0.2f, any(random) * 0.2f};
    const turning::Mat here = placed(body_way::turn({0, 0, 1}, 0), {40, 5, 0}), there = placed(body_way::turn({0, 0.6, 0.8}, 1), {41, 5, 0});
    // The frames they hang in: nowhere near, and two radians apart.
    const turning::Mat frame_before = placed(body_way::turn({1, 0, 0}, 0.3), {-90, 30, 0}), frame = placed(body_way::turn({0, 1, 0}, 2.3), {0, 0, 70});
    turning::Mat out_before{}, out{}, carry{};
    CHECK(body_way::invert(frame_before, out_before) && body_way::invert(frame, out));
    carry = both(frame_before, out);
    std::array<body_way::Floats, 40> was, is;
    const auto floats = [](const body_way::Point& p) { return body_way::Floats{float(p[0]), float(p[1]), float(p[2])}; };
    for (size_t k = 0; k < body.size(); ++k) was[k] = floats(at(both(here, out_before), body[k])), is[k] = floats(at(both(there, out), body[k]));
    const auto fit = body_way::fit(body.size(), carry, [&](size_t k) { return was[k]; }, [&](size_t k) { return is[k]; });
    CHECK(fit && std::abs(fit->angle - 1) < 1e-3);
    if (!fit) return;
    for (const double part : {-0.2, 0.0, 0.25, 0.5, 1.0}) {
        const auto way = fit->at(part);
        const auto middle = at(frame, floats(way.now));
        const turning::Mat wanted = placed(body_way::turn({0, 0.6, 0.8}, part), {0, 0, 0});
        body_way::Point centre{};
        for (const auto& p : body)
            for (size_t i = 0; i < 3; ++i) centre[i] += double(p[i]) / double(body.size());
        for (size_t k = 0; k < body.size(); ++k) {
            const auto seen = at(frame, floats(way.place(was[k], is[k])));
            const auto off = at(wanted, {float(double(body[k][0]) - centre[0]), float(double(body[k][1]) - centre[1]), float(double(body[k][2]) - centre[2])});
            CHECK(std::hypot(seen[0] - middle[0] - off[0], seen[1] - middle[1] - off[1], seen[2] - middle[2] - off[2]) < 1e-3);
        }
    }
    std::ranges::reverse(is);  // (another body's corners)
    CHECK(!body_way::fit(body.size(), carry, [&](size_t k) { return was[k]; }, [&](size_t k) { return body_way::Floats{is[k][1] * 9, is[k][0], 0}; }));
}

int main() {
    d3d9::one_thread::checked = true;
    beside();
    four_at_once();
    partners();
    steps();
    images_in_turn();
    shader_matrices();
    photo_water();
    turns();
    bodies();
    written_over();
    far_from_its_place();
    quads();
    plane();
    cuts_and_reads();
    times();
    if (g_failed) return std::printf("%d failed\n", g_failed), 1;
    std::printf("all passed\n");
    return 0;
}
