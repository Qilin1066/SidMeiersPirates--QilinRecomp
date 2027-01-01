// What the renderer gives FSR 3's upscaler beyond its own frame
// (docs/graphics.md, "FSR 3"): the motion vectors made from the depth buffer
// and the camera's reprojection (fsr3_motion.comp), and the image the
// upscaler writes the whole frame into.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "volk.h"

namespace qilin::gfx::fsr3 {

class Inputs {
public:
    // False (with the reason) where the device can't: RG16F, R8, R32F and RGBA8
    // storage images.
    bool init(VkPhysicalDevice gpu, VkDevice device, VkPipelineCache cache, uint32_t slots, std::string* why);
    void destroy();
    // The motion image at the render size and the output at the display
    // size: true when they must be made (again), which the caller does with
    // the device idle (make_images, recorded into cmd).
    bool needs_images(uint32_t render_w, uint32_t render_h, uint32_t out_w, uint32_t out_h) const;
    // What the output is made in, from the next images on: RGBA8, or RGBA16F for a picture with more than 8 bits a colour.
    void set_output(VkFormat format) { output_format_ = format; }
    VkFormat output_format() const { return made_format_; }
    bool has_images() const { return motion_.image || output_.image; }
    void drop_images() { drop(motion_), drop(reactive_), drop(movers_[0]), drop(movers_[1]), drop(output_); }  // with the device idle
    bool make_images(VkCommandBuffer cmd, uint32_t render_w, uint32_t render_h, uint32_t out_w, uint32_t out_h);
    // The motion vectors, into the motion image (left in GENERAL, the
    // writes made visible to compute): `depth` the depth aspect's view, in
    // DEPTH_STENCIL_READ_ONLY_OPTIMAL or GENERAL as `depth_layout` says;
    // `rows` the reprojection, row major, render pixels (none: no motion).
    // `moved` and `cover`: Frame::motion_view and cover_view, or none. True:
    // the reactive image was made from them. `again`: the last frame's history
    // is good.
    bool motion(VkCommandBuffer cmd, uint32_t slot, VkImageView depth, VkImageLayout depth_layout, const float* rows, float jitter_x,
                float jitter_y, VkImageView moved, VkImageView cover, bool again);

    VkImageView motion_view() const { return motion_.view; }
    VkImageView reactive_view() const { return reactive_.view; }
    VkImage motion_image() const { return motion_.image; }
    VkImage output_image() const { return output_.image; }
    VkImageView output_view() const { return output_.view; }

private:
    struct Image {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        uint32_t width = 0, height = 0;
    };
    bool make(Image& im, VkFormat format, VkImageUsageFlags usage, uint32_t w, uint32_t h);
    void drop(Image& im);

    VkDevice device_ = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memory_{};
    VkSampler sampler_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
    std::vector<VkDescriptorSet> sets_;  // one for each submission slot
    Image motion_, reactive_, output_;
    VkFormat output_format_ = VK_FORMAT_R8G8B8A8_UNORM, made_format_ = VK_FORMAT_UNDEFINED;
    Image movers_[2];  // the depth of what moved by itself, of this frame and the last in turn
    uint32_t mover_ = 0;
    float last_jitter_[2] = {};
    bool moved_before_ = false;  // the last frame wrote its
};

// The fragment shader of the motion of things that move on their own
// (fsr3_object_motion.frag; the renderer draws them): its SPIR-V and size.
const uint32_t* object_motion_shader(size_t* bytes);

}  // namespace qilin::gfx::fsr3
