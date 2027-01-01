// What can be done in each part of the game, and the key of the game's own that does it: for the player's own keys
// (Settings::own_keys, game_input.hpp) and for the list of them on the screen. By what the game answers to: its KeyMap.ini
// and, for the number pad's corners, its code.
#pragma once

#include <SDL3/SDL_scancode.h>

#include <array>
#include <cstdint>
#include <string_view>

#include "game_input.hpp"

namespace qilin::platform {

struct SceneAction {
    Scene scene;
    const char* name;   // in the settings file
    const char* label;  // in English (one of the menu's phrases)
    // The keys pressed for it, in this order: one, or a Shift before it.
    std::array<uint16_t, 2> presses;
    // What the game has it on, for the eye: a letter by what it types, the others by SDL's names; nullptr: no more.
    std::array<const char*, 2> usual;
    bool held = false;  // it lasts as long as its key is down
};

inline constexpr SceneAction kSceneActions[] = {
    {Scene::Sailing, "sail_full", "Full sails", {SDL_SCANCODE_KP_8}, {"Keypad 8", "Up"}, true},
    {Scene::Sailing, "sail_reef", "Reef the sails", {SDL_SCANCODE_KP_2}, {"Keypad 2", "Down"}, true},
    {Scene::Sailing, "sail_left", "Turn left", {SDL_SCANCODE_KP_4}, {"Keypad 4", "Left"}, true},
    {Scene::Sailing, "sail_right", "Turn right", {SDL_SCANCODE_KP_6}, {"Keypad 6", "Right"}, true},
    {Scene::Sailing, "sail_attack", "Attack", {SDL_SCANCODE_KP_5}, {"A", "Keypad 5"}},
    {Scene::Sailing, "sail_pause", "Pause", {SDL_SCANCODE_P}, {"P", "Keypad 7"}},
    {Scene::Sailing, "sail_status", "Status", {SDL_SCANCODE_KP_1}, {"Keypad 1"}},
    {Scene::Sailing, "sail_map", "Map", {SDL_SCANCODE_KP_3}, {"Keypad 3"}},
    {Scene::Sailing, "sail_view", "View", {SDL_SCANCODE_V}, {"V", "Keypad 9"}},
    {Scene::Sailing, "sail_telescope", "Telescope", {SDL_SCANCODE_TAB}, {"Tab"}},
    {Scene::Sailing, "sail_back", "Back to the ship", {SDL_SCANCODE_R}, {"R"}},
    {Scene::Sailing, "sail_nearer", "Nearer", {SDL_SCANCODE_KP_PLUS}, {"+", "Wheel up"}},
    {Scene::Sailing, "sail_further", "Further off", {SDL_SCANCODE_KP_MINUS}, {"-", "Wheel down"}},
    {Scene::Sailing, "sail_save", "Quick save", {SDL_SCANCODE_LSHIFT, SDL_SCANCODE_S}, {"Shift+S"}},
    {Scene::Sailing, "sail_load", "Quick load", {SDL_SCANCODE_LSHIFT, SDL_SCANCODE_L}, {"Shift+L"}},

    {Scene::Battle, "battle_full", "Full sails", {SDL_SCANCODE_KP_8}, {"Keypad 8", "Up"}, true},
    {Scene::Battle, "battle_reef", "Reef the sails", {SDL_SCANCODE_KP_2}, {"Keypad 2", "Down"}, true},
    {Scene::Battle, "battle_left", "Turn left", {SDL_SCANCODE_KP_4}, {"Keypad 4", "Left"}, true},
    {Scene::Battle, "battle_right", "Turn right", {SDL_SCANCODE_KP_6}, {"Keypad 6", "Right"}, true},
    {Scene::Battle, "battle_fire", "Fire", {SDL_SCANCODE_SPACE}, {"Space", "Keypad 5"}},
    {Scene::Battle, "battle_chain", "Chain shot", {SDL_SCANCODE_C}, {"C", "Keypad 7"}},
    {Scene::Battle, "battle_grape", "Grape shot", {SDL_SCANCODE_G}, {"G", "Keypad 1"}},
    {Scene::Battle, "battle_round", "Round shot", {SDL_SCANCODE_R}, {"R", "Keypad 3"}},
    {Scene::Battle, "battle_view", "View", {SDL_SCANCODE_V}, {"V", "Keypad 9"}},
    {Scene::Battle, "battle_pause", "Pause", {SDL_SCANCODE_P}, {"P"}},
    {Scene::Battle, "battle_nearer", "Nearer", {SDL_SCANCODE_KP_PLUS}, {"+", "Wheel up"}},
    {Scene::Battle, "battle_further", "Further off", {SDL_SCANCODE_KP_MINUS}, {"-", "Wheel down"}},

    {Scene::Duel, "duel_thrust", "Thrust", {SDL_SCANCODE_KP_4}, {"Keypad 4", "Left"}},
    {Scene::Duel, "duel_chop", "Chop", {SDL_SCANCODE_KP_7}, {"Keypad 7"}},
    {Scene::Duel, "duel_slash", "Slash", {SDL_SCANCODE_KP_1}, {"Keypad 1"}},
    {Scene::Duel, "duel_parry", "Parry", {SDL_SCANCODE_KP_5}, {"Keypad 5"}},
    {Scene::Duel, "duel_jump", "Jump", {SDL_SCANCODE_KP_8}, {"Keypad 8", "Up"}},
    {Scene::Duel, "duel_duck", "Duck", {SDL_SCANCODE_KP_2}, {"Keypad 2", "Down"}},
    {Scene::Duel, "duel_taunt", "Taunt", {SDL_SCANCODE_KP_6}, {"Keypad 6", "Right"}},
    {Scene::Duel, "duel_pause", "Pause", {SDL_SCANCODE_P}, {"P"}},

    {Scene::Dance, "dance_forward", "Forward", {SDL_SCANCODE_KP_8}, {"Keypad 8", "Up"}},
    {Scene::Dance, "dance_back", "Backward", {SDL_SCANCODE_KP_2}, {"Keypad 2", "Down"}},
    {Scene::Dance, "dance_left", "To the left", {SDL_SCANCODE_KP_4}, {"Keypad 4", "Left"}},
    {Scene::Dance, "dance_right", "To the right", {SDL_SCANCODE_KP_6}, {"Keypad 6", "Right"}},
    {Scene::Dance, "dance_turn_left", "Turn left", {SDL_SCANCODE_KP_3}, {"Keypad 3", "Keypad 7"}},
    {Scene::Dance, "dance_turn_right", "Turn right", {SDL_SCANCODE_KP_1}, {"Keypad 1", "Keypad 9"}},
    {Scene::Dance, "dance_pause", "Pause", {SDL_SCANCODE_P}, {"P"}},

    {Scene::Land, "land_up", "Forward", {SDL_SCANCODE_KP_8}, {"Keypad 8", "Up"}},
    {Scene::Land, "land_down", "Backward", {SDL_SCANCODE_KP_2}, {"Keypad 2", "Down"}},
    {Scene::Land, "land_left", "To the left", {SDL_SCANCODE_KP_4}, {"Keypad 4", "Left"}},
    {Scene::Land, "land_right", "To the right", {SDL_SCANCODE_KP_6}, {"Keypad 6", "Right"}},
    {Scene::Land, "land_up_left", "Forward left", {SDL_SCANCODE_KP_7}, {"Keypad 7"}},
    {Scene::Land, "land_up_right", "Forward right", {SDL_SCANCODE_KP_9}, {"Keypad 9"}},
    {Scene::Land, "land_down_left", "Backward left", {SDL_SCANCODE_KP_1}, {"Keypad 1"}},
    {Scene::Land, "land_down_right", "Backward right", {SDL_SCANCODE_KP_3}, {"Keypad 3"}},
    {Scene::Land, "land_fire", "Fire", {SDL_SCANCODE_F}, {"F", "Keypad 5"}},
    {Scene::Land, "land_target", "Next target", {SDL_SCANCODE_TAB}, {"Tab"}},
    {Scene::Land, "land_unit", "Next unit", {SDL_SCANCODE_N}, {"N"}},
    {Scene::Land, "land_rest", "Rest", {SDL_SCANCODE_SPACE}, {"Space"}},
    {Scene::Land, "land_show", "Show the company", {SDL_SCANCODE_LSHIFT, SDL_SCANCODE_KP_5}, {"Shift+Keypad 5"}},
    {Scene::Land, "land_withdraw", "Withdraw", {SDL_SCANCODE_LSHIFT, SDL_SCANCODE_KP_3}, {"Shift+PageDown"}},
    {Scene::Land, "land_view", "View", {SDL_SCANCODE_V}, {"V"}},
    {Scene::Land, "land_pause", "Pause", {SDL_SCANCODE_P}, {"P"}},

    {Scene::Sneaking, "sneak_forward", "Forward", {SDL_SCANCODE_KP_8}, {"Keypad 8", "Up"}, true},
    {Scene::Sneaking, "sneak_back", "Backward", {SDL_SCANCODE_KP_2}, {"Keypad 2", "Down"}, true},
    {Scene::Sneaking, "sneak_left", "Turn left", {SDL_SCANCODE_KP_4}, {"Keypad 4", "Left"}, true},
    {Scene::Sneaking, "sneak_right", "Turn right", {SDL_SCANCODE_KP_6}, {"Keypad 6", "Right"}, true},
    {Scene::Sneaking, "sneak_run", "Run", {SDL_SCANCODE_LSHIFT}, {"Left Shift"}, true},
    {Scene::Sneaking, "sneak_pause", "Pause", {SDL_SCANCODE_P}, {"P"}},

    {Scene::Screens, "menu_up", "Up", {SDL_SCANCODE_UP}, {"Up", "Keypad 8"}},
    {Scene::Screens, "menu_down", "Down", {SDL_SCANCODE_DOWN}, {"Down", "Keypad 2"}},
    {Scene::Screens, "menu_ok", "OK", {SDL_SCANCODE_RETURN}, {"Return"}},
    {Scene::Screens, "menu_back", "Back", {SDL_SCANCODE_ESCAPE}, {"Escape"}},
};
inline constexpr size_t kSceneActionCount = std::size(kSceneActions);

constexpr const SceneAction* scene_action(std::string_view name) {
    for (const SceneAction& a : kSceneActions)
        if (name == a.name) return &a;
    return nullptr;
}

// Keys made ready for a keyboard without a number pad or for one hand, as own_keys has them.
struct KeySet {
    const char* name;
    struct Line {
        const char *action, *key;
    };
    const Line* lines;
    size_t count;
};
inline constexpr KeySet::Line kWasdKeys[] = {
    {"sail_full", "W"}, {"sail_reef", "S"}, {"sail_left", "A"}, {"sail_right", "D"}, {"sail_attack", "E"}, {"sail_pause", "Q"},
    {"sail_status", "C"}, {"sail_map", "X"},
    {"battle_full", "W"}, {"battle_reef", "S"}, {"battle_left", "A"}, {"battle_right", "D"},
    {"land_up", "W"}, {"land_down", "S"}, {"land_left", "A"}, {"land_right", "D"}, {"land_up_left", "Q"}, {"land_up_right", "E"},
    {"land_down_left", "Z"}, {"land_down_right", "C"},
};
inline constexpr KeySet::Line kLeftHandKeys[] = {
    {"sail_full", "W"}, {"sail_reef", "S"}, {"sail_left", "A"}, {"sail_right", "D"}, {"sail_attack", "E"}, {"sail_pause", "Q"},
    {"sail_status", "C"}, {"sail_map", "X"}, {"sail_nearer", "1"}, {"sail_further", "2"},
    {"battle_full", "W"}, {"battle_reef", "S"}, {"battle_left", "A"}, {"battle_right", "D"}, {"battle_chain", "Q"}, {"battle_grape", "E"},
    {"battle_pause", "`"}, {"battle_nearer", "1"}, {"battle_further", "2"},
    {"duel_pause", "`"}, {"dance_pause", "`"}, {"sneak_pause", "`"},
    {"land_up", "W"}, {"land_down", "S"}, {"land_left", "A"}, {"land_right", "D"}, {"land_up_left", "Q"}, {"land_up_right", "E"},
    {"land_down_left", "Z"}, {"land_down_right", "C"}, {"land_unit", "R"}, {"land_pause", "`"},
    {"menu_up", "W"}, {"menu_down", "S"}, {"menu_ok", "E"}, {"menu_back", "Q"},
};
inline constexpr KeySet::Line kRightHandKeys[] = {
    {"sail_telescope", "Keypad 0"}, {"sail_back", "Keypad Enter"}, {"battle_pause", "Keypad /"},
    {"duel_pause", "Keypad /"}, {"dance_pause", "Keypad /"}, {"sneak_pause", "Keypad /"}, {"land_pause", "Keypad /"},
    {"sneak_run", "Keypad 0"}, {"land_target", "Keypad 0"}, {"land_unit", "Keypad +"}, {"land_rest", "Keypad Enter"}, {"land_view", "Keypad -"},
    {"menu_ok", "Keypad 0"}, {"menu_back", "Keypad ."},
};
inline constexpr KeySet kKeySets[] = {
    {"W A S D", kWasdKeys, std::size(kWasdKeys)},
    {"The left hand alone", kLeftHandKeys, std::size(kLeftHandKeys)},
    {"The right hand alone, on the number pad", kRightHandKeys, std::size(kRightHandKeys)},
};

}  // namespace qilin::platform
