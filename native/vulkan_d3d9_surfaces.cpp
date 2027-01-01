#include "vulkan_d3d9_surfaces.hpp"

#include "vulkan_geometry_staging.hpp"
#include "vulkan_graphics_pipeline_cache.hpp"
#include "vulkan_sampler_cache.hpp"
#include "vulkan_smoke.hpp"

#include <windows.h>
#include <d3d9.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>
#include <optional>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>

namespace pirates::smoke {
namespace {

using Usage = vk::ImageUsageFlagBits;
using Layout = vk::ImageLayout;
using Stage = vk::PipelineStageFlagBits2;
using Access = vk::AccessFlagBits2;

struct DisplaySnapshot {
    std::vector<Win32D3d9DisplayMode> modes;
    std::optional<Win32D3d9DisplayMode> current;
};

std::optional<Win32D3d9DisplayMode> display_mode(const DEVMODEW& settings) {
    if (settings.dmBitsPerPel != 32 || !settings.dmPelsWidth || !settings.dmPelsHeight) {
        return std::nullopt;
    }
    return Win32D3d9DisplayMode{settings.dmPelsWidth, settings.dmPelsHeight, settings.dmDisplayFrequency, D3DFMT_X8R8G8B8};
}

DisplaySnapshot primary_display_snapshot() {
    DISPLAY_DEVICEW display{};
    display.cb = sizeof(display);
    for (DWORD index = 0; EnumDisplayDevicesW(nullptr, index, &display, 0); ++index) {
        if ((display.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) && display.DeviceName[0]) {
            DisplaySnapshot result;
            DEVMODEW current{};
            current.dmSize = sizeof(current);
            if (EnumDisplaySettingsW(display.DeviceName, ENUM_CURRENT_SETTINGS, &current)) {
                result.current = display_mode(current);
            }
            for (DWORD mode_index = 0; mode_index < ENUM_REGISTRY_SETTINGS; ++mode_index) {
                DEVMODEW mode{};
                mode.dmSize = sizeof(mode);
                if (!EnumDisplaySettingsW(display.DeviceName, mode_index, &mode)) {
                    break;
                }
                if (const auto candidate = display_mode(mode);
                    candidate && std::ranges::find(result.modes, *candidate) == result.modes.end()) {
                    result.modes.push_back(*candidate);
                }
            }
            return result;
        }
    }
    return {};
}

class OwnedSurface final : public Win32D3d9Surface {
public:
    OwnedSurface(std::shared_ptr<VulkanSurfaceStore> store, const Win32D3d9SurfaceDesc& desc, bool texture = false)
        : store(std::move(store)), guest_format(desc.format), implicit_color(desc.implicit_color && !desc.depth_stencil),
          lockable(implicit_color && desc.lockable), texture(texture) {}

    ~OwnedSurface() override {
        if (id != VulkanSurfaceId{}) {
            static_cast<void>(store->release(id));
        }
    }

    std::shared_ptr<VulkanSurfaceStore> store;
    VulkanSurfaceId id{};
    const std::uint32_t guest_format;
    const bool implicit_color;
    const bool lockable;
    const bool texture;
    bool initialized{};
};

bool packed_color_format(std::uint32_t format) noexcept {
    return format == D3DFMT_R5G6B5 || format == D3DFMT_X1R5G5B5;
}

bool standalone_copy_format(std::uint32_t format) noexcept {
    return packed_color_format(format) || format == D3DFMT_A8;
}

bool explicit_alpha_depth_format(std::uint32_t format) noexcept {
    return format == D3DFMT_D16 || format == D3DFMT_D24S8 || format == D3DFMT_D24X8;
}

std::optional<vk::Format> surface_format(const Win32D3d9SurfaceDesc& desc) noexcept {
    if (desc.depth_stencil) {
        switch (desc.format) {
        case D3DFMT_D16: return vk::Format::eD16Unorm;
        case D3DFMT_D24S8: return vk::Format::eD24UnormS8Uint;
        case D3DFMT_D24X8: return vk::Format::eX8D24UnormPack32;
        default: return std::nullopt;
        }
    }
    if (desc.format == D3DFMT_A8R8G8B8 || desc.format == D3DFMT_X8R8G8B8) {
        return vk::Format::eB8G8R8A8Unorm;
    }
    if (packed_color_format(desc.format) && !desc.lockable) {
        return desc.format == D3DFMT_R5G6B5 ? vk::Format::eR5G6B5UnormPack16 : vk::Format::eA1R5G5B5UnormPack16;
    }
    if (desc.format == D3DFMT_A8 && !desc.implicit_color && !desc.lockable) {
        return vk::Format::eA8UnormKHR;
    }
    return std::nullopt;
}

std::optional<VulkanSurfaceDesc> surface_description(const Win32D3d9SurfaceDesc& description, bool maintenance5_enabled) {
    const auto format = surface_format(description);
    if (!format || (*format == vk::Format::eA8UnormKHR && !maintenance5_enabled)) {
        return std::nullopt;
    }
    const auto usage = description.depth_stencil ? Usage::eDepthStencilAttachment : Usage::eColorAttachment;
    return VulkanSurfaceDesc{
        .format = *format, .extent = {description.width, description.height},
        .usage = usage | Usage::eTransferSrc | Usage::eTransferDst, .discardable = description.discardable,
        .maintenance5_enabled = maintenance5_enabled,
    };
}

bool attachment_pair_formats(std::uint32_t color, std::uint32_t depth) noexcept {
    return (color == D3DFMT_A8R8G8B8 || color == D3DFMT_X8R8G8B8 || packed_color_format(color)) &&
           (depth == D3DFMT_D16 || depth == D3DFMT_D24S8 || depth == D3DFMT_D24X8);
}

std::optional<ColorBlitRect> rectangle(const std::optional<Win32D3d9Rect>& rect) noexcept {
    if (!rect) {
        return std::nullopt;
    }
    return ColorBlitRect{{rect->left, rect->top}, {rect->right, rect->bottom}};
}

StretchRectFilter surface_filter(Win32D3d9Filter filter) {
    switch (filter) {
    case Win32D3d9Filter::none: return StretchRectFilter::none;
    case Win32D3d9Filter::point: return StretchRectFilter::point;
    case Win32D3d9Filter::linear: return StretchRectFilter::linear;
    }
    throw std::invalid_argument("Unsupported guest StretchRect filter");
}

vk::ImageMemoryBarrier2 surface_barrier(const VulkanSurface& surface, Layout work_layout,
                                        vk::PipelineStageFlags2 stages, vk::AccessFlags2 access,
                                        bool initialized, bool to_work) {
    const auto idle_layout = initialized ? Layout::eGeneral : Layout::eUndefined;
    const auto idle_stage = initialized ? vk::PipelineStageFlags2{Stage::eAllCommands} : vk::PipelineStageFlags2{};
    const auto idle_access = initialized ? Access::eMemoryRead | Access::eMemoryWrite : vk::AccessFlags2{};
    return {
        .srcStageMask = to_work ? idle_stage : stages,
        .srcAccessMask = to_work ? idle_access : access,
        .dstStageMask = to_work ? stages : idle_stage,
        .dstAccessMask = to_work ? access : idle_access,
        .oldLayout = to_work ? idle_layout : work_layout,
        .newLayout = to_work ? work_layout : idle_layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = surface.image(),
        .subresourceRange = surface.range(),
    };
}

void wait_for_surface_work(const vk::raii::Device& device, const vk::raii::Queue& queue, vk::Fence fence) {
    for (;;) {
        try {
            if (device.waitForFences(fence, VK_TRUE, std::numeric_limits<std::uint64_t>::max()) ==
                vk::Result::eSuccess) {
                return;
            }
        } catch (const vk::OutOfHostMemoryError&) {
        } catch (const vk::OutOfDeviceMemoryError&) {
        }
        // Submission has already succeeded. Keep the command and images owned
        // until an idle/fence wait completes or Vulkan reports device loss.
        try {
            queue.waitIdle();
            return;
        } catch (const vk::OutOfHostMemoryError&) {
        } catch (const vk::OutOfDeviceMemoryError&) {
        }
        std::this_thread::yield();
    }
}

template<class Record>
std::uint32_t submit_surface_work(const vk::raii::Device& device, const vk::raii::Queue& queue,
                                  vk::CommandPool pool, Record&& record) {
    try {
        const auto commands = device.allocateCommandBuffers({.commandPool = pool, .commandBufferCount = 1});
        const auto& command = commands.front();
        command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        record(command);
        command.end();
        const auto fence = device.createFence({});
        const vk::CommandBufferSubmitInfo info{.commandBuffer = *command};
        queue.submit2(vk::SubmitInfo2{.commandBufferInfoCount = 1, .pCommandBufferInfos = &info}, *fence);
        wait_for_surface_work(device, queue, *fence);
        return S_OK;
    } catch (const vk::DeviceLostError&) {
        return static_cast<std::uint32_t>(D3DERR_DEVICELOST);
    }
}

struct HeadlessD3d9Device {
    explicit HeadlessD3d9Device(std::shared_ptr<VulkanValidationLog> log)
        : validation(log ? std::move(log) : std::make_shared<VulkanValidationLog>()),
          instance(loader.create_instance({}, nullptr, validation.get())), messenger(validation->watch(instance)) {
        constexpr auto required = vk::FormatFeatureFlagBits::eColorAttachment | vk::FormatFeatureFlagBits::eTransferSrc |
                                  vk::FormatFeatureFlagBits::eTransferDst | vk::FormatFeatureFlagBits::eBlitSrc |
                                  vk::FormatFeatureFlagBits::eBlitDst;
        auto adapters = instance.enumeratePhysicalDevices();
        for (auto& candidate : adapters) {
            const auto queue = find_graphics_queue(candidate);
            const auto features = candidate.getFormatProperties(vk::Format::eB8G8R8A8Unorm).optimalTilingFeatures;
            if (queue && (features & required) == required) {
                physical = std::move(candidate);
                auto selected = create_device_with_optional_maintenance5(physical, queue->queue_family);
                device = std::move(selected.device);
                surfaces.emplace(physical, device, queue->queue_family, selected.maintenance5_enabled);
                return;
            }
        }
        throw std::runtime_error("No Vulkan 1.3 graphics device supports D3D9 color surface transfers");
    }

    VulkanLoader loader;
    std::shared_ptr<VulkanValidationLog> validation;
    vk::raii::Instance instance;
    vk::raii::DebugUtilsMessengerEXT messenger;
    vk::raii::PhysicalDevice physical{nullptr};
    vk::raii::Device device{nullptr};
    std::optional<VulkanD3d9Surfaces> surfaces;
};

struct PixelStaging {
    vk::raii::DeviceMemory storage{nullptr};
    vk::raii::Buffer buffer;
    bool coherent{};

    PixelStaging(const vk::raii::Device& device, const vk::raii::PhysicalDevice& physical, vk::DeviceSize size,
                 vk::BufferUsageFlagBits usage)
        : buffer(device.createBuffer({.size = size, .usage = usage})) {
        const auto required = buffer.getMemoryRequirements();
        const auto properties = physical.getMemoryProperties();
        for (std::uint32_t type = 0; type < properties.memoryTypeCount; ++type) {
            const auto flags = properties.memoryTypes[type].propertyFlags;
            if ((required.memoryTypeBits & (1u << type)) && (flags & vk::MemoryPropertyFlagBits::eHostVisible)) {
                storage = device.allocateMemory({.allocationSize = required.size, .memoryTypeIndex = type});
                buffer.bindMemory(*storage, 0);
                coherent = static_cast<bool>(flags & vk::MemoryPropertyFlagBits::eHostCoherent);
                return;
            }
        }
    }
};

} // namespace

namespace {

// Original portable shaders. The host supplies clip coordinates and normalized RGBA.
// VS: gl_Position = position; diffuse = color. FS: target = diffuse.
constexpr std::uint32_t up_vertex_spirv[]{
    0x07230203, 0x00010000, 0, 15, 0,
    0x00020011, 1, // OpCapability Shader
    0x0003000e, 0, 1, // OpMemoryModel Logical GLSL450
    0x0009000f, 0, 11, 0x6e69616d, 0, 7, 8, 9, 10, // OpEntryPoint Vertex
    0x00040047, 7, 30, 0, // position input, Location 0
    0x00040047, 8, 30, 1, // color input, Location 1
    0x00040047, 9, 11, 0, // BuiltIn Position
    0x00040047, 10, 30, 0, // diffuse output, Location 0
    0x00020013, 1, // void
    0x00030016, 2, 32, // float
    0x00040017, 3, 2, 4, // vec4
    0x00030021, 4, 1, // void()
    0x00040020, 5, 1, 3, // input vec4 pointer
    0x00040020, 6, 3, 3, // output vec4 pointer
    0x0004003b, 5, 7, 1,
    0x0004003b, 5, 8, 1,
    0x0004003b, 6, 9, 3,
    0x0004003b, 6, 10, 3,
    0x00050036, 1, 11, 0, 4,
    0x000200f8, 12,
    0x0004003d, 3, 13, 7,
    0x0004003d, 3, 14, 8,
    0x0003003e, 9, 13,
    0x0003003e, 10, 14,
    0x000100fd,
    0x00010038,
};

constexpr std::uint32_t up_fragment_spirv[]{
    0x07230203, 0x00010000, 0, 12, 0,
    0x00020011, 1, // OpCapability Shader
    0x0003000e, 0, 1, // OpMemoryModel Logical GLSL450
    0x0007000f, 4, 9, 0x6e69616d, 0, 7, 8, // OpEntryPoint Fragment
    0x00030010, 9, 7, // OriginUpperLeft
    0x00040047, 7, 30, 0, // diffuse input, Location 0
    0x00040047, 8, 30, 0, // target output, Location 0
    0x00020013, 1,
    0x00030016, 2, 32,
    0x00040017, 3, 2, 4,
    0x00030021, 4, 1,
    0x00040020, 5, 1, 3,
    0x00040020, 6, 3, 3,
    0x0004003b, 5, 7, 1,
    0x0004003b, 6, 8, 3,
    0x00050036, 1, 9, 0, 4,
    0x000200f8, 10,
    0x0004003d, 3, 11, 7,
    0x0003003e, 8, 11,
    0x000100fd,
    0x00010038,
};

// Textured VS: pass clip position, normalized diffuse RGBA, and independent UV coordinates.
constexpr std::uint32_t up_texture_vertex_spirv[]{
    0x07230203, 0x00010000, 0, 21, 0,
    0x00020011, 1, // OpCapability Shader
    0x0003000e, 0, 1, // OpMemoryModel Logical GLSL450
    0x000b000f, 0, 16, 0x6e69616d, 0, 10, 11, 12, 13, 14, 15, // OpEntryPoint Vertex
    0x00040047, 10, 30, 0, // position input, Location 0
    0x00040047, 11, 30, 1, // color input, Location 1
    0x00040047, 12, 30, 2, // UV input, Location 2
    0x00040047, 13, 11, 0, // BuiltIn Position
    0x00040047, 14, 30, 0, // diffuse output, Location 0
    0x00040047, 15, 30, 1, // UV output, Location 1
    0x00020013, 1, // void
    0x00030016, 2, 32, // float
    0x00040017, 3, 2, 4, // vec4
    0x00040017, 4, 2, 2, // vec2
    0x00030021, 5, 1, // void()
    0x00040020, 6, 1, 3, // input vec4 pointer
    0x00040020, 7, 1, 4, // input vec2 pointer
    0x00040020, 8, 3, 3, // output vec4 pointer
    0x00040020, 9, 3, 4, // output vec2 pointer
    0x0004003b, 6, 10, 1,
    0x0004003b, 6, 11, 1,
    0x0004003b, 7, 12, 1,
    0x0004003b, 8, 13, 3,
    0x0004003b, 8, 14, 3,
    0x0004003b, 9, 15, 3,
    0x00050036, 1, 16, 0, 5,
    0x000200f8, 17,
    0x0004003d, 3, 18, 10,
    0x0004003d, 3, 19, 11,
    0x0004003d, 4, 20, 12,
    0x0003003e, 13, 18,
    0x0003003e, 14, 19,
    0x0003003e, 15, 20,
    0x000100fd,
    0x00010038,
};

// FS: sample stage 0 at LOD zero. Two push constants choose SELECTARG1 or
// MODULATE with diffuse independently for RGB and alpha.
constexpr std::uint32_t up_texture_fragment_spirv[]{
    0x07230203, 0x00010000, 0, 41, 0,
    0x00020011, 1, // OpCapability Shader
    0x0003000e, 0, 1, // OpMemoryModel Logical GLSL450
    0x0008000f, 4, 26, 0x6e69616d, 0, 12, 13, 14, // OpEntryPoint Fragment
    0x00030010, 26, 7, // OriginUpperLeft
    0x00040047, 12, 30, 0, // diffuse input, Location 0
    0x00040047, 13, 30, 1, // UV input, Location 1
    0x00040047, 14, 30, 0, // target output, Location 0
    0x00040047, 15, 34, 0, // stage0, DescriptorSet 0
    0x00040047, 15, 33, 0, // stage0, Binding 0
    0x00030047, 17, 2, // combine flags, Block
    0x00050048, 17, 0, 35, 0, // color flag, Offset 0
    0x00050048, 17, 1, 35, 4, // alpha flag, Offset 4
    0x00020013, 1, // void
    0x00030016, 2, 32, // float
    0x00040017, 3, 2, 4, // vec4
    0x00040017, 4, 2, 2, // vec2
    0x00090019, 5, 2, 1, 0, 0, 0, 1, 0, // sampled 2D image
    0x0003001b, 6, 5, // combined image sampler
    0x00030021, 7, 1, // void()
    0x00040020, 8, 1, 3, // input vec4 pointer
    0x00040020, 9, 1, 4, // input vec2 pointer
    0x00040020, 10, 3, 3, // output vec4 pointer
    0x00040020, 11, 0, 6, // uniform constant combined image sampler pointer
    0x0004003b, 8, 12, 1,
    0x0004003b, 9, 13, 1,
    0x0004003b, 10, 14, 3,
    0x0004003b, 11, 15, 0,
    0x00040015, 16, 32, 0, // uint
    0x0004001e, 17, 16, 16, // struct of two uint flags
    0x00040020, 18, 9, 17, // push constant block pointer
    0x00040020, 19, 9, 16, // push constant uint pointer
    0x0004003b, 18, 20, 9,
    0x0004002b, 16, 21, 0, // uint zero
    0x0004002b, 16, 22, 1, // uint one
    0x00020014, 23, // bool
    0x00040017, 24, 23, 4, // bvec4
    0x0004002b, 2, 25, 0, // float zero
    0x00050036, 1, 26, 0, 7,
    0x000200f8, 27,
    0x0004003d, 4, 28, 13, // load UV
    0x0004003d, 6, 29, 15, // load sampled image
    0x00070058, 3, 30, 29, 28, 2, 25, // image sample at LOD zero
    0x0004003d, 3, 31, 12, // load diffuse
    0x00050085, 3, 32, 30, 31, // multiply texel by diffuse
    0x00050041, 19, 33, 20, 21, // color flag address
    0x0004003d, 16, 34, 33,
    0x000500ab, 23, 35, 34, 21, // color flag != 0
    0x00050041, 19, 36, 20, 22, // alpha flag address
    0x0004003d, 16, 37, 36,
    0x000500ab, 23, 38, 37, 21, // alpha flag != 0
    0x00070050, 24, 39, 35, 35, 35, 38, // bvec4 of component selection
    0x000600a9, 3, 40, 39, 32, 30, // select multiplied or plain texture components
    0x0003003e, 14, 40,
    0x000100fd,
    0x00010038,
};

// Two-stage VS forwards position, diffuse, and one UV pair per sampled image.
// Two-stage FS samples set 0 bindings 0 and 1 at LOD zero. Stage 0 independently
// selects the first texel or multiplies it with diffuse for RGB and alpha.
// Stage 1 independently keeps current (0), selects its texel (1), or multiplies
// its texel with stage 0's result (2). Push constants select these four operations.
// Inputs are native/shaders/d3d9_two_stage.vert and native/shaders/d3d9_two_stage.frag.
// Compile each with glslangValidator -V --target-env vulkan1.0 -Os -g0.
constexpr std::uint32_t up_dual_texture_vertex_spirv[]{
    0x07230203, 0x00010000, 0x0008000b, 0x00000021, 0x00000000, 0x00020011, 0x00000001, 0x0006000b,
    0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e, 0x00000000, 0x00000001,
    0x000d000f, 0x00000000, 0x00000004, 0x6e69616d, 0x00000000, 0x0000000d, 0x00000011, 0x00000015,
    0x00000016, 0x0000001a, 0x0000001c, 0x0000001e, 0x0000001f, 0x00030047, 0x0000000b, 0x00000002,
    0x00050048, 0x0000000b, 0x00000000, 0x0000000b, 0x00000000, 0x00050048, 0x0000000b, 0x00000001,
    0x0000000b, 0x00000001, 0x00050048, 0x0000000b, 0x00000002, 0x0000000b, 0x00000003, 0x00050048,
    0x0000000b, 0x00000003, 0x0000000b, 0x00000004, 0x00040047, 0x00000011, 0x0000001e, 0x00000000,
    0x00040047, 0x00000015, 0x0000001e, 0x00000000, 0x00040047, 0x00000016, 0x0000001e, 0x00000001,
    0x00040047, 0x0000001a, 0x0000001e, 0x00000001, 0x00040047, 0x0000001c, 0x0000001e, 0x00000002,
    0x00040047, 0x0000001e, 0x0000001e, 0x00000002, 0x00040047, 0x0000001f, 0x0000001e, 0x00000003,
    0x00020013, 0x00000002, 0x00030021, 0x00000003, 0x00000002, 0x00030016, 0x00000006, 0x00000020,
    0x00040017, 0x00000007, 0x00000006, 0x00000004, 0x00040015, 0x00000008, 0x00000020, 0x00000000,
    0x0004002b, 0x00000008, 0x00000009, 0x00000001, 0x0004001c, 0x0000000a, 0x00000006, 0x00000009,
    0x0006001e, 0x0000000b, 0x00000007, 0x00000006, 0x0000000a, 0x0000000a, 0x00040020, 0x0000000c,
    0x00000003, 0x0000000b, 0x0004003b, 0x0000000c, 0x0000000d, 0x00000003, 0x00040015, 0x0000000e,
    0x00000020, 0x00000001, 0x0004002b, 0x0000000e, 0x0000000f, 0x00000000, 0x00040020, 0x00000010,
    0x00000001, 0x00000007, 0x0004003b, 0x00000010, 0x00000011, 0x00000001, 0x00040020, 0x00000013,
    0x00000003, 0x00000007, 0x0004003b, 0x00000013, 0x00000015, 0x00000003, 0x0004003b, 0x00000010,
    0x00000016, 0x00000001, 0x00040017, 0x00000018, 0x00000006, 0x00000002, 0x00040020, 0x00000019,
    0x00000003, 0x00000018, 0x0004003b, 0x00000019, 0x0000001a, 0x00000003, 0x00040020, 0x0000001b,
    0x00000001, 0x00000018, 0x0004003b, 0x0000001b, 0x0000001c, 0x00000001, 0x0004003b, 0x00000019,
    0x0000001e, 0x00000003, 0x0004003b, 0x0000001b, 0x0000001f, 0x00000001, 0x00050036, 0x00000002,
    0x00000004, 0x00000000, 0x00000003, 0x000200f8, 0x00000005, 0x0004003d, 0x00000007, 0x00000012,
    0x00000011, 0x00050041, 0x00000013, 0x00000014, 0x0000000d, 0x0000000f, 0x0003003e, 0x00000014,
    0x00000012, 0x0004003d, 0x00000007, 0x00000017, 0x00000016, 0x0003003e, 0x00000015, 0x00000017,
    0x0004003d, 0x00000018, 0x0000001d, 0x0000001c, 0x0003003e, 0x0000001a, 0x0000001d, 0x0004003d,
    0x00000018, 0x00000020, 0x0000001f, 0x0003003e, 0x0000001e, 0x00000020, 0x000100fd, 0x00010038,
};

constexpr std::uint32_t up_dual_texture_fragment_spirv[]{
    0x07230203, 0x00010000, 0x0008000b, 0x00000090, 0x00000000, 0x00020011, 0x00000001, 0x0006000b,
    0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e, 0x00000000, 0x00000001,
    0x0009000f, 0x00000004, 0x00000004, 0x6e69616d, 0x00000000, 0x00000011, 0x0000002d, 0x0000004c,
    0x00000050, 0x00030010, 0x00000004, 0x00000007, 0x00040047, 0x0000000d, 0x00000021, 0x00000000,
    0x00040047, 0x0000000d, 0x00000022, 0x00000000, 0x00040047, 0x00000011, 0x0000001e, 0x00000001,
    0x00030047, 0x00000017, 0x00000002, 0x00050048, 0x00000017, 0x00000000, 0x00000023, 0x00000000,
    0x00050048, 0x00000017, 0x00000001, 0x00000023, 0x00000004, 0x00050048, 0x00000017, 0x00000002,
    0x00000023, 0x00000008, 0x00050048, 0x00000017, 0x00000003, 0x00000023, 0x0000000c, 0x00040047,
    0x0000002d, 0x0000001e, 0x00000000, 0x00040047, 0x0000004a, 0x00000021, 0x00000001, 0x00040047,
    0x0000004a, 0x00000022, 0x00000000, 0x00040047, 0x0000004c, 0x0000001e, 0x00000002, 0x00040047,
    0x00000050, 0x0000001e, 0x00000000, 0x00020013, 0x00000002, 0x00030021, 0x00000003, 0x00000002,
    0x00030016, 0x00000006, 0x00000020, 0x00040017, 0x00000007, 0x00000006, 0x00000004, 0x00090019,
    0x0000000a, 0x00000006, 0x00000001, 0x00000000, 0x00000000, 0x00000000, 0x00000001, 0x00000000,
    0x0003001b, 0x0000000b, 0x0000000a, 0x00040020, 0x0000000c, 0x00000000, 0x0000000b, 0x0004003b,
    0x0000000c, 0x0000000d, 0x00000000, 0x00040017, 0x0000000f, 0x00000006, 0x00000002, 0x00040020,
    0x00000010, 0x00000001, 0x0000000f, 0x0004003b, 0x00000010, 0x00000011, 0x00000001, 0x0004002b,
    0x00000006, 0x00000013, 0x00000000, 0x00040015, 0x00000016, 0x00000020, 0x00000000, 0x0006001e,
    0x00000017, 0x00000016, 0x00000016, 0x00000016, 0x00000016, 0x00040020, 0x00000018, 0x00000009,
    0x00000017, 0x0004003b, 0x00000018, 0x00000019, 0x00000009, 0x00040015, 0x0000001a, 0x00000020,
    0x00000001, 0x0004002b, 0x0000001a, 0x0000001b, 0x00000000, 0x00040020, 0x0000001c, 0x00000009,
    0x00000016, 0x0004002b, 0x00000016, 0x0000001f, 0x00000000, 0x00020014, 0x00000020, 0x00040017,
    0x00000022, 0x00000006, 0x00000003, 0x00040020, 0x0000002c, 0x00000001, 0x00000007, 0x0004003b,
    0x0000002c, 0x0000002d, 0x00000001, 0x0004002b, 0x0000001a, 0x00000032, 0x00000001, 0x0004002b,
    0x00000016, 0x0000003a, 0x00000003, 0x00040020, 0x00000040, 0x00000001, 0x00000006, 0x0004003b,
    0x0000000c, 0x0000004a, 0x00000000, 0x0004003b, 0x00000010, 0x0000004c, 0x00000001, 0x00040020,
    0x0000004f, 0x00000003, 0x00000007, 0x0004003b, 0x0000004f, 0x00000050, 0x00000003, 0x0004002b,
    0x0000001a, 0x00000051, 0x00000002, 0x0004002b, 0x00000016, 0x0000005d, 0x00000001, 0x0004002b,
    0x0000001a, 0x0000006c, 0x00000003, 0x00050036, 0x00000002, 0x00000004, 0x00000000, 0x00000003,
    0x000200f8, 0x00000005, 0x0004003d, 0x0000000b, 0x0000000e, 0x0000000d, 0x0004003d, 0x0000000f,
    0x00000012, 0x00000011, 0x00070058, 0x00000007, 0x00000014, 0x0000000e, 0x00000012, 0x00000002,
    0x00000013, 0x00050041, 0x0000001c, 0x0000001d, 0x00000019, 0x0000001b, 0x0004003d, 0x00000016,
    0x0000001e, 0x0000001d, 0x000500aa, 0x00000020, 0x00000021, 0x0000001e, 0x0000001f, 0x000300f7,
    0x00000026, 0x00000000, 0x000400fa, 0x00000021, 0x00000025, 0x00000029, 0x000200f8, 0x00000025,
    0x0008004f, 0x00000022, 0x00000028, 0x00000014, 0x00000014, 0x00000000, 0x00000001, 0x00000002,
    0x000200f9, 0x00000026, 0x000200f8, 0x00000029, 0x0008004f, 0x00000022, 0x0000002b, 0x00000014,
    0x00000014, 0x00000000, 0x00000001, 0x00000002, 0x0004003d, 0x00000007, 0x0000002e, 0x0000002d,
    0x0008004f, 0x00000022, 0x0000002f, 0x0000002e, 0x0000002e, 0x00000000, 0x00000001, 0x00000002,
    0x00050085, 0x00000022, 0x00000030, 0x0000002b, 0x0000002f, 0x000200f9, 0x00000026, 0x000200f8,
    0x00000026, 0x000700f5, 0x00000022, 0x0000008a, 0x00000028, 0x00000025, 0x00000030, 0x00000029,
    0x00050041, 0x0000001c, 0x00000033, 0x00000019, 0x00000032, 0x0004003d, 0x00000016, 0x00000034,
    0x00000033, 0x000500aa, 0x00000020, 0x00000035, 0x00000034, 0x0000001f, 0x000300f7, 0x00000039,
    0x00000000, 0x000400fa, 0x00000035, 0x00000038, 0x0000003d, 0x000200f8, 0x00000038, 0x00050051,
    0x00000006, 0x0000003c, 0x00000014, 0x00000003, 0x000200f9, 0x00000039, 0x000200f8, 0x0000003d,
    0x00050051, 0x00000006, 0x0000003f, 0x00000014, 0x00000003, 0x00050041, 0x00000040, 0x00000041,
    0x0000002d, 0x0000003a, 0x0004003d, 0x00000006, 0x00000042, 0x00000041, 0x00050085, 0x00000006,
    0x00000043, 0x0000003f, 0x00000042, 0x000200f9, 0x00000039, 0x000200f8, 0x00000039, 0x000700f5,
    0x00000006, 0x0000008b, 0x0000003c, 0x00000038, 0x00000043, 0x0000003d, 0x00050051, 0x00000006,
    0x00000045, 0x0000008a, 0x00000000, 0x00050051, 0x00000006, 0x00000046, 0x0000008a, 0x00000001,
    0x00050051, 0x00000006, 0x00000047, 0x0000008a, 0x00000002, 0x00070050, 0x00000007, 0x00000048,
    0x00000045, 0x00000046, 0x00000047, 0x0000008b, 0x0004003d, 0x0000000b, 0x0000004b, 0x0000004a,
    0x0004003d, 0x0000000f, 0x0000004d, 0x0000004c, 0x00070058, 0x00000007, 0x0000004e, 0x0000004b,
    0x0000004d, 0x00000002, 0x00000013, 0x00050041, 0x0000001c, 0x00000052, 0x00000019, 0x00000051,
    0x0004003d, 0x00000016, 0x00000053, 0x00000052, 0x000500aa, 0x00000020, 0x00000054, 0x00000053,
    0x0000001f, 0x000300f7, 0x00000057, 0x00000000, 0x000400fa, 0x00000054, 0x00000056, 0x0000005a,
    0x000200f8, 0x00000056, 0x0008004f, 0x00000022, 0x00000059, 0x00000048, 0x00000048, 0x00000000,
    0x00000001, 0x00000002, 0x000200f9, 0x00000057, 0x000200f8, 0x0000005a, 0x000500aa, 0x00000020,
    0x0000005e, 0x00000053, 0x0000005d, 0x000300f7, 0x00000061, 0x00000000, 0x000400fa, 0x0000005e,
    0x00000060, 0x00000064, 0x000200f8, 0x00000060, 0x0008004f, 0x00000022, 0x00000063, 0x0000004e,
    0x0000004e, 0x00000000, 0x00000001, 0x00000002, 0x000200f9, 0x00000061, 0x000200f8, 0x00000064,
    0x0008004f, 0x00000022, 0x00000066, 0x0000004e, 0x0000004e, 0x00000000, 0x00000001, 0x00000002,
    0x0008004f, 0x00000022, 0x00000068, 0x00000048, 0x00000048, 0x00000000, 0x00000001, 0x00000002,
    0x00050085, 0x00000022, 0x00000069, 0x00000066, 0x00000068, 0x000200f9, 0x00000061, 0x000200f8,
    0x00000061, 0x000700f5, 0x00000022, 0x0000008c, 0x00000063, 0x00000060, 0x00000069, 0x00000064,
    0x000200f9, 0x00000057, 0x000200f8, 0x00000057, 0x000700f5, 0x00000022, 0x0000008d, 0x00000059,
    0x00000056, 0x0000008c, 0x00000061, 0x00050041, 0x0000001c, 0x0000006d, 0x00000019, 0x0000006c,
    0x0004003d, 0x00000016, 0x0000006e, 0x0000006d, 0x000500aa, 0x00000020, 0x0000006f, 0x0000006e,
    0x0000001f, 0x000300f7, 0x00000072, 0x00000000, 0x000400fa, 0x0000006f, 0x00000071, 0x00000075,
    0x000200f8, 0x00000071, 0x000200f9, 0x00000072, 0x000200f8, 0x00000075, 0x000500aa, 0x00000020,
    0x00000078, 0x0000006e, 0x0000005d, 0x000300f7, 0x0000007b, 0x00000000, 0x000400fa, 0x00000078,
    0x0000007a, 0x0000007e, 0x000200f8, 0x0000007a, 0x00050051, 0x00000006, 0x0000007d, 0x0000004e,
    0x00000003, 0x000200f9, 0x0000007b, 0x000200f8, 0x0000007e, 0x00050051, 0x00000006, 0x00000080,
    0x0000004e, 0x00000003, 0x00050085, 0x00000006, 0x00000083, 0x00000080, 0x0000008b, 0x000200f9,
    0x0000007b, 0x000200f8, 0x0000007b, 0x000700f5, 0x00000006, 0x0000008e, 0x0000007d, 0x0000007a,
    0x00000083, 0x0000007e, 0x000200f9, 0x00000072, 0x000200f8, 0x00000072, 0x000700f5, 0x00000006,
    0x0000008f, 0x0000008b, 0x00000071, 0x0000008e, 0x0000007b, 0x00050051, 0x00000006, 0x00000086,
    0x0000008d, 0x00000000, 0x00050051, 0x00000006, 0x00000087, 0x0000008d, 0x00000001, 0x00050051,
    0x00000006, 0x00000088, 0x0000008d, 0x00000002, 0x00070050, 0x00000007, 0x00000089, 0x00000086,
    0x00000087, 0x00000088, 0x0000008f, 0x0003003e, 0x00000050, 0x00000089, 0x000100fd, 0x00010038,
};

constexpr auto up_color_format = vk::Format::eB8G8R8A8Unorm;
constexpr auto up_depth_format = vk::Format::eD24UnormS8Uint;
constexpr auto up_color_layout = Layout::eColorAttachmentOptimal;
constexpr auto up_depth_layout = Layout::eDepthStencilAttachmentOptimal;

constexpr auto up_texture_layout = Layout::eShaderReadOnlyOptimal;
constexpr auto up_texture_usage = Usage::eSampled | Usage::eTransferDst;

VulkanSurfaceDesc texture_description(std::uint32_t width, std::uint32_t height) noexcept {
    return {.format = up_color_format, .extent = {width, height}, .usage = up_texture_usage};
}

struct UpVertex {
    std::array<float, 4> position;
    std::array<float, 4> diffuse;
    std::array<std::array<float, 2>, 2> uv;
};

vk::raii::RenderPass create_up_pass(const vk::raii::Device& device) {
    const std::array attachments{
        vk::AttachmentDescription{.format = up_color_format, .samples = vk::SampleCountFlagBits::e1,
            .loadOp = vk::AttachmentLoadOp::eLoad, .storeOp = vk::AttachmentStoreOp::eStore,
            .stencilLoadOp = vk::AttachmentLoadOp::eDontCare, .stencilStoreOp = vk::AttachmentStoreOp::eDontCare,
            .initialLayout = up_color_layout, .finalLayout = up_color_layout},
        vk::AttachmentDescription{.format = up_depth_format, .samples = vk::SampleCountFlagBits::e1,
            .loadOp = vk::AttachmentLoadOp::eLoad, .storeOp = vk::AttachmentStoreOp::eStore,
            .stencilLoadOp = vk::AttachmentLoadOp::eLoad, .stencilStoreOp = vk::AttachmentStoreOp::eStore,
            .initialLayout = up_depth_layout, .finalLayout = up_depth_layout},
    };
    constexpr vk::AttachmentReference color{0, up_color_layout};
    constexpr vk::AttachmentReference depth{1, up_depth_layout};
    const vk::SubpassDescription subpass{.pipelineBindPoint = vk::PipelineBindPoint::eGraphics,
        .colorAttachmentCount = 1, .pColorAttachments = &color, .pDepthStencilAttachment = &depth};
    return device.createRenderPass({.attachmentCount = 2, .pAttachments = attachments.data(),
        .subpassCount = 1, .pSubpasses = &subpass});
}

GraphicsPipelineCache create_up_pipeline_cache(const vk::raii::Device& device, vk::PipelineLayout layout,
                                               vk::RenderPass pass, std::uint32_t texture_count = 0) {
    constexpr std::array bindings{vk::VertexInputBindingDescription{.stride = sizeof(UpVertex)}};
    constexpr std::array attributes{
        vk::VertexInputAttributeDescription{.location = 0, .format = vk::Format::eR32G32B32A32Sfloat,
            .offset = offsetof(UpVertex, position)},
        vk::VertexInputAttributeDescription{.location = 1, .format = vk::Format::eR32G32B32A32Sfloat,
            .offset = offsetof(UpVertex, diffuse)},
        vk::VertexInputAttributeDescription{.location = 2, .format = vk::Format::eR32G32Sfloat,
            .offset = offsetof(UpVertex, uv)},
        vk::VertexInputAttributeDescription{.location = 3, .format = vk::Format::eR32G32Sfloat,
            .offset = offsetof(UpVertex, uv) + sizeof(std::array<float, 2>)},
    };
    const std::array<std::span<const std::uint32_t>, 3> vertex_shaders{
        up_vertex_spirv, up_texture_vertex_spirv, up_dual_texture_vertex_spirv,
    };
    const std::array<std::span<const std::uint32_t>, 3> fragment_shaders{
        up_fragment_spirv, up_texture_fragment_spirv, up_dual_texture_fragment_spirv,
    };
    return GraphicsPipelineCache(device, create_shader_module(device, vertex_shaders[texture_count]),
        create_shader_module(device, fragment_shaders[texture_count]),
        GraphicsPipelineFamily{.layout = layout, .render_pass = pass, .bindings = bindings,
            .attributes = std::span(attributes).first(2 + texture_count)}, 8);
}

vk::raii::DescriptorSetLayout create_up_texture_set_layout(const vk::raii::Device& device, std::uint32_t texture_count) {
    constexpr vk::DescriptorSetLayoutBinding sampler{.descriptorType = vk::DescriptorType::eCombinedImageSampler,
        .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment};
    auto bindings = std::array{sampler, sampler};
    bindings[1].binding = 1;
    return device.createDescriptorSetLayout({.bindingCount = texture_count, .pBindings = bindings.data()});
}

vk::raii::PipelineLayout create_up_texture_layout(const vk::raii::Device& device, vk::DescriptorSetLayout set_layout,
                                                std::uint32_t texture_count) {
    const vk::PushConstantRange combine{.stageFlags = vk::ShaderStageFlagBits::eFragment, .offset = 0,
                                        .size = texture_count * 2u * static_cast<std::uint32_t>(sizeof(std::uint32_t))};
    return device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &set_layout,
                                        .pushConstantRangeCount = 1, .pPushConstantRanges = &combine});
}

vk::raii::DescriptorPool create_up_texture_pool(const vk::raii::Device& device, std::uint32_t texture_count) {
    const vk::DescriptorPoolSize size{.type = vk::DescriptorType::eCombinedImageSampler, .descriptorCount = texture_count};
    return device.createDescriptorPool({.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
        .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &size});
}

class UpTexturePipeline {
public:
    UpTexturePipeline(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device, vk::RenderPass pass,
                      std::uint32_t texture_count)
        : device_(device), texture_count_(texture_count), samplers_(physical, device), sampler_(samplers_.acquire({
              .address_u = vk::SamplerAddressMode::eClampToEdge,
              .address_v = vk::SamplerAddressMode::eClampToEdge,
              .address_w = vk::SamplerAddressMode::eClampToEdge, .max_lod = 0.0f,
          })),
          set_layout_(create_up_texture_set_layout(device, texture_count)),
          layout_(create_up_texture_layout(device, *set_layout_, texture_count)),
          pool_(create_up_texture_pool(device, texture_count)),
          sets_(device.allocateDescriptorSets({.descriptorPool = *pool_, .descriptorSetCount = 1,
                                                .pSetLayouts = &*set_layout_})),
          pipelines_(create_up_pipeline_cache(device, *layout_, pass, texture_count)) {}

    [[nodiscard]] auto pipeline(const GraphicsPipelineState& state) { return pipelines_.acquire(state); }

    void bind_textures(const std::array<const VulkanSurface*, 2>& textures) const {
        std::array<vk::DescriptorImageInfo, 2> images{};
        std::array<vk::WriteDescriptorSet, 2> writes{};
        for (std::uint32_t index = 0; index < texture_count_; ++index) {
            images[index] = vk::DescriptorImageInfo{.sampler = **sampler_, .imageView = textures[index]->view(), .imageLayout = up_texture_layout};
            writes[index] = vk::WriteDescriptorSet{.dstSet = *sets_.front(), .dstBinding = index, .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &images[index]};
        }
        device_.updateDescriptorSets(std::span(writes).first(texture_count_), {});
    }

    void bind_draw(const vk::raii::CommandBuffer& command,
                   const std::array<Win32D3d9TextureCombiner, 2>& combiners) const {
        command.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *layout_, 0, *sets_.front(), {});
        using Op = Win32D3d9TextureOp;
        const auto stage1 = [](Op op) -> std::uint32_t {
            if (op == Op::keep_current) {
                return 0;
            }
            return op == Op::select_texture ? 1 : 2;
        };
        const std::array<std::uint32_t, 4> combine_flags{
            combiners[0].color == Op::modulate_texture_diffuse, combiners[0].alpha == Op::modulate_texture_diffuse,
            stage1(combiners[1].color), stage1(combiners[1].alpha),
        };
        command.pushConstants<std::uint32_t>(*layout_, vk::ShaderStageFlagBits::eFragment, 0,
                                             std::span(combine_flags).first(texture_count_ * 2u));
    }

private:
    const vk::raii::Device& device_;
    std::uint32_t texture_count_;
    SamplerCache samplers_;
    SamplerCache::Lease sampler_;
    vk::raii::DescriptorSetLayout set_layout_;
    vk::raii::PipelineLayout layout_;
    vk::raii::DescriptorPool pool_;
    std::vector<vk::raii::DescriptorSet> sets_;
    GraphicsPipelineCache pipelines_;
};

} // namespace

class VulkanD3d9TransferQueue::DrawQueue {
public:
    DrawQueue(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
              const vk::raii::Queue& queue, std::uint32_t family)
        : physical_(physical), device_(device), queue_(queue),
          can_blend_(static_cast<bool>(physical.getFormatProperties(up_color_format).optimalTilingFeatures &
                                       vk::FormatFeatureFlagBits::eColorAttachmentBlend)),
          pass_(create_up_pass(device)), layout_(device.createPipelineLayout({})),
          pipelines_(create_up_pipeline_cache(device, *layout_, *pass_)),
          staging_(physical, device, queue, family, 2, sizeof(UpVertex) * 6) {}

    template<class Vertex>
    std::uint32_t draw(const VulkanSurface& color, const VulkanSurface& depth,
        const std::array<const VulkanSurface*, 2>& textures,
        std::span<const Vertex> vertices, const Win32D3d9DrawState& state, bool opaque_color,
        const std::array<Win32D3d9TextureCombiner, 2>& combiners) {
        constexpr auto invalid = static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
        if (state.alpha_blend && !can_blend_) {
            return static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE);
        }
        const std::uint32_t texture_count = textures[1] ? 2u : textures[0] ? 1u : 0u;
        const auto extent = color.description().extent;
        vk::Rect2D scissor{.extent = extent};
        if (state.viewport_clip) {
            const auto& clip = *state.viewport_clip;
            if (clip.left < 0 || clip.top < 0 || clip.right <= clip.left || clip.bottom <= clip.top ||
                static_cast<std::uint32_t>(clip.right) > extent.width || static_cast<std::uint32_t>(clip.bottom) > extent.height) {
                return invalid;
            }
            scissor.offset = vk::Offset2D{clip.left, clip.top};
            scissor.extent = vk::Extent2D{static_cast<std::uint32_t>(clip.right - clip.left),
                                          static_cast<std::uint32_t>(clip.bottom - clip.top)};
        }
        const float width = static_cast<float>(extent.width);
        const float height = static_cast<float>(extent.height);
        std::vector<UpVertex> converted;
        converted.reserve(vertices.size());
        for (const auto& input : vertices) {
            if (!(input.x >= -0.5f && input.x <= width - 0.5f && input.y >= -0.5f && input.y <= height - 0.5f &&
                  input.z >= 0.0f && input.z <= 1.0f) || input.rhw != 1.0f) {
                return invalid;
            }
            // D3D9 integer pixel centers map to Vulkan pixel centers at half-integers.
            const std::array position{(input.x + 0.5f) * 2.0f / width - 1.0f,
                                      (input.y + 0.5f) * 2.0f / height - 1.0f, input.z, 1.0f};
            const auto channel = [&](unsigned shift) {
                return static_cast<float>((input.diffuse >> shift) & 255u) / 255.0f;
            };
            std::array<std::array<float, 2>, 2> uv{};
            if constexpr (std::is_same_v<Vertex, Win32D3d9XyzrhwDiffuseTextureVertex>) {
                uv[0] = {input.u, input.v};
            } else if constexpr (std::is_same_v<Vertex, Win32D3d9XyzrhwDiffuseDualTextureVertex>) {
                uv[0] = {input.u0, input.v0};
                uv[1] = {input.u1, input.v1};
            }
            for (const auto& coordinate : std::span(uv).first(texture_count)) {
                if (!(std::abs(coordinate[0]) <= win32_d3d9_stage0_texture_uv_bound &&
                      std::abs(coordinate[1]) <= win32_d3d9_stage0_texture_uv_bound)) {
                    return invalid;
                }
            }
            converted.push_back({position, {channel(16), channel(8), channel(0), channel(24)}, uv});
        }
        auto depth_compare = vk::CompareOp::eLessOrEqual;
        if (state.depth_compare == D3DCMP_LESS) {
            depth_compare = vk::CompareOp::eLess;
        } else if (state.depth_compare == D3DCMP_ALWAYS) {
            depth_compare = vk::CompareOp::eAlways;
        }
        GraphicsPipelineState pipeline_state{
            .depth_test = true, .depth_write = state.depth_write, .depth_compare = depth_compare,
            .cull = state.cull == D3DCULL_NONE ? vk::CullModeFlags{} : vk::CullModeFlagBits::eBack,
            .front_face = state.cull == D3DCULL_CW ? vk::FrontFace::eCounterClockwise : vk::FrontFace::eClockwise,
        };
        if (state.alpha_blend) {
            auto& blend = pipeline_state.blend;
            blend.blendEnable = true;
            blend.srcColorBlendFactor = blend.srcAlphaBlendFactor = state.source_blend == D3DBLEND_SRCALPHA
                ? vk::BlendFactor::eSrcAlpha : vk::BlendFactor::eOne;
            blend.dstColorBlendFactor = blend.dstAlphaBlendFactor = state.destination_blend == D3DBLEND_INVSRCALPHA
                ? vk::BlendFactor::eOneMinusSrcAlpha : vk::BlendFactor::eZero;
        }
        if (opaque_color) {
            // X8 surfaces are initialized and uploaded with alpha 255. Retain that byte when rasterizing.
            pipeline_state.blend.colorWriteMask &= ~vk::ColorComponentFlagBits::eA;
        }
        UpTexturePipeline* texture_pipeline{};
        if (texture_count) {
            auto& textured = textured_[texture_count - 1];
            if (!textured) {
                textured.emplace(physical_, device_, *pass_, texture_count);
            }
            texture_pipeline = &*textured;
            texture_pipeline->bind_textures(textures);
        }
        const auto pipeline = texture_pipeline ? texture_pipeline->pipeline(pipeline_state) : pipelines_.acquire(pipeline_state);
        const std::array views{color.view(), depth.view()};
        const auto framebuffer = device_.createFramebuffer({.renderPass = *pass_, .attachmentCount = 2,
            .pAttachments = views.data(), .width = extent.width, .height = extent.height, .layers = 1});
        const auto bytes = std::as_bytes(std::span(converted));
        const auto slot = staging_.begin_frame(bytes.size());
        if (!slot) {
            return static_cast<std::uint32_t>(D3DERR_DEVICELOST);
        }
        try {
            const auto geometry = staging_.upload(bytes);
            const auto& command = staging_.command();
            const auto transition = [&](bool entering) {
                std::array<vk::ImageMemoryBarrier2, 4> barriers{
                    surface_barrier(color, up_color_layout, Stage::eColorAttachmentOutput,
                        Access::eColorAttachmentRead | Access::eColorAttachmentWrite, true, entering),
                    surface_barrier(depth, up_depth_layout, Stage::eEarlyFragmentTests | Stage::eLateFragmentTests,
                        Access::eDepthStencilAttachmentRead | Access::eDepthStencilAttachmentWrite, true, entering),
                };
                std::uint32_t count = 2;
                if (textures[0]) {
                    barriers[count++] = surface_barrier(*textures[0], up_texture_layout, Stage::eFragmentShader,
                                                        Access::eShaderSampledRead, true, entering);
                }
                // Both stage bindings may reference the same image. Transition it once.
                if (textures[1] && textures[1] != textures[0]) {
                    barriers[count++] = surface_barrier(*textures[1], up_texture_layout, Stage::eFragmentShader,
                                                        Access::eShaderSampledRead, true, entering);
                }
                command.pipelineBarrier2({.imageMemoryBarrierCount = count, .pImageMemoryBarriers = barriers.data()});
            };
            transition(true);
            command.beginRenderPass({.renderPass = *pass_, .framebuffer = *framebuffer, .renderArea = {.extent = extent}},
                                    vk::SubpassContents::eInline);
            command.bindPipeline(vk::PipelineBindPoint::eGraphics, **pipeline);
            if (texture_pipeline) {
                texture_pipeline->bind_draw(command, combiners);
            }
            command.setViewport(0, vk::Viewport{.width = width, .height = height, .maxDepth = 1.0f});
            // Pretransformed positions and depth use the full attachment coordinate system.
            command.setScissor(0, scissor);
            command.setStencilReference(vk::StencilFaceFlagBits::eFrontAndBack, 0);
            constexpr std::array blend_constants{0.0f, 0.0f, 0.0f, 0.0f};
            command.setBlendConstants(blend_constants.data());
            command.bindVertexBuffers(0, geometry.buffer, geometry.vertex_offset);
            command.draw(static_cast<std::uint32_t>(converted.size()), 1, 0, 0);
            command.endRenderPass();
            transition(false);
            staging_.submit();
        } catch (...) {
            staging_.discard_frame();
            throw;
        }
        // Keep the framebuffer, pipeline and input image leases alive if a wait needs retrying.
        for (;;) {
            try {
                if (staging_.wait_for_frame(*slot, std::numeric_limits<std::uint64_t>::max())) {
                    return S_OK;
                }
            } catch (const vk::OutOfHostMemoryError&) {
            } catch (const vk::OutOfDeviceMemoryError&) {
            }
            try {
                queue_.waitIdle();
                return S_OK;
            } catch (const vk::OutOfHostMemoryError&) {
            } catch (const vk::OutOfDeviceMemoryError&) {
            }
            std::this_thread::yield();
        }
    }

private:
    const vk::raii::PhysicalDevice& physical_;
    const vk::raii::Device& device_;
    const vk::raii::Queue& queue_;
    bool can_blend_;
    vk::raii::RenderPass pass_;
    vk::raii::PipelineLayout layout_;
    GraphicsPipelineCache pipelines_;
    std::array<std::optional<UpTexturePipeline>, 2> textured_;
    DynamicGeometryStaging staging_;
};

VulkanD3d9TransferQueue::VulkanD3d9TransferQueue(const vk::raii::Device& device, std::uint32_t queue_family)
    : device_(device), queue_(device.getQueue(queue_family, 0)),
      pool_(device.createCommandPool({.flags = vk::CommandPoolCreateFlagBits::eTransient,
                                      .queueFamilyIndex = queue_family})), queue_family_(queue_family) {}

VulkanD3d9TransferQueue::~VulkanD3d9TransferQueue() = default;

template<class Vertex>
std::uint32_t VulkanD3d9TransferQueue::draw_primitive_up(const vk::raii::PhysicalDevice& physical,
    const VulkanSurface& color, const VulkanSurface& depth, const std::array<const VulkanSurface*, 2>& textures,
    std::span<const Vertex> vertices, const Win32D3d9DrawState& state, bool opaque_color,
    const std::array<Win32D3d9TextureCombiner, 2>& combiners) {
    if (!draw_queue_) {
        draw_queue_ = std::make_unique<DrawQueue>(physical, device_, queue_, queue_family_);
    }
    return draw_queue_->draw(color, depth, textures, vertices, state, opaque_color, combiners);
}

std::uint32_t VulkanD3d9TransferQueue::initialize_opaque_color(const VulkanSurface& surface) {
    return submit_surface_work(device_, queue_, *pool_, [&](const vk::raii::CommandBuffer& command) {
        constexpr auto layout = Layout::eTransferDstOptimal;
        const auto destination = surface_barrier(surface, layout, Stage::eClear, Access::eTransferWrite, false, true);
        command.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &destination});
        constexpr vk::ClearColorValue opaque_black{.float32 = std::array{0.0f, 0.0f, 0.0f, 1.0f}};
        command.clearColorImage(surface.image(), layout, opaque_black, surface.range());
        const auto idle = surface_barrier(surface, layout, Stage::eClear, Access::eTransferWrite, true, false);
        command.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &idle});
    });
}

std::uint32_t VulkanD3d9TransferQueue::submit(VulkanD3d9Blit blit, bool source_initialized,
                                             bool destination_initialized) {
    const bool alias = blit.source == blit.destination;
    const auto source_stages = blit.work.source_stages();
    const auto destination_stage = blit.work.destination_stage();
    if (!destination_stage) {
        return S_OK;
    }
    const auto stages = alias ? source_stages | destination_stage : source_stages;
    const auto access = alias ? Access::eTransferRead | Access::eTransferWrite : vk::AccessFlags2{Access::eTransferRead};
    const auto transition = [&](const vk::raii::CommandBuffer& command, bool to_transfer) {
        const std::array barriers{
            surface_barrier(*blit.source, blit.source_layout, stages, access,
                             !to_transfer || source_initialized, to_transfer),
            surface_barrier(*blit.destination, blit.destination_layout, destination_stage, Access::eTransferWrite,
                             !to_transfer || destination_initialized, to_transfer),
        };
        command.pipelineBarrier2({.imageMemoryBarrierCount = alias ? 1u : 2u, .pImageMemoryBarriers = barriers.data()});
    };

    return submit_surface_work(device_, queue_, *pool_, [&](const vk::raii::CommandBuffer& command) {
        transition(command, true);
        static_cast<void>(blit.work.record(command));
        transition(command, false);
    });
}

std::uint32_t VulkanD3d9TransferQueue::copy_standalone_color(const VulkanSurface& source, const VulkanSurface& destination,
                                                           bool source_initialized, bool destination_initialized) {
    constexpr auto source_layout = Layout::eTransferSrcOptimal;
    constexpr auto destination_layout = Layout::eTransferDstOptimal;
    const auto& src = source.description();
    const auto& dst = destination.description();
    const bool supported = src.format == vk::Format::eR5G6B5UnormPack16 ||
                           src.format == vk::Format::eA1R5G5B5UnormPack16 || src.format == vk::Format::eA8UnormKHR;
    if (source.image() == destination.image() || src.extent != dst.extent || !supported ||
        dst.format != src.format || !(src.usage & Usage::eTransferSrc) || !(dst.usage & Usage::eTransferDst)) {
        return static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
    }
    return submit_surface_work(device_, queue_, *pool_, [&](const vk::raii::CommandBuffer& command) {
        const auto transition = [&](bool to_copy) {
            const std::array barriers{
                surface_barrier(source, source_layout, Stage::eCopy, Access::eTransferRead,
                                !to_copy || source_initialized, to_copy),
                surface_barrier(destination, destination_layout, Stage::eCopy, Access::eTransferWrite,
                                !to_copy || destination_initialized, to_copy),
            };
            command.pipelineBarrier2({.imageMemoryBarrierCount = 2, .pImageMemoryBarriers = barriers.data()});
        };
        transition(true);
        constexpr vk::ImageSubresourceLayers layer{.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1};
        const vk::ImageCopy2 region{.srcSubresource = layer, .dstSubresource = layer,
                                   .extent = {src.extent.width, src.extent.height, 1}};
        command.copyImage2({.srcImage = source.image(), .srcImageLayout = source_layout,
                            .dstImage = destination.image(), .dstImageLayout = destination_layout,
                            .regionCount = 1, .pRegions = &region});
        transition(false);
    });
}

std::uint32_t VulkanD3d9TransferQueue::clear_attachments(VulkanSurfaceLease color, VulkanSurfaceLease depth_stencil,
    bool color_initialized, bool depth_initialized, vk::ClearColorValue color_value, vk::ClearDepthStencilValue depth_value) {
    return clear_attachments(std::move(color), std::move(depth_stencil), color_initialized, depth_initialized,
                             color_value, depth_value, true);
}

std::uint32_t VulkanD3d9TransferQueue::clear_attachments(VulkanSurfaceLease color, VulkanSurfaceLease depth_stencil,
    bool color_initialized, bool depth_initialized, vk::ClearColorValue color_value,
    vk::ClearDepthStencilValue depth_value, bool clear_stencil) try {
    constexpr auto color_layout = Layout::eColorAttachmentOptimal;
    constexpr auto depth_layout = Layout::eDepthStencilAttachmentOptimal;
    constexpr auto depth_stages = Stage::eEarlyFragmentTests | Stage::eLateFragmentTests;
    const auto color_format = color ? color->description().format : vk::Format::eUndefined;
    const auto depth_format = depth_stencil ? depth_stencil->description().format : vk::Format::eUndefined;
    const bool supported_color = color_format == vk::Format::eB8G8R8A8Unorm ||
        color_format == vk::Format::eR5G6B5UnormPack16 || color_format == vk::Format::eA1R5G5B5UnormPack16 ||
        color_format == vk::Format::eA8UnormKHR;
    const bool has_stencil = depth_format == vk::Format::eD24UnormS8Uint;
    const bool depth_only = depth_format == vk::Format::eD16Unorm || depth_format == vk::Format::eX8D24UnormPack32;
    if (!color || !depth_stencil || !color->view() || !depth_stencil->view() ||
        !supported_color || (!has_stencil && !depth_only) ||
        !(color->description().usage & Usage::eColorAttachment) ||
        !(depth_stencil->description().usage & Usage::eDepthStencilAttachment) ||
        color->description().extent != depth_stencil->description().extent ||
        !(depth_value.depth >= 0.0f && depth_value.depth <= 1.0f) || depth_value.stencil > (has_stencil ? 255u : 0u)) {
        return static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
    }
    auto stencil_load = vk::AttachmentLoadOp::eDontCare;
    auto depth_access = vk::AccessFlags2{Access::eDepthStencilAttachmentWrite};
    if (has_stencil) {
        if (clear_stencil) {
            stencil_load = vk::AttachmentLoadOp::eClear;
        } else if (depth_initialized) {
            stencil_load = vk::AttachmentLoadOp::eLoad;
            depth_access |= Access::eDepthStencilAttachmentRead;
        }
    }
    const auto extent = color->description().extent;
    const std::array attachments{
        vk::AttachmentDescription{.format = color_format, .samples = vk::SampleCountFlagBits::e1,
            .loadOp = vk::AttachmentLoadOp::eClear, .storeOp = vk::AttachmentStoreOp::eStore,
            .stencilLoadOp = vk::AttachmentLoadOp::eDontCare, .stencilStoreOp = vk::AttachmentStoreOp::eDontCare,
            .initialLayout = color_layout, .finalLayout = color_layout},
        vk::AttachmentDescription{.format = depth_format, .samples = vk::SampleCountFlagBits::e1,
            .loadOp = vk::AttachmentLoadOp::eClear, .storeOp = vk::AttachmentStoreOp::eStore,
            .stencilLoadOp = stencil_load,
            .stencilStoreOp = has_stencil ? vk::AttachmentStoreOp::eStore : vk::AttachmentStoreOp::eDontCare,
            .initialLayout = depth_layout, .finalLayout = depth_layout},
    };
    constexpr vk::AttachmentReference color_ref{0, color_layout};
    constexpr vk::AttachmentReference depth_ref{1, depth_layout};
    const vk::SubpassDescription subpass{.pipelineBindPoint = vk::PipelineBindPoint::eGraphics,
        .colorAttachmentCount = 1, .pColorAttachments = &color_ref, .pDepthStencilAttachment = &depth_ref};
    const auto pass = device_.createRenderPass({.attachmentCount = 2, .pAttachments = attachments.data(),
        .subpassCount = 1, .pSubpasses = &subpass});
    const std::array views{color->view(), depth_stencil->view()};
    const auto framebuffer = device_.createFramebuffer({.renderPass = *pass, .attachmentCount = 2,
        .pAttachments = views.data(), .width = extent.width, .height = extent.height, .layers = 1});
    const std::array clears{vk::ClearValue{.color = color_value}, vk::ClearValue{.depthStencil = depth_value}};
    return submit_surface_work(device_, queue_, *pool_, [&](const vk::raii::CommandBuffer& command) {
        const auto transition = [&](bool to_attachment) {
            const std::array barriers{
                surface_barrier(*color, color_layout, Stage::eColorAttachmentOutput, Access::eColorAttachmentWrite,
                                !to_attachment || color_initialized, to_attachment),
                surface_barrier(*depth_stencil, depth_layout, depth_stages, depth_access,
                                !to_attachment || depth_initialized, to_attachment),
            };
            command.pipelineBarrier2({.imageMemoryBarrierCount = 2, .pImageMemoryBarriers = barriers.data()});
        };
        transition(true);
        command.beginRenderPass({.renderPass = *pass, .framebuffer = *framebuffer, .renderArea = {.extent = extent},
            .clearValueCount = 2, .pClearValues = clears.data()}, vk::SubpassContents::eInline);
        command.endRenderPass();
        transition(false);
    });
} catch (const vk::DeviceLostError&) {
    return static_cast<std::uint32_t>(D3DERR_DEVICELOST);
}

std::uint32_t VulkanD3d9TransferQueue::read_color(const vk::raii::PhysicalDevice& physical,
                                                 const VulkanSurface& surface, std::span<std::byte> pixels) {
    const PixelStaging staging(device_, physical, pixels.size(), vk::BufferUsageFlagBits::eTransferDst);
    if (!*staging.storage) {
        return static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE);
    }
    const auto extent = surface.description().extent;
    const auto status = submit_surface_work(device_, queue_, *pool_, [&](const vk::raii::CommandBuffer& command) {
        constexpr auto layout = Layout::eTransferSrcOptimal;
        const auto source = surface_barrier(surface, layout, Stage::eCopy, Access::eTransferRead, true, true);
        command.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &source});
        const vk::BufferImageCopy region{.imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1},
            .imageExtent = {extent.width, extent.height, 1}};
        command.copyImageToBuffer(surface.image(), layout, *staging.buffer, region);
        const auto idle = surface_barrier(surface, layout, Stage::eCopy, Access::eTransferRead, true, false);
        constexpr vk::MemoryBarrier2 host{.srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
            .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead};
        command.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host,
                                  .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &idle});
    });
    if (status != S_OK) {
        return status;
    }
    const auto* mapped = staging.storage.mapMemory(0, VK_WHOLE_SIZE);
    try {
        if (!staging.coherent) {
            device_.invalidateMappedMemoryRanges(vk::MappedMemoryRange{.memory = *staging.storage, .size = VK_WHOLE_SIZE});
        }
        std::memcpy(pixels.data(), mapped, pixels.size());
    } catch (...) {
        staging.storage.unmapMemory();
        throw;
    }
    staging.storage.unmapMemory();
    return S_OK;
}

std::uint32_t VulkanD3d9TransferQueue::write_bgra(const vk::raii::PhysicalDevice& physical, const VulkanSurface& surface,
                                                 std::span<const std::byte> pixels, bool opaque, bool initialized) {
    const PixelStaging staging(device_, physical, pixels.size(), vk::BufferUsageFlagBits::eTransferSrc);
    if (!*staging.storage) {
        return static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE);
    }
    auto* mapped = static_cast<std::byte*>(staging.storage.mapMemory(0, VK_WHOLE_SIZE));
    std::memcpy(mapped, pixels.data(), pixels.size());
    if (opaque) {
        for (std::size_t offset = 3; offset < pixels.size(); offset += 4) {
            mapped[offset] = std::byte{0xff};
        }
    }
    try {
        if (!staging.coherent) {
            device_.flushMappedMemoryRanges(vk::MappedMemoryRange{.memory = *staging.storage, .size = VK_WHOLE_SIZE});
        }
    } catch (...) {
        staging.storage.unmapMemory();
        throw;
    }
    staging.storage.unmapMemory();
    const auto extent = surface.description().extent;
    return submit_surface_work(device_, queue_, *pool_, [&](const vk::raii::CommandBuffer& command) {
        constexpr auto layout = Layout::eTransferDstOptimal;
        const auto destination = surface_barrier(surface, layout, Stage::eCopy, Access::eTransferWrite, initialized, true);
        constexpr vk::MemoryBarrier2 host{.srcStageMask = Stage::eHost, .srcAccessMask = Access::eHostWrite,
            .dstStageMask = Stage::eCopy, .dstAccessMask = Access::eTransferRead};
        command.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host,
                                  .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &destination});
        const vk::BufferImageCopy region{.imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1},
            .imageExtent = {extent.width, extent.height, 1}};
        command.copyBufferToImage(*staging.buffer, surface.image(), layout, region);
        const auto idle = surface_barrier(surface, layout, Stage::eCopy, Access::eTransferWrite, true, false);
        command.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &idle});
    });
}

VulkanD3d9Surfaces::VulkanD3d9Surfaces(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                                       Schedule schedule)
    : physical_(physical), store_(std::make_shared<VulkanSurfaceStore>(physical, device)), schedule_(std::move(schedule)) {
    if (!schedule_) {
        throw std::invalid_argument("Vulkan D3D9 surfaces require a scheduler");
    }
}

VulkanD3d9Surfaces::VulkanD3d9Surfaces(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                                       std::uint32_t transfer_queue_family)
    : VulkanD3d9Surfaces(physical, device, transfer_queue_family, false) {}

VulkanD3d9Surfaces::VulkanD3d9Surfaces(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                                       std::uint32_t transfer_queue_family, bool maintenance5_enabled)
    : physical_(physical), store_(std::make_shared<VulkanSurfaceStore>(physical, device)),
      transfer_queue_(std::make_unique<VulkanD3d9TransferQueue>(device, transfer_queue_family)),
      maintenance5_enabled_(maintenance5_enabled) {}

std::unique_ptr<Win32D3d9Surface> VulkanD3d9Surfaces::create_surface(const Win32D3d9SurfaceDesc& description) {
    const auto surface_desc = surface_description(description, maintenance5_enabled_);
    const bool standalone_opaque = !description.implicit_color && !description.depth_stencil &&
        (description.format == D3DFMT_X8R8G8B8 || description.format == D3DFMT_X1R5G5B5);
    const bool copy_only = !description.depth_stencil && standalone_copy_format(description.format);
    if (!surface_desc || ((standalone_opaque || copy_only) && !transfer_queue_) ||
        (standalone_opaque && description.lockable)) {
        return nullptr;
    }
    auto surface = std::make_unique<OwnedSurface>(store_, description);
    try {
        surface->id = store_->create(*surface_desc);
        if (standalone_opaque) {
            // Keep the backing opaque for guest formats whose alpha bits are unused.
            if (transfer_queue_->initialize_opaque_color(*store_->acquire(surface->id)) != S_OK) {
                return nullptr;
            }
            surface->initialized = true;
        }
    } catch (const vk::FormatNotSupportedError&) {
        return nullptr;
    } catch (const vk::OutOfDeviceMemoryError&) {
        throw std::bad_alloc();
    } catch (const vk::OutOfHostMemoryError&) {
        throw std::bad_alloc();
    }
    return surface;
}

bool VulkanD3d9Surfaces::supports_surface_format(std::uint32_t format, bool depth_stencil) const {
    if (!depth_stencil && (format == D3DFMT_X8R8G8B8 || standalone_copy_format(format)) && !transfer_queue_) {
        return false;
    }
    const auto description = surface_description({1, 1, format, depth_stencil}, maintenance5_enabled_);
    return description && store_->supports(*description);
}

bool VulkanD3d9Surfaces::supports_attachment_pair(std::uint32_t color, std::uint32_t depth) const {
    if (!transfer_queue_ || !attachment_pair_formats(color, depth)) {
        return false;
    }
    const auto target = surface_description({.width = 1, .height = 1, .format = color, .implicit_color = true},
                                            maintenance5_enabled_);
    return target && store_->supports(*target) && supports_surface_format(depth, true);
}

VulkanSurfaceLease VulkanD3d9Surfaces::acquire_surface(const Win32D3d9Surface& surface) const {
    const auto* owned = dynamic_cast<const OwnedSurface*>(&surface);
    return owned && owned->store == store_ ? store_->acquire(owned->id) : nullptr;
}

std::optional<std::uint32_t> VulkanD3d9Surfaces::clear_attachment_pair(Win32D3d9Surface& color,
                                                                    Win32D3d9Surface& depth) try {
    if (!transfer_queue_) {
        return std::nullopt;
    }
    auto color_lease = acquire_surface(color);
    auto depth_lease = acquire_surface(depth);
    if (!color_lease || !depth_lease) {
        return static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
    }
    auto& color_surface = static_cast<OwnedSurface&>(color);
    auto& depth_surface = static_cast<OwnedSurface&>(depth);
    if (!attachment_pair_formats(color_surface.guest_format, depth_surface.guest_format)) {
        return static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
    }
    const auto alpha = color_surface.guest_format == D3DFMT_X8R8G8B8 ||
                       color_surface.guest_format == D3DFMT_X1R5G5B5 ? 1.0f : 0.0f;
    const auto result = transfer_queue_->clear_attachments(std::move(color_lease), std::move(depth_lease),
        color_surface.initialized, depth_surface.initialized, {.float32 = std::array{0.0f, 0.0f, 0.0f, alpha}});
    if (result == S_OK) {
        color_surface.initialized = true;
        depth_surface.initialized = true;
    }
    return result;
} catch (const vk::OutOfDeviceMemoryError&) {
    return static_cast<std::uint32_t>(E_OUTOFMEMORY);
} catch (const vk::OutOfHostMemoryError&) {
    return static_cast<std::uint32_t>(E_OUTOFMEMORY);
}

bool VulkanD3d9Surfaces::supports_explicit_alpha_depth_clear(std::uint32_t depth_format) const {
    return transfer_queue_ && maintenance5_enabled_ && explicit_alpha_depth_format(depth_format) &&
           supports_surface_format(D3DFMT_A8, false) &&
           supports_surface_format(depth_format, true);
}

std::uint32_t VulkanD3d9Surfaces::clear_explicit_alpha_depth(Win32D3d9Surface& color, Win32D3d9Surface& depth,
    std::uint32_t argb, float z, std::optional<std::uint8_t> stencil) try {
    if (!transfer_queue_ || !maintenance5_enabled_) {
        return static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE);
    }
    constexpr auto invalid = static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
    auto color_lease = acquire_surface(color);
    auto depth_lease = acquire_surface(depth);
    if (!color_lease || !depth_lease) {
        return invalid;
    }
    auto& color_surface = static_cast<OwnedSurface&>(color);
    auto& depth_surface = static_cast<OwnedSurface&>(depth);
    const auto extent = color_lease->description().extent;
    const auto limits = physical_.getProperties().limits;
    const auto expected_depth = surface_format({extent.width, extent.height, depth_surface.guest_format, true});
    const bool has_stencil = expected_depth == vk::Format::eD24UnormS8Uint;
    const auto depth_aspects = has_stencil ? vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil
                                           : vk::ImageAspectFlags{vk::ImageAspectFlagBits::eDepth};
    if (color_surface.implicit_color || color_surface.guest_format != D3DFMT_A8 ||
        !explicit_alpha_depth_format(depth_surface.guest_format) ||
        !expected_depth || (stencil && !has_stencil) ||
        color_lease->description().format != vk::Format::eA8UnormKHR ||
        depth_lease->description().format != *expected_depth ||
        extent != depth_lease->description().extent || extent.width > limits.maxFramebufferWidth ||
        extent.height > limits.maxFramebufferHeight ||
        color_lease->range().aspectMask != vk::ImageAspectFlagBits::eColor ||
        depth_lease->range().aspectMask != depth_aspects) {
        return invalid;
    }
    const auto alpha = static_cast<float>(argb >> 24) / 255.0f;
    const auto status = transfer_queue_->clear_attachments(std::move(color_lease), std::move(depth_lease),
        color_surface.initialized, depth_surface.initialized, {.float32 = std::array{0.0f, 0.0f, 0.0f, alpha}},
        {z, stencil.value_or(0)}, stencil.has_value());
    if (status == S_OK) {
        color_surface.initialized = true;
        depth_surface.initialized = true;
    }
    return status;
} catch (const vk::OutOfDeviceMemoryError&) {
    return static_cast<std::uint32_t>(E_OUTOFMEMORY);
} catch (const vk::OutOfHostMemoryError&) {
    return static_cast<std::uint32_t>(E_OUTOFMEMORY);
} catch (const vk::SystemError&) {
    return static_cast<std::uint32_t>(E_FAIL);
}

bool VulkanD3d9Surfaces::supports_stage0_texture() const {
    return supports_attachment_pair(D3DFMT_A8R8G8B8, D3DFMT_D24S8) &&
           store_->supports(texture_description(win32_d3d9_stage0_texture_max_extent, win32_d3d9_stage0_texture_max_extent));
}

std::unique_ptr<Win32D3d9Surface> VulkanD3d9Surfaces::create_texture(std::uint32_t width, std::uint32_t height) {
    if (!transfer_queue_ || !width || !height || width > win32_d3d9_stage0_texture_max_extent || height > win32_d3d9_stage0_texture_max_extent ||
        !store_->supports(texture_description(width, height))) {
        return nullptr;
    }
    auto texture = std::make_unique<OwnedSurface>(store_, Win32D3d9SurfaceDesc{width, height, D3DFMT_A8R8G8B8}, true);
    try {
        texture->id = store_->create(texture_description(width, height));
    } catch (const vk::FormatNotSupportedError&) {
        return nullptr;
    } catch (const vk::OutOfDeviceMemoryError&) {
        throw std::bad_alloc();
    } catch (const vk::OutOfHostMemoryError&) {
        throw std::bad_alloc();
    }
    return texture;
}

std::uint32_t VulkanD3d9Surfaces::upload_texture(Win32D3d9Surface& texture,
                                                   std::span<const std::byte> tight_bgra) try {
    if (!transfer_queue_) {
        return static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE);
    }
    auto* owned = dynamic_cast<OwnedSurface*>(&texture);
    if (!owned || owned->store != store_ || !owned->texture) {
        return static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
    }
    const auto image = store_->acquire(owned->id);
    const auto [width, height] = image->description().extent;
    if (Win32D3d9Frame::bgra_size(width, height) != tight_bgra.size()) {
        return static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
    }
    const auto result = transfer_queue_->write_bgra(physical_, *image, tight_bgra, false, owned->initialized);
    if (result == S_OK) {
        owned->initialized = true;
    }
    return result;
} catch (const vk::DeviceLostError&) {
    return static_cast<std::uint32_t>(D3DERR_DEVICELOST);
} catch (const vk::OutOfDeviceMemoryError&) {
    return static_cast<std::uint32_t>(E_OUTOFMEMORY);
} catch (const vk::OutOfHostMemoryError&) {
    return static_cast<std::uint32_t>(E_OUTOFMEMORY);
} catch (const vk::SystemError&) {
    return static_cast<std::uint32_t>(E_FAIL);
}

std::uint32_t VulkanD3d9Surfaces::draw_primitive_up(Win32D3d9Surface& color, Win32D3d9Surface& depth,
    std::span<const Win32D3d9XyzrhwDiffuseVertex> vertices, const Win32D3d9DrawState& state) {
    return draw_up(color, depth, {}, vertices, state, {});
}

std::uint32_t VulkanD3d9Surfaces::draw_primitive_up_texture(Win32D3d9Surface& color, Win32D3d9Surface& depth,
    const Win32D3d9Surface* stage0, std::span<const Win32D3d9XyzrhwDiffuseTextureVertex> vertices,
    const Win32D3d9DrawState& state, const Win32D3d9TextureCombiner& combiner) {
    return draw_up(color, depth, {stage0, nullptr}, vertices, state, {combiner, {}});
}

bool VulkanD3d9Surfaces::supports_dual_texture() const {
    return supports_stage0_texture();
}

std::uint32_t VulkanD3d9Surfaces::draw_primitive_up_dual_texture(Win32D3d9Surface& color, Win32D3d9Surface& depth,
    const std::array<const Win32D3d9Surface*, 2>& textures,
    std::span<const Win32D3d9XyzrhwDiffuseDualTextureVertex> vertices, const Win32D3d9DrawState& state,
    const std::array<Win32D3d9TextureCombiner, 2>& combiners) {
    if (!textures[0] || !textures[1]) {
        return static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
    }
    return draw_up(color, depth, textures, vertices, state, combiners);
}

template<class Vertex>
std::uint32_t VulkanD3d9Surfaces::draw_up(Win32D3d9Surface& color, Win32D3d9Surface& depth,
    const std::array<const Win32D3d9Surface*, 2>& textures, std::span<const Vertex> vertices,
    const Win32D3d9DrawState& state, const std::array<Win32D3d9TextureCombiner, 2>& combiners) try {
    if (!transfer_queue_) {
        return static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE);
    }
    constexpr auto invalid = static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
    if (vertices.empty() || vertices.size() % 3 || vertices.size() > 3u * 4096u ||
        !state.depth_test || (state.depth_compare != D3DCMP_LESS && state.depth_compare != D3DCMP_LESSEQUAL &&
                              state.depth_compare != D3DCMP_ALWAYS) ||
        (state.cull != D3DCULL_NONE && state.cull != D3DCULL_CW && state.cull != D3DCULL_CCW) ||
        (state.source_blend != D3DBLEND_ONE && state.source_blend != D3DBLEND_SRCALPHA) ||
        (state.destination_blend != D3DBLEND_ZERO && state.destination_blend != D3DBLEND_INVSRCALPHA)) {
        return invalid;
    }
    const auto color_lease = acquire_surface(color);
    const auto depth_lease = acquire_surface(depth);
    if (!color_lease || !depth_lease) {
        return invalid;
    }
    const auto& color_surface = static_cast<const OwnedSurface&>(color);
    const auto& depth_surface = static_cast<const OwnedSurface&>(depth);
    const auto& color_desc = color_lease->description();
    const auto& depth_desc = depth_lease->description();
    const bool opaque_color = color_surface.guest_format == D3DFMT_X8R8G8B8;
    if (!color_surface.implicit_color || (!opaque_color && color_surface.guest_format != D3DFMT_A8R8G8B8) ||
        depth_surface.guest_format != D3DFMT_D24S8 || !color_surface.initialized || !depth_surface.initialized ||
        color_desc.format != up_color_format || depth_desc.format != up_depth_format ||
        color_desc.extent != depth_desc.extent || !(color_desc.usage & Usage::eColorAttachment) ||
        !(depth_desc.usage & Usage::eDepthStencilAttachment)) {
        return invalid;
    }
    std::array<VulkanSurfaceLease, 2> texture_leases;
    for (std::size_t index = 0; index < textures.size(); ++index) {
        if (!textures[index]) {
            continue;
        }
        const auto valid = [index](Win32D3d9TextureOp op) {
            using Op = Win32D3d9TextureOp;
            return op == Op::select_texture || (index == 0 ? op == Op::modulate_texture_diffuse
                                                          : op == Op::modulate_texture_current || op == Op::keep_current);
        };
        if (!valid(combiners[index].color) || !valid(combiners[index].alpha)) {
            return invalid;
        }
        const auto* owned = dynamic_cast<const OwnedSurface*>(textures[index]);
        if (!owned || owned->store != store_ || !owned->texture || !owned->initialized) {
            return invalid;
        }
        texture_leases[index] = store_->acquire(owned->id);
        if (!texture_leases[index]) {
            return invalid;
        }
    }
    return transfer_queue_->draw_primitive_up(physical_, *color_lease, *depth_lease,
        {texture_leases[0].get(), texture_leases[1].get()}, vertices, state, opaque_color, combiners);
} catch (const vk::DeviceLostError&) {
    return static_cast<std::uint32_t>(D3DERR_DEVICELOST);
} catch (const vk::OutOfDeviceMemoryError&) {
    return static_cast<std::uint32_t>(E_OUTOFMEMORY);
} catch (const vk::OutOfHostMemoryError&) {
    return static_cast<std::uint32_t>(E_OUTOFMEMORY);
} catch (const vk::SystemError&) {
    return static_cast<std::uint32_t>(E_FAIL);
}

std::optional<std::uint32_t> VulkanD3d9Surfaces::capture_frame(const Win32D3d9Surface& color,
                                                             Win32D3d9Frame& frame) try {
    if (!transfer_queue_) {
        return {};
    }
    const auto image = acquire_surface(color);
    if (!image) {
        return static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
    }
    const auto& surface = static_cast<const OwnedSurface&>(color);
    const auto& description = image->description();
    const bool rgb565 = surface.guest_format == D3DFMT_R5G6B5 && description.format == vk::Format::eR5G6B5UnormPack16;
    const bool x1rgb555 = surface.guest_format == D3DFMT_X1R5G5B5 && description.format == vk::Format::eA1R5G5B5UnormPack16;
    const bool packed_color = rgb565 || x1rgb555;
    if (!surface.implicit_color || !surface.initialized ||
        (!packed_color && description.format != vk::Format::eB8G8R8A8Unorm)) {
        return static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
    }
    const auto [width, height] = description.extent;
    const auto size = Win32D3d9Frame::bgra_size(width, height);
    if (!size) {
        return static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE);
    }
    Win32D3d9Frame captured{.width = width, .height = height, .guest_format = surface.guest_format,
                            .bgra = std::vector<std::byte>(*size)};
    std::vector<std::byte> packed(packed_color ? *size / 2 : 0);
    const auto output = packed_color ? std::span<std::byte>(packed) : std::span<std::byte>(captured.bgra);
    const auto status = transfer_queue_->read_color(physical_, *image, output);
    if (status == S_OK) {
        if (packed_color) {
            const auto expand = [](std::uint32_t channel, std::uint32_t maximum) {
                return static_cast<std::byte>((channel * 255 + maximum / 2) / maximum);
            };
            const auto green_mask = rgb565 ? 63u : 31u;
            const auto red_shift = rgb565 ? 11u : 10u;
            for (std::size_t index = 0; index < packed.size() / 2; ++index) {
                std::uint16_t value{};
                std::memcpy(&value, packed.data() + index * 2, sizeof(value));
                captured.bgra[index * 4] = expand(value & 31u, 31);
                captured.bgra[index * 4 + 1] = expand((value >> 5) & green_mask, green_mask);
                captured.bgra[index * 4 + 2] = expand((value >> red_shift) & 31u, 31);
                captured.bgra[index * 4 + 3] = std::byte{0xff};
            }
        }
        frame = std::move(captured);
    }
    return status;
} catch (const vk::DeviceLostError&) {
    return static_cast<std::uint32_t>(D3DERR_DEVICELOST);
} catch (const vk::OutOfDeviceMemoryError&) {
    return static_cast<std::uint32_t>(E_OUTOFMEMORY);
} catch (const vk::OutOfHostMemoryError&) {
    return static_cast<std::uint32_t>(E_OUTOFMEMORY);
} catch (const vk::SystemError&) {
    return static_cast<std::uint32_t>(E_FAIL);
}

bool VulkanD3d9Surfaces::supports_lockable_backbuffer(std::uint32_t format) const {
    return transfer_queue_ && (format == D3DFMT_A8R8G8B8 || format == D3DFMT_X8R8G8B8) &&
           supports_surface_format(D3DFMT_A8R8G8B8, false);
}

std::optional<std::uint32_t> VulkanD3d9Surfaces::upload_backbuffer(Win32D3d9Surface& color,
                                                                 std::span<const std::byte> bgra) try {
    if (!transfer_queue_) {
        return {};
    }
    const auto image = acquire_surface(color);
    if (!image) {
        return static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
    }
    const auto& surface = static_cast<const OwnedSurface&>(color);
    const auto& description = image->description();
    const auto [width, height] = description.extent;
    if (!surface.lockable || !surface.initialized || description.format != vk::Format::eB8G8R8A8Unorm ||
        Win32D3d9Frame::bgra_size(width, height) != bgra.size()) {
        return static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
    }
    return transfer_queue_->write_bgra(physical_, *image, bgra, surface.guest_format == D3DFMT_X8R8G8B8);
} catch (const vk::DeviceLostError&) {
    return static_cast<std::uint32_t>(D3DERR_DEVICELOST);
} catch (const vk::OutOfDeviceMemoryError&) {
    return static_cast<std::uint32_t>(E_OUTOFMEMORY);
} catch (const vk::OutOfHostMemoryError&) {
    return static_cast<std::uint32_t>(E_OUTOFMEMORY);
} catch (const vk::SystemError&) {
    return static_cast<std::uint32_t>(E_FAIL);
}

std::uint32_t VulkanD3d9Surfaces::stretch_rect(Win32D3d9Surface& source, Win32D3d9Surface& destination,
                                             const Win32D3d9StretchRect& request) {
    auto* from = dynamic_cast<OwnedSurface*>(&source);
    auto* to = dynamic_cast<OwnedSurface*>(&destination);
    if (!from || !to || from->store != store_ || to->store != store_ || from->texture || to->texture) {
        return static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
    }
    const bool copy_only = standalone_copy_format(from->guest_format) || standalone_copy_format(to->guest_format);
    if (from->guest_format != to->guest_format &&
        (from->guest_format == D3DFMT_X8R8G8B8 || to->guest_format == D3DFMT_X8R8G8B8 || copy_only)) {
        return static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE);
    }

    try {
        if (copy_only) {
            if (!transfer_queue_ || request.source_rect || request.destination_rect || request.filter != Win32D3d9Filter::none) {
                return static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
            }
            const auto status = transfer_queue_->copy_standalone_color(*store_->acquire(from->id), *store_->acquire(to->id),
                                                                         from->initialized, to->initialized);
            if (status == S_OK) {
                from->initialized = true;
                to->initialized = true;
            }
            return status;
        }
        auto work = store_->prepare_stretch_rect(from->id, to->id, {
            .source = rectangle(request.source_rect), .destination = rectangle(request.destination_rect),
            .filter = surface_filter(request.filter),
        });
        if (!work.destination_stage()) {
            return S_OK;
        }
        VulkanD3d9Blit blit{
            .source = store_->acquire(from->id), .destination = store_->acquire(to->id),
            .source_layout = Layout::eTransferSrcOptimal,
            .destination_layout = from->id == to->id ? Layout::eTransferSrcOptimal : Layout::eTransferDstOptimal,
            .work = std::move(work),
        };
        if (!transfer_queue_) {
            return schedule_(std::move(blit));
        }
        const auto result = transfer_queue_->submit(std::move(blit), from->initialized, to->initialized);
        if (result == S_OK) {
            from->initialized = true;
            to->initialized = true;
        }
        return result;
    } catch (const std::invalid_argument&) {
        return static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
    } catch (const vk::FormatNotSupportedError&) {
        return static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE);
    } catch (const vk::OutOfDeviceMemoryError&) {
        return static_cast<std::uint32_t>(E_OUTOFMEMORY);
    } catch (const vk::OutOfHostMemoryError&) {
        return static_cast<std::uint32_t>(E_OUTOFMEMORY);
    }
}

std::shared_ptr<Win32D3d9> make_vulkan_d3d9_bridge(std::uint32_t arena_address, std::uint32_t arena_size,
                                                  std::shared_ptr<VulkanValidationLog> validation) {
    return make_vulkan_d3d9_bridge(arena_address, arena_size, std::move(validation), {});
}

std::shared_ptr<Win32D3d9> make_vulkan_d3d9_bridge(std::uint32_t arena_address, std::uint32_t arena_size,
                                                  std::shared_ptr<VulkanValidationLog> validation,
                                                  Win32D3d9FrameSink frame_sink) {
    return make_vulkan_d3d9_bridge(arena_address, arena_size, std::move(validation), std::move(frame_sink), std::nullopt);
}

namespace {

std::shared_ptr<Win32D3d9> make_owned_d3d9_bridge(std::uint32_t arena_address, std::uint32_t arena_size,
                                                std::shared_ptr<VulkanValidationLog> validation,
                                                Win32D3d9FrameSink frame_sink, DisplaySnapshot display,
                                                std::optional<Win32D3d9HeadlessFullscreen> headless_fullscreen) {
    auto owner = std::make_shared<HeadlessD3d9Device>(std::move(validation));
    const auto properties = owner->physical.getProperties();
    const auto name_end = std::ranges::find(properties.deviceName, '\0');
    Win32D3d9AdapterIdentity adapter{
        .description = {properties.deviceName.begin(), name_end},
        .vendor_id = properties.vendorID,
        .device_id = properties.deviceID,
    };
    auto* surfaces = &*owner->surfaces;
    std::shared_ptr<Win32D3d9Backend> backend(std::move(owner), surfaces);
    return std::make_shared<Win32D3d9>(arena_address, arena_size, std::move(backend), std::move(adapter),
                                      std::move(display.modes), display.current, std::move(frame_sink),
                                      std::move(headless_fullscreen));
}

} // namespace

std::shared_ptr<Win32D3d9> make_vulkan_d3d9_bridge(std::uint32_t arena_address, std::uint32_t arena_size,
                                                  std::shared_ptr<VulkanValidationLog> validation,
                                                  Win32D3d9FrameSink frame_sink,
                                                  std::optional<Win32D3d9HeadlessFullscreen> headless_fullscreen) {
    return make_owned_d3d9_bridge(arena_address, arena_size, std::move(validation), std::move(frame_sink),
                                 primary_display_snapshot(), std::move(headless_fullscreen));
}

std::shared_ptr<Win32D3d9> make_vulkan_d3d9_headless_fullscreen(std::uint32_t arena_address, std::uint32_t arena_size,
                                                               std::shared_ptr<VulkanValidationLog> validation,
                                                               Win32D3d9HeadlessFullscreen fullscreen,
                                                               Win32D3d9FrameSink frame_sink) {
    const auto mode = fullscreen.mode;
    if (!Win32D3d9::headless_fullscreen_mode_fits(mode, arena_size)) {
        throw std::invalid_argument("Virtual fullscreen mode does not fit the D3D9 bridge arena");
    }
    return make_owned_d3d9_bridge(arena_address, arena_size, std::move(validation), std::move(frame_sink),
                                 {{mode}, mode}, std::move(fullscreen));
}

} // namespace pirates::smoke
