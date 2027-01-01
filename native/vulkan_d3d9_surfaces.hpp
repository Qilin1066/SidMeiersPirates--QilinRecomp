#pragma once

#include "vulkan_surface_store.hpp"
#include "win32_d3d9.hpp"

#include <functional>

namespace pirates::smoke {

class VulkanValidationLog;

struct VulkanD3d9Blit {
    VulkanSurfaceLease source;
    VulkanSurfaceLease destination;
    vk::ImageLayout source_layout;
    vk::ImageLayout destination_layout;
    VulkanSurfaceBlit work;
};

// Serial, synchronous surface work on graphics queue zero. Callers
// serialize access to the queue and keep the device alive. Submitted images
// must start UNDEFINED on first use or GENERAL if initialized, and finish GENERAL.
class VulkanD3d9TransferQueue {
public:
    VulkanD3d9TransferQueue(const vk::raii::Device& device, std::uint32_t queue_family);
    ~VulkanD3d9TransferQueue();
    [[nodiscard]] std::uint32_t submit(VulkanD3d9Blit blit, bool source_initialized, bool destination_initialized);
    [[nodiscard]] std::uint32_t copy_standalone_color(const VulkanSurface& source, const VulkanSurface& destination,
                                                      bool source_initialized, bool destination_initialized);
    [[nodiscard]] std::uint32_t clear_attachments(VulkanSurfaceLease color, VulkanSurfaceLease depth_stencil,
        bool color_initialized, bool depth_initialized, vk::ClearColorValue color_value = {},
        vk::ClearDepthStencilValue depth_value = {1.0f, 0});

private:
    friend class VulkanD3d9Surfaces;
    class DrawQueue;
    [[nodiscard]] std::uint32_t clear_attachments(VulkanSurfaceLease color, VulkanSurfaceLease depth_stencil,
        bool color_initialized, bool depth_initialized, vk::ClearColorValue color_value,
        vk::ClearDepthStencilValue depth_value, bool clear_stencil);
    template<class Vertex>
    [[nodiscard]] std::uint32_t draw_primitive_up(const vk::raii::PhysicalDevice& physical,
        const VulkanSurface& color, const VulkanSurface& depth, const std::array<const VulkanSurface*, 2>& textures,
        std::span<const Vertex> vertices, const Win32D3d9DrawState& state, bool opaque_color,
        const std::array<Win32D3d9TextureCombiner, 2>& combiners);
    [[nodiscard]] std::uint32_t initialize_opaque_color(const VulkanSurface& surface);
    [[nodiscard]] std::uint32_t read_color(const vk::raii::PhysicalDevice& physical, const VulkanSurface& surface,
                                           std::span<std::byte> pixels);
    [[nodiscard]] std::uint32_t write_bgra(const vk::raii::PhysicalDevice& physical, const VulkanSurface& surface,
                                           std::span<const std::byte> pixels, bool opaque, bool initialized = true);
    const vk::raii::Device& device_;
    vk::raii::Queue queue_;
    vk::raii::CommandPool pool_;
    std::uint32_t queue_family_;
    std::unique_ptr<DrawQueue> draw_queue_;
};

// No device/swapchain is created here. An injected
// scheduler supplies recording and retains submitted work through completion.
// Keep the physical and logical Vulkan devices alive through pending work.
class VulkanD3d9Surfaces final : public Win32D3d9Backend, public Win32D3d9DrawBackend,
                                 public Win32D3d9ExplicitClearBackend, public Win32D3d9TextureBackend,
                                 public Win32D3d9DualTextureBackend {
public:
    using Schedule = std::function<std::uint32_t(VulkanD3d9Blit)>;

    VulkanD3d9Surfaces(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                       Schedule schedule);
    VulkanD3d9Surfaces(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                       std::uint32_t transfer_queue_family);
    // Supply the opt-in result from creation of this exact logical device.
    VulkanD3d9Surfaces(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                       std::uint32_t transfer_queue_family, bool maintenance5_enabled);
    VulkanD3d9Surfaces(const VulkanD3d9Surfaces&) = delete;
    VulkanD3d9Surfaces& operator=(const VulkanD3d9Surfaces&) = delete;

    std::unique_ptr<Win32D3d9Surface> create_surface(const Win32D3d9SurfaceDesc& description) override;
    std::uint32_t stretch_rect(Win32D3d9Surface& source, Win32D3d9Surface& destination,
                               const Win32D3d9StretchRect& request) override;
    [[nodiscard]] bool supports_surface_format(std::uint32_t format, bool depth_stencil) const override;
    [[nodiscard]] bool supports_attachment_pair(std::uint32_t color, std::uint32_t depth) const override;
    std::optional<std::uint32_t> clear_attachment_pair(Win32D3d9Surface& color, Win32D3d9Surface& depth) override;
    std::optional<std::uint32_t> capture_frame(const Win32D3d9Surface& color, Win32D3d9Frame& frame) override;
    [[nodiscard]] bool supports_lockable_backbuffer(std::uint32_t format) const override;
    std::optional<std::uint32_t> upload_backbuffer(Win32D3d9Surface& color, std::span<const std::byte> bgra) override;
    std::uint32_t draw_primitive_up(Win32D3d9Surface& color, Win32D3d9Surface& depth,
        std::span<const Win32D3d9XyzrhwDiffuseVertex> vertices, const Win32D3d9DrawState& state) override;
    [[nodiscard]] bool supports_stage0_texture() const override;
    std::unique_ptr<Win32D3d9Surface> create_texture(std::uint32_t width, std::uint32_t height) override;
    std::uint32_t upload_texture(Win32D3d9Surface& texture, std::span<const std::byte> tight_bgra) override;
    std::uint32_t draw_primitive_up_texture(Win32D3d9Surface& color, Win32D3d9Surface& depth,
        const Win32D3d9Surface* stage0, std::span<const Win32D3d9XyzrhwDiffuseTextureVertex> vertices,
        const Win32D3d9DrawState& state, const Win32D3d9TextureCombiner& combiner) override;
    [[nodiscard]] bool supports_dual_texture() const override;
    std::uint32_t draw_primitive_up_dual_texture(Win32D3d9Surface& color, Win32D3d9Surface& depth,
        const std::array<const Win32D3d9Surface*, 2>& textures,
        std::span<const Win32D3d9XyzrhwDiffuseDualTextureVertex> vertices, const Win32D3d9DrawState& state,
        const std::array<Win32D3d9TextureCombiner, 2>& combiners) override;
    [[nodiscard]] bool supports_explicit_alpha_depth_clear(std::uint32_t depth_format) const override;
    std::uint32_t clear_explicit_alpha_depth(Win32D3d9Surface& color, Win32D3d9Surface& depth,
                                            std::uint32_t argb, float z, std::optional<std::uint8_t> stencil) override;
    // Acquire an image created by this backend. Keep its device alive through the lease.
    [[nodiscard]] VulkanSurfaceLease acquire_surface(const Win32D3d9Surface& surface) const;

private:
    template<class Vertex>
    std::uint32_t draw_up(Win32D3d9Surface& color, Win32D3d9Surface& depth,
        const std::array<const Win32D3d9Surface*, 2>& textures, std::span<const Vertex> vertices,
        const Win32D3d9DrawState& state, const std::array<Win32D3d9TextureCombiner, 2>& combiners);

    const vk::raii::PhysicalDevice& physical_;
    std::shared_ptr<VulkanSurfaceStore> store_;
    Schedule schedule_;
    std::unique_ptr<VulkanD3d9TransferQueue> transfer_queue_;
    bool maintenance5_enabled_{};
};

// Owns a headless Vulkan 1.3 device and its transfer queue for the lifetime of
// the guest bridge. The caller provides writable guest memory for the arena,
// binds Win32D3d9::imports(), and installs the result in Win32ThunkOptions.
[[nodiscard]] std::shared_ptr<Win32D3d9> make_vulkan_d3d9_bridge(
    std::uint32_t arena_address, std::uint32_t arena_size, std::shared_ptr<VulkanValidationLog> validation = {});
[[nodiscard]] std::shared_ptr<Win32D3d9> make_vulkan_d3d9_bridge(
    std::uint32_t arena_address, std::uint32_t arena_size, std::shared_ptr<VulkanValidationLog> validation,
    Win32D3d9FrameSink frame_sink);
[[nodiscard]] std::shared_ptr<Win32D3d9> make_vulkan_d3d9_bridge(
    std::uint32_t arena_address, std::uint32_t arena_size, std::shared_ptr<VulkanValidationLog> validation,
    Win32D3d9FrameSink frame_sink, std::optional<Win32D3d9HeadlessFullscreen> headless_fullscreen);

// Owns a headless Vulkan device and exposes precisely the configured virtual
// mode as both the sole enumerated mode and current mode, independent of GDI.
[[nodiscard]] std::shared_ptr<Win32D3d9> make_vulkan_d3d9_headless_fullscreen(
    std::uint32_t arena_address, std::uint32_t arena_size, std::shared_ptr<VulkanValidationLog> validation,
    Win32D3d9HeadlessFullscreen fullscreen, Win32D3d9FrameSink frame_sink);

} // namespace pirates::smoke
