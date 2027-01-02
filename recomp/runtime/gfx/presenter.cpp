// The present layer on Vulkan 1.3 (present.hpp): the window's surface and
// swapchain, and what the picture goes through on its way there (FSR 3 at the
// scene's end; SMAA, FSR 1, the scaling, the CRT look, the colours and the
// gamma ramp at the present). Derived from SimsponsRoadRage--QilinRecomp's
// recomp/runtime/gfx/renderer.cpp, whose functions stand here as they are
// wherever they do the same; its drawing side is the game's own renderer.
//
// The Vulkan library is loaded at run time through volk, so there's nothing
// to link against and a machine without Vulkan gets a message.
#include <algorithm>
#include <array>
#include <cmath>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <utility>
#include <string_view>
#include <type_traits>
#include <new>
#include <mutex>
#include <condition_variable>
#include <memory>
#include <optional>
#include <atomic>
#include <thread>
#include <span>
#include <unordered_map>
#if defined(__ANDROID__)
#include <jni.h>
#endif

#include "d3d9/d3d9_one_thread.hpp"
#include "device_lost.hpp"
#include "fsr/fsr_constants.hpp"
#include "fsr3/fsr3_inputs.hpp"
#include "fsr3/fsr3_upscale.hpp"
#include "fsr3/fsr3_fg.hpp"
#include "present.hpp"
#include "build_line.hpp"
#include "cache_seal.hpp"
#include "card_choice.hpp"
#include "device_rules.hpp"
#include "file_store.hpp"
#include "phone.hpp"
#include "overlay_layers.hpp"
#include "path.hpp"
#include "spirv.hpp"
#include "save_moment.hpp"
#include "show_watch.hpp"
#include "stop_notice.hpp"
#include "turned.hpp"
#include "volk.h"
#include "log.hpp"
#include <vulkan/vulkan_beta.h>  // VkPhysicalDevicePortabilitySubsetFeaturesKHR (MoltenVK)
#include "driver_ahead.hpp"

// Vulkan structures are zero-initialised by naming only their sType
// (VkFoo f{VK_STRUCTURE_TYPE_FOO}), which -Wextra would flag in GCC and Clang.
#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif

namespace qilin::gfx {
namespace fsr_spirv {
#include "fsr/fsr_spirv.inc"
}  // namespace fsr_spirv
namespace smaa_spirv {
#include "smaa/smaa_spirv.inc"
}  // namespace smaa_spirv
namespace runtime_spirv {
#include "runtime_spirv.inc"
}  // namespace runtime_spirv
namespace smaa_tables {
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-variable"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-variable"
#endif
#include "../../../third_party/smaa/AreaTex.h"
#include "../../../third_party/smaa/SearchTex.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
}  // namespace smaa_tables

namespace {

// Where red is in a 4-byte texel of an 8-bit colour format: byte 0 (RGBA
// order: R8G8B8A8 and the packed A8B8G8R8, whose low byte is red), byte 2
// (BGRA: B8G8R8A8), or -1 for a format of another size, which read() can't
// take as it is.
int red_byte(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_R8G8B8A8_SRGB:
        case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
        case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return 0;
        case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_SRGB: return 2;
        default: return -1;
    }
}

// A shader that writes an RGBA8 image, for one of RGBA16F: the same but for the format its image types name.
void write_half_floats(std::vector<uint32_t>& code) {
    constexpr uint32_t kTypeImage = 25, kRgba16f = 2, kRgba8 = 4, kHeader = 5, kFormat = 8;
    for (size_t at = kHeader; at < code.size();) {
        const uint32_t words = code[at] >> 16;
        if (!words) return;
        if ((code[at] & 0xFFFF) == kTypeImage && words > kFormat && code[at + kFormat] == kRgba8) code[at + kFormat] = kRgba16f;
        at += words;
    }
}

// How long an acquire waits for a window image before the frame goes unshown.
constexpr uint64_t kAcquireWaitNs = 250'000'000;
// How long a present waits for the last one to reach the display (last_shown).
constexpr uint64_t kShownWaitNs = 100'000'000;
constexpr uint64_t kCloseWaitNs = 100'000'000;  // (stay_close)
// And once one has timed out, until an image comes: waited for in full each

// A VkResult by its name (the log read in a bug report said only "-4"),
// with what the player can do about the common failures.
std::string vk_result_text(VkResult r) {
    const char* name = nullptr;
    const char* hint = nullptr;
    switch (r) {
        case VK_ERROR_OUT_OF_HOST_MEMORY: name = "VK_ERROR_OUT_OF_HOST_MEMORY"; hint = "the computer ran out of memory: close other programs"; break;
        case VK_ERROR_OUT_OF_DEVICE_MEMORY:
            name = "VK_ERROR_OUT_OF_DEVICE_MEMORY";
            // (Windows says this too when the computer's own memory is used up.)
            hint = "the graphics card or the computer ran out of memory: close other programs, or lower the render resolution in the settings menu";
            break;
        case VK_ERROR_INITIALIZATION_FAILED: name = "VK_ERROR_INITIALIZATION_FAILED"; hint = "update the graphics driver"; break;
        case VK_ERROR_DEVICE_LOST:
            name = "VK_ERROR_DEVICE_LOST";
            hint = "the graphics driver stopped or reset the GPU: update the driver; if it keeps happening, report it with this log";
            break;
        case VK_ERROR_MEMORY_MAP_FAILED: name = "VK_ERROR_MEMORY_MAP_FAILED"; break;
        case VK_ERROR_LAYER_NOT_PRESENT: name = "VK_ERROR_LAYER_NOT_PRESENT"; break;
        case VK_ERROR_EXTENSION_NOT_PRESENT: name = "VK_ERROR_EXTENSION_NOT_PRESENT"; hint = "update the graphics driver"; break;
        case VK_ERROR_FEATURE_NOT_PRESENT: name = "VK_ERROR_FEATURE_NOT_PRESENT"; hint = "update the graphics driver"; break;
        case VK_ERROR_INCOMPATIBLE_DRIVER:
            name = "VK_ERROR_INCOMPATIBLE_DRIVER";
            hint = "the graphics driver has no Vulkan 1.3: update it (on macOS, MoltenVK)";
            break;
        case VK_ERROR_TOO_MANY_OBJECTS: name = "VK_ERROR_TOO_MANY_OBJECTS"; break;
        case VK_ERROR_FORMAT_NOT_SUPPORTED: name = "VK_ERROR_FORMAT_NOT_SUPPORTED"; break;
        case VK_ERROR_FRAGMENTED_POOL: name = "VK_ERROR_FRAGMENTED_POOL"; break;
        case VK_ERROR_OUT_OF_POOL_MEMORY: name = "VK_ERROR_OUT_OF_POOL_MEMORY"; break;
        case VK_ERROR_SURFACE_LOST_KHR: name = "VK_ERROR_SURFACE_LOST_KHR"; break;
        case VK_ERROR_NATIVE_WINDOW_IN_USE_KHR: name = "VK_ERROR_NATIVE_WINDOW_IN_USE_KHR"; break;
        case VK_ERROR_OUT_OF_DATE_KHR: name = "VK_ERROR_OUT_OF_DATE_KHR"; break;
        case VK_ERROR_UNKNOWN: name = "VK_ERROR_UNKNOWN"; break;
        default: break;
    }
    std::string text = name ? std::string(name) + " (" + std::to_string(int(r)) + ")" : "VkResult " + std::to_string(int(r));
    if (hint) text += std::string("; ") + hint;
    return text;
}

}  // namespace
void stop_run(const std::string& text) {
    if (t_catches == Catches::AnyFailure) throw DeviceLost{text};
    std::fflush(stdout);
    qilin::say_build_line(stderr);
    qilin::log_error("qilin: %s\n", text.c_str());
    std::fflush(stderr);
    qilin::notify_stop(("The graphics driver failed: " + text).c_str());
    // At once, without exit's destructors: they wait on the render thread
    // and the GPU, which after a lost device never answer (the window hung).
    std::_Exit(3);
}

namespace {
void note_lost();       // the renderer last made is on a lost device (below the class)
bool on_lost_device();  // whether it is one, asked of the device (below the class)
std::string lost_reason();  // what the driver says of the loss, if it says anything (below the class)
// (Most calls have no way to say that the device is lost: vkAllocateMemory,
// vkMapMemory, vkCreate... fail on one with another word. So it is asked.)
[[noreturn]] void fatal(const char* what, VkResult r) {
    const bool lost = r == VK_ERROR_DEVICE_LOST || on_lost_device();
    const std::string text = std::string("Vulkan: ") + what + " failed: " + vk_result_text(r) +
                             (lost && r != VK_ERROR_DEVICE_LOST ? ", as the device is lost" : "") + (lost ? lost_reason() : "");
    // (Of a device that is well, too, in the middle of a run: no memory left for a picture, the screen in another
    // program's hands for long. Made again, the renderer starts with what there is then; it ended the game.)
    if (t_catches != Catches::None) {
        if (lost) note_lost();
        throw DeviceLost{text, false, !lost};
    }
    stop_run(text);
}
}  // namespace
namespace {
std::atomic<bool> g_surface_replaced{false};
}
void surface_replaced() { g_surface_replaced.store(true); }
}  // namespace qilin::gfx
#if defined(__ANDROID__)
// GameActivity's words (platform/phone.hpp). Its surfaceCreated, SDL's window on the new surface already, is the
// renderer's. (SDL's coming to the front doesn't say it for sure: a pause and its end between two looks at its events
// cancel each other out, and neither is told.)
extern "C" JNIEXPORT void JNICALL Java_io_github_qilin1066_pirates_GameActivity_nativeTell(JNIEnv*, jclass, jint what) {
    using qilin::platform::phone::Told;
    if (what == jint(Told::Surface)) qilin::gfx::surface_replaced();
    else if (what >= 0) qilin::platform::phone::tell(Told(what));
}
extern "C" JNIEXPORT jstring JNICALL Java_io_github_qilin1066_pirates_GameActivity_nativeName(JNIEnv* java, jclass) {
    return java->NewStringUTF(qilin::platform::phone::name().c_str());
}
extern "C" JNIEXPORT jstring JNICALL Java_io_github_qilin1066_pirates_GameActivity_nativeWords(JNIEnv* java, jclass) {
    return java->NewStringUTF(qilin::platform::phone::words().c_str());
}
#endif

namespace qilin::gfx {
void overlay_failed(int result) {
    if (t_catches == Catches::Loss && (result == VK_ERROR_DEVICE_LOST || on_lost_device())) fatal("a call of the settings menu's", VkResult(result));
}

// An instance done with. It stays until the next one is: NVIDIA's driver is
// unloaded with the last instance, also while a thread of its own is still
// busy with a device just ended, which can crash there.
static void let_go_of_instance(VkInstance instance) {
    static std::mutex lock;
    static VkInstance kept = VK_NULL_HANDLE;
    const std::lock_guard l(lock);
    if (const VkInstance before = std::exchange(kept, instance)) vkDestroyInstance(before, nullptr);
}

namespace {
// After the caller's own message: ends the run at once, for fatal's reasons
// (std::exit here, on the render thread, waited for that same thread).
[[noreturn]] void give_up() {
    if (t_catches != Catches::None) throw DeviceLost{"the graphics card can't show the game's picture", false, true};
    std::fflush(stdout);
    std::fflush(stderr);
    qilin::notify_stop("The graphics driver or the window failed, and the game can't go on drawing.");
    std::_Exit(3);
}
void check(VkResult r, const char* what) {
    if (r != VK_SUCCESS) fatal(what, r);
}
constexpr unsigned kWaitSaid = 5, kWaitGivenUp = 30;  // seconds

// A frame's work done, waited for a second at a time and counted (not by the
// clock: a PC asleep part way isn't the GPU's time). A driver that hung, or an
// overlay holding the GPU, left the game standing for good with nothing said.
void wait_fence(VkDevice device, VkFence fence) {
    for (unsigned waited = 0;; ++waited) {
        const VkResult r = vkWaitForFences(device, 1, &fence, VK_TRUE, 1'000'000'000);
        if (r == VK_SUCCESS) {
            if (waited >= kWaitSaid) qilin::log_error("qilin: Vulkan: the graphics card finished a frame after %u s\n", waited);
            return;
        }
        if (r != VK_TIMEOUT) fatal("vkWaitForFences", r);
        card_waited(waited + 1);
    }
}
// The answers a smaller picture or one feature fewer can follow. (Too many
// objects: the most allocations or samplers the driver keeps.) On a lost
// device it is no shortage: nothing is given up for it, `fatal` says it.
bool no_memory(VkResult r) {
    return (r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY || r == VK_ERROR_TOO_MANY_OBJECTS) && !on_lost_device();
}

struct Target {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkImageView depth_view = VK_NULL_HANDLE, stencil_view = VK_NULL_HANDLE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageAspectFlags aspect = 0;
    uint32_t width = 0, height = 0;    // the image's, in pixels
    uint32_t sx = 1, sy = 1;           // raster scale: the game's size is width / sx by height / sy
    uint32_t samples_x = 1;            // the extra horizontal factor in sx for packed sample storage
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageUsageFlags usage = 0;
};

// The pipeline stages and accesses that go with an image layout, for barriers.
void layout_use(VkImageLayout layout, VkPipelineStageFlags2& stage, VkAccessFlags2& access) {
    switch (layout) {
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
            stage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
            access = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
            stage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
            access = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
            stage = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
            access = VK_ACCESS_2_TRANSFER_READ_BIT;
            break;
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            stage = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
            access = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:  // sampled by draws, or by FSR's passes
            stage = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            access = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
            break;
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:  // a depth image sampled (FSR 3's passes)
            stage = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            access = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
            break;
        case VK_IMAGE_LAYOUT_GENERAL:  // written by FSR's passes, read and written by FSR 3's
            stage = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            access = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
            break;
        default:  // undefined: nothing to wait for
            stage = VK_PIPELINE_STAGE_2_NONE;
            access = VK_ACCESS_2_NONE;
            break;
    }
}

VKAPI_ATTR VkBool32 VKAPI_CALL on_debug_message(VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT,
                                                const VkDebugUtilsMessengerCallbackDataEXT* data, void* user) {
    if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) ++*static_cast<uint32_t*>(user);
    qilin::log_error("qilin: Vulkan validation: %s\n", data && data->pMessage ? data->pMessage : "(no message)");
    return VK_FALSE;
}

bool has(const std::vector<VkExtensionProperties>& list, const char* name) {
    return std::ranges::any_of(list, [&](const VkExtensionProperties& e) { return std::strcmp(e.extensionName, name) == 0; });
}

constexpr uint32_t kSlots = 6;  // submissions in flight at most (VulkanPresenter::slot_count_)

// And once one has timed out, until an image comes: waited for in full each
// time, a covered window's game ran at four frames a second.
constexpr uint64_t kStarvedWaitNs = 2'000'000;

struct TextureData {  // what the present passes read beside the frame: the gamma ramp, SMAA's tables
    uint32_t width = 0, height = 0;
    std::vector<uint8_t> rgba;
};

enum class Filter : uint8_t { Nearest, Linear };
enum class Address : uint8_t { Wrap, Mirror, Clamp, Border };
struct SamplerDesc {
    Filter mag = Filter::Linear, min = Filter::Linear;
    Address u = Address::Wrap, v = Address::Wrap;
    uint32_t anisotropy = 0;  // (never anisotropic)
    bool operator==(const SamplerDesc&) const = default;
};

template <class Handle>
Handle handle(uint64_t value) {  // (a pointer where pointers have 64 bits, else a number)
    if constexpr (std::is_pointer_v<Handle>) return reinterpret_cast<Handle>(static_cast<uintptr_t>(value));
    else return Handle(value);
}
template <class Handle>
uint64_t number(Handle value) {
    if constexpr (std::is_pointer_v<Handle>) return uint64_t(reinterpret_cast<uintptr_t>(value));
    else return uint64_t(value);
}

// An image format's aspects.
VkImageAspectFlags aspects_of(VkFormat f) {
    switch (f) {
        case VK_FORMAT_D16_UNORM:
        case VK_FORMAT_X8_D24_UNORM_PACK32:
        case VK_FORMAT_D32_SFLOAT: return VK_IMAGE_ASPECT_DEPTH_BIT;
        case VK_FORMAT_D16_UNORM_S8_UINT:
        case VK_FORMAT_D24_UNORM_S8_UINT:
        case VK_FORMAT_D32_SFLOAT_S8_UINT: return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        default: return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}

// What the frame's size and scale are in the code the sisters share.
struct FrameConfig : Config {
    uint32_t width = 640, height = 480;  // the game's size
    uint32_t scale_x = 1, scale_y = 1;
};

// The presenter on one device. What Presenter adds, a lost device outlived,
// is LastingPresenter's (at the end).
class VulkanPresenter final {
public:
    ~VulkanPresenter() { destroy(); }
    bool init(const Config& config, std::string* error);

    Device device() const {
        Device d;
        d.get_instance_proc_addr = reinterpret_cast<void*>(vkGetInstanceProcAddr);
        d.instance = instance_, d.physical_device = gpu_, d.device = device_;
        d.queue_family = queue_family_, d.queue = queue_;
        d.pipeline_cache = number(pipeline_cache_);
        return d;
    }
    const std::string& device_name() const { return device_name_; }
    const std::vector<std::string>& cards() const { return cards_; }
    const std::string& card_refused() const { return card_refused_; }
    bool on_processor() const { return software_; }
    bool hdr_only() const { return swapchain_ && swap_space_ != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR; }
    std::string lost_reason() const;
    bool device_lost() const { return ask_fence_ && vkGetFenceStatus(device_, ask_fence_) == VK_ERROR_DEVICE_LOST; }  // (from any thread)
    void present(const Frame& frame, bool shown);
    void present_again();
    bool acquire_early();
    void stay_close();
    uint64_t frames_presented() const { return frames_; }
    double card_ms() const { return card_ms_; }
    const GpuWork& work() const { return work_; }
    void let_go() {
        if (!again_) return;
        frame_ = {}, again_ = nullptr;
    }
    uint64_t card_memory() const;
    void finish() {
        submit();
        wait_idle();
    }
    void park(bool parked) {
        if (!parked) {
            swap_stale_ = true;  // the layer may have changed while away
            return;
        }
        submit();
        drop_early_image();
        vkDeviceWaitIdle(device_);
    }
    void set_picture(const Picture& p) {
        if (p.vsync != picture_.vsync || p.low_latency != picture_.low_latency || p.fine_colours != picture_.fine_colours) swap_stale_ = true;  // a new swapchain
        const bool levels = p.brightness != picture_.brightness || p.contrast != picture_.contrast || p.gamma != picture_.gamma;
        if ((p.smaa && !picture_.smaa) || (p.fsr && !picture_.fsr) || (p.fsr3 && !picture_.fsr3) || (p.fsr3_fg && !picture_.fsr3_fg) ||
            p.fsr3_ratio > picture_.fsr3_ratio)
            try_again();
        picture_ = p;
        if (levels && gamma_set_) make_ramp(gamma_);
    }
    const Picture& picture() const { return picture_; }
    Presenter::Shown shown(uint32_t width, uint32_t height) const {
        Presenter::Shown s;
        uint64_t w = 0, h = 0;
        fit(width, height, &s.x, &s.y, &w, &h);
        s.width = uint32_t(w), s.height = uint32_t(h);
        return s;
    }
    uint32_t max_anisotropy() const { return max_anisotropy_; }
    bool overlay(Overlay& out) const {
        if (!surface_ || !swapchain_ || !present_pass_) return false;
        out.instance = instance_;
        out.physical_device = gpu_;
        out.device = device_;
        out.queue_family = queue_family_;
        out.queue = queue_;
        out.pipeline_cache = pipeline_cache_;
        out.format = uint32_t(swap_format_);
        // ImGui keeps a set of vertex buffers for each of these, and frees one
        // that is too small as it comes round again: with two images (low
        // latency) and three frames on their way, a list opened in the menu
        // freed the buffers of a frame the GPU was still to draw, and the
        // device was lost.
        out.images = std::max(uint32_t(swap_images_.size()), kSlots + 1);
        out.min_images = std::max<uint32_t>(2, out.images - 1);
        return true;
    }
    uint32_t window_format() const { return window_format_; }
    int window_turns() const { return overlay_turns_; }
    void set_overlay(std::function<void(void*)> draw) { overlay_ = std::move(draw); }
    Image read_frame(bool as_rendered) { return frame_ready() ? read(frame_, as_rendered) : Image{}; }
    Image read_presented(uint32_t width, uint32_t height, bool with_overlay, int turns);
    bool ask_presented(uint32_t width, uint32_t height, double at);
    Presenter::Followed take_presented();
    void set_gamma_ramp(const uint8_t ramp[3][256]);
    void pipelines_made(uint32_t count) {
        if (count) unsaved_pipelines_ += count, last_pipeline_ = std::chrono::steady_clock::now();
    }
    uint32_t validation_errors() const { return validation_errors_; }
    double take_wait_ms() { return std::exchange(costs_, {}).card_wait_ms; }
    uint32_t picture_images() const {
        uint32_t n = 0;
        for (const Target* t : {&fsr_images_[0], &fsr_images_[1], &smaa_images_[0], &smaa_images_[1], &smaa_images_[2], &fg_hudless_, &fg_with_hud_, &fg_out_})
            n += t->image != VK_NULL_HANDLE;
        return n + (fsr3_.motion_image() != VK_NULL_HANDLE) + (fsr3_.output_image() != VK_NULL_HANDLE);
    }
    uint32_t scale_x() const { return config_.scale_x; }
    uint32_t scale_y() const { return config_.scale_y; }
    const Presenter::Refusals& refusals() const { return refusals_; }
    void refuse_scale(uint32_t x, uint32_t y, Presenter::Refusals::Why why) { refusals_.scale_x = x, refusals_.scale_y = y, refusals_.scale = why; }
    Presenter::Scene scene() const {
        Presenter::Scene s;
        s.active = scene_.active && !scene_.ended;
        if (s.active) s.width = scene_.width, s.height = scene_.height, s.jitter_x = scene_.jitter_x, s.jitter_y = scene_.jitter_y, s.lod_bias = scene_.lod_bias;
        return s;
    }
    void end_scene(const Frame& frame, const Presenter::SceneEnd& s);
    void save_caches() {
        stop_saver();
        save_pipeline_cache();
    }

private:
    using SceneEnd = Presenter::SceneEnd;
    using Refusals = Presenter::Refusals;
    Picture picture_;
    uint32_t max_anisotropy_ = 1;
    std::function<void(void*)> overlay_;
    int overlay_turns_ = 0;  // while it is called
    std::atomic<uint32_t> window_format_{0};  // swap_format_, for other threads

    bool create_instance(std::string* error);
    bool pick_device(std::span<const VkPhysicalDevice> refused, std::string* error);
    VkResult create_device();
    Refusals refusals_;
    // A feature the device can't make its images or passes for: off until the
    // game ends, or try_again, said once. Returns false.
    bool turn_off(Refusals::Why& which, const char* name, VkResult why);
    // What there was no memory for may have it now: a smaller picture, or the player turned it on again.
    void try_again();
    uint64_t refused_texels_ = 0;  // the picture's, as the last of them was refused for memory
    Target create_image(VkFormat format, VkImageUsageFlags usage, VkImageAspectFlags aspect, uint32_t width, uint32_t height,
                        bool allow_allocation_failure = false);
    // The present pass's pipelines, one for each thing a picture was shown as lately, the last used first: a screenshot
    // of another size, a picture between two others and the one after it each found the other's in its place.
    struct PresentPipeline {
        VkFormat format = VK_FORMAT_UNDEFINED;
        uint32_t size[3] = {0, 0, 0};  // the frame image's size and the frame's lines
        uint32_t variant = 0;          // what the fragment shader was made for (present_fs's)
        VkPipeline pipeline = VK_NULL_HANDLE;
    };
    std::vector<PresentPipeline> present_pipelines_;
    static constexpr size_t kPresentPipelines = 12;
    // FSR 1 (fsr/): EASU scales the frame to the size it's shown at, RCAS
    // sharpens that, both compute passes into images of that size, which
    // the present pass then samples one to one.
    VkDescriptorSetLayout fsr_set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout fsr_layout_ = VK_NULL_HANDLE;
    VkPipeline fsr_pipelines_[2] = {};  // EASU, RCAS
    bool fsr_fine_ = false;             // ... for images of 16 bits a colour
    Target fsr_images_[2];              // their outputs
    VkResult fsr_objects(uint32_t width, uint32_t height);  // made, at this size, before the frame's commands
    bool fsr_ready(uint32_t width, uint32_t height);        // the same; false: the frame is shown without FSR 1
    Target& run_fsr(Target& frame, bool sharpen_alone = false);
    // SMAA 1x (smaa/): edge detection, blending weights and neighbourhood
    // blending, three full-screen passes over the frame at its own size,
    // before FSR and the present pass.
    VkDescriptorSetLayout smaa_set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout smaa_layout_ = VK_NULL_HANDLE;
    VkPipeline smaa_pipelines_[3] = {};
    Target smaa_images_[3];  // the edges, the blending weights, the result
    uint32_t smaa_area_ = 0, smaa_search_ = 0;  // SMAA's lookup textures
    VkResult smaa_objects(const Target& frame);
    bool smaa_ready(const Target& frame);
    Target& run_smaa(Target& frame);
    // FSR 3 (fsr3/): in a frame after one whose scene the game's side ended
    // (end_scene), the game's renderer draws its scene offset by AMD's
    // jitter, a fraction of a pixel, and, upscaling, into the top left of its
    // image at the render size (the image's over the picture's fsr3_ratio).
    // At its end FSR 3 makes the whole frame from it into that image, and
    // what's drawn after (the HUD) is drawn as it is.
    fsr3::Inputs fsr3_;  // the motion vectors and the output (fsr3_upscale.hpp: the upscaler)
    int fsr3_ready_ = -1;                  // made (1), not to be had on this device (0), not tried yet (-1)
    bool storage_without_format_ = false;  // the device was made with format-less storage images (FSR 3)
    struct SceneState {
        bool active = false;  // this frame's scene is to be drawn for FSR 3
        bool ended = false;   // finish_scene ran this frame: draws are as they are
        bool asked = false;   // the game's side ended a scene this frame
        bool reset = true;    // the next run starts its history afresh
        uint32_t width = 0, height = 0;  // the render size, in the image's top left
        float scale_x = 1, scale_y = 1;  // the render size over the image's
        float jitter_x = 0, jitter_y = 0;  // this frame's, render pixels
        float lod_bias = 0;                // added to its mipmapped textures' (size_scene)
        uint32_t index = 0;  // into the jitter sequence
        std::chrono::steady_clock::time_point last{};
    } scene_;
    // FSR 3's frame generation (Picture::fsr3_fg): after a frame FSR 3
    // upscaled, the frame halfway between it and the one before, made from
    // both (the scene's copy before the HUD, the whole frame with it), its
    // depth and motion, and shown before it.
    int fg_ready_ = -1;  // as fsr3_ready_
    bool fg_due_ = false;  // this frame's scene was upscaled (and copied): a frame can be made before it
    uint64_t fg_frame_ = 0;
    uint64_t fg_made_ = 0;  // frames made and shown
    Target fg_hudless_{}, fg_with_hud_{}, fg_out_{};  // RGBA8, the frame's size
    bool fg_gap_ = true;  // pictures were shown that it doesn't know
    Fsr3UpscaleInput fg_last_{};  // what the scene was upscaled with
    void make_frame_between();  // at the present, before the frame is shown
    Target* scene_depth() { return &scene_depth_; }
    void start_scene();                       // at a present, for the next frame
    void size_scene();                        // its render size, at the frame's
    bool prepare_scene();                     // FSR 3's images at that size, before anything is drawn small for it
    void drop_unused_images();                // at a present: those of the options turned off
    void finish_scene(const SceneEnd* s);     // FSR 3 over the scene (no camera, nothing known: s null)

    // The frame last presented, this side's own (frame_), and the game
    // renderer's images while they are worked on, given back in the layouts
    // they came in (give_back).
    Target frame_, scene_color_, scene_depth_;
    // Frame::again: then frame_ is the renderer's image itself, kept by this.
    std::function<bool()> again_;
    bool frame_ready() { return frame_.image && (!again_ || again_()); }  // to be shown or read again
    GpuWork work_;
    void count_pass(const Target& t) { count_pass(t.width, t.height, 4); }
    void count_pass(uint32_t width, uint32_t height, uint32_t texel_bytes) {
        ++work_.passes, ++work_.full_screen, work_.stored += uint64_t(width) * height * texel_bytes;
    }
    void count_copy(const Target& t) { ++work_.copies, work_.copied += uint64_t(t.width) * t.height * 4; }
    VkImageView scene_motion_ = VK_NULL_HANDLE, scene_cover_ = VK_NULL_HANDLE;  // Frame's
    bool take(const Frame& frame, std::string* why);
    void give_back();
    bool holding_ = false;  // give_back waits: a submission in the middle of the work on them
    void copy_frame(const Frame& frame);
    void spread_scene();
    std::string told_;  // what was last said of a frame that can't be taken

    uint32_t memory_type(uint32_t allowed, VkMemoryPropertyFlags wanted) const;
    void destroy();
    void destroy_target(const Target& t);
    void queue_submit(const VkSubmitInfo2& info, VkFence fence);

    void record();                                   // makes sure the command buffer is recording
    void transition(Target& t, VkImageLayout to);
    // Ends the command buffer and submits it, moving to the next slot (which
    // waits for that slot's last submission); the submission can wait for a
    // semaphore before its transfers and signal one when done.
    void submit(VkSemaphore wait = VK_NULL_HANDLE, VkSemaphore signal = VK_NULL_HANDLE);
    void show(Target& frame);                        // to the window: scaled into the swapchain, then presented
    bool make_swapchain(uint32_t width, uint32_t height);
    bool recreate_surface();                         // after VK_ERROR_SURFACE_LOST_KHR
    void presented(VkResult shown);                  // what vkQueuePresentKHR's answer asks for
    void queue_present(uint32_t index);              // the window's image `index`, drawn, to the display
    // With vsync and low latency on a swapchain of more than two images (the
    // least many Linux and Android drivers give): waits until the last frame
    // presented is on the display, as acquiring from two images does, so no
    // more than one finished frame ever waits for it. False: not yet. From
    // GBTGhoulies.
    bool last_shown(uint64_t timeout_ns);
    uint64_t present_id_ = 0;        // the last one given to a present of this swapchain
    uint32_t present_misses_ = 0;    // waits in a row that ran out
    bool present_wait_ext_ = false;  // the device has present ids and waits for them
    bool present_paced_ = false;     // this swapchain is waited on so
    bool present_ids_ = false;       // its presents carry ids: it can be (a window not shown stops the waiting for a while)
    bool fg_pair_ = false;           // the frame shown last (or now) has one made before it: two presents
    void not_shown(const std::string& why);          // a frame that didn't get as far as the window
    void suboptimal();                               // the swapchain still works but no longer matches the surface
    VkDeviceSize ring_alloc(VkDeviceSize bytes, VkDeviceSize align, const void* data);  // into this submission's ring
    VkSampler sampler(const SamplerDesc& d);
    Image read(Target& t, bool full = false);

    FrameConfig config_;
    std::string device_name_;
    uint32_t validation_errors_ = 0;

    VkInstance instance_ = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT messenger_ = VK_NULL_HANDLE;
    VkPhysicalDevice gpu_ = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memory_{};
    bool portability_subset_ = false;
    uint32_t queue_family_ = 0;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_ = VK_NULL_HANDLE;
    VkFence fence_ = VK_NULL_HANDLE;

    // The window, when there is one.
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
    VkFormat swap_format_ = VK_FORMAT_UNDEFINED;
    VkExtent2D swap_extent_{};           // as the picture is seen; its images are turned by
    int swap_turns_ = 0;                 // so many quarters (turned.hpp)
    bool turns_refused_ = false;
    // The window's size in pixels the swapchain was made for: what each frame
    // compares with. The surface may give an extent of its own (a window
    // past maxImageExtent, a compositor's clamp, points against pixels on a
    // HiDPI display), and comparing with that made the swapchain again,
    // with a wait for the device, every frame.
    VkExtent2D swap_asked_{};
    std::vector<VkImage> swap_images_;
    std::vector<VkImageView> swap_views_;  // when the window's images can be drawn into (present_pass_)
    bool present_pass_ = false;
    // The window image acquire_early took, with the semaphore its acquire
    // signals (the next present uses both; none: -1).
    int64_t early_index_ = -1;
    VkSemaphore early_signal_ = VK_NULL_HANDLE;
    VkSemaphore present_wait_ = VK_NULL_HANDLE;  // what the present's submission waits on
    std::vector<VkSemaphore> rendered_;  // one for each swapchain image, which its presentation waits for
    bool swap_stale_ = false;            // out of date or suboptimal: made again before the next frame
    // A lost surface (a display driver restarted, the window moved to a
    // display another adapter drives) is made again from the window before
    // the next frame, five times in a row at most. A swapchain that stays
    // suboptimal is made again three times, then used as it is: each remake
    // waits for the device to idle, a stall every frame on a compositor
    // that always says so.
    bool surface_lost_ = false;
    bool device_fault_ = false;          // the driver can say why a device was lost (VK_EXT_device_fault)
    uint32_t surface_losses_ = 0;        // in a row
    // When the surface was last made, and when the losses in a row began: a
    // display switched off, a driver restarting or a remote session taking
    // over needs seconds, which five losses in a row didn't give it.
    std::chrono::steady_clock::time_point surface_made_{}, losing_since_{};
    bool acquire_starved_ = false;       // the last acquire timed out
    ShowWatch show_watch_;               // for the log: why nothing comes to the window, if nothing does
    std::string swap_why_ = "none";      // the display's last answer other than success
    std::optional<std::chrono::steady_clock::time_point> submit_refused_;  // when queue_submit last said so
    FailingFor swapchain_refused_;       // for how long the driver has made none (device_rules.hpp)
    FailingFor surface_gone_;            // for how long the window has had none to give (recreate_surface)
    VkColorSpaceKHR swap_space_ = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    // Memory for `req` of a type with `wanted`; out of it, of any other type that will do.
    VkResult allocate(const VkMemoryRequirements& req, VkMemoryPropertyFlags wanted, VkDeviceMemory* memory);
    uint32_t suboptimal_remakes_ = 0;    // in a row
    bool acquired_suboptimal_ = false;   // the image to present came with VK_SUBOPTIMAL_KHR

    VkBuffer readback_ = VK_NULL_HANDLE;
    VkDeviceMemory readback_memory_ = VK_NULL_HANDLE;
    VkDeviceSize readback_size_ = 0;
    bool make_readback(VkDeviceSize bytes);
    bool make_host_buffer(VkDeviceSize bytes, VkBuffer* buffer, VkDeviceMemory* memory);
    uint64_t readback_frame_ = 0;                     // the frame last read back in
    static constexpr uint64_t kReadbackFrames = 600;  // kept that long after it
    void drop_readback();
    // A film's pictures on their way from the card (ask_presented): each has its image and the buffer it is copied into.
    struct Following {
        Target image;
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        uint64_t serial = 0;  // of the submission that makes it
        double at = 0;
        bool asked = false;
    };
    std::array<Following, 3> following_;
    size_t follow_next_ = 0, follow_first_ = 0;  // the next to be asked for; the oldest not taken
    uint64_t follow_frame_ = 0;                  // the frame one was last asked for in
    bool follows() const { return following_[0].image.image || following_[1].image.image || following_[2].image.image; }
    void drop_following(Following& f);
    static void to_rgba(const std::vector<uint8_t>& from, VkFormat format, Image& to);

    bool recording_ = false;
    // Vulkan's pipeline cache, loaded from config_.pipeline_cache and saved
    // there a few seconds after the last new pipeline (and at the end).
    VkPipelineCache pipeline_cache_ = VK_NULL_HANDLE;
    // The device's maxImageDimension2D (Vulkan promises 4096).
    uint32_t max_image_2d_ = 4096;
    uint32_t unsaved_pipelines_ = 0;
    std::chrono::steady_clock::time_point last_pipeline_{};
    std::optional<std::chrono::steady_clock::time_point> unsaved_since_;  // the oldest of them
    void save_when_due(bool resting);
    std::atomic<size_t> cache_written_{0};  // a hash of the bytes the cache file holds (0: unknown)
    std::string cache_file_;                // config_.pipeline_cache, or this card's own beside it (load_pipeline_cache)
    std::string card_refused_;              // why config_.card doesn't draw (card_refused())
    bool software_ = false;                 // the processor draws
    VkFence ask_fence_ = VK_NULL_HANDLE;    // never submitted: only asked for its status (device_lost)
    bool given_up_ = false;                 // in destroy(), over a lost device: nothing is waited for or saved
    std::vector<std::string> cards_;        // those that can draw (cards())
    void load_pipeline_cache();
    void save_pipeline_cache();  // now, on this thread (at the end)
    bool write_pipeline_cache();
    // The saves while the game runs, on a thread of their own: the cache's
    // data written through a synced temporary took 5.7% of the game thread
    // in a race on a cold data folder, a hitch in the frame each came in.
    // (A pipeline cache is safe to read while pipelines are made with it.)
    struct CacheSaver {
        std::thread worker;
        std::mutex lock;
        std::condition_variable wake;
        bool stop = false, wanted = false;
        std::atomic<bool> failed{false};  // the last save didn't happen: the next present asks again
    } saver_;
    void start_saver();
    void stop_saver();

    uint64_t frames_ = 0;
    struct Costs {
        double card_wait_ms = 0;
    } costs_;
    struct CardWait {  // for as long as it lives, a wait for the GPU or the display
        explicit CardWait(Costs& c) : costs(c) {}
        CardWait(const CardWait&) = delete;
        CardWait& operator=(const CardWait&) = delete;
        ~CardWait() { costs.card_wait_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count(); }
        Costs& costs;
        std::chrono::steady_clock::time_point from = std::chrono::steady_clock::now();
    };
    std::vector<std::pair<SamplerDesc, VkSampler>> samplers_;
    std::unordered_map<uint32_t, Target> textures_;
    uint32_t next_texture_ = 1;
    uint32_t add_texture(const TextureData& t);  // 0: no memory for it
    void destroy_texture(uint32_t id);
    std::vector<Target> dead_targets_;                          // freed once the GPU is done with them
    std::vector<std::pair<VkBuffer, VkDeviceMemory>> staging_;  // likewise

    // Submissions in flight: the CPU records the next while the GPU runs
    // the last. Each slot has its own command buffer, fence, descriptor
    // pool and ring, and keeps what its submission used until its fence says
    // the GPU is done; cmd_, fence_, descriptor_pool_ and ring_* are the
    // current slot's. Three, or twice that with FSR 3, whose frames are two
    // submissions each (the scene, and the present).
    uint32_t slot_count_ = 3;
    struct Slot {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        VkDescriptorPool pool = VK_NULL_HANDLE;  // the passes' sets, this submission
        VkBuffer ring = VK_NULL_HANDLE;
        VkDeviceMemory ring_memory = VK_NULL_HANDLE;
        uint8_t* ring_mapped = nullptr;
        std::vector<Target> dead_targets;
        std::vector<std::pair<VkBuffer, VkDeviceMemory>> staging;
        bool pending = false;
        uint64_t serial = 0;  // of its submission
        // Acquire semaphores this submission waits on: free again once it's done.
        std::vector<VkSemaphore> acquire_waited;
        bool timed = false;  // its two timestamps are written
    };
    Slot slots_[kSlots];
    // Two timestamps a slot: where its work starts and where it is done.
    VkQueryPool clock_ = VK_NULL_HANDLE;
    double clock_ms_ = 0;  // one tick, 0 without a clock
    uint64_t clock_mask_ = 0;
    double card_ms_ = 0;
    void make_clock();
    VkDescriptorPool descriptor_pool_ = VK_NULL_HANDLE;
    VkBuffer ring_ = VK_NULL_HANDLE;
    uint8_t* ring_mapped_ = nullptr;
    static constexpr VkDeviceSize kRingBytes = 16 << 10;  // the present pass's triangle, a few times over
    VkDeviceSize ring_used_ = 0;
    // Semaphores for vkAcquireNextImageKHR, each used again only when the
    // submission that waited on it has finished. (Before, an acquire used the
    // recording slot's own, and an image taken early with one slot's and
    // presented from the other, after a flush in between, left that
    // semaphore's wait still queued when its slot acquired again: Vulkan's
    // VUID-vkAcquireNextImageKHR-semaphore-01779.)
    std::vector<VkSemaphore> acquire_free_;
    VkSemaphore take_acquire_semaphore();
    uint32_t slot_ = 0;
    uint64_t submissions_ = 0, shown_submissions_ = 0;  // so far, and as the picture before this one was done
    void use_slot(uint32_t i);
    void retire(uint32_t i);  // waits for the slot's submission and frees what it used
    void wait_idle();         // every submission done (before reading results back)

    // Presenting: the frame through the gamma ramp into the window's image,
    // a pass of its own (two samplers: the frame, the ramp as a 256×1 texture).
    VkDescriptorSetLayout present_set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout present_layout_ = VK_NULL_HANDLE;
    VkShaderModule present_vertex_ = VK_NULL_HANDLE;
    bool ramped_ = false;  // a gamma ramp, or the picture's settings, has changed a level
    uint32_t gamma_texture_ = 0;
    bool managed() const { return picture_.screen != Picture{}.screen; }
    bool recoloured() const { return picture_.saturation != 1.0f || picture_.colour_aid != Picture::ColourAid::Off || picture_.warmth != 0.0f || picture_.sepia > 0.0f; }
    bool make_ramp(const uint8_t ramp[3][256]);  // gamma_texture_: the game's ramp, then the picture's brightness, contrast and gamma
    uint8_t gamma_[3][256] = {};
    bool gamma_set_ = false;
    // Where the frame goes in a window of sw × sh: its shape kept (bars at
    // the sides or above and below) as the picture's scaling says.
    void fit(uint64_t sw, uint64_t sh, int32_t* dx, int32_t* dy, uint64_t* dw, uint64_t* dh) const;
    void present_through_pass(Target& frame, uint32_t index, int32_t dx, int32_t dy, uint64_t dw, uint64_t dh);
    // The present pass's commands: the frame (through SMAA and FSR as the
    // picture says) into `view` at (dx, dy, dw × dh), black around it, the
    // menu over it; the image from nothing to `final_layout`.
    void record_present(Target& frame, VkImage image, VkImageView view, VkFormat format, VkExtent2D extent, int32_t dx, int32_t dy, uint64_t dw,
                        uint64_t dh, VkImageLayout final_layout, bool with_overlay, int turns = 0);
    void drop_early_image();
    VkPipeline present_pipeline(VkFormat format, bool smooth, bool crt, uint32_t taps_x = 1, uint32_t taps_y = 1, bool sideways = false);
    VkBuffer staging_buffer(const void* data, VkDeviceSize bytes);
};

// The renderer whose pipeline cache is saved when the process exits without
// destroying it. The player's ways out destroy it first (host::shutdown_d3d:
// destroy() saves the cache and takes it off here, so this has nothing left
// to do and nothing is saved twice); this covers a std::exit that doesn't
// go through them.
std::atomic<VulkanPresenter*> g_save_at_exit{nullptr};
void save_at_exit() {
    if (VulkanPresenter* r = g_save_at_exit.exchange(nullptr)) r->save_caches();
}
// The renderer last made; and the one whose device was lost, and that was
// let go for it: its driver's cache isn't saved.
std::atomic<const VulkanPresenter*> g_running{nullptr}, g_lost{nullptr};
void note_lost() { g_lost = g_running.load(); }
bool on_lost_device() {
    const VulkanPresenter* now = g_running.load();
    return now && now->device_lost();
}
std::string lost_reason() {
    const VulkanPresenter* now = g_running.load();
    return now ? now->lost_reason() : std::string();
}
// QILIN_LOSE_SURFACES=N (the tests): the window gets a new surface once a picture was shown, and N are lost at once.
int& surfaces_to_lose() {
    static int left = [] {
        const char* const e = std::getenv("QILIN_LOSE_SURFACES");
        return e ? std::atoi(e) : 0;
    }();
    return left;
}
// QILIN_SURFACE_ELSEWHERE=1 (the tests): after a picture was shown the window's new surface is on another device's screen, once.
bool& surface_elsewhere() {
    static bool left = [] {
        const char* const e = std::getenv("QILIN_SURFACE_ELSEWHERE");
        return e && *e == '1';
    }();
    return left;
}
// QILIN_LOSE_DEVICE=N[,N...]: a lost device pretended at the game's Nth present
// (its Swap), counted over the whole run. The open menu's pictures aren't
// (present_again).
bool pretend_loss() {
    static const std::vector<uint64_t> at = [] {
        std::vector<uint64_t> frames;
        const char* e = std::getenv("QILIN_LOSE_DEVICE");
        while (e && *e) {
            char* end = nullptr;
            const uint64_t n = std::strtoull(e, &end, 10);
            if (end == e) break;
            frames.push_back(n);
            e = *end == ',' ? end + 1 : end;
        }
        return frames;
    }();
    static uint64_t presented = 0;  // (by whichever thread draws: one)
    return !at.empty() && std::ranges::find(at, ++presented) != at.end();
}

bool VulkanPresenter::create_instance(std::string* error) {
    driver_ahead::wait();
    const VkResult loaded = config_.surface.loader
                                ? (volkInitializeCustom(reinterpret_cast<PFN_vkGetInstanceProcAddr>(config_.surface.loader)), VK_SUCCESS)
                                : volkInitialize();
    if (loaded != VK_SUCCESS) {
        *error = "no Vulkan library found: install a graphics driver with Vulkan 1.3 (on macOS, MoltenVK)";
        return false;
    }
    if (volkGetInstanceVersion() < VK_API_VERSION_1_3) {
        *error = "the Vulkan library is older than Vulkan 1.3: update the graphics driver";
        return false;
    }
    uint32_t n = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> available(n);
    vkEnumerateInstanceExtensionProperties(nullptr, &n, available.data());
    available.resize(n);
    vkEnumerateInstanceLayerProperties(&n, nullptr);
    std::vector<VkLayerProperties> layers(n);
    vkEnumerateInstanceLayerProperties(&n, layers.data());
    layers.resize(n);
    // Another program's layer comes into the game unasked, and one that
    // misbehaves can keep its window black: a report's log names them.
    static std::atomic<bool> layers_said{false};
    if (std::string overlays; !layers_said.exchange(true)) {
        for (const VkLayerProperties& l : layers)
            if (overlay_layer(l.layerName)) overlays += (overlays.empty() ? "" : ", ") + std::string(l.layerName);
        if (!overlays.empty()) qilin::log_error("qilin: Vulkan: other programs' overlays or recorders here: %s\n", overlays.c_str());
    }

    std::vector<const char*> extensions, enabled_layers;
    VkInstanceCreateFlags flags = 0;
    // MoltenVK is a "portability" implementation, which the loader hides unless asked.
    if (has(available, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
        extensions.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
        flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }
    const char* env = std::getenv("QILIN_VK_VALIDATION");
    bool validate = config_.validation || (env && *env && *env != '0');
    static constexpr char kValidation[] = "VK_LAYER_KHRONOS_validation";
    validate = validate && has(available, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) &&
               std::ranges::any_of(layers, [](const VkLayerProperties& l) { return std::strcmp(l.layerName, kValidation) == 0; });
    if (!validate && env && *env && *env != '0') qilin::log_error("qilin: Vulkan: no validation layer here (VK_LAYER_PATH names its folder)\n");
    if (validate) {
        enabled_layers.push_back(kValidation);
        extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    }
    for (const char* e : config_.surface.instance_extensions) {
        if (!has(available, e)) {
            *error = std::string("the Vulkan library has no ") + e + ", which the window needs";
            return false;
        }
        if (std::ranges::none_of(extensions, [&](const char* x) { return std::strcmp(x, e) == 0; })) extensions.push_back(e);
    }

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "qilin";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    info.flags = flags;
    info.pApplicationInfo = &app;
    info.enabledLayerCount = uint32_t(enabled_layers.size());
    info.ppEnabledLayerNames = enabled_layers.data();
    info.enabledExtensionCount = uint32_t(extensions.size());
    info.ppEnabledExtensionNames = extensions.data();
    if (const VkResult r = vkCreateInstance(&info, nullptr, &instance_); r != VK_SUCCESS) {
        *error = "can't create a Vulkan instance: " + vk_result_text(r);
        return false;
    }
    volkLoadInstance(instance_);
    if (validate) {
        VkDebugUtilsMessengerCreateInfoEXT m{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
        m.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        m.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                        VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        m.pfnUserCallback = on_debug_message;
        m.pUserData = &validation_errors_;
        check(vkCreateDebugUtilsMessengerEXT(instance_, &m, nullptr, &messenger_), "vkCreateDebugUtilsMessengerEXT");
    }
    if (config_.surface.create) {
        g_surface_replaced.store(false);  // (the one it is made on)
        surface_ = VkSurfaceKHR(config_.surface.create(instance_, error));
        if (!surface_) return false;
    }
    return true;
}

// The best device that has what the renderer needs: Vulkan 1.3 with dynamic
// rendering and synchronization2 (both required by 1.3) and a graphics queue.
// A discrete GPU beats an integrated one, which beats a software renderer
// (best_device). Not one of `refused`, whose drivers wouldn't start (init).
bool VulkanPresenter::pick_device(std::span<const VkPhysicalDevice> refused, std::string* error) {
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(instance_, &n, nullptr);
    std::vector<VkPhysicalDevice> devices(n);
    vkEnumeratePhysicalDevices(instance_, &n, devices.data());
    devices.resize(n);
    if (devices.empty()) {
        *error = "Vulkan found no graphics device";
        return false;
    }
    std::string rejected;
    std::vector<DeviceChoice> choices(devices.size());
    std::vector<uint32_t> queue_families(devices.size(), 0);
    // Every device by its index (what --gpu takes), its kind and Vulkan
    // version, and why it can't be used: said once on stderr, so a log
    // shows what there was to choose from.
    std::string listing;
    bool old_driver = false;
    std::vector<std::string> whys(devices.size());
    std::vector<Card> cards(devices.size());  // the same again, by name (Config::card)
    for (uint32_t i = 0; i < devices.size(); ++i) {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(devices[i], &props);
        cards[i].name = props.deviceName, cards[i].software = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
        const char* kind = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU     ? "discrete"
                           : props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? "integrated"
                           : props.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU    ? "virtual"
                           : props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU            ? "software"
                                                                                        : "other";
        listing += (listing.empty() ? "" : "; ") + std::to_string(i) + " " + props.deviceName + " (" + kind + ", Vulkan " +
                   std::to_string(VK_API_VERSION_MAJOR(props.apiVersion)) + "." + std::to_string(VK_API_VERSION_MINOR(props.apiVersion)) +
                   "." + std::to_string(VK_API_VERSION_PATCH(props.apiVersion));
        if (props.apiVersion >= VK_API_VERSION_1_2) {  // the driver by name and version, as its maker writes them
            VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
            VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
            driver.pNext = &id;
            VkPhysicalDeviceProperties2 more{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
            more.pNext = &driver;
            vkGetPhysicalDeviceProperties2(devices[i], &more);
            if (driver.driverName[0]) listing += std::string(", ") + driver.driverName + (driver.driverInfo[0] ? " " : "") + driver.driverInfo;
            std::copy_n(id.deviceUUID, cards[i].id.size(), cards[i].id.begin());
        }
        listing += ")";
        if (config_.gpu >= 0 && uint32_t(config_.gpu) != i) continue;
        std::string why;
        uint32_t family = UINT32_MAX;
        bool compute = false;
        if (std::ranges::find(refused, devices[i]) != refused.end()) {
            why = "its driver didn't start";
        } else if (!config_.only_card.empty() && config_.only_card != props.deviceName) {
            why = "not the one there was";
        } else if (config_.no_software && cards[i].software && config_.card_before != props.deviceName) {
            why = "it draws on the processor";
        } else if (props.apiVersion < VK_API_VERSION_1_3) {
            old_driver = true;
            why = "its driver has Vulkan " + std::to_string(VK_API_VERSION_MAJOR(props.apiVersion)) + "." +
                  std::to_string(VK_API_VERSION_MINOR(props.apiVersion)) + ", not 1.3";
        } else {
            VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
            VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            f2.pNext = &f13;
            vkGetPhysicalDeviceFeatures2(devices[i], &f2);
            if (!f13.dynamicRendering) why = "no dynamic rendering";
            else if (!f13.synchronization2) why = "no synchronization2";
            uint32_t q = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &q, nullptr);
            std::vector<VkQueueFamilyProperties> families(q);
            vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &q, families.data());
            for (uint32_t k = 0; k < q && !compute; ++k) {
                VkBool32 presents = VK_TRUE;
                if (surface_) vkGetPhysicalDeviceSurfaceSupportKHR(devices[i], k, surface_, &presents);
                if (!(families[k].queueFlags & VK_QUEUE_GRAPHICS_BIT) || !presents) continue;
                compute = (families[k].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0;
                if (family == UINT32_MAX || compute) family = k;
            }
            if (why.empty() && family == UINT32_MAX) why = surface_ ? "no graphics queue that can show the window" : "no graphics queue";
            // (Its queue runs FSR's and FSR 3's compute passes too.)
            if (why.empty() && !compute) why = "no queue for both graphics and compute";
            if (why.empty() && config_.refuse) why = config_.refuse(instance_, devices[i]);
            if (why.empty() && surface_) {
                uint32_t e = 0;
                vkEnumerateDeviceExtensionProperties(devices[i], nullptr, &e, nullptr);
                std::vector<VkExtensionProperties> exts(e);
                vkEnumerateDeviceExtensionProperties(devices[i], nullptr, &e, exts.data());
                exts.resize(e);
                if (!has(exts, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) why = "no swapchains";
            }
        }
        if (!why.empty()) {
            rejected += std::string(rejected.empty() ? "" : "; ") + props.deviceName + ": " + why;
            listing += " can't be used: " + why;
            whys[i] = why;
            continue;
        }
        choices[i] = {props.deviceType, true};
        cards[i].score = 1;  // (it can; which is the best of them best_device says)
        queue_families[i] = family;
    }
    std::optional<uint32_t> chosen = best_device(choices);
    label_cards(cards);
    cards_.clear();
    for (const Card& c : cards)
        if (c.score > 0 && !c.label.empty() && std::ranges::find(cards_, c.label) == cards_.end()) cards_.push_back(c.label);
    // The one the player chose in the menu, where it is there and can draw.
    card_refused_.clear();
    if (chosen && config_.gpu < 0 && !config_.card.empty()) {
        if (std::ranges::find(cards_, config_.card) != cards_.end()) {
            chosen = uint32_t(choose_card(cards, config_.card));
        } else {
            const auto it = std::ranges::find(cards, config_.card, &Card::label);
            card_refused_ = it == cards.end() ? "the system doesn't list it" : whys[size_t(it - cards.begin())];
            qilin::log_error("qilin: the graphics card chosen in the settings (%s) can't be used now (%s); drawing with the best there is\n",
                             config_.card.c_str(), card_refused_.c_str());
        }
    }
    if (!chosen) {
        *error = config_.gpu >= 0 && uint32_t(config_.gpu) >= devices.size()
                     ? "there is no Vulkan device number " + std::to_string(config_.gpu) + " (there are: " + listing + ")"
                     : "no graphics device can run the renderer (" + rejected + ")" +
                           (old_driver ? ": update the graphics driver to one with Vulkan 1.3" : "");
        return false;
    }
    gpu_ = devices[*chosen];
    queue_family_ = queue_families[*chosen];
    software_ = cards[*chosen].software;
    {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(gpu_, &props);
        device_name_ = props.deviceName;
    }
    static std::atomic<bool> listed{false};
    if (!listed.exchange(true) || !refused.empty())
        qilin::log_error("qilin: Vulkan devices: %s; drawing with %u%s\n", listing.c_str(), *chosen,
                     devices.size() > 1 && config_.gpu < 0 ? " (--gpu N picks another)" : "");
    if (static std::atomic<bool> told{false}; cards[*chosen].software && !told.exchange(true))
        qilin::log_error("qilin: %s is a software renderer: the processor draws everything, slowly. The graphics card's own Vulkan 1.3 driver "
                         "is missing: install it from the card's maker\n",
                         device_name_.c_str());
    vkGetPhysicalDeviceMemoryProperties(gpu_, &memory_);
    leave_out_memory(memory_);
    uint32_t e = 0;
    vkEnumerateDeviceExtensionProperties(gpu_, nullptr, &e, nullptr);
    std::vector<VkExtensionProperties> extensions(e);
    vkEnumerateDeviceExtensionProperties(gpu_, nullptr, &e, extensions.data());
    extensions.resize(e);
    portability_subset_ = has(extensions, "VK_KHR_portability_subset");  // must be enabled where it's offered (MoltenVK)
    return true;
}

// The device, its queue and its commands; what vkCreateDevice answered where
// it failed, with nothing made (init tries the next device).
VkResult VulkanPresenter::create_device() {
    max_anisotropy_ = 1;  // (a device tried before may have set it)
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    q.queueFamilyIndex = queue_family_;
    q.queueCount = 1;
    q.pQueuePriorities = &priority;
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    f13.dynamicRendering = VK_TRUE;
    // What `discard` becomes in shaders built for Vulkan 1.3. Every 1.3 device has it, but it has to
    // be asked for.
    f13.shaderTerminateInvocation = VK_TRUE;
    f13.synchronization2 = VK_TRUE;
    std::vector<const char*> extensions;
    if (portability_subset_) extensions.push_back("VK_KHR_portability_subset");
    if (surface_) extensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    VkPhysicalDeviceFeatures have{};
    vkGetPhysicalDeviceFeatures(gpu_, &have);
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    f2.pNext = &f13;
    // Anisotropic filtering (a setting), where the device has it.
    f2.features.samplerAnisotropy = have.samplerAnisotropy;
    if (have.samplerAnisotropy) {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(gpu_, &props);
        max_anisotropy_ = std::clamp<uint32_t>(uint32_t(props.limits.maxSamplerAnisotropy), 1, 16);
    }
    {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(gpu_, &props);
        max_image_2d_ = std::max(4096u, props.limits.maxImageDimension2D);
    }
    // FSR 3's passes, where the device has what they need (fsr3::Inputs::init and the upscaler).
    f2.features.shaderStorageImageReadWithoutFormat = have.shaderStorageImageReadWithoutFormat;
    f2.features.shaderStorageImageWriteWithoutFormat = have.shaderStorageImageWriteWithoutFormat;
    storage_without_format_ = have.shaderStorageImageReadWithoutFormat && have.shaderStorageImageWriteWithoutFormat;
    f2.features.shaderStorageImageExtendedFormats = have.shaderStorageImageExtendedFormats;
    // What a portability implementation (MoltenVK) leaves out of Vulkan: all
    // it does have asked for, as using what wasn't is undefined, and the
    // renderer goes without the rest it would use.
    VkPhysicalDevicePortabilitySubsetFeaturesKHR subset{VkStructureType(1000163000)};  // ..._PORTABILITY_SUBSET_FEATURES_KHR, a beta name
    if (portability_subset_) {
        VkPhysicalDeviceFeatures2 asked{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        asked.pNext = &subset;
        vkGetPhysicalDeviceFeatures2(gpu_, &asked);
        subset.pNext = nullptr;
        f13.pNext = &subset;
    }
    // Why a device was lost, where the driver can say (lost_reason).
    VkPhysicalDeviceFaultFeaturesEXT f_fault{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
    device_fault_ = false;
    {
        uint32_t e = 0;
        vkEnumerateDeviceExtensionProperties(gpu_, nullptr, &e, nullptr);
        std::vector<VkExtensionProperties> there(e);
        vkEnumerateDeviceExtensionProperties(gpu_, nullptr, &e, there.data());
        there.resize(e);
        if (has(there, VK_EXT_DEVICE_FAULT_EXTENSION_NAME)) {
            VkPhysicalDeviceFeatures2 asked{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            asked.pNext = &f_fault;
            vkGetPhysicalDeviceFeatures2(gpu_, &asked);
            device_fault_ = f_fault.deviceFault;
        }
        if (device_fault_) {
            f_fault.deviceFaultVendorBinary = VK_FALSE;  // (not read)
            f_fault.pNext = f13.pNext, f13.pNext = &f_fault;
            extensions.push_back(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
        }
    }
    // When a frame was shown, where the device can say (last_shown).
    VkPhysicalDevicePresentIdFeaturesKHR f_id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR};
    VkPhysicalDevicePresentWaitFeaturesKHR f_wait{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR};
    present_wait_ext_ = false;
    if (const char* off = std::getenv("QILIN_NO_PRESENT_WAIT"); surface_ && !(off && *off == '1')) {
        uint32_t e = 0;
        vkEnumerateDeviceExtensionProperties(gpu_, nullptr, &e, nullptr);
        std::vector<VkExtensionProperties> there(e);
        vkEnumerateDeviceExtensionProperties(gpu_, nullptr, &e, there.data());
        there.resize(e);
        if (has(there, VK_KHR_PRESENT_ID_EXTENSION_NAME) && has(there, VK_KHR_PRESENT_WAIT_EXTENSION_NAME)) {
            VkPhysicalDeviceFeatures2 asked{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            asked.pNext = &f_id, f_id.pNext = &f_wait;
            vkGetPhysicalDeviceFeatures2(gpu_, &asked);
            present_wait_ext_ = f_id.presentId && f_wait.presentWait;
        }
        if (present_wait_ext_) {
            f_wait.pNext = f13.pNext, f13.pNext = &f_id;
            extensions.push_back(VK_KHR_PRESENT_ID_EXTENSION_NAME);
            extensions.push_back(VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
        }
    }
    VkResult made = VK_SUCCESS;
    if (config_.make_device) {  // the game's renderer's needs in the same device
        DeviceNeeds needs;
        needs.extensions = extensions;
        needs.next = f13.pNext;
        needs.terminate_invocation = f13.shaderTerminateInvocation;
        needs.storage_read_without_format = f2.features.shaderStorageImageReadWithoutFormat;
        needs.storage_write_without_format = f2.features.shaderStorageImageWriteWithoutFormat;
        needs.storage_extended_formats = f2.features.shaderStorageImageExtendedFormats;
        void* device = nullptr;
        made = VkResult(config_.make_device(instance_, gpu_, queue_family_, needs, &device));
        device_ = made == VK_SUCCESS ? static_cast<VkDevice>(device) : VK_NULL_HANDLE;
        if (made == VK_SUCCESS && !device_) made = VK_ERROR_INITIALIZATION_FAILED;
    } else {
        VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        info.pNext = &f2;
        info.queueCreateInfoCount = 1;
        info.pQueueCreateInfos = &q;
        info.enabledExtensionCount = uint32_t(extensions.size());
        info.ppEnabledExtensionNames = extensions.data();
        made = vkCreateDevice(gpu_, &info, nullptr, &device_);
    }
    if (made != VK_SUCCESS) {
        device_ = VK_NULL_HANDLE;
        return made;
    }
    volkLoadDevice(device_);
    vkGetDeviceQueue(device_, queue_family_, 0, &queue_);
    load_pipeline_cache();
    start_saver();
    static const bool at_exit = std::atexit(save_at_exit) == 0;
    if (at_exit) g_save_at_exit = this;

    VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool.queueFamilyIndex = queue_family_;
    check(vkCreateCommandPool(device_, &pool, nullptr, &pool_), "vkCreateCommandPool");
    VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    alloc.commandPool = pool_;
    alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc.commandBufferCount = 1;
    const VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    for (Slot& sl : slots_) {
        check(vkAllocateCommandBuffers(device_, &alloc, &sl.cmd), "vkAllocateCommandBuffers");
        check(vkCreateFence(device_, &fence, nullptr, &sl.fence), "vkCreateFence");
    }
    check(vkCreateFence(device_, &fence, nullptr, &ask_fence_), "vkCreateFence");
    make_clock();
    g_running = this;
    cmd_ = slots_[0].cmd, fence_ = slots_[0].fence;
    return VK_SUCCESS;
}

uint32_t VulkanPresenter::memory_type(uint32_t allowed, VkMemoryPropertyFlags wanted) const {
    for (uint32_t i = 0; i < memory_.memoryTypeCount; ++i)
        if ((allowed & (1u << i)) && (memory_.memoryTypes[i].propertyFlags & wanted) == wanted) return i;
    fatal("finding a memory type", VK_ERROR_FEATURE_NOT_PRESENT);
}

VkResult VulkanPresenter::allocate(const VkMemoryRequirements& req, VkMemoryPropertyFlags wanted, VkDeviceMemory* memory) {
    VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    info.allocationSize = req.size;
    info.memoryTypeIndex = memory_type(req.memoryTypeBits, wanted);
    VkResult made = vkAllocateMemory(device_, &info, nullptr, memory);
    // What the CPU maps must keep its flags; an image can be in the
    // computer's own memory, slower but there.
    const VkMemoryPropertyFlags must = wanted & ~VkMemoryPropertyFlags(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    constexpr VkMemoryPropertyFlags kSpecial = ~VkMemoryPropertyFlags(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    const uint32_t first = info.memoryTypeIndex;
    for (uint32_t i = 0; no_memory(made) && i < memory_.memoryTypeCount; ++i) {
        const VkMemoryPropertyFlags has = memory_.memoryTypes[i].propertyFlags;
        if (i == first || !(req.memoryTypeBits & (1u << i)) || (has & must) != must || (has & kSpecial)) continue;
        info.memoryTypeIndex = i;
        made = vkAllocateMemory(device_, &info, nullptr, memory);
    }
    return made;
}

Target VulkanPresenter::create_image(VkFormat format, VkImageUsageFlags usage, VkImageAspectFlags aspect, uint32_t width,
                                    uint32_t height, bool allow_allocation_failure) {
    Target t;
    t.aspect = aspect;
    t.format = format;
    t.usage = usage;
    t.width = width;
    t.height = height;
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {t.width, t.height, 1};
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = usage;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    const auto allocated = [&](VkResult result, const char* operation) {
        if (allow_allocation_failure && no_memory(result)) {
            destroy_target(t);
            return false;
        }
        check(result, operation);
        return true;
    };
    VkImage image = VK_NULL_HANDLE;
    if (!allocated(vkCreateImage(device_, &info, nullptr, &image), "vkCreateImage")) return {};
    t.image = image;
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(device_, t.image, &req);
    VkDeviceMemory memory = VK_NULL_HANDLE;
    if (!allocated(allocate(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &memory), "vkAllocateMemory")) return {};
    t.memory = memory;
    if (!allocated(vkBindImageMemory(device_, t.image, t.memory, 0), "vkBindImageMemory")) return {};
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = t.image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = format;
    view.subresourceRange = {aspect, 0, 1, 0, 1};
    VkImageView image_view = VK_NULL_HANDLE;
    if (!allocated(vkCreateImageView(device_, &view, nullptr, &image_view), "vkCreateImageView")) return {};
    t.view = image_view;
    return t;
}

void VulkanPresenter::destroy_target(const Target& t) {
    if (t.depth_view) vkDestroyImageView(device_, t.depth_view, nullptr);
    if (t.view) vkDestroyImageView(device_, t.view, nullptr);
    if (t.image) vkDestroyImage(device_, t.image, nullptr);
    if (t.memory) vkFreeMemory(device_, t.memory, nullptr);
}

bool VulkanPresenter::init(const Config& config, std::string* error) {
    static_cast<Config&>(config_) = config;
    if (!create_instance(error)) return false;
    // The best device whose driver starts: with a broken driver for one GPU
    // (often after an update, or a laptop's sleeping one), the game ended
    // though another could draw it. Only the one asked for with --gpu.
    std::vector<VkPhysicalDevice> refused;
    std::string refusals;
    for (;;) {
        std::string none;
        if (!pick_device(refused, &none)) {
            *error = refusals.empty() ? none : "the graphics driver didn't start (" + refusals + "): update or reinstall it";
            return false;
        }
        const VkResult made = create_device();
        if (made == VK_SUCCESS) break;
        refusals += (refusals.empty() ? "" : "; ") + device_name_ + ": vkCreateDevice: " + vk_result_text(made);
        qilin::log_error("qilin: %s can't be used: vkCreateDevice failed: %s\n", device_name_.c_str(), vk_result_text(made).c_str());
        refused.push_back(gpu_);
    }
    const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 96},  // (the gamma pass, SMAA's three and FSR's two, a few frames' over)
                                          {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 16},
                                          {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 16}};
    VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dp.maxSets = 48;
    dp.poolSizeCount = uint32_t(std::size(sizes));
    dp.pPoolSizes = sizes;
    for (Slot& slot : slots_) {
        check(vkCreateDescriptorPool(device_, &dp, nullptr, &slot.pool), "vkCreateDescriptorPool");
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = kRingBytes;
        bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
        bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        check(vkCreateBuffer(device_, &bi, nullptr, &slot.ring), "vkCreateBuffer");
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(device_, slot.ring, &req);
        check(allocate(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &slot.ring_memory), "vkAllocateMemory");
        check(vkBindBufferMemory(device_, slot.ring, slot.ring_memory, 0), "vkBindBufferMemory");
        void* mapped = nullptr;
        check(vkMapMemory(device_, slot.ring_memory, 0, kRingBytes, 0, &mapped), "vkMapMemory");
        slot.ring_mapped = static_cast<uint8_t*>(mapped);
    }
    use_slot(0);
    return true;
}

void VulkanPresenter::destroy() {
    const Catching none(Catches::None);  // (nothing is thrown out of here)
    VulkanPresenter* self = this;
    g_save_at_exit.compare_exchange_strong(self, nullptr);
    if (device_) {
        stop_saver();
    }
    // (Those threads ask through it whether the device is lost: only now.)
    const VulkanPresenter *running = this, *gone = this;
    g_running.compare_exchange_strong(running, nullptr);
    given_up_ = g_lost.compare_exchange_strong(gone, nullptr);
    bool keep_device = false;
    if (device_) {
        vkDeviceWaitIdle(device_);
        if (!again_) destroy_target(frame_);
        frame_ = {}, again_ = nullptr;
        for (const Target& t : fsr_images_) destroy_target(t);
        for (const Target& t : smaa_images_) destroy_target(t);
        for (VkPipeline p : smaa_pipelines_) if (p) vkDestroyPipeline(device_, p, nullptr);
        if (smaa_layout_) vkDestroyPipelineLayout(device_, smaa_layout_, nullptr);
        if (smaa_set_layout_) vkDestroyDescriptorSetLayout(device_, smaa_set_layout_, nullptr);
        for (VkPipeline p : fsr_pipelines_) if (p) vkDestroyPipeline(device_, p, nullptr);
        if (fsr_layout_) vkDestroyPipelineLayout(device_, fsr_layout_, nullptr);
        if (fsr_set_layout_) vkDestroyDescriptorSetLayout(device_, fsr_set_layout_, nullptr);
        fsr3_.destroy();
        fsr3_upscale_shutdown();
        fsr3_fg_shutdown();
        for (Target* t : {&fg_hudless_, &fg_with_hud_, &fg_out_})
            if (t->image) destroy_target(*t), *t = {};
        for (const auto& [id, t] : textures_) destroy_target(t);
        for (VkImageView v : swap_views_) vkDestroyImageView(device_, v, nullptr);
        for (const PresentPipeline& p : present_pipelines_) vkDestroyPipeline(device_, p.pipeline, nullptr);
        present_pipelines_.clear();
        if (present_layout_) vkDestroyPipelineLayout(device_, present_layout_, nullptr);
        if (present_set_layout_) vkDestroyDescriptorSetLayout(device_, present_set_layout_, nullptr);
        if (present_vertex_) vkDestroyShaderModule(device_, present_vertex_, nullptr);
        for (auto& [b, m] : staging_) vkDestroyBuffer(device_, b, nullptr), vkFreeMemory(device_, m, nullptr);
        for (const Target& t : dead_targets_) destroy_target(t);
        dead_targets_.clear();
        for (uint32_t i = 0; i < kSlots; ++i) retire(i);
        if (!given_up_) save_pipeline_cache();
        if (pipeline_cache_) vkDestroyPipelineCache(device_, pipeline_cache_, nullptr);
        for (auto& [d, smp] : samplers_) vkDestroySampler(device_, smp, nullptr);
        for (Slot& sl : slots_) {
            if (sl.ring) vkDestroyBuffer(device_, sl.ring, nullptr);
            if (sl.ring_memory) vkFreeMemory(device_, sl.ring_memory, nullptr);
            if (sl.pool) vkDestroyDescriptorPool(device_, sl.pool, nullptr);
            if (sl.fence) vkDestroyFence(device_, sl.fence, nullptr);  // (work pending on a lost device never ends)
            for (VkSemaphore sem : sl.acquire_waited) vkDestroySemaphore(device_, sem, nullptr);
        }
        if (ask_fence_) vkDestroyFence(device_, ask_fence_, nullptr), ask_fence_ = VK_NULL_HANDLE;
        if (clock_) vkDestroyQueryPool(device_, clock_, nullptr), clock_ = VK_NULL_HANDLE;
        for (VkSemaphore sem : acquire_free_) vkDestroySemaphore(device_, sem, nullptr);
        acquire_free_.clear();
        if (early_signal_) vkDestroySemaphore(device_, early_signal_, nullptr), early_signal_ = VK_NULL_HANDLE;
        if (readback_) vkDestroyBuffer(device_, readback_, nullptr);
        if (readback_memory_) vkFreeMemory(device_, readback_memory_, nullptr);
        for (Following& f : following_) drop_following(f);
        if (swapchain_) vkDestroySwapchainKHR(device_, swapchain_, nullptr);
        for (VkSemaphore sem : rendered_) vkDestroySemaphore(device_, sem, nullptr);
        if (pool_) vkDestroyCommandPool(device_, pool_, nullptr);
#if defined(_WIN32)
        // NVIDIA's driver for Windows starts worker threads of its own for
        // some seconds after a device is made, still while vkDestroyDevice
        // takes its pool down: such a thread calls a null pointer and the
        // process ends in it (581.80, in a program that only makes and
        // destroys devices too). The device's objects are gone and a renderer
        // goes only as the run ends or its device is lost: the device and
        // instance are left to the process's end there.
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(gpu_, &props);
        keep_device = props.vendorID == 0x10DE;
#endif
        if (!keep_device) vkDestroyDevice(device_, nullptr);
        device_ = VK_NULL_HANDLE;
    }
    if (surface_) vkDestroySurfaceKHR(instance_, surface_, nullptr);
    surface_ = VK_NULL_HANDLE;
    if (messenger_) vkDestroyDebugUtilsMessengerEXT(instance_, messenger_, nullptr);
    if (instance_ && !keep_device) let_go_of_instance(instance_);
    instance_ = VK_NULL_HANDLE;
}

void VulkanPresenter::make_clock() {
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(gpu_, &props);
    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(gpu_, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(gpu_, &count, families.data());
    const uint32_t bits = device().queue_family < count ? families[device().queue_family].timestampValidBits : 0;
    if (!bits) return;
    VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    info.queryType = VK_QUERY_TYPE_TIMESTAMP;
    info.queryCount = kSlots * 2;
    check(vkCreateQueryPool(device_, &info, nullptr, &clock_), "vkCreateQueryPool");
    clock_ms_ = double(props.limits.timestampPeriod) / 1e6;
    clock_mask_ = bits >= 64 ? ~0ull : (1ull << bits) - 1;
}

uint64_t VulkanPresenter::card_memory() const {
    uint32_t count = 0;
    vkEnumerateDeviceExtensionProperties(gpu_, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> known(count);
    vkEnumerateDeviceExtensionProperties(gpu_, nullptr, &count, known.data());
    if (std::none_of(known.begin(), known.end(), [](const auto& e) {
            return std::string_view(e.extensionName) == VK_EXT_MEMORY_BUDGET_EXTENSION_NAME;
        }))
        return 0;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    VkPhysicalDeviceMemoryProperties2 memory{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
    memory.pNext = &budget;
    vkGetPhysicalDeviceMemoryProperties2(gpu_, &memory);
    uint64_t used = 0;
    for (uint32_t k = 0; k < memory.memoryProperties.memoryHeapCount; ++k)
        if (memory.memoryProperties.memoryHeaps[k].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) used += budget.heapUsage[k];
    return used;
}

void VulkanPresenter::record() {
    if (recording_) return;
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(cmd_, &begin), "vkBeginCommandBuffer");
    recording_ = true;
    if (clock_) {
        vkCmdResetQueryPool(cmd_, clock_, slot_ * 2, 2);
        // (At a stage that waits for the screen's image, see submit: that wait is no work.)
        vkCmdWriteTimestamp2(cmd_, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, clock_, slot_ * 2);
    }
}

void VulkanPresenter::transition(Target& t, VkImageLayout to) {
    // Dynamic-rendering instances have no implicit external dependency: a
    // layout kept from one pass to the next still needs a barrier to order
    // the first pass's writes before the second's.
    if (t.layout == to && to != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL &&
        to != VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL && to != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL &&
        to != VK_IMAGE_LAYOUT_GENERAL) return;
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    layout_use(t.layout, b.srcStageMask, b.srcAccessMask);
    layout_use(to, b.dstStageMask, b.dstAccessMask);
    b.oldLayout = t.layout;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = t.image;
    b.subresourceRange = {t.aspect, 0, 1, 0, 1};
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.imageMemoryBarrierCount = 1;
    dep.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd_, &dep);
    ++work_.barriers;
    t.layout = to;
}

void VulkanPresenter::submit(VkSemaphore wait, VkSemaphore signal) {
    give_back();
    if (!recording_) return;
    if (clock_) vkCmdWriteTimestamp2(cmd_, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, clock_, slot_ * 2 + 1);
    slots_[slot_].timed = clock_ != VK_NULL_HANDLE;
    check(vkEndCommandBuffer(cmd_), "vkEndCommandBuffer");
    recording_ = false;
    VkCommandBufferSubmitInfo cb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cb.commandBuffer = cmd_;
    VkSubmitInfo2 info{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    info.commandBufferInfoCount = 1;
    info.pCommandBufferInfos = &cb;
    VkSemaphoreSubmitInfo w{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}, sg{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    if (wait) {
        w.semaphore = wait;
        // The acquired image is first touched by a layout change at either of
        // these stages (the present pass's colour output, or a copy): both wait.
        w.stageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        info.waitSemaphoreInfoCount = 1;
        info.pWaitSemaphoreInfos = &w;
    }
    if (signal) {
        sg.semaphore = signal;
        sg.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        info.signalSemaphoreInfoCount = 1;
        info.pSignalSemaphoreInfos = &sg;
    }
    queue_submit(info, fence_);
    // In flight: what it uses is kept with its slot, and the next slot
    // (once its own submission is done) takes the recording.
    Slot& done = slots_[slot_];
    done.pending = true;
    done.serial = ++submissions_;
    if (wait) done.acquire_waited.push_back(wait);
    done.dead_targets.insert(done.dead_targets.end(), dead_targets_.begin(), dead_targets_.end());
    dead_targets_.clear();
    done.staging.insert(done.staging.end(), staging_.begin(), staging_.end());
    staging_.clear();
    const uint32_t next = (slot_ + 1) % slot_count_;
    retire(next);
    use_slot(next);
}

// The cache file is the driver's data as vkGetPipelineCacheData gives it.
// Its header names the vendor, device and driver build (the cache UUID);
// a file from another GPU or driver is left unread, as the driver would
// ignore it anyway, and some drivers don't take foreign data well.
void VulkanPresenter::load_pipeline_cache() {
    std::string file;        // its bytes, the driver's data in them (cache_seal.hpp)
    std::string_view data;
    if (!config_.pipeline_cache.empty()) {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(gpu_, &props);
        uint32_t header[4] = {};
        const auto read = [&] {
            file.clear(), data = {};
            (void)platform::read_file(qilin::native_path(cache_file_), file);
            const std::optional<std::string_view> whole = unsealed_cache(file);
            if (whole) data = *whole;
            else qilin::log_error("qilin: Vulkan: the pipeline cache on the disk is damaged; making a new one\n"), ++unsaved_pipelines_;
            std::ranges::fill(header, 0u);
            if (data.size() >= 32) std::memcpy(header, data.data(), sizeof header);
        };
        cache_file_ = config_.pipeline_cache;
        read();
        // Another card's: it stays for that one, and this one has a file of
        // its own (a laptop's two, a card chosen in the menu: each change
        // threw the other's away). Another driver's of the same card is
        // written over.
        if (data.size() >= 32 && header[1] == VK_PIPELINE_CACHE_HEADER_VERSION_ONE && (header[2] != props.vendorID || header[3] != props.deviceID)) {
            char card[32];
            std::snprintf(card, sizeof card, "-%04x-%04x", props.vendorID, props.deviceID);
            const size_t dot = cache_file_.find_last_of("./\\");
            cache_file_.insert(dot != std::string::npos && cache_file_[dot] == '.' ? dot : cache_file_.size(), card);
            read();
        }
        const bool ours = data.size() >= 32 && header[0] >= 32 && header[0] <= data.size() && header[1] == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
                          header[2] == props.vendorID && header[3] == props.deviceID &&
                          std::memcmp(data.data() + 16, props.pipelineCacheUUID, VK_UUID_SIZE) == 0;
        if (!ours) data = {};
    }
    // A damaged file with a sound header can crash the driver that reads it,
    // at every start. A note beside it for as long as the driver does: still
    // there at the next start, the cache is left unread and made afresh.
    const std::filesystem::path note = data.empty() ? std::filesystem::path{} : qilin::native_path(cache_file_ + ".reading");
    std::error_code ec;
    if (!note.empty() && std::filesystem::exists(note, ec)) {
        qilin::log_error("qilin: Vulkan: the last run ended while the driver read its pipeline cache; making a new one\n");
        data = {};
        ++unsaved_pipelines_;
    } else if (!note.empty()) {
        std::ofstream(note, std::ios::binary) << "reading\n";
    }
    VkPipelineCacheCreateInfo info{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    info.initialDataSize = data.size();
    info.pInitialData = data.empty() ? nullptr : data.data();
    const VkResult made = vkCreatePipelineCache(device_, &info, nullptr, &pipeline_cache_);
    if (!note.empty()) std::filesystem::remove(note, ec);
    if (made == VK_SUCCESS) {
        if (!data.empty()) cache_written_ = std::hash<std::string_view>{}(data);
        return;
    }
    // The driver refused the file (damaged, say): an empty cache, saved over it.
    info.initialDataSize = 0, info.pInitialData = nullptr;
    if (vkCreatePipelineCache(device_, &info, nullptr, &pipeline_cache_) != VK_SUCCESS) pipeline_cache_ = VK_NULL_HANDLE;
    else ++unsaved_pipelines_;
}

// Replaced whole through a checked, synced temporary (platform/file_store.hpp),
// so a run stopped halfway or a full disk leaves the last whole cache.
void VulkanPresenter::save_pipeline_cache() {
    if (saver_.failed.exchange(false)) ++unsaved_pipelines_;
    if (!pipeline_cache_ || !unsaved_pipelines_ || config_.pipeline_cache.empty()) return;
    if (write_pipeline_cache()) unsaved_pipelines_ = 0;
}

// (On the saver's thread too, where nothing else would catch a want of memory
// for its megabytes: the save failed, to be tried again, and the game goes on.)
bool VulkanPresenter::write_pipeline_cache() try {
    size_t size = 0;
    if (vkGetPipelineCacheData(device_, pipeline_cache_, &size, nullptr) != VK_SUCCESS || !size) return false;
    std::vector<char> data(kCacheSealBytes + size);  // (the seal goes before the driver's bytes)
    char* const bytes = data.data() + kCacheSealBytes;
    const VkResult result = vkGetPipelineCacheData(device_, pipeline_cache_, &size, bytes);
    if ((result != VK_SUCCESS && result != VK_INCOMPLETE) || size == 0 || size > data.size() - kCacheSealBytes) return false;
    const std::filesystem::path to = qilin::native_path(cache_file_);
    std::error_code ec;
    // As the file holds it already: a pipeline made for a draw counts as
    // unsaved though the driver mostly had it from the file, so every run
    // wrote (and synced) the same megabytes again.
    const size_t now = std::hash<std::string_view>{}({bytes, size});
    if (cache_written_ == now && std::filesystem::exists(to, ec)) return true;
    ec.clear();
    std::filesystem::create_directories(to.parent_path(), ec);
    const auto seal = cache_seal({bytes, size});
    std::ranges::copy(seal, data.begin());
    if (ec || !platform::atomic_write(to, {data.data(), kCacheSealBytes + size})) return false;
    cache_written_ = now;
    return true;
} catch (const std::bad_alloc&) {
    return false;
}

void VulkanPresenter::start_saver() {
    if (!pipeline_cache_ || config_.pipeline_cache.empty() || saver_.worker.joinable()) return;
    saver_.stop = false;
    try {
        saver_.worker = std::thread([this] {
            if (config_.background_thread) config_.background_thread();
            std::unique_lock<std::mutex> hold(saver_.lock);
            for (;;) {
                saver_.wake.wait(hold, [&] { return saver_.stop || saver_.wanted; });
                if (saver_.stop) return;
                saver_.wanted = false;
                hold.unlock();
                if (!write_pipeline_cache()) saver_.failed = true;
                hold.lock();
            }
        });
    } catch (const std::system_error&) {}  // no thread to be had: saved in place (present)
}

// Waits for a save under way; the caller saves what is left itself.
void VulkanPresenter::stop_saver() {
    if (!saver_.worker.joinable()) return;
    {
        std::lock_guard<std::mutex> hold(saver_.lock);
        saver_.stop = true;
        if (saver_.wanted) saver_.failed = true;  // asked for and not begun: the caller's save does it
        saver_.wanted = false;
    }
    saver_.wake.notify_all();
    saver_.worker.join();
}

// What the driver knows of the fault that lost the device: an address the GPU
// couldn't read, say. (Every report of one ended at "vkQueueSubmit2 failed".)
std::string VulkanPresenter::lost_reason() const {
    std::string text = " [" + device_name_ + ", " + std::to_string(config_.width * config_.scale_x) + "x" + std::to_string(config_.height * config_.scale_y);
    VkDeviceFaultCountsEXT counts{VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
    // (Only of a device lost in truth, says the validation; the tests pretend.)
    const bool ask = device_fault_ && device_ && vkGetDeviceFaultInfoEXT && (!config_.validation || device_lost());
    if (!ask || vkGetDeviceFaultInfoEXT(device_, &counts, nullptr) != VK_SUCCESS) return text + "]";
    counts.addressInfoCount = std::min(counts.addressInfoCount, 4u), counts.vendorInfoCount = std::min(counts.vendorInfoCount, 4u);
    counts.vendorBinarySize = 0;
    std::vector<VkDeviceFaultAddressInfoEXT> addresses(counts.addressInfoCount);
    std::vector<VkDeviceFaultVendorInfoEXT> vendor(counts.vendorInfoCount);
    VkDeviceFaultInfoEXT info{VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
    info.pAddressInfos = addresses.empty() ? nullptr : addresses.data();
    info.pVendorInfos = vendor.empty() ? nullptr : vendor.data();
    const VkResult got = vkGetDeviceFaultInfoEXT(device_, &counts, &info);
    if (got != VK_SUCCESS && got != VK_INCOMPLETE) return text + "]";
    text += std::string(", the driver's fault report: ") + (info.description[0] ? info.description : "(nothing)");
    for (uint32_t i = 0; i < counts.addressInfoCount; ++i) {
        char at[64];
        std::snprintf(at, sizeof at, "; address %#llx, kind %d", static_cast<unsigned long long>(addresses[i].reportedAddress), int(addresses[i].addressType));
        text += at;
    }
    for (uint32_t i = 0; i < counts.vendorInfoCount; ++i)
        text += std::string("; ") + vendor[i].description + " (" + std::to_string(vendor[i].vendorFaultCode) + ")";
    return text + "]";
}

// On Windows a submission is where a card another program has filled says so:
// what it draws with doesn't fit all at once. Nothing of it has run then, and
// it may go through once the frames before are done, or in a moment.
void VulkanPresenter::queue_submit(const VkSubmitInfo2& info, VkFence fence) {
    constexpr int kTries = 60;
    VkResult r = vkQueueSubmit2(queue_, 1, &info, fence);
    for (int k = 0; (r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY) && k < kTries; ++k) {
        if (!k) {
            // (It can be so at every frame for as long as another program holds the card's memory.)
            if (const auto now = std::chrono::steady_clock::now(); !submit_refused_ || now - *submit_refused_ >= std::chrono::minutes(1)) {
                submit_refused_ = now;
                qilin::log_error("qilin: %s has no memory for a frame's work just now: trying again for %d seconds (said once a minute)\n",
                                 device_name_.c_str(), kTries / 20);
            }
            wait_idle();
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        r = vkQueueSubmit2(queue_, 1, &info, fence);
    }
    check(r, "vkQueueSubmit2");
}

// The image acquire_early took isn't wanted (the swapchain is made again):
// its semaphore will be signalled, and a semaphore must be waited on before
// it's signalled again, so a submission of nothing waits on it.
void VulkanPresenter::drop_early_image() {
    if (early_index_ < 0) return;
    VkSemaphoreSubmitInfo w{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    w.semaphore = early_signal_;
    w.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkSubmitInfo2 info{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    info.waitSemaphoreInfoCount = 1;
    info.pWaitSemaphoreInfos = &w;
    queue_submit(info, VK_NULL_HANDLE);
    check(vkQueueWaitIdle(queue_), "vkQueueWaitIdle");  // the wait has run: the semaphore is free again (a swapchain made again is rare)
    acquire_free_.push_back(early_signal_);
    early_index_ = -1;
    early_signal_ = VK_NULL_HANDLE;
}

// A present's answer. Its wait on the frame's semaphore has run whatever
// the answer (the specification's rule for out of date and a lost surface
// too), so nothing is left signalled.
void VulkanPresenter::presented(VkResult shown) {
    if (shown == VK_SUCCESS || shown == VK_SUBOPTIMAL_KHR) {
        if (const std::string said = show_watch_.shown(std::chrono::steady_clock::now()); !said.empty()) qilin::log_error("qilin: window: %s\n", said.c_str());
    } else {
        not_shown("a present was answered " + vk_result_text(shown));
    }
    if (shown != VK_SUCCESS) swap_why_ = vk_result_text(shown);
    if (shown == VK_ERROR_SURFACE_LOST_KHR) {
        surface_lost_ = swap_stale_ = true;
    } else if (shown == VK_ERROR_OUT_OF_DATE_KHR) {
        swap_stale_ = true;
    } else if (shown == VK_SUBOPTIMAL_KHR) {
        surface_losses_ = 0;
        suboptimal();
    } else {
        check(shown, "vkQueuePresentKHR");
        surface_losses_ = 0;
        if (!acquired_suboptimal_) suboptimal_remakes_ = 0;
    }
}

void VulkanPresenter::not_shown(const std::string& why) {
    if (const std::string said = show_watch_.missed(std::chrono::steady_clock::now(), why); !said.empty())
        qilin::log_error("qilin: window: %s\n", said.c_str());
}

void VulkanPresenter::suboptimal() {
    if (suboptimal_remakes_ >= 3) return;  // it stays so: used as it is
    ++suboptimal_remakes_;
    swap_stale_ = true;
}

// The window's surface is gone: the swapchain on it is destroyed and both
// are made again from the window (make_swapchain follows). An image taken
// early is given up first; its acquire succeeded, so its semaphore is still
// signalled and waited on.
// False while the window has none to give: on Android the app going to the
// background takes it away, often before this side has heard of it (SDL
// waits for that with OpenGL only), and gives another on the way back. The
// frames meanwhile aren't shown, and each asks again; half a minute of asking
// ends the run.
bool VulkanPresenter::recreate_surface() {
    if (surface_) {
        const auto at = std::chrono::steady_clock::now();
        // Seconds since the last try mean the window was minimized or the PC
        // slept in between: that time isn't of trying again (a PC put to sleep as
        // its display went off ended the run at the first loss after waking).
        if (at - surface_made_ > std::chrono::seconds(5)) surface_losses_ = 0;
        if (!surface_losses_++) losing_since_ = at;
        if (surface_losses_ > 5) {
            if (at - losing_since_ > std::chrono::seconds(30))
                fatal("the window's surface (lost again and again for half a minute)", VK_ERROR_SURFACE_LOST_KHR);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));  // (not at once again: the display needs its time)
        }
        if (surface_losses_ <= 5) qilin::log_error("qilin: Vulkan: the window's surface was lost; making it again\n");
        if (surface_losses_ == 6) qilin::log_error("qilin: Vulkan: the window's surface keeps being lost: trying for half a minute\n");
    }
    drop_early_image();
    check(vkDeviceWaitIdle(device_), "vkDeviceWaitIdle");
    for (VkImageView v : swap_views_) vkDestroyImageView(device_, v, nullptr);
    swap_views_.clear();
    swap_images_.clear();
    if (swapchain_) vkDestroySwapchainKHR(device_, swapchain_, nullptr);
    swapchain_ = VK_NULL_HANDLE;
    swap_extent_ = swap_asked_ = {};
    if (surface_) vkDestroySurfaceKHR(instance_, surface_, nullptr);
    std::string error;
    g_surface_replaced.store(false);  // (one that comes from here on is another)
    surface_ = VkSurfaceKHR(config_.surface.create(instance_, &error));
    VkBool32 presents = VK_FALSE;
    if (surface_ && (surfaces_to_lose() > 0 ? (--surfaces_to_lose(), VK_ERROR_SURFACE_LOST_KHR)
                                            : vkGetPhysicalDeviceSurfaceSupportKHR(gpu_, queue_family_, surface_, &presents)) == VK_ERROR_SURFACE_LOST_KHR) {
        // Gone again already (an app left as it comes back): another is asked for at the next picture. (It ended the game.)
        qilin::log_error("qilin: Vulkan: the window's new surface was lost at once\n");
        vkDestroySurfaceKHR(instance_, surface_, nullptr);
        surface_ = VK_NULL_HANDLE;
    }
    if (surface_ && std::exchange(surface_elsewhere(), false)) presents = VK_FALSE;
    // (A driver being updated, a remote session taking the desktop over.
    // After a break, the game still in the background, the time starts anew.)
    if (const auto gone = surface_ ? std::chrono::steady_clock::duration::max() : surface_gone_.failed(std::chrono::steady_clock::now());
        gone < std::chrono::seconds(30)) {
        if (gone.count() == 0)
            qilin::log_error("qilin: Vulkan: the window has no surface to give yet%s%s: trying for half a minute\n", error.empty() ? "" : ": ", error.c_str());
        return false;
    }
    if (surface_ && !presents) {
        // The window went to a screen another graphics card drives (a laptop's
        // own chip and its big card, a monitor on each): that card may show it.
        // All is made again, as after a lost device, on a card that can. (This
        // one is well: it isn't asked for a fault, and its pipelines are saved.)
        const std::string text = "Vulkan: " + device_name_ + " can't show the window on the screen it is on now";
        if (t_catches != Catches::None) throw DeviceLost{text, true};
        stop_run(text);
    }
    if (!surface_) {
        std::fflush(stdout);
        qilin::log_error("qilin: Vulkan: the window's surface was lost and can't be made again on %s%s%s\n", device_name_.c_str(),
                     error.empty() ? "" : ": ", error.c_str());
        give_up();
    }
    surface_lost_ = false;
    surface_gone_.worked();
    swap_stale_ = true;
    surface_made_ = std::chrono::steady_clock::now();
    return true;
}

VkSemaphore VulkanPresenter::take_acquire_semaphore() {
    if (!acquire_free_.empty()) {
        const VkSemaphore sem = acquire_free_.back();
        acquire_free_.pop_back();
        return sem;
    }
    VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkSemaphore sem = VK_NULL_HANDLE;
    check(vkCreateSemaphore(device_, &info, nullptr, &sem), "vkCreateSemaphore");
    return sem;
}

bool VulkanPresenter::acquire_early() {
    if (!surface_ || !swapchain_ || swap_stale_ || surface_lost_ || early_index_ >= 0) return false;
    uint32_t w = 0, h = 0;
    if (config_.surface.size) config_.surface.size(&w, &h);
    if (w != swap_asked_.width || h != swap_asked_.height) return false;  // the next present makes the swapchain again
    uint32_t index = 0;
    const CardWait waited(costs_);
    if (!last_shown(kShownWaitNs)) return false;
    const VkSemaphore sem = take_acquire_semaphore();
    const VkResult got = vkAcquireNextImageKHR(device_, swapchain_, acquire_starved_ ? kStarvedWaitNs : kAcquireWaitNs, sem, VK_NULL_HANDLE, &index);
    if (got == VK_ERROR_OUT_OF_DATE_KHR || got == VK_ERROR_SURFACE_LOST_KHR || got == VK_TIMEOUT || got == VK_NOT_READY) {
        acquire_free_.push_back(sem);  // nothing was acquired: it won't be signalled
        acquire_starved_ = got == VK_TIMEOUT || got == VK_NOT_READY;
        if (got == VK_ERROR_SURFACE_LOST_KHR) surface_lost_ = true;
        if (got == VK_ERROR_OUT_OF_DATE_KHR || got == VK_ERROR_SURFACE_LOST_KHR) swap_stale_ = true;
        return false;  // (no image in time: the present asks again)
    }
    acquire_starved_ = false;
    acquired_suboptimal_ = got == VK_SUBOPTIMAL_KHR;
    if (got == VK_SUBOPTIMAL_KHR) suboptimal();
    else check(got, "vkAcquireNextImageKHR");
    early_index_ = index;
    early_signal_ = sem;
    return true;
}

// The shaders made since the last time, written to the disk at a moment when
// that isn't felt (save_moment.hpp).
void VulkanPresenter::save_when_due(bool resting) {
    if (saver_.failed.exchange(false)) {
        // Again in a minute: on a full disk the whole cache was written
        // again every 5 s.
        ++unsaved_pipelines_;
        last_pipeline_ = std::chrono::steady_clock::now() + std::chrono::seconds(55);
    }
    if (!unsaved_pipelines_) return unsaved_since_.reset();
    const auto now = std::chrono::steady_clock::now();
    if (!unsaved_since_) unsaved_since_ = now;
    if (!shaders_due(resting, now - last_pipeline_, now - *unsaved_since_)) return;
    unsaved_since_.reset();
    if (!saver_.worker.joinable()) return save_pipeline_cache();
    {
        std::lock_guard<std::mutex> hold(saver_.lock);
        saver_.wanted = true;
    }
    saver_.wake.notify_one();  // on the saver's thread
    unsaved_pipelines_ = 0;
}

// The frame's images as Targets; false, with the reason, for what can't be one.
bool VulkanPresenter::take(const Frame& frame, std::string* why) {
    if (!frame.image || !frame.width || !frame.height || !frame.scale_x || !frame.scale_y) return *why = "a frame without an image or a size", false;
    if (frame.width > max_image_2d_ || frame.height > max_image_2d_) return *why = "a frame larger than the device's images", false;
    if (frame.width % frame.scale_x || frame.height % frame.scale_y) return *why = "a frame that isn't its scale times the game's size", false;
    Target color;
    color.image = handle<VkImage>(frame.image), color.view = handle<VkImageView>(frame.view);
    color.format = VkFormat(frame.format), color.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    color.width = frame.width, color.height = frame.height, color.sx = frame.scale_x, color.sy = frame.scale_y;
    color.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(gpu_, color.format, &fp);
    if (aspects_of(color.format) != VK_IMAGE_ASPECT_COLOR_BIT || !(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT))
        return *why = "a frame of Vulkan's format " + std::to_string(frame.format) + ", which can't be copied from", false;
    Target depth;
    if (frame.depth_image && frame.depth_view) {
        depth.image = handle<VkImage>(frame.depth_image), depth.depth_view = handle<VkImageView>(frame.depth_view);
        depth.format = VkFormat(frame.depth_format), depth.aspect = aspects_of(depth.format);
        depth.width = frame.width, depth.height = frame.height;
        depth.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    }
    scene_color_ = color, scene_depth_ = depth;
    scene_motion_ = handle<VkImageView>(frame.motion_view), scene_cover_ = handle<VkImageView>(frame.cover_view);
    // (Another size than the scene was asked for at: not FSR 3's.)
    if (scene_.width > color.width || scene_.height > color.height) scene_.active = false, scene_.reset = true;
    return true;
}

// The game renderer's images in the layouts they came in, in the command
// buffer that used them: whatever is submitted after may use them.
void VulkanPresenter::give_back() {
    if (holding_) return;
    const auto home = [this](Target& t, VkImageLayout layout) {
        if (t.image && t.layout != layout) record(), transition(t, layout);
        t = {};
    };
    home(scene_color_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    home(scene_depth_, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
    if (again_ && frame_.image && frame_.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
        record(), transition(frame_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

// The frame as it is, where its image can be kept; else into this side's own, whatever its format's order.
void VulkanPresenter::copy_frame(const Frame& frame) {
    Target& from = scene_color_;
    config_.width = from.width / from.sx, config_.height = from.height / from.sy;
    config_.scale_x = from.sx, config_.scale_y = from.sy;
    if (refused_texels_ && uint64_t(from.width) * from.height < refused_texels_) try_again();
    const VkFormat own = ten_bits(from.format) ? from.format : VK_FORMAT_B8G8R8A8_UNORM;
    const bool kept = frame.again && from.view && from.format == own;
    if (again_ || kept) {
        if (!again_ && frame_.image) dead_targets_.push_back(frame_);
        frame_ = {}, again_ = nullptr;
    }
    if (kept) {
        frame_ = std::exchange(from, {}), again_ = frame.again;
        return;
    }
    if (frame_.width != from.width || frame_.height != from.height || frame_.format != own) {
        if (frame_.image) dead_targets_.push_back(frame_), frame_ = {};
        frame_ = create_image(own,
                              VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                              VK_IMAGE_ASPECT_COLOR_BIT, from.width, from.height);
    }
    frame_.sx = from.sx, frame_.sy = from.sy;
    record();
    count_copy(frame_);
    transition(from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    transition(frame_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageBlit blit{};
    blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = blit.dstOffsets[1] = {int32_t(from.width), int32_t(from.height), 1};
    if (from.format == frame_.format) {
        VkImageCopy copy{};
        copy.srcSubresource = copy.dstSubresource = blit.srcSubresource;
        copy.extent = {from.width, from.height, 1};
        vkCmdCopyImage(cmd_, from.image, from.layout, frame_.image, frame_.layout, 1, &copy);
    } else {
        vkCmdBlitImage(cmd_, from.image, from.layout, frame_.image, frame_.layout, 1, &blit, VK_FILTER_NEAREST);
    }
}

// A scene drawn small for FSR 3 that no depth came with: enlarged as it is.
void VulkanPresenter::spread_scene() {
    record();
    count_copy(frame_);
    transition(scene_color_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    transition(frame_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageBlit blit{};
    blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {int32_t(std::min(scene_.width, frame_.width)), int32_t(std::min(scene_.height, frame_.height)), 1};
    blit.dstOffsets[1] = {int32_t(frame_.width), int32_t(frame_.height), 1};
    vkCmdBlitImage(cmd_, scene_color_.image, scene_color_.layout, frame_.image, frame_.layout, 1, &blit, VK_FILTER_LINEAR);
}

void VulkanPresenter::end_scene(const Frame& frame, const SceneEnd& s) {
    std::string why;
    if (!take(frame, &why) || !scene_color_.view || !scene_depth_.image) {
        if (why.empty()) why = "a scene without its depth, or its images' views";
        if (std::exchange(told_, why) != why) qilin::log_error("qilin: FSR 3 can't take the scene: %s\n", why.c_str());
        scene_color_ = scene_depth_ = {};
        return;
    }
    scene_.asked = true;
    if (scene_.active && !scene_.ended) finish_scene(&s);
    submit();
}

void VulkanPresenter::present(const Frame& frame, bool shown) {
    if (pretend_loss()) fatal("QILIN_LOSE_DEVICE", VK_ERROR_DEVICE_LOST);
    save_when_due(false);
    std::string why;
    if (!take(frame, &why)) {
        if (std::exchange(told_, why) != why) qilin::log_error("qilin: the picture can't be shown: %s\n", why.c_str());
        return;
    }
    const bool scene_open = scene_.active && !scene_.ended;
    const bool finishable = scene_open && scene_color_.view && scene_depth_.image;
    if (finishable) finish_scene(nullptr);  // the game's side said nothing: no motion known
    const bool spread = scene_open && !finishable;
    copy_frame(spread ? Frame{} : frame);  // (a spread one needs the copy)
    if (spread) spread_scene();
    fg_pair_ = false;
    const bool between = std::exchange(fg_due_, false) && surface_ && shown && scene_depth_.image;
    if (between) make_frame_between();
    if ((surface_ || surface_lost_) && shown) show(frame_);  // (show makes a lost one again)
    else submit();
    drop_unused_images();
    start_scene();
    if (follows() && frames_ - follow_frame_ > kReadbackFrames) {
        wait_idle();
        for (Following& f : following_) drop_following(f);
    }
    slot_count_ = scene_.active ? kSlots : follows() ? 4 : 3;  // (a film's picture is a submission of its own)
    ++frames_;
    if (readback_ && frames_ - readback_frame_ > kReadbackFrames) drop_readback();
}

void VulkanPresenter::present_again() {
    save_when_due(true);  // (the settings menu's: the game waits under it)
    if ((!surface_ && !surface_lost_) || !frame_ready()) return;
    fg_pair_ = false;
    show(frame_);
}

// FSR 1's, SMAA's and FSR 3's images go once the option is off: each is as
// large as the window or the render resolution (FSR 3 has dozens), and they
// stayed until the game ended. The pipelines stay, so turning one on again
// makes only the images. After the present: nothing being recorded reads them.
void VulkanPresenter::drop_unused_images() {
    const bool fsr = !picture_.fsr && fsr_images_[0].image, smaa = !picture_.smaa && smaa_images_[0].image;
    // (Or turned off for want of memory: what one had made goes to the rest.)
    const bool fsr3 = !(picture_.fsr3 && fsr3_ready_) && fsr3_.has_images();
    const bool between = !(picture_.fsr3 && picture_.fsr3_fg && fsr3_ready_ && fg_ready_) && fg_hudless_.image;
    if (!fsr && !smaa && !fsr3 && !between) return;
    submit();
    wait_idle();  // a frame on its way may still read them
    const auto drop = [this](Target& t) { destroy_target(t), t = {}; };
    if (fsr)
        for (Target& t : fsr_images_) drop(t);
    if (smaa)
        for (Target& t : smaa_images_) drop(t);
    if (fsr3) fsr3_.drop_images(), fsr3_upscale_release();
    if (between) {
        for (Target* t : {&fg_hudless_, &fg_with_hud_, &fg_out_}) drop(*t);
        fsr3_fg_release();
        fg_due_ = false;
    }
}

// The read-back buffer given up some seconds after its last use: a
// screenshot at 4x left 25 MB of it (55 at 4K) for the rest of the run.
void VulkanPresenter::drop_readback() {
    wait_idle();
    vkDestroyBuffer(device_, readback_, nullptr);
    vkFreeMemory(device_, readback_memory_, nullptr);
    readback_ = VK_NULL_HANDLE, readback_memory_ = VK_NULL_HANDLE, readback_size_ = 0;
}

// The swapchain for a drawable of width × height pixels: images the frame is
// copied into (8-bit UNORM, as the frame buffers, so the copy changes no
// value), and the present mode with the least latency that doesn't tear:
// MAILBOX where there is one, FIFO (always there) otherwise. The game paces
// itself, so either works.
bool VulkanPresenter::make_swapchain(uint32_t width, uint32_t height) {
    if (surface_lost_ && !recreate_surface()) return false;
    VkSurfaceCapabilitiesKHR caps{};
    if (const VkResult asked = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu_, surface_, &caps); asked == VK_ERROR_SURFACE_LOST_KHR) {
        surface_lost_ = true;  // made again at the next frame; this one isn't shown
        return false;
    } else if (asked == VK_ERROR_DEVICE_LOST) {
        check(asked, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    } else if (asked != VK_SUCCESS) {
        // While the screen changes mode (full screen, HDR, a monitor unplugged)
        // a driver may have no answer: asked again at the next frame, for ten
        // seconds, as for a swapchain it refuses below.
        if (swapchain_refused_.failed(std::chrono::steady_clock::now()) > std::chrono::seconds(10)) fatal("vkGetPhysicalDeviceSurfaceCapabilitiesKHR", asked);
        swap_why_ = vk_result_text(asked);
        swap_stale_ = true;
        not_shown("asked for its size, the driver answered " + swap_why_);
#if defined(__ANDROID__)
        surface_lost_ = true;  // (as for a refused swapchain, below)
#endif
        return false;
    }
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX) {  // the window takes its size from the swapchain (Wayland)
        extent.width = std::clamp(width, caps.minImageExtent.width, caps.maxImageExtent.width);
        extent.height = std::clamp(height, caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    if (extent.width == 0 || extent.height == 0) {  // minimised
        show_watch_.idle();
        return false;
    }
    // Drawn into, which every surface's images can be. Nothing else is asked for where that will do: a phone's or a
    // Mac's images then keep their compression, or go to the screen as they are.
    present_pass_ = (caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0;
    if (!present_pass_ && !(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        qilin::log_error("qilin: Vulkan: the window's images can't be drawn or copied into on %s\n", device_name_.c_str());
        give_up();
    }

    {
        // Looked at each time: a window moved to another screen, or HDR
        // switched on, can take the format in use away.
        uint32_t count = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(gpu_, surface_, &count, nullptr);
        std::vector<VkSurfaceFormatKHR> formats(count);
        vkGetPhysicalDeviceSurfaceFormatsKHR(gpu_, surface_, &count, formats.data());
        formats.resize(count);
        // (No answer, as from a surface just lost: the one in use, and the
        // swapchain's own answer says what's wrong.)
        if (formats.empty() && swap_format_ != VK_FORMAT_UNDEFINED) formats.push_back({swap_format_, swap_space_});
        const auto chosen = choose_surface_format(formats, {swap_format_, swap_space_}, [&](VkFormat f) {
            VkFormatProperties fp{};
            vkGetPhysicalDeviceFormatProperties(gpu_, f, &fp);
            return (fp.optimalTilingFeatures & (present_pass_ ? VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT : VK_FORMAT_FEATURE_BLIT_DST_BIT)) != 0;
        }, picture_.fine_colours);
        if (!chosen) {
            qilin::log_error("qilin: Vulkan: the window has no image format the renderer can draw into\n");
            give_up();
        }
        if (chosen->format != swap_format_ && encodes_srgb(chosen->format))
            qilin::log_error("qilin: the window has only sRGB formats; colours will be lighter than the game's\n");
        if (chosen->colorSpace != swap_space_ && chosen->colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
            qilin::log_error("qilin: the window has only HDR colour spaces; colours will be off (turn HDR off for this screen)\n");
        swap_format_ = chosen->format, swap_space_ = chosen->colorSpace;
        window_format_ = uint32_t(swap_format_);
    }
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(gpu_, surface_, &n, nullptr);
    std::vector<VkPresentModeKHR> modes(n);
    vkGetPhysicalDeviceSurfacePresentModesKHR(gpu_, surface_, &n, modes.data());
    // Vsync: FIFO, at the display's refresh. Off: MAILBOX (no tearing, the
    // newest frame at each refresh), else IMMEDIATE (may tear), else FIFO.
    auto has = [&](VkPresentModeKHR m) { return std::ranges::find(modes, m) != modes.end(); };
    const VkPresentModeKHR mode = picture_.vsync                       ? VK_PRESENT_MODE_FIFO_KHR
                                  : has(VK_PRESENT_MODE_MAILBOX_KHR)   ? VK_PRESENT_MODE_MAILBOX_KHR
                                  : has(VK_PRESENT_MODE_IMMEDIATE_KHR) ? VK_PRESENT_MODE_IMMEDIATE_KHR
                                                                       : VK_PRESENT_MODE_FIFO_KHR;
    // One more image than the least the surface takes lets the CPU run a
    // frame ahead of the display. With vsync and low latency, the least
    // (two at least): acquiring an image then waits for the display, so at
    // most one finished frame waits to be shown, and the game reads its
    // input just after a refresh. MAILBOX keeps the extra one, to have an
    // image to replace.
    uint32_t count = caps.minImageCount + 1;
    if (mode == VK_PRESENT_MODE_FIFO_KHR && picture_.low_latency) count = std::max(caps.minImageCount, 2u);
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;

    drop_early_image();
    check(vkDeviceWaitIdle(device_), "vkDeviceWaitIdle");  // the old swapchain's images may still be presenting
    VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    info.surface = surface_;
    info.minImageCount = count;
    info.imageFormat = swap_format_;
    info.imageColorSpace = swap_space_;
    info.imageExtent = extent;
    info.imageArrayLayers = 1;
    info.imageUsage = present_pass_ ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
                                                                                           : caps.currentTransform;
    int turns = 0;
#if defined(__ANDROID__)
    // Held on its side a phone's screen wants the picture turned. By the last pass here it costs nothing (turned.hpp).
    if (const int wanted = quarter_turns(caps.currentTransform); wanted > 0 && present_pass_ && !turns_refused_) {
        const VkExtent2D upright = unturned_extent(extent, width, height, VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR, caps.currentTransform, caps.maxImageExtent);
        const VkExtent2D images = turned_extent(upright, wanted);
        if (images.width <= caps.maxImageExtent.width && images.height <= caps.maxImageExtent.height)
            turns = wanted, info.preTransform = caps.currentTransform, extent = upright;
    }
#endif
    if (!turns) extent = unturned_extent(extent, width, height, info.preTransform, caps.currentTransform, caps.maxImageExtent);
    info.imageExtent = turned_extent(extent, turns);
    // (Such a surface answers every present as suboptimal, which is what is
    // wanted here: no swapchain is made again for it.)
    if (info.preTransform != caps.currentTransform) suboptimal_remakes_ = 3;
    info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    for (const VkCompositeAlphaFlagBitsKHR a : {VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
                                                VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR})
        if (caps.supportedCompositeAlpha & a) {
            info.compositeAlpha = a;
            break;
        }
    info.presentMode = mode;
    info.clipped = VK_TRUE;
    info.oldSwapchain = swapchain_;
    VkSwapchainKHR made = VK_NULL_HANDLE;
    if (const VkResult created = vkCreateSwapchainKHR(device_, &info, nullptr, &made); created == VK_ERROR_SURFACE_LOST_KHR) {
        surface_lost_ = true;  // (the old swapchain is retired either way: recreate_surface destroys it)
        return false;
    } else if (created == VK_ERROR_INITIALIZATION_FAILED || created == VK_ERROR_NATIVE_WINDOW_IN_USE_KHR || no_memory(created)) {
        // Some drivers refuse one while the screen changes mode or another
        // program holds it full screen. The old one is retired all the same:
        // it goes, this frame isn't shown, and the next asks again. No memory
        // for a larger window's images: likewise, with what can be made again
        // given up for them (the GPU is idle).
        if (no_memory(created)) {
            for (Target& t : fsr_images_) destroy_target(t), t = {};
        }
        if (turns && !no_memory(created)) turns_refused_ = true;  // (the next try is as it always was)
        if (swapchain_refused_.failed(std::chrono::steady_clock::now()) > std::chrono::seconds(10)) fatal("vkCreateSwapchainKHR", created);
        for (VkImageView v : swap_views_) vkDestroyImageView(device_, v, nullptr);
        swap_views_.clear();
        swap_images_.clear();
        if (swapchain_) vkDestroySwapchainKHR(device_, swapchain_, nullptr);
        swapchain_ = VK_NULL_HANDLE;
#if defined(__ANDROID__)
        // Some makers' loaders answer so for a window that is gone, not with a
        // lost surface: another is asked for.
        if (!no_memory(created)) surface_lost_ = true;
#endif
        return false;
    } else {
        check(created, "vkCreateSwapchainKHR");
    }
    swapchain_refused_.worked();
    if (swapchain_ && extent.width == swap_extent_.width && extent.height == swap_extent_.height && turns == swap_turns_)
        if (const std::string again = show_watch_.made_again(std::chrono::steady_clock::now(), swap_why_); !again.empty())
            qilin::log_error("qilin: window: %s\n", again.c_str());
    if (swapchain_) vkDestroySwapchainKHR(device_, swapchain_, nullptr);
    swapchain_ = made;
    swap_extent_ = extent;
    if (std::exchange(swap_turns_, turns) != turns) qilin::log_out("qilin: the picture is turned for the screen here, by %d degrees\n", turns * 90);
    swap_asked_ = {width, height};
    swap_stale_ = false;

    vkGetSwapchainImagesKHR(device_, swapchain_, &n, nullptr);
    swap_images_.resize(n);
    vkGetSwapchainImagesKHR(device_, swapchain_, &n, swap_images_.data());
    present_id_ = 0, present_misses_ = 0;
    present_paced_ = present_ids_ = present_wait_ext_ && mode == VK_PRESENT_MODE_FIFO_KHR && picture_.vsync && picture_.low_latency && n > 2;
    for (VkImageView v : swap_views_) vkDestroyImageView(device_, v, nullptr);
    swap_views_.clear();
    if (present_pass_)
        for (VkImage im : swap_images_) {
            VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vi.image = im;
            vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vi.format = swap_format_;
            vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkImageView v = VK_NULL_HANDLE;
            check(vkCreateImageView(device_, &vi, nullptr, &v), "vkCreateImageView");
            swap_views_.push_back(v);
        }
    const VkSemaphoreCreateInfo sem{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    while (rendered_.size() < n) {
        VkSemaphore s = VK_NULL_HANDLE;
        check(vkCreateSemaphore(device_, &sem, nullptr, &s), "vkCreateSemaphore");
        rendered_.push_back(s);
    }
    return true;
}

void VulkanPresenter::fit(uint64_t sw, uint64_t sh, int32_t* dx, int32_t* dy, uint64_t* dw, uint64_t* dh) const {
    // The frame's shape on screen: its aspect (4:3, or the window's own for
    // a widened picture), to the nearest pixel. (As thousandths, 16:9 was
    // 1.778: a line was missing on every 16:9 screen, a blended row at the
    // bottom, and 2560x1440's 1439 left room for only twice the 480 lines.)
    const uint64_t fh = config_.height;
    const double aspect = double(std::clamp(picture_.aspect, 0.4f, 6.0f));
    uint64_t w = sw, h = sh;
    if (picture_.scaling != Picture::Scaling::Stretch) {
        const uint64_t whole = std::max<uint64_t>(1, uint64_t(std::llround(double(sh) * aspect)));
        if (whole <= sw) w = whole;  // as wide as the picture or wider: bars at the sides
        else h = std::clamp<uint64_t>(uint64_t(std::llround(double(sw) / aspect)), 1, sh);
        if (picture_.scaling == Picture::Scaling::Integer && h >= fh) {  // whole multiples of the frame's lines
            h = fh * (h / fh);
            // From the aspect itself, rounded: 1333/1000 made twice 640x480
            // 1279 wide, blending one column in each run of texels.
            w = std::min<uint64_t>(sw, std::max<uint64_t>(1, uint64_t(std::llround(double(h) * aspect))));
        }
    }
    *dx = int32_t((sw - w) / 2), *dy = int32_t((sh - h) / 2), *dw = w, *dh = h;
}

// The frame, scaled to fit the window with its shape kept (black bars on the
// sides or above and below), filtered linearly, then presented.
void VulkanPresenter::show(Target& frame) {
    uint32_t w = 0, h = 0;
    if (config_.surface.size) config_.surface.size(&w, &h);
    if (w == 0 || h == 0) return show_watch_.idle(), submit();  // minimised: nothing to show
    if (static bool told = false; (surfaces_to_lose() > 0 || surface_elsewhere()) && swapchain_ && !std::exchange(told, true)) surface_replaced();
    if (g_surface_replaced.exchange(false) && surface_) surface_lost_ = swap_stale_ = true;
    const bool resized = w != swap_asked_.width || h != swap_asked_.height;
    if (resized) suboptimal_remakes_ = 0;  // a new size: a new count
    if (!swapchain_ || swap_stale_ || surface_lost_ || resized)
        if (!make_swapchain(w, h)) {
            if (surface_lost_) not_shown("its surface was lost");
            else if (!swapchain_) not_shown("the driver makes no images for it");
            return submit();
        }
    uint32_t index = 0;
    if (early_index_ >= 0) {  // taken already (acquire_early)
        index = uint32_t(early_index_);
        present_wait_ = early_signal_;
        early_index_ = -1;
        early_signal_ = VK_NULL_HANDLE;
    } else {
        // A bounded wait: a compositor that hands no image back (a window
        // covered or on another desktop, on some) costs this frame's
        // picture, not the game. Nothing was acquired in each of these
        // cases, so the semaphore won't be signalled and goes back.
        const VkSemaphore sem = take_acquire_semaphore();
        // (The frame so far goes to the GPU before a wait for the last one's turn on the display.)
        if (!last_shown(0)) {
            submit();
            const CardWait waited(costs_);
            last_shown(kShownWaitNs);
        }
        std::optional<CardWait> asked(std::in_place, costs_);
        const VkResult got = vkAcquireNextImageKHR(device_, swapchain_, acquire_starved_ ? kStarvedWaitNs : kAcquireWaitNs, sem, VK_NULL_HANDLE, &index);
        asked.reset();
        if (got == VK_ERROR_OUT_OF_DATE_KHR || got == VK_ERROR_SURFACE_LOST_KHR || got == VK_TIMEOUT || got == VK_NOT_READY) {
            acquire_free_.push_back(sem);
            acquire_starved_ = got == VK_TIMEOUT || got == VK_NOT_READY;
            if (got == VK_ERROR_SURFACE_LOST_KHR) surface_lost_ = true;
            if (got == VK_ERROR_OUT_OF_DATE_KHR || got == VK_ERROR_SURFACE_LOST_KHR) swap_stale_ = true;
            swap_why_ = vk_result_text(got);
            not_shown("asked for an image, the display answered " + swap_why_);
#if defined(_WIN32)
            // (Elsewhere a window on another workspace gets none for as long as it's there.)
            if (acquire_starved_ && show_watch_.remake(std::chrono::steady_clock::now())) swap_stale_ = true;
#endif
            return submit();
        }
        acquire_starved_ = false;
        acquired_suboptimal_ = got == VK_SUBOPTIMAL_KHR;
        if (got == VK_SUBOPTIMAL_KHR) suboptimal();
        else check(got, "vkAcquireNextImageKHR");
        present_wait_ = sem;
    }

    int32_t dx = 0, dy = 0;
    uint64_t dw0 = 0, dh0 = 0;
    fit(swap_extent_.width, swap_extent_.height, &dx, &dy, &dw0, &dh0);
    if (present_pass_) return present_through_pass(frame, index, dx, dy, dw0, dh0);

    // Without a pass (images that can only be copied into): a scaled copy, no gamma ramp.
    record();
    transition(frame, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    const VkImage image = swap_images_[index];
    auto barrier = [&](VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 src, VkAccessFlags2 src_access,
                       VkPipelineStageFlags2 dst, VkAccessFlags2 dst_access) {
        VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        b.srcStageMask = src;
        b.srcAccessMask = src_access;
        b.dstStageMask = dst;
        b.dstAccessMask = dst_access;
        b.oldLayout = from;
        b.newLayout = to;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.imageMemoryBarrierCount = 1;
        dep.pImageMemoryBarriers = &b;
        vkCmdPipelineBarrier2(cmd_, &dep);
    };
    // From UNDEFINED: the whole image is written, so what it held doesn't matter.
    barrier(VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, 0,
            VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    const VkClearColorValue black{};
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cmd_, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
    barrier(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);

    const uint64_t fw = frame.width, fh = frame.height, dw = dw0, dh = dh0;
    VkImageBlit blit{};
    blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {int32_t(fw), int32_t(fh), 1};
    blit.dstOffsets[0] = {dx, dy, 0};
    blit.dstOffsets[1] = {dx + int32_t(dw), dy + int32_t(dh), 1};
    vkCmdBlitImage(cmd_, frame.image, frame.layout, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                   picture_.smooth ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
    barrier(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, 0);  // before the semaphore present waits on
    submit(present_wait_, rendered_[index]);
    queue_present(index);
}

void VulkanPresenter::queue_present(uint32_t index) {
    VkPresentInfoKHR info{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    info.waitSemaphoreCount = 1;
    info.pWaitSemaphores = &rendered_[index];
    info.swapchainCount = 1;
    info.pSwapchains = &swapchain_;
    info.pImageIndices = &index;
    const uint64_t id = present_id_ + 1;
    VkPresentIdKHR ids{VK_STRUCTURE_TYPE_PRESENT_ID_KHR};
    ids.swapchainCount = 1;
    ids.pPresentIds = &id;
    if (present_ids_) info.pNext = &ids;
    const VkResult shown = vkQueuePresentKHR(queue_, &info);
    if (shown == VK_SUCCESS || shown == VK_SUBOPTIMAL_KHR) present_id_ = id;
    // Unpaced since a time it wasn't shown (last_shown): looked at now and
    // then, without waiting, and paced again once its frames are.
    if (present_ids_ && !present_paced_ && present_id_ % 32 == 0 && present_id_ > 8 &&
        vkWaitForPresentKHR(device_, swapchain_, present_id_ - 8, 0) == VK_SUCCESS)
        present_paced_ = true, present_misses_ = 0;
    presented(shown);
}

// A card that can't keep up had two pictures waiting beside the one it draws,
// each made of what the player did that much earlier. Its work on the picture
// before the last is waited for: one is drawn while the game makes the next,
// so the card is as busy as before.
void VulkanPresenter::stay_close() {
    const uint64_t before = std::exchange(shown_submissions_, submissions_);
    const Slot* last = nullptr;  // (a fence is done after all that was handed over before it)
    for (uint32_t i = 0; i < kSlots; ++i)
        if (const Slot& s = slots_[i]; s.pending && s.serial <= before && (!last || s.serial > last->serial)) last = &s;
    if (!last || given_up_) return;
    const CardWait waited(costs_);
    if (const VkResult r = vkWaitForFences(device_, 1, &last->fence, VK_TRUE, kCloseWaitNs); r != VK_TIMEOUT) check(r, "vkWaitForFences");
}

bool VulkanPresenter::last_shown(uint64_t timeout_ns) {
    // (With a frame generated between two, both are queued at once, a
    // refresh each: the one before the last is waited for. Only then: with
    // none made, as on the pages, in the menu, after a cut or where the GPU
    // can't, two frames of the game's waited, a refresh more delay.)
    const uint64_t behind = fg_pair_ ? 1 : 0;
    if (!present_paced_ || present_id_ <= behind) return true;
    const VkResult got = vkWaitForPresentKHR(device_, swapchain_, present_id_ - behind, timeout_ns);
    if (got == VK_ERROR_DEVICE_LOST) check(got, "vkWaitForPresentKHR");
    if (got != VK_TIMEOUT) {  // shown, or the swapchain is out of date (the acquire says so)
        present_misses_ = 0;
        return true;
    }
    // A window that isn't shown (covered, on another desktop) may never
    // answer: after three waits that ran out this swapchain goes unpaced,
    // until its frames are shown again (queue_present).
    if (timeout_ns && ++present_misses_ >= 3) present_paced_ = false;
    return false;
}

// ---- Presenting through the gamma ramp
namespace {
// The picture's saturation and colour aid as one 3x3 matrix on its colours
// (its rows, one after another). The aid: what a dichromat
// doesn't see of a colour (it less its simulation, Machado, Oliveira and
// Fernandes 2009 at full severity) is added to the channels that eye does
// tell apart. Greys stay grey through both.
std::array<float, 9> colour_rows(const Picture& p) {
    using M = std::array<std::array<float, 3>, 3>;
    constexpr M one{{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
    auto times = [](const M& a, const M& b) {
        M out{};
        for (size_t i = 0; i < 3; ++i)
            for (size_t j = 0; j < 3; ++j)
                for (size_t k = 0; k < 3; ++k) out[i][j] += a[i][k] * b[k][j];
        return out;
    };
    M m = one;
    const float s = std::isfinite(p.saturation) ? std::clamp(p.saturation, 0.0f, 4.0f) : 1.0f;
    constexpr float luma[3] = {0.299f, 0.587f, 0.114f};
    for (size_t i = 0; i < 3; ++i)
        for (size_t j = 0; j < 3; ++j) m[i][j] = one[i][j] * s + luma[j] * (1 - s);
    if (p.colour_aid != Picture::ColourAid::Off) {
        constexpr M seen[3] = {{{{0.152286f, 1.052583f, -0.204868f}, {0.114503f, 0.786281f, 0.099216f}, {-0.003882f, -0.048116f, 1.051998f}}},
                               {{{0.367322f, 0.860646f, -0.227968f}, {0.280085f, 0.672501f, 0.047413f}, {-0.011820f, 0.042940f, 0.968881f}}},
                               {{{1.255528f, -0.076749f, -0.178779f}, {-0.078411f, 0.930809f, 0.147602f}, {0.004733f, 0.691367f, 0.303900f}}}};
        constexpr M red_green{{{0, 0, 0}, {0.7f, 1, 0}, {0.7f, 0, 1}}}, blue_yellow{{{1, 0, 0.7f}, {0, 1, 0.7f}, {0, 0, 0}}};
        M lost = one;
        const M& sees = seen[size_t(p.colour_aid) - 1];
        for (size_t i = 0; i < 3; ++i)
            for (size_t j = 0; j < 3; ++j) lost[i][j] -= sees[i][j];
        M aid = times(p.colour_aid == Picture::ColourAid::Tritanopia ? blue_yellow : red_green, lost);
        const float strength = std::clamp(p.colour_aid_strength, 0.0f, 1.0f);
        for (auto& row : aid)
            for (float& v : row) v *= strength;
        for (size_t i = 0; i < 3; ++i) aid[i][i] += 1;
        m = times(aid, m);
    }
    if (p.sepia > 0) {
        const float much = std::min(p.sepia, 1.0f);
        constexpr float brown[3] = {1.07f, 0.97f, 0.78f};
        M old{};
        for (size_t i = 0; i < 3; ++i)
            for (size_t j = 0; j < 3; ++j) old[i][j] = one[i][j] * (1 - much) + brown[i] * luma[j] * much;
        m = times(old, m);
    }
    if (p.warmth != 0) {  // (A white as bright as it was.)
        const float w = std::clamp(p.warmth, -1.0f, 1.0f);
        std::array<float, 3> lamp{1 + 0.18f * w, 1 + 0.02f * w, 1 - 0.28f * w};
        const float bright = luma[0] * lamp[0] + luma[1] * lamp[1] + luma[2] * lamp[2];
        for (size_t i = 0; i < 3; ++i)
            for (float& v : m[i]) v *= lamp[i] / bright;
    }
    std::array<float, 9> rows{};
    for (size_t i = 0; i < 3; ++i)
        for (size_t j = 0; j < 3; ++j) rows[i * 3 + j] = m[i][j];
    return rows;
}

// The frame, filtered, then each channel through its table (texel i at (i + 0.5) / 256).
// The frame (width × height) scaled into the window: sharp bilinear. Each
// window pixel samples the frame at its own position, moved towards the
// nearest texel centre so that whole texels come out as solid blocks and
// only the window pixels across a texel edge blend the two (by how much of
// the pixel each covers); at whole-number scales that is nearest-neighbour,
// at others no texel is wider than its neighbours by a pixel, and nothing
// is blurred. Then each channel through the gamma ramp.
// width × height: the frame image's size (sharp scaling snaps to its
// texels); lines: the game's frame lines (the CRT's scanlines).
// Made for the picture's settings: smooth (the frame sampled at the
// window pixel's own position, bilinear, as FSR's output, already the
// shown size, is) or sharp; the CRT's code only with the CRT look. Each
// window pixel then runs only what it shows: a sharp, plain picture is
// half the generic shader's instructions (63 of 129), a smooth one a fifth.
// taps_x, taps_y: how many places across and down a window pixel the frame
// is sampled at, averaged, where it is shown smaller than it's drawn (one
// bilinear sample then misses texels: at a render resolution above the
// window's, thin lines came and went as things moved); 1 where it isn't.
// coloured: through the colour matrix before the ramp (colour_rows), its rows
// in a uniform block: a slider that moves makes no shader. A picture without
// one runs nothing for it.
// ramped: through the gamma ramp, three more samples a pixel, each at a place
// the last gave. Without (a ramp that changes nothing) the window's format
// rounds as its table did.
// managed: then for the screen's own red, green and blue, by the light of each (rows after the colour matrix's). Greys
// stay as they are.
// sideways: the picture lies on its side in the window's images (turned.hpp): along its rows is down there.
// levels: the window's for a channel, where the frame has more: what lies between two is rounded up in as many of the
// pixels as it is nearer to the upper one, which ones by a sequence that spreads them evenly. 0: the nearer.
std::vector<uint32_t> present_fs(uint32_t width, uint32_t height, uint32_t lines, bool smooth, bool crt, uint32_t taps_x = 1,
                                 uint32_t taps_y = 1, bool coloured = false, bool ramped = true, bool managed = false, uint32_t levels = 0,
                                 bool sideways = false) {
    namespace op = spv::op;
    namespace glsl = spv::glsl;
    spv::Builder b{spv::Stage::Fragment};
    const spv::Id f = b.t_float(), v2 = b.t_vec(2), v4 = b.t_vec(4), s2 = b.t_sampler2d();
    const spv::Id in = b.input(v4, 0);
    std::vector<spv::Id> io{in};
    const spv::Id uv = b.load(v4, in);
    const spv::Id frame = b.load(s2, b.sampler(s2, 0, 0)), ramp = ramped ? b.load(s2, b.sampler(s2, 0, 1)) : 0;
    const uint16_t along_x = sideways ? op::DPdy : op::DPdx, along_y = sideways ? op::DPdx : op::DPdy;
    auto axis = [&](uint32_t k, float size, uint16_t deriv) {
        const spv::Id texel = b.op(op::FMul, f, {b.extract(f, uv, k), b.c_float(size)});
        // Window pixels per texel along this axis, at least 1.
        const spv::Id per_pixel = b.ext(glsl::FAbs, f, {b.op(deriv, f, {texel})});
        const spv::Id scale = b.ext(glsl::FMax, f, {b.op(op::FDiv, f, {b.c_float(1), b.ext(glsl::FMax, f, {per_pixel, b.c_float(1e-6f)})}), b.c_float(1)});
        const spv::Id base = b.ext(glsl::Floor, f, {texel});
        const spv::Id centre = b.op(op::FSub, f, {b.op(op::FSub, f, {texel, base}), b.c_float(0.5f)});
        const spv::Id range = b.op(op::FSub, f, {b.c_float(0.5f), b.op(op::FDiv, f, {b.c_float(0.5f), scale})});
        const spv::Id held = b.ext(glsl::FClamp, f, {centre, b.op(op::FNegate, f, {range}), range});
        const spv::Id moved = b.op(op::FAdd, f, {b.op(op::FMul, f, {b.op(op::FSub, f, {centre, held}), scale}), b.c_float(0.5f)});
        return b.op(op::FDiv, f, {b.op(op::FAdd, f, {base, moved}), b.c_float(size)});
    };
    spv::Id frag_coord = 0;
    if (crt || levels) io.push_back(frag_coord = b.builtin_var(spv::Storage::Input, v4, spv::builtin::FragCoord));
    spv::Id c = 0;
    if (taps_x * taps_y <= 1) {
        const spv::Id at = smooth ? b.shuffle(v2, uv, uv, {0, 1})
                                  : b.op(op::CompositeConstruct, v2, {axis(0, float(width), along_x), axis(1, float(height), along_y)});
        c = b.op(op::ImageSampleImplicitLod, v4, {frame, at});
    } else {
        // Along each axis, the places: evenly over the window pixel where
        // the frame is shrunk, else the one above.
        auto places = [&](uint32_t k, uint32_t taps, float size, uint16_t deriv) {
            std::vector<spv::Id> out;
            const spv::Id middle = b.extract(f, uv, k);
            if (taps <= 1) {
                out.push_back(smooth ? middle : axis(k, size, deriv));
                return out;
            }
            const spv::Id across = b.op(deriv, f, {middle});
            for (uint32_t i = 0; i < taps; ++i)
                out.push_back(b.op(op::FAdd, f, {middle, b.op(op::FMul, f, {across, b.c_float((float(i) + 0.5f) / float(taps) - 0.5f)})}));
            return out;
        };
        const std::vector<spv::Id> xs = places(0, taps_x, float(width), along_x), ys = places(1, taps_y, float(height), along_y);
        for (const spv::Id y : ys)
            for (const spv::Id x : xs) {
                const spv::Id one = b.op(op::ImageSampleImplicitLod, v4, {frame, b.op(op::CompositeConstruct, v2, {x, y})});
                c = c ? b.op(op::FAdd, v4, {c, one}) : one;
            }
        c = b.op(op::FMul, v4, {c, b.splat(b.c_float(1.0f / float(xs.size() * ys.size())))});
    }
    // A CRT: each of the frame's lines lit across its middle and dark at its
    // edges (by `scanlines`), and the window's columns through red, green and
    // blue phosphor stripes in turn (by `mask`), brightened back to the
    // frame's average level. Its settings come in as the vertices' second
    // attribute (crt, the mix towards it, is 1).
    if (crt) {
        const spv::Id params_in = b.input(v4, 1);
        b.decorate(params_in, spv::deco::Flat);
        io.push_back(params_in);
        const spv::Id params = b.load(v4, params_in);
        const spv::Id mix = b.extract(f, params, 1), scanlines = b.extract(f, params, 2), mask = b.extract(f, params, 3);
        const spv::Id line = b.op(op::FSub, f, {b.ext(glsl::Fract, f, {b.op(op::FMul, f, {b.extract(f, uv, 1), b.c_float(float(lines))})}), b.c_float(0.5f)});
        const spv::Id d2 = b.op(op::FMul, f, {b.c_float(4), b.op(op::FMul, f, {line, line})});
        const spv::Id scan = b.op(op::FSub, f, {b.c_float(1), b.op(op::FMul, f, {scanlines, d2})});
        const spv::Id coord = b.load(v4, frag_coord);
        const spv::Id column = b.op(op::FSub, f, {b.extract(f, coord, sideways ? 1 : 0), b.c_float(0.5f)});
        const spv::Id third = b.op(op::FMul, f, {column, b.c_float(1.0f / 3.0f)});
        const spv::Id phase = b.op(op::FMul, f, {b.ext(glsl::Fract, f, {third}), b.c_float(3)});  // 0, 1, 2
        auto stripe = [&](float k) {  // 1 on its own column, 1 − mask on the others
            const spv::Id on = b.ext(glsl::FClamp, f, {b.op(op::FSub, f, {b.c_float(1), b.ext(glsl::FAbs, f, {b.op(op::FSub, f, {phase, b.c_float(k)})})}), b.c_float(0), b.c_float(1)});
            return b.op(op::FAdd, f, {b.op(op::FSub, f, {b.c_float(1), mask}), b.op(op::FMul, f, {mask, on})});
        };
        const spv::Id level = b.op(op::FMul, f, {b.op(op::FSub, f, {b.c_float(1), b.op(op::FDiv, f, {scanlines, b.c_float(3)})}),
                                                 b.op(op::FSub, f, {b.c_float(1), b.op(op::FMul, f, {mask, b.c_float(2.0f / 3.0f)})})});
        const spv::Id gain = b.op(op::FDiv, f, {scan, b.ext(glsl::FMax, f, {level, b.c_float(0.05f)})});
        const spv::Id tv = b.vec4(b.op(op::FMul, f, {b.extract(f, c, 0), b.op(op::FMul, f, {gain, stripe(0)})}),
                                  b.op(op::FMul, f, {b.extract(f, c, 1), b.op(op::FMul, f, {gain, stripe(1)})}),
                                  b.op(op::FMul, f, {b.extract(f, c, 2), b.op(op::FMul, f, {gain, stripe(2)})}), b.extract(f, c, 3));
        c = b.ext(glsl::FClamp, v4, {b.ext(glsl::FMix, v4, {c, tv, b.splat(mix)}), b.splat(b.c_float(0)), b.splat(b.c_float(1))});
    }
    const spv::Id rows = coloured || managed ? b.uniform_vec4_array(6, 0, 2) : 0;
    const auto matrix = [&](const std::array<spv::Id, 3>& of, int32_t first) {
        std::array<spv::Id, 3> out{};
        for (uint32_t i = 0; i < 3; ++i) {
            const spv::Id row = b.uniform_vec4(rows, b.c_int(first + int32_t(i)));
            auto part = [&](uint32_t k) { return b.op(op::FMul, f, {b.extract(f, row, k), of[k]}); };
            out[i] = b.ext(glsl::FClamp, f, {b.op(op::FAdd, f, {b.op(op::FAdd, f, {part(0), part(1)}), part(2)}), b.c_float(0), b.c_float(1)});
        }
        return out;
    };
    if (coloured) {
        const auto out = matrix({b.extract(f, c, 0), b.extract(f, c, 1), b.extract(f, c, 2)}, 0);
        c = b.vec4(out[0], out[1], out[2], b.c_float(1));
    }
    // (Without the CRT, c is the frame's texel, in 0..1 as its UNORM format
    // holds it: the clamp the CRT's sum needs has nothing to do.)
    auto through = [&](uint32_t k) {
        const spv::Id x = b.op(op::FAdd, f, {b.op(op::FMul, f, {b.extract(f, c, k), b.c_float(255.0f / 256.0f)}), b.c_float(0.5f / 256.0f)});
        const spv::Id pos = b.op(op::CompositeConstruct, v2, {x, b.c_float(0.5f)});
        return b.extract(f, b.op(op::ImageSampleImplicitLod, v4, {ramp, pos}), k);
    };
    const spv::Id out = b.output(v4, 0);
    io.push_back(out);
    std::array<spv::Id, 3> shown{};
    for (uint32_t k = 0; k < 3; ++k) shown[k] = ramped ? through(k) : b.extract(f, c, k);
    if (managed) {
        constexpr float kScreen = 2.2f;  // (a screen's light for a level)
        // (Never of less than nothing: a colour the screen hasn't got, or a contrast past black.)
        const auto power = [&](spv::Id level, float of) { return b.ext(glsl::Pow, f, {b.ext(glsl::FMax, f, {level, b.c_float(0)}), b.c_float(of)}); };
        for (spv::Id& level : shown) level = power(level, kScreen);
        shown = matrix(shown, 3);
        for (spv::Id& level : shown) level = power(level, 1 / kScreen);
    }
    if (levels) {
        const spv::Id place = b.load(v4, frag_coord);
        // (The powers of the plastic number's inverse: no two pixels near each other get near values.)
        const spv::Id along = b.op(op::FAdd, f, {b.op(op::FMul, f, {b.extract(f, place, 0), b.c_float(0.7548776662f)}),
                                                 b.op(op::FMul, f, {b.extract(f, place, 1), b.c_float(0.5698402910f)})});
        const spv::Id off = b.op(op::FMul, f, {b.op(op::FSub, f, {b.ext(glsl::Fract, f, {along}), b.c_float(0.5f)}), b.c_float(0.99f / float(levels))});
        for (spv::Id& level : shown) level = b.op(op::FAdd, f, {level, off});
    }
    b.store(out, b.vec4(shown[0], shown[1], shown[2], b.c_float(1)));
    return b.finish(io);
}
}  // namespace

void VulkanPresenter::set_gamma_ramp(const uint8_t ramp[3][256]) {
    if (gamma_set_ && std::memcmp(gamma_, ramp, sizeof gamma_) == 0) return;
    if (!make_ramp(ramp)) return;  // no memory for a kilobyte: the ramp there is stays, and the next call tries again
    std::memcpy(gamma_, ramp, sizeof gamma_);
    gamma_set_ = true;
}

bool VulkanPresenter::make_ramp(const uint8_t ramp[3][256]) {
    // Each level the game's ramp gives, through the player's settings: the
    // same byte where they are all 1.
    uint8_t levels[256];
    const auto held = [](float v, float least, float most) { return std::isfinite(v) ? std::clamp(v, least, most) : 1.0f; };
    const float gain = held(picture_.brightness, 0.0f, 4.0f), contrast = held(picture_.contrast, 0.0f, 4.0f), power = 1.0f / held(picture_.gamma, 0.1f, 10.0f);
    for (uint32_t i = 0; i < 256; ++i) {
        const float lit = std::clamp((float(i) / 255.0f - 0.5f) * contrast + 0.5f, 0.0f, 1.0f) * gain;
        const float level = std::clamp(lit, 0.0f, 1.0f);
        const float corrected = power == 1.0f ? level : std::pow(level, power);
        levels[i] = uint8_t(std::lround(corrected * 255.0f));
    }
    TextureData t;
    t.width = 256;
    t.height = 1;
    t.rgba.resize(256 * 4);
    for (uint32_t i = 0; i < 256; ++i) {
        t.rgba[i * 4 + 0] = levels[ramp[0][i]];
        t.rgba[i * 4 + 1] = levels[ramp[1][i]];
        t.rgba[i * 4 + 2] = levels[ramp[2][i]];
        t.rgba[i * 4 + 3] = 255;
    }
    const uint32_t id = add_texture(t);
    if (!id && gamma_texture_) return false;
    // (Once one changes something the pass stays made for that: a fade that ends would have it made again in the game.)
    for (uint32_t i = 0; i < 256 * 4; ++i) ramped_ |= i % 4 != 3 && t.rgba[i] != i / 4;
    if (!id) fatal("the gamma ramp", VK_ERROR_OUT_OF_DEVICE_MEMORY);
    if (gamma_texture_) destroy_texture(gamma_texture_);
    gamma_texture_ = id;
    return true;
}

VkPipeline VulkanPresenter::present_pipeline(VkFormat format, bool smooth, bool crt, uint32_t taps_x, uint32_t taps_y, bool sideways) {
    // (The size itself, not the scale: a game's new mode at the same scale
    // left sharp scaling snapping to the old mode's texels.)
    // (And only where the shader looks at it: smooth and plain, one will do for every size.)
    const bool sized = !smooth, lined = crt, coloured = recoloured();
    sideways &= !smooth || crt || taps_x * taps_y > 1;  // (the others don't look)
    const uint32_t levels = !picture_.fine_colours ? 0 : ten_bits(format) ? 1023 : red_byte(format) >= 0 && !encodes_srgb(format) ? 255 : 0;
    PresentPipeline wanted;
    wanted.format = format;
    if (sized) wanted.size[0] = config_.width * config_.scale_x, wanted.size[1] = config_.height * config_.scale_y;
    if (lined) wanted.size[2] = config_.height;
    wanted.variant = uint32_t(smooth) | uint32_t(crt) << 1 | taps_x << 2 | taps_y << 5 | uint32_t(ramped_) << 8 | uint32_t(coloured) << 9 |
                     uint32_t(managed()) << 10 | levels << 11 | uint32_t(sideways) << 21;
    for (auto it = present_pipelines_.begin(); it != present_pipelines_.end(); ++it)
        if (it->format == wanted.format && std::ranges::equal(it->size, wanted.size) && it->variant == wanted.variant) {
            std::rotate(present_pipelines_.begin(), it, it + 1);
            return present_pipelines_.front().pipeline;
        }
    if (!present_set_layout_) {
        VkDescriptorSetLayoutBinding b[3]{};
        for (uint32_t i = 0; i < 3; ++i) {
            b[i].binding = i;
            b[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            b[i].descriptorCount = 1;
            b[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        }
        VkDescriptorSetLayoutCreateInfo sl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        sl.bindingCount = 3;
        sl.pBindings = b;
        check(vkCreateDescriptorSetLayout(device_, &sl, nullptr, &present_set_layout_), "vkCreateDescriptorSetLayout");
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &present_set_layout_;
        check(vkCreatePipelineLayout(device_, &pl, nullptr, &present_layout_), "vkCreatePipelineLayout");
        const std::span<const uint32_t> vs = runtime_spirv::kPresentVertex;
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = vs.size_bytes();
        mi.pCode = vs.data();
        check(vkCreateShaderModule(device_, &mi, nullptr, &present_vertex_), "vkCreateShaderModule");
    }
    // The fragment shader samples the frame at its size, and is made for the settings.
    VkShaderModule fragment = VK_NULL_HANDLE;
    {
        const std::vector<uint32_t> fs = present_fs(wanted.size[0], wanted.size[1], wanted.size[2], smooth, crt, taps_x, taps_y, coloured, ramped_, managed(), levels, sideways);
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = fs.size() * 4;
        mi.pCode = fs.data();
        check(vkCreateShaderModule(device_, &mi, nullptr, &fragment), "vkCreateShaderModule");
    }
    if (present_pipelines_.size() >= kPresentPipelines) {  // a frame on its way may still use it
        wait_idle();
        vkDestroyPipeline(device_, present_pipelines_.back().pipeline, nullptr);
        present_pipelines_.pop_back();
    }
    VkPipelineShaderStageCreateInfo stages[2]{};
    for (int i = 0; i < 2; ++i) {
        stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[i].stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
        stages[i].module = i ? fragment : present_vertex_;
        stages[i].pName = "main";
    }
    const VkVertexInputBindingDescription binding{0, 32, VK_VERTEX_INPUT_RATE_VERTEX};
    const VkVertexInputAttributeDescription attributes[2] = {{0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0}, {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 16}};
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = 1;
    vi.pVertexBindingDescriptions = &binding;
    vi.vertexAttributeDescriptionCount = 2;
    vi.pVertexAttributeDescriptions = attributes;
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState att{};
    att.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &att;
    const VkDynamicState dynamic[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dyn.dynamicStateCount = 2;
    dyn.pDynamicStates = dynamic;
    VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    ri.colorAttachmentCount = 1;
    ri.pColorAttachmentFormats = &format;
    VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    info.pNext = &ri;
    info.stageCount = 2;
    info.pStages = stages;
    info.pVertexInputState = &vi;
    info.pInputAssemblyState = &ia;
    info.pViewportState = &vp;
    info.pRasterizationState = &rs;
    info.pMultisampleState = &ms;
    info.pDepthStencilState = &ds;
    info.pColorBlendState = &cb;
    info.pDynamicState = &dyn;
    info.layout = present_layout_;
    const VkResult made = vkCreateGraphicsPipelines(device_, pipeline_cache_, 1, &info, nullptr, &wanted.pipeline);
    vkDestroyShaderModule(device_, fragment, nullptr);
    check(made, "vkCreateGraphicsPipelines");
    ++unsaved_pipelines_, last_pipeline_ = std::chrono::steady_clock::now();
    present_pipelines_.insert(present_pipelines_.begin(), wanted);
    return wanted.pipeline;
}

// The frame into the window's image `index` at (dx, dy, dw × dh), black
// around it, through the gamma ramp (the identity until the title sets one).
void VulkanPresenter::present_through_pass(Target& frame, uint32_t index, int32_t dx, int32_t dy, uint64_t dw, uint64_t dh) {
    record_present(frame, swap_images_[index], swap_views_[index], swap_format_, swap_extent_, dx, dy, dw, dh, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, true, swap_turns_);
    submit(present_wait_, rendered_[index]);
    queue_present(index);
}

void VulkanPresenter::record_present(Target& frame, VkImage image, VkImageView view, VkFormat format, VkExtent2D extent, int32_t dx, int32_t dy,
                                    uint64_t dw, uint64_t dh, VkImageLayout final_layout, bool with_overlay, int turns) {
    if (!gamma_set_) {
        uint8_t identity[3][256];
        for (int k = 0; k < 3; ++k)
            for (int i = 0; i < 256; ++i) identity[k][i] = uint8_t(i);
        set_gamma_ramp(identity);
    }
    // FSR where the frame is shown larger than it is (not at whole multiples:
    // there it would only blur).
    // (And not where one side is shown smaller, as a stretched picture can be: FSR only enlarges, and reads too few of
    // the texels along that side.)
    const bool fsr = picture_.fsr && picture_.scaling != Picture::Scaling::Integer && dw >= frame.width && dh >= frame.height &&
                     (dw > frame.width || dh > frame.height) &&
                     fsr_ready(uint32_t(dw), uint32_t(dh));
    const bool sharpened = !fsr && !picture_.fsr3 && picture_.sharpening > 0 && fsr_ready(frame.width, frame.height);
    const bool smaa = picture_.smaa && smaa_ready(frame);
    // Sampled as it is (smooth) where FSR made it the shown size, or with smooth pixels and no CRT.
    const bool crt = picture_.look == Picture::Look::Crt, smooth = fsr || (picture_.smooth && !crt);
    // Shown smaller than drawn (a render resolution above the window's): up
    // to four places a window pixel along each axis so every texel counts.
    const auto taps = [&](uint64_t drawn, uint64_t shown) {
        return fsr || !shown || drawn <= shown ? 1u : uint32_t(std::min<uint64_t>((drawn + shown - 1) / shown, 4));
    };
    // Shown as large as it is, a window pixel is one texel: no place between two to work out.
    const bool exact = !crt && (fsr || (dw == frame.width && dh == frame.height));
    const VkPipeline pl = present_pipeline(format, smooth || exact, crt, taps(frame.width, dw), taps(frame.height, dh), (turns & 1) != 0);
    // The vertices first: a full ring submits, which must come before the window's image is touched.
    const float sl = std::clamp(picture_.scanlines, 0.0f, 1.0f), mk = std::clamp(picture_.mask, 0.0f, 1.0f), on = crt ? 1.0f : 0.0f;
    const Place first = upright_place({0, 0}, turns), right = upright_place({2, 0}, turns), down = upright_place({0, 2}, turns);
    const float tri[24] = {-1, -1, first.x, first.y, 0, on, sl, mk, 3, -1, right.x, right.y, 0, on, sl, mk, -1, 3, down.x, down.y, 0, on, sl, mk};
    const VkDeviceSize at = ring_alloc(sizeof tri, 16, tri);
    float rows[24] = {};  // (std140: a vec4 each)
    if (recoloured()) {
        const std::array<float, 9> colours = colour_rows(picture_);
        for (size_t i = 0; i < 9; ++i) rows[i / 3 * 4 + i % 3] = colours[i];
    }
    for (size_t i = 0; i < 9; ++i) rows[12 + i / 3 * 4 + i % 3] = picture_.screen[i];
    const VkDescriptorBufferInfo block{ring_, ring_alloc(sizeof rows, 256, rows), sizeof rows};  // (no card's blocks are further apart)
    record();
    transition(frame, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    Target& smoothed = smaa ? run_smaa(frame) : frame;
    Target& source = fsr ? run_fsr(smoothed) : sharpened ? run_fsr(smoothed, true) : smoothed;
    auto barrier = [&](VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 src, VkAccessFlags2 src_access,
                       VkPipelineStageFlags2 dst, VkAccessFlags2 dst_access) {
        VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        b.srcStageMask = src;
        b.srcAccessMask = src_access;
        b.dstStageMask = dst;
        b.dstAccessMask = dst_access;
        b.oldLayout = from;
        b.newLayout = to;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.imageMemoryBarrierCount = 1;
        dep.pImageMemoryBarriers = &b;
        vkCmdPipelineBarrier2(cmd_, &dep);
    };
    barrier(VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);

    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = descriptor_pool_;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &present_set_layout_;
    VkDescriptorSet set = VK_NULL_HANDLE;
    check(vkAllocateDescriptorSets(device_, &ai, &set), "vkAllocateDescriptorSets");
    SamplerDesc linear, nearest;
    linear.u = linear.v = nearest.u = nearest.v = Address::Clamp;
    linear.anisotropy = nearest.anisotropy = 0;  // the present pass's own: never anisotropic
    nearest.mag = nearest.min = Filter::Nearest;
    // A picture made smaller, larger or smoother has colours between two of the 256 levels: with a brightness, contrast
    // or gamma of the player's, they come out between the two as well. To the nearer one, skies had steps in them.
    const bool between_levels = picture_.fine_colours || picture_.brightness != 1.0f || picture_.contrast != 1.0f || picture_.gamma != 1.0f;
    const VkDescriptorImageInfo images[2] = {{sampler(exact ? nearest : linear), source.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                             {sampler(between_levels ? linear : nearest), textures_.at(gamma_texture_).view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
    VkWriteDescriptorSet writes[3]{};
    for (uint32_t i = 0; i < 3; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        if (i < 2) writes[i].pImageInfo = &images[i];
        else writes[i].pBufferInfo = &block;
    }
    vkUpdateDescriptorSets(device_, 3, writes, 0, nullptr);

    VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    color.imageView = view;
    color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color.clearValue.color = VkClearColorValue{};
    VkRenderingInfo info{VK_STRUCTURE_TYPE_RENDERING_INFO};
    const VkExtent2D turned = turned_extent(extent, turns);
    const VkRect2D scissor = turned_rect({{dx, dy}, {uint32_t(dw), uint32_t(dh)}}, extent, turns);
    info.renderArea = {{0, 0}, turned};
    info.layerCount = 1;
    info.colorAttachmentCount = 1;
    info.pColorAttachments = &color;
    vkCmdBeginRendering(cmd_, &info);
    vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, pl);
    vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout_, 0, 1, &set, 0, nullptr);
    vkCmdBindVertexBuffers(cmd_, 0, 1, &ring_, &at);
    const VkViewport viewport{float(scissor.offset.x), float(scissor.offset.y), float(scissor.extent.width), float(scissor.extent.height), 0, 1};
    vkCmdSetViewport(cmd_, 0, 1, &viewport);
    vkCmdSetScissor(cmd_, 0, 1, &scissor);
    vkCmdDraw(cmd_, 3, 1, 0, 0);
    if (overlay_ && with_overlay) {  // the menu over it, on the whole window
        const VkViewport whole{0, 0, float(turned.width), float(turned.height), 0, 1};
        vkCmdSetViewport(cmd_, 0, 1, &whole);
        const VkRect2D all{{0, 0}, turned};
        vkCmdSetScissor(cmd_, 0, 1, &all);
        overlay_turns_ = turns;
        overlay_(cmd_);
    }
    vkCmdEndRendering(cmd_);
    count_pass(extent.width, extent.height, 4);
    work_.barriers += 2;
    const bool shown = final_layout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    // Before the semaphore present waits on, or the copy that reads it back.
    barrier(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, final_layout, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            // (The semaphore's signal comes after every stage, this one too. All of them here had the next frame's
            // vertices wait for this pass's pixels, which a tiled card works on side by side.)
            shown ? VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT : VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
            shown ? 0 : VK_ACCESS_2_TRANSFER_READ_BIT);
}

// The front buffer as the present pass shows it in a window of width ×
// height, without one: an image of the window's format (B8G8R8A8 with no
// window yet) drawn as present_through_pass draws, read back.
Image VulkanPresenter::read_presented(uint32_t width, uint32_t height, bool with_overlay, int turns) {
    if (width == 0 || height == 0 || !frame_ready() || width > std::min(16384u, max_image_2d_) || height > std::min(16384u, max_image_2d_)) return {};
    // (A window format that isn't 4 bytes a pixel, 10-bit or half floats, is
    // drawn as B8G8R8A8 here: read() copies 4 bytes a pixel.)
    const VkFormat format = red_byte(swap_format_) >= 0 || ten_bits(swap_format_) ? swap_format_ : VK_FORMAT_B8G8R8A8_UNORM;
    Target t = create_image(format, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT, turns & 1 ? height : width,
                            turns & 1 ? width : height, true);
    if (!t.image) return {};  // no memory for a screenshot: the caller says it couldn't be taken
    int32_t dx = 0, dy = 0;
    uint64_t dw = 0, dh = 0;
    fit(width, height, &dx, &dy, &dw, &dh);
    record_present(frame_, t.image, t.view, format, {width, height}, dx, dy, dw, dh, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   with_overlay && format == swap_format_, turns);  // (its pipelines are made for the window's format)
    t.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    Image im = read(t, true);  // (waits for the GPU)
    vkDestroyImageView(device_, t.view, nullptr);
    vkDestroyImage(device_, t.image, nullptr);
    vkFreeMemory(device_, t.memory, nullptr);
    return im;
}

bool VulkanPresenter::turn_off(Refusals::Why& which, const char* name, VkResult why) {
    which = no_memory(why) ? Refusals::Why::Memory : Refusals::Why::Device;
    if (no_memory(why)) {
        refused_texels_ = uint64_t(scene_color_.width) * scene_color_.height;
        qilin::log_error("qilin: %s is off: not enough video memory for it; it is tried again with a lower render resolution\n", name);
    }
    else qilin::log_error("qilin: %s is off: the graphics driver can't run it (%s)\n", name, vk_result_text(why).c_str());
    return false;
}

void VulkanPresenter::try_again() {
    refused_texels_ = 0;
    const auto again = [](Refusals::Why& which) { return which == Refusals::Why::Memory && (which = Refusals::Why::No, true); };
    // (One whose passes weren't all made stays off: only its images are made anew.)
    if (!fsr_layout_ || fsr_pipelines_[1]) again(refusals_.fsr);
    if (!smaa_layout_ || smaa_pipelines_[2]) again(refusals_.smaa);
    if (again(refusals_.fsr3)) fsr3_ready_ = 1;
    if (again(refusals_.fsr3_fg)) fg_ready_ = 1;
}

bool VulkanPresenter::fsr_ready(uint32_t width, uint32_t height) {
    if (refusals_.fsr != Refusals::Why::No || width > max_image_2d_ || height > max_image_2d_) return false;
    const VkResult made = fsr_objects(width, height);
    if (made == VK_SUCCESS) return true;
    for (Target& t : fsr_images_) destroy_target(t), t = {};
    return turn_off(refusals_.fsr, "FSR 1", made);
}

bool VulkanPresenter::smaa_ready(const Target& frame) {
    if (refusals_.smaa != Refusals::Why::No) return false;
    const VkResult made = smaa_objects(frame);
    if (made == VK_SUCCESS) return true;
    for (Target& t : smaa_images_) destroy_target(t), t = {};
    return turn_off(refusals_.smaa, "SMAA", made);
}

// (A failure partway leaves what was made to destroy(): it isn't tried again.)
VkResult VulkanPresenter::fsr_objects(uint32_t width, uint32_t height) {
    VkResult r = VK_SUCCESS;
    if (!fsr_layout_) {
        VkDescriptorSetLayoutBinding b[2]{};
        b[0].binding = 0;
        b[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b[1].binding = 1;
        b[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        for (auto& x : b) x.descriptorCount = 1, x.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        VkDescriptorSetLayoutCreateInfo sl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        sl.bindingCount = 2;
        sl.pBindings = b;
        if ((r = vkCreateDescriptorSetLayout(device_, &sl, nullptr, &fsr_set_layout_)) != VK_SUCCESS) return r;
        const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, 80};
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &fsr_set_layout_;
        pl.pushConstantRangeCount = 1;
        pl.pPushConstantRanges = &push;
        if ((r = vkCreatePipelineLayout(device_, &pl, nullptr, &fsr_layout_)) != VK_SUCCESS) return r;
    }
    const bool fine = picture_.fine_colours;
    if (fsr_fine_ != fine) {
        wait_idle();
        for (Target& t : fsr_images_) destroy_target(t), t = {};
        for (VkPipeline& p : fsr_pipelines_) {
            vkDestroyPipeline(device_, p, nullptr);
            p = VK_NULL_HANDLE;
        }
        fsr_fine_ = fine;
    }
    if (!fsr_pipelines_[1]) {
        std::vector<uint32_t> code[2] = {{std::begin(fsr_spirv::kFsr_easu), std::end(fsr_spirv::kFsr_easu)},
                                         {std::begin(fsr_spirv::kFsr_rcas), std::end(fsr_spirv::kFsr_rcas)}};
        for (int i = 0; i < 2; ++i) {
            if (fsr_pipelines_[i]) continue;
            if (fine) write_half_floats(code[i]);
            VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            mi.codeSize = code[i].size() * sizeof(uint32_t);
            mi.pCode = code[i].data();
            VkShaderModule module = VK_NULL_HANDLE;
            if ((r = vkCreateShaderModule(device_, &mi, nullptr, &module)) != VK_SUCCESS) return r;
            VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            ci.stage.module = module;
            ci.stage.pName = "main";
            ci.layout = fsr_layout_;
            r = vkCreateComputePipelines(device_, pipeline_cache_, 1, &ci, nullptr, &fsr_pipelines_[i]);
            vkDestroyShaderModule(device_, module, nullptr);
            if (r != VK_SUCCESS) return r;
        }
    }
    if (fsr_images_[0].width == width && fsr_images_[0].height == height) return VK_SUCCESS;
    wait_idle();  // the old ones may still be read by a frame on its way
    for (Target& t : fsr_images_) destroy_target(t), t = {};
    for (Target& t : fsr_images_) {
        t = create_image(fine ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM,
                         VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                         VK_IMAGE_ASPECT_COLOR_BIT, width, height, true);
        if (!t.image) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    return VK_SUCCESS;
}

Target& VulkanPresenter::run_fsr(Target& frame, bool sharpen_alone) {
    SamplerDesc linear;
    linear.u = linear.v = Address::Clamp;
    linear.anisotropy = 0;
    const VkSampler smp = sampler(linear);
    Target* in = &frame;
    for (uint32_t pass = sharpen_alone ? 1 : 0; pass < 2; ++pass) {
        Target& out = fsr_images_[pass];
        transition(out, VK_IMAGE_LAYOUT_GENERAL);
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = descriptor_pool_;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &fsr_set_layout_;
        VkDescriptorSet set = VK_NULL_HANDLE;
        check(vkAllocateDescriptorSets(device_, &ai, &set), "vkAllocateDescriptorSets");
        const VkDescriptorImageInfo source{smp, in->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo target{VK_NULL_HANDLE, out.view, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet w[2]{};
        for (uint32_t i = 0; i < 2; ++i) {
            w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[i].dstSet = set;
            w[i].dstBinding = i;
            w[i].descriptorCount = 1;
            w[i].descriptorType = i ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w[i].pImageInfo = i ? &target : &source;
        }
        vkUpdateDescriptorSets(device_, 2, w, 0, nullptr);
        uint32_t push[20] = {};
        if (pass == 0) fsr::easu_constants(frame.width, frame.height, out.width, out.height, push);
        else fsr::rcas_constants(sharpen_alone ? picture_.sharpening : picture_.sharpness, push);
        push[16] = out.width, push[17] = out.height;
        vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, fsr_pipelines_[pass]);
        vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, fsr_layout_, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(cmd_, fsr_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, push);
        vkCmdDispatch(cmd_, (out.width + 15) / 16, (out.height + 15) / 16, 1);  // a 16×16 tile a group
        ++work_.dispatches;
        transition(out, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        in = &out;
    }
    return fsr_images_[1];
}

VkResult VulkanPresenter::smaa_objects(const Target& frame) {
    VkResult r = VK_SUCCESS;
    if (!smaa_layout_) {
        VkDescriptorSetLayoutBinding b[3]{};
        for (uint32_t i = 0; i < 3; ++i) {
            b[i].binding = i;
            b[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            b[i].descriptorCount = 1;
            b[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        }
        VkDescriptorSetLayoutCreateInfo sl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        sl.bindingCount = 3;
        sl.pBindings = b;
        if ((r = vkCreateDescriptorSetLayout(device_, &sl, nullptr, &smaa_set_layout_)) != VK_SUCCESS) return r;
        const VkPushConstantRange push{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &smaa_set_layout_;
        pl.pushConstantRangeCount = 1;
        pl.pPushConstantRanges = &push;
        if ((r = vkCreatePipelineLayout(device_, &pl, nullptr, &smaa_layout_)) != VK_SUCCESS) return r;
        const std::span<const uint32_t> code[3][2] = {{smaa_spirv::kSmaa1_vert, smaa_spirv::kSmaa1_frag},
                                                      {smaa_spirv::kSmaa2_vert, smaa_spirv::kSmaa2_frag},
                                                      {smaa_spirv::kSmaa3_vert, smaa_spirv::kSmaa3_frag}};
        for (uint32_t pass = 0; pass < 3; ++pass) {
            VkShaderModule modules[2] = {};
            VkPipelineShaderStageCreateInfo stages[2]{};
            for (int i = 0; i < 2; ++i) {
                VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                mi.codeSize = code[pass][i].size_bytes();
                mi.pCode = code[pass][i].data();
                if (r == VK_SUCCESS) r = vkCreateShaderModule(device_, &mi, nullptr, &modules[i]);
                stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                stages[i].stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
                stages[i].module = modules[i];
                stages[i].pName = "main";
            }
            VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
            VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
            ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
            vp.viewportCount = vp.scissorCount = 1;
            VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
            rs.polygonMode = VK_POLYGON_MODE_FILL;
            rs.lineWidth = 1.0f;
            VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
            ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
            VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
            VkPipelineColorBlendAttachmentState att{};
            att.colorWriteMask = 0xF;
            VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
            cb.attachmentCount = 1;
            cb.pAttachments = &att;
            const VkDynamicState dynamic[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
            VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
            dyn.dynamicStateCount = 2;
            dyn.pDynamicStates = dynamic;
            // The edges in two channels (all SMAA reads of them), the weights in four, the result as the frame.
            const VkFormat format = pass == 0 ? VK_FORMAT_R8G8_UNORM : pass == 1 ? VK_FORMAT_R8G8B8A8_UNORM : frame.format;
            VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
            ri.colorAttachmentCount = 1;
            ri.pColorAttachmentFormats = &format;
            VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
            info.pNext = &ri;
            info.stageCount = 2;
            info.pStages = stages;
            info.pVertexInputState = &vi;
            info.pInputAssemblyState = &ia;
            info.pViewportState = &vp;
            info.pRasterizationState = &rs;
            info.pMultisampleState = &ms;
            info.pDepthStencilState = &ds;
            info.pColorBlendState = &cb;
            info.pDynamicState = &dyn;
            info.layout = smaa_layout_;
            if (r == VK_SUCCESS) r = vkCreateGraphicsPipelines(device_, pipeline_cache_, 1, &info, nullptr, &smaa_pipelines_[pass]);
            for (VkShaderModule m : modules)
                if (m) vkDestroyShaderModule(device_, m, nullptr);
            if (r != VK_SUCCESS) return r;
        }
        // SMAA's tables: the area texture (two channels) and the search texture (one).
        TextureData area;
        area.width = 160, area.height = 560;
        area.rgba.resize(size_t(160) * 560 * 4);
        for (size_t i = 0; i < size_t(160) * 560; ++i)
            area.rgba[i * 4] = smaa_tables::areaTexBytes[i * 2], area.rgba[i * 4 + 1] = smaa_tables::areaTexBytes[i * 2 + 1];
        smaa_area_ = add_texture(area);
        TextureData search;
        search.width = 64, search.height = 16;
        search.rgba.resize(size_t(64) * 16 * 4);
        for (size_t i = 0; i < size_t(64) * 16; ++i) search.rgba[i * 4] = smaa_tables::searchTexBytes[i];
        smaa_search_ = add_texture(search);
        if (!smaa_area_ || !smaa_search_) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    if (smaa_images_[0].width == frame.width && smaa_images_[0].height == frame.height) return VK_SUCCESS;
    wait_idle();  // the old ones may still be read by a frame on its way
    for (Target& t : smaa_images_) destroy_target(t), t = {};
    for (uint32_t i = 0; i < 3; ++i) {
        Target& t = smaa_images_[i];
        t = create_image(i == 0 ? VK_FORMAT_R8G8_UNORM : i == 1 ? VK_FORMAT_R8G8B8A8_UNORM : frame.format,
                         VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                         VK_IMAGE_ASPECT_COLOR_BIT, frame.width,
                         frame.height, true);
        if (!t.image) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        t.sx = frame.sx, t.sy = frame.sy;
    }
    return VK_SUCCESS;
}

Target& VulkanPresenter::run_smaa(Target& frame) {
    SamplerDesc linear;
    linear.u = linear.v = Address::Clamp;
    linear.anisotropy = 0;
    SamplerDesc point = linear;
    point.mag = point.min = Filter::Nearest;
    const VkSampler lin = sampler(linear), pnt = sampler(point);
    const VkImageView area = textures_.at(smaa_area_).view, search = textures_.at(smaa_search_).view;
    // What each pass reads: the colour; the edges, the area and search tables; the colour and the weights.
    const VkDescriptorImageInfo inputs[3][3] = {
        {{lin, frame.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {lin, area, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
         {pnt, search, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}},
        {{lin, smaa_images_[0].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {lin, area, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
         {pnt, search, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}},
        {{lin, frame.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {lin, smaa_images_[1].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
         {pnt, search, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}}};
    const float metrics[4] = {1.0f / float(frame.width), 1.0f / float(frame.height), float(frame.width), float(frame.height)};
    for (uint32_t pass = 0; pass < 3; ++pass) {
        Target& out = smaa_images_[pass];
        transition(out, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = descriptor_pool_;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &smaa_set_layout_;
        VkDescriptorSet set = VK_NULL_HANDLE;
        check(vkAllocateDescriptorSets(device_, &ai, &set), "vkAllocateDescriptorSets");
        VkWriteDescriptorSet w[3]{};
        for (uint32_t i = 0; i < 3; ++i) {
            w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[i].dstSet = set;
            w[i].dstBinding = i;
            w[i].descriptorCount = 1;
            w[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w[i].pImageInfo = &inputs[pass][i];
        }
        vkUpdateDescriptorSets(device_, 3, w, 0, nullptr);
        VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        ca.imageView = out.view;
        ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = pass == 2 ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_CLEAR;  // edge detection discards the rest
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {out.width, out.height}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &ca;
        vkCmdBeginRendering(cmd_, &ri);
        const VkViewport viewport{0, 0, float(out.width), float(out.height), 0, 1};
        const VkRect2D scissor{{0, 0}, {out.width, out.height}};
        vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, smaa_pipelines_[pass]);
        vkCmdSetViewport(cmd_, 0, 1, &viewport);
        vkCmdSetScissor(cmd_, 0, 1, &scissor);
        vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, smaa_layout_, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(cmd_, smaa_layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof metrics, metrics);
        vkCmdDraw(cmd_, 3, 1, 0, 0);
        vkCmdEndRendering(cmd_);
        count_pass(out.width, out.height, out.format == VK_FORMAT_R8G8_UNORM ? 2 : 4);
        transition(out, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    return smaa_images_[2];
}

// The next frame's scene: FSR 3's when it's on and the game's side ended a
// scene in the frame just presented (a frame of menus or pages alone has
// none, and is drawn as it is). Its render size and jitter, and whether the
// history goes: the first frame of a run, a new size.
void VulkanPresenter::start_scene() {
    const bool wanted = picture_.fsr3 && scene_.asked;
    const bool was = scene_.active;
    scene_.asked = scene_.ended = scene_.active = false;
    if (!wanted) {
        scene_.reset = true;
        return;
    }
    if (fsr3_ready_ < 0) {
        std::string why;
        Fsr3UpscaleDevice dev;
        dev.gpu = gpu_, dev.device = device_, dev.cache = pipeline_cache_;
        dev.storage_without_format = storage_without_format_;
        fsr3_upscale_init(dev);
        if (!fsr3_upscale_available(&why) && why.empty()) why = "no FSR 3 upscaler (its formats or features)";
        fsr3_ready_ = why.empty() && fsr3_.init(gpu_, device_, pipeline_cache_, kSlots, &why) ? 1 : 0;
        if (!fsr3_ready_) {
            qilin::log_error("qilin: FSR 3 is off: this device has %s\n", why.c_str());
            fsr3_.destroy();
            refusals_.fsr3 = Refusals::Why::Device;
        }
    }
    if (fsr3_ready_ != 1) return;
    if (!was) scene_.reset = true;
    size_scene();
    if (!prepare_scene()) return;
    fsr3_upscale_jitter(int32_t(scene_.index++), std::max(fsr3_upscale_phase_count(scene_.width, frame_.width), 1), &scene_.jitter_x,
                        &scene_.jitter_y);
    scene_.active = true;
}

void VulkanPresenter::size_scene() {
    const Target& back = frame_;
    const float ratio = std::clamp(picture_.fsr3_ratio, 1.0f, 3.0f);
    const uint32_t w = std::max(uint32_t(float(back.width) / ratio), 1u), h = std::max(uint32_t(float(back.height) / ratio), 1u);
    if (w != scene_.width || h != scene_.height) scene_.reset = true;
    scene_.width = w, scene_.height = h;
    scene_.scale_x = float(w) / float(back.width), scene_.scale_y = float(h) / float(back.height);
    // Its textures sampled from sharper levels, by AMD's rule for FSR's
    // upscalers: log2(render size / shown size) - 1. The size drawn at picks
    // the levels, so a scene drawn at half the size had every texture a level
    // blurrier than without FSR 3, which nothing after brings back.
    // QILIN_FSR3_LOD_BIAS=<n> in its place, to compare.
    static const char* const asked_bias = std::getenv("QILIN_FSR3_LOD_BIAS");
    scene_.lod_bias = asked_bias && *asked_bias ? float(std::atof(asked_bias)) : std::log2(std::max(scene_.scale_x, scene_.scale_y)) - 1.0f;
}

// FSR 3's images (a few dozen) before the scene is drawn: found missing at
// its end, they left it as it was drawn, small in the picture's corner.
bool VulkanPresenter::prepare_scene() {
    const Target& back = frame_;
    fsr3_.set_output(picture_.fine_colours ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM);
    if (!fsr3_.needs_images(scene_.width, scene_.height, back.width, back.height)) return true;
    submit();
    wait_idle();  // the old ones may still be read by a frame on its way
    fsr3_.drop_images();
    fsr3_upscale_release();
    record();
    const bool made = fsr3_.make_images(cmd_, scene_.width, scene_.height, back.width, back.height);
    scene_.reset = true;
    if (made && fsr3_upscale_prepare(scene_.width, scene_.height, back.width, back.height, false)) return true;
    submit();  // (their first barriers)
    wait_idle();
    fsr3_.drop_images();
    fsr3_upscale_release();
    fsr3_ready_ = 0;
    return turn_off(refusals_.fsr3, "FSR 3", VK_ERROR_OUT_OF_DEVICE_MEMORY);
}

// FSR 3's frame generation: the frame halfway between the last one shown
// and this one, into fg_out_, which is shown first. Both are shown each a
// present apart: with vsync and the game at half the display's rate (30
// on 60 Hz), one refresh each.
void VulkanPresenter::make_frame_between() {
    if (fg_ready_ < 0) {
        std::string why;
        fg_ready_ = fsr3_fg_init(gpu_, device_, pipeline_cache_, kSlots, &why) ? 1 : 0;
        if (!fg_ready_) qilin::log_error("qilin: FSR 3 frame generation is off: %s\n", why.c_str()), refusals_.fsr3_fg = Refusals::Why::Device;
    }
    if (fg_ready_ != 1 || !fg_hudless_.image) return;
    Target& back = frame_;
    Target* depth = scene_depth();
    record();
    // The whole frame, HUD and all, as RGBA8.
    transition(back, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    transition(fg_with_hud_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageBlit blit{};
    blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = blit.dstOffsets[1] = {int32_t(back.width), int32_t(back.height), 1};
    vkCmdBlitImage(cmd_, back.image, back.layout, fg_with_hud_.image, fg_with_hud_.layout, 1, &blit, VK_FILTER_NEAREST);
    for (Target* t : {&fg_hudless_, &fg_with_hud_, &fg_out_, depth}) transition(*t, VK_IMAGE_LAYOUT_GENERAL);
    Fsr3FgInput in{};
    in.hudless = fg_hudless_.image, in.with_hud = fg_with_hud_.image, in.out = fg_out_.image;
    in.hudless_v = fg_hudless_.view, in.with_hud_v = fg_with_hud_.view, in.out_v = fg_out_.view;
    in.fmt = VK_FORMAT_R8G8B8A8_UNORM;
    in.w = back.width, in.h = back.height;
    in.depth = depth->depth_view, in.motion = fsr3_.motion_view();
    in.render_w = fg_last_.render_w, in.render_h = fg_last_.render_h;
    in.jitter_x = fg_last_.jitter_x, in.jitter_y = fg_last_.jitter_y;
    in.near_z = fg_last_.near_z, in.far_z = fg_last_.far_z, in.fov_y = fg_last_.fov_y, in.dt_ms = fg_last_.dt_ms;
    in.reset = fg_last_.reset;
    in.frame_id = ++fg_frame_;
    if (fsr3_fg_needs_images(in)) {
        holding_ = true;  // (the depth is still to be read)
        submit();
        holding_ = false;
        wait_idle();
        record();
    }
    in.slot = slot_;
    if (!fsr3_fg_record(cmd_, in)) {  // (what it made goes at the end of this present: drop_unused_images)
        fg_ready_ = 0;
        turn_off(refusals_.fsr3_fg, "FSR 3 frame generation", VK_ERROR_OUT_OF_DEVICE_MEMORY);
        return;
    }
    // Not after a cut or a reset: nothing to go from (the made frame is this one).
    if (!in.reset) fg_pair_ = true, show(fg_out_), ++fg_made_;
}

// The scene upscaled into the frame it was drawn in by FSR 3, from its colour,
// its depth and the camera's motion (none, and its history dropped, without s
// or a camera) and that of what moves on its own, which the game's side drew
// (host/object_motion.hpp).
void VulkanPresenter::finish_scene(const SceneEnd* s) {
    scene_.ended = true;
    Target& back = scene_color_;
    Target* depth = scene_depth();
    if (fsr3_.needs_images(scene_.width, scene_.height, back.width, back.height)) {
        wait_idle();  // the old images may still be read by a frame on its way
        record();
        if (!fsr3_.make_images(cmd_, scene_.width, scene_.height, back.width, back.height)) {
            fsr3_ready_ = 0;
            turn_off(refusals_.fsr3, "FSR 3", VK_ERROR_OUT_OF_DEVICE_MEMORY);
            return;
        }
        scene_.reset = true;
    }
    record();
    // Every input in GENERAL, as the upscaler takes them.
    transition(back, VK_IMAGE_LAYOUT_GENERAL);
    transition(*depth, VK_IMAGE_LAYOUT_GENERAL);
    const bool camera = s && s->camera;
    float rows[16];
    if (camera) {
        // The reprojection from the game's screen into render pixels of the
        // scene, both ends: x and y scaled by the render resolution's
        // multiple and the scene's scale.
        const double to[4] = {double(back.sx) * scene_.scale_x, double(back.sy) * scene_.scale_y, 1, 1};
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c) rows[r * 4 + c] = float(to[r] * s->reproject[r * 4 + c] / to[c]);
    }
    const bool reactive = fsr3_.motion(cmd_, slot_, depth->depth_view, VK_IMAGE_LAYOUT_GENERAL, camera ? rows : nullptr,
                                       scene_.jitter_x, scene_.jitter_y, scene_motion_, scene_cover_, !scene_.reset && camera && !s->cut);
    Fsr3UpscaleInput in{};
    in.color = back.view, in.depth = depth->depth_view, in.motion = fsr3_.motion_view(), in.output = fsr3_.output_view();
    in.reactive = reactive ? fsr3_.reactive_view() : VK_NULL_HANDLE;
    in.render_w = scene_.width, in.render_h = scene_.height, in.out_w = back.width, in.out_h = back.height;
    in.jitter_x = scene_.jitter_x, in.jitter_y = scene_.jitter_y;
    const auto now = std::chrono::steady_clock::now();
    float elapsed_ms = s ? s->elapsed_ms : 0.0f;
    if (!(elapsed_ms > 0.0f)) {
        elapsed_ms = scene_.last.time_since_epoch().count()
                         ? float(std::chrono::duration<double, std::milli>(now - scene_.last).count())
                         : 16.7f;
    }
    in.dt_ms = std::clamp(elapsed_ms, 1.0f, 100.0f);
    scene_.last = now;
    in.near_z = camera ? s->near_plane : 0.1f, in.far_z = camera ? s->far_plane : 1000.0f, in.fov_y = camera ? s->fov_y : 1.0f;
    in.reset = scene_.reset || !camera || s->cut;
    in.hdr = false;
    in.sharpness = picture_.sharpness;
    if (!fsr3_upscale_record(cmd_, in)) {
        // Off from the next frame (this one's scene stays as it was drawn).
        fsr3_ready_ = 0;
        turn_off(refusals_.fsr3, "FSR 3", VK_ERROR_INITIALIZATION_FAILED);
        return;
    }
    scene_.reset = false;
    // The output (GENERAL) into the frame's own format, one to one.
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, b.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT, b.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
    b.oldLayout = b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = fsr3_.output_image();
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.imageMemoryBarrierCount = 1;
    dep.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd_, &dep);
    transition(back, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageBlit blit{};
    blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = blit.dstOffsets[1] = {int32_t(back.width), int32_t(back.height), 1};
    vkCmdBlitImage(cmd_, fsr3_.output_image(), VK_IMAGE_LAYOUT_GENERAL, back.image, back.layout, 1, &blit, VK_FILTER_NEAREST);
    count_copy(back);
    // Frame generation's copy of the scene before the HUD: the output as it is.
    // (Not where pictures between are drawn: a gap is filled once. Its own history is then too old.)
    if (s && s->between) fg_gap_ = true;
    else if (picture_.fsr3_fg && fg_ready_ != 0) {
        if (!fg_hudless_.image || fg_hudless_.width != back.width || fg_hudless_.height != back.height) {
            wait_idle();
            record();
            for (Target* t : {&fg_hudless_, &fg_with_hud_, &fg_out_})
                if (t->image) destroy_target(*t), *t = {};
            const VkImageUsageFlags use = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                          VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            bool made = true;
            for (Target* t : {&fg_hudless_, &fg_with_hud_, &fg_out_})
                made = made && (*t = create_image(VK_FORMAT_R8G8B8A8_UNORM, use, VK_IMAGE_ASPECT_COLOR_BIT, back.width, back.height, true)).image;
            if (!made) {
                for (Target* t : {&fg_hudless_, &fg_with_hud_, &fg_out_}) destroy_target(*t), *t = {};
                fg_ready_ = 0;
                turn_off(refusals_.fsr3_fg, "FSR 3 frame generation", VK_ERROR_OUT_OF_DEVICE_MEMORY);
            }
        }
        if (fg_hudless_.image) {
            transition(fg_hudless_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkImageCopy copy{};
            copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.extent = {back.width, back.height, 1};
            if (fsr3_.output_format() == fg_hudless_.format)
                vkCmdCopyImage(cmd_, fsr3_.output_image(), VK_IMAGE_LAYOUT_GENERAL, fg_hudless_.image, fg_hudless_.layout, 1, &copy);
            else vkCmdBlitImage(cmd_, fsr3_.output_image(), VK_IMAGE_LAYOUT_GENERAL, fg_hudless_.image, fg_hudless_.layout, 1, &blit, VK_FILTER_NEAREST);
            fg_due_ = true;
            fg_last_ = in;
            fg_last_.reset = in.reset || std::exchange(fg_gap_, false);
        }
    }
    // This blit's read before the next frame's upscaler writes the output again.
    VkMemoryBarrier2 m{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    m.srcStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT, m.srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
    m.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, m.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    dep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.memoryBarrierCount = 1, dep.pMemoryBarriers = &m;
    vkCmdPipelineBarrier2(cmd_, &dep);
}

// A staging buffer with `data`, freed after the submission; none where there's no memory for it.
VkBuffer VulkanPresenter::staging_buffer(const void* data, VkDeviceSize bytes) {
    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = std::max<VkDeviceSize>(bytes, 4);
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    void* mapped = nullptr;
    VkResult r = vkCreateBuffer(device_, &bi, nullptr, &staging);
    if (r == VK_SUCCESS) {
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(device_, staging, &req);
        r = allocate(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &memory);
        if (r == VK_SUCCESS) r = vkBindBufferMemory(device_, staging, memory, 0);
        if (r == VK_SUCCESS) r = vkMapMemory(device_, memory, 0, bi.size, 0, &mapped);
    }
    if (r != VK_SUCCESS) {
        if (r != VK_ERROR_MEMORY_MAP_FAILED && !no_memory(r)) fatal("a staging buffer", r);
        if (staging) vkDestroyBuffer(device_, staging, nullptr);
        if (memory) vkFreeMemory(device_, memory, nullptr);
        return VK_NULL_HANDLE;
    }
    std::memcpy(mapped, data, size_t(bytes));
    vkUnmapMemory(device_, memory);
    staging_.emplace_back(staging, memory);
    return staging;
}

// The read-back buffer, of this size. False: no memory for it.
bool VulkanPresenter::make_host_buffer(VkDeviceSize bytes, VkBuffer* buffer, VkDeviceMemory* memory) {
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = bytes;
    info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkResult r = vkCreateBuffer(device_, &info, nullptr, buffer);
    if (r == VK_SUCCESS) {
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(device_, *buffer, &req);
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        // Cached memory where there is some: the CPU reads this buffer, and
        // memory that is only host-visible is write-combined on desktop GPUs,
        // where every read goes over the bus uncached. Reading a 3200x1440
        // frame from it took 2 s on a GTX 1080 Ti (in GBTGhoulies).
        const VkMemoryPropertyFlags visible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        uint32_t type = UINT32_MAX;
        for (uint32_t i = 0; i < memory_.memoryTypeCount && type == UINT32_MAX; ++i)
            if ((req.memoryTypeBits & (1u << i)) &&
                (memory_.memoryTypes[i].propertyFlags & (visible | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) == (visible | VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
                type = i;
        if (type == UINT32_MAX) type = memory_type(req.memoryTypeBits, visible);
        alloc.allocationSize = req.size;
        alloc.memoryTypeIndex = type;
        // (Out of memory: spare targets given up, then any visible type, as for images.)
        r = vkAllocateMemory(device_, &alloc, nullptr, memory);
        if (r != VK_SUCCESS) r = allocate(req, visible, memory);
        if (r == VK_SUCCESS) r = vkBindBufferMemory(device_, *buffer, *memory, 0);
    }
    if (r == VK_SUCCESS) return true;
    if (!no_memory(r)) fatal("the read-back buffer", r);
    if (*buffer) vkDestroyBuffer(device_, *buffer, nullptr);
    if (*memory) vkFreeMemory(device_, *memory, nullptr);
    *buffer = VK_NULL_HANDLE, *memory = VK_NULL_HANDLE;
    return false;
}

bool VulkanPresenter::make_readback(VkDeviceSize bytes) {
    if (!make_host_buffer(bytes, &readback_, &readback_memory_)) return false;
    readback_size_ = bytes;
    return true;
}

void VulkanPresenter::drop_following(Following& f) {
    destroy_target(f.image);
    if (f.buffer) vkDestroyBuffer(device_, f.buffer, nullptr);
    if (f.memory) vkFreeMemory(device_, f.memory, nullptr);
    f = {};
}

// The card's four bytes a pixel as red, green, blue and alpha.
void VulkanPresenter::to_rgba(const std::vector<uint8_t>& from, VkFormat format, Image& to) {
    to.rgba.resize(from.size());
    if (ten_bits(format)) {
        const bool red_low = format == VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        const auto byte = [](uint32_t ten) { return uint8_t((ten * 255 + 511) / 1023); };
        for (size_t at = 0; at + 4 <= from.size(); at += 4) {
            uint32_t v = 0;
            std::memcpy(&v, &from[at], 4);
            const uint32_t low = v & 1023, high = v >> 20 & 1023;
            to.rgba[at] = byte(red_low ? low : high), to.rgba[at + 1] = byte(v >> 10 & 1023), to.rgba[at + 2] = byte(red_low ? high : low), to.rgba[at + 3] = 255;
        }
        return;
    }
    if (red_byte(format) == 0) {
        std::ranges::copy(from, to.rgba.begin());
        return;
    }
    for (size_t at = 0; at + 4 <= from.size(); at += 4)
        to.rgba[at] = from[at + 2], to.rgba[at + 1] = from[at + 1], to.rgba[at + 2] = from[at], to.rgba[at + 3] = from[at + 3];
}

bool VulkanPresenter::ask_presented(uint32_t width, uint32_t height, double at) {
    Following& f = following_[follow_next_];
    if (f.asked || !width || !height || !frame_ready() || width > std::min(16384u, max_image_2d_) || height > std::min(16384u, max_image_2d_)) return false;
    const VkFormat format = red_byte(swap_format_) >= 0 || ten_bits(swap_format_) ? swap_format_ : VK_FORMAT_B8G8R8A8_UNORM;  // (as read_presented)
    if (f.image.width != width || f.image.height != height || f.image.format != format) {
        drop_following(f);  // (taken: the card is done with it)
        f.image = create_image(format, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT, width, height, true);
        if (!f.image.image || !make_host_buffer(VkDeviceSize(width) * height * 4, &f.buffer, &f.memory)) return drop_following(f), false;
    }
    {
        // FSR 1's images are made for the window's size: for another they'd be made anew twice a picture.
        struct AsItWas {
            Picture& picture;
            const Picture was = picture;
            ~AsItWas() { picture = was; }
        } const as_it_was{picture_};
        picture_.scaling = Picture::Scaling::Fit;
        if (picture_.fsr) picture_.fsr = false, picture_.sharpening = 0;
        int32_t dx = 0, dy = 0;
        uint64_t dw = 0, dh = 0;
        fit(width, height, &dx, &dy, &dw, &dh);
        record_present(frame_, f.image.image, f.image.view, format, {width, height}, dx, dy, dw, dh, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, false, 0);
    }
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {width, height, 1};
    vkCmdCopyImageToBuffer(cmd_, f.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, f.buffer, 1, &region);
    VkMemoryBarrier2 seen{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};  // (for the processor: see read())
    seen.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    seen.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    seen.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    seen.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo to_host{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    to_host.memoryBarrierCount = 1;
    to_host.pMemoryBarriers = &seen;
    vkCmdPipelineBarrier2(cmd_, &to_host);
    submit();
    f.serial = submissions_, f.at = at, f.asked = true;
    follow_frame_ = frames_;
    follow_next_ = (follow_next_ + 1) % following_.size();
    return true;
}

Presenter::Followed VulkanPresenter::take_presented() {
    Presenter::Followed taken;
    Following& f = following_[follow_first_];
    if (!f.asked) return taken;
    for (const Slot& s : slots_) {
        if (!s.pending || s.serial != f.serial) continue;
        const VkResult r = vkGetFenceStatus(device_, s.fence);
        if (r == VK_NOT_READY) return taken;
        check(r, "vkGetFenceStatus");
    }
    const VkDeviceSize bytes = VkDeviceSize(f.image.width) * f.image.height * 4;
    std::vector<uint8_t> host(static_cast<size_t>(bytes));  // (one copy in order: see read())
    void* mapped = nullptr;
    check(vkMapMemory(device_, f.memory, 0, bytes, 0, &mapped), "vkMapMemory");
    std::memcpy(host.data(), mapped, host.size());
    vkUnmapMemory(device_, f.memory);
    taken.at = f.at, taken.image.width = f.image.width, taken.image.height = f.image.height;
    to_rgba(host, f.image.format, taken.image);
    f.asked = false;
    follow_first_ = (follow_first_ + 1) % following_.size();
    return taken;
}

Image VulkanPresenter::read(Target& t, bool full) {
    readback_frame_ = frames_;
    // The read-back buffer, kept and grown to the largest image read. With no
    // memory for that much, a smaller one, and the image in bands of rows.
    const VkDeviceSize row = VkDeviceSize(t.width) * 4, bytes = row * t.height;
    if (bytes > readback_size_) {
        const VkDeviceSize had = readback_size_;
        if (readback_) drop_readback();
        VkDeviceSize size = std::max(bytes, VkDeviceSize(config_.width) * config_.height * 4);
        while (!make_readback(size)) {
            if (size == row) return {};  // not even a row
            size = std::max(size / 2, row);
        }
        if (size < bytes && size != had) qilin::log_error("qilin: not enough memory to read a %ux%u picture back whole: read in parts\n", t.width, t.height);
    }
    const uint32_t band = uint32_t(std::min<VkDeviceSize>(readback_size_ / row, t.height));
    std::vector<uint8_t> host(static_cast<size_t>(bytes));
    const VkImageLayout before = t.layout;
    for (uint32_t from = 0; from < t.height; from += band) {
        const uint32_t rows = std::min(band, t.height - from);
        record();
        transition(t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageOffset = {0, int32_t(from), 0};
        region.imageExtent = {t.width, rows, 1};
        vkCmdCopyImageToBuffer(cmd_, t.image, t.layout, readback_, 1, &region);
        // The fence says the copy is done, not that the CPU sees what it wrote:
        // without this the frame read back (a capture, the CPU's frame buffer
        // lock, a screenshot) could hold an older picture's bytes on some GPUs.
        VkMemoryBarrier2 seen{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        seen.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        seen.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        seen.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
        seen.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
        VkDependencyInfo to_host{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        to_host.memoryBarrierCount = 1;
        to_host.pMemoryBarriers = &seen;
        vkCmdPipelineBarrier2(cmd_, &to_host);
        if (from + rows == t.height && before == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) transition(t, before);
        submit();
        wait_idle();

        // Out of the mapping in one sequential copy, then worked on in ordinary
        // memory: if the buffer had to be uncached, strided byte reads from it
        // would each be a trip over the bus.
        void* mapped = nullptr;
        check(vkMapMemory(device_, readback_memory_, 0, row * rows, 0, &mapped), "vkMapMemory");
        std::memcpy(host.data() + size_t(row) * from, mapped, size_t(row) * rows);
        vkUnmapMemory(device_, readback_memory_);
    }
    if (ten_bits(t.format))  // as BGRA8, each to the nearest
        for (size_t at = 0; at + 4 <= host.size(); at += 4) {
            uint32_t v = 0;
            std::memcpy(&v, &host[at], 4);
            const uint32_t low = v & 1023, middle = v >> 10 & 1023, high = v >> 20 & 1023;
            const bool red_low = t.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32;
            const auto byte = [](uint32_t ten) { return uint8_t((ten * 255 + 511) / 1023); };
            host[at] = byte(red_low ? high : low), host[at + 1] = byte(middle), host[at + 2] = byte(red_low ? low : high), host[at + 3] = 255;
        }
    const uint8_t* bgra = host.data();
    // The frame buffers' BGRA, or RGBA (FSR's and SMAA's images, and a
    // window's R8G8B8A8 or A8B8G8R8 images read by read_presented).
    const int r = red_byte(t.format) == 0 ? 0 : 2, b = 2 - r;

    Image out;
    if (full) {  // as rendered
        out.width = t.width, out.height = t.height;
        out.rgba.resize(size_t(out.width) * out.height * 4);
        for (size_t i = 0; i < size_t(t.width) * t.height; ++i)
            out.rgba[i * 4] = bgra[i * 4 + r], out.rgba[i * 4 + 1] = bgra[i * 4 + 1], out.rgba[i * 4 + 2] = bgra[i * 4 + b], out.rgba[i * 4 + 3] = bgra[i * 4 + 3];
        return out;
    }
    // Average each of the game's pixels over its raster area.
    const uint32_t sx = t.sx;
    out.width = t.width / sx;
    out.height = t.height / t.sy;
    out.rgba.resize(size_t(out.width) * out.height * 4);
    const uint32_t n = sx * t.sy;
    for (uint32_t y = 0; y < out.height; ++y)
        for (uint32_t x = 0; x < out.width; ++x) {
            uint32_t sum[4] = {};
            for (uint32_t j = 0; j < t.sy; ++j) {
                const uint8_t* p = bgra + (size_t(y * t.sy + j) * t.width + size_t(x) * sx) * 4;
                for (uint32_t i = 0; i < sx; ++i, p += 4) sum[0] += p[r], sum[1] += p[1], sum[2] += p[b], sum[3] += p[3];
            }
            uint8_t* o = &out.rgba[(size_t(y) * out.width + x) * 4];
            for (int k = 0; k < 4; ++k) o[k] = uint8_t((sum[k] + n / 2) / n);
        }
    return out;
}

VkSampler VulkanPresenter::sampler(const SamplerDesc& d) {
    for (auto& [desc, s] : samplers_)
        if (desc == d) return s;
    static constexpr VkSamplerAddressMode kAddress[] = {VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
                                                        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER};
    VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    info.magFilter = d.mag == Filter::Linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    info.minFilter = d.min == Filter::Linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    info.addressModeU = kAddress[size_t(d.u)];
    info.addressModeV = kAddress[size_t(d.v)];
    info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.maxLod = 0.25f;
    VkSampler s = VK_NULL_HANDLE;
    check(vkCreateSampler(device_, &info, nullptr, &s), "vkCreateSampler");
    samplers_.emplace_back(d, s);
    return s;
}

// A texture with its texels on their way: none (0) where there's no memory for it.
uint32_t VulkanPresenter::add_texture(const TextureData& t) {
    Target made = create_image(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT,
                               t.width, t.height, true);
    if (!made.image) return 0;
    const VkBuffer from = staging_buffer(t.rgba.data(), t.rgba.size());
    if (!from) return destroy_target(made), 0;
    record();
    transition(made, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy r{};
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {t.width, t.height, 1};
    vkCmdCopyBufferToImage(cmd_, from, made.image, made.layout, 1, &r);
    transition(made, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    const uint32_t id = next_texture_++;
    textures_.emplace(id, made);
    return id;
}

void VulkanPresenter::destroy_texture(uint32_t id) {
    if (const auto it = textures_.find(id); it != textures_.end()) dead_targets_.push_back(it->second), textures_.erase(it);
}

VkDeviceSize VulkanPresenter::ring_alloc(VkDeviceSize bytes, VkDeviceSize align, const void* data) {
    VkDeviceSize at = (ring_used_ + align - 1) / align * align;
    if (at + bytes > kRingBytes) fatal("the present pass's vertices", VK_ERROR_OUT_OF_DEVICE_MEMORY);
    std::memcpy(ring_mapped_ + at, data, size_t(bytes));
    ring_used_ = at + bytes;
    return at;
}

void VulkanPresenter::use_slot(uint32_t i) {
    slot_ = i;
    Slot& sl = slots_[i];
    cmd_ = sl.cmd, fence_ = sl.fence, descriptor_pool_ = sl.pool;
    ring_ = sl.ring, ring_mapped_ = sl.ring_mapped;
    ring_used_ = 0;
}

void VulkanPresenter::retire(uint32_t i) {
    Slot& sl = slots_[i];
    if (sl.pending && given_up_) sl.pending = false;
    if (sl.pending) {
        {
            const CardWait waited(costs_);
            wait_fence(device_, sl.fence);
        }
        check(vkResetFences(device_, 1, &sl.fence), "vkResetFences");
        sl.pending = false;
        if (uint64_t at[2];
            std::exchange(sl.timed, false) && vkGetQueryPoolResults(device_, clock_, i * 2, 2, sizeof at, at,
                                                                    sizeof at[0], VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
            card_ms_ += double((at[1] - at[0]) & clock_mask_) * clock_ms_;
        vkResetDescriptorPool(device_, sl.pool, 0);
    }
    acquire_free_.insert(acquire_free_.end(), sl.acquire_waited.begin(), sl.acquire_waited.end());
    sl.acquire_waited.clear();
    for (const Target& t : sl.dead_targets) destroy_target(t);
    sl.dead_targets.clear();
    for (auto& [b, m] : sl.staging) vkDestroyBuffer(device_, b, nullptr), vkFreeMemory(device_, m, nullptr);
    sl.staging.clear();
}

void VulkanPresenter::wait_idle() {
    for (uint32_t i = 0; i < kSlots; ++i) retire(i);
}

// What the game sees: the presenter on the device there is, a lost one
// outlived as the sisters' threaded renderer does (docs/graphics.md there,
// "A lost device"): every call catches the loss and does nothing after it,
// until renew.
class LastingPresenter final : public Presenter {
public:
    LastingPresenter(const Config& config, std::unique_ptr<VulkanPresenter> made) : config_(config), p_(std::move(made)) { mirror(); }

    Device device() const override {
        Device d = lost_ || !p_ ? Device{} : p_->device();
        d.made = made_;
        return d;
    }
    const std::string& device_name() const override { return device_name_; }
    const std::vector<std::string>& cards() const override { return cards_; }
    const std::string& card_refused() const override { return card_refused_; }
    bool on_processor() const override { return !lost_ && p_->on_processor(); }
    bool hdr_only() const override { return !lost_ && p_->hdr_only(); }
    void present(const Frame& frame, bool shown) override {
        ++frames_;
        on([&](VulkanPresenter& p) { p.present(frame, shown); });
    }
    void present_again() override { on([](VulkanPresenter& p) { p.present_again(); }); }
    void park(bool parked) override { on([&](VulkanPresenter& p) { p.park(parked); }); }
    bool acquire_early() override {
        bool taken = false;
        on([&](VulkanPresenter& p) { taken = p.acquire_early(); });
        return taken;
    }
    void stay_close() override { on([](VulkanPresenter& p) { p.stay_close(); }); }
    uint64_t frames_presented() const override { return frames_; }
    double card_ms() const override { return lost_ ? 0.0 : p_->card_ms(); }
    GpuWork work() const override { return lost_ ? GpuWork{} : p_->work(); }
    void let_go() override {
        pirates::d3d9::one_thread::have_back();
        const pirates::d3d9::one_thread::Use use("the presenter's let_go");
        if (p_) p_->let_go();  // (lost or not: no work for the card)
    }
    uint64_t card_memory() const override { return lost_ ? 0 : p_->card_memory(); }
    void set_picture(const Picture& picture) override {
        picture_ = picture;
        on([&](VulkanPresenter& p) { p.set_picture(picture); });
    }
    const Picture& picture() const override { return picture_; }
    Shown shown(uint32_t width, uint32_t height) const override { return lost_ ? Shown{0, 0, width, height} : p_->shown(width, height); }
    uint32_t max_anisotropy() const override { return max_anisotropy_; }
    bool overlay(Overlay& out) const override { return !lost_ && p_->overlay(out); }
    uint32_t window_format() const override { return lost_ ? 0 : p_->window_format(); }
    int window_turns() const override { return lost_ ? 0 : p_->window_turns(); }
    void set_overlay(std::function<void(void*)> draw) override { on([&](VulkanPresenter& p) { p.set_overlay(std::move(draw)); }); }
    void finish() override { on([](VulkanPresenter& p) { p.finish(); }); }
    Image read_frame(bool as_rendered) override {
        Image im;
        on([&](VulkanPresenter& p) { im = p.read_frame(as_rendered); });
        return im;
    }
    Image read_presented(uint32_t width, uint32_t height, bool with_overlay, int turns) override {
        Image im;
        on([&](VulkanPresenter& p) { im = p.read_presented(width, height, with_overlay, turns); });
        return im;
    }
    bool ask_presented(uint32_t width, uint32_t height, double at) override {
        bool asked = false;
        on([&](VulkanPresenter& p) { asked = p.ask_presented(width, height, at); });
        return asked;
    }
    Followed take_presented() override {
        Followed taken;
        on([&](VulkanPresenter& p) { taken = p.take_presented(); });
        return taken;
    }
    void set_gamma_ramp(const uint8_t ramp[3][256]) override {
        std::memcpy(gamma_, ramp, sizeof gamma_);
        gamma_set_ = true;
        on([&](VulkanPresenter& p) { p.set_gamma_ramp(ramp); });
    }
    void pipelines_made(uint32_t count) override { on([&](VulkanPresenter& p) { p.pipelines_made(count); }); }
    uint32_t validation_errors() const override { return errors_before_ + (p_ ? p_->validation_errors() : 0); }
    double take_wait_ms() override { return p_ ? p_->take_wait_ms() : 0; }
    uint32_t picture_images() const override { return lost_ ? 0 : p_->picture_images(); }
    uint32_t resolution_scale_x() const override { return lost_ ? 1 : p_->scale_x(); }
    uint32_t resolution_scale_y() const override { return lost_ ? 1 : p_->scale_y(); }
    Refusals refusals() const override { return lost_ ? Refusals{} : p_->refusals(); }
    void refuse_scale(uint32_t x, uint32_t y, Refusals::Why why) override { on([&](VulkanPresenter& p) { p.refuse_scale(x, y, why); }); }
    Scene scene() const override { return lost_ ? Scene{} : p_->scene(); }
    void end_scene(const Frame& frame, const SceneEnd& s) override { on([&](VulkanPresenter& p) { p.end_scene(frame, s); }); }

    bool lost() const override { return lost_; }
    std::string lost_why() const override { return lost_why_; }
    bool lost_elsewhere() const override { return elsewhere_; }
    bool card_well() const override { return well_; }
    void lose(const std::string& why) override {
        if (lost_) return;
        note_lost();
        lost(DeviceLost{why});
    }
    bool renew(bool any_card, std::string* error) override {
        pirates::d3d9::one_thread::have_back();
        const pirates::d3d9::one_thread::Use use("the presenter's renew");
        if (!lost_) return true;
        if (p_) errors_before_ += p_->validation_errors();
        p_.reset();  // first: a window has one surface at a time
        Config want = config_;
        want.only_card = any_card ? std::string() : device_name_;
        want.no_software = any_card, want.card_before = device_name_;
        if (any_card) want.gpu = -1, want.card.clear();
        const Catching with(Catches::AnyFailure);
        try {
            auto made = std::make_unique<VulkanPresenter>();
            if (!made->init(want, error)) return false;
            made->set_picture(picture_);
            if (gamma_set_) made->set_gamma_ramp(gamma_);
            p_ = std::move(made);
        } catch (const DeviceLost& l) {
            if (error) *error = l.text;
            return false;
        }
        mirror();
        lost_ = false;
        return true;
    }

private:
    void mirror() {
        ++made_;
        device_name_ = p_->device_name(), cards_ = p_->cards(), card_refused_ = p_->card_refused();
        max_anisotropy_ = p_->max_anisotropy();
    }
    void lost(const DeviceLost& l) {
        lost_why_ = l.text, elsewhere_ = l.elsewhere, well_ = l.elsewhere || l.well;
        lost_ = true;  // (last: the game's thread may be looking while another has the presenter)
        qilin::log_error("qilin: the graphics device was lost: %s\n", l.text.c_str());
    }
    template <class Call>
    void on(const Call& call) {
        pirates::d3d9::one_thread::have_back();
        const pirates::d3d9::one_thread::Use use("the presenter");
        if (lost_) return;
        const Catching with(Catches::Loss);
        try {
            call(*p_);
        } catch (const DeviceLost& l) {
            lost(l);
        }
    }

    Config config_;
    std::unique_ptr<VulkanPresenter> p_;
    std::string device_name_, card_refused_, lost_why_;
    std::vector<std::string> cards_;
    Picture picture_;
    uint32_t max_anisotropy_ = 1, made_ = 0, errors_before_ = 0;
    uint64_t frames_ = 0;
    uint8_t gamma_[3][256] = {};
    std::atomic<bool> lost_{false};
    bool gamma_set_ = false, elsewhere_ = false, well_ = false;
};

}  // namespace

std::unique_ptr<Presenter> Presenter::create(const Config& config, std::string* error) {
    std::string none;
    auto made = std::make_unique<VulkanPresenter>();
    if (!made->init(config, error ? error : &none)) return nullptr;
    return std::make_unique<LastingPresenter>(config, std::move(made));
}

void card_waited(uint32_t seconds) {
    if (seconds == kWaitSaid) qilin::log_error("qilin: Vulkan: the graphics card hasn't finished a frame in %u s (still waiting)\n", kWaitSaid);
    if (seconds < kWaitGivenUp) return;
    constexpr const char* kWhy =
        "The graphics card hasn't finished a frame in 30 seconds: its driver has hung, or another program's overlay or recorder "
        "(Steam's, OBS's, RivaTuner's; the log lists them) holds it. Start the game again. If it happens again, close those "
        "programs or start the game with QILIN_VULKAN_LAYERS=off, and update the graphics driver.";
    qilin::log_error("qilin: Vulkan: %s\n", kWhy);
    std::fflush(nullptr);
    qilin::notify_stop(kWhy);
    std::_Exit(3);
}

void load_driver_ahead() { driver_ahead::begin(); }

}  // namespace qilin::gfx
