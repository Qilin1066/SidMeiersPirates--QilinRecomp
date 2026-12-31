#pragma once

#include "win32_thunks.hpp"

#include <array>
#include <chrono>
#include <functional>
#include <string>
#include <vector>

namespace pirates {

struct Win32D3d9AdapterIdentity {
    std::string description = "Pirates Direct3D9 surface bridge";
    std::uint32_t vendor_id{};
    std::uint32_t device_id{};
};

struct Win32D3d9DisplayMode {
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t refresh_rate;
    std::uint32_t format;
    bool operator==(const Win32D3d9DisplayMode&) const = default;
};

// Optional clock for virtual refresh pacing. All samples use the same
// monotonic, nonnegative time base. A failed or short wait rejects delivery.
// Calls run outside the bridge dispatch mutex. The scheduler must not wait
// for another thread to Present through the same bridge.
class Win32D3d9RefreshScheduler {
public:
    virtual ~Win32D3d9RefreshScheduler() = default;
    [[nodiscard]] virtual std::chrono::nanoseconds elapsed() const noexcept = 0;
    virtual bool wait_until(std::chrono::nanoseconds deadline) = 0;
};

// Explicit fullscreen emulation for an owned frame sink. A scheduler enables
// interval ONE on the virtual display clock.
// Choose one authorized fixed guest window or a live window validator. The
// validator runs under the bridge dispatch mutex before allocation or capture.
// It must return promptly without reentering the bridge. No host window is created.
struct Win32D3d9HeadlessFullscreen {
    Win32D3d9DisplayMode mode;
    std::uint32_t guest_window{};
    std::shared_ptr<Win32D3d9RefreshScheduler> scheduler{};
    std::function<bool(std::uint32_t)> guest_window_is_live{};
};

struct Win32D3d9Rect {
    std::int32_t left;
    std::int32_t top;
    std::int32_t right;
    std::int32_t bottom;

    bool operator==(const Win32D3d9Rect&) const = default;
};

struct Win32D3d9SurfaceDesc {
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t format;
    bool depth_stencil{};
    bool discardable{};
    bool implicit_color{};
    bool lockable{};
};

enum class Win32D3d9Filter { none, point, linear };

struct Win32D3d9StretchRect {
    std::optional<Win32D3d9Rect> source_rect;
    std::optional<Win32D3d9Rect> destination_rect;
    Win32D3d9Filter filter;
};

struct Win32D3d9Frame {
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t guest_format{};
    std::vector<std::byte> bgra; // Tightly packed, top-to-bottom rows.

    [[nodiscard]] static constexpr std::optional<std::size_t> bgra_size(std::uint32_t width,
                                                                        std::uint32_t height) noexcept {
        constexpr std::uint64_t bytes_per_pixel = 4;
        constexpr std::uint64_t max_frame_bytes = 128u * 1024u * 1024u;
        const auto pixels = std::uint64_t{width} * height;
        if (!pixels || pixels > max_frame_bytes / bytes_per_pixel) {
            return {};
        }
        return static_cast<std::size_t>(pixels * bytes_per_pixel);
    }
};

// A sink owns the frame passed to it. Calls are synchronous and serialized for
// this bridge and run outside its dispatch mutex. Recursive Present on the same
// bridge fails. A sink can make another COM call using its own guest stack.
// A sink must not wait for another thread to Present through the same bridge.
using Win32D3d9FrameSink = std::function<bool(Win32D3d9Frame)>;

class Win32D3d9Surface {
public:
    virtual ~Win32D3d9Surface() = default;
};

class Win32D3d9Backend {
public:
    virtual ~Win32D3d9Backend() = default;
    // A null allocation reports an unavailable surface. The bridge owns successful results.
    virtual std::unique_ptr<Win32D3d9Surface> create_surface(const Win32D3d9SurfaceDesc& description) = 0;
    // Return the raw 32-bit HRESULT and retain resources for any submitted work internally.
    virtual std::uint32_t stretch_rect(Win32D3d9Surface& source, Win32D3d9Surface& destination,
                                       const Win32D3d9StretchRect& request) = 0;
    [[nodiscard]] virtual bool supports_surface_format(std::uint32_t, bool) const { return false; }
    [[nodiscard]] virtual bool supports_attachment_pair(std::uint32_t, std::uint32_t) const { return false; }
    // Nullopt indicates that this backend has no paired-attachment operation.
    virtual std::optional<std::uint32_t> clear_attachment_pair(Win32D3d9Surface&, Win32D3d9Surface&) { return {}; }
    virtual std::optional<std::uint32_t> capture_frame(const Win32D3d9Surface&, Win32D3d9Frame&) { return {}; }
    [[nodiscard]] virtual bool supports_lockable_backbuffer(std::uint32_t) const { return false; }
    virtual std::optional<std::uint32_t> upload_backbuffer(Win32D3d9Surface&, std::span<const std::byte>) { return {}; }
};

struct Win32D3d9XyzrhwDiffuseVertex {
    float x;
    float y;
    float z;
    float rhw;
    std::uint32_t diffuse;
};

struct Win32D3d9DrawState {
    bool depth_test{true};
    bool depth_write{true};
    std::uint32_t depth_compare{4}; // D3DCMP_LESSEQUAL
    std::uint32_t cull{3}; // D3DCULL_CCW
    bool alpha_blend{};
    std::uint32_t source_blend{2}; // D3DBLEND_ONE
    std::uint32_t destination_blend{1}; // D3DBLEND_ZERO
    std::optional<Win32D3d9Rect> viewport_clip{}; // Half-open XYZRHW scissor; null uses the full target.
};

// Optional companion interface implemented by a surface backend with a real
// draw path. The bridge owns and validates the vertices for the duration of
// the call. An asynchronous backend must retain its own copy before returning.
class Win32D3d9DrawBackend {
public:
    virtual ~Win32D3d9DrawBackend() = default;
    virtual std::uint32_t draw_primitive_up(Win32D3d9Surface& color, Win32D3d9Surface& depth,
        std::span<const Win32D3d9XyzrhwDiffuseVertex> vertices, const Win32D3d9DrawState& state) = 0;
};

struct Win32D3d9XyzrhwDiffuseTextureVertex {
    float x;
    float y;
    float z;
    float rhw;
    std::uint32_t diffuse;
    float u;
    float v;
};

inline constexpr std::uint32_t win32_d3d9_stage0_texture_max_extent = 2048;
inline constexpr float win32_d3d9_stage0_texture_uv_bound = 65536.0f;

enum class Win32D3d9TextureOp : std::uint8_t {
    select_texture, modulate_texture_diffuse, modulate_texture_current, keep_current,
};

struct Win32D3d9TextureCombiner {
    Win32D3d9TextureOp color{Win32D3d9TextureOp::select_texture};
    Win32D3d9TextureOp alpha{Win32D3d9TextureOp::select_texture};
};

// Bounded stage-0 A8R8G8B8 texture profile. Uploads use tightly packed BGRA.
// A null stage0 selects the diffuse-only pipeline for disabled texture stages.
// The backend owns all data needed beyond the span's call lifetime.
class Win32D3d9TextureBackend {
public:
    virtual ~Win32D3d9TextureBackend() = default;
    [[nodiscard]] virtual bool supports_stage0_texture() const = 0;
    virtual std::unique_ptr<Win32D3d9Surface> create_texture(std::uint32_t width, std::uint32_t height) = 0;
    virtual std::uint32_t upload_texture(Win32D3d9Surface& texture, std::span<const std::byte> tight_bgra) = 0;
    virtual std::uint32_t draw_primitive_up_texture(Win32D3d9Surface& color, Win32D3d9Surface& depth,
        const Win32D3d9Surface* stage0, std::span<const Win32D3d9XyzrhwDiffuseTextureVertex> vertices,
        const Win32D3d9DrawState& state, const Win32D3d9TextureCombiner& combiner) = 0;
};

struct Win32D3d9XyzrhwDiffuseDualTextureVertex {
    float x;
    float y;
    float z;
    float rhw;
    std::uint32_t diffuse;
    float u0;
    float v0;
    float u1;
    float v1;
};

// Optional extension of the point/clamp profile for two sampled texture stages.
// The bridge resolves each stage's coordinate index before sending the vertices.
class Win32D3d9DualTextureBackend {
public:
    virtual ~Win32D3d9DualTextureBackend() = default;
    [[nodiscard]] virtual bool supports_dual_texture() const = 0;
    virtual std::uint32_t draw_primitive_up_dual_texture(Win32D3d9Surface& color, Win32D3d9Surface& depth,
        const std::array<const Win32D3d9Surface*, 2>& textures,
        std::span<const Win32D3d9XyzrhwDiffuseDualTextureVertex> vertices, const Win32D3d9DrawState& state,
        const std::array<Win32D3d9TextureCombiner, 2>& combiners) = 0;
};

// Optional support for full clears of standalone A8 and selected depth attachments.
class Win32D3d9ExplicitClearBackend {
public:
    virtual ~Win32D3d9ExplicitClearBackend() = default;
    [[nodiscard]] virtual bool supports_explicit_alpha_depth_clear(std::uint32_t depth_format) const = 0;
    virtual std::uint32_t clear_explicit_alpha_depth(Win32D3d9Surface& color, Win32D3d9Surface& depth,
        std::uint32_t argb, float z, std::optional<std::uint8_t> stencil) = 0;
};

// The bridge serializes dispatch to its dedicated writable x86 arena and backend.
// The backend must be exclusive to the bridge during dispatch and must not reenter it.
// Concurrent callers keep their object references live and use stacks and outputs disjoint
// from each other and from the arena. The bridge and memory must outlive all calls.
// An opted-in backend can provide implicit windowed attachments and deliver a
// host-owned frame to an explicit sink and implement the bounded draw and texture profiles.
class Win32D3d9 {
public:
    Win32D3d9(std::uint32_t arena_address, std::uint32_t arena_size, std::shared_ptr<Win32D3d9Backend> backend);
    Win32D3d9(std::uint32_t arena_address, std::uint32_t arena_size, std::shared_ptr<Win32D3d9Backend> backend,
              Win32D3d9AdapterIdentity adapter);
    Win32D3d9(std::uint32_t arena_address, std::uint32_t arena_size, std::shared_ptr<Win32D3d9Backend> backend,
              Win32D3d9AdapterIdentity adapter, std::vector<Win32D3d9DisplayMode> display_modes);
    Win32D3d9(std::uint32_t arena_address, std::uint32_t arena_size, std::shared_ptr<Win32D3d9Backend> backend,
              Win32D3d9AdapterIdentity adapter, std::vector<Win32D3d9DisplayMode> display_modes,
              std::optional<Win32D3d9DisplayMode> current_display_mode);
    Win32D3d9(std::uint32_t arena_address, std::uint32_t arena_size, std::shared_ptr<Win32D3d9Backend> backend,
              Win32D3d9AdapterIdentity adapter, std::vector<Win32D3d9DisplayMode> display_modes,
              std::optional<Win32D3d9DisplayMode> current_display_mode, Win32D3d9FrameSink frame_sink);
    Win32D3d9(std::uint32_t arena_address, std::uint32_t arena_size, std::shared_ptr<Win32D3d9Backend> backend,
              Win32D3d9AdapterIdentity adapter, std::vector<Win32D3d9DisplayMode> display_modes,
              std::optional<Win32D3d9DisplayMode> current_display_mode, Win32D3d9FrameSink frame_sink,
              std::optional<Win32D3d9HeadlessFullscreen> headless_fullscreen);
    ~Win32D3d9();
    Win32D3d9(const Win32D3d9&) = delete;
    Win32D3d9& operator=(const Win32D3d9&) = delete;

    // Preflight the virtual X8 mode and space for both lock spans and the COM objects.
    [[nodiscard]] static bool headless_fullscreen_mode_fits(Win32D3d9DisplayMode mode,
                                                            std::uint32_t arena_size) noexcept;

    // An opted-in caller binds these exports and installs the bridge in Win32ThunkOptions.
    // Win32Thunks::imports() remains the export table for default runs.
    [[nodiscard]] static std::span<const Pe32ImportThunk> imports() noexcept;
    [[nodiscard]] static std::span<const std::uint32_t> thunk_pages() noexcept;
    [[nodiscard]] static std::optional<Win32ThunkDescription> describe(std::uint32_t address) noexcept;
    bool invoke(X86ThreadState& thread, const X86Memory& memory);

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pirates
