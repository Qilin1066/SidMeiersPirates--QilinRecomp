#include "fixed_function_shader.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <list>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace pirates::shader {
namespace {

constexpr std::size_t stage_limit = 8;

class FixedFunctionCache {
public:
    FixedFunctionSpirv get(ShaderSource source) {
        {
            const std::lock_guard lock(mutex_);
            if (const auto cached = lookup(source.glsl)) {
                return cached;
            }
        }

        // Keep compiler work outside the lock, then use any entry published in the meantime.
        const auto words = std::make_shared<const std::vector<std::uint32_t>>(compile_spirv(source));
        const std::lock_guard lock(mutex_);
        if (const auto cached = lookup(source.glsl)) {
            return cached;
        }
        entries_.push_front({std::move(source.glsl), words});
        if (entries_.size() > capacity) {
            entries_.pop_back();
        }
        return words;
    }

private:
    struct Entry {
        std::string glsl;
        FixedFunctionSpirv words;
    };

    FixedFunctionSpirv lookup(const std::string& glsl) {
        const auto entry = std::ranges::find(entries_, glsl, &Entry::glsl);
        if (entry == entries_.end()) {
            return {};
        }
        entries_.splice(entries_.begin(), entries_, entry);
        return entry->words;
    }

    static constexpr std::size_t capacity = 32;
    std::mutex mutex_;
    std::list<Entry> entries_;
};

struct Operation {
    TextureOp value;
    std::string_view name;
    unsigned args;
    bool uses_texture_alpha = false;
};

constexpr unsigned arg1 = 1;
constexpr unsigned arg2 = 2;
constexpr unsigned arg0 = 4;
constexpr unsigned binary = arg1 | arg2;
constexpr std::array operations{
    Operation{TextureOp::disable, "disable", 0},
    Operation{TextureOp::select1, "select1", arg1},
    Operation{TextureOp::select2, "select2", arg2},
    Operation{TextureOp::modulate, "modulate", binary},
    Operation{TextureOp::modulate2x, "modulate2x", binary},
    Operation{TextureOp::modulate4x, "modulate4x", binary},
    Operation{TextureOp::add, "add", binary},
    Operation{TextureOp::add_signed, "addsigned", binary},
    Operation{TextureOp::add_signed2x, "addsigned2x", binary},
    Operation{TextureOp::subtract, "subtract", binary},
    Operation{TextureOp::add_smooth, "addsmooth", binary},
    Operation{TextureOp::blend_diffuse_alpha, "blenddiffusealpha", binary},
    Operation{TextureOp::blend_texture_alpha, "blendtexturealpha", binary, true},
    Operation{TextureOp::blend_factor_alpha, "blendfactoralpha", binary},
    Operation{TextureOp::blend_texture_alpha_pm, "blendtexturealphapm", binary, true},
    Operation{TextureOp::blend_current_alpha, "blendcurrentalpha", binary},
    Operation{TextureOp::modulate_alpha_add_color, "modulatealpha_addcolor", binary},
    Operation{TextureOp::modulate_color_add_alpha, "modulatecolor_addalpha", binary},
    Operation{TextureOp::modulate_inv_alpha_add_color, "modulateinvalpha_addcolor", binary},
    Operation{TextureOp::modulate_inv_color_add_alpha, "modulateinvcolor_addalpha", binary},
    Operation{TextureOp::dot_product3, "dotproduct3", binary},
    Operation{TextureOp::multiply_add, "multiplyadd", binary | arg0},
    Operation{TextureOp::lerp, "lerp", binary | arg0},
};

const Operation& operation(TextureOp value) {
    const auto item = std::ranges::find(operations, value, &Operation::value);
    if (item == operations.end()) {
        throw std::invalid_argument("Unsupported D3D texture operation " +
                                    std::to_string(static_cast<std::uint32_t>(value)));
    }
    return *item;
}

constexpr std::array<std::string_view, 7> source_names{
    "diffuse", "current", "texture", "factor", "specular", "temp", "constant",
};

constexpr std::array<std::string_view, 7> source_glsl{
    "diffuse", "current", "texel", "textureFactor", "specular", "temporary", "stageConstant",
};

std::string literal(float value) {
    if (!std::isfinite(value) || value < 0 || value > 1) {
        throw std::invalid_argument("D3D color components must be finite and in [0, 1]");
    }
    std::array<char, 32> buffer{};
    const auto [end, error] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
    if (error != std::errc{}) {
        throw std::runtime_error("Could not encode a GLSL color component");
    }
    std::string result(buffer.data(), end);
    if (result.find_first_of(".eE") == std::string::npos) {
        result += ".0";
    }
    return result;
}

std::string color_literal(const std::array<float, 4>& color) {
    return "vec4(" + literal(color[0]) + ", " + literal(color[1]) + ", " +
           literal(color[2]) + ", " + literal(color[3]) + ")";
}

std::string argument_expression(TextureArgument argument) {
    const auto source = static_cast<std::size_t>(argument.source);
    if (source >= source_glsl.size()) {
        throw std::invalid_argument("Unsupported D3D texture argument source");
    }
    std::string expression(source_glsl[source]);
    if (argument.alpha_replicate) {
        expression = "vec4(" + expression + ".a)";
    }
    if (argument.complement) {
        expression = "(vec4(1.0) - " + expression + ")";
    }
    return expression;
}

bool references_source(const TextureCombiner& combiner, TextureSource source) {
    const auto& info = operation(combiner.operation);
    for (unsigned index = 0; index < combiner.args.size(); ++index) {
        if ((info.args & (1u << index)) != 0 && combiner.args[index].source == source) {
            return true;
        }
    }
    return false;
}

bool samples_texture(const TextureCombiner& combiner) {
    return operation(combiner.operation).uses_texture_alpha || references_source(combiner, TextureSource::texture);
}

bool uses_factor(const TextureCombiner& combiner) {
    return combiner.operation == TextureOp::blend_factor_alpha || references_source(combiner, TextureSource::factor);
}

bool color_only(TextureOp value) {
    return value >= TextureOp::modulate_alpha_add_color && value <= TextureOp::modulate_inv_color_add_alpha;
}

std::string combine(const TextureCombiner& combiner) {
    const auto& info = operation(combiner.operation);
    std::array<std::string, 3> arguments;
    for (unsigned index = 0; index < arguments.size(); ++index) {
        if ((info.args & (1u << index)) != 0) {
            arguments[index] = argument_expression(combiner.args[index]);
        }
    }
    const auto& [a, b, c] = arguments;
    switch (combiner.operation) {
    case TextureOp::select1: return a;
    case TextureOp::select2: return b;
    case TextureOp::modulate: return a + " * " + b;
    case TextureOp::modulate2x: return "2.0 * " + a + " * " + b;
    case TextureOp::modulate4x: return "4.0 * " + a + " * " + b;
    case TextureOp::add: return a + " + " + b;
    case TextureOp::add_signed: return a + " + " + b + " - vec4(0.5)";
    case TextureOp::add_signed2x: return "2.0 * (" + a + " + " + b + " - vec4(0.5))";
    case TextureOp::subtract: return a + " - " + b;
    case TextureOp::add_smooth: return a + " + " + b + " * (vec4(1.0) - " + a + ")";
    case TextureOp::blend_diffuse_alpha: return "mix(" + b + ", " + a + ", diffuse.a)";
    case TextureOp::blend_texture_alpha: return "mix(" + b + ", " + a + ", texel.a)";
    case TextureOp::blend_factor_alpha: return "mix(" + b + ", " + a + ", textureFactor.a)";
    case TextureOp::blend_texture_alpha_pm: return a + " + " + b + " * (1.0 - texel.a)";
    case TextureOp::blend_current_alpha: return "mix(" + b + ", " + a + ", current.a)";
    case TextureOp::modulate_alpha_add_color: return a + " + " + b + " * (" + a + ").a";
    case TextureOp::modulate_color_add_alpha: return a + " * " + b + " + vec4((" + a + ").a)";
    case TextureOp::modulate_inv_alpha_add_color: return a + " + " + b + " * (1.0 - (" + a + ").a)";
    case TextureOp::modulate_inv_color_add_alpha: return "(vec4(1.0) - " + a + ") * " + b + " + vec4((" + a + ").a)";
    case TextureOp::dot_product3:
        return "vec4(4.0 * dot((" + a + ").rgb - vec3(0.5), (" + b + ").rgb - vec3(0.5)))";
    case TextureOp::multiply_add: return a + " * " + b + " + " + c;
    case TextureOp::lerp: return "mix(" + b + ", " + a + ", " + c + ")";
    case TextureOp::disable: break;
    }
    throw std::invalid_argument("A running D3D texture stage cannot disable its alpha operation");
}

using Json = nlohmann::json;

void check_fields(const Json& node, std::initializer_list<std::string_view> allowed) {
    if (!node.is_object()) {
        throw std::invalid_argument("Expected a JSON object in D3D texture state");
    }
    for (auto field = node.begin(); field != node.end(); ++field) {
        if (std::ranges::find(allowed, field.key()) == allowed.end()) {
            throw std::invalid_argument("Unsupported D3D texture-state field: " + field.key());
        }
    }
}

std::uint32_t integer(const Json& value) {
    if (!value.is_number_integer() ||
        (!value.is_number_unsigned() && value.get<std::int64_t>() < 0) ||
        value.get<std::uint64_t>() > std::numeric_limits<std::uint32_t>::max()) {
        throw std::invalid_argument("Expected a nonnegative 32-bit D3D state value");
    }
    return value.get<std::uint32_t>();
}

std::array<float, 4> color(const Json& value) {
    if (value.is_number_integer()) {
        const auto argb = integer(value);
        return {
            static_cast<float>((argb >> 16) & 255) / 255,
            static_cast<float>((argb >> 8) & 255) / 255,
            static_cast<float>(argb & 255) / 255,
            static_cast<float>(argb >> 24) / 255,
        };
    }
    if (!value.is_array() || value.size() != 4) {
        throw std::invalid_argument("Expected an RGBA array or packed D3DCOLOR");
    }
    return value.get<std::array<float, 4>>();
}

TextureOp parse_operation(const Json& value) {
    if (!value.is_string()) {
        return operation(static_cast<TextureOp>(integer(value))).value;
    }
    const auto name = value.get<std::string>();
    const auto item = std::ranges::find(operations, name, &Operation::name);
    if (item == operations.end()) {
        throw std::invalid_argument("Unsupported D3D texture operation: " + name);
    }
    return item->value;
}

TextureSource parse_source(const Json& value) {
    if (!value.is_string()) {
        const auto source = integer(value);
        if (source < source_names.size()) {
            return static_cast<TextureSource>(source);
        }
        throw std::invalid_argument("Unsupported D3D texture argument source " + std::to_string(source));
    }
    const auto name = value.get<std::string>();
    const auto item = std::ranges::find(source_names, name);
    if (item == source_names.end()) {
        throw std::invalid_argument("Unsupported D3D texture argument source: " + name);
    }
    return static_cast<TextureSource>(item - source_names.begin());
}

TextureArgument parse_argument(const Json& value) {
    if (value.is_number_integer()) {
        return decode_texture_argument(integer(value));
    }
    if (value.is_string()) {
        return {parse_source(value)};
    }
    check_fields(value, {"source", "complement", "alpha_replicate"});
    return {parse_source(value.at("source")), value.value("complement", false),
            value.value("alpha_replicate", false)};
}

TextureCombiner parse_combiner(const Json& stage, const char* op_name, const char* args_name,
                               TextureCombiner defaults) {
    if (stage.contains(op_name)) {
        defaults.operation = parse_operation(stage.at(op_name));
    }
    if (stage.contains(args_name)) {
        const auto& list = stage.at(args_name);
        const auto mask = operation(defaults.operation).args;
        const auto expected = static_cast<std::size_t>((mask & arg1 ? 1 : 0) + (mask & arg2 ? 1 : 0) +
                                                       (mask & arg0 ? 1 : 0));
        if (!list.is_array() || list.size() != expected) {
            throw std::invalid_argument(std::string(args_name) + " must contain " + std::to_string(expected) +
                                        " arguments for the selected D3D texture operation");
        }
        std::size_t input = 0;
        for (unsigned index = 0; index < defaults.args.size(); ++index) {
            if ((mask & (1u << index)) != 0) {
                defaults.args[index] = parse_argument(list.at(input));
                ++input;
            }
        }
    }
    return defaults;
}

} // namespace

TextureArgument decode_texture_argument(std::uint32_t value) {
    constexpr std::uint32_t select_mask = 0x0f;
    constexpr std::uint32_t complement = 0x10;
    constexpr std::uint32_t alpha_replicate = 0x20;
    const auto source = value & select_mask;
    if ((value & ~(select_mask | complement | alpha_replicate)) != 0 || source >= source_names.size()) {
        throw std::invalid_argument("Unsupported D3D texture argument token " + std::to_string(value));
    }
    return {static_cast<TextureSource>(source), (value & complement) != 0, (value & alpha_replicate) != 0};
}

CombinerInputs combiner_inputs(const TextureCombiner& combiner) {
    CombinerInputs result{.arguments = operation(combiner.operation).args};
    for (unsigned index = 0; index < combiner.args.size(); ++index) {
        if ((result.arguments & (1u << index)) != 0) {
            result.sources |= 1u << static_cast<unsigned>(combiner.args[index].source);
        }
    }
    const auto add = [&](TextureSource source) { result.sources |= 1u << static_cast<unsigned>(source); };
    if (samples_texture(combiner)) add(TextureSource::texture);
    if (uses_factor(combiner)) add(TextureSource::factor);
    if (combiner.operation == TextureOp::blend_diffuse_alpha) add(TextureSource::diffuse);
    if (combiner.operation == TextureOp::blend_current_alpha) add(TextureSource::current);
    return result;
}

std::string combiner_expression(const TextureCombiner& combiner) { return combine(combiner); }

ShaderSource translate_fixed_function(const FixedFunctionState& state) {
    if (state.stages.size() > stage_limit) {
        throw std::invalid_argument("D3D fixed-function translation supports up to eight texture stages");
    }

    std::ostringstream declarations;
    declarations << "#version 450\n";
    if (state.diffuse_input) {
        declarations << "layout(location = 0) in vec4 color0;\n";
    }
    if (state.specular_input) {
        declarations << "layout(location = 1) in vec4 color1;\n";
    }
    declarations << "layout(location = 0) out vec4 color_output;\n";
    std::array<bool, stage_limit> coordinates{};
    const auto factor = color_literal(state.texture_factor);
    bool needs_factor = false;

    std::ostringstream source;
    source << "void main() {\n    vec4 diffuse = "
           << (state.diffuse_input ? "color0" : "vec4(1.0)") << ";\n"
           << "    vec4 specular = " << (state.specular_input ? "color1" : "vec4(1.0)") << ";\n"
           << "    vec4 current = diffuse;\n    vec4 temporary = vec4(0.0);\n";

    auto last_result = TextureSource::current;
    for (std::size_t index = 0; index < state.stages.size(); ++index) {
        const auto& stage = state.stages[index];
        if (stage.color.operation == TextureOp::disable) {
            break;
        }
        if (!stage.texture_bound && stage.color.args[0].source == TextureSource::texture) {
            break;
        }
        // DOTPRODUCT3 as a color operation also routes its result to alpha.
        const bool dot_rgba = stage.color.operation == TextureOp::dot_product3;
        const auto sample = samples_texture(stage.color) || (!dot_rgba && samples_texture(stage.alpha));
        if (stage.result != TextureSource::current && stage.result != TextureSource::temp) {
            throw std::invalid_argument("D3D texture stage result must write to CURRENT or TEMP");
        }
        if (stage.texcoord >= stage_limit) {
            throw std::invalid_argument("Only passthrough D3D texture coordinates 0 through 7 are supported");
        }
        if (sample && !stage.texture_bound) {
            throw std::invalid_argument("D3D texture stage reads an unbound texture");
        }
        if (!dot_rgba && color_only(stage.alpha.operation)) {
            throw std::invalid_argument("The selected D3D texture operation can only be used for color");
        }
        const auto constant = color_literal(stage.constant);
        needs_factor = needs_factor || uses_factor(stage.color) || (!dot_rgba && uses_factor(stage.alpha));
        source << "    { // D3D texture stage " << index << "\n";
        if (references_source(stage.color, TextureSource::constant) ||
            (!dot_rgba && references_source(stage.alpha, TextureSource::constant))) {
            source << "        const vec4 stageConstant = " << constant << ";\n";
        }
        if (sample) {
            if (!coordinates[stage.texcoord]) {
                declarations << "layout(location = " << stage.texcoord + 2 << ") in vec4 uv" << stage.texcoord
                             << ";\n";
                coordinates[stage.texcoord] = true;
            }
            declarations << "layout(set = 0, binding = " << index << ") uniform sampler2D texture" << index << ";\n";
            source << "        vec4 texel = texture(texture" << index << ", uv" << stage.texcoord << ".xy);\n";
        }
        const auto rgb = combine(stage.color);
        const auto rgba = dot_rgba ? rgb : "vec4((" + rgb + ").rgb, (" + combine(stage.alpha) + ").a)";
        source << "        " << (stage.result == TextureSource::temp ? "temporary" : "current")
               << " = clamp(" << rgba << ", vec4(0.0), vec4(1.0));\n    }\n";
        last_result = stage.result;
    }
    if (last_result != TextureSource::current) {
        throw std::invalid_argument("The last active D3D texture stage must write CURRENT");
    }
    if (needs_factor) {
        declarations << "const vec4 textureFactor = " << factor << ";\n";
    }
    source << "    color_output = clamp(current, vec4(0.0), vec4(1.0));\n}\n";
    return {Stage::fragment, declarations.str() + source.str()};
}

FixedFunctionSpirv compile_fixed_function_spirv(const FixedFunctionState& state) {
    static FixedFunctionCache cache;
    return cache.get(translate_fixed_function(state));
}

FixedFunctionState parse_fixed_function(const nlohmann::json& document) {
    check_fields(document, {"stages", "texture_factor", "diffuse_input", "specular_input"});
    const auto& stages = document.at("stages");
    if (!stages.is_array() || stages.size() > stage_limit) {
        throw std::invalid_argument("Expected an array of up to eight D3D texture stages");
    }
    FixedFunctionState result;
    result.diffuse_input = document.value("diffuse_input", result.diffuse_input);
    result.specular_input = document.value("specular_input", result.specular_input);
    if (document.contains("texture_factor")) {
        result.texture_factor = color(document.at("texture_factor"));
    }
    result.stages.reserve(stages.size());
    for (const auto& item : stages) {
        check_fields(item, {"color_op", "color_args", "alpha_op", "alpha_args", "texcoord", "constant",
                            "result", "texture_bound"});
        TextureStage stage;
        stage.color = parse_combiner(item, "color_op", "color_args", stage.color);
        stage.alpha = parse_combiner(item, "alpha_op", "alpha_args", stage.alpha);
        stage.texture_bound = item.value("texture_bound", stage.texture_bound);
        if (item.contains("texcoord")) {
            stage.texcoord = integer(item.at("texcoord"));
        }
        if (item.contains("constant")) {
            stage.constant = color(item.at("constant"));
        }
        if (item.contains("result")) {
            stage.result = parse_source(item.at("result"));
        }
        result.stages.push_back(stage);
    }
    return result;
}

} // namespace pirates::shader
