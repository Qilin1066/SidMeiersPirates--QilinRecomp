#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "vulkan_fsr3.hpp"

#include <api/include/vk/ffx_api_vk.h>
#include <upscalers/include/ffx_upscale.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace pirates::smoke {
namespace {

struct FreeModule {
    void operator()(HMODULE module) const noexcept { FreeLibrary(module); }
};

using Module = std::unique_ptr<std::remove_pointer_t<HMODULE>, FreeModule>;

Module open_library(const std::filesystem::path& path) {
    if (!path.is_absolute()) {
        throw std::invalid_argument("FSR 3.1.6 requires an absolute AMD Vulkan loader path");
    }
    Module module(LoadLibraryExW(path.c_str(), nullptr,
                                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32));
    if (!module) {
        const auto error = GetLastError();
        throw std::runtime_error("Could not load AMD Vulkan FSR SDK, Win32 error " + std::to_string(error));
    }
    return module;
}

template<class Fn>
Fn sdk_function(HMODULE module, const char* name) {
    const auto address = GetProcAddress(module, name);
    if (!address) {
        throw std::runtime_error(std::string("Missing AMD FSR SDK entry point ") + name);
    }
    return std::bit_cast<Fn>(address);
}

void check_sdk(ffxReturnCode_t result, const char* operation) {
    if (result != FFX_API_RETURN_OK) {
        throw std::runtime_error(std::string(operation) + " failed with FSR SDK status " + std::to_string(result));
    }
}

std::uint64_t find_fsr316(PfnFfxQuery query, VkDeviceContext& device) {
    constexpr std::string_view version = "3.1.6";
    std::uint64_t count{};
    ffxQueryDescGetVersions versions{
        {FFX_API_QUERY_DESC_TYPE_GET_VERSIONS, nullptr}, FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE,
        &device, &count, nullptr, nullptr};
    check_sdk(query(nullptr, &versions.header), "Query FSR upscaler version count");
    if (!count || count > 128) {
        throw std::runtime_error("AMD Vulkan SDK returned an invalid FSR upscaler version count");
    }

    std::vector<std::uint64_t> ids(count);
    std::vector<const char*> names(count);
    versions.versionIds = ids.data();
    versions.versionNames = names.data();
    check_sdk(query(nullptr, &versions.header), "Enumerate FSR upscaler versions");
    for (std::size_t index = 0; index < std::min(count, static_cast<std::uint64_t>(names.size())); ++index) {
        const std::string_view name = names[index] ? names[index] : "";
        if (name == version || name.ends_with(" 3.1.6")) {
            return ids[index];
        }
    }
    throw std::runtime_error("AMD Vulkan SDK did not expose FSR upscaling 3.1.6 on this device");
}

FfxApiResource image_resource(const Fsr3Image& image, VkExtent2D size, VkImageUsageFlagBits usage,
                              std::uint32_t state) {
    const auto& info = image.create_info;
    if (!image.image || info.imageType != VK_IMAGE_TYPE_2D || info.extent.width != size.width ||
        info.extent.height != size.height || info.extent.depth != 1 || info.arrayLayers != 1 ||
        info.mipLevels != 1 || info.samples != VK_SAMPLE_COUNT_1_BIT || !(info.usage & usage)) {
        throw std::invalid_argument("Invalid image for Vulkan FSR 3.1.6 dispatch");
    }
    const auto description = ffxApiGetImageResourceDescriptionVK(image.image, info, 0);
    if (description.format == FFX_API_SURFACE_FORMAT_UNKNOWN) {
        throw std::invalid_argument("Unsupported image format for Vulkan FSR 3.1.6 dispatch");
    }
    return ffxApiGetResourceVK(image.image, description, state);
}

} // namespace

struct VulkanFsr3::Impl {
    Module effect;
    Module module;
    PfnFfxDestroyContext destroy;
    PfnFfxDispatch dispatch;
    ffxContext context{};
    VkExtent2D render_size;
    VkExtent2D display_size;
    bool has_history{};

    Impl(const std::filesystem::path& loader_dll, VkPhysicalDevice physical, VkDevice device,
         PFN_vkGetDeviceProcAddr get_device_proc, VkExtent2D render, VkExtent2D display)
        : effect(open_library(loader_dll.parent_path() / L"amd_fidelityfx_upscaler_vk.dll")),
          module(open_library(loader_dll)),
          destroy(sdk_function<PfnFfxDestroyContext>(module.get(), "ffxDestroyContext")),
          dispatch(sdk_function<PfnFfxDispatch>(module.get(), "ffxDispatch")),
          render_size(render), display_size(display) {
        const auto create = sdk_function<PfnFfxCreateContext>(module.get(), "ffxCreateContext");
        const auto query = sdk_function<PfnFfxQuery>(module.get(), "ffxQuery");
        ffxCreateBackendVKDesc backend{
            {FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK, nullptr}, {device, physical, get_device_proc}};
        const auto version_id = find_fsr316(query, backend.deviceContext);
        ffxOverrideVersion override_version{{FFX_API_DESC_TYPE_OVERRIDE_VERSION, &backend.header}, version_id};
        ffxCreateContextDescUpscaleVersion api_version{
            {FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION, &override_version.header}, FFX_UPSCALER_VERSION};
        ffxCreateContextDescUpscale description{
            {FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, &api_version.header}, 0,
            {render.width, render.height}, {display.width, display.height}, nullptr};
        check_sdk(create(&context, &description.header, nullptr), "Create Vulkan FSR 3.1.6 context");

        ffxQueryGetProviderVersion provider{{FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION, nullptr}, 0, nullptr};
        const auto result = query(&context, &provider.header);
        if (result != FFX_API_RETURN_OK || provider.versionId != version_id || !provider.versionName) {
            destroy(&context, nullptr);
            throw std::runtime_error("AMD Vulkan SDK did not create the requested FSR 3.1.6 provider");
        }
    }

    ~Impl() { destroy(&context, nullptr); }
};

VulkanFsr3::VulkanFsr3(const std::filesystem::path& dll, VkPhysicalDevice physical, VkDevice device,
                       PFN_vkGetDeviceProcAddr get_device_proc, Fsr3EnabledFeatures enabled,
                       VkExtent2D render, VkExtent2D display) {
    if (!physical || !device || !get_device_proc || !render.width || !render.height ||
        display.width < render.width || display.height < render.height) {
        throw std::invalid_argument("Invalid Vulkan FSR 3.1.6 device or extent");
    }
    if (!enabled.compute_derivative_group_linear || !enabled.storage_write_without_format) {
        throw std::invalid_argument("Vulkan FSR 3.1.6 device must enable compute derivatives and formatless storage writes");
    }
    impl_ = std::make_unique<Impl>(dll, physical, device, get_device_proc, render, display);
}

VulkanFsr3::~VulkanFsr3() = default;

void VulkanFsr3::record(VkCommandBuffer command, const Fsr3Frame& frame) {
    if (!command || !std::isfinite(frame.jitter_x) || !std::isfinite(frame.jitter_y) ||
        !std::isfinite(frame.delta_ms) || frame.delta_ms <= 0.f ||
        !std::isfinite(frame.near_plane) || frame.near_plane <= 0.f ||
        !std::isfinite(frame.far_plane) || frame.far_plane <= frame.near_plane ||
        !std::isfinite(frame.vertical_fov) || frame.vertical_fov <= 0.f ||
        frame.vertical_fov >= std::numbers::pi_v<float> || frame.output.image == frame.color.image ||
        frame.output.image == frame.depth.image || frame.output.image == frame.motion.image) {
        throw std::invalid_argument("Invalid Vulkan FSR 3.1.6 frame");
    }
    const auto render = impl_->render_size;
    const auto display = impl_->display_size;
    ffxDispatchDescUpscale description{};
    description.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    description.commandList = command;
    description.color = image_resource(frame.color, render, VK_IMAGE_USAGE_SAMPLED_BIT,
                                       FFX_API_RESOURCE_STATE_COMPUTE_READ);
    description.depth = image_resource(frame.depth, render, VK_IMAGE_USAGE_SAMPLED_BIT,
                                       FFX_API_RESOURCE_STATE_COMPUTE_READ);
    description.motionVectors = image_resource(frame.motion, render, VK_IMAGE_USAGE_SAMPLED_BIT,
                                               FFX_API_RESOURCE_STATE_COMPUTE_READ);
    description.output = image_resource(frame.output, display, VK_IMAGE_USAGE_STORAGE_BIT,
                                        FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    description.jitterOffset = {frame.jitter_x, frame.jitter_y};
    description.motionVectorScale = {1.f, 1.f};
    description.renderSize = {render.width, render.height};
    description.upscaleSize = {display.width, display.height};
    description.frameTimeDelta = frame.delta_ms;
    description.preExposure = 1.f;
    description.reset = frame.reset || !impl_->has_history;
    description.cameraNear = frame.near_plane;
    description.cameraFar = frame.far_plane;
    description.cameraFovAngleVertical = frame.vertical_fov;
    description.viewSpaceToMetersFactor = 1.f;
    check_sdk(impl_->dispatch(&impl_->context, &description.header), "Record Vulkan FSR 3.1.6 frame");
    impl_->has_history = true;
}

} // namespace pirates::smoke
