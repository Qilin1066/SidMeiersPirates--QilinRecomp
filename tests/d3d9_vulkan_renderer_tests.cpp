#include "d3d9_headless.hpp"
#include "legacy_shader.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

using namespace pirates::d3d9;

constexpr std::uint32_t r8g8b8 = 20, a8r8g8b8 = 21, x8r8g8b8 = 22, r5g6b5 = 23, d16 = 80, d24s8 = 75, r32f = 114;
constexpr std::uint32_t size = 8; // Most targets are 8x8.
constexpr Rect whole{0, 0, size, size};
constexpr std::uint32_t red = 0xffff0000, green = 0xff00ff00, blue = 0xff0000ff, black = 0xff000000, white = 0xffffffff;

void require(bool condition, std::string_view description) {
    if (!condition) {
        throw std::runtime_error(std::string(description));
    }
}

template <class Value>
void check_equal(Value actual, Value expected, std::string_view description) {
    if (actual != expected) {
        throw std::runtime_error(std::format("{}: got {:#x}, expected {:#x}", description, actual, expected));
    }
}

struct Vertex {
    float x{}, y{}, z{}, w{1};
    std::uint32_t color{white};
    float u{}, v{};
};

// D3D9 clip space: y points up, and the program flips it as the contract requires.
constexpr auto vertex_head = "#version 450\nlayout(location=0) in vec4 position;\nlayout(location=5) in vec4 color;\n"
                             "layout(location=7) in vec4 uv;\nlayout(location=0) out vec4 c;\n"
                             "layout(location=1) out vec4 t;\n"
                             "void main() { gl_Position = position * vec4(1, -1, 1, 1); c = color; t = uv; }\n";

ProgramRef program(ProgramStage stage, const std::string& glsl, std::uint32_t attributes, std::uint32_t constants = 0,
                   std::uint32_t samplers = 0, ImageKind kind = ImageKind::flat) {
    using pirates::shader::Stage;
    auto result = std::make_shared<Program>();
    result->stage = stage;
    result->spirv = pirates::shader::compile_spirv(
        {stage == ProgramStage::vertex ? Stage::vertex : Stage::fragment, glsl});
    result->constant_bytes = constants;
    result->attribute_mask = attributes;
    result->sampler_mask = samplers;
    result->sampler_kinds.fill(kind);
    return result;
}

ProgramRef pixel(const std::string& body, std::uint32_t constants = 0, std::uint32_t samplers = 0,
                 ImageKind kind = ImageKind::flat) {
    std::string glsl = "#version 450\nlayout(location=0) in vec4 c;\nlayout(location=1) in vec4 t;\n"
                       "layout(location=0) out vec4 o;\n";
    if (constants) {
        glsl += std::format("layout(set=0, binding=1) uniform C {{ vec4 k[{}]; }};\n", constants / 16);
    }
    constexpr std::array types{"sampler2D", "samplerCube", "sampler3D"};
    for (std::uint32_t i = 0; i < 16; ++i) {
        if (samplers & 1u << i) {
            glsl += std::format("layout(set=0, binding={}) uniform {} s{};\n", i + 2,
                                types[static_cast<std::size_t>(kind)], i);
        }
    }
    return program(ProgramStage::pixel, glsl + "void main() { " + body + " }\n", 0, constants, samplers, kind);
}

constexpr std::array elements{VertexElement{0, 0, 3, 0}, VertexElement{0, 16, 4, 5}, VertexElement{0, 20, 1, 7}};

// A rectangle in clip space as a clockwise triangle strip.
std::array<Vertex, 4> quad(float left, float top, float right, float bottom, std::uint32_t color, float z = 0) {
    return {{{left, top, z, 1, color, 0, 0}, {right, top, z, 1, color, 1, 0},
             {left, bottom, z, 1, color, 0, 1}, {right, bottom, z, 1, color, 1, 1}}};
}

class Fixture {
public:
    explicit Fixture(std::shared_ptr<pirates::smoke::VulkanValidationLog> log)
        : renderer(make_headless_vulkan_renderer(std::move(log), [this](std::string_view line) { reports += line; })),
          vertex(program(ProgramStage::vertex, vertex_head, 1u << 0 | 1u << 5 | 1u << 7)), colored(pixel("o = c;")),
          textured(pixel("o = texture(s0, t.xy);", 0, 1)), target(image(a8r8g8b8, size, size, true)) {}

    std::shared_ptr<Image> image(std::uint32_t format, std::uint32_t width, std::uint32_t height, bool rendered = false,
                                 std::uint32_t levels = 1, ImageKind kind = ImageKind::flat, std::uint32_t depth = 1) {
        auto result = renderer->create_image({.kind = kind, .width = width, .height = height, .depth = depth,
                                              .levels = levels, .format = format, .render_target = rendered});
        require(result != nullptr, std::format("Creating format {}: {}", format, reports));
        return result;
    }
    std::shared_ptr<Image> depth(std::uint32_t format) {
        auto result = renderer->create_image({.width = size, .height = size, .format = format, .depth_stencil = true});
        require(result != nullptr, std::format("Creating depth format {}: {}", format, reports));
        return result;
    }
    void check(std::uint32_t status, std::string_view what) {
        if (status) {
            throw std::runtime_error(std::format("{} returned {:#x}: {}", what, status, reports));
        }
    }
    template <class Texel, std::size_t Count>
    void write(const ImageView& view, std::uint32_t width, std::uint32_t height, const std::array<Texel, Count>& texels,
               std::uint32_t depth_slices = 1) {
        const auto pitch = static_cast<std::uint32_t>(sizeof(texels)) / height / depth_slices;
        check(renderer->write_image(view, {.width = width, .height = height, .depth = depth_slices},
                                    std::as_bytes(std::span(texels)), pitch, pitch * height), "write_image");
    }
    template <class Texel = std::uint32_t>
    std::vector<Texel> read(const ImageView& view) {
        const auto& desc = view.image->description();
        std::vector<Texel> result(std::size_t{std::max(desc.width >> view.level, 1u)} *
                                  std::max(desc.height >> view.level, 1u) * std::max(desc.depth >> view.level, 1u));
        check(renderer->read_image(view, std::as_writable_bytes(std::span(result))), "read_image");
        return result;
    }
    std::uint32_t at(std::uint32_t x, std::uint32_t y) { return read({target})[y * size + x]; }

    void clear(std::uint32_t argb, std::shared_ptr<Image> surface = {}) {
        Targets targets;
        targets.color[0] = {surface ? surface : target};
        check(renderer->clear(targets, std::array{whole}, 1, argb, 0, 0), "clear");
    }
    DrawCall call(std::span<const Vertex> vertices, std::uint32_t primitive = 5) const {
        DrawCall result;
        result.targets.color[0] = {target};
        result.viewport = {.width = size, .height = size};
        result.output.depth_test = false;
        result.output.cull = 1;
        result.primitive = primitive;
        result.vertex_count = static_cast<std::uint32_t>(vertices.size());
        result.elements = elements;
        result.streams[0] = {.bytes = std::as_bytes(vertices), .stride = sizeof(Vertex)};
        result.vertex_program = vertex;
        result.pixel_program = colored;
        return result;
    }
    void draw(const DrawCall& draw_call) { check(renderer->draw(draw_call), "draw"); }
    // Draws the whole target with a texture and returns the result.
    std::vector<std::uint32_t> sampled(const std::shared_ptr<Image>& texture, const SamplerState& state = {},
                                       float scale = 1) {
        auto vertices = quad(-1, 1, 1, -1, white);
        for (auto& vertex_data : vertices) {
            vertex_data.u *= scale;
            vertex_data.v *= scale;
        }
        auto textured_call = call(vertices);
        textured_call.pixel_program = textured;
        textured_call.textures[0] = texture;
        textured_call.samplers[0] = state;
        draw(textured_call);
        return read({target});
    }

    std::string reports;
    std::unique_ptr<Renderer> renderer;
    ProgramRef vertex, colored, textured;
    std::shared_ptr<Image> target;
};

void clears(Fixture& f) {
    for (const auto value : f.read({f.target})) {
        check_equal(value, 0u, "A new image");
    }
    f.clear(0x12345678);
    for (const auto value : f.read({f.target})) {
        check_equal(value, 0x12345678u, "Full clear");
    }
    Targets targets;
    targets.color[0] = {f.target};
    f.check(f.renderer->clear(targets, std::array{Rect{1, 2, 3, 4}, Rect{6, 6, 20, 20}}, 1, red, 0, 0), "clear");
    const auto pixels = f.read({f.target});
    for (std::uint32_t y = 0; y < size; ++y) {
        for (std::uint32_t x = 0; x < size; ++x) {
            const bool inside = (x >= 1 && x < 3 && y >= 2 && y < 4) || (x >= 6 && y >= 6);
            check_equal(pixels[y * size + x], inside ? red : 0x12345678u, "Rectangle clear");
        }
    }
    const auto packed = f.image(r5g6b5, size, size, true);
    f.clear(0xffff8000, packed);
    check_equal<std::uint32_t>(f.read<std::uint16_t>({packed})[9], 0xf800 | 32 << 5, "R5G6B5 clear");
}

void geometry(Fixture& f) {
    // Left half by strip, then the right half by an indexed list with a base vertex.
    f.clear(black);
    f.draw(f.call(quad(-1, 1, 0, -1, red)));
    std::array<Vertex, 7> shifted{};
    std::ranges::copy(quad(0, 1, 1, -1, green), shifted.begin() + 3);
    auto indexed = f.call(shifted, 4);
    const std::array<std::uint16_t, 8> list{99, 99, 1, 2, 3, 3, 2, 4};
    indexed.indices = std::as_bytes(std::span(list));
    indexed.first = 2;
    indexed.vertex_count = 6;
    indexed.base_vertex = 2;
    f.draw(indexed);
    auto pixels = f.read({f.target});
    for (std::uint32_t i = 0; i < pixels.size(); ++i) {
        check_equal(pixels[i], i % size < 4 ? red : green, "Strip and indexed list");
    }

    // Fans: a square around its first corner, direct and with 32-bit indices.
    const auto q = quad(-1, 1, 1, 0, blue);
    const std::array<Vertex, 5> fan{q[3], q[0], q[1], q[3], q[2]};
    f.clear(black);
    auto direct = f.call(fan, 6);
    direct.first = 1;
    direct.vertex_count = 4;
    direct.output.cull = 3;
    f.draw(direct);
    pixels = f.read({f.target});
    for (std::uint32_t i = 0; i < pixels.size(); ++i) {
        check_equal(pixels[i], i < 32 ? blue : black, "Triangle fan");
    }
    const std::array<std::uint32_t, 4> fan_indices{0, 1, 3, 2};
    f.clear(black);
    const auto corners = quad(-1, 0, 1, -1, red);
    auto indexed_fan = f.call(corners, 6);
    indexed_fan.indices = std::as_bytes(std::span(fan_indices));
    indexed_fan.indices_32 = true;
    indexed_fan.output.cull = 3;
    f.draw(indexed_fan);
    pixels = f.read({f.target});
    for (std::uint32_t i = 0; i < pixels.size(); ++i) {
        check_equal(pixels[i], i < 32 ? black : red, "Indexed triangle fan");
    }

    // Lines and points cover the pixel centers they pass.
    f.clear(black);
    constexpr float row = 1 - 2 * 2.5f / size;
    const std::array<Vertex, 2> line{{{-1, row, 0, 1, green}, {1, row, 0, 1, green}}};
    f.draw(f.call(line, 2));
    const std::array<Vertex, 1> point{{{-1 + 2 * 5.5f / size, 1 - 2 * 6.5f / size, 0, 1, red}}};
    f.draw(f.call(point, 1));
    pixels = f.read({f.target});
    check_equal(pixels[2 * size + 3], green, "Line");
    check_equal(pixels[3 * size + 3], black, "Beside a line");
    check_equal(pixels[6 * size + 5], red, "Point");
    f.clear(black);
    const auto inner = quad(-0.9f, 0.9f, 0.9f, -0.9f, white);
    auto wire = f.call(inner);
    wire.output.fill = 2;
    f.draw(wire);
    check_equal(f.at(5, 6), black, "Inside of a wireframe");

    // Attributes that the declaration lacks.
    f.clear(0);
    const auto bare = quad(-1, 1, 1, -1, red);
    auto missing = f.call(bare);
    missing.elements = std::span(elements).first(1);
    f.draw(missing);
    check_equal(f.at(3, 3), white, "Default color");
    missing.pixel_program = pixel("o = t;");
    f.draw(missing);
    check_equal(f.at(3, 3), black, "Default texture coordinates");
}

void culling(Fixture& f) {
    const std::array<Vertex, 3> clockwise{{{-1, 1}, {3, 1}, {-1, -3}}};
    const std::array<Vertex, 3> counterclockwise{{{-1, 1}, {-1, -3}, {3, 1}}};
    for (const std::uint32_t cull : {1u, 2u, 3u}) {
        for (const bool front : {true, false}) {
            f.clear(black);
            auto call = f.call(front ? clockwise : counterclockwise, 4);
            call.output.cull = cull;
            f.draw(call);
            const bool hidden = cull == (front ? 2u : 3u);
            check_equal(f.at(4, 4), hidden ? black : white, std::format("Cull mode {} with front {}", cull, front));
        }
    }
}

void depth_and_stencil(Fixture& f) {
    for (const auto format : {d16, d24s8, 77u, 71u, 79u, 73u}) {
        const auto depth = f.depth(format);
        Targets targets;
        targets.color[0] = {f.target};
        targets.depth = {depth};
        f.check(f.renderer->clear(targets, std::array{whole}, 3, black, 1, 0), "depth clear");
        const auto draw = [&](float z, std::uint32_t color, float bias = 0) {
            const auto vertices = quad(-1, 1, 1, -1, color, z);
            auto call = f.call(vertices);
            call.targets = targets;
            call.output.depth_test = true;
            call.output.depth_compare = 2;
            call.output.depth_bias = bias;
            f.draw(call);
        };
        draw(0.5f, red);
        draw(0.75f, green);
        draw(0.5f, blue);
        check_equal(f.at(2, 2), red, "Depth test");
        draw(0.5f, blue, -0.001f);
        check_equal(f.at(2, 2), blue, "Depth bias");
        draw(0.25f, green);
        check_equal(f.at(2, 2), green, "Nearer depth");
        const auto value = format == d16 || format == 73u ? f.read<std::uint16_t>({depth})[0] / 65536.0
                                                          : f.read({depth})[0] / 4294967296.0;
        require(std::abs(value - 0.25) < 0.0001, "Depth readback");
    }

    const auto depth = f.depth(d24s8);
    Targets targets;
    targets.color[0] = {f.target};
    targets.depth = {depth};
    f.check(f.renderer->clear(targets, std::array{whole}, 7, black, 1, 5), "stencil clear");
    check_equal(f.read({depth})[7], 0xffffff05u, "Depth and stencil clear");
    const auto left = quad(-1, 1, 0, -1, red);
    auto mark = f.call(left);
    mark.targets = targets;
    mark.output.color_write = 0;
    mark.output.stencil = true;
    mark.output.two_sided_stencil = true;
    mark.output.front.pass = 7;
    mark.output.back.pass = 8;
    f.draw(mark);
    const auto right = quad(0, 1, 1, -1, red);
    const std::array reversed{right[1], right[0], right[3], right[2]};
    mark.streams[0].bytes = std::as_bytes(std::span(reversed));
    f.draw(mark);
    const auto stencil = f.read({depth});
    check_equal(stencil[0] & 0xff, 6u, "Front stencil increment");
    check_equal(stencil[7] & 0xff, 4u, "Back stencil decrement");
    const auto full = quad(-1, 1, 1, -1, green);
    auto masked = f.call(full);
    masked.targets = targets;
    masked.output.stencil = true;
    masked.output.front = {.compare = 3};
    masked.output.stencil_reference = 0xf6;
    masked.output.stencil_read_mask = 0x0f;
    f.draw(masked);
    check_equal(f.at(0, 0), green, "Stencil pass");
    check_equal(f.at(7, 0), black, "Stencil fail");

    const std::array<std::uint32_t, 4> raw{0x80000012, 0x12345678, 0, 0xffffffff};
    f.write({depth}, 2, 2, raw);
    const auto back = f.read({depth});
    check_equal(back[0], raw[0], "Depth write");
    check_equal(back[1], raw[1], "Depth write");
    check_equal(back[size + 1], raw[3], "Depth write");
}

void blending(Fixture& f) {
    f.clear(blue);
    const auto half = quad(-1, 1, 1, -1, 0x80ff0000);
    auto call = f.call(half);
    call.output.blend = true;
    call.output.source_blend = 5;
    call.output.destination_blend = 6;
    f.draw(call);
    // Alpha blends with the same factors: 128 * 128 / 255 + 255 * 127 / 255 = 191.
    check_equal(f.at(1, 1), 0xbf80007fu, "Alpha blend");
    f.clear(0x40102030);
    const auto dim = quad(-1, 1, 1, -1, 0x01010203);
    call = f.call(dim);
    call.output.blend = true;
    call.output.destination_blend = 2;
    call.output.color_write = 7;
    f.draw(call);
    check_equal(f.at(1, 1), 0x40112233u, "Additive blend and write mask");
    call.output.blend_op = 3;
    call.output.separate_alpha_blend = true;
    call.output.color_write = 15;
    call.output.source_blend_alpha = 1;
    call.output.destination_blend_alpha = 1;
    f.draw(call);
    check_equal(f.at(1, 1), 0x00102030u, "Reverse subtract with separate alpha");
    const auto bright = quad(-1, 1, 1, -1, white);
    call = f.call(bright);
    call.output.blend = true;
    call.output.source_blend = 14;
    call.output.blend_factor = 0x10203040;
    f.draw(call);
    check_equal(f.at(1, 1), 0x10203040u, "Blend factor");

    // X8 targets have destination alpha one whatever the unused byte holds.
    const auto opaque = f.image(x8r8g8b8, size, size, true);
    f.clear(0x00000000, opaque);
    const auto plain = quad(-1, 1, 1, -1, 0xff102030);
    call = f.call(plain);
    call.targets.color[0] = {opaque};
    call.output.blend = true;
    call.output.source_blend = 7;
    f.draw(call);
    check_equal(f.read({opaque})[0] & 0xffffff, 0x102030u, "Destination alpha of X8R8G8B8");

    // Only written outputs reach their targets.
    const auto second = f.image(a8r8g8b8, size, size, true);
    f.clear(0x11223344, second);
    call = f.call(bright);
    call.targets.color[1] = {second};
    f.draw(call);
    check_equal(f.read({second})[0], 0x11223344u, "Unwritten second target");
    call.pixel_program = program(ProgramStage::pixel,
        "#version 450\nlayout(location=0) out vec4 a;\nlayout(location=1) out vec4 b;\n"
        "void main() { a = vec4(0, 1, 0, 1); b = vec4(0, 0, 1, 1); }\n", 0);
    f.draw(call);
    check_equal(f.read({second})[0], blue, "Second target");
    check_equal(f.at(0, 0), green, "First of two targets");
}

template <class Texel, std::size_t Count>
void format_case(Fixture& f, std::uint32_t format, std::uint32_t extent, const std::array<Texel, Count>& texels,
                 std::uint32_t expected) {
    const auto texture = f.image(format, extent, extent);
    f.write({texture}, extent, extent, texels);
    std::array<Texel, Count> back{};
    f.check(f.renderer->read_image({texture}, std::as_writable_bytes(std::span(back))), "format readback");
    require(back == texels, std::format("Format {} round trip", format));
    check_equal(f.sampled(texture)[0], expected, std::format("Sampling format {}", format));
}

void formats(Fixture& f) {
    using U8 = std::array<std::uint8_t, 1>;
    using U16 = std::array<std::uint16_t, 1>;
    using U32 = std::array<std::uint32_t, 1>;
    format_case(f, a8r8g8b8, 1, U32{0x12345678}, 0x12345678);
    format_case(f, x8r8g8b8, 1, U32{0x12345678}, 0xff345678);
    format_case(f, 32, 1, U32{0x12345678}, 0x12785634);
    format_case(f, 33, 1, U32{0x12345678}, 0xff785634);
    format_case(f, r8g8b8, 1, std::array<std::uint8_t, 3>{0x78, 0x56, 0x34}, 0xff345678);
    format_case(f, r5g6b5, 1, U16{0xf800}, red);
    format_case(f, 24, 1, U16{0x03e0}, green);
    format_case(f, 25, 1, U16{0x001f}, 0x000000ff);
    format_case(f, 25, 1, U16{0xfc00}, red);
    format_case(f, 26, 1, U16{0x1234}, 0x11223344);
    format_case(f, 30, 1, U16{0x1234}, 0xff223344);
    format_case(f, 28, 1, U8{0x42}, 0x42000000);
    format_case(f, 50, 1, U8{0x42}, 0xff424242);
    format_case(f, 51, 1, U16{0x8042}, 0x80424242);
    format_case(f, 52, 1, U8{0x8f}, 0x88ffffff);
    format_case(f, 60, 1, U16{0x817f}, 0xffff00ff); // U = 1, V = -1, and the missing channels read one.
    format_case(f, 81, 1, U16{0xffff}, white);
    format_case(f, 35, 1, U32{0xffffffff}, white);
    format_case(f, r32f, 1, std::array<float, 1>{0.0f}, 0xff00ffff);
    format_case(f, 113, 1, std::array<std::uint16_t, 4>{0x3c00, 0, 0x3c00, 0}, 0x00ff00ff);
    // Solid blocks of one endpoint color.
    format_case(f, 0x31545844, 4, std::array<std::uint32_t, 2>{0x0000f800, 0}, red);
    format_case(f, 0x31545844, 4, std::array<std::uint32_t, 2>{0xffff0000, 0xffffffff}, 0);
    format_case(f, 0x32545844, 4, std::array<std::uint32_t, 4>{0x88888888, 0x88888888, 0x07e0, 0}, 0x8800ff00);
    format_case(f, 0x33545844, 4, std::array<std::uint32_t, 4>{0x88888888, 0x88888888, 0x07e0, 0}, 0x8800ff00);
    format_case(f, 0x34545844, 4, std::array<std::uint32_t, 4>{0x00000080, 0, 0x001f, 0}, 0x800000ff);
    format_case(f, 0x35545844, 4, std::array<std::uint32_t, 4>{0x00000080, 0, 0x001f, 0}, 0x800000ff);

    // V8U8 reaches the program as signed values, and R32F holds values outside 0 to 1 as a render target.
    const auto bump = f.image(60, 1, 1);
    f.write({bump}, 1, 1, U16{0x817f});
    const auto single = f.image(r32f, 1, 1, true);
    const auto corners = quad(-1, 1, 1, -1, white);
    auto call = f.call(corners);
    call.targets.color[0] = {single};
    call.viewport = {.width = 1, .height = 1};
    call.pixel_program = pixel("vec4 b = texture(s0, t.xy); o = vec4(b.y * 2 - b.x, 0, 0, 0);", 0, 1);
    call.textures[0] = bump;
    f.draw(call);
    require(f.read<float>({single})[0] == -3.0f, "Signed V8U8 into an R32F target");
    // The largest texture size in the device capabilities, sampled at its last texel.
    const auto large = f.image(a8r8g8b8, 4096, 4096);
    f.check(f.renderer->write_image({large}, {.left = 4095, .top = 4095, .width = 1, .height = 1},
                                    std::as_bytes(std::span(&green, 1)), 4, 4), "large write");
    call = f.call(corners);
    call.pixel_program = pixel("o = texelFetch(s0, ivec2(4095), 0);", 0, 1);
    call.textures[0] = large;
    f.draw(call);
    check_equal(f.at(0, 0), green, "4096x4096 texture");

    SamplerState srgb;
    srgb.srgb = true;
    const auto texture = f.image(a8r8g8b8, 1, 1);
    f.write({texture}, 1, 1, U32{0x80808080});
    check_equal(f.sampled(texture, srgb)[0], 0x80373737u, "sRGB sampling");
    f.clear(red);
    check_equal(f.sampled({})[0], black, "Null texture");
    require(!f.renderer->supports_image({.width = 4, .height = 4, .format = 0x32595559}), "YUY2 is not supported");
    require(!f.renderer->supports_image({.width = 4, .height = 4, .format = 41}), "P8 is not supported");
}

void mipmaps(Fixture& f) {
    const auto texture = f.image(0x31545844, 8, 8, false, 4);
    constexpr std::array<std::uint32_t, 4> endpoints{0xf800, 0x07e0, 0x001f, 0xffff};
    const std::array<std::uint32_t, 8> base{endpoints[0], 0, endpoints[0], 0, endpoints[0], 0, endpoints[0], 0};
    f.check(f.renderer->write_image({texture}, {.width = 8, .height = 8}, std::as_bytes(std::span(base)), 16, 32),
            "base write");
    for (std::uint32_t level = 1; level < 4; ++level) { // The 2x2 and 1x1 levels are written as whole blocks.
        const std::array<std::uint32_t, 2> block{endpoints[level], 0};
        f.check(f.renderer->write_image({texture, level}, {.width = 4, .height = 4}, std::as_bytes(std::span(block)),
                                        8, 8), "mip write");
    }
    constexpr std::array colors{red, green, blue, white};
    SamplerState state;
    check_equal(f.sampled(texture, state, 8)[0], red, "No mip filter");
    state.mip = 1;
    for (std::uint32_t level = 0; level < 4; ++level) {
        check_equal(f.sampled(texture, state, static_cast<float>(1u << level))[9], colors[level], "Mip selection");
        state.max_mip_level = level;
        check_equal(f.sampled(texture, state)[9], colors[level], "Maximum mip level");
        state.max_mip_level = 0;
        state.lod_bias = static_cast<float>(level);
        check_equal(f.sampled(texture, state)[9], colors[level], "LOD bias");
        state.lod_bias = 0;
    }
    state.minify = 3;
    state.mip = 2;
    state.max_anisotropy = 16;
    check_equal(f.sampled(texture, state, 2)[9], green, "Anisotropic filter");
    // Stretched 8:1 along u only, where an isotropic sample would use the last level.
    auto stretched = quad(-1, 1, 1, -1, white);
    stretched[1].u = stretched[3].u = 8;
    auto call = f.call(stretched);
    call.pixel_program = f.textured;
    call.textures[0] = texture;
    call.samplers[0] = state;
    f.draw(call);
    check_equal(f.at(3, 3), red, "16x anisotropy keeps the sharp level");
}

void addressing(Fixture& f) {
    const auto texture = f.image(a8r8g8b8, 2, 1);
    f.write({texture}, 2, 1, std::array{red, green});
    // Coordinates run from -2 to 2, so each texel covers one target column.
    constexpr std::uint32_t edge = 0x80402010;
    const std::array<std::array<std::uint32_t, 8>, 5> expected{{
        {red, green, red, green, red, green, red, green},
        {red, green, green, red, red, green, green, red},
        {red, red, red, red, red, green, green, green},
        {edge, edge, edge, edge, red, green, edge, edge},
        {green, green, green, red, red, green, green, green},
    }};
    auto vertices = quad(-1, 1, 1, -1, white);
    for (auto& corner : vertices) {
        corner.u = corner.u * 4 - 2;
    }
    for (std::uint32_t mode = 1; mode <= 5; ++mode) {
        auto call = f.call(vertices);
        call.pixel_program = f.textured;
        call.textures[0] = texture;
        call.samplers[0] = {.address_u = mode, .address_v = 1, .border_color = edge};
        f.draw(call);
        const auto pixels = f.read({f.target});
        for (std::uint32_t x = 0; x < size; ++x) {
            check_equal(pixels[x], expected[mode - 1][x], std::format("Address mode {} column {}", mode, x));
        }
    }
    // Border colors survive the channel order of each image format.
    constexpr std::array<std::array<std::uint32_t, 2>, 5> borders{{
        {a8r8g8b8, edge}, {x8r8g8b8, 0xff402010}, {26, edge}, {28, 0x80000000}, {51, 0x80404040},
    }};
    for (const auto [format, color] : borders) {
        auto call = f.call(vertices);
        call.pixel_program = f.textured;
        call.textures[0] = f.image(format, 2, 1);
        call.samplers[0] = {.address_u = 4, .address_v = 1, .border_color = edge};
        f.draw(call);
        check_equal(f.at(0, 0), color, std::format("Border color of format {}", format));
    }
}

void cubes_and_volumes(Fixture& f) {
    constexpr std::array<std::uint32_t, 6> colors{red, green, blue, white, 0xffffff00, 0xff00ffff};
    constexpr std::array directions{"1, 0, 0", "-1, 0, 0", "0, 1, 0", "0, -1, 0", "0, 0, 1", "0, 0, -1"};
    const auto corners = quad(-1, 1, 1, -1, white);
    const auto cube = f.image(a8r8g8b8, 2, 2, true, 2, ImageKind::cube);
    for (std::uint32_t face = 0; face < 6; ++face) {
        if (face == 3) { // One face is rendered instead of uploaded.
            Targets targets;
            targets.color[0] = {cube, 0, face};
            f.check(f.renderer->clear(targets, std::array{whole}, 1, colors[face], 0, 0), "cube clear");
            continue;
        }
        std::array<std::uint32_t, 4> texels;
        texels.fill(colors[face]);
        f.write({cube, 0, face}, 2, 2, texels);
    }
    for (std::uint32_t face = 0; face < 6; ++face) {
        auto call = f.call(corners);
        call.pixel_program = pixel(std::format("o = texture(s3, vec3({}));", directions[face]), 0, 1u << 3,
                                   ImageKind::cube);
        call.textures[3] = cube;
        f.draw(call);
        check_equal(f.at(3, 3), colors[face], std::format("Cube face {}", face));
    }
    const auto volume = f.image(a8r8g8b8, 1, 1, false, 1, ImageKind::volume, 4);
    f.write({volume}, 1, 1, std::array{red, green, blue, white}, 4);
    auto call = f.call(corners);
    call.pixel_program = pixel("o = texture(s0, vec3(0.5, 0.5, t.x));", 0, 1, ImageKind::volume);
    call.textures[0] = volume;
    f.draw(call);
    const auto pixels = f.read({f.target});
    for (std::uint32_t x = 0; x < size; ++x) {
        check_equal(pixels[x], colors[x / 2], "Volume slices");
    }
    check_equal(f.read({volume})[2], blue, "Volume readback");
}

void render_to_texture(Fixture& f) {
    const auto texture = f.image(a8r8g8b8, size, size, true);
    for (const auto color : {red, green}) {
        f.clear(black, texture);
        const auto left = quad(-1, 1, 0, -1, color);
        auto into = f.call(left);
        into.targets.color[0] = {texture};
        f.draw(into);
        const auto pixels = f.sampled(texture);
        check_equal(pixels[3], color, "Sampling a rendered texture");
        check_equal(pixels[4], black, "Sampling a rendered texture");
    }
    // Sampling the bound target sees its contents before each draw.
    f.clear(0x10101010);
    const auto corners = quad(-1, 1, 1, -1, white);
    auto feedback = f.call(corners);
    feedback.pixel_program = pixel("o = texture(s0, t.xy) * 2;", 0, 1);
    feedback.textures[0] = f.target;
    f.draw(feedback);
    f.draw(feedback);
    check_equal(f.at(5, 5), 0x40404040u, "Feedback");
    // An upload after a draw in the same batch must not reach that draw.
    const auto changing = f.image(a8r8g8b8, 1, 1);
    const auto paint = [&](std::uint32_t color, float left, float right) {
        f.write({changing}, 1, 1, std::array{color});
        const auto vertices = quad(left, 1, right, -1, white);
        auto call = f.call(vertices);
        call.pixel_program = f.textured;
        call.textures[0] = changing;
        f.draw(call);
    };
    paint(red, -1, 0);
    paint(blue, 0, 1);
    const auto pixels = f.read({f.target});
    check_equal(pixels[0], red, "Texture before an update");
    check_equal(pixels[7], blue, "Texture after an update");
}

void copies(Fixture& f) {
    const auto source = f.image(x8r8g8b8, 4, 4, true);
    std::array<std::uint32_t, 16> texels{};
    for (std::uint32_t i = 0; i < 16; ++i) {
        texels[i] = i * 0x0f0e0d & 0xffffff;
    }
    f.write({source}, 4, 4, texels);
    const auto copy = [&](const std::shared_ptr<Image>& from, Rect a, const std::shared_ptr<Image>& to, Rect b,
                          CopyFilter filter = CopyFilter::point) {
        f.check(f.renderer->copy_image({from}, a, {to}, b, filter), "copy_image");
    };
    // X8 to A8 makes alpha one.
    f.clear(0);
    copy(source, {1, 1, 3, 3}, f.target, {2, 3, 4, 5});
    auto pixels = f.read({f.target});
    check_equal(pixels[3 * size + 2], texels[5] | 0xff000000, "Copy with conversion");
    check_equal(pixels[4 * size + 3], texels[10] | 0xff000000, "Copy with conversion");
    check_equal(pixels[3 * size + 4], 0u, "Outside a copy");
    copy(source, {0, 0, 4, 4}, f.target, whole);
    pixels = f.read({f.target});
    for (std::uint32_t i = 0; i < pixels.size(); ++i) {
        check_equal(pixels[i], texels[i / size / 2 * 4 + i % size / 2] | 0xff000000, "Scaled copy with conversion");
    }
    const auto same = f.image(x8r8g8b8, size, size, true);
    copy(source, {0, 0, 4, 4}, same, {4, 4, 8, 8});
    check_equal(f.read({same})[5 * size + 6], texels[6], "Exact copy");
    copy(source, {0, 0, 2, 2}, same, whole);
    check_equal(f.read({same})[7], texels[1], "Scaled copy");
    f.write({source}, 4, 4, std::array<std::uint32_t, 16>{0, 0, 0xfefefe, 0xfefefe, 0, 0, 0xfefefe, 0xfefefe});
    copy(source, {1, 0, 3, 1}, same, {2, 0, 3, 1}, CopyFilter::linear);
    check_equal(f.read({same})[2] & 0xffffff, 0x7f7f7fu, "Filtered copy");
    const auto packed = f.image(r5g6b5, 4, 4, true);
    f.write({source}, 4, 4, std::array<std::uint32_t, 16>{0xff0000, 0x00ff00, 0x0000ff});
    copy(source, {0, 0, 4, 4}, packed, {0, 0, 4, 4});
    check_equal<std::uint32_t>(f.read<std::uint16_t>({packed})[1], 0x07e0, "Conversion to R5G6B5");
}

void scissor_and_viewport(Fixture& f) {
    f.clear(black);
    const auto corners = quad(-1, 1, 1, -1, white);
    auto call = f.call(corners);
    call.viewport = {.x = 2, .y = 1, .width = 4, .height = 6};
    call.scissor = Rect{0, 3, 5, 100};
    f.draw(call);
    const auto pixels = f.read({f.target});
    for (std::uint32_t y = 0; y < size; ++y) {
        for (std::uint32_t x = 0; x < size; ++x) {
            const bool inside = x >= 2 && x < 5 && y >= 3 && y < 7;
            check_equal(pixels[y * size + x], inside ? white : black, "Viewport and scissor");
        }
    }
}

// Every D3DDECLTYPE arrives in a program as the documented four floats.
void vertex_types(Fixture& f) {
    struct Case {
        std::uint8_t type;
        std::array<std::uint32_t, 4> bits;
        std::array<float, 4> expected;
    };
    const auto one = std::bit_cast<std::uint32_t>(1.5f);
    const std::array cases{
        Case{0, {one}, {1.5f, 0, 0, 1}},
        Case{1, {one, one}, {1.5f, 1.5f, 0, 1}},
        Case{2, {one, one, one}, {1.5f, 1.5f, 1.5f, 1}},
        Case{3, {one, one, one, one}, {1.5f, 1.5f, 1.5f, 1.5f}},
        Case{4, {0x00ff00ff}, {1, 0, 1, 0}},
        Case{5, {0x04030201}, {1, 2, 3, 4}},
        Case{6, {0xfffe0003}, {3, -2, 0, 1}},
        Case{7, {0xfffe0003, 0x00050004}, {3, -2, 4, 5}},
        Case{8, {0xff0000ff}, {1, 0, 0, 1}},
        Case{9, {0x80017fff}, {1, -1, 0, 1}},
        Case{10, {0x80017fff, 0x00007fff}, {1, -1, 1, 0}},
        Case{11, {0x0000ffff}, {1, 0, 0, 1}},
        Case{12, {0x0000ffff, 0xffff0000}, {1, 0, 0, 1}},
        Case{13, {0xc0000000u | 3u << 20 | 2u << 10 | 1u}, {1, 2, 3, 1}},
        Case{14, {511u | 513u << 10}, {1, -1, 0, 1}},
        Case{15, {0xc0003e00}, {1.5f, -2, 0, 1}},
        Case{16, {0xc0003e00, 0x3c003400}, {1.5f, -2, 0.25f, 1}},
    };
    const auto floats = f.image(116, 1, 1, true);
    const auto shader = pixel("o = t;");
    for (const auto& test : cases) {
        struct Typed {
            std::array<float, 4> position;
            std::array<std::uint32_t, 4> value;
        };
        std::array<Typed, 4> vertices{};
        const auto corners = quad(-1, 1, 1, -1, white);
        for (std::size_t i = 0; i < 4; ++i) {
            vertices[i] = {{corners[i].x, corners[i].y, 0, 1}, test.bits};
        }
        const std::array layout{VertexElement{0, 0, 3, 0}, VertexElement{0, 16, test.type, 7}};
        auto call = f.call(corners);
        call.targets.color[0] = {floats};
        call.viewport = {.width = 1, .height = 1};
        call.elements = layout;
        call.streams[0] = {.bytes = std::as_bytes(std::span(vertices)), .stride = sizeof(Typed)};
        call.pixel_program = shader;
        f.draw(call);
        const auto value = f.read<std::array<float, 4>>({floats})[0];
        require(value == test.expected, std::format("D3DDECLTYPE {}: {}, {}, {}, {}", test.type, value[0], value[1],
                                                    value[2], value[3]));
    }
}

void batches(Fixture& f) {
    constexpr std::uint32_t columns = 32;
    constexpr std::uint32_t count = columns * columns;
    const auto target = f.image(a8r8g8b8, columns, columns, true);
    const auto color = [](std::uint32_t i, std::uint32_t round) { return 0xff000000 | (i * 4099 + round * 77); };
    std::vector<Vertex> vertices;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto x = static_cast<float>(i % columns) / columns * 2 - 1;
        const auto y = 1 - static_cast<float>(i / columns) / columns * 2;
        for (const auto& corner : quad(x, y, x + 2.0f / columns, y - 2.0f / columns, white)) {
            vertices.push_back(corner);
        }
    }
    constexpr std::array<std::uint16_t, 6> indices{0, 1, 2, 2, 1, 3};
    const auto constant = pixel("o = k[0];", 16);
    const auto before = vulkan_renderer_statistics(*f.renderer);
    const auto start = std::chrono::steady_clock::now();
    constexpr std::uint32_t rounds = 5;
    for (std::uint32_t round = 0; round < rounds; ++round) {
        for (std::uint32_t i = 0; i < count; ++i) {
            auto call = f.call(vertices, 4);
            call.targets.color[0] = {target};
            call.viewport = {.width = columns, .height = columns};
            call.streams[0].identity = 1;
            call.streams[0].revision = 1;
            call.indices = std::as_bytes(std::span(indices));
            call.index_identity = 2;
            call.index_revision = 1;
            call.vertex_count = 6;
            call.base_vertex = static_cast<std::int32_t>(i * 4);
            const auto argb = color(i, round);
            const std::array<float, 4> value{static_cast<float>(argb >> 16 & 255) / 255,
                                             static_cast<float>(argb >> 8 & 255) / 255,
                                             static_cast<float>(argb & 255) / 255, 1};
            call.pixel_program = constant;
            call.pixel_constants = std::as_bytes(std::span(value));
            f.draw(call);
        }
        f.renderer->flush();
    }
    const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    const auto after = vulkan_renderer_statistics(*f.renderer);
    const auto pixels = f.read({target});
    for (std::uint32_t i = 0; i < count; ++i) {
        check_equal(pixels[i], color(i, rounds - 1), "Batched draws");
    }
    check_equal<std::uint64_t>(after.submissions - before.submissions, rounds, "Submissions");
    check_equal<std::uint64_t>(after.cached_buffers - before.cached_buffers, 2, "Cached buffers");
    require(after.pipelines - before.pipelines <= 1, "The batch needs one pipeline");
    std::printf("%u draws in %.1f ms (%.1f us each), %llu passes, %llu bytes streamed\n", rounds * count, elapsed,
                elapsed * 1000 / (rounds * count),
                static_cast<unsigned long long>(after.rendering_passes - before.rendering_passes),
                static_cast<unsigned long long>(after.streamed_bytes - before.streamed_bytes));

    // A new revision replaces a cached buffer, with earlier draws unaffected, at any stream offset.
    f.clear(black);
    auto moving = quad(-1, 1, 0, -1, red);
    const auto repeated = [&](std::uint64_t revision) {
        auto call = f.call(moving);
        call.streams[0].identity = 3;
        call.streams[0].revision = revision;
        for (int i = 0; i < 4; ++i) {
            f.draw(call);
        }
    };
    repeated(1);
    moving = quad(0, 1, 1, -1, green);
    repeated(2);
    std::array<Vertex, 6> longer{};
    std::ranges::copy(quad(-1, 0, 0, -1, blue), longer.begin() + 2);
    auto offset = f.call(longer);
    offset.vertex_count = 4;
    offset.streams[0] = {.bytes = std::as_bytes(std::span(longer)).subspan(2 * sizeof(Vertex)),
                         .stride = sizeof(Vertex), .identity = 4, .revision = 1, .offset = 2 * sizeof(Vertex)};
    for (int i = 0; i < 4; ++i) {
        f.draw(offset);
    }
    offset.first = 2; // The same buffer from its start.
    offset.streams[0].bytes = std::as_bytes(std::span(longer));
    offset.streams[0].offset = 0;
    f.draw(offset);
    f.renderer->forget_buffer(3);
    f.renderer->forget_buffer(4);
    const auto result = f.read({f.target});
    check_equal(result[0], red, "First buffer revision");
    check_equal(result[7], green, "Second buffer revision");
    check_equal(result[7 * size], blue, "Buffer at an offset");
}

// What passes load and store: a clear that begins one loads nothing, a texture drawn first doesn't split the picture that
// samples it, and a depth that every frame clears isn't stored, until one wants it after all.
void pass_work(Fixture&) {
#if defined(_WIN32)
    _putenv_s("QILIN_TILED", "1"); // (a card with memory of its own stores all depth)
    Fixture f(nullptr);
    _putenv_s("QILIN_TILED", "");
#else
    setenv("QILIN_TILED", "1", 1);
    Fixture f(nullptr);
    unsetenv("QILIN_TILED");
#endif
    const auto color = f.image(a8r8g8b8, 64, 64, true);
    const auto depth = f.renderer->create_image({.width = 64, .height = 64, .format = 75, .depth_stencil = true});
    const auto other = f.image(a8r8g8b8, 16, 16, true);
    const std::array all{Rect{0, 0, 64, 64}};
    const Targets targets{.color = {ImageView{color}}, .depth = {depth}};
    const auto corners = quad(-1, 1, 1, -1, green);
    const auto clear = [&](std::uint32_t flags, float z) {
        check_equal<std::uint32_t>(f.renderer->clear(targets, all, flags, red, z, 0), 0, "Clear");
    };
    const auto frame = [&](bool clears) {
        const auto before = vulkan_renderer_statistics(*f.renderer).work;
        const std::array small{Rect{0, 0, 16, 16}};
        check_equal<std::uint32_t>(f.renderer->clear({.color = {ImageView{other}}}, small, 1, blue, 1, 0), 0, "Clear");
        if (clears) {
            clear(7, 1);
        }
        auto call = f.call(corners);
        call.targets = targets;
        call.viewport = {.width = 64, .height = 64};
        call.output.depth_test = true;
        call.output.depth_write = true;
        call.output.depth_compare = 4; // less or equal
        f.draw(call);
        VulkanFinishedFrame done;
        check_equal<std::uint32_t>(finish_vulkan_frame(*f.renderer, {color}, {}, done, {}, depth), 0, "Finish");
        return vulkan_renderer_statistics(*f.renderer).work - before;
    };
    constexpr std::uint64_t pixels = 64 * 64;
    const auto first = frame(true);
    check_equal<std::uint64_t>(first.passes, 2, "Passes");
    check_equal<std::uint64_t>(first.loaded, 0, "Loaded after clears");
    require(first.stored > pixels * 4 + 16 * 16 * 4, "The depth is stored at first");
    check_equal<std::uint64_t>(first.clears, 0, "Clears outside passes");
    for (int i = 0; i < 10; ++i) {
        static_cast<void>(frame(true));
    }
    const auto settled = frame(true);
    check_equal<std::uint64_t>(settled.stored, pixels * 4 + 16 * 16 * 4, "Stored: the colors alone");
    check_equal(f.read({color})[0], green, "Drawn all the same");
    f.reports.clear();
    static_cast<void>(frame(false));
    require(f.reports.find("still wanted") != std::string::npos, "A depth wanted after all is reported");
    f.reports.clear();
    for (int i = 0; i < 10; ++i) {
        static_cast<void>(frame(true));
    }
    require(frame(true).stored > settled.stored, "Stored from then on");
    // A clear in the middle of a pass, and one of half of it.
    clear(7, 1);
    const std::array half{Rect{0, 0, 32, 64}};
    check_equal<std::uint32_t>(f.renderer->clear(targets, half, 1, blue, 1, 0), 0, "Clear");
    const auto texels = f.read({color});
    require(texels[0] == blue && texels[63] == red, "A part cleared after the whole");
}

void occlusion_queries(Fixture& f) {
    f.clear(black);
    const auto all = f.renderer->begin_occlusion();
    f.draw(f.call(quad(-1, 1, 1, 0, red)));
    const auto inner = f.renderer->begin_occlusion();
    f.draw(f.call(quad(-1, 1, 0, 0, green)));
    f.renderer->end_occlusion(inner);
    require(!f.renderer->occlusion(all), "A running query has no count");
    f.clear(black); // Another rendering pass.
    f.draw(f.call(quad(-1, 0, 1, -1, red)));
    f.renderer->end_occlusion(all);
    const auto nothing = f.renderer->begin_occlusion();
    f.renderer->end_occlusion(nothing);
    const auto mark = f.renderer->mark();
    while (!f.renderer->reached(mark)) {
        std::this_thread::yield();
    }
    check_equal<std::uint64_t>(f.renderer->occlusion(all).value(), size * size + size * size / 4, "Occlusion count");
    check_equal<std::uint64_t>(f.renderer->occlusion(inner).value(), size * size / 4, "Inner occlusion count");
    check_equal<std::uint64_t>(f.renderer->occlusion(nothing).value(), 0, "Empty occlusion count");
    for (const auto query : {all, inner, nothing}) {
        f.renderer->forget_occlusion(query);
    }
}

// A later session keeps every pipeline of the one before, also while it still makes them.
void kept_pipelines(Fixture& f) {
    const auto named = [](const ProgramRef& program, std::uint64_t identity) {
        auto copy = std::make_shared<Program>(*program);
        copy->identity = identity;
        return ProgramRef(std::move(copy));
    };
    const std::array programs{named(f.vertex, 1), named(f.colored, 2)};
    const auto draw = [&](Fixture& on, bool blend) {
        on.clear(black);
        auto call = on.call(quad(-1, 1, 1, -1, green));
        call.vertex_program = programs[0];
        call.pixel_program = programs[1];
        call.output.blend = blend;
        on.draw(call);
        check_equal(on.at(3, 3), green, "A draw with a kept pipeline");
    };
    Fixture first(nullptr);
    draw(first, false);
    const auto one = first.renderer->save_pipelines();
    draw(first, true);
    const auto both = first.renderer->save_pipelines();
    require(both.size() > one.size(), "The second pipeline is not kept");
    const auto find = [&](std::uint64_t identity) {
        return identity && identity <= programs.size() ? programs[identity - 1] : nullptr;
    };
    Fixture second(nullptr);
    second.renderer->prepare_pipelines(both, find);
    check_equal(second.renderer->save_pipelines().size(), both.size(), "Kept before the first draw");
    draw(second, true);
    check_equal(second.renderer->save_pipelines().size(), both.size(), "Kept after a draw");
    Fixture third(nullptr);
    third.renderer->prepare_pipelines(both, [](std::uint64_t) { return ProgramRef(); });
    require(third.renderer->save_pipelines().size() < one.size(), "Pipelines without their programs were kept");
}

// DXT textures on a device with BC textures and on one without, where they are decoded: the same pictures.
void block_textures(Fixture& f) {
    const auto without = [&] {
#if defined(_WIN32)
        _putenv_s("QILIN_NO_BC", "1");
        auto made = std::make_unique<Fixture>(nullptr);
        _putenv_s("QILIN_NO_BC", "");
#else
        setenv("QILIN_NO_BC", "1", 1);
        auto made = std::make_unique<Fixture>(nullptr);
        unsetenv("QILIN_NO_BC");
#endif
        return made;
    }();
    std::uint32_t seed = 7;
    const auto next = [&] { return std::byte(static_cast<std::uint8_t>((seed = seed * 1103515245 + 12345) >> 16)); };
    for (const char kind : {'1', '3', '5'}) {
        const auto format = 0x00545844u | static_cast<std::uint32_t>(kind) << 24;
        const std::uint32_t block = kind == '1' ? 8 : 16;
        std::array<std::byte, 64> blocks{};
        for (auto& b : blocks) b = next();
        for (const std::uint32_t edge : {8u, 6u}) {
            std::array<std::vector<std::uint32_t>, 4> seen;
            for (std::size_t device = 0; device < 2; ++device) {
                auto& on = device ? *without : f;
                const auto image = on.image(format, edge, edge, false, 3);
                on.clear(0x12345678);
                auto picture = on.sampled(image);
                check_equal(picture[9], kind == '1' ? black : 0u, "A DXT texture never written");
                const auto write = [&](std::uint32_t level, const ImageRegion& region) {
                    on.check(on.renderer->write_image({image, level}, region, blocks, block * 2, block * 4),
                             "write_image");
                };
                write(0, {.width = 8, .height = 8});
                write(0, {.left = 4, .width = 4, .height = 4}); // One block again, in another place.
                write(1, {.width = 4, .height = 4});
                write(2, {.width = 4, .height = 4});
                seen[device] = on.sampled(image);
                seen[2 + device] = on.sampled(image, {.mip = 1, .max_mip_level = 1});
            }
            for (std::size_t i = 0; i < 4; i += 2) {
                for (std::size_t texel = 0; texel < seen[i].size(); ++texel) {
                    for (std::uint32_t shift = 0; shift < 32; shift += 8) {
                        const auto one = static_cast<int>(seen[i][texel] >> shift & 255);
                        const auto other = static_cast<int>(seen[i + 1][texel] >> shift & 255);
                        // (A card may round the colors between: a GTX 1080 Ti takes 5/8 for 3/5.)
                        require(std::abs(one - other) <= 7,
                                std::format("DXT{} {}x{} texel {}: {:#x} and decoded {:#x}", kind, edge, edge, texel,
                                            seen[i][texel], seen[i + 1][texel]));
                    }
                }
            }
        }
    }
}

// What a device without the optional parts of Vulkan gets in their place.
void plain_vulkan(Fixture&) {
#if defined(_WIN32)
    _putenv_s("QILIN_PLAIN_VULKAN", "1");
    Fixture f(nullptr);
    _putenv_s("QILIN_PLAIN_VULKAN", "");
#else
    setenv("QILIN_PLAIN_VULKAN", "1", 1);
    Fixture f(nullptr);
    unsetenv("QILIN_PLAIN_VULKAN");
#endif
    format_case(f, 26, 1, std::array<std::uint16_t, 1>{0x1234}, 0x11223344);
    format_case(f, 52, 1, std::array<std::uint8_t, 1>{0x8f}, 0x88ffffff);
    format_case(f, 52, 1, std::array<std::uint8_t, 1>{0xf3}, 0xff333333);
    format_case(f, 81, 1, std::array<std::uint16_t, 1>{0x8080}, 0xff808080);
    const auto texture = f.image(a8r8g8b8, 2, 1);
    f.write({texture}, 2, 1, std::array{red, green});
    auto vertices = quad(-1, 1, 1, -1, white);
    for (auto& corner : vertices) {
        corner.u = corner.u * 4 - 2;
    }
    constexpr std::array<std::array<std::uint32_t, 2>, 4> borders{{
        {0xff202020, black}, {0xffe0f0e0, white}, {0x10101010, 0u}, {white, white},
    }};
    for (const auto [wanted, shown] : borders) {
        auto call = f.call(vertices);
        call.pixel_program = f.textured;
        call.textures[0] = texture;
        call.samplers[0] = {.address_u = 4, .address_v = 1, .border_color = wanted};
        f.draw(call);
        check_equal(f.at(0, 0), shown, std::format("The border color in place of {:#x}", wanted));
        check_equal(f.at(4, 0), red, "The texture within its border");
    }
    // Vertices 26 bytes apart, which MoltenVK can't read where they are.
    constexpr std::uint32_t stride = 26;
    std::array<std::byte, stride * 4> bytes{};
    std::array<std::byte, stride * 4> colors{};
    const auto corners = quad(-1, 1, 1, -1, green);
    for (std::size_t i = 0; i < 4; ++i) {
        std::memcpy(bytes.data() + i * stride, &corners[i], stride);  // (its v isn't read)
        std::memcpy(colors.data() + i * stride, &corners[i].color, 4);
    }
    constexpr std::array apart{VertexElement{0, 0, 3, 0}, VertexElement{1, 0, 4, 5}};
    auto call = f.call(corners);
    call.elements = apart;
    call.streams[0] = {.bytes = bytes, .stride = stride};
    call.streams[1] = {.bytes = colors, .stride = stride};
    f.draw(call);
    check_equal(f.at(5, 5), green, "Vertices 26 bytes apart");
}

// Depth images that stay in a tiled card's own memory: a pass that is interrupted goes on with its depth, and one that is
// to be sampled after all is made again at its next clear.
void tiled_depth(Fixture&) {
    const auto log = std::make_shared<pirates::smoke::VulkanValidationLog>();
#if defined(_WIN32)
    _putenv_s("QILIN_TILED", "1");
    Fixture f(log);
    _putenv_s("QILIN_TILED", "");
#else
    setenv("QILIN_TILED", "1", 1);
    Fixture f(log);
    unsetenv("QILIN_TILED");
#endif
    sample_vulkan_depth(*f.renderer, false);
    const auto depth = f.depth(75);
    const Targets targets{.color = {ImageView{f.target}}, .depth = {depth}};
    const auto frame = [&](bool sampled) {
        f.check(f.renderer->clear(targets, std::array{whole}, 7, black, 1, 0), "clear");
        const auto nearer = quad(-1, 1, 0, -1, red, 0.25f);
        const auto farther = quad(-1, 1, 1, -1, green, 0.75f);
        for (const auto& corners : {nearer, farther}) {
            auto call = f.call(corners);
            call.targets = targets;
            call.output.depth_test = true;
            call.output.depth_write = true;
            call.output.depth_compare = 4;
            f.draw(call);
            check_equal(f.at(0, 0), red, "The nearer one"); // Read back: the pass ends and goes on.
        }
        check_equal(f.at(size - 1, 0), green, "Beside it");
        VulkanFinishedFrame done;
        f.check(finish_vulkan_frame(*f.renderer, {f.target}, sampled ? depth : nullptr, done, {}, sampled ? nullptr : depth),
                "finish_vulkan_frame");
        return static_cast<bool>(done.depth.view);
    };
    for (int i = 0; i < 12; ++i) {
        require(!frame(false), "No depth was asked for");
    }
    sample_vulkan_depth(*f.renderer, true);
    require(frame(true) && frame(true), "A depth to sample");
    sample_vulkan_depth(*f.renderer, false);
    static_cast<void>(frame(false));
    require(f.reports.empty(), f.reports);
    log->require_clean();
}

// A device that is lost between two frames says so, and nothing is drawn after it.
void lost_device(Fixture&) {
    Fixture f(nullptr);
    require(!vulkan_renderer_lost(*f.renderer), "A new renderer is lost");
    lose_vulkan_renderer(*f.renderer);
    require(vulkan_renderer_lost(*f.renderer) &&
                !f.renderer->create_image({.width = 4, .height = 4, .format = a8r8g8b8}),
            "An image on a lost device");
}

// More samplers than are kept: one used all along is made again after the others are let go.
void many_samplers(Fixture& f) {
    const auto texture = f.image(a8r8g8b8, 1, 1);
    f.write({texture}, 1, 1, std::array{green});
    const auto both = pixel("o = texture(s0, t.xy) * texture(s1, t.xy);", 0, 3);
    const auto vertices = quad(-1, 1, 1, -1, white);
    auto call = f.call(vertices);
    call.pixel_program = both;
    call.textures[0] = call.textures[1] = texture;
    for (std::uint32_t i = 0; i < 1100; ++i) {
        call.samplers[1].lod_bias = static_cast<float>(i) / 1024;
        f.draw(call);
    }
    check_equal(f.at(3, 3), green, "Drawn with many samplers");
    f.clear(black);
    f.draw(call);
    check_equal(f.at(3, 3), green, "Drawn after they were let go");
}

void refusals(Fixture& f) {
    constexpr std::uint32_t invalid_call = 0x8876086c;
    f.clear(red);
    const auto refuse = [&](const DrawCall& call, std::string_view text) {
        f.reports.clear();
        check_equal(f.renderer->draw(call), invalid_call, text);
        require(f.reports.find(text) != std::string::npos, std::format("'{}' is not named in '{}'", text, f.reports));
    };
    const auto vertices = quad(-1, 1, 1, -1, green);
    const auto depth = f.depth(d24s8);
    const auto state = [&](std::string_view text, auto&& change) {
        auto call = f.call(vertices);
        call.targets.depth = {depth};
        call.output.depth_test = true;
        call.output.depth_compare = 8;
        call.output.blend = true;
        call.output.stencil = true;
        call.output.two_sided_stencil = true;
        change(call.output);
        refuse(call, text);
    };
    state("D3DCULL 9", [](OutputState& output) { output.cull = 9; });
    state("D3DFILLMODE 4", [](OutputState& output) { output.fill = 4; });
    state("D3DCMPFUNC 0", [](OutputState& output) { output.depth_compare = 0; });
    state("D3DCMPFUNC 9", [](OutputState& output) { output.back.compare = 9; });
    state("D3DSTENCILOP 11", [](OutputState& output) { output.front.depth_fail = 11; });
    state("D3DBLEND 16", [](OutputState& output) { output.source_blend = 16; });
    state("D3DBLEND 0", [](OutputState& output) { output.destination_blend = 0; });
    state("D3DBLENDOP 6", [](OutputState& output) { output.blend_op = 6; });
    auto call = f.call(vertices, 4);
    const std::array<std::uint16_t, 2> indices{};
    call.indices = std::as_bytes(std::span(indices));
    refuse(call, "exceed a buffer of 4 bytes");
    call = f.call(vertices);
    call.pixel_program = f.textured;
    call.samplers[0].address_u = 7;
    refuse(call, "D3DTEXTUREADDRESS 7");
    call = f.call(vertices);
    call.pixel_program = f.textured;
    call.textures[0] = f.image(a8r8g8b8, 2, 2, false, 1, ImageKind::cube);
    refuse(call, "another kind of texture");
    f.reports.clear();
    require(!f.renderer->create_image({.width = 4, .height = 4, .format = 0x32595559}), "YUY2 was created");
    require(f.reports.find("'YUY2'") != std::string::npos, "The refused format is not named");
    check_equal(f.at(3, 3), red, "The target after refused draws");
    f.draw(f.call(vertices));
    check_equal(f.at(3, 3), green, "A draw after refused draws");
    // Vertices past the end of a stream read as zero instead of failing.
    call = f.call(std::span(vertices).first(3));
    call.vertex_count = 4;
    f.draw(call);
}

} // namespace

int main() {
    const auto log = std::make_shared<pirates::smoke::VulkanValidationLog>();
    int failures = 0;
    try {
        Fixture fixture(log);
        const auto run = [&](const char* name, void (*test)(Fixture&)) {
            try {
                fixture.reports.clear();
                test(fixture);
                std::printf("ok   %s\n", name);
            } catch (const std::exception& error) {
                ++failures;
                std::printf("FAIL %s: %s\n", name, error.what());
            }
        };
        run("clears", clears);
        run("geometry", geometry);
        run("culling", culling);
        run("depth and stencil", depth_and_stencil);
        run("blending", blending);
        run("formats", formats);
        run("mipmaps", mipmaps);
        run("addressing", addressing);
        run("cubes and volumes", cubes_and_volumes);
        run("render to texture", render_to_texture);
        run("copies", copies);
        run("scissor and viewport", scissor_and_viewport);
        run("vertex types", vertex_types);
        run("batches", batches);
        run("occlusion queries", occlusion_queries);
        run("kept_pipelines", kept_pipelines);
        run("block textures", block_textures);
        run("pass work", pass_work);
        run("many samplers", many_samplers);
        run("plain Vulkan", plain_vulkan);
        run("tiled depth", tiled_depth);
        run("lost device", lost_device);
        run("refusals", refusals);
    } catch (const std::exception& error) {
        ++failures;
        std::printf("FAIL setup: %s\n", error.what());
    }
    try {
        log->require_clean();
        std::printf("Validation %s\n", log->enabled() ? "clean" : "not enabled");
    } catch (const std::exception& error) {
        ++failures;
        std::printf("FAIL %s\n", error.what());
    }
    return failures ? 1 : 0;
}
