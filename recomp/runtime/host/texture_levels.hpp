// The smaller sizes (mip maps) of the game's textures that come without any: a texture shown far away is then an average
// of what it holds there, and not whichever of its pixels happen to be met, which glitter as the camera moves.
//
// Made from the texture itself, beside the game's thread, in the format it has. Its own size stays as it is to the byte.
#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <unordered_map>
#include <vector>

#include "d3d9_picture_renderer.hpp"

namespace qilin::host {

// Half the size in each direction, and so on down to 1 x 1: the bytes of each level after the first. Nothing for a
// format this doesn't know.
std::optional<std::vector<std::vector<std::byte>>> smaller_levels(uint32_t format, uint32_t width, uint32_t height,
                                                                  std::span<const std::byte> first);

class TextureLevels {
public:
    TextureLevels() = default;
    TextureLevels(const TextureLevels&) = delete;
    TextureLevels& operator=(const TextureLevels&) = delete;
    ~TextureLevels() { stop(); }

    void use(bool wanted) { wanted_ = wanted; }
    // Once a frame.
    void update(pirates::d3d9::PictureRenderer& renderer);
    void stop();

private:
    struct Made {
        std::vector<std::byte> first;
        std::vector<std::vector<std::byte>> smaller;
        bool ready = false, failed = false, drawn = false;
        std::weak_ptr<pirates::d3d9::Image> image;
    };
    struct Work {
        std::shared_ptr<Made> to;
        uint32_t format, width, height;
    };
    pirates::d3d9::TextureChange change(pirates::d3d9::Renderer& renderer, const pirates::d3d9::TextureFacts& facts,
                                        const pirates::d3d9::ImageView& view);
    void run();

    bool wanted_ = false, read_ = false;  // read_: one in this frame already
    pirates::d3d9::PictureRenderer* given_ = nullptr;
    std::unordered_map<uint64_t, std::shared_ptr<Made>> made_;
    std::mutex mutex_;  // of ready, failed and the queue
    std::condition_variable more_;
    std::deque<Work> queue_;
    bool ends_ = false;
    std::thread worker_;
};

}  // namespace qilin::host
