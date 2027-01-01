// The programs of each state key as SPIR-V: the fixed-function pipeline, and
// the interface around shader bytecode.
#include <algorithm>
#include <array>
#include <bit>
#include <optional>
#include <stdexcept>

#include "d3d9_shader.hpp"
#include "strf.hpp"

namespace pirates::d3d9::detail {
namespace {

namespace op = spv::op;
namespace glsl = spv::glsl;
using qilin::strf;
using Role = ShaderVariable::Role;

BuiltProgram finish(Code& code, Uniforms& block, ProgramStage stage) {
    BuiltProgram result;
    result.program = std::make_shared<Program>();
    result.program->stage = stage;
    block.finish(result);
    result.program->spirv = code.finish();
    return result;
}

// Members in the order of the block: booleans, integers, floats.
void add_shader_constants(Uniforms& block, const ShaderInfo& info, ShaderLinks& links) {
    links.block = &block;
    if (info.bool_constants) links.bools = block.add(Slot::bools, 1, 0, Uniforms::Kind::uints);
    if (info.int_constants) links.ints = block.add(Slot::ints, info.int_constants, 0, Uniforms::Kind::ints);
    if (info.float_constants) links.floats = block.add(Slot::floats, info.float_constants);
}

// The fog factor for a distance; `fog` holds end, 1/(end - start) and density.
Val fog_factor(Code& c, FogMode mode, Val distance, Val fog) {
    if (mode == FogMode::linear) return c.mul(c.sub(c.lane(fog, 0), distance), c.lane(fog, 1));
    const auto scaled = c.mul(distance, c.lane(fog, 2));
    return c.call(glsl::Exp, c.neg(mode == FogMode::exp ? scaled : c.mul(scaled, scaled)));
}

// The two varyings of a motion program that the program itself has no use for: a point's place now and before.
struct MotionVaryings {
    std::uint32_t now{};
    std::uint32_t before{};
};
std::optional<MotionVaryings> motion_varyings(std::uint32_t used) {
    const auto now = std::uint32_t(std::countr_one(used));
    const auto before = std::uint32_t(std::countr_one(used | (1u << now)));
    return before < 16 ? std::optional(MotionVaryings{now, before}) : std::nullopt;
}

// ---- Vertex programs

class VertexProgram {
public:
    explicit VertexProgram(const VertexKey& key, std::optional<MotionVaryings> motion = {})
        : key_(key), motion_(motion), c_(ProgramStage::vertex), block_(c_, 0) {}

    BuiltProgram bytecode(std::span<const std::uint32_t> words, const ShaderInfo& info);
    BuiltProgram fixed_function();

private:
    Val attribute(std::uint32_t location) {
        auto& value = loaded_[location];
        if (!value.id) value = c_.load(c_.input(location), 4);
        attributes_ |= 1u << location;
        return value;
    }
    [[nodiscard]] bool needs(std::uint32_t varying) const noexcept { return (key_.varyings & (1u << varying)) != 0; }
    void write(std::uint32_t location, Val value) { c_.store(c_.output(location), value); }
    // One dot product per component with the registers from `first` on.
    Val transform(Val vector, std::uint32_t member, std::uint32_t columns, std::uint32_t first = 0);
    void store_position(Val position, Val viewport);
    void store_point_size(Val size);
    void position();
    Val blended_position();
    void clip(Val vector, std::uint32_t planes);
    void lighting();
    void fog();
    void texcoord(std::uint32_t stage);
    Val point_base(Val fallback); // The PSIZE attribute, or the render state.
    void store_motion(Val before);
    BuiltProgram assemble();

    const VertexKey& key_;
    std::optional<MotionVaryings> motion_;
    std::uint32_t place_{};        // The attribute that holds the position.
    std::uint32_t place_before_{0xff};
    Val now_{};                    // The position in clip space.
    Code c_;
    Uniforms block_;
    std::array<Val, 16> loaded_{};
    std::uint32_t attributes_{};
    bool needs_eye_{};
    bool needs_normal_{};
    Val eye_{};
    Val normal_{};
};

Val VertexProgram::transform(Val vector, std::uint32_t member, std::uint32_t columns, std::uint32_t first) {
    std::array<Val, 4> lanes;
    for (std::uint32_t column = 0; column < columns; ++column) {
        lanes[column] = c_.dot(vector, c_.pick(block_.load(member, first + column), identity_swizzle, vector.n));
    }
    return columns == 1 ? lanes[0] : columns == 2 ? c_.join({lanes[0], lanes[1]})
        : columns == 3 ? c_.join({lanes[0], lanes[1], lanes[2]}) : c_.join({lanes[0], lanes[1], lanes[2], lanes[3]});
}

// D3D9 clip space has y up in Vulkan's sense, and pixel centers half a pixel away.
void VertexProgram::store_position(Val position, Val viewport) {
    now_ = position;
    const auto w = c_.w(position);
    const auto x = c_.add(c_.lane(position, 0), c_.mul(w, c_.lane(viewport, 0)));
    const auto y = c_.sub(c_.mul(w, c_.lane(viewport, 1)), c_.lane(position, 1));
    c_.store(c_.builtin(spv::Storage::Output, c_.v4, spv::builtin::Position), c_.join({x, y, c_.lane(position, 2), w}));
}
void VertexProgram::store_point_size(Val size) {
    c_.store(c_.builtin(spv::Storage::Output, c_.f, spv::builtin::PointSize), size);
}

// Both places in the pixels of half a viewport, still to be divided by the third component.
void VertexProgram::store_motion(Val before) {
    const auto scale = block_.load(block_.add(Slot::motion_scale, 1));
    const auto placed = [&](Val at, Val last) {
        return c_.join({c_.mul(c_.xy(at), c_.xy(scale)), c_.w(at), last});
    };
    write(motion_->now, placed(now_, c_.lane(scale, 2)));
    write(motion_->before, placed(before, c_.num(0)));
}

void VertexProgram::clip(Val vector, std::uint32_t planes) {
    auto& b = c_.b;
    b.capability(32); // ClipDistance
    const Id distances = c_.builtin(spv::Storage::Output, b.t_array(c_.f, key_.clip_planes),
                                    spv::builtin::ClipDistance);
    for (std::uint32_t plane = 0; plane < key_.clip_planes; ++plane) {
        const Id pointer = b.op(op::AccessChain, b.t_ptr(spv::Storage::Output, c_.f), {distances, b.c_int(int(plane))});
        c_.store(pointer, c_.dot(vector, block_.load(planes, plane)));
    }
}

BuiltProgram VertexProgram::assemble() {
    c_.b.decorate(c_.builtin(spv::Storage::Output, c_.v4, spv::builtin::Position), spv::deco::Invariant);
    auto result = finish(c_, block_, ProgramStage::vertex);
    result.program->attribute_mask = attributes_;
    result.program->clip_distances = key_.clip_planes;
    result.program->place_before = static_cast<std::uint8_t>(place_before_);
    return result;
}

BuiltProgram VertexProgram::bytecode(std::span<const std::uint32_t> words, const ShaderInfo& info) {
    const auto viewport = block_.add(Slot::viewport, 1);
    const auto planes = key_.clip_planes ? block_.add(Slot::clip_planes, key_.clip_planes) : 0u;
    ShaderLinks links;
    add_shader_constants(block_, info, links);
    ShaderCode shader(c_, words, std::move(links));
    std::optional<ShaderCode> earlier;
    std::uint32_t taken = 0;
    for (const auto& input : info.inputs) taken |= 1u << attribute_location(input.usage, input.index).value_or(0);
    if (motion_) {
        ShaderLinks again;
        add_shader_constants(block_, info, again);
        earlier.emplace(c_, words, std::move(again));
        if (const auto spare = std::uint32_t(std::countl_one(taken << 16)); spare < 16) place_before_ = 15 - spare;
    }
    for (const auto& input : info.inputs) {
        const auto location = attribute_location(input.usage, input.index);
        if (!location) {
            throw std::runtime_error(strf("Unsupported vertex shader input: usage %u, index %u", input.usage,
                                          input.index));
        }
        const bool absent = (*location == weight_location && (key_.absent & 1)) ||
                            (*location == point_size_location && (key_.absent & 2));
        shader.store(input.reg, 15, absent ? c_.vec({0, 0, 0, 1}) : attribute(*location));
        if (earlier) {
            const auto from = *location || place_before_ > 15 ? *location : place_before_;
            earlier->store(input.reg, 15, absent ? c_.vec({0, 0, 0, 1}) : attribute(from));
        }
    }
    shader.run();
    if (earlier) earlier->run();
    const auto frame = block_.load(viewport);
    auto point_size = c_.lane(frame, 2);
    std::uint32_t written = 0;
    for (const auto& output : info.outputs) {
        if (output.role == Role::position) {
            const auto position = shader.load(output.reg);
            store_position(position, frame);
            if (key_.clip_planes) clip(position, planes);
        } else if (output.role == Role::point_size) {
            point_size = c_.lane(shader.load(output.reg), 0);
        } else if (needs(output.location)) {
            written |= 1u << output.location;
            auto value = shader.load(output.reg);
            if (info.model < 3 && (output.location < 2 || output.location == fog_varying)) value = c_.saturate(value);
            if (output.mask != 15) {
                const auto at = [&](std::uint32_t lane) { return output.mask & (1u << lane) ? lane : 4 + lane; };
                value = {c_.b.shuffle(c_.v4, value.id, c_.vec({0, 0, 0, 1}).id, {at(0), at(1), at(2), at(3)}), 4};
            }
            write(output.location, value);
        }
    }
    store_point_size(point_size);
    if (earlier) {
        for (const auto& output : info.outputs) {
            if (output.role == Role::position) store_motion(earlier->load(output.reg));
        }
    }
    for (std::uint32_t location = 0; location < 16; ++location) {
        if (!needs(location) || (written & (1u << location))) continue;
        write(location, location == 0 || location == fog_varying ? c_.num(1, 4)
                        : location == 1 ? c_.num(0, 4) : c_.vec({0, 0, 0, 1}));
    }
    return assemble();
}

Val VertexProgram::blended_position() {
    const std::uint32_t count = key_.matrices;
    const std::uint32_t palette = key_.indexed ? 256u : count;
    const auto world = block_.add(Slot::world, palette * 3);
    const auto view = block_.add(Slot::view, 3);
    const auto projection = block_.add(Slot::projection, 4);
    auto& b = c_.b;
    std::array<Val, 4> weights;
    if (count > 1) { // The last weight completes the sum to one.
        const auto given = attribute(weight_location);
        auto rest = c_.num(1);
        for (std::uint32_t index = 0; index + 1 < count; ++index) {
            weights[index] = c_.lane(given, index);
            rest = c_.sub(rest, weights[index]);
        }
        weights[count - 1] = rest;
    }
    Id indices = 0;
    const Id integers = b.t_ivec(4);
    if (key_.indexed) {
        const auto given = attribute(2);
        if (key_.packed_indices) { // A D3DCOLOR holds the first index in blue.
            indices = b.op(op::ConvertFToS, integers,
                           {c_.add(c_.mul(c_.pick(given, 0xc6, 4), c_.num(255)), c_.num(0.5f)).id});
        } else {
            indices = b.op(op::ConvertFToS, integers, {c_.clamp(given, 0, 255).id});
        }
    }
    // The inverse transpose of a matrix whose columns are given, applied to a normal. A singular matrix is used as
    // it is.
    const auto turn = [&](Val normal, const std::array<Val, 3>& columns) {
        const auto cross = [&](std::size_t x, std::size_t y) { return c_.call(glsl::Cross, columns[x], columns[y]); };
        const std::array minors{cross(1, 2), cross(2, 0), cross(0, 1)};
        const auto determinant = c_.dot(columns[0], minors[0]);
        const auto regular = c_.join({c_.dot(normal, minors[0]), c_.dot(normal, minors[1]), c_.dot(normal, minors[2])});
        const auto plain = c_.join({c_.dot(normal, columns[0]), c_.dot(normal, columns[1]),
                                    c_.dot(normal, columns[2])});
        const Id singular = c_.compare(op::FOrdEqual, determinant, c_.num(0));
        return c_.select(singular, plain, c_.div(regular, c_.select(singular, c_.num(1), determinant)));
    };
    const auto object = attribute(place_);
    const auto source = needs_normal_ ? c_.xyz(attribute(3)) : Val{};
    Val blended{};
    Val direction{};
    for (std::uint32_t index = 0; index < count; ++index) {
        std::array<Val, 3> columns;
        for (std::uint32_t column = 0; column < 3; ++column) {
            if (key_.indexed) {
                const Id base = b.op(op::IMul, c_.i32, {b.extract(c_.i32, indices, index), b.c_int(3)});
                columns[column] = block_.load_at(world, b.op(op::IAdd, c_.i32, {base, b.c_int(int(column))}));
            } else {
                columns[column] = block_.load(world, index * 3 + column);
            }
        }
        auto moved = c_.join({c_.dot(object, columns[0]), c_.dot(object, columns[1]), c_.dot(object, columns[2])});
        if (count > 1) moved = c_.mul(moved, weights[index]);
        blended = index ? c_.add(blended, moved) : moved;
        if (!needs_normal_) continue;
        auto turned = turn(source, {c_.xyz(columns[0]), c_.xyz(columns[1]), c_.xyz(columns[2])});
        if (count > 1) turned = c_.mul(turned, weights[index]);
        direction = index ? c_.add(direction, turned) : turned;
    }
    eye_ = transform(c_.join({blended, c_.num(1)}), view, 3);
    const auto position = transform(c_.join({eye_, c_.num(1)}), projection, 4);
    if (needs_normal_) {
        normal_ = turn(direction, {c_.xyz(block_.load(view, 0)), c_.xyz(block_.load(view, 1)),
                                   c_.xyz(block_.load(view, 2))});
    }
    return position;
}

Val VertexProgram::point_base(Val fallback) {
    return key_.vertex_point_size ? c_.lane(attribute(point_size_location), 0) : fallback;
}

void VertexProgram::position() {
    const auto limited = [&](Val size, std::uint32_t member) {
        const auto limits = block_.load(member, 1);
        return c_.call(glsl::NClamp, size, c_.lane(limits, 0), c_.lane(limits, 1));
    };
    if (key_.pretransformed) {
        const auto target = block_.add(Slot::pretransform, 2);
        const auto screen = attribute(0);
        const auto w = c_.w(screen);
        const Id flat = c_.compare(op::FOrdEqual, w, c_.num(0));
        const auto depth = c_.select(flat, c_.num(1), c_.div(c_.num(1), w));
        const auto offset = block_.load(target, 1);
        const auto moved = c_.add(c_.mul(c_.xyz(screen), c_.xyz(block_.load(target, 0))), c_.xyz(offset));
        c_.store(c_.builtin(spv::Storage::Output, c_.v4, spv::builtin::Position),
                 c_.join({c_.mul(moved, depth), depth}));
        if (key_.vertex_point_size) {
            store_point_size(limited(point_base({}), block_.add(Slot::point_scale, 2)));
        } else {
            store_point_size(c_.w(offset));
        }
        return;
    }
    const auto viewport = block_.load(block_.add(Slot::viewport, 1));
    Val position;
    if (key_.matrices) {
        position = blended_position();
    } else {
        const auto object = attribute(0);
        position = transform(object, block_.add(Slot::world_view_projection, 4), 4);
        if (needs_eye_) eye_ = transform(object, block_.add(Slot::world_view, 3), 3);
        if (needs_normal_) normal_ = transform(c_.xyz(attribute(3)), block_.add(Slot::normal, 3), 3);
    }
    if (needs_normal_ && key_.normalize) normal_ = c_.normalize(normal_);
    store_position(position, viewport);
    if (key_.point_scale || key_.vertex_point_size) {
        const auto member = block_.add(Slot::point_scale, 2);
        const auto factors = block_.load(member, 0);
        auto size = point_base(c_.w(factors));
        if (key_.point_scale) {
            if (key_.vertex_point_size) size = c_.mul(size, c_.lane(block_.load(member, 1), 2)); // Viewport height.
            const auto distance = c_.length(eye_);
            const auto divisor = c_.dot(c_.xyz(factors), c_.join({c_.num(1), distance, c_.mul(distance, distance)}));
            size = c_.mul(size, c_.inverse_sqrt(c_.max(divisor, 1e-30f)));
        }
        store_point_size(limited(size, member));
    } else {
        store_point_size(c_.lane(viewport, 2));
    }
    if (key_.clip_planes) clip(c_.join({eye_, c_.num(1)}), block_.add(Slot::eye_planes, key_.clip_planes));
}

void VertexProgram::lighting() {
    auto& b = c_.b;
    const auto member = block_.add(Slot::lighting, lighting_registers);
    constexpr std::uint32_t material_first = 1, power_register = 5, lights_first = 6;
    std::array<Val, 4> materials; // Diffuse, ambient, specular, emissive.
    for (std::uint32_t index = 0; index < materials.size(); ++index) {
        const auto source = key_.sources[index];
        materials[index] = source ? attribute(4u + source) : block_.load(member, material_first + index);
    }
    const auto normal = key_.normal ? normal_ : c_.num(0, 3);
    const auto global = block_.load(member);
    const Id nothing = c_.num(0, 3).id;
    const Id ambient = c_.variable(3, nothing);
    const Id diffuse = c_.variable(3, nothing);
    const Id specular = key_.specular ? c_.variable(3, nothing) : 0;
    const Id strength = c_.variable(1, c_.num(1).id);
    const Id to_light = c_.variable(3, nothing);
    const Id reached = b.var(spv::Storage::Private, c_.boolean, b.c_bool(true));
    const Id counter = b.var(spv::Storage::Private, c_.i32, b.c_int(0));
    c_.store(ambient, c_.xyz(global));
    const Id count = b.op(op::ConvertFToS, c_.i32, {c_.w(global).id});
    const auto viewer = key_.local_viewer ? c_.normalize(eye_) : c_.vec({0, 0, 1});
    const auto raise = [&](Id total, Val amount) { c_.store(total, c_.add(c_.load(total, 3), amount)); };

    b.begin_loop();
    const Id index = b.load(c_.i32, counter);
    b.loop_while(b.op(op::SLessThan, c_.boolean, {index, count}));
    const Id base = b.op(op::IMul, c_.i32, {index, b.c_int(int(light_registers))});
    const auto row = [&](std::uint32_t offset) {
        return block_.load_at(member, b.op(op::IAdd, c_.i32, {base, b.c_int(int(lights_first + offset))}));
    };
    const auto light_diffuse = row(0);   // w: D3DLIGHTTYPE
    const auto light_specular = row(1);  // w: range
    const auto light_ambient = row(2);   // w: falloff
    const auto light_position = row(3);  // w: constant attenuation
    const auto light_direction = row(4); // w: linear attenuation
    const auto light_cone = row(5);      // Quadratic attenuation, cos(theta / 2), cos(phi / 2)
    c_.store(to_light, c_.neg(c_.xyz(light_direction)));
    c_.store(strength, c_.num(1));
    b.store(reached, b.c_bool(true));
    b.begin_if(c_.compare(op::FUnordNotEqual, c_.w(light_diffuse), c_.num(3)));
    {
        const auto offset = c_.sub(c_.xyz(light_position), eye_);
        const auto range = c_.length(offset);
        const Id apart = c_.compare(op::FOrdGreaterThan, range, c_.num(0));
        const auto toward = c_.select(apart, c_.div(offset, c_.select(apart, range, c_.num(1))), c_.num(0, 3));
        c_.store(to_light, toward);
        const auto linear = c_.add(c_.w(light_direction), c_.mul(range, c_.lane(light_cone, 0)));
        const auto attenuation = c_.add(c_.w(light_position), c_.mul(range, linear));
        c_.store(strength, c_.div(c_.num(1), c_.max(attenuation, 1e-30f)));
        b.store(reached, c_.compare(op::FOrdLessThanEqual, range, c_.w(light_specular)));
        b.begin_if(c_.compare(op::FOrdEqual, c_.w(light_diffuse), c_.num(2)));
        {
            const auto rho = c_.neg(c_.dot(toward, c_.xyz(light_direction)));
            const auto inner = c_.lane(light_cone, 1);
            const auto outer = c_.lane(light_cone, 2);
            b.begin_if(c_.compare(op::FOrdLessThanEqual, rho, outer));
            c_.store(strength, c_.num(0));
            b.begin_else();
            b.begin_if(c_.compare(op::FOrdLessThan, rho, inner));
            const auto part = c_.div(c_.sub(rho, outer), c_.sub(inner, outer));
            c_.store(strength, c_.mul(c_.load(strength, 1), c_.call(glsl::Pow, part, c_.w(light_ambient))));
            b.end_if();
            b.end_if();
        }
        b.end_if();
    }
    b.end_if();
    b.begin_if(b.load(c_.boolean, reached));
    {
        const auto amount = c_.load(strength, 1);
        const auto toward = c_.load(to_light, 3);
        raise(ambient, c_.mul(c_.xyz(light_ambient), amount));
        const auto facing = c_.dot(normal, toward);
        b.begin_if(c_.compare(op::FOrdGreaterThan, facing, c_.num(0)));
        raise(diffuse, c_.mul(c_.xyz(light_diffuse), c_.mul(amount, facing)));
        if (key_.specular) {
            const auto halfway = c_.normalize(c_.sub(toward, viewer));
            const auto shine = c_.dot(normal, halfway);
            b.begin_if(c_.compare(op::FOrdGreaterThan, shine, c_.num(0)));
            const auto power = c_.lane(block_.load(member, power_register), 0);
            const auto highlight = c_.select(c_.compare(op::FOrdEqual, power, c_.num(0)), c_.num(1),
                                             c_.call(glsl::Pow, shine, power));
            raise(specular, c_.mul(c_.xyz(light_specular), c_.mul(amount, highlight)));
            b.end_if();
        }
        b.end_if();
    }
    b.end_if();
    b.loop_next();
    b.store(counter, b.op(op::IAdd, c_.i32, {index, b.c_int(1)}));
    b.end_loop();

    if (needs(0)) {
        const auto sum = c_.add(c_.add(c_.mul(c_.xyz(materials[1]), c_.load(ambient, 3)),
                                       c_.mul(c_.xyz(materials[0]), c_.load(diffuse, 3))), c_.xyz(materials[3]));
        write(0, c_.saturate(c_.join({sum, c_.w(materials[0])})));
    }
    if (needs(1)) {
        write(1, key_.specular
                     ? c_.saturate(c_.join({c_.mul(c_.xyz(materials[2]), c_.load(specular, 3)), c_.w(materials[2])}))
                     : c_.num(0, 4));
    }
}

void VertexProgram::fog() {
    auto factor = c_.num(1);
    if (key_.fog == FogMode::vertex) {
        factor = c_.saturate(c_.w(attribute(6)));
    } else if (key_.fog != FogMode::none) {
        const auto distance = key_.range_fog ? c_.length(eye_) : c_.call(glsl::FAbs, c_.lane(eye_, 2));
        factor = c_.saturate(fog_factor(c_, key_.fog, distance, block_.load(block_.add(Slot::fog, 1))));
    }
    write(fog_varying, c_.splat(factor, 4));
}

void VertexProgram::texcoord(std::uint32_t stage) {
    const auto& key = key_.texcoords[stage];
    const auto one = c_.num(1);
    const auto zero = c_.num(0);
    const auto reflection = [&] {
        return c_.call(glsl::Reflect, c_.normalize(eye_), c_.normalize(normal_));
    };
    Val value;
    switch (key.generation) {
    case 0:
        if (key.size == 0) {
            value = c_.vec({0, 0, 0, 1});
        } else {
            value = attribute(7u + key.source);
            // The implied 1 and zeros take part in a transform.
            if (key.count && key.size == 1) value = c_.join({c_.lane(value, 0), one, zero, zero});
            else if (key.count && key.size == 2) value = c_.join({c_.xy(value), one, zero});
            else if (key.count && key.size == 3) value = c_.join({c_.xyz(value), one});
        }
        break;
    case 1: value = c_.join({normal_, one}); break;
    case 2: value = c_.join({eye_, one}); break;
    case 3: value = c_.join({reflection(), one}); break;
    case 4: {
        const auto sphere = reflection();
        const auto divisor = c_.mul(c_.num(2), c_.max(c_.length(c_.sub(sphere, c_.vec({0, 0, 1}))), 1e-15f));
        value = c_.join({c_.add(c_.div(c_.xy(sphere), divisor), c_.num(0.5f)), zero, one});
        break;
    }
    default: throw std::runtime_error("Unsupported D3DTSS_TEXCOORDINDEX generation mode");
    }
    if (key.count) {
        const auto moved = transform(value, block_.add(Slot::texture_matrix, 4, stage), key.count);
        switch (key.count) {
        case 1: value = c_.join({moved, zero, zero, one}); break;
        case 2: value = c_.join({moved, zero, one}); break;
        case 3: value = c_.join({moved, one}); break;
        default: value = moved; break;
        }
    }
    if (key.divisor && key.divisor != 4) value = c_.join({c_.xyz(value), c_.lane(value, key.divisor - 1u)});
    write(texcoord_varying + stage, value);
}

BuiltProgram VertexProgram::fixed_function() {
    const bool distance_fog = needs(fog_varying) && key_.fog != FogMode::none && key_.fog != FogMode::vertex;
    needs_eye_ = key_.lighting || distance_fog || key_.clip_planes || key_.point_scale;
    bool texture_normal = false;
    for (std::uint32_t stage = 0; stage < texture_stages; ++stage) {
        if (!needs(texcoord_varying + stage)) continue;
        const auto generation = key_.texcoords[stage].generation;
        needs_eye_ = needs_eye_ || generation >= 2;
        texture_normal = texture_normal || generation == 1 || generation >= 3;
    }
    needs_normal_ = key_.normal && (key_.lighting || texture_normal);
    position();
    if (!needs_normal_) normal_ = key_.lighting ? c_.num(0, 3) : c_.vec({0, 0, -1});
    if (key_.lighting) {
        lighting();
    } else {
        if (needs(0)) write(0, key_.color0 ? attribute(5) : c_.num(1, 4));
        if (needs(1)) write(1, key_.color1 ? attribute(6) : c_.num(0, 4));
    }
    for (std::uint32_t stage = 0; stage < texture_stages; ++stage) {
        if (needs(texcoord_varying + stage)) texcoord(stage);
    }
    if (needs(fog_varying)) fog();
    for (std::uint32_t location = fog_varying + 1; location < 16; ++location) {
        if (needs(location)) write(location, c_.vec({0, 0, 0, 1}));
    }
    if (motion_) {
        place_ = place_before_ = 14; // Attributes of bytecode alone.
        needs_normal_ = false;
        store_motion(key_.matrices ? blended_position()
                                   : transform(attribute(place_), block_.add(Slot::world_view_projection, 4), 4));
    }
    return assemble();
}

// ---- Pixel programs

// D3DTA_* selectors.
enum Argument : std::uint32_t {
    from_diffuse = 0, from_current = 1, from_texture = 2, from_factor = 3, from_specular = 4, from_temporary = 5,
    from_constant = 6, argument_sources = 7,
};
constexpr std::uint32_t argument_complement = 0x10;
constexpr std::uint32_t argument_alpha = 0x20;

class PixelProgram {
public:
    explicit PixelProgram(const PixelKey& key, std::optional<MotionVaryings> motion = {}, bool covering = false,
                          bool fine = false)
        : key_(key), motion_(motion), covering_(covering), fine_(fine), c_(ProgramStage::pixel), block_(c_, 1) {}

    BuiltProgram bytecode(std::span<const std::uint32_t> words, const ShaderInfo& info);
    BuiltProgram fixed_function();
    BuiltProgram motion_alone();

private:
    void store_motion();
    Val varying(std::uint32_t location);
    ShaderLinks::Sampler sampler(std::uint32_t index, ImageKind kind, std::uint32_t divisor = 0);
    Val combine(std::uint32_t packed, std::uint32_t n);
    Val argument(std::uint32_t packed, std::uint32_t n);
    void finish_color(Val color);
    BuiltProgram assemble();

    const PixelKey& key_;
    std::optional<MotionVaryings> motion_;
    bool covering_{};
    bool fine_{}; // Program::fine
    Code c_;
    Uniforms block_;
    std::uint32_t varyings_{};
    std::uint32_t centroid_{};
    std::uint32_t samplers_{};
    std::array<ImageKind, pixel_samplers> kinds_{};
    std::array<Val, argument_sources> sources_{}; // Of the current stage.
};

Val PixelProgram::varying(std::uint32_t location) {
    if (key_.sprite && location >= texcoord_varying && location < texcoord_varying + texture_stages) {
        const Id point = c_.builtin(spv::Storage::Input, c_.v2, spv::builtin::PointCoord);
        return c_.join({c_.load(point, 2), c_.num(0), c_.num(1)});
    }
    const auto bit = 1u << location;
    const Id variable = c_.input(location);
    if (!(varyings_ & bit)) {
        varyings_ |= bit;
        if (key_.flat && location < 2) c_.b.decorate(variable, spv::deco::Flat);
        else if (centroid_ & bit) c_.b.decorate(variable, spv::deco::Centroid);
    }
    return c_.load(variable, 4);
}

ShaderLinks::Sampler PixelProgram::sampler(std::uint32_t index, ImageKind kind, std::uint32_t divisor) {
    auto& b = c_.b;
    samplers_ |= 1u << index;
    kinds_[index] = kind;
    const Id type = kind == ImageKind::cube ? b.t_sampler_cube() : kind == ImageKind::volume ? b.t_sampler3d()
                                                                                             : b.t_sampler2d();
    return {b.sampler(type, 0, 2 + index), kind, divisor};
}

BuiltProgram PixelProgram::assemble() {
    auto result = finish(c_, block_, ProgramStage::pixel);
    result.program->sampler_mask = samplers_;
    result.program->sampler_kinds = kinds_;
    result.varyings = varyings_;
    return result;
}

// Where the point was less where it is, and a 1. Nothing for a point that was behind the eye or far away.
void PixelProgram::store_motion() {
    const auto now = c_.load(c_.input(motion_->now), 4);
    const auto before = c_.load(c_.input(motion_->before), 4);
    const auto place = [&](Val v) { return c_.div(c_.xy(v), c_.lane(v, 2)); };
    const auto moved = c_.sub(place(before), place(now));
    c_.b.kill_if(c_.compare(op::FOrdLessThanEqual, c_.lane(before, 2), c_.num(1e-6f)));
    c_.b.kill_if(c_.compare(op::FOrdGreaterThan, c_.dot(moved, moved), c_.w(now)));
    c_.store(c_.output(0), c_.join({moved, c_.num(1), c_.num(1)}));
}

BuiltProgram PixelProgram::motion_alone() {
    store_motion();
    return assemble();
}

// Alpha test, fog and gamma, in D3D9 order.
void PixelProgram::finish_color(Val color) {
    Val final_values{};
    if (key_.fog != FogMode::none || key_.alpha_function) final_values = block_.load(block_.add(Slot::output, 1));
    if (key_.alpha_function == 1) {
        c_.b.kill_if(c_.b.c_bool(true));
    } else if (key_.alpha_function) {
        // Compared as eight-bit values, so that equality is exact.
        constexpr std::array<std::uint16_t, 8> failures{0, 0, op::FOrdGreaterThanEqual, op::FUnordNotEqual,
            op::FOrdGreaterThan, op::FOrdLessThanEqual, op::FOrdEqual, op::FOrdLessThan};
        const auto scaled = c_.add(c_.mul(c_.saturate(c_.w(color)), c_.num(255)), c_.num(0.5f));
        c_.b.kill_if(c_.compare(failures[key_.alpha_function], c_.call(glsl::Floor, scaled), c_.w(final_values)));
    }
    if (motion_) {
        if (covering_) c_.b.kill_if(c_.compare(op::FOrdLessThan, c_.w(color), c_.num(0.5f)));
        return store_motion();
    }
    auto rgb = c_.xyz(color);
    if (key_.fog != FogMode::none) {
        Val factor;
        if (key_.fog == FogMode::vertex) {
            factor = c_.lane(varying(fog_varying), 0);
        } else {
            const auto fog = block_.load(block_.add(Slot::fog, 1));
            const auto position = c_.load(c_.builtin(spv::Storage::Input, c_.v4, spv::builtin::FragCoord), 4);
            const auto distance = key_.fog_w ? c_.div(c_.num(1), c_.w(position)) : c_.lane(position, 2);
            factor = fog_factor(c_, key_.fog, distance, fog);
        }
        rgb = c_.mix(c_.xyz(final_values), rgb, c_.saturate(factor));
    }
    if (key_.srgb) {
        const auto linear = c_.saturate(rgb);
        const auto curve = c_.sub(c_.mul(c_.call(glsl::Pow, linear, c_.num(1.0f / 2.4f)), c_.num(1.055f)),
                                  c_.num(0.055f));
        const Id low = c_.compare(op::FOrdLessThanEqual, linear, c_.num(0.0031308f));
        rgb = {c_.b.op(op::Select, c_.v3, {low, c_.mul(linear, c_.num(12.92f)).id, curve.id}), 3};
    }
    c_.store(c_.output(0), c_.join({rgb, c_.w(color)}));
}

BuiltProgram PixelProgram::bytecode(std::span<const std::uint32_t> words, const ShaderInfo& info) {
    ShaderLinks links;
    add_shader_constants(block_, info, links);
    for (std::uint32_t index = 0; index < pixel_samplers; ++index) {
        if (!(info.samplers & (1u << index))) continue;
        if (info.model > 1) {
            links.samplers[index] = sampler(index, info.shapes[index]);
        } else {
            const auto& stage = key_.stages[index];
            links.samplers[index] = sampler(index, static_cast<ImageKind>(stage.shape - 1), stage.divisor);
        }
    }
    for (std::uint32_t stage = 0; stage < texture_stages; ++stage) {
        if (info.bump_stages & (1u << stage)) links.bumps[stage] = block_.add(Slot::bump, 2, stage);
    }
    for (const auto& input : info.inputs) {
        if (input.centroid) centroid_ |= 1u << input.location;
    }
    links.input = [this](std::uint32_t location) { return varying(location); };
    links.fine = fine_;
    ShaderCode shader(c_, words, std::move(links));
    for (const auto& input : info.inputs) {
        auto value = varying(input.location);
        if (info.model < 3 && input.location < 2) value = c_.saturate(value);
        shader.store(input.reg, input.mask, value);
    }
    shader.run();
    auto color = c_.num(0, 4);
    for (const auto& output : info.outputs) {
        const auto value = shader.load(output.reg);
        if (output.role == Role::depth) {
            c_.b.depth_replacing();
            c_.store(c_.builtin(spv::Storage::Output, c_.f, spv::builtin::FragDepth), c_.saturate(c_.lane(value, 0)));
        } else if (output.location == 0) {
            color = value;
        } else if (!motion_) {
            c_.store(c_.output(output.location), value);
        }
    }
    finish_color(color);
    return assemble();
}

// One argument with n components: 1 is the alpha alone.
Val PixelProgram::argument(std::uint32_t packed, std::uint32_t n) {
    const auto whole = sources_[packed & 0xfu];
    auto value = (packed & argument_alpha) ? c_.splat(c_.w(whole), n)
        : n == 1 ? c_.w(whole) : c_.pick(whole, identity_swizzle, n);
    if (packed & argument_complement) value = c_.sub(c_.num(1, n), value);
    return value;
}

// The documented D3DTEXTUREOP formulas.
Val PixelProgram::combine(std::uint32_t packed, std::uint32_t n) {
    const auto operation = packed & 0xffu;
    const auto used = operation_arguments[operation];
    const auto first = (packed >> 8) & 0xffu;
    const auto a = used & 1 ? argument(first, n) : Val{};
    const auto b = used & 2 ? argument((packed >> 16) & 0xffu, n) : Val{};
    const auto c = used & 4 ? argument((packed >> 24) & 0xffu, n) : Val{};
    const auto half = [&] { return c_.num(0.5f, n); };
    const auto one = [&] { return c_.num(1, n); };
    const auto blend = [&](std::uint32_t source) { return c_.mix(b, a, c_.w(sources_[source])); };
    const auto alpha = [&] { return argument(first, 1); };
    switch (operation) {
    case 2: return a;
    case 3: return b;
    case 4: return c_.mul(a, b);
    case 5: return c_.mul(c_.mul(a, b), c_.num(2));
    case 6: return c_.mul(c_.mul(a, b), c_.num(4));
    case 7: return c_.add(a, b);
    case 8: return c_.sub(c_.add(a, b), half());
    case 9: return c_.mul(c_.sub(c_.add(a, b), half()), c_.num(2));
    case 10: return c_.sub(a, b);
    case 11: return c_.add(a, c_.mul(b, c_.sub(one(), a)));
    case 12: return blend(from_diffuse);
    case 13: return blend(from_texture);
    case 14: return blend(from_factor);
    case 15: return c_.add(a, c_.mul(b, c_.sub(c_.num(1), c_.w(sources_[from_texture]))));
    case 16: return blend(from_current);
    case 17: return a; // PREMODULATE: the caller multiplies with the next texture.
    case 18: return c_.add(a, c_.mul(b, alpha()));
    case 19: return c_.add(c_.mul(a, b), alpha());
    case 20: return c_.add(a, c_.mul(b, c_.sub(c_.num(1), alpha())));
    case 21: return c_.add(c_.mul(c_.sub(one(), a), b), alpha());
    case 24: {
        const auto middle = c_.num(0.5f, 3);
        const auto product = c_.dot(c_.sub(argument(first, 3), middle),
                                    c_.sub(argument((packed >> 16) & 0xffu, 3), middle));
        return c_.splat(c_.mul(product, c_.num(4)), n);
    }
    case 25: return c_.add(c_.mul(a, b), c);
    case 26: return c_.mix(b, a, c);
    default: throw std::runtime_error(strf("Unsupported D3DTEXTUREOP %u", operation));
    }
}

BuiltProgram PixelProgram::fixed_function() {
    const auto stages = std::span(key_.stages).first(key_.stage_count);
    const auto reads = [](std::uint32_t packed, std::uint32_t source) {
        const auto operation = packed & 0xffu;
        const auto used = operation_arguments[operation];
        for (std::uint32_t index = 0; index < 3; ++index) {
            if ((used & (1u << index)) && ((packed >> (8 * (index + 1))) & 0xfu) == source) return true;
        }
        return source == from_factor && operation == 14;
    };

    const auto diffuse = varying(0);
    std::array<Val, texture_stages> texels{};
    std::array<std::uint32_t, texture_stages> bumps{};     // Uniform members plus one.
    std::array<std::uint32_t, texture_stages> constants{}; // Likewise.
    const auto add_constant = [&](std::uint32_t index) {
        if (reads(stages[index].color, from_constant) ||
            (stages[index].alpha && reads(stages[index].alpha, from_constant))) {
            constants[index] = 1 + block_.add(Slot::stage_constant, 1, index);
        }
    };
    bool factor = false;
    bool specular = key_.specular != 0;
    for (std::uint32_t index = 0; index < stages.size(); ++index) {
        const auto& stage = stages[index];
        factor = factor || reads(stage.color, from_factor) || (stage.alpha && reads(stage.alpha, from_factor));
        specular = specular || reads(stage.color, from_specular) || (stage.alpha && reads(stage.alpha, from_specular));
        if (!stage.shape) {
            texels[index] = c_.vec({0, 0, 0, 1});
            add_constant(index);
            continue;
        }
        const auto kind = static_cast<ImageKind>(stage.shape - 1);
        const auto image = sampler(index, kind);
        const auto set = varying(texcoord_varying + index);
        const auto width = kind == ImageKind::flat ? 2u : 3u;
        auto coordinates = c_.pick(set, identity_swizzle, width);
        if (stage.divisor) coordinates = c_.div(coordinates, c_.lane(set, stage.divisor - 1u));
        Val scale{};
        if (stage.bump) {
            const auto previous = index - 1;
            if (!bumps[previous]) bumps[previous] = 1 + block_.add(Slot::bump, 2, previous);
            const auto matrix = block_.load(bumps[previous] - 1, 0);
            const auto& texel = texels[previous];
            auto moved = c_.add(c_.mul(c_.xy(matrix), c_.lane(texel, 0)),
                                c_.mul(c_.pick(matrix, 0x0e, 2), c_.lane(texel, 1)));
            if (width == 3) moved = c_.join({moved, c_.num(0)});
            coordinates = c_.add(coordinates, moved);
            if (stage.bump == 2) {
                const auto luminance = block_.load(bumps[previous] - 1, 1);
                scale = c_.saturate(c_.add(c_.mul(c_.lane(texel, 2), c_.lane(luminance, 0)), c_.lane(luminance, 1)));
            }
        }
        const Id type = kind == ImageKind::cube ? c_.b.t_sampler_cube()
            : kind == ImageKind::volume ? c_.b.t_sampler3d() : c_.b.t_sampler2d();
        const Id loaded = c_.b.load(type, image.variable);
        texels[index] = fine_ && kind == ImageKind::flat
            ? c_.sample_fine(loaded, coordinates)
            : Val{c_.b.op(op::ImageSampleImplicitLod, c_.v4, {loaded, coordinates.id}), 4};
        if (scale.id) texels[index] = c_.mul(texels[index], scale);
        add_constant(index);
    }
    sources_[from_diffuse] = sources_[from_current] = diffuse;
    sources_[from_temporary] = c_.num(0, 4);
    if (factor) sources_[from_factor] = block_.load(block_.add(Slot::texture_factor, 1));
    if (specular) sources_[from_specular] = varying(1);

    for (std::uint32_t index = 0; index < stages.size(); ++index) {
        const auto& stage = stages[index];
        sources_[from_texture] = texels[index];
        if (constants[index]) sources_[from_constant] = block_.load(constants[index] - 1);
        const auto operation = stage.color & 0xffu;
        const bool next = index + 1 < stages.size() && stages[index + 1].shape;
        const auto& current = sources_[from_current];
        // DOTPRODUCT3 writes all four components, and bump mapping leaves the color alone.
        const std::uint32_t n = stage.alpha ? 3 : 4;
        auto color = is_bump(operation) ? c_.pick(current, identity_swizzle, n) : combine(stage.color, n);
        if (operation == 17 && next) color = c_.mul(color, c_.pick(texels[index + 1], identity_swizzle, n));
        auto& target = sources_[stage.temporary ? from_temporary : from_current];
        if (!stage.alpha) {
            target = c_.saturate(color);
        } else if ((stage.alpha & 0xffu) == 1) {
            target = c_.join({c_.saturate(color), c_.w(target)});
        } else {
            auto alpha = combine(stage.alpha, 1);
            if ((stage.alpha & 0xffu) == 17 && next) alpha = c_.mul(alpha, c_.w(texels[index + 1]));
            target = c_.saturate(c_.join({color, alpha}));
        }
    }
    auto color = sources_[from_current];
    if (key_.specular) {
        const auto sum = c_.add(c_.xyz(color), c_.xyz(sources_[from_specular]));
        color = c_.join({c_.call(glsl::FMin, sum, c_.num(1)), c_.w(color)});
    }
    finish_color(color);
    return assemble();
}

} // namespace

BuiltProgram build_vertex_program(const VertexKey& key, std::span<const std::uint32_t> bytecode,
                                  const ShaderInfo* info) {
    VertexProgram program(key);
    return info ? program.bytecode(bytecode, *info) : program.fixed_function();
}

BuiltProgram build_pixel_program(const PixelKey& key, std::span<const std::uint32_t> bytecode,
                                 const ShaderInfo* info) {
    PixelProgram program(key);
    return info ? program.bytecode(bytecode, *info) : program.fixed_function();
}

std::shared_ptr<Program> build_fine_pixel_program(const PixelKey& key, std::span<const std::uint32_t> bytecode,
                                                  const ShaderInfo* info) {
    if (info && info->model > 1) return nullptr;
    PixelProgram program(key, {}, false, true);
    return (info ? program.bytecode(bytecode, *info) : program.fixed_function()).program;
}

std::shared_ptr<Program> build_motion_vertex_program(const VertexKey& key, std::span<const std::uint32_t> bytecode,
                                                     const ShaderInfo* info) {
    const auto places = motion_varyings(key.varyings);
    if (!places || key.pretransformed) return nullptr;
    VertexProgram program(key, places);
    return (info ? program.bytecode(bytecode, *info) : program.fixed_function()).program;
}

std::shared_ptr<Program> build_motion_pixel_program(const PixelKey& key, std::span<const std::uint32_t> bytecode,
                                                    const ShaderInfo* info, std::uint32_t varyings, bool covering) {
    const auto places = motion_varyings(varyings);
    if (!places) return nullptr;
    // D3DSIO_TEXKILL. Another word may look like it, and the whole program then runs without need.
    const bool discards = key.alpha_function ||
        std::ranges::any_of(bytecode, [](std::uint32_t word) { return (word & 0xffffu) == 65; });
    PixelProgram program(key, places, covering);
    if (!covering && !discards) return program.motion_alone().program;
    return (info ? program.bytecode(bytecode, *info) : program.fixed_function()).program;
}

} // namespace pirates::d3d9::detail
