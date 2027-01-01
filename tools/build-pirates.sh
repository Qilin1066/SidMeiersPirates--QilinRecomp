#!/bin/sh
# Builds the game in one go from the source on Linux (a Raspberry Pi too) and
# macOS, as tools/build-pirates.ps1 does on Windows: the recompiler, the lift
# of your Pirates!.exe, then the game. Run it again after an update:
# only what changed is rebuilt.
#
#   sh tools/build-pirates.sh [<the folder the game is installed in, or its Pirates!.exe>] [--pull] [--play] [--jobs N]
#
# The game's folder is needed the first time only: it is used where it is,
# and build-game/game-folder.txt remembers it (GOG's Windows release, copied
# from a PC). --pull gets the latest code first, --play starts the game
# after. --jobs: how many files to compile at once (by default as many as the
# processor's cores and the memory allow: each takes up to about a gigabyte).
# CC and CXX name another compiler. README.md, Building, lists what it needs.
set -eu
unset CDPATH
root=$(cd "$(dirname "$0")/.." && pwd)
build=$root/build-game
remembered=$build/game-folder.txt
# Pirates!.exe in the folder $1, in any letter case; else in the only folder
# inside it that has one. Else nothing.
find_program() {
    for f in "$1"/[Pp][Ii][Rr][Aa][Tt][Ee][Ss]!.[Ee][Xx][Ee]; do
        if [ -f "$f" ]; then printf '%s\n' "$f"; return; fi
    done
    found=''
    for f in "$1"/*/[Pp][Ii][Rr][Aa][Tt][Ee][Ss]!.[Ee][Xx][Ee]; do
        [ -f "$f" ] || continue
        [ -z "$found" ] || return 0
        found=$f
    done
    [ -z "$found" ] || printf '%s\n' "$found"
}
say() { printf '%s\n' "$*"; }
fail() { printf 'Stopped: %s\n' "$*" >&2; exit 1; }

game='' pull='' play='' jobs=''
while [ $# -gt 0 ]; do
    case $1 in
        --pull) pull=1 ;;
        --play) play=1 ;;
        --jobs)
            [ $# -gt 1 ] || fail "--jobs needs a number"
            shift
            jobs=$1
            case $jobs in ''|0|*[!0-9]*) fail "--jobs needs a number, not '$jobs'" ;; esac ;;
        -h|--help) sed -n '2,/^set -eu/p' "$0" | sed -e '$d' -e 's/^# \{0,1\}//'; exit 0 ;;
        -*) fail "unknown option $1 (--help lists them)" ;;
        *) [ -z "$game" ] || fail "one game only: '$game' or '$1'"; game=$1 ;;
    esac
    shift
done

command -v cmake > /dev/null 2>&1 || fail "CMake isn't installed (3.25 or later). Debian, Ubuntu, Raspberry Pi OS: sudo apt install cmake. macOS: brew install cmake."
if [ "$(uname)" = Darwin ] && ! xcode-select -p > /dev/null 2>&1; then
    fail "Apple's command line tools (the compiler) aren't installed: run xcode-select --install, then this again."
fi

if [ -n "$pull" ]; then
    say "== Getting the latest code"
    command -v git > /dev/null 2>&1 || fail "Git isn't installed, so the code can't be updated."
    before=$(git -C "$root" rev-parse HEAD) || fail "this folder isn't a git clone, so it can't update itself."
    git -C "$root" pull --ff-only || fail "git pull failed: the message above says why. 'git status' lists files changed here."
    if [ "$before" != "$(git -C "$root" rev-parse HEAD)" ]; then
        # The new copy of this script builds the new code.
        set --
        [ -z "$game" ] || set -- "$game"
        [ -z "$play" ] || set -- "$@" --play
        [ -z "$jobs" ] || set -- "$@" --jobs "$jobs"
        exec sh "$root/tools/build-pirates.sh" "$@"
    fi
fi

# The game: the one given, else the one used last.
if [ -z "$game" ] && [ -f "$remembered" ]; then game=$(cat "$remembered"); fi
[ -n "$game" ] || fail "say where the game is: sh tools/build-pirates.sh <the folder Sid Meier's Pirates! is installed in>"
if [ -d "$game" ]; then
    game=$(cd "$game" && pwd)
    program=$(find_program "$game")
    [ -n "$program" ] || fail "$game has no Pirates!.exe: give the folder the game is installed in, which holds it."
    game=$(dirname "$program")
elif [ -f "$game" ]; then
    game=$(cd "$(dirname "$game")" && pwd)
    [ -n "$(find_program "$game")" ] || fail "$game has no Pirates!.exe: give the folder the game is installed in, which holds it."
else
    fail "$game isn't there (moved or deleted): give the game's new place."
fi

# CMake refuses a build folder that was made somewhere else (the project's
# folder moved, renamed or copied): its own files go, what was recompiled
# and the chosen folder stay. (Before the compiler is looked for, which a new build folder needs.)
if [ -f "$build/CMakeCache.txt" ]; then
    was=$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$build/CMakeCache.txt")
    made=$(sed -n 's/^CMAKE_CACHEFILE_DIR:INTERNAL=//p' "$build/CMakeCache.txt")
    if ! [ "$was/CMakeLists.txt" -ef "$root/CMakeLists.txt" ] || ! [ "$made/CMakeCache.txt" -ef "$build/CMakeCache.txt" ]; then
        say "Setting the build up again: the project folder was moved (it was built at $was)."
        rm -rf "$build/CMakeCache.txt" "$build/CMakeFiles" "$build"/_deps/*-subbuild
    fi
fi

# Compiler: the one named, or a system's versioned one where its default is too old for C++23's library.
if [ -z "${CXX:-}" ] && [ "$(uname)" = Linux ] && [ ! -f "$build/CMakeCache.txt" ]; then
    major=$(g++ -dumpversion 2> /dev/null | sed 's/\..*//')
    if [ "${major:-0}" -lt 14 ]; then
        command -v g++-14 > /dev/null 2>&1 || fail "GCC 14 or later isn't installed. Debian 13, Raspberry Pi OS (Trixie), Ubuntu 24.04: sudo apt install g++-14."
        CC=gcc-14 CXX=g++-14
        export CC CXX
    fi
fi

if [ -z "$jobs" ]; then
    if [ "$(uname)" = Darwin ]; then
        cores=$(sysctl -n hw.ncpu)
        megabytes=$(($(sysctl -n hw.memsize) / 1048576))
    else
        cores=$(nproc)
        # What is free now, not what the machine has: a Pi's desktop and browser take their share.
        megabytes=$(($(sed -n 's/^MemAvailable: *\([0-9]*\) kB/\1/p' /proc/meminfo) / 1024))
    fi
    jobs=$((megabytes / 1000))
    [ "$jobs" -le "$cores" ] || jobs=$cores
    [ "$jobs" -ge 1 ] || jobs=1
fi

mkdir -p "$build/gen"
say "== Configuring"
cmake -S "$root" -B "$build" -DCMAKE_BUILD_TYPE=Release -DQILIN_GEN_DIR="$build/gen" ||
    fail "configuring failed: the message above says why. On Linux, README.md (Building) lists the packages SDL needs; the first time also downloads SDL."
say "== Building the recompiler"
cmake --build "$build" --target qilin --parallel "$jobs" || fail "the recompiler didn't build."

say "== Checking the game"
code=0
answer=$("$build/qilin" identify "$game" --json) || code=$?
message=$(printf '%s\n' "$answer" | sed -n 's/.*"message": *"\([^"]*\)".*/\1/p')
[ "$code" -eq 0 ] || fail "${message:-$answer}"
say "$message"
printf '%s\n' "$game" > "$remembered"

say "== Recompiling Pirates!.exe into C++"
"$build/qilin" lift "$game" --out "$build/gen" || fail "Pirates!.exe couldn't be recompiled."
if [ -s "$build/gen/failures.txt" ]; then fail "not all of Pirates!.exe could be recompiled (see $build/gen/failures.txt)"; fi
cmake -S "$root" -B "$build" > /dev/null || fail "configuring with the recompiled code failed."
say "== Building Pirates ($jobs files at once; the first time compiles the whole game)"
cmake --build "$build" --target qilin_run --parallel "$jobs" ||
    fail "the game didn't build. If a compiler was 'Killed', memory ran out: close other programs and run this again with --jobs 1; it goes on from the files already compiled."

say "Built: $build/qilin_run"
if [ -n "$play" ]; then exec "$build/qilin_run" "$game"; fi
say "Play:  sh tools/build-pirates.sh --play"
