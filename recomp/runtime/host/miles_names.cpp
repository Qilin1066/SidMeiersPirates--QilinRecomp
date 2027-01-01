// The game's sounds by their files (see miles_names.hpp).
#include "miles_names.hpp"

#include <algorithm>
#include <chrono>
#include <unordered_map>

#include "path.hpp"

namespace qilin::host::win::sounds {
namespace {

uint64_t mark(std::span<const uint8_t> file) {
    uint64_t hash = 14695981039346656037u;
    for (const uint8_t b : file.first(std::min(file.size(), kFirst))) hash = (hash ^ b) * 1099511628211u;
    return hash;
}
std::unordered_map<uint64_t, About> g_known;

// "sbattle\cannonshot-003": below the game's folder of sounds, small, without its ending.
std::string plain(std::string_view path) {
    std::string name(path);
    for (char& ch : name) ch = ch == '/' ? '\\' : ch >= 'A' && ch <= 'Z' ? char(ch + 32) : ch;
    if (const size_t at = name.rfind("sounds\\"); at != std::string::npos) name.erase(0, at + 7);
    if (const size_t dot = name.rfind('.'); dot != std::string::npos && dot + 5 >= name.size()) name.resize(dot);
    return name;
}

// How a file's name begins, without its folder. The first that fits counts.
struct Words {
    std::string_view begins;
    const char* words;
};
constexpr Words kWords[] = {
    {"cannonshot", "Cannon fire"},        {"cannon3", "Cannon fire"},           {"cannon6", "Cannon fire"},
    {"bronze", "Cannon fire"},            {"powdershot", "Gunfire"},            {"gunfire", "Gunfire"},
    {"cannonreload", "Cannons loaded"},   {"waterhit", "A shot in the water"},  {"watercannonhit", "A shot in the water"},
    {"shipcannonhit", "A ship is hit"},   {"shiphit", "A ship is hit"},         {"sailtear", "Sails tear"},
    {"shipdismast", "A mast falls"},      {"explosion", "An explosion"},        {"shipdestruct", "A ship breaks up"},
    {"scream", "Cries"},                  {"deathmen", "Cries"},                {"barrelpickup", "Something picked up"},
    {"saveman", "A man is saved"},        {"splash", "A splash"},               {"thunder", "Thunder"},
    {"storm", "A storm"},                 {"rain", "Rain"},                     {"gust", "A gust of wind"},
    {"goodwind", "A good wind"},          {"seagull", "Gulls"},                 {"shipbell", "The ship's bell"},
    {"singsong", "The crew sings"},       {"starving", "The crew is hungry"},   {"unhappy", "The crew grumbles"},
    {"reefhit", "The ship strikes a reef"}, {"geiser", "A geyser"},             {"rumble", "A rumble"},
    {"findtreasure", "Treasure"},         {"cheer", "Cheering"},                {"fanfare", "A fanfare"},
    {"bird", "Birds"},                    {"arrowshoot", "Arrows"},             {"cavalrywalking", "Horsemen"},
    {"deathcavalry", "Cries"},            {"melee", "Swords"},                  {"swordfight", "Swords"},
    {"swordklink", "Blades meet"},        {"reactionblock", "Blades meet"},     {"reactionlowimpact", "Blades meet"},
    {"chophit", "A hit"},                 {"slashhit", "A hit"},                {"thrusthit", "A hit"},
    {"alarm", "An alarm"},                {"spotted", "A guard has seen you"},  {"dog", "A dog barks"},
    {"wakeup", "A guard wakes up"},       {"getup", "A guard gets up"},         {"lanterncrash", "A lantern breaks"},
    {"guardfall", "A guard falls"},       {"distract", "A noise to distract"},  {"dancefeedbackpos", "Well danced"},
    {"dancefeedbackneg", "A misstep"},    {"iferror", "That can't be done"},
};

About by_name(std::string_view path) {
    const std::string name = plain(path);
    const size_t slash = name.rfind('\\');
    const std::string_view folder = slash == std::string::npos ? std::string_view() : std::string_view(name).substr(0, slash + 1);
    const std::string_view file = std::string_view(name).substr(folder.size());
    const auto has = [&](std::string_view part) { return file.find(part) != std::string_view::npos; };
    const auto begins = [&](std::string_view part) { return file.starts_with(part); };
    About a;
    using mixer::Kind;
    if (folder.find("music\\") != std::string_view::npos) return a;  // (the game has a volume for it)
    if (folder.find("speech\\") != std::string_view::npos || has("vox") || has("yell") || begins("scream") || begins("haventalk") || begins("phitvoice"))
        a.kind = Kind::voice;
    else if (folder.starts_with("interface\\") || begins("coinbutton") || begins("switch") || begins("unitselected") || begins("unitposition") || begins("price"))
        a.kind = Kind::sign;
    else if (has("amb") || has("bed") || has("waves") || has("wind") || has("creak") || begins("ocean") || begins("rain") || begins("storm") || begins("gust") ||
             begins("crickets") || begins("owl") || begins("bird") || begins("seagull") || begins("fountain") || folder.starts_with("carib\\merchant\\") ||
             folder.starts_with("carib\\shipwright\\") || folder.starts_with("carib\\tavern\\"))
        a.kind = Kind::around;
    if (const auto* const at = std::ranges::find_if(kWords, [&](const Words& w) { return file.starts_with(w.begins); }); at != std::end(kWords)) a.words = at->words;
    return a;
}

// ---- What is heard, in words.
using Steady = std::chrono::steady_clock;
constexpr auto kStays = std::chrono::milliseconds(2500);
constexpr size_t kMost = 5;
struct Said {
    Caption what;
    Steady::time_point last;
};
std::vector<Said> g_said;
bool g_wanted = false;

}  // namespace

bool is_sound(const std::filesystem::path& file) {
    const auto ending = file.extension().native();
    if (ending.size() != 4) return false;
    const auto letter = [&](size_t k, char small) { return (ending[k] | 32) == small; };
    return letter(1, 'w') && letter(2, 'a') && letter(3, 'v');
}
void file_read(const std::filesystem::path& file, std::span<const uint8_t> first) {
    if (first.size() >= 44) g_known[mark(first)] = by_name(utf8_path(file));
}
About about(std::span<const uint8_t> file) {
    const auto at = g_known.find(mark(file));
    return at == g_known.end() ? About{} : at->second;
}
About about(std::string_view name) { return by_name(name); }
bool of_a_port(std::string_view name) { return plain(name).starts_with("carib\\music\\"); }

void want_captions(bool on) {
    g_wanted = on;
    if (!on) g_said.clear();
}
bool heard(const About& sound, float left, float right) {
    const float all = left + right;
    if (!g_wanted || !sound.words || all < 0.04f) return false;
    const float part = (right - left) / all;
    const int side = part < -0.15f ? -1 : part > 0.15f ? 1 : 0;
    const auto now = Steady::now();
    std::erase_if(g_said, [&](const Said& s) { return now - s.last > kStays; });
    for (Said& s : g_said)
        if (std::string_view(s.what.words) == sound.words && s.what.side == side) return ++s.what.count, s.last = now, true;
    if (g_said.size() >= kMost) g_said.erase(g_said.begin());
    g_said.push_back({{sound.words, side, 1}, now});
    return true;
}
std::vector<Caption> captions() {
    const auto now = Steady::now();
    std::erase_if(g_said, [&](const Said& s) { return now - s.last > kStays; });
    std::vector<Caption> all;
    for (const Said& s : g_said) all.push_back(s.what);
    return all;
}

}  // namespace qilin::host::win::sounds
