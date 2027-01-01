// FSR 3's inputs (fsr3_inputs.hpp).
#include "fsr3_inputs.hpp"

#include "../device_rules.hpp"

#include <cstring>
#include <utility>

// Vulkan structures are zero-initialised by naming only their sType, which
// -Wextra would flag in GCC and Clang (as in renderer.cpp).
#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif

namespace qilin::gfx::fsr3 {
namespace {
#include "fsr3_motion_spirv.inc"

constexpr VkImageUsageFlags kMotionUsage =
    VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
constexpr VkImageUsageFlags kReactiveUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
constexpr VkImageUsageFlags kMoversUsage = VK_IMAGE_USAGE_STORAGE_BIT;
constexpr VkImageUsageFlags kOutputUsage =
    VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

// The motion pass's images: the depth, the motion, the moved, the cover, the reactive and the movers' depths, the last
// frame's and this one's.
constexpr uint32_t kBindings = 7;
constexpr bool kStorage[kBindings] = {false, true, false, false, true, true, true};

// The motion pass's push constants (fsr3_motion.comp's Motion).
struct Push {
    float rows[16];
    float jitter[2];
    uint32_t size[2];
    uint32_t valid;  // 1: rows, 2: a moved image, 4: a cover image, 8: the last frame's movers
    uint32_t pad;
    float last_jitter[2];
};

}  // namespace

bool Inputs::init(VkPhysicalDevice gpu, VkDevice device, VkPipelineCache cache, uint32_t slots, std::string* why) {
    device_ = device;
    vkGetPhysicalDeviceMemoryProperties(gpu, &memory_);
    leave_out_memory(memory_);
    VkPhysicalDeviceFeatures have{};
    vkGetPhysicalDeviceFeatures(gpu, &have);
    if (!have.shaderStorageImageExtendedFormats) return *why = "no RG16F and R8 storage images", false;
    for (const auto& [format, usage] : {std::pair{VK_FORMAT_R16G16_SFLOAT, kMotionUsage},
                                         std::pair{VK_FORMAT_R8_UNORM, kReactiveUsage},
                                         std::pair{VK_FORMAT_R32_SFLOAT, kMoversUsage},
                                         std::pair{VK_FORMAT_R8G8B8A8_UNORM, kOutputUsage}}) {
        VkImageFormatProperties properties{};
        if (vkGetPhysicalDeviceImageFormatProperties(gpu, format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                                                     usage, 0, &properties) != VK_SUCCESS)
            return *why = "no FSR 3 images of format " + std::to_string(int(format)) + " with the required uses", false;
    }
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(device, &si, nullptr, &sampler_) != VK_SUCCESS) return *why = "vkCreateSampler", false;
    VkDescriptorSetLayoutBinding b[kBindings]{};
    const VkSampler samplers[1] = {sampler_};
    for (uint32_t i = 0; i < kBindings; ++i) {
        b[i].binding = i, b[i].descriptorCount = 1, b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        b[i].descriptorType = kStorage[i] ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        if (!kStorage[i]) b[i].pImmutableSamplers = samplers;
    }
    VkDescriptorSetLayoutCreateInfo sl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    sl.bindingCount = kBindings, sl.pBindings = b;
    if (vkCreateDescriptorSetLayout(device, &sl, nullptr, &set_layout_) != VK_SUCCESS) return *why = "vkCreateDescriptorSetLayout", false;
    const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1, pl.pSetLayouts = &set_layout_, pl.pushConstantRangeCount = 1, pl.pPushConstantRanges = &push;
    if (vkCreatePipelineLayout(device, &pl, nullptr, &layout_) != VK_SUCCESS) return *why = "vkCreatePipelineLayout", false;
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = sizeof kFsr3Motion, mi.pCode = kFsr3Motion;
    VkShaderModule module = VK_NULL_HANDLE;
    if (vkCreateShaderModule(device, &mi, nullptr, &module) != VK_SUCCESS) return *why = "vkCreateShaderModule", false;
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT, ci.stage.module = module, ci.stage.pName = "main";
    ci.layout = layout_;
    const VkResult made = vkCreateComputePipelines(device, cache, 1, &ci, nullptr, &pipeline_);
    vkDestroyShaderModule(device, module, nullptr);
    if (made != VK_SUCCESS) return *why = "vkCreateComputePipelines", false;
    const VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3 * slots}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 4 * slots}};
    VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dp.maxSets = slots, dp.poolSizeCount = 2, dp.pPoolSizes = sizes;
    if (vkCreateDescriptorPool(device, &dp, nullptr, &pool_) != VK_SUCCESS) return *why = "vkCreateDescriptorPool", false;
    sets_.resize(slots);
    const std::vector<VkDescriptorSetLayout> layouts(slots, set_layout_);
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = pool_, ai.descriptorSetCount = slots, ai.pSetLayouts = layouts.data();
    if (vkAllocateDescriptorSets(device, &ai, sets_.data()) != VK_SUCCESS) return *why = "vkAllocateDescriptorSets", false;
    return true;
}

void Inputs::destroy() {
    if (!device_) return;
    drop_images();
    if (pool_) vkDestroyDescriptorPool(device_, pool_, nullptr);
    if (pipeline_) vkDestroyPipeline(device_, pipeline_, nullptr);
    if (layout_) vkDestroyPipelineLayout(device_, layout_, nullptr);
    if (set_layout_) vkDestroyDescriptorSetLayout(device_, set_layout_, nullptr);
    if (sampler_) vkDestroySampler(device_, sampler_, nullptr);
    pool_ = VK_NULL_HANDLE, pipeline_ = VK_NULL_HANDLE, layout_ = VK_NULL_HANDLE, set_layout_ = VK_NULL_HANDLE, sampler_ = VK_NULL_HANDLE;
    sets_.clear();
    device_ = VK_NULL_HANDLE;
}

bool Inputs::make(Image& im, VkFormat format, VkImageUsageFlags usage, uint32_t w, uint32_t h) {
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D, ci.format = format, ci.extent = {w, h, 1};
    ci.mipLevels = ci.arrayLayers = 1, ci.samples = VK_SAMPLE_COUNT_1_BIT, ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage, ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(device_, &ci, nullptr, &im.image) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(device_, im.image, &req);
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < memory_.memoryTypeCount && type == UINT32_MAX; ++i)
        if ((req.memoryTypeBits & (1u << i)) && (memory_.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) type = i;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size, ai.memoryTypeIndex = type;
    if (type == UINT32_MAX || vkAllocateMemory(device_, &ai, nullptr, &im.memory) != VK_SUCCESS) return false;
    if (vkBindImageMemory(device_, im.image, im.memory, 0) != VK_SUCCESS) return false;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = im.image, vi.viewType = VK_IMAGE_VIEW_TYPE_2D, vi.format = format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(device_, &vi, nullptr, &im.view) != VK_SUCCESS) return false;
    im.width = w, im.height = h;
    return true;
}

void Inputs::drop(Image& im) {
    if (im.view) vkDestroyImageView(device_, im.view, nullptr);
    if (im.image) vkDestroyImage(device_, im.image, nullptr);
    if (im.memory) vkFreeMemory(device_, im.memory, nullptr);
    im = {};
}

bool Inputs::needs_images(uint32_t render_w, uint32_t render_h, uint32_t out_w, uint32_t out_h) const {
    return motion_.width != render_w || motion_.height != render_h || output_.width != out_w || output_.height != out_h ||
           made_format_ != output_format_;
}

bool Inputs::make_images(VkCommandBuffer cmd, uint32_t render_w, uint32_t render_h, uint32_t out_w, uint32_t out_h) {
    drop_images();
    if (!make(motion_, VK_FORMAT_R16G16_SFLOAT, kMotionUsage, render_w, render_h) ||
        !make(reactive_, VK_FORMAT_R8_UNORM, kReactiveUsage, render_w, render_h) ||
        !make(movers_[0], VK_FORMAT_R32_SFLOAT, kMoversUsage, render_w, render_h) ||
        !make(movers_[1], VK_FORMAT_R32_SFLOAT, kMoversUsage, render_w, render_h) ||
        !make(output_, output_format_, kOutputUsage, out_w, out_h)) {
        drop_images();
        return false;
    }
    made_format_ = output_format_;
    // All in GENERAL from now on, as the upscaler takes them.
    const VkImage images[5] = {motion_.image, reactive_.image, movers_[0].image, movers_[1].image, output_.image};
    moved_before_ = false;
    VkImageMemoryBarrier2 b[5]{};
    for (int i = 0; i < 5; ++i) {
        b[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        b[i].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        b[i].dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        b[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, b[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b[i].srcQueueFamilyIndex = b[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b[i].image = images[i];
        b[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.imageMemoryBarrierCount = 5, dep.pImageMemoryBarriers = b;
    vkCmdPipelineBarrier2(cmd, &dep);
    return true;
}

bool Inputs::motion(VkCommandBuffer cmd, uint32_t slot, VkImageView depth, VkImageLayout depth_layout, const float* rows, float jitter_x,
                    float jitter_y, VkImageView moved, VkImageView cover, bool again) {
    mover_ = 1 - mover_;
    // (What isn't there isn't read; the depth stands in its place.)
    const auto other = [&](VkImageView v) {
        return v ? VkDescriptorImageInfo{VK_NULL_HANDLE, v, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}
                 : VkDescriptorImageInfo{VK_NULL_HANDLE, depth, depth_layout};
    };
    const VkDescriptorImageInfo images[kBindings] = {{VK_NULL_HANDLE, depth, depth_layout}, {VK_NULL_HANDLE, motion_.view, VK_IMAGE_LAYOUT_GENERAL},
                                                     other(moved), other(cover), {VK_NULL_HANDLE, reactive_.view, VK_IMAGE_LAYOUT_GENERAL},
                                                     {VK_NULL_HANDLE, movers_[1 - mover_].view, VK_IMAGE_LAYOUT_GENERAL},
                                                     {VK_NULL_HANDLE, movers_[mover_].view, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet w[kBindings]{};
    for (uint32_t i = 0; i < kBindings; ++i) {
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[i].dstSet = sets_[slot], w[i].dstBinding = i, w[i].descriptorCount = 1;
        w[i].descriptorType = kStorage[i] ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w[i].pImageInfo = &images[i];
    }
    vkUpdateDescriptorSets(device_, kBindings, w, 0, nullptr);
    Push p{};
    if (rows) std::memcpy(p.rows, rows, sizeof p.rows);
    p.jitter[0] = jitter_x, p.jitter[1] = jitter_y;
    p.size[0] = motion_.width, p.size[1] = motion_.height;
    p.valid = (rows ? 1u : 0u) | (moved ? 2u : 0u) | (cover ? 4u : 0u) | (again && moved_before_ ? 8u : 0u);
    p.last_jitter[0] = std::exchange(last_jitter_[0], jitter_x), p.last_jitter[1] = std::exchange(last_jitter_[1], jitter_y);
    moved_before_ = moved != VK_NULL_HANDLE;
    // Last frame's reads of the motion (the upscaler's) before this write;
    // this write before the upscaler's reads.
    auto barrier = [&](VkAccessFlags2 src, VkAccessFlags2 dst) {
        VkMemoryBarrier2 m{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        m.srcStageMask = m.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        m.srcAccessMask = src, m.dstAccessMask = dst;
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.memoryBarrierCount = 1, dep.pMemoryBarriers = &m;
        vkCmdPipelineBarrier2(cmd, &dep);
    };
    // (And the movers' of the last frame before this one reads them.)
    barrier(VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 1, &sets_[slot], 0, nullptr);
    vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
    vkCmdDispatch(cmd, (motion_.width + 7) / 8, (motion_.height + 7) / 8, 1);
    barrier(VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    return moved || cover;
}

const uint32_t* object_motion_shader(size_t* bytes) {
    *bytes = sizeof kFsr3ObjectMotion;
    return kFsr3ObjectMotion;
}

}  // namespace qilin::gfx::fsr3
