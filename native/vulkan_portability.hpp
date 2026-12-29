#pragma once

#include <vulkan/vulkan.hpp>

#include <algorithm>
#include <span>
#include <string_view>
#include <vector>

namespace pirates::smoke::detail {

inline bool contains_extension(std::span<const char* const> extensions, std::string_view name) {
    return std::ranges::any_of(extensions, [name](const char* candidate) {
        return candidate && candidate == name;
    });
}

inline std::vector<const char*> unique_extensions(std::span<const char* const> requested) {
    std::vector<const char*> enabled;
    enabled.reserve(requested.size());
    for (const auto* name : requested) {
        if (!name || !contains_extension(enabled, name)) {
            enabled.push_back(name);
        }
    }
    return enabled;
}

inline vk::InstanceCreateFlags portability_instance_flags(std::span<const char* const> enabled) {
    if (contains_extension(enabled, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
        return vk::InstanceCreateFlagBits::eEnumeratePortabilityKHR;
    }
    return {};
}

inline std::vector<const char*> device_extensions(std::span<const char* const> requested,
                                                  std::span<const vk::ExtensionProperties> advertised) {
    auto enabled = unique_extensions(requested);
    // The extension's name macro is declared in Vulkan's optional beta header.
    static constexpr char subset[] = "VK_KHR_portability_subset";
    if (!contains_extension(enabled, subset) && std::ranges::any_of(advertised, [](const auto& property) {
            return std::string_view(property.extensionName.data()) == subset;
        })) {
        enabled.push_back(subset);
    }
    return enabled;
}

} // namespace pirates::smoke::detail
