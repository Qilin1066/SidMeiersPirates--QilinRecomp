#include "steam.hpp"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace pirates {
namespace {

using std::filesystem::path;

struct VdfEntry {
    std::string key;
    std::optional<std::string> value;
    std::vector<VdfEntry> children;

    const VdfEntry* find(std::string_view name) const {
        const auto match = std::ranges::find_if(children, [name](const VdfEntry& entry) {
            return std::ranges::equal(entry.key, name, [](unsigned char left, unsigned char right) {
                return std::tolower(left) == std::tolower(right);
            });
        });
        return match == children.end() ? nullptr : &*match;
    }
};

class VdfReader {
public:
    explicit VdfReader(std::string_view text) : text_(text) {
        if (text_.starts_with("\xEF\xBB\xBF")) {
            text_.remove_prefix(3);
        }
    }

    std::optional<VdfEntry> read() {
        VdfEntry root;
        if (read_entries(root.children, 0)) {
            return root;
        }
        return std::nullopt;
    }

private:
    void skip_spacing() {
        while (!text_.empty()) {
            if (std::isspace(static_cast<unsigned char>(text_.front()))) {
                text_.remove_prefix(1);
            } else if (text_.starts_with("//")) {
                const auto end = text_.find('\n');
                text_.remove_prefix(end == std::string_view::npos ? text_.size() : end);
            } else {
                break;
            }
        }
    }

    std::optional<std::string> read_string() {
        if (text_.empty() || text_.starts_with('{') || text_.starts_with('}')) {
            return std::nullopt;
        }
        if (!text_.starts_with('"')) {
            const auto end = text_.find_first_of("\t\r\n {}\"");
            const auto token = text_.substr(0, end);
            text_.remove_prefix(token.size());
            return std::string(token);
        }

        text_.remove_prefix(1);
        std::string token;
        while (!text_.empty()) {
            char character = text_.front();
            text_.remove_prefix(1);
            if (character == '"') {
                return token;
            }
            if (character == '\\' && (text_.starts_with('\\') || text_.starts_with('"'))) {
                character = text_.front();
                text_.remove_prefix(1);
            }
            token.push_back(character);
        }
        return std::nullopt;
    }

    bool read_entries(std::vector<VdfEntry>& entries, unsigned depth) {
        if (depth > 16) {
            return false;
        }
        for (;;) {
            skip_spacing();
            if (text_.empty()) {
                return depth == 0;
            }
            if (text_.starts_with('}')) {
                text_.remove_prefix(1);
                return depth != 0;
            }

            auto key = read_string();
            if (!key) {
                return false;
            }
            VdfEntry entry;
            entry.key = std::move(*key);
            skip_spacing();
            if (text_.starts_with('{')) {
                text_.remove_prefix(1);
                if (!read_entries(entry.children, depth + 1)) {
                    return false;
                }
            } else {
                entry.value = read_string();
                if (!entry.value) {
                    return false;
                }
            }
            entries.push_back(std::move(entry));
        }
    }

    std::string_view text_;
};

std::optional<VdfEntry> read_vdf(const path& filename) {
    std::ifstream stream(filename, std::ios::binary | std::ios::ate);
    const auto size = stream.tellg();
    if (size < 0 || size > 8 * 1024 * 1024) {
        return std::nullopt;
    }
    std::string bytes(static_cast<std::size_t>(size), '\0');
    if (!stream.seekg(0).read(bytes.data(), static_cast<std::streamsize>(bytes.size()))) {
        return std::nullopt;
    }
    return VdfReader(bytes).read();
}

path vdf_path(const std::optional<std::string>& value) {
    if (!value || value->empty() || value->find('\0') != std::string::npos) {
        return {};
    }
    const auto size = static_cast<int>(value->size());
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value->data(), size,
                                            nullptr, 0);
    if (!length) {
        return {};
    }
    std::wstring decoded(length, L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value->data(), size,
                             decoded.data(), length)) {
        return {};
    }
    return path(decoded);
}

path registry_path(HKEY hive, const wchar_t* key, const wchar_t* name, DWORD view = 0) {
    const DWORD flags = RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | view;
    DWORD bytes = 0;
    if (RegGetValueW(hive, key, name, flags, nullptr, nullptr, &bytes) != ERROR_SUCCESS || !bytes) {
        return {};
    }
    std::wstring value((bytes + sizeof(wchar_t) - 1) / sizeof(wchar_t), L'\0');
    if (RegGetValueW(hive, key, name, flags, nullptr, value.data(), &bytes) != ERROR_SUCCESS) {
        return {};
    }
    return path(value.c_str());
}

path steam_registry_path(HKEY hive, const wchar_t* name, DWORD view = 0) {
    return registry_path(hive, L"Software\\Valve\\Steam", name, view);
}

path environment_path(const wchar_t* variable) {
    const DWORD size = GetEnvironmentVariableW(variable, nullptr, 0);
    if (!size) {
        return {};
    }
    std::wstring value(size, L'\0');
    const DWORD copied = GetEnvironmentVariableW(variable, value.data(), size);
    if (!copied || copied >= size) {
        return {};
    }
    value.resize(copied);
    return path(value);
}

path default_steam_path(const wchar_t* variable) {
    const DWORD size = GetEnvironmentVariableW(variable, nullptr, 0);
    if (!size) {
        return {};
    }
    std::wstring value(size, L'\0');
    const DWORD copied = GetEnvironmentVariableW(variable, value.data(), size);
    if (!copied || copied >= size) {
        return {};
    }
    value.resize(copied);
    return path(value) / L"Steam";
}

std::optional<path> find_in_library(const path& library) {
    if (!library.is_absolute()) {
        return std::nullopt;
    }
    const auto steamapps = library / L"steamapps";
    path install_dir = L"Sid Meier's Pirates!";
    if (const auto manifest = read_vdf(steamapps / L"appmanifest_3920.acf")) {
        if (const auto* app = manifest->find("AppState")) {
            if (const auto* entry = app->find("installdir")) {
                const auto dir = vdf_path(entry->value);
                if (!dir.empty() && dir.filename() == dir && dir != L"." && dir != L".."
                    && dir.native().find(L':') == std::wstring::npos) {
                    install_dir = dir;
                }
            }
        }
    }

    const auto executable = steamapps / L"common" / install_dir / L"Pirates!.exe";
    std::error_code error;
    if (std::filesystem::is_regular_file(executable, error)) {
        return executable;
    }
    return std::nullopt;
}

std::optional<path> find_in_libraries(const path& library_folders) {
    const auto file = read_vdf(library_folders);
    const auto* libraries = file ? file->find("libraryfolders") : nullptr;
    if (!libraries) {
        return std::nullopt;
    }
    for (const auto& entry : libraries->children) {
        if (entry.key.empty() || !std::ranges::all_of(entry.key, [](char digit) {
                return digit >= '0' && digit <= '9';
            })) {
            continue;
        }
        const auto* folder = entry.find("path");
        const auto library = vdf_path(folder ? folder->value : entry.value);
        if (auto executable = find_in_library(library)) {
            return executable;
        }
    }
    return std::nullopt;
}

}  // namespace

std::optional<std::filesystem::path> find_steam_install(const std::filesystem::path& location) {
    const auto root = std::filesystem::absolute(location);
    if (auto executable = find_in_library(root)) {
        return executable;
    }
    if (auto executable = find_in_libraries(root / L"steamapps" / L"libraryfolders.vdf")) {
        return executable;
    }
    if (auto executable = find_in_libraries(root / L"config" / L"libraryfolders.vdf")) {
        return executable;
    }
    if (auto executable = find_in_libraries(root / L"libraryfolders.vdf")) {
        return executable;
    }
    return std::nullopt;
}

std::optional<std::filesystem::path> find_steam_install() {
    const path candidates[]{
        steam_registry_path(HKEY_CURRENT_USER, L"SteamPath"),
        steam_registry_path(HKEY_LOCAL_MACHINE, L"InstallPath", RRF_SUBKEY_WOW6432KEY),
        steam_registry_path(HKEY_LOCAL_MACHINE, L"InstallPath", RRF_SUBKEY_WOW6464KEY),
        default_steam_path(L"ProgramFiles(x86)"),
        default_steam_path(L"ProgramFiles"),
    };
    for (const auto& steam : candidates) {
        if (!steam.is_absolute()) {
            continue;
        }
        if (auto executable = find_steam_install(steam)) {
            return executable;
        }
    }
    return std::nullopt;
}

std::optional<std::filesystem::path> find_gog_install() {
    // GOG's installer and GOG Galaxy register the game under its product ID (the same ID as the
    // goggame-1445250653 files in the folder), with its folder as "path".
    constexpr wchar_t key[] = L"Software\\GOG.com\\Games\\1445250653";
    std::vector<path> candidates{
        registry_path(HKEY_LOCAL_MACHINE, key, L"path", RRF_SUBKEY_WOW6432KEY),
        registry_path(HKEY_LOCAL_MACHINE, key, L"path", RRF_SUBKEY_WOW6464KEY),
        registry_path(HKEY_CURRENT_USER, key, L"path"),
    };
    // The installers' default folders, for a copy whose registration is gone (a reinstalled Windows).
    for (const auto* variable : {L"ProgramFiles(x86)", L"ProgramFiles"}) {
        if (const auto base = environment_path(variable); !base.empty()) {
            candidates.push_back(base / L"GOG Galaxy" / L"Games" / L"Sid Meier's Pirates!");
            candidates.push_back(base / L"GOG.com" / L"Sid Meier's Pirates!");
        }
    }
    if (const auto drive = environment_path(L"SystemDrive"); !drive.empty()) {
        candidates.push_back(drive / L"GOG Games" / L"Sid Meier's Pirates!");
    }
    for (const auto& folder : candidates) {
        if (!folder.is_absolute()) {
            continue;
        }
        const auto executable = folder / L"Pirates!.exe";
        std::error_code error;
        if (std::filesystem::is_regular_file(executable, error)) {
            return executable;
        }
    }
    return std::nullopt;
}

std::optional<std::filesystem::path> find_installed_game() {
    if (auto executable = find_steam_install()) {
        return executable;
    }
    return find_gog_install();
}

}  // namespace pirates
