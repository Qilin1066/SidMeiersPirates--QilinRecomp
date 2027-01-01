#include "game_textures.hpp"

#include <algorithm>
#include <span>
#include <vector>

#include "d3d9_state.hpp"
#include "log.hpp"
#include "platform/mods.hpp"
#include "short_memory.hpp"
#include "texture_decode.hpp"

namespace qilin::host {

namespace d3d9 = pirates::d3d9;

namespace {

constexpr uint32_t kA8R8G8B8 = 21;

std::shared_ptr<d3d9::Image> upload(d3d9::Renderer& renderer, const PackImage& picture, bool opaque) {
    const d3d9::ImageDesc wanted{.width = picture.width, .height = picture.height, .levels = picture.levels, .format = kA8R8G8B8};
    auto image = renderer.create_image(wanted);
    if (!image) return nullptr;
    std::vector<uint32_t> bgra;
    size_t from = 0;
    for (uint32_t level = 0; level < picture.levels; ++level) {
        const uint32_t w = std::max(picture.width >> level, 1u), h = std::max(picture.height >> level, 1u);
        bgra.resize(size_t{w} * h);
        for (size_t k = 0; k < bgra.size(); ++k) {
            const uint32_t v = picture.pixels[from + k];
            bgra[k] = (v & 0xFF00FF00u) | (v & 0xFF) << 16 | (v >> 16 & 0xFF) | (opaque ? 0xFF000000u : 0);
        }
        from += bgra.size();
        if (renderer.write_image({image, level}, {.width = w, .height = h}, std::as_bytes(std::span(bgra)), w * 4, w * h * 4)) return nullptr;
    }
    return image;
}

}  // namespace

void GameTextures::configure(const std::filesystem::path& folder, bool use, bool save) {
    const auto textures = folder / "textures";
    packs_.also_from(platform::mods::texture_roots());
    // (A phone with 4 GB has little over one for a game: a pack's pictures took a quarter of it.)
    if (const uint64_t memory = computer_memory()) packs_.keep_at_most(size_t(std::min<uint64_t>(memory / 32, 256 << 20)));
    packs_.configure(use ? textures / "load" : std::filesystem::path(), save ? textures / "dump" : std::filesystem::path());
}

void GameTextures::update(d3d9::PictureRenderer& renderer) {
    const bool changed = packs_.update();
    if (!changed && given_ == &renderer) return;
    given_ = &renderer;
    made_.clear();
    if (!packs_.active()) renderer.set_textures(nullptr);
    else renderer.set_textures([this](d3d9::Renderer& inner, const d3d9::TextureFacts& facts, const d3d9::ImageView& view) { return change(inner, facts, view); });
}

d3d9::TextureChange GameTextures::change(d3d9::Renderer& renderer, const d3d9::TextureFacts& facts, const d3d9::ImageView& view) {
    const d3d9::ImageDesc& d = facts.description;
    const std::string name = pack_name(d.width, d.height, pack_key(facts.hash, d.format, d.width << 16 | d.height, 0));
    if (packs_.want_dump(name)) {
        const auto layout = d3d9::level_layout(d, 0);
        std::vector<std::byte> bytes;
        if (layout) {
            // (Read back without the rows' padding.)
            const auto format = d3d9::format_info(d.format);
            const size_t extent = format ? format->block_extent : 1;
            bytes.resize(format ? (d.width + extent - 1) / extent * ((d.height + extent - 1) / extent) * format->block_bytes : 0);
        }
        if (!bytes.empty() && !renderer.read_image(view, bytes))
            if (auto pixels = decode_texture(d.format, d.width, d.height, bytes)) packs_.dump(name, d.width, d.height, std::move(*pixels));
    }
    if (!packs_.has(name)) return {};
    if (const auto at = made_.find(name); at != made_.end())
        if (auto image = at->second.lock()) return {std::move(image), true};
    const PackImage* const picture = packs_.replacement(name, true);
    if (!picture) return {nullptr, false};
    auto image = upload(renderer, *picture, !has_alpha(d.format));
    if (!image) log_error("qilin: texture packs: no graphics memory for %s; the game's own texture is drawn\n", name.c_str());
    made_[name] = image;
    return {std::move(image), true};
}

}  // namespace qilin::host
