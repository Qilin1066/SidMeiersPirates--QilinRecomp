#pragma once

#include "graphics_debug.hpp"

#include <vulkan/vulkan_raii.hpp>

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>

namespace pirates::smoke {

std::string format_guest_draw_label(std::string_view pass, const GuestDrawLabel& guest);

// Keep the log alive through instance destruction, then call require_clean().
class VulkanValidationLog {
public:
    VulkanValidationLog();
    [[nodiscard]] bool enabled() const noexcept { return enabled_; }
    [[nodiscard]] vk::raii::DebugUtilsMessengerEXT watch(const vk::raii::Instance& instance);
    void require_clean() const;

private:
    friend class VulkanLoader;
    [[nodiscard]] vk::DebugUtilsMessengerCreateInfoEXT messenger_info() noexcept;

    template<typename Severity, typename Types, typename Data>
    static VKAPI_ATTR VkBool32 VKAPI_CALL callback(Severity severity, Types, const Data* data, void* context) noexcept;

    bool enabled_;
    std::atomic<unsigned> warnings_{};
    std::atomic<unsigned> errors_{};
};

class DebugUtils {
public:
    explicit DebugUtils(bool enabled = false) noexcept : enabled_(enabled) {}

    [[nodiscard]] bool enabled() const noexcept { return enabled_; }

    template <typename Handle>
    void name(const vk::raii::Device& device, Handle object, const char* label) const noexcept {
        if (!enabled_ || !object || !label || !*label) {
            return;
        }
        const auto set_name = device.getDispatcher()->vkSetDebugUtilsObjectNameEXT;
        if (!set_name) {
            return;
        }
        const auto handle = static_cast<typename Handle::CType>(object);
        const VkDebugUtilsObjectNameInfoEXT info{
            .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT,
            .pNext = nullptr,
            .objectType = static_cast<VkObjectType>(Handle::objectType),
            .objectHandle = object_handle(handle),
            .pObjectName = label,
        };
        // Debug labels are optional diagnostics, so naming failure must not affect rendering.
        static_cast<void>(set_name(static_cast<VkDevice>(*device), &info));
    }

    template <typename Handle>
    void name(const vk::raii::Device& device, Handle object, std::string_view label, const GuestDrawLabel& guest) const {
        if (enabled_) {
            const auto qualified = format_guest_draw_label(label, guest);
            name(device, object, qualified.c_str());
        }
    }

    class ScopedLabel {
    public:
        ScopedLabel(const DebugUtils& debug, const vk::raii::CommandBuffer& command, const char* label) noexcept;
        ScopedLabel(const DebugUtils& debug, const vk::raii::CommandBuffer& command, std::string_view pass,
                    const GuestDrawLabel& guest);
        ~ScopedLabel();
        ScopedLabel(const ScopedLabel&) = delete;
        ScopedLabel& operator=(const ScopedLabel&) = delete;

    private:
        VkCommandBuffer command_ = VK_NULL_HANDLE;
        PFN_vkCmdEndDebugUtilsLabelEXT end_ = nullptr;
    };

private:
    template <typename Handle>
    static std::uint64_t object_handle(Handle handle) noexcept {
        if constexpr (std::is_pointer_v<Handle>) {
            return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(handle));
        } else {
            return static_cast<std::uint64_t>(handle);
        }
    }

    bool enabled_;
};

} // namespace pirates::smoke
