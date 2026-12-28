#include "vulkan_geometry_staging.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

namespace pirates::smoke {
namespace {

constexpr std::size_t copy_alignment = 4;

std::size_t aligned_size(std::size_t size) {
    if (size > std::numeric_limits<std::size_t>::max() - (copy_alignment - 1)) {
        throw std::length_error("Geometry staging size overflows");
    }
    return (size + copy_alignment - 1) & ~(copy_alignment - 1);
}

struct BoundBuffer {
    vk::raii::DeviceMemory memory;
    vk::raii::Buffer buffer;
};

BoundBuffer create_buffer(const vk::PhysicalDeviceMemoryProperties& properties, const vk::raii::Device& device,
                          vk::DeviceSize size, vk::BufferUsageFlags usage, vk::MemoryPropertyFlags flags) {
    auto buffer = device.createBuffer(vk::BufferCreateInfo{.size = size, .usage = usage});
    const auto requirements = buffer.getMemoryRequirements();
    for (std::uint32_t index = 0; index < properties.memoryTypeCount; ++index) {
        if ((requirements.memoryTypeBits & (1u << index)) &&
            (properties.memoryTypes[index].propertyFlags & flags) == flags) {
            auto memory = device.allocateMemory(vk::MemoryAllocateInfo{
                .allocationSize = requirements.size, .memoryTypeIndex = index,
            });
            buffer.bindMemory(*memory, 0);
            return {std::move(memory), std::move(buffer)};
        }
    }
    throw std::runtime_error("No suitable Vulkan memory type for geometry staging");
}

struct GeometryBuffers {
    BoundBuffer staging;
    BoundBuffer device_local;
    std::size_t capacity;
    std::byte* mapped;

    GeometryBuffers(const vk::PhysicalDeviceMemoryProperties& properties, const vk::raii::Device& device,
                    std::size_t size)
        : staging(create_buffer(properties, device, size, vk::BufferUsageFlagBits::eTransferSrc,
                                vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent)),
          device_local(create_buffer(properties, device, size,
                                      vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eTransferSrc |
                                          vk::BufferUsageFlagBits::eVertexBuffer | vk::BufferUsageFlagBits::eIndexBuffer,
                                      vk::MemoryPropertyFlagBits::eDeviceLocal)),
          capacity(size), mapped(static_cast<std::byte*>(staging.memory.mapMemory(0, size))) {}
    ~GeometryBuffers() { staging.memory.unmapMemory(); }
};

struct FrameSlot {
    vk::raii::CommandPool pool;
    vk::raii::CommandBuffer command{nullptr};
    vk::raii::Fence finished;
    std::unique_ptr<GeometryBuffers> buffers;
    bool pending{};

    FrameSlot(const vk::raii::Device& device, std::uint32_t family)
        : pool(device.createCommandPool(vk::CommandPoolCreateInfo{.queueFamilyIndex = family})),
          finished(device.createFence({})) {
        auto commands = device.allocateCommandBuffers(vk::CommandBufferAllocateInfo{
            .commandPool = *pool, .commandBufferCount = 1,
        });
        command = std::move(commands.front());
    }
};

void write_bytes(std::byte* destination, std::span<const std::byte> source, std::size_t reserved) {
    if (!source.empty()) {
        std::memcpy(destination, source.data(), source.size());
        std::memset(destination + source.size(), 0, reserved - source.size());
    }
}

} // namespace

class DynamicGeometryStaging::Impl {
public:
    Impl(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device, const vk::raii::Queue& queue,
         std::uint32_t family, std::uint32_t frames, std::size_t initial_capacity)
        : properties_(physical.getMemoryProperties()), device_(device), queue_(queue),
          initial_capacity_(aligned_size(initial_capacity)) {
        if (frames == 0 || initial_capacity == 0) {
            throw std::invalid_argument("Geometry staging requires a nonempty frame ring and a positive capacity");
        }
        slots_.reserve(frames);
        for (std::uint32_t index = 0; index < frames; ++index) {
            slots_.emplace_back(device_, family);
        }
    }

    ~Impl() {
        try {
            for (const auto& slot : slots_) {
                if (slot.pending) {
                    static_cast<void>(device_.waitForFences(*slot.finished, VK_TRUE,
                                                            std::numeric_limits<std::uint64_t>::max()));
                }
            }
        } catch (const vk::DeviceLostError&) {
            // The lost device cannot execute more work using these resources.
        }
    }

    std::optional<std::uint32_t> begin_frame(std::size_t required_capacity) {
        if (active_) {
            throw std::logic_error("A geometry staging frame is already recording");
        }
        auto& slot = slots_[next_];
        if (slot.pending && slot.finished.getStatus() != vk::Result::eSuccess) {
            return std::nullopt;
        }

        const auto required = std::max(initial_capacity_, aligned_size(required_capacity));
        const auto capacity = slot.buffers ? slot.buffers->capacity : 0;
        slot.pool.reset({});
        if (capacity < required) {
            const auto doubled = capacity <= std::numeric_limits<std::size_t>::max() / 2 ? capacity * 2 : capacity;
            slot.buffers = std::make_unique<GeometryBuffers>(properties_, device_, std::max(doubled, required));
        }
        slot.command.begin(vk::CommandBufferBeginInfo{.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        slot.pending = false;
        cursor_ = 0;
        active_ = next_;
        return active_;
    }

    UploadedGeometry upload(std::span<const std::byte> vertices, std::span<const std::byte> indices) {
        const auto& slot = active_slot();
        if (vertices.empty()) {
            throw std::invalid_argument("Geometry staging requires vertices");
        }
        const auto vertex_size = aligned_size(vertices.size());
        const auto index_size = aligned_size(indices.size());
        const auto available = slot.buffers->capacity - cursor_;
        if (vertex_size > available || index_size > available - vertex_size) {
            throw std::length_error("Geometry staging frame exceeds its reserved capacity");
        }
        const auto offset = cursor_;
        const auto index_offset = offset + vertex_size;
        const auto size = vertex_size + index_size;
        write_bytes(slot.buffers->mapped + offset, vertices, vertex_size);
        write_bytes(slot.buffers->mapped + index_offset, indices, index_size);

        const auto destination = *slot.buffers->device_local.buffer;
        const vk::BufferCopy2 copy{.srcOffset = offset, .dstOffset = offset, .size = size};
        slot.command.copyBuffer2(vk::CopyBufferInfo2{
            .srcBuffer = *slot.buffers->staging.buffer, .dstBuffer = destination, .regionCount = 1, .pRegions = &copy,
        });
        const vk::BufferMemoryBarrier2 barrier{
            .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eVertexAttributeInput | vk::PipelineStageFlagBits2::eIndexInput,
            .dstAccessMask = vk::AccessFlagBits2::eVertexAttributeRead | vk::AccessFlagBits2::eIndexRead,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = destination, .offset = offset, .size = size,
        };
        slot.command.pipelineBarrier2(vk::DependencyInfo{.bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &barrier});
        cursor_ += size;
        return {destination, offset, index_offset};
    }

    void submit(std::span<const vk::SemaphoreSubmitInfo> waits, std::span<const vk::SemaphoreSubmitInfo> signals) {
        auto& slot = slots_[active_index()];
        constexpr auto max_semaphores = std::numeric_limits<std::uint32_t>::max();
        if (waits.size() > max_semaphores || signals.size() > max_semaphores) {
            throw std::length_error("Too many geometry staging semaphores");
        }
        active_.reset();
        slot.command.end();
        device_.resetFences(*slot.finished);
        const vk::CommandBufferSubmitInfo command{.commandBuffer = *slot.command};
        queue_.submit2(vk::SubmitInfo2{
            .waitSemaphoreInfoCount = static_cast<std::uint32_t>(waits.size()), .pWaitSemaphoreInfos = waits.data(),
            .commandBufferInfoCount = 1, .pCommandBufferInfos = &command,
            .signalSemaphoreInfoCount = static_cast<std::uint32_t>(signals.size()), .pSignalSemaphoreInfos = signals.data(),
        }, *slot.finished);
        slot.pending = true;
        next_ = (next_ + 1) % static_cast<std::uint32_t>(slots_.size());
    }

    void discard_frame() noexcept { active_.reset(); }

    const FrameSlot& active_slot() const { return slots_[active_index()]; }

    bool wait_for_frame(std::uint32_t index, std::uint64_t timeout_ns) const {
        const auto& slot = slots_.at(index);
        return !slot.pending || device_.waitForFences(*slot.finished, VK_TRUE, timeout_ns) == vk::Result::eSuccess;
    }

private:
    std::uint32_t active_index() const {
        if (!active_) {
            throw std::logic_error("No geometry staging frame is recording");
        }
        return *active_;
    }

    vk::PhysicalDeviceMemoryProperties properties_;
    const vk::raii::Device& device_;
    const vk::raii::Queue& queue_;
    std::size_t initial_capacity_;
    std::vector<FrameSlot> slots_;
    std::optional<std::uint32_t> active_;
    std::uint32_t next_{};
    std::size_t cursor_{};
};

DynamicGeometryStaging::DynamicGeometryStaging(const vk::raii::PhysicalDevice& physical,
                                               const vk::raii::Device& device, const vk::raii::Queue& queue,
                                               std::uint32_t queue_family, std::uint32_t frames_in_flight,
                                               std::size_t initial_capacity)
    : impl_(std::make_unique<Impl>(physical, device, queue, queue_family, frames_in_flight, initial_capacity)) {}

DynamicGeometryStaging::~DynamicGeometryStaging() = default;

std::optional<std::uint32_t> DynamicGeometryStaging::begin_frame(std::size_t required_capacity) {
    return impl_->begin_frame(required_capacity);
}

std::size_t DynamicGeometryStaging::frame_capacity() const { return impl_->active_slot().buffers->capacity; }

const vk::raii::CommandBuffer& DynamicGeometryStaging::command() const { return impl_->active_slot().command; }

UploadedGeometry DynamicGeometryStaging::upload(std::span<const std::byte> vertices, std::span<const std::byte> indices) {
    return impl_->upload(vertices, indices);
}

void DynamicGeometryStaging::submit(std::span<const vk::SemaphoreSubmitInfo> waits,
                                   std::span<const vk::SemaphoreSubmitInfo> signals) {
    impl_->submit(waits, signals);
}

void DynamicGeometryStaging::discard_frame() noexcept { impl_->discard_frame(); }

bool DynamicGeometryStaging::wait_for_frame(std::uint32_t slot, std::uint64_t timeout_ns) const {
    return impl_->wait_for_frame(slot, timeout_ns);
}

} // namespace pirates::smoke
