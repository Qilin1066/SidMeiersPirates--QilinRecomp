#pragma once

#include <windows.h>
#include <filesystem>
#include <string>

namespace pirates {

std::filesystem::path choose_path(HWND window, bool folder,
    const wchar_t* label = nullptr, const wchar_t* pattern = nullptr);
std::filesystem::path find_game(const std::filesystem::path& selected);
void open_media(HWND window, const std::filesystem::path& path);
PROCESS_INFORMATION start_game(const std::filesystem::path& executable, const std::wstring& dxvk_config);
std::wstring read_preference(const wchar_t* name);
void save_preference(const wchar_t* name, const std::wstring& value);
std::wstring widen(const char* message);
std::wstring vulkan_status(bool& has_vulkan_13);

}
