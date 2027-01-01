// The land of the game's map, for the map of a voyage: read from the player's own game while it runs (host/captains_book.cpp).
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace qilin::ui {

// Pieces of land, each from `x`, `y` on so many places wide and high. `y` goes north, as all places on the game's map.
struct Land {
    struct Piece {
        int32_t x = 0, y = 0, wide = 0, high = 0;
        bool operator==(const Piece&) const = default;
    };
    std::vector<Piece> pieces;
};

// `cells`: all that lie above one another for the first place from the west, then for the next; above 0 is land. What is
// nearly all land or nearly all sea is no map.
inline Land land_of(std::span<const int8_t> cells, int32_t across, int32_t up) {
    Land land;
    if (across <= 0 || up <= 0 || cells.size() != size_t(across) * size_t(up)) return land;
    const auto dry = size_t(std::ranges::count_if(cells, [](int8_t cell) { return cell > 0; }));
    if (dry < cells.size() / 20 || dry > cells.size() / 5 * 4) return land;
    std::vector<Land::Piece> row, open;  // the pieces of a row; those the row before ended with
    for (int32_t y = 0; y <= up; ++y) {
        row.clear();
        for (int32_t x = 0; y < up && x < across; ++x) {
            if (cells[size_t(x) * size_t(up) + size_t(y)] <= 0) continue;
            if (!row.empty() && row.back().x + row.back().wide == x) ++row.back().wide;
            else row.push_back({x, y, 1, 1});
        }
        for (const Land::Piece& last : open) {
            const auto same = std::ranges::find_if(row, [&](const Land::Piece& p) { return p.x == last.x && p.wide == last.wide; });
            if (same == row.end()) land.pieces.push_back(last);
            else same->y = last.y, same->high = last.high + 1;
        }
        open = row;
    }
    return land;
}

}  // namespace qilin::ui
