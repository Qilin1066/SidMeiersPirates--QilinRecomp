// A minimal ProgramBuilder for the guest front end test. It reads every attribute and every bound sampler.
#include "d3d9_programs.hpp"

#include <cstring>
#include <map>

namespace pirates::d3d9 {

class ProgramBuilder::Impl {
public:
    std::map<std::uint32_t, ProgramRef> programs;
};

ProgramBuilder::ProgramBuilder() : impl_(std::make_unique<Impl>()) {}
ProgramBuilder::~ProgramBuilder() = default;

void ProgramBuilder::build(const ProgramInputs& inputs, ProgramPair& result) {
    const auto cached = [&](ProgramStage stage, std::uint32_t mask) {
        auto& program = impl_->programs[mask << 1 | static_cast<std::uint32_t>(stage)];
        if (!program) {
            program = std::make_shared<const Program>(Program{
                .stage = stage, .spirv = {0x07230203}, .constant_bytes = sizeof(Matrix),
                .attribute_mask = stage == ProgramStage::vertex ? mask : 0u,
                .sampler_mask = stage == ProgramStage::pixel ? mask : 0u});
        }
        return program;
    };
    std::uint32_t attributes = 0;
    for (const auto& element : inputs.elements) {
        attributes |= 1u << element.location;
    }
    std::uint32_t samplers = 0;
    for (std::size_t index = 0; index < pixel_samplers; ++index) {
        samplers |= inputs.textures[index] ? 1u << index : 0u;
    }
    result = {cached(ProgramStage::vertex, attributes), cached(ProgramStage::pixel, samplers),
                       std::vector<std::byte>(sizeof(Matrix)), std::vector<std::byte>(sizeof(Matrix))};
    std::memcpy(result.vertex_constants.data(), &inputs.world[0], sizeof(Matrix));
    std::memcpy(result.pixel_constants.data(), &inputs.pixel_floats[0], sizeof(Vector4));
}

void ProgramBuilder::update_constants(const ProgramInputs& inputs, bool, ProgramPair& result) { build(inputs, result); }

bool ProgramBuilder::accepts_shader(ProgramStage, std::span<const std::uint32_t> bytecode) const {
    return bytecode.size() > 1;
}

std::vector<std::byte> ProgramBuilder::save() const { return {}; }
std::size_t ProgramBuilder::load(std::span<const std::byte>) { return 0; }
std::size_t ProgramBuilder::load_known() { return 0; }
std::span<const std::uint32_t> known_pipeline_words() { return {}; }
ProgramRef ProgramBuilder::find(std::uint64_t) const { return nullptr; }

} // namespace pirates::d3d9
