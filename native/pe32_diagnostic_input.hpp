#pragma once

#include "win32_thunks.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string_view>
#include <vector>

namespace pirates {

class ManualWin32Clock;

// One scripted host event. It becomes due at a virtual time or once a number of frames was presented.
struct DiagnosticInputEvent {
    enum class Kind { key_down, key_up, character, mouse_move, button_down, button_up, wheel, quit };
    Kind kind{};
    std::uint64_t due{};
    bool due_frame{};
    std::uint32_t code{}; // Virtual key, character code or button message.
    std::int32_t x{};     // Client coordinates, or the wheel distance.
    std::int32_t y{};
};

// Reads JSON lines or one JSON array. Each event names one of "ms" and "frame", and a "type":
//   key_down, key_up: "key" is a name such as "Enter", "A", "F10" or "Left", or a virtual-key number.
//   char: "char" is one ASCII character or a code from 1 to 255.
//   mouse_move: "x" and "y" in client coordinates of the primary window.
//   button_down, button_up: "button" is "left", "right" or "middle". wheel: "delta", 120 per notch.
//   quit: closes the primary window, as its close button does.
// Anything else throws with the one-based event number.
[[nodiscard]] std::vector<DiagnosticInputEvent> read_input_script(const std::filesystem::path& path);

// Keyboard and mouse state of the headless guest. Events arrive in file order as posted messages.
// Asynchronous state changes on delivery. Synchronous state follows when the guest removes the message.
class DiagnosticInput {
public:
    DiagnosticInput(std::vector<DiagnosticInputEvent> script, Win32Thunks& thunks, ManualWin32Clock& clock,
                    const std::uint64_t& frames);

    [[nodiscard]] bool scripted() const noexcept { return !script_.empty(); }
    [[nodiscard]] std::size_t delivered() const noexcept { return next_; }
    [[nodiscard]] std::size_t total() const noexcept { return script_.size(); }

    // Posts every due event. Events wait until the guest has a primary window.
    void update();
    // Returns once a message is queued. Advances virtual time to scripted events and throws when none can arrive.
    void wait_for_message(std::string_view caller);

    // Observes a message that PeekMessageA or GetMessageA removed from the queue.
    void message_removed(std::uint32_t message, std::uint32_t wparam) noexcept;
    // Returns TranslateMessage's result and queues the WM_CHAR or WM_SYSCHAR of a US keyboard.
    [[nodiscard]] bool translate(const X86WindowMessage& message);

    [[nodiscard]] std::uint32_t async_key_state(std::uint32_t key);
    // Bit 15 is set while the key is down and bit 0 holds its toggle.
    [[nodiscard]] std::uint32_t& key_state(std::uint8_t key) noexcept { return state_[key]; }
    [[nodiscard]] Win32Thunks& thunks() noexcept { return thunks_; }

    // US keyboard layout. Unknown characters return 0xffffffff and unknown keys return zero.
    [[nodiscard]] static std::uint32_t scan_character(std::uint32_t character) noexcept;
    [[nodiscard]] static std::uint32_t scan_code(std::uint32_t key) noexcept;
    [[nodiscard]] static std::uint32_t key_from_scan_code(std::uint32_t scan) noexcept;
    [[nodiscard]] static std::uint32_t unshifted_character(std::uint32_t key) noexcept;

private:
    bool due(const DiagnosticInputEvent& event) const;
    bool deliver(const DiagnosticInputEvent& event);
    bool deliver_key(const DiagnosticInputEvent& event);
    bool deliver_mouse(const DiagnosticInputEvent& event);
    void press(std::uint32_t key, bool down);
    [[nodiscard]] bool down(std::uint32_t key) const noexcept { return (async_[key] & 0x8000u) != 0; }
    [[nodiscard]] std::uint32_t milliseconds() const;

    std::vector<DiagnosticInputEvent> script_;
    std::size_t next_{};
    Win32Thunks& thunks_;
    ManualWin32Clock& clock_;
    const std::uint64_t& frames_;
    std::array<std::uint32_t, 256> async_{};
    std::array<std::uint32_t, 256> state_{};
    std::int32_t x_{};
    std::int32_t y_{};
};

} // namespace pirates
