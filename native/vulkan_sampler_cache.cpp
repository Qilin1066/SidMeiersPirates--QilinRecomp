#include "vulkan_sampler_cache.hpp"

#include <cmath>
#include <stdexcept>

namespace pirates::smoke {
namespace {

SamplerState normalize(SamplerState state) {
    if (!state.anisotropy) {
        state.max_anisotropy = 1;
    }
    if (!state.compare) {
        state.compare_op = vk::CompareOp::eAlways;
    }
    constexpr auto border = vk::SamplerAddressMode::eClampToBorder;
    if (state.address_u != border && state.address_v != border && state.address_w != border) {
        state.border = vk::BorderColor::eFloatTransparentBlack;
    }
    return state;
}

} // namespace

SamplerCache::SamplerCache(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                           bool anisotropy_enabled, std::size_t capacity)
    : device_(device), anisotropy_enabled_(anisotropy_enabled), entries_(capacity) {
    const auto limits = physical.getProperties().limits;
    max_lod_bias_ = limits.maxSamplerLodBias;
    max_anisotropy_ = limits.maxSamplerAnisotropy;
}

std::size_t SamplerCache::StateHash::operator()(const SamplerState& state) const noexcept {
    return hash_vulkan_state(state.mag_filter, state.min_filter, state.mipmap_mode, state.address_u, state.address_v,
                             state.address_w, state.lod_bias, state.anisotropy, state.max_anisotropy, state.compare,
                             state.compare_op, state.min_lod, state.max_lod, state.border);
}

SamplerCache::Lease SamplerCache::acquire(const SamplerState& state) {
    const auto key = normalize(state);
    if (!std::isfinite(key.min_lod) || !std::isfinite(key.max_lod) || key.min_lod > key.max_lod ||
        !std::isfinite(key.lod_bias) || std::abs(key.lod_bias) > max_lod_bias_) {
        throw std::invalid_argument("Vulkan sampler LOD range or bias is invalid");
    }
    if (key.anisotropy && (!anisotropy_enabled_ || !std::isfinite(key.max_anisotropy) ||
                           key.max_anisotropy < 1 || key.max_anisotropy > max_anisotropy_)) {
        throw std::invalid_argument("Vulkan sampler anisotropy is disabled or exceeds device limits");
    }
    return entries_.acquire(key, [&] {
        return std::make_shared<vk::raii::Sampler>(device_.createSampler(vk::SamplerCreateInfo{
            .magFilter = key.mag_filter, .minFilter = key.min_filter, .mipmapMode = key.mipmap_mode,
            .addressModeU = key.address_u, .addressModeV = key.address_v, .addressModeW = key.address_w,
            .mipLodBias = key.lod_bias, .anisotropyEnable = key.anisotropy, .maxAnisotropy = key.max_anisotropy,
            .compareEnable = key.compare, .compareOp = key.compare_op, .minLod = key.min_lod, .maxLod = key.max_lod,
            .borderColor = key.border,
        }));
    });
}

} // namespace pirates::smoke
