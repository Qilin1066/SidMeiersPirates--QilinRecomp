#include "vulkan_sampler_cache.hpp"
#include "vulkan_smoke.hpp"

#include <cstdio>
#include <limits>
#include <stdexcept>

namespace {

using namespace pirates::smoke;

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void check_address_and_mips(SamplerCache& cache) {
    const SamplerState plain;
    const auto base = cache.acquire(plain);
    auto equivalent = plain;
    equivalent.max_anisotropy = std::numeric_limits<float>::quiet_NaN();
    equivalent.compare_op = vk::CompareOp::eNever;
    equivalent.border = vk::BorderColor::eFloatOpaqueWhite;
    require(cache.acquire(equivalent) == base, "Inactive anisotropy, comparison or border split a sampler");

    auto address = plain;
    address.address_u = vk::SamplerAddressMode::eMirroredRepeat;
    const auto mirrored = cache.acquire(address);
    require(**mirrored != **base && cache.acquire(equivalent) == base, "Changed address mode did not create a sampler");

    auto mip_mode = plain;
    mip_mode.mipmap_mode = vk::SamplerMipmapMode::eLinear;
    const auto linear_mips = cache.acquire(mip_mode);
    require(**linear_mips != **base && cache.acquire(plain) == base, "Mip filtering split or LRU reuse was lost");
    require(**cache.acquire(address) != **mirrored, "Least recently used sampler was not evicted");
    require(**cache.acquire(mip_mode) != **linear_mips, "Reinserted address mode did not evict the mip sampler");

    const auto require_variant = [&](const SamplerState& state, const char* message) {
        const auto original = cache.acquire(plain);
        require(**cache.acquire(state) != **original, message);
    };
    auto variant = plain;
    variant.address_v = vk::SamplerAddressMode::eClampToEdge;
    require_variant(variant, "Vertical address mode was missing from the sampler key");
    variant = plain;
    variant.lod_bias = 0.25f;
    require_variant(variant, "LOD bias was missing from the sampler key");
    variant = plain;
    variant.min_lod = 1;
    require_variant(variant, "Minimum LOD was missing from the sampler key");
    variant = plain;
    variant.max_lod = 4;
    require_variant(variant, "Maximum LOD was missing from the sampler key");
    variant = plain;
    variant.min_filter = vk::Filter::eLinear;
    require_variant(variant, "Minification filter was missing from the sampler key");
    variant = plain;
    variant.mag_filter = vk::Filter::eLinear;
    require_variant(variant, "Magnification filter was missing from the sampler key");

    variant = plain;
    variant.address_w = vk::SamplerAddressMode::eClampToBorder;
    const auto border = cache.acquire(variant);
    require_variant(variant, "Depth address mode was missing from the sampler key");
    variant.border = vk::BorderColor::eFloatOpaqueWhite;
    require(**cache.acquire(variant) != **border, "Active border color was missing from the sampler key");

    variant = plain;
    variant.compare = true;
    const auto comparison = cache.acquire(variant);
    require_variant(variant, "Comparison enable was missing from the sampler key");
    variant.compare_op = vk::CompareOp::eLess;
    require(**cache.acquire(variant) != **comparison, "Active comparison operation was missing from the sampler key");
}

void check_invalid(SamplerCache& cache, const SamplerState& state, const char* message) {
    try {
        static_cast<void>(cache.acquire(state));
    } catch (const std::invalid_argument&) {
        return;
    }
    throw std::runtime_error(message);
}

void check_device(const vk::raii::PhysicalDevice& physical, std::uint32_t family, bool anisotropy) {
    constexpr float priority = 1;
    const vk::DeviceQueueCreateInfo queue{
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority,
    };
    const vk::PhysicalDeviceFeatures features{.samplerAnisotropy = anisotropy};
    const auto device = physical.createDevice(vk::DeviceCreateInfo{
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue, .pEnabledFeatures = &features,
    });
    SamplerCache cache(physical, device, anisotropy, 2);
    check_address_and_mips(cache);

    SamplerState filtered{.mag_filter = vk::Filter::eLinear, .min_filter = vk::Filter::eLinear};
    const auto isotropic = cache.acquire(filtered);
    filtered.anisotropy = true;
    const auto basic_device = physical.createDevice(vk::DeviceCreateInfo{
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue,
    });
    SamplerCache no_anisotropy(physical, basic_device, false, 1);
    check_invalid(no_anisotropy, filtered, "Anisotropy was accepted without the device feature enabled");
    if (anisotropy) {
        const auto low = cache.acquire(filtered);
        require(**low != **isotropic, "Enabled anisotropy reused an isotropic sampler");
        const auto max_anisotropy = physical.getProperties().limits.maxSamplerAnisotropy;
        filtered.max_anisotropy = max_anisotropy;
        const auto high = cache.acquire(filtered);
        if (max_anisotropy > 1) {
            require(**high != **low, "Active anisotropy limit was missing from the sampler key");
        }
        require(cache.acquire(filtered) == high, "Identical active anisotropy did not reuse its sampler");
        filtered.max_anisotropy = max_anisotropy + 1;
        check_invalid(cache, filtered, "Anisotropy above the device limit was accepted");
        filtered.max_anisotropy = max_anisotropy;
        require(cache.acquire(filtered) == high, "Invalid request displaced a resident sampler");
    }
    SamplerState bad_lod{.min_lod = 2, .max_lod = 1};
    check_invalid(cache, bad_lod, "Reversed LOD limits were accepted");
    bad_lod = {};
    bad_lod.lod_bias = physical.getProperties().limits.maxSamplerLodBias + 1;
    check_invalid(cache, bad_lod, "LOD bias above the device limit was accepted");

    auto retained = no_anisotropy.acquire({});
    const std::weak_ptr<const vk::raii::Sampler> weak = retained;
    const auto next = no_anisotropy.acquire({.address_u = vk::SamplerAddressMode::eClampToEdge});
    require(**retained != **next && !weak.expired(), "Eviction invalidated a retained sampler lease");
    retained.reset();
    require(weak.expired(), "Evicted sampler was retained after its final lease was released");
}

bool check_sampler_cache(VulkanValidationLog& validation) {
    const VulkanLoader loader;
    const auto instance = loader.create_instance({}, nullptr, &validation);
    const auto messenger = validation.watch(instance);
    const auto physical_devices = instance.enumeratePhysicalDevices();
    for (const bool anisotropy : {true, false}) {
        for (const auto& physical : physical_devices) {
            if (physical.getProperties().apiVersion < VK_API_VERSION_1_3 ||
                (physical.getFeatures().samplerAnisotropy != VK_FALSE) != anisotropy) {
                continue;
            }
            const auto families = physical.getQueueFamilyProperties();
            for (std::uint32_t index = 0; index < families.size(); ++index) {
                if (families[index].queueFlags & vk::QueueFlagBits::eGraphics) {
                    check_device(physical, index, anisotropy);
                    return anisotropy;
                }
            }
        }
    }
    throw std::runtime_error("No Vulkan 1.3 graphics device for sampler caching");
}

} // namespace

int main() {
    try {
        VulkanValidationLog validation;
        const bool anisotropy = check_sampler_cache(validation);
        validation.require_clean();
        std::puts("PASS: sampler normalization, address/filter/LOD/comparison variants, reuse, eviction and retained leases");
        if (anisotropy) {
            std::puts("PASS: Vulkan anisotropy enable and limit variants");
        } else {
            std::puts("Vulkan device lacks sampler anisotropy, so only the disabled-feature case ran");
        }
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
