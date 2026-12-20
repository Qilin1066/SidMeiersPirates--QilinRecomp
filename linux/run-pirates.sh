#!/bin/sh
set -eu

if [ "$#" -lt 1 ] || [ "$#" -gt 2 ]; then
    printf '%s\n' 'Usage: run-pirates.sh GAME_EXE_OR_FOLDER [WINDOWS_LAUNCHER_EXE]' >&2
    exit 2
fi

if ! command -v wine >/dev/null 2>&1 || ! command -v winepath >/dev/null 2>&1; then
    printf '%s\n' 'Install Wine, including the winepath command.' >&2
    exit 1
fi

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
launcher=${2:-"$script_dir/../PiratesLauncher.exe"}
if [ "$#" -eq 1 ] && [ ! -f "$launcher" ]; then
    launcher=$script_dir/../build/Release/PiratesLauncher.exe
fi
game=$1
if [ -d "$game" ]; then
    game=$game/Pirates!.exe
fi
if [ ! -f "$game" ] || [ ! -f "$launcher" ]; then
    printf '%s\n' 'Provide an installed Pirates!.exe and a built Windows launcher.' >&2
    exit 1
fi

game=$(winepath -w -- "$game")
if [ -z "$game" ]; then
    printf '%s\n' 'Wine could not map the game path into the current prefix.' >&2
    exit 1
fi
exec wine "$launcher" "$game"
