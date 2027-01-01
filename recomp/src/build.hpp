// The supported build's identity: the part of game.hpp the runtime and the
// launcher's identify need too (no tool headers, no std::format).
#pragma once

#include <cstdint>
#include <string_view>

namespace qilin::game {

inline constexpr std::string_view kTitle = "Sid Meier's Pirates!";
inline constexpr std::string_view kExecutable = "Pirates!.exe";

// The releases of the game this port is made for: GOG's and, should another
// be added, each with facts of its own in game.hpp.
struct BuildDescription {
    std::string_view name;   // "GOG"
    std::string_view title;  // "Sid Meier's Pirates! (GOG)"
    std::string_view sha256; // of Pirates!.exe, lower-case hex
    uint32_t timestamp = 0;  // the PE header's
};
inline constexpr BuildDescription kBuilds[] = {
    {"GOG", "Sid Meier's Pirates! (GOG)", "6e88b90e4e2e30248d9e4de747b521cc03822b7ffeb214fd272b8ad1817447c9", 0x45D62C87u},
};

// The build a Pirates!.exe is, or nullptr.
inline const BuildDescription* find_build(std::string_view sha256) {
    for (const BuildDescription& b : kBuilds)
        if (b.sha256 == sha256) return &b;
    return nullptr;
}

}  // namespace qilin::game
