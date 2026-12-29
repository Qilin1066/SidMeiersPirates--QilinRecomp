#include "vulkan_d3d9_surfaces.hpp"

#include <d3d9.h>

#include <new>
#include <stdexcept>
#include <utility>

namespace pirates::smoke {
namespace {

using Usage = vk::ImageUsageFlagBits;
using Layout = vk::ImageLayout;

class OwnedSurface final : public Win32D3d9Surface {
public:
    explicit OwnedSurface(std::shared_ptr<VulkanSurfaceStore> store) : store(std::move(store)) {}

    ~OwnedSurface() override {
        if (id != VulkanSurfaceId{}) {
            static_cast<void>(store->release(id));
        }
    }

    std::shared_ptr<VulkanSurfaceStore> store;
    VulkanSurfaceId id{};
};

std::optional<vk::Format> surface_format(const Win32D3d9SurfaceDesc& desc) noexcept {
    if (desc.depth_stencil) {
        switch (desc.format) {
        case D3DFMT_D16: return vk::Format::eD16Unorm;
        case D3DFMT_D24S8: return vk::Format::eD24UnormS8Uint;
        default: return std::nullopt;
        }
    }
    if (desc.format == D3DFMT_A8R8G8B8) {
        return vk::Format::eB8G8R8A8Unorm;
    }
    return std::nullopt;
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

} // namespace

VulkanD3d9Surfaces::VulkanD3d9Surfaces(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                                       Schedule schedule)
    : store_(std::make_shared<VulkanSurfaceStore>(physical, device)), schedule_(std::move(schedule)) {
    if (!schedule_) {
        throw std::invalid_argument("Vulkan D3D9 surfaces require a scheduler");
    }
}

std::unique_ptr<Win32D3d9Surface> VulkanD3d9Surfaces::create_surface(const Win32D3d9SurfaceDesc& description) {
    const auto format = surface_format(description);
    if (!format) {
        return nullptr;
    }
    const auto usage = description.depth_stencil ? Usage::eDepthStencilAttachment : Usage::eColorAttachment;
    auto surface = std::make_unique<OwnedSurface>(store_);
    try {
        surface->id = store_->create({
            .format = *format, .extent = {description.width, description.height},
            .usage = usage | Usage::eTransferSrc | Usage::eTransferDst, .discardable = description.discardable,
        });
    } catch (const vk::FormatNotSupportedError&) {
        return nullptr;
    } catch (const vk::OutOfDeviceMemoryError&) {
        throw std::bad_alloc();
    } catch (const vk::OutOfHostMemoryError&) {
        throw std::bad_alloc();
    }
    return surface;
}

std::uint32_t VulkanD3d9Surfaces::stretch_rect(Win32D3d9Surface& source, Win32D3d9Surface& destination,
                                             const Win32D3d9StretchRect& request) {
    const auto* from = dynamic_cast<OwnedSurface*>(&source);
    const auto* to = dynamic_cast<OwnedSurface*>(&destination);
    if (!from || !to || from->store != store_ || to->store != store_) {
        return static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
    }

    try {
        auto work = store_->prepare_stretch_rect(from->id, to->id, {
            .source = rectangle(request.source_rect), .destination = rectangle(request.destination_rect),
            .filter = surface_filter(request.filter),
        });
        if (!work.destination_stage()) {
            return S_OK;
        }
        return schedule_({
            .source = store_->acquire(from->id), .destination = store_->acquire(to->id),
            .source_layout = Layout::eTransferSrcOptimal,
            .destination_layout = from->id == to->id ? Layout::eTransferSrcOptimal : Layout::eTransferDstOptimal,
            .work = std::move(work),
        });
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

} // namespace pirates::smoke
