#include "vulkan_histogram.hpp"

#include <algorithm>
#include <array>

namespace pirates::smoke {
namespace {

void clear_rect(const vk::raii::CommandBuffer& command, vk::Rect2D rect, std::array<float, 4> color) {
    const vk::ClearAttachment paint{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .colorAttachment = 0,
        .clearValue = vk::ClearValue{.color = vk::ClearColorValue{.float32 = color}},
    };
    const vk::ClearRect area{.rect = rect, .layerCount = 1};
    command.clearAttachments(paint, area);
}

} // namespace

void draw_frame_histogram(const vk::raii::CommandBuffer& command, vk::Extent2D extent,
                          std::span<const std::uint32_t> bins) {
    if (bins.empty() || extent.width < 100 || extent.height < 72 || bins.size() > 32) {
        return;
    }
    const auto panel_width = std::min(extent.width - 16, 244u);
    const auto panel_height = std::min(extent.height - 16, 100u);
    const auto width = static_cast<std::int32_t>(panel_width);
    const auto height = static_cast<std::int32_t>(panel_height);
    const auto max_bin = std::max(1u, *std::ranges::max_element(bins));
    const auto bin_width = (width - 16) / static_cast<std::int32_t>(bins.size());
    if (bin_width < 2) {
        return;
    }
    clear_rect(command, {{8, 8}, {panel_width, panel_height}}, {0.016f, 0.020f, 0.029f, 1.0f});
    clear_rect(command, {{16, height - 1}, {panel_width - 16, 1}}, {0.35f, 0.40f, 0.48f, 1.0f});
    for (std::size_t i = 0; i < bins.size(); ++i) {
        if (!bins[i]) {
            continue;
        }
        const auto bar_height = std::max(1u, static_cast<std::uint32_t>(
            static_cast<std::uint64_t>(bins[i]) * (panel_height - 16) / max_bin));
        const auto x = 16 + bin_width * static_cast<std::int32_t>(i);
        const auto y = height - 1 - static_cast<std::int32_t>(bar_height);
        const std::array color = i < 4 ? std::array{0.10f, 0.82f, 0.64f, 1.0f} :
                                 i < 8 ? std::array{0.93f, 0.61f, 0.15f, 1.0f} :
                                         std::array{0.89f, 0.23f, 0.23f, 1.0f};
        clear_rect(command, {{x, y}, {static_cast<std::uint32_t>(bin_width - 1), bar_height}}, color);
    }
}

} // namespace pirates::smoke
