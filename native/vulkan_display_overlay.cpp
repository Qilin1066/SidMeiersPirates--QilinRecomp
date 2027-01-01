#include "vulkan_display_overlay.hpp"

#include "vulkan_smoke.hpp"

#include <array>
#include <stdexcept>
#include <utility>

namespace pirates::smoke {
namespace {

constexpr auto stage = vk::ShaderStageFlagBits::eCompute;
constexpr auto storage_image = vk::DescriptorType::eStorageImage;
constexpr std::uint32_t tile_size = 8;

// Original SPIR-V 1.0, checked with PiratesShaderTranslate validate.
// For each pixel within the pushed native extent:
//   imageStore(scene, pixel, layer + imageLoad(scene, pixel) * (1.0 - layer.a));
// where layer = imageLoad(overlay, pixel). Both inputs are premultiplied RGBA8.
constexpr std::uint32_t overlay_shader[]{
    0x07230203, 0x00010000, 0, 43, 0,
    0x00020011, 1, // OpCapability
    0x0003000e, 0, 1, // OpMemoryModel
    0x0006000f, 5, 22, 0x6e69616d, 0, 21, // OpEntryPoint
    0x00060010, 22, 17, 8, 8, 1, // OpExecutionMode
    0x00040047, 21, 11, 28, // OpDecorate
    0x00040047, 15, 34, 0, // OpDecorate
    0x00040047, 15, 33, 0, // OpDecorate
    0x00040047, 16, 34, 0, // OpDecorate
    0x00040047, 16, 33, 1, // OpDecorate
    0x00030047, 16, 24, // OpDecorate
    0x00030047, 17, 2, // OpDecorate
    0x00050048, 17, 0, 35, 0, // OpMemberDecorate
    0x00020013, 1, // OpTypeVoid
    0x00030021, 2, 1, // OpTypeFunction
    0x00020014, 3, // OpTypeBool
    0x00030016, 4, 32, // OpTypeFloat
    0x00040015, 5, 32, 0, // OpTypeInt
    0x00040017, 6, 5, 2, // OpTypeVector
    0x00040017, 7, 5, 3, // OpTypeVector
    0x00040017, 8, 4, 4, // OpTypeVector
    0x00040017, 9, 3, 2, // OpTypeVector
    0x00090019, 10, 4, 1, 0, 0, 0, 2, 4, // OpTypeImage
    0x00040020, 11, 0, 10, // OpTypePointer
    0x00040020, 12, 1, 7, // OpTypePointer
    0x0004002b, 5, 13, 0, // OpConstant
    0x0004002b, 4, 14, 0x3f800000, // OpConstant
    0x0004003b, 11, 15, 0, // OpVariable
    0x0004003b, 11, 16, 0, // OpVariable
    0x0003001e, 17, 6, // OpTypeStruct
    0x00040020, 18, 9, 17, // OpTypePointer
    0x00040020, 19, 9, 6, // OpTypePointer
    0x0004003b, 18, 20, 9, // OpVariable
    0x0004003b, 12, 21, 1, // OpVariable
    0x00050036, 1, 22, 0, 2, // OpFunction
    0x000200f8, 23, // OpLabel
    0x0004003d, 7, 24, 21, // OpLoad
    0x0007004f, 6, 25, 24, 24, 0, 1, // OpVectorShuffle
    0x00050041, 19, 26, 20, 13, // OpAccessChain
    0x0004003d, 6, 27, 26, // OpLoad
    0x000500b0, 9, 28, 25, 27, // OpULessThan
    0x0004009b, 3, 29, 28, // OpAll
    0x000300f7, 42, 0, // OpSelectionMerge
    0x000400fa, 29, 30, 42, // OpBranchConditional
    0x000200f8, 30, // OpLabel
    0x0004003d, 10, 31, 16, // OpLoad
    0x00050062, 8, 32, 31, 25, // OpImageRead
    0x00050051, 4, 33, 32, 3, // OpCompositeExtract
    0x00050083, 4, 34, 14, 33, // OpFSub
    0x0004003d, 10, 35, 15, // OpLoad
    0x00050062, 8, 36, 35, 25, // OpImageRead
    0x0005008e, 8, 37, 36, 34, // OpVectorTimesScalar
    0x00050081, 8, 38, 32, 37, // OpFAdd
    0x00040063, 35, 25, 38, // OpImageWrite
    0x000200f9, 42, // OpBranch
    0x000200f8, 42, // OpLabel
    0x000100fd, // OpReturn
    0x00010038, // OpFunctionEnd
};

} // namespace

VulkanDisplayOverlay::VulkanDisplayOverlay(const vk::raii::Device& device, DisplayOverlayImage scene,
                                           DisplayOverlayImage overlay, vk::Extent2D extent,
                                           const DebugUtils& debug)
    : extent_(extent) {
    if (!extent.width || !extent.height || !scene.image || !scene.view || !overlay.image || !overlay.view ||
        scene.image == overlay.image || scene.view == overlay.view) {
        throw std::invalid_argument("Display overlay requires separate scene and overlay images and a nonzero extent");
    }
    constexpr std::array bindings{
        vk::DescriptorSetLayoutBinding{.binding = 0, .descriptorType = storage_image, .descriptorCount = 1,
                                       .stageFlags = stage},
        vk::DescriptorSetLayoutBinding{.binding = 1, .descriptorType = storage_image, .descriptorCount = 1,
                                       .stageFlags = stage},
    };
    bindings_ = device.createDescriptorSetLayout({.bindingCount = 2, .pBindings = bindings.data()});
    constexpr vk::DescriptorPoolSize size{.type = storage_image, .descriptorCount = 2};
    pool_ = device.createDescriptorPool({.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
                                         .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &size});
    auto sets = device.allocateDescriptorSets({.descriptorPool = *pool_, .descriptorSetCount = 1,
                                               .pSetLayouts = &*bindings_});
    set_ = std::move(sets.front());
    const vk::DescriptorImageInfo scene_info{.imageView = scene.view, .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo overlay_info{.imageView = overlay.view, .imageLayout = vk::ImageLayout::eGeneral};
    const std::array writes{
        vk::WriteDescriptorSet{.dstSet = *set_, .dstBinding = 0, .descriptorCount = 1,
                               .descriptorType = storage_image, .pImageInfo = &scene_info},
        vk::WriteDescriptorSet{.dstSet = *set_, .dstBinding = 1, .descriptorCount = 1,
                               .descriptorType = storage_image, .pImageInfo = &overlay_info},
    };
    device.updateDescriptorSets(writes, {});

    constexpr vk::PushConstantRange extent_range{.stageFlags = stage, .size = 2 * sizeof(std::uint32_t)};
    layout_ = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &*bindings_,
                                           .pushConstantRangeCount = 1, .pPushConstantRanges = &extent_range});
    const auto shader = create_shader_module(device, overlay_shader, debug, "Display overlay compute shader");
    pipeline_ = device.createComputePipeline(nullptr, {
        .stage = {.stage = stage, .module = *shader, .pName = "main"}, .layout = *layout_,
    });
    debug.name(device, *pipeline_, "Display overlay composite pipeline");
}

void VulkanDisplayOverlay::record(const vk::raii::CommandBuffer& command) const {
    const std::array dimensions{extent_.width, extent_.height};
    command.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline_);
    command.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *layout_, 0, *set_, {});
    command.pushConstants<std::uint32_t>(*layout_, stage, 0, dimensions);
    command.dispatch((extent_.width - 1) / tile_size + 1, (extent_.height - 1) / tile_size + 1, 1);
}

} // namespace pirates::smoke
