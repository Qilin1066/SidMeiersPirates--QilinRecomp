// A career told on a page of its own (the Captain page's button): an .html file any browser shows and prints, with the
// map of the voyage, the curve of the wealth, the days worth remembering and the pictures taken on the way.
#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "careers.hpp"
#include "land.hpp"

namespace qilin::ui {

// The part of the game's map a voyage needs, with some sea around it: for the page, and the menu's map. The game counts
// its places northwards; a page goes down.
struct Chart {
    float west = 0, south = 0, east = 1, north = 1;
    void take(int32_t x, int32_t y) {
        if (std::exchange(none_, false)) west = east = float(x), south = north = float(y);
        west = std::min(west, float(x)), east = std::max(east, float(x)), south = std::min(south, float(y)), north = std::max(north, float(y));
    }
    void finish() {
        const float edge = std::max({(east - west) * 0.05f, (north - south) * 0.05f, 10.0f});
        west -= edge, east += edge, south -= edge, north += edge;
    }
    float width() const { return east - west; }
    float height() const { return north - south; }
    // How far from the left and from the top.
    float across(float x) const { return x - west; }
    float down(float y) const { return north - y; }
    // A piece of land as far as it lies on the page: left, top, right and bottom; a place is the middle of its own.
    struct Box {
        float left = 0, top = 0, right = 0, bottom = 0;
        bool empty() const { return right <= left || bottom <= top; }
    };
    Box box(const Land::Piece& p) const {
        const float x = float(p.x) - 0.5f, y = float(p.y) - 0.5f;
        return {std::clamp(across(x), 0.0f, width()), std::clamp(down(y + float(p.high)), 0.0f, height()), std::clamp(across(x + float(p.wide)), 0.0f, width()),
                std::clamp(down(y), 0.0f, height())};
    }

private:
    bool none_ = true;
};
inline Chart chart_of(const Career& career, const std::vector<CaptainsBook::Port>& ports) {
    Chart c;
    for (const CaptainsBook::Port& p : ports) c.take(p.x, p.y);
    for (const Career::Place& p : career.track) c.take(p.x, p.y);
    c.finish();
    return c;
}
// Whether the track goes on to `to` from `from` by sea: not where another save was loaded, or the land crossed.
inline bool sailed_on(const Career::Place& from, const Career::Place& to) { return std::abs(to.x - from.x) < 60 && std::abs(to.y - from.y) < 60; }

struct StoryWords {  // in the player's language
    std::string title, course, wealth, goals, pictures;
    std::vector<std::pair<std::string, std::string>> figures;  // what, and how much
    std::vector<std::pair<std::string, std::string>> days;     // when, and what was done
    std::vector<std::string> reached;                          // the goals
    std::vector<std::pair<std::string, std::string>> shots;    // a picture's file from the page's folder, and what is to be seen
};

inline std::string html_text(std::string_view text) {
    std::string out;
    for (const char ch : text) {
        if (ch == '&') out += "&amp;";
        else if (ch == '<') out += "&lt;";
        else if (ch == '>') out += "&gt;";
        else if (ch == '"') out += "&quot;";
        else out += ch;
    }
    return out;
}
// A file's name in a link: its UTF-8 bytes as they have to stand there.
inline std::string html_link(std::string_view path) {
    std::string out;
    for (const char ch : path) {
        const uint8_t c = uint8_t(ch);
        if ((c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'z') || std::string_view("/._-~").find(ch) != std::string_view::npos) out += ch;
        else out += '%', out += "0123456789ABCDEF"[c >> 4], out += "0123456789ABCDEF"[c & 15];
    }
    return out;
}

inline std::string story_map(const Career& career, const std::vector<CaptainsBook::Port>& ports, const Land& land) {
    const Chart c = chart_of(career, ports);
    const float scale = 1000 / std::max(c.width(), 1.0f);
    const auto across = [&](int32_t x) { return std::to_string(int32_t(c.across(float(x)) * scale)); };
    const auto down = [&](int32_t y) { return std::to_string(int32_t(c.down(float(y)) * scale)); };
    const auto at = [&](int32_t x, int32_t y) { return across(x) + "," + down(y); };
    const auto pair = [&](int32_t x, int32_t y, const char* a, const char* b) {
        return std::string(" ") + a + "=\"" + across(x) + "\" " + b + "=\"" + down(y) + "\"";
    };
    std::string svg = "<svg viewBox=\"0 0 1000 " + std::to_string(int32_t(c.height() * scale)) + "\" role=\"img\">\n";
    std::string coast;
    for (const Land::Piece& p : land.pieces) {
        const Chart::Box b = c.box(p);
        if (b.empty()) continue;
        // (Of whole numbers both sides of an edge agree on, or the page shows through between two pieces.)
        const auto whole = [&](float n) { return int32_t(n * scale + 0.5f); };
        const int32_t x = whole(b.left), y = whole(b.top);
        coast += "M" + std::to_string(x) + " " + std::to_string(y) + "h" + std::to_string(whole(b.right) - x) + "v" + std::to_string(whole(b.bottom) - y) + "H" + std::to_string(x) + "z";
    }
    if (!coast.empty()) svg += "<path class=\"land\" d=\"" + coast + "\"/>\n";
    const Career::Place* last = nullptr;
    for (const Career::Place& p : career.track) {
        const bool on = last && sailed_on(*last, p);
        if (!on) svg += last ? "\"/>\n<polyline class=\"way\" points=\"" : "<polyline class=\"way\" points=\"";
        svg += at(p.x, p.y) + " ", last = &p;
    }
    if (last) svg += "\"/>\n";
    for (const CaptainsBook::Port& p : ports)
        svg += "<circle class=\"port\"" + pair(p.x, p.y, "cx", "cy") + " r=\"4\"/><text" + pair(p.x, p.y, "x", "y") + " dx=\"7\" dy=\"4\">" + html_text(p.name) + "</text>\n";
    for (const Career::Event& e : career.events) svg += "<circle class=\"deed\"" + pair(e.x, e.y, "cx", "cy") + " r=\"6\"><title>" + html_text(e.text) + "</title></circle>\n";
    return svg + "</svg>\n";
}
inline std::string story_curve(const Career& career, Measure measure) {
    if (career.months.size() < 2) return {};
    const int32_t from = career.months.front().time, to = std::max(career.months.back().time, from + 1);
    int32_t most = 1;
    for (const Career::Month& m : career.months) most = std::max(most, of(m.counted, measure));
    std::string svg = "<svg viewBox=\"0 0 1000 220\" role=\"img\"><polyline class=\"curve\" points=\"";
    for (const Career::Month& m : career.months)
        svg += std::to_string(int64_t(m.time - from) * 1000 / (to - from)) + "," + std::to_string(210 - int64_t(of(m.counted, measure)) * 200 / most) + " ";
    return svg + "\"/><text x=\"4\" y=\"16\">" + std::to_string(most) + "</text></svg>\n";
}

inline std::string story_page(const Career& career, const std::vector<CaptainsBook::Port>& ports, const Land& land, const StoryWords& words) {
    std::string page =
        "<!DOCTYPE html>\n<html><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width\"><title>" + html_text(words.title) +
        "</title>\n<style>\nbody{max-width:60rem;margin:2rem auto;padding:0 1rem;font:1.05rem/1.55 Georgia,serif;color:#33271a;background:#f5ecd8}\n"
        "h1,h2{font-weight:normal;border-bottom:1px solid #b79f74}\ntable{border-collapse:collapse}td{padding:.15rem 1.2rem .15rem 0;vertical-align:top}\n"
        "td+td{font-variant-numeric:tabular-nums}\nsvg{width:100%;height:auto;background:#dfe9e6;border:1px solid #b79f74}svg text{font:13px Georgia,serif;fill:#4d4030}\n"
        ".way,.curve{fill:none;stroke:#9b3324;stroke-width:2;stroke-linejoin:round}.land{fill:#d8c49a}.port{fill:#4d4030}.deed{fill:#d9a520;stroke:#4d4030}\n"
        "figure{margin:1.5rem 0;break-inside:avoid}figure img{width:100%;border:1px solid #b79f74}figcaption{font-style:italic}\n</style></head><body>\n<h1>" +
        html_text(words.title) + "</h1>\n<table>\n";
    for (const auto& [what, value] : words.figures) page += "<tr><td>" + html_text(what) + "</td><td>" + html_text(value) + "</td></tr>\n";
    page += "</table>\n<h2>" + html_text(words.course) + "</h2>\n" + story_map(career, ports, land);
    if (const std::string curve = story_curve(career, Measure::Wealth); !curve.empty()) page += "<h2>" + html_text(words.wealth) + "</h2>\n" + curve;
    page += "<table>\n";
    for (const auto& [when, what] : words.days) page += "<tr><td>" + html_text(when) + "</td><td>" + html_text(what) + "</td></tr>\n";
    page += "</table>\n";
    if (!words.reached.empty()) {
        page += "<h2>" + html_text(words.goals) + "</h2>\n<ul>\n";
        for (const std::string& each : words.reached) page += "<li>" + html_text(each) + "</li>\n";
        page += "</ul>\n";
    }
    if (!words.shots.empty()) page += "<h2>" + html_text(words.pictures) + "</h2>\n";
    for (const auto& [file, what] : words.shots)
        page += "<figure><img loading=\"lazy\" src=\"" + html_link(file) + "\" alt=\"\"><figcaption>" + html_text(what) + "</figcaption></figure>\n";
    return page + "</body></html>\n";
}

}  // namespace qilin::ui
