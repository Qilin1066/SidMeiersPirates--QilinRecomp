// The present layer: the window's Vulkan device and everything between a
// finished picture and the screen. It is the present side of the sisters'
// renderer (SimsponsRoadRage--QilinRecomp's gfx.hpp and renderer.cpp, its
// code where it does the same), without the Xbox's drawing: the game's own
// renderer draws, with one device and one queue shared between the two.
//
// The contract with the game's renderer
//
//  - The presenter makes the instance, picks the graphics card and has the
//    device made, by Config::make_device where the game's renderer has needs
//    of its own (d3d9_device.hpp). device() gives the handles.
//  - Both submit to the one queue, from one thread, or the caller serializes
//    them. The renderer submits its work first, then calls present(frame) (or
//    end_scene): the order of the submissions is the order of the work.
//  - A Frame's image comes in VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, its
//    depth image in VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, every
//    write made available and visible to sampled reads of the fragment and
//    compute stages by a barrier in the renderer's own work. They are given
//    back in the same layouts, with what was written here available and
//    visible to the same stages and reads.
//  - The renderer may draw over the frame, or give it back, in any work it
//    submits after present. present_again and read_presented show the picture
//    as its image then is, where the frame came with `again` (which keeps the
//    image, and hands it over once more); else present copies it into an image
//    of its own, and they show the copy.
//  - A frame's image needs VK_IMAGE_USAGE_TRANSFER_SRC_BIT. For FSR 3 it needs
//    SAMPLED and TRANSFER_DST too, and the depth image SAMPLED.
//
// A lost device (lost()): the renderer's objects on it must go, then renew
// makes the presenter's again, then the renderer is made on the new device().
//
// Free of Vulkan's headers, as the sisters' gfx.hpp is: the two sides are
// built with different ones. Handles are void* (dispatchable) or uint64_t.
#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "gpu_work.hpp"

namespace qilin::gfx {

// What the presenter's side of the device needs, for Config::make_device to
// enable beside the game renderer's own. Dynamic rendering and
// synchronization2 are needed too and go without saying.
struct DeviceNeeds {
    std::span<const char* const> extensions;
    void* next = nullptr;  // feature structures, none of them Vulkan 1.0's to 1.3's; stays the caller's
    bool terminate_invocation = true;  // `discard` in shaders built for Vulkan 1.3
    bool storage_read_without_format = false, storage_write_without_format = false, storage_extended_formats = false;  // FSR 3
};

struct Config {
    int gpu = -1;                        // index among the Vulkan devices; -1 picks the best one
    std::string card;                    // with gpu -1: the one of this name (card_choice.hpp), where it can draw; empty: the best one
    // For a presenter made in a lost one's place (Presenter::renew): the device
    // of this name or none, and none that draws on the processor (but the one
    // there was, `card_before`, if it did).
    std::string only_card;
    std::string card_before;
    bool no_software = false;
    bool validation = false;             // Vulkan validation layers, if installed (also QILIN_VK_VALIDATION=1)
    // Where compiled pipelines are kept between runs (Vulkan's pipeline
    // cache, sealed: cache_seal.hpp); empty for none. The game's renderer
    // makes its pipelines with the same cache (Device::pipeline_cache).
    std::string pipeline_cache;
    // Called on the thread that writes it (megabytes, hashed first), to have
    // it run behind the others; null: as any other.
    void (*background_thread)() = nullptr;
    // Why the game's renderer can't draw on this card (a VkInstance, a
    // VkPhysicalDevice), or "". None: every card the presenter can use will do.
    std::function<std::string(void* instance, void* physical_device)> refuse;
    // vkCreateDevice with one queue of `queue_family`, for both: a VkResult,
    // and the VkDevice, which the presenter owns. None: the presenter's needs only.
    std::function<int32_t(void* instance, void* physical_device, uint32_t queue_family, const DeviceNeeds& needs, void** device)> make_device;

    // A window to show frames in; without one (create empty) frames are
    // only kept, to read back. The renderer stays free of any windowing
    // library: the window's side gives these.
    struct Surface {
        std::vector<const char*> instance_extensions;  // what the surface needs
        void* loader = nullptr;                        // PFN_vkGetInstanceProcAddr to load Vulkan through, or null
        std::function<uint64_t(void* instance, std::string* error)> create;  // a VkSurfaceKHR, 0 on failure
        std::function<void(uint32_t* width, uint32_t* height)> size;        // the drawable size in pixels now
    } surface;
};

// How the window shows the frame (the settings' [display] section).
struct Picture {
    // Whole multiples of the frame (the sharpest), the largest that keeps
    // its shape, or the whole window.
    enum class Scaling : uint8_t { Integer, Fit, Stretch } scaling = Scaling::Fit;
    bool smooth = false;     // bilinear; off: sharp (whole texels as solid blocks, only the edges between them blended)
    enum class Look : uint8_t { Plain, Crt } look = Look::Plain;
    float scanlines = 0.6f;  // CRT: how dark the gaps between raster lines are, 0..1
    float mask = 0.3f;       // CRT: the phosphor stripes' strength, 0..1
    bool vsync = true;       // at the display's refresh, no tearing; off: the lowest latency
    bool low_latency = true; // with vsync, the fewest swapchain images: at most one frame queued
    // The shape the frame is shown at, width over height: 4:3, or 16:9 for a
    // game drawing for a widescreen TV (squeezed into the same frame).
    float aspect = 4.0f / 3.0f;
    // AMD FidelityFX Super Resolution 1 where the frame is shown larger than
    // it's drawn (not at whole multiples): edge-aware upscaling, then
    // sharpening by `sharpness`, 0 (least) to 1 (most).
    bool fsr = false;
    float sharpness = 0.8f;
    bool smaa = false;  // SMAA 1x anti-aliasing on the frame first
    // AMD FidelityFX Super Resolution 3's temporal upscaler on the 3D scene
    // (docs/graphics.md, "FSR 3"): its draws jittered, and drawn at the
    // render resolution over fsr3_ratio (1: native anti-aliasing, 1.5, 1.7,
    // 2), then made whole by FSR 3 before the HUD (Renderer::end_scene),
    // sharpened by `sharpness`.
    bool fsr3 = false;
    float fsr3_ratio = 1.0f;
    // With fsr3, FSR 3's frame generation: a frame made halfway between each
    // two of the game's and shown between them (twice the frames shown; with
    // vsync, each one refresh).
    bool fsr3_fg = false;
    // The picture's colours on their way to the window, after the game's
    // gamma ramp; 1 leaves each as the game has it. Contrast is about the
    // middle grey; gamma above 1 lightens the dark parts; saturation 0 is
    // black and white.
    float brightness = 1.0f, contrast = 1.0f, gamma = 1.0f, saturation = 1.0f;
    // Colours that a kind of colour blindness confuses, moved apart: what of
    // the picture that eye can't see goes into the colours it can.
    enum class ColourAid : uint8_t { Off, Protanopia, Deuteranopia, Tritanopia } colour_aid = ColourAid::Off;
    float colour_aid_strength = 1.0f;  // 0..1
    float warmth = 0;                  // -1 (bluer) to 1 (redder), as bright as before
    float sepia = 0;                   // 0..1, towards the brown of an old print
    // Sharpened at the size it is drawn at, where FSR doesn't: 0 not, above it as `sharpness`.
    float sharpening = 0;
    // Frames come with 10 bits a colour: the window takes as many where its screen has them, and where it has 8 the
    // levels between two are mixed out of both (a pattern finer than the eye sees), so that skies have no steps.
    bool fine_colours = false;
    // The screen's own red, green and blue: what light of theirs gives an ordinary screen's (rows; platform/screen_colours.hpp).
    std::array<float, 9> screen{1, 0, 0, 0, 1, 0, 0, 0, 1};
    bool operator==(const Picture&) const = default;
};

// What a UI drawn over the window (the settings menu) needs to draw with
// Vulkan, as plain handles so this header stays free of Vulkan's.
struct Overlay {
    void* instance = nullptr;         // VkInstance
    void* physical_device = nullptr;  // VkPhysicalDevice
    void* device = nullptr;           // VkDevice
    uint32_t queue_family = 0;
    void* queue = nullptr;            // VkQueue
    uint32_t format = 0;              // the window images' VkFormat
    uint32_t min_images = 2, images = 2;
    void* pipeline_cache = nullptr;   // VkPipelineCache: what is drawn over the window keeps its shaders with the game's
};

struct Image {  // 8-bit RGBA, rows top to bottom
    uint32_t width = 0, height = 0;
    std::vector<uint8_t> rgba;
};

// The device both sides draw on.
struct Device {
    void* get_instance_proc_addr = nullptr;  // PFN_vkGetInstanceProcAddr
    void* instance = nullptr;                // VkInstance
    void* physical_device = nullptr;         // VkPhysicalDevice
    void* device = nullptr;                  // VkDevice
    uint32_t queue_family = 0;
    void* queue = nullptr;                   // VkQueue: queue zero of the family
    uint64_t pipeline_cache = 0;             // VkPipelineCache, 0 for none
    uint32_t made = 0;                       // counts the devices: another number, another device
};

// A finished picture (see the contract above).
struct Frame {
    uint64_t image = 0;              // VkImage, a 2D one's first level
    uint32_t format = 0;             // VkFormat
    uint32_t width = 0, height = 0;  // in pixels
    // The render resolution: the game's own size is width / scale_x by height / scale_y.
    uint32_t scale_x = 1, scale_y = 1;
    uint64_t view = 0;               // VkImageView, sampled, for end_scene
    uint64_t depth_image = 0;        // none: 0. Of the frame's size.
    uint64_t depth_view = 0;         // the depth aspect alone, sampled
    uint32_t depth_format = 0;
    // For end_scene, of the scene's size, in the layout for shaders to read, or none: how far back each pixel was in the
    // last picture where it isn't the camera's motion alone (RGBA: x and y in render pixels, w 1 there and 0 elsewhere),
    // and how much is in front of it that has no motion (the largest component).
    uint64_t motion_view = 0, cover_view = 0;
    // Hands the image over again, in its layout and with all that was drawn to it, and keeps it alive while it is held:
    // until another frame is presented, or let_go. False: it can't be read. None: the picture is copied.
    std::function<bool()> again;
    double card_ms = 0;  // the card's time in the game's drawing so far
};

class Presenter {
public:
    // On a Vulkan 1.3 device, or null with the reason in *error: no Vulkan
    // library, no device, or a missing feature.
    static std::unique_ptr<Presenter> create(const Config& config, std::string* error);
    virtual ~Presenter() = default;

    virtual Device device() const = 0;
    virtual const std::string& device_name() const = 0;  // "NVIDIA GeForce …", "llvmpipe (LLVM …)"
    // The graphics cards that can draw the game, by the names Config::card takes (none for one that draws on the processor).
    virtual const std::vector<std::string>& cards() const = 0;
    // Why the card asked for (Config::card) isn't the one that draws; empty where it is, or none was.
    virtual const std::string& card_refused() const = 0;
    // The processor draws, for want of a driver; and the window takes only the colours of an HDR screen.
    virtual bool on_processor() const { return false; }
    virtual bool hdr_only() const { return false; }

    // The frame copied, and shown in the window where there is one. With
    // `shown` false the window keeps the picture it has.
    virtual void present(const Frame& frame, bool shown = true) = 0;
    // Shows the last frame presented again, with the overlay (a paused game's
    // frame under the menu).
    virtual void present_again() = 0;
    // The last frame presented is let go of, before the renderer whose image it is goes.
    virtual void let_go() {}
    // What this side gave the graphics card to do so far (not FSR 3).
    virtual GpuWork work() const { return {}; }
    // The app going to the background (iPadOS: no GPU work is allowed
    // there), parked true: the GPU's work finished; and back, parked false:
    // the window's swapchain made again at the next present. Nothing is
    // presented in between.
    virtual void park(bool parked) = 0;
    // Takes the window's next image now, for the next present: with vsync
    // that waits until the display has a free one (its refresh), so the game
    // reads its input for the next frame just after it. False where there's
    // no window or nothing was waited for.
    virtual bool acquire_early() = 0;
    // Once a frame, after it is shown: waits until the card has done the one
    // before it, so that no more than one waits while it draws (low latency).
    virtual void stay_close() = 0;
    virtual uint64_t frames_presented() const = 0;
    // The graphics card's time in this presenter's own work so far (scaling,
    // FSR 3, the overlay, the window's picture), by its clock; 0 without one.
    virtual double card_ms() const = 0;
    // What this process holds of the card's own memory, in bytes; 0 if the driver can't say.
    virtual uint64_t card_memory() const = 0;
    // How the window shows frames, from the next one shown.
    virtual void set_picture(const Picture& p) = 0;
    virtual const Picture& picture() const = 0;
    // Where a window of width x height shows the picture, in the same units (the rest: bars): for the mouse's pointer.
    struct Shown {
        int32_t x = 0, y = 0;
        uint32_t width = 0, height = 0;
    };
    virtual Shown shown(uint32_t width, uint32_t height) const = 0;
    // The most the device's samplers take (the game's renderer samples the textures).
    virtual uint32_t max_anisotropy() const = 0;
    // The window's Vulkan objects for a UI drawn over it; false without a
    // window (or before the first frame shown).
    virtual bool overlay(Overlay& out) const = 0;
    // The window's image format now (a VkFormat; 0 before the first): it can
    // change with the screen. Any thread; exact inside set_overlay's callback.
    virtual uint32_t window_format() const = 0;
    // Inside set_overlay's callback: the quarters the picture is turned by there, and what is drawn over it has to be.
    virtual int window_turns() const { return 0; }
    // Called with the command buffer (a VkCommandBuffer) inside the pass that
    // draws the frame into the window, after the frame; empty for none.
    virtual void set_overlay(std::function<void(void* command_buffer)> draw) = 0;
    // Returns once every overlay callback of the frames presented so far has
    // run: at once, as presenting happens in the call itself.
    virtual void finish_overlay() {}
    // Waits for all of the presenter's work on the GPU.
    virtual void finish() = 0;

    // The last frame presented: at the game's size (each pixel the average of
    // the ones it became), or as rendered.
    virtual Image read_frame(bool as_rendered = false) = 0;
    // The same as the present pass shows it in a window of width × height,
    // without one: SMAA and FSR 1, the scaling, the CRT look, the colours and
    // the gamma ramp, with the bars around it. `with_overlay`: what
    // set_overlay draws over it too (laid out for the window's size).
    // `turns`: as a phone's screen is given it, turned clockwise by so many quarters (turned.hpp).
    virtual Image read_presented(uint32_t width, uint32_t height, bool with_overlay = false, int turns = 0) = 0;
    // The same for a film, without a wait for the card: a picture asked for (false: not now, too many are under way) is
    // taken some presents later, in turn, each with the `at` it was asked with; empty: none is ready. Always fitted, and
    // enlarged without FSR 1, whose images are the window's.
    struct Followed {
        Image image;
        double at = 0;
    };
    virtual bool ask_presented(uint32_t, uint32_t, double) { return false; }
    virtual Followed take_presented() { return {}; }
    // The display's gamma ramp (D3D's SetGammaRamp): red, green and blue
    // tables every frame shown goes through on its way to the window.
    virtual void set_gamma_ramp(const uint8_t ramp[3][256]) = 0;

    // The game's renderer made this many pipelines with the cache: it is saved a while after.
    virtual void pipelines_made(uint32_t count) = 0;
    // Validation messages of error severity so far (0 without the layers).
    virtual uint32_t validation_errors() const = 0;
    // How long the calls since the last one waited for the GPU to finish a frame, or the display to give an image back.
    virtual double take_wait_ms() = 0;
    // Images held for the picture's options: FSR 1's, SMAA's, FSR 3's own and its frame generation's.
    virtual uint32_t picture_images() const = 0;

    // The render resolution of the last frame presented (Frame's scale_x, scale_y).
    virtual uint32_t resolution_scale_x() const = 0;
    virtual uint32_t resolution_scale_y() const = 0;
    // What was asked for and the graphics card couldn't give: the settings
    // menu says so beside each, or it would name what isn't running. The
    // options stay off until the renderer is made again.
    struct Refusals {
        enum class Why : uint8_t { No, Memory, Device };  // running (or never tried), no memory for it, not to be had on this device
        Why smaa = Why::No, fsr = Why::No, fsr3 = Why::No, fsr3_fg = Why::No;
        uint32_t scale_x = 0, scale_y = 0;  // the render resolution asked for where less is in use (0: what was asked for is)
        Why scale = Why::No;                // Device: larger than its images can be
        bool operator==(const Refusals&) const = default;
    };
    virtual Refusals refusals() const = 0;
    // The game's renderer draws at less than was asked for (Refusals::scale's: it makes the targets).
    virtual void refuse_scale(uint32_t asked_x, uint32_t asked_y, Refusals::Why why) = 0;

    // FSR 3 (Picture::fsr3). Once the game's side has ended a scene, scene()
    // says how the next frame's is to be drawn: into the top left of the
    // frame at width × height, offset by the jitter (render pixels; the
    // projection moved by 2 × jitter / size, y up), mipmapped textures' level
    // of detail moved by lod_bias. Inactive: as it is.
    struct Scene {
        bool active = false;
        uint32_t width = 0, height = 0;
        float jitter_x = 0, jitter_y = 0, lod_bias = 0;
    };
    virtual Scene scene() const = 0;
    struct SceneEnd {
        bool between = false;  // pictures between the game's own are drawn already: none is made by frame generation
        // The camera's reprojection, row major: a point of the scene in this
        // frame's screen, (x, y in the game's pixels, the depth 0 to 1, 1),
        // to where it was in the last frame's, homogeneous. None: no motion.
        bool camera = false;
        double reproject[16] = {};
        bool cut = false;  // the camera cut away: no history
        // The camera's vertical field of view (radians) and planes.
        float fov_y = 1.0f, near_plane = 0.1f, far_plane = 1000.0f;
        float elapsed_ms = 0.0f;  // Zero lets the renderer measure the scene interval.
    };
    // Before the HUD's first draw, the renderer's work so far submitted: FSR 3
    // makes the whole frame from the scene, into the frame's own image.
    // Needs Frame's view and its depth.
    virtual void end_scene(const Frame& frame, const SceneEnd& s) = 0;

    // The graphics device was lost: from then on nothing is shown and what is
    // read back is empty, until renew has made another.
    virtual bool lost() const = 0;
    // What the run would have ended with.
    virtual std::string lost_why() const = 0;
    // Whether it is only the window that went, to a screen another card shows
    // (that card may be there at once, and no driver has failed).
    virtual bool lost_elsewhere() const = 0;
    // Nothing is wrong with the card or its driver (that, or a call that failed for want of memory or a free screen).
    virtual bool card_well() const { return false; }
    // The game's renderer met the loss first.
    virtual void lose(const std::string& why) = 0;
    // One try at another device, on the card there was or on `any_card`:
    // false, with the reason, where it isn't there (yet). The picture's
    // settings, the gamma ramp and the count of frames stay; the overlay has
    // to be set again.
    virtual bool renew(bool any_card, std::string* error) = 0;
};

// The name the sisters' settings menu (ui/menu.cpp) knows it by.
using Renderer = Presenter;

// Writes an image as a PNG (deflated). False if the file can't be written.
bool write_png(const std::string& path, const Image& image);
std::vector<uint8_t> png(const Image& image);  // such a file's bytes; none where there can't be one
// The same on a worker thread, in the order queued; a write that fails is
// reported on stderr. finish_png_writes waits until every queued image is
// written, or `limit` is over, and returns how many aren't.
void write_png_later(std::string path, Image image);
void write_jpeg_later(std::string path, Image image, uint32_t quality);  // in the same order (jpeg.hpp)
// Who else hears of one that failed, on that thread.
void tell_png_failures(void (*to)(const std::string& path));
size_t finish_png_writes(std::chrono::milliseconds limit);

// The graphics driver loaded on a thread of its own from here on, while the window is made (driver_ahead.hpp): after
// the decision about other programs' layers. The presenter waits for it.
void load_driver_ahead();

// After each second of a wait for the graphics card: says so after five, and after thirty stops the game with a
// message, as nothing can take back what a hung card still holds.
void card_waited(uint32_t seconds);

}  // namespace qilin::gfx
