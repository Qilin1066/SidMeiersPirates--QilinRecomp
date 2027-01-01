// Texture packs for the game's Direct3D 9 (texture_packs.hpp has the files):
// what the picture renderer asks for each texture it draws with.
#pragma once

#include <filesystem>
#include <unordered_map>

#include "d3d9_picture_renderer.hpp"
#include "texture_packs.hpp"

namespace qilin::host {

class GameTextures {
public:
    // `folder`: the player's; packs are in textures/load there, and what is saved goes to textures/dump.
    void configure(const std::filesystem::path& folder, bool use, bool save);
    void reload() { packs_.reload(); }
    bool in_use() const { return packs_.active(); }  // the renderer asks for them
    // The system is short of memory: the pictures the card has already needn't be in it too.
    void spare_memory() { packs_.low_memory(); }
    // Once a frame.
    void update(pirates::d3d9::PictureRenderer& renderer);

private:
    pirates::d3d9::TextureChange change(pirates::d3d9::Renderer& renderer, const pirates::d3d9::TextureFacts& facts,
                                        const pirates::d3d9::ImageView& view);

    TexturePacks packs_;
    // Replacements the card has, by name: textures made again (a mode entered anew) share them.
    std::unordered_map<std::string, std::weak_ptr<pirates::d3d9::Image>> made_;
    pirates::d3d9::PictureRenderer* given_ = nullptr;
};

}  // namespace qilin::host
