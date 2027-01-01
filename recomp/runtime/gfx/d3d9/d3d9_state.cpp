#include "d3d9_state.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <utility>

namespace pirates::d3d9 {
namespace {

constexpr std::uint32_t ok = 0;
constexpr std::uint32_t invalid_call = 0x8876086c;
constexpr std::uint32_t float_one = 0x3f800000;
constexpr std::uint32_t all_bits = 0xffffffff;
constexpr std::uint32_t first_vertex_sampler = 256; // D3DDMAPSAMPLER, then D3DVERTEXTEXTURESAMPLER0 to 3.

enum RenderState : std::uint32_t {
    rs_z_enable = 7, rs_fill_mode = 8, rs_shade_mode = 9, rs_z_write = 14, rs_alpha_test = 15, rs_last_pixel = 16,
    rs_source_blend = 19, rs_destination_blend = 20, rs_cull_mode = 22, rs_z_func = 23, rs_alpha_ref = 24,
    rs_alpha_func = 25, rs_dither = 26, rs_alpha_blend = 27, rs_fog_enable = 28, rs_specular_enable = 29,
    rs_fog_color = 34, rs_fog_table_mode = 35, rs_fog_start = 36, rs_fog_end = 37, rs_fog_density = 38,
    rs_range_fog = 48, rs_stencil_enable = 52, rs_stencil_fail = 53, rs_stencil_z_fail = 54, rs_stencil_pass = 55,
    rs_stencil_func = 56, rs_stencil_ref = 57, rs_stencil_mask = 58, rs_stencil_write_mask = 59,
    rs_texture_factor = 60, rs_wrap0 = 128, rs_wrap7 = 135, rs_clipping = 136, rs_lighting = 137, rs_ambient = 139,
    rs_fog_vertex_mode = 140, rs_color_vertex = 141, rs_local_viewer = 142, rs_normalize_normals = 143,
    rs_diffuse_source = 145, rs_specular_source = 146, rs_ambient_source = 147, rs_emissive_source = 148,
    rs_vertex_blend = 151, rs_clip_plane_enable = 152, rs_point_size = 154, rs_point_size_min = 155,
    rs_point_sprite = 156, rs_point_scale_enable = 157, rs_point_scale_a = 158, rs_point_scale_b = 159,
    rs_point_scale_c = 160, rs_multisample = 161, rs_multisample_mask = 162, rs_patch_edge_style = 163,
    rs_point_size_max = 166, rs_indexed_vertex_blend = 167, rs_color_write = 168, rs_tween_factor = 170,
    rs_blend_op = 171, rs_position_degree = 172, rs_normal_degree = 173, rs_scissor_test = 174,
    rs_slope_scale_depth_bias = 175, rs_antialiased_line = 176, rs_min_tessellation = 178, rs_max_tessellation = 179,
    rs_adaptive_tess_x = 180, rs_adaptive_tess_y = 181, rs_adaptive_tess_z = 182, rs_adaptive_tess_w = 183,
    rs_adaptive_tessellation = 184, rs_two_sided_stencil = 185, rs_ccw_stencil_fail = 186,
    rs_ccw_stencil_z_fail = 187, rs_ccw_stencil_pass = 188, rs_ccw_stencil_func = 189, rs_color_write1 = 190,
    rs_color_write2 = 191, rs_color_write3 = 192, rs_blend_factor = 193, rs_srgb_write = 194, rs_depth_bias = 195,
    rs_wrap8 = 198, rs_wrap15 = 205, rs_separate_alpha = 206, rs_source_blend_alpha = 207,
    rs_destination_blend_alpha = 208, rs_blend_op_alpha = 209,
};

enum StageState : std::uint32_t {
    ts_color_op = 1, ts_color_arg1 = 2, ts_color_arg2 = 3, ts_alpha_op = 4, ts_alpha_arg1 = 5, ts_alpha_arg2 = 6,
    ts_bump_matrix00 = 7, ts_bump_matrix11 = 10, ts_texcoord_index = 11, ts_bump_luminance_scale = 22,
    ts_bump_luminance_offset = 23, ts_transform_flags = 24, ts_color_arg0 = 26, ts_alpha_arg0 = 27,
    ts_result_arg = 28, ts_constant = 32,
};

enum SamplerRegister : std::uint32_t {
    ss_address_u = 1, ss_address_v = 2, ss_address_w = 3, ss_border_color = 4, ss_magnify = 5, ss_minify = 6,
    ss_mip = 7, ss_lod_bias = 8, ss_max_mip_level = 9, ss_max_anisotropy = 10, ss_srgb = 11, ss_element_index = 12,
    ss_dmap_offset = 13,
};

constexpr Matrix identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

float finite_float(std::uint32_t bits) noexcept {
    const auto value = std::bit_cast<float>(bits);
    return std::isfinite(value) ? value : 0.0f;
}

SamplerState decode_sampler(const std::array<std::uint32_t, 14>& raw) noexcept {
    return {.address_u = raw[ss_address_u],
            .address_v = raw[ss_address_v],
            .address_w = raw[ss_address_w],
            .border_color = raw[ss_border_color],
            .magnify = raw[ss_magnify],
            .minify = raw[ss_minify],
            .mip = raw[ss_mip],
            .lod_bias = finite_float(raw[ss_lod_bias]),
            .max_mip_level = raw[ss_max_mip_level],
            .max_anisotropy = raw[ss_max_anisotropy],
            .srgb = raw[ss_srgb] != 0};
}

} // namespace

Registers default_registers(bool automatic_depth) {
    Registers registers;
    auto& render = registers.render_states;
    constexpr std::array<std::pair<std::uint32_t, std::uint32_t>, 48> render_defaults{{
        {rs_fill_mode, 3}, {rs_shade_mode, 2}, {rs_z_write, 1}, {rs_last_pixel, 1}, {rs_source_blend, 2},
        {rs_destination_blend, 1}, {rs_cull_mode, 3}, {rs_z_func, 4}, {rs_alpha_func, 8}, {rs_fog_end, float_one},
        {rs_fog_density, float_one}, {rs_stencil_fail, 1}, {rs_stencil_z_fail, 1}, {rs_stencil_pass, 1},
        {rs_stencil_func, 8}, {rs_stencil_mask, all_bits}, {rs_stencil_write_mask, all_bits},
        {rs_texture_factor, all_bits}, {rs_clipping, 1}, {rs_lighting, 1}, {rs_color_vertex, 1},
        {rs_local_viewer, 1}, {rs_diffuse_source, 1}, {rs_specular_source, 2}, {rs_point_size, float_one},
        {rs_point_size_min, float_one}, {rs_point_scale_a, float_one}, {rs_multisample, 1},
        {rs_multisample_mask, all_bits}, {rs_point_size_max, 0x42800000}, {rs_color_write, 0xf}, {rs_blend_op, 1},
        {rs_position_degree, 3}, {rs_normal_degree, 1}, {rs_min_tessellation, float_one},
        {rs_max_tessellation, float_one}, {rs_adaptive_tess_z, float_one}, {rs_ccw_stencil_fail, 1},
        {rs_ccw_stencil_z_fail, 1}, {rs_ccw_stencil_pass, 1}, {rs_ccw_stencil_func, 8}, {rs_color_write1, 0xf},
        {rs_color_write2, 0xf}, {rs_color_write3, 0xf}, {rs_blend_factor, all_bits}, {rs_source_blend_alpha, 2},
        {rs_destination_blend_alpha, 1}, {rs_blend_op_alpha, 1},
    }};
    for (const auto& [state, value] : render_defaults) {
        render[state] = value;
    }
    render[rs_z_enable] = automatic_depth ? 1 : 0;
    for (std::uint32_t stage = 0; stage < texture_stages; ++stage) {
        auto& states = registers.stage_states[stage];
        states[ts_color_op] = stage ? 1 : 4;
        states[ts_color_arg1] = 2;
        states[ts_color_arg2] = 1;
        states[ts_alpha_op] = stage ? 1 : 2;
        states[ts_alpha_arg1] = 2;
        states[ts_alpha_arg2] = 1;
        states[ts_texcoord_index] = stage;
        states[ts_color_arg0] = 1;
        states[ts_alpha_arg0] = 1;
        states[ts_result_arg] = 1;
    }
    for (auto& states : registers.sampler_registers) {
        for (const auto state : {ss_address_u, ss_address_v, ss_address_w, ss_magnify, ss_minify, ss_max_anisotropy}) {
            states[state] = 1;
        }
    }
    for (std::size_t i = 0; i < pixel_samplers; ++i) {
        registers.samplers[i] = decode_sampler(registers.sampler_registers[i]);
    }
    registers.view = identity;
    registers.projection = identity;
    registers.world.fill(identity);
    registers.texture_matrices.fill(identity);
    return registers;
}

std::uint32_t set_render_state(Registers& registers, std::uint32_t state, std::uint32_t value) {
    if (state >= registers.render_states.size()) {
        return invalid_call;
    }
    registers.render_states[state] = value;
    return ok;
}

std::uint32_t set_stage_state(Registers& registers, std::uint32_t stage, std::uint32_t state, std::uint32_t value) {
    if (stage >= texture_stages || !state || state > ts_constant) {
        return invalid_call;
    }
    registers.stage_states[stage][state] = value;
    return ok;
}

std::uint32_t set_sampler_state(Registers& registers, std::uint32_t sampler, std::uint32_t state,
                                std::uint32_t value) {
    if (sampler >= first_vertex_sampler) {
        sampler = sampler - first_vertex_sampler + static_cast<std::uint32_t>(pixel_samplers);
    } else if (sampler >= pixel_samplers) {
        return invalid_call;
    }
    if (sampler >= registers.sampler_registers.size() || !state || state > ss_dmap_offset) {
        return invalid_call;
    }
    registers.sampler_registers[sampler][state] = value;
    if (sampler < pixel_samplers) {
        registers.samplers[sampler] = decode_sampler(registers.sampler_registers[sampler]);
    }
    return ok;
}

Matrix* transform_register(Registers& registers, std::uint32_t transform) noexcept {
    if (transform == 2) {
        return &registers.view;
    }
    if (transform == 3) {
        return &registers.projection;
    }
    if (transform >= 16 && transform < 16 + texture_stages) {
        return &registers.texture_matrices[transform - 16];
    }
    if (transform >= 256 && transform < 512) {
        return &registers.world[transform - 256];
    }
    return nullptr;
}

// Fields of a disabled feature keep their defaults, so equal pipelines compare equal.
OutputState output_state(const Registers& registers, bool has_depth, bool has_stencil) {
    const auto& render = registers.render_states;
    OutputState output;
    output.depth_test = has_depth && render[rs_z_enable];
    output.depth_write = output.depth_test && render[rs_z_write];
    if (output.depth_test) {
        output.depth_compare = render[rs_z_func];
        output.depth_bias = finite_float(render[rs_depth_bias]);
        output.slope_scale_depth_bias = finite_float(render[rs_slope_scale_depth_bias]);
    }
    output.cull = render[rs_cull_mode];
    output.fill = render[rs_fill_mode];
    output.color_write = render[rs_color_write] & 0xf;
    output.blend = render[rs_alpha_blend] != 0;
    if (output.blend) {
        // BOTHSRCALPHA and BOTHINVSRCALPHA select both factors and override the destination state.
        const auto factors = [&](std::uint32_t source, std::uint32_t destination) {
            constexpr std::uint32_t source_alpha = 5;
            constexpr std::uint32_t inverse_source_alpha = 6;
            switch (source) {
            case 12: return std::pair{source_alpha, inverse_source_alpha};
            case 13: return std::pair{inverse_source_alpha, source_alpha};
            default: return std::pair{source, destination};
            }
        };
        std::tie(output.source_blend, output.destination_blend) =
            factors(render[rs_source_blend], render[rs_destination_blend]);
        output.blend_op = render[rs_blend_op];
        output.separate_alpha_blend = render[rs_separate_alpha] != 0;
        if (output.separate_alpha_blend) {
            std::tie(output.source_blend_alpha, output.destination_blend_alpha) =
                factors(render[rs_source_blend_alpha], render[rs_destination_blend_alpha]);
            output.blend_op_alpha = render[rs_blend_op_alpha];
        } else {
            output.source_blend_alpha = output.source_blend;
            output.destination_blend_alpha = output.destination_blend;
            output.blend_op_alpha = output.blend_op;
        }
        const auto constant = [](std::uint32_t factor) { return factor == 14 || factor == 15; };
        if (constant(output.source_blend) || constant(output.destination_blend) ||
            constant(output.source_blend_alpha) || constant(output.destination_blend_alpha)) {
            output.blend_factor = render[rs_blend_factor];
        }
    }
    output.stencil = has_stencil && render[rs_stencil_enable];
    if (output.stencil) {
        output.front = {.fail = render[rs_stencil_fail],
                        .depth_fail = render[rs_stencil_z_fail],
                        .pass = render[rs_stencil_pass],
                        .compare = render[rs_stencil_func]};
        output.two_sided_stencil = render[rs_two_sided_stencil] != 0;
        output.back = output.two_sided_stencil ? StencilFace{.fail = render[rs_ccw_stencil_fail],
                                                             .depth_fail = render[rs_ccw_stencil_z_fail],
                                                             .pass = render[rs_ccw_stencil_pass],
                                                             .compare = render[rs_ccw_stencil_func]}
                                               : output.front;
        output.stencil_read_mask = render[rs_stencil_mask];
        output.stencil_write_mask = render[rs_stencil_write_mask];
        output.stencil_reference = render[rs_stencil_ref];
    }
    return output;
}

namespace {

constexpr std::uint32_t pixel_render_states[]{
    rs_z_enable, rs_fill_mode, rs_shade_mode, rs_z_write, rs_alpha_test, rs_last_pixel, rs_source_blend,
    rs_destination_blend, rs_z_func, rs_alpha_ref, rs_alpha_func, rs_dither, rs_alpha_blend, rs_fog_start,
    rs_fog_end, rs_fog_density, rs_stencil_enable, rs_stencil_fail, rs_stencil_z_fail, rs_stencil_pass,
    rs_stencil_func, rs_stencil_ref, rs_stencil_mask, rs_stencil_write_mask, rs_texture_factor, rs_color_write,
    rs_blend_op, rs_scissor_test, rs_slope_scale_depth_bias, rs_antialiased_line, rs_two_sided_stencil,
    rs_ccw_stencil_fail, rs_ccw_stencil_z_fail, rs_ccw_stencil_pass, rs_ccw_stencil_func, rs_color_write1,
    rs_color_write2, rs_color_write3, rs_blend_factor, rs_srgb_write, rs_depth_bias, rs_separate_alpha,
    rs_source_blend_alpha, rs_destination_blend_alpha, rs_blend_op_alpha,
};
constexpr std::uint32_t vertex_render_states[]{
    rs_shade_mode, rs_cull_mode, rs_fog_enable, rs_specular_enable, rs_fog_color, rs_fog_table_mode, rs_fog_start,
    rs_fog_end, rs_fog_density, rs_range_fog, rs_clipping, rs_lighting, rs_ambient, rs_fog_vertex_mode,
    rs_color_vertex, rs_local_viewer, rs_normalize_normals, rs_diffuse_source, rs_specular_source, rs_ambient_source,
    rs_emissive_source, rs_vertex_blend, rs_clip_plane_enable, rs_point_size, rs_point_size_min, rs_point_sprite,
    rs_point_scale_enable, rs_point_scale_a, rs_point_scale_b, rs_point_scale_c, rs_multisample, rs_multisample_mask,
    rs_patch_edge_style, rs_point_size_max, rs_indexed_vertex_blend, rs_tween_factor, rs_position_degree,
    rs_normal_degree, rs_min_tessellation, rs_max_tessellation, rs_adaptive_tess_x, rs_adaptive_tess_y,
    rs_adaptive_tess_z, rs_adaptive_tess_w, rs_adaptive_tessellation,
};

void mark_lights(RegisterMask& mask, const Registers& registers) {
    for (const auto& [index, slot] : registers.lights) {
        mask.lights.insert(index);
        mask.light_enables.insert(index);
    }
}

RegisterMask pixel_mask() {
    RegisterMask mask;
    for (const auto state : pixel_render_states) {
        mask.render_states.set(state);
    }
    for (std::uint32_t state = rs_wrap0; state <= rs_wrap7; ++state) {
        mask.render_states.set(state);
    }
    for (std::uint32_t state = rs_wrap8; state <= rs_wrap15; ++state) {
        mask.render_states.set(state);
    }
    for (auto& states : mask.stage_states) {
        for (std::uint32_t state = ts_color_op; state <= ts_texcoord_index; ++state) {
            states.set(state);
        }
        for (const auto state : {ts_bump_luminance_scale, ts_bump_luminance_offset, ts_transform_flags, ts_color_arg0,
                                 ts_alpha_arg0, ts_result_arg}) {
            states.set(state);
        }
    }
    for (auto& states : mask.sampler_registers) {
        for (std::uint32_t state = ss_address_u; state <= ss_element_index; ++state) {
            states.set(state);
        }
    }
    mask.pixel_floats.set();
    mask.pixel_ints.set();
    mask.pixel_bools.set();
    mask.pixel_shader = true;
    return mask;
}

RegisterMask vertex_mask(const Registers& registers) {
    RegisterMask mask;
    for (const auto state : vertex_render_states) {
        mask.render_states.set(state);
    }
    for (auto& states : mask.stage_states) {
        states.set(ts_texcoord_index);
        states.set(ts_transform_flags);
    }
    for (auto& states : mask.sampler_registers) {
        states.set(ss_dmap_offset);
    }
    mark_lights(mask, registers);
    mask.vertex_floats.set();
    mask.vertex_ints.set();
    mask.vertex_bools.set();
    mask.vertex_format = true;
    mask.vertex_shader = true;
    return mask;
}

RegisterMask full_mask(const Registers& registers) {
    RegisterMask mask;
    mask.render_states.set();
    for (auto& states : mask.stage_states) {
        states.set();
    }
    for (auto& states : mask.sampler_registers) {
        states.set();
    }
    mask.textures.set();
    mask.view = mask.projection = mask.viewport = mask.scissor = mask.material = true;
    mask.world.set();
    mask.texture_matrices.set();
    mark_lights(mask, registers);
    mask.clip_planes.set();
    mask.vertex_floats.set();
    mask.vertex_ints.set();
    mask.vertex_bools.set();
    mask.pixel_floats.set();
    mask.pixel_ints.set();
    mask.pixel_bools.set();
    mask.streams.set();
    mask.stream_frequencies.set();
    mask.indices = mask.vertex_format = mask.vertex_shader = mask.pixel_shader = true;
    return mask;
}

RegisterMask mask_for(std::uint32_t type, const Registers& registers) {
    switch (type) {
    case 1: return full_mask(registers);
    case 2: return pixel_mask();
    case 3: return vertex_mask(registers);
    default: throw std::invalid_argument("Invalid D3DSTATEBLOCKTYPE");
    }
}

template <std::size_t Size, class Array, class Function>
void visit_marked(const std::bitset<Size>& mask, Array& values, Function& function) {
    if (mask.none()) {
        return;
    }
    for (std::size_t i = 0; i < Size; ++i) {
        if (mask[i]) {
            function(values[i]);
        }
    }
}

// Visits every captured register of fixed size in one order. World matrices, lights and bools are kept apart.
template <class RegisterSet, class Function>
void visit_registers(const RegisterMask& mask, RegisterSet& registers, Function function) {
    visit_marked(mask.render_states, registers.render_states, function);
    for (std::size_t i = 0; i < mask.stage_states.size(); ++i) {
        visit_marked(mask.stage_states[i], registers.stage_states[i], function);
    }
    for (std::size_t i = 0; i < mask.sampler_registers.size(); ++i) {
        visit_marked(mask.sampler_registers[i], registers.sampler_registers[i], function);
    }
    visit_marked(mask.textures, registers.textures, function);
    const auto visit = [&](bool marked, auto& value) {
        if (marked) {
            function(value);
        }
    };
    visit(mask.view, registers.view);
    visit(mask.projection, registers.projection);
    visit_marked(mask.texture_matrices, registers.texture_matrices, function);
    visit(mask.viewport, registers.viewport);
    visit(mask.scissor, registers.scissor);
    visit(mask.material, registers.material);
    visit_marked(mask.clip_planes, registers.clip_planes, function);
    visit_marked(mask.vertex_floats, registers.vertex_floats, function);
    visit_marked(mask.vertex_ints, registers.vertex_ints, function);
    visit_marked(mask.pixel_floats, registers.pixel_floats, function);
    visit_marked(mask.pixel_ints, registers.pixel_ints, function);
    for (std::size_t i = 0; i < vertex_streams; ++i) {
        auto& stream = registers.streams[i];
        visit(mask.streams[i], stream.buffer);
        visit(mask.streams[i], stream.offset);
        visit(mask.streams[i], stream.stride);
        visit(mask.stream_frequencies[i], stream.frequency);
    }
    visit(mask.indices, registers.indices);
    visit(mask.vertex_format, registers.declaration);
    visit(mask.vertex_format, registers.fvf);
    visit(mask.vertex_shader, registers.vertex_shader);
    visit(mask.pixel_shader, registers.pixel_shader);
}

void merge_bools(std::uint32_t& destination, std::uint32_t source, const std::bitset<16>& mask) noexcept {
    const auto bits = static_cast<std::uint32_t>(mask.to_ulong());
    destination = (destination & ~bits) | (source & bits);
}

} // namespace

struct StateBlock::Impl {
    explicit Impl(RegisterMask captured) : mask(std::move(captured)) {}

    RegisterMask mask;
    std::vector<std::byte> values;
    std::vector<std::pair<std::uint8_t, Matrix>> world; // Captured matrices that are not listed are the identity.
    std::vector<std::pair<std::uint32_t, Light>> lights;
    std::vector<std::pair<std::uint32_t, bool>> light_enables;
    std::uint32_t vertex_bools{};
    std::uint32_t pixel_bools{};
    std::vector<std::uint32_t> references;
};

StateBlock::StateBlock(std::uint32_t type, const Registers& registers)
    : impl_(std::make_unique<Impl>(mask_for(type, registers))) {
    capture(registers);
}

StateBlock::StateBlock(const RegisterMask& recorded, const Registers& values)
    : impl_(std::make_unique<Impl>(recorded)) {
    capture(values);
}

StateBlock::~StateBlock() = default;
StateBlock::StateBlock(StateBlock&&) noexcept = default;
StateBlock& StateBlock::operator=(StateBlock&&) noexcept = default;

// The captured set is fixed when the block is made: a light added later is not part of it.
void StateBlock::capture(const Registers& registers) {
    const auto& mask = impl_->mask;
    Impl next(mask);
    std::size_t size{};
    visit_registers(mask, registers, [&](const auto& value) { size += sizeof(value); });
    next.values.resize(size);
    auto* cursor = next.values.data();
    visit_registers(mask, registers, [&](const auto& value) {
        static_assert(std::is_trivially_copyable_v<std::remove_cvref_t<decltype(value)>>);
        std::memcpy(cursor, &value, sizeof(value));
        cursor += sizeof(value);
    });
    for (std::size_t i = 0; i < registers.world.size(); ++i) {
        if (mask.world[i] && registers.world[i] != identity) {
            next.world.emplace_back(static_cast<std::uint8_t>(i), registers.world[i]);
        }
    }
    for (const auto index : mask.lights) {
        const auto found = registers.lights.find(index);
        next.lights.emplace_back(index, found == registers.lights.end() ? Light{} : found->second.light);
    }
    for (const auto index : mask.light_enables) {
        const auto found = registers.lights.find(index);
        next.light_enables.emplace_back(index, found != registers.lights.end() && found->second.enabled);
    }
    next.vertex_bools = registers.vertex_bools;
    next.pixel_bools = registers.pixel_bools;
    const auto hold = [&](bool marked, std::uint32_t identity_value) {
        if (marked && identity_value) {
            next.references.push_back(identity_value);
        }
    };
    for (std::size_t i = 0; i < registers.textures.size(); ++i) {
        hold(mask.textures[i], registers.textures[i]);
    }
    for (std::size_t i = 0; i < vertex_streams; ++i) {
        hold(mask.streams[i], registers.streams[i].buffer);
    }
    hold(mask.indices, registers.indices);
    hold(mask.vertex_format, registers.declaration);
    hold(mask.vertex_shader, registers.vertex_shader);
    hold(mask.pixel_shader, registers.pixel_shader);
    *impl_ = std::move(next);
}

void StateBlock::apply(Registers& registers) const {
    const auto& mask = impl_->mask;
    const auto* cursor = impl_->values.data();
    visit_registers(mask, registers, [&](auto& value) {
        std::memcpy(&value, cursor, sizeof(value));
        cursor += sizeof(value);
    });
    for (std::size_t i = 0; i < pixel_samplers; ++i) {
        if (mask.sampler_registers[i].any()) {
            registers.samplers[i] = decode_sampler(registers.sampler_registers[i]);
        }
    }
    for (std::size_t i = 0; i < registers.world.size(); ++i) {
        if (mask.world[i]) {
            registers.world[i] = identity;
        }
    }
    for (const auto& [index, matrix] : impl_->world) {
        registers.world[index] = matrix;
    }
    for (const auto& [index, light] : impl_->lights) {
        registers.lights[index].light = light;
    }
    for (const auto& [index, enabled] : impl_->light_enables) {
        registers.lights[index].enabled = enabled;
    }
    merge_bools(registers.vertex_bools, impl_->vertex_bools, mask.vertex_bools);
    merge_bools(registers.pixel_bools, impl_->pixel_bools, mask.pixel_bools);
}

// One entry for each register that holds a resource, so an identity can occur more than once.
std::vector<std::uint32_t> StateBlock::references() const {
    return impl_->references;
}

const RegisterMask& StateBlock::mask() const noexcept {
    return impl_->mask;
}

} // namespace pirates::d3d9
