#include "d3d9_programs.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>

#include "d3d9_four.hpp"
#include "d3d9_shader.hpp"
#include "load_cost.hpp"
#include "strf.hpp"

namespace pirates::d3d9 {
namespace {

using namespace detail;
using qilin::strf;

// D3DRENDERSTATETYPE
enum RenderState : std::uint32_t {
    rs_shade_mode = 9, rs_alpha_test = 15, rs_alpha_reference = 24, rs_alpha_function = 25, rs_fog = 28,
    rs_specular = 29, rs_fog_color = 34, rs_fog_table_mode = 35, rs_fog_start = 36, rs_fog_end = 37,
    rs_fog_density = 38, rs_range_fog = 48, rs_texture_factor = 60, rs_wrap0 = 128, rs_lighting = 137,
    rs_ambient = 139, rs_fog_vertex_mode = 140, rs_color_vertex = 141, rs_local_viewer = 142,
    rs_normalize_normals = 143, rs_diffuse_source = 145, rs_specular_source = 146, rs_ambient_source = 147,
    rs_emissive_source = 148, rs_vertex_blend = 151, rs_clip_plane_enable = 152, rs_point_size = 154,
    rs_point_size_min = 155, rs_point_sprite = 156, rs_point_scale = 157, rs_point_scale_a = 158,
    rs_point_size_max = 166, rs_indexed_blend = 167, rs_srgb_write = 194,
};
// D3DTEXTURESTAGESTATETYPE
enum StageState : std::uint32_t {
    ts_color_op = 1, ts_color_arg1 = 2, ts_color_arg2 = 3, ts_alpha_op = 4, ts_alpha_arg1 = 5, ts_alpha_arg2 = 6,
    ts_bump_matrix = 7, ts_texcoord_index = 11, ts_bump_scale = 22, ts_bump_offset = 23, ts_transform_flags = 24,
    ts_color_arg0 = 26, ts_alpha_arg0 = 27, ts_result = 28, ts_constant = 32,
};
constexpr std::uint32_t projected_flag = 256;
constexpr std::uint32_t argument_texture = 2;
constexpr std::uint32_t argument_mask = 0xf;
constexpr std::uint8_t usage_color = 10; // D3DDECLUSAGE_COLOR

[[noreturn]] void unsupported(const char* state, std::uint32_t value) {
    throw std::runtime_error(strf("Unsupported %s value %u", state, value));
}
[[noreturn]] void unsupported_stage(const char* state, std::size_t stage, std::uint32_t value) {
    throw std::runtime_error(strf("Unsupported %s value %u in texture stage %zu", state, value, stage));
}

template <typename Key>
struct KeyHash {
    std::size_t operator()(const Key& key) const noexcept {
        static_assert(sizeof(Key) % 4 == 0);
        const auto words = std::bit_cast<std::array<std::uint32_t, sizeof(Key) / 4>>(key);
        std::uint64_t hash = 0xcbf29ce484222325;
        for (const auto word : words) hash = (hash ^ word) * 0x9e3779b97f4a7c15 ^ (hash >> 29);
        return static_cast<std::size_t>(hash ^ (hash >> 32));
    }
};

Vector4 unpack_color(std::uint32_t argb) noexcept {
    constexpr float scale = 1.0f / 255.0f;
    return {static_cast<float>((argb >> 16) & 255) * scale, static_cast<float>((argb >> 8) & 255) * scale,
            static_cast<float>(argb & 255) * scale, static_cast<float>(argb >> 24) * scale};
}

// Row-vector product: a is applied first.
Matrix multiply(const Matrix& a, const Matrix& b) noexcept {
    Matrix result;
    four::multiply(a.data(), b.data(), result.data());
    return result;
}

std::array<float, 3> transform_direction(const std::array<float, 3>& v, const Matrix& m) noexcept {
    return {v[0] * m[0] + v[1] * m[4] + v[2] * m[8], v[0] * m[1] + v[1] * m[5] + v[2] * m[9],
            v[0] * m[2] + v[1] * m[6] + v[2] * m[10]};
}

// Columns become registers, since the programs transform with one dot product per component.
void put_columns(float* out, const Matrix& matrix, std::size_t columns) noexcept {
    for (std::size_t column = 0; column < columns; ++column) {
        for (std::size_t row = 0; row < 4; ++row) out[column * 4 + row] = matrix[row * 4 + column];
    }
}

// Cofactors of the upper 3x3 part, row by row.
std::array<float, 9> cofactors(const Matrix& m) noexcept {
    return {m[5] * m[10] - m[6] * m[9], m[6] * m[8] - m[4] * m[10], m[4] * m[9] - m[5] * m[8],
            m[2] * m[9] - m[1] * m[10], m[0] * m[10] - m[2] * m[8], m[1] * m[8] - m[0] * m[9],
            m[1] * m[6] - m[2] * m[5], m[2] * m[4] - m[0] * m[6], m[0] * m[5] - m[1] * m[4]};
}

// A plane p with dot(v, p) for world positions v becomes one for eye positions: inverse(view) * p.
void put_eye_plane(float* out, const Vector4& plane, const Matrix& view) {
    const auto minors = cofactors(view);
    const float determinant = view[0] * minors[0] + view[1] * minors[1] + view[2] * minors[2];
    if (determinant == 0 || view[3] != 0 || view[7] != 0 || view[11] != 0 || view[15] != 1) {
        throw std::runtime_error("User clip planes need an invertible affine D3DTS_VIEW matrix");
    }
    // Entry (r, c) of the inverse rotation is minors[c * 3 + r] / determinant.
    std::array<float, 3> normal{};
    for (std::size_t row = 0; row < 3; ++row) {
        normal[row] = (minors[row] * plane[0] + minors[3 + row] * plane[1] + minors[6 + row] * plane[2]) / determinant;
    }
    out[0] = normal[0];
    out[1] = normal[1];
    out[2] = normal[2];
    out[3] = plane[3] - (view[12] * normal[0] + view[13] * normal[1] + view[14] * normal[2]);
}

void put_lighting(float* out, const ProgramInputs& inputs) {
    const auto ambient = unpack_color(inputs.render_states[rs_ambient]);
    const auto count = inputs.lights.size();
    std::ranges::copy(ambient, out);
    out[3] = static_cast<float>(count);
    std::ranges::copy(inputs.material.diffuse, out + 4);
    std::ranges::copy(inputs.material.ambient, out + 8);
    std::ranges::copy(inputs.material.specular, out + 12);
    std::ranges::copy(inputs.material.emissive, out + 16);
    out[20] = inputs.material.power;
    out += 24;
    for (const auto& light : inputs.lights) {
        std::copy_n(light.diffuse.data(), 3, out);
        out[3] = static_cast<float>(light.type);
        std::copy_n(light.specular.data(), 3, out + 4);
        out[7] = light.range;
        std::copy_n(light.ambient.data(), 3, out + 8);
        out[11] = light.falloff;
        const auto position = transform_direction(light.position, inputs.view);
        for (std::size_t lane = 0; lane < 3; ++lane) out[12 + lane] = position[lane] + inputs.view[12 + lane];
        out[15] = light.attenuation0;
        const auto direction = transform_direction(light.direction, inputs.view);
        const float length = std::hypot(direction[0], direction[1], direction[2]);
        for (std::size_t lane = 0; lane < 3; ++lane) out[16 + lane] = length > 0 ? direction[lane] / length : 0.0f;
        out[19] = light.attenuation1;
        out[20] = light.attenuation2;
        if (light.type == 2) {
            out[21] = std::cos(light.theta * 0.5f);
            out[22] = std::cos(light.phi * 0.5f);
        }
        out += light_registers * 4;
    }
}

void put_fog(float* out, std::span<const std::uint32_t, 256> states) noexcept {
    const float start = std::bit_cast<float>(states[rs_fog_start]);
    const float end = std::bit_cast<float>(states[rs_fog_end]);
    out[0] = end;
    out[1] = end == start ? 1e30f : 1.0f / (end - start); // Equal limits give a step.
    out[2] = std::bit_cast<float>(states[rs_fog_density]);
}

float point_size(std::span<const std::uint32_t, 256> states) noexcept {
    const float size = std::bit_cast<float>(states[rs_point_size]);
    return std::max(std::min(size, std::bit_cast<float>(states[rs_point_size_max])),
                    std::bit_cast<float>(states[rs_point_size_min]));
}

// The world and the view in one, which several slots want: made for the first of a program.
struct WorldView {
    std::optional<Matrix> made;
    const Matrix& of(const ProgramInputs& inputs) noexcept {
        return made ? *made : made.emplace(multiply(inputs.world[0], inputs.view));
    }
};

void pack_segment(float* out, const Segment& segment, const ProgramInputs& inputs, ProgramStage stage,
                  WorldView& world_view) {
    const auto& states = inputs.render_states;
    const float width = static_cast<float>(std::max(inputs.viewport.width, 1u));
    const float height = static_cast<float>(std::max(inputs.viewport.height, 1u));
    switch (segment.slot) {
    case Slot::viewport:
        // D3D9 pixel centers are integers, so clip space moves by half a pixel.
        out[0] = 1.0f / width;
        out[1] = 1.0f / height;
        out[2] = point_size(states);
        return;
    case Slot::pretransform: {
        const float depth = inputs.viewport.max_z - inputs.viewport.min_z;
        out[0] = 2.0f / width;
        out[1] = 2.0f / height;
        out[2] = depth == 0 ? 0.0f : 1.0f / depth; // The viewport transform maps the depth back.
        out[4] = (0.5f - static_cast<float>(inputs.viewport.x)) * out[0] - 1.0f;
        out[5] = (0.5f - static_cast<float>(inputs.viewport.y)) * out[1] - 1.0f;
        out[6] = -inputs.viewport.min_z * out[2];
        out[7] = point_size(states);
        return;
    }
    case Slot::clip_planes:
    case Slot::eye_planes:
        for (std::uint32_t enabled = states[rs_clip_plane_enable] & 63u; enabled; enabled &= enabled - 1) {
            const auto& plane = inputs.clip_planes[static_cast<std::size_t>(std::countr_zero(enabled))];
            if (segment.slot == Slot::clip_planes) std::ranges::copy(plane, out);
            else put_eye_plane(out, plane, inputs.view);
            out += 4;
        }
        return;
    case Slot::world_view_projection:
        put_columns(out, multiply(world_view.of(inputs), inputs.projection), 4);
        return;
    case Slot::world_view: put_columns(out, world_view.of(inputs), 3); return;
    case Slot::normal: {
        // The inverse transpose. A singular matrix falls back to the matrix itself.
        const auto& matrix = world_view.of(inputs);
        const auto minors = cofactors(matrix);
        const float determinant = matrix[0] * minors[0] + matrix[1] * minors[1] + matrix[2] * minors[2];
        for (std::size_t column = 0; column < 3; ++column) {
            for (std::size_t row = 0; row < 3; ++row) {
                out[column * 4 + row] = determinant == 0 ? matrix[row * 4 + column]
                                                         : minors[row * 3 + column] / determinant;
            }
        }
        return;
    }
    case Slot::world:
        for (std::size_t index = 0; index < segment.count / 3u; ++index)
            put_columns(out + index * 12, inputs.world[index], 3);
        return;
    case Slot::view: put_columns(out, inputs.view, 3); return;
    case Slot::projection: put_columns(out, inputs.projection, 4); return;
    case Slot::point_scale:
        for (std::size_t lane = 0; lane < 3; ++lane) out[lane] = std::bit_cast<float>(states[rs_point_scale_a + lane]);
        out[3] = std::bit_cast<float>(states[rs_point_size]) * height;
        out[4] = std::bit_cast<float>(states[rs_point_size_min]);
        out[5] = std::max(out[4], std::bit_cast<float>(states[rs_point_size_max]));
        out[6] = height;
        return;
    case Slot::fog: put_fog(out, states); return;
    case Slot::lighting: put_lighting(out, inputs); return;
    case Slot::texture_matrix: put_columns(out, inputs.texture_matrices[segment.first], 4); return;
    case Slot::floats:
        std::memcpy(out, stage == ProgramStage::vertex ? inputs.vertex_floats.data() : inputs.pixel_floats.data(),
                    segment.count * sizeof(Vector4));
        return;
    case Slot::ints:
        std::memcpy(out, stage == ProgramStage::vertex ? inputs.vertex_ints.data() : inputs.pixel_ints.data(),
                    segment.count * sizeof(Vector4));
        return;
    case Slot::bools:
        out[0] = std::bit_cast<float>(stage == ProgramStage::vertex ? inputs.vertex_bools : inputs.pixel_bools);
        return;
    case Slot::output: {
        const auto color = unpack_color(states[rs_fog_color]);
        std::copy_n(color.data(), 3, out);
        out[3] = static_cast<float>(states[rs_alpha_reference] & 0xffu);
        return;
    }
    case Slot::texture_factor: std::ranges::copy(unpack_color(states[rs_texture_factor]), out); return;
    case Slot::stage_constant:
        std::ranges::copy(unpack_color(inputs.stage_states[segment.first][ts_constant]), out);
        return;
    case Slot::motion_scale: return; // Of motion programs, which are packed elsewhere.
    case Slot::bump: {
        const auto& stage_states = inputs.stage_states[segment.first];
        for (std::size_t lane = 0; lane < 4; ++lane)
            out[lane] = std::bit_cast<float>(stage_states[ts_bump_matrix + lane]);
        out[4] = std::bit_cast<float>(stage_states[ts_bump_scale]);
        out[5] = std::bit_cast<float>(stage_states[ts_bump_offset]);
        return;
    }
    }
}

void pack(const BuiltProgram& built, const ProgramInputs& inputs, std::vector<std::byte>& bytes) {
    bytes.assign(built.program->constant_bytes, std::byte{});
    WorldView world_view;
    for (const auto& segment : built.segments) {
        pack_segment(reinterpret_cast<float*>(bytes.data() + segment.offset), segment, inputs, built.program->stage,
                     world_view);
    }
}

struct Shader : std::enable_shared_from_this<Shader> {
    std::uint32_t id{};
    std::vector<std::uint32_t> words;
    ShaderInfo info;
    // The usages that the shader reads from the two shared locations, or no_usage.
    std::uint8_t weight_usage{no_usage};
    std::uint8_t point_size_usage{no_usage};

    static constexpr std::uint8_t no_usage = 0xff;
};

// The stable name of a program: a hash of its recipe.
template <typename Key>
std::uint64_t identity_of(ProgramStage stage, Key key, std::span<const std::uint32_t> bytecode) noexcept {
    key.shader = bytecode.empty() ? 0 : 1;
    std::uint64_t hash = 0x9e3779b97f4a7c15 ^ static_cast<std::uint64_t>(stage);
    const auto add = [&](std::uint32_t word) {
        hash = (hash ^ word) * 0x9fb21c651e98df25;
        hash ^= hash >> 32;
    };
    for (const auto word : std::bit_cast<std::array<std::uint32_t, sizeof(Key) / 4>>(key)) add(word);
    for (const auto word : bytecode) add(word);
    return hash;
}

// Program::motion's identity from the program's, and back.
constexpr std::uint64_t motion_mark = 0x6d6f74696f6e0001; // For a vertex program.
constexpr std::uint64_t cover_mark = 0x6d6f74696f6e0002;  // For a covering pixel program,
constexpr std::uint64_t solid_mark = 0x6d6f74696f6e0003;  // and another.
constexpr std::uint64_t fine_mark = 0x66696e6500000001;   // And Program::fine's.

// Makes the motion programs of one program, each once. They keep the bytecode, and not the builder.
template <typename Key>
struct MotionPrograms {
    Key key;
    std::shared_ptr<const Shader> shader;
    std::uint64_t identity{};
    std::uint32_t varyings{};
    std::array<std::optional<ProgramRef>, 2> made;

    ProgramRef get(bool covering) {
        auto& result = made[covering ? 1 : 0];
        if (result) return *result;
        const auto bytecode = shader ? std::span<const std::uint32_t>(shader->words) : std::span<const std::uint32_t>{};
        const auto* const info = shader ? &shader->info : nullptr;
        std::shared_ptr<Program> program;
        if constexpr (std::is_same_v<Key, VertexKey>) {
            program = build_motion_vertex_program(key, bytecode, info);
            if (program) program->identity = identity ^ motion_mark;
        } else {
            program = build_motion_pixel_program(key, bytecode, info, varyings, covering);
            if (program) program->identity = identity ^ (covering ? cover_mark : solid_mark);
        }
        result = std::move(program);
        return *result;
    }

    // Program::fine. What it has of the program's own beside the code is the same.
    std::optional<ProgramRef> finer;
    ProgramRef get_fine(const std::function<ProgramRef(bool)>& motion) {
        if constexpr (std::is_same_v<Key, PixelKey>) {
            if (finer) return *finer;
            auto program = build_fine_pixel_program(key, shader ? std::span<const std::uint32_t>(shader->words) : std::span<const std::uint32_t>{},
                                                    shader ? &shader->info : nullptr);
            if (program) program->identity = identity ^ fine_mark, program->motion = motion;
            finer = std::move(program);
            return *finer;
        } else {
            static_cast<void>(motion);
            return nullptr;
        }
    }
};

// Saved recipes: this header, then for each program its stage, the number of bytecode words, the key and the words.
// In the byte order of this computer; the file never leaves it.
#include "d3d9_known_programs.inc"

struct SavedHeader {
    std::uint32_t mark{0x53395144}; // "DQ9S"
    std::uint32_t version{1};
    std::uint32_t vertex_key{sizeof(VertexKey)};
    std::uint32_t pixel_key{sizeof(PixelKey)};
    std::uint32_t words{}; // After the header.
    std::uint32_t count{};
    std::uint64_t hash{};
};
std::uint64_t saved_hash(std::span<const std::byte> bytes) noexcept {
    std::uint64_t hash = 0xcbf29ce484222325;
    for (std::size_t at = 0; at + 4 <= bytes.size(); at += 4) {
        std::uint32_t word = 0;
        std::memcpy(&word, bytes.data() + at, 4);
        hash = (hash ^ word) * 0x9e3779b97f4a7c15;
        hash ^= hash >> 29;
    }
    return hash;
}

std::uint32_t argument(const std::array<std::uint32_t, 33>& states, std::uint32_t state, std::size_t stage) {
    const auto value = states[state];
    if ((value & ~0x3fu) != 0 || (value & argument_mask) > 6)
        unsupported_stage("D3DTSS texture argument", stage, value);
    return value;
}

std::uint32_t pack_combiner(const std::array<std::uint32_t, 33>& states, std::uint32_t operation, bool alpha,
                            std::size_t stage) {
    const auto used = operation_arguments[operation];
    std::uint32_t result = operation;
    if (used & 1) result |= argument(states, alpha ? ts_alpha_arg1 : ts_color_arg1, stage) << 8;
    if (used & 2) result |= argument(states, alpha ? ts_alpha_arg2 : ts_color_arg2, stage) << 16;
    if (used & 4) result |= argument(states, alpha ? ts_alpha_arg0 : ts_color_arg0, stage) << 24;
    return result;
}

bool reads_texture(std::uint32_t combiner) noexcept {
    const auto operation = combiner & 0xffu;
    if (operation == 13 || operation == 15 || is_bump(operation)) return true;
    const auto used = operation_arguments[operation];
    for (std::uint32_t index = 0; index < 3; ++index) {
        if ((used & (1u << index)) && ((combiner >> (8 * (index + 1))) & argument_mask) == argument_texture)
            return true;
    }
    return false;
}

// The projection divisor of a stage as a one-based component, or zero.
std::uint8_t projection_divisor(const std::array<std::uint32_t, 33>& states, std::size_t stage,
                                std::uint32_t fallback) {
    const auto flags = states[ts_transform_flags];
    if ((flags & ~projected_flag) > 4) unsupported_stage("D3DTSS_TEXTURETRANSFORMFLAGS", stage, flags);
    if (!(flags & projected_flag)) return 0;
    const auto count = flags & 0xffu;
    return static_cast<std::uint8_t>(count > 1 ? count : fallback);
}

} // namespace

class ProgramBuilder::Impl {
public:
    void build(const ProgramInputs& inputs, ProgramPair& result);
    void update_constants(const ProgramInputs& inputs, bool vertex_only, ProgramPair& result) const;
    const Shader& translate(ProgramStage stage, std::span<const std::uint32_t> bytecode);
    std::vector<std::byte> save() const;
    std::size_t load(std::span<const std::byte> saved);
    std::size_t load_known();
    ProgramRef find(std::uint64_t identity) const {
        if (const auto entry = by_identity_.find(identity); entry != by_identity_.end()) return entry->second;
        for (const auto mark : {motion_mark, cover_mark, solid_mark}) {
            const auto entry = by_identity_.find(identity ^ mark);
            if (entry != by_identity_.end() &&
                (entry->second->stage == ProgramStage::vertex) == (mark == motion_mark))
                return entry->second->motion(mark == cover_mark);
        }
        if (const auto entry = by_identity_.find(identity ^ fine_mark);
            entry != by_identity_.end() && entry->second->stage == ProgramStage::pixel)
            return entry->second->fine();
        return nullptr;
    }

private:
    const Shader* find_shader(ProgramStage stage, const std::shared_ptr<const std::vector<std::uint32_t>>& bytecode);
    PixelKey pixel_key(const ProgramInputs& inputs, const Shader* pixel, bool fixed_vertex) const;
    VertexKey vertex_key(const ProgramInputs& inputs, const Shader* vertex, std::uint32_t varyings, FogMode fog) const;
    void texcoord_keys(const ProgramInputs& inputs, std::uint32_t attributes, VertexKey& key) const;
    const BuiltProgram& vertex_program(const VertexKey& key, const Shader* shader);
    const BuiltProgram& pixel_program(const PixelKey& key, const Shader* shader);

    template <typename Key, typename Make>
    const BuiltProgram& cached(std::unordered_map<Key, BuiltProgram, KeyHash<Key>>& cache, const Key& key,
                               const Shader* shader, const char* name, Make make) {
        if (const auto entry = cache.find(key); entry != cache.end()) return entry->second;
        const qilin::load_cost::Timed timed(qilin::load_cost::Part::program);
        const auto bytecode = shader ? std::span<const std::uint32_t>(shader->words) : std::span<const std::uint32_t>{};
        try {
            BuiltProgram built = make(key, bytecode, shader ? &shader->info : nullptr);
            built.program->identity = identity_of(built.program->stage, key, bytecode);
            auto motion = std::make_shared<MotionPrograms<Key>>();
            motion->key = key;
            motion->shader = shader ? shader->shared_from_this() : nullptr;
            motion->identity = built.program->identity;
            motion->varyings = built.varyings;
            built.program->motion = [motion](bool covering) { return motion->get(covering); };
            if constexpr (std::is_same_v<Key, PixelKey>)
                built.program->fine = [motion] {
                    return motion->get_fine([of = std::weak_ptr(motion)](bool covering) {
                        const auto kept = of.lock();
                        return kept ? kept->get(covering) : nullptr;
                    });
                };
            by_identity_.emplace(built.program->identity, built.program);
            return cache.emplace(key, std::move(built)).first->second;
        } catch (const std::logic_error& error) {
            throw std::runtime_error(strf("D3D9 %s program: %s", name, error.what()));
        }
    }

    struct Alias {
        std::weak_ptr<const std::vector<std::uint32_t>> bytecode;
        const Shader* shader{};
    };
    std::unordered_map<const void*, Alias> aliases_; // Skips hashing bytecode that was seen before.
    std::unordered_multimap<std::uint64_t, std::shared_ptr<Shader>> shaders_;
    std::vector<const Shader*> numbered_; // By id, from one.
    std::unordered_map<VertexKey, BuiltProgram, KeyHash<VertexKey>> vertex_programs_;
    std::unordered_map<PixelKey, BuiltProgram, KeyHash<PixelKey>> pixel_programs_;
    std::unordered_map<std::uint64_t, ProgramRef> by_identity_;
    const BuiltProgram* last_vertex_{}; // Of the last build.
    const BuiltProgram* last_pixel_{};
};

const BuiltProgram& ProgramBuilder::Impl::vertex_program(const VertexKey& key, const Shader* shader) {
    return cached(vertex_programs_, key, shader, "vertex", build_vertex_program);
}
const BuiltProgram& ProgramBuilder::Impl::pixel_program(const PixelKey& key, const Shader* shader) {
    return cached(pixel_programs_, key, shader, "pixel", build_pixel_program);
}

const Shader& ProgramBuilder::Impl::translate(ProgramStage stage, std::span<const std::uint32_t> bytecode) {
    std::uint64_t hash = 0xcbf29ce484222325;
    for (const auto word : bytecode) hash = (hash ^ word) * 0x100000001b3;
    const auto [first, last] = shaders_.equal_range(hash);
    for (auto entry = first; entry != last; ++entry) {
        if (std::ranges::equal(entry->second->words, bytecode)) {
            if (entry->second->info.stage != stage) throw std::runtime_error("D3D9 bytecode is for the other stage");
            return *entry->second;
        }
    }
    auto shader = std::make_shared<Shader>();
    try {
        shader->info = inspect_shader(bytecode);
    } catch (const std::logic_error& error) {
        throw std::runtime_error(strf("Unsupported D3D9 %s shader: %s",
                                      stage == ProgramStage::vertex ? "vertex" : "pixel", error.what()));
    }
    if (shader->info.stage != stage) throw std::runtime_error("D3D9 bytecode is for the other stage");
    if (stage == ProgramStage::vertex) {
        std::uint32_t locations = 0;
        for (const auto& input : shader->info.inputs) {
            const auto location = attribute_location(input.usage, input.index);
            if (!location || (locations & (1u << *location))) {
                throw std::runtime_error(strf("Unsupported vertex shader input: usage %u, index %u", input.usage,
                                              input.index));
            }
            locations |= 1u << *location;
            if (*location == weight_location) shader->weight_usage = static_cast<std::uint8_t>(input.usage);
            if (*location == point_size_location) shader->point_size_usage = static_cast<std::uint8_t>(input.usage);
        }
    }
    shader->words.assign(bytecode.begin(), bytecode.end());
    shader->id = static_cast<std::uint32_t>(numbered_.size() + 1);
    const auto& kept = *shaders_.emplace(hash, std::move(shader))->second;
    numbered_.push_back(&kept);
    return kept;
}

const Shader* ProgramBuilder::Impl::find_shader(ProgramStage stage,
                                                const std::shared_ptr<const std::vector<std::uint32_t>>& bytecode) {
    if (!bytecode) return nullptr;
    // A live weak reference proves that the address still names the same object.
    if (const auto entry = aliases_.find(bytecode.get());
        entry != aliases_.end() && !entry->second.bytecode.expired() && entry->second.shader->info.stage == stage) {
        return entry->second.shader;
    }
    const auto& shader = translate(stage, *bytecode);
    if (aliases_.size() >= 1024)
        std::erase_if(aliases_, [](const auto& entry) { return entry.second.bytecode.expired(); });
    aliases_.insert_or_assign(bytecode.get(), Alias{bytecode, &shader});
    return &shader;
}

PixelKey ProgramBuilder::Impl::pixel_key(const ProgramInputs& inputs, const Shader* pixel, bool fixed_vertex) const {
    const auto& states = inputs.render_states;
    PixelKey key;
    if (states[rs_alpha_test]) {
        const auto function = states[rs_alpha_function];
        if (function < 1 || function > 8) unsupported("D3DRS_ALPHAFUNC", function);
        key.alpha_function = function == 8 ? std::uint8_t{} : static_cast<std::uint8_t>(function);
    }
    if (states[rs_shade_mode] < 1 || states[rs_shade_mode] > 3) unsupported("D3DRS_SHADEMODE", states[rs_shade_mode]);
    key.flat = states[rs_shade_mode] == 1;
    key.srgb = states[rs_srgb_write] != 0;
    if (states[rs_point_sprite]) {
        if (inputs.primitive == 0) throw std::runtime_error("D3DRS_POINTSPRITEENABLE needs ProgramInputs::primitive");
        key.sprite = inputs.primitive == 1;
    }
    // Shader model 3 replaces the fog stage.
    if (states[rs_fog] && !(pixel && pixel->info.model >= 3)) {
        const auto mode = states[rs_fog_table_mode];
        if (mode > 3) unsupported("D3DRS_FOGTABLEMODE", mode);
        key.fog = mode ? static_cast<FogMode>(mode) : FogMode::vertex;
        const auto& projection = inputs.projection;
        key.fog_w = mode && (projection[3] != 0 || projection[7] != 0 || projection[11] != 0 || projection[15] != 1);
    }

    const auto divisor = [&](std::size_t stage, ImageKind kind) {
        // Fixed-function vertices already moved the divisor to w. Cube directions need no division.
        const auto value = projection_divisor(inputs.stage_states[stage], stage, 4);
        return kind == ImageKind::cube || !value ? std::uint8_t{} : fixed_vertex ? std::uint8_t{4} : value;
    };
    if (pixel) {
        key.shader = pixel->id;
        if (pixel->info.model == 1) {
            for (std::size_t stage = 0; stage < texture_stages; ++stage) {
                if (!(pixel->info.samplers & (1u << stage))) continue;
                const auto kind = inputs.textures[stage] ? inputs.textures[stage]->description().kind : ImageKind::flat;
                key.stages[stage].shape = static_cast<std::uint8_t>(1 + static_cast<unsigned>(kind));
                // ps_1_4 divides through its own source modifiers.
                if (pixel->info.minor < 4) key.stages[stage].divisor = divisor(stage, kind);
            }
        }
        return key;
    }

    key.specular = states[rs_specular] != 0;
    std::uint8_t perturbed = 0;
    bool premodulated = false;
    for (std::size_t stage = 0; stage < texture_stages; ++stage) {
        const auto& registers = inputs.stage_states[stage];
        const auto operation = registers[ts_color_op];
        if (operation == 1) break;
        if (operation >= operation_arguments.size() || operation_arguments[operation] == 0xff) {
            unsupported_stage("D3DTSS_COLOROP", stage, operation);
        }
        auto& result = key.stages[stage];
        result.color = pack_combiner(registers, operation, false, stage);
        const bool texture = inputs.textures[stage] != nullptr;
        // A color argument without its texture ends the cascade.
        if (!texture && reads_texture(result.color)) {
            result = {};
            break;
        }
        if (operation != 24) { // DOTPRODUCT3 also writes alpha.
            const auto alpha = registers[ts_alpha_op];
            if (alpha >= operation_arguments.size() || operation_arguments[alpha] == 0xff ||
                (alpha >= 18 && alpha <= 23)) {
                unsupported_stage("D3DTSS_ALPHAOP", stage, alpha);
            }
            result.alpha = pack_combiner(registers, alpha, true, stage);
        }
        if (registers[ts_result] != 1 && registers[ts_result] != 5) {
            unsupported_stage("D3DTSS_RESULTARG", stage, registers[ts_result]);
        }
        result.temporary = registers[ts_result] == 5;
        const bool sampled = reads_texture(result.color) || (result.alpha && reads_texture(result.alpha));
        if (texture && (sampled || premodulated)) {
            const auto kind = inputs.textures[stage]->description().kind;
            result.shape = static_cast<std::uint8_t>(1 + static_cast<unsigned>(kind));
            result.divisor = divisor(stage, kind);
            result.bump = perturbed;
        }
        perturbed = operation == 22 ? std::uint8_t{1} : operation == 23 ? std::uint8_t{2} : std::uint8_t{};
        premodulated = operation == 17 || (result.alpha & 0xffu) == 17;
        key.stage_count = static_cast<std::uint8_t>(stage + 1);
    }
    return key;
}

void ProgramBuilder::Impl::texcoord_keys(const ProgramInputs& inputs, std::uint32_t attributes, VertexKey& key) const {
    for (std::size_t stage = 0; stage < texture_stages; ++stage) {
        if (!(key.varyings & (1u << (texcoord_varying + stage)))) continue;
        const auto& registers = inputs.stage_states[stage];
        auto& result = key.texcoords[stage];
        const auto index = registers[ts_texcoord_index];
        const auto generation = inputs.pretransformed ? 0u : index >> 16;
        if (generation > 4 || (index & 0xffffu) >= texture_stages) {
            unsupported_stage("D3DTSS_TEXCOORDINDEX", stage, index);
        }
        result.generation = static_cast<std::uint8_t>(generation);
        if (generation == 0) {
            result.source = static_cast<std::uint8_t>(index & 7u);
            if (attributes & (1u << (7u + result.source))) {
                result.size = static_cast<std::uint8_t>(((inputs.texcoord_sizes >> (2u * result.source)) & 3u) + 1u);
            }
        }
        const auto size = generation ? 3u : std::max<std::uint32_t>(result.size, 1u);
        result.divisor = projection_divisor(registers, stage, size);
        if (!inputs.pretransformed) result.count = static_cast<std::uint8_t>(registers[ts_transform_flags] & 0xffu);
        if (result.size == 0 && generation == 0) result = {.source = 0};
    }
}

VertexKey ProgramBuilder::Impl::vertex_key(const ProgramInputs& inputs, const Shader* vertex, std::uint32_t varyings,
                                           FogMode fog) const {
    const auto& states = inputs.render_states;
    VertexKey key;
    key.varyings = varyings;
    for (std::uint32_t stage = 0; stage < texture_stages; ++stage) {
        if ((varyings & (1u << (texcoord_varying + stage))) && states[rs_wrap0 + stage]) {
            throw std::runtime_error(strf("Unsupported D3DRS_WRAP%u value %u", stage, states[rs_wrap0 + stage]));
        }
    }
    if (!inputs.pretransformed)
        key.clip_planes = static_cast<std::uint8_t>(std::popcount(states[rs_clip_plane_enable] & 63u));
    if (vertex) {
        key.shader = vertex->id;
        // An element of the other usage at a shared location does not reach the shader. Usage zero is unknown.
        const auto absent = [&](std::uint32_t location, std::uint8_t usage) {
            if (usage == Shader::no_usage) return false;
            bool other = false;
            for (const auto& element : inputs.elements) {
                if (element.location != location) continue;
                if (element.usage == usage || element.usage == 0) return false;
                other = true;
            }
            return other;
        };
        key.absent = static_cast<std::uint8_t>((absent(weight_location, vertex->weight_usage) ? 1 : 0) |
                                               (absent(point_size_location, vertex->point_size_usage) ? 2 : 0));
        return key;
    }

    std::uint32_t attributes = 0;
    bool packed_indices = false;
    for (const auto& element : inputs.elements) {
        if (element.location >= 16 || (element.location == weight_location && element.usage == usage_color)) continue;
        attributes |= 1u << element.location;
        // Only points have a size. Zero is an unknown primitive.
        if (element.location == point_size_location && element.usage == usage_point_size && inputs.primitive <= 1)
            key.vertex_point_size = 1;
        if (element.location == 2) packed_indices = element.type == 4;
    }
    if (!(attributes & 1u)) throw std::runtime_error("A fixed-function vertex declaration has no position");
    const auto has = [&](unsigned location) { return (attributes & (1u << location)) != 0; };
    const bool color = (varyings & 3u) != 0;
    key.pretransformed = inputs.pretransformed;
    texcoord_keys(inputs, attributes, key);

    if (fog == FogMode::vertex) {
        const auto mode = inputs.pretransformed ? 0u : states[rs_fog_vertex_mode];
        if (mode > 3) unsupported("D3DRS_FOGVERTEXMODE", mode);
        // Without a fog mode the specular alpha is the factor.
        key.fog = mode ? static_cast<FogMode>(mode) : has(6) ? FogMode::vertex : FogMode::none;
        key.range_fog = mode && states[rs_range_fog];
    }
    if (inputs.pretransformed) {
        key.color0 = (varyings & 1u) && has(5);
        key.color1 = (varyings & 2u) && has(6);
        return key;
    }

    bool texture_normal = false;
    for (const auto& texcoord : key.texcoords) {
        texture_normal = texture_normal || texcoord.generation == 1 || texcoord.generation >= 3;
    }
    key.lighting = color && states[rs_lighting];
    if (key.lighting) {
        if (inputs.lights.size() > 8) throw std::runtime_error("More than eight lights are enabled");
        for (const auto& light : inputs.lights) {
            if (light.type < 1 || light.type > 3) unsupported("D3DLIGHTTYPE", light.type);
        }
        key.specular = (varyings & 2u) && states[rs_specular];
        key.local_viewer = key.specular && states[rs_local_viewer];
        constexpr std::array registers{rs_diffuse_source, rs_ambient_source, rs_specular_source, rs_emissive_source};
        for (std::size_t index = 0; index < registers.size(); ++index) {
            const auto source = states[rs_color_vertex] ? states[registers[index]] : 0u;
            if (source > 2) unsupported("D3DMATERIALCOLORSOURCE", source);
            // A missing vertex color falls back to the material.
            key.sources[index] = source && has(4 + source) ? static_cast<std::uint8_t>(source) : std::uint8_t{};
        }
        if (!key.specular) key.sources[2] = 0;
    } else {
        key.color0 = (varyings & 1u) && has(5);
        key.color1 = (varyings & 2u) && has(6);
    }
    key.normal = (key.lighting || texture_normal) && has(3);
    key.normalize = key.normal && states[rs_normalize_normals];
    key.point_scale = states[rs_point_scale] && inputs.primitive <= 1;

    if (const auto blend = states[rs_vertex_blend]) {
        if (blend > 3 && blend != 256) unsupported("D3DRS_VERTEXBLEND", blend);
        key.indexed = states[rs_indexed_blend] != 0;
        key.matrices = static_cast<std::uint8_t>(blend == 256 ? (key.indexed ? 1 : 0) : blend + 1);
        if (key.indexed && !has(2)) throw std::runtime_error("Indexed vertex blending without BLENDINDICES");
        if (key.matrices > 1 && !has(1)) throw std::runtime_error("Vertex blending without BLENDWEIGHT");
        key.packed_indices = key.indexed && packed_indices;
    }
    return key;
}

void ProgramBuilder::Impl::build(const ProgramInputs& inputs, ProgramPair& result) {
    last_vertex_ = last_pixel_ = nullptr;
    // A pretransformed declaration bypasses the vertex shader.
    const auto* vertex = inputs.pretransformed ? nullptr : find_shader(ProgramStage::vertex, inputs.vertex_shader);
    const auto* pixel = find_shader(ProgramStage::pixel, inputs.pixel_shader);
    const auto fragment_key = pixel_key(inputs, pixel, !vertex);
    const auto& fragment = pixel_program(fragment_key, pixel);
    const auto& geometry =
        vertex_program(vertex_key(inputs, vertex, fragment.varyings, fragment_key.fog), vertex);
    std::uint32_t seen = 0;
    for (const auto& element : inputs.elements) {
        const auto bit = element.location < 16 ? 1u << element.location : 0u;
        if (seen & bit & geometry.program->attribute_mask) {
            throw std::runtime_error(strf("Two vertex elements share attribute location %u", unsigned{element.location}));
        }
        seen |= bit;
    }
    pack(geometry, inputs, result.vertex_constants);
    pack(fragment, inputs, result.pixel_constants);
    result.vertex = geometry.program;
    result.pixel = fragment.program;
    last_vertex_ = &geometry;
    last_pixel_ = &fragment;
}

void ProgramBuilder::Impl::update_constants(const ProgramInputs& inputs, bool vertex_only, ProgramPair& result) const {
    if (!last_vertex_ || result.vertex != last_vertex_->program || result.pixel != last_pixel_->program) {
        throw std::logic_error("No programs were built to update");
    }
    pack(*last_vertex_, inputs, result.vertex_constants);
    if (!vertex_only) pack(*last_pixel_, inputs, result.pixel_constants);
}

std::vector<std::byte> ProgramBuilder::Impl::save() const {
    std::vector<std::uint32_t> words;
    SavedHeader header;
    const auto add = [&](ProgramStage stage, auto key) {
        const auto* shader = key.shader ? numbered_[key.shader - 1] : nullptr;
        key.shader = shader ? 1 : 0;
        words.push_back(static_cast<std::uint32_t>(stage));
        words.push_back(shader ? static_cast<std::uint32_t>(shader->words.size()) : 0u);
        const auto key_words = std::bit_cast<std::array<std::uint32_t, sizeof(key) / 4>>(key);
        words.insert(words.end(), key_words.begin(), key_words.end());
        if (shader) words.insert(words.end(), shader->words.begin(), shader->words.end());
        ++header.count;
    };
    for (const auto& entry : pixel_programs_) add(ProgramStage::pixel, entry.first);
    for (const auto& entry : vertex_programs_) add(ProgramStage::vertex, entry.first);
    header.words = static_cast<std::uint32_t>(words.size());
    header.hash = saved_hash(std::as_bytes(std::span(words)));
    std::vector<std::byte> result(sizeof(header) + words.size() * 4);
    std::memcpy(result.data(), &header, sizeof(header));
    if (!words.empty()) std::memcpy(result.data() + sizeof(header), words.data(), words.size() * 4);
    return result;
}

std::size_t ProgramBuilder::Impl::load(std::span<const std::byte> saved) {
    const auto known = detail::recipes(saved);
    if (!known) return 0;
    std::size_t prepared = 0;
    for (const auto& recipe : *known) {
        try {
            const auto* shader = recipe.bytecode.empty() ? nullptr : &translate(recipe.stage, recipe.bytecode);
            if (recipe.stage == ProgramStage::vertex) {
                auto key = recipe.vertex;
                key.shader = shader ? shader->id : 0;
                static_cast<void>(vertex_program(key, shader));
            } else {
                auto key = recipe.pixel;
                key.shader = shader ? shader->id : 0;
                static_cast<void>(pixel_program(key, shader));
            }
            ++prepared;
        } catch (const std::runtime_error&) {
            // The draw that needs the program will name what is unsupported.
        }
    }
    return prepared;
}

std::size_t ProgramBuilder::Impl::load_known() {
    const std::span<const std::uint32_t> words(known_programs);
    SavedHeader header;
    if (header.version != known_programs_version || header.vertex_key != known_vertex_key ||
        header.pixel_key != known_pixel_key) {
        return 0;
    }
    header.words = static_cast<std::uint32_t>(words.size());
    header.count = known_program_count;
    header.hash = saved_hash(std::as_bytes(words));
    std::vector<std::byte> bytes(sizeof(header) + words.size_bytes());
    std::memcpy(bytes.data(), &header, sizeof(header));
    std::memcpy(bytes.data() + sizeof(header), words.data(), words.size_bytes());
    return load(bytes);
}

std::span<const std::uint32_t> known_pipeline_words() { return known_pipelines; }

std::optional<std::vector<Recipe>> detail::recipes(std::span<const std::byte> saved) {
    SavedHeader header;
    const SavedHeader expected;
    if (saved.size() < sizeof(header)) return std::nullopt;
    std::memcpy(&header, saved.data(), sizeof(header));
    const auto body = saved.subspan(sizeof(header));
    if (header.mark != expected.mark || header.version != expected.version ||
        header.vertex_key != expected.vertex_key || header.pixel_key != expected.pixel_key ||
        body.size() != std::size_t{header.words} * 4 || header.hash != saved_hash(body)) {
        return std::nullopt;
    }
    std::vector<std::uint32_t> words(header.words);
    if (!words.empty()) std::memcpy(words.data(), body.data(), body.size());
    std::vector<Recipe> result;
    std::size_t at = 0;
    for (std::uint32_t index = 0; index < header.count; ++index) {
        if (words.size() - at < 2) return std::nullopt;
        Recipe recipe;
        if (words[at] > 1) return std::nullopt;
        recipe.stage = static_cast<ProgramStage>(words[at]);
        const std::size_t length = words[at + 1];
        at += 2;
        const auto key_words = (recipe.stage == ProgramStage::vertex ? sizeof(VertexKey) : sizeof(PixelKey)) / 4;
        if (words.size() - at < key_words || words.size() - at - key_words < length) return std::nullopt;
        if (recipe.stage == ProgramStage::vertex) std::memcpy(static_cast<void*>(&recipe.vertex), words.data() + at, sizeof(VertexKey));
        else std::memcpy(static_cast<void*>(&recipe.pixel), words.data() + at, sizeof(PixelKey));
        at += key_words;
        recipe.bytecode.assign(words.begin() + static_cast<std::ptrdiff_t>(at),
                               words.begin() + static_cast<std::ptrdiff_t>(at + length));
        at += length;
        recipe.identity = recipe.stage == ProgramStage::vertex
            ? identity_of(recipe.stage, recipe.vertex, recipe.bytecode)
            : identity_of(recipe.stage, recipe.pixel, recipe.bytecode);
        result.push_back(std::move(recipe));
    }
    return result;
}

ProgramBuilder::ProgramBuilder() : impl_(std::make_unique<Impl>()) {}
ProgramBuilder::~ProgramBuilder() = default;

void ProgramBuilder::build(const ProgramInputs& inputs, ProgramPair& result) { impl_->build(inputs, result); }
void ProgramBuilder::update_constants(const ProgramInputs& inputs, bool vertex_only, ProgramPair& result) {
    impl_->update_constants(inputs, vertex_only, result);
}
std::vector<std::byte> ProgramBuilder::save() const { return impl_->save(); }
std::size_t ProgramBuilder::load(std::span<const std::byte> saved) { return impl_->load(saved); }
std::size_t ProgramBuilder::load_known() { return impl_->load_known(); }
ProgramRef ProgramBuilder::find(std::uint64_t identity) const { return impl_->find(identity); }

bool ProgramBuilder::accepts_shader(ProgramStage stage, std::span<const std::uint32_t> bytecode) const {
    try {
        static_cast<void>(impl_->translate(stage, bytecode));
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

} // namespace pirates::d3d9
