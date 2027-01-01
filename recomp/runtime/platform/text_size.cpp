// The system's text size (text_size.hpp).
#include "text_size.hpp"

#include <algorithm>
#include <cstdlib>
#include <string_view>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(QILIN_IOS)
#include <objc/message.h>
#include <objc/runtime.h>
#elif !defined(__ANDROID__) && !defined(__APPLE__)
#include <cstdio>
#endif

namespace qilin::platform {
namespace {

float ask() {
#if defined(__ANDROID__)
    const char* const v = std::getenv("QILIN_TEXT_SCALE");
    return std::clamp(v ? std::strtof(v, nullptr) : 1.0f, 0.85f, 2.0f);
#elif defined(_WIN32)
    DWORD percent = 0, size = sizeof percent;
    const bool set = RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Accessibility", L"TextScaleFactor", RRF_RT_REG_DWORD,
                                  nullptr, &percent, &size) == ERROR_SUCCESS;
    return set ? std::clamp(float(percent) / 100.0f, 1.0f, 2.25f) : 1.0f;
#elif defined(QILIN_IOS)
    const auto type = objc_getClass("UIApplication");
    const id app = type ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(reinterpret_cast<id>(type), sel_registerName("sharedApplication")) : id{};
    const id name = app ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(app, sel_registerName("preferredContentSizeCategory")) : id{};
    const char* const text = name ? reinterpret_cast<const char* (*)(id, SEL)>(objc_msgSend)(name, sel_registerName("UTF8String")) : nullptr;
    std::string_view size = text ? text : "";
    constexpr std::string_view kBefore = "UICTContentSizeCategory", kLarge = "Accessibility";
    if (!size.starts_with(kBefore)) return 1.0f;
    size.remove_prefix(kBefore.size());
    const bool large = size.starts_with(kLarge);
    if (large) size.remove_prefix(kLarge.size());
    constexpr std::string_view kNames[] = {"XS", "S", "M", "L", "XL", "XXL", "XXXL"};
    constexpr float kUsual[] = {0.85f, 0.9f, 0.95f, 1.0f, 1.1f, 1.2f, 1.3f}, kLarger[] = {1.5f, 1.5f, 1.5f, 1.7f, 1.9f, 2.0f, 2.0f};
    for (int k = 0; k < 7; ++k)
        if (size == kNames[k]) return large ? kLarger[k] : kUsual[k];
    return 1.0f;
#elif defined(__APPLE__)
    return 1.0f;
#else
    // Linux: GNOME's and its relatives' own setting (Accessibility, Large Text, or the Tweaks' factor), which SDL's scale
    // of the screen hasn't in it. (KDE's text size is its screen scale.)
    const char* const desktop = std::getenv("XDG_CURRENT_DESKTOP");
    const std::string_view name = desktop ? desktop : "";
    const char* asks = nullptr;
    if (name.contains("Cinnamon")) asks = "gsettings get org.cinnamon.desktop.interface text-scaling-factor 2>/dev/null";
    else if (name.contains("GNOME") || name.contains("Unity") || name.contains("Budgie")) asks = "gsettings get org.gnome.desktop.interface text-scaling-factor 2>/dev/null";
    std::FILE* const answer = asks ? popen(asks, "r") : nullptr;
    if (!answer) return 1.0f;
    char text[64] = "";
    const bool said = std::fgets(text, sizeof text, answer) != nullptr;
    pclose(answer);
    const float factor = said ? std::strtof(text, nullptr) : 0.0f;
    return factor > 0 ? std::clamp(factor, 0.85f, 2.25f) : 1.0f;
#endif
}

}  // namespace

float system_text_size() {
    static const float size = ask();
    return size;
}

}  // namespace qilin::platform
