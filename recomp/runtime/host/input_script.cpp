// The script's words (input_script.hpp).
#include "input_script.hpp"

#include <algorithm>
#include <charconv>

#include "path.hpp"
#include "platform/file_store.hpp"
#include "platform/game_input.hpp"
#include "platform/settings.hpp"

namespace qilin::host {
namespace {

std::string_view trimmed(std::string_view s) {
    const size_t a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
    return a == std::string_view::npos ? std::string_view() : s.substr(a, b - a + 1);
}
bool number(std::string_view s, uint64_t* to) {
    const auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), *to);
    return error == std::errc() && end == s.data() + s.size() && !s.empty();
}
bool hexadecimal(std::string_view s, uint32_t* to) {
    const auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), *to, 16);
    return error == std::errc() && end == s.data() + s.size() && !s.empty();
}
bool is_control(std::string_view name) {
    for (uint32_t c = 0; c < platform::kControlCount; ++c)
        if (name == platform::control_name(platform::Control(c))) return true;
    return false;
}
// "320x240"
bool place(std::string_view s, int32_t* x, int32_t* y) {
    const size_t cut = s.find('x');
    uint64_t a = 0, b = 0;
    if (cut == std::string_view::npos || !number(s.substr(0, cut), &a) || !number(s.substr(cut + 1), &b)) return false;
    if (a > 16384 || b > 16384) return false;
    *x = int32_t(a), *y = int32_t(b);
    return true;
}

}  // namespace

std::optional<InputScript> InputScript::parse(std::string_view text, std::string* why) {
    using Kind = ScriptAct::Kind;
    InputScript script;
    std::string file;
    std::vector<std::string_view> entries;
    text = trimmed(text);
    const char separator = text.starts_with('@') ? '\n' : ',';
    if (separator == '\n') {
        if (!platform::read_file(native_path(text.substr(1)), file)) {
            *why = std::string(text.substr(1)) + " can't be read";
            return std::nullopt;
        }
        text = file;
    }
    for (size_t at = 0; at <= text.size();) {
        const size_t end = std::min(text.find(separator, at), text.size());
        const std::string_view entry = trimmed(text.substr(at, end - at));
        if (!entry.empty() && !entry.starts_with('#')) entries.push_back(entry);
        at = end + 1;
    }
    if (!entries.empty() && entries[0].starts_with("ms:")) {
        script.by_time_ = true;
        entries[0].remove_prefix(3);
        if (entries[0].empty()) entries.erase(entries.begin());
    }
    const uint64_t shortest = script.by_time_ ? 100 : 3;
    uint64_t last = 0;
    for (const std::string_view entry : entries) {
        const auto wrong = [&](const std::string& what) {
            *why = "\"" + std::string(entry) + "\": " + what;
            return std::nullopt;
        };
        const size_t colon = entry.find(':');
        if (colon == std::string_view::npos) return wrong("a frame, a colon and what happens then is needed");
        std::string_view when = trimmed(entry.substr(0, colon)), what = entry.substr(colon + 1);
        const bool after = when.starts_with('+');
        if (after) when.remove_prefix(1);
        uint64_t at = 0;
        if (!number(when, &at)) return wrong("\"" + std::string(when) + "\" is no number");
        last = at += after ? last : 0;
        // Text is taken to the entry's end, as it is.
        const auto words = [&](std::string_view prefix, Kind kind) {
            if (!trimmed(what).starts_with(prefix)) return false;
            script.steps_.push_back({at, {kind, std::string(what.substr(what.find('=') + 1)), true, 0, 0, 0}});
            return true;
        };
        if (words("text=", Kind::text) || words("say=", Kind::say)) continue;
        if (const std::string_view item = trimmed(what); item.starts_with("poke=") || item.starts_with("peek=")) {
            ScriptAct act;
            act.kind = item.starts_with("poke=") ? Kind::poke : Kind::peek;
            const size_t cut = item.find(':');
            uint64_t words_of_it = 0;
            if (cut == std::string_view::npos || !hexadecimal(item.substr(5, cut - 5), &act.address))
                return wrong("an address in hexadecimal and a colon are needed");
            act.name = item.substr(cut + 1);
            if (act.kind == Kind::peek) {
                if (!number(act.name, &words_of_it) || !words_of_it || words_of_it > 64)
                    return wrong("1 to 64 words can be read");
                act.x = int32_t(words_of_it);
            } else if (act.name.empty() || act.name.size() % 2 ||
                       act.name.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) {
                return wrong("bytes of two hexadecimal digits are needed");
            }
            script.steps_.push_back({at, act});
            continue;
        }
        uint64_t hold = shortest;
        if (const size_t slash = what.rfind('/'); slash != std::string_view::npos && slash + 1 < what.size()) {
            if (!number(trimmed(what.substr(slash + 1)), &hold) || !hold) return wrong("what follows / is no length");
            what = what.substr(0, slash);
        }
        // (A key held with Alt has a + of its own.)
        for (size_t from = 0; from <= what.size();) {
            size_t end = what.find('+', from);
            if (end != std::string_view::npos && trimmed(what.substr(from, end - from)) == "window-Alt")
                end = what.find('+', end + 1);
            end = std::min(end, what.size());
            const std::string_view item = trimmed(what.substr(from, end - from));
            from = end + 1;
            ScriptAct act;
            bool held = false;
            if (item == "shot" || item.starts_with("shot=")) {
                act.kind = Kind::shot;
                if (item.size() > 5) act.name = item.substr(5);
                if (const size_t star = act.name.find('*'); star != std::string::npos) {
                    uint64_t pictures = 0;
                    if (!number(act.name.substr(star + 1), &pictures) || !pictures || pictures > 1000)
                        return wrong("1 to 1000 pictures can be taken");
                    act.x = int32_t(pictures);
                    act.name.resize(star);
                }
                if (act.name.find_first_of("/\\:") != std::string::npos) return wrong("a picture's name, not a path");
            } else if (item == "focus-off" || item == "focus-on") {
                act.kind = Kind::focus, act.down = item == "focus-on";
            } else if (item == "close") {
                act.kind = Kind::close;
            } else if (item == "minimize" || item == "restore") {
                act.kind = Kind::minimize, act.down = item == "minimize";
            } else if (item == "controller-on" || item == "controller-off") {
                act.kind = Kind::plug, act.down = item == "controller-on";
            } else if (item.starts_with("size@")) {
                act.kind = Kind::size;
                if (!place(item.substr(5), &act.x, &act.y) || !act.x || !act.y) return wrong("a size is 320x240");
            } else if (item.starts_with("screen=")) {
                act.kind = Kind::screen;
                uint64_t rate = 0;
                if (!number(item.substr(7), &rate) || !rate || rate > 1000) return wrong("a rate is 1 to 1000");
                act.x = int32_t(rate);
            } else if (item.starts_with("room=")) {
                act.kind = Kind::room;
                uint64_t bytes = 0;
                act.down = item != "room=all";
                if (act.down && (!number(item.substr(5), &bytes) || bytes > 0x7FFFFFFF))
                    return wrong("room is in bytes, or all");
                act.x = int32_t(bytes);
            } else if (item == "quit") {
                act.kind = Kind::quit;
            } else if (item.starts_with("move@") || item.starts_with("click@")) {
                act.kind = Kind::aim;
                if (!place(item.substr(item.find('@') + 1), &act.x, &act.y)) return wrong("a place is 320x240");
                script.steps_.push_back({at, act});
                if (item.starts_with("move@")) continue;
                act = {};
                act.name = "Mouse left", held = true;
            } else if (item.starts_with("pad-")) {
                act.kind = Kind::pad, act.name = item.substr(4), held = true;
                if (!is_control(act.name)) return wrong("a controller has no \"" + act.name + "\"");
            } else if (item.starts_with("window-")) {
                act.kind = Kind::window_key, act.name = item.substr(7), held = true;
                const std::string key = act.name.starts_with("Alt+") ? act.name.substr(4) : act.name;
                const uint16_t press = platform::press_named(key);
                if (!press || press >= platform::kPressMouseLeft) return wrong("no key is called \"" + key + "\"");
            } else {
                act.name = item;
                const uint16_t press = platform::press_named(act.name);
                if (!press || press >= platform::kPressPointerUp) return wrong("no key is called \"" + act.name + "\"");
                held = press < platform::kPressWheelUp;
            }
            script.steps_.push_back({at, act});
            if (held) act.down = false, script.steps_.push_back({at + hold, act});
        }
    }
    const auto lets_go = [](const ScriptAct& a) {
        return !a.down && (a.kind == Kind::key || a.kind == Kind::pad || a.kind == Kind::window_key);
    };
    std::ranges::stable_sort(script.steps_, [&](const Step& a, const Step& b) {
        return a.at != b.at ? a.at < b.at : lets_go(a.act) && !lets_go(b.act);
    });
    return script;
}

std::vector<ScriptAct> InputScript::due(uint64_t frames, uint64_t milliseconds) {
    std::vector<ScriptAct> now;
    for (const uint64_t at = by_time_ ? milliseconds : frames; next_ < steps_.size() && steps_[next_].at <= at; ++next_)
        now.push_back(steps_[next_].act);
    return now;
}

}  // namespace qilin::host
