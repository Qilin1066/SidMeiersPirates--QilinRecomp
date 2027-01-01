// What the runtime and the Android app's GameActivity.java say to each other, by the numbers that file has too. Java's
// words come through GameActivity's nativeTell (gfx/presenter.cpp), on a thread of Android's: they are kept here until
// the game's thread takes them. Elsewhere nothing is said and nothing comes.
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>

#if defined(__ANDROID__)
#include <SDL3/SDL_system.h>
#endif

namespace qilin::platform::phone {

// To Java (SDL_SendAndroidMessage's, 0x8000 and up), each with a number.
enum class Say : uint32_t {
    Menu = 0x8001,       // the settings menu is open (1) or shut (0)
    PictureRate = 0x8002,  // pictures a second shown; 0: no wish
    Arrange = 0x8003,
    Started = 0x8004,    // the first picture is there
    Typing = 0x8005,     // kNoName, kNameKeyboard or kNameOwnKeys
    Words = 0x8006,      // the buttons do something else now: Java asks for the words (nativeWords)
    Fades = 0x8007,      // the controls on the screen are fainter while nobody touches them (1) or not (0)
};
inline constexpr int kNoName = 0, kNameKeyboard = 1, kNameOwnKeys = 2;
inline bool say([[maybe_unused]] Say what, [[maybe_unused]] int value = 0) {
#if defined(__ANDROID__)
    return SDL_SendAndroidMessage(uint32_t(what), value);
#else
    return false;
#endif
}

// From Java. Surface goes to the renderer at once.
enum class Told : uint32_t { Pause = 0, Call = 1, Headphones = 2, Leaving = 3, Surface = 5, KeyboardUp = 6, KeyboardAway = 7, NoKeyboard = 8,
                             Wireless = 9, Wired = 10 };  // what the sound is played by now
enum class Keyboard : uint8_t { Unknown, Up, Away, None };  // None: asked for, and it didn't come

namespace detail {
inline std::atomic<uint32_t> told{0};
inline std::atomic<Keyboard> keyboard{Keyboard::Unknown};
inline std::atomic<bool> wireless{false};
inline std::mutex name_lock;
inline std::string name, words;
}  // namespace detail

inline void tell(Told what) {
    switch (what) {
        case Told::KeyboardUp: detail::keyboard = Keyboard::Up; return;
        case Told::KeyboardAway: detail::keyboard = Keyboard::Away; return;
        case Told::Wireless: detail::wireless = true; return;
        case Told::Wired: detail::wireless = false; return;
        case Told::NoKeyboard: detail::keyboard = Keyboard::None; return;
        default:
            if (uint32_t(what) < 32) detail::told |= 1u << uint32_t(what);
    }
}
// Whether it was said since the last time this was asked.
inline bool take(Told what) { return (detail::told.fetch_and(~(1u << uint32_t(what))) >> uint32_t(what) & 1u) != 0; }
// The system's keyboard, since forget_keyboard.
inline Keyboard keyboard() { return detail::keyboard; }
inline void forget_keyboard() { detail::keyboard = Keyboard::Unknown; }

// Bluetooth headphones play the sound (Android).
inline bool wireless_sound() { return detail::wireless; }

// The name being typed as the game has it, in UTF-8, which Java asks for as it opens the keyboard (nativeName).
inline void set_name(std::string utf8) {
    const std::lock_guard lock(detail::name_lock);
    detail::name = std::move(utf8);
}
inline std::string name() {
    const std::lock_guard lock(detail::name_lock);
    return detail::name;
}

// What the controls on the screen do just now, for their captions: a line each, empty where there is nothing to say, in
// the order A, B, X, Y, LB, RB, Back, Start, in UTF-8.
inline void set_words(std::string utf8) {
    const std::lock_guard lock(detail::name_lock);
    detail::words = std::move(utf8);
}
inline std::string words() {
    const std::lock_guard lock(detail::name_lock);
    return detail::words;
}

}  // namespace qilin::platform::phone
