// The settings menu's picture options without the game: the 2D's layout, the cameras and the pointer around the game's
// functions, the picture renderer's calls and its drawing (where there is a Vulkan device), textures as pixels.
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <fstream>
#include <numbers>
#include <vector>

#include "aspect.hpp"
#include "comfort_rules.hpp"
#include "d3d9_picture_renderer.hpp"
#include "fight_rules.hpp"
#include "film_bars.hpp"
#include "d3d9_program_keys.hpp"
#include "game_addresses.hpp"
#include "game_repairs.hpp"
#include "host.hpp"
#include "hud_layout.hpp"
#include "journal.hpp"
#include "original_faults.hpp"
#include "scene_motion.hpp"
#include "scene_rules.hpp"
#include "texture_decode.hpp"
#include "texture_levels.hpp"
#include "texture_packs.hpp"

using namespace qilin;
using namespace qilin::host;
namespace at = qilin::game::at;
namespace d3d9 = pirates::d3d9;

namespace {
int g_updates = 0;
void updated(rt::Context& c) {  // the game's function: what a hook sees of it
    game_view().before(c, at::kCameraUpdate);
    ++g_updates;
    c.ret_to = ld32(c, c.esp), c.esp += 4;
    game_view().after(c, at::kCameraUpdate);
}
// The planes that decide what is drawn: as wide as what shows it, or things at the sides come and go.
float g_planes = 0;
void planes(rt::Context& c) {
    const uint32_t frustum = ld32(c, c.esp + 4);
    game_view().before(c, at::kCameraPlanes);
    if (frustum == c.ecx + at::kCameraFrustum) g_planes = std::max(g_planes, std::bit_cast<float>(ld32(c, frustum + 4)));
    c.ret_to = ld32(c, c.esp), c.esp += 8;
    game_view().after(c, at::kCameraPlanes);
}
const gen::Entry kUpdate{at::kCameraUpdate, updated}, kPlanes{at::kCameraPlanes, planes};
}  // namespace
namespace qilin::gen {
const Entry* lookup(uint32_t address) { return address == kUpdate.addr ? &kUpdate : address == kPlanes.addr ? &kPlanes : nullptr; }
}  // namespace qilin::gen

namespace {

int g_failed = 0;
void check(bool good, const char* what, int line) {
    if (!good) ++g_failed, std::printf("line %d: %s\n", line, what);
}
#define CHECK(...) check((__VA_ARGS__), #__VA_ARGS__, __LINE__)
bool near(float a, float b, float slack = 1e-4f) { return std::fabs(a - b) <= slack; }

void layout() {
    HudLayout l;
    const Box corner{0.02f, 0.03f, 0.2f, 0.1f}, in_it{0.03f, 0.04f, 0.1f, 0.09f}, centre{0.4f, 0.8f, 0.6f, 0.9f}, right{0.8f, 0.9f, 0.98f, 0.97f};
    const auto next_frame = [&] { l.next_frame(), l.world(); };
    l.world();
    const auto frame = [&] {
        for (const Box& b : {corner, in_it, centre, right}) (void)l.place(b, Piece::Part);
        next_frame();
    };
    frame();
    CHECK(l.place(corner, Piece::Part) == View{});  // 4:3: nothing moves
    HudOptions o;
    o.widen = 1.5f;
    l.set(o);
    frame();
    const float w = 1 / 1.5f, side = 0.5f - 0.5f * w;
    View v = *l.place(corner, Piece::Part);
    CHECK(near(v.x, 0) && near(v.width, w) && near(v.height, 1) && near(v.y, 0));
    CHECK(*l.place(in_it, Piece::Part) == v);  // with the panel it is on
    CHECK(near(l.place(right, Piece::Part)->x, 2 * side));
    CHECK(near(l.place(centre, Piece::Part)->x, side));
    CHECK(*l.place(Box{0, 0, 1, 1}, Piece::Cover) == View{});
    // The pointer finds a piece where it is seen, and its place in the game's plane.
    const auto [x, y] = l.to_plane(0.1f * w, 0.05f);
    CHECK(near(x, 0.1f) && near(y, 0.05f));
    const auto [cx, cy] = l.to_plane(0.5f, 0.85f);
    CHECK(near(cx, 0.5f) && near(cy, 0.85f));
    CHECK(l.to_plane(0.0f, 0.5f).first < 0);
    // Parked beside the plane: not seen, unless the world has it there.
    CHECK(!l.place(Box{1.02f, 0.4f, 1.1f, 0.5f}, Piece::Part));
    l.label(1.06f, 0.48f);
    CHECK(l.place(Box{1.02f, 0.45f, 1.1f, 0.5f}, Piece::Part).has_value());
    next_frame();
    // What stands at a place of the world doesn't go to the side.
    l.label(0.1f, 0.36f);
    l.label(0.05f, 0.46f, HudLayout::Anchor::Left);
    CHECK(near(l.place(Box{0.02f, 0.33f, 0.18f, 0.37f}, Piece::Part)->x, side));
    CHECK(near(l.place(Box{0.05f, 0.43f, 0.18f, 0.47f}, Piece::Part)->x, side));
    CHECK(near(l.place(Box{0.05f, 0.63f, 0.18f, 0.67f}, Piece::Part)->x, 0));
    frame();
    frame();
    // A panel in a corner goes to its side without the middle's pieces that reach it, whatever of the world is near.
    const Box keys{0.8f, 0.72f, 0.99f, 0.99f}, key{0.82f, 0.74f, 0.87f, 0.8f}, crew{0.25f, 0.85f, 0.81f, 0.95f};
    for (const Box& b : {crew, key, keys}) (void)l.place(b, Piece::Part);
    l.label(0.9f, 0.8f);
    next_frame();
    CHECK(near(l.place(keys, Piece::Part)->x, 2 * side) && near(l.place(key, Piece::Part)->x, 2 * side));
    CHECK(near(l.place(crew, Piece::Part)->x, side));
    next_frame();
    frame();
    // New lines under a text that stands in the middle stay with it in their first frame too, and so with an old one; a
    // new piece that touches nothing goes to its side.
    const Box text{0.24f, 0.7f, 0.7f, 0.75f}, line{0.24f, 0.755f, 0.34f, 0.79f}, next{0.24f, 0.795f, 0.3f, 0.83f}, lone{0.24f, 0.3f, 0.34f, 0.35f};
    for (const Box& b : {text, line, next}) CHECK(near(l.place(b, Piece::Part)->x, side));
    CHECK(near(l.place(lone, Piece::Part)->x, 0));
    next_frame();
    for (const Box& b : {text, line}) (void)l.place(b, Piece::Part);
    next_frame();
    CHECK(near(l.place(next, Piece::Part)->x, side) && near(l.place(lone, Piece::Part)->x, 0));
    next_frame();
    frame();
    // A text at a place of the world leaves the HUD it passes alone.
    l.label(0.1f, 0.35f), (void)l.place(Box{0.05f, 0.33f, 0.15f, 0.36f}, Piece::Part);
    for (const Box& b : {corner, in_it, centre, right}) (void)l.place(b, Piece::Part);
    next_frame();
    l.label(0.1f, 0.06f), l.label(0.065f, 0.06f);
    CHECK(near(l.place(Box{0.05f, 0.04f, 0.15f, 0.07f}, Piece::Part)->x, side) && near(l.place(in_it, Piece::Part)->x, 0));
    CHECK(near(l.place(Box{0.02f, 0.03f, 0.2f, 0.25f}, Piece::Part)->x, 0));
    next_frame();
    next_frame();
    frame();
    // Without the world it is a page of its own, whatever it covers; the world's first picture after it has its HUD at the
    // sides.
    l.next_frame();
    CHECK(near(l.place(corner, Piece::Part)->x, side));
    next_frame();
    CHECK(near(l.place(corner, Piece::Part)->x, 0));
    next_frame();
    for (int part = 0; part < 4; ++part) (void)l.place(Box{0.25f * float(part), 0, 0.25f * float(part + 1), 1}, Piece::Part);
    l.next_frame();
    for (int part = 0; part < 4; ++part) (void)l.place(Box{0.25f * float(part), 0, 0.25f * float(part + 1), 1}, Piece::Part);
    next_frame();
    CHECK(near(l.place(corner, Piece::Part)->x, 0));
    next_frame();
    frame();
    // So has it after a page that the world was behind, as a town's.
    (void)l.place(Box{0, 0, 1, 1}, Piece::Part);
    l.world();
    next_frame();
    CHECK(near(l.place(corner, Piece::Part)->x, 0) && !l.sides());
    next_frame();
    frame();
    // The picture of a room drawn again into a texture, at the cut from it: the new view has no black beside it.
    l.begin_copy();
    (void)l.place(Box{0, 0, 1, 1}, Piece::Part);
    l.world();
    CHECK(l.sides() && near(l.place(corner, Piece::Part)->x, side));
    l.end_copy();
    l.world();
    CHECK(!l.sides() && near(l.place(corner, Piece::Part)->x, 0));
    next_frame();
    frame();
    // A page that covers the plane keeps what is on it.
    CHECK(near(l.place(Box{0, 0, 1, 1}, Piece::Part)->x, side) && near(l.place(corner, Piece::Part)->x, side));
    next_frame();
    CHECK(near(l.place(Box{0, 0.1f, 1, 0.9f}, Piece::Film)->width, w));
    next_frame();
    // So does one of many pieces, from its second frame on, and it has black beside it.
    frame();
    CHECK(!l.sides());
    for (int k = 0; k < 2; ++k) {
        if (k) next_frame();
        for (int part = 0; part < 4; ++part) (void)l.place(Box{0.25f * float(part), 0, 0.25f * float(part + 1), 1}, Piece::Part);
        v = *l.place(corner, Piece::Part);
        CHECK(l.sides() && near(v.x, k ? side : 0));
    }
    next_frame();
    frame();
    CHECK(!l.sides());
    // The corners' distance from the edges.
    o.custom = true, o.inset_x = 0.05f, o.inset_y = 0.1f;
    l.set(o);
    frame();
    v = *l.place(corner, Piece::Part);
    CHECK(near(v.x + corner.left * v.width, 0.05f) && near(v.y + corner.top, 0.1f));
    v = *l.place(right, Piece::Part);
    CHECK(near(v.x + right.right * v.width, 0.95f) && near(v.y + right.bottom, 0.9f));
    o.side = HudOptions::Side::Middle;
    l.set(o);
    frame();
    CHECK(near(l.place(corner, Piece::Part)->x + corner.left * w, 0.05f));
    o = {.side = HudOptions::Side::Stretched, .widen = 1.5f};
    l.set(o);
    frame();
    CHECK(*l.place(corner, Piece::Part) == View{} && near(l.film().width, w) && !l.sides());
    // A painted backdrop of the original's shape: even then its page keeps to it, and the pointer with it.
    l.world();
    CHECK(!l.sides());
    (void)l.place(Box{0, 0, 1, 1}, Piece::Part);
    l.world();
    CHECK(near(l.place(corner, Piece::Part)->x, side) && l.sides());
    l.next_frame();
    CHECK(near(l.to_plane(side, 0.5f).first, 0));
    // ... and so it stays with the next frames.
    for (int k = 0; k < 2; ++k) {
        CHECK(near(l.place(Box{0, 0, 1, 1}, Piece::Part)->x, side));
        l.world();
        CHECK(l.sides());
        l.next_frame();
    }
}

// Upright pictures, names between whole units, the HUD's size, what a phone covers, and films without their bars.
// The game's map: what it draws past the plane's sides, the lower edge with its corner at the picture's right, its buttons.
void map_page() {
    const Box page{0, 0, 1, 1}, map{0, 0, 1, 440.0f / 480}, icon{0.5f, 0.88f, 0.57f, 0.97f}, button{0.82f, 0.69f, 0.91f, 0.81f};
    for (const float widen : {4.0f / 3, 1.75f, 2.5f}) {
        HudLayout l;
        HudOptions o;
        o.widen = widen;
        l.set(o);
        const float side = l.map_side(), w = 1 / widen, middle = 0.5f - 0.5f * w;
        CHECK(near(side, 0.5f * (std::min(widen, 2.0f) - 1)) && l.map_buttons() == side);
        for (int frame = 0; frame < 2; ++frame) {
            CHECK(l.on_map_page() == (frame > 0) && l.has_map_buttons() == (frame > 0));
            (void)l.place(page, Piece::Part), (void)l.place(map, Piece::Part);
            CHECK(!l.over_map() && l.sides());
            (void)l.place(Box{-side, 0, 0.016f, map.bottom}, Piece::Part), (void)l.place(Box{0.984f, 0, 1 + side, map.bottom}, Piece::Part);
            CHECK(l.over_map() && near(l.place(button, Piece::Part)->x, middle));  // (a name on it)
            CHECK(l.place(Box{1.05f, 0.5f, 1.1f, 0.55f}, Piece::Part).has_value());
            CHECK(near(l.place(Box{side + 0.0625f, 1.0f / 3, 1 + side, 1}, Piece::Part)->x, middle));
            CHECK(near(l.place(button, Piece::Part)->x, middle + side * w) && near(l.place(icon, Piece::Part)->x, middle));
            CHECK(l.sides() == (widen > 2) && near(l.kept().width, std::min(widen, 2.0f) * w));
            l.next_frame();
        }
        CHECK(near(l.to_plane(0, 0.5f).first, -0.5f * (widen - 1)));
        // Another page after it.
        (void)l.place(page, Piece::Part);
        CHECK(near(l.place(button, Piece::Part)->x, middle) && l.sides());
        l.next_frame();
        CHECK(!l.on_map_page());
    }
    HudLayout l;
    CHECK(l.map_side() == 0);
}

void shapes() {
    const Box top{0.02f, 0.03f, 0.2f, 0.1f}, bottom{0.8f, 0.9f, 0.98f, 0.97f}, side{0.9f, 0.45f, 0.98f, 0.55f}, centre{0.4f, 0.45f, 0.6f, 0.55f};
    HudLayout l;
    HudOptions o;
    const auto settle = [&] {
        l.set(o);
        for (int k = 0; k < 2; ++k) {
            l.next_frame(), l.world();
            for (const Box& b : {top, bottom, side, centre}) (void)l.place(b, Piece::Part);
        }
        l.next_frame(), l.world();
    };
    o.widen = 0.5f;
    settle();
    View v = *l.place(top, Piece::Part);
    CHECK(near(v.width, 1) && near(v.height, 0.5f) && near(v.x, 0) && near(v.y, 0));
    CHECK(near(l.place(bottom, Piece::Part)->y, 0.5f) && near(l.place(centre, Piece::Part)->y, 0.25f));
    CHECK(near(l.to_plane(0.5f, 0.5f).second, 0.5f) && near(l.to_plane(0.1f, 0.03f).second, 0.06f));
    CHECK(!l.place(Box{0.4f, 1.02f, 0.5f, 1.1f}, Piece::Part));
    // A name over troops, part of a unit further than the game put it: only where the picture has pixels there.
    o.widen = 1.5f;
    settle();
    for (const bool fine : {false, true}) {
        l.set_fine(fine);
        l.label(0.5f, 0.3f, HudLayout::Anchor::Middle, 0.001f, 0.001f);
        v = *l.place(Box{0.45f, 0.29f, 0.55f, 0.32f}, Piece::Part);
        CHECK((v.y > 0) == fine && (v.x > 0.5f - 0.5f / 1.5f) == fine);
        l.next_frame(), l.world();
    }
    // Smaller, each part towards its corner; what stands in the middle keeps its size.
    o.size = 0.5f;
    settle();
    v = *l.place(bottom, Piece::Part);
    CHECK(near(v.height, 0.5f) && near(v.y + v.height, 1) && near(v.x + v.width, 1));
    CHECK(near(l.place(centre, Piece::Part)->height, 1));
    o = {.widen = 1.5f, .clear = {0.1f, 0, 0.1f, 0}};
    settle();
    CHECK(near(l.place(top, Piece::Part)->x + top.left / 1.5f, 0.1f) && near(l.place(centre, Piece::Part)->x, 0.5f - 0.5f / 1.5f));
    CHECK(near(l.place(side, Piece::Part)->x + side.right / 1.5f, 0.9f));
    // A film fills more of a wide picture without its bars, until something else is drawn on it.
    const Box all{0, 0, 1, 1};
    l.next_frame();
    v = *l.place(all, Piece::BarredFilm);
    CHECK(near(v.width, 1.2f / 1.5f) && near(v.height, 1.2f) && l.kept() == v);
    CHECK(near(l.place(all, Piece::Film)->height, 1));
    l.next_frame();
    (void)l.place(all, Piece::BarredFilm);
    (void)l.place(centre, Piece::Part);
    l.next_frame();
    CHECK(near(l.place(all, Piece::BarredFilm)->height, 1));
}

float ldf(const rt::Context& c, uint32_t a) { return std::bit_cast<float>(ld32(c, a)); }
void stf(rt::Context& c, uint32_t a, float v) { st32(c, a, std::bit_cast<uint32_t>(v)); }
void frustum(rt::Context& c, uint32_t a, float right, float top) {
    const std::array<float, 6> f{-right, right, top, -top, 1, 1000};
    for (uint32_t k = 0; k < 6; ++k) stf(c, a + 4 * k, f[k]);
    st32(c, a + 24, 0);
}

// What the game leaves undone: the resets its effects know of, once they are there, and the Piracopedia's flag.
void repairs(rt::Context& c) {
    CHECK(vm().reserve(0x720000, 0x10000, 4, false) && vm().commit(0x720000, 0x10000, 4));
    const uint32_t effects = guest_alloc(16);
    st32(c, at::kEffects, 0);
    CHECK(!settle_effects(c));
    st32(c, at::kEffects, effects);
    st32(c, effects + at::kEffectsLost, 0), st32(c, effects + at::kEffectsLost + 4, 3);
    CHECK(settle_effects(c) && ld32(c, effects + at::kEffectsLost) == 0xFFFFFFFFu && ld32(c, effects + at::kEffectsLost + 4) == 3);
    for (const uint32_t flag : {0u, 1u}) {
        st32(c, at::kPiracopediaFlag, flag);
        settle_piracopedia(c);
        const uint32_t word = ld32(c, at::kPiracopediaFlag);
        CHECK((word & 0xFF) == flag && (word | 1) == at::kNoString);
        settle_piracopedia(c);
        CHECK(ld32(c, at::kPiracopediaFlag) == word);
    }
}

// The game's sentences with a mistake: each put right, nothing behind its place touched, and another left alone.
void spelling(rt::Context& c) {
    CHECK(vm().reserve(0x6F0000, 0x20000, 4, false) && vm().commit(0x6F0000, 0x20000, 4));
    const auto put = [&](uint32_t a, std::string_view text) {
        for (const char ch : text) st8(c, a++, uint8_t(ch));
    };
    for (const Spelling& each : kSpellings) {
        const uint32_t place = each.place + each.from;
        const size_t longest = std::max(std::string_view(each.was).size(), std::string_view(each.is).size() + 1);
        put(place, each.was), st8(c, uint32_t(place + longest), 0x7E);
        settle_spelling(c);
        CHECK(std::strcmp(reinterpret_cast<const char*>(c.mem + place), each.is) == 0 && ld8(c, uint32_t(place + longest)) == 0x7E);
        put(place, "Eine andere Sprache");
        settle_spelling(c);
        CHECK(std::memcmp(c.mem + place, "Eine andere Sprache", 19) == 0);
    }
    const auto one = [&](std::string_view text) {
        put(at::kTextWritten, text), st8(c, uint32_t(at::kTextWritten + text.size()), 0);
        c.esp = 0x8D0000, st32(c, c.esp + 4, at::kTextWritten);
        settle_one(c);
        return std::string(reinterpret_cast<const char*>(c.mem + at::kTextWritten));
    };
    CHECK(one("1 months") == "1 month" && one("11 months") == "11 months" && one("(1 tons, 21 tons, 1 knots)") == "(1 ton, 21 tons, 1 knot)" && one("2,1 tons") == "2,1 tons");
    using namespace scenes;
    CHECK(dance_words(1, 6) == "Now: 4 (left)\nNext: 2 (back)" && dance_words(0, 2) == "Next: 6 (right)" && dance_words(0, 255).empty());
    CHECK(duel_words(1, 0) == "Duck: 2" && duel_words(9, 5) == "Thrust: 4" && duel_words(1, 8).empty() && duel_words(3, 0).empty() && duel_words(0xFFFFFFFF, 0).empty());
}

// Battles and towns at night: what the help there reckons.
void fights() {
    using namespace fight;
    constexpr int32_t kDegree = 0xB60B60;
    CHECK(distance(300, -400) == 550 && distance(-2000000000, 2000000000) > 0 && degrees(90 * kDegree) >= 89);
    CHECK(turn_to_bear(90 * kDegree, 5 * kDegree) == 0 && turn_to_bear(-87 * kDegree, 5 * kDegree) == 0);
    // (Ahead to the right: to the left with the helm, and she comes abeam.)
    CHECK(turn_to_bear(30 * kDegree, 5 * kDegree) < -55 && turn_to_bear(-30 * kDegree, 5 * kDegree) > 55);
    CHECK(turn_to_bear(150 * kDegree, 5 * kDegree) > 55 && turn_to_bear(-150 * kDegree, 5 * kDegree) < -55 && turn_to_bear(INT32_MIN, 0) < 0);
    CHECK(way_out(0, 0, 1200) == 0 && way_out(500000, 0, 1200) == 50 && way_out(500000, 2500, 1200) == 100 && way_out(1, 5000, 0) == 100);
    std::array<int8_t, 27> table{3, 0, 0, 1, 0, 0, 1, 0, 0, 2, 0, 0, 1, 0, 0, 1, 1, 0, 2, 0, 0, 1, 1, 0, 1, 1, 1};
    const Side equal{.crew = 50, .worth = 2, .guns = 10, .speed = 5, .nation = 1};
    const auto other = [&](auto change) { Side s = equal; change(s); return s; };
    const auto is = [&](const Side& hers) { return means(hers, equal, table, 200000, 600000, false); };
    CHECK(is(equal) == Means::Fight && is(other([](Side& s) { s.crew = 0; })) == Means::Strike && is(other([](Side& s) { s.sails = 100; })) == Means::Strike);
    CHECK(is(other([](Side& s) { s.crew = 20, s.guns = 4, s.speed = 6; })) == Means::Flee && is(other([](Side& s) { s.crew = 300; })) == Means::Board);
    CHECK(is(other([](Side& s) { s.crew = 20, s.guns = 4, s.speed = 4; })) == Means::Fight && is(other([](Side& s) { s.guns = 0, s.crew = 60; })) != Means::Strike);
    CHECK(std::string_view(whither(0)) == "ahead" && std::string_view(whither(-10 * kDegree)) == "ahead" && std::string_view(whither(90 * kDegree)) == "to the right" &&
          std::string_view(whither(-135 * kDegree)) == "behind to the left" && std::string_view(whither(INT32_MIN)) == "behind");
    CHECK(std::string_view(spirit(-3)) == "steady" && std::string_view(spirit(25)) == "angry" && std::string_view(spirit(120)) == "routed" && std::string_view(company(-1)) == "Company" &&
          std::string_view(company(9)) == "Officers");
}

// The faults of the original's rules: each put right where it is one, and nothing else touched. (On the memory of the two
// before.)
void original_faults(rt::Context& c) {
    using namespace faults;
    CHECK(vm().reserve(0x810000, 0x50000, 4, false) && vm().commit(0x810000, 0x50000, 4));
    const auto town = [](uint32_t k, uint32_t what) { return at::kTowns + k * at::kTownSize + what; };
    const std::array<std::array<uint8_t, 4>, 4> kPeople{{{250, 4, 255, 0}, {250, 167, 167, 0}, {20, 30, 30, 0}, {240, 250, 250, 0}}};
    for (uint32_t k = 0; k < 4; ++k) st8(c, town(k, at::kTownPeople), kPeople[k][0]), st8(c, town(k, at::kTownSoldiers), k ? 25 : 124);
    before(c, at::kDelivery);
    for (uint32_t k = 0; k < 4; ++k) st8(c, town(k, at::kTownPeople), kPeople[k][1]), st8(c, town(k, at::kTownSoldiers), k ? 24 : 134);
    after(c, at::kDelivery);
    for (uint32_t k = 0; k < 4; ++k) CHECK(ld8(c, town(k, at::kTownPeople)) == kPeople[k][2] && ld8(c, town(k, at::kTownSoldiers)) == (k ? 24 : 127));

    const auto ship = [](uint32_t k, uint32_t what) { return at::kFleet + k * at::kFleetSize + what; };
    const auto pair = [&](uint16_t gold) {
        st16(c, ship(20, 0), 1), st16(c, ship(20, at::kFleetGold), uint16_t(gold * 2)), st16(c, ship(20, at::kFleetGuards), 30);
        st16(c, ship(30, 0), 7), st16(c, ship(30, at::kFleetRole), at::kEscort), st16(c, ship(30, at::kFleetGold), 77), st16(c, ship(30, at::kFleetGuards), uint16_t(-20));
        c.eax = 20, after(c, at::kNewShip);
        return std::pair<int, int>(ld16(c, ship(20, at::kFleetGold)), ld16(c, ship(30, at::kFleetGold)));
    };
    platform::Settings::Play play;
    choose(play);
    CHECK(pair(1000) == std::pair(2000, 77) && pair(20000) == std::pair(32767, 77));
    play.escort_gold = play.glad_crew = true, choose(play);
    CHECK(pair(1000) == std::pair(2000, 500) && pair(20000) == std::pair(32767, 10000));
    c.eax = 0xFFFFFFFF, after(c, at::kNewShip);

    CHECK(one_of(0x88, 0) == 8 && one_of(0x88, 1) == 0x80 && one_of(0x88, 2) == 8 && one_of(0x10, 5) == 0x10 && one_of(0, 3) == 0);
    c.esp = 0x8D0000, st32(c, c.esp + 4, 3), st16(c, at::kSought + 3 * at::kSoughtSize + at::kSoughtShip, 20), st16(c, ship(20, at::kFleetUpgrades), 0x0F);
    before(c, at::kRumour);
    CHECK(std::popcount(ld16(c, ship(20, at::kFleetUpgrades))) == 1);
    after(c, at::kRumour);
    CHECK(ld16(c, ship(20, at::kFleetUpgrades)) == 0x0F);

    st32(c, at::kDifficulty, 1), st16(c, at::kDiscontent, 0);
    before(c, at::kMood);
    CHECK(ld16(c, at::kDiscontent) == 3);
    after(c, at::kMood);
    CHECK(ld16(c, at::kDiscontent) == 0);
    comfort::Career s{.crew = 80, .gold = 300, .difficulty = 0};
    CHECK(comfort::mood(s) == 2);
    s.glad = true;
    CHECK(comfort::mood(s) == 4 && (s.discontent = 9, comfort::mood(s)) == 1);
    choose({});

    c.eax = 999, after(c, at::kDeedKept);
    CHECK(c.eax == 998);
    after(c, at::kDeedKept);
    CHECK(c.eax == 998);
}

void journal() {
    std::error_code ec;
    const std::filesystem::path folder = std::filesystem::temp_directory_path() / "qilin_journal_test", file = folder / "journal.txt";
    std::filesystem::remove_all(folder, ec), std::filesystem::create_directories(folder, ec);
    CHECK(journal_text("  'Ahoy'\nCura\xE7" "ao ") == "'Ahoy' Cura\xC3\xA7" "ao" && journal_text(" \n").empty());
    CHECK(before_the_answers("Go?\nNow\n Yes\n No\n") == "Go?\nNow");
    {
        Journal j;
        j.read(file);
        CHECK(j.note("Anne", "May 1660: a ship", false) && j.note("Anne", "May 1660: a tip", true) && j.note("Anne", "May 1660: a tip", true));
        CHECK(j.sea().size() == 1 && j.told().size() == 1 && j.note("Mary", "June 1660: hello", true) && j.sea().empty() && j.told().size() == 1);
    }
    Journal j;
    j.read(file), j.show("Anne");
    CHECK(j.told() == std::vector<std::string>{"May 1660: a tip"} && j.sea() == std::vector<std::string>{"May 1660: a ship"});
    for (int k = 0; k < 450; ++k) CHECK(j.note("Mary", std::to_string(k), true));
    CHECK(j.told().size() == 400 && j.told().back() == "449");
    j.show("Anne");
    CHECK(j.told().empty());
    std::filesystem::remove_all(folder, ec);
}

void cameras() {
    rt::Context c{};
    std::string why;
    c.mem = map_guest_ram(&why), c.mem_size = uint64_t(1) << 32;
    CHECK(c.mem != nullptr);
    if (!c.mem) return;
    vm().init(c.mem, kUserLo, kUserHi, true);
    CHECK(vm().reserve(0x860000, 0x90000, 4, false) && vm().commit(0x860000, 0x90000, 4));
    const uint32_t room = guest_alloc(0x10000), camera = room, plane = room + 0x400, target = room + 0x800, renderer = room + 0x1000, lens = room + 0x2000;
    c.esp = room + 0xF000;
    st32(c, at::kWidth, 800), st32(c, at::kHeight, 600);
    st32(c, at::kMainCamera, camera), st32(c, at::kPlaneCamera, plane), st32(c, at::kInterface, 0);
    st32(c, renderer + at::kRendererTarget, target), st32(c, target + at::kTargetWidth, 800), st32(c, target + at::kTargetHeight, 600);
    frustum(c, camera + at::kCameraFrustum, 0.8f, 0.6f);
    frustum(c, plane + at::kCameraFrustum, 0.5f, 0.375f);
    frustum(c, lens, 0.8f, 0.6f);
    GameView& g = game_view();
    const auto set_camera = [&](uint32_t f) {
        st32(c, c.esp + 4 + 16, f);
        c.ecx = renderer;
        g.before(c, at::kSetCamera);
    };
    set_camera(lens);
    CHECK(ldf(c, lens + 4) == 0.8f && g.camera().kind == DrawingCamera::Kind::Scene);
    g.after(c, at::kSetCamera);
    g.set_shape(2.0f);
    set_camera(lens);
    CHECK(near(ldf(c, lens + 4), 1.2f) && near(ldf(c, lens), -1.2f) && ldf(c, lens + 8) == 0.6f);
    g.after(c, at::kSetCamera);
    CHECK(ldf(c, lens + 4) == 0.8f && ldf(c, lens) == -0.8f);
    // The 2D's cameras see what they saw, a texture's too.
    set_camera(plane + at::kCameraFrustum);
    CHECK(g.camera().kind == DrawingCamera::Kind::Plane && ldf(c, plane + at::kCameraFrustum + 4) == 0.5f);
    g.after(c, at::kSetCamera);
    st32(c, target + at::kTargetWidth, 256);
    set_camera(lens);
    CHECK(g.camera().kind == DrawingCamera::Kind::Other && ldf(c, lens + 4) == 0.8f);
    g.after(c, at::kSetCamera);
    g.before(c, at::kReflection);
    set_camera(lens);
    CHECK(near(ldf(c, lens + 4), 1.2f));
    g.after(c, at::kSetCamera);
    // The sky's blue it leaves behind a room is the scene's own colour again.
    st32(c, at::kRenderer, renderer), st32(c, renderer + at::kRendererBackground, 0xFF5EA4E2);
    stf(c, at::kBackground, 0), stf(c, at::kBackground + 4, 0.5f), stf(c, at::kBackground + 8, 1);
    g.after(c, at::kReflection);
    CHECK(ld32(c, renderer + at::kRendererBackground) == 0xFF007FFF);
    // While the crew is asked about its plunder there is black behind everything, and no longer.
    const uint32_t frame = c.esp, top = c.esp - 0x1000, background = renderer + at::kRendererBackground;
    c.esp = top;
    st32(c, top + 0x24, at::kQuestionFrame), st32(c, top + 0x24 + at::kQuestionReturn, at::kDivisionQuestions[1]);
    g.after(c, at::kClock);
    CHECK(ld32(c, background) == 0xFF000000);
    st32(c, top + 0x24 + at::kQuestionReturn, 0x411BC9);
    g.after(c, at::kClock);
    CHECK(ld32(c, background) == 0xFF007FFF);
    c.esp = frame;
    // ... and a second drawing of the picture, for a cut from one view to another: as wide as the picture.
    for (const uint32_t function : {at::kDissolve, at::kGlow}) {
        CHECK(!g.copying());
        g.before(c, function);
        set_camera(lens);
        CHECK(g.copying() && g.camera().kind == DrawingCamera::Kind::Scene && near(ldf(c, lens + 4), 1.2f));
        g.after(c, at::kSetCamera), g.after(c, function);
    }
    set_camera(lens);
    CHECK(!g.copying() && g.camera().kind == DrawingCamera::Kind::Other && ldf(c, lens + 4) == 0.8f);
    g.after(c, at::kSetCamera);
    // A new shape: the cameras' planes are made anew with the next frame's clock.
    c.ecx = 7;
    g.after(c, at::kClock);
    CHECK(g_updates == 2 && near(g_planes, 1.2f) && c.ecx == 7 && ldf(c, camera + at::kCameraFrustum + 4) == 0.8f);

    // The pointer, in the middle and past the plane's side, and a click.
    const auto message = [&](uint32_t what, uint32_t x, uint32_t y, bool click) {
        c.eax = what;
        st32(c, c.esp + 4, x | y << 16);
        g.before(c, at::kWindowInput);
        const uint32_t seen = ld32(c, c.esp + 4);
        if (what == 0x200) st32(c, at::kPointerX, 640 * (seen & 0xFFFF) / 800), st32(c, at::kPointerY, 480 * (seen >> 16) / 600);
        if (click) st32(c, at::kClickX, 640 * (seen & 0xFFFF) / 800), st32(c, at::kClickY, 480 * (seen >> 16) / 600);
        g.after(c, at::kWindowInput);
        CHECK(ld32(c, c.esp + 4) == (x | y << 16));
        return seen;
    };
    st32(c, at::kClickX, 11), st32(c, at::kClickY, 12);
    (void)message(0x200, 400, 300, false);
    CHECK(ld32(c, at::kPointerX) == 320 && ld32(c, at::kPointerY) == 240 && ld32(c, at::kClickX) == 11 && ld32(c, at::kClickY) == 12);
    CHECK((message(0x200, 0, 300, false) & 0xFFFF) == 0x7FFF && int32_t(ld32(c, at::kPointerX)) < -150);
    (void)message(0x201, 600, 300, true);
    CHECK(near(float(ld32(c, at::kClickX)), 560, 1.1f) && ld32(c, at::kClickY) == 240);
    CHECK(message(0x100, 5, 5, false) == (5u | 5u << 16));
    // The right button, double clicks and a side button as the left one; the wheel, whose place is the screen's (the
    // window is at 100, 50 here), by as much as the last of them.
    const uint32_t seen = message(0x201, 600, 300, true);
    CHECK((seen & 0xFFFF) != 600);
    for (const uint32_t what : {0x203u, 0x204u, 0x206u, 0x207u, 0x209u, 0x20Bu, 0x20Du})
        CHECK(message(what, 600, 300, false) == seen);
    CHECK(message(0x20A, 700, 350, false) == seen + (100u | 50u << 16));
    CHECK(near(float(ld32(c, at::kClickX)), 560, 1.1f));

    // Between the world and the 2D, there and back.
    const uint32_t x = room + 0x3000, y = x + 4;
    const auto place = [&](uint32_t from, uint32_t shown, float to_x) {
        st32(c, c.esp, from), st32(c, c.esp + 8, x), st32(c, c.esp + 12, y);
        g.before(c, at::kPlaceOf);
        stf(c, x, to_x), stf(c, y, 0.25f), c.eax = shown;
        g.after(c, at::kPlaceOf);
        return ldf(c, x);
    };
    CHECK(near(place(0x43606F, 1, 0.9f), 1.1f) && ldf(c, y) == 0.25f && near(place(0x43606F, 1, 0.5f), 0.5f));
    CHECK(near(place(0x43606F, 0, 1.2f), 1.4f) && near(place(0x43606F, 0, -1.2f), -0.4f));  // (beside the picture)
    CHECK(place(at::kUnseenPlace, 1, 0.9f) == 0.9f);
    // A text at such a place, and a name at the rim, which goes to the picture's.
    const auto text = [&](uint32_t from, int32_t at_x, int32_t at_y) {
        st32(c, c.esp, from), st32(c, c.esp + 8, uint32_t(at_x)), st32(c, c.esp + 12, uint32_t(at_y));
        g.before(c, at::kText);
        return int32_t(ld32(c, c.esp + 8));
    };
    const Box troops{0.05f, 0.3f, 0.15f, 0.33f}, name{1.125f, 0.5f, 1.225f, 0.53f};
    g.layout().world();
    CHECK(text(0x401000, 64, 150) == 64 && near(g.layout().place(troops, Piece::Part)->x, 0));
    CHECK(!g.layout().place(name, Piece::Part) && text(at::kRimText, 608, 250) == 752 && g.layout().place(name, Piece::Part));
    CHECK(text(0x436100, 64, 150) == 64 && near(g.layout().place(troops, Piece::Part)->x, 1.0f / 6));
    st32(c, c.esp + 4, 740);
    g.before(c, at::kLayoutToWorld);
    CHECK(ld32(c, c.esp + 4) == 600);
    g.after(c, at::kLayoutToWorld);
    CHECK(ld32(c, c.esp + 4) == 740);

    // A frame's whole milliseconds, without loss.
    g.set_even_clock(true);
    uint32_t sum = 0;
    const std::array<uint32_t, 2> dt = std::bit_cast<std::array<uint32_t, 2>>(0.0005);
    for (int k = 0; k < 1000; ++k) {
        st32(c, at::kFrameSeconds, dt[0]), st32(c, at::kFrameSeconds + 4, dt[1]), st32(c, at::kFrameMilliseconds, 0);
        g.after(c, at::kClock);
        sum += ld32(c, at::kFrameMilliseconds);
    }
    CHECK(sum >= 499 && sum <= 500);
    g.set_shape(4.0f / 3.0f);
    set_camera(lens);
    CHECK(ldf(c, lens + 4) == 0.8f && g.widen() == 1);
    g.after(c, at::kSetCamera);
    // More of the sea: both ways, the 2D as it is, and over two frames after the last of its steps.
    st32(c, target + at::kTargetWidth, 800);
    g.set_open_view(1.25f);
    g.open_scene(), g.after(c, at::kClock);
    set_camera(lens);
    CHECK(near(ldf(c, lens + 4), 1) && near(ldf(c, lens + 8), 0.75f));
    g.after(c, at::kSetCamera);
    CHECK(ldf(c, lens + 4) == 0.8f);
    set_camera(plane + at::kCameraFrustum);
    CHECK(ldf(c, plane + at::kCameraFrustum + 4) == 0.5f);
    g.after(c, at::kSetCamera);
    g.after(c, at::kClock), g.after(c, at::kClock);
    CHECK(g.view() == 1);
    g.set_open_view(1);
    repairs(c);
    spelling(c);
    original_faults(c);
}

void motion() {
    using namespace scene_motion;
    std::array<float, 16> view{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, projection{};
    const float n = 1, f = 1000;
    projection[0] = 1.25f, projection[5] = 1.6667f, projection[10] = f / (f - n), projection[11] = 1, projection[14] = -n * f / (f - n);
    const Mat clip = clip_matrix(view, projection), now = screen_matrix(clip, 800, 600);
    const Camera still = find_camera(now, now, clip, 800, 600);
    double x = 0, y = 0;
    CHECK(still.found && !still.cut && carry(still.reproject, 123, 456, 0.7, &x, &y) && std::fabs(x - 123) < 1e-6 && std::fabs(y - 456) < 1e-6);
    CHECK(near(still.near_plane, n, 0.01f) && near(still.far_plane, f, 5) && near(still.fov_y, 2 * std::atan(1 / 1.6667f)));
    view[12] = 0.1f;  // the camera went to the left: what it saw stood further left before
    const Mat moved = screen_matrix(clip_matrix(view, projection), 800, 600);
    const Camera cam = find_camera(now, moved, clip, 800, 600);
    CHECK(cam.found && carry(cam.reproject, 400, 300, 0.9, &x, &y) && x < 400 && std::fabs(y - 300) < 1e-6);
}

void pixels() {
    const std::array<uint8_t, 8> bgra{1, 2, 3, 4, 5, 6, 7, 8};
    auto out = decode_texture(21, 2, 1, std::as_bytes(std::span(bgra)));
    CHECK(out && (*out)[0] == 0x04010203u && (*out)[1] == 0x08050607u);
    const std::array<uint8_t, 2> red{0x00, 0xF8};
    out = decode_texture(23, 1, 1, std::as_bytes(std::span(red)));
    CHECK(out && (*out)[0] == 0xFF0000FFu);
    // DXT1: red and black, the second row's texels the second colour; DXT5: alpha from 255 to 0.
    const std::array<uint8_t, 8> block{0x00, 0xF8, 0x00, 0x00, 0x00, 0x55, 0x00, 0x00};
    out = decode_texture(dxt('1'), 4, 4, std::as_bytes(std::span(block)));
    CHECK(out && (*out)[0] == 0xFF0000FFu && (*out)[4] == 0xFF000000u && (*out)[8] == 0xFF0000FFu);
    std::array<uint8_t, 16> with_alpha{255, 0, 0x08};
    std::memcpy(with_alpha.data() + 8, block.data(), 8);
    out = decode_texture(dxt('5'), 2, 2, std::as_bytes(std::span(with_alpha)));
    CHECK(out && out->size() == 4 && (*out)[0] == 0xFF0000FFu && (*out)[1] == 0x000000FFu);
    CHECK(!decode_texture(21, 64, 64, std::as_bytes(std::span(bgra))) && !decode_texture(77, 1, 1, std::as_bytes(std::span(bgra))));
}

// What reaches the renderer behind the picture's.
struct Recorder final : d3d9::Renderer {
    struct Made final : d3d9::Image {
        d3d9::ImageDesc d;
        const d3d9::ImageDesc& description() const noexcept override { return d; }
    };
    d3d9::DrawCall last;
    d3d9::ImageDesc made;
    std::vector<d3d9::Rect> cleared;
    std::array<d3d9::Rect, 2> copied{};
    int draws = 0, copies = 0;
    bool full = false;
    bool supports_image(const d3d9::ImageDesc&) const override { return true; }
    std::shared_ptr<d3d9::Image> create_image(const d3d9::ImageDesc& d) override {
        if (full) return nullptr;
        auto image = std::make_shared<Made>();
        image->d = made = d;
        return image;
    }
    uint32_t write_image(const d3d9::ImageView&, const d3d9::ImageRegion&, std::span<const std::byte>, uint32_t, uint32_t) override { return 0; }
    uint32_t read_image(const d3d9::ImageView&, std::span<std::byte>) override { return 0; }
    uint32_t copy_image(const d3d9::ImageView&, const d3d9::Rect& a, const d3d9::ImageView&, const d3d9::Rect& b, d3d9::CopyFilter) override {
        return copied = {a, b}, ++copies, 0;
    }
    uint32_t clear(const d3d9::Targets&, std::span<const d3d9::Rect> r, uint32_t, uint32_t, float, uint32_t) override { return cleared.assign(r.begin(), r.end()), 0; }
    uint32_t draw(const d3d9::DrawCall& c) override {
        if (on_draw) on_draw(c);
        return last = c, ++draws, 0;
    }
    std::function<void(const d3d9::DrawCall&)> on_draw;
    void forget_buffer(uint64_t) noexcept override {}
    std::vector<std::byte> save_pipelines() const override { return std::vector<std::byte>(3); }
    void prepare_pipelines(std::span<const std::byte> saved, const std::function<d3d9::ProgramRef(uint64_t)>&) override { prepared = saved.size(); }
    size_t prepared = 0;
    void flush() override {}
};

void renderer() {
    Recorder inner;
    d3d9::PictureRenderer r(inner);
    r.set_picture(800, 600);
    // What a session's pipelines are kept by goes through.
    r.prepare_pipelines(r.save_pipelines(), {});
    CHECK(inner.prepared == 3);
    const auto color = r.create_image({.width = 800, .height = 600, .format = 22, .render_target = true});
    const auto depth = r.create_image({.width = 800, .height = 600, .format = 75, .depth_stencil = true});
    const auto texture = r.create_image({.width = 8, .height = 8, .levels = 4, .format = 21});
    const std::vector<std::byte> texels(256);
    CHECK(r.write_image({texture}, {.width = 8, .height = 8}, texels, 32, 256) == 0 && d3d9::PictureRenderer::writes(texture) == 1);
    auto pixel = std::make_shared<d3d9::Program>();
    pixel->sampler_mask = 1;
    d3d9::DrawCall c;
    c.targets.color[0] = {color}, c.targets.depth = {depth};
    c.viewport = {.width = 800, .height = 600};
    c.pixel_program = pixel;
    c.textures[0] = texture;
    c.samplers[0].minify = 2, c.samplers[0].mip = 2;
    c.vertex_count = 3;
    // Nothing asked for: as it came.
    CHECK(r.draws_picture(c) && r.draw(c) == 0 && !inner.last.placement && !inner.last.scissor && inner.last.viewport == c.viewport);
    CHECK(inner.last.samplers[0] == c.samplers[0] && inner.last.textures[0] == d3d9::PictureRenderer::inner(texture));
    r.set_anisotropy(8);
    r.plan({.refine = true});
    CHECK(r.draw(c) == 0 && inner.last.samplers[0].minify == 3 && inner.last.samplers[0].max_anisotropy == 8);
    CHECK(r.draw(c) == 0 && inner.last.samplers[0].minify == 2);  // (a plan is one draw's)
    {  // What lies beside a narrower view is drawn within what the card cuts off at, and seen where it was asked for.
        auto vertex = std::make_shared<d3d9::Program>();
        vertex->constant_bytes = 32, vertex->layout = {{uint8_t(d3d9::detail::Slot::viewport), 0, 1, 16}};
        const std::array<float, 8> constants{1, 2, 3, 4, 0.5f, 6, 7, 8};
        d3d9::DrawCall beside = c;
        beside.vertex_program = vertex, beside.vertex_constants = std::as_bytes(std::span(constants));
        float slid[8] = {};
        inner.on_draw = [&](const d3d9::DrawCall& d) { std::memcpy(slid, d.vertex_constants.data(), sizeof slid); };
        r.plan({.view = {0.25f, 0, 0.5f, 1}, .spills = true, .slide = -0.75f});
        CHECK(r.draw(beside) == 0 && slid[4] == -1 && slid[3] == 4 && slid[5] == 6 && constants[4] == 0.5f);
        CHECK(near(inner.last.placement->x, 200 - 0.25f + 0.75f * 400) && inner.last.placement->width == 400);
        CHECK(inner.last.scissor == d3d9::Rect{0, 0, 800, 600});
        r.plan({.view = {0.25f, 0, 0.5f, 1}, .spills = true});
        CHECK(r.draw(beside) == 0 && slid[4] == 0.5f && near(inner.last.placement->x, 199.75f));
        inner.on_draw = {};
    }
    r.plan({.skip = true});
    const int draws = inner.draws;
    CHECK(r.draw(c) == 0 && inner.draws == draws);

    // Twice as wide, three times as high.
    inner.copies = 0;
    CHECK(r.set_scale(2, 3) && inner.copies == 1 && inner.made.width == 1600 && inner.made.height == 1800);
    CHECK(color->description().width == 800);
    // (Half a pixel of the guest's is added by the vertex program: a page has to begin at the picture's own corner.)
    CHECK(r.draw(c) == 0 && inner.last.placement == d3d9::Placement{-1, -1.5f, 1600, 1800} && inner.last.scissor == d3d9::Rect{0, 0, 1600, 1800});
    c.scissor = d3d9::Rect{10, 20, 110, 120};
    CHECK(r.draw(c) == 0 && inner.last.scissor == d3d9::Rect{20, 60, 220, 360});
    c.scissor.reset();
    r.plan({.view = {0.25f, 0, 0.5f, 1}, .spills = true});
    CHECK(r.draw(c) == 0 && inner.last.placement == d3d9::Placement{399.5f, -1.5f, 800, 1800} && inner.last.scissor == d3d9::Rect{0, 0, 1600, 1800});
    r.plan({.exact = true});  // (places in the guest's own pixels have taken it off already)
    CHECK(r.draw(c) == 0 && inner.last.placement == d3d9::Placement{0, 0, 1600, 1800});
    // What fills the picture shows its own first and last column at the picture's sides, not what lies beside them.
    r.plan({.fills_x = true});
    CHECK(r.draw(c) == 0 && near(inner.last.placement->x + 0.5f * inner.last.placement->width / 800, 0.5f - 1.0f / 64, 1e-3f) &&
          near(inner.last.placement->width * 799 / 800, 1599, 1e-3f) && inner.last.placement->height == 1800);
    // A part's sides are whole pixels, as what is black beside it.
    r.plan({.view = {0.2204f, 0, 0.5592f, 1}});
    CHECK(r.draw(c) == 0 && inner.last.scissor == d3d9::Rect{353, 0, 1247, 1800} && inner.last.placement->width == 894);
    r.black_sides(color, {0.2204f, 0, 0.5592f, 1});
    CHECK(inner.cleared[0] == d3d9::Rect{0, 0, 353, 1800} && inner.cleared[1] == d3d9::Rect{1247, 0, 1600, 1800});
    const d3d9::Rect whole{0, 0, 800, 600}, part{0, 0, 400, 300};
    CHECK(r.clear(c.targets, std::array{whole, part}, 7, 0, 1, 0) == 0 && inner.cleared[0] == d3d9::Rect{0, 0, 1600, 1800} && inner.cleared[1] == d3d9::Rect{0, 0, 800, 900});
    const auto other = r.create_image({.width = 256, .height = 256, .format = 22, .render_target = true});
    CHECK(inner.made.width == 512 && inner.made.height == 768 && other->description().width == 256);  // (as fine as the picture)
    CHECK(r.copy_image({color}, whole, {other}, {0, 0, 256, 256}, d3d9::CopyFilter::linear) == 0 && inner.copied[0] == d3d9::Rect{0, 0, 1600, 1800} && inner.copied[1] == d3d9::Rect{0, 0, 512, 768});
    // A film copied over the whole picture, at its own shape and its bars cut off; any other copy as it is.
    const auto film = r.create_image({.width = 640, .height = 480, .format = 22});
    std::vector<std::byte> lines(640 * 480 * 4, std::byte{200});
    std::fill_n(lines.begin(), 640 * 40 * 4, std::byte{});
    std::fill_n(lines.end() - 640 * 40 * 4, 640 * 40 * 4, std::byte{});
    for (int k = 0; k < 2; ++k) CHECK(r.write_image({film}, {.width = 640, .height = 480}, lines, 2560, 2560 * 480) == 0);
    CHECK(barred(*film) && d3d9::PictureRenderer::dark(*film, 0, 0.08f) && !d3d9::PictureRenderer::dark(*film, 0, 0.1f));
    r.set_films([](const d3d9::Image&) { return d3d9::PictureView{0.25f, -0.1f, 0.5f, 1.2f}; });
    const d3d9::Rect all{0, 0, 640, 480};
    CHECK(r.copy_image({film}, all, {color}, whole, d3d9::CopyFilter::linear) == 0);
    CHECK(inner.copied[0] == d3d9::Rect{0, 40, 640, 440} && inner.copied[1] == d3d9::Rect{400, 0, 1200, 1800});
    CHECK(r.copy_image({film}, all, {color}, {0, 0, 400, 300}, d3d9::CopyFilter::linear) == 0 && inner.copied[1] == d3d9::Rect{0, 0, 800, 900});
    r.set_films(nullptr);
    // The picture drawn a second time into a texture, its 2D where it is in the picture: a small one, and one
    // made for that; both are scaled as the picture is and stay out of FSR 3's scene.
    d3d9::DrawCall again = c;
    again.targets = {}, again.viewport = {.width = 256, .height = 256};
    again.targets.color[0] = {other};
    CHECK(r.draw(again) == 0 && inner.last.placement == d3d9::Placement{-1, -1.5f, 512, 768});
    r.plan({.view = {0.25f, 0, 0.5f, 1}, .spills = true});
    CHECK(r.draw(again) == 0 && inner.last.placement == d3d9::Placement{127.5f, -1.5f, 256, 768} && inner.last.scissor == d3d9::Rect{0, 0, 512, 768});
    bool copying = true;
    r.set_copies([&] { return copying; });
    const auto second = r.create_image({.width = 1024, .height = 1024, .format = 22, .render_target = true});
    CHECK(inner.made.width == 2048 && inner.made.height == 3072 && second->description().width == 1024);
    again.targets.color[0] = {second}, again.viewport = {.width = 1024, .height = 1024};
    r.plan({.view = {0.25f, 0, 0.5f, 1}, .spills = true});
    CHECK(!r.draws_picture(again) && r.draw(again) == 0 && inner.last.placement == d3d9::Placement{511.5f, -1.5f, 1024, 3072} && inner.last.scissor == d3d9::Rect{0, 0, 2048, 3072});
    CHECK(r.clear(again.targets, std::array{d3d9::Rect{0, 0, 1024, 1024}, d3d9::Rect{0, 0, 800, 600}}, 1, 0, 1, 0) == 0);
    CHECK(inner.cleared[0] == d3d9::Rect{0, 0, 2048, 3072} && inner.cleared[1] == d3d9::Rect{0, 0, 1600, 1800});
    r.set_scene(d3d9::SceneTarget{400, 300, 0.25f, -0.5f, -1});
    CHECK(r.draw(again) == 0 && inner.last.placement == d3d9::Placement{-1, -1.5f, 2048, 3072});
    r.set_scene(std::nullopt);
    copying = false;
    // FSR 3's scene, small, into the corner; then whole again.
    r.set_scene(d3d9::SceneTarget{400, 300, 0.25f, -0.5f, -1});
    r.plan({.refine = true});
    CHECK(r.draw(c) == 0 && inner.last.placement == d3d9::Placement{0, -0.75f, 400, 300} && inner.last.samplers[0].lod_bias == -1);
    r.set_scene(std::nullopt);
    CHECK(r.draw(c) == 0 && inner.last.placement == d3d9::Placement{-1, -1.5f, 1600, 1800} && inner.last.samplers[0].lod_bias == 0);
    // No memory for more: as it was.
    inner.full = true;
    CHECK(!r.set_scale(4, 4) && r.scale_x() == 2 && r.scale_y() == 3);
    inner.full = false;
    {  // The picture read back to stand still behind a question: its texture shows what was drawn, another one what is written.
        float shape = 2;
        r.set_frozen([&](const d3d9::ImageView& image) { return image.image == second ? shape : 0.0f; });
        std::vector<std::byte> pixels(1024 * 1024 * 4, std::byte{70});
        CHECK(r.read_image({second}, pixels) == 0);
        const d3d9::ImageRegion all_of{.width = 1024, .height = 1024};
        const auto still = r.create_image({.width = 1024, .height = 1024, .format = 21}), next = r.create_image({.width = 1024, .height = 1024, .format = 21});
        auto others = pixels;
        others[0] = std::byte{1};
        CHECK(r.write_image({next}, all_of, others, 4096, 4096 * 1024) == 0 && d3d9::PictureRenderer::frozen(next) == 0);
        for (size_t k = 3; k < pixels.size(); k += 4) pixels[k] = std::byte{255};  // (the game sets the alpha)
        CHECK(r.write_image({still}, all_of, pixels, 4096, 4096 * 1024) == 0 && d3d9::PictureRenderer::frozen(still) == 2);
        c.textures[0] = still;
        CHECK(r.draw(c) == 0 && inner.last.textures[0]->description().width == 2048 && inner.last.textures[0]->description().format == 22);
        CHECK(r.write_image({still}, all_of, others, 4096, 4096 * 1024) == 0 && d3d9::PictureRenderer::frozen(still) == 0);
        CHECK(r.draw(c) == 0 && inner.last.textures[0] == d3d9::PictureRenderer::inner(still));
        c.textures[0] = texture;
        r.set_frozen(nullptr);
    }
    // Ten bits a color for what has no alpha; the guest reads what it asked for.
    const auto with_alpha = r.create_image({.width = 256, .height = 256, .format = 21, .render_target = true});
    CHECK(r.set_fine_colors(true) && d3d9::PictureRenderer::inner(color)->description().format == d3d9::fine_color_format && color->description().format == 22);
    CHECK(d3d9::PictureRenderer::inner(with_alpha)->description().format == 21 && d3d9::PictureRenderer::inner(depth)->description().format == 75);
    CHECK(r.set_scale(1, 1) && r.draw(c) == 0 && !inner.last.placement);
    inner.copies = 0;
    std::vector<std::byte> read(800 * 600 * 4);
    CHECK(r.read_image({color}, read) == 0 && inner.copies == 1 && inner.made.format == 22);
    CHECK(r.set_fine_colors(false) && d3d9::PictureRenderer::inner(color)->description().format == 22);
    // A texture in another's place, asked for until it is settled, and its own again.
    const auto fine = inner.create_image({.width = 64, .height = 64, .format = 21});
    int asked = 0;
    r.set_textures([&](d3d9::Renderer&, const d3d9::TextureFacts& facts, const d3d9::ImageView&) {
        CHECK(facts.hash && facts.description.width == 8);
        return ++asked == 1 ? d3d9::TextureChange{nullptr, false} : d3d9::TextureChange{fine, true};
    });
    CHECK(r.draw(c) == 0 && inner.last.textures[0] != fine && r.draw(c) == 0 && inner.last.textures[0] == fine && r.draw(c) == 0 && asked == 2);
    r.set_textures(nullptr);
    CHECK(r.draw(c) == 0 && inner.last.textures[0] == d3d9::PictureRenderer::inner(texture));
}

// The sizes made for a texture that has none.
void levels() {
    // Red, its left half cut out: the smaller sizes are red, with as much of them cut out, down to one pixel.
    std::vector<uint32_t> own(32 * 32);
    for (size_t k = 0; k < own.size(); ++k) own[k] = k % 32 < 16 ? 0x00000000u : 0xFFFF0000u;
    const auto plain = smaller_levels(21, 32, 32, std::as_bytes(std::span(own)));
    CHECK(plain && plain->size() == 5 && plain->front().size() == 16 * 16 * 4 && plain->back().size() == 4);
    if (!plain) return;
    uint32_t pixel = 0;
    std::memcpy(&pixel, plain->front().data() + 15 * 4, 4);
    CHECK(pixel == 0xFFFF0000u);
    std::memcpy(&pixel, plain->front().data(), 4);
    CHECK(pixel == 0);
    // DXT1 blocks of one colour stay that colour; DXT5's alpha as well.
    std::vector<uint32_t> blocks(8 * 8 * 2);
    for (size_t k = 0; k < blocks.size(); k += 2) blocks[k] = 0xF800F800u;
    const auto packed = smaller_levels(dxt('1'), 32, 32, std::as_bytes(std::span(blocks)));
    CHECK(packed && packed->size() == 5 && packed->front().size() == 4 * 4 * 8);
    if (packed)
        for (const auto& level : *packed) CHECK(decode_block(1, level.data())[5] == 0xFF0000FFu);
    std::vector<uint32_t> soft(8 * 8 * 4);
    for (size_t k = 0; k < soft.size(); k += 4) soft[k] = 0x00008080u, soft[k + 2] = 0xF800F800u;
    const auto faded = smaller_levels(dxt('5'), 32, 32, std::as_bytes(std::span(soft)));
    CHECK(faded && decode_block(5, faded->front().data())[5] == 0x800000FFu);
    CHECK(!smaller_levels(23, 32, 32, std::as_bytes(std::span(own))));
}

// A texture pack's files: DDS beside PNG, whatever their sides, with their smaller sizes.
void packs() {
    const auto folder = std::filesystem::temp_directory_path() / "qilin_pack_test";
    std::filesystem::create_directories(folder);
    const auto write = [&](const char* name, std::array<uint32_t, 8> format, std::vector<uint32_t> data, uint32_t w, uint32_t h) {
        std::vector<uint32_t> file(32);
        file[0] = 0x20534444, file[1] = 124, file[3] = h, file[4] = w;
        std::ranges::copy(format, file.begin() + 19);
        file.insert(file.end(), data.begin(), data.end());
        std::ofstream(folder / name, std::ios::binary).write(reinterpret_cast<const char*>(file.data()), std::streamsize(file.size() * 4));
    };
    // Red in DXT1, 4 x 4; the blue and red of 32 bits, 3 x 1, in both orders; one cut short.
    write("8x8_0000000000000001.dds", {32, 4, dxt('1')}, {0xF800F800u, 0}, 4, 4);
    write("8x8_0000000000000002.dds", {32, 0x41, 0, 32, 0xFF0000, 0xFF00, 0xFF, 0xFF000000u}, {0xFF0000FFu, 0xFF0000FFu, 0x80FF0000u}, 3, 1);
    write("8x8_0000000000000003.DDS", {32, 0x41, 0, 32, 0xFF, 0xFF00, 0xFF0000, 0xFF000000u}, {0xFF0000FFu, 0xFF0000FFu, 0x80FF0000u}, 3, 1);
    write("8x8_0000000000000004.dds", {32, 4, dxt('5')}, {0, 0}, 4, 4);
    {
        TexturePacks made;
        made.configure(folder, {});
        CHECK(made.update() && made.active());
        const auto get = [&](uint64_t hash) {
            const auto name = pack_name(8, 8, hash);
            (void)made.replacement(name, true);
            made.wait_idle();
            (void)made.update();
            return made.replacement(name, true);
        };
        const PackImage* image = get(1);
        CHECK(image && image->width == 4 && image->levels == 3 && image->pixels.size() == 21 && image->pixels.front() == 0xFF0000FFu && image->pixels.back() == 0xFF0000FFu);
        image = get(2);
        CHECK(image && image->width == 3 && image->height == 1 && image->levels == 2 && image->pixels.size() == 4 && image->pixels[0] == 0xFFFF0000u && image->pixels[2] == 0x800000FFu);
        image = get(3);
        CHECK(image && image->pixels[0] == 0xFF0000FFu && image->pixels[2] == 0x80FF0000u);
        CHECK(!get(4));
    }
    // What lies unseen under a cut-out doesn't colour its edge.
    std::vector<uint32_t> edge{0xFF0000FFu, 0x0000FF00u, 0xFF0000FFu, 0x0000FF00u};
    CHECK(mip_chain(edge, 2, 2, 2) && edge.back() == 0x800000FFu);
    std::error_code gone;
    std::filesystem::remove_all(folder, gone);
}

}  // namespace

int main() {
    packs();
    levels();
    fights();
    journal();
    layout();
    map_page();
    shapes();
    motion();
    pixels();
    renderer();
    cameras();
    if (g_failed) return std::printf("%d failed\n", g_failed), 1;
    std::printf("all passed\n");
    return 0;
}
