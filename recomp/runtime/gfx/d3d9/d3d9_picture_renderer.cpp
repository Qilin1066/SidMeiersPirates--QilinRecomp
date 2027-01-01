#include "d3d9_picture_renderer.hpp"

#include "d3d9_program_keys.hpp"
#include "d3d9_state.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <utility>

namespace pirates::d3d9 {

namespace {

constexpr std::uint32_t not_available = 0x8876086a; // D3DERR_NOTAVAILABLE
constexpr std::uint32_t clear_target = 1;           // D3DCLEAR_TARGET
constexpr std::uint32_t linear = 2;                 // D3DTEXF_LINEAR
constexpr std::uint32_t anisotropic = 3;            // D3DTEXF_ANISOTROPIC
constexpr std::uint32_t most_beside = 1024;        // A texture drawn to, no larger, grows with the picture.
constexpr std::uint32_t a8r8g8b8 = 21;
constexpr std::uint32_t x8r8g8b8 = 22;
constexpr std::uint32_t most_writes = 8;            // A texture written more often than that is a film or a canvas.

// Names of texture packs are made of it: a file format, the same everywhere (as the sisters' pack_bytes_hash).
std::uint64_t bytes_hash(std::span<const std::byte> bytes) {
    constexpr std::uint64_t m = 0x9fb21c651e98df25ull;
    const auto n = bytes.size();
    std::uint64_t a = 0x243f6a8885a308d3ull;
    std::uint64_t b = 0x13198a2e03707344ull;
    std::uint64_t c = ~std::uint64_t{0} ^ 0xa4093822299f31d0ull;
    std::uint64_t d = n;
    std::size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        std::array<std::uint64_t, 4> v;
        std::memcpy(v.data(), bytes.data() + i, sizeof(v));
        a = (a ^ v[0]) * m;
        a ^= a >> 29;
        b = (b ^ v[1]) * m;
        b ^= b >> 29;
        c = (c ^ v[2]) * m;
        c ^= c >> 29;
        d = (d ^ v[3]) * m;
        d ^= d >> 29;
    }
    std::uint64_t h = a ^ std::rotl(b, 16) ^ std::rotl(c, 32) ^ std::rotl(d, 48) ^ n;
    for (; i < n; ++i) {
        h = (h ^ std::to_integer<std::uint64_t>(bytes[i])) * 0x100000001b3ull;
    }
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ull;
    return h ^ h >> 33;
}

// From where to where a part of so many pixels goes, in whole ones.
std::array<float, 2> whole_part(float from, float part, float pixels) noexcept {
    return {std::round(from * pixels), std::round((from + part) * pixels)};
}

// Which rows of what is written are black, or as near to it as a film's packing leaves them.
void note_dark_rows(std::vector<bool>& dark, const ImageDesc& image, const ImageRegion& region,
                    std::span<const std::byte> bytes, std::uint32_t row_pitch) {
    constexpr std::uint32_t r5g6b5 = 23;
    constexpr int near_black = 24;
    dark.resize(image.height);
    const bool wide = image.format == x8r8g8b8 || image.format == a8r8g8b8;
    const std::size_t pixel = wide ? 4 : 2;
    for (std::uint32_t y = 0; y < region.height && region.top + y < image.height; ++y) {
        const auto from = static_cast<std::size_t>(y) * row_pitch;
        bool black = (wide || image.format == r5g6b5) && from + region.width * pixel <= bytes.size();
        for (std::size_t x = 0; black && x < region.width; x += 2) {
            const auto* const at = bytes.data() + from + x * pixel;
            if (wide) {
                black = std::to_integer<int>(at[0]) <= near_black && std::to_integer<int>(at[1]) <= near_black &&
                        std::to_integer<int>(at[2]) <= near_black;
            } else {
                const int value = std::to_integer<int>(at[0]) | std::to_integer<int>(at[1]) << 8;
                black = value >> 11 <= 3 && (value >> 5 & 63) <= 6 && (value & 31) <= 3;
            }
        }
        dark[region.top + y] = black;
    }
}

} // namespace

struct PictureRenderer::Box {
    float left{};
    float top{};
    float right{};
    float bottom{};
};

class PictureRenderer::Wrapped final : public Image {
public:
    Wrapped(const ImageDesc& description, std::shared_ptr<Image> real, bool is_scaled)
        : image(std::move(real)), scaled(is_scaled), description_(description) {}
    [[nodiscard]] const ImageDesc& description() const noexcept override { return description_; }

    std::shared_ptr<Image> image;
    std::shared_ptr<Image> change;  // Drawn in its place.
    std::uint64_t change_epoch{};   // When that was asked for.
    std::shared_ptr<Image> levelled; // Itself with smaller levels, which it lacks, for the scene.
    std::uint64_t levels_epoch{};
    std::shared_ptr<Image> frozen;  // The picture it holds, as it was drawn.
    float frozen_shape{};
    std::uint64_t hash{};
    std::uint32_t writes{};
    std::vector<bool> dark;         // Its rows, from its second writing on.
    bool scaled{};
    bool own_size{};                // Scaled, and of a size of its own: no picture, but a copy of it.
    std::atomic<bool> sampled{};    // It has been a texture. (Asked beside the thread that draws: host/between.hpp.)

private:
    ImageDesc description_;
};

PictureRenderer::PictureRenderer(Renderer& inner) : inner_(inner) {}
PictureRenderer::~PictureRenderer() = default;

PictureRenderer::Wrapped& PictureRenderer::wrapped(const std::shared_ptr<Image>& image) noexcept {
    return static_cast<Wrapped&>(*image); // Every image the front end has was made here.
}

bool PictureRenderer::dark(const Image& image, float from, float to) noexcept {
    const auto& rows = static_cast<const Wrapped&>(image).dark;
    const auto size = static_cast<float>(rows.size());
    const auto first = static_cast<std::size_t>(std::clamp(from, 0.0f, 1.0f) * size);
    const auto last = static_cast<std::size_t>(std::clamp(to, 0.0f, 1.0f) * size);
    return first < last && std::all_of(rows.begin() + static_cast<std::ptrdiff_t>(first),
                                       rows.begin() + static_cast<std::ptrdiff_t>(last), [](bool row) { return row; });
}

std::shared_ptr<Image> PictureRenderer::inner(const std::shared_ptr<Image>& image) noexcept {
    return image ? wrapped(image).image : nullptr;
}

float PictureRenderer::frozen(const std::shared_ptr<Image>& image) noexcept {
    return image ? wrapped(image).frozen_shape : 0.0f;
}

std::uint32_t PictureRenderer::writes(const std::shared_ptr<Image>& image) noexcept {
    return image ? wrapped(image).writes : 0;
}

void PictureRenderer::set_picture(std::uint32_t width, std::uint32_t height) {
    const one_thread::Use use("PictureRenderer::set_picture");
    width_ = width;
    height_ = height;
}

void PictureRenderer::set_textures(
    std::function<TextureChange(Renderer&, const TextureFacts&, const ImageView&)> change) {
    const one_thread::Use use("PictureRenderer::set_textures");
    change_ = std::move(change);
    ++change_epoch_;
    release_call();
}

void PictureRenderer::set_levels(
    std::function<TextureChange(Renderer&, const TextureFacts&, const ImageView&)> levels) {
    const one_thread::Use use("PictureRenderer::set_levels");
    levels_ = std::move(levels);
    ++levels_epoch_;
    release_call();
}

void PictureRenderer::release_call() {
    const one_thread::Use use("PictureRenderer::release_call");
    call_ = {};
    held_ = 0;
}

// A depth surface may be larger than the picture it is used with, and has to stay so.
bool PictureRenderer::of_picture(const ImageDesc& description) const noexcept {
    if (!width_ || description.kind != ImageKind::flat || description.levels != 1) {
        return false;
    }
    return description.depth_stencil ? description.width >= width_ && description.height >= height_
                                     : description.render_target && description.width == width_ &&
                                           description.height == height_;
}

std::shared_ptr<Image> PictureRenderer::make(const ImageDesc& description, bool scaled, std::uint32_t x,
                                             std::uint32_t y) {
    auto real = description;
    if (scaled) {
        real.width *= x;
        real.height *= y;
        constexpr std::uint32_t x1r5g5b5 = 24;
        if (fine_ && real.render_target && real.format >= x8r8g8b8 && real.format <= x1r5g5b5) {
            real.format = fine_color_format;
        }
    }
    return inner_.create_image(real);
}

bool PictureRenderer::set_scale(std::uint32_t x, std::uint32_t y) {
    const one_thread::Use use("PictureRenderer::set_scale");
    if (!x || !y || (x == scale_x_ && y == scale_y_)) {
        return x && y;
    }
    return remake(x, y, fine_);
}

bool PictureRenderer::set_fine_colors(bool fine) {
    const one_thread::Use use("PictureRenderer::set_fine_colors");
    return fine == fine_ || remake(scale_x_, scale_y_, fine);
}

bool PictureRenderer::differs(const Wrapped& image) const noexcept {
    return image.scaled && (scale_x_ != 1 || scale_y_ != 1 || (scene_ && !image.sampled.load(std::memory_order_relaxed)) ||
                            image.image->description().format != image.description().format);
}

bool PictureRenderer::remake(std::uint32_t x, std::uint32_t y, bool fine) {
    const bool was_fine = std::exchange(fine_, fine);
    std::erase_if(scaled_, [](const auto& image) { return image.expired(); });
    std::vector<std::pair<std::shared_ptr<Wrapped>, std::shared_ptr<Image>>> made;
    for (const auto& weak : scaled_) {
        auto image = weak.lock();
        // (With the size as it is only what is drawn into changes.)
        if (!image || (x == scale_x_ && y == scale_y_ && image->description().depth_stencil)) {
            continue;
        }
        auto real = make(image->description(), true, x, y);
        if (!real) {
            fine_ = was_fine;
            return false;
        }
        made.emplace_back(std::move(image), std::move(real));
    }
    release_call();
    for (auto& [image, real] : made) {
        const auto& description = image->description();
        if (!description.depth_stencil) {
            const auto whole = [&](std::uint32_t by_x, std::uint32_t by_y) {
                return Rect{0, 0, static_cast<std::int32_t>(description.width * by_x),
                            static_cast<std::int32_t>(description.height * by_y)};
            };
            // A picture that can't be resized is drawn anew with the next frame.
            (void)inner_.copy_image({image->image}, whole(scale_x_, scale_y_), {real}, whole(x, y), CopyFilter::linear);
        }
        image->image = std::move(real);
    }
    scale_x_ = x;
    scale_y_ = y;
    return true;
}

bool PictureRenderer::supports_image(const ImageDesc& description) const { return inner_.supports_image(description); }

std::shared_ptr<Image> PictureRenderer::create_image(const ImageDesc& description) {
    const one_thread::Use use("PictureRenderer::create_image");
    // What the game draws for itself (a mirror, a portrait, a shadow) is as fine as the picture it ends up in. A depth
    // image goes with it. Nothing is, at the game's own size.
    const bool beside = !of_picture(description) && width_ && description.kind == ImageKind::flat && description.levels == 1;
    const bool own_size = beside && (description.depth_stencil || (description.render_target &&
                                     (std::max(description.width, description.height) <= most_beside || (of_copy_ && of_copy_()))));
    bool scaled = own_size || of_picture(description);
    auto real = make(description, scaled, scale_x_, scale_y_);
    if (!real && own_size) { // (Too large for the card: as the guest asked.)
        scaled = false;
        real = make(description, false, 1, 1);
    }
    if (!real) {
        return nullptr;
    }
    auto image = std::make_shared<Wrapped>(description, std::move(real), scaled);
    image->own_size = own_size && scaled;
    if (scaled) {
        std::erase_if(scaled_, [](const auto& other) { return other.expired(); });
        scaled_.push_back(image);
    }
    return image;
}

bool PictureRenderer::is_picture(const Wrapped& image) const noexcept {
    return image.scaled && !image.own_size && !image.sampled.load(std::memory_order_relaxed) &&
           !image.description().depth_stencil;
}

bool PictureRenderer::draws_picture(const DrawCall& call) const noexcept {
    const auto& target = call.targets.color[0].image;
    return target && is_picture(wrapped(target));
}

// The same part of an image as it is.
Rect PictureRenderer::scaled_rect(const Wrapped& image, const Rect& rect) const noexcept {
    if (!image.scaled) {
        return rect;
    }
    auto x = static_cast<float>(scale_x_);
    auto y = static_cast<float>(scale_y_);
    if (scene_ && !image.own_size && !image.sampled.load(std::memory_order_relaxed)) { // So far only that corner of the picture is drawn.
        x = static_cast<float>(scene_->width) / static_cast<float>(width_);
        y = static_cast<float>(scene_->height) / static_cast<float>(height_);
    }
    const auto at = [](std::int32_t value, float scale) {
        return static_cast<std::int32_t>(std::lround(static_cast<float>(value) * scale));
    };
    return {at(rect.left, x), at(rect.top, y), at(rect.right, x), at(rect.bottom, y)};
}

// A picture's image at the guest's own size.
std::shared_ptr<Image> PictureRenderer::plain_copy(const Wrapped& image) {
    const auto& description = image.description();
    if (description.depth_stencil) {
        return nullptr;
    }
    auto copy = inner_.create_image(description);
    const Rect whole{0, 0, static_cast<std::int32_t>(description.width), static_cast<std::int32_t>(description.height)};
    if (!copy || inner_.copy_image({image.image}, scaled_rect(image, whole), {copy}, whole, CopyFilter::linear)) {
        return nullptr;
    }
    return copy;
}

namespace {
constexpr std::uint32_t frozen_step = 61; // Between the pixels a picture is known again by, across and down.

// (Their colour: the guest sets the alpha.)
template <typename Take> void some_pixels(std::span<const std::byte> bytes, std::uint32_t width, std::uint32_t height,
                                          std::size_t pitch, Take take) {
    for (std::uint32_t y = 0; y < height; y += frozen_step) {
        for (std::uint32_t x = 0; x < width; x += frozen_step) {
            std::uint32_t pixel{};
            const auto at = y * pitch + x * sizeof pixel;
            if (at + sizeof pixel <= bytes.size()) {
                std::memcpy(&pixel, bytes.data() + at, sizeof pixel);
            }
            take(pixel & 0xffffffu);
        }
    }
}
} // namespace

// What the guest reads back of its picture, to show it again from a texture of its own.
void PictureRenderer::freeze(const Wrapped& image, std::span<const std::byte> bytes, float shape) {
    const auto& description = image.description();
    frozen_ = {};
    if (description.format != a8r8g8b8 && description.format != x8r8g8b8) {
        return;
    }
    frozen_.shape = shape;
    frozen_.width = description.width;
    frozen_.height = description.height;
    some_pixels(bytes, frozen_.width, frozen_.height, std::size_t{frozen_.width} * 4,
                [&](std::uint32_t pixel) { frozen_.some.push_back(pixel); });
    if (!image.scaled || scale_x_ * scale_y_ == 1) {
        return;
    }
    auto real = image.image->description();
    real.format = x8r8g8b8; // (Solid: what the target's alpha has is the scene's.)
    const Rect whole{0, 0, static_cast<std::int32_t>(real.width), static_cast<std::int32_t>(real.height)};
    auto copy = inner_.create_image(real);
    if (copy && !inner_.copy_image({image.image}, whole, {copy}, whole, CopyFilter::point)) {
        frozen_.image = std::move(copy);
    }
}

bool PictureRenderer::same_as_frozen(const ImageDesc& description, const ImageRegion& region, std::span<const std::byte> bytes,
                                     std::uint32_t row_pitch) const {
    if (frozen_.some.empty() || description.width != frozen_.width || description.height != frozen_.height ||
        (description.format != a8r8g8b8 && description.format != x8r8g8b8) || region.left || region.top ||
        region.width < description.width || region.height < description.height) {
        return false;
    }
    bool same = true;
    std::size_t k = 0;
    some_pixels(bytes, frozen_.width, frozen_.height, row_pitch,
                [&](std::uint32_t pixel) { same = same && pixel == frozen_.some[k++]; });
    return same;
}

std::uint32_t PictureRenderer::write_image(const ImageView& destination, const ImageRegion& region,
                                           std::span<const std::byte> bytes, std::uint32_t row_pitch,
                                           std::uint32_t slice_pitch) {
    const one_thread::Use use("PictureRenderer::write_image");
    auto& image = wrapped(destination.image);
    const auto& description = image.description();
    if (differs(image)) {
        const auto copy = plain_copy(image);
        if (!copy) {
            return not_available;
        }
        if (const auto status = inner_.write_image({copy}, region, bytes, row_pitch, slice_pitch); status) {
            return status;
        }
        const Rect part{static_cast<std::int32_t>(region.left), static_cast<std::int32_t>(region.top),
                        static_cast<std::int32_t>(region.left + region.width),
                        static_cast<std::int32_t>(region.top + region.height)};
        return inner_.copy_image({copy}, part, {image.image}, scaled_rect(image, part), CopyFilter::linear);
    }
    if (destination.level == 0 && destination.face == 0 && !description.render_target && !description.depth_stencil &&
        description.kind == ImageKind::flat) {
        ++image.writes;
        image.hash = 0;
        image.change = nullptr;
        image.change_epoch = 0;
        image.levelled = nullptr;
        image.levels_epoch = 0;
        image.frozen = nullptr;
        image.frozen_shape = 0;
        if (same_as_frozen(description, region, bytes, row_pitch)) {
            image.frozen = std::move(frozen_.image);
            image.frozen_shape = frozen_.shape;
            frozen_ = {};
        }
        if (image.writes > 1) {
            note_dark_rows(image.dark, description, region, bytes, row_pitch);
        }
        const auto layout = level_layout(description, 0);
        const auto format = format_info(description.format);
        if (image.writes <= most_writes && layout && format && !region.left && !region.top &&
            region.width >= description.width && region.height >= description.height) {
            const auto rows = (description.height + format->block_extent - 1) / format->block_extent;
            const auto row = static_cast<std::size_t>((description.width + format->block_extent - 1) /
                                                      format->block_extent) * format->block_bytes;
            if (bytes.size() >= static_cast<std::size_t>(row_pitch) * (rows - 1) + row) {
                auto tight = bytes.first(row * rows <= bytes.size() ? row * rows : bytes.size());
                if (row != row_pitch) {
                    scratch_.resize(row * rows);
                    for (std::uint32_t y = 0; y < rows; ++y) {
                        std::memcpy(scratch_.data() + y * row, bytes.data() + static_cast<std::size_t>(y) * row_pitch,
                                    row);
                    }
                    tight = scratch_;
                }
                image.hash = bytes_hash(tight);
            }
        }
    }
    return inner_.write_image(inner(destination), region, bytes, row_pitch, slice_pitch);
}

std::uint32_t PictureRenderer::read_image(const ImageView& source, std::span<std::byte> tight_bytes) {
    const one_thread::Use use("PictureRenderer::read_image");
    const auto& image = wrapped(source.image);
    const float shape = freezes_ ? freezes_(source) : 0.0f;
    std::uint32_t status{};
    if (differs(image)) {
        const auto copy = plain_copy(image);
        status = copy ? inner_.read_image({copy}, tight_bytes) : not_available;
    } else {
        status = inner_.read_image(inner(source), tight_bytes);
    }
    if (shape > 0 && !status) {
        freeze(image, tight_bytes, shape);
    }
    return status;
}

std::uint32_t PictureRenderer::copy_image(const ImageView& source, const Rect& source_rect,
                                          const ImageView& destination, const Rect& destination_rect,
                                          CopyFilter filter) {
    const one_thread::Use use("PictureRenderer::copy_image");
    auto from = scaled_rect(wrapped(source.image), source_rect);
    auto to = scaled_rect(wrapped(destination.image), destination_rect);
    const auto& film = wrapped(source.image);
    const Rect whole{0, 0, static_cast<std::int32_t>(width_), static_cast<std::int32_t>(height_)};
    if (film_ && !film.scaled && !film.description().render_target && is_picture(wrapped(destination.image)) &&
        destination_rect == whole) {
        if (const auto view = film_(film); view != PictureView{} || film_drawing_) {
            const auto place = [](float at, float size, std::int32_t& first, std::int32_t& last, std::int32_t& to_first,
                                  std::int32_t& to_last) {
                const auto pixels = static_cast<float>(to_last - to_first);
                const auto texels = static_cast<float>(last - first);
                const float begin = std::max(at, 0.0f);
                const float end = std::min(at + size, 1.0f);
                const auto texel = [&](float part) {
                    return first + static_cast<std::int32_t>(std::lround((part - at) / size * texels));
                };
                const std::array cut{texel(begin), texel(end)};
                const auto part = whole_part(begin, end - begin, pixels);
                first = cut[0];
                last = cut[1];
                to_last = to_first + static_cast<std::int32_t>(part[1]);
                to_first += static_cast<std::int32_t>(part[0]);
            };
            place(view.x, view.width, from.left, from.right, to.left, to.right);
            place(view.y, view.height, from.top, from.bottom, to.top, to.bottom);
            if (film_drawing_ && film_drawing_(inner_, inner(source), from, inner(destination), to)) {
                return 0;
            }
            return inner_.copy_image(inner(source), from, inner(destination), to, CopyFilter::linear);
        }
    }
    const auto same_size = [](const Rect& a, const Rect& b) {
        return a.right - a.left == b.right - b.left && a.bottom - a.top == b.bottom - b.top;
    };
    const bool resized = same_size(source_rect, destination_rect) && !same_size(from, to);
    return inner_.copy_image(inner(source), from, inner(destination), to, resized ? CopyFilter::linear : filter);
}

// Where a part of the target goes, in the real image's pixels. The view's own sides are whole ones: what fills it meets
// what is cleared beside it.
PictureRenderer::Box PictureRenderer::place(const Wrapped& target, const Box& game,
                                            const PictureView& view) const noexcept {
    auto width = static_cast<float>(width_);
    auto height = static_cast<float>(height_);
    auto x = static_cast<float>(scale_x_);
    auto y = static_cast<float>(scale_y_);
    if (!target.scaled || target.own_size) { // A texture that the whole picture is drawn into.
        width = static_cast<float>(target.description().width);
        height = static_cast<float>(target.description().height);
        if (!target.scaled) {
            x = y = 1;
        }
    } else if (scene_ && is_picture(target)) {
        x = static_cast<float>(scene_->width) / width;
        y = static_cast<float>(scene_->height) / height;
    }
    const auto across = whole_part(view.x, view.width, width * x), down = whole_part(view.y, view.height, height * y);
    const auto at = [](const auto& part, float value, float size) {
        return part[0] + value / size * (part[1] - part[0]);
    };
    return {at(across, game.left, width), at(down, game.top, height), at(across, game.right, width),
            at(down, game.bottom, height)};
}

void PictureRenderer::take_targets(const Targets& from) {
    const auto take = [](ImageView& to, const ImageView& view) {
        const auto* const real = view.image ? &wrapped(view.image).image : nullptr;
        if (!real) {
            to.image.reset();
        } else if (to.image != *real) {
            to.image = *real;
        }
        to.level = view.level;
        to.face = view.face;
    };
    for (std::size_t i = 0; i < render_targets; ++i) {
        take(call_.targets.color[i], from.color[i]);
    }
    take(call_.targets.depth, from.depth);
}

std::uint32_t PictureRenderer::clear(const Targets& targets, std::span<const Rect> rects, std::uint32_t flags,
                                     std::uint32_t argb, float z, std::uint32_t stencil) {
    const one_thread::Use use("PictureRenderer::clear");
    take_targets(targets);
    const auto& first = targets.color[0].image ? targets.color[0].image : targets.depth.image;
    if (!first || !wrapped(first).scaled) {
        return inner_.clear(call_.targets, rects, flags, argb, z, stencil);
    }
    const auto& target = wrapped(first);
    const auto width = target.own_size ? target.description().width : width_;
    const auto height = target.own_size ? target.description().height : height_;
    rects_.clear();
    for (const auto& rect : rects) {
        if (rect.left <= 0 && rect.top <= 0 && rect.right >= static_cast<std::int32_t>(width) &&
            rect.bottom >= static_cast<std::int32_t>(height)) {
            rects_.push_back({0, 0, static_cast<std::int32_t>(target.description().width * scale_x_),
                              static_cast<std::int32_t>(target.description().height * scale_y_)});
            continue;
        }
        const auto box = place(target, {static_cast<float>(rect.left), static_cast<float>(rect.top),
                                        static_cast<float>(rect.right), static_cast<float>(rect.bottom)},
                               is_picture(target) ? part_view_ : PictureView{});
        rects_.push_back({static_cast<std::int32_t>(std::lround(box.left)), static_cast<std::int32_t>(std::lround(box.top)),
                          static_cast<std::int32_t>(std::lround(box.right)),
                          static_cast<std::int32_t>(std::lround(box.bottom))});
    }
    return inner_.clear(call_.targets, rects_, flags, argb, z, stencil);
}

void PictureRenderer::black_sides(const std::shared_ptr<Image>& picture, const PictureView& view,
                                  bool blurred) {
    const one_thread::Use use("PictureRenderer::black_sides");
    if (!picture || !is_picture(wrapped(picture))) {
        return;
    }
    fill_sides(wrapped(picture).image, static_cast<std::int32_t>(width_ * scale_x_), static_cast<std::int32_t>(height_ * scale_y_),
               view, blurred);
}

void PictureRenderer::copy_sides(const std::shared_ptr<Image>& copy, const PictureView& view, bool blurred) {
    const one_thread::Use use("PictureRenderer::copy_sides");
    if (!copy || !copy->description().render_target) {
        return;
    }
    const auto& real = wrapped(copy).image;
    fill_sides(real, static_cast<std::int32_t>(real->description().width), static_cast<std::int32_t>(real->description().height),
               view, blurred);
}

void PictureRenderer::fill_sides(const std::shared_ptr<Image>& image, std::int32_t width, std::int32_t height,
                                 const PictureView& view, bool blurred) {
    const bool tall = view.height < 1;
    const auto part = tall ? whole_part(view.y, view.height, static_cast<float>(height))
                           : whole_part(view.x, view.width, static_cast<float>(width));
    const auto from = static_cast<std::int32_t>(part[0]);
    const auto to = static_cast<std::int32_t>(part[1]);
    const std::array sides{tall ? Rect{0, 0, width, from} : Rect{0, 0, from, height},
                           tall ? Rect{0, to, width, height} : Rect{to, 0, width, height}};
    release_call();
    if (blurred) {
        const Rect page{tall ? 0 : from, tall ? from : 0, tall ? width : to, tall ? to : height};
        if (blurred_.fill(inner_, image, {0, 0, width, height}, page, sides)) {
            return;
        }
    } else {
        blurred_.release();
    }
    call_.targets.color[0].image = image;
    (void)inner_.clear(call_.targets, sides, clear_target, 0xff000000u, 1.0f, 0);
    release_call();
}

const std::shared_ptr<Image>& PictureRenderer::drawn_texture(const std::shared_ptr<Image>& texture, bool scene,
                                                             SamplerState& sampler) {
    auto& image = wrapped(texture);
    if (!image.sampled.load(std::memory_order_relaxed)) {
        image.sampled.store(true, std::memory_order_relaxed);
    }
    if (image.frozen) {
        return image.frozen;
    }
    if (change_ && image.hash && image.change_epoch != change_epoch_) {
        auto change = change_(inner_, {image.description(), image.hash}, {image.image});
        image.change = std::move(change.image);
        image.change_epoch = change.settled ? change_epoch_ : 0;
    }
    if (change_ && image.change) {
        // (One made larger than the texture it stands for would glitter where that is shown at its own size.)
        if (image.description().levels == 1 && image.change->description().levels > 1 && sampler.minify >= linear) {
            sampler.mip = linear;
        }
        return image.change;
    }
    if (scene && levels_ && image.hash && image.description().levels == 1 && sampler.minify >= linear) {
        if (image.levels_epoch != levels_epoch_) {
            auto made = levels_(inner_, {image.description(), image.hash}, {image.image});
            image.levelled = std::move(made.image);
            image.levels_epoch = made.settled ? levels_epoch_ : 0;
        }
        if (image.levelled) {
            sampler.mip = linear;
            return image.levelled;
        }
    }
    return image.image;
}

void PictureRenderer::refine(SamplerState& sampler, const Image& texture) const noexcept {
    if (!sampler.mip || texture.description().levels < 2) {
        return;
    }
    if (scene_) {
        sampler.lod_bias += scene_->lod_bias;
    }
    sampler.lod_bias += detail_;
    if (anisotropy_ > 1 && sampler.minify >= linear && sampler.max_anisotropy < anisotropy_) {
        sampler.minify = anisotropic;
        sampler.max_anisotropy = anisotropy_;
    }
}

bool PictureRenderer::slide(float right, float down) {
    if (!call_.vertex_program) {
        return false;
    }
    for (const auto& slot : call_.vertex_program->layout) {
        if (detail::Slot{slot.slot} != detail::Slot::viewport ||
            slot.offset + 2 * sizeof(float) > call_.vertex_constants.size()) {
            continue;
        }
        slid_.assign(call_.vertex_constants.begin(), call_.vertex_constants.end());
        std::array<float, 2> by{};
        std::memcpy(by.data(), slid_.data() + slot.offset, sizeof by);
        by[0] += 2 * right; // (A viewport is 2 wide and high in clip space.)
        by[1] += 2 * down;
        std::memcpy(slid_.data() + slot.offset, by.data(), sizeof by);
        call_.vertex_constants = slid_;
        return true;
    }
    return false;
}

std::uint32_t PictureRenderer::draw(const DrawCall& call) {
    const one_thread::Use use("PictureRenderer::draw");
    const auto plan = std::exchange(plan_, {});
    if (plan.skip) {
        return 0;
    }
    take_targets(call.targets);
    call_.viewport = call.viewport;
    call_.scissor = call.scissor;
    call_.placement.reset();
    call_.output = call.output;
    call_.primitive = call.primitive;
    call_.vertex_count = call.vertex_count;
    call_.base_vertex = call.base_vertex;
    call_.first = call.first;
    call_.elements = call.elements;
    const auto streams = streams_of(call.elements); // (The array of all 16 is the larger part of a call.)
    for (auto left = streams; left; left &= left - 1) {
        const auto i = static_cast<std::size_t>(std::countr_zero(left));
        call_.streams[i] = call.streams[i];
    }
    call_.indices = call.indices;
    call_.indices_32 = call.indices_32;
    call_.index_identity = call.index_identity;
    call_.index_revision = call.index_revision;
    if (call_.vertex_program != call.vertex_program) {
        call_.vertex_program = call.vertex_program;
    }
    call_.vertex_constants = call.vertex_constants;
    call_.pixel_constants = call.pixel_constants;
    bool soft = plan.enlarge && call.pixel_program && call.pixel_program->fine;
    const auto sampled = (call.pixel_program ? call.pixel_program->sampler_mask : 0u) & 0xffffu;
    for (auto left = sampled | held_; left; left &= left - 1) {
        const auto i = static_cast<std::size_t>(std::countr_zero(left));
        if (!(sampled >> i & 1u) || !call.textures[i]) {
            call_.textures[i].reset();
            held_ &= ~(1u << i);
            continue;
        }
        held_ |= 1u << i;
        call_.samplers[i] = call.samplers[i];
        if (const auto& real = drawn_texture(call.textures[i], plan.refine, call_.samplers[i]);
            call_.textures[i] != real) {
            call_.textures[i] = real;
        }
        if (plan.refine) {
            refine(call_.samplers[i], *call_.textures[i]);
        }
        if (plan.edged && scale_x_ * scale_y_ > 1) {
            constexpr std::uint32_t wrap = 1, clamp = 3; // D3DTEXTUREADDRESS
            auto& sampler = call_.samplers[i];
            sampler.address_u = sampler.address_u == wrap ? clamp : sampler.address_u;
            sampler.address_v = sampler.address_v == wrap ? clamp : sampler.address_v;
        }
        soft = soft && call.samplers[i].magnify >= linear;
    }
    const auto fine = soft && sampled ? call.pixel_program->fine() : nullptr;
    if (const auto& program = fine ? fine : call.pixel_program; call_.pixel_program != program) {
        call_.pixel_program = program;
    }
    const auto& first = call.targets.color[0].image ? call.targets.color[0].image : call.targets.depth.image;
    if (first && (wrapped(first).scaled || plan.view != PictureView{})) {
        const auto& target = wrapped(first);
        const bool in_scene = scene_ && is_picture(target);
        const bool picture = target.scaled && !target.own_size;
        const auto width = picture ? width_ : target.description().width;
        const auto height = picture ? height_ : target.description().height;
        if (scale_x_ != 1 || scale_y_ != 1 || in_scene || plan.view != PictureView{}) {
            const auto& v = call.viewport;
            const Box whole{static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.x + v.width),
                            static_cast<float>(v.y + v.height)};
            const auto box = place(target, whole, plan.view);
            const bool full = !v.x && !v.y && v.width >= width && v.height >= height;
            // Direct3D 9's half a pixel to the right and down, which the vertex program adds, is half one of the
            // guest's: taken back, or a line of what is behind a page shows at its left and top. Of what fills the
            // picture the first and the last pixel show what they do at the guest's size.
            constexpr float a_little = 1.0f / 64; // (Or the first lies just on the edge.)
            const auto along = [&](float from, float to, std::uint32_t pixels, bool fills) {
                const auto of_guest = static_cast<float>(pixels);
                if (plan.exact) {
                    return std::array{from, to - from};
                }
                if (fills && full && pixels > 1 && to - from > 1) {
                    const float size = (to - from - 1) * of_guest / (of_guest - 1);
                    return std::array{from + 0.5f - a_little - 0.5f * size / of_guest, size};
                }
                return std::array{from - 0.5f * (to - from) / of_guest, to - from};
            };
            const auto across = along(box.left, box.right, v.width, plan.fills_x);
            const auto down = along(box.top, box.bottom, v.height, plan.fills_y);
            call_.placement = Placement{across[0] + (in_scene ? scene_->jitter_x : 0.0f),
                                        down[0] + (in_scene ? scene_->jitter_y : 0.0f), across[1], down[1]};
            Box clip = box;
            if (full && plan.spills) {
                if ((plan.slide || plan.drop) && slide(plan.slide, plan.drop)) {
                    call_.placement->x -= plan.slide * call_.placement->width;
                    call_.placement->y -= plan.drop * call_.placement->height;
                }
                clip = place(target, whole, {});
            }
            if (call.scissor) {
                const auto& s = *call.scissor;
                const auto cut = place(target, {static_cast<float>(s.left), static_cast<float>(s.top),
                                                static_cast<float>(s.right), static_cast<float>(s.bottom)}, plan.view);
                // A scissor at the picture's side goes on with it.
                clip = {s.left <= 0 && full ? clip.left : std::max(clip.left, cut.left),
                        s.top <= 0 && full ? clip.top : std::max(clip.top, cut.top),
                        s.right >= static_cast<std::int32_t>(width) && full ? clip.right : std::min(clip.right, cut.right),
                        s.bottom >= static_cast<std::int32_t>(height) && full ? clip.bottom : std::min(clip.bottom, cut.bottom)};
            }
            call_.scissor = Rect{static_cast<std::int32_t>(std::lround(clip.left)),
                                 static_cast<std::int32_t>(std::lround(clip.top)),
                                 static_cast<std::int32_t>(std::lround(clip.right)),
                                 static_cast<std::int32_t>(std::lround(clip.bottom))};
        }
    }
    const auto status = inner_.draw(call_);
    if (tap_ && scene_ && !status && first && is_picture(wrapped(first))) {
        tap_->drawn(call_);
    }
    for (auto left = streams; left; left &= left - 1) { // The spans end with the call.
        call_.streams[static_cast<std::size_t>(std::countr_zero(left))] = {};
    }
    call_.elements = {};
    call_.indices = {};
    call_.vertex_constants = {};
    call_.pixel_constants = {};
    return status;
}

std::optional<std::uint64_t> PictureRenderer::occlusion(std::uint64_t query) {
    auto samples = inner_.occlusion(query);
    // Counted in the guest's pixels. A scene drawn small counts a little less.
    if (samples && scale_x_ * scale_y_ > 1 && *samples) {
        *samples = std::max<std::uint64_t>(1, *samples / (std::uint64_t{scale_x_} * scale_y_));
    }
    return samples;
}

} // namespace pirates::d3d9
