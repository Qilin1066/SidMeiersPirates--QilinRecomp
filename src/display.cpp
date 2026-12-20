#include "display.hpp"

#include <shlobj.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <fstream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace pirates {
namespace {

std::optional<Resolution> preferred_mode(const wchar_t* device, DWORD orientation)
{
    constexpr UINT32 flags = QDC_ONLY_ACTIVE_PATHS;
    for (int attempt = 0; attempt < 3; ++attempt) {
        UINT32 path_count = 0;
        UINT32 mode_count = 0;
        if (GetDisplayConfigBufferSizes(flags, &path_count, &mode_count) != ERROR_SUCCESS)
            return std::nullopt;

        std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
        const LONG result = QueryDisplayConfig(flags, &path_count, paths.data(), &mode_count,
                                               modes.data(), nullptr);
        if (result == ERROR_INSUFFICIENT_BUFFER)
            continue;
        if (result != ERROR_SUCCESS)
            return std::nullopt;

        std::optional<Resolution> preferred;
        for (UINT32 index = 0; index < path_count; ++index) {
            const auto& path = paths[index];
            DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
            source.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(source),
                             path.sourceInfo.adapterId, path.sourceInfo.id};
            if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS ||
                std::wstring_view(source.viewGdiDeviceName) != device)
                continue;

            DISPLAYCONFIG_TARGET_PREFERRED_MODE target{};
            target.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_PREFERRED_MODE, sizeof(target),
                             path.targetInfo.adapterId, path.targetInfo.id};
            if (DisplayConfigGetDeviceInfo(&target.header) != ERROR_SUCCESS ||
                target.width == 0 || target.height == 0)
                return std::nullopt;

            Resolution candidate{target.width, target.height};
            if (orientation == DMDO_90 || orientation == DMDO_270)
                std::swap(candidate.width, candidate.height);
            if (preferred && *preferred != candidate)
                return std::nullopt;
            preferred = candidate;
        }
        return preferred;
    }
    return std::nullopt;
}

std::optional<std::string> load_config(const std::filesystem::path& path)
{
    if (!std::filesystem::exists(path))
        return std::nullopt;

    std::ifstream file(path, std::ios::binary);
    if (!file)
        throw std::runtime_error("Could not open the Pirates display configuration.");
    std::string contents{std::istreambuf_iterator<char>(file), {}};
    if (file.bad())
        throw std::runtime_error("Could not read the Pirates display configuration.");
    if (contents.find('\0') != std::string::npos || contents.starts_with("\xFF\xFE") ||
        contents.starts_with("\xFE\xFF"))
        throw std::runtime_error("The Pirates display configuration has an unsupported encoding.");
    return contents;
}

std::string_view trim(std::string_view text)
{
    const auto first = text.find_first_not_of(" \t\r");
    if (first == std::string_view::npos)
        return {};
    const auto last = text.find_last_not_of(" \t\r");
    return text.substr(first, last - first + 1);
}

bool same_ini_name(std::string_view left, std::string_view right)
{
    const auto lower = [](char value) {
        return 'A' <= value && value <= 'Z' ? static_cast<char>(value + ('a' - 'A')) : value;
    };
    return std::ranges::equal(left, right, {}, lower, lower);
}

struct ParsedSettings {
    std::optional<unsigned> width;
    std::optional<unsigned> height;
    std::optional<unsigned> fullscreen;
};

ParsedSettings process_config(std::string& contents, const GameDisplaySettings* updates)
{
    const auto initial = contents.starts_with("\xEF\xBB\xBF") ? 3U : 0U;
    const std::string_view newline = contents.find("\r\n") != std::string::npos ||
                                     contents.find('\n') == std::string::npos ? "\r\n" : "\n";
    const std::array keys{std::string_view("WindowWidth"), std::string_view("WindowHeight"),
                          std::string_view("Fullscreen")};
    ParsedSettings parsed;
    const std::array values{&parsed.width, &parsed.height, &parsed.fullscreen};
    std::array<std::optional<unsigned>, keys.size()> replacements{};
    if (updates && updates->resolution) {
        replacements[0] = updates->resolution->width;
        replacements[1] = updates->resolution->height;
    }
    if (updates && updates->fullscreen)
        replacements[2] = *updates->fullscreen ? 1U : 0U;

    std::array<bool, keys.size()> found{};
    bool in_user_settings = false;
    std::size_t insert_at = std::string::npos;
    for (std::size_t position = initial; position < contents.size();) {
        const auto next = contents.find('\n', position);
        auto line_end = next == std::string::npos ? contents.size() : next;
        if (line_end > position && contents[line_end - 1] == '\r')
            --line_end;
        const auto line = std::string_view(contents).substr(position, line_end - position);
        const auto data = trim(line.substr(0, line.find_first_of(";#")));
        const auto trimmed = trim(line);
        const auto bracket = trimmed.starts_with('[') ? trimmed.find(']') : std::string_view::npos;
        auto next_position = next == std::string::npos ? contents.size() : next + 1;
        if (bracket != std::string_view::npos) {
            in_user_settings = same_ini_name(trim(trimmed.substr(1, bracket - 1)), "User Settings");
        } else if (in_user_settings) {
            const auto equals = data.find('=');
            if (equals != std::string_view::npos) {
                const auto name = trim(data.substr(0, equals));
                const auto value = trim(data.substr(equals + 1));
                for (std::size_t index = 0; index < keys.size(); ++index) {
                    if (!same_ini_name(name, keys[index]))
                        continue;
                    found[index] = true;
                    if (!value.empty()) {
                        unsigned number = 0;
                        const char* end = value.data() + value.size();
                        const auto [stop, error] = std::from_chars(value.data(), end, number);
                        if (error == std::errc{} && stop == end)
                            *values[index] = number;
                        else
                            values[index]->reset();
                    } else {
                        values[index]->reset();
                    }
                    if (replacements[index]) {
                        const std::string digits = std::to_string(*replacements[index]);
                        const auto offset = static_cast<std::size_t>(
                            (value.empty() ? data.data() + equals + 1 : value.data()) - line.data());
                        contents.replace(position + offset, value.size(), digits);
                        next_position = next_position - value.size() + digits.size();
                    }
                    break;
                }
            }
        }
        if (in_user_settings)
            insert_at = next_position;
        position = next_position;
    }

    std::string missing;
    for (std::size_t index = 0; index < keys.size(); ++index) {
        if (replacements[index] && !found[index]) {
            missing += keys[index];
            missing += " = ";
            missing += std::to_string(*replacements[index]);
            missing += newline;
        }
    }
    if (!missing.empty()) {
        if (insert_at == std::string::npos) {
            insert_at = contents.size();
            missing.insert(0, std::string("[User Settings]") + std::string(newline));
        }
        if (insert_at > initial && contents[insert_at - 1] != '\n')
            missing.insert(0, newline);
        contents.insert(insert_at, missing);
    }
    return parsed;
}

void commit_config(const std::filesystem::path& path, const std::optional<std::string>& previous,
                   const std::string& contents)
{
    const auto parent = path.has_parent_path() ? path.parent_path() : std::filesystem::path(L".");
    std::filesystem::create_directories(parent);
    std::array<wchar_t, MAX_PATH> filename{};
    if (!GetTempFileNameW(parent.c_str(), L"qpr", 0, filename.data()))
        throw std::system_error(GetLastError(), std::system_category(),
                                "Could not create a temporary Pirates configuration");

    const std::filesystem::path temporary(filename.data());
    try {
        std::ofstream file(temporary, std::ios::binary);
        file.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        file.close();
        if (!file)
            throw std::runtime_error("Could not save the temporary Pirates configuration.");
        if (load_config(path) != previous)
            throw std::runtime_error("The Pirates configuration changed while saving. Try again.");

        const BOOL committed = previous
            ? ReplaceFileW(path.c_str(), temporary.c_str(), nullptr, 0, nullptr, nullptr)
            : MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH);
        if (!committed)
            throw std::system_error(GetLastError(), std::system_category(),
                                    "Could not save the Pirates display configuration");
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        throw;
    }
}

}

DisplayModes display_modes(HWND window)
{
    const HMONITOR monitor = window ? MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST)
                                    : MonitorFromPoint(POINT{}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info))
        throw std::runtime_error("Could not identify the active monitor.");

    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (!EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode))
        throw std::runtime_error("Could not read the active monitor's display mode.");

    DisplayModes result;
    result.current = {mode.dmPelsWidth, mode.dmPelsHeight};
    result.native = preferred_mode(info.szDevice, mode.dmDisplayOrientation);
    for (DWORD index = 0;; ++index) {
        mode = {};
        mode.dmSize = sizeof(mode);
        if (!EnumDisplaySettingsW(info.szDevice, index, &mode))
            break;
        if (mode.dmBitsPerPel >= 24 && mode.dmPelsWidth && mode.dmPelsHeight)
            result.supported.push_back({mode.dmPelsWidth, mode.dmPelsHeight});
    }
    result.supported.push_back(result.current);
    std::ranges::sort(result.supported);
    result.supported.erase(std::unique(result.supported.begin(), result.supported.end()),
                           result.supported.end());
    return result;
}

std::filesystem::path default_game_config(const std::filesystem::path& game_executable)
{
    PWSTR raw = nullptr;
    const HRESULT result = SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &raw);
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> documents(raw, CoTaskMemFree);
    if (FAILED(result) || !documents)
        throw std::runtime_error("Could not locate the Windows Documents folder.");

    const auto profiles = std::filesystem::path(documents.get()) / L"My Games";
    const auto game_directory = game_executable.parent_path();
    if (!game_directory.empty()
        && std::filesystem::is_regular_file(game_directory / L"goggame-1445250653.info")
        && !game_directory.filename().empty())
        return profiles / game_directory.filename() / L"Config.ini";

    const auto preferred = profiles / L"Sid Meier's Pirates!";
    const auto alternate = profiles / L"Sid Meier's Pirates";
    if (std::filesystem::exists(preferred / L"Config.ini"))
        return preferred / L"Config.ini";
    if (std::filesystem::exists(alternate / L"Config.ini"))
        return alternate / L"Config.ini";
    return preferred / L"Config.ini";
}

GameDisplaySettings read_game_display_settings(const std::filesystem::path& path)
{
    auto contents = load_config(path);
    if (!contents)
        return {};
    const auto values = process_config(*contents, nullptr);
    GameDisplaySettings result;
    if (values.width && values.height && *values.width != 0 && *values.height != 0)
        result.resolution = Resolution{*values.width, *values.height};
    if (values.fullscreen && *values.fullscreen <= 1)
        result.fullscreen = *values.fullscreen != 0;
    return result;
}

void write_game_display_settings(const std::filesystem::path& path,
                                 const GameDisplaySettings& settings)
{
    if (!settings.resolution && !settings.fullscreen)
        return;
    if (settings.resolution && (!settings.resolution->width || !settings.resolution->height))
        throw std::invalid_argument("Enter a positive width and height.");

    const auto previous = load_config(path);
    auto contents = previous.value_or("");
    process_config(contents, &settings);
    if (!previous || *previous != contents)
        commit_config(path, previous, contents);
}

}
