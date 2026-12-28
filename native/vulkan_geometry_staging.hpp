#pragma once

#include <vulkan/vulkan_raii.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

namespace pirates::smoke {

struct UploadedGeometry {
    vk::Buffer buffer;
    vk::DeviceSize vertex_offset;
    vk::DeviceSize index_offset;
};

// Use from one submission thread. The Vulkan device and graphics queue must outlive the staging object.
// Destruction waits for submitted frames, so any external semaphore waits must be satisfiable.
class DynamicGeometryStaging {
public:
    DynamicGeometryStaging(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                           const vk::raii::Queue& queue, std::uint32_t queue_family,
                           std::uint32_t frames_in_flight, std::size_t initial_capacity);
    ~DynamicGeometryStaging();
    DynamicGeometryStaging(const DynamicGeometryStaging&) = delete;
    DynamicGeometryStaging& operator=(const DynamicGeometryStaging&) = delete;

    // A busy slot returns no index. Capacity can grow here, before any uploaded ranges exist.
    [[nodiscard]] std::optional<std::uint32_t> begin_frame(std::size_t required_capacity = 0);
    [[nodiscard]] std::size_t frame_capacity() const;
    [[nodiscard]] const vk::raii::CommandBuffer& command() const;

    // Record outside a render pass. Budget each vertex and index span rounded up to four bytes.
    // Ranges remain valid until this frame slot is discarded or begun again.
    [[nodiscard]] UploadedGeometry upload(std::span<const std::byte> vertices, std::span<const std::byte> indices = {});
    void submit(std::span<const vk::SemaphoreSubmitInfo> waits = {}, std::span<const vk::SemaphoreSubmitInfo> signals = {});
    void discard_frame() noexcept;
    [[nodiscard]] bool wait_for_frame(std::uint32_t slot, std::uint64_t timeout_ns) const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pirates::smoke
