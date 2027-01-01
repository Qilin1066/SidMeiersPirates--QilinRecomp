#include "wide_map.hpp"

#include <algorithm>
#include <array>
#include <cmath>

#include "aspect.hpp"
#include "game_addresses.hpp"
#include "host.hpp"

namespace qilin::host::wide_map {
namespace {

namespace at = game::at;

constexpr int32_t kAcross = 1024, kDown = 646;      // the drawing's units, and the pixels of it the game shows
constexpr int32_t kWidth = 640, kHeight = 440;      // on so much of the 2D
constexpr int32_t kWest = 100;                      // the game scrolls no further west: nothing is drawn there
constexpr int32_t kOver = 10;                       // of the 2D, which the sides' pictures lie over the middle's rim
constexpr uint32_t kUntouched = 0xFFFFFFFFu;        // as colour: as it is

// The texture the game keeps its part of the drawing in, and what it was filled for: one more for each side.
struct Part {
    uint32_t texture = 0;
    std::array<uint32_t, 3> drawn{kUntouched, kUntouched, kUntouched};
};
std::array<Part, 2> g_sides;
bool g_inside = false;      // the game's own function is called from here
bool g_new_zones = false;   // the map is drawn and the zones of its buttons aren't moved yet

int32_t up(float v) { return int32_t(std::ceil(v - 0.01f)); }
int32_t side_units() { return up(game_view().layout().map_side() * float(kWidth)); }
int32_t button_units() { return up(game_view().layout().map_buttons() * float(kWidth)); }

uint32_t own(rt::Context& c, uint32_t function, std::initializer_list<uint32_t> args) {
    g_inside = true;
    const uint32_t value = call_guest(c, function, args);
    g_inside = false;
    return value;
}

// While it is there the game works with a side's texture.
class Turn {
public:
    Turn(rt::Context& c, Part& part) : c_(c), part_(part) { swap(); }
    ~Turn() { swap(); }
    Turn(const Turn&) = delete;
    Turn& operator=(const Turn&) = delete;

private:
    void swap() {
        const auto one = [&](uint32_t address, uint32_t& mine) {
            const uint32_t game = ld32(c_, address);
            st32(c_, address, mine);
            mine = game;
        };
        one(at::kMapTexture, part_.texture);
        for (uint32_t k = 0; k < 3; ++k) one(at::kMapDrawn + 4 * k, part_.drawn[k]);
    }
    rt::Context& c_;
    Part& part_;
};

void quad(rt::Context& c, uint32_t texture, const std::array<int32_t, 4>& from, const std::array<int32_t, 4>& to) {
    own(c, at::kPictureAt, {texture, uint32_t(from[0]), uint32_t(from[1]), uint32_t(from[2]), uint32_t(from[3]), uint32_t(to[0]), uint32_t(to[1]),
                            uint32_t(to[2]), uint32_t(to[3]), kUntouched, 0});
}

bool picture(rt::Context& c) {
    const int32_t units = side_units();
    const auto zoom = int32_t(arg(c, 0)), down = int32_t(arg(c, 2));
    if (!units || ld32(c, c.esp) != at::kMapPictureFrom || (zoom != 2 && zoom != 4 && zoom != 6)) return false;
    const uint32_t frame = c.esp + at::kMapFrame;
    const int32_t wide = (units + 4) / 5 * 5, more = (wide * 8 + 5 * zoom - 1) / (5 * zoom);  // (8 pixels are 5 units)
    const int32_t last = kAcross - kAcross / zoom - more, first = std::min(kWest + more, last);
    const int32_t across = std::clamp(int32_t(arg(c, 1)), first, last);
    st32(c, frame + at::kMapFrameX, uint32_t(across));
    own(c, at::kMapPicture, {uint32_t(zoom), uint32_t(across), uint32_t(down), arg(c, 3), arg(c, 4), arg(c, 5), arg(c, 6), arg(c, 7)});
    for (const bool right : {false, true}) {
        const Turn turn(c, g_sides[right]);
        // (Filled by the game for a place of its own; what it draws of it itself is of no size.)
        own(c, at::kMapPicture, {uint32_t(zoom), uint32_t(right ? across + more : across - more), uint32_t(down), 0, 0, 0, 0, kUntouched});
        const int32_t size = (wide + kOver) * 8 / 5;
        const int32_t from = right ? kAcross - more * zoom - kOver * 8 / 5 : more * zoom - wide * 8 / 5;
        quad(c, ld32(c, at::kMapTexture), {from, 0, size, kDown}, {right ? kWidth - kOver : -wide, 0, wide + kOver, kHeight});
    }
    if (ld8(c, frame + at::kMapFrameButtons)) game_view().scrolling_page();
    g_new_zones = true;
    ret(c, c.eax, 0);
    return true;
}

void release(rt::Context& c) {
    for (Part& side : g_sides) {
        if (!side.texture) continue;
        const Turn turn(c, side);
        own(c, at::kMapRelease, {});
        for (uint32_t k = 0; k < 3; ++k) st32(c, at::kMapDrawn + 4 * k, kUntouched);
    }
}

// A sprite of one picture: its node's first child has the texture, in a list of properties. 0: it isn't built so.
uint32_t texture_of(const rt::Context& c, uint32_t sprite) {
    const uint32_t node = ld32(c, sprite + at::kSpriteNode), children = node ? ld32(c, node + at::kNodeChildren) : 0;
    const uint32_t shape = children ? ld32(c, children) : 0;
    for (uint32_t item = shape ? ld32(c, shape + at::kShapeProperties) : 0; item; item = ld32(c, item)) {
        const uint32_t property = ld32(c, item + 8);
        if (!property || ld32(c, property) != at::kTexturing) continue;
        const uint32_t maps = ld32(c, property + at::kTexturingMaps), first = maps ? ld32(c, maps) : 0;
        return first ? ld32(c, first + 4) : 0;
    }
    return 0;
}

// A strip of the torn lower edge's picture between two of its columns (of 1024), `left` in the 2D's units; turned round, or not.
void strip(rt::Context& c, uint32_t texture, int32_t first, int32_t last, int32_t height, int32_t left, bool turned) {
    const int32_t across = (last - first) * 5 / 8, down = height * 5 / 8;
    constexpr int32_t kBottom = 480;
    quad(c, texture, {turned ? last : first, 0, turned ? first - last : last - first, height}, {left, kBottom - down, across, down});
}

// The torn lower edge reaches from side to side of the plane, and gets darker there. In its place goes its middle with its
// flat part beside it, turned round again and again, so that nothing shows where they meet.
void edge(rt::Context& c) {
    const uint32_t from = ld32(c, c.esp);
    const int32_t units = side_units();
    if (!units || (from != at::kMapEdgeFrom && from != at::kMapPlainEdgeFrom)) return;
    const uint32_t texture = texture_of(c, arg(c, 0));
    if (!texture) return;
    const uint32_t eax = c.eax, ecx = c.ecx, edx = c.edx, to = c.ret_to;
    constexpr int32_t kFirst = 64;  // columns: from here on it is no darker
    if (from == at::kMapEdgeFrom) {
        constexpr int32_t kTurn = 528, kEnd = 1024, kTall = 512, kStep = (kTurn - kFirst) * 5 / 8;
        int32_t left = units + kFirst * 5 / 8;
        strip(c, texture, kFirst, kEnd, kTall, left, false);  // with the corner, at the picture's right
        for (bool turned = true; left > -units; turned = !turned) strip(c, texture, kFirst, kTurn, kTall, left -= kStep, turned);
    } else {
        constexpr int32_t kTurn = 896, kTall = 256, kStep = (kTurn - kFirst) * 5 / 8, kLeft = (kWidth - kStep) / 2;
        for (const int32_t k : {-1, 0, 1}) strip(c, texture, kFirst, kTurn, kTall, kLeft + k * kStep, k != 0);
    }
    c.eax = eax, c.ecx = ecx, c.edx = edx, c.ret_to = to;
    constexpr uint32_t kFarAway = 10000;  // (the game draws nothing that is beside what its camera sees)
    st32(c, c.esp + 8, arg(c, 1) + kFarAway);
}

// The loop has just written its buttons' zones, and asks where its towns are.
void place(rt::Context& c) {
    if (!g_new_zones || ld32(c, c.esp) != at::kMapPlaceOfTown) return;
    g_new_zones = false;
    const int32_t units = button_units();
    const uint32_t count = ld16(c, at::kZones);
    if (!units || count != 10) return;  // (none: the page is another one's, without buttons)
    for (uint32_t k = 0; k < count; ++k)
        for (const uint32_t side : {at::kZoneLeft, at::kZoneRight}) st16(c, side + 2 * k, uint16_t(ld16(c, side + 2 * k) + units));
}

bool under_buttons(rt::Context& c) {
    const int32_t units = button_units();
    if (!units) return false;
    // (Its flat lower edge is the same everywhere.)
    const uint32_t x = c.edi;
    c.edi = x - uint32_t(units);
    const uint32_t value = own(c, at::kMapUnderButtons, {});
    c.edi = x;
    ret(c, value, 0);
    return true;
}

}  // namespace

void before(rt::Context& c, uint32_t function) {
    if (g_inside) return;
    switch (function) {
    case at::kMapRelease: release(c); return;
    case at::kSpriteAt: edge(c); return;
    case at::kMapPlace: place(c); return;
    case at::kZoneAt: {
        if (const auto exact = game_view().pointer_on_map(int32_t(c.esi), int32_t(c.edx))) c.esi = uint32_t(exact->first), c.edx = uint32_t(exact->second);
        return;
    }
    default: return;
    }
}

bool instead(rt::Context& c, uint32_t function) {
    if (g_inside) return false;
    if (function == at::kMapPicture) return picture(c);
    return function == at::kMapUnderButtons && under_buttons(c);
}

}  // namespace qilin::host::wide_map
