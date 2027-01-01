// Whether the computer, phone or tablet should be spared: the player asked it to save its battery (the system's battery
// saver, a Mac's or iPad's low power mode, or Android's battery mode for this game, GameActivity.java's savesPower), or it
// is too hot to go on as it is, and the system slows it down (phones, tablets and Macs: the others don't say). On the
// thread SDL's events are read on; every few seconds is enough.
#pragma once

#if defined(__ANDROID__)
#include <SDL3/SDL_system.h>
#include <android/thermal.h>
#include <jni.h>
#elif defined(__APPLE__)
#include <objc/message.h>
#include <objc/runtime.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cstdio>
#include <cstring>
#endif

namespace qilin::platform {

inline bool saves_power() {
#if defined(__ANDROID__)
    auto* const env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    auto* const activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!env || !activity) return false;
    bool saves = false;
    jclass type = env->GetObjectClass(activity);
    if (const jmethodID asked = env->GetMethodID(type, "savesPower", "()Z")) saves = env->CallBooleanMethod(activity, asked) == JNI_TRUE;
    if (env->ExceptionCheck()) env->ExceptionClear(), saves = false;
    env->DeleteLocalRef(type);
    env->DeleteLocalRef(activity);
    return saves;
#elif defined(__APPLE__)
    const auto type = objc_getClass("NSProcessInfo");
    const id info = type ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(reinterpret_cast<id>(type), sel_registerName("processInfo")) : id{};
    const SEL saver = sel_registerName("isLowPowerModeEnabled");  // (macOS 12 and later)
    return info && class_respondsToSelector(object_getClass(info), saver) && reinterpret_cast<BOOL (*)(id, SEL)>(objc_msgSend)(info, saver);
#elif defined(_WIN32)
    SYSTEM_POWER_STATUS power{};
    return GetSystemPowerStatus(&power) && power.SystemStatusFlag == 1;  // (Windows' battery saver)
#else
    // Linux: the desktop's power mode, as the firmware has it. (Only where it is one for the battery: a quiet one is the
    // player's wish for less noise, and some computers know no other.)
    char mode[32] = "";
    if (std::FILE* const f = std::fopen("/sys/firmware/acpi/platform_profile", "rb")) {
        if (!std::fgets(mode, sizeof mode, f)) mode[0] = 0;
        std::fclose(f);
    }
    return std::strncmp(mode, "low-power", 9) == 0;
#endif
}

// The system's word on the heat, by Android's numbers: 0 none, 1 light, 2 moderate, 3 severe and up.
inline int thermal_status() {
#if defined(__ANDROID__)
    static AThermalManager* const manager = AThermal_acquireManager();  // (for as long as the program runs)
    const int status = manager ? static_cast<int>(AThermal_getCurrentThermalStatus(manager)) : 0;
    // Ten seconds ahead, 1 being severe: by the time the system says that, it has slowed the processor down. (Not every
    // phone has a forecast: not a number there.)
    const float ahead = manager ? AThermal_getThermalHeadroom(manager, 10) : 0.0f;
    const int coming = ahead >= 1.0f ? 3 : ahead >= 0.9f ? 2 : 0;
    return status > coming ? status : coming;
#elif defined(__APPLE__)
    // NSProcessInfo's thermalState: 0 nominal, 1 fair, 2 serious, 3 critical.
    const auto type = objc_getClass("NSProcessInfo");
    const id info = type ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(reinterpret_cast<id>(type), sel_registerName("processInfo")) : id{};
    const long state = info ? reinterpret_cast<long (*)(id, SEL)>(objc_msgSend)(info, sel_registerName("thermalState")) : 0;
    return state <= 0 ? 0 : state == 1 ? 1 : static_cast<int>(state) + 1;
#else
    return 0;
#endif
}

// Hot from severe on, and no longer once it is back under moderate: a device
// at the edge doesn't change every few seconds.
constexpr bool hot_after(bool hot, int status) { return hot ? status >= 2 : status >= 3; }

}  // namespace qilin::platform
