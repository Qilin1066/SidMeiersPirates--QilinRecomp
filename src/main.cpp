#include "display.hpp"
#include "dxvk.hpp"
#include "fsr.hpp"
#include "graphics.hpp"
#include "platform.hpp"
#include "steam.hpp"

#include <objbase.h>
#include <shellapi.h>
#include <algorithm>
#include <cwchar>
#include <stdexcept>
#include <vector>

namespace {

using namespace pirates;
constexpr wchar_t title[] = L"Pirates! Compatibility Launcher";
constexpr UINT_PTR game_timer = 1;
constexpr int settings_hotkey = 1;

enum Control {
    source_edit = 100, source_file, source_folder, source_steam, source_media,
    config_edit, config_file, display_presets, display_width, display_height, display_mode,
    display_read, display_save, dxvk_edit, dxvk_file, dxvk_install, dxvk_remove,
    fsr_edit, fsr_file, fsr_start, fsr_auto, game_play, game_return, graphics_options
};

struct Launcher {
    HWND window{};
    HWND status_line{};
    HWND vulkan_line{};
    HWND play_button{};
    PROCESS_INFORMATION game{};
    bool hotkey_registered{};
    bool vulkan_available{};
    std::vector<Resolution> presets;
    std::filesystem::path suggested_config;

    ~Launcher() {
        if (game.hProcess) {
            CloseHandle(game.hProcess);
        }
    }

    HWND add(const wchar_t* type, const wchar_t* text, DWORD style, int id,
            int x, int y, int width, int height, DWORD ex_style = 0) const {
        const auto control = CreateWindowExW(ex_style, type, text, WS_CHILD | WS_VISIBLE | style,
            x, y, width, height, window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
            GetModuleHandleW(nullptr), nullptr);
        if (!control) {
            throw std::runtime_error("Could not create a launcher control.");
        }
        SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), FALSE);
        return control;
    }

    HWND button(const wchar_t* text, int id, int x, int y, int width) const {
        return add(L"BUTTON", text, WS_TABSTOP | BS_PUSHBUTTON, id, x, y, width, 25);
    }

    void label(const wchar_t* text, int x, int y, int width) const {
        add(L"STATIC", text, 0, 0, x, y, width, 20);
    }

    void edit(int id, int x, int y, int width, DWORD style = ES_AUTOHSCROLL) const {
        add(L"EDIT", L"", WS_TABSTOP | style, id, x, y, width, 23, WS_EX_CLIENTEDGE);
    }

    void group(const wchar_t* text, int y, int height) const {
        add(L"BUTTON", text, BS_GROUPBOX, 0, 14, y, 732, height);
    }

    void text(int id, const std::wstring& value) const {
        SetDlgItemTextW(window, id, value.c_str());
    }

    std::wstring text(int id) const {
        const HWND control = GetDlgItem(window, id);
        std::wstring value(GetWindowTextLengthW(control) + 1, L'\0');
        value.resize(GetWindowTextW(control, value.data(), static_cast<int>(value.size())));
        return value;
    }

    std::filesystem::path selected_source() const {
        auto value = text(source_edit);
        if (value.size() >= 2 && value.front() == L'"' && value.back() == L'"') {
            value = value.substr(1, value.size() - 2);
        }
        return value;
    }

    void accept_drop(HDROP drop) {
        const auto length = DragQueryFileW(drop, 0, nullptr, 0);
        if (!game.hProcess && length) {
            std::wstring path(length + 1, L'\0');
            path.resize(DragQueryFileW(drop, 0, path.data(), length + 1));
            text(source_edit, path);
        }
        DragFinish(drop);
        refresh_config_path();
    }

    void status(const std::wstring& value) const {
        SetWindowTextW(status_line, value.c_str());
    }

    void error(const std::exception& problem) const {
        const auto message = widen(problem.what());
        status(message);
        MessageBoxW(window, message.c_str(), title, MB_OK | MB_ICONERROR);
    }

    void initialize() {
        group(L"PC game source", 12, 106);
        label(L"Install folder, Pirates!.exe, ISO or ZIP", 27, 34, 680);
        edit(source_edit, 27, 54, 705);
        button(L"Browse file...", source_file, 27, 83, 115);
        button(L"Browse folder...", source_folder, 150, 83, 118);
        button(L"Find installed game", source_steam, 276, 83, 137);
        button(L"Open ISO or ZIP", source_media, 421, 83, 137);

        group(L"Game display settings", 127, 139);
        label(L"Config.ini", 27, 151, 65);
        edit(config_edit, 100, 147, 516);
        button(L"Browse...", config_file, 628, 146, 105);
        add(L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, display_presets, 27, 185, 253, 320);
        edit(display_width, 292, 185, 73, ES_NUMBER | ES_AUTOHSCROLL);
        label(L"x", 372, 189, 11);
        edit(display_height, 387, 185, 73, ES_NUMBER | ES_AUTOHSCROLL);
        const auto mode = add(L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST,
            display_mode, 474, 185, 143, 130);
        for (const auto value : {L"Keep display mode", L"Windowed", L"Fullscreen"}) {
            SendMessageW(mode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(value));
        }
        SendMessageW(mode, CB_SETCURSEL, 0, 0);
        button(L"Read config", display_read, 27, 226, 115);
        button(L"Save display settings", display_save, 150, 226, 156);
        label(L"4:3 preserves framing. Ultrawide can clip the HUD.", 319, 231, 410);

        group(L"Vulkan via DXVK", 275, 114);
        vulkan_line = add(L"STATIC", L"", 0, 0, 27, 297, 705, 20);
        edit(dxvk_edit, 27, 320, 588);
        button(L"Select DLL...", dxvk_file, 628, 319, 105);
        button(L"Install DXVK", dxvk_install, 27, 351, 115);
        button(L"Remove DXVK", dxvk_remove, 150, 351, 118);
        button(L"Graphics options...", graphics_options, 281, 351, 146);
        label(L"Use x32\\d3d9.dll from DXVK 2.6.2.", 440, 356, 280);

        group(L"AMD FSR via Magpie", 398, 115);
        label(L"Select Magpie.exe and use its FSR mode with the game in windowed mode.", 27, 420, 700);
        edit(fsr_edit, 27, 443, 588);
        button(L"Browse...", fsr_file, 628, 442, 105);
        button(L"Open Magpie", fsr_start, 27, 474, 115);
        add(L"BUTTON", L"Open Magpie when launching the game", BS_AUTOCHECKBOX | WS_TABSTOP,
            fsr_auto, 155, 474, 350, 25);

        play_button = button(L"Play Pirates!", game_play, 14, 528, 142);
        button(L"Return to game", game_return, 166, 528, 128);
        label(L"F1 opens these settings while the launched game has focus.", 309, 532, 420);
        status_line = add(L"STATIC", L"Choose a PC game source.", SS_NOPREFIX, 0, 14, 565, 732, 35);

        text(source_edit, read_preference(L"GameSource"));
        text(dxvk_edit, read_preference(L"DxvkSource"));
        text(fsr_edit, read_preference(L"MagpiePath"));
        CheckDlgButton(window, fsr_auto, read_preference(L"AutoMagpie") == L"1" ? BST_CHECKED : BST_UNCHECKED);
        text(config_edit, read_preference(L"GameConfigOverride"));
        refresh_presets();
        SetWindowTextW(vulkan_line, vulkan_status(vulkan_available).c_str());
        set_running(false);
        DragAcceptFiles(window, TRUE);

        int argc = 0;
        auto argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (argv && argc > 1) {
            text(source_edit, argv[1]);
        } else if (text(source_edit).empty()) {
            if (const auto installed = find_installed_game()) {
                text(source_edit, installed->wstring());
                status(L"Installed copy of Pirates! found.");
            }
        }
        if (argv) {
            LocalFree(argv);
        }
        try {
            refresh_config_path();
            update_display();
        } catch (const std::exception& problem) {
            status(widen(problem.what()));
        }
        if (!SetTimer(window, game_timer, 125, nullptr)) {
            throw std::runtime_error("Could not start the game monitor.");
        }
        SetFocus(play_button);
    }

    void refresh_presets() {
        const auto modes = display_modes(window);
        const HWND combo = GetDlgItem(window, display_presets);
        SendMessageW(combo, CB_RESETCONTENT, 0, 0);
        presets.clear();
        presets.push_back({});
        SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Custom or existing resolution"));

        const auto add_mode = [&](std::wstring name, Resolution size) {
            if (size.width == 0 || size.height == 0) {
                return;
            }
            name += std::to_wstring(size.width) + L" x " + std::to_wstring(size.height);
            SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(name.c_str()));
            presets.push_back(size);
        };
        if (modes.native) {
            add_mode(L"Monitor native  ", *modes.native);
        }
        if (!modes.native || modes.current != *modes.native) {
            add_mode(L"Current desktop  ", modes.current);
        }
        for (const auto resolution : {Resolution{800, 600}, Resolution{1024, 768},
                Resolution{1280, 960}, Resolution{1600, 1200}, Resolution{1920, 1440}}) {
            add_mode(L"4:3  ", resolution);
        }
        for (const auto resolution : {Resolution{2560, 1080}, Resolution{3440, 1440}, Resolution{5120, 2160}}) {
            if (std::ranges::find(presets, resolution) == presets.end()) {
                add_mode(L"Ultrawide  ", resolution);
            }
        }
        for (const auto resolution : modes.supported) {
            if (std::ranges::find(presets, resolution) == presets.end()) {
                add_mode(L"", resolution);
            }
        }
        SendMessageW(combo, CB_SETCURSEL, 0, 0);
    }

    void refresh_config_path() {
        const auto previous = suggested_config;
        std::filesystem::path game_executable;
        try {
            game_executable = find_game(selected_source());
        } catch (const std::exception&) {
            // Media may be selected before the user installs the game.
        }
        suggested_config = default_game_config(game_executable);
        const auto current = text(config_edit);
        if ((current.empty() || current == previous.wstring()) && current != suggested_config.wstring()) {
            text(config_edit, suggested_config.wstring());
            update_display();
        }
    }

    void update_display() {
        const auto options = read_game_display_settings(text(config_edit));
        text(display_width, options.resolution ? std::to_wstring(options.resolution->width) : L"");
        text(display_height, options.resolution ? std::to_wstring(options.resolution->height) : L"");
        const auto mode = options.fullscreen ? (*options.fullscreen ? 2 : 1) : 0;
        SendDlgItemMessageW(window, display_mode, CB_SETCURSEL, mode, 0);
        SendDlgItemMessageW(window, display_presets, CB_SETCURSEL, 0, 0);
    }

    void apply_preset() const {
        const auto index = SendDlgItemMessageW(window, display_presets, CB_GETCURSEL, 0, 0);
        if (index > 0 && static_cast<size_t>(index) < presets.size()) {
            text(display_width, std::to_wstring(presets[index].width));
            text(display_height, std::to_wstring(presets[index].height));
        }
    }

    void save_display() const {
        GameDisplaySettings options;
        const auto width = text(display_width);
        const auto height = text(display_height);
        if (!width.empty() || !height.empty()) {
            const auto valid_dimension = [](const std::wstring& value) {
                return !value.empty() && value.size() <= 5
                    && value.find_first_not_of(L"0123456789") == std::wstring::npos;
            };
            if (!valid_dimension(width) || !valid_dimension(height)) {
                throw std::runtime_error("Enter both width and height as positive whole numbers.");
            }
            options.resolution = Resolution{static_cast<unsigned>(std::stoul(width)),
                static_cast<unsigned>(std::stoul(height))};
        }
        const auto mode = SendDlgItemMessageW(window, display_mode, CB_GETCURSEL, 0, 0);
        if (mode == 1 || mode == 2) {
            options.fullscreen = mode == 2;
        }
        if (!options.resolution && !options.fullscreen) {
            throw std::runtime_error("Choose a resolution or display mode to save.");
        }
        const auto path = text(config_edit);
        write_game_display_settings(path, options);
        save_preference(L"GameConfigOverride", path == suggested_config.wstring() ? L"" : path);
        status(L"Display settings saved. Launch the game to apply them.");
    }

    void select(int id, bool folder, const wchar_t* label = nullptr, const wchar_t* pattern = nullptr) {
        const auto path = choose_path(window, folder, label, pattern);
        if (path.empty()) {
            return;
        }
        text(id, path.wstring());
        if (id == config_edit) {
            update_display();
        } else if (id == source_edit) {
            refresh_config_path();
        }
    }

    void change_dxvk(bool install) const {
        const auto directory = find_game(selected_source()).parent_path();
        const std::filesystem::path dll = text(dxvk_edit);
        if (install) {
            if (!vulkan_available) {
                throw std::runtime_error("A 32-bit Vulkan 1.3 GPU was not detected.");
            }
            if (is_dxvk_installed(directory)) {
                status(L"DXVK is already installed by this launcher.");
                return;
            }
            install_dxvk(directory, dll);
            save_preference(L"DxvkSource", dll.wstring());
            status(L"DXVK installed beside Pirates!.exe.");
        } else {
            remove_dxvk(directory, dll);
            status(L"Launcher-managed DXVK removed, if present.");
        }
    }

    void set_running(bool running) const {
        for (const auto id : {source_edit, source_file, source_folder, source_steam, source_media,
                config_edit, config_file, display_read, display_save, display_presets, display_width,
                display_height, display_mode, dxvk_install, dxvk_remove, game_play}) {
            EnableWindow(GetDlgItem(window, id), !running);
        }
        EnableWindow(GetDlgItem(window, game_return), running);
    }

    void open_upscaler() const {
        const auto path = text(fsr_edit);
        launch_magpie(path);
        save_preference(L"MagpiePath", path);
        status(L"Magpie opened. Apply its FSR scaling mode to the game window.");
    }

    void open_selected_media() const {
        const auto path = selected_source();
        open_media(window, path);
        save_preference(L"GameSource", path.wstring());
        status(L"Extract the ZIP or install from the disc, then select the installed game folder.");
    }

    void play() {
        if (game.hProcess) {
            return_to_game();
            return;
        }
        const auto source = selected_source();
        const auto extension = source.extension();
        if (_wcsicmp(extension.c_str(), L".zip") == 0 || _wcsicmp(extension.c_str(), L".iso") == 0) {
            open_selected_media();
            return;
        }
        const auto executable = find_game(source);
        const bool auto_magpie = IsDlgButtonChecked(window, fsr_auto) == BST_CHECKED;
        save_preference(L"GameSource", executable.wstring());
        save_preference(L"AutoMagpie", auto_magpie ? L"1" : L"0");
        if (auto_magpie) {
            open_upscaler();
        }
        game = start_game(executable, graphics_config());
        text(source_edit, executable.wstring());
        set_running(true);
        status(L"Game running. Press F1 with the game focused to open settings.");
        ShowWindow(window, SW_MINIMIZE);
    }

    bool foreground_is_game() const {
        DWORD process_id = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &process_id);
        return game.hProcess && process_id == game.dwProcessId;
    }

    void poll_game() {
        if (game.hProcess && WaitForSingleObject(game.hProcess, 0) == WAIT_OBJECT_0) {
            DWORD code = 0;
            GetExitCodeProcess(game.hProcess, &code);
            CloseHandle(game.hProcess);
            game = {};
            set_running(false);
            ShowWindow(window, SW_RESTORE);
            status(code == 0 ? L"Game exited." : L"Game exited with code " + std::to_wstring(code) + L".");
        }
        const bool want_hotkey = foreground_is_game();
        if (hotkey_registered && !want_hotkey) {
            UnregisterHotKey(window, settings_hotkey);
            hotkey_registered = false;
        } else if (want_hotkey && !hotkey_registered) {
            hotkey_registered = RegisterHotKey(window, settings_hotkey, MOD_NOREPEAT, VK_F1) != FALSE;
        }
    }

    void show_settings() {
        ShowWindow(window, SW_RESTORE);
        SetForegroundWindow(window);
        status(game.hProcess
            ? L"Graphics options can be saved now and take effect next launch."
            : L"Display and compatibility settings.");
    }

    void return_to_game() {
        if (!game.hProcess) {
            return;
        }
        struct Search {
            DWORD process_id;
            HWND result;
        } search{game.dwProcessId, nullptr};
        EnumWindows([](HWND candidate, LPARAM context) -> BOOL {
            auto& target = *reinterpret_cast<Search*>(context);
            DWORD process_id = 0;
            GetWindowThreadProcessId(candidate, &process_id);
            if (process_id == target.process_id && IsWindowVisible(candidate) && !GetWindow(candidate, GW_OWNER)) {
                target.result = candidate;
                return FALSE;
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&search));
        if (search.result) {
            if (IsIconic(search.result)) {
                ShowWindow(search.result, SW_RESTORE);
            }
            ShowWindow(window, SW_MINIMIZE);
            SetForegroundWindow(search.result);
        }
    }

    void command(int id, int notification) {
        if (id == display_presets && notification == CBN_SELCHANGE) {
            apply_preset();
            return;
        }
        if (id == source_edit && notification == EN_KILLFOCUS) {
            refresh_config_path();
            return;
        }
        if (notification != BN_CLICKED) {
            return;
        }
        switch (id) {
        case source_file: select(source_edit, false, L"PC executable, ISO or ZIP", L"*.exe;*.iso;*.zip"); break;
        case source_folder: select(source_edit, true); break;
        case source_steam:
            if (const auto installed = find_installed_game()) {
                text(source_edit, installed->wstring());
                refresh_config_path();
                status(L"Installed copy of Pirates! found.");
            } else {
                status(L"No Steam or GOG install of Pirates! was found on this PC. Use Browse folder... for the folder with Pirates!.exe, or Browse file... for it or your ISO or ZIP.");
            }
            break;
        case source_media: open_selected_media(); break;
        case config_file: select(config_edit, false, L"Game Config.ini", L"*.ini"); break;
        case display_read: update_display(); status(L"Read display settings from Config.ini."); break;
        case display_save: save_display(); break;
        case dxvk_file: select(dxvk_edit, false, L"Direct3D 9 DLL", L"d3d9.dll"); break;
        case dxvk_install: change_dxvk(true); break;
        case dxvk_remove: change_dxvk(false); break;
        case graphics_options:
            if (edit_graphics_options(window)) {
                status(L"Graphics options saved for the next DXVK launch.");
            }
            break;
        case fsr_file: select(fsr_edit, false, L"Magpie executable", L"Magpie.exe"); break;
        case fsr_start: open_upscaler(); break;
        case game_play: play(); break;
        case game_return: return_to_game(); break;
        default: break;
        }
    }
};

LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_NCCREATE) {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        auto* launcher = static_cast<Launcher*>(create->lpCreateParams);
        launcher->window = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(launcher));
    }
    auto* launcher = reinterpret_cast<Launcher*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (launcher) {
        try {
            switch (message) {
            case WM_CREATE: launcher->initialize(); return 0;
            case WM_COMMAND: launcher->command(LOWORD(wparam), HIWORD(wparam)); return 0;
            case WM_TIMER: if (wparam == game_timer) launcher->poll_game(); return 0;
            case WM_DROPFILES: launcher->accept_drop(reinterpret_cast<HDROP>(wparam)); return 0;
            case WM_DISPLAYCHANGE: launcher->refresh_presets(); return 0;
            case WM_HOTKEY: if (wparam == settings_hotkey && launcher->foreground_is_game()) launcher->show_settings(); return 0;
            case WM_DESTROY:
                KillTimer(window, game_timer);
                UnregisterHotKey(window, settings_hotkey);
                PostQuitMessage(0);
                return 0;
            default: break;
            }
        } catch (const std::exception& error) {
            launcher->error(error);
            return message == WM_CREATE ? -1 : 0;
        }
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    const HRESULT com_result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (FAILED(com_result)) {
        MessageBoxW(nullptr, L"Windows COM initialization failed.", title, MB_OK | MB_ICONERROR);
        return 1;
    }
    struct ComGuard { ~ComGuard() { CoUninitialize(); } } com_guard;

    WNDCLASSW type{};
    type.lpfnWndProc = window_proc;
    type.hInstance = instance;
    type.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    type.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    type.lpszClassName = L"QilinPiratesCompatibility";
    if (!RegisterClassW(&type)) {
        return 1;
    }
    constexpr DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT bounds{0, 0, 760, 605};
    AdjustWindowRectEx(&bounds, style, FALSE, WS_EX_CONTROLPARENT);

    Launcher launcher;
    const HWND window = CreateWindowExW(WS_EX_CONTROLPARENT, type.lpszClassName, title, style,
        CW_USEDEFAULT, CW_USEDEFAULT, bounds.right - bounds.left, bounds.bottom - bounds.top,
        nullptr, nullptr, instance, &launcher);
    if (!window) {
        return 1;
    }
    ShowWindow(window, show);
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (message.message == WM_KEYDOWN && message.wParam == VK_F1
            && (message.hwnd == window || IsChild(window, message.hwnd))) {
            launcher.show_settings();
            continue;
        }
        if (!IsDialogMessageW(window, &message)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    return static_cast<int>(message.wParam);
}
