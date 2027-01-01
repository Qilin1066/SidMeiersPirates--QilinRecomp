// What the game works out of its career's numbers (comfort.cpp), as its own code does: the crew's mood (0x404810), the
// months its food lasts (0x443A00) and the date (0x401EE0).
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace qilin::host::comfort {

struct Career {
    int32_t crew = 0, gold = 0, food = 0, food_over = 0, difficulty = 0, time = 0, first_year = 1660;
    int32_t discontent = 0, undivided = 0, cheer = 0;
    bool cooper = false, quartermaster = false;
    bool glad = false;  // the player's choice that a division leaves the crew at its happiest (original_faults.hpp)
};

// 0 (mutinous) to 4 (very happy).
constexpr int32_t mood(const Career& s) {
    const int32_t since = s.discontent + s.difficulty - 4, months = s.glad ? std::max(since, 0) : since;
    const int32_t wants = std::clamp(months * months / 4 - 4 * s.cheer, 1, 999);
    return std::clamp((s.gold + 500) / (s.crew + (s.quartermaster ? 1 : 20)) / wants, 0, 4);
}
constexpr std::array<std::string_view, 5> kMoods = {"mutinous", "unhappy", "content", "happy", "very happy"};

constexpr int32_t food_months(const Career& s) {
    const int32_t a_month = (s.crew + 1) / (s.cooper ? 3 : 2);
    return a_month ? (s.food_over + s.food * 10) / a_month : 12;
}

// How many more months the crew is at least content if nothing but the time changes; `most` and more: `most`.
constexpr int32_t content_months(Career s, int32_t most) {
    for (int32_t k = 0; k < most; ++k, ++s.discontent)
        if (mood(s) < 2) return k;
    return most;
}

// The captain's part of a division in percent, and what each of the crew then has (0x4102A0).
constexpr std::array<int32_t, 5> kCaptainsPart = {5, 10, 20, 30, 50};
constexpr int32_t captains_gold(const Career& s) {
    return int32_t(int64_t(s.gold) * kCaptainsPart[size_t(std::clamp(s.difficulty, 0, 4))] / 100);
}

// How fast a kind of ship goes at an angle between its heading and the wind, by its 16 numbers (0x477450).
template <class Table>
constexpr int32_t sails(const Table& table, uint32_t angle) {
    const int32_t turned = int32_t(angle);
    const uint32_t at = uint32_t(std::max((turned < 0 ? int32_t(0u - angle) >> 20 : turned >> 20) + 0x80, 0));
    const int32_t part = int32_t(at & 0xFF), a = table[(at >> 8) & 15], b = table[((at >> 8) + 1) & 15];
    const auto sign = [](int32_t n) { return (n > 0) - (n < 0); };
    if (sign(a) != sign(b)) return (part < 0x80 ? a : b) * 100;
    return ((256 - part) * a + part * b) * 100 / 256;
}
// Of the best it could do in this wind, in percent.
template <class Table>
constexpr int32_t wind_used(const Table& table, uint32_t angle) {
    int32_t best = 1;
    for (uint32_t k = 0; k < 128; ++k) best = std::max(best, sails(table, k << 24));
    return std::clamp(sails(table, angle) * 100 / best, 0, 100);
}

// How far to turn for nine tenths of her best, in degrees: the shorter way, to the right above 0; 0: she makes them already.
template <class Table>
constexpr int32_t turn_for_speed(const Table& table, uint32_t angle) {
    for (uint32_t k = 0; k <= 64; ++k) {
        if (wind_used(table, angle + (k << 25)) >= 90) return int32_t(k * 360 / 128);
        if (wind_used(table, angle - (k << 25)) >= 90) return -int32_t(k * 360 / 128);
    }
    return 0;
}

constexpr std::array<std::string_view, 12> kMonths = {"January ", "February ", "March ", "April ", "May ", "June ",
                                                      "July ", "August ", "September ", "October ", "November ", "December "};
inline std::string date(const Career& s) {
    const int32_t months = std::max(s.time, 0) / 6000;
    return std::string(kMonths[size_t(months % 12)]) + std::to_string(s.first_year + months / 12);
}

}  // namespace qilin::host::comfort
