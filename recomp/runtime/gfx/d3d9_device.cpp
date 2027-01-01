#include "d3d9_device.hpp"

#include "d3d9_vulkan_renderer.hpp"
#include "volk.h"

#include <exception>
#include <optional>
#include <type_traits>
#include <utility>

namespace qilin::gfx {
namespace {

namespace d3d9 = pirates::d3d9;

constexpr uint32_t kDeviceLost = 0x88760868;  // D3DERR_DEVICELOST

// The presenter's handles as Vulkan-Hpp's objects, destroyed by the presenter alone.
struct Borrowed {
    Borrowed(const vk::raii::Context& context, void* instance_handle, void* physical_handle)
        : instance(context, static_cast<VkInstance>(instance_handle)), physical(instance, static_cast<VkPhysicalDevice>(physical_handle)) {}
    ~Borrowed() { static_cast<void>(instance.release()); }
    Borrowed(const Borrowed&) = delete;
    Borrowed& operator=(const Borrowed&) = delete;

    vk::raii::Instance instance;
    vk::raii::PhysicalDevice physical;
};

struct BorrowedDevice {
    BorrowedDevice(const vk::raii::PhysicalDevice& physical, void* handle) : device(physical, static_cast<VkDevice>(handle)) {}
    ~BorrowedDevice() { static_cast<void>(device.release()); }
    BorrowedDevice(const BorrowedDevice&) = delete;
    BorrowedDevice& operator=(const BorrowedDevice&) = delete;

    vk::raii::Device device;
};

template <class Handle>
uint64_t number(Handle handle) {  // (a pointer where pointers have 64 bits, else a number)
    const auto value = static_cast<typename Handle::CType>(handle);
    if constexpr (std::is_pointer_v<typename Handle::CType>) return uint64_t(reinterpret_cast<uintptr_t>(value));
    else return uint64_t(value);
}

}  // namespace

struct D3D9Device::Shared {
    // On the library volk loaded for the presenter, which has by the time anything here runs.
    const vk::raii::Context& context() {
        if (!loaded) loaded.emplace(vkGetInstanceProcAddr);
        return *loaded;
    }
    std::optional<vk::raii::Context> loaded;
    d3d9::VulkanRendererFeatures features;
};

struct D3D9Device::Made {
    Made(Shared& shared, Presenter& p, const Device& d, std::function<void(std::string_view)> report)
        : presenter(p), vulkan(shared.context(), d.instance, d.physical_device), device(vulkan.physical, d.device),
          renderer(d3d9::make_vulkan_renderer(vulkan.physical, device.device, d.queue_family, options(shared, d, std::move(report)))) {}

    static d3d9::VulkanRendererOptions options(const Shared& shared, const Device& d, std::function<void(std::string_view)> report) {
        d3d9::VulkanRendererOptions o;
        o.features = shared.features;
        o.report = std::move(report);
        o.waiting = card_waited;
        if constexpr (std::is_pointer_v<VkPipelineCache>) o.pipeline_cache = reinterpret_cast<VkPipelineCache>(static_cast<uintptr_t>(d.pipeline_cache));
        else o.pipeline_cache = VkPipelineCache(d.pipeline_cache);
        return o;
    }

    ~Made() { presenter.let_go(); }  // (of a frame's image, which is on this renderer's device)
    Made(const Made&) = delete;
    Made& operator=(const Made&) = delete;

    Presenter& presenter;
    Borrowed vulkan;
    BorrowedDevice device;
    std::unique_ptr<d3d9::Renderer> renderer;
    uint64_t pipelines = 0;  // told to the presenter
};

D3D9Device::D3D9Device() = default;
D3D9Device::~D3D9Device() = default;

void D3D9Device::join(Config& config) {
    shared_ = std::make_shared<Shared>();
    config.refuse = [shared = shared_](void* instance, void* physical) -> std::string {
        try {
            const Borrowed vulkan(shared->context(), instance, physical);
            return d3d9::supports_vulkan_renderer(vulkan.physical)
                       ? ""
                       : "it lacks what the game's renderer needs (Vulkan 1.3 with dynamic rendering and timeline semaphores)";
        } catch (const std::exception& e) {
            return e.what();
        }
    };
    config.make_device = [shared = shared_](void* instance, void* physical, uint32_t family, const DeviceNeeds& needs, void** device) -> int32_t {
        try {
            const Borrowed vulkan(shared->context(), instance, physical);
            auto made = d3d9::create_vulkan_renderer_device(vulkan.physical, family,
                                                            d3d9::VulkanDeviceAdditions{
                                                                .extensions = needs.extensions,
                                                                .next = needs.next,
                                                                .terminate_invocation = needs.terminate_invocation,
                                                                .storage_read_without_format = needs.storage_read_without_format,
                                                                .storage_write_without_format = needs.storage_write_without_format,
                                                                .storage_extended_formats = needs.storage_extended_formats,
                                                            });
            shared->features = made.features;
            *device = static_cast<VkDevice>(made.device.release());
            return VK_SUCCESS;
        } catch (const vk::SystemError& e) {
            return e.code().value();
        } catch (const std::exception&) {
            return VK_ERROR_FEATURE_NOT_PRESENT;
        }
    };
}

bool D3D9Device::start(Presenter& presenter, std::function<void(std::string_view)> report, std::string* error) {
    made_.reset();
    const Device d = presenter.device();
    const auto fail = [&](const char* why) {
        if (error) *error = why;
        return false;
    };
    if (!shared_) return fail("the presenter's device wasn't made for the game's renderer (D3D9Device::join)");
    if (!d.device) return fail("there is no graphics device");
    try {
        made_ = std::make_unique<Made>(*shared_, presenter, d, std::move(report));
        return true;
    } catch (const vk::DeviceLostError& e) {
        presenter.lose(e.what());
        return fail(e.what());
    } catch (const std::exception& e) {
        return fail(e.what());
    }
}

void D3D9Device::stop() { made_.reset(); }
bool D3D9Device::running() const { return made_ != nullptr; }
void D3D9Device::tell_loss() const {
    if (made_ && d3d9::vulkan_renderer_lost(*made_->renderer))
        made_->presenter.lose("the game's renderer: the graphics device was lost");
}
void D3D9Device::pretend_loss() const {
    if (made_) d3d9::lose_vulkan_renderer(*made_->renderer);
}
void D3D9Device::stop_preparing(std::chrono::milliseconds limit) const {
    d3d9::stop_preparing_pipelines(*made_->renderer, limit);
}
pirates::d3d9::Renderer& D3D9Device::renderer() const { return *made_->renderer; }

double D3D9Device::card_ms() const { return d3d9::vulkan_renderer_statistics(*made_->renderer).card_ms; }
GpuWork D3D9Device::work() const { return d3d9::vulkan_renderer_statistics(*made_->renderer).work; }
void D3D9Device::sample_depth(bool sampled) const { d3d9::sample_vulkan_depth(*made_->renderer, sampled); }
uint32_t D3D9Device::pipelines() const { return uint32_t(d3d9::vulkan_renderer_statistics(*made_->renderer).pipelines); }

D3D9Device::Card D3D9Device::card() const {
    const auto properties = made_->vulkan.physical.getProperties();
    return {properties.deviceName.data(), properties.vendorID, properties.deviceID};
}

Frame D3D9Device::finish(const d3d9::ImageView& color, const std::shared_ptr<d3d9::Image>& depth, uint32_t scale_x, uint32_t scale_y,
                         const d3d9::ImageView& motion, const d3d9::ImageView& cover, const std::shared_ptr<d3d9::Image>& spent) {
    if (!made_) return {};
    d3d9::VulkanFinishedFrame done;
    if (const uint32_t result = d3d9::finish_vulkan_frame(*made_->renderer, color, depth, done, {motion, cover}, spent); result != 0) {
        if (result == kDeviceLost) made_->presenter.lose("the game's renderer: the graphics device was lost");
        return {};
    }
    const auto statistics = d3d9::vulkan_renderer_statistics(*made_->renderer);
    const uint64_t pipelines = statistics.pipelines;
    if (pipelines != made_->pipelines) made_->presenter.pipelines_made(uint32_t(pipelines - made_->pipelines)), made_->pipelines = pipelines;
    Frame f;
    f.image = number(done.color.image), f.view = number(done.color.view), f.format = uint32_t(done.color.format);
    f.width = done.color.extent.width, f.height = done.color.extent.height;
    f.scale_x = scale_x, f.scale_y = scale_y;
    f.card_ms = statistics.card_ms;
    f.again = [renderer = made_->renderer.get(), color] {  // (gone before the renderer: ~Made)
        d3d9::VulkanFinishedFrame unused;
        return d3d9::finish_vulkan_frame(*renderer, color, {}, unused) == 0;
    };
    f.motion_view = number(done.more[0].view), f.cover_view = number(done.more[1].view);
    if (done.depth.view) {
        f.depth_image = number(done.depth.image), f.depth_view = number(done.depth.view), f.depth_format = uint32_t(done.depth.format);
    }
    return f;
}

}  // namespace qilin::gfx
