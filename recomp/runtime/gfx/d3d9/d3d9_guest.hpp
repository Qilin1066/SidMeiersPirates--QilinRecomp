#pragma once

#include "d3d9_host.hpp"
#include "d3d9_methods.hpp"
#include "d3d9_programs.hpp"
#include "d3d9_renderer.hpp"

// The full D3D9 front end: guest COM objects, resources, locks and device state over a Renderer.
namespace pirates::d3d9 {

struct GuestExtent {
    std::uint32_t width{};
    std::uint32_t height{};
};

// A finished backbuffer, still the renderer's. The sink may pass it on or read it; it holds no reference afterwards.
struct FinishedFrame {
    ImageView color;
    std::shared_ptr<Image> depth;                              // The bound depth surface, if it has the same size.
    std::span<const std::uint16_t, 3 * 256> gamma;             // Red, green, blue.
    bool gamma_changed{};                                      // Since the last frame.
    std::uint32_t width{};
    std::uint32_t height{};
    bool waits{};                                              // The interval asks for the display's refresh.
};
using ImageSink = std::function<bool(const FinishedFrame&)>;

struct CursorPicture {
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t hot_x{};
    std::uint32_t hot_y{};
    std::vector<std::byte> bgra;
};

struct GuestRange {
    std::uint32_t address{};
    std::uint32_t size{};
};

// Frames a developer wants recorded (d3d9_record.hpp), counted from one. Consecutive ones share a recording.
struct RecordConfig {
    std::function<bool(std::uint64_t frame)> wanted{};
    std::function<void(std::uint64_t first, std::span<const std::byte>)> finished{};
};

// What the guest had set for a draw that says where it is seen. Valid during the call.
struct DrawFacts {
    const Matrix& view;
    const Matrix& projection;
    const Matrix& world;
    bool pretransformed{};
    bool vertex_shader{};
    std::uint8_t made_coords{}; // The stages whose texture coordinates are the eye's position, a bit each.
};

struct GuestConfig {
    AdapterIdentity adapter{};
    std::vector<DisplayMode> display_modes{};
    std::optional<DisplayMode> current_mode{};
    // Takes the picture on the graphics card, so that nothing is read back. Without one, frame_sink is required.
    // False reports a lost device.
    ImageSink image_sink{};
    // Receives every presented frame outside the dispatch lock. False reports a lost device.
    FrameSink frame_sink{};
    // The backbuffer's size, before its images are made.
    std::function<void(std::uint32_t, std::uint32_t)> picture_size{};
    // Called before each draw that reaches the renderer.
    std::function<void(const DrawCall&, const DrawFacts&)> before_draw{};
    // Paces presentation intervals DEFAULT and ONE. Without it every Present is delivered at once.
    std::shared_ptr<RefreshScheduler> scheduler{};
    // The time since any fixed moment, which the raster status follows. Without one the beam moves with each query.
    std::function<std::chrono::nanoseconds()> clock{};
    // Null accepts any nonzero fullscreen window.
    std::function<bool(std::uint32_t)> window_is_live{};
    // Resolves a zero windowed backbuffer extent. Null rejects such a request.
    std::function<std::optional<GuestExtent>(std::uint32_t)> client_extent{};
    // What the virtual tables hold for a method. The diagnostic's tokens (guest_token) if null.
    std::function<std::uint32_t(GuestInterface, std::uint32_t)> method_address{};
    // More writable guest memory for buffers and locks, of at least this size, once the arena is full.
    std::function<std::optional<GuestRange>(std::uint32_t)> more_memory{};
    // The device's own cursor: a picture (null hides it) and where the guest puts it.
    std::function<void(const CursorPicture*)> cursor{};
    std::function<void(std::int32_t, std::int32_t)> cursor_position{};
    // Names each unsupported request once. Called under the dispatch lock; it must not reenter the bridge.
    std::function<void(std::string_view)> report{};
    // Nothing is recorded, at no cost, without both functions.
    RecordConfig record{};
};

// The arena must be dedicated, writable guest memory. It holds the COM objects, the contents of vertex and index
// buffers, and the bits of every locked surface, so it bounds them.
[[nodiscard]] std::shared_ptr<Engine> make_guest_engine(std::uint32_t arena_address, std::uint32_t arena_size,
                                                                 std::shared_ptr<Renderer> renderer,
                                                                 GuestConfig config);

} // namespace pirates::d3d9
