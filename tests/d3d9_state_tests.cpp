#include "d3d9_state.hpp"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <functional>
#include <limits>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

namespace {

using namespace pirates::d3d9;
constexpr std::uint32_t invalid_call = 0x8876086c;
constexpr Matrix identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

void check(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

constexpr std::uint32_t four_cc(const char (&text)[5]) {
    std::uint32_t value{};
    for (int i = 3; i >= 0; --i) {
        value = value << 8 | static_cast<std::uint8_t>(text[i]);
    }
    return value;
}

void verify_defaults() {
    // Read from the system d3d9.dll with a NULLREF device. States that are not listed are zero.
    const std::map<std::uint32_t, std::uint32_t> expected{
        {8, 3}, {9, 2}, {14, 1}, {16, 1}, {19, 2}, {20, 1}, {22, 3}, {23, 4}, {25, 8}, {37, 0x3f800000},
        {38, 0x3f800000}, {53, 1}, {54, 1}, {55, 1}, {56, 8}, {58, 0xffffffff}, {59, 0xffffffff}, {60, 0xffffffff},
        {136, 1}, {137, 1}, {141, 1}, {142, 1}, {145, 1}, {146, 2}, {154, 0x3f800000}, {155, 0x3f800000},
        {158, 0x3f800000}, {161, 1}, {162, 0xffffffff}, {166, 0x42800000}, {168, 15}, {171, 1}, {172, 3}, {173, 1},
        {178, 0x3f800000}, {179, 0x3f800000}, {182, 0x3f800000}, {186, 1}, {187, 1}, {188, 1}, {189, 8}, {190, 15},
        {191, 15}, {192, 15}, {193, 0xffffffff}, {207, 2}, {208, 1}, {209, 1}};
    const auto registers = default_registers(false);
    for (std::uint32_t state = 0; state < 256; ++state) {
        const auto found = expected.find(state);
        check(registers.render_states[state] == (found == expected.end() ? 0 : found->second),
              "Render state default " + std::to_string(state));
    }
    check(default_registers(true).render_states[7] == 1, "An automatic depth buffer did not enable depth testing");
    for (std::uint32_t stage = 0; stage < texture_stages; ++stage) {
        std::array<std::uint32_t, 33> states{};
        states[1] = stage ? 1 : 4;
        states[2] = states[5] = 2;
        states[3] = states[6] = states[26] = states[27] = states[28] = 1;
        states[4] = stage ? 1 : 2;
        states[11] = stage;
        check(registers.stage_states[stage] == states, "Texture stage defaults");
    }
    for (const auto& states : registers.sampler_registers) {
        check(states == std::array<std::uint32_t, 14>{0, 1, 1, 1, 0, 1, 1, 0, 0, 0, 1}, "Sampler defaults");
    }
    check(std::ranges::all_of(registers.samplers, [](const auto& sampler) { return sampler == SamplerState{}; }) &&
              registers.view == identity && registers.projection == identity && registers.world[255] == identity &&
              registers.texture_matrices[7] == identity && registers.viewport == Viewport{} &&
              registers.lights.empty() && registers.streams[15].frequency == 1,
          "Sampler, transform or stream defaults");
}

void verify_setters() {
    auto registers = default_registers(false);
    check(set_render_state(registers, 255, 9) == 0 && registers.render_states[255] == 9 &&
              set_render_state(registers, 256, 9) == invalid_call,
          "Render state range");
    check(set_stage_state(registers, 7, 32, 5) == 0 && registers.stage_states[7][32] == 5 &&
              set_stage_state(registers, 8, 1, 5) == invalid_call &&
              set_stage_state(registers, 0, 0, 5) == invalid_call &&
              set_stage_state(registers, 0, 33, 5) == invalid_call,
          "Stage state range");
    check(set_sampler_state(registers, 15, 1, 3) == 0 && registers.samplers[15].address_u == 3 &&
              set_sampler_state(registers, 15, 8, std::bit_cast<std::uint32_t>(-1.5f)) == 0 &&
              registers.samplers[15].lod_bias == -1.5f && set_sampler_state(registers, 15, 11, 1) == 0 &&
              registers.samplers[15].srgb && set_sampler_state(registers, 15, 8, 0x7fc00000) == 0 &&
              registers.samplers[15].lod_bias == 0.0f && registers.sampler_registers[15][8] == 0x7fc00000,
          "Pixel sampler state");
    check(set_sampler_state(registers, 256, 13, 7) == 0 && registers.sampler_registers[16][13] == 7 &&
              set_sampler_state(registers, 260, 1, 4) == 0 && registers.sampler_registers[20][1] == 4,
          "Vertex sampler state");
    for (const auto sampler : {16u, 255u, 261u, 0xffffffffu}) {
        check(set_sampler_state(registers, sampler, 1, 1) == invalid_call, "Invalid sampler accepted");
    }
    check(set_sampler_state(registers, 0, 0, 1) == invalid_call &&
              set_sampler_state(registers, 0, 14, 1) == invalid_call,
          "Invalid sampler state accepted");
    std::size_t transforms{};
    for (std::uint32_t transform = 0; transform < 600; ++transform) {
        transforms += transform_register(registers, transform) != nullptr;
    }
    check(transforms == 2 + 8 + 256 && transform_register(registers, 2) == &registers.view &&
              transform_register(registers, 3) == &registers.projection &&
              transform_register(registers, 23) == &registers.texture_matrices[7] &&
              transform_register(registers, 511) == &registers.world[255],
          "Transform registers");
}

void verify_formats() {
    // Lock pitches of a 13x6 surface from the system d3d9.dll; compressed formats use 16x8.
    constexpr std::pair<std::uint32_t, std::uint32_t> pitches[]{
        {20, 40}, {21, 52}, {22, 52}, {23, 28}, {24, 28}, {25, 28}, {26, 28}, {27, 16}, {28, 16}, {29, 28}, {30, 28},
        {31, 52}, {32, 52}, {33, 52}, {34, 52}, {35, 52}, {36, 104}, {40, 28}, {41, 16}, {50, 16}, {51, 28}, {52, 16},
        {60, 28}, {61, 28}, {62, 52}, {63, 52}, {64, 52},
        {67, 52}, {70, 28}, {81, 28}, {82, 52}, {84, 52}, {85, 16}, {110, 104}, {111, 28},
        {112, 52}, {113, 104}, {114, 52}, {115, 104}, {116, 208}, {117, 28}, {four_cc("YUY2"), 28},
        {four_cc("UYVY"), 28}, {four_cc("RGBG"), 28}, {four_cc("GRGB"), 28}, {four_cc("MET1"), 104}};
    for (const auto& [format, pitch] : pitches) {
        const auto level = level_layout({.width = 13, .height = 6, .format = format}, 0);
        check(level && level->row_pitch == pitch && level->slice_pitch == pitch * 6 && level->bytes == pitch * 6u,
              "Pitch of format " + std::to_string(format));
    }
    for (const auto format : {"DXT1", "DXT2", "DXT3", "DXT4", "DXT5"}) {
        const auto code = std::uint32_t{'D'} | 'X' << 8 | 'T' << 16 | static_cast<std::uint32_t>(format[3]) << 24;
        const auto info = format_info(code);
        const std::uint32_t block = format[3] == '1' ? 8 : 16;
        check(info && info->block_extent == 4 && info->block_bytes == block, "Block format");
        const auto level = level_layout({.width = 16, .height = 8, .levels = 5, .format = code}, 0);
        const auto last = level_layout({.width = 16, .height = 8, .levels = 5, .format = code}, 4);
        check(level && level->row_pitch == 4 * block && level->bytes == 8 * block && last && last->width == 1 &&
                  last->height == 1 && last->bytes == block,
              "Block layout");
    }
    for (const auto& [format, stencil] :
         {std::pair{70u, false}, {71u, false}, {73u, true}, {75u, true}, {77u, false}, {79u, true}, {80u, false},
          {82u, false}, {83u, true}}) {
        const auto info = format_info(format);
        check(info && info->depth && info->stencil == stencil, "Depth format");
    }
    for (const auto format : {0u, 19u, 53u, 100u, 101u, 102u, 118u, four_cc("DXT6")}) {
        check(!format_info(format), "A format without an image layout was accepted");
    }
    check(format_info(21)->alpha && !format_info(22)->alpha && format_info(28)->alpha && !format_info(50)->alpha,
          "Alpha formats");

    check(full_mip_count(1, 1, 1) == 1 && full_mip_count(640, 480, 1) == 10 && full_mip_count(4, 4, 256) == 9 &&
              full_mip_count(0x80000000u, 1, 1) == 32 && full_mip_count(0, 1, 1) == 0,
          "Mip count");
    const ImageDesc volume{.kind = ImageKind::volume, .width = 12, .height = 20, .depth = 5, .levels = 5,
                           .format = four_cc("DXT1")};
    const auto second = level_layout(volume, 1);
    check(second && second->width == 6 && second->height == 10 && second->depth == 2 && second->row_pitch == 16 &&
              second->slice_pitch == 48 && second->bytes == 96 && !level_layout(volume, 5),
          "Volume layout");
    constexpr std::uint32_t huge = std::numeric_limits<std::uint32_t>::max();
    check(!level_layout({.width = huge, .height = 1, .format = 116}, 0) &&
              !level_layout({.width = 65536, .height = 65536, .format = 21}, 0) &&
              !level_layout({.width = huge, .height = huge, .format = four_cc("DXT1")}, 0) &&
              !level_layout({.width = 4, .height = 4, .levels = 4, .format = 21}, 0) &&
              !level_layout({.width = 4, .height = 4, .levels = 0, .format = 21}, 0) &&
              !level_layout({.width = 4, .height = 4, .depth = 2, .format = 21}, 0) &&
              !level_layout({.kind = ImageKind::cube, .width = 4, .height = 8, .format = 21}, 0) &&
              !level_layout({.width = 0, .height = 4, .format = 21}, 0),
          "An invalid or overflowing layout was accepted");
}

using Elements = std::vector<DeclarationElement>;

void verify_fvf() {
    struct Case {
        std::uint32_t fvf;
        std::uint32_t stride;
        Elements elements;
    };
    const Case cases[]{
        {0x002, 12, {{0, 0, 2, 0, 0, 0}}},
        {0x004, 16, {{0, 0, 3, 0, 9, 0}}},
        {0x4002, 16, {{0, 0, 3, 0, 0, 0}}},
        {0x006, 16, {{0, 0, 2, 0, 0, 0}, {0, 12, 0, 0, 1, 0}}},
        {0x1006, 16, {{0, 0, 2, 0, 0, 0}, {0, 12, 5, 0, 2, 0}}},
        {0x8006, 16, {{0, 0, 2, 0, 0, 0}, {0, 12, 4, 0, 2, 0}}},
        {0x9006, 16, {{0, 0, 2, 0, 0, 0}, {0, 12, 5, 0, 2, 0}}},
        {0x008, 20, {{0, 0, 2, 0, 0, 0}, {0, 12, 1, 0, 1, 0}}},
        {0x1008, 20, {{0, 0, 2, 0, 0, 0}, {0, 12, 0, 0, 1, 0}, {0, 16, 5, 0, 2, 0}}},
        {0x800a, 24, {{0, 0, 2, 0, 0, 0}, {0, 12, 1, 0, 1, 0}, {0, 20, 4, 0, 2, 0}}},
        {0x00c, 28, {{0, 0, 2, 0, 0, 0}, {0, 12, 3, 0, 1, 0}}},
        {0x100c, 28, {{0, 0, 2, 0, 0, 0}, {0, 12, 2, 0, 1, 0}, {0, 24, 5, 0, 2, 0}}},
        {0x00e, 32, {{0, 0, 2, 0, 0, 0}, {0, 12, 3, 0, 1, 0}, {0, 28, 0, 0, 2, 0}}},
        {0x800e, 32, {{0, 0, 2, 0, 0, 0}, {0, 12, 3, 0, 1, 0}, {0, 28, 4, 0, 2, 0}}},
        {0x1f2, 44,
         {{0, 0, 2, 0, 0, 0}, {0, 12, 2, 0, 3, 0}, {0, 24, 0, 0, 4, 0}, {0, 28, 4, 0, 10, 0}, {0, 32, 4, 0, 10, 1},
          {0, 36, 1, 0, 5, 0}}},
        {0x39390802, 92,
         {{0, 0, 2, 0, 0, 0}, {0, 12, 2, 0, 5, 0}, {0, 24, 3, 0, 5, 1}, {0, 40, 0, 0, 5, 2}, {0, 44, 1, 0, 5, 3},
          {0, 52, 2, 0, 5, 4}, {0, 64, 3, 0, 5, 5}, {0, 80, 0, 0, 5, 6}, {0, 84, 1, 0, 5, 7}}},
        {0xffff0002, 12, {{0, 0, 2, 0, 0, 0}}},
        {0x100, 8, {{0, 0, 1, 0, 5, 0}}},
    };
    for (const auto& item : cases) {
        const auto layout = layout_from_fvf(item.fvf);
        check(layout && layout->declaration == item.elements && layout->minimum_strides[0] == item.stride &&
                  fvf_stride(item.fvf) == item.stride && layout->pretransformed == ((item.fvf & 0x400e) == 4),
              "FVF " + std::to_string(item.fvf));
    }
    const auto full = layout_from_fvf(0x1f2);
    check(full->elements == std::vector<VertexElement>{{0, 0, 2, 0, 0}, {0, 12, 2, 3, 3}, {0, 24, 0, 15, 4},
                                                       {0, 28, 4, 5, 10}, {0, 32, 4, 6, 10}, {0, 36, 1, 7, 5}} &&
              full->texcoord_sizes == 1 && layout_from_fvf(0x39390802)->texcoord_sizes == 0x4e4e,
          "FVF locations or texture coordinate sizes");
    for (const auto fvf : {0u, 1u, 0x2002u, 0x4004u, 0x4006u, 0x4000u, 0x902u}) {
        check(!layout_from_fvf(fvf) && !fvf_stride(fvf), "Invalid FVF " + std::to_string(fvf));
    }
}

void verify_declarations() {
    constexpr std::uint32_t sizes[]{4, 8, 12, 16, 4, 4, 4, 8, 4, 4, 8, 4, 8, 4, 4, 4, 8};
    constexpr std::uint32_t components[]{1, 2, 3, 4, 4, 4, 2, 4, 4, 2, 4, 2, 4, 3, 3, 2, 4};
    for (std::uint8_t type = 0; type < 17; ++type) {
        const auto layout = layout_from_declaration(Elements{{3, 8, type, 0, 5, 2}, {0xff, 0, 17, 0, 0, 0}});
        check(layout && layout->declaration.size() == 1 && layout->minimum_strides[3] == 8 + sizes[type] &&
                  layout->texcoord_sizes == (components[type] - 1) << 4 &&
                  layout->elements == std::vector<VertexElement>{{3, 8, type, 9, 5}},
              "Declaration type " + std::to_string(type));
    }
    const std::pair<const char*, Elements> accepted[]{
        {"empty", {}},
        {"overlap", {{0, 0, 2, 0, 0, 0}, {0, 4, 2, 0, 3, 0}}},
        {"descending", {{0, 12, 2, 0, 0, 0}, {0, 0, 2, 0, 3, 0}}},
        {"stream order", {{1, 0, 2, 0, 0, 0}, {0, 0, 2, 0, 3, 0}}},
        {"stream 15", {{15, 0xfffc, 2, 0, 0, 0}}},
        {"tess factor", {{0, 0, 0, 0, 8, 0}}},
        {"usage index 15", {{0, 0, 2, 0, 5, 15}}},
        {"transformed with normal", {{0, 0, 3, 0, 9, 0}, {0, 16, 2, 0, 3, 0}}},
    };
    for (const auto& [name, elements] : accepted) {
        check(layout_from_declaration(elements).has_value(), std::string{"Declaration rejected: "} + name);
    }
    const std::pair<const char*, Elements> rejected[]{
        {"type 17", {{0, 0, 17, 0, 0, 0}}},
        {"method", {{0, 0, 2, 1, 0, 0}}},
        {"sample usage", {{0, 0, 0, 0, 13, 0}}},
        {"tess factor type", {{0, 0, 2, 0, 8, 0}}},
        {"usage index", {{0, 0, 2, 0, 5, 16}}},
        {"alignment", {{0, 2, 2, 0, 0, 0}}},
        {"duplicate", {{0, 0, 2, 0, 0, 0}, {0, 12, 2, 0, 0, 0}}},
        {"stream 16", {{16, 0, 2, 0, 0, 0}}},
        {"interleaved streams", {{0, 0, 2, 0, 0, 0}, {1, 0, 2, 0, 3, 0}, {0, 12, 2, 0, 5, 0}}},
        {"two positions", {{0, 0, 3, 0, 9, 0}, {0, 16, 2, 0, 0, 0}}},
        {"transformed in two streams", {{0, 0, 3, 0, 9, 0}, {1, 0, 1, 0, 5, 0}}},
        {"bad end marker", {{0xff, 4, 17, 0, 0, 0}}},
    };
    for (const auto& [name, elements] : rejected) {
        check(!layout_from_declaration(elements), std::string{"Declaration accepted: "} + name);
    }
    Elements many;
    for (std::uint8_t i = 0; i < 65; ++i) {
        many.push_back({0, static_cast<std::uint16_t>(i * 4), 0, 0, static_cast<std::uint8_t>(1 + i / 16),
                        static_cast<std::uint8_t>(i % 16)});
    }
    check(!layout_from_declaration(many) && layout_from_declaration(std::span{many}.first(64)), "Element limit");
}

void verify_element_counts() {
    check(element_count(1, 7) == 7u && element_count(2, 7) == 14u && element_count(3, 7) == 8u &&
              element_count(4, 7) == 21u && element_count(5, 7) == 9u && element_count(6, 7) == 9u &&
              element_count(5, 0) == 0u && !element_count(0, 1) && !element_count(7, 1) &&
              !element_count(4, 0x55555556) && element_count(4, 0x55555555) == 0xffffffffu &&
              !element_count(3, 0xffffffff),
          "Element count");
}

void verify_output() {
    auto registers = default_registers(true);
    const auto set = [&](std::uint32_t state, std::uint32_t value) {
        check(set_render_state(registers, state, value) == 0, "Set render state");
    };
    check(output_state(registers, true, true) == OutputState{}, "Default output state");
    auto output = output_state(registers, false, false);
    check(!output.depth_test && !output.depth_write, "Depth without a depth buffer");
    set(195, std::bit_cast<std::uint32_t>(0.25f));
    set(175, std::bit_cast<std::uint32_t>(2.0f));
    set(23, 7);
    output = output_state(registers, true, true);
    check(output.depth_bias == 0.25f && output.slope_scale_depth_bias == 2.0f && output.depth_compare == 7,
          "Depth state");
    set(7, 0);
    output = output_state(registers, true, true);
    check(!output.depth_test && !output.depth_write && output.depth_bias == 0, "Disabled depth");

    set(19, 12);
    set(20, 2);
    check(!output_state(registers, true, true).blend && output_state(registers, true, true).source_blend == 2,
          "Disabled blend state leaked");
    set(27, 1);
    output = output_state(registers, true, true);
    check(output.blend && output.source_blend == 5 && output.destination_blend == 6 && !output.separate_alpha_blend &&
              output.source_blend_alpha == 5 && output.destination_blend_alpha == 6,
          "BOTHSRCALPHA");
    set(19, 13);
    set(206, 1);
    set(207, 14);
    set(208, 3);
    set(209, 5);
    set(193, 0x12345678);
    output = output_state(registers, true, true);
    check(output.source_blend == 6 && output.destination_blend == 5 && output.separate_alpha_blend &&
              output.source_blend_alpha == 14 && output.destination_blend_alpha == 3 && output.blend_op_alpha == 5 &&
              output.blend_op == 1 && output.blend_factor == 0x12345678,
          "BOTHINVSRCALPHA or separate alpha");

    set(52, 1);
    set(53, 3);
    set(56, 4);
    set(57, 9);
    set(58, 0xf0);
    set(59, 0x0f);
    set(188, 7);
    check(!output_state(registers, true, false).stencil, "Stencil without a stencil buffer");
    output = output_state(registers, true, true);
    check(output.stencil && !output.two_sided_stencil && output.front == StencilFace{3, 1, 1, 4} &&
              output.back == output.front && output.stencil_reference == 9 && output.stencil_read_mask == 0xf0 &&
              output.stencil_write_mask == 0x0f,
          "One-sided stencil");
    set(185, 1);
    output = output_state(registers, true, true);
    check(output.two_sided_stencil && output.front == StencilFace{3, 1, 1, 4} && output.back == StencilFace{1, 1, 7, 8},
          "Two-sided stencil");
    set(168, 0xf5);
    check(output_state(registers, true, true).color_write == 5, "Color write mask");
}

// One register with a setter and a getter, and whether pixel and vertex state blocks hold it.
struct Probe {
    const char* name;
    bool pixel;
    bool vertex;
    std::function<void(Registers&, std::uint32_t)> set;
    std::function<std::uint32_t(const Registers&)> get;
    std::function<void(RegisterMask&)> mark;
};

std::vector<Probe> probes() {
    std::vector<Probe> result;
    const auto add = [&](const char* name, bool pixel, bool vertex, auto access,
                         std::function<void(RegisterMask&)> mark) {
        using Value = std::remove_cvref_t<decltype(access(std::declval<Registers&>()))>;
        result.push_back({name, pixel, vertex,
                          [access](Registers& registers, std::uint32_t value) {
                              access(registers) = static_cast<Value>(value);
                          },
                          [access](const Registers& registers) {
                              return static_cast<std::uint32_t>(access(const_cast<Registers&>(registers)));
                          },
                          std::move(mark)});
    };
#define PROBE(name, pixel, vertex, value, marked) \
    add(name, pixel, vertex, [](Registers& r) -> auto& { return r.value; }, [](RegisterMask& m) { marked; })
    PROBE("source blend", true, false, render_states[19], m.render_states.set(19));
    PROBE("depth bias", true, false, render_states[195], m.render_states.set(195));
    PROBE("wrap 15", true, false, render_states[205], m.render_states.set(205));
    PROBE("shade mode", true, true, render_states[9], m.render_states.set(9));
    PROBE("fog start", true, true, render_states[36], m.render_states.set(36));
    PROBE("cull mode", false, true, render_states[22], m.render_states.set(22));
    PROBE("lighting", false, true, render_states[137], m.render_states.set(137));
    PROBE("color op", true, false, stage_states[7][1], m.stage_states[7].set(1));
    PROBE("texcoord index", true, true, stage_states[0][11], m.stage_states[0].set(11));
    PROBE("sampler address", true, false, sampler_registers[15][1], m.sampler_registers[15].set(1));
    PROBE("vertex sampler filter", true, false, sampler_registers[20][5], m.sampler_registers[20].set(5));
    PROBE("displacement offset", false, true, sampler_registers[16][13], m.sampler_registers[16].set(13));
    PROBE("texture", false, false, textures[3], m.textures.set(3));
    PROBE("view", false, false, view[5], m.view = true);
    PROBE("projection", false, false, projection[5], m.projection = true);
    PROBE("world", false, false, world[200][5], m.world.set(200));
    PROBE("texture matrix", false, false, texture_matrices[7][5], m.texture_matrices.set(7));
    PROBE("viewport", false, false, viewport.width, m.viewport = true);
    PROBE("scissor", false, false, scissor.right, m.scissor = true);
    PROBE("material", false, false, material.power, m.material = true);
    PROBE("light", false, true, lights[9].light.range, m.lights.insert(9));
    PROBE("light enable", false, true, lights[9].enabled, m.light_enables.insert(9));
    PROBE("clip plane", false, false, clip_planes[5][3], m.clip_planes.set(5));
    PROBE("vertex float", false, true, vertex_floats[255][3], m.vertex_floats.set(255));
    PROBE("vertex int", false, true, vertex_ints[15][3], m.vertex_ints.set(15));
    PROBE("vertex bool", false, true, vertex_bools, m.vertex_bools.set(0));
    PROBE("pixel float", true, false, pixel_floats[223][3], m.pixel_floats.set(223));
    PROBE("pixel int", true, false, pixel_ints[15][3], m.pixel_ints.set(15));
    PROBE("pixel bool", true, false, pixel_bools, m.pixel_bools.set(0));
    PROBE("stream buffer", false, false, streams[15].buffer, m.streams.set(15));
    PROBE("stream stride", false, false, streams[0].stride, m.streams.set(0));
    PROBE("stream frequency", false, false, streams[2].frequency, m.stream_frequencies.set(2));
    PROBE("indices", false, false, indices, m.indices = true);
    PROBE("declaration", false, true, declaration, m.vertex_format = true);
    PROBE("fvf", false, true, fvf, m.vertex_format = true);
    PROBE("vertex shader", false, true, vertex_shader, m.vertex_shader = true);
    PROBE("pixel shader", true, false, pixel_shader, m.pixel_shader = true);
#undef PROBE
    return result;
}

void verify_state_blocks() {
    const auto all = probes();
    auto initial = default_registers(true);
    for (const auto& probe : all) {
        probe.set(initial, 0);
    }
    for (std::uint32_t type = 1; type <= 3; ++type) {
        StateBlock block(type, initial);
        auto changed = initial;
        for (const auto& probe : all) {
            probe.set(changed, 1);
        }
        auto applied = changed;
        block.apply(applied);
        for (const auto& probe : all) {
            const bool held = type == 1 || (type == 2 ? probe.pixel : probe.vertex);
            check(probe.get(applied) == (held ? 0u : 1u),
                  "State block " + std::to_string(type) + ": " + probe.name);
        }
        block.capture(changed);
        applied = initial;
        block.apply(applied);
        for (const auto& probe : all) {
            const bool held = type == 1 || (type == 2 ? probe.pixel : probe.vertex);
            check(probe.get(applied) == (held ? 1u : 0u),
                  "Captured state block " + std::to_string(type) + ": " + probe.name);
        }
    }
    for (const auto& probe : all) {
        RegisterMask mask;
        probe.mark(mask);
        auto changed = initial;
        for (const auto& other : all) {
            other.set(changed, 1);
        }
        StateBlock block(mask, initial);
        block.apply(changed);
        for (const auto& other : all) {
            RegisterMask other_mask;
            other.mark(other_mask);
            const bool held = &other == &probe || (mask.vertex_format && other_mask.vertex_format);
            check(other.get(changed) == (held ? 0u : 1u), std::string{"Recorded "} + probe.name + ": " + other.name);
        }
    }

    bool threw{};
    try {
        StateBlock invalid(4, initial);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    check(threw, "An invalid state block type was accepted");
}

void verify_state_block_details() {
    auto registers = default_registers(true);
    registers.textures[0] = 10;
    registers.textures[20] = 10;
    registers.streams[1].buffer = 11;
    registers.indices = 12;
    registers.declaration = 13;
    registers.vertex_shader = 14;
    registers.pixel_shader = 15;
    using References = std::vector<std::uint32_t>;
    StateBlock all(1, registers);
    check(all.references() == References{10, 10, 11, 12, 13, 14, 15} &&
              StateBlock(2, registers).references() == References{15} &&
              StateBlock(3, registers).references() == References{13, 14},
          "State block references");
    registers.indices = 0;
    all.capture(registers);
    check(all.references() == References{10, 10, 11, 13, 14, 15}, "References after a capture");

    // A light that appears after the block was made stays out of it.
    registers.lights[4] = {.light = {.range = 8}, .enabled = true};
    all.capture(registers);
    registers.lights[4].enabled = false;
    all.apply(registers);
    check(!registers.lights[4].enabled && registers.lights[4].light.range == 8, "A later light joined a state block");

    // Enabling a light that was never set creates the default light.
    RegisterMask enable;
    enable.light_enables.insert(7);
    auto source = default_registers(false);
    source.lights[7].enabled = true;
    StateBlock(enable, source).apply(registers);
    check(registers.lights[7].enabled && registers.lights[7].light.type == 3, "Recorded light enable");

    RegisterMask samplers;
    samplers.sampler_registers[3].set(5);
    auto point = default_registers(false);
    auto linear = point;
    check(set_sampler_state(linear, 3, 5, 2) == 0 && set_sampler_state(point, 3, 1, 3) == 0, "Set sampler state");
    StateBlock(samplers, linear).apply(point);
    check(point.samplers[3].magnify == 2 && point.samplers[3].address_u == 3, "Decoded samplers after an apply");

    RegisterMask bools;
    bools.vertex_bools.set(2);
    source.vertex_bools = 0xffff;
    registers.vertex_bools = 1;
    StateBlock(bools, source).apply(registers);
    check(registers.vertex_bools == 5, "Recorded shader bools");

    auto moved = std::move(all);
    all = std::move(moved);
    check(all.references().size() == 6, "Moved state block");
}

} // namespace

int main() {
    try {
        verify_defaults();
        verify_setters();
        verify_formats();
        verify_fvf();
        verify_declarations();
        verify_element_counts();
        verify_output();
        verify_state_blocks();
        verify_state_block_details();
        std::puts("PASS: D3D9 registers, formats, vertex layouts, output states and state blocks");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
