#include "graphics.hpp"
#include "graphics_resource.h"
#include "platform.hpp"

#include <array>
#include <span>
#include <stdexcept>

namespace pirates {
namespace {

struct Choice {
    const wchar_t* title;
    const wchar_t* value;
};

constexpr Choice sync[]{{L"Default", nullptr}, {L"On", L"1"}, {L"Off", L"0"}};
constexpr Choice limit[]{{L"Default", nullptr}, {L"30 FPS", L"30"}, {L"45 FPS", L"45"},
    {L"60 FPS", L"60"}, {L"75 FPS", L"75"}, {L"120 FPS", L"120"}, {L"Disabled", L"-1"}};
constexpr Choice anisotropy[]{{L"Default", nullptr}, {L"Off", L"0"}, {L"2x", L"2"},
    {L"4x", L"4"}, {L"8x", L"8"}, {L"16x", L"16"}};
constexpr Choice msaa[]{{L"Default", nullptr}, {L"Off", L"0"}, {L"2x", L"2"},
    {L"4x", L"4"}, {L"8x", L"8"}};

struct Setting {
    int id;
    const wchar_t* key;
    std::span<const Choice> choices;
};

constexpr std::array settings{
    Setting{IDC_VSYNC, L"d3d9.presentInterval", sync},
    Setting{IDC_FRAME_LIMIT, L"d3d9.maxFrameRate", limit},
    Setting{IDC_ANISOTROPY, L"d3d9.samplerAnisotropy", anisotropy},
    Setting{IDC_MSAA, L"d3d9.forceSwapchainMSAA", msaa}
};
constexpr wchar_t preference[] = L"VulkanGraphics";

struct GraphicsOptions {
    std::array<size_t, settings.size()> selections{};
    bool fps_counter{};
};

GraphicsOptions read_graphics_options() {
    const auto value = read_preference(preference);
    GraphicsOptions options;
    if (value.size() == settings.size() + 1) {
        for (size_t i = 0; i < settings.size(); ++i) {
            const auto index = static_cast<size_t>(value[i] - L'0');
            if (index < settings[i].choices.size()) {
                options.selections[i] = index;
            }
        }
        options.fps_counter = value.back() == L'1';
    }
    return options;
}

void save_graphics_options(HWND dialog) {
    std::wstring value;
    for (const auto& setting : settings) {
        const auto index = SendDlgItemMessageW(dialog, setting.id, CB_GETCURSEL, 0, 0);
        value += index == CB_ERR ? L'0' : static_cast<wchar_t>(L'0' + index);
    }
    value += IsDlgButtonChecked(dialog, IDC_FPS_COUNTER) == BST_CHECKED ? L'1' : L'0';
    save_preference(preference, value);
}

INT_PTR CALLBACK graphics_dialog(HWND dialog, UINT message, WPARAM wparam, LPARAM) {
    try {
        if (message == WM_INITDIALOG) {
            const auto options = read_graphics_options();
            for (size_t i = 0; i < settings.size(); ++i) {
                const auto& setting = settings[i];
                for (const auto& choice : setting.choices) {
                    SendDlgItemMessageW(dialog, setting.id, CB_ADDSTRING, 0,
                        reinterpret_cast<LPARAM>(choice.title));
                }
                SendDlgItemMessageW(dialog, setting.id, CB_SETCURSEL, options.selections[i], 0);
            }
            CheckDlgButton(dialog, IDC_FPS_COUNTER, options.fps_counter ? BST_CHECKED : BST_UNCHECKED);
            return TRUE;
        }
        if (message != WM_COMMAND) {
            return FALSE;
        }
        switch (LOWORD(wparam)) {
        case IDOK:
            save_graphics_options(dialog);
            EndDialog(dialog, IDOK);
            return TRUE;
        case IDCANCEL:
            EndDialog(dialog, IDCANCEL);
            return TRUE;
        case IDC_DEFAULTS:
            for (const auto& setting : settings) {
                SendDlgItemMessageW(dialog, setting.id, CB_SETCURSEL, 0, 0);
            }
            CheckDlgButton(dialog, IDC_FPS_COUNTER, BST_UNCHECKED);
            return TRUE;
        default:
            return FALSE;
        }
    } catch (const std::exception& problem) {
        MessageBoxW(dialog, widen(problem.what()).c_str(), L"Vulkan graphics options", MB_OK | MB_ICONERROR);
        if (message == WM_INITDIALOG) {
            EndDialog(dialog, IDCANCEL);
        }
        return TRUE;
    }
}

}

bool edit_graphics_options(HWND owner) {
    const auto result = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_GRAPHICS),
        owner, graphics_dialog, 0);
    if (result == -1) {
        throw std::runtime_error("Could not open Vulkan graphics options.");
    }
    return result == IDOK;
}

std::wstring graphics_config() {
    const auto options = read_graphics_options();
    std::wstring config;
    for (size_t i = 0; i < settings.size(); ++i) {
        const auto& setting = settings[i];
        if (const auto value = setting.choices[options.selections[i]].value) {
            config += std::wstring(setting.key) + L" = " + value + L";";
        }
    }
    if (options.fps_counter) {
        config += L"dxvk.hud = fps;";
    }
    return config;
}

}
