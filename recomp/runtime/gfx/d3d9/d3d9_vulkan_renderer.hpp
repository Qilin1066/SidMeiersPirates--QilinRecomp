#pragma once

#include "d3d9_renderer.hpp"
#include "../gpu_work.hpp"

#include <vulkan/vulkan_raii.hpp>

#include <chrono>
#include <functional>
#include <string>
#include <string_view>

namespace pirates::d3d9 {

// Optional device features. Draws that need a missing one fail with a report that names it.
struct VulkanRendererFeatures {
    bool anisotropy{};
    bool fill_modes{};
    bool independent_blend{};
    bool clip_distances{};
    bool mirror_once{};
    bool custom_border_color{};
    bool border_swizzle{};     // Without these two a border takes the nearest of Vulkan's own colors.
    std::uint32_t custom_borders{}; // So many samplers may have a custom color at once.
    bool optional_formats{true};    // Those of D3D9's that Vulkan leaves to the device. Else never asked for.
    std::uint32_t stride_alignment{1}; // Of vertex buffers. Others are converted.
    bool precise_occlusion{};  // Else a count is zero or anything above.
    bool default_point_size{}; // maintenance5: point lists may omit PointSize.
    bool block_textures{};     // BC1 to BC3. Else DXT textures are decoded, at four to eight times the memory.
};

struct VulkanRendererDevice {
    vk::raii::Device device;
    VulkanRendererFeatures features;
};

struct VulkanRendererOptions {
    VulkanRendererFeatures features{};
    // Receives one line for each distinct refused operation. Standard error if empty.
    std::function<void(std::string_view)> report{};
    // Of the same device, shared with others and kept between runs. The renderer makes its own if null.
    vk::PipelineCache pipeline_cache{};
    // Told after each second of a wait for the graphics card; after thirty the renderer is lost.
    std::function<void(std::uint32_t)> waiting{};
};

// What someone else who works on the same device needs of it.
struct VulkanDeviceAdditions {
    std::span<const char* const> extensions;
    void* next{}; // Feature structures, none of them Vulkan 1.0's to 1.3's or those this renderer enables itself.
    bool terminate_invocation{};
    bool storage_read_without_format{};
    bool storage_write_without_format{};
    bool storage_extended_formats{};
};

// A render target whose drawing was submitted. The views stay valid as long as the image does.
struct VulkanFinishedImage {
    vk::Image image;
    vk::ImageView view; // Sampled: the color, or the depth aspect alone.
    vk::Format format{};
    vk::Extent2D extent;
    vk::ImageLayout layout{};
};

struct VulkanFinishedFrame {
    VulkanFinishedImage color;
    VulkanFinishedImage depth; // A null view if the device cannot sample the format.
    std::array<VulkanFinishedImage, 2> more; // As asked for.
    vk::Semaphore timeline;    // Signalled with this value once the work is done, for waits outside the queue.
    std::uint64_t value{};
};

struct VulkanRendererStatistics {
    std::uint64_t draws{};
    std::uint64_t submissions{};
    std::uint64_t rendering_passes{};
    std::uint64_t pipelines{};
    std::uint64_t cached_buffers{};
    std::uint64_t streamed_bytes{}; // Everything copied into upload memory.
    qilin::gfx::GpuWork work;
    double card_ms{}; // The graphics card's time in the submissions that are done, by its clock.
};

// Dynamic rendering, synchronization2 and timeline semaphores are required.
[[nodiscard]] bool supports_vulkan_renderer(const vk::raii::PhysicalDevice& physical);
[[nodiscard]] VulkanRendererDevice create_vulkan_renderer_device(const vk::raii::PhysicalDevice& physical,
                                                                 std::uint32_t queue_family,
                                                                 std::span<const char* const> extensions = {});
[[nodiscard]] VulkanRendererDevice create_vulkan_renderer_device(const vk::raii::PhysicalDevice& physical,
                                                                 std::uint32_t queue_family,
                                                                 const VulkanDeviceAdditions& additions);

// Uses queue zero of the family; the caller serializes access to it. The physical device and device must outlive
// the renderer and all its images, and the device must come from create_vulkan_renderer_device or enable the same.
[[nodiscard]] std::unique_ptr<Renderer> make_vulkan_renderer(const vk::raii::PhysicalDevice& physical,
                                                             const vk::raii::Device& device,
                                                             std::uint32_t queue_family,
                                                             VulkanRendererOptions options);
// The same, with something that the images keep alive, such as the device's owner.
[[nodiscard]] std::unique_ptr<Renderer> make_vulkan_renderer(std::shared_ptr<void> owner,
                                                             const vk::raii::PhysicalDevice& physical,
                                                             const vk::raii::Device& device,
                                                             std::uint32_t queue_family,
                                                             VulkanRendererOptions options);

// Submits everything recorded so far and hands level zero of a flat color target, its depth image if there is one and
// two more such targets, each if there is one, to other work on the same queue. Returns the D3D9 result.
// Both are in a read-only layout (the color eShaderReadOnlyOptimal, the depth eDepthStencilReadOnlyOptimal), with
// every write visible to sampled reads of the fragment and compute stages of whatever is submitted next. The user
// must leave them in those layouts, with its own writes visible to the same. The renderer may then draw on.
// `spent`, where `depth` is null: the depth image the color was drawn with. Nobody asks for it again, so it needn't
// reach memory. That is a guess (D3D9 keeps it from frame to frame), made only once several frames in a row began by
// clearing all of it; if one doesn't after all, that is reported and every depth image is stored from then on.
// The functions here throw std::bad_cast for another kind of renderer.
[[nodiscard]] std::uint32_t finish_vulkan_frame(Renderer& renderer, const ImageView& color,
                                                const std::shared_ptr<Image>& depth, VulkanFinishedFrame& frame,
                                                const std::array<ImageView, 2>& more = {},
                                                const std::shared_ptr<Image>& spent = {});
// Whether finish_vulkan_frame will be asked for depth. Not, as from the start: where the device has lazily allocated
// memory, depth images made or cleared from now on stay in the card's tiles and take none.
void sample_vulkan_depth(Renderer& renderer, bool sampled);
[[nodiscard]] VulkanRendererStatistics vulkan_renderer_statistics(const Renderer& renderer);
[[nodiscard]] bool vulkan_renderer_lost(const Renderer& renderer);
void lose_vulkan_renderer(Renderer& renderer); // For tests: as if the device were lost now.
// Leaves the pipelines that prepare_pipelines still has to make, and waits for the one under way.
void stop_preparing_pipelines(Renderer& renderer, std::chrono::milliseconds limit);

} // namespace pirates::d3d9
