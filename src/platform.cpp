#include "platform.hpp"
#include "steam.hpp"

#include <shellapi.h>
#include <shobjidl.h>
#include <wrl/client.h>
#include <algorithm>
#include <memory>
#include <string_view>
#include <vector>
#include <stdexcept>
#include <system_error>

namespace pirates {
namespace {

constexpr wchar_t preferences[] = L"Software\\QilinRecomp\\PiratesCompatibility";

[[noreturn]] void report_error(const char* action, long code) {
    throw std::system_error(static_cast<int>(code), std::system_category(), action);
}

void check(HRESULT result, const char* action) {
    if (FAILED(result)) {
        report_error(action, result);
    }
}

std::wstring game_environment(const std::filesystem::path& executable, const std::wstring& dxvk_config) {
    if (dxvk_config.empty()) {
        return {};
    }

    const std::unique_ptr<wchar_t, decltype(&FreeEnvironmentStringsW)>
        inherited(GetEnvironmentStringsW(), FreeEnvironmentStringsW);
    if (!inherited) {
        report_error("Read the launcher environment", GetLastError());
    }

    std::vector<std::wstring> environment;
    std::wstring config = L"DXVK_CONFIG=";
    constexpr std::wstring_view key = L"DXVK_CONFIG=";
    for (auto current = inherited.get(); *current;) {
        const std::wstring_view variable(current);
        if (variable.size() >= key.size() && CompareStringOrdinal(
                current, static_cast<int>(key.size()), key.data(), static_cast<int>(key.size()), TRUE) == CSTR_EQUAL) {
            config.append(variable.substr(key.size()));
            config += L";[" + executable.filename().wstring() + L"];";
        } else {
            environment.emplace_back(variable);
        }
        current += variable.size() + 1;
    }
    environment.push_back(config + dxvk_config);
    std::ranges::sort(environment, [](const std::wstring& a, const std::wstring& b) {
        return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    });

    std::wstring block;
    for (const auto& variable : environment) {
        block += variable;
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

}

std::filesystem::path choose_path(HWND owner, bool folder, const wchar_t* label, const wchar_t* pattern) {
    Microsoft::WRL::ComPtr<IFileOpenDialog> dialog;
    check(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(dialog.GetAddressOf())), "Open file picker");

    FILEOPENDIALOGOPTIONS options = 0;
    check(dialog->GetOptions(&options), "Read file picker options");
    options |= FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_DONTADDTORECENT;
    if (folder) {
        options |= FOS_PICKFOLDERS;
    } else {
        options |= FOS_FILEMUSTEXIST;
    }
    check(dialog->SetOptions(options), "Set file picker options");
    if (label && pattern) {
        const COMDLG_FILTERSPEC filter{label, pattern};
        check(dialog->SetFileTypes(1, &filter), "Set file picker filter");
    }

    const HRESULT result = dialog->Show(owner);
    if (result == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
        return {};
    }
    check(result, "Choose file");

    Microsoft::WRL::ComPtr<IShellItem> item;
    check(dialog->GetResult(item.GetAddressOf()), "Get selected item");
    PWSTR raw_path = nullptr;
    check(item->GetDisplayName(SIGDN_FILESYSPATH, &raw_path), "Get selected path");
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> path(raw_path, CoTaskMemFree);
    return std::filesystem::path(path.get());
}

std::filesystem::path find_game(const std::filesystem::path& selected) {
    if (selected.empty()) {
        throw std::runtime_error("Select your Pirates! PC install folder or Pirates!.exe first.");
    }
    auto path = std::filesystem::absolute(selected);
    if (std::filesystem::is_directory(path)) {
        const auto installed_game = path / L"Pirates!.exe";
        if (!std::filesystem::is_regular_file(installed_game)) {
            if (const auto steam = find_steam_install(path)) {
                return std::filesystem::weakly_canonical(*steam);
            }
        }
        path = installed_game;
    }
    if (_wcsicmp(path.filename().c_str(), L"Pirates!.exe") != 0
        || !std::filesystem::is_regular_file(path)) {
        throw std::runtime_error("Pirates!.exe was not found. Select the installed PC game folder or executable.");
    }
    return std::filesystem::weakly_canonical(path);
}

void open_media(HWND window, const std::filesystem::path& path) {
    const auto extension = path.extension().wstring();
    const bool iso = _wcsicmp(extension.c_str(), L".iso") == 0;
    const bool zip = _wcsicmp(extension.c_str(), L".zip") == 0;
    if ((!iso && !zip) || !std::filesystem::is_regular_file(path)) {
        throw std::runtime_error("Choose a PC disc ISO or ZIP archive.");
    }
    SHELLEXECUTEINFOW action{};
    action.cbSize = sizeof(action);
    action.hwnd = window;
    action.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    action.lpVerb = iso ? L"mount" : L"open";
    action.lpFile = path.c_str();
    action.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&action)) {
        report_error(iso ? "Mount ISO using Windows" : "Open ZIP using Windows", GetLastError());
    }
}

PROCESS_INFORMATION start_game(const std::filesystem::path& executable, const std::wstring& dxvk_config) {
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    const auto directory = executable.parent_path();
    auto command = L"\"" + executable.wstring() + L"\"";
    auto environment = game_environment(executable, dxvk_config);
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE,
            environment.empty() ? 0 : CREATE_UNICODE_ENVIRONMENT,
            environment.empty() ? nullptr : environment.data(), directory.c_str(), &startup, &process)) {
        report_error("Start Pirates!", GetLastError());
    }
    CloseHandle(process.hThread);
    process.hThread = nullptr;
    return process;
}

std::wstring read_preference(const wchar_t* name) {
    DWORD bytes = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, preferences, name, RRF_RT_REG_SZ,
            nullptr, nullptr, &bytes) != ERROR_SUCCESS || bytes > 64 * 1024) {
        return {};
    }
    std::wstring result(bytes / sizeof(wchar_t), L'\0');
    if (RegGetValueW(HKEY_CURRENT_USER, preferences, name, RRF_RT_REG_SZ,
            nullptr, result.data(), &bytes) != ERROR_SUCCESS) {
        return {};
    }
    result.resize(wcslen(result.c_str()));
    return result;
}

void save_preference(const wchar_t* name, const std::wstring& value) {
    const auto bytes = static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t));
    const auto result = RegSetKeyValueW(HKEY_CURRENT_USER, preferences, name, REG_SZ, value.c_str(), bytes);
    if (result != ERROR_SUCCESS) {
        report_error("Save launcher preference", result);
    }
}

std::wstring widen(const char* message) {
    UINT encoding = CP_UTF8;
    int count = MultiByteToWideChar(encoding, MB_ERR_INVALID_CHARS, message, -1, nullptr, 0);
    if (count == 0) {
        encoding = CP_ACP;
        count = MultiByteToWideChar(encoding, 0, message, -1, nullptr, 0);
    }
    if (count == 0) {
        return L"Operation failed.";
    }
    std::wstring result(count, L'\0');
    MultiByteToWideChar(encoding, 0, message, -1, result.data(), count);
    result.pop_back();
    return result;
}

}
