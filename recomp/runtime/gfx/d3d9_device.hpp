// The game's Direct3D 9 renderer (d3d9/d3d9_vulkan_renderer.hpp) on the
// presenter's device: one VkDevice made for both, one queue, one pipeline
// cache, and a render target handed to the present layer as a Frame.
//
//   D3D9Device game;
//   gfx::Config config;            // the window, the card, the cache file
//   game.join(config);             // what the device must have for it
//   auto presenter = gfx::Presenter::create(config, &why);
//   if (!game.start(*presenter, report, &why)) ...
//   game.renderer().draw(...);     // from the thread that presents
//   presenter->present(game.finish(back_buffer, depth, scale_x, scale_y));
//
// On a lost device (Presenter::lost) every pirates::d3d9::Image must go, then
// game.stop(), then Presenter::renew, then start again.
//
// A library of its own (qilin_d3d9_device): it is built with the Vulkan-Hpp
// headers, which take Vulkan's functions from volk, the rest of the runtime
// with volk's own.
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "d3d9_renderer.hpp"
#include "present.hpp"

namespace qilin::gfx {

class D3D9Device {
public:
    D3D9Device();
    ~D3D9Device();  // the images first, and before the presenter
    D3D9Device(const D3D9Device&) = delete;
    D3D9Device& operator=(const D3D9Device&) = delete;

    // Sets config.refuse and config.make_device. What they share with this
    // object stays alive as long as the presenter keeps its configuration.
    void join(Config& config);
    // The renderer on the presenter's device; false with the reason in
    // *error. `report` takes a line for each kind of refused call.
    bool start(Presenter& presenter, std::function<void(std::string_view)> report, std::string* error);
    void stop();
    bool running() const;
    // A loss only the renderer knows of is told to the presenter.
    void tell_loss() const;
    void pretend_loss() const;  // (the tests)
    // The pipelines of earlier runs still being made are left, all but the one under way, waited for so long.
    void stop_preparing(std::chrono::milliseconds limit) const;  // (running)
    pirates::d3d9::Renderer& renderer() const;  // (running)
    // The graphics card, as Direct3D names it.
    struct Card {
        std::string name;
        uint32_t vendor = 0, device = 0;
    };
    Card card() const;  // (running)
    uint32_t pipelines() const;  // made for a draw so far (running)
    GpuWork work() const;        // what the game's drawing gave the card to do so far (running)
    // Whether finish will be given depth images (FSR 3 reads them): if not, they can stay in a tiled card's own memory.
    void sample_depth(bool sampled) const;  // (running)
    double card_ms() const;      // the graphics card's time in the game's own drawing so far (running)

    // The renderer's work submitted, and the picture for Presenter::present
    // or end_scene: level zero of a flat color target, and the depth image it
    // was drawn with (may be null). Of a size scale_x by scale_y times the
    // game's own. `motion`, `cover`: Frame's motion_view and cover_view.
    // `spent`, without `depth`: the depth image it was drawn with, which nobody needs any more (finish_vulkan_frame).
    // A frame of nothing where that failed: a lost device is told to the presenter, and anything else to `report`.
    Frame finish(const pirates::d3d9::ImageView& color, const std::shared_ptr<pirates::d3d9::Image>& depth, uint32_t scale_x = 1,
                 uint32_t scale_y = 1, const pirates::d3d9::ImageView& motion = {}, const pirates::d3d9::ImageView& cover = {},
                 const std::shared_ptr<pirates::d3d9::Image>& spent = {});

private:
    struct Shared;
    struct Made;
    std::shared_ptr<Shared> shared_;
    std::unique_ptr<Made> made_;
};

}  // namespace qilin::gfx
