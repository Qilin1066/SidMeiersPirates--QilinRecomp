#include "aspect.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <utility>

#include "game_addresses.hpp"
#include "host.hpp"

namespace qilin::host {

namespace at = game::at;

namespace {

constexpr uint32_t kMouseFirst = 0x200, kMouseLast = 0x20D, kWheel = 0x20A;  // WM_MOUSEMOVE to WM_XBUTTONDBLCLK
constexpr float kOwnShape = 4.0f / 3.0f;

float ldf(const rt::Context& c, uint32_t a) { return std::bit_cast<float>(ld32(c, a)); }
double ldd(const rt::Context& c, uint32_t a) {
    return std::bit_cast<double>(uint64_t(ld32(c, a)) | uint64_t(ld32(c, a + 4)) << 32);
}
std::array<float, 6> frustum_at(const rt::Context& c, uint32_t a) {
    std::array<float, 6> f;
    for (uint32_t k = 0; k < 6; ++k) f[k] = ldf(c, a + 4 * k);
    return f;
}
bool parallel_at(const rt::Context& c, uint32_t a) { return (ld32(c, a + at::kFrustumParallel) & 0xFF) != 0; }

}  // namespace

bool plane_frustum(const std::array<float, 6>& f, bool parallel) {
    return !parallel && f[0] == -0.5f && f[1] == 0.5f && f[2] == 0.375f && f[3] == -0.375f;
}

bool picture_frustum(const std::array<float, 6>& f, bool parallel) {
    if (parallel || plane_frustum(f, parallel)) return false;
    const float width = f[1] - f[0], height = f[2] - f[3];
    return width > 0 && height > 0 && std::fabs(width / height / kOwnShape - 1) < 0.01f;
}

GameView& game_view() {
    static GameView view;
    return view;
}

void GameView::set_shape(float aspect) {
    const float widen = std::isfinite(aspect) ? std::clamp(aspect / kOwnShape, 1.0f, 3.0f) : 1.0f;
    const float exact = std::fabs(widen - 1) < 0.001f ? 1.0f : widen;  // (4:3 is the game's own, to the bit)
    if (exact == widen_) return;
    options_.widen = widen_ = exact;
    layout_.set(options_);
    stale_ = true;
}

void GameView::set_hud(HudOptions::Side side) {
    if (side == options_.side) return;
    options_.side = side;
    layout_.set(options_);
    stale_ = true;
}

void GameView::set_insets(bool custom, float x, float y) {
    options_.custom = custom, options_.inset_x = x, options_.inset_y = y;
    layout_.set(options_);
}

void GameView::keep(rt::Context& c, uint32_t function, uint32_t address, uint32_t count) {
    if (kept_count_ == kept_.size()) rt::trap(function, "the game's cameras call each other deeper than the runtime keeps");
    Kept& k = kept_[kept_count_++];
    k.function = function, k.address = address, k.count = count;
    for (uint32_t n = 0; n < count; ++n) k.words[n] = ld32(c, address + 4 * n);
}

void GameView::put_back(rt::Context& c, uint32_t function) {
    if (!kept_count_ || kept_[kept_count_ - 1].function != function) return;
    const Kept& k = kept_[--kept_count_];
    for (uint32_t n = 0; n < k.count; ++n) st32(c, k.address + 4 * n, k.words[n]);
}

// Called only for a picture wider than the game's own.
void GameView::widen_frustum(rt::Context& c, uint32_t function, uint32_t frustum) {
    keep(c, function, frustum, 2);
    for (uint32_t k = 0; k < 2; ++k) st32(c, frustum + 4 * k, std::bit_cast<uint32_t>(ldf(c, frustum + 4 * k) * widen_));
}

void GameView::set_camera(rt::Context& c) {
    const uint32_t frustum = arg(c, 4);
    const auto f = frustum_at(c, frustum);
    const bool parallel = parallel_at(c, frustum);
    const uint32_t target = ld32(c, c.ecx + at::kRendererTarget);
    const bool picture = target && ld32(c, target + at::kTargetWidth) == ld32(c, at::kWidth) &&
                         ld32(c, target + at::kTargetHeight) == ld32(c, at::kHeight);
    camera_.fov_y = 2 * std::atan(std::max(0.5f * (f[2] - f[3]), 1e-4f));
    camera_.near_plane = f[4], camera_.far_plane = f[5];
    if (plane_frustum(f, parallel)) camera_.kind = DrawingCamera::Kind::Plane;
    else if ((picture || mirrors_ || copies_) && picture_frustum(f, parallel)) camera_.kind = DrawingCamera::Kind::Scene;
    else camera_.kind = DrawingCamera::Kind::Other;
    if (widen_ != 1 && camera_.kind == DrawingCamera::Kind::Scene) widen_frustum(c, at::kSetCamera, frustum);
}

// A message of the mouse's: its place in the picture becomes the one of the game's plane that is shown there. Past the
// plane's sides the game's own hit tests get a place beside everything, and its pointer the exact one.
void GameView::input(rt::Context& c) {
    moved_ = false;
    const uint32_t message = c.eax;
    if (message < kMouseFirst || message > kMouseLast || (layout_.options().plain() && !layout_.narrower())) return;
    const uint32_t width = ld32(c, at::kWidth), height = ld32(c, at::kHeight);
    if (!width || !height) return;
    const uint32_t place = arg(c, 0);
    if (message == kWheel) {  // its place is the screen's: moved by as much as the pointer's last one was
        keep(c, at::kWindowInput, c.esp + 4, 1);
        st32(c, c.esp + 4, ((place + shift_x_) & 0xFFFF) | ((place >> 16) + shift_y_) << 16);
        return;
    }
    const auto [x, y] = layout_.to_plane((float(place & 0xFFFF) + 0.5f) / float(width), (float(place >> 16) + 0.5f) / float(height));
    plane_x_ = int32_t(std::floor(x * at::kLayoutWidth)), plane_y_ = int32_t(std::floor(y * at::kLayoutHeight));
    const auto pixel = [](float v, uint32_t size) {
        constexpr uint32_t kBeside = 0x7FFF;
        return v >= 0 && v < 1 ? uint32_t(v * float(size)) : kBeside;
    };
    keep(c, at::kWindowInput, c.esp + 4, 1);
    const uint32_t to_x = pixel(x, width), to_y = pixel(y, height);
    st32(c, c.esp + 4, to_x | to_y << 16);
    shift_x_ = to_x - (place & 0xFFFF), shift_y_ = to_y - (place >> 16);
    clicks_x_ = ld32(c, at::kClickX), clicks_y_ = ld32(c, at::kClickY);
    st32(c, at::kClickX, 0x80000000u);  // (to see whether it is a click)
    pointer_ = message == kMouseFirst;
    moved_ = true;
}

void GameView::input_done(rt::Context& c) {
    put_back(c, at::kWindowInput);
    if (!std::exchange(moved_, false)) return;
    if (ld32(c, at::kClickX) == 0x80000000u) st32(c, at::kClickX, clicks_x_);
    else st32(c, at::kClickX, uint32_t(plane_x_)), st32(c, at::kClickY, uint32_t(plane_y_));
    if (pointer_) st32(c, at::kPointerX, uint32_t(plane_x_)), st32(c, at::kPointerY, uint32_t(plane_y_));
}

// The cameras compute their planes when they are moved, and the 2D's never are.
void GameView::refresh_cameras(rt::Context& c) {
    stale_ = false;
    const uint32_t eax = c.eax, ecx = c.ecx, edx = c.edx, to = c.ret_to;
    const uint32_t interface = ld32(c, at::kInterface);
    for (const uint32_t camera : {ld32(c, at::kMainCamera), ld32(c, at::kPlaneCamera), interface ? ld32(c, interface) : 0u})
        if (camera) {
            call_guest_this(c, at::kCameraPlanes, camera, {camera + at::kCameraFrustum});
            call_guest_this(c, at::kCameraUpdate, camera, {});
        }
    c.eax = eax, c.ecx = ecx, c.edx = edx, c.ret_to = to;
}

// Some of the game's work goes by a frame's whole milliseconds and drops the rest: next to nothing of the frames it was
// made for, all of one shorter than a millisecond. With a frame rate asked for the rest counts towards the next frame's.
void GameView::clock(rt::Context& c) {
    clocked_ = clock::now();
    if (even_clock_) {
        const double ms = ldd(c, at::kFrameSeconds) * 1000 + left_over_;
        if (ms >= 0 && ms < 1000) {
            const double whole = std::floor(ms);
            left_over_ = ms - whole;
            st32(c, at::kFrameMilliseconds, uint32_t(whole));
        }
    }
    if (stale_) refresh_cameras(c);
}

// A wider picture sees past the end of a room's walls, as the ballroom's: there it is as black as the scene asked for.
void GameView::restore_background(rt::Context& c) {
    const uint32_t renderer = ld32(c, at::kRenderer);
    if (!renderer) return;
    uint32_t colour = 0xFF;
    for (uint32_t k = 0; k < 3; ++k) colour = colour << 8 | uint32_t(std::clamp(ldf(c, at::kBackground + 4 * k), 0.0f, 1.0f) * 255);
    st32(c, renderer + at::kRendererBackground, colour);
}

void GameView::before(rt::Context& c, uint32_t function) {
    switch (function) {
    case at::kSetCamera: set_camera(c); return;
    case at::kReflection: ++mirrors_; return;
    case at::kDissolve:
    case at::kGlow: ++copies_; return;
    case at::kWindowInput: input(c); return;
    case at::kCameraPlanes:
    case at::kCameraUpdate:
    case at::kCameraRay:
    case at::kCameraProjection: {
        if (widen_ == 1) return;
        const uint32_t frustum = function == at::kCameraPlanes ? arg(c, 0)
                                 : (function == at::kCameraProjection ? arg(c, 0) : c.ecx) + at::kCameraFrustum;
        const auto f = frustum_at(c, frustum);
        const bool parallel = parallel_at(c, frustum);
        // (The 2D's planes too: what the game puts at a place of the world past the plane's sides is there to be seen.)
        if (picture_frustum(f, parallel) || ((function == at::kCameraUpdate || function == at::kCameraPlanes) && plane_frustum(f, parallel) && !options_.stretched()))
            widen_frustum(c, function, frustum);
        return;
    }
    case at::kLayoutToWorld: {
        if (!layout_.narrower()) return;
        const float x = 0.5f + (float(int32_t(arg(c, 0))) / at::kLayoutWidth - 0.5f) / widen_;
        keep(c, function, c.esp + 4, 1);
        st32(c, c.esp + 4, uint32_t(int32_t(std::lround(x * at::kLayoutWidth))));
        return;
    }
    default: return;
    }
}

void GameView::after(rt::Context& c, uint32_t function) {
    switch (function) {
    case at::kReflection:
        --mirrors_;
        if (widen_ > 1) restore_background(c);
        return;
    case at::kDissolve:
    case at::kGlow: --copies_; return;
    case at::kWindowInput: input_done(c); return;
    case at::kClock: clock(c); return;
    case at::kWorldToLayout: {
        if (options_.plain() && !layout_.narrower()) return;
        const uint32_t to_x = ld32(c, c.esp + 12), to_y = ld32(c, c.esp + 16);  // (the return address is popped)
        float x = float(int32_t(ld32(c, to_x))) / at::kLayoutWidth;
        if (layout_.narrower()) {
            x = 0.5f + (x - 0.5f) * widen_;
            st32(c, to_x, uint32_t(int32_t(std::lround(x * at::kLayoutWidth))));
        }
        layout_.label(x, float(int32_t(ld32(c, to_y))) / at::kLayoutHeight);
        return;
    }
    default: put_back(c, function); return;
    }
}

}  // namespace qilin::host
