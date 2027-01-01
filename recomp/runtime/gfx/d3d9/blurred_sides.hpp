// What is beside a page or a film in a picture of another shape: the page itself, larger, blurred and half as bright.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <span>

#include "d3d9_renderer.hpp"

namespace pirates::d3d9 {

class BlurredSides {
public:
    // `page` is where the page is in the picture, `sides` the two parts beside it. False if there is no memory for it.
    [[nodiscard]] bool fill(Renderer& renderer, const std::shared_ptr<Image>& picture, const Rect& whole, const Rect& page,
                            std::span<const Rect, 2> sides) {
        if (!make(renderer, picture->description().format)) {
            return false;
        }
        const auto copy = [&](const std::shared_ptr<Image>& from, const Rect& part, const std::shared_ptr<Image>& to,
                              const Rect& place) {
            return renderer.copy_image({from}, part, {to}, place, CopyFilter::linear) == 0;
        };
        // (Each step no more than a few times smaller or larger: a card mixes four pixels at most.)
        bool good = copy(picture, page, images_[large], size_of(large)) && copy(images_[large], size_of(large), images_[small], size_of(small));
        // Darker: every second line black, and two lines mixed into one.
        good = good && copy(images_[small], size_of(small), images_[lines], size_of(lines));
        Targets targets;
        targets.color[0].image = images_[lines];
        good = good && renderer.clear(targets, black_, clear_target, 0xff000000u, 1.0f, 0) == 0;
        good = good && copy(images_[lines], size_of(lines), images_[small], size_of(small)) &&
               copy(images_[small], size_of(small), images_[least], size_of(least)) &&
               copy(images_[least], size_of(least), images_[small], size_of(small)) &&
               copy(images_[small], size_of(small), images_[large], size_of(large));
        // The page as large as covers the picture, in its middle.
        const auto across = static_cast<float>(whole.right) / static_cast<float>(page.right - page.left);
        const auto down = static_cast<float>(whole.bottom) / static_cast<float>(page.bottom - page.top);
        const float zoom = std::max(across, down);
        const auto at = [](std::int32_t place, std::int32_t size, float part, std::int32_t pixels) {
            const float from_middle = (static_cast<float>(place) / static_cast<float>(size) - 0.5f) * part;
            return std::clamp(static_cast<std::int32_t>((0.5f + from_middle) * static_cast<float>(pixels) + 0.5f), 0, pixels);
        };
        const Rect blurred = size_of(large);
        for (const Rect& side : sides) {
            if (side.right <= side.left || side.bottom <= side.top) {
                continue;
            }
            const Rect from{at(side.left, whole.right, across / zoom, blurred.right), at(side.top, whole.bottom, down / zoom, blurred.bottom),
                            at(side.right, whole.right, across / zoom, blurred.right), at(side.bottom, whole.bottom, down / zoom, blurred.bottom)};
            good = good && from.right > from.left && from.bottom > from.top && copy(images_[large], from, picture, side);
        }
        return good;
    }
    void release() noexcept { images_ = {}; }

private:
    enum Which : std::size_t { large, small, lines, least, count };
    static constexpr std::array<Rect, count> sizes{Rect{0, 0, 128, 96}, Rect{0, 0, 32, 24}, Rect{0, 0, 32, 48}, Rect{0, 0, 16, 12}};
    static constexpr std::uint32_t clear_target = 1; // D3DCLEAR_TARGET
    [[nodiscard]] static constexpr const Rect& size_of(Which which) { return sizes[which]; }

    [[nodiscard]] bool make(Renderer& renderer, std::uint32_t format) {
        if (images_[0] && format_ == format) {
            return true;
        }
        format_ = format;
        for (std::size_t k = 0; k < count; ++k) {
            ImageDesc description;
            description.width = static_cast<std::uint32_t>(sizes[k].right);
            description.height = static_cast<std::uint32_t>(sizes[k].bottom);
            description.format = format;
            description.render_target = true;
            images_[k] = renderer.create_image(description);
            if (!images_[k]) {
                release();
                return false;
            }
        }
        for (std::size_t k = 0; k < black_.size(); ++k) {
            const auto line = static_cast<std::int32_t>(2 * k + 1);
            black_[k] = {0, line, sizes[lines].right, line + 1};
        }
        return true;
    }

    std::array<std::shared_ptr<Image>, count> images_;
    std::array<Rect, 24> black_{};
    std::uint32_t format_{};
};

} // namespace pirates::d3d9
