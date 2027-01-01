// What is drawn once more for FSR 3's motion, without the game: what reaches the renderer.
#include <array>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "d3d9_program_keys.hpp"
#include "host.hpp"
#include "object_motion.hpp"

using namespace qilin::host;
namespace d3d9 = pirates::d3d9;
using d3d9::detail::Slot;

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

std::vector<float> floats(std::span<const std::byte> bytes) {
    std::vector<float> v(bytes.size() / 4);
    if (!v.empty()) std::memcpy(v.data(), bytes.data(), v.size() * 4);
    return v;
}

struct Picture final : d3d9::Image {
    explicit Picture(const d3d9::ImageDesc& d) : desc(d) {}
    const d3d9::ImageDesc& description() const noexcept override { return desc; }
    d3d9::ImageDesc desc;
};
struct Seen {
    d3d9::ProgramRef vertex, pixel;
    uint32_t format = 0;  // of what it was drawn into
    d3d9::OutputState output;
    std::vector<float> constants, now, before;
};
struct Renderer final : d3d9::Renderer {
    bool supports_image(const d3d9::ImageDesc&) const override { return true; }
    std::shared_ptr<d3d9::Image> create_image(const d3d9::ImageDesc& d) override { return std::make_shared<Picture>(d); }
    uint32_t write_image(const d3d9::ImageView&, const d3d9::ImageRegion&, std::span<const std::byte>, uint32_t, uint32_t) override { return 0; }
    uint32_t read_image(const d3d9::ImageView&, std::span<std::byte>) override { return 0; }
    uint32_t copy_image(const d3d9::ImageView&, const d3d9::Rect&, const d3d9::ImageView&, const d3d9::Rect&, d3d9::CopyFilter) override { return 0; }
    uint32_t clear(const d3d9::Targets&, std::span<const d3d9::Rect>, uint32_t, uint32_t, float, uint32_t) override { return 0; }
    uint32_t draw(const d3d9::DrawCall& call) override {
        Seen s{call.vertex_program, call.pixel_program, call.targets.color[0].image->description().format, call.output, floats(call.vertex_constants), {}, {}};
        for (const auto& e : call.elements) (e.location ? s.before : s.now) = floats(call.streams[e.stream].bytes);
        draws.push_back(std::move(s));
        return 0;
    }
    void forget_buffer(uint64_t) noexcept override {}
    void flush() override {}
    std::vector<Seen> draws;
};

std::shared_ptr<d3d9::Program> program(d3d9::ProgramStage stage, uint64_t identity) {
    auto p = std::make_shared<d3d9::Program>();
    p->stage = stage, p->identity = identity;
    return p;
}

struct Scene {
    Renderer renderer;
    ObjectMotion motion;
    d3d9::Targets targets;
    d3d9::DrawCall call;
    d3d9::ProgramRef moved, solid, covering;
    std::vector<float> vertices = std::vector<float>(9);
    std::array<d3d9::VertexElement, 1> elements{{{0, 0, 2, 0, 0}}};
    std::array<float, 4> constants{};
    uint64_t revision = 1, identity = 0;
    scene_motion::Mat camera{};

    Scene() {
        targets.color[0].image = renderer.create_image({.width = 640, .height = 480, .format = 22, .render_target = true});
        targets.depth.image = renderer.create_image({.width = 640, .height = 480, .format = 75, .depth_stencil = true});
        auto vertex = program(d3d9::ProgramStage::vertex, 1), again = program(d3d9::ProgramStage::vertex, 2);
        vertex->constant_bytes = 16;
        vertex->layout = {{uint8_t(Slot::floats), 0, 1, 0}};
        again->constant_bytes = 48;
        again->layout = {{uint8_t(Slot::floats), 0, 1, 0}, {uint8_t(Slot::floats), 0, 1, 16}, {uint8_t(Slot::motion_scale), 0, 1, 32}};
        again->place_before = 14;
        moved = again, solid = program(d3d9::ProgramStage::pixel, 4), covering = program(d3d9::ProgramStage::pixel, 5);
        vertex->motion = [m = moved](bool) { return m; };
        auto pixel = program(d3d9::ProgramStage::pixel, 3);
        pixel->motion = [a = solid, b = covering](bool cover) { return cover ? b : a; };
        call.targets = targets;
        call.vertex_program = vertex, call.pixel_program = pixel;
        call.placement = d3d9::Placement{0, 0, 320, 240};
        call.primitive = 4, call.vertex_count = 3;
        camera[0] = 1;
    }
    void draw(uint32_t object, float number, bool particles = false, float world = 0) {
        ObjectMotion::Facts facts;
        facts.object = object, facts.particles = particles, facts.fixed = true, facts.clip = camera;
        facts.world[12] = world;
        constants[0] = number;
        call.vertex_constants = std::as_bytes(std::span(constants));
        call.elements = elements;
        call.streams[0] = {std::as_bytes(std::span(vertices)), 12, identity, revision, 0};
        motion.next(facts);
        motion.drawn(call);
        constants[0] = -1;  // (only good for the call)
    }
    ObjectMotion::Images end() {
        renderer.draws.clear();
        const auto images = motion.draw(renderer, targets, 320, 240, camera);
        motion.picture_done();
        return images;
    }
};

void moving() {
    Scene s;
    s.vertices[0] = 1;
    s.draw(1, 10), s.draw(2, 20);
    CHECK(s.end().motion && s.renderer.draws.empty());  // nothing is known of before
    s.vertices[0] = 2;
    s.draw(2, 21, false, 1), s.draw(1, 11, false, 1);  // (in another order)
    const auto images = s.end();
    CHECK(images.motion && !images.cover && s.renderer.draws.size() == 2);
    const Seen& first = s.renderer.draws[0];
    CHECK(first.vertex == s.moved && first.pixel == s.solid && first.format == 113 && !first.output.depth_write && first.output.depth_compare == 4);
    CHECK(first.constants == std::vector<float>{21, 0, 0, 0, 20, 0, 0, 0, 160, -120, 80 * 80, 0});
    CHECK(first.now[0] == 2 && first.before[0] == 1);
    CHECK(s.renderer.draws[1].constants[4] == 10);
    // Two pictures ago doesn't count.
    (void)s.end();
    s.draw(1, 12, false, 2);
    (void)s.end();
    CHECK(s.renderer.draws.empty());
}

void standing() {
    Scene s;
    const auto twice = [&] {
        s.draw(1, 10), (void)s.end();
        s.draw(1, 11), (void)s.end();
        return s.renderer.draws.size();
    };
    CHECK(twice() == 0);  // its world and vertices are the same: the depth tells
    s.call.output.depth_write = false;
    CHECK(twice() == 1);  // not in the depth
    s.call.output.blend = true, s.call.output.source_blend = 5, s.call.output.destination_blend = 6;
    CHECK(twice() == 1 && s.renderer.draws[0].pixel == s.covering && !s.renderer.draws[0].output.blend);
    s.call.output.stencil = true;
    CHECK(twice() == 0);
}

void covers() {
    Scene s;
    s.call.output.depth_write = false, s.call.output.blend = true;
    s.call.output.source_blend = 5, s.call.output.destination_blend = 6;
    s.draw(1, 10, true);
    CHECK(s.end().cover && s.renderer.draws.size() == 1 && s.renderer.draws[0].format == 21);
    CHECK(s.renderer.draws[0].pixel == s.call.pixel_program && s.renderer.draws[0].output.color_write == 8);
    s.call.output.source_blend = s.call.output.destination_blend = 2;  // light
    s.draw(1, 10);
    CHECK(s.end().cover && s.renderer.draws.size() == 1 && s.renderer.draws[0].output.color_write == 7);
    // One more texture added to land that is in the depth covers nothing; other triangles over it do.
    const auto added = s.call.output;
    s.identity = 7;
    s.call.output = {};
    s.draw(2, 10);
    s.call.output = added;
    s.draw(2, 10);
    CHECK(!s.end().cover.image);
    s.call.output = {};
    s.draw(2, 10);
    s.call.output = added, s.call.first = 3;
    s.draw(2, 10);
    CHECK(s.end().cover.image != nullptr);
    s.identity = 0, s.call.first = 0;  // (without a buffer nothing says they are the same)
    s.call.output = {};
    s.draw(2, 10);
    s.call.output = added;
    s.draw(2, 10);
    CHECK(s.end().cover.image != nullptr);
}

// A buffer that goes, or is written anew, between two pictures.
void buffers() {
    Scene s;
    s.identity = 9;
    s.call.output.depth_write = false;
    for (int k = 0; k < 40; ++k) s.draw(1, 1), (void)s.end();  // (long enough to be left where it is)
    s.draw(1, 1);
    s.motion.forgotten(9);
    s.vertices.assign(9, 5.0f);
    (void)s.end();
    CHECK(s.renderer.draws.size() == 1 && s.renderer.draws[0].now[0] == 0 && s.renderer.draws[0].before[0] == 0);
    s.identity = 10;
    s.draw(1, 1), (void)s.end();
    CHECK(s.renderer.draws.size() == 1 && s.renderer.draws[0].now[0] == 5 && s.renderer.draws[0].before[0] == 0);
}

}  // namespace

int main() {
    moving();
    standing();
    covers();
    buffers();
    if (g_failed) return std::printf("%d failed\n", g_failed), 1;
    std::printf("all passed\n");
    return 0;
}
