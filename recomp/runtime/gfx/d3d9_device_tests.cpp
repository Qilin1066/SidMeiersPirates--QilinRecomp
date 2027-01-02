// The game's Direct3D 9 renderer and the present layer on one device, without
// a window: made once, drawn on by the one, the picture taken through the
// other's effects, drawn on again; and the device lost and made anew. 77: no
// Vulkan device here that both can use (skipped).
#include <array>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "d3d9_scene_effects.hpp"
#include "d3d9_device.hpp"
#include "legacy_shader.hpp"
#include "log.hpp"

using namespace qilin;
namespace d3d9 = pirates::d3d9;

namespace {

int failures = 0;
void check(bool ok, const char* what) {
    if (!ok) ++failures, qilin::log_error("FAIL: %s\n", what);
}

constexpr uint32_t kWidth = 640, kHeight = 480;
constexpr uint32_t kRed = 0xffff0000, kGreen = 0xff00ff00, kBlue = 0xff0000ff, kWhite = 0xffffffff;

struct Vertex {
    float x, y, z, w;
    uint32_t color;
};
constexpr std::array kElements{d3d9::VertexElement{0, 0, 3, 0}, d3d9::VertexElement{0, 16, 4, 5}};

d3d9::ProgramRef program(d3d9::ProgramStage stage, const char* glsl, uint32_t attributes) {
    using pirates::shader::Stage;
    auto p = std::make_shared<d3d9::Program>();
    p->stage = stage;
    p->spirv = pirates::shader::compile_spirv({stage == d3d9::ProgramStage::vertex ? Stage::vertex : Stage::fragment, glsl});
    p->attribute_mask = attributes;
    return p;
}

// What the game's side has on the device: a back buffer and its depth.
struct Drawn {
    std::shared_ptr<d3d9::Image> color, depth;
    d3d9::ProgramRef vertex = program(d3d9::ProgramStage::vertex,
                                      "#version 450\nlayout(location=0) in vec4 position;\nlayout(location=5) in vec4 color;\n"
                                      "layout(location=0) out vec4 c;\nvoid main() { gl_Position = position * vec4(1, -1, 1, 1); c = color; }\n",
                                      1u << 0 | 1u << 5);
    d3d9::ProgramRef pixel = program(d3d9::ProgramStage::pixel,
                                     "#version 450\nlayout(location=0) in vec4 c;\nlayout(location=0) out vec4 o;\nvoid main() { o = c; }\n", 0);

    bool make(d3d9::Renderer& r) {
        color = r.create_image({.width = kWidth, .height = kHeight, .format = 21, .render_target = true});   // A8R8G8B8
        depth = r.create_image({.width = kWidth, .height = kHeight, .format = 75, .depth_stencil = true});  // D24S8
        return color && depth;
    }
    d3d9::Targets targets() const {
        d3d9::Targets t;
        t.color[0] = {color};
        t.depth = {depth};
        return t;
    }
    bool clear(d3d9::Renderer& r, uint32_t argb) const {
        const d3d9::Rect whole{0, 0, int32_t(kWidth), int32_t(kHeight)};
        return r.clear(targets(), std::array{whole}, 7, argb, 1.0f, 0) == 0;
    }
    // A rectangle of Direct3D's clip space, in the viewport.
    bool quad(d3d9::Renderer& r, float left, float top, float right, float bottom, uint32_t argb, uint32_t width = kWidth, uint32_t height = kHeight) const {
        const std::array<Vertex, 4> v{{{left, top, 0.5f, 1, argb}, {right, top, 0.5f, 1, argb}, {left, bottom, 0.5f, 1, argb}, {right, bottom, 0.5f, 1, argb}}};
        d3d9::DrawCall c;
        c.targets = targets();
        c.viewport = {.width = width, .height = height};
        c.output.depth_test = false;
        c.output.cull = 1;
        c.primitive = 5;  // a triangle strip
        c.vertex_count = 4;
        c.elements = kElements;
        c.streams[0] = {.bytes = std::as_bytes(std::span(v)), .stride = sizeof(Vertex)};
        c.vertex_program = vertex;
        c.pixel_program = pixel;
        return r.draw(c) == 0;
    }
};

bool is(const gfx::Image& im, uint32_t x, uint32_t y, uint32_t argb, int slack = 2) {
    if (x >= im.width || y >= im.height) return false;
    const uint8_t* p = &im.rgba[(size_t(y) * im.width + x) * 4];
    return std::abs(p[0] - int(argb >> 16 & 255)) <= slack && std::abs(p[1] - int(argb >> 8 & 255)) <= slack && std::abs(p[2] - int(argb & 255)) <= slack;
}

}  // namespace

int main() {
    gfx::D3D9Device game;
    gfx::Config config;
    game.join(config);
    std::string why;
    const auto presenter = gfx::Presenter::create(config, &why);
    if (!presenter) return qilin::log_error("qilin_d3d9_device_tests: skipped: %s\n", why.c_str()), 77;
    gfx::Presenter& p = *presenter;
    qilin::log_out("qilin_d3d9_device_tests: %s\n", p.device_name().c_str());
    std::string reports;
    const auto report = [&](std::string_view line) { reports += std::string(line) + "\n"; };
    if (!game.start(p, report, &why)) return qilin::log_error("FAIL: the renderer on the presenter's device: %s\n", why.c_str()), 1;
    {
        Drawn d;
        check(d.make(game.renderer()), "a back buffer with its depth");
        gfx::Picture plain;
        plain.vsync = false;
        p.set_picture(plain);

        // Blue, its left half red: one picture, as drawn and through each pass.
        check(d.clear(game.renderer(), kBlue) && d.quad(game.renderer(), -1, 1, 0, -1, kRed), "drawn by the game's renderer");
        const gfx::Frame first = game.finish({d.color}, d.depth);
        check(first.image && first.view && first.width == kWidth && first.height == kHeight, "handed over");
        check(first.depth_image && first.depth_view, "its depth too");
        p.present(first);
        gfx::Image im = p.read_frame();
        check(is(im, 10, 10, kRed, 0) && is(im, 319, 470, kRed, 0) && is(im, 320, 10, kBlue, 0), "the picture is the renderer's");
        gfx::Picture all = plain;
        all.smaa = all.fsr = true;
        p.set_picture(all);
        im = p.read_presented(960, 720);
        check(is(im, 20, 20, kRed) && is(im, 940, 700, kBlue), "through SMAA and FSR 1");
        p.set_picture(plain);

        // The renderer draws on where it was. A frame that came without `again` was copied, and stays as it was; the
        // renderer's own image, which costs no copy, is shown as it then is.
        gfx::Frame copied = game.finish({d.color}, d.depth);
        copied.again = nullptr;
        const uint64_t copies = p.work().copies;
        p.present(copied);
        check(p.work().copies == copies + 1, "copied");
        check(d.quad(game.renderer(), 0, 1, 1, -1, kGreen), "drawn on after it was handed over");
        check(is(p.read_frame(), 400, 100, kBlue, 0), "a copied picture is the presenter's own");
        p.present(game.finish({d.color}, d.depth));
        check(p.work().copies == copies + 1, "not copied");
        check(d.quad(game.renderer(), 0, 1, 1, -1, kWhite), "drawn on again");
        check(is(p.read_frame(), 400, 100, kWhite, 0), "the renderer's image as it is now");
        check(d.quad(game.renderer(), 0, 1, 1, -1, kGreen), "and once more");
        p.present(game.finish({d.color}, d.depth));
        im = p.read_frame();
        check(is(im, 10, 10, kRed, 0) && is(im, 400, 100, kGreen, 0), "the next picture, over the last");

        // Soft shade where a floor meets a wall, and nowhere on either away from it.
        {
            const float a = 100.0f / 99, b = -a;  // from 1 to 100 away
            const auto at = [&](float x, float y, float z) { return Vertex{x, y, a * z + b, z, kWhite}; };
            const auto lay = [&](const std::array<Vertex, 4>& v) {
                d3d9::DrawCall c;
                c.targets = d.targets();
                c.viewport = {.width = kWidth, .height = kHeight};
                c.output.cull = 1;
                c.primitive = 5, c.vertex_count = 4;
                c.elements = kElements;
                c.streams[0] = {.bytes = std::as_bytes(std::span(v)), .stride = sizeof(Vertex)};
                c.vertex_program = d.vertex, c.pixel_program = d.pixel;
                return game.renderer().draw(c) == 0;
            };
            check(d.clear(game.renderer(), kBlue) && lay({at(-8, 8, 6), at(8, 8, 6), at(-8, -1, 6), at(8, -1, 6)}) &&
                      lay({at(-8, -1, 6), at(8, -1, 6), at(-8, -1, 1), at(8, -1, 1)}), "a wall and a floor");
            const std::array<float, 16> projection{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, a, 1, 0, 0, b, 0};
            d3d9::CornerShade shade;
            check(shade.draw(game.renderer(), d.targets(), kWidth, kHeight, projection, 16, 1), "the shade drawn");
            p.present(game.finish({d.color}, d.depth));
            im = p.read_frame();
            const auto level = [&](uint32_t x, uint32_t y) { return int(im.rgba[(size_t(y) * im.width + x) * 4]); };
            // (The whole corner: the edge lies just between two rows, and a driver may round it to either.)
            int corner = 0;
            for (uint32_t y = 272; y < 288; ++y)
                for (uint32_t x = 312; x < 328; ++x) corner += level(x, y);
            corner /= 16 * 16;
            check(corner < 240, "dark in the corner");
            if (corner >= 240 || std::getenv("SHOW_LEVELS")) {
                std::printf("the corner: %d; its rows:", corner);
                for (uint32_t y = 264; y < 296; ++y) std::printf(" %d", level(320, y));
                std::printf("\n");
            }
            check(level(320, 100) > 250 && level(320, 420) > 250, "light away from it");
            check(d.quad(game.renderer(), 0.5f, 1, 1, 0.5f, kGreen), "the 2D after it");

            // A glow: light beside what is white, none far from it.
            d3d9::SceneGlow glow;
            check(d.clear(game.renderer(), 0xff000000) && d.quad(game.renderer(), -0.5f, 0.5f, 0, -0.5f, kWhite) &&
                      glow.draw(game.renderer(), {d.color}, kWidth, kHeight, 1), "the glow drawn");
            p.present(game.finish({d.color}, d.depth));
            im = p.read_frame();
            check(level(328, 240) > 20 && level(600, 240) == 0 && level(240, 240) == 255, "bright beside what is bright");
        }

        // FSR 3 between the scene and the HUD: the scene small, made whole into the
        // renderer's own image, a HUD's corner drawn on it after.
        gfx::Picture temporal = plain;
        temporal.fsr3 = true, temporal.fsr3_ratio = 2.0f;
        p.set_picture(temporal);
        uint32_t small = 0;
        for (int k = 0; k < 12; ++k) {
            const gfx::Presenter::Scene s = p.scene();
            const uint32_t w = s.active ? s.width : kWidth, h = s.active ? s.height : kHeight;
            small += s.active && w < kWidth;
            check(d.clear(game.renderer(), kBlue) && d.quad(game.renderer(), -1, 1, 0, -1, kRed, w, h), "the scene at its size");
            p.end_scene(game.finish({d.color}, d.depth), {});
            check(d.quad(game.renderer(), 0.5f, 1, 1, 0.5f, kWhite), "the HUD after it");
            p.present(game.finish({d.color}, d.depth));
        }
        if (p.refusals().fsr3 != gfx::Presenter::Refusals::Why::No) qilin::log_out("fsr3: this device can't\n");
        else {
            im = p.read_frame();
            check(small >= 10, "FSR 3 asks for a small scene");
            check(is(im, 20, 400, kRed, 12) && is(im, 400, 400, kBlue, 12) && is(im, 600, 20, kWhite, 0), "the whole picture from the small scene, the HUD as drawn");
        }
        p.set_picture(plain);

        // The renderer refuses what isn't a target, and says so.
        check(!game.finish({d.depth}, {}).image && reports.find("finish_vulkan_frame") != std::string::npos, "a depth image isn't a picture");
        reports.clear();
    }

    // The guest's images go before the next picture: the one presented is kept until then.
    {
        Drawn d;
        check(d.make(game.renderer()) && d.clear(game.renderer(), kRed), "another back buffer");
        p.present(game.finish({d.color}, {}, 1, 1, {}, {}, d.depth));
    }
    check(is(p.read_frame(), 5, 5, kRed, 0), "its picture outlives it");

    // Lost: the images and the renderer go, the presenter makes another device, and both draw on.
    p.lose("told so by the test");
    game.stop();
    check(p.renew(false, &why) && game.start(p, report, &why), "both on another device");
    if (game.running()) {
        Drawn d;
        check(d.make(game.renderer()) && d.clear(game.renderer(), kGreen), "drawn on the new device");
        p.present(game.finish({d.color}, d.depth));
        check(is(p.read_frame(), 5, 5, kGreen, 0), "the new device's picture");
    }
    game.stop();
    p.finish();
    if (!reports.empty()) ++failures, qilin::log_error("FAIL: the renderer refused: %s", reports.c_str());
    check(p.validation_errors() == 0, "nothing for the validation layer to say");
    if (failures) return qilin::log_error("%d failed\n", failures), 1;
    qilin::log_out("all passed\n");
    return 0;
}
