#include "vulkan_smoke.hpp"

#include "vulkan_portability.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <stdexcept>

namespace pirates::smoke {
namespace {

constexpr auto validation_layer = "VK_LAYER_KHRONOS_validation";

bool requested(const char* setting) {
#ifdef _MSC_VER
    char value[2]{};
    std::size_t length{};
    return getenv_s(&length, value, sizeof(value), setting) == 0 && length == 2 && value[0] == '1';
#else
    const auto* value = std::getenv(setting);
    return value && std::string_view(value) == "1";
#endif
}

} // namespace

VulkanValidationLog::VulkanValidationLog() : enabled_(requested("PIRATES_VULKAN_VALIDATION")) {}

template<typename Severity, typename Types, typename Data>
VKAPI_ATTR VkBool32 VKAPI_CALL VulkanValidationLog::callback(Severity severity, Types, const Data* data,
                                                          void* context) noexcept {
    auto& log = *static_cast<VulkanValidationLog*>(context);
    const auto is_error = static_cast<VkDebugUtilsMessageSeverityFlagBitsEXT>(severity) ==
                          VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    (is_error ? log.errors_ : log.warnings_).fetch_add(1, std::memory_order_relaxed);
    std::fprintf(stderr, "Vulkan validation %s: %s\n", is_error ? "error" : "warning",
                 data && data->pMessage ? data->pMessage : "(no message)");
    return VK_FALSE;
}

vk::DebugUtilsMessengerCreateInfoEXT VulkanValidationLog::messenger_info() noexcept {
    return {
        .messageSeverity = vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning |
                           vk::DebugUtilsMessageSeverityFlagBitsEXT::eError,
        .messageType = vk::DebugUtilsMessageTypeFlagBitsEXT::eGeneral |
                       vk::DebugUtilsMessageTypeFlagBitsEXT::eValidation |
                       vk::DebugUtilsMessageTypeFlagBitsEXT::ePerformance,
        .pfnUserCallback = callback,
        .pUserData = this,
    };
}

vk::raii::DebugUtilsMessengerEXT VulkanValidationLog::watch(const vk::raii::Instance& instance) {
    if (!enabled_) {
        return vk::raii::DebugUtilsMessengerEXT{nullptr};
    }
    return instance.createDebugUtilsMessengerEXT(messenger_info());
}

void VulkanValidationLog::require_clean() const {
    const auto warnings = warnings_.load(std::memory_order_relaxed);
    const auto errors = errors_.load(std::memory_order_relaxed);
    if (warnings || errors) {
        throw std::runtime_error(std::format("Vulkan validation reported {} warning(s) and {} error(s)",
                                             warnings, errors));
    }
}

std::optional<GraphicsAdapter> find_graphics_queue(const vk::raii::PhysicalDevice& device,
                                                   vk::SurfaceKHR surface) {
    const auto properties = device.getProperties();
    // A driver that draws on the processor (Mesa's llvmpipe) is for test machines without a graphics card, which say so.
    if (properties.apiVersion < VK_API_VERSION_1_3 ||
        (properties.deviceType == vk::PhysicalDeviceType::eCpu && !requested("PIRATES_SOFTWARE_VULKAN"))) {
        return std::nullopt;
    }

    const auto features =
        device.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan13Features>();
    if (!features.get<vk::PhysicalDeviceVulkan13Features>().synchronization2) {
        return std::nullopt;
    }

    const auto queues = device.getQueueFamilyProperties();
    for (std::uint32_t index = 0; index < queues.size(); ++index) {
        if (queues[index].queueCount && (queues[index].queueFlags & vk::QueueFlagBits::eGraphics)) {
            if (!surface || device.getSurfaceSupportKHR(index, surface)) {
                return GraphicsAdapter{properties, index};
            }
        }
    }
    return std::nullopt;
}

namespace {

vk::raii::Device create_logical_device(const vk::raii::PhysicalDevice& physical, std::uint32_t family,
                                      std::span<const char* const> extensions,
                                      std::span<const vk::ExtensionProperties> advertised,
                                      void* additional_features = nullptr) {
    constexpr float priority = 1.0f;
    const vk::DeviceQueueCreateInfo queue_info{
        .queueFamilyIndex = family,
        .queueCount = 1,
        .pQueuePriorities = &priority,
    };
    const vk::PhysicalDeviceVulkan13Features features{.pNext = additional_features, .synchronization2 = VK_TRUE};
    const auto enabled = detail::device_extensions(extensions, advertised);
    return physical.createDevice(vk::DeviceCreateInfo{
        .pNext = &features,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_info,
        .enabledExtensionCount = static_cast<std::uint32_t>(enabled.size()),
        .ppEnabledExtensionNames = enabled.data(),
    });
}

} // namespace

vk::raii::Device create_device(const vk::raii::PhysicalDevice& physical, std::uint32_t family,
                               std::span<const char* const> extensions) {
    return create_logical_device(physical, family, extensions, physical.enumerateDeviceExtensionProperties());
}

Maintenance5Device create_device_with_optional_maintenance5(const vk::raii::PhysicalDevice& physical,
                                                            std::uint32_t family) {
    const auto advertised = physical.enumerateDeviceExtensionProperties();
    const auto has_extension = std::ranges::any_of(advertised, [](const auto& extension) {
        return std::string_view(extension.extensionName.data()) == VK_KHR_MAINTENANCE_5_EXTENSION_NAME;
    });
    if (has_extension &&
        physical.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceMaintenance5FeaturesKHR>()
            .get<vk::PhysicalDeviceMaintenance5FeaturesKHR>().maintenance5) {
        constexpr std::array extensions{VK_KHR_MAINTENANCE_5_EXTENSION_NAME};
        vk::PhysicalDeviceMaintenance5FeaturesKHR features{.maintenance5 = VK_TRUE};
        return {create_logical_device(physical, family, extensions, advertised, &features), true};
    }
    return {create_logical_device(physical, family, {}, advertised), false};
}

VulkanLoader::VulkanLoader() {
    if (!context_.getDispatcher()->vkEnumerateInstanceVersion ||
        context_.enumerateInstanceVersion() < VK_API_VERSION_1_3) {
        throw std::runtime_error("Vulkan 1.3 or newer loader required");
    }
    extensions_ = context_.enumerateInstanceExtensionProperties();
}

bool VulkanLoader::supports_extension(const char* name) const {
    return name && std::ranges::any_of(extensions_, [name](const auto& property) {
        return std::string_view(property.extensionName.data()) == name;
    });
}

bool VulkanLoader::supports_extensions(std::span<const char* const> extensions) const {
    return std::ranges::all_of(extensions, [this](const char* name) { return supports_extension(name); });
}

vk::raii::Instance VulkanLoader::create_instance(std::span<const char* const> extensions,
                                                bool* debug_utils_enabled,
                                                VulkanValidationLog* validation) const {
    for (const auto* name : extensions) {
        if (!supports_extension(name)) {
            throw std::runtime_error(std::format("Vulkan instance extension unavailable: {}",
                                                 name ? name : "(null)"));
        }
    }

    const vk::ApplicationInfo application{
        .pApplicationName = "Pirates Vulkan Smoke Test",
        .apiVersion = VK_API_VERSION_1_3,
    };
    auto enabled = detail::unique_extensions(extensions);
    bool debug_enabled = detail::contains_extension(enabled, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    const bool validate = validation && validation->enabled();
    if (validate) {
        const auto layers = context_.enumerateInstanceLayerProperties();
        if (std::ranges::none_of(layers, [](const auto& layer) {
            return std::string_view(layer.layerName.data()) == validation_layer;
        })) {
            throw std::runtime_error("PIRATES_VULKAN_VALIDATION=1 requires VK_LAYER_KHRONOS_validation");
        }
    }
    if ((debug_utils_enabled || validate) && !debug_enabled && supports_extension(VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) {
        enabled.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        debug_enabled = true;
    }
    if (validate && !debug_enabled) {
        throw std::runtime_error("PIRATES_VULKAN_VALIDATION=1 requires VK_EXT_debug_utils");
    }
    const auto messenger = validate ? validation->messenger_info() : vk::DebugUtilsMessengerCreateInfoEXT{};
    auto instance = context_.createInstance(vk::InstanceCreateInfo{
        .pNext = validate ? &messenger : nullptr,
        .flags = detail::portability_instance_flags(enabled),
        .pApplicationInfo = &application,
        .enabledLayerCount = validate ? 1u : 0u,
        .ppEnabledLayerNames = validate ? &validation_layer : nullptr,
        .enabledExtensionCount = static_cast<std::uint32_t>(enabled.size()),
        .ppEnabledExtensionNames = enabled.data(),
    });
    if (debug_utils_enabled) {
        *debug_utils_enabled = debug_enabled;
    }
    return instance;
}

std::string format_guest_draw_label(std::string_view pass, const GuestDrawLabel& guest) {
    std::string label(pass);
    if (guest.eip) {
        label += std::format(" | guest EIP 0x{:08X}", *guest.eip);
    }
    if (guest.draw_id) {
        label += std::format(" | draw {}", *guest.draw_id);
    }
    if (guest.state_key) {
        label += std::format(" | state 0x{:016X}", *guest.state_key);
    }
    return label;
}

DebugUtils::ScopedLabel::ScopedLabel(const DebugUtils& debug, const vk::raii::CommandBuffer& command,
                                    const char* label) noexcept {
    if (!debug.enabled() || !label || !*label) {
        return;
    }
    const auto dispatcher = command.getDispatcher();
    const auto begin = dispatcher->vkCmdBeginDebugUtilsLabelEXT;
    end_ = dispatcher->vkCmdEndDebugUtilsLabelEXT;
    if (!begin || !end_) {
        end_ = nullptr;
        return;
    }
    command_ = static_cast<VkCommandBuffer>(*command);
    const VkDebugUtilsLabelEXT info{
        .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT,
        .pNext = nullptr,
        .pLabelName = label,
        .color = {0.19f, 0.56f, 0.78f, 1.0f},
    };
    begin(command_, &info);
}

DebugUtils::ScopedLabel::ScopedLabel(const DebugUtils& debug, const vk::raii::CommandBuffer& command,
                                    std::string_view pass, const GuestDrawLabel& guest)
    : ScopedLabel(debug, command, debug.enabled() ? format_guest_draw_label(pass, guest).c_str() : nullptr) {}

DebugUtils::ScopedLabel::~ScopedLabel() {
    if (end_) {
        end_(command_);
    }
}

vk::raii::ShaderModule create_shader_module(const vk::raii::Device& device,
                                           std::span<const std::uint32_t> validated_spirv,
                                           const DebugUtils& debug, std::string_view label) {
    constexpr std::uint32_t spirv_magic = 0x07230203;
    if (validated_spirv.size() < 5 || validated_spirv.front() != spirv_magic) {
        throw std::invalid_argument("Invalid SPIR-V shader header");
    }
    auto module = device.createShaderModule(vk::ShaderModuleCreateInfo{
        .codeSize = validated_spirv.size_bytes(),
        .pCode = validated_spirv.data(),
    });
    if (debug.enabled() && !label.empty()) {
        const std::string name(label);
        debug.name(device, *module, name.c_str());
    }
    return module;
}

} // namespace pirates::smoke
