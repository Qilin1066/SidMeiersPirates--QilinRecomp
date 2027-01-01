// Where and when a picture was taken, for its name, the line under it and the album.
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

#include "captains_book.hpp"

namespace qilin::ui {

struct PictureWords {
    std::string captain, place, date;  // in the menu's language; all empty without a career
    std::string line() const {
        std::string all = captain;
        for (const std::string* const more : {&place, &date})
            if (!more->empty()) all += (all.empty() ? "" : ", ") + *more;
        return all;
    }
};

// The port the captain is at (within a few leagues), or the nearest one.
inline const CaptainsBook::Port* nearest_port(const CaptainsBook& book) {
    const CaptainsBook::Port* nearest = nullptr;
    for (const CaptainsBook::Port& p : book.ports)
        if (!nearest || p.way.leagues < nearest->way.leagues) nearest = &p;
    return nearest;
}

// `words` as a part of a file's name that every system takes, no longer than 80 bytes.
inline std::string for_a_name(std::string_view words) {
    std::string out;
    for (const char c : words) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (out.size() >= 80 && (u & 0xC0) != 0x80) break;
        out += u < 0x20 || std::string_view("<>:\"/\\|?*").find(c) != std::string_view::npos ? '-' : c;
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
    return out;
}

}  // namespace qilin::ui
