#include "menu.hpp"

#include "file_store.hpp"

#include <array>
#include <SDL3/SDL.h>

#include <algorithm>
#include <cfloat>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <system_error>
#include <thread>
#include <bit>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "audio_out.hpp"
#include "file_time.hpp"
#include "file_worker.hpp"
#include "device_lost.hpp"
#include "gfx.hpp"
#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_vulkan.h"
#include "input.hpp"
#include "menu_keys.hpp"
#include "menu_language.hpp"
#include "menu_layout.hpp"
#include "menu_rest.hpp"
#include "menu_widgets.hpp"
#include "mute_button.hpp"
#include "pad_words.hpp"
#include "path.hpp"
#include "phone.hpp"
#include "quick_choice.hpp"
#include "refused_text.hpp"
#include "career_story.hpp"
#include "jpeg.hpp"
#include "photo_dress.hpp"
#include "picture_words.hpp"
#include "screenshot_name.hpp"
#include "text_size.hpp"
#include "turned_draw.hpp"
#include "window.hpp"
#include "log.hpp"

#ifndef QILIN_VERSION
#define QILIN_VERSION "?"
#endif

namespace qilin::ui {

namespace ImGui = qilin::widgets;  // (each text shown is said in the menu's language)

namespace {

// A key as the player's keyboard layout names it: the settings keep SDL's
// scancode names (the key's place on a US keyboard), which on AZERTY or
// QWERTZ name another key than the one written on it (AZERTY's A key
// was shown as "Q"). In the menu's language ("Space" is "Leertaste").
std::string key_label(const std::string& scancode_name) {
    const auto said = [](const std::string& name) { return text::key_words(text::g_language.load(std::memory_order_relaxed), name); };
    if (platform::press_named(scancode_name) >= platform::kPressMouseLeft) return text::say(scancode_name);
    const SDL_Scancode scancode = SDL_GetScancodeFromName(scancode_name.c_str());
    if (scancode == SDL_SCANCODE_UNKNOWN) return said(scancode_name);
    const char* name = SDL_GetKeyName(SDL_GetKeyFromScancode(scancode, SDL_KMOD_NONE, false));
    if (!name || !*name) return said(scancode_name);
    // A letter the menu's font doesn't have (a Russian or Greek layout's: all
    // of them were "?"): the key's place on a US keyboard instead.
    if (const auto& fonts = ImGui::GetIO().Fonts->Fonts; !fonts.empty()) {
        const char* p = name;
        while (const Uint32 c = SDL_StepUTF8(&p, nullptr))
            if (c > 0xFFFF || !fonts[0]->IsGlyphInFont(ImWchar(c))) return said(scancode_name);
    }
    return said(name);
}

// The next item on the last one's line if `width` more fits there, else on
// the next line (it ran off the right of a narrow window).
void beside(float width) {
    const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    if (ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x + width <= right) ImGui::SameLine();
}
float button_width(const char* label) { return ImGui::width_of(label) + 2 * ImGui::GetStyle().FramePadding.x; }
// A radio button's or checkbox's: its square and its label.
float box_width(const char* label) { return ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x + ImGui::width_of(label); }

// Greyed text, wrapped at the window's edge.
void dim(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}
// The same about the item before, beside it where it fits.
void dim_beside(const char* text) {
    beside(ImGui::CalcTextSize(text).x);
    dim(text);
}
void warn(const std::string& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 0.85f, 0.4f, 1));
    ImGui::TextWrapped("%s", text.c_str());
    ImGui::PopStyleColor();
}

VkFormat g_format = VK_FORMAT_UNDEFINED;  // the window's, which ImGui's pipeline info points at while it lives

void check_vk(VkResult r) {
    if (r == VK_SUCCESS) return;
    qilin::log_error("qilin: Vulkan error %d in the settings menu\n", int(r));
    gfx::overlay_failed(int(r));
}

constexpr const char* kHint = "F1 (controller: Back + Start): settings";
#if defined(QILIN_MENU_HANDHELD)
constexpr const char* kCloseLabel = "Close";
constexpr const char* kDisplayDefaults = "Every setting on this page goes back to its default.";
#else
constexpr const char* kCloseLabel = "Close (Esc)";
constexpr const char* kDisplayDefaults = "Every setting on this page but full screen goes back to its default.";
#endif
constexpr const char* kTouchHint = "Touch the screen for the controls; the cog at the top opens the settings (controller: Back + Start)";

// The controller's own control (in the Xbox layout) a button is, or -1.
int pad_control(int button) {
    using namespace platform;
    switch (button) {
        case SDL_GAMEPAD_BUTTON_SOUTH: return kCtlA;
        case SDL_GAMEPAD_BUTTON_EAST: return kCtlB;
        case SDL_GAMEPAD_BUTTON_WEST: return kCtlX;
        case SDL_GAMEPAD_BUTTON_NORTH: return kCtlY;
        case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return kCtlBlack;
        case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return kCtlWhite;
        case SDL_GAMEPAD_BUTTON_START: return kCtlStart;
        case SDL_GAMEPAD_BUTTON_BACK: return kCtlBack;
        case SDL_GAMEPAD_BUTTON_DPAD_UP: return kCtlUp;
        case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return kCtlDown;
        case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return kCtlLeft;
        case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return kCtlRight;
        case SDL_GAMEPAD_BUTTON_LEFT_STICK: return kCtlLeftThumb;
        case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return kCtlRightThumb;
        case SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1: return kExtraPaddle1;
        case SDL_GAMEPAD_BUTTON_LEFT_PADDLE1: return kExtraPaddle2;
        case SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2: return kExtraPaddle3;
        case SDL_GAMEPAD_BUTTON_LEFT_PADDLE2: return kExtraPaddle4;
        case SDL_GAMEPAD_BUTTON_TOUCHPAD: return kExtraTouchpad;
        case SDL_GAMEPAD_BUTTON_MISC1: return kExtraMisc;
        default: return -1;
    }
}

// The same for an axis pushed one way (SDL's sticks are positive right and down), or -1.
int pad_control(int axis, bool positive) {
    using namespace platform;
    switch (axis) {
        case SDL_GAMEPAD_AXIS_LEFTX: return positive ? kCtlLeftStickRight : kCtlLeftStickLeft;
        case SDL_GAMEPAD_AXIS_LEFTY: return positive ? kCtlLeftStickDown : kCtlLeftStickUp;
        case SDL_GAMEPAD_AXIS_RIGHTX: return positive ? kCtlRightStickRight : kCtlRightStickLeft;
        case SDL_GAMEPAD_AXIS_RIGHTY: return positive ? kCtlRightStickDown : kCtlRightStickUp;
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: return positive ? int(kCtlLeftTrigger) : -1;
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: return positive ? int(kCtlRightTrigger) : -1;
        default: return -1;
    }
}

const char* pad_label(platform::Control c) {
    // (The first four letters: what the player's own controller has there.)
    const std::array kFaces{platform::kCtlA, platform::kCtlB, platform::kCtlX, platform::kCtlY};
    if (const auto* words = qilin::text::g_buttons.load(std::memory_order_relaxed))
        for (std::size_t i = 0; i < kFaces.size(); ++i)
            if (c == kFaces[i] && words->faces[i]) return words->faces[i];
    return platform::pad_input_label(c);
}

#if !defined(QILIN_MENU_HANDHELD)
// A folder as an address the system opens (in its file manager).
std::string folder_url(const std::filesystem::path& folder) {
    std::error_code ec;
    const std::filesystem::path whole = std::filesystem::absolute(folder, ec);
    const std::u8string path = (ec ? folder : whole).generic_u8string();
    std::string url = path.starts_with(u8'/') ? "file://" : "file:///";
    for (const char8_t ch : path) {
        const uint8_t c = uint8_t(ch);
        if (c < 128 && (std::isalnum(c) || std::string_view("/:._-~").contains(char(c)))) {
            url += char(c);
        } else {
            char hex[4];
            std::snprintf(hex, sizeof hex, "%%%02X", unsigned(c));
            url += hex;
        }
    }
    return url;
}
#endif

// Any open controller's button held, or stick or trigger pushed (beyond where ImGui's own navigation starts).
bool pad_held() {
    int count = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&count);
    bool held = false;
    for (int i = 0; ids && i < count && !held; ++i) {
        SDL_Gamepad* pad = SDL_GetGamepadFromID(ids[i]);
        if (!pad) continue;
        for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT && !held; ++b) held = SDL_GetGamepadButton(pad, SDL_GamepadButton(b));
        for (int a = 0; a < SDL_GAMEPAD_AXIS_COUNT && !held; ++a) {
            const int v = SDL_GetGamepadAxis(pad, SDL_GamepadAxis(a));
            held = (a == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || a == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) ? v > 3000 : (v > 8000 || v < -8000);
        }
    }
    SDL_free(ids);
    return held;
}

// The screen's scale in the window's own units (macOS's points have it already).
// (`screen_scale`: the preview's, in place of the screen's own.)
float shown_scale(SDL_Window* window, float screen_scale) {
    const float shown = SDL_GetWindowDisplayScale(window), density = SDL_GetWindowPixelDensity(window);
    return screen_scale > 0 ? screen_scale : shown > 0 && density > 0 ? shown / density : 1.0f;
}

// The menu's look at a scale of ImGui's own. `fingers`: rows a finger can hit.
void high_contrast(ImGuiStyle& style) {
    const ImVec4 black(0, 0, 0, 1), white(1, 1, 1, 1), yellow(1, 1, 0, 1), blue(0, 0.2f, 0.75f, 1);
    const auto set = [&](const ImVec4& to, std::initializer_list<ImGuiCol> what) {
        for (const ImGuiCol each : what) style.Colors[each] = to;
    };
    set(black, {ImGuiCol_WindowBg, ImGuiCol_PopupBg, ImGuiCol_FrameBg, ImGuiCol_Button, ImGuiCol_Tab, ImGuiCol_TabDimmed, ImGuiCol_ScrollbarBg, ImGuiCol_TableRowBg,
                ImGuiCol_TableRowBgAlt, ImGuiCol_TitleBg, ImGuiCol_TitleBgActive});
    set(white, {ImGuiCol_Text, ImGuiCol_TextDisabled, ImGuiCol_Border, ImGuiCol_Separator, ImGuiCol_ScrollbarGrab, ImGuiCol_ScrollbarGrabHovered,
                ImGuiCol_ScrollbarGrabActive, ImGuiCol_TableBorderLight, ImGuiCol_TableBorderStrong});
    set(yellow, {ImGuiCol_CheckMark, ImGuiCol_NavCursor, ImGuiCol_PlotLines, ImGuiCol_TabSelectedOverline});
    set(ImVec4(0.1f, 0.35f, 1, 1), {ImGuiCol_SliderGrab, ImGuiCol_SliderGrabActive});  // (its value is written over it, in white)
    set(blue, {ImGuiCol_FrameBgHovered, ImGuiCol_FrameBgActive, ImGuiCol_ButtonHovered, ImGuiCol_ButtonActive, ImGuiCol_Header, ImGuiCol_HeaderHovered,
               ImGuiCol_HeaderActive, ImGuiCol_TabHovered, ImGuiCol_TabSelected, ImGuiCol_TabDimmedSelected, ImGuiCol_TableHeaderBg});
    style.FrameBorderSize = 1, style.TabBorderSize = 1;
}
void set_menu_scale(float scale, bool fingers = false, bool contrast = false) {
    auto& current = ImGui::GetStyle();
    if (current.FontScaleMain == scale && (current.TouchExtraPadding.y > 0) == fingers && (current.FrameBorderSize > 0) == contrast) return;
    ImGuiStyle style;
    ImGui::StyleColorsDark(&style);
    if (fingers) {
        style.FramePadding = ImVec2(9, 10);
        style.ItemSpacing = ImVec2(9, 8);
        style.TouchExtraPadding = ImVec2(4, 4);
        style.GrabMinSize = 26;
        style.ScrollbarSize = 18;
    }
    if (contrast) high_contrast(style);
    style.ScaleAllSizes(scale);
    style.FontScaleMain = scale;
    current = style;
}
void apply_menu_size(SDL_Window* window, uint32_t percent, float screen_scale = 0, bool fingers = false, bool contrast = false) {
    int width = 0, height = 0;
    if (!SDL_GetWindowSize(window, &width, &height) || width <= 0 || height <= 0) return;
    set_menu_scale(menu_scale(width, height, shown_scale(window, screen_scale), uint32_t(std::lround(float(percent) * platform::system_text_size()))), fingers, contrast);
}

// Ctrl and a key. On a Mac, where Dear ImGui takes Cmd for Ctrl and the other way round, either of them.
bool ctrl_and(ImGuiKey key) {
    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | key)) return true;
    return ImGui::GetIO().ConfigMacOSXBehaviors && ImGui::IsKeyChordPressed(ImGuiMod_Super | key);
}
}  // namespace

void choose_language(uint32_t setting) { qilin::text::choose_language(setting); }

Menu::Menu(platform::Window& window, gfx::Renderer& renderer, platform::Settings& settings, std::filesystem::path folder,
           std::function<void(const platform::Settings&)> apply, const GameHooks& hooks, platform::Input* input, platform::GameInput* game,
           std::string game_title)
    : input_(input), window_(window), renderer_(renderer), s_(settings), folder_(std::move(folder)), apply_(std::move(apply)),
      game_title_(std::move(game_title)), hooks_(hooks), game_(game) {
    qilin::text::choose_language(s_.menu_language);
    window_full_ = window_.fullscreen();
    menu_size_ = s_.menu_size;
    gfx::Overlay o;
    if (!renderer_.overlay(o)) return;
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;  // no layout file: the settings are pirates.ini
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    apply_menu_size(window_.sdl(), s_.menu_size);
    if (touch_device_) phone();
    if (!ImGui_ImplSDL3_InitForVulkan(window_.sdl())) return;
    // Every controller works the menu, not only the first one SDL lists
    // (which can be a virtual pad, or a wheel's base).
    ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_AutoAll);
    sdl_backend_ = true;
    if (!start_drawing(o)) return;
    ok_ = true;
    if (input_) input_->set_chord_filter([this](uint32_t id, unsigned physical) { return game_buttons(id, physical); });
    if (std::exchange(s_.first_start, false)) {
        hint_until_ = SDL_GetTicks() + 10000;
#if !defined(QILIN_MENU_HANDHELD)
        if (hooks_.welcome) toggle(), welcome_ = true;
#endif
    }
    if (!s_.trouble.empty()) banner(std::exchange(s_.trouble, {}));
    if (s_.unread) told_unread_ = true, banner("The settings file couldn't be read at the start: changes last until the game is closed.");
    if (s_.muted) banner("The sound is off: Mute on the menu's Game page brings it back.", "sound");
}

bool Menu::start_drawing(const gfx::Overlay& o) {
    g_format = VkFormat(o.format);
    ImGui_ImplVulkan_InitInfo info{};
    info.ApiVersion = VK_API_VERSION_1_3;
    info.Instance = static_cast<VkInstance>(o.instance);
    info.PhysicalDevice = static_cast<VkPhysicalDevice>(o.physical_device);
    info.Device = static_cast<VkDevice>(o.device);
    info.QueueFamily = o.queue_family;
    info.Queue = static_cast<VkQueue>(o.queue);
    info.PipelineCache = static_cast<VkPipelineCache>(o.pipeline_cache);  // (the game's own, on disk: the menu's shaders are compiled once)
    info.DescriptorPoolSize = IMGUI_IMPL_VULKAN_MINIMUM_SAMPLED_IMAGE_POOL_SIZE;
    info.MinImageCount = std::max<uint32_t>(2, o.min_images);
    info.ImageCount = std::max(info.MinImageCount, o.images);
    info.UseDynamicRendering = true;
    info.PipelineInfoMain.PipelineRenderingCreateInfo = VkPipelineRenderingCreateInfo{};
    info.PipelineInfoMain.PipelineRenderingCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    info.PipelineInfoMain.PipelineRenderingCreateInfo.colorAttachmentCount = 1;
    info.PipelineInfoMain.PipelineRenderingCreateInfo.pColorAttachmentFormats = &g_format;
    info.CheckVkResultFn = check_vk;
    vulkan_backend_ = ImGui_ImplVulkan_Init(&info);
    return vulkan_backend_;
}

// ImGui's textures are made again from its own copy of their texels: its
// backend marks them as wanted as it lets them go.
void Menu::let_go() {
    if (!ok_ || gone_) return;
    renderer_.set_overlay({});
    renderer_.finish_overlay();
    drawing_ = textures_waiting_ = false;
    if (vulkan_backend_) ImGui_ImplVulkan_Shutdown();
    vulkan_backend_ = false;
    gone_ = true;
}
bool Menu::take_up() {
    gfx::Overlay o;
    if (!gone_ || !renderer_.overlay(o) || !start_drawing(o)) return false;
    gone_ = false;
    return true;
}
void Menu::card_back(bool another) {
    const char* const said = another ? "The graphics card stopped or is gone: another one draws now, and the game goes on where it was."
                                     : "The graphics card stopped and was started again: the game goes on where it was. If it happens often, update its driver.";
#if !defined(QILIN_MENU_HANDHELD)
    if (ok_ && !open_ && s_.pause_asleep) {
        toggle();
        pause_why_ = said;
        return;
    }
#endif
    banner(said);
}
void Menu::card_changed() { banner("This screen is on another graphics card: that one draws the game now."); }

Menu::~Menu() {
    if (input_) input_->set_chord_filter({});
    renderer_.set_overlay({});
    if (vulkan_backend_) {
        gfx::Overlay o;
        if (renderer_.overlay(o)) vkDeviceWaitIdle(static_cast<VkDevice>(o.device));
        ImGui_ImplVulkan_Shutdown();
    }
    if (sdl_backend_) ImGui_ImplSDL3_Shutdown();
    if (ImGui::GetCurrentContext()) ImGui::DestroyContext();
}

void Menu::changed() {
    if (apply_) apply_(s_);
}

// Back and Start together open the menu; the game sees neither of them then
// (MenuShortcut).
bool Menu::shortcut(uint32_t id, bool start, bool down, bool allowed) {
    const std::lock_guard lock(shortcut_mutex_);
    return menu_shortcut_.button(id, start, down, open_, allowed, SDL_GetTicks());
}

unsigned Menu::game_buttons(uint32_t id, unsigned physical) {
    // One read through Windows' XInput is looked at here once a frame
    // (direct_pads): a press not seen there yet waits for that.
    if (id >= platform::Input::kDirectId && id - platform::Input::kDirectId < direct_.size()) {
        const uint16_t seen = direct_[id - platform::Input::kDirectId].buttons;
        physical &= ((seen & platform::kPadBack) ? unsigned(MenuShortcut::kBack) : 0u) | ((seen & platform::kPadStart) ? unsigned(MenuShortcut::kStart) : 0u);
    }
    const std::lock_guard lock(shortcut_mutex_);
    return menu_shortcut_.game_buttons(id, physical, SDL_GetTicks());
}

bool Menu::handle(const SDL_Event& e) {
    if (!ok_) return false;
    if (open_ && stirs(e, trying_pads_)) used_at_ = SDL_GetTicks();
    // (Something done in the menu. Not a controller's button: the one that wakes it comes with it.)
    if (e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_WHEEL || e.type == SDL_EVENT_FINGER_DOWN) came_for_pad_ = false;
    if (open_ && arranging_ && arrange(e)) return true;
    if (e.type == SDL_EVENT_LOCALE_CHANGED && s_.menu_language == 0) qilin::text::choose_language(0);
    if (!open_ && name_keys_.shown() && name_keys_event(e)) return true;
#if defined(__ANDROID__)
    // The system's Back, which the window keeps from ending the game
    // (window.cpp), opens the menu, and is Esc in it: it closes it, leaves a
    // list or a question, and gives up a binding.
    if ((e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP) && e.key.key == SDLK_AC_BACK) {
        SDL_Event esc = e;
        if (open_) esc.key.key = SDLK_ESCAPE, esc.key.scancode = SDL_SCANCODE_ESCAPE;
        else esc.key.key = SDLK_F1, esc.key.scancode = SDL_SCANCODE_F1;
        return handle(esc);
    }
#endif
#if defined(__APPLE__)
    // The Mac's key for an app's settings, Cmd with a comma: F1 there is the screen's brightness, and an iPad's keyboard
    // may have none.
    if (e.type == SDL_EVENT_KEY_DOWN && e.key.key == SDLK_COMMA && (e.key.mod & SDL_KMOD_GUI) && capture_ < 0) {
        if (!e.key.repeat) toggle();
        return true;
    }
#endif
    switch (e.type) {
        case SDL_EVENT_FINGER_DOWN:
        case SDL_EVENT_FINGER_MOTION:
        case SDL_EVENT_FINGER_UP:
        case SDL_EVENT_FINGER_CANCELED: return finger(e);
        // (SDL gives a finger as the mouse too: it would press everything twice.)
        case SDL_EVENT_MOUSE_MOTION:
            if (e.motion.which == SDL_TOUCH_MOUSEID) return open_;
            if (e.motion.which != SDL_PEN_MOUSEID) touch_.away();
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
            if (e.button.which == SDL_TOUCH_MOUSEID) return open_;
            break;
        case SDL_EVENT_KEY_DOWN:  // (not a phone's volume or its like)
            if (e.key.scancode >= SDL_SCANCODE_A && e.key.scancode <= SDL_SCANCODE_KP_PERIOD) touch_.away();
            [[fallthrough]];
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN: touch_last_ = false; break;
        default: break;
    }
    const bool lost_focus = e.type == SDL_EVENT_WINDOW_FOCUS_LOST || e.type == SDL_EVENT_WILL_ENTER_BACKGROUND ||
                            e.type == SDL_EVENT_DID_ENTER_BACKGROUND;
    if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST) away_ = true;
    else if (e.type == SDL_EVENT_WINDOW_FOCUS_GAINED) away_ = false;
    if (lost_focus) {
        {
            const std::lock_guard lock(shortcut_mutex_);
            menu_shortcut_.clear();
        }
        preview_input_.clear();
        touch_.release();
        menu_touch_.cancel();
        if (input_) input_->set_touch({});
    }
    const bool sync_backend = e.type == SDL_EVENT_MOUSE_BUTTON_UP || e.type == SDL_EVENT_WINDOW_MOUSE_ENTER ||
                              e.type == SDL_EVENT_WINDOW_MOUSE_LEAVE || e.type == SDL_EVENT_WINDOW_FOCUS_GAINED ||
                              e.type == SDL_EVENT_WINDOW_FOCUS_LOST;
    if (sync_backend) ImGui_ImplSDL3_ProcessEvent(&e);
    if (e.type == SDL_EVENT_WILL_ENTER_BACKGROUND || e.type == SDL_EVENT_DID_ENTER_BACKGROUND)
        ImGui::GetIO().AddFocusEvent(false);
    if (e.type == SDL_EVENT_GAMEPAD_REMOVED || e.type == SDL_EVENT_GAMEPAD_REMAPPED) {
        const std::lock_guard lock(shortcut_mutex_);
        menu_shortcut_.remove(e.gdevice.which);
    }

    bool pad_shortcut = false;
    if ((e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e.type == SDL_EVENT_GAMEPAD_BUTTON_UP) &&
        (e.gbutton.button == SDL_GAMEPAD_BUTTON_BACK || e.gbutton.button == SDL_GAMEPAD_BUTTON_START)) {
        pad_shortcut = shortcut(e.gbutton.which, e.gbutton.button == SDL_GAMEPAD_BUTTON_START, e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN,
                                !peek_ && !preview_input_.waiting() && capture_ < 0 && !trying_pads_);
    }
    if (capture_ >= 0 && lost_focus) {
        capture_ = -1;
        note_ = "Binding cancelled: the window lost focus.";
    }
    const auto preview_event = preview_input_.update(e, peek_);
    if (preview_event.reveal) {
        peek_ = false;
        auto& io = ImGui::GetIO();
        io.ClearEventsQueue();
        io.ClearInputKeys();
        io.ClearInputMouse();
    }
    if (preview_event.consume) return true;
    if (pause_pressed(e) || trade_pressed(e) || access_pressed(e) || picture_key(e)) return true;
    if (mute_pressed(e) && !(e.type == SDL_EVENT_KEY_DOWN && platform::key_reserved(s_.mute_key))) {  // (F1 written there by hand kept the menu shut)
        mute(!s_.muted);
        return true;
    }
    if (screenshot_pressed(e)) {
        screenshot_wanted_ = true;
        return true;
    }
    controller_news(e);
    // A stick or trigger counts once as it passes half way, not for as long as it's held there.
    int axis_pushed = -1;
    if (e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION && e.gaxis.axis < 16) {
        const uint32_t bits = 3u << (2 * e.gaxis.axis), now = e.gaxis.value >= 16384 ? 1u << (2 * e.gaxis.axis)
                                                             : e.gaxis.value <= -16384 ? 2u << (2 * e.gaxis.axis) : 0u;
        if (now && !(axes_pushed_ & now)) axis_pushed = pad_control(e.gaxis.axis, e.gaxis.value > 0);
        axes_pushed_ = (axes_pushed_ & ~bits) | now;
    }
    // Setting a control's controller button: the next button pressed, or
    // stick or trigger pushed, on any controller (Escape gives up). Seen
    // here, before the menu's own use of the controllers.
    if (capture_ >= 0 && capture_pad_) {
        int from = -1;
        if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) from = pad_control(e.gbutton.button);
        else if (e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION) from = axis_pushed;
        else if (e.type == SDL_EVENT_KEY_DOWN && e.key.scancode == SDL_SCANCODE_ESCAPE) capture_ = -1, note_ = "Unchanged.";
        if (capture_ >= 0 && SDL_GetTicks() >= capture_until_) capture_ = -1, from = -1, note_ = "Nothing was pressed: unchanged.";
        if (from >= 0) bind_pad(platform::Control(from));
        switch (e.type) {
            // (The Space that began this let go: kept from ImGui, it held the
            // key down for good, and the next press of it did nothing.)
            case SDL_EVENT_KEY_UP: ImGui_ImplSDL3_ProcessEvent(&e); return true;
            case SDL_EVENT_KEY_DOWN:
            case SDL_EVENT_TEXT_INPUT:
            case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            case SDL_EVENT_GAMEPAD_BUTTON_UP:
            case SDL_EVENT_GAMEPAD_AXIS_MOTION: return true;
            default: break;
        }
    }
    // Setting a control's key: the next key pressed (Escape gives up).
    if (capture_ >= kOwnCapture && !capture_pad_ && (e.type == SDL_EVENT_MOUSE_WHEEL || (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && e.button.button > SDL_BUTTON_LEFT))) {
        static constexpr const char* kButtons[] = {nullptr, nullptr, "Mouse middle", "Mouse right", "Mouse button 4", "Mouse button 5"};
        const char* const name = e.type == SDL_EVENT_MOUSE_WHEEL ? (e.wheel.y > 0 ? "Wheel up" : e.wheel.y < 0 ? "Wheel down" : nullptr)
                                 : e.button.button < std::size(kButtons) ? kButtons[e.button.button] : nullptr;
        if (name) add_press(uint32_t(capture_), name), capture_ = -1, note_.clear(), changed();
        return true;
    }
    if (capture_ >= 0 && e.type == SDL_EVENT_KEY_DOWN) {
        if (SDL_GetTicks() >= capture_until_) {
            capture_ = -1;
            note_ = "Nothing was pressed: unchanged.";
            return true;
        }
        if (!e.key.repeat) {
            const char* name = SDL_GetScancodeName(e.key.scancode);
            if (e.key.scancode == SDL_SCANCODE_ESCAPE) {
                capture_ = -1, note_ = "Unchanged.";
            } else if (name && *name && (capture_ < kMuteCapture || !platform::key_reserved(name))) {
                // (Two controls may press one key, as the stick and the D-pad do.)
                note_.clear();
                if (capture_ == kMuteCapture) s_.mute_key = name;
                else if (std::string* const key = play_key(capture_)) *key = name;
                else add_press(uint32_t(capture_), name);
                capture_ = -1;
                changed();
            } else if (name && *name) {
                // The menu's and the runner's own keys: said, rather than the press doing nothing.
                note_ = key_label(name) + " is kept for the menu and the runner (F1, F3, F9, F11, F12, Esc). Press another key, or Esc to cancel.";
            } else {
                // A key SDL has no name for can't be written to the file or read back.
                note_ = "That key can't be used (it has no name to keep it by). Press another key, or Esc to cancel.";
            }
        }
        return true;
    }
    switch (e.type) {
        case SDL_EVENT_KEY_DOWN: {
            // Give an active editor or popup the first chance to handle Escape.
            if (e.key.key == SDLK_ESCAPE && open_ &&
                (ImGui::GetIO().WantTextInput || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup))) break;
            // (Esc with the menu shut is the game's: it leaves its own screens with it. So are F1 and the others with
            // Shift: the game has keys of its own there, F11 among them, its Quest Log.)
            if (!open_ && (e.key.mod & SDL_KMOD_SHIFT)) break;
            if (!e.key.repeat && (e.key.key == SDLK_F1 || (open_ && e.key.key == SDLK_ESCAPE))) {
                toggle();
                return true;
            }
            if (!e.key.repeat && e.key.key == SDLK_F9 && hooks_.capture) {  // a capture of the next frames, for a report
                hooks_.capture();
                return true;
            }
            if (!e.key.repeat && e.key.key == SDLK_F12 && e.key.mod & SDL_KMOD_CTRL && hooks_.hide_2d) {
                hide_hud(!hud_hidden_);
                banner(hud_hidden_ ? "The game's own signs are hidden: Ctrl+F12 shows them again." : "The game's own signs are shown again.");
                return true;
            }
            if (!e.key.repeat && e.key.key == SDLK_F12) {
                (photo_ ? photo_shoot_ : screenshot_wanted_) = true;
                return true;
            }
            if (!e.key.repeat && e.key.key == SDLK_F3) {  // the frame rate counter, kept in the settings
                s_.performance_overlay = !s_.performance_overlay;
                save();
                return true;
            }
            break;
        }
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN: {
            // Back and Start together (alone they're the game's); with the
            // menu open, Start alone closes it too.
            if (pad_shortcut) {
                toggle();
                return true;
            }
            break;
        }
        default: break;
    }
    // F11 and Alt+Enter switch full screen with the menu up too, as its
    // Full screen entry says (the window does it: window.cpp); they were
    // taken here with every other key and did nothing. Nor are they ImGui's:
    // its Enter also pressed the item the keyboard was on (Close, a list).
    if (platform::Window::fullscreen_keys(e)) return false;
    if (e.type == SDL_EVENT_KEY_DOWN && (e.key.key == SDLK_RETURN || e.key.key == SDLK_KP_ENTER) && (e.key.mod & SDL_KMOD_ALT)) return open_;  // held: its repeats
    // (A key held since before the menu or a question came up only repeats: ImGui would take that for a new press, and
    // answer. It makes its own repeats of the keys it has seen pressed.)
    const bool repeated = e.type == SDL_EVENT_KEY_DOWN && e.key.repeat;
    if (!repeated && !sync_backend && (open_ || e.type == SDL_EVENT_GAMEPAD_ADDED || e.type == SDL_EVENT_GAMEPAD_REMOVED))
        ImGui_ImplSDL3_ProcessEvent(&e);
    if (!open_) return false;
    switch (e.type) {  // the game doesn't see input while the menu is up
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP:
        case SDL_EVENT_TEXT_INPUT:
        case SDL_EVENT_MOUSE_MOTION:
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
        case SDL_EVENT_MOUSE_WHEEL:
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        case SDL_EVENT_GAMEPAD_BUTTON_UP:
        case SDL_EVENT_GAMEPAD_AXIS_MOTION: return true;
        default: return false;
    }
}

void Menu::toggle() {
    if (open_) {
        close();
        return;
    }
    open_ = true;
    read_place();
    to_scroll_ = 3;
    used_at_ = SDL_GetTicks();
    finger_menu_ = touch_last_ || (touch_device_ && !(input_ && input_->has_controller(0)));
    touch_.release();
    before_ = s_, before_text_ = platform::settings_text(s_);
    if (input_) input_->set_touch({});
    if (game_) game_->let_go();
    nav_busy_ = true;  // (the press that opened it isn't also B or a shoulder button's)
    focus_next_ = true;  // (see draw: the window is focused at each visit's first frame)
    hint_until_ = 0;
    screenshot_note_.clear();
    ImGui::GetIO().ClearEventsQueue();
    ImGui::GetIO().ClearInputKeys();
    ImGui::GetIO().ClearInputMouse();
}

void Menu::save() {
    // A file that couldn't be read at the start is left as it is (the
    // defaults in its place would have replaced the player's settings): said
    // once, not as a failure each time.
    if (s_.unread) {
        if (!std::exchange(told_unread_, true))
            qilin::log_out("qilin_run: %s couldn't be read at the start, so this run's changes aren't saved to it\n",
                        qilin::utf8_path(platform::settings_file(folder_)).c_str()),
                banner("The settings file couldn't be read at the start: changes last until the game is closed.");
        return;
    }
    // Written and synced on a thread of its own: the game stood still for it
    // (F3 in play). What it says comes back in tick.
    platform::file_writes().post([folder = folder_, s = s_]() -> std::string {
        if (platform::save_settings(folder, s)) return {};
        const std::string file = qilin::utf8_path(platform::settings_file(folder));
        qilin::log_out("qilin_run: the settings can't be saved to %s\n", file.c_str());
        return "The settings couldn't be saved to " + file + ": is the disk full, or the file read-only?";
    }, platform::kSettingsFileSlot);
}

void Menu::close() {
    // (Saved from the window as it was, a one-off --fullscreen became
    // fullscreen = on for every start after.)
    if (const bool full = window_.fullscreen(); full != window_full_ && !platform::Window::in_game_mode()) window_full_ = full, s_.fullscreen = full;
    if (bool full = false; window_.take_fullscreen_switch(&full)) s_.fullscreen = full;
    save();
    keep_notes();
    if (open_) ImGui::SetWindowFocus(nullptr);
    open_ = peek_ = paused_ = welcome_ = false;
    leave_photo();
    album_.reset(), land_.reset(), careers_read_ = false;
    if (platform::file_writes().idle()) album_known_.reset();  // (read again: the player may have written in it)
    pause_why_.clear();
    about_note_.clear(), saves_note_.clear(), sets_note_.clear();
    keep_save_note(), save_open_.clear();
    keep_place();
    platform::speech::silence(), said_.clear(), said_heading_.clear(), page_said_ = -1;
    earlier_listed_ = indexed_ = mods_listed_ = false;
    preview_input_.clear();
    menu_touch_.cancel();
    arranging_ = false;
    stop_trying();
    touch_try_until_ = 0;
    capture_ = -1;
    note_.clear();
}

void Menu::pause_for_phone() {
    if (ok_ && !open_ && s_.auto_pause) toggle();
}

void Menu::ask_quit() {
    if (!ok_ || gone_) return;
    if (!open_) toggle();
    quit_wanted_ = true;
}

void Menu::computer_slept() {
    if (!ok_ || open_ || touch_device_ || !s_.pause_asleep) return;  // (a phone's app in the background isn't asked about)
    toggle();
    pause_why_ = "Paused: the computer slept.";
}

float Menu::touch_unit() const { return shown_scale(window_.sdl(), screen_scale_); }

void Menu::phone() {
    touch_device_ = true;
    // (By itself ImGui takes its font of pixels on a phone whose units are three pixels each.)
    if (auto* const fonts = ImGui::GetIO().Fonts; fonts->Fonts.empty()) touch_font_ = fonts->AddFontDefaultVector();
}

void Menu::place_touch() {
    touch_.place(touch_layout_now(true));
}

bool Menu::finger(const SDL_Event& e) {
    // (A mouse as a finger, which SDL makes on phones; a laptop's touchpad.)
    if (e.tfinger.touchID == SDL_MOUSE_TOUCHID) return open_;
    if (const SDL_TouchDeviceType kind = SDL_GetTouchDeviceType(e.tfinger.touchID);
        kind == SDL_TOUCH_DEVICE_INDIRECT_ABSOLUTE || kind == SDL_TOUCH_DEVICE_INDIRECT_RELATIVE) return open_;
    int width = 0, height = 0;
    if (!SDL_GetWindowSize(window_.sdl(), &width, &height)) return open_;
    const uint64_t id = e.tfinger.fingerID, now = SDL_GetTicks();
    const float x = e.tfinger.x * float(width), y = e.tfinger.y * float(height);
    const bool down = e.type == SDL_EVENT_FINGER_DOWN;
    if (down) touch_last_ = true;
    if (open_) {
        if (e.tfinger.touchID == SDL_PEN_TOUCHID) return true;  // (a pen is the mouse here, as SDL gives it)
        if (peek_) {  // a touch comes back from looking at the picture, and presses nothing in the menu
            if (down) peek_ = false;
            return true;
        }
        if (down) menu_touch_.down(id, x, y, 10 * touch_unit(), now);
        else if (e.type == SDL_EVENT_FINGER_MOTION) menu_touch_.move(id, x, y);
        else if (e.type == SDL_EVENT_FINGER_UP) menu_touch_.up(id);
        else menu_touch_.cancel();
        return true;
    }
    if (!input_) return false;
    if (down) {
        place_touch();
        touch_.down(id, x, y, now, e.tfinger.touchID != SDL_PEN_TOUCHID);
    } else if (e.type == SDL_EVENT_FINGER_MOTION) {
        touch_.move(id, x, y);
    } else {
        touch_.up(id, e.type == SDL_EVENT_FINGER_UP, now);
    }
    const uint32_t felt = touch_.pressed();
    if (s_.touch_feel && (felt & ~touch_felt_)) input_->touch_tick();
    touch_felt_ = felt;
    // (A pen on the picture is the mouse there already, as SDL gives it: it pressed twice otherwise.)
    if (e.tfinger.touchID == SDL_PEN_TOUCHID) (void)touch_.take_picture(now);
    else touch_picture(now);
    if (touch_.take_settings()) toggle();
    else input_->set_touch(touch_.state());
    return true;
}

void Menu::touch_picture(uint64_t now) {
    for (const platform::PictureTouch& t : touch_.take_picture(now))
        if (game_ && !open_) game_->touch(t);
}

void Menu::menu_finger_input() {
    menu_step_ = menu_touch_.step(SDL_GetTicks());
    if (!menu_step_.pointer && !menu_step_.leave) return;
    // (After the backend's own frame, which gives the mouse's place: the finger's is the one that counts.)
    ImGuiIO& io = ImGui::GetIO();
    io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
    if (menu_step_.leave) {
        io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        return;
    }
    io.AddMousePosEvent(menu_step_.x, menu_step_.y);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, menu_step_.button);
}

void Menu::menu_finger_scroll() {
    if (!menu_step_.scrolls) {
        scroll_window_ = 0;
        return;
    }
    if (!scroll_window_) {
        // The window the finger began on, or the one around it that scrolls (a list is one of its own).
        ImGuiWindow* on = nullptr;
        ImGui::FindHoveredWindowEx(ImVec2(menu_step_.from_x, menu_step_.from_y), false, &on, nullptr);
        while (on && on->ScrollMax.y <= 0 && (on->Flags & ImGuiWindowFlags_ChildWindow)) on = on->ParentWindow;
        if (!on) return;
        scroll_window_ = on->ID;
    }
    if (ImGuiWindow* on = ImGui::FindWindowByID(scroll_window_); on && menu_step_.scroll != 0)
        ImGui::SetScrollY(on, std::clamp(on->Scroll.y - menu_step_.scroll, 0.0f, on->ScrollMax.y));
}

void Menu::bind_pad(platform::Control bound) {
    if (capture_ < 0) return;
    note_.clear();
    for (uint32_t c = 0; c < platform::kControlCount; ++c)  // a button presses one control: the two swap
        if (int(c) != capture_ && s_.pad[c] == bound) {
            s_.pad[c] = s_.pad[size_t(capture_)];
            note_ = std::string(platform::control_label(platform::Control(c))) + " now has " + pad_label(s_.pad[c]) + ".";
        }
    s_.pad[size_t(capture_)] = bound;
    capture_ = -1;
    pad_quiet_ = true;
    changed();
}

// A controller SDL doesn't list, read through Windows' XInput (seen in the
// field: Windows had it, SDL none for the whole run), plays the game through
// Input; the menu, which saw only SDL's events, couldn't be opened with Back
// and Start or worked with it. Here its state is looked at once a frame
// (each few milliseconds while the menu is up) for what SDL's events give.
void Menu::direct_pads() {
    if (!input_) return;
    using namespace platform;
    const bool focused = window_.has_focus();
    bool toggle_wanted = false;
    for (uint32_t port = 0; port < direct_.size(); ++port) {
        PadState now{};
        direct_there_[port] = input_->direct_pad(port, &now);
        if (!direct_there_[port] || !focused) now = PadState{};  // (without the focus, as let go)
        const PadState was = std::exchange(direct_[port], now);
        const uint32_t id = Input::kDirectId + port;
        if (!direct_there_[port]) {
            const std::lock_guard lock(shortcut_mutex_);
            menu_shortcut_.remove(id);
            continue;
        }
        const bool allowed = !peek_ && !preview_input_.waiting() && capture_ < 0 && !trying_pads_;
        for (const bool start : {false, true}) {  // Back first: both in one look are the pair
            const uint16_t bit = start ? kPadStart : kPadBack;
            const bool down = (now.buttons & bit) != 0;
            if (down != ((was.buttons & bit) != 0) && shortcut(id, start, down, allowed)) toggle_wanted = true;
        }
        const uint32_t pressed = platform::pressed_controls(now) & ~platform::pressed_controls(was);
        if (peek_ && pressed) {  // any button comes back from looking at the picture, and isn't also the menu's
            peek_ = false;
            pad_quiet_ = true;
            auto& io = ImGui::GetIO();
            io.ClearEventsQueue();
            io.ClearInputKeys();
            io.ClearInputMouse();
        } else if (capture_ >= 0 && capture_pad_ && pressed) {
            bind_pad(Control(std::countr_zero(pressed)));
        }
    }
    if (toggle_wanted) toggle();
}

bool Menu::direct_held() const {
    return std::ranges::any_of(direct_, [](const platform::PadState& s) {
        return s.buttons || std::ranges::any_of(s.analog, [](uint8_t v) { return v > 24; }) ||
               std::ranges::any_of(s.thumbs, [](int16_t v) { return v > 8000 || v < -8000; });
    });
}

// The direct controllers' buttons and sticks to ImGui (the strongest of
// them, as SDL's backend merges its controllers), after its own frame.
void Menu::direct_nav() {
    if (!input_ || std::ranges::none_of(direct_there_, [](bool b) { return b; })) return;
    using namespace platform;
    ImGuiIO& io = ImGui::GetIO();
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    const auto strongest = [&](auto value) {
        float v = 0.0f;
        for (uint32_t port = 0; port < direct_.size(); ++port)
            if (direct_there_[port]) v = std::max(v, std::clamp(value(direct_[port]), 0.0f, 1.0f));
        return v;
    };
    static constexpr std::pair<ImGuiKey, uint16_t> kButtons[] = {
        {ImGuiKey_GamepadStart, kPadStart},       {ImGuiKey_GamepadBack, kPadBack},       {ImGuiKey_GamepadDpadLeft, kPadLeft},
        {ImGuiKey_GamepadDpadRight, kPadRight},   {ImGuiKey_GamepadDpadUp, kPadUp},       {ImGuiKey_GamepadDpadDown, kPadDown},
        {ImGuiKey_GamepadL3, kPadLeftThumb},      {ImGuiKey_GamepadR3, kPadRightThumb}};
    for (const auto& [key, bit] : kButtons)
        io.AddKeyEvent(key, strongest([bit](const PadState& s) { return (s.buttons & bit) ? 1.0f : 0.0f; }) >= 0.5f);
    static constexpr std::pair<ImGuiKey, PadAnalog> kAnalogButtons[] = {
        {ImGuiKey_GamepadFaceDown, kPadA}, {ImGuiKey_GamepadFaceRight, kPadB}, {ImGuiKey_GamepadFaceLeft, kPadX},
        {ImGuiKey_GamepadFaceUp, kPadY},   {ImGuiKey_GamepadL1, kPadWhite},    {ImGuiKey_GamepadR1, kPadBlack}};
    for (const auto& [key, a] : kAnalogButtons)
        io.AddKeyEvent(key, strongest([a](const PadState& s) { return float(s.analog[a]) / 255.0f; }) >= 0.5f);
    // Triggers from rest, the sticks past SDL's suggested dead zone (8000), as the backend reads SDL's.
    for (const auto& [key, a] : {std::pair{ImGuiKey_GamepadL2, kPadLeftTrigger}, std::pair{ImGuiKey_GamepadR2, kPadRightTrigger}}) {
        const float v = strongest([a](const PadState& s) { return float(s.analog[a]) / 255.0f; });
        io.AddKeyAnalogEvent(key, v > 0.1f, v);
    }
    struct Stick {
        ImGuiKey key;
        int axis;
        float sign;
    };
    static constexpr Stick kSticks[] = {
        {ImGuiKey_GamepadLStickLeft, 0, -1.0f}, {ImGuiKey_GamepadLStickRight, 0, 1.0f}, {ImGuiKey_GamepadLStickUp, 1, 1.0f},
        {ImGuiKey_GamepadLStickDown, 1, -1.0f}, {ImGuiKey_GamepadRStickLeft, 2, -1.0f}, {ImGuiKey_GamepadRStickRight, 2, 1.0f},
        {ImGuiKey_GamepadRStickUp, 3, 1.0f},    {ImGuiKey_GamepadRStickDown, 3, -1.0f}};
    for (const Stick& stick : kSticks) {
        const float v = strongest([&stick](const PadState& s) { return (stick.sign * float(s.thumbs[stick.axis]) - 8000.0f) / (32767.0f - 8000.0f); });
        io.AddKeyAnalogEvent(stick.key, v > 0.1f, v);
    }
}

void Menu::tick() {
    // Remember a switch accepted by the window thread, including shortcuts
    // used outside the menu.
    if (bool full = false; window_.take_fullscreen_switch(&full) && full != s_.fullscreen) {
        s_.fullscreen = full;
        if (!open_) save();
    }
    if (!ok_ || gone_) return;
    for (std::string& said : platform::file_writes().take_notes()) banner(std::move(said));
    window_.want_cursor(open_ && !peek_ && !paused_);
    // The backend shows the cursor at each of its frames, the counter's and
    // the hint's too: only while the menu is up is that its to do.
    if (open_ && !peek_) ImGui::GetIO().ConfigFlags &= ~ImGuiConfigFlags_NoMouseCursorChange;
    else ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    const uint64_t now = SDL_GetTicks();
    if (capture_ >= 0 && now >= capture_until_) capture_ = -1, note_ = "Nothing was pressed: unchanged.";
    direct_pads();
#if defined(__ANDROID__)
    if (game_) {  // the app's own controls on the screen say what they do
        std::string words;
        for (const platform::Control c : {platform::kCtlA, platform::kCtlB, platform::kCtlX, platform::kCtlY, platform::kCtlWhite, platform::kCtlBlack,
                                          platform::kCtlBack, platform::kCtlStart}) {
            if (const char* const does = game_->does(game_->scene(), c)) words += qilin::text::say(does);
            words += '\n';
        }
        if (words != words_said_) {
            words_said_ = words;
            platform::phone::set_words(std::move(words));
            platform::phone::say(platform::phone::Say::Words);
        }
    }
#endif
    if (input_ && open_) input_->keep_rumbling();  // (the rumble tried on the controls page ends; in play the game's Swap calls it)
    if (std::exchange(screenshot_wanted_, false)) take_screenshot();
    if (screenshot_at_ && now >= screenshot_at_) save_screenshot(true);
    look_for_moments(now);
    // The game paused by itself, under this menu, as the player has asked:
    // the race went on while they were at another window, or with a flat
    // battery (the game never sees controller 1 go: the keyboard is there).
    const bool there = input_ && input_->has_controller(input_->in_hand());
    const bool went = std::exchange(pad_there_, there) && !there, left = !pause_held_ && std::exchange(away_seen_, away_) != away_ && away_;
    // (Not for a controller that went while the player had the one on the screen.)
    const bool on_screen = touch_last_ && touch_.show() == platform::TouchControls::Show::All;
    const bool pad_gone = went && !on_screen;
    if (s_.auto_pause && !open_ && (pad_gone || left)) toggle(), came_for_pad_ = pad_gone && !left && open_;
    // (Back again, a battery changed or a cable pushed in, and nothing done in the menu meanwhile: the game goes on.)
    if (came_for_pad_ && (!open_ || away_)) came_for_pad_ = false;
    if (came_for_pad_ && there) came_for_pad_ = false, close();
    // The controls on the screen: by themselves on a phone or tablet while no
    // controller is connected, elsewhere only where the settings ask for them.
    if (input_ && (touch_device_ || s_.touch == platform::Settings::Touch::Always)) {
        bool pad = false;
        for (uint32_t port = 0; port < platform::Input::kPorts && !pad; ++port) pad = input_->has_controller(port);
        place_touch();
        // (Android's app draws its own, TouchControls.java: two lay over each other, or these came where the player had
        // chosen none. And none while a name is typed: a touch means the picture then, and brings the name's keyboard back.)
        // (Its controls have a settings button too: this one only where they are away.)
        const bool apps = kAppsControls && platform::Input::pads_there() == platform::Input::PadsThere::OnScreen;
        touch_.update(typing_ || kAppsControls ? platform::Settings::Touch::Off : s_.touch, touch_device_ && !apps, pad, now);
        if (!open_) input_->set_touch(touch_.state());
    } else if (touch_.show() != platform::TouchControls::Show::None) {
        touch_.update(s_.touch, touch_device_, false, now);
        if (input_) input_->set_touch({});
    }
    touch_picture(now);
    const bool touch = (!open_ || peek_) && touch_.show() != platform::TouchControls::Show::None;
    if (touch && touch_.show() == platform::TouchControls::Show::All) hint_until_ = 0;  // (it has done its work, and lay over the buttons)
    const bool name_keys = !open_ && name_keys_.shown();
    if (open_ || notices_.empty()) {
        notice_seen_ = 0;
    } else {
        const uint64_t gone = notice_seen_ ? std::min<uint64_t>(now - notice_seen_, 250) : 0;  // (a picture that took long wasn't read)
        notice_seen_ = now;
        if (notices_.front().left <= gone) notices_.erase(notices_.begin());
        else notices_.front().left -= gone;
    }
    wait_for_start();
    const std::string what_to_press = !open_ && hooks_.hint ? as_pressed(hooks_.hint()) : std::string();
    const std::string status = !what_to_press.empty() ? what_to_press : !open_ && hooks_.status ? hooks_.status() : std::string();
    const std::string trade = !open_ && hooks_.trade_hint ? hooks_.trade_hint() : std::string();
    const bool hint = !open_ && ((now < hint_until_ && !name_keys) || !notices_.empty());  // (it lay over its keys)
    const bool counter = !open_ && s_.performance_overlay;
    if (name_keys) place_name_keys();
    else if (name_finger_ || name_mouse_) name_finger_ = 0, name_mouse_ = false, name_keys_.up();
    const bool pointer = !open_ && pointer_.pixels, clock = !open_ && s_.clock != platform::Settings::Clock::Off;
    const bool signs = signs_wanted();
    const std::string help = open_ || paused_ || typing_ ? std::string() : help_text();
    if (!open_ && !hint && !counter && !touch && !name_keys && !pointer && !signs && status.empty() && help.empty() && trade.empty() && !clock) {
        if (drawing_) renderer_.set_overlay({}), drawing_ = false;
        return;
    }
    // The controls alone, and nothing about them changed: what was drawn last
    // is drawn again, without a new frame of ImGui's.
    TouchPicture picture;
    touch_faint_ = s_.touch_idle_fades && !open_ && touch_.untouched(now);
    if (touch && !open_ && !hint && !counter && !name_keys && !pointer && !signs && status.empty() && help.empty() && trade.empty() && !clock)
        picture = {touch_.layout(), touch_.show(), touch_.left(), touch_.right(), touch_.pressed(), touch_faint_ ? s_.touch_opacity / 3 : s_.touch_opacity, touch_.pad()};
    if (drawing_ && !textures_waiting_ && picture.show != platform::TouchControls::Show::None && picture == touch_drawn_) return;
    touch_drawn_ = picture;
    drawing_ = true;
    // ImGui's textures, uploaded by the last frame's overlay at its present
    // (on the render thread), stay as they are until that's done.
    if (std::exchange(textures_waiting_, false)) renderer_.finish_overlay();
    if ((touch || touch_try_until_ || arranging_ || photo_ || name_keys) && !touch_font_) {
        auto* const fonts = ImGui::GetIO().Fonts;
        if (fonts->Fonts.empty()) fonts->AddFontDefault();  // (the menu's stays the first)
        touch_font_ = fonts->AddFontDefaultVector();
    }
    qilin::text::name_buttons();
    ImGui_ImplVulkan_NewFrame();
    apply_menu_size(window_.sdl(), menu_size_, screen_scale_, open_ && finger_menu_, s_.menu_contrast);
    ImGui_ImplSDL3_NewFrame();
    direct_nav();
    menu_finger_input();
    // While a controller's button is being set, and after until it's let go, the menu doesn't move with it
    // (ImGui would see the held button as pressed afresh once it's back).
    // (Three seconds at most: a stick or button that hangs kept every controller out of the menu.)
    if (!pad_quiet_) pad_quiet_from_ = now;
    if (pad_quiet_ && ((!pad_held() && !direct_held()) || now - pad_quiet_from_ >= 3000)) pad_quiet_ = false;
    const bool pad_quiet = pad_quiet_ || (capture_ >= 0 && capture_pad_);
    if (!window_.has_focus() || peek_ || preview_input_.waiting() || pad_quiet)
        ImGui::GetIO().BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
    if (std::exchange(trying_pads_, false)) ImGui::GetIO().BackendFlags &= ~ImGuiBackendFlags_HasGamepad;  // (its page sets it again)
    ImGui::NewFrame();
    menu_finger_scroll();
#if defined(QILIN_MENU_HANDHELD)
    // iPadOS and Android: the menu, the hint and the frame times keep to
    // SDL's safe area (the window less the rounded corners, the camera's
    // cut-out and the strips the system's gestures start from), as Toy
    // Commander's menu does; every page places itself in WorkPos and
    // WorkSize.
    if (ImGuiViewport* vp = ImGui::GetMainViewport()) {
        SDL_Rect safe{};
        if (SDL_GetWindowSafeArea(window_.sdl(), &safe) && safe.w > 0 && safe.h > 0) {
            const float x0 = std::max(vp->WorkPos.x, vp->Pos.x + float(safe.x)), y0 = std::max(vp->WorkPos.y, vp->Pos.y + float(safe.y));
            const float x1 = std::min(vp->WorkPos.x + vp->WorkSize.x, vp->Pos.x + float(safe.x + safe.w));
            const float y1 = std::min(vp->WorkPos.y + vp->WorkSize.y, vp->Pos.y + float(safe.y + safe.h));
            if (x1 > x0 && y1 > y0) vp->WorkPos = ImVec2(x0, y0), vp->WorkSize = ImVec2(x1 - x0, y1 - y0);
        }
    }
#endif
    if (touch) draw_touch(ImGui::GetBackgroundDrawList(), touch_.layout(), touch_.show() == platform::TouchControls::Show::All);
    if (name_keys) draw_name_keys(ImGui::GetBackgroundDrawList());
    places_.begin(ImGui::GetMainViewport()->WorkPos.y, ImGui::GetMainViewport()->WorkSize.y);
    if (pointer) draw_pointer(ImGui::GetForegroundDrawList());
    if (counter) draw_frame_times();
    if (clock) draw_clock();
    if (signs) draw_signs(ImGui::GetBackgroundDrawList());
    if (!status.empty()) {
        // (A battle has its own signs along the top: there at the left, and at sea below the ship's name.)
        const platform::Scene scene = game_ ? game_->scene() : platform::Scene::Any;
        const bool at_sea = scene == platform::Scene::Battle, beside = what_to_press.empty() && (at_sea || scene == platform::Scene::Land);
        draw_status("##status", status, beside && at_sea ? 0.45f : 0, !what_to_press.empty(), beside ? 0.0f : 0.5f);
    }
    if (!trade.empty()) draw_status("##trade", trade, 1);
    if (!help.empty() && !hint) draw_help(help);
    if (hint || paused_) draw_hint();
    else if (open_ && !peek_ && arranging_) draw_arranging();
    else if (open_ && !peek_ && photo_) draw_photo();
    else if (open_ && !peek_) draw_menu();
    if (signs) draw_heard(ImGui::GetBackgroundDrawList());
    ImGui::Render();
    // The frame's draw lists, copied: the overlay draws them at the present,
    // on the render thread (gfx::make_threaded), while this thread goes on to
    // the next frame. ImGui's textures are left out unless one has an upload
    // waiting; then the next frame waits for this one's present first.
    struct Snapshot {
        ImDrawData data;
        int turns = 0;  // as it is now (turned_draw.hpp)
        ~Snapshot() {
            for (ImDrawList* l : data.CmdLists) IM_DELETE(l);
        }
    };
    if (const ImDrawData* live = ImGui::GetDrawData()) {
        auto snap = std::make_shared<Snapshot>();
        snap->data = *live;
        snap->data.CmdLists.resize(0);
        for (ImDrawList* l : live->CmdLists) snap->data.CmdLists.push_back(l->CloneOutput());
        bool uploads = false;
        if (live->Textures)
            for (const ImTextureData* t : *live->Textures) uploads |= t->Status != ImTextureStatus_OK;
        if (!uploads) snap->data.Textures = nullptr;
        textures_waiting_ = uploads;
        renderer_.set_overlay([snap, &renderer = renderer_](void* cmd) {
            // The window's format changed (another screen, HDR switched on):
            // ImGui's pipeline made for it. The GPU is done with the old one,
            // as the swapchain was made again before this frame.
            if (const VkFormat now_shown = VkFormat(renderer.window_format()); now_shown != VK_FORMAT_UNDEFINED && now_shown != g_format) {
                g_format = now_shown;
                ImGui_ImplVulkan_PipelineInfo pipeline{};
                pipeline.PipelineRenderingCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
                pipeline.PipelineRenderingCreateInfo.colorAttachmentCount = 1;
                pipeline.PipelineRenderingCreateInfo.pColorAttachmentFormats = &g_format;
                ImGui_ImplVulkan_CreateMainPipeline(&pipeline);
            }
            if (const int turns = renderer.window_turns(); turns != snap->turns) turn_draw(snap->data, turns - snap->turns), snap->turns = turns;
            ImGui_ImplVulkan_RenderDrawData(&snap->data, static_cast<VkCommandBuffer>(cmd));
        });
    }
    if (close_asked_) {
        close_asked_ = false, close();
        if (std::exchange(photo_later_, false)) ask_photo(150);
    }
    if (std::exchange(find_asked_, false) && hooks_.find_settings) hooks_.find_settings();
}

void Menu::hide_hud(bool hide) {
    hud_hidden_ = hide;
    if (hooks_.hide_2d) hooks_.hide_2d(hide);
}

// One with other settings needs the game to go on for a moment; under the menu it stands still.
void Menu::take_screenshot() {
    const bool large = s_.screenshot_large && hooks_.resolution, bare = !s_.screenshot_hud && hooks_.hide_2d;
    if (open_ || (!large && !bare)) return save_screenshot();
    if (screenshot_at_) return;
    if (bare) hooks_.hide_2d(true);
    if (large) {
        const gfx::Picture& p = renderer_.picture();
        platform::Settings four = s_;
        four.resolution = 4;
        uint32_t x = 1, y = 1;
        platform::resolution_scale(four, p.aspect, hooks_.height * 4, &x, &y, hooks_.height);
        hooks_.resolution(x, y);
    }
    screenshot_at_ = SDL_GetTicks() + 250;
}

void Menu::save_screenshot(bool drawn_for_it) {
    uint32_t width = 0, height = 0;
    window_.pixel_size(&width, &height);
    if (drawn_for_it && s_.screenshot_large) {
        const uint32_t lines = hooks_.height * renderer_.resolution_scale_y();
        if (lines > height) height = lines, width = uint32_t(std::lround(float(lines) * renderer_.picture().aspect));
    }
    gfx::Image picture = renderer_.read_presented(width, height);
    for (size_t k = 3; k < picture.rgba.size(); k += 4) picture.rgba[k] = 255;  // as a window shows it: its bars are black, not see-through
    const std::string file = keep_picture(std::move(picture), picture_words().line());
    if (file.empty()) {
        qilin::log_out("qilin_run: the screenshot can't be saved to %s\n", qilin::utf8_path(folder_ / "screenshots").c_str());
        screenshot_note_ = "The screenshot couldn't be saved.";
    } else {
        screenshot_note_ = "Screenshot: screenshots/" + file + " in the data folder.";
    }
    banner(screenshot_note_, "screenshot");
    if (std::exchange(screenshot_at_, 0)) hide_hud(hud_hidden_), changed();  // (all as it was)
}

void Menu::banner(std::string text, std::string_view about) {
    const uint64_t left = std::max<uint64_t>(6000, text.size() * 60) * s_.access.sign_time / 100;  // (a long one: the time to read it)
    std::erase_if(notices_, [&](const Notice& n) { return n.text == text || (!about.empty() && n.about == about); });
    if (notices_.size() > 5) notices_.erase(notices_.begin() + 1);
    if (s_.access.read_notices) platform::speech::say(qilin::text::say(text), size_t(qilin::text::g_language.load(std::memory_order_relaxed)), true);
    notices_.push_back({std::move(text), std::string(about), left});
}

void Menu::frame_shown(double ms, std::vector<std::string> details) {
    frame_times_.add(ms);
    frame_details_ = std::move(details);
}

// F3: how fast and how evenly frames reach the screen, top left. The lows
// are the frame rates of the slowest 1% and 0.1% of frames over the last
// 20 s (as PunchOutWii--QilinRecomp's counter).
void Menu::draw_frame_times() {
    const FrameTimes::Summary s = frame_times_.summary();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    using Corner = platform::Settings::Corner;
    const bool right = s_.overlay_corner == Corner::TopRight || s_.overlay_corner == Corner::BottomRight;
    const bool foot = s_.overlay_corner == Corner::BottomLeft || s_.overlay_corner == Corner::BottomRight;
    place_sign("##frame times", ImVec2(right ? vp->WorkPos.x + vp->WorkSize.x - 8.0f : vp->WorkPos.x + 8.0f, foot ? vp->WorkPos.y + vp->WorkSize.y - 8.0f : vp->WorkPos.y + 8.0f),
               ImVec2(right ? 1.0f : 0.0f, foot ? 1.0f : 0.0f));
    ImGui::SetNextWindowBgAlpha(s_.menu_contrast ? 1.0f : 0.55f);
    ImGui::Begin("##frame times", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    if (s.frames == 0) {
        ImGui::TextUnformatted("frame times: waiting for frames");
    } else if (s_.overlay_short) {
        ::ImGui::Text("%.0f fps", s.fps);
    } else {
        ::ImGui::Text("%.1f fps  %.2f ms", s.fps, s.average_ms);
        ImGui::Text("1%% low %.1f  0.1%% low %.1f", s.low1_fps, s.low01_fps);
        ImGui::Text("worst %.1f ms", s.worst_ms);
        std::array<float, 240> samples;
        const auto recent = frame_times_.recent(samples);
        ImGui::PlotLines("##ft", recent.data(), int(recent.size()), 0, nullptr, 0.0f, 50.0f, ImVec2(15.0f * ImGui::GetFontSize(), 3.0f * ImGui::GetFontSize()));
    }
    if (!s_.overlay_short)
        for (const std::string& line : frame_details_) ImGui::TextUnformatted(line.c_str());
    ImGui::End();
}

void Menu::draw_hint() {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    // (At the top where the frame times have its corner.)
    const bool top = s_.performance_overlay && s_.overlay_corner == platform::Settings::Corner::BottomLeft;
    place_sign("##hint", ImVec2(vp->WorkPos.x + 12, top ? vp->WorkPos.y + 12 : vp->WorkPos.y + vp->WorkSize.y - 12), ImVec2(0, top ? 0.0f : 1.0f));
    ImGui::SetNextWindowBgAlpha(s_.menu_contrast ? 1.0f : 0.6f);
    ImGui::Begin("##hint", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    // (A capture's or a file's path can be longer than the window is wide.)
    ImGui::PushTextWrapPos(std::max(ImGui::GetFontSize() * 8, vp->WorkSize.x - 48));
    sign_font(1);
    ImGui::TextUnformatted(paused_ ? "Paused. Press any key to go on." : !notices_.empty() ? notices_.front().text.c_str() : touch_device_ ? kTouchHint : kHint);
    ::ImGui::PopFont();
    ImGui::PopTextWrapPos();
    ImGui::End();
}

// (A few rows of a pointer's pixels at a time, as rectangles: no texture of its own to make and give back.)
void Menu::draw_pointer(ImDrawList* to) const {
    const Pointer& p = pointer_;
    const auto& bytes = *p.pixels;
    if (bytes.size() < size_t(p.width) * p.height * 4) return;
    const ImDrawFlags flags = to->Flags;
    to->Flags &= ~ImDrawFlags_AAFill;
    const auto pixel = [&](uint32_t x, uint32_t y) {
        const uint8_t* const at = bytes.data() + (size_t(y) * p.width + x) * 4;
        return at[3] ? IM_COL32(at[0], at[1], at[2], at[3]) : ImU32(0);
    };
    for (uint32_t y = 0; y < p.height; ++y)
        for (uint32_t x = 0; x < p.width;) {
            const ImU32 colour = pixel(x, y);
            uint32_t end = x + 1;
            while (end < p.width && pixel(end, y) == colour) ++end;
            if (colour) to->AddRectFilled(ImVec2(p.x + float(x) * p.size, p.y + float(y) * p.size), ImVec2(p.x + float(end) * p.size, p.y + float(y + 1) * p.size), colour);
            x = end;
        }
    to->Flags = flags;
}

bool Menu::small_button(const char* label) { return finger_menu_ ? ImGui::Button(label) : ImGui::SmallButton(label); }

// White, on a darker edge so they show over a bright picture; what is held is lit.
void Menu::draw_touch(ImDrawList* to, const platform::TouchLayout& l, bool whole) const {
    using platform::TouchKey;
    const float u = l.unit, solid = float(s_.touch_opacity) / (touch_faint_ ? 300.0f : 100.0f);
    const uint32_t pressed = touch_.pressed();
    const auto ink = [&](float grey, float alpha) { return ImGui::GetColorU32(ImVec4(grey, grey, grey, alpha * solid)); };
    const auto held = [&](TouchKey k) { return ((pressed >> unsigned(k)) & 1u) != 0; };
    const auto label = [&](ImVec2 at, const char* text, float size, ImU32 colour) {
        ImFont* const font = touch_font_ ? touch_font_ : ImGui::GetFont();
        const ImVec2 box = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
        const ImVec2 from(std::round(at.x - box.x / 2), std::round(at.y - box.y / 2));
        to->AddText(font, size, ImVec2(from.x + u, from.y + u), ink(0, 0.6f), text);
        to->AddText(font, size, from, colour, text);
    };
    // Round, or a bar with round ends.
    const auto plate = [&](const platform::TouchSpot& s, ImVec4 fill, bool lit) {
        const ImVec2 a(s.x - s.w, s.y - s.h), b(s.x + s.w, s.y + s.h);
        const float round = std::min(s.w, s.h);
        fill.w *= solid;
        to->AddRectFilled(a, b, ImGui::GetColorU32(fill), round);
        to->AddRect(a, b, ink(0, 0.55f), round, 4.0f * u);
        to->AddRect(a, b, ink(1, lit ? 1.0f : 0.85f), round, 2.0f * u);
    };
    {  // the settings' cog
        const auto& s = l.at(TouchKey::Settings);
        const bool lit = held(TouchKey::Settings);
        plate(s, lit ? ImVec4(1, 1, 1, 0.5f) : ImVec4(0, 0, 0, 0.35f), lit);
        for (int k = 0; k < 8; ++k) {
            const float angle = float(k) * 0.7853982f, c = std::cos(angle), n = std::sin(angle);
            to->AddLine(ImVec2(s.x + c * 6 * u, s.y + n * 6 * u), ImVec2(s.x + c * 11 * u, s.y + n * 11 * u), ink(1, 1), 3.6f * u);
        }
        to->AddCircle(ImVec2(s.x, s.y), 6 * u, ink(1, 1), 0, 3.4f * u);
    }
    if (!whole) return;
    struct Key {
        TouchKey key;
        const char* name;
        ImVec4 colour;  // the Xbox controller's own
        float text;
        platform::Control control;
    };
    static const Key kKeys[] = {
        {TouchKey::A, "A", ImVec4(0.35f, 0.85f, 0.35f, 1), 30, platform::kCtlA},
        {TouchKey::B, "B", ImVec4(1.0f, 0.38f, 0.33f, 1), 30, platform::kCtlB},
        {TouchKey::X, "X", ImVec4(0.45f, 0.68f, 1.0f, 1), 28, platform::kCtlX},
        {TouchKey::Y, "Y", ImVec4(1.0f, 0.85f, 0.3f, 1), 28, platform::kCtlY},
        {TouchKey::LeftTrigger, "LT", ImVec4(1, 1, 1, 1), 22, platform::kCtlLeftTrigger},
        {TouchKey::RightTrigger, "RT", ImVec4(1, 1, 1, 1), 22, platform::kCtlRightTrigger},
        {TouchKey::Back, "BACK", ImVec4(1, 1, 1, 1), 14, platform::kCtlBack},
        {TouchKey::Start, "START", ImVec4(1, 1, 1, 1), 14, platform::kCtlStart},
        {TouchKey::White, "LB", ImVec4(1, 1, 1, 1), 17, platform::kCtlWhite},
        {TouchKey::Black, "RB", ImVec4(1, 1, 1, 1), 17, platform::kCtlBlack}};
    for (const Key& k : kKeys) {
        const auto& s = l.at(k.key);
        const bool lit = held(k.key);
        plate(s, lit ? ImVec4(k.colour.x, k.colour.y, k.colour.z, 0.75f) : ImVec4(0, 0, 0, 0.35f), lit);
        ImVec4 text = k.colour;
        text.w = solid;
        label(ImVec2(s.x, s.y), k.name, k.text * u, lit ? ink(1, 1) : ImGui::GetColorU32(text));
        // (What it does just now, on its lower edge.)
        if (const char* const does = game_ && !open_ ? game_->does(game_->scene(), k.control) : nullptr)
            label(ImVec2(s.x, s.y + s.h - 2 * u), qilin::text::say(does).c_str(), 12 * u, ink(1, 1));
    }
    {  // the D-pad: a disc with four arrows
        const auto& s = l.at(TouchKey::Pad);
        plate(s, ImVec4(0, 0, 0, 0.35f), false);
        const uint16_t ways = touch_.pad();
        const auto arrow = [&](float dx, float dy, uint16_t bit) {
            const float r = s.w, x = s.x + dx * r * 0.6f, y = s.y + dy * r * 0.6f, h = r * 0.2f;
            const ImVec2 tip(x + dx * h, y + dy * h), one(x - dx * h - dy * h * 1.3f, y - dy * h + dx * h * 1.3f),
                two(x - dx * h + dy * h * 1.3f, y - dy * h - dx * h * 1.3f);
            if (ways & bit) to->AddCircleFilled(ImVec2(x, y), r * 0.36f, ink(1, 0.45f));
            to->AddTriangleFilled(tip, two, one, ink(1, 1));
        };
        arrow(0, -1, platform::kPadUp), arrow(0, 1, platform::kPadDown), arrow(-1, 0, platform::kPadLeft), arrow(1, 0, platform::kPadRight);
    }
    // The sticks: where the thumb has them, or faintly where it might land.
    const auto stick = [&](const platform::TouchSpot& home, const platform::TouchControls::Stick& now, float knob) {
        const ImVec2 middle(now.held ? now.x : home.x, now.held ? now.y : home.y), top(now.held ? now.at_x : home.x, now.held ? now.at_y : home.y);
        const float faint = now.held ? 1.0f : 0.55f;
        to->AddCircleFilled(middle, home.w, ink(0, 0.3f * faint));
        to->AddCircle(middle, home.w, ink(0, 0.55f * faint), 0, 4.0f * u);
        to->AddCircle(middle, home.w, ink(1, 0.85f * faint), 0, 2.0f * u);
        to->AddCircleFilled(top, knob, ink(1, (now.held ? 0.7f : 0.45f) * faint));
        to->AddCircle(top, knob, ink(0, 0.5f * faint), 0, 1.5f * u);
    };
    stick(l.stick, touch_.left(), 24 * u);
    stick(l.look, touch_.right(), 15 * u);
    if (!touch_.right().held) label(ImVec2(l.look.x, l.look.y - l.look.w - 9 * u), qilin::text::say("mouse").c_str(), 13 * u, ink(1, 0.7f));
}

bool Menu::confirmed_button(const char* label, const char* what, const char* yes) {
    if (ImGui::Button(label)) ImGui::OpenPopup(label);
    bool confirmed = false;
    if (ImGui::BeginPopup(label)) {
        ImGui::SetNavCursorVisible(true);  // (Cancel is highlighted whatever opened it: a hidden highlight takes no key and no button)
        ImGui::PushTextWrapPos(ImGui::GetMainViewport()->WorkSize.x * 0.7f);
        ImGui::TextUnformatted(what);
        if (ImGui::IsWindowAppearing()) question_ = what;
        ImGui::PopTextWrapPos();
        if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
        ImGui::SetItemDefaultFocus();
        ImGui::SameLine();
        if (ImGui::Button(yes)) confirmed = true, ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    return confirmed;
}

const std::pair<const char*, void (Menu::*)()>* Menu::pages() {
    static constexpr std::pair<const char*, void (Menu::*)()> kAll[kPages] = {
        {"Controls", &Menu::controls_page}, {"Display", &Menu::display_page}, {"Game", &Menu::game_page}, {"Play", &Menu::play_page},
        {"Captain", &Menu::captain_page}, {"Journal", &Menu::journal_page}, {"Mods", &Menu::mods_page}, {"Search", &Menu::search_page}};
    return kAll;
}

void Menu::draw_menu() {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    was_seeing_ = std::exchange(seeing_, false);
    ImGui::SetNextWindowBgAlpha(was_seeing_ ? 0.1f : s_.menu_contrast ? 1.0f : 0.88f);  // (the picture changes under the slider: it is to be seen)
    // (A controller's Y puts an option back: kept from ImGui, which types a slider's value with it.)
    ::ImGui::SetKeyOwner(ImGuiKey_GamepadFaceUp, ::ImGui::GetID("##resets"));
    // close() clears ImGui's focus, and ImGui focuses a window by itself only when it is new or missed a frame:
    // with no frames between visits the window would open unfocused, and a controller or the keyboard can't move in it
    // (ToyCommander issue 11). So it is focused at the first frame of every visit.
    if (std::exchange(focus_next_, false)) {
        ImGui::SetNextWindowFocus();
        ImGui::SetNavCursorVisible(true);  // (the first press of a controller's A or Enter counts: a hidden highlight takes none)
    }
    ImGui::Begin("Settings", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::Text("%s - settings (the game is paused)", game_title_.c_str());
    // Close and Quit, top right on every page, as in the other recomps.
    const ImGuiStyle& st = ImGui::GetStyle();
    const float buttons = ImGui::CalcTextSize(finger_menu_ ? "Close" : kCloseLabel).x + ImGui::CalcTextSize("Quit the game").x +
                          4 * st.FramePadding.x + st.ItemSpacing.x;
    const float available = ImGui::GetContentRegionAvail().x;
    const float offset = available - buttons;
    if (offset >= ImGui::GetItemRectMax().x - ImGui::GetCursorScreenPos().x + st.ItemSpacing.x)
        ImGui::SameLine(ImGui::GetCursorPosX() + offset);
    watch_options(false);
    if (ImGui::Button(finger_menu_ ? "Close" : kCloseLabel)) close_asked_ = true;
    if (available >= buttons) ImGui::SameLine();
    // Asked first: it's beside Close, and a press meant for that lost the race under way.
    if (std::exchange(quit_wanted_, false)) ImGui::OpenPopup("Quit the game");
    const uint32_t unsaved = hooks_.unsaved ? hooks_.unsaved() : 0;
    std::string question = "Quit? Anything since the game last saved is lost.";
    if (unsaved >= 120) question += '\n', question += "Minutes played since then: " + std::to_string(unsaved / 60);
    const bool quit = confirmed_button("Quit the game", question.c_str(), "Quit");
    // A controller alone: B closes the menu, as Start does, and the shoulder
    // buttons turn its pages, when they aren't a popup's, a list's or a value's.
    if (!nav_busy_ && capture_ < 0) {
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) close_asked_ = true;
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false)) select_page_ = (page_ + kPages - 1) % kPages;
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false)) select_page_ = (page_ + 1) % kPages;
        if (ctrl_and(ImGuiKey_PageUp)) select_page_ = (page_ + kPages - 1) % kPages;
        if (ctrl_and(ImGuiKey_PageDown)) select_page_ = (page_ + 1) % kPages;
        if (ctrl_and(ImGuiKey_F)) select_page_ = kSearchPage;
        heading_keys();
    }
    if (!pause_why_.empty()) warn(pause_why_);
    ImGui::Separator();
    if (welcome_) {
        ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.45f);
        welcome_page();
        ImGui::PopItemWidth();
    } else if (ImGui::BeginTabBar("pages")) {
        const int wanted = std::exchange(select_page_, -1);
        for (int k = 0; k < kPages; ++k)
            if (ImGui::BeginTabItem(pages()[k].first, nullptr, k == wanted ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None)) {
                // (Turned with the mouse while a key was awaited, the next key
                // pressed went to a control out of sight.)
                if (std::exchange(page_, k) != k) capture_ = -1, note_.clear(), earlier_listed_ = indexed_ = mods_listed_ = false, to_scroll_ = 3, focus_heading_ = 0;
                // The page alone scrolls: Close, Quit and the tabs went off the top with it, and a finger or a mouse had to
                // come all the way back for them. (In a very small window the whole menu scrolls: they'd leave the page no room.)
                const ImVec2 room = ImGui::GetContentRegionAvail();
                const bool own = room.y >= 6 * ImGui::GetFrameHeightWithSpacing() && room.x >= 30 * ImGui::GetFontSize();
                watch_options(true);
                if (own) ImGui::BeginChild("page", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NavFlattened);
                ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.45f);
                (this->*pages()[k].second)();
                ImGui::PopItemWidth();
                // Each page where it was left. (How long it is, is known only once it was drawn.)
                if (!find_target_.empty() || to_heading_ >= 0) to_scroll_ = 0;
                if (to_scroll_ > 0) --to_scroll_, ImGui::SetScrollY(scroll_[size_t(k)]);
                else scroll_[size_t(k)] = ImGui::GetScrollY();
                to_heading_ = -1;
                if (preview_scroll_ >= 0) ImGui::SetScrollY(preview_scroll_ * ImGui::GetScrollMaxY());
                if (own) ImGui::EndChild();
                watch_options(false);
                speak_page(pages()[k].first);
                ImGui::EndTabItem();
            }
        ImGui::EndTabBar();
    }
    nav_busy_ = ImGui::IsAnyItemActive() || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup) || capture_ >= 0 || pad_quiet_;
    ImGui::g_drawn = nullptr;
    ImGui::End();
    if (quit) {
        close();
        quit_ = true;
    }
}

void Menu::chosen(platform::Quality quality, double load, bool gone_over) {
    save();
    std::string said = quality == platform::Quality::Best ? "Found: the best picture suits this computer." : quality == platform::Quality::Balanced
                           ? "Found: the balanced picture suits this computer." : "Found: the light picture suits this computer.";
    if (load > 0) said += ' ', said += "The graphics card is busy for " + std::to_string(int(std::min(load, 1.0) * 100 + 0.5)) + "% of the time with it.";
    if (gone_over) said += " It is too slow for this frame rate: a lower one on the Display page helps.";
    banner(std::move(said));
}

bool Menu::waits(bool connected) {
    ImGui::BeginDisabled(!connected);
    return connected;
}
void Menu::waited(bool connected) {
    ImGui::EndDisabled();
    if (!connected) dim_beside("(not connected to the game yet)");
}

// The picture's shape: the game's cameras widen to it.
void Menu::aspect_combo() {
    struct Shape {
        uint32_t w, h;
        const char* name;
    };
    static const Shape kShapes[] = {
        {0, 0, "Auto (the screen's shape)"}, {4, 3, "4:3 (the original)"}, {5, 4, "5:4"}, {3, 2, "3:2"}, {16, 10, "16:10"},
        {16, 9, "16:9"}, {21, 9, "21:9 ultrawide"}, {32, 9, "32:9 super ultrawide"}, {48, 9, "48:9"},
    };
    std::string current = std::to_string(s_.aspect_w) + ":" + std::to_string(s_.aspect_h);
    for (const Shape& k : kShapes)
        if (k.w == s_.aspect_w && k.h == s_.aspect_h) current = k.name;
    waits(bool(hooks_.aspect));
    if (begin_list("Aspect ratio", current.c_str())) {
        for (const Shape& k : kShapes)
            if (ImGui::Selectable(k.name, k.w == s_.aspect_w && k.h == s_.aspect_h)) s_.aspect_w = k.w, s_.aspect_h = k.h, changed();
        end_list();
    }
    resets(&platform::Settings::aspect_w, &platform::Settings::aspect_h);
    if (hooks_.aspect) dim_beside("(wider: more at the sides)");
    waited(bool(hooks_.aspect));

    // The render resolution, with the size it gives at the shape shown.
    const float aspect = renderer_.picture().aspect;
    auto size_of = [&](uint32_t lines) {
        platform::Settings t = s_;
        t.resolution = lines;
        uint32_t sx = 1, sy = 1;
        platform::resolution_scale(t, aspect, hooks_.height * lines, &sx, &sy, hooks_.height);
        return std::to_string(hooks_.width * sx) + "x" + std::to_string(hooks_.height * sy);
    };
    const std::string now = std::to_string(hooks_.width * renderer_.resolution_scale_x()) + "x" + std::to_string(hooks_.height * renderer_.resolution_scale_y());
    // (The size in use is auto's only while auto is chosen.)
    const std::string names[5] = {s_.resolution ? std::string("Auto (the window's size)") : "Auto (the window's size: " + now + ")", "1x, " + size_of(1) + " (the original)", "2x, " + size_of(2),
                                  "3x, " + size_of(3), "4x, " + size_of(4)};
    waits(bool(hooks_.hud));
    {
        static const char* const kHud[] = {"At the screen's edges", "In the middle 4:3 (as on a 4:3 TV)", "Stretched (as the game draws it)"};
        int hud = int(s_.hud);
        if (list("HUD (wider than 4:3)", &hud, kHud, 3)) s_.hud = platform::Settings::Hud(hud), changed();
        resets(&platform::Settings::hud);
    }
    waited(bool(hooks_.hud));
    waits(bool(hooks_.open_view));
    {
        int view = int(s_.open_view);
        if (ImGui::SliderInt("View at sea and in battles", &view, 100, 150, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.open_view = uint32_t(view), changed();
        resets(&platform::Settings::open_view);
    }
    waited(bool(hooks_.open_view));
    waits(bool(hooks_.beside_pages));
    {
        static const char* const kBeside[] = {"Black", "The page itself, blurred"};
        int beside = int(s_.beside_pages);
        if (list("Beside pages and films", &beside, kBeside, 2)) s_.beside_pages = platform::Settings::BesidePages(beside), changed();
        resets(&platform::Settings::beside_pages);
    }
    waited(bool(hooks_.beside_pages));
    if (hooks_.films) {
        static const char* const kFilms[] = {"Original (the game's own)", "Finer", "Finer, without blocks and grain"};
        int films = int(s_.films);
        if (list("Enlarged films", &films, kFilms, 3)) s_.films = platform::Settings::Films(films), changed();
        resets(&platform::Settings::films);
    }
    waits(bool(hooks_.resolution));
    if (begin_list("Render resolution", names[std::min<uint32_t>(s_.resolution, 4)].c_str())) {
        for (uint32_t k = 0; k <= 4; ++k)
            if (ImGui::Selectable(names[k].c_str(), s_.resolution == k)) s_.resolution = k, changed();
        end_list();
    }
    resets(&platform::Settings::resolution);
    waited(bool(hooks_.resolution));
    if (hooks_.spared_size) dim("(lower than the window's for now: the battery is spared, or this device has to cool down)");
    else if (hooks_.eased_size) dim("(lower than the window's: the graphics card is too slow for it; choose one yourself to keep it)");
    // (Auto names the size in use itself.)
    if (const gfx::Renderer::Refusals refused = renderer_.refusals(); s_.resolution && refused.scale_x) {
        uint32_t sx = 1, sy = 1;
        platform::resolution_scale(s_, aspect, hooks_.height * s_.resolution, &sx, &sy, hooks_.height);
        if (sx == refused.scale_x && sy == refused.scale_y)
            if (const std::string note = refused_resolution(sx, sy, renderer_.resolution_scale_x(), renderer_.resolution_scale_y(),
                                                            refused.scale == gfx::Renderer::Refusals::Why::Memory, hooks_.width, hooks_.height);
                !note.empty())
                warn(note);
    }
    // (Looked at from the menu, the paused picture stayed the same.)
    if (hooks_.aspect || hooks_.hud || hooks_.resolution) dim("The shape, the HUD and the resolution change when the game goes on.");
}

void Menu::display_page() {
    bool original = bool(s_.enhanced_display);
    if (ImGui::Checkbox("Compare with the original picture", &original)) {
        set_original_display(s_, original);
        changed();
    }
    if (original) {
        ImGui::TextWrapped("Close the menu to look at the game as it was first drawn. Untick this to have your own display settings back.");
        return;
    }
#if !defined(QILIN_MENU_HANDHELD)  // iPadOS and Android: the whole screen, always
    ImGui::SeparatorText("Window");
    const bool game_mode = platform::Window::in_game_mode();  // (the box is the desktop's there)
    bool full = game_mode ? s_.fullscreen : window_.fullscreen();
    if (ImGui::Checkbox("Full screen (F11 or Alt+Enter)", &full)) {
        if (game_mode) s_.fullscreen = full;
        else window_.request_fullscreen(full);
    }
    int on = -1;
    if (const std::vector<std::string> screens = window_.screens(&on); screens.size() > 1) {
        if (begin_list("Screen", on >= 0 ? screens[size_t(on)].c_str() : "?")) {
            for (int k = 0; k < int(screens.size()); ++k)
                if (ImGui::own_choice(screens[size_t(k)].c_str(), k == on)) window_.request_screen(k);
            end_list();
        }
    }
    window_size();
#endif
    quick_choices();
    ImGui::SeparatorText("Picture");
    aspect_combo();
    int scaling = int(s_.scaling);
    bool any = false;
    any |= ImGui::RadioButton("Whole multiples (sharpest)", &scaling, int(platform::Settings::Scaling::Integer));
    part();
    beside(box_width("Fit (keeps its shape)"));
    any |= ImGui::RadioButton("Fit (keeps its shape)", &scaling, int(platform::Settings::Scaling::Fit));
    part();
    beside(box_width("Fill the window"));
    any |= ImGui::RadioButton("Fill the window", &scaling, int(platform::Settings::Scaling::Stretch));
    if (any) s_.scaling = platform::Settings::Scaling(scaling), changed();
    resets(&platform::Settings::scaling);
    if (ImGui::Checkbox("Smooth (bilinear; off: sharp pixels)", &s_.smooth)) changed();
    resets(&platform::Settings::smooth);
    bool fsr3 = false;
    const gfx::Renderer::Refusals refused = renderer_.refusals();
    const auto say_refused = [](const char* name, gfx::Renderer::Refusals::Why why) {
        if (why != gfx::Renderer::Refusals::Why::No) warn(refused_option(name, why == gfx::Renderer::Refusals::Why::Memory));
    };
    {
        // Anti-aliasing: one of SMAA and FSR 3 (in its mode), or neither.
        using Fsr3 = platform::Settings::Fsr3;
        static const char* const kAa[] = {"Off", "SMAA", "AMD FSR 3: native", "AMD FSR 3: quality (1.5x)", "AMD FSR 3: balanced (1.7x)",
                                          "AMD FSR 3: performance (2x)"};
        const bool has_scene = bool(hooks_.scene);  // (without it FSR 3 has nothing to work on: not offered)
        int aa = has_scene && s_.fsr3 != Fsr3::Off ? 1 + int(s_.fsr3) : s_.smaa ? 1 : 0;
        if (list("Anti-aliasing", &aa, kAa, has_scene ? 6 : 2)) s_.smaa = aa == 1, s_.fsr3 = aa >= 2 ? Fsr3(aa - 1) : Fsr3::Off, changed();
        resets(&platform::Settings::smaa, &platform::Settings::fsr3);
        dim_beside(aa >= 3   ? "(the 3D scene smoothed over frames, drawn smaller and upscaled)"
                   : aa == 2 ? "(the 3D scene smoothed over frames)"
                             : "(smooths jagged edges; with a higher render resolution, smoother still)");
        fsr3 = aa >= 2;
        if (!has_scene) dim("(AMD FSR 3: not connected to the game yet)");
        if (aa == 1) say_refused("SMAA", refused.smaa);
        if (fsr3) say_refused("FSR 3", refused.fsr3);
        if (fsr3) {
            if (ImGui::Checkbox("FSR 3 frame generation", &s_.fsr3_fg)) changed();
            resets(&platform::Settings::fsr3_fg);
            dim_beside("(a frame made between each two; best with vsync)");
            if (s_.fsr3_fg && refused.fsr3 == gfx::Renderer::Refusals::Why::No) say_refused("FSR 3 frame generation", refused.fsr3_fg);
        }
    }
    if (ImGui::Checkbox("AMD FSR 1 upscaling", &s_.fsr)) changed();
    resets(&platform::Settings::fsr);
    dim_beside(s_.scaling == platform::Settings::Scaling::Integer ? "(not at whole multiples)"
                                                                  : "(where the picture is shown larger than it's drawn)");
    if (s_.fsr) say_refused("FSR 1", refused.fsr);
    if (s_.fsr || fsr3) {  // FSR 1's and FSR 3's
        int sharp = int(s_.sharpness);
        if (ImGui::SliderInt("FSR sharpness", &sharp, 0, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.sharpness = uint32_t(sharp), changed();
        seeing_ |= ImGui::IsItemActive();
        resets(&platform::Settings::sharpness);
    }
    if (!s_.fsr && !fsr3) {
        int sharp = int(s_.sharpening);
        if (ImGui::SliderInt("Sharpening", &sharp, 0, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.sharpening = uint32_t(sharp), changed();
        resets(&platform::Settings::sharpening);
        dim_beside("(0: the picture as it's drawn)");
    }
    int look = int(s_.look);
    any = ImGui::RadioButton("Plain", &look, int(platform::Settings::Look::Plain));
    part();
    beside(box_width("CRT television"));
    any |= ImGui::RadioButton("CRT television", &look, int(platform::Settings::Look::Crt));
    if (any) s_.look = platform::Settings::Look(look), changed();
    resets(&platform::Settings::look);
    if (s_.look == platform::Settings::Look::Crt) {
        int scan = int(s_.scanlines), mask = int(s_.mask);
        if (ImGui::SliderInt("Scanlines", &scan, 0, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.scanlines = uint32_t(scan), changed();
        seeing_ |= ImGui::IsItemActive();
        resets(&platform::Settings::scanlines);
        if (ImGui::SliderInt("Phosphor stripes", &mask, 0, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.mask = uint32_t(mask), changed();
        seeing_ |= ImGui::IsItemActive();
        resets(&platform::Settings::mask);
    }
    const auto percent = [&](const char* label, uint32_t platform::Settings::*value, int least, int most) {
        int v = int(s_.*value);
        if (ImGui::SliderInt(label, &v, least, most, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.*value = uint32_t(v), changed();
        seeing_ |= ImGui::IsItemActive();
        resets(value);
    };
    if (ImGui::TreeNode("Colours")) {
        percent("Brightness", &platform::Settings::brightness, 50, 150);
        percent("Contrast", &platform::Settings::contrast, 50, 150);
        percent("Gamma (higher: the dark parts lighter)", &platform::Settings::gamma, 50, 200);
        percent("Saturation", &platform::Settings::saturation, 0, 200);
        static const char* const kAids[] = {"Off", "Red-green (protanopia)", "Red-green (deuteranopia)", "Blue-yellow (tritanopia)"};
        int aid = int(s_.colour_aid);
        if (list("Colour blindness aid", &aid, kAids, 4)) s_.colour_aid = platform::Settings::ColourAid(uint8_t(aid)), changed();
        resets(&platform::Settings::colour_aid);
        if (s_.colour_aid != platform::Settings::ColourAid::Off) percent("Strength of the aid", &platform::Settings::colour_aid_strength, 0, 100);
        int warm = s_.warmth;
        if (ImGui::SliderInt("Warmth", &warm, -100, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.warmth = warm, changed();
        resets(&platform::Settings::warmth);
        dim_beside("(below 0 bluer, above it redder)");
        percent("Brown of an old print", &platform::Settings::sepia, 0, 100);
#if !defined(QILIN_MENU_HANDHELD)
        if (ImGui::Checkbox("By the screen's own colour profile", &s_.screen_colours)) changed();
        resets(&platform::Settings::screen_colours);
        dim_beside(s_.screen_colours && !hooks_.screen ? "(this screen's has nothing to change)" : "(for a wide-gamut screen, where all is too strong)");
#endif
        if (ImGui::Button("Colours as the game's"))
            s_.brightness = s_.contrast = s_.gamma = s_.saturation = 100, s_.warmth = 0, s_.sepia = 0, changed();
        ImGui::TreePop();
    }
    if (ImGui::Checkbox("Vsync (off: the lowest latency, may tear)", &s_.vsync)) changed();
    resets(&platform::Settings::vsync);
    {
        const int hertz = int(window_.refresh_rate() + 0.5f);
        const std::string display = hertz > 0 ? "The display's refresh rate (" + std::to_string(hertz) + " Hz)" : "The display's refresh rate";
        const char* const kRates[] = {"Original (the game's own)", "60", display.c_str(), "Unlimited", "A number of my own", "Just under the display's (G-Sync, FreeSync)"};
        waits(bool(hooks_.frame_rate));
        int rate = int(s_.frame_rate);
        if (list("Frame rate", &rate, kRates, 6)) s_.frame_rate = platform::Settings::FrameRate(rate), changed();
        resets(&platform::Settings::frame_rate);
        waited(bool(hooks_.frame_rate));
        const bool spared = s_.spare_battery && window_.on_battery(), thirty = s_.battery_way == platform::Settings::BatteryWay::Thirty;
        if (window_.cooling() == platform::Cooling::kMost) dim("(30 at most until this device has cooled down)");
        else if (window_.saves_power()) dim(thirty ? "(30 at most while this device saves its battery)" : "(60 at most while this device saves its battery)");
        else if (spared) dim(thirty ? "(30 at most while the computer runs on its battery)" : "(60 at most while the computer runs on its battery)");
        else if (window_.hot()) dim("(60 at most until this device has cooled down)");
        else if (hooks_.eased_processor) dim(("(" + std::to_string(int(hooks_.eased_to + 0.5f)) + " at most: the processor is too slow for more; choose another to keep it)").c_str());
        else if (hooks_.eased_rate) dim(("(" + std::to_string(int(hooks_.eased_to + 0.5f)) + " at most: the graphics card is too slow for more; choose another to keep it)").c_str());
        if (hooks_.frame_rate && s_.frame_rate == platform::Settings::FrameRate::Limit) {
            int limit = int(s_.frame_rate_limit);
            if (ImGui::SliderInt("Frames a second", &limit, int(platform::Settings::kLeastFrameRate), int(platform::Settings::kMostFrameRate), "%d",
                                 ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic))
                s_.frame_rate_limit = uint32_t(limit), changed();
            resets(&platform::Settings::frame_rate_limit);
            if (s_.vsync) dim("(with vsync, no more than the display's refresh rate)");
        }
        if (s_.frame_rate == platform::Settings::FrameRate::Under) dim("(for a display whose refresh follows the game, with that and vsync on: no tearing and less delay)");
#if !defined(QILIN_MENU_HANDHELD)
        if (s_.vsync && rate <= int(platform::Settings::FrameRate::Sixty)) {
            if (ImGui::Checkbox("Full screen at a multiple of 60 Hz", &s_.match_refresh)) changed();
            resets(&platform::Settings::match_refresh);
        }
        if (ImGui::Checkbox("30 pictures a second while another window is in front", &s_.rest_away)) changed();
        resets(&platform::Settings::rest_away);
#endif
        if (window_.has_battery() || s_.spare_battery) {
            if (ImGui::Checkbox("Spare the battery whenever it isn't charging", &s_.spare_battery)) changed();
            resets(&platform::Settings::spare_battery);
            static const char* const kWays[] = {"60 pictures a second at most", "60, and a lower render resolution", "30, and a lower render resolution"};
            int way = int(s_.battery_way);
            if (list("To spare it", &way, kWays, 3)) s_.battery_way = platform::Settings::BatteryWay(way), changed();
            resets(&platform::Settings::battery_way);
        }
    }
    if (ImGui::Checkbox("Low latency (at most one frame waiting)", &s_.low_latency)) changed();
    resets(&platform::Settings::low_latency);
#if defined(QILIN_MENU_HANDHELD)
    if (ImGui::Checkbox("Frame times", &s_.performance_overlay)) changed();
#else
    if (ImGui::Checkbox("Frame times (F3)", &s_.performance_overlay)) changed();
#endif
    overlay_options();
    {
        // (Taken when the slider is let go: the menu would move under the mouse.)
        int size = int(s_.menu_size);
        if (ImGui::SliderInt("Size of this menu", &size, 75, 200, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.menu_size = uint32_t(size), changed();
        if (!ImGui::IsItemActive()) menu_size_ = s_.menu_size;
        resets(&platform::Settings::menu_size);
    }
    if (ImGui::Checkbox("High contrast (this menu and the notices)", &s_.menu_contrast)) changed();
    resets(&platform::Settings::menu_contrast);
    if (platform::speech::available()) {
        static const char* const kRead[] = {"When a screen reader is running", "Always", "Never"};
        int read = int(s_.read_aloud);
        if (list("Read this menu aloud", &read, kRead, 3)) s_.read_aloud = platform::Settings::ReadAloud(read), changed();
        resets(&platform::Settings::read_aloud);
    }
    if (ImGui::Button("Look at the picture")) peek_ = true;
    dim_beside(finger_menu_ ? "(touch the screen to come back)" : "(any key or button comes back)");
#if defined(QILIN_MENU_HANDHELD)
    if (ImGui::Button("Save a screenshot")) screenshot_wanted_ = true;
#else
    if (ImGui::Button("Save a screenshot (F12)")) screenshot_wanted_ = true;
#endif
    if (screenshot_note_.empty()) dim_beside("(the picture without this menu)");
    else dim(screenshot_note_.c_str());
    screenshot_options();
    if (hooks_.resolution && ImGui::Checkbox("Screenshots at four times the game's size", &s_.screenshot_large)) changed();
    if (hooks_.resolution) resets(&platform::Settings::screenshot_large);
    if (hooks_.hide_2d) {
        bool bare = !s_.screenshot_hud;
        if (ImGui::Checkbox("Screenshots without the game's own signs", &bare)) s_.screenshot_hud = !bare, changed();
        resets(&platform::Settings::screenshot_hud);
#if defined(QILIN_MENU_HANDHELD)
        dim("(both for a screenshot in play, not one from this menu)");
#else
        dim("(both for F12 in play, not a screenshot from this menu)");
#endif
    }

    picture_options();

    ImGui::SeparatorText("HUD");
    waits(bool(hooks_.hud_placement));
    {
        static const char* const kPlacement[] = {"Original", "Custom"};
        int placement = int(s_.hud_placement);
        if (list("HUD placement", &placement, kPlacement, 2))
            s_.hud_placement = platform::Settings::HudPlacement(placement), changed();
        resets(&platform::Settings::hud_placement, &platform::Settings::hud_inset_x, &platform::Settings::hud_inset_y);
        if (s_.hud_placement == platform::Settings::HudPlacement::Custom) {
            int x = int(s_.hud_inset_x), y = int(s_.hud_inset_y);
            if (ImGui::SliderInt("Horizontal inset", &x, 0, 25, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.hud_inset_x = uint32_t(x), changed();
            if (ImGui::SliderInt("Vertical inset", &y, 0, 25, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.hud_inset_y = uint32_t(y), changed();
        }
        int size = int(s_.hud_size);
        if (ImGui::SliderInt("HUD size", &size, 50, 150, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.hud_size = uint32_t(size), changed();
        resets(&platform::Settings::hud_size);
        if (ImGui::Button("HUD back to the original")) {
            s_.hud_size = 100;
            s_.hud_placement = platform::Settings::HudPlacement::Original;
            s_.hud_inset_x = s_.hud_inset_y = 0;
            changed();
        }
        if (hooks_.hud_placement) dim("Corner HUD groups move together; central messages stay centred. Placement updates when play resumes.");
    }
    waited(bool(hooks_.hud_placement));

    if (hooks_.hide_2d) {
        bool hide = hud_hidden_;
#if defined(QILIN_MENU_HANDHELD)
        if (ImGui::Checkbox("Hide the game's own signs in 3D scenes", &hide)) hide_hud(hide);
#else
        if (ImGui::Checkbox("Hide the game's own signs in 3D scenes (Ctrl+F12)", &hide)) hide_hud(hide);
#endif
    }

    ImGui::SeparatorText("Enhancements");
    const uint32_t most = renderer_.max_anisotropy();
    if (most > 1) {
        waits(bool(hooks_.anisotropy));
        // (A setting past this GPU's most is used at that.)
        const uint32_t chosen = std::min(s_.anisotropy, most);
        const std::string label = chosen <= 1 ? std::string("Off (the game's own)") : std::to_string(chosen) + "x";
        if (begin_list("Anisotropic filtering", label.c_str())) {
            for (uint32_t level = 1; level <= most; level *= 2)
                if (ImGui::Selectable(level == 1 ? "Off (the game's own)" : (std::to_string(level) + "x").c_str(), chosen == level))
                    s_.anisotropy = level, changed();
            end_list();
        }
        resets(&platform::Settings::anisotropy);
        if (hooks_.anisotropy) dim_beside("(the 3D world's textures)");
        waited(bool(hooks_.anisotropy));
    } else {
        dim("Anisotropic filtering: this GPU doesn't have it.");
    }
    if (hooks_.scene_effects) {
        static const char* const kShades[] = {"Off (the game's own)", "Light", "Strong"};
        int shade = int(std::min<uint32_t>(s_.corner_shade, 2));
        if (list("Soft shade in corners", &shade, kShades, 3)) s_.corner_shade = uint32_t(shade), changed();
        resets(&platform::Settings::corner_shade);
        dim_beside("(where things meet and touch the ground)");
        int glow = int(s_.glow);
        if (ImGui::SliderInt("Glow of bright things", &glow, 0, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.glow = uint32_t(glow), changed();
        resets(&platform::Settings::glow);
    }
    if (hooks_.fine_colours) {
        if (ImGui::Checkbox("Finer steps of colour", &s_.fine_colours)) changed();
        resets(&platform::Settings::fine_colours);
        dim_beside("(no bands in the sky and the haze; 10 bits where the screen has them)");
    }
    if (hooks_.texture_filter) {
        if (ImGui::Checkbox("Less glitter far away", &s_.texture_levels)) changed();
        resets(&platform::Settings::texture_levels);
        dim_beside("(smaller sizes made for the textures that have none)");
        static const char* const kDetails[] = {"Original (the game's own)", "Sharper", "Sharpest"};
        int detail = int(std::min<uint32_t>(s_.texture_detail, 2));
        if (list("Textures far away", &detail, kDetails, 3)) s_.texture_detail = uint32_t(detail), changed();
        resets(&platform::Settings::texture_detail);
        static const char* const kEnlarged[] = {"Original (the game's own)", "Smoother: letters, pages and the map", "Smoother: everything"};
        int enlarged = int(s_.texture_enlarging);
        if (list("Enlarged textures", &enlarged, kEnlarged, 3)) s_.texture_enlarging = platform::Settings::TextureEnlarging(enlarged), changed();
        resets(&platform::Settings::texture_enlarging);
    }
    waits(bool(hooks_.textures));
    if (ImGui::Checkbox("Texture packs", &s_.texture_packs)) changed();
    resets(&platform::Settings::texture_packs);
    beside(button_width("Reload"));
    if (ImGui::Button("Reload") && hooks_.reload_textures) hooks_.reload_textures();
    beside(box_width("Save the textures drawn"));
    if (ImGui::Checkbox("Save the textures drawn", &s_.dump_textures)) changed();
    resets(&platform::Settings::dump_textures);
#if !defined(QILIN_MENU_HANDHELD)
    beside(button_width("Open the textures folder"));
    if (ImGui::Button("Open the textures folder")) open_folder(folder_ / "textures");
#endif
    waited(bool(hooks_.textures));
    if (hooks_.textures) dim("(textures/load and textures/dump in the data folder: <width>x<height>_<hash>.png)");
    ImGui::SeparatorText("Graphics device");
    dim(("In use: " + renderer_.device_name() + ".").c_str());
    if (const std::vector<std::string>& cards = renderer_.cards(); cards.size() > 1 || !s_.graphics_card.empty()) {
        const bool there = s_.graphics_card.empty() || std::ranges::find(cards, s_.graphics_card) != cards.end();
        const std::string chosen = s_.graphics_card.empty() ? std::string("The best one") : s_.graphics_card + (there ? "" : " (can't be used now)");
        if (begin_list("Graphics card", chosen.c_str())) {
            if (ImGui::Selectable("The best one", s_.graphics_card.empty())) s_.graphics_card.clear(), changed();
            for (const std::string& name : cards)
                if (ImGui::own_choice(name.c_str(), s_.graphics_card == name)) s_.graphics_card = name, changed();
            end_list();
        }
        resets(&platform::Settings::graphics_card);
        if (const std::string& why = renderer_.card_refused(); !why.empty()) warn("The one chosen when the game started isn't in use: " + why + ".");
        dim("The graphics card changes at the game's next start.");
    }
    ImGui::Separator();
    if (confirmed_button("This page back to the defaults", kDisplayDefaults, "Reset")) {
        platform::default_display(s_);
        changed();
    }
    reset_help();
}

// One more thing a control presses (the same twice is once).
void Menu::add_press(uint32_t control, const std::string& name) {
    auto& list = control >= uint32_t(kExtraCapture) ? s_.extra_keys[control - uint32_t(kExtraCapture)]
                 : control >= uint32_t(kOwnCapture) ? s_.own_keys[platform::kSceneActions[control - uint32_t(kOwnCapture)].name] : s_.keys[control];
    const uint16_t press = platform::press_named(name);
    if (std::ranges::none_of(list, [&](const std::string& k) { return platform::press_named(k) == press; })) list.push_back(name);
}

// What every button does in each part of the game, by the button the player has for it.
void Menu::scene_buttons_list() {
    if (!game_ || !ImGui::CollapsingHeader("What the buttons do in each part of the game")) return;
    using platform::Scene;
    static constexpr std::pair<Scene, const char*> kScenes[] = {
        {Scene::Sailing, "Sailing"}, {Scene::Battle, "Ship battle"}, {Scene::Duel, "Sword fight"},
        {Scene::Land, "Land battle"}, {Scene::Sneaking, "Sneaking"}, {Scene::Screens, "Menus and stories"}};
    for (const auto& [scene, name] : kScenes) {
        std::string line;
        for (uint32_t c = 0; c < platform::kControlCount; ++c)
            if (const char* const does = game_->does(scene, platform::Control(c)); does && s_.pad[c] != platform::kControlCount)
                line += (line.empty() ? "" : ",  ") + qilin::text::say(pad_label(s_.pad[c])) + ": " + qilin::text::say(does);
        ImGui::BulletText("%s", qilin::text::say(name).c_str());
        ImGui::Indent();
        ::ImGui::TextWrapped("%s", line.c_str());
        ImGui::Unindent();
    }
}

void Menu::controls_page() {
    ImGui::SeparatorText("Controllers");
    int n = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&n);
    for (int i = 0; i < n; ++i) {
        const char* name = SDL_GetGamepadNameForID(ids[i]);
        const int port = input_ ? input_->port_of(ids[i]) : -1;
        if (port >= 0) ImGui::BulletText("Controller %d: %s", port + 1, name ? name : "a controller");
        else ImGui::BulletText("%s%s", name ? name : "A controller", input_ ? " (not used: four at most)" : "");
    }
    SDL_free(ids);
    // (One read through Windows' XInput, which SDL didn't list, was left out:
    // "None connected" with a controller in the hand.)
    for (uint32_t port = 0; port < direct_there_.size(); ++port)
        if (direct_there_[port]) ImGui::BulletText("Controller %u (read through Windows' XInput)", port + 1), ++n;
    if (n == 0 && input_)
        for (const std::string& name : input_->refused_pads())
            warn(name + ": connected, but this account may not read it. Install the steam-devices package (or its udev rules), connect it again and start the game anew.");
    if (n == 0) dim(touch_device_ ? "None connected: touch the screen in the game to play with the controls drawn on it."
                                  : "None connected: the keyboard and the mouse play.");
    else if (n > 1) dim("They all play as one.");
    if (input_) name_keys_setting(), touch_settings();
    if (hooks_.rumble && ImGui::Checkbox("Rumble", &s_.rumble)) changed();
    if (hooks_.rumble) resets(&platform::Settings::rumble);
    if (hooks_.rumble && s_.rumble) {
        int strength = int(s_.rumble_strength);
        if (ImGui::SliderInt("Rumble strength", &strength, 0, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp))
            s_.rumble_strength = uint32_t(strength), changed();
        resets(&platform::Settings::rumble_strength);
        if (input_) {
            beside(button_width("Try it"));
            if (ImGui::Button("Try it")) input_->try_rumble();
        }
    }
    int zone = int(s_.stick_deadzone);
    if (ImGui::SliderInt("Stick dead zone", &zone, 0, 50, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.stick_deadzone = uint32_t(zone), changed();
    resets(&platform::Settings::stick_deadzone);
    dim_beside("(0: the game's own only)");
    int answer = int(s_.stick_sensitivity);
    if (ImGui::SliderInt("Stick sensitivity", &answer, 50, 200, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.stick_sensitivity = uint32_t(answer), changed();
    resets(&platform::Settings::stick_sensitivity);
    dim_beside("(lower: finer near the centre)");
    int speed = int(s_.pointer_speed);
    if (ImGui::SliderInt("Pointer speed", &speed, 10, 400, "%d%%", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic))
        s_.pointer_speed = uint32_t(speed), changed();
    resets(&platform::Settings::pointer_speed);
    dim_beside("(how fast a stick moves the mouse's pointer)");
    // Two buttons or sticks change places: whatever has the one gets the other.
    const auto swapped = [&](std::initializer_list<std::pair<platform::Control, platform::Control>> pairs, bool change) {
        bool all = true;
        for (const auto& [a, b] : pairs) {
            all &= s_.pad[a] == b && s_.pad[b] == a;
            if (!change) continue;
            for (platform::Control& from : s_.pad) from = from == a ? b : from == b ? a : from;
        }
        return all;
    };
    const auto swap_box = [&](const char* label, std::initializer_list<std::pair<platform::Control, platform::Control>> pairs) {
        bool on = swapped(pairs, false);
        if (ImGui::Checkbox(label, &on)) swapped(pairs, true), changed();
    };
    swap_box("A and B, X and Y swapped", {{platform::kCtlA, platform::kCtlB}, {platform::kCtlX, platform::kCtlY}});
    dim_beside("(as the letters are on a Nintendo controller)");
    swap_box("The sticks swapped", {{platform::kCtlLeftStickUp, platform::kCtlRightStickUp}, {platform::kCtlLeftStickDown, platform::kCtlRightStickDown},
                                    {platform::kCtlLeftStickLeft, platform::kCtlRightStickLeft}, {platform::kCtlLeftStickRight, platform::kCtlRightStickRight}});
    dim_beside("(the left one moves the pointer)");
    more_pad_settings();
    controller_view();
    ImGui::SeparatorText("Keyboard and mouse");
    ImGui::TextWrapped("The keyboard and the mouse play as in the original game, with the keys of its own KeyMap.ini.");
#if !defined(QILIN_MENU_HANDHELD)
    {
        static const char* const kSizes[] = {"As the game has it", "Twice as large", "Three times as large", "Four times as large"};
        int size = int(std::clamp(s_.pointer_size, 1u, 4u)) - 1;
        if (list("The game's pointer", &size, kSizes, 4)) s_.pointer_size = uint32_t(size) + 1, changed();
        resets(&platform::Settings::pointer_size);
        if (ImGui::Checkbox("Keep the pointer in the window", &s_.hold_pointer)) changed();
        resets(&platform::Settings::hold_pointer);
        dim_beside("(so that it doesn't slip onto a second screen; this menu lets it go)");
    }
#endif
    if (ImGui::Checkbox("Letters and digits as the number pad", &s_.letter_keypad)) changed();
    resets(&platform::Settings::letter_keypad);
    {  // (By their place: on another keyboard others are printed there.)
        std::string where = qilin::text::say("(Q W E, A S D and Z X C in a sword fight, a dance and a town to sneak through; 1 to 9 at sea and on land too)");
        for (const char* const row : {"Q W E", "A S D", "Z X C"}) {
            const std::string_view keys = row;
            const std::string here = key_label(std::string(1, keys[0])) + " " + key_label(std::string(1, keys[2])) + " " + key_label(std::string(1, keys[4]));
            if (const size_t at = where.find(row); at != std::string::npos) where.replace(at, keys.size(), here);
        }
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ::ImGui::TextWrapped("%s", where.c_str());
        ImGui::PopStyleColor();
    }
    own_keys_list();
    if (!touch_device_) {
        if (ImGui::Checkbox("The mouse stays on the game's screen", &s_.keep_pointer)) changed();
        resets(&platform::Settings::keep_pointer);
        dim_beside("(in full screen, with more than one screen)");
    }
    ImGui::SeparatorText("What a controller presses");
    ImGui::TextWrapped("A controller plays by pressing the game's keys and moving its mouse. Controllers use the Xbox controller's layout. "
                       "Add gives a control one more key or a part of the mouse; choose one to remove it (Delete, Y or a right-click do at once). "
                       "Choose a controller button to change it, then press the new one (or push a stick or trigger); Delete, Y or a right-click set none.");
    if (ImGui::Checkbox("The buttons follow the scene", &s_.scene_buttons)) changed();
    resets(&platform::Settings::scene_buttons);
    dim_beside("(those below left at their defaults: Chop in a sword fight, Rest on land)");
    if (s_.scene_buttons) {
        if (ImGui::Checkbox("The left stick is the helm", &s_.stick_helm)) changed();
        resets(&platform::Settings::stick_helm);
        dim_beside("(at sea and in ship battles: pushed half way, the ship turns gently)");
        scene_buttons_list();
    }
    if (!note_.empty()) warn(note_);
    if (ImGui::BeginTable("keys", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH)) {
        ImGui::TableSetupColumn("Control", ImGuiTableColumnFlags_WidthFixed, ImGui::GetContentRegionAvail().x * 0.25f);
        ImGui::TableSetupColumn("Presses in the game");
        ImGui::TableSetupColumn("Controller", ImGuiTableColumnFlags_WidthFixed, ImGui::GetContentRegionAvail().x * 0.3f);
        ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);  // (nothing to choose there: the arrows go by it)
        ImGui::TableHeadersRow();
        ImGui::PopItemFlag();
        // Delete, a controller's Y or a right-click on a key or button takes
        // it away. (Y is also ImGui's press of an item: not that here.)
        const bool clear_pressed = !nav_busy_ && (ImGui::IsKeyPressed(ImGuiKey_Delete, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceUp, false));
        const auto clears = [&] { return ImGui::IsItemClicked(ImGuiMouseButton_Right) || (clear_pressed && ImGui::IsItemFocused()); };
        for (uint32_t c = 0; c < platform::kControlCount; ++c) {
            ImGui::PushID(int(c));
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(platform::control_label(platform::Control(c)));
            ImGui::TableSetColumnIndex(1);
            auto& list = s_.keys[c];
            for (size_t k = 0; k < list.size(); ++k) {
                ImGui::PushID(int(k));
                // Shown as the keyboard's layout names the key (AZERTY's "A"
                // for the key saved by its US position, "Q"); saved as before.
                const std::string label = key_label(list[k]) + "##key";
                if (k) beside(button_width(label.c_str()));
                // (Removed by a right-click alone, a key given by mistake
                // couldn't be taken away with a controller or by touch.)
                if (small_button(label.c_str()) && !clear_pressed) ImGui::OpenPopup("key");
                bool remove = clears();
                if (ImGui::BeginPopup("key")) {
                    finger_rows(true);
                    remove |= ImGui::Selectable("Remove it");
                    ImGui::Selectable("Keep it");
                    finger_rows(false);
                    ImGui::EndPopup();
                }
                ImGui::PopID();
                if (remove) {
                    list.erase(list.begin() + long(k));
                    changed();
                    break;
                }
            }
            if (!list.empty()) beside(button_width("Add"));
            if (capture_ == int(c) && !capture_pad_) {
                warn("Press a key (Esc: cancel)");
            } else {
                if (small_button("Add")) ImGui::OpenPopup("add");
                if (ImGui::BeginPopup("add")) {
                    finger_rows(true);
                    if (ImGui::Selectable("The next key pressed")) {
                        capture_ = int(c);
                        capture_pad_ = false;
                        capture_until_ = SDL_GetTicks() + 5000;
                        note_.clear();
                    }
                    // (Esc gives up the wait for a key, so it is here.)
                    if (ImGui::own_choice(key_label("Escape").c_str())) add_press(c, "Escape"), changed();
                    for (const platform::NamedPress& each : platform::kMousePresses)
                        if (ImGui::Selectable(each.name)) add_press(c, each.name), changed();
                    finger_rows(false);
                    ImGui::EndPopup();
                }
            }
            ImGui::TableSetColumnIndex(2);
            if (capture_ == int(c) && capture_pad_) {
                warn("Press a button (Esc: cancel)");
                if (small_button("None")) {  // (with the mouse, or by touch)
                    capture_ = -1;
                    s_.pad[c] = platform::kControlCount;
                    changed();
                }
            } else {
                if (small_button((std::string(pad_label(s_.pad[c])) + "###pad").c_str()) && !clear_pressed) {
                    capture_ = int(c);
                    capture_pad_ = true;
                    capture_until_ = SDL_GetTicks() + 5000;
                    note_.clear();
                }
                if (capture_ != int(c) && clears() && s_.pad[c] != platform::kControlCount) {
                    s_.pad[c] = platform::kControlCount;
                    changed();
                }
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (confirmed_button("This page back to the defaults", "What the controller presses, its buttons, the controls on the screen and the sticks go back to their defaults.", "Reset")) {
        platform::default_controls(s_);
        capture_ = -1, capture_pad_ = false;  // a binding under way would land on top of the defaults
        note_.clear();
        changed();
    }
    reset_help();
#if defined(QILIN_MENU_HANDHELD)
    dim("Back (controller: Back + Start): this menu; in it, B closes and the shoulder buttons turn the pages.");
#else
    dim("F1 (controller: Back + Start): this menu; in it, B closes and the shoulder buttons turn the pages. "
        "F3: frame times. F12: a screenshot. F11 or Alt+Enter: full screen.");
    dim("With Shift, F1, F3, F9, F11 and F12 are the game's: Shift+F11 is its Quest Log.");
    dim("Ctrl+Page Up and Ctrl+Page Down turn the pages on the keyboard.");
    dim("Ctrl+F looks for an option by its words; Ctrl+Up and Ctrl+Down, or a controller's triggers, go from heading to heading.");
    if (hooks_.hide_2d) dim("Ctrl+F12: the game's own signs away, and back.");
    if (hooks_.capture) dim("F9: capture frames for a report.");
#endif
}

// A list whose rows a finger can hit.
bool Menu::begin_list(const char* label, const char* shown) {
    if (!::ImGui::BeginCombo(ImGui::named(label, ImGui::give_way(label)).c_str(), qilin::text::say(shown).c_str(),
                             finger_menu_ ? ImGuiComboFlags_HeightLargest : ImGuiComboFlags_None))
        return ImGui::drawn(label, false);
    finger_rows(true);
    return true;
}
void Menu::end_list() {
    finger_rows(false);
    ImGui::EndCombo();
}
bool Menu::list(const char* label, int* value, const char* const names[], int count) {
    if (!finger_menu_) return ImGui::Combo(label, value, names, count);
    bool chosen = false;
    if (begin_list(label, *value >= 0 && *value < count ? names[*value] : "")) {
        for (int k = 0; k < count; ++k)
            if (ImGui::Selectable(names[k], k == *value) && k != *value) *value = k, chosen = true;
        end_list();
    }
    return chosen;
}
// (A row of a list takes up the space between rows: that is what is made larger.)
void Menu::finger_rows(bool begin) const {
    const ImGuiStyle& style = ImGui::GetStyle();
    if (!finger_menu_) return;
    if (begin) ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(style.ItemSpacing.x, 2 * style.FramePadding.y + style.ItemSpacing.y));
    else ImGui::PopStyleVar();
}

void Menu::touch_settings() {
    using Touch = platform::Settings::Touch;
    if (kAppsControls) {
        if (ImGui::Checkbox("Fainter while nobody touches them", &s_.touch_idle_fades)) changed();
        resets(&platform::Settings::touch_idle_fades);
        return touch_more();
    }
    static const char* const kShow[] = {"On phones and tablets, when touched", "Always", "Off"};
    int show = int(s_.touch);
    if (list("Controls on the screen", &show, kShow, 3)) s_.touch = Touch(show), changed();
    resets(&platform::Settings::touch);
    if (s_.touch == Touch::Off && touch_device_) dim("(touch the screen for the settings button alone)");
    if (s_.touch == Touch::Off || (!touch_device_ && s_.touch != Touch::Always)) return;
    dim(touch_device_ && s_.touch == Touch::Auto ? "(gone while a controller is connected; touch the screen then for the settings button alone)"
                                                 : "(for fingers: a controller drawn over the game)");
    bool any = false, trying = false;
    const auto slider = [&](const char* label, uint32_t platform::Settings::*value, int least, int most) {
        int v = int(s_.*value);
        if (ImGui::SliderInt(label, &v, least, most, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.*value = uint32_t(v), any = true;
        trying |= ImGui::IsItemActive();
        resets(value);
    };
    slider("Their size", &platform::Settings::touch_size, 50, 150);
    slider("How solid they are", &platform::Settings::touch_opacity, 10, 100);
    if (ImGui::Checkbox("Left-handed (steer on the right)", &s_.touch_left_handed)) any = trying = true;
    resets(&platform::Settings::touch_left_handed);
    if (any) changed();
    if (ImGui::Checkbox("Fainter while nobody touches them", &s_.touch_idle_fades)) changed();
    resets(&platform::Settings::touch_idle_fades);
    touch_more();
    // Shown over the menu while they change.
    const uint64_t now = SDL_GetTicks();
    if (trying) touch_try_until_ = now + 1200;
    if (now < touch_try_until_) draw_touch(ImGui::GetForegroundDrawList(), touch_.layout(), true);
}

void Menu::game_page() {
    if (!earlier_listed_) {  // (looked at once as the page is opened)
        earlier_ = platform::earlier_saves(folder_), restore_ = platform::restore_asked(folder_), earlier_listed_ = true;
        saves_ = platform::saves::listed(platform::saves::game_folder(folder_));
        save_notes_ = platform::saves::notes_of(folder_), binned_ = platform::saves::binned(folder_);
        sound_devices_ = platform::AudioOut::playback_devices();
        sets_.clear();
    }
    ImGui::SeparatorText("Pause");
    if (ImGui::Checkbox(touch_device_ ? "Pause when another app is in front" : "Pause when I leave the window", &s_.auto_pause)) changed();
    resets(&platform::Settings::auto_pause);
    dim_beside("(or controller 1 is unplugged: this menu opens)");
    if (!touch_device_ && ImGui::Checkbox("Pause when the computer sleeps", &s_.pause_asleep)) changed();
    if (!touch_device_) resets(&platform::Settings::pause_asleep);
    ImGui::SeparatorText("Sound and language");
    int volume = int(s_.volume);
    if (ImGui::SliderInt("Volume", &volume, 0, 200, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.volume = uint32_t(volume), changed();
    resets(&platform::Settings::volume);
    if (volume > 100) dim("(above 100: louder than the game, for quiet speakers)");
    mute_settings();
#if !defined(QILIN_MENU_HANDHELD)
    play_key_row("Louder with a key:", kLouderCapture);
    play_key_row("Quieter with a key:", kQuieterCapture);
#endif
#if !defined(QILIN_MENU_HANDHELD)
    if (ImGui::Checkbox("Mute when another window has the focus", &s_.mute_unfocused)) changed();
    resets(&platform::Settings::mute_unfocused);
#endif
    if (!note_.empty()) warn(note_);
    if (ImGui::Checkbox("Night mode (quiet sounds louder, loud ones quieter)", &s_.night_mode)) changed();
    resets(&platform::Settings::night_mode);
    const auto loudness = [&](const char* label, uint32_t* of) {
        int percent = int(*of);
        if (ImGui::SliderInt(label, &percent, 0, 200, "%d%%", ImGuiSliderFlags_AlwaysClamp)) *of = uint32_t(percent), changed();
    };
    loudness("Voices", &s_.voices_volume);
    resets(&platform::Settings::voices_volume);
    loudness("Surroundings (the sea, the wind, crowds)", &s_.around_volume);
    resets(&platform::Settings::around_volume);
    loudness("Signals of the menus and buttons", &s_.signs_volume);
    resets(&platform::Settings::signs_volume);
    loudness("Films##loudness", &s_.films_volume);
    resets(&platform::Settings::films_volume);
    dim("(beside the others: 100% is as the game has them; its own audio settings have the music's and the effects')");
    if (ImGui::SliderInt("Bass", &s_.bass, -12, 12, "%d dB", ImGuiSliderFlags_AlwaysClamp)) changed();
    resets(&platform::Settings::bass);
    if (ImGui::SliderInt("Treble", &s_.treble, -12, 12, "%d dB", ImGuiSliderFlags_AlwaysClamp)) changed();
    resets(&platform::Settings::treble);
    static const char* const kSeaMusic[] = {"Off (the game's own)", "The pieces of its ports", "My own, from the folder \"music\""};
    int sea_music = int(s_.sea_music);
    if (list("Music at sea", &sea_music, kSeaMusic, 3)) s_.sea_music = platform::Settings::SeaMusic(sea_music), changed();
    resets(&platform::Settings::sea_music);
    if (s_.sea_music == platform::Settings::SeaMusic::Own) dim("(MP3, FLAC or WAV files, in the data folder)");
    if (ImGui::Checkbox("The ports' music always equally loud", &s_.music_even)) changed();
    resets(&platform::Settings::music_even);
    if (ImGui::Checkbox("Music fades out when the scene changes", &s_.soft_music)) changed();
    resets(&platform::Settings::soft_music);
    if (ImGui::Checkbox("Music goes on where it was left", &s_.music_goes_on)) changed();
    resets(&platform::Settings::music_goes_on);
    if (ImGui::Checkbox("Mono (both sides the same)", &s_.mono)) changed();
    resets(&platform::Settings::mono);
    if (!s_.mono && ImGui::Checkbox("For headphones (a little of each side in the other ear)", &s_.headphones)) changed();
    if (!s_.mono) resets(&platform::Settings::headphones);
    if (!s_.mono && ImGui::Checkbox("Left and right the other way round", &s_.swap_sides)) changed();
    if (!s_.mono) resets(&platform::Settings::swap_sides);
    int balance = s_.balance;
    if (ImGui::SliderInt("Balance", &balance, -100, 100, balance < 0 ? "%d (left)" : balance > 0 ? "%d (right)" : "%d", ImGuiSliderFlags_AlwaysClamp))
        s_.balance = balance, changed();
    resets(&platform::Settings::balance);
    int latency = int(s_.sound_latency);
    if (ImGui::SliderInt("Sound latency", &latency, 20, 200, "%d ms", ImGuiSliderFlags_AlwaysClamp)) s_.sound_latency = uint32_t(latency), changed();
    resets(&platform::Settings::sound_latency);
#if defined(QILIN_MENU_HANDHELD)
    dim("(less is closer to the picture; too little for the device makes gaps)");
#else
    dim("(less is closer to the picture; too little for the computer makes gaps)");
#endif
    int films = int(s_.film_delay);
    if (ImGui::SliderInt("Films wait for the sound", &films, 0, 500, "%d ms", ImGuiSliderFlags_AlwaysClamp)) s_.film_delay = uint32_t(films), changed();
    dim("(for a wireless headset or a television whose sound comes late)");
    // The playback device: the system's default (followed when it changes:
    // a controller with a headset socket, a streaming app or a monitor can
    // take the default over while the game runs), or one by name.
    const bool there = s_.sound_device.empty() || std::ranges::find(sound_devices_, s_.sound_device) != sound_devices_.end();
    if (begin_list("Sound device", s_.sound_device.empty() ? "The system's default" : there ? s_.sound_device.c_str() : (s_.sound_device + " (can't be used now)").c_str())) {
        if (ImGui::IsWindowAppearing()) sound_devices_ = platform::AudioOut::playback_devices();
        if (ImGui::Selectable("The system's default", s_.sound_device.empty())) s_.sound_device.clear(), changed();
        for (const std::string& name : sound_devices_)
            if (ImGui::own_choice(name.c_str(), s_.sound_device == name)) s_.sound_device = name, changed();
        end_list();
    }
    resets(&platform::Settings::sound_device);
    if (!there) dim("(it isn't connected: the sound comes from the system's default)");
    // (A copy of the game in one language alone: nothing to choose.)
    if (const auto& has = hooks_.languages; has.size() > 1) {
        const auto name_of = [](uint32_t k) { return k >= 1 && k <= qilin::text::kLanguages.size() ? qilin::text::kLanguages[k - 1].name : "?"; };
        if (begin_list("The game's language (from the next start)", s_.language ? name_of(s_.language) : "Original (the game's own)")) {
            if (ImGui::Selectable("Original (the game's own)", s_.language == 0)) s_.language = 0;
            for (const uint32_t k : has)
                if (ImGui::own_choice(name_of(k), s_.language == k)) s_.language = k;
            end_list();
        }
    }
    menu_language_list();

    if (confirmed_button("This page back to the defaults", "Every setting on this page goes back to its default.", "Reset")) {
        platform::set_original_display(s_, false);
        platform::default_game(s_);
        changed();
    }

    reset_help();
    sets_section();
    saves_section();
    about_section();
}

// The menu's own words, each language by its own name: who can't read the menu finds theirs.
void Menu::menu_language_list() {
    const auto& languages = qilin::text::kLanguages;
    const uint32_t mine = s_.menu_language <= languages.size() ? s_.menu_language : 0;
    if (begin_list("The menu's language", mine ? languages[mine - 1].name : "As the system")) {
        uint32_t wanted = mine;
        if (ImGui::Selectable("As the system", mine == 0)) wanted = 0;
        for (uint32_t k = 0; k < languages.size(); ++k)
            if (ImGui::own_choice(languages[k].name, mine == k + 1)) wanted = k + 1;
        end_list();
        if (wanted != mine) qilin::text::choose_language(s_.menu_language = wanted), changed();
    }
}

// An earlier state of a save, put back at the next start (platform/earlier_saves.hpp).
void Menu::saves_section() {
    if (earlier_.empty() && saves_.empty() && binned_.empty() && !restore_) return;
    ImGui::SeparatorText("Saves");
    saves_list();
    if (earlier_.empty() && !restore_) return;
    const auto label = [&](const platform::EarlierSave& at) {
        return (at.name.empty() ? at.file : at.name) + ", as it was until " + at.when + (at.where.empty() ? "" : " (" + at.where + ")");
    };
    std::string shown = "The saves as they are";
    if (restore_) {
        const auto at = std::ranges::find(earlier_, *restore_);
        shown = label(at != earlier_.end() ? *at : *restore_);
    }
    if (begin_list("At the next start", shown.c_str())) {
        if (ImGui::Selectable("The saves as they are", !restore_)) platform::cancel_restore(folder_), restore_.reset(), about_note_.clear();
        for (size_t k = 0; k < earlier_.size(); ++k) {
            ImGui::PushID(int(k));
            if (ImGui::Selectable(label(earlier_[k]).c_str(), restore_ && *restore_ == earlier_[k])) {
                about_note_.clear();
                if (platform::ask_restore(folder_, earlier_[k])) restore_ = earlier_[k];
                else about_note_ = "This can't be kept for the next start: the data folder can't be written to.";
            }
            ImGui::PopID();
        }
        end_list();
    }
    if (restore_) ImGui::TextWrapped("Quit and start the game again. The save as it is now is kept too, and can be put back the same way.");
}

void Menu::about_section() {
    ImGui::SeparatorText("About");
#if defined(QILIN_MENU_HANDHELD)
    ImGui::TextWrapped("%s QilinRecomp %s: a static recompilation, the game's own code compiled for this device.",
                       game_title_.c_str(), QILIN_VERSION);
#else
    ImGui::TextWrapped("%s QilinRecomp %s: a static recompilation, the game's own code compiled for this computer.",
                       game_title_.c_str(), QILIN_VERSION);
#endif
    ImGui::TextWrapped("Graphics: Vulkan. Window, sound and input: SDL3 (zlib). Menu: Dear ImGui (MIT).");
    ImGui::TextWrapped("Settings file: %s", qilin::utf8_path(platform::settings_file(folder_)).c_str());
#if !defined(QILIN_MENU_HANDHELD)
    if (ImGui::Button("Open the data folder")) open_folder(folder_);
    beside(button_width("Copy details for a report"));
#endif
    if (ImGui::Button("Copy details for a report")) {
        // The program, the computer and the settings that aren't the
        // defaults. No names of folders or of the player's own devices.
        std::string text = game_title_ + " QilinRecomp " + QILIN_VERSION + "\nSystem: " + (hooks_.computer.empty() ? std::string(SDL_GetPlatform()) : hooks_.computer) + "\nGraphics: " + renderer_.device_name() + "\n";
        uint32_t w = 0, h = 0;
        window_.pixel_size(&w, &h);
        text += "Window: " + std::to_string(w) + "x" + std::to_string(h) + (window_.fullscreen() ? ", full screen, " : ", ") +
                std::to_string(int(window_.refresh_rate() + 0.5f)) + " Hz\nSettings not at their defaults:\n";
        for (const std::string& line : platform::changed_settings(s_)) text += "  " + line + "\n";
        about_note_ = SDL_SetClipboardText(text.c_str()) ? "Copied: paste it into your report." : "The system refused the copy.";
    }
    if (!about_note_.empty()) warn(about_note_);
}

void Menu::more_pad_views(std::vector<PadView>* to) const {
    using namespace platform;
    for (uint32_t port = 0; port < direct_.size(); ++port) {
        if (!direct_there_[port]) continue;
        const PadState& s = direct_[port];
        PadView v;
        v.name = "Controller " + std::to_string(port + 1);
        std::ranges::copy(s.thumbs, v.sticks.begin());
        v.triggers = {float(s.analog[kPadLeftTrigger]) / 255.0f, float(s.analog[kPadRightTrigger]) / 255.0f};
        const uint32_t pressed = pressed_controls(s);
        v.b = ((pressed >> kCtlB) & 1u) != 0;
        for (uint32_t c = 0; c < kControlCount; ++c)
            if (((pressed >> c) & 1u) && (c < kCtlLeftStickUp || c > kCtlRightStickRight)) v.pressed += (v.pressed.empty() ? "" : ", ") + qilin::text::say(pad_label(Control(c)));
        to->push_back(std::move(v));
    }
}
bool Menu::direct_pads_there() const { return std::ranges::any_of(direct_there_, [](bool there) { return there; }); }
void Menu::as_the_game_reads(int16_t* x, int16_t* y) const {
    platform::stick_dead_zone(x, y, s_.stick_deadzone);
    platform::stick_response(x, y, s_.stick_sensitivity);
}

#include "menu_more.inc"
#include "menu_play.inc"
#include "menu_access.inc"
#include "menu_controls.inc"
#include "menu_captain.inc"
#include "menu_port.inc"
#include "name_keys.inc"
#include "menu_own.inc"
#include "menu_photo.inc"
#include "menu_pictures.inc"
#include "menu_records.inc"
#include "menu_help.inc"
#include "menu_find.inc"
#include "menu_mods.inc"

}  // namespace qilin::ui
