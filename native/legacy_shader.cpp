#include "legacy_shader.hpp"

#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>
#if __has_include(<glslang/SPIRV/GlslangToSpv.h>)
#include <glslang/SPIRV/GlslangToSpv.h>
#else
#include <SPIRV/GlslangToSpv.h>
#endif
#include <spirv-tools/libspirv.h>

#include <limits>
#include <memory>
#include <stdexcept>
#include <type_traits>

namespace pirates::shader {
namespace {

class CompilerProcess {
public:
    CompilerProcess() {
        if (!glslang::InitializeProcess()) {
            throw std::runtime_error("Could not initialize the shader compiler");
        }
    }
    ~CompilerProcess() { glslang::FinalizeProcess(); }
};

EShLanguage language(Stage stage) {
    switch (stage) {
    case Stage::vertex: return EShLangVertex;
    case Stage::fragment: return EShLangFragment;
    }
    throw std::invalid_argument("Unknown legacy shader stage");
}

} // namespace

void validate_spirv(std::span<const std::uint32_t> words) {
    const std::unique_ptr<std::remove_pointer_t<spv_context>, decltype(&spvContextDestroy)> context(
        spvContextCreate(SPV_ENV_VULKAN_1_3), spvContextDestroy);
    if (!context || words.empty()) {
        throw std::invalid_argument("Expected a SPIR-V module for Vulkan 1.3");
    }
    spv_const_binary_t binary{words.data(), words.size()};
    spv_diagnostic raw_diagnostic = nullptr;
    const auto status = spvValidate(context.get(), &binary, &raw_diagnostic);
    const std::unique_ptr<std::remove_pointer_t<spv_diagnostic>, decltype(&spvDiagnosticDestroy)> diagnostic(
        raw_diagnostic, spvDiagnosticDestroy);
    if (status != SPV_SUCCESS) {
        throw std::runtime_error(std::string("Vulkan 1.3 SPIR-V validation failed") +
                                 (diagnostic && diagnostic->error ? ": " + std::string(diagnostic->error) : ""));
    }
}

std::vector<std::uint32_t> compile_spirv(const ShaderSource& source) {
    if (source.glsl.empty() || source.glsl.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        throw std::invalid_argument("Expected nonempty GLSL shader source");
    }
    static const CompilerProcess process;
    const auto stage = language(source.stage);
    glslang::TShader shader(stage);
    const char* text = source.glsl.data();
    const auto length = static_cast<int>(source.glsl.size());
    shader.setStringsWithLengths(&text, &length, 1);
    shader.setEnvInput(glslang::EShSourceGlsl, stage, glslang::EShClientVulkan, 450);
    shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_3);
    shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_6);
    const auto messages = static_cast<EShMessages>(EShMsgSpvRules | EShMsgVulkanRules);
    if (!shader.parse(GetDefaultResources(), 450, false, messages)) {
        throw std::runtime_error(std::string("Legacy shader compilation failed: ") + shader.getInfoLog());
    }
    glslang::TProgram program;
    program.addShader(&shader);
    if (!program.link(messages)) {
        throw std::runtime_error(std::string("Legacy shader linking failed: ") + program.getInfoLog());
    }
    const auto* intermediate = program.getIntermediate(stage);
    if (!intermediate) {
        throw std::runtime_error("Shader compiler returned no intermediate module");
    }
    std::vector<std::uint32_t> words;
    glslang::SpvOptions options;
    options.disableOptimizer = true;
    glslang::GlslangToSpv(*intermediate, words, &options);
    validate_spirv(words);
    return words;
}

} // namespace pirates::shader
