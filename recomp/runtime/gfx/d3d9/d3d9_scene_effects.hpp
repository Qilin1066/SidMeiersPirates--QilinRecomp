// What the game never draws, laid over a finished 3D scene before the 2D: soft shade in corners and where things touch
// the ground (ambient occlusion), worked out from the depth; and a glow around what is bright.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

#include "d3d9_renderer.hpp"

namespace pirates::d3d9 {

class CornerShade {
public:
    // The scene is the first `width` x `height` pixels of the targets; the renderer's own, not a PictureRenderer's.
    // `projection` is the scene's, row by row. Samples: 1 to 32 for each pixel; strength 1 is as dark as it is made.
    // False if nothing was done: that projection has no perspective, or the card can't.
    bool draw(Renderer& renderer, const Targets& scene, std::uint32_t width, std::uint32_t height,
              std::span<const float, 16> projection, std::uint32_t samples, float strength);
    void clear() { shade_ = {}; }

private:
    ProgramRef vertex_;
    ProgramRef find_;
    ProgramRef lay_;
    std::uint32_t samples_{};
    ImageView shade_;
};

class SceneGlow {
public:
    // Of the scene as above. Strength 1 adds all of what is brightest again, spread around it.
    bool draw(Renderer& renderer, const ImageView& color, std::uint32_t width, std::uint32_t height, float strength);
    void clear() { images_ = {}; }

private:
    ProgramRef vertex_;
    ProgramRef spread_;
    ProgramRef lay_;
    std::array<ImageView, 3> images_; // Half the size, and two of a quarter.
};

// A film drawn over the picture, larger than it is: each pixel from sixteen of the film's along a curve, never brighter or
// darker than the four around it. `clean`: first the edges of the squares it was packed in and the grain of its colours
// are smoothed, where a pixel differs little from those around it.
class FilmEnlarger {
public:
    // False if nothing was done: it isn't enlarged, or there is no memory for it.
    bool draw(Renderer& renderer, const ImageView& film, const Rect& part, const ImageView& picture, const Rect& place, bool clean);
    void clear() { images_ = {}; }

private:
    ProgramRef vertex_;
    ProgramRef clean_;
    ProgramRef enlarge_;
    std::array<ImageView, 2> images_;
};

} // namespace pirates::d3d9
