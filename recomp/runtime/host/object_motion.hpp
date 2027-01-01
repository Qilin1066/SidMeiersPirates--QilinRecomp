// How far each thing in the scene has gone since the last picture, for FSR 3 (docs/graphics.md, "FSR 3").
//
// The depth and the camera tell it for what stands still and is in the depth (scene_motion.hpp). The rest is drawn
// once more at the scene's end, into an image of motions: with the numbers and vertices it was drawn with in this
// picture, and those that the same thing was drawn with in the last one. That is the last picture shown, whether the
// game drew it or it is one between two steps. What comes and goes, or adds light, goes into a second image, of how
// much of it there is: FSR 3 takes less from the pictures before there.
//
//   motion.next(facts, clip);               // before each draw of the scene
//   ... PictureRenderer: drawn(call) ...    // it reached the renderer as this
//   motion.draw(renderer, size, camera);    // at the scene's end, before it is handed over
//   motion.picture_done();
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "d3d9_picture_renderer.hpp"
#include "d3d9_programs.hpp"
#include "draw_copy.hpp"
#include "scene_motion.hpp"

namespace qilin::host {

class ObjectMotion final : public pirates::d3d9::SceneTap {
public:
    struct Facts {
        uint32_t object = 0;      // the engine's object, 0: not known
        bool particles = false;   // its vertices are quads that come and go
        bool moving = false;      // it may have moved even if `world` is the last picture's
        bool fixed = false;       // placed by Direct3D's own matrices
        pirates::d3d9::Matrix world{};
        scene_motion::Mat clip{};
    };
    void next(const Facts& facts) { facts_ = facts, ready_ = true; }
    void drawn(const pirates::d3d9::DrawCall& call) override;
    void forgotten(uint64_t identity) noexcept override;

    struct Images {
        pirates::d3d9::ImageView motion;  // A16B16G16R16F: back in x and y, render pixels; w 1 where there is one
        pirates::d3d9::ImageView cover;   // A8R8G8B8, its largest component
    };
    struct Counts {
        uint64_t pictures = 0, draws = 0, still = 0, moved = 0, alone = 0, covers = 0, refused = 0;
        double ms = 0;  // spent in draw
    };
    // For what was drawn into that colour and depth. `camera`: the scene's clip matrix, whose motion is known.
    Images draw(pirates::d3d9::Renderer& renderer, const pirates::d3d9::Targets& scene, uint32_t width, uint32_t height,
                const scene_motion::Mat& camera);
    void picture_done();
    void clear();  // nothing is known any more, and the images go
    const Counts& counts() const { return counts_; }

private:
    struct Item {
        Facts facts;
        uint64_t key = 0, surface = 0;
        uint32_t ordinal = 0;
        pirates::d3d9::DrawCall call;
        draw_copy::Range range;
        bool copied = false;
    };
    struct Place {
        uint64_t key = 0;
        uint32_t ordinal = 0;
        bool operator==(const Place&) const = default;
    };
    struct Hash {
        size_t operator()(const Place& p) const noexcept {
            return size_t(p.key ^ uint64_t(p.ordinal) * 0x9E3779B97F4A7C15ull);
        }
    };
    struct Picture {
        std::deque<Item> items;  // (kept between pictures, for its memory)
        size_t count = 0;
        draw_copy::Store store;
        std::unordered_map<Place, size_t, Hash> places;
        std::unordered_map<uint64_t, uint32_t> ordinals;
        void clear();
    };
    static uint64_t surface_of(const Facts& facts, const pirates::d3d9::DrawCall& call);
    Picture& now() { return pictures_[current_]; }
    Picture& before() { return pictures_[1 - current_]; }
    const Item* partner(const Item& item);
    bool stands(const Item& item, const Item* old, const scene_motion::Mat& camera) const;
    bool draw_moved(pirates::d3d9::Renderer& renderer, const Item& item, const Item& old, float farthest);
    void draw_cover(pirates::d3d9::Renderer& renderer, const Item& item);

    Facts facts_;
    bool ready_ = false;
    std::array<Picture, 2> pictures_;
    uint32_t current_ = 0;
    uint64_t turn_ = 1;
    draw_copy::Buffers buffers_;
    std::unordered_set<uint64_t> solid_;  // the surfaces in this picture's depth
    Images images_;
    pirates::d3d9::ImageView depth_;
    std::vector<std::byte> vertex_constants_, pixel_constants_;
    std::vector<pirates::d3d9::VertexElement> elements_;
    Counts counts_;
};

}  // namespace qilin::host
