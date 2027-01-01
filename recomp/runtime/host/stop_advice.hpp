// What a player can do about a stop, in plain words, by the message the run ends with (that one is for the report).
// Whole phrases of the menu's tables, so that a box shows them in the player's language.
#pragma once

#include <string_view>

namespace qilin::host {

inline std::string_view stop_advice(std::string_view why) {
    const auto has = [&](std::string_view word) { return why.find(word) != std::string_view::npos; };
    // (Before the others: a full card makes the driver's calls fail in many ways.)
    if (has("OUT_OF_DEVICE_MEMORY") || has("No Vulkan memory") || has("graphics card's memory"))
        return "The graphics card's memory is full. Close other programs that use it (browsers, recorders, other games), or choose a "
               "lower render resolution in the menu (F1).";
    if (has("OUT_OF_HOST_MEMORY") || has("bad_alloc") || has("bad allocation") || has("ran out of memory") || has("no memory for the game"))
        return "The computer ran out of memory. Close other programs, and start the game again.";
    if (has("no Vulkan library") || has("found no graphics device"))
        return "This computer has no graphics driver with Vulkan. Install the newest one from the maker of the graphics card (NVIDIA, AMD "
               "or Intel): the one Windows brings along often has none. A virtual machine or a remote session may have no card to use.";
    if (has("not 1.3") || has("older than Vulkan 1.3"))
        return "The graphics driver is too old: the game needs Vulkan 1.3. Install the newest one from the maker of the graphics card "
               "(NVIDIA, AMD or Intel). If that has no Vulkan 1.3 either, the card is too old for this version of the game.";
    if (has("no graphics device can run") || has("needs Vulkan 1.3") || has("the graphics driver didn't start"))
        return "The graphics driver couldn't be used. Install it anew from the maker of the graphics card (NVIDIA, AMD or Intel), and "
               "restart the computer.";
    if (has("hasn't finished a frame")) return {};  // (it says what to do itself)
    if (has("graphics driver") || has("graphics device") || has("DEVICE_LOST") || has("Vulkan"))
        return "The graphics card or its driver failed. Start the game again. If it happens again, update the driver, and close programs that "
               "draw over games or record them; a card that is overclocked or too hot fails as well.";
    return "Start the game again: it goes on from your last save. If it stops again at the same place, an earlier save may get past it.";
}

}  // namespace qilin::host
