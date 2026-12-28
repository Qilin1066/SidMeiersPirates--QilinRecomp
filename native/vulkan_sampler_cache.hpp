#pragma once

#include "vulkan_resource_cache.hpp"

#include <vulkan/vulkan_raii.hpp>

#include <cstddef>
#include <memory>

namespace pirates::smoke {

// Vulkan core samplers with normalized coordinates and a standard border color.
struct SamplerState {
    vk::Filter mag_filter{vk::Filter::eNearest};
    vk::Filter min_filter{vk::Filter::eNearest};
    vk::SamplerMipmapMode mipmap_mode{vk::SamplerMipmapMode::eNearest};
    vk::SamplerAddressMode address_u{vk::SamplerAddressMode::eRepeat};
    vk::SamplerAddressMode address_v{vk::SamplerAddressMode::eRepeat};
    vk::SamplerAddressMode address_w{vk::SamplerAddressMode::eRepeat};
    float lod_bias{};
    bool anisotropy{};
    float max_anisotropy{1};
    bool compare{};
    vk::CompareOp compare_op{vk::CompareOp::eAlways};
    float min_lod{};
    float max_lod{VK_LOD_CLAMP_NONE};
    vk::BorderColor border{vk::BorderColor::eFloatTransparentBlack};

    bool operator==(const SamplerState&) const = default;
};

// One render thread owns a cache per device. The device must outlive the cache and all leases.
class SamplerCache {
public:
    using Lease = std::shared_ptr<const vk::raii::Sampler>;

    // Pass whether samplerAnisotropy was enabled when the logical device was created.
    SamplerCache(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                 bool anisotropy_enabled = false, std::size_t capacity = 32);

    // Retain the lease while descriptors or pending submissions can still reference the sampler.
    [[nodiscard]] Lease acquire(const SamplerState& state);

private:
    struct StateHash {
        std::size_t operator()(const SamplerState& state) const noexcept;
    };

    const vk::raii::Device& device_;
    bool anisotropy_enabled_;
    VulkanResourceCache<SamplerState, Lease, StateHash> entries_;
    float max_lod_bias_;
    float max_anisotropy_;
};

} // namespace pirates::smoke
