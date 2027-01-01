// The game's 2D on a picture of another shape (docs/graphics.md, "The HUD").
//
// The game lays all its 2D out on a 4:3 plane of 640x480 and draws it with
// cameras that see exactly that plane. On a wider picture each piece keeps its
// shape: the plane stands in the middle, `widen` times as wide as it is
// drawn, and with Hud::Edges a group of pieces near a side goes to the
// picture's own side. On a narrower one (`widen` under 1) the same goes for
// up and down. Places are fractions of the game's plane (0 to 1, x to
// the right, y down; outside it for what lies past its sides), and a View says
// where in the picture, in fractions of that, the whole plane goes.
//
// The groups are of the last frame's pieces: a piece goes with everything it
// touches, so a panel, its frame and its text move as one; a panel in a corner
// stays apart from what only reaches it. A piece the last frame didn't have
// goes with what it touches of that frame or of this one's other new pieces.
// A text at a place of the world is of no group.
// Nothing here knows the game or Direct3D.
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace qilin::host {

struct Box {
    float left = 0, top = 0, right = 0, bottom = 0;
    bool operator==(const Box&) const = default;
    float width() const { return right - left; }
    float height() const { return bottom - top; }
    bool holds(float x, float y) const { return x >= left && x <= right && y >= top && y <= bottom; }
};

struct View {
    float x = 0, y = 0, width = 1, height = 1;
    bool operator==(const View&) const = default;
};

struct HudOptions {
    enum class Side { Edges, Middle, Stretched } side = Side::Edges;
    float widen = 1;  // the picture's shape over 4:3
    bool custom = false;
    float inset_x = 0, inset_y = 0;  // custom: the corners' distance from the picture's edges, fractions of it
    float size = 1;                  // of what stands at a side, as the game draws it
    // At the sides and not custom: what has to stay free there (a phone's camera, its rounded corners), fractions of it.
    Box clear{};
    bool operator==(const HudOptions&) const = default;
    bool stretched() const { return side == Side::Stretched || widen == 1; }
    bool plain() const { return stretched() && !custom && size == 1; }
};

// What is drawn: a part of the 2D, something that covers the picture in one colour, or a film (or a page) with a shape to
// keep; of that, one with black bars above and below as the game's films have them.
enum class Piece { Part, Cover, Film, BarredFilm };

class HudLayout {
public:
    void set(const HudOptions& o) { options_ = o; }
    const HudOptions& options() const { return options_; }

    // The plane where no group moves.
    View middle() const {
        if (options_.stretched()) return {};
        return film();
    }
    View film() const {
        const float w = 1 / std::max(options_.widen, 1.0f), h = std::min(options_.widen, 1.0f);
        return {0.5f - 0.5f * w, 0.5f - 0.5f * h, w, h};
    }

    // Where that is which has black beside it: the plane, or a film without its own bars.
    View kept() const {
        View v = film();
        v.x -= 0.5f * v.width * (zoom_ - 1), v.y -= 0.5f * v.height * (zoom_ - 1);
        v.width *= zoom_, v.height *= zoom_;
        if (now_.map.planes > 1) v.x -= 0.5f * v.width * (now_.map.planes - 1), v.width *= now_.map.planes;
        return v;
    }

    // A frame ended: its pieces are what the next one's are grouped by.
    void next_frame() {
        end_copy();
        pages_ = page() && !now_.page, films_ = now_.film;
        groups_ = options_.plain() || page() || !now_.world ? std::vector<Group>{} : grouped(now_.pieces);
        place_groups();
        last_pieces_.swap(now_.pieces);
        last_labels_.swap(labels_);
        labels_.clear();
        worlds_ = now_.world;
        if (!films_ || worlds_) captions_ = false;
        zoom_ = 1;
        last_map_ = now_.map;
        now_.clear();
    }
    // From here to end_copy the game draws its picture a second time, into a texture: what it has there, a page or a room,
    // says nothing of the picture itself, which shows another view after a cut.
    void begin_copy() {
        if (std::exchange(copying_, true)) return;
        aside_ = std::exchange(now_, {});
    }
    void end_copy() {
        if (!std::exchange(copying_, false)) return;
        now_ = std::exchange(aside_, {});
        if (!now_.world && now_.pieces.empty()) pages_ = films_ = false;
    }
    // The world's camera drew a picture that fills just the plane: what is on that keeps to it, as on a film.
    void painted() { now_.page = now_.film = true; }
    // The world is drawn. Over the plane's page: a room's backdrop, which has to fit what stands in it. Its first picture
    // after a page or a film has nothing of that.
    void world() {
        if (!std::exchange(now_.world, true) && !worlds_) pages_ = films_ = false;
        if (!now_.film && page()) painted();
    }
    // A page, a backdrop or a film covers the plane in this frame: nothing of the picture is beside it.
    bool page() const {
        size_t covered = 0;
        for (const uint32_t row : now_.covered) covered += size_t(std::popcount(row));
        return now_.page || covered * 100 >= kColumns * kRows * 95;
    }
    // ... and has to have black beside it.
    bool sides() const {
        if (now_.map.planes * 1.001f >= options_.widen) return false;  // (the map fills it)
        return options_.widen != 1 && (now_.film || (!options_.stretched() && page()));
    }
    // Where a text stands that belongs to something in the world, and not to a side: its left end, its middle or its
    // right end.
    enum class Anchor { Left, Middle, Right };
    // dx and dy: how much further it is than the game's whole units say, in fractions of the plane.
    void label(float x, float y, Anchor anchor = Anchor::Middle, float dx = 0, float dy = 0) {
        if (labels_.size() < kMost) labels_.push_back({x, y, anchor, dx, dy});
    }
    // The picture has more pixels than the game's own: labels stand between two of those, too.
    void set_fine(bool fine) { fine_ = fine; }

    // Where the plane goes for this piece; nothing: it isn't to be seen (the game had it parked beside its picture).
    std::optional<View> place(const std::optional<Box>& bounds, Piece piece) {
        if (piece == Piece::Cover) return View{};
        if (piece == Piece::Film || piece == Piece::BarredFilm) {
            now_.page = now_.film = true;
            // Its bars above and below cut off where there is room beside it. What else is on it may stand in them.
            const bool grows = piece == Piece::BarredFilm && options_.widen > 1 && bounds && backdrop(*bounds) && !captions_;
            zoom_ = grows ? std::min(options_.widen, kBars) : 1;
            return kept();
        }
        if (now_.film && zoom_ > 1 && !now_.world) captions_ = true;
        if (bounds) map_piece(*bounds);
        const View plane = now_.film || (films_ && !now_.world) ? film() : middle();
        if (!bounds) return plane;
        if (now_.map.planes > 1) return on_map(*bounds, plane);
        if (bounds->right <= 0 || bounds->left >= 1 || (options_.widen < 1 && (bounds->bottom <= 0 || bounds->top >= 1))) {
            if (!options_.stretched() && !labelled(*bounds)) return std::nullopt;
            return plane;
        }
        if (labelled(*bounds)) return of_label(*bounds, plane);
        cover(*bounds);
        if (backdrop(*bounds)) now_.page = true;
        else if (now_.pieces.size() < kMost && !options_.plain()) now_.pieces.push_back(*bounds);
        // (Without the world behind it the 2D is a page, also one of pieces that don't cover the plane.)
        if (now_.page || pages_ || !now_.world || options_.plain()) return plane;
        if (const Group* g = group_of(*bounds)) return moved(*g);
        return moved(fresh(*bounds));
    }

    // The game's map (host/wide_map.hpp). As wide as the picture, up to kMapPlanes planes: what the game draws of it past the
    // plane's sides is known by its shape, and so is its lower edge, which has the corner with the buttons at the picture's
    // right. Whatever is drawn over that corner from then on goes with it.
    static constexpr float kMapPlanes = 2;
    static constexpr Box kMapButtons{0.72f, 0.603f, 1.01f, 0.874f};  // where the game has them
    static constexpr float kMapHeight = 440.0f / 480;
    // How far past the plane's sides the map goes, in planes, and how far to the right its buttons are.
    float map_side() const { return options_.widen > 1 && !options_.stretched() ? 0.5f * (std::min(options_.widen, kMapPlanes) - 1) : 0; }
    float map_buttons() const { return std::max(map_side() - options_.clear.right * options_.widen, 0.0f); }
    bool on_map_page() const { return last_map_.planes > 1; }
    bool over_map() const { return now_.map.planes > 1; }  // in this frame, so far
    bool has_map_buttons() const { return last_map_.buttons; }

    // The plane is smaller than the picture, as the last frame had it.
    bool narrower() const { return options_.widen != 1 && (films_ || !options_.stretched()); }

    // The place in the game's plane that a place in the picture shows.
    std::pair<float, float> to_plane(float x, float y) const {
        for (const Group& g : groups_) {
            if (!g.dx && !g.dy && g.size == 1) continue;
            const View v = moved(g);
            const float px = (x - v.x) / v.width, py = (y - v.y) / v.height;
            if (g.box.holds(px, py)) return {px, py};
        }
        const View v = films_ ? film() : middle();
        return {(x - v.x) / v.width, (y - v.y) / v.height};
    }

    struct Group {
        Box box;
        float dx = 0, dy = 0;  // of the picture
        float size = 1;
        bool panel = false;
    };
    const std::vector<Group>& groups() const { return groups_; }

private:
    static constexpr float kBars = 1.2f;  // the game's films: 400 lines in 480
    static constexpr size_t kMost = 1024;
    static constexpr size_t kColumns = 32, kRows = 24;     // the plane's cells, for what pieces cover together
    static constexpr float kGapX = 0.01f, kGapY = 0.013f;  // pieces this near are of one group

    void map_piece(const Box& b) {
        const auto at = [](float a, float there) { return std::fabs(a - there) < 0.003f; };
        if (const float side = map_side(); side > 0) {
            if (b.left < -0.005f && b.right < 0.1f && at(b.top, 0) && at(b.bottom, kMapHeight)) {
                now_.map.planes = 1 + 2 * side;
                now_.page = now_.film = true;
            } else if (now_.map.planes > 1 && b.width() > 0.9f && at(b.right, 1 + side) && at(b.bottom, 1)) {
                now_.map.buttons = true;
            }
        }
    }
    View on_map(const Box& b, View plane) {
        const float x = 0.5f * (b.left + b.right), y = 0.5f * (b.top + b.bottom);
        if (now_.map.buttons && b.width() < 0.9f && kMapButtons.holds(x, y)) plane.x += map_buttons() * plane.width;
        return plane;
    }

    static bool backdrop(const Box& b) { return b.width() >= 0.8f && b.height() >= 0.8f; }
    void cover(const Box& b) {
        const auto cell = [](float at, size_t count) { return size_t(std::clamp(at, 0.0f, 1.0f) * float(count) + 0.5f); };
        const size_t left = cell(b.left, kColumns), right = cell(b.right, kColumns);
        if (left >= right) return;
        const uint32_t cells = uint32_t((uint64_t(1) << right) - (uint64_t(1) << left));
        for (size_t row = cell(b.top, kRows); row < cell(b.bottom, kRows); ++row) now_.covered[row] |= cells;
    }
    static bool touch(const Box& a, const Box& b) {
        return a.left <= b.right + kGapX && b.left <= a.right + kGapX && a.top <= b.bottom + kGapY && b.top <= a.bottom + kGapY;
    }
    static Box joined(const Box& a, const Box& b) {
        return {std::min(a.left, b.left), std::min(a.top, b.top), std::max(a.right, b.right), std::max(a.bottom, b.bottom)};
    }
    struct Label {
        float x = 0, y = 0;
        Anchor anchor = Anchor::Middle;
        float dx = 0, dy = 0;
        bool stands_at(const Box& b) const {
            const float at = anchor == Anchor::Left ? b.left : anchor == Anchor::Right ? b.right : 0.5f * (b.left + b.right);
            return std::fabs(at - x) < 0.015f && y > b.top - 0.04f && y < b.bottom + 0.04f;
        }
    };
    static bool near_label(const Box& b, const std::vector<Label>& labels) {
        return b.height() <= 0.06f && std::ranges::any_of(labels, [&](const Label& l) { return l.stands_at(b); });
    }
    View of_label(const Box& b, View plane) const {
        const Label* best = nullptr;
        float least = INFINITY;
        for (const Label& l : labels_)
            if (const float off = std::fabs(0.5f * (b.top + b.bottom) - l.y); l.stands_at(b) && off < least) best = &l, least = off;
        if (best && fine_) plane.x += best->dx * plane.width, plane.y += best->dy * plane.height;
        return plane;
    }
    // (What was a piece of the HUD in the last frame stays one, when such a text passes it.)
    bool labelled(const Box& b) const {
        return (near_label(b, labels_) || near_label(b, last_labels_)) && std::ranges::find(last_pieces_, b) == last_pieces_.end();
    }

    static std::vector<Group> grouped(const std::vector<Box>& pieces) {
        // A panel in a corner is a group with what lies on it, also where a piece from the middle reaches it (the duel's
        // crews and its keys). These come first, as group_of() takes the first that holds a place.
        std::vector<Group> groups;
        for (const Box& piece : pieces)
            if (corner_panel(piece) && !std::ranges::any_of(groups, [&](const Group& g) { return g.box == piece; }))
                groups.push_back({.box = piece, .panel = true});
        const size_t panels = groups.size();
        const auto on_panel = [&](const Box& b) {
            const float x = 0.5f * (b.left + b.right), y = 0.5f * (b.top + b.bottom);
            return std::any_of(groups.begin(), groups.begin() + ptrdiff_t(panels), [&](const Group& g) { return g.box.holds(x, y); });
        };
        for (const Box& piece : pieces) {
            if (on_panel(piece)) continue;
            Group next{piece};
            for (bool grew = true; grew;) {
                grew = false;
                for (size_t k = panels; k < groups.size(); ++k)
                    if (touch(groups[k].box, next.box)) {
                        next.box = joined(groups[k].box, next.box);
                        groups[k] = groups.back();
                        groups.pop_back();
                        grew = true;
                        break;
                    }
            }
            groups.push_back(next);
        }
        return groups;
    }

    // -1 the left or upper side, 1 the right or lower one, 0 neither. A piece that reaches across the middle has none.
    static int side(float from, float to) {
        const float centre = 0.5f * (from + to);
        if (centre < 1.0f / 3 && to < 0.5f) return -1;
        return centre > 2.0f / 3 && from > 0.5f ? 1 : 0;
    }

    static bool corner_panel(const Box& b) {
        return b.width() >= 0.1f && b.height() >= 0.12f && side(b.left, b.right) && side(b.top, b.bottom) &&
               std::min(b.left, 1 - b.right) <= 0.03f && std::min(b.top, 1 - b.bottom) <= 0.03f;
    }

    void place_groups() {
        float nearest[2][2][2];  // each corner's margins, across and down
        for (auto& a : nearest)
            for (auto& b : a) b[0] = b[1] = 1;
        for (const Group& g : groups_) {
            const int x = side(g.box.left, g.box.right), y = side(g.box.top, g.box.bottom);
            if (!x || !y) continue;
            float* const m = nearest[x > 0][y > 0];
            m[0] = std::min(m[0], std::max(0.0f, x < 0 ? g.box.left : 1 - g.box.right));
            m[1] = std::min(m[1], std::max(0.0f, y < 0 ? g.box.top : 1 - g.box.bottom));
        }
        for (auto& a : corner_)
            for (auto& b : a) b[0] = b[1] = 0;
        for (int x = 0; x < 2; ++x)
            for (int y = 0; y < 2; ++y) corner_[x][y][0] = nearest[x][y][0], corner_[x][y][1] = nearest[x][y][1];
        for (Group& g : groups_) shift(g);
    }
    // How far a group goes. To its side: the margin it has there stays. Custom: a corner's nearest piece ends up `inset`
    // from the edges, the corner's others with it; so does what lies at the middle of a side.
    void shift(Group& g) const {
        const int x = side(g.box.left, g.box.right), y = side(g.box.top, g.box.bottom);
        const bool anchored = options_.side == HudOptions::Side::Edges && !options_.stretched();
        const View plane = middle();
        g.size = x || y ? options_.size : 1;
        // (Smaller towards the plane's own side or corner, so that all that is there keeps together.)
        g.dx = 0.5f * float(x + 1) * plane.width * (1 - g.size), g.dy = 0.5f * float(y + 1) * plane.height * (1 - g.size);
        if (x && anchored) g.dx += float(x) * plane.x;
        if (y && anchored) g.dy += float(y) * plane.y;
        if (!options_.custom && !anchored) return;
        // Where it stands from that side: with its corner's others, or by itself at the middle of one.
        constexpr float kAtRim = 0.05f;
        const float own_x = std::max(x < 0 ? g.box.left : 1 - g.box.right, 0.0f), own_y = std::max(y < 0 ? g.box.top : 1 - g.box.bottom, 0.0f);
        const bool corner = x && y, by_x = corner || (x && own_x < kAtRim), by_y = corner || (y && own_y < kAtRim);
        const float* const nearest = corner_[x > 0][y > 0];
        const float gap_x = (anchored ? 0 : plane.x) + (corner ? nearest[0] : own_x) * plane.width * g.size;
        const float gap_y = (anchored ? 0 : plane.y) + (corner ? nearest[1] : own_y) * plane.height * g.size;
        const float clear_x = x < 0 ? options_.clear.left : options_.clear.right, clear_y = y < 0 ? options_.clear.top : options_.clear.bottom;
        if (by_x) g.dx += float(x) * (options_.custom ? gap_x - options_.inset_x : std::min(gap_x - clear_x, 0.0f));
        if (by_y) g.dy += float(y) * (options_.custom ? gap_y - options_.inset_y : std::min(gap_y - clear_y, 0.0f));
    }
    Group alone(const Box& b) const {
        Group g{b};
        shift(g);
        return g;
    }
    // A piece that wasn't there in the last frame: with what it touches, as it will be in the next.
    Group fresh(const Box& b) {
        Group g = alone(b);
        if (!corner_panel(b)) {
            const auto with = [&](const Group& other) { return !other.panel && touch(other.box, b); };
            if (const auto now = std::ranges::find_if(now_.fresh, with); now != now_.fresh.end()) {
                now->box = joined(now->box, b);
                return *now;
            }
            if (const auto last = std::ranges::find_if(groups_, with); last != groups_.end())
                g.dx = last->dx, g.dy = last->dy, g.size = last->size;
        }
        g.panel = corner_panel(b);
        if (now_.fresh.size() < kMost) now_.fresh.push_back(g);
        return g;
    }
    const Group* group_of(const Box& b) const {
        const float x = 0.5f * (b.left + b.right), y = 0.5f * (b.top + b.bottom);
        for (const Group& g : groups_)
            if (g.box.holds(x, y)) return &g;
        return nullptr;
    }
    View moved(const Group& g) const {
        View v = middle();
        v.x += g.dx, v.y += g.dy;
        v.width *= g.size, v.height *= g.size;
        return v;
    }

    HudOptions options_;
    struct Map {
        float planes = 0;      // how wide it is; 0: it isn't there
        bool buttons = false;  // its corner is drawn
    };
    Map last_map_;
    // What a frame has had so far.
    struct Now {
        std::vector<Box> pieces;
        std::vector<Group> fresh;  // of pieces the last frame didn't have
        std::array<uint32_t, kRows> covered{};
        bool page = false, film = false;  // a page or a film covers the plane: what is on it stays on it
        bool world = false;               // the world is drawn
        Map map;
        void clear() {
            pieces.clear(), fresh.clear();
            covered = {}, page = film = world = false, map = {};
        }
    };
    Now now_, aside_;
    bool fine_ = false;
    float zoom_ = 1;         // this frame's film
    bool captions_ = false;  // something else is drawn on the film
    bool copying_ = false, worlds_ = false;  // worlds_: the last frame had the world
    std::vector<Group> groups_;              // the last frame's
    std::vector<Label> labels_, last_labels_;
    std::vector<Box> last_pieces_;
    float corner_[2][2][2] = {};
    bool pages_ = false, films_ = false;     // the last frame had a page of many pieces, which is known with the last of
                                             // them; a film, or a room
};

}  // namespace qilin::host
