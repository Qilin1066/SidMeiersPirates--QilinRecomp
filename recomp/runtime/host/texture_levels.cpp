#include "texture_levels.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <utility>

#include "d3d9_state.hpp"
#include "texture_decode.hpp"

namespace qilin::host {

namespace d3d9 = pirates::d3d9;

namespace {

constexpr uint32_t kLeastSide = 8, kLeastPixels = 32 * 32;  // below that nothing glitters

struct Pixel {
    float r = 0, g = 0, b = 0, a = 0;  // 0-255
};
using Picture = std::vector<Pixel>;

// A colour counts as much as it is seen: what lies under a cut-out part doesn't darken its edge.
Picture half(const Picture& from, uint32_t width, uint32_t height) {
    const uint32_t w = std::max(width / 2, 1u), h = std::max(height / 2, 1u);
    Picture out(size_t{w} * h);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            Pixel sum{}, seen{};
            for (uint32_t k = 0; k < 4; ++k) {
                const Pixel& p = from[size_t{std::min(y * 2 + k / 2, height - 1)} * width + std::min(x * 2 + k % 2, width - 1)];
                sum.r += p.r, sum.g += p.g, sum.b += p.b, sum.a += p.a;
                seen.r += p.r * p.a, seen.g += p.g * p.a, seen.b += p.b * p.a;
            }
            out[size_t{y} * w + x] = sum.a > 0 ? Pixel{seen.r / sum.a, seen.g / sum.a, seen.b / sum.a, sum.a / 4}
                                               : Pixel{sum.r / 4, sum.g / 4, sum.b / 4, 0};
        }
    return out;
}

double covered(const Picture& p, float scale) {
    return double(std::ranges::count_if(p, [&](const Pixel& v) { return v.a * scale >= 127.5f; })) / double(p.size());
}

uint32_t to_565(const Pixel& p) {
    const auto part = [](float v, float most) { return uint32_t(std::lround(std::clamp(v, 0.0f, 255.0f) * most / 255.0f)); };
    return part(p.r, 31) << 11 | part(p.g, 63) << 5 | part(p.b, 31);
}
Pixel of_rgba(uint32_t v) { return {float(v & 255), float(v >> 8 & 255), float(v >> 16 & 255), float(v >> 24)}; }
float apart(const Pixel& a, const Pixel& b) {
    const float r = a.r - b.r, g = a.g - b.g, c = a.b - b.b;
    return r * r + g * g + c * c;
}

// The colours of 4 x 4 pixels between the two ends of the line they lie along. `holes`: DXT1's pixels that aren't there.
void encode_colours(const std::array<Pixel, 16>& p, bool holes, std::byte* to) {
    const auto there = [&](const Pixel& v) { return !holes || v.a >= 127.5f; };
    bool any_hole = false;
    Pixel middle{};
    float n = 0;
    for (const Pixel& v : p) {
        if (!there(v)) { any_hole = true; continue; }
        middle.r += v.r, middle.g += v.g, middle.b += v.b, ++n;
    }
    uint32_t c0 = 0, c1 = 0;
    if (n > 0) {
        middle.r /= n, middle.g /= n, middle.b /= n;
        float rr = 0, gg = 0, bb = 0, rg = 0, rb = 0, gb = 0;
        for (const Pixel& v : p) {
            if (!there(v)) continue;
            const float r = v.r - middle.r, g = v.g - middle.g, b = v.b - middle.b;
            rr += r * r, gg += g * g, bb += b * b, rg += r * g, rb += r * b, gb += g * b;
        }
        // (The widest of the three to begin with: a line across it all would never be found from one at right angles.)
        std::array<float, 3> line = rr >= gg && rr >= bb ? std::array{rr, rg, rb} : gg >= bb ? std::array{rg, gg, gb} : std::array{rb, gb, bb};
        for (int k = 0; k < 4; ++k) {
            const float size = std::max({std::abs(line[0]), std::abs(line[1]), std::abs(line[2]), 1e-6f});
            const std::array<float, 3> l{line[0] / size, line[1] / size, line[2] / size};
            line = {rr * l[0] + rg * l[1] + rb * l[2], rg * l[0] + gg * l[1] + gb * l[2], rb * l[0] + gb * l[1] + bb * l[2]};
        }
        const float length = std::sqrt(line[0] * line[0] + line[1] * line[1] + line[2] * line[2]);
        if (length > 1e-6f) for (float& v : line) v /= length;
        float least = 0, most = 0;
        for (const Pixel& v : p) {
            if (!there(v)) continue;
            const float at = (v.r - middle.r) * line[0] + (v.g - middle.g) * line[1] + (v.b - middle.b) * line[2];
            least = std::min(least, at), most = std::max(most, at);
        }
        const auto end = [&](float at) { return to_565({middle.r + line[0] * at, middle.g + line[1] * at, middle.b + line[2] * at, 255}); };
        const float in = (most - least) / 32;
        c0 = end(most - in), c1 = end(least + in);
    }
    // (The order says which kind of block it is: with a hole the smaller first.)
    if (any_hole ? c0 > c1 : c0 < c1) std::swap(c0, c1);
    std::array<uint8_t, 8> out{uint8_t(c0), uint8_t(c0 >> 8), uint8_t(c1), uint8_t(c1 >> 8)};
    const auto colours = texture_decode::palette(out.data(), !holes);
    const uint32_t choices = !holes || c0 > c1 ? 4 : 3;
    uint32_t picks = 0;
    for (uint32_t k = 0; k < 16; ++k) {
        uint32_t best = 3;
        if (there(p[k])) {
            best = 0;
            for (uint32_t c = 1; c < choices; ++c)
                if (apart(p[k], of_rgba(colours[c])) < apart(p[k], of_rgba(colours[best]))) best = c;
        }
        picks |= best << 2 * k;
    }
    std::memcpy(out.data() + 4, &picks, 4);
    std::memcpy(to, out.data(), 8);
}

void encode_alpha(uint32_t kind, const std::array<Pixel, 16>& p, std::byte* to) {
    uint64_t out = 0;
    const auto level = [&](size_t k) { return uint32_t(std::lround(std::clamp(p[k].a, 0.0f, 255.0f))); };
    if (kind == 3) {
        for (size_t k = 0; k < 16; ++k) out |= uint64_t{(level(k) * 15 + 127) / 255} << 4 * k;
    } else {
        uint32_t least = 255, most = 0;
        for (size_t k = 0; k < 16; ++k) least = std::min(least, level(k)), most = std::max(most, level(k));
        const std::array<uint8_t, 2> ends{uint8_t(most), uint8_t(least)};
        out = most | uint64_t{least} << 8;
        const auto between = texture_decode::alphas(ends.data());
        for (size_t k = 0; most > least && k < 16; ++k) {
            const auto off = [&](uint32_t c) { return std::abs(int(between[c]) - int(level(k))); };
            uint32_t best = 0;
            for (uint32_t c = 1; c < 8; ++c) if (off(c) < off(best)) best = c;
            out |= uint64_t{best} << (16 + 3 * k);
        }
    }
    std::memcpy(to, &out, 8);
}

std::vector<std::byte> encode(uint32_t format, const Picture& p, uint32_t w, uint32_t h, bool holes, float alpha) {
    const uint32_t kind = dxt_kind(format);
    if (!kind) {
        std::vector<std::byte> out(p.size() * 4);
        for (size_t k = 0; k < p.size(); ++k) {
            const auto part = [](float v) { return std::byte(uint8_t(std::lround(std::clamp(v, 0.0f, 255.0f)))); };
            out[k * 4] = part(p[k].b), out[k * 4 + 1] = part(p[k].g), out[k * 4 + 2] = part(p[k].r), out[k * 4 + 3] = part(p[k].a * alpha);
        }
        return out;
    }
    const size_t size = kind == 1 ? 8 : 16, across = (w + 3) / 4, down = (h + 3) / 4;
    std::vector<std::byte> out(across * down * size);
    for (size_t by = 0; by < down; ++by)
        for (size_t bx = 0; bx < across; ++bx) {
            std::array<Pixel, 16> block{};
            for (size_t k = 0; k < 16; ++k) {
                block[k] = p[std::min<size_t>(by * 4 + k / 4, h - 1) * w + std::min<size_t>(bx * 4 + k % 4, w - 1)];
                block[k].a *= alpha;
            }
            std::byte* const to = out.data() + (by * across + bx) * size;
            if (kind != 1) encode_alpha(kind, block, to);
            encode_colours(block, kind == 1 && holes, to + size - 8);
        }
    return out;
}

}  // namespace

std::optional<std::vector<std::vector<std::byte>>> smaller_levels(uint32_t format, uint32_t width, uint32_t height,
                                                                  std::span<const std::byte> first) {
    if (!width || !height || (!dxt_kind(format) && format != 21 && format != 22)) return std::nullopt;
    const auto pixels = decode_texture(format, width, height, first);
    if (!pixels) return std::nullopt;
    Picture at(pixels->size());
    std::ranges::transform(*pixels, at.begin(), of_rgba);
    // A cut-out (ropes, rails, leaves): as much of it is there at every size, or it would thin out into nothing.
    const auto sharp = std::ranges::count_if(at, [](const Pixel& p) { return p.a < 24 || p.a > 231; });
    const auto clear = std::ranges::count_if(at, [](const Pixel& p) { return p.a < 24; });
    const bool cut = clear && double(sharp) > 0.9 * double(at.size());
    const double there = cut ? covered(at, 1) : 0;
    std::vector<std::vector<std::byte>> out;
    while (width > 1 || height > 1) {
        at = half(at, width, height);
        width = std::max(width / 2, 1u), height = std::max(height / 2, 1u);
        float alpha = 1;
        // (Only where some would be lost: what is there stays as solid as it is.)
        if (cut && covered(at, 1) < there) {
            float low = 1, high = 4;
            for (int k = 0; k < 10; ++k) {
                alpha = (low + high) / 2;
                (covered(at, alpha) < there ? low : high) = alpha;
            }
        }
        out.push_back(encode(format, at, width, height, clear != 0, alpha));
    }
    return out;
}

void TextureLevels::update(d3d9::PictureRenderer& renderer) {
    read_ = false;
    d3d9::PictureRenderer* const to = wanted_ ? &renderer : nullptr;
    if (to == given_) return;
    given_ = to;
    made_.clear();
    if (!to) return renderer.set_levels(nullptr);
    renderer.set_levels([this](d3d9::Renderer& inner, const d3d9::TextureFacts& facts, const d3d9::ImageView& view) { return change(inner, facts, view); });
}

void TextureLevels::stop() {
    {
        const std::lock_guard lock(mutex_);
        ends_ = true;
        queue_.clear();
    }
    more_.notify_all();
    if (worker_.joinable()) worker_.join();
    ends_ = false;
    given_ = nullptr;
    made_.clear();
}

void TextureLevels::run() {
    std::unique_lock lock(mutex_);
    while (true) {
        more_.wait(lock, [this] { return ends_ || !queue_.empty(); });
        if (ends_) return;
        const Work work = std::move(queue_.front());
        queue_.pop_front();
        lock.unlock();
        auto levels = smaller_levels(work.format, work.width, work.height, work.to->first);
        lock.lock();
        work.to->failed = !levels;
        if (levels) work.to->smaller = std::move(*levels);
        work.to->ready = true;
    }
}

d3d9::TextureChange TextureLevels::change(d3d9::Renderer& renderer, const d3d9::TextureFacts& facts, const d3d9::ImageView& view) {
    const d3d9::ImageDesc& d = facts.description;
    const auto format = d3d9::format_info(d.format);
    if (!format || d.kind != d3d9::ImageKind::flat || d.render_target || d.depth_stencil || std::min(d.width, d.height) < kLeastSide ||
        d.width * d.height < kLeastPixels || (!dxt_kind(d.format) && d.format != 21 && d.format != 22)) return {};
    const uint64_t key = facts.hash ^ (uint64_t{d.width} << 48 | uint64_t{d.height} << 32 | d.format) * 0x9E3779B97F4A7C15u;
    std::shared_ptr<Made>& made = made_[key];
    if (made && made->drawn) {
        if (auto image = made->image.lock()) return {std::move(image), true};
        made.reset();
    }
    const uint32_t extent = format->block_extent;
    const auto row = [&](uint32_t w) { return (w + extent - 1) / extent * format->block_bytes; };
    const auto rows = [&](uint32_t h) { return (h + extent - 1) / extent; };
    if (!made) {
        // (One a frame: to read it the card has to be waited for.)
        if (std::exchange(read_, true)) return {nullptr, false};
        auto next = std::make_shared<Made>();
        next->first.resize(size_t{row(d.width)} * rows(d.height));
        if (renderer.read_image(view, next->first)) {
            next->ready = next->failed = true;
            made = std::move(next);
            return {};
        }
        made = next;
        const std::lock_guard lock(mutex_);
        queue_.push_back({std::move(next), d.format, d.width, d.height});
        if (!worker_.joinable()) worker_ = std::thread([this] { run(); });
        more_.notify_one();
        return {nullptr, false};
    }
    {
        const std::lock_guard lock(mutex_);
        if (!made->ready) return {nullptr, false};
    }
    if (made->failed) return {};
    d3d9::ImageDesc wanted = d;
    wanted.levels = uint32_t(made->smaller.size()) + 1;
    auto image = renderer.create_image(wanted);
    for (uint32_t level = 0; image && level < wanted.levels; ++level) {
        const uint32_t w = std::max(d.width >> level, 1u), h = std::max(d.height >> level, 1u);
        const auto& bytes = level ? made->smaller[level - 1] : made->first;
        if (renderer.write_image({image, level}, {.width = w, .height = h}, bytes, row(w), row(w) * rows(h))) image = nullptr;
    }
    // (No memory for it: the game's own goes on being drawn.)
    if (!image) made->failed = true;
    made->image = image, made->drawn = image != nullptr;
    made->first = {}, made->smaller = {};
    return {std::move(image), true};
}

}  // namespace qilin::host
