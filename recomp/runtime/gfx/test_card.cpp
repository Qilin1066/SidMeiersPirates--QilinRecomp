#include "test_card.hpp"

#include <volk.h>

#include <algorithm>
#include <cstring>
#include <type_traits>

// (as in presenter.cpp: structures named by their sType alone, the rest zero)
#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif

namespace qilin::gfx {
namespace {

constexpr VkFormat kColor = VK_FORMAT_R8G8B8A8_UNORM, kDepth = VK_FORMAT_D32_SFLOAT;

// Everything of the image, from `from` to `to`.
void barrier(VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 after,
             VkAccessFlags2 wrote, VkPipelineStageFlags2 before, VkAccessFlags2 uses) {
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = after, b.srcAccessMask = wrote;
    b.dstStageMask = before, b.dstAccessMask = uses;
    b.oldLayout = from, b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {aspect, 0, 1, 0, 1};
    VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    d.imageMemoryBarrierCount = 1, d.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &d);
}

}  // namespace

struct TestCard::Objects {
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memory{};
    uint32_t made = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    bool pending = false, drawn = false;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory buffer_memory = VK_NULL_HANDLE;
    uint8_t* mapped = nullptr;
    VkImage color = VK_NULL_HANDLE, depth = VK_NULL_HANDLE;
    VkDeviceMemory color_memory = VK_NULL_HANDLE, depth_memory = VK_NULL_HANDLE;
    VkImageView color_view = VK_NULL_HANDLE, depth_view = VK_NULL_HANDLE;

    ~Objects() {
        if (!device) return;
        if (pending) (void)vkWaitForFences(device, 1, &fence, VK_TRUE, 2'000'000'000);  // (a lost device answers at once)
        vkDestroyImageView(device, color_view, nullptr), vkDestroyImageView(device, depth_view, nullptr);
        vkDestroyImage(device, color, nullptr), vkDestroyImage(device, depth, nullptr);
        vkDestroyBuffer(device, buffer, nullptr);
        vkFreeMemory(device, color_memory, nullptr), vkFreeMemory(device, depth_memory, nullptr), vkFreeMemory(device, buffer_memory, nullptr);
        vkDestroyFence(device, fence, nullptr);
        vkDestroyCommandPool(device, pool, nullptr);
    }

    bool allocate(const VkMemoryRequirements& req, VkMemoryPropertyFlags wanted, VkDeviceMemory* out) const {
        for (uint32_t k = 0; k < memory.memoryTypeCount; ++k) {
            if (!(req.memoryTypeBits & (1u << k)) || (memory.memoryTypes[k].propertyFlags & wanted) != wanted) continue;
            VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            info.allocationSize = req.size, info.memoryTypeIndex = k;
            if (vkAllocateMemory(device, &info, nullptr, out) == VK_SUCCESS) return true;
        }
        return false;
    }

    bool image(VkFormat format, VkImageUsageFlags usage, VkImageAspectFlags aspect, uint32_t width, uint32_t height, VkImage* out, VkDeviceMemory* at,
               VkImageView* view) const {
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = {width, height, 1};
        info.mipLevels = info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.usage = usage;
        if (vkCreateImage(device, &info, nullptr, out) != VK_SUCCESS) return false;
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(device, *out, &req);
        if (!allocate(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, at) || vkBindImageMemory(device, *out, *at, 0) != VK_SUCCESS) return false;
        VkImageViewCreateInfo v{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        v.image = *out;
        v.viewType = VK_IMAGE_VIEW_TYPE_2D;
        v.format = format;
        v.subresourceRange = {aspect, 0, 1, 0, 1};
        return vkCreateImageView(device, &v, nullptr, view) == VK_SUCCESS;
    }

    bool make(const Device& d, uint32_t width, uint32_t height) {
        device = static_cast<VkDevice>(d.device), queue = static_cast<VkQueue>(d.queue), made = d.made;
        vkGetPhysicalDeviceMemoryProperties(static_cast<VkPhysicalDevice>(d.physical_device), &memory);
        VkCommandPoolCreateInfo p{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        p.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        p.queueFamilyIndex = d.queue_family;
        if (vkCreateCommandPool(device, &p, nullptr, &pool) != VK_SUCCESS) return false;
        VkCommandBufferAllocateInfo a{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        a.commandPool = pool, a.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, a.commandBufferCount = 1;
        VkFenceCreateInfo f{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkAllocateCommandBuffers(device, &a, &cmd) != VK_SUCCESS || vkCreateFence(device, &f, nullptr, &fence) != VK_SUCCESS) return false;
        VkBufferCreateInfo b{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        b.size = VkDeviceSize(width) * height * 4;
        b.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        if (vkCreateBuffer(device, &b, nullptr, &buffer) != VK_SUCCESS) return false;
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(device, buffer, &req);
        void* at = nullptr;
        if (!allocate(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &buffer_memory) ||
            vkBindBufferMemory(device, buffer, buffer_memory, 0) != VK_SUCCESS || vkMapMemory(device, buffer_memory, 0, VK_WHOLE_SIZE, 0, &at) != VK_SUCCESS)
            return false;
        mapped = static_cast<uint8_t*>(at);
        return image(kColor, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT, width,
                     height, &color, &color_memory, &color_view) &&
               image(kDepth, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT,
                     width, height, &depth, &depth_memory, &depth_view);
    }
};

TestCard::TestCard(Presenter& presenter, uint32_t scale) : presenter_(presenter), scale_(std::max(scale, 1u)) {}
TestCard::~TestCard() = default;
void TestCard::let_go() { objects_.reset(); }

Image TestCard::picture(uint64_t frame) {
    Image im;
    im.width = kWidth, im.height = kHeight;
    im.rgba.resize(size_t(kWidth) * kHeight * 4);
    const auto fill = [&](uint32_t x, uint32_t y, uint32_t w, uint32_t h, float red, float green, float blue) {
        const uint8_t c[4] = {uint8_t(red * 255.0f + 0.5f), uint8_t(green * 255.0f + 0.5f), uint8_t(blue * 255.0f + 0.5f), 255};
        for (uint32_t row = y; row < std::min(y + h, kHeight); ++row)
            for (uint32_t k = x; k < std::min(x + w, kWidth); ++k) std::memcpy(&im.rgba[(size_t(row) * kWidth + k) * 4], c, 4);
    };
    fill(0, 0, kWidth, kHeight, 1, 1, 1);
    fill(2, 2, kWidth - 4, kHeight - 4, 0.08f, 0.08f, 0.10f);
    static const float kBars[7][3] = {{1, 1, 1}, {1, 1, 0}, {0, 1, 1}, {0, 1, 0}, {1, 0, 1}, {1, 0, 0}, {0, 0, 1}};
    for (uint32_t k = 0; k < 7; ++k) fill(40 + 80 * k, 60, 80, 200, kBars[k][0] * 0.75f, kBars[k][1] * 0.75f, kBars[k][2] * 0.75f);
    for (uint32_t k = 0; k < 16; ++k) fill(40 + 35 * k, 280, 35, 60, float(k) / 15.0f, float(k) / 15.0f, float(k) / 15.0f);
    for (uint32_t k = 0; k < 280; k += 2) fill(40 + k, 360, 1, 40, 1, 1, 1);  // single-pixel lines: scaling and smoothing show here
    fill(uint32_t(40 + frame % 560), 420, 8, 20, 1, 0.6f, 0.8f);
    return im;
}

Frame TestCard::draw(uint64_t frame) {
    const Device d = presenter_.device();
    if (!d.device) return {};
    const uint32_t width = kWidth * scale_, height = kHeight * scale_;
    if (!objects_ || objects_->made != d.made) {
        objects_ = std::make_unique<Objects>();
        if (!objects_->make(d, width, height)) return objects_.reset(), Frame{};
    }
    Objects& o = *objects_;
    const auto lost = [&](VkResult r, const char* what) {
        if (r == VK_ERROR_DEVICE_LOST) presenter_.lose(what);
        return r != VK_SUCCESS;
    };
    if (o.pending) {
        if (lost(vkWaitForFences(o.device, 1, &o.fence, VK_TRUE, UINT64_MAX), "the test card's fence")) return {};
        vkResetFences(o.device, 1, &o.fence);
        o.pending = false;
    }
    const Presenter::Scene scene = presenter_.scene();
    const bool small = scene.active && scene.width <= width && scene.height <= height;
    const uint32_t w = small ? scene.width : width, h = small ? scene.height : height;
    const Image card = picture(frame);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            // (The jitter: the picture moved by it, so looked up against it.)
            const float u = (float(x) + 0.5f - (small ? scene.jitter_x : 0)) * float(kWidth) / float(w);
            const float v = (float(y) + 0.5f - (small ? scene.jitter_y : 0)) * float(kHeight) / float(h);
            const size_t sx = size_t(std::clamp(u, 0.0f, float(kWidth - 1))), sy = size_t(std::clamp(v, 0.0f, float(kHeight - 1)));
            std::memcpy(o.mapped + (size_t(y) * width + x) * 4, &card.rgba[(sy * kWidth + sx) * 4], 4);
        }
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (lost(vkBeginCommandBuffer(o.cmd, &begin), "the test card's commands")) return {};
    constexpr VkPipelineStageFlags2 kReads = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    constexpr VkPipelineStageFlags2 kCopy = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    const auto was = [&](VkImageLayout home) { return o.drawn ? home : VK_IMAGE_LAYOUT_UNDEFINED; };
    barrier(o.cmd, o.color, VK_IMAGE_ASPECT_COLOR_BIT, was(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kReads,
            VK_ACCESS_2_NONE, kCopy, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    barrier(o.cmd, o.depth, VK_IMAGE_ASPECT_DEPTH_BIT, was(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kReads,
            VK_ACCESS_2_NONE, kCopy, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkBufferImageCopy r{};
    r.bufferRowLength = width;
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {w, h, 1};
    vkCmdCopyBufferToImage(o.cmd, o.buffer, o.color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    const VkClearDepthStencilValue half{0.5f, 0};
    const VkImageSubresourceRange all{VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    vkCmdClearDepthStencilImage(o.cmd, o.depth, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &half, 1, &all);
    barrier(o.cmd, o.color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, kCopy,
            VK_ACCESS_2_TRANSFER_WRITE_BIT, kReads, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    barrier(o.cmd, o.depth, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, kCopy,
            VK_ACCESS_2_TRANSFER_WRITE_BIT, kReads, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    if (lost(vkEndCommandBuffer(o.cmd), "the test card's commands")) return {};
    VkCommandBufferSubmitInfo cb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cb.commandBuffer = o.cmd;
    VkSubmitInfo2 info{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    info.commandBufferInfoCount = 1, info.pCommandBufferInfos = &cb;
    if (lost(vkQueueSubmit2(o.queue, 1, &info, o.fence), "the test card's submission")) return {};
    o.pending = o.drawn = true;

    const auto number = [](auto handle) {
        if constexpr (std::is_pointer_v<decltype(handle)>) return uint64_t(reinterpret_cast<uintptr_t>(handle));
        else return uint64_t(handle);
    };
    Frame f;
    f.image = number(o.color), f.view = number(o.color_view), f.format = uint32_t(kColor);
    f.width = width, f.height = height, f.scale_x = f.scale_y = scale_;
    f.depth_image = number(o.depth), f.depth_view = number(o.depth_view), f.depth_format = uint32_t(kDepth);
    return f;
}

}  // namespace qilin::gfx
