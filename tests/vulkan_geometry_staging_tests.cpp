#include "vulkan_geometry_staging.hpp"
#include "vulkan_smoke.hpp"

#include <array>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace {

using namespace pirates::smoke;

constexpr std::uint64_t timeout = 5'000'000'000;
constexpr std::size_t payload_size = 20;
constexpr std::size_t extra_size = 64;
constexpr std::size_t readback_size = payload_size + extra_size;
constexpr std::array<std::uint16_t, 3> indices{2, 0, 1};

void require(bool condition, const char* description) {
    if (!condition) {
        throw std::runtime_error(description);
    }
}

struct Readback {
    vk::raii::DeviceMemory memory;
    vk::raii::Buffer buffer;
};

Readback make_readback(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device) {
    auto buffer = device.createBuffer(vk::BufferCreateInfo{
        .size = readback_size, .usage = vk::BufferUsageFlagBits::eTransferDst,
    });
    const auto requirements = buffer.getMemoryRequirements();
    const auto properties = physical.getMemoryProperties();
    constexpr auto host = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
    for (std::uint32_t index = 0; index < properties.memoryTypeCount; ++index) {
        if ((requirements.memoryTypeBits & (1u << index)) &&
            (properties.memoryTypes[index].propertyFlags & host) == host) {
            auto memory = device.allocateMemory(vk::MemoryAllocateInfo{
                .allocationSize = requirements.size, .memoryTypeIndex = index,
            });
            buffer.bindMemory(*memory, 0);
            return {std::move(memory), std::move(buffer)};
        }
    }
    throw std::runtime_error("No coherent Vulkan readback memory");
}

vk::Buffer upload_payload(DynamicGeometryStaging& staging, const Readback& readback, std::uint32_t key,
                          std::span<const std::byte> extra = {}) {
    const std::array vertices{key, key + 1};
    const auto geometry = staging.upload(std::as_bytes(std::span(vertices)), std::as_bytes(std::span(indices)));
    const auto tail = staging.upload(std::as_bytes(std::span(&key, 1)));
    require(geometry.buffer == tail.buffer && geometry.vertex_offset == 0 && geometry.index_offset == 8 &&
                tail.vertex_offset == 16 && tail.index_offset == payload_size,
            "Mismatched geometry offsets or padding");
    if (!extra.empty()) {
        require(staging.upload(extra).vertex_offset == payload_size, "Expanded upload used the wrong offset");
    }

    const auto& command = staging.command();
    const vk::MemoryBarrier2 read{
        .srcStageMask = vk::PipelineStageFlagBits2::eCopy, .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eCopy, .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
    };
    command.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &read});
    const vk::BufferCopy2 copy{.size = payload_size + extra.size()};
    command.copyBuffer2(vk::CopyBufferInfo2{
        .srcBuffer = geometry.buffer, .dstBuffer = *readback.buffer, .regionCount = 1, .pRegions = &copy,
    });
    const vk::MemoryBarrier2 host{
        .srcStageMask = vk::PipelineStageFlagBits2::eCopy, .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eHost, .dstAccessMask = vk::AccessFlagBits2::eHostRead,
    };
    command.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &host});
    return geometry.buffer;
}

void check_readback(const Readback& readback, std::uint32_t key, std::span<const std::byte> extra = {}) {
    std::array<std::byte, readback_size> expected{};
    const std::array vertices{key, key + 1};
    std::memcpy(expected.data(), vertices.data(), sizeof(vertices));
    std::memcpy(expected.data() + 8, indices.data(), sizeof(indices));
    std::memcpy(expected.data() + 16, &key, sizeof(key));
    if (!extra.empty()) {
        std::memcpy(expected.data() + payload_size, extra.data(), extra.size());
    }
    const auto size = payload_size + extra.size();
    const bool equal = std::memcmp(readback.memory.mapMemory(0, size), expected.data(), size) == 0;
    readback.memory.unmapMemory();
    require(equal, "Vulkan vertex/index data or alignment padding changed in transit");
}

struct Gate {
    const vk::raii::Device& device;
    vk::Semaphore semaphore;
    std::uint64_t value{};

    void signal(std::uint64_t next) {
        device.signalSemaphore(vk::SemaphoreSignalInfo{.semaphore = semaphore, .value = next});
        value = next;
    }

    ~Gate() {
        // Release queued work before the staging destructor waits for any remaining fences.
        if (value < 2) {
            try {
                signal(2);
            } catch (const vk::SystemError&) {}
        }
    }
};

void check_ring(const vk::raii::PhysicalDevice& physical, std::uint32_t family) {
    constexpr float priority = 1;
    const vk::DeviceQueueCreateInfo queue_info{
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority,
    };
    vk::PhysicalDeviceVulkan12Features timeline{.timelineSemaphore = VK_TRUE};
    const vk::PhysicalDeviceVulkan13Features sync{.pNext = &timeline, .synchronization2 = VK_TRUE};
    const auto device = physical.createDevice(vk::DeviceCreateInfo{
        .pNext = &sync, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info,
    });
    const auto queue = device.getQueue(family, 0);
    const vk::SemaphoreTypeCreateInfo timeline_info{.semaphoreType = vk::SemaphoreType::eTimeline};
    const auto semaphore = device.createSemaphore(vk::SemaphoreCreateInfo{.pNext = &timeline_info});
    const auto first = make_readback(physical, device);
    const auto second = make_readback(physical, device);
    const auto grown = make_readback(physical, device);
    DynamicGeometryStaging staging(physical, device, queue, family, 2, 32);
    Gate gate{device, *semaphore};

    require(staging.begin_frame() == 0 && staging.frame_capacity() == 32, "Wrong initial slot or capacity");
    bool rejected = false;
    try {
        const std::array<std::byte, 33> too_large{};
        static_cast<void>(staging.upload(too_large));
    } catch (const std::length_error&) {
        rejected = true;
    }
    require(rejected, "Over-capacity upload was accepted");
    const auto initial = upload_payload(staging, first, 100);
    const vk::SemaphoreSubmitInfo first_wait{
        .semaphore = *semaphore, .value = 1, .stageMask = vk::PipelineStageFlagBits2::eAllCommands,
    };
    staging.submit(std::span(&first_wait, 1));

    require(staging.begin_frame() == 1, "Second slot was skipped");
    const auto separate = upload_payload(staging, second, 200);
    require(initial != separate, "Frame slots share their device-local storage");
    auto second_wait = first_wait;
    second_wait.value = 2;
    staging.submit(std::span(&second_wait, 1));
    require(!staging.begin_frame(128) && !staging.wait_for_frame(0, 0) && !staging.wait_for_frame(1, 0),
            "Wrapped into a frame whose fence is still unsignaled");

    gate.signal(1);
    require(staging.wait_for_frame(0, timeout) && !staging.wait_for_frame(1, 0),
            "Retiring one frame affected the other slot");
    check_readback(first, 100);
    require(staging.begin_frame(128) == 0 && staging.frame_capacity() == 128, "Retired slot did not grow");
    std::array<std::byte, extra_size> extra{};
    extra.fill(std::byte{0xA7});
    require(upload_payload(staging, grown, 300, extra) != initial, "Slot growth retained the undersized device buffer");
    staging.submit();
    require(!staging.begin_frame(), "Reused the second slot before it had retired");

    gate.signal(2);
    require(staging.wait_for_frame(1, timeout) && staging.wait_for_frame(0, timeout), "Reused work timed out");
    check_readback(second, 200);
    check_readback(grown, 300, extra);
    require(staging.begin_frame() == 1 && staging.frame_capacity() == 32, "Slot capacity grew outside the selected slot");
    const std::array vertices{400u, 401u};
    require(staging.upload(std::as_bytes(std::span(vertices))).buffer == separate,
            "Reused slot allocated a replacement buffer");
    staging.discard_frame();
    require(staging.begin_frame() == 1, "Discarding a frame advanced the ring");
    require(staging.upload(std::as_bytes(std::span(vertices))).vertex_offset == 0,
            "Discarding a frame retained its upload offset");
    staging.discard_frame();

    const std::array readbacks{make_readback(physical, device), make_readback(physical, device),
                               make_readback(physical, device)};
    DynamicGeometryStaging triple(physical, device, queue, family, 3, 32);
    for (std::uint32_t round = 0; round < 12; ++round) {
        const auto extra_for = [&](std::uint32_t slot) {
            return (round + slot) % 4 == 0 ? std::span<const std::byte>(extra) : std::span<const std::byte>{};
        };
        const auto first_key = 500u + round * 3;
        for (std::uint32_t slot = 0; slot < readbacks.size(); ++slot) {
            const auto tail = extra_for(slot);
            require(triple.begin_frame(payload_size + tail.size()) == slot, "Triple-buffered staging reused the wrong slot");
            static_cast<void>(upload_payload(triple, readbacks[slot], first_key + slot, tail));
            triple.submit();
        }
        for (std::uint32_t slot = 0; slot < readbacks.size(); ++slot) {
            require(triple.wait_for_frame(slot, timeout), "Triple-buffered staging readback timed out");
            check_readback(readbacks[slot], first_key + slot, extra_for(slot));
        }
    }
}

void verify_geometry(VulkanValidationLog& validation) {
    const VulkanLoader loader;
    const auto instance = loader.create_instance({}, nullptr, &validation);
    const auto messenger = validation.watch(instance);
    for (const auto& physical : instance.enumeratePhysicalDevices()) {
        if (physical.getProperties().apiVersion < VK_API_VERSION_1_3) {
            continue;
        }
        const auto features = physical.getFeatures2<
            vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan12Features, vk::PhysicalDeviceVulkan13Features>();
        if (!features.get<vk::PhysicalDeviceVulkan12Features>().timelineSemaphore ||
            !features.get<vk::PhysicalDeviceVulkan13Features>().synchronization2) {
            continue;
        }
        const auto families = physical.getQueueFamilyProperties();
        for (std::uint32_t family = 0; family < families.size(); ++family) {
            if (families[family].queueFlags & vk::QueueFlagBits::eGraphics) {
                check_ring(physical, family);
                return;
            }
        }
    }
    throw std::runtime_error("No Vulkan 1.3 graphics adapter with timeline semaphores and synchronization2");
}

} // namespace

int main() {
    try {
        VulkanValidationLog validation;
        verify_geometry(validation);
        validation.require_clean();
        std::puts("PASS: timeline-gated wrap, growth, discard, and 36 three-slot vertex/index readbacks");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
