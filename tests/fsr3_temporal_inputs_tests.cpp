#include "fsr3_temporal_inputs.hpp"

#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {

using namespace pirates::smoke;

void check(bool condition, const char* detail) {
    if (!condition) {
        throw std::runtime_error(detail);
    }
}

bool near(float observed, float expected) {
    return std::abs(observed - expected) < 1e-6f;
}

void check_jitter() {
    const auto first = fsr3_jitter(0, 128, 256);
    const auto second = fsr3_jitter(1, 128, 256);
    const auto third = fsr3_jitter(2, 128, 256);
    check(first && near(first->x, 0.f) && near(first->y, -1.f / 6.f), "First Halton sample");
    check(second && near(second->x, -0.25f) && near(second->y, 1.f / 6.f), "Second Halton sample");
    check(third && near(third->x, 0.25f) && near(third->y, -7.f / 18.f), "Third Halton sample");

    const auto wrapped = fsr3_jitter(32, 128, 256);
    const auto native_wrapped = fsr3_jitter(8, 128, 128);
    const auto noninteger_scale_wrapped = fsr3_jitter(18, 80, 120);
    check(wrapped && near(wrapped->x, first->x) && near(wrapped->y, first->y), "2x jitter phase wraps");
    check(native_wrapped && near(native_wrapped->x, first->x) && near(native_wrapped->y, first->y),
          "Native-resolution jitter phase wraps");
    check(noninteger_scale_wrapped && near(noninteger_scale_wrapped->x, first->x) &&
          near(noninteger_scale_wrapped->y, first->y), "1.5x jitter phase wraps");
    check(!fsr3_jitter(0, 0, 256) && !fsr3_jitter(0, 128, 64) &&
          !fsr3_jitter(0, 1, std::numeric_limits<std::uint32_t>::max()), "Invalid jitter extents");
}

void check_motion() {
    constexpr Fsr3ClipPosition current{0.5f, -0.25f, 2.f};
    constexpr Fsr3ClipPosition previous{-0.5f, 0.25f, 1.f};
    const auto motion = fsr3_motion_pixels(current, previous, 320, 160, true);
    check(motion && near(motion->x, -120.f) && near(motion->y, 30.f),
          "Perspective-divided current-to-previous motion for positive-height Vulkan viewport");
    const auto flipped = fsr3_motion_pixels(current, previous, 320, 160, true, Fsr3ViewportY::negative_height);
    check(flipped && near(flipped->x, -120.f) && near(flipped->y, -30.f),
          "Negative-height Vulkan viewport reverses only screen Y");

    // A static point has the same unjittered NDC in both frames, even though the
    // caller applies independent jitter to the two projections used for rendering.
    const auto jitter_a = fsr3_jitter(0, 128, 256);
    const auto jitter_b = fsr3_jitter(1, 128, 256);
    constexpr Fsr3ClipPosition stationary{1.f, -0.5f, 4.f};
    const auto still = fsr3_motion_pixels(current, stationary, 320, 160, true);
    check(jitter_a && jitter_b && !near(jitter_a->x, jitter_b->x) &&
          still && near(still->x, 0.f) && near(still->y, 0.f),
          "Different render jitter does not produce motion for a static point");
}

void check_invalid_history() {
    constexpr Fsr3ClipPosition visible{0.5f, 0.25f, 1.f};
    constexpr float infinity = std::numeric_limits<float>::infinity();
    constexpr float nan = std::numeric_limits<float>::quiet_NaN();
    check(!fsr3_motion_pixels(visible, visible, 64, 32, false), "Camera cut discards motion history");
    check(!fsr3_motion_pixels(visible, visible, 0, 32, true) &&
          !fsr3_motion_pixels(visible, visible, 64, 0, true), "Invalid render extents discard motion");
    check(!fsr3_motion_pixels(visible, {0.f, 0.f, 0.f}, 64, 32, true) &&
          !fsr3_motion_pixels({0.f, 0.f, -1.f}, visible, 64, 32, true),
          "Eye plane and behind-eye clip positions discard motion");
    check(!fsr3_motion_pixels(visible, {0.f, nan, 1.f}, 64, 32, true) &&
          !fsr3_motion_pixels({0.f, 0.f, infinity}, visible, 64, 32, true) &&
          !fsr3_motion_pixels(visible, {0.f, 0.f, nan}, 64, 32, true),
          "Non-finite clip positions discard motion");
    check(!fsr3_motion_pixels({std::numeric_limits<float>::max(), 0.f, std::numeric_limits<float>::min()},
                              visible, 64, 32, true), "Unrepresentable pixel motion is rejected");
}

} // namespace

int main() {
    try {
        check_jitter();
        check_motion();
        check_invalid_history();
        std::cout << "PASS: FSR 3 Halton jitter, Vulkan pixel motion and history boundary\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
