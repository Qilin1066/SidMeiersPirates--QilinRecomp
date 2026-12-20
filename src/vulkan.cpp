#include "platform.hpp"

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>
#include <algorithm>
#include <vector>

namespace pirates {

std::wstring vulkan_status(bool& has_vulkan_13) {
    has_vulkan_13 = false;
    const auto loader = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!loader) {
        return L"32-bit Vulkan loader unavailable";
    }
    struct LoaderGuard {
        HMODULE module;
        ~LoaderGuard() { FreeLibrary(module); }
    } guard{loader};

    const auto get_proc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        GetProcAddress(loader, "vkGetInstanceProcAddr"));
    if (!get_proc) {
        return L"32-bit Vulkan loader unavailable";
    }
    const auto version_fn = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
        get_proc(VK_NULL_HANDLE, "vkEnumerateInstanceVersion"));
    uint32_t version = 0;
    if (!version_fn || version_fn(&version) != VK_SUCCESS || version < VK_API_VERSION_1_3) {
        return L"32-bit Vulkan 1.3 loader unavailable";
    }
    const auto create = reinterpret_cast<PFN_vkCreateInstance>(get_proc(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!create) {
        return L"32-bit Vulkan instance unavailable";
    }

    VkApplicationInfo application{};
    application.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    application.pApplicationName = "Pirates Compatibility Launcher";
    application.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    info.pApplicationInfo = &application;
    VkInstance instance = VK_NULL_HANDLE;
    if (create(&info, nullptr, &instance) != VK_SUCCESS) {
        return L"32-bit Vulkan 1.3 instance unavailable";
    }
    struct InstanceGuard {
        VkInstance instance;
        PFN_vkDestroyInstance destroy;
        ~InstanceGuard() { destroy(instance, nullptr); }
    } instance_guard{instance, reinterpret_cast<PFN_vkDestroyInstance>(get_proc(instance, "vkDestroyInstance"))};

    const auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(
        get_proc(instance, "vkEnumeratePhysicalDevices"));
    const auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
        get_proc(instance, "vkGetPhysicalDeviceProperties"));
    uint32_t count = 0;
    if (enumerate(instance, &count, nullptr) != VK_SUCCESS || count == 0) {
        return L"No 32-bit Vulkan devices reported";
    }
    std::vector<VkPhysicalDevice> devices(count);
    const auto result = enumerate(instance, &count, devices.data());
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
        return L"Could not enumerate 32-bit Vulkan devices";
    }
    for (uint32_t i = 0; i < count; ++i) {
        VkPhysicalDeviceProperties details{};
        properties(devices[i], &details);
        if (details.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU && details.apiVersion >= VK_API_VERSION_1_3) {
            has_vulkan_13 = true;
            return L"Vulkan 1.3+ device available (" + widen(details.deviceName) + L")";
        }
    }
    return L"No 32-bit Vulkan 1.3 GPU reported";
}

}
