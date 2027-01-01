#include "d3d9_program_source.hpp"
#include "d3d9_program_test_gpu.hpp"
#include "d3d9_shader.hpp"
#include "d3d9_state.hpp"
#include "legacy_shader.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <format>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <map>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

using namespace pirates::d3d9;
using Words = std::vector<std::uint32_t>;
using pirates::test::Vertex;

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}
void require_near(const Vector4& actual, const Vector4& expected, float tolerance, const std::string& message) {
    for (std::size_t lane = 0; lane < 4; ++lane) {
        if (!(std::abs(actual[lane] - expected[lane]) <= tolerance)) {
            throw std::runtime_error(std::format("{}: got ({}, {}, {}, {}), expected ({}, {}, {}, {})", message,
                actual[0], actual[1], actual[2], actual[3], expected[0], expected[1], expected[2], expected[3]));
        }
    }
}
void require_unsupported(const std::function<void()>& action, std::string_view name) {
    try {
        action();
    } catch (const std::runtime_error& error) {
        require(std::string_view(error.what()).contains(name),
                std::format("The error for {} says only: {}", name, error.what()));
        return;
    }
    throw std::runtime_error(std::format("Unsupported {} was accepted", name));
}
constexpr std::uint32_t bits(float value) { return std::bit_cast<std::uint32_t>(value); }

class TestImage final : public Image {
public:
    explicit TestImage(ImageKind kind) { description_.kind = kind; }
    [[nodiscard]] const ImageDesc& description() const noexcept override { return description_; }

private:
    ImageDesc description_{.width = 4, .height = 4};
};

[[maybe_unused]] constexpr Matrix identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
Matrix translation(float x, float y, float z) { return {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, x, y, z, 1}; }
Matrix scaling(float x, float y, float z) { return {x, 0, 0, 0, 0, y, 0, 0, 0, 0, z, 0, 0, 0, 0, 1}; }

// A device with an 16x16 viewport and orthographic identity transforms.
struct Device {
    Registers registers = default_registers(true);
    std::array<std::shared_ptr<Image>, pixel_samplers> textures{};
    std::vector<VertexElement> elements{{0, 0, 2, 0}};
    std::vector<Light> lights;
    std::uint32_t texcoord_sizes{0x5555}; // Two components per set.
    bool pretransformed{};
    std::shared_ptr<const Words> vertex_shader;
    std::shared_ptr<const Words> pixel_shader;
    std::uint32_t primitive{4};

    Device() {
        registers.viewport = {0, 0, 16, 16, 0, 1};
        registers.render_states[137] = 0; // D3DRS_LIGHTING
    }
    std::uint32_t& render(std::uint32_t state) { return registers.render_states[state]; }
    std::uint32_t& stage(std::uint32_t index, std::uint32_t state) { return registers.stage_states[index][state]; }
    void attribute(std::initializer_list<std::uint8_t> locations) {
        for (const auto location : locations) elements.push_back({0, 0, 3, location});
    }
    void combiner(std::uint32_t index, std::uint32_t operation, std::uint32_t arg1, std::uint32_t arg2,
                  std::uint32_t arg0 = 1) {
        stage(index, 1) = operation;
        stage(index, 2) = arg1;
        stage(index, 3) = arg2;
        stage(index, 26) = arg0;
        stage(index, 4) = 2;
        stage(index, 5) = 1;
    }
    [[nodiscard]] ProgramInputs inputs() const {
        const auto& r = registers;
        return ProgramInputs{
            .render_states = r.render_states, .stage_states = r.stage_states, .samplers = r.samplers,
            .textures = textures, .elements = elements, .pretransformed = pretransformed,
            .texcoord_sizes = texcoord_sizes, .viewport = r.viewport, .view = r.view, .projection = r.projection,
            .world = r.world, .texture_matrices = r.texture_matrices, .material = r.material, .lights = lights,
            .clip_planes = r.clip_planes, .vertex_floats = r.vertex_floats, .vertex_ints = r.vertex_ints,
            .vertex_bools = r.vertex_bools, .pixel_floats = r.pixel_floats, .pixel_ints = r.pixel_ints,
            .pixel_bools = r.pixel_bools, .vertex_shader = vertex_shader, .pixel_shader = pixel_shader,
            .primitive = primitive,
        };
    }
};

// ---- A minimal shader assembler

enum File : std::uint32_t {
    temp = 0, input = 1, constant = 2, texture = 3, address = 3, raster = 4, color = 5, output = 6, integer = 7,
    target = 8, depth = 9, sampler = 10, boolean = 14, loop = 15, label = 18, predicate = 19,
};
constexpr std::uint32_t reg(File file, std::uint32_t index) {
    return 0x80000000u | ((file & 7u) << 28) | ((file & 0x18u) << 8) | index;
}
constexpr std::uint32_t dst(File file, std::uint32_t index, std::uint32_t mask = 15, std::uint32_t modifier = 0) {
    return reg(file, index) | (mask << 16) | (modifier << 20); // Bits 20-23 modify the result, 24-27 shift it.
}
constexpr std::uint32_t xyzw = 0xe4;
constexpr std::uint32_t src(File file, std::uint32_t index, std::uint32_t swizzle = xyzw, std::uint32_t modifier = 0) {
    return reg(file, index) | (swizzle << 16) | (modifier << 24);
}
constexpr std::uint32_t lane(std::uint32_t index) { return index * 0x55u; }

class Assembler {
public:
    Assembler(std::uint32_t version) : words_{version}, modern_((version & 0xff00u) > 0x100u) {}
    Assembler& op(std::uint32_t opcode, std::initializer_list<std::uint32_t> operands = {}) {
        const auto length = modern_ ? static_cast<std::uint32_t>(operands.size()) << 24 : 0u;
        words_.push_back(opcode | length);
        words_.insert(words_.end(), operands);
        return *this;
    }
    Assembler& def(std::uint32_t index, Vector4 v) {
        return op(81, {dst(constant, index), bits(v[0]), bits(v[1]), bits(v[2]), bits(v[3])});
    }
    Assembler& dcl(std::uint32_t usage, std::uint32_t index, std::uint32_t destination) {
        return op(31, {0x80000000u | usage | (index << 16), destination});
    }
    [[nodiscard]] std::shared_ptr<const Words> end() {
        words_.push_back(0xffff);
        return std::make_shared<const Words>(words_);
    }

private:
    Words words_;
    bool modern_;
};
[[maybe_unused]] constexpr std::uint32_t vs11 = 0xfffe0101, vs20 = 0xfffe0200, vs2x = 0xfffe0201, vs30 = 0xfffe0300;
constexpr std::uint32_t ps11 = 0xffff0101, ps14 = 0xffff0104, ps20 = 0xffff0200, ps2x = 0xffff0201, ps30 = 0xffff0300;
[[maybe_unused]] constexpr std::uint32_t coissue = 0x40000000, predicated = 0x10000000;
enum Op : std::uint32_t {
    mov = 1, add = 2, mad = 4, mul = 5, rcp = 6, rsq = 7, dp4 = 9, lrp = 18, m4x4 = 20, call = 25, loop_ = 27, ret = 28,
    endloop = 29, label_ = 30, rep = 38, endrep = 39, if_ = 40, ifc = 41, else_ = 42, endif = 43, mova = 46, defi = 48,
    texcrd = 64, texkill = 65, tex = 66, texbem = 67, texbeml = 68, pad3 = 73, tex3 = 74, spec3 = 76, vspec3 = 77,
    rgb2 = 82, bem_ = 89, setp = 94, phase = 0xfffd,
};

// Writes one interpolated register unchanged.
std::shared_ptr<const Words> show(std::uint32_t usage, std::uint32_t index) {
    if (usage == 10)
        return Assembler(ps20).dcl(0, 0, dst(input, index)).op(mov, {dst(target, 0), src(input, index)}).end();
    return Assembler(ps20).dcl(0, 0, dst(texture, index)).op(mov, {dst(target, 0), src(texture, index)}).end();
}

// ---- CPU checks

// The GLSL reference of every program a builder made, by identity.
class References {
public:
    const detail::BuiltProgram& of(const ProgramBuilder& builder, const ProgramRef& program) {
        if (const auto found = programs_.find(program->identity); found != programs_.end()) return found->second;
        update(builder);
        return programs_.at(program->identity);
    }
    void update(const ProgramBuilder& builder) {
        const auto saved = builder.save();
        const auto recipes = detail::recipes(saved);
        require(recipes.has_value(), "saved recipes cannot be read");
        for (const auto& recipe : *recipes) {
            if (programs_.contains(recipe.identity)) continue;
            if (recipe.vertex.vertex_point_size || recipe.vertex.absent) continue; // Unknown to the reference.
            auto reference = detail::reference_program(recipe);
            const auto made = builder.find(recipe.identity);
            require(made != nullptr, "a recipe names no program");
            const auto& expected = *reference.program;
            const bool same = made->constant_bytes == expected.constant_bytes &&
                made->sampler_mask == expected.sampler_mask && made->sampler_kinds == expected.sampler_kinds &&
                made->clip_distances == expected.clip_distances &&
                made->attribute_mask == expected.attribute_mask;
            require(same, std::format("the reference has another interface: constants {} and {}, attributes {:x} and "
                                      "{:x}, samplers {:x} and {:x}",
                                      made->constant_bytes, expected.constant_bytes, made->attribute_mask,
                                      expected.attribute_mask, made->sampler_mask, expected.sampler_mask));
            std::optional<detail::ShaderInfo> info;
            if (!recipe.bytecode.empty()) info = detail::inspect_shader(recipe.bytecode);
            const auto* known = info ? &*info : nullptr;
            const auto again = recipe.stage == ProgramStage::vertex
                ? detail::build_vertex_program(recipe.vertex, recipe.bytecode, known)
                : detail::build_pixel_program(recipe.pixel, recipe.bytecode, known);
            require(again.segments == reference.segments && again.varyings == reference.varyings,
                    "the reference has another uniform layout or other varyings");
            programs_.emplace(recipe.identity, std::move(reference));
        }
    }
    [[nodiscard]] std::size_t size() const { return programs_.size(); }

private:
    std::map<std::uint64_t, detail::BuiltProgram> programs_;
};
void compare_interfaces(const ProgramBuilder& builder) {
    References references;
    references.update(builder);
}

// Program::motion: valid, with what the renderer needs, and only the program's own parts and the scale in its block.
void check_motion(const ProgramPair& pair, bool pretransformed) {
    const auto parts = [](const Program& of, const Program& program) {
        for (const auto& part : of.layout) {
            const bool known = detail::Slot(part.slot) == detail::Slot::motion_scale ||
                std::ranges::any_of(program.layout, [&](const ConstantSlot& s) {
                    return s.slot == part.slot && s.first == part.first && s.count == part.count;
                });
            require(known && part.offset + part.count * 16u <= of.constant_bytes, "a motion program has another part");
        }
    };
    const auto vertex = pair.vertex->motion(false);
    require(!vertex || !pretransformed, "a pretransformed draw has a motion program");
    for (const bool covering : {false, true}) {
        const auto pixel = pair.pixel->motion(covering);
        if (!pixel) continue;
        require(pixel == pair.pixel->motion(covering) && pixel->stage == ProgramStage::pixel &&
                pixel->identity != pair.pixel->identity, "a motion program is not its own");
        require(!(pixel->sampler_mask & ~pair.pixel->sampler_mask), "a motion program reads another texture");
        pirates::shader::validate_spirv(pixel->spirv);
        parts(*pixel, *pair.pixel);
    }
    if (!vertex) return;
    pirates::shader::validate_spirv(vertex->spirv);
    parts(*vertex, *pair.vertex);
    require(vertex->place_before > 15 || (vertex->attribute_mask & (1u << vertex->place_before) &&
            !(pair.vertex->attribute_mask & (1u << vertex->place_before))), "the last position has no attribute");
}

ProgramPair checked(ProgramBuilder& builder, const Device& device, const std::string& name) {
    try {
        auto pair = builder.build(device.inputs());
        for (const auto& program : {pair.vertex, pair.pixel}) pirates::shader::validate_spirv(program->spirv);
        require(pair.vertex->stage == ProgramStage::vertex && pair.pixel->stage == ProgramStage::pixel, "wrong stage");
        require(pair.vertex_constants.size() == pair.vertex->constant_bytes &&
                pair.pixel_constants.size() == pair.pixel->constant_bytes, "wrong constant size");
        check_motion(pair, device.pretransformed);
        return pair;
    } catch (const std::exception& error) {
        throw std::runtime_error(name + ": " + error.what());
    }
}

Vector4 constant_at(const std::vector<std::byte>& bytes, std::size_t index) {
    Vector4 value{};
    require(bytes.size() >= (index + 1) * 16, "constant block is too small");
    std::memcpy(value.data(), bytes.data() + index * 16, 16);
    return value;
}

void test_fixed_pixel_states() {
    ProgramBuilder builder;
    const auto flat = std::make_shared<TestImage>(ImageKind::flat);
    for (std::uint32_t operation = 2; operation <= 26; ++operation) {
        Device device;
        device.textures[0] = device.textures[1] = flat;
        device.attribute({5, 6, 7, 8});
        device.combiner(0, operation, 2, 0, 3);
        if (operation < 18 || operation > 23) {
            device.stage(0, 4) = operation;
            device.stage(0, 5) = 2 | 0x10;
            device.stage(0, 6) = 6;
            device.stage(0, 27) = 4;
        }
        device.combiner(1, 4, 2, 1);
        static_cast<void>(checked(builder, device, std::format("operation {}", operation)));
    }
    for (std::uint32_t source = 0; source <= 6; ++source) {
        for (const auto modifier : {0u, 0x10u, 0x20u, 0x30u}) {
            Device device;
            device.textures[0] = flat;
            device.combiner(0, 4, source | modifier, 1);
            static_cast<void>(checked(builder, device, std::format("argument {}", source | modifier)));
        }
    }
    for (std::uint32_t function = 1; function <= 8; ++function) {
        Device device;
        device.render(15) = 1;
        device.render(25) = function;
        static_cast<void>(checked(builder, device, std::format("alpha function {}", function)));
    }
    for (const auto kind : {ImageKind::flat, ImageKind::cube, ImageKind::volume}) {
        for (const auto flags : {0u, 2u, 256u, 259u, 260u}) {
            Device device;
            device.textures[0] = std::make_shared<TestImage>(kind);
            device.attribute({7});
            device.stage(0, 24) = flags;
            const auto pair = checked(builder, device, std::format("sampler kind, flags {}", flags));
            require(pair.pixel->sampler_mask == 1 && pair.pixel->sampler_kinds[0] == kind, "wrong sampler kind");
        }
    }
    for (std::uint32_t mode = 0; mode <= 3; ++mode) {
        for (const bool table : {false, true}) {
            for (const bool perspective : {false, true}) {
                Device device;
                device.render(28) = 1;
                device.render(48) = perspective;
                device.render(table ? 35 : 140) = mode;
                if (perspective) device.registers.projection = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 1, 0, 0, -1, 0};
                static_cast<void>(checked(builder, device, std::format("fog mode {}", mode)));
            }
        }
    }
    Device device;
    device.render(9) = 1;
    device.render(29) = 1;
    device.render(194) = 1;
    device.render(156) = 1;
    device.primitive = 1;
    device.textures[0] = flat;
    const auto pair = checked(builder, device, "flat, specular, gamma, sprite");
    require(pair.vertex->attribute_mask == 1, "missing attributes or sprite coordinates are read");

    // All eight stages, writing TEMP and CURRENT in turn.
    Device cascade;
    for (std::uint32_t stage = 0; stage < 8; ++stage) {
        cascade.textures[stage] = flat;
        cascade.combiner(stage, stage % 2 ? 26u : 25u, 2, 1, 5);
        cascade.stage(stage, 28) = stage % 2 ? 1 : 5;
    }
    require(checked(builder, cascade, "eight stages").pixel->sampler_mask == 0xff, "a stage was dropped");
    cascade.textures[3] = nullptr;
    require(checked(builder, cascade, "missing texture").pixel->sampler_mask == 7,
            "a missing texture must end the cascade");
    compare_interfaces(builder);
}

void test_fixed_vertex_states() {
    ProgramBuilder builder;
    for (std::uint32_t variant = 0; variant < 256; ++variant) {
        Device device;
        device.attribute({3, 5, 6, 7});
        device.render(137) = variant & 1;
        device.render(29) = (variant >> 1) & 1;
        device.render(142) = (variant >> 2) & 1;
        device.render(143) = (variant >> 3) & 1;
        device.render(152) = variant & 16 ? 0x25 : 0;
        device.render(141) = (variant >> 5) & 1;
        device.render(157) = (variant >> 6) & 1;
        device.render(28) = 1;
        device.render(140) = variant & 128 ? 3 : 1;
        device.render(48) = (variant >> 2) & 1;
        device.lights = {{}};
        const auto pair = checked(builder, device, std::format("vertex variant {}", variant));
        require(pair.vertex->clip_distances == (variant & 16 ? 3u : 0u), "wrong clip distance count");
    }
    for (std::uint32_t generation = 0; generation <= 4; ++generation) {
        for (std::uint32_t count = 0; count <= 4; ++count) {
            for (std::uint32_t size = 0; size < 4; ++size) {
                Device device;
                device.textures[0] = std::make_shared<TestImage>(ImageKind::flat);
                device.attribute({3, 7});
                device.texcoord_sizes = size;
                device.stage(0, 11) = generation << 16;
                device.stage(0, 24) = count | (size & 1 ? 256u : 0u);
                static_cast<void>(checked(builder, device, std::format("texcoord {} {} {}", generation, count, size)));
            }
        }
    }
    for (const auto blend : {1u, 2u, 3u, 256u}) {
        for (const auto type : {5u, 4u}) {
            for (const bool indexed : {false, true}) {
                Device device;
                device.attribute({1, 3});
                device.elements.push_back({0, 0, static_cast<std::uint8_t>(type), 2});
                device.render(151) = blend;
                device.render(167) = indexed;
                device.render(137) = 1;
                const auto pair = checked(builder, device, std::format("vertex blend {}", blend));
                if (indexed) require(pair.vertex->constant_bytes > 256 * 48, "the matrix palette is incomplete");
            }
        }
    }
    Device device;
    device.pretransformed = true;
    device.attribute({5, 6, 7});
    device.render(28) = 1;
    device.textures[0] = std::make_shared<TestImage>(ImageKind::flat);
    static_cast<void>(checked(builder, device, "pretransformed"));
    compare_interfaces(builder);
}

void test_cache_identity() {
    ProgramBuilder builder;
    Device device;
    device.attribute({3, 5, 7});
    device.textures[0] = std::make_shared<TestImage>(ImageKind::flat);
    device.combiner(0, 4, 2, 3);
    device.render(137) = 1;
    device.lights = {{}};
    const auto first = builder.build(device.inputs());
    device.render(60) = 0x12345678;              // Texture factor.
    device.render(24) = 17;                      // Alpha reference without a test.
    device.render(36) = bits(5);                 // Fog start without fog.
    device.stage(0, 26) = 6;                     // An argument the operation ignores.
    device.stage(5, 2) = 3;                      // A stage past the end.
    device.lights.push_back({.type = 2});
    device.registers.material.diffuse = {1, 0, 0, 1};
    device.registers.world[0] = translation(1, 2, 3);
    device.registers.viewport.width = 8;
    device.textures[0] = std::make_shared<TestImage>(ImageKind::flat);
    const auto second = builder.build(device.inputs());
    require(first.vertex == second.vertex && first.pixel == second.pixel, "data changed a program key");
    require(first.vertex_constants != second.vertex_constants && first.pixel_constants != second.pixel_constants,
            "constants did not change");
    device.stage(0, 1) = 5;
    require(builder.build(device.inputs()).pixel != first.pixel, "an operation is missing from the key");
    device.render(143) = 1;
    require(builder.build(device.inputs()).vertex != first.vertex, "normalization is missing from the key");

    // Equal bytecode shares programs, also through different allocations.
    Device programmable;
    programmable.pixel_shader = show(10, 0);
    const auto shown = builder.build(programmable.inputs());
    programmable.pixel_shader = show(10, 0);
    require(builder.build(programmable.inputs()).pixel == shown.pixel, "equal bytecode was translated twice");
    programmable.render(15) = 1;
    programmable.render(25) = 5;
    require(builder.build(programmable.inputs()).pixel != shown.pixel, "the alpha test is missing from the key");
}

void test_recipes() {
    ProgramBuilder builder;
    Device device;
    device.attribute({5, 7});
    device.textures[0] = std::make_shared<TestImage>(ImageKind::volume);
    const auto fixed = builder.build(device.inputs());
    device.pixel_shader = show(5, 2);
    device.render(15) = 1;
    device.render(25) = 5;
    const auto shown = builder.build(device.inputs());
    auto saved = builder.save();

    // Another session, in which the shaders are numbered differently.
    ProgramBuilder later;
    require(later.accepts_shader(ProgramStage::pixel, *show(10, 0)), "a shader was rejected");
    require(later.load(saved) == 4, "a recipe was not prepared");
    const auto again = later.build(device.inputs());
    require(later.find(shown.pixel->identity) == again.pixel && later.find(shown.vertex->identity) == again.vertex,
            "a loaded program was not found by the draw");
    require(again.pixel->spirv == shown.pixel->spirv && again.vertex->spirv == shown.vertex->spirv,
            "the same recipe gave another program");
    for (const bool covering : {false, true}) {
        const auto motion = shown.pixel->motion(covering);
        require(motion && later.find(motion->identity) && later.find(motion->identity)->spirv == motion->spirv,
                "a motion program was not found");
    }
    const auto moved = shown.vertex->motion(false);
    require(moved && later.find(moved->identity) == again.vertex->motion(false), "a motion program was not found");
    device.pixel_shader = nullptr;
    device.render(15) = 0;
    require(later.build(device.inputs()).pixel == later.find(fixed.pixel->identity), "a fixed program was not found");
    require(later.find(1) == nullptr && fixed.pixel->identity != shown.pixel->identity, "identities are wrong");

    // What the game is known to draw with: all of it can be made, and each pipeline finds its programs.
    // (Another VertexKey or PixelKey wants the list made again: tools/known_programs.py.)
    ProgramBuilder first_run;
    require(first_run.load_known() > 50, "the known programs were not made");
    const auto known = known_pipeline_words();
    std::size_t at = 0;
    for (; at < known.size(); at += 1 + known[at]) {
        for (const std::size_t half : {1u, 3u}) {
            require(first_run.find(known[at + half] | std::uint64_t{known[at + half + 1]} << 32) != nullptr,
                    "a known pipeline's program is missing");
        }
    }
    require(at == known.size() && at > 0, "the known pipelines are cut");

    saved[saved.size() / 2] ^= std::byte{1};
    require(ProgramBuilder().load(saved) == 0, "damaged recipes were used");
    saved.resize(saved.size() - 4);
    require(ProgramBuilder().load(saved) == 0 && ProgramBuilder().load({}) == 0, "cut recipes were used");
}

void test_shared_locations() {
    ProgramBuilder builder;
    Device device;
    device.vertex_shader = Assembler(vs11).dcl(0, 0, dst(input, 0)).dcl(10, 2, dst(input, 1))
        .op(mov, {dst(raster, 0), src(input, 0)}).op(mov, {dst(color, 0), src(input, 1)}).end();
    device.elements.push_back({0, 0, 3, 1, 10});
    require(builder.build(device.inputs()).vertex->attribute_mask == 3, "COLOR2 was not read");
    device.elements.back().usage = 1;
    require(builder.build(device.inputs()).vertex->attribute_mask == 1, "BLENDWEIGHT was read as COLOR2");
    Device blended;
    blended.render(151) = 1;
    blended.elements.push_back({0, 0, 3, 1, 10});
    require_unsupported([&] { static_cast<void>(builder.build(blended.inputs())); }, "BLENDWEIGHT");
}

void test_constant_packing() {
    ProgramBuilder builder;
    Device device;
    device.registers.viewport = {0, 0, 640, 480, 0, 1};
    device.registers.world[0] = scaling(2, 3, 4);
    device.registers.view = translation(10, 20, 30);
    device.registers.projection = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 2, 1, 0, 0, -5, 0};
    device.render(154) = bits(3);
    auto pair = builder.build(device.inputs());
    require(pair.vertex->constant_bytes == 80 && pair.pixel->constant_bytes == 0, "unexpected block sizes");
    require_near(constant_at(pair.vertex_constants, 0), {1.0f / 640, 1.0f / 480, 3, 0}, 0, "viewport constants");
    require_near(constant_at(pair.vertex_constants, 1), {2, 0, 0, 10}, 0, "x column");
    require_near(constant_at(pair.vertex_constants, 2), {0, 3, 0, 20}, 0, "y column");
    require_near(constant_at(pair.vertex_constants, 3), {0, 0, 8, 55}, 0, "z column");
    require_near(constant_at(pair.vertex_constants, 4), {0, 0, 4, 30}, 0, "w column");

    Device screen;
    screen.pretransformed = true;
    screen.registers.viewport = {100, 50, 200, 100, 0.25f, 0.75f};
    pair = builder.build(screen.inputs());
    require_near(constant_at(pair.vertex_constants, 0), {0.01f, 0.02f, 2, 0}, 1e-7f, "target scale");
    require_near(constant_at(pair.vertex_constants, 1), {-1.995f, -1.99f, -0.5f, 1}, 1e-6f, "target offset");

    Device output;
    output.attribute({5});
    output.combiner(0, 4, 3, 6);
    output.render(60) = 0x80ff3300;
    output.stage(0, 32) = 0xff0000ff;
    output.render(28) = 1;
    output.render(34) = 0x00336699;
    output.render(35) = 3;
    output.render(36) = bits(10);
    output.render(37) = bits(30);
    output.render(15) = 1;
    output.render(25) = 5;
    output.render(24) = 0xa0;
    pair = builder.build(output.inputs());
    require(pair.pixel->constant_bytes == 64, "unexpected pixel block size");
    require_near(constant_at(pair.pixel_constants, 0), {0, 0, 1, 1}, 0, "stage constant");
    require_near(constant_at(pair.pixel_constants, 1), {1, 0.2f, 0, 128.0f / 255}, 1e-6f, "texture factor");
    require_near(constant_at(pair.pixel_constants, 2), {0.2f, 0.4f, 0.6f, 160}, 1e-6f, "fog color and reference");
    require_near(constant_at(pair.pixel_constants, 3), {30, 0.05f, 1, 0}, 1e-6f, "fog range");

    // c[a0.x + 2] uploads the whole file, otherwise only the used prefix.
    Device shaders;
    shaders.registers.vertex_floats[7] = {1, 2, 3, 4};
    shaders.vertex_shader =
        Assembler(vs11).dcl(0, 0, dst(input, 0)).op(add, {dst(raster, 0), src(input, 0), src(constant, 7)}).end();
    pair = checked(builder, shaders, "constant prefix");
    require(pair.vertex->constant_bytes == 16 * 9, "unexpected constant prefix");
    require_near(constant_at(pair.vertex_constants, 8), {1, 2, 3, 4}, 0, "c7");
    shaders.vertex_shader = Assembler(vs11)
                                .dcl(0, 0, dst(input, 0))
                                .op(mov, {dst(address, 0, 1), src(input, 0, lane(0))})
                                .op(mov, {dst(raster, 0), src(constant, 2) | 0x2000u})
                                .end();
    require(checked(builder, shaders, "relative addressing").vertex->constant_bytes == 16 * 257,
            "c[a0] needs all constants");
}

void test_bytecode() {
    ProgramBuilder builder;
    const auto flat = std::make_shared<TestImage>(ImageKind::flat);
    const auto run = [&](std::shared_ptr<const Words> code, const std::string& name) {
        const auto stage = (code->front() >> 16) == 0xfffe ? ProgramStage::vertex : ProgramStage::pixel;
        require(builder.accepts_shader(stage, *code), name + " was rejected");
        require(
            !builder.accepts_shader(stage == ProgramStage::vertex ? ProgramStage::pixel : ProgramStage::vertex, *code),
            name + " was accepted for the wrong stage");
        Device device;
        (stage == ProgramStage::vertex ? device.vertex_shader : device.pixel_shader) = code;
        for (auto& texture : device.textures) texture = flat;
        device.render(28) = 1;
        device.render(152) = 3;
        static_cast<void>(checked(builder, device, name));
    };
    run(Assembler(ps11)
            .op(tex, {dst(texture, 0)})
            .op(texbem, {dst(texture, 1), src(texture, 0)})
            .op(texbeml, {dst(texture, 2), src(texture, 0)})
            .op(mul, {dst(texture, 2), src(texture, 2), src(texture, 1)})
            .op(mov, {dst(temp, 0), src(texture, 2)})
            .end(),
        "TEXBEM");
    for (const auto last : {tex3, spec3, vspec3}) {
        Assembler code(ps11);
        code.op(tex, {dst(texture, 0)}).op(pad3, {dst(texture, 1), src(texture, 0, xyzw, 4)})
            .op(pad3, {dst(texture, 2), src(texture, 0, xyzw, 4)});
        if (last == spec3) code.op(last, {dst(texture, 3), src(texture, 0, xyzw, 4), src(constant, 0)});
        else code.op(last, {dst(texture, 3), src(texture, 0, xyzw, 4)});
        run(code.op(mov, {dst(temp, 0), src(texture, 3)}).end(), std::format("3x3 lookup {}", std::uint32_t{last}));
    }
    run(Assembler(0xffff0102).op(tex, {dst(texture, 0)}).op(rgb2, {dst(texture, 1), src(texture, 0)})
            .op(mov, {dst(temp, 0), src(texture, 1)}).end(), "TEXREG2RGB");
    run(Assembler(ps14)
            .op(texcrd, {dst(temp, 0, 7), src(texture, 0)})
            .op(tex, {dst(temp, 1), src(texture, 1, 0xf4, 10)})
            .op(bem_, {dst(temp, 0, 3), src(temp, 0), src(temp, 1)})
            .op(phase)
            .op(tex, {dst(temp, 2), src(temp, 0)})
            .op(mul, {dst(temp, 0, 15, 0xd0), src(temp, 2), src(input, 0)})
            .end(),
        "ps_1_4");
    run(Assembler(vs2x)
            .op(defi, {dst(integer, 0), 3, 0, 1, 0})
            .dcl(0, 0, dst(input, 0))
            .op(mov, {dst(temp, 0), src(input, 0)})
            .op(loop_, {src(loop, 0), src(integer, 0)})
            .op(add, {dst(temp, 0), src(temp, 0), src(constant, 4) | 0x2000u, src(loop, 0)})
            .op(call, {src(label, 1)})
            .op(endloop)
            .op(if_, {src(boolean, 2)})
            .op(setp | (4u << 16), {dst(predicate, 0), src(temp, 0), src(constant, 0)})
            .op(mov | predicated, {dst(temp, 0, 7), src(predicate, 0), src(constant, 1)})
            .op(else_)
            .op(mova, {dst(address, 0, 1), src(temp, 0)})
            .op(endif)
            .op(mov, {dst(raster, 0), src(temp, 0)})
            .op(ret)
            .op(label_, {src(label, 1)})
            .op(mul, {dst(temp, 0), src(temp, 0), src(constant, 3)})
            .op(ret)
            .end(),
        "flow control");
    run(Assembler(ps30)
            .dcl(5, 3, dst(input, 0, 3))
            .dcl(5, 4, dst(input, 0, 12))
            .dcl(0, 0, 0x90031000u)
            .op(31, {0x98000000u, dst(sampler, 2)})
            .op(rep, {src(integer, 1)})
            .op(endrep)
            .op(ifc | (1u << 16), {src(input, 0, lane(0)), src(constant, 0, lane(0))})
            .op(texkill, {dst(input, 0, 3)})
            .op(endif)
            .op(tex, {dst(temp, 0), src(input, 0), src(sampler, 2)})
            .op(mov, {dst(target, 1), src(temp, 0)})
            .op(mov, {dst(target, 0), src(input, 0)})
            .end(),
        "ps_3_0");
    run(Assembler(vs30)
            .dcl(0, 0, dst(input, 0))
            .dcl(0, 0, dst(output, 0))
            .dcl(5, 1, dst(output, 1, 3))
            .dcl(11, 0, dst(output, 2, 1))
            .dcl(4, 0, dst(output, 3, 1))
            .op(mov, {dst(output, 0), src(input, 0)})
            .op(mov, {dst(output, 1, 3), src(input, 0)})
            .op(mov, {dst(output, 2, 1), src(input, 0)})
            .op(mov, {dst(output, 3, 1), src(input, 0)})
            .end(),
        "vs_3_0");
    run(Assembler(ps2x)
            .dcl(0, 0, dst(texture, 0))
            .op(31, {0xa0000000u, dst(sampler, 1)})
            .op(91, {dst(temp, 1), src(texture, 0)})
            .op(tex | (2u << 16), {dst(temp, 0), src(texture, 0), src(sampler, 1)})
            .op(mad, {dst(temp, 0), src(temp, 0), src(temp, 1), src(constant, 0)})
            .op(mov, {dst(target, 0), src(temp, 0)})
            .end(),
        "ps_2_x");
    compare_interfaces(builder);
    require(!builder.accepts_shader(ProgramStage::vertex, Words{vs11, 0xffff}), "an empty vertex shader was accepted");
    require(!builder.accepts_shader(ProgramStage::pixel, Words{ps11, 1, 0xffff}), "a truncated shader was accepted");
    require(!builder.accepts_shader(ProgramStage::pixel, Words{}), "empty bytecode was accepted");
    const auto weight_and_color = Assembler(vs11)
                                      .dcl(0, 0, dst(input, 0))
                                      .dcl(1, 0, dst(input, 1))
                                      .dcl(10, 2, dst(input, 2))
                                      .op(mov, {dst(raster, 0), src(input, 0)})
                                      .end();
    require(!builder.accepts_shader(ProgramStage::vertex, *weight_and_color),
            "COLOR2 and BLENDWEIGHT share a location");
    const auto sampled_vertex = Assembler(vs30).op(31, {0x90000000u, dst(sampler, 0)}).end();
    require(!builder.accepts_shader(ProgramStage::vertex, *sampled_vertex), "a vertex sampler was accepted");
}

void test_unsupported() {
    ProgramBuilder builder;
    const auto reject = [&](std::string_view name, const std::function<void(Device&)>& change) {
        Device device;
        device.attribute({1, 3, 5, 7});
        device.textures[0] = std::make_shared<TestImage>(ImageKind::flat);
        change(device);
        require_unsupported([&] { static_cast<void>(builder.build(device.inputs())); }, name);
    };
    reject("D3DTSS_COLOROP value 27", [](Device& d) { d.stage(0, 1) = 27; });
    reject("D3DTSS_COLOROP value 0", [](Device& d) { d.stage(0, 1) = 0; });
    reject("D3DTSS_ALPHAOP value 20", [](Device& d) { d.stage(0, 4) = 20; });
    reject("argument value 7", [](Device& d) { d.stage(0, 2) = 7; });
    reject("D3DTSS_RESULTARG value 2", [](Device& d) { d.stage(0, 28) = 2; });
    reject("D3DTSS_TEXCOORDINDEX", [](Device& d) { d.stage(0, 11) = 0x50000; });
    reject("D3DTSS_TEXTURETRANSFORMFLAGS", [](Device& d) { d.stage(0, 24) = 5; });
    reject("D3DRS_ALPHAFUNC", [](Device& d) { d.render(15) = 1; d.render(25) = 9; });
    reject("D3DRS_SHADEMODE", [](Device& d) { d.render(9) = 0; });
    reject("D3DRS_FOGTABLEMODE", [](Device& d) { d.render(28) = 1; d.render(35) = 4; });
    reject("D3DRS_FOGVERTEXMODE", [](Device& d) { d.render(28) = 1; d.render(140) = 4; });
    reject("D3DRS_VERTEXBLEND value 255", [](Device& d) { d.render(151) = 255; });
    reject("share attribute location 1", [](Device& d) { d.render(151) = 1; d.attribute({1}); });
    reject("BLENDINDICES", [](Device& d) { d.render(151) = 1; d.render(167) = 1; });
    reject("D3DMATERIALCOLORSOURCE", [](Device& d) { d.render(137) = 1; d.render(145) = 3; });
    reject("D3DLIGHTTYPE", [](Device& d) { d.render(137) = 1; d.lights = {{.type = 4}}; });
    reject("D3DRS_WRAP0", [](Device& d) { d.render(128) = 1; });
    reject("D3DRS_POINTSPRITEENABLE", [](Device& d) { d.render(156) = 1; d.primitive = 0; });
}

// ---- Numeric checks on the GPU

#ifdef PIRATES_TEST_GPU
using pirates::test::Gpu;
using pirates::test::TextureData;

std::array<Vertex, 3> covering(float z = 0.5f) {
    std::array<Vertex, 3> vertices{};
    vertices[0][0] = {-1, 1, z, 1};
    vertices[1][0] = {3, 1, z, 1};
    vertices[2][0] = {-1, -3, z, 1};
    return vertices;
}
void fill(std::span<Vertex> vertices, std::size_t location, Vector4 value) {
    for (auto& vertex : vertices) vertex[location] = value;
}

class Scene {
public:
    explicit Scene(Gpu& gpu) : gpu_(gpu) {}
    void filter_on_a_processor(bool on) { gpu_.filter_on_a_processor(on); }
    Vector4 center(const Device& device, std::span<const Vertex> vertices, std::span<const TextureData> textures = {}) {
        return pixel(draw(device, vertices, textures), 8, 8);
    }
    std::vector<Vector4> draw(const Device& device, std::span<const Vertex> vertices,
                              std::span<const TextureData> textures = {}) {
        ++draws;
        const auto pair = builder_.build(device.inputs());
        const auto pixels = gpu_.draw(pair, vertices, textures, device.primitive == 1);
        if (reference) compare(pair, pixels, vertices, textures, device.primitive == 1);
        return pixels;
    }
    // Draws again with the GLSL programs and the same constants.
    void compare(const ProgramPair& pair, const std::vector<Vector4>& pixels, std::span<const Vertex> vertices,
                 std::span<const TextureData> textures, bool points) {
        auto other = pair;
        other.vertex = references_.of(builder_, pair.vertex).program;
        other.pixel = references_.of(builder_, pair.pixel).program;
        const auto expected = gpu_.draw(other, vertices, textures, points);
        for (std::size_t at = 0; at < pixels.size(); ++at) {
            for (std::size_t lane = 0; lane < 4; ++lane) {
                const float want = expected[at][lane];
                const float got = pixels[at][lane];
                if (!std::isfinite(want)) { // Zero times infinity, or a normalized zero vector, in the reference.
                    ++undefined;
                    continue;
                }
                ++compared;
                if (want != 0 && want != 1) ++varied;
                if (bits(want) == bits(got) || want == got) {
                    ++exact;
                    continue;
                }
                const float error = std::abs(want - got) / std::max(1.0f, std::abs(want));
                if (!(error <= worst)) {
                    worst = std::isfinite(error) ? error : 1e30f;
                    worst_draw = draws;
                }
                if (!(error <= tolerance)) {
                    ++failed;
                    if (failed <= 8) {
                        std::printf("  draw %u (%s) pixel %zu, %zu lane %zu: %.9g, reference %.9g\n", draws,
                                    label.c_str(), at % 16, at / 16, lane, got, want);
                    }
                }
            }
        }
    }
    void report(const std::string& name) {
        std::printf("%s: %zu values compared with GLSL (%zu other than 0 and 1), %.3f%% identical, "
                    "largest relative difference %.3g (draw %u), "
                    "%zu beyond %.3g, %zu undefined in GLSL\n", name.c_str(), compared, varied,
                    compared ? 100.0 * static_cast<double>(exact) / static_cast<double>(compared) : 100.0, worst,
                    worst_draw, failed, tolerance, undefined);
        require(failed == 0, name + ": the SPIR-V and GLSL programs differ");
        compared = varied = exact = undefined = 0;
        worst = 0;
    }
    [[nodiscard]] const ProgramBuilder& builder() const { return builder_; }
    bool agrees(const Device& device, std::span<const Vertex> vertices, std::span<const TextureData> textures) {
        const auto before = failed;
        static_cast<void>(draw(device, vertices, textures));
        return failed == before;
    }

    bool reference{true};
    float tolerance{1e-4f};
    std::string label;
    static Vector4 pixel(const std::vector<Vector4>& pixels, std::size_t x, std::size_t y) {
        return pixels[y * 16 + x];
    }
    unsigned draws{};

private:
    Gpu& gpu_;
    ProgramBuilder builder_;
    References references_;
    std::size_t compared{}, varied{}, exact{}, undefined{}, failed{};
    float worst{};
    unsigned worst_draw{};
};

TextureData solid(Vector4 value) { return TextureData{std::vector<Vector4>(16, value)}; }
// Texel (x, y) holds (x, y) / 4.
TextureData ramp() {
    TextureData data;
    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 4; ++x) data.texels.push_back({static_cast<float>(x) / 4, static_cast<float>(y) / 4, 0, 1});
    }
    return data;
}

void gpu_positions(Scene& scene) {
    Device device;
    device.pretransformed = true;
    device.attribute({5});
    std::array<Vertex, 6> quad{};
    constexpr std::array<std::array<float, 2>, 6> corners{{{4, 5}, {8, 5}, {4, 9}, {4, 9}, {8, 5}, {8, 9}}};
    for (std::size_t i = 0; i < quad.size(); ++i) quad[i][0] = {corners[i][0], corners[i][1], 0.5f, 1};
    fill(quad, 5, {1, 0.5f, 0.25f, 1});
    const auto covered = [&](const std::vector<Vector4>& pixels, const std::string& name) {
        for (std::size_t y = 0; y < 16; ++y) {
            for (std::size_t x = 0; x < 16; ++x) {
                const bool inside = x >= 4 && x < 8 && y >= 5 && y < 9;
                require((Scene::pixel(pixels, x, y)[0] == 1) == inside, std::format("{}: pixel {}, {}", name, x, y));
            }
        }
    };
    covered(scene.draw(device, quad), "pretransformed");
    device.pretransformed = false; // The same rectangle through a D3D9 screen projection, without an offset.
    device.registers.projection = {0.125f, 0, 0, 0, 0, -0.125f, 0, 0, 0, 0, 1, 0, -1, 1, 0, 1};
    covered(scene.draw(device, quad), "transformed");
}

void gpu_lighting(Scene& scene) {
    Device device;
    device.attribute({3, 5});
    device.render(137) = 1;
    device.render(139) = 0xff333333; // 0.2
    auto vertices = covering();
    fill(vertices, 3, {0, 0, -2, 1});
    fill(vertices, 5, {0.5f, 1, 0.5f, 0.75f});
    device.registers.world[0] = scaling(1, 1, 1);
    device.registers.material = {.diffuse = {0.1f, 0.1f, 0.1f, 0.1f}, .ambient = {0.5f, 0.5f, 1, 1},
                                 .specular = {1, 0.5f, 0, 0.5f}, .emissive = {0, 0, 0.05f, 0}, .power = 2};
    device.render(143) = 1;
    device.lights = {
        {.type = 3, .diffuse = {0.5f, 0.25f, 0.5f, 1}, .ambient = {0.2f, 0, 0, 0}, .direction = {0, 3, 4}}};
    // N.L is 0.8. Diffuse comes from the vertex color, ambient from the material.
    require_near(scene.center(device, vertices),
                 {0.5f * 0.4f + 0.5f * 0.5f * 0.8f, 0.1f + 0.25f * 0.8f, 0.2f + 0.5f * 0.5f * 0.8f + 0.05f, 0.75f},
                 1e-4f, "directional light");
    device.render(141) = 0;
    require_near(scene.center(device, vertices), {0.2f + 0.04f, 0.1f + 0.02f, 0.2f + 0.04f + 0.05f, 0.1f}, 1e-4f,
                 "material colors");
    device.render(143) = 0; // The normal of length 2 doubles N.L.
    require_near(scene.center(device, vertices), {0.2f + 0.08f, 0.1f + 0.04f, 0.2f + 0.08f + 0.05f, 0.1f}, 1e-4f,
                 "unnormalized normal");

    // A point light two units in front of every vertex, seen through a pixel shader that returns the color.
    Device point;
    point.attribute({3});
    point.render(137) = 1;
    point.registers.material = {.diffuse = {1, 1, 1, 1}, .specular = {1, 1, 1, 0.25f}, .power = 3};
    point.pixel_shader = show(10, 0);
    auto single = covering();
    fill(single, 3, {0, 0, -1, 1});
    point.registers.projection = scaling(1, 1, 0);
    for (auto& vertex : single) vertex[0][2] = 2;
    point.lights = {{.type = 1, .diffuse = {1, 0.5f, 0, 0}, .position = {-1, 1, 0}, .range = 100, .attenuation0 = 1,
                     .attenuation1 = 0.5f, .attenuation2 = 0.25f}};
    // Only the first vertex is at distance 2, so read the pixel under it with flat shading.
    point.render(9) = 1;
    require_near(scene.center(point, single), {1.0f / 3, 0.5f / 3, 0, 1}, 1e-4f, "point light attenuation");
    point.lights[0].range = 1.5f;
    require_near(scene.center(point, single), {0, 0, 0, 1}, 1e-4f, "point light range");

    // A spot whose axis is 30 degrees away from the vertex, halfway between the cones in cosine.
    const float half = std::cos(0.5235988f);
    point.lights[0] = {.type = 2, .diffuse = {1, 1, 1, 0}, .position = {-1, 1, 0}, .direction = {0.5f, 0, half},
                       .range = 100, .falloff = 2, .attenuation0 = 1, .theta = 2 * std::acos(half + 0.1f),
                       .phi = 2 * std::acos(half - 0.1f)};
    require_near(scene.center(point, single), {0.25f, 0.25f, 0.25f, 1}, 1e-3f, "spot falloff");
    point.lights[0].phi = 2 * std::acos(half + 0.05f);
    require_near(scene.center(point, single), {0, 0, 0, 1}, 1e-4f, "outside the spot");

    // Specular: L = (0, 0.6, -0.8). With an infinite viewer H = norm(0, 0.6, -1.8), N.H = 0.9486833.
    point.render(29) = 1;
    point.render(142) = 0;
    point.pixel_shader = show(10, 1);
    point.lights = {{.type = 3, .specular = {1, 0.5f, 0, 0}, .direction = {0, -0.6f, 0.8f}}};
    const float shine = std::pow(1.8f / std::sqrt(3.6f), 3.0f);
    require_near(scene.center(point, single), {shine, shine / 2, 0, 0.25f}, 1e-4f, "specular");
    point.render(142) = 1; // Local viewer: the eye vector of (-1, 1, 2) is (1, -1, -2) / sqrt(6).
    const float e = 1 / std::sqrt(6.0f);
    const std::array h{e, 0.6f - e, -0.8f - 2 * e};
    const float local = std::pow(-h[2] / std::sqrt(h[0] * h[0] + h[1] * h[1] + h[2] * h[2]), 3.0f);
    require_near(scene.center(point, single), {local, local / 2, 0, 0.25f}, 1e-4f, "local viewer");
}

void gpu_fog(Scene& scene) {
    Device device;
    device.attribute({5, 6});
    device.render(28) = 1;
    device.render(34) = 0xff0000ff;
    device.render(36) = bits(1);
    device.render(37) = bits(5);
    device.render(38) = bits(0.25f);
    device.registers.projection = scaling(1, 1, 0.1f);
    auto vertices = covering(2);
    fill(vertices, 5, {1, 0, 0, 0.5f});
    fill(vertices, 6, {0, 0, 0, 0.3f});
    require_near(scene.center(device, vertices), {0.3f, 0, 0.7f, 0.5f}, 1e-4f, "specular alpha fog");
    device.render(140) = 3;
    require_near(scene.center(device, vertices), {0.75f, 0, 0.25f, 0.5f}, 1e-4f, "linear vertex fog");
    device.render(140) = 1;
    require_near(scene.center(device, vertices), {std::exp(-0.5f), 0, 1 - std::exp(-0.5f), 0.5f}, 1e-4f,
                 "exp vertex fog");
    device.render(140) = 2;
    require_near(scene.center(device, vertices), {std::exp(-0.25f), 0, 1 - std::exp(-0.25f), 0.5f}, 1e-4f,
                 "exp2 vertex fog");
    device.render(140) = 3;
    device.render(48) = 1;
    device.registers.view = translation(1, -1, 0); // The first vertex moves to (0, 0, 2), the others away from it.
    device.registers.projection = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0.1f, 0, -1, 1, 0, 1};
    const auto ranged = scene.draw(device, vertices);
    const float distant = std::clamp((5 - std::sqrt(20.0f)) / 4, 0.0f, 1.0f);
    // D3D9 samples pixel (0, 0) exactly at the corner, which is the first vertex.
    require_near(Scene::pixel(ranged, 0, 0), {0.75f, 0, 0.25f, 0.5f}, 1e-3f, "range fog near");
    require_near(Scene::pixel(ranged, 8, 0),
                 {0.75f * 0.75f + distant * 0.25f, 0, 1 - 0.75f * 0.75f - distant * 0.25f, 0.5f}, 1e-3f,
                 "range fog interpolation");

    Device table;
    table.attribute({5});
    table.render(28) = 1;
    table.render(34) = 0xff00ff00;
    table.render(35) = 3;
    table.render(36) = bits(0.25f);
    table.render(37) = bits(0.75f);
    auto depth = covering(0.4f);
    fill(depth, 5, {1, 0, 0, 1});
    require_near(scene.center(table, depth), {0.7f, 0.3f, 0, 1}, 1e-4f, "z table fog");
    // A projection with w = z uses eye distance.
    table.registers.projection = {4, 0, 0, 0, 0, 4, 0, 0, 0, 0, 0.1f, 1, 0, 0, 0, 0};
    table.render(36) = bits(2);
    table.render(37) = bits(10);
    for (auto& vertex : depth) vertex[0][2] = 4;
    require_near(scene.center(table, depth), {0.75f, 0.25f, 0, 1}, 1e-4f, "w table fog");
}

// The documented combiner formulas, evaluated independently of the generated code.
Vector4 reference(std::uint32_t op, Vector4 a, Vector4 b, Vector4 c, Vector4 diffuse, Vector4 texel, Vector4 factor,
                  Vector4 current) {
    Vector4 result{};
    const auto blend = [](float x, float y, float t) { return x * t + y * (1 - t); };
    const float dot =
        4 * ((a[0] - 0.5f) * (b[0] - 0.5f) + (a[1] - 0.5f) * (b[1] - 0.5f) + (a[2] - 0.5f) * (b[2] - 0.5f));
    for (std::size_t i = 0; i < 4; ++i) {
        float v = 0;
        switch (op) {
        case 2: v = a[i]; break;
        case 3: v = b[i]; break;
        case 4: v = a[i] * b[i]; break;
        case 5: v = a[i] * b[i] * 2; break;
        case 6: v = a[i] * b[i] * 4; break;
        case 7: v = a[i] + b[i]; break;
        case 8: v = a[i] + b[i] - 0.5f; break;
        case 9: v = (a[i] + b[i] - 0.5f) * 2; break;
        case 10: v = a[i] - b[i]; break;
        case 11: v = a[i] + b[i] - a[i] * b[i]; break;
        case 12: v = blend(a[i], b[i], diffuse[3]); break;
        case 13: v = blend(a[i], b[i], texel[3]); break;
        case 14: v = blend(a[i], b[i], factor[3]); break;
        case 15: v = a[i] + b[i] * (1 - texel[3]); break;
        case 16: v = blend(a[i], b[i], current[3]); break;
        case 18: v = a[i] + a[3] * b[i]; break;
        case 19: v = a[i] * b[i] + a[3]; break;
        case 20: v = (1 - a[3]) * b[i] + a[i]; break;
        case 21: v = (1 - a[i]) * b[i] + a[3]; break;
        case 24: v = dot; break;
        case 25: v = c[i] + a[i] * b[i]; break;
        case 26: v = blend(a[i], b[i], c[i]); break;
        default: throw std::runtime_error("no reference");
        }
        result[i] = std::clamp(v, 0.0f, 1.0f);
    }
    return result;
}

void gpu_combiners(Scene& scene) {
    const Vector4 diffuse{0.8f, 0.3f, 0.6f, 0.7f};
    const Vector4 texel{0.2f, 0.9f, 0.5f, 0.4f};
    const Vector4 factor{1, 0.2f, 0.4f, 0.6f}; // 0x99ff3366
    const std::array textures{solid(texel)};
    auto vertices = covering();
    fill(vertices, 5, diffuse);
    for (std::uint32_t op = 2; op <= 26; ++op) {
        if (op == 17 || op == 22 || op == 23) continue;
        Device device;
        device.attribute({5});
        device.textures[0] = std::make_shared<TestImage>(ImageKind::flat);
        device.render(60) = 0x99ff3366;
        device.combiner(0, op, 2, 0, 3);
        auto expected = reference(op, texel, diffuse, factor, diffuse, texel, factor, diffuse);
        if (op < 18 || op > 21) {
            device.stage(0, 4) = op;
            device.stage(0, 5) = 2;
            device.stage(0, 6) = 0;
            device.stage(0, 27) = 3;
        } else {
            expected[3] = diffuse[3];
        }
        require_near(scene.center(device, vertices, textures), expected, 1e-4f, std::format("combiner {}", op));
    }
    // Complement and alpha replicate, TEMP, stage constant and specular add.
    Device device;
    device.attribute({5, 6});
    fill(vertices, 6, {0.1f, 0.2f, 0.3f, 0});
    device.textures[0] = std::make_shared<TestImage>(ImageKind::flat);
    device.combiner(0, 4, 2 | 0x30, 6);
    device.stage(0, 32) = 0xffff8000;
    device.stage(0, 28) = 5;
    device.combiner(1, 7, 5, 0);
    device.render(29) = 1;
    require_near(scene.center(device, vertices, textures),
                 {1, 0.6f * 128 / 255 + 0.3f + 0.2f, 0.9f, 0.7f}, 1e-4f, "temporary result and specular add");
    device = Device{};
    device.attribute({5});
    device.render(15) = 1;
    device.render(25) = 7;
    device.render(24) = 179; // 0.7 rounds to 179.
    require_near(scene.center(device, vertices), diffuse, 1e-4f, "alpha test pass");
    device.render(25) = 5;
    require_near(scene.center(device, vertices), {}, 0, "alpha test discard");
}

void gpu_texture_coordinates(Scene& scene) {
    const std::array textures{ramp(), ramp()};
    auto vertices = covering();
    fill(vertices, 3, {0.6f, 0, -0.8f, 1});
    fill(vertices, 7, {0.125f, 0.375f, 2, 1});
    Device device;
    device.attribute({3, 7});
    device.textures[0] = std::make_shared<TestImage>(ImageKind::flat);
    device.combiner(0, 2, 2, 0);
    require_near(scene.center(device, vertices, textures), {0, 0.25f, 0, 1}, 1e-5f, "plain lookup");
    // For two-component coordinates the third row translates.
    device.registers.texture_matrices[0] = {2, 0, 0, 0, 0, 1, 0, 0, 0.5f, 0.25f, 1, 0, 9, 9, 9, 1};
    device.stage(0, 24) = 2;
    require_near(scene.center(device, vertices, textures), {0.75f, 0.5f, 0, 1}, 1e-5f, "texture translation");
    device.texcoord_sizes = 2;
    device.registers.texture_matrices[0] = scaling(6, 2, 1); // (0.75, 0.75, 2) / 2
    device.stage(0, 24) = 3 | 256;
    require_near(scene.center(device, vertices, textures), {0.25f, 0.25f, 0, 1}, 1e-5f, "projected lookup");

    Device generated;
    generated.attribute({3, 7});
    generated.pixel_shader = show(5, 0);
    generated.registers.view = translation(0, 0, 1);
    generated.registers.projection = translation(0, 0, -1);
    generated.stage(0, 11) = 1u << 16;
    require_near(scene.center(generated, vertices), {0.6f, 0, -0.8f, 1}, 1e-5f, "camera space normal");
    generated.stage(0, 11) = 2u << 16;
    require_near(scene.center(generated, vertices), {0, 0, 1.5f, 1}, 1e-4f, "camera space position");
    // Shrink x and y so that every eye vector is almost (0, 0, 1). The inverse transpose scales normals up by 1000.
    generated.registers.view = scaling(0.001f, 0.001f, 1);
    generated.registers.projection = scaling(1000, 1000, 1);
    fill(vertices, 3, {0.0006f, 0, -0.8f, 1});
    generated.stage(0, 11) = 3u << 16; // reflect((0, 0, 1), (0.6, 0, -0.8)) = (0.96, 0, -0.28)
    require_near(scene.center(generated, vertices), {0.96f, 0, -0.28f, 1}, 3e-3f, "camera space reflection");
    generated.stage(0, 11) = 4u << 16;
    require_near(scene.center(generated, vertices),
                 {0.5f + 0.96f / (2 * std::sqrt(0.96f * 0.96f + 1.28f * 1.28f)), 0.5f, 0, 1}, 3e-3f, "sphere map");

    // Bump environment mapping: the first texture moves the second lookup by (0.5, 0.25).
    Device bump;
    bump.attribute({7});
    bump.textures[0] = bump.textures[1] = device.textures[0];
    bump.combiner(0, 22, 2, 1);
    bump.combiner(1, 2, 2, 1);
    bump.stage(1, 11) = 0;
    bump.stage(0, 7) = bits(0.5f);  // _00
    bump.stage(0, 8) = bits(0);     // _01
    bump.stage(0, 9) = bits(-0.5f); // _10
    bump.stage(0, 10) = bits(-0.5f);
    const std::array bumped{solid({0.5f, -0.5f, 0.5f, 1}), ramp()};
    auto flat = covering();
    fill(flat, 7, {0.125f, 0.125f, 0, 1});
    require_near(scene.center(bump, flat, bumped), {0.5f, 0.25f, 0, 1}, 1e-5f, "bump environment map");
    bump.stage(0, 1) = 23;
    bump.stage(0, 22) = bits(0.5f);
    bump.stage(0, 23) = bits(0.25f);
    require_near(scene.center(bump, flat, bumped), {0.25f, 0.125f, 0, 1}, 1e-5f, "bump luminance");
    // The same displacement through ps_1_1 TEXBEM, which reads the matrix of its own stage.
    bump.stage(1, 7) = bits(0.5f);
    bump.stage(1, 9) = bits(-0.5f);
    bump.stage(1, 10) = bits(-0.5f);
    bump.stage(1, 24) = 256;
    bump.pixel_shader = Assembler(ps11).op(tex, {dst(texture, 0)}).op(texbem, {dst(texture, 1), src(texture, 0)})
        .op(mov, {dst(temp, 0), src(texture, 1)}).end();
    bump.texcoord_sizes = 3;
    fill(flat, 7, {0.25f, 0.25f, 0, 2});
    require_near(scene.center(bump, flat, bumped), {0.5f, 0.25f, 0, 1}, 1e-5f, "projected TEXBEM");
}

void gpu_blending(Scene& scene) {
    Device device;
    device.attribute({1, 5});
    device.elements.push_back({0, 0, 5, 2});
    device.pixel_shader = show(5, 0);
    device.stage(0, 11) = 2u << 16;
    device.registers.projection = scaling(1, 1, 0.01f);
    device.render(151) = 1;
    device.render(167) = 1;
    device.registers.world[3] = translation(0, 0, 8);
    device.registers.world[255] = translation(0, 0, 40);
    auto vertices = covering(0);
    fill(vertices, 1, {0.25f, 0, 0, 1});
    fill(vertices, 2, {3, 255, 0, 0});
    require_near(scene.center(device, vertices), {0, 0, 32, 1}, 1e-3f, "indexed blending");
    device.elements.back().type = 4; // D3DCOLOR indices arrive as RGBA, with the first index in blue.
    fill(vertices, 2, {0, 1, 3.0f / 255, 0});
    device.elements.back().location = 2;
    require_near(scene.center(device, vertices), {0, 0, 32, 1}, 1e-3f, "packed blend indices");

    device = Device{};
    device.attribute({5});
    device.registers.view = translation(0, 0, 1);
    device.registers.projection = translation(0, 0, -1);
    device.registers.clip_planes[1] = {1, 0, 0, 0};
    device.render(152) = 2;
    vertices = covering();
    fill(vertices, 5, {1, 1, 1, 1});
    const auto clipped = scene.draw(device, vertices);
    require(Scene::pixel(clipped, 6, 8)[0] == 0 && Scene::pixel(clipped, 9, 8)[0] == 1, "world space clip plane");

    Device point;
    point.primitive = 1;
    point.pretransformed = true;
    point.render(154) = bits(8);
    point.render(156) = 1;
    point.pixel_shader = show(5, 0);
    std::array<Vertex, 1> sprite{};
    sprite[0][0] = {7.5f, 7.5f, 0, 1};
    const auto pixels = scene.draw(point, sprite);
    require_near(Scene::pixel(pixels, 4, 11), {0.0625f, 0.9375f, 0, 1}, 1e-3f, "point sprite");
    require(Scene::pixel(pixels, 3, 8)[3] == 0 && Scene::pixel(pixels, 12, 8)[3] == 0, "point sprite size");
}

void gpu_bytecode(Scene& scene) {
    auto vertices = covering();
    Device device;
    device.registers.vertex_floats[0] = {1, 0, 0, 0};
    device.registers.vertex_floats[1] = {0, 1, 0, 0};
    device.registers.vertex_floats[2] = {0, 0, 1, 0};
    device.registers.vertex_floats[3] = {0, 0, 0, 1};
    device.registers.vertex_floats[12] = {0.1f, 0.2f, 0.3f, 0.4f};
    // c[a0.x + 10] with a0 = floor(2.9), and 1/0 * 0 = 0.
    device.vertex_shader = Assembler(vs11)
                               .def(20, {2.9f, 0, 1, 0})
                               .dcl(0, 0, dst(input, 0))
                               .op(m4x4, {dst(raster, 0), src(input, 0), src(constant, 0)})
                               .op(mov, {dst(address, 0, 1), src(constant, 20, lane(0))})
                               .op(rcp, {dst(temp, 1), src(constant, 20, lane(1))})
                               .op(mul, {dst(temp, 1), src(temp, 1), src(constant, 20, lane(1))})
                               .op(add, {dst(color, 0), src(constant, 10) | 0x2000u, src(temp, 1)})
                               .op(mov, {dst(output, 0, 3), src(constant, 12)})
                               .end();
    device.pixel_shader = show(10, 0);
    require_near(scene.center(device, vertices), {0.1f, 0.2f, 0.3f, 0.4f}, 1e-5f, "relative constants");
    device.pixel_shader = show(5, 0);
    require_near(scene.center(device, vertices), {0.1f, 0.2f, 0, 1}, 1e-5f, "partly written coordinate");
    device.pixel_shader = nullptr; // Bytecode vertices with fixed-function pixels.
    device.render(60) = 0xffffffff;
    device.combiner(0, 10, 3, 0);
    device.stage(0, 5) = 0;
    require_near(scene.center(device, vertices), {0.9f, 0.8f, 0.7f, 0.4f}, 1e-5f, "mixed stages");
    device.render(28) = 1;
    device.render(34) = 0x00000000;
    device.vertex_shader = Assembler(vs11).dcl(0, 0, dst(input, 0)).op(mov, {dst(raster, 0), src(input, 0)})
        .op(mov, {dst(color, 0), src(constant, 12)}).op(mov, {dst(raster, 1), src(constant, 12, lane(1))}).end();
    require_near(scene.center(device, vertices), {0.18f, 0.16f, 0.14f, 0.4f}, 1e-5f, "oFog");

    // Both halves of a coissued pair read r0 from before the pair.
    Device pixel;
    pixel.registers.pixel_floats[0] = {0.25f, 0.5f, 0.75f, 1};
    pixel.pixel_shader = Assembler(ps11)
                             .def(1, {0.125f, 0.125f, 0.125f, 0.5f})
                             .op(mov, {dst(temp, 0), src(constant, 1)})
                             .op(add, {dst(temp, 0, 7), src(temp, 0), src(constant, 0)})
                             .op(mov | coissue, {dst(temp, 0, 8), src(temp, 0, lane(2))})
                             .end();
    require_near(scene.center(pixel, vertices), {0.375f, 0.625f, 0.875f, 0.125f}, 1e-5f, "coissue");
    // 3 iterations, a subroutine, and a predicated write.
    pixel.registers.pixel_floats[2] = {0.1f, 0.1f, 0.1f, 0.1f};
    pixel.registers.pixel_ints[0] = {3, 0, 0, 0};
    pixel.pixel_shader = Assembler(ps2x).def(1, {0, 0, 0.25f, 0.5f}).op(mov, {dst(temp, 0), src(constant, 1)})
        .op(rep, {src(integer, 0)}).op(call, {src(label, 0)}).op(endrep)
        .op(setp | (1u << 16), {dst(predicate, 0), src(temp, 0), src(constant, 0)})
        .op(mov | predicated, {dst(temp, 0), src(predicate, 0), src(constant, 0, lane(3))})
        .op(mov, {dst(target, 0), src(temp, 0)}).op(ret).op(label_, {src(label, 0)})
        .op(add, {dst(temp, 0), src(temp, 0), src(constant, 2)}).op(ret).end();
    pixel.registers.pixel_floats[0] = {0.25f, 0.5f, 0.5f, 0.9f};
    require_near(scene.center(pixel, vertices), {0.9f, 0.3f, 0.9f, 0.8f}, 1e-5f, "flow control");
    // ps_1_4: t0 / w as the lookup coordinate, and a quarter of the result.
    const std::array textures{TextureData{}, ramp()};
    pixel.attribute({7});
    pixel.texcoord_sizes = 3;
    fill(vertices, 7, {1.25f, 0.75f, 0, 2});
    pixel.pixel_shader = Assembler(ps14).op(tex, {dst(temp, 1), src(texture, 0, 0xf4, 10)})
        .op(mov, {dst(temp, 0) | (14u << 24), src(temp, 1)}).end();
    pixel.textures[1] = std::make_shared<TestImage>(ImageKind::flat);
    require_near(scene.center(pixel, vertices, textures), {0.125f, 0.0625f, 0, 0.25f}, 1e-5f, "ps_1_4 projection");
}

// What the GLSL programs do not have: PSIZE, turned normals under blending, and zero times infinity.
void gpu_additions(Scene& scene) {
    scene.reference = false;
    Device point;
    point.primitive = 1;
    point.pretransformed = true;
    point.elements.push_back({0, 0, 0, 15, 4});
    point.render(166) = bits(6); // D3DRS_POINTSIZE_MAX
    point.render(155) = bits(2); // D3DRS_POINTSIZE_MIN
    std::array<Vertex, 1> sprite{};
    sprite[0][0] = {7.5f, 7.5f, 0, 1};
    const auto width = [&](float size) {
        sprite[0][15] = {size, 0, 0, 1};
        const auto pixels = scene.draw(point, sprite);
        int covered = 0;
        for (std::size_t x = 0; x < 16; ++x) covered += Scene::pixel(pixels, x, 8)[3] != 0;
        return covered;
    };
    require(width(4) == 4 && width(1) == 2 && width(20) == 6, "pretransformed point sizes");
    point.pretransformed = false;
    point.registers.projection = {0.125f, 0, 0, 0, 0, -0.125f, 0, 0, 0, 0, 1, 0, -1, 1, 0, 1};
    require(width(4) == 4 && width(1) == 2 && width(20) == 6, "point sizes");
    point.render(157) = 1;       // Scaled: viewport height * size / sqrt(A).
    point.render(158) = bits(16);
    require(width(1) == 4, "scaled point sizes");

    Device blended;
    blended.attribute({1, 3, 7});
    blended.render(151) = 1;
    blended.registers.world[0] = scaling(2, 1, 1);
    blended.registers.world[1] = scaling(2, 1, 1);
    blended.registers.view = identity;
    blended.stage(0, 11) = 1u << 16;
    blended.pixel_shader = show(5, 0);
    auto vertices = covering();
    fill(vertices, 1, {0.25f, 0, 0, 1});
    fill(vertices, 3, {1, 1, 0, 1});
    require_near(scene.center(blended, vertices), {0.5f, 1, 0, 1}, 1e-5f, "blended normal");
    blended.render(151) = 0;
    require_near(scene.center(blended, vertices), {0.5f, 1, 0, 1}, 1e-5f, "unblended normal");

    Device zero; // (1/0 * 1/0) * 0 + 0.25, with the zero in a constant register.
    zero.registers.pixel_floats[0] = {0, 0.25f, 0, 1};
    zero.pixel_shader = Assembler(ps20).op(rcp, {dst(temp, 0), src(constant, 0, lane(0))})
        .op(mul, {dst(temp, 0), src(temp, 0), src(temp, 0)})
        .op(mad, {dst(temp, 1), src(temp, 0), src(constant, 0, lane(0)), src(constant, 0, lane(1))})
        .op(dp4, {dst(temp, 1, 8), src(temp, 0), src(constant, 0, lane(0))})
        .op(mov, {dst(target, 0), src(temp, 1)}).end();
    require_near(scene.center(zero, vertices), {0.25f, 0.25f, 0.25f, 0}, 0, "zero times infinity");
    scene.reference = true;
}

class Random {
public:
    explicit Random(std::uint32_t seed) : engine_(seed) {}
    std::uint32_t below(std::uint32_t count) { return static_cast<std::uint32_t>(engine_() % count); }
    bool one_in(std::uint32_t count) { return below(count) == 0; }
    float real(float low, float high) {
        return low + (high - low) * static_cast<float>(engine_() >> 8) / static_cast<float>(1u << 24);
    }
    Vector4 vector(float low, float high) {
        Vector4 result{};
        for (auto& lane : result) lane = real(low, high);
        return result;
    }

private:
    std::mt19937 engine_;
};

Matrix rotation(Random& random) {
    const float a = random.real(-0.6f, 0.6f), b = random.real(-0.6f, 0.6f);
    const float ca = std::cos(a), sa = std::sin(a), cb = std::cos(b), sb = std::sin(b);
    return {ca, sa * cb, sa * sb, 0, -sa, ca * cb, ca * sb, 0, 0, -sb, cb, 0, random.real(-0.2f, 0.2f),
            random.real(-0.2f, 0.2f), random.real(-0.2f, 0.2f), 1};
}

// A fixed-function state with any mix of lights, combiners, coordinate generation, fog, blending and tests.
Device random_state(Random& random, const std::array<std::shared_ptr<TestImage>, 3>& images) {
    Device d;
    d.pretransformed = random.one_in(8);
    for (const auto location : std::array<std::uint8_t, 6>{3, 5, 6, 7, 8, 9}) {
        if (!random.one_in(4)) d.attribute({location});
    }
    d.texcoord_sizes = random.below(65536);
    d.render(137) = random.below(2);
    d.render(29) = random.below(2);
    d.render(142) = random.below(2);
    d.render(143) = random.below(2);
    d.render(141) = random.below(2);
    for (const auto state : {145u, 146u, 147u, 148u}) d.render(state) = random.below(3);
    d.render(139) = random.below(0xffffff);
    d.render(9) = random.one_in(4) ? 1 : 2;
    d.render(28) = random.below(2);
    d.render(random.below(2) ? 35 : 140) = random.below(4);
    d.render(48) = random.below(2);
    d.render(34) = random.below(0xffffff);
    d.render(36) = bits(random.real(0, 0.5f));
    d.render(37) = bits(random.real(0.6f, 2));
    d.render(38) = bits(random.real(0.1f, 1));
    d.render(60) = random.below(0x7fffffff) * 2;
    d.render(194) = random.one_in(4);
    if (random.one_in(3)) {
        d.render(15) = 1;
        d.render(25) = 2 + random.below(7); // With NEVER, validation warns of the missing output.
        d.render(24) = random.below(256);
    }
    if (random.one_in(4)) d.render(152) = random.below(64);
    for (auto& plane : d.registers.clip_planes) plane = {random.real(-1, 1), random.real(-1, 1), 0, 1};
    if (!d.pretransformed && random.one_in(4)) {
        d.render(151) = 1 + random.below(3);
        d.attribute({1});
        if (random.below(2)) {
            d.render(167) = 1;
            d.elements.push_back({0, 0, 5, 2});
        }
    }
    for (std::size_t index = 0; index < 4; ++index) d.registers.world[index] = rotation(random);
    d.registers.view = rotation(random);
    d.registers.view[14] = 1.5f;
    d.registers.projection = random.below(2) ? Matrix{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0.3f, 0, 0, 0, 0, 1}
                                             : Matrix{1.5f, 0, 0, 0, 0, 1.5f, 0, 0, 0, 0, 1.01f, 1, 0, 0, -0.1f, 0};
    d.registers.material = {random.vector(0, 1), random.vector(0, 1), random.vector(0, 1), random.vector(0, 0.3f),
                            random.one_in(4) ? 0.0f : random.real(1, 20)};
    const auto lights = random.below(5);
    for (std::uint32_t index = 0; index < lights; ++index) {
        Light light{.type = 1 + random.below(3), .diffuse = random.vector(0, 1), .specular = random.vector(0, 1),
                    .ambient = random.vector(0, 0.3f)};
        light.position = {random.real(-2, 2), random.real(-2, 2), random.real(-3, 0)};
        light.direction = {random.real(-0.5f, 0.5f), random.real(-0.5f, 0.5f), 1};
        light.range = random.real(1, 8);
        light.falloff = random.real(0.5f, 2);
        light.attenuation0 = random.real(0.2f, 1);
        light.attenuation1 = random.real(0, 0.5f);
        light.attenuation2 = random.real(0, 0.2f);
        light.theta = random.real(0.2f, 0.8f);
        light.phi = random.real(1, 2);
        d.lights.push_back(light);
    }
    const auto stages = random.below(5);
    for (std::uint32_t stage = 0; stage < 8; ++stage) {
        d.stage(stage, 1) = 1;
        if (stage >= stages) continue;
        const auto argument = [&] { return random.below(7) | (random.below(4) << 4); };
        std::uint32_t operation = 2 + random.below(25);
        d.combiner(stage, operation, argument(), argument(), argument());
        std::uint32_t alpha = 1 + random.below(26);
        if (alpha >= 18 && alpha <= 23) alpha = 4;
        d.stage(stage, 4) = alpha;
        d.stage(stage, 5) = argument();
        d.stage(stage, 6) = argument();
        d.stage(stage, 27) = argument();
        d.stage(stage, 28) = random.one_in(4) ? 5 : 1;
        d.stage(stage, 32) = random.below(0x7fffffff) * 2;
        d.stage(stage, 11) = random.below(3) | (random.one_in(3) ? random.below(5) << 16 : 0);
        d.stage(stage, 24) = random.one_in(2) ? 0 : random.below(5) | (random.one_in(3) ? 256 : 0);
        for (const auto state : {7u, 8u, 9u, 10u, 22u, 23u}) d.stage(stage, state) = bits(random.real(-0.5f, 0.5f));
        if (!random.one_in(6)) d.textures[stage] = images[random.one_in(3) ? 1 + random.below(2) : 0];
        d.registers.texture_matrices[stage] = rotation(random);
    }
    return d;
}

std::vector<Vertex> random_vertices(Random& random, bool pretransformed) {
    const auto triangle = covering();
    std::vector<Vertex> vertices(triangle.begin(), triangle.end());
    for (auto& vertex : vertices) {
        const auto position = vertex[0];
        for (std::size_t location = 1; location < 16; ++location) vertex[location] = random.vector(0.05f, 1);
        vertex[0] = pretransformed ? Vector4{position[0] * 12 + 8, position[1] * -12 + 8, 0.5f, random.real(0.5f, 1)}
                                   : Vector4{position[0] * 3, position[1] * 3, random.real(-0.3f, 0.3f), 1};
        vertex[1] = {random.real(0, 0.4f), random.real(0, 0.3f), random.real(0, 0.3f), 0};
        vertex[2] = {static_cast<float>(random.below(4)), static_cast<float>(random.below(4)),
                     static_cast<float>(random.below(4)), static_cast<float>(random.below(4))};
        vertex[3] = {random.real(-0.5f, 0.5f), random.real(-0.5f, 0.5f), -1, 1};
    }
    return vertices;
}
std::vector<TextureData> random_textures(Random& random) {
    std::vector<TextureData> textures(16);
    for (auto& texture : textures) {
        for (int texel = 0; texel < 16; ++texel) texture.texels.push_back(random.vector(0, 1));
    }
    return textures;
}

void gpu_random_states(Scene& scene, std::uint32_t count) {
    scene.filter_on_a_processor(true);
    Random random(20261231);
    const std::array images{std::make_shared<TestImage>(ImageKind::flat), std::make_shared<TestImage>(ImageKind::cube),
                            std::make_shared<TestImage>(ImageKind::volume)};
    for (std::uint32_t index = 0; index < count; ++index) {
        auto device = random_state(random, images);
        scene.label = std::format("random state {}", index);
        const auto vertices = random_vertices(random, device.pretransformed);
        if (!scene.agrees(device, vertices, random_textures(random))) {
            std::printf("  state %u: lighting %u, fog %u %u %u, pretransformed %d, blend %u\n", index,
                        device.render(137), device.render(28), device.render(35), device.render(140),
                        device.pretransformed, device.render(151));
            for (std::uint32_t stage = 0; stage < 8 && device.stage(stage, 1) != 1; ++stage) {
                std::printf("   ");
                for (const auto state : {1u, 2u, 3u, 26u, 4u, 5u, 6u, 27u, 28u, 11u, 24u})
                    std::printf(" %x", device.stage(stage, state));
                std::printf(", texture %d\n", device.textures[stage]
                                                  ? static_cast<int>(device.textures[stage]->description().kind) : -1);
            }
        }
    }
    scene.report("Random fixed-function states");
    scene.filter_on_a_processor(false);
}

// Each instruction by itself with random and zero operands.
void gpu_opcodes(Scene& scene) {
    Random random(7);
    const auto flat = std::make_shared<TestImage>(ImageKind::flat);
    const auto cube = std::make_shared<TestImage>(ImageKind::cube);
    const auto draw = [&](std::shared_ptr<const Words> code, const std::string& name,
                          const std::shared_ptr<TestImage>& image, std::uint32_t shown = 0) {
        scene.label = name;
        for (int round = 0; round < 3; ++round) {
            Device device;
            for (std::uint8_t location = 3; location < 15; ++location) device.attribute({location});
            device.texcoord_sizes = 0xffff;
            for (auto* file : {device.registers.vertex_floats.data(), device.registers.pixel_floats.data()}) {
                for (std::size_t index = 0; index < 32; ++index) {
                    file[index] = random.vector(-2, 2);
                    if (round == 2) file[index][random.below(4)] = 0;
                }
            }
            device.registers.vertex_ints[1] = {3, 1, 2, 0};
            device.registers.vertex_bools = round;
            for (auto& texture : device.textures) texture = image;
            for (std::uint32_t stage = 0; stage < 8; ++stage) {
                device.stage(stage, 11) = stage;
                device.stage(stage, 24) = round == 1 ? 256 | 4 : 0;
                for (const auto state : {7u, 8u, 9u, 10u, 22u, 23u}) {
                    device.stage(stage, state) = bits(random.real(0, 1));
                }
            }
            (code->front() >> 16 == 0xfffe ? device.vertex_shader : device.pixel_shader) = code;
            if (device.vertex_shader) device.pixel_shader = show(5, shown);
            auto vertices = random_vertices(random, false);
            for (std::size_t corner = 0; corner < 3; ++corner) vertices[corner][0] = covering()[corner][0];
            static_cast<void>(scene.draw(device, vertices, random_textures(random)));
        }
    };
    struct Instruction {
        std::uint32_t opcode, sources, mask;
        bool scalar, vertex_only;
    };
    constexpr Instruction instructions[]{
        {1, 1, 15, false, false}, {2, 2, 15, false, false}, {3, 2, 15, false, false},
        {4, 3, 15, false, false}, {5, 2, 15, false, false}, {6, 1, 15, true, false}, {7, 1, 15, true, false},
        {8, 2, 15, false, false}, {9, 2, 15, false, false}, {10, 2, 15, false, false}, {11, 2, 15, false, false},
        {12, 2, 15, false, true}, {13, 2, 15, false, true}, {14, 1, 15, true, false}, {15, 1, 15, true, false},
        {16, 1, 15, false, true}, {17, 2, 15, false, true}, {18, 3, 15, false, false}, {19, 1, 15, false, false},
        {20, 2, 15, false, true}, {21, 2, 7, false, true}, {22, 2, 15, false, true}, {23, 2, 7, false, true},
        {24, 2, 3, false, true}, {32, 2, 15, true, false}, {33, 2, 7, false, false}, {35, 1, 15, false, false},
        {36, 1, 15, false, false}, {78, 1, 15, true, true}, {79, 1, 15, true, true}};
    for (const auto& [opcode, sources, mask, scalar, vertex_only] : instructions) {
        const auto swizzle = scalar ? lane(2) : xyzw;
        const auto add_to = [&](Assembler& code) {
            code.op(mov, {dst(temp, 0), src(constant, 0)});
            if (sources == 1) code.op(opcode, {dst(temp, 0, mask), src(constant, 1, swizzle)});
            if (sources == 2) {
                code.op(opcode, {dst(temp, 0, mask), src(constant, 1, swizzle), src(constant, 2, swizzle)});
            }
            if (sources == 3) {
                code.op(opcode, {dst(temp, 0, mask), src(constant, 1, 0x1b), src(constant, 2, xyzw, 1),
                                 src(constant, 3)});
            }
        };
        for (const auto version : {vs11, vs20}) {
            if (version == vs11 && (opcode == 32 || opcode == 33 || opcode == 35 || opcode == 36)) continue;
            Assembler vertex(version);
            vertex.dcl(0, 0, dst(input, 0)).op(mov, {dst(raster, 0), src(input, 0)});
            add_to(vertex);
            draw(vertex.op(mov, {dst(output, 0), src(temp, 0)}).end(), std::format("vertex opcode {}", opcode), flat);
        }
        if (vertex_only) continue;
        Assembler pixel(ps20);
        add_to(pixel);
        draw(pixel.op(mov, {dst(target, 0), src(temp, 0)}).end(), std::format("pixel opcode {}", opcode), flat);
    }
    draw(Assembler(ps20).op(mov, {dst(temp, 1), src(constant, 1)})
             .op(37, {dst(temp, 0, 3), src(temp, 1, lane(0)), src(constant, 2), src(constant, 3)})
             .op(90, {dst(temp, 0, 4), src(temp, 1), src(constant, 2), src(constant, 3, lane(3))})
             .op(88, {dst(temp, 0, 8), src(temp, 1), src(constant, 2), src(constant, 3)})
             .op(mov, {dst(target, 0), src(temp, 0)}).end(), "sincos, dp2add, cmp", flat);
    draw(Assembler(ps30).dcl(5, 2, dst(input, 1)).op(37, {dst(temp, 0, 3), src(constant, 1, lane(0))})
             .op(91, {dst(temp, 0, 4), src(input, 1)}).op(92, {dst(temp, 0, 8), src(input, 1)})
             .op(add, {dst(target, 0), src(temp, 0), src(input, 1, xyzw, 12)}).end(), "ps_3_0", flat);

    // Source modifiers and result shifts of pixel shader model 1.
    for (std::uint32_t modifier = 0; modifier <= 8; ++modifier) {
        for (const auto shift : {0u, 1u, 2u, 3u, 13u, 14u, 15u}) {
            draw(Assembler(ps14).op(mov, {dst(temp, 0), src(constant, 1)})
                     .op(mad, {dst(temp, 0, 15, (shift << 4) | (modifier & 1)), src(temp, 0, xyzw, modifier),
                               src(constant, 2), src(input, 0)})
                     .end(), std::format("ps_1_4 modifier {}, shift {}", modifier, shift), flat);
        }
    }
    // Texture instructions of pixel shader model 1, with flat and cube textures.
    for (const auto& image : {flat, cube}) {
        for (const auto opcode : std::initializer_list<std::uint32_t>{tex, texcrd, texbem, texbeml, 69, 70, 82, 83,
                                                                               85}) {
            Assembler code(0xffff0103);
            code.op(tex, {dst(texture, 0)});
            if (opcode == tex || opcode == texcrd) code.op(opcode, {dst(texture, 1)});
            else code.op(opcode, {dst(texture, 1), src(texture, 0)});
            draw(code.op(80, {dst(temp, 0), src(temp, 0, lane(3)), src(texture, 0), src(texture, 1)}).end(),
                 std::format("ps_1_3 opcode {}", opcode), image);
        }
        draw(Assembler(0xffff0103).op(tex, {dst(texture, 0)}).op(71, {dst(texture, 1), src(texture, 0, xyzw, 4)})
                 .op(72, {dst(texture, 2), src(texture, 0, xyzw, 4)}).op(mov, {dst(temp, 0), src(texture, 2)}).end(),
             "texm3x2tex", image);
        for (const auto last : std::initializer_list<std::uint32_t>{tex3, spec3, vspec3, 86}) {
            Assembler code(0xffff0103);
            code.op(tex, {dst(texture, 0)}).op(pad3, {dst(texture, 1), src(texture, 0, xyzw, 4)})
                .op(pad3, {dst(texture, 2), src(texture, 0, xyzw, 4)});
            if (last == spec3) code.op(last, {dst(texture, 3), src(texture, 0, xyzw, 4), src(constant, 0)});
            else code.op(last, {dst(texture, 3), src(texture, 0, xyzw, 4)});
            draw(code.op(mov, {dst(temp, 0), src(texture, 3)}).end(), std::format("ps_1_3 opcode {}", last), image);
        }
    }
    // A loop over c[aL], a subroutine, a boolean constant and a predicate.
    draw(Assembler(vs2x).dcl(0, 0, dst(input, 0)).dcl(5, 1, dst(input, 1)).op(mov, {dst(raster, 0), src(input, 0)})
             .op(mov, {dst(temp, 0), src(input, 1)}).op(loop_, {src(loop, 0), src(integer, 1)})
             .op(add, {dst(temp, 0), src(temp, 0), src(constant, 4) | 0x2000u, src(loop, 0)}).op(call, {src(label, 1)})
             .op(endloop).op(if_, {src(boolean, 0)})
             .op(setp | (4u << 16), {dst(predicate, 0), src(temp, 0), src(constant, 0)})
             .op(mov | predicated, {dst(temp, 0, 7), src(predicate, 0), src(constant, 1)}).op(else_)
             .op(mova, {dst(address, 0, 1), src(temp, 0)})
             .op(add, {dst(temp, 0), src(temp, 0), src(constant, 9) | 0x2000u, src(address, 0, lane(0))}).op(endif)
             .op(mov, {dst(output, 1), src(temp, 0)}).op(ret).op(label_, {src(label, 1)})
             .op(mul, {dst(temp, 0), src(temp, 0), src(constant, 3)}).op(ret).end(), "flow control", flat, 1);
    scene.report("Single instructions");
}

std::shared_ptr<Words> read_words(const char* path) {
    std::ifstream file(path, std::ios::binary);
    const std::string content(std::istreambuf_iterator<char>(file), {});
    auto words = std::make_shared<Words>(content.size() / 4);
    if (!words->empty()) std::memcpy(words->data(), content.data(), words->size() * 4);
    require(!words->empty(), std::format("{} is empty", path));
    return words;
}

// Makes a vs_1_1 shader write its position to oT7, and passes v0 on as the position, so that every pixel is covered.
std::shared_ptr<const Words> expose_position(const Words& original) {
    auto words = std::make_shared<Words>(original);
    words->pop_back();
    for (std::size_t at = 1; at < words->size();) {
        const auto token = (*words)[at++];
        if ((token & 0xffffu) == 0xfffe) {
            at += (token >> 16) & 0x7fffu;
            continue;
        }
        const bool literal = (token & 0xffffu) == 81;
        for (std::size_t parameter = 0; at < words->size() && (literal ? parameter < 5 : (*words)[at] >> 31);
             ++at, ++parameter) {
            auto& operand = (*words)[at];
            if (!parameter && !literal && (operand & 0x700018ffu) == (reg(raster, 0) & 0x700018ffu)) {
                operand = (operand & 0x0fff0000u) | reg(output, 7);
            }
        }
    }
    words->insert(words->end(), {mov, dst(raster, 0), src(input, 0), 0xffffu});
    return words;
}

// Draws compiled shader files of the game with random constants and attributes.
void gpu_files(Scene& scene, std::span<char*> paths) {
    Random random(51);
    const auto flat = std::make_shared<TestImage>(ImageKind::flat);
    scene.tolerance = 1e-3f;
    for (const auto* path : paths) {
        const auto words = read_words(path);
        scene.label = std::string_view(path).substr(std::string_view(path).find_last_of("/\\") + 1);
        for (int round = 0; round < 3; ++round) {
            Device device;
            for (std::uint8_t location = 1; location < 16; ++location) device.attribute({location});
            device.texcoord_sizes = 0xffff;
            for (auto& value : device.registers.vertex_floats) value = random.vector(-1, 1);
            for (auto& value : device.registers.pixel_floats) value = random.vector(-1, 1);
            for (auto& texture : device.textures) texture = flat;
            for (std::uint32_t stage = 0; stage < 8; ++stage) {
                for (const auto state : {7u, 8u, 9u, 10u}) device.stage(stage, state) = bits(random.real(-0.5f, 0.5f));
            }
            auto vertices = random_vertices(random, false);
            for (std::size_t corner = 0; corner < 3; ++corner) vertices[corner][0] = covering()[corner][0];
            const auto textures = random_textures(random);
            if (words->front() >> 16 == 0xffff) {
                device.pixel_shader = words;
                // Every varying comes straight from an attribute.
                for (std::uint32_t stage = 0; stage < 8; ++stage) device.stage(stage, 11) = stage;
                device.render(28) = round == 2;
                static_cast<void>(scene.draw(device, vertices, textures));
                continue;
            }
            // c[a0] needs small indices.
            for (auto& vertex : vertices) vertex[2] = {0, 1.0f / 255, 2.0f / 255, 0};
            device.vertex_shader = words;
            static_cast<void>(scene.draw(device, vertices, textures)); // As it is, mostly to build it.
            device.vertex_shader = expose_position(*words);
            for (const auto& shown : {show(10, 0), show(10, 1), show(5, 0), show(5, 1), show(5, 2), show(5, 3),
                                      show(5, 4), show(5, 5), show(5, 6), show(5, 7)}) {
                device.pixel_shader = shown;
                static_cast<void>(scene.draw(device, vertices, textures));
            }
        }
    }
    scene.report(std::format("{} shader files", paths.size()));
}

// Build times of the programs a scene used, each with SPIR-V written here and with glslang.
void measure_builds(const ProgramBuilder& builder) {
    using Clock = std::chrono::steady_clock;
    using Microseconds = std::chrono::duration<double, std::micro>;
    const auto recipes = detail::recipes(builder.save());
    require(recipes.has_value() && !recipes->empty(), "nothing to measure");
    std::vector<double> ours, glslang;
    for (const auto& recipe : *recipes) {
        double best = 1e9;
        for (int attempt = 0; attempt < 3; ++attempt) {
            const auto start = Clock::now();
            std::optional<detail::ShaderInfo> info;
            if (!recipe.bytecode.empty()) info = detail::inspect_shader(recipe.bytecode);
            const auto* known = info ? &*info : nullptr;
            static_cast<void>(recipe.stage == ProgramStage::vertex
                                  ? detail::build_vertex_program(recipe.vertex, recipe.bytecode, known)
                                  : detail::build_pixel_program(recipe.pixel, recipe.bytecode, known));
            best = std::min(best, Microseconds(Clock::now() - start).count());
        }
        ours.push_back(best);
        const auto start = Clock::now();
        static_cast<void>(detail::reference_program(recipe));
        glslang.push_back(Microseconds(Clock::now() - start).count());
    }
    const auto show_times = [](const char* name, std::vector<double>& times) {
        std::ranges::sort(times);
        double sum = 0;
        for (const auto time : times) sum += time;
        std::printf("  %-8s mean %.1f us, median %.1f us, 99%% %.1f us, most %.1f us\n", name,
                    sum / static_cast<double>(times.size()), times[times.size() / 2], times[times.size() * 99 / 100],
                    times.back());
    };
    std::printf("Build times of %zu programs (translation included):\n", recipes->size());
    show_times("SPIR-V", ours);
    show_times("glslang", glslang);
}

void run_gpu_files(std::span<char*> paths) {
    Gpu gpu;
    Scene scene(gpu);
    gpu_files(scene, paths);
    measure_builds(scene.builder());
    gpu.require_clean();
}

void run_gpu(std::uint32_t random_states) {
    Gpu gpu;
    Scene scene(gpu);
    gpu_positions(scene);
    gpu_lighting(scene);
    gpu_fog(scene);
    gpu_combiners(scene);
    gpu_texture_coordinates(scene);
    gpu_blending(scene);
    gpu_bytecode(scene);
    scene.report("Numeric cases");
    gpu_additions(scene);
    gpu_opcodes(scene);
    gpu_random_states(scene, random_states);
    measure_builds(scene.builder());
    gpu.require_clean();
    std::printf("PASS: %u numeric program draws on %s%s\n", scene.draws, gpu.name().c_str(),
                gpu.validated() ? " with clean validation" : "");
}
#endif

// Builds programs for a compiled shader file, for local checks of shaders that cannot be in this repository.
void check_file(const char* path) {
    std::ifstream file(path, std::ios::binary);
    const std::string content(std::istreambuf_iterator<char>(file), {});
    auto words = std::make_shared<Words>(content.size() / 4);
    std::memcpy(words->data(), content.data(), words->size() * 4);
    require(!words->empty(), std::format("{} is empty", path));
    ProgramBuilder builder;
    Device device;
    (words->front() >> 16 == 0xfffe ? device.vertex_shader : device.pixel_shader) = words;
    for (auto& texture : device.textures) texture = std::make_shared<TestImage>(ImageKind::flat);
    static_cast<void>(checked(builder, device, path));
    std::printf("PASS: %s\n", path);
}

void measure() {
    ProgramBuilder builder;
    Device device;
    device.attribute({3, 5, 7});
    device.render(137) = 1;
    device.lights.resize(4);
    device.textures[0] = std::make_shared<TestImage>(ImageKind::flat);
    const auto inputs = device.inputs();
    static_cast<void>(builder.build(inputs));
    constexpr int count = 20000;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < count; ++i) static_cast<void>(builder.build(inputs));
    const std::chrono::duration<double, std::nano> elapsed = std::chrono::steady_clock::now() - start;
    std::printf("A cached build with four lights takes %.0f ns\n", elapsed.count() / count);
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc > 1 && std::string_view(argv[1]) == "--gpu") {
#ifdef PIRATES_TEST_GPU
            run_gpu(argc > 2 ? static_cast<std::uint32_t>(std::stoul(argv[2])) : 300u);
            return 0;
#else
            throw std::runtime_error("built without the GPU checks");
#endif
        }
#ifdef PIRATES_TEST_GPU
        if (argc > 2 && std::string_view(argv[1]) == "--gpu-files") {
            run_gpu_files(std::span(argv, static_cast<std::size_t>(argc)).subspan(2));
            return 0;
        }
#endif
        if (argc > 2 && std::string_view(argv[1]) == "--bytecode") {
            for (int index = 2; index < argc; ++index) check_file(argv[index]);
            return 0;
        }
        test_fixed_pixel_states();
        test_fixed_vertex_states();
        test_cache_identity();
        test_recipes();
        test_shared_locations();
        test_constant_packing();
        test_bytecode();
        test_unsupported();
        measure();
        std::printf("PASS: D3D9 programs\n");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "D3D9 program test failed: %s\n", error.what());
        return 1;
    }
}
