// A test card in the place of the game's picture, for the menu's preview and
// the present layer's tests: drawn by the processor, copied into an image on
// the presenter's device and handed over as present.hpp's contract says, so
// it is also the smallest example of a renderer beside the presenter.
#pragma once

#include <cstdint>
#include <memory>

#include "present.hpp"

namespace qilin::gfx {

class TestCard {
public:
    // scale: the render resolution, times the game's 640 × 480.
    explicit TestCard(Presenter& presenter, uint32_t scale = 1);
    ~TestCard();  // before the presenter
    TestCard(const TestCard&) = delete;
    TestCard& operator=(const TestCard&) = delete;

    // Colour bars, a grey ramp, a border at the frame's edge and a bar that
    // moves a pixel a frame (tearing and pacing show on it); in the scene's
    // top left where FSR 3 asks for one (Presenter::scene). Its work is
    // submitted. On a lost device, or where Vulkan fails: a frame of nothing.
    Frame draw(uint64_t frame);
    // The objects on a lost device, gone: before Presenter::renew.
    void let_go();
    // The card as it is drawn at the game's size, to compare with.
    static Image picture(uint64_t frame);

    static constexpr uint32_t kWidth = 640, kHeight = 480;

private:
    struct Objects;
    Presenter& presenter_;
    uint32_t scale_;
    std::unique_ptr<Objects> objects_;
};

}  // namespace qilin::gfx
