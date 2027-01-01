# The game's details for the packaging scripts (sourced), as Toy Commander's
# games.sh (ToyCommander--QilinRecomp, the launcher's master copy) has them.
# Everything game-specific in a download comes from here: the README
# templates' @NAME@ places (fill) and kit/game.txt (write_game_txt), which
# is all the launcher knows about the game (tools/player-kit/launcher/ADOPTING.md).
game=pirates   # the data folder (qilin/pirates, the runtime's own)
REPO="Qilin1066/SidMeiersPirates--QilinRecomp"
# TITLE names files (Play <TITLE>.exe, <TITLE>.app), so it has no apostrophe
# and no exclamation mark; FULL_TITLE is the game's name, for the READMEs' prose.
TITLE="Pirates"; FULL_TITLE="Sid Meier's Pirates!"
PACKAGE="SidMeiersPirates--QilinRecomp"; EXE="Pirates.exe"; BOOT="Pirates!.exe"
# recomp/src/build.hpp's supported build, which identify checks.
BUILD_TITLE="Sid Meier's Pirates! (GOG)"; RELEASE="the GOG release for Windows"; PRODUCT="GOG"
STUDIO="Firaxis Games, Windows, 2004"
# Fills a template's @NAME@ places with the game's details.
fill() (
    export FILL_GAME="$game"
    export FILL_TITLE="$TITLE"
    export FILL_FULL_TITLE="$FULL_TITLE"
    export FILL_PACKAGE="$PACKAGE"
    export FILL_EXE="$EXE"
    export FILL_BOOT="$BOOT"
    export FILL_BUILD_TITLE="$BUILD_TITLE"
    export FILL_RELEASE="$RELEASE"
    export FILL_STUDIO="$STUDIO"
    export FILL_REPO="$REPO"
    awk '
        function subst(line,   out, i, rest, j, name) {
            out = ""
            while ((i = index(line, "@")) > 0) {
                rest = substr(line, i + 1)
                j = index(rest, "@")
                if (j == 0) break
                name = substr(rest, 1, j - 1)
                if (name ~ /^[A-Z][A-Z0-9_]*$/ && ("FILL_" name) in ENVIRON) {
                    out = out substr(line, 1, i - 1) ENVIRON["FILL_" name]
                    line = substr(rest, j + 1)
                } else {
                    out = out substr(line, 1, i)
                    line = rest
                }
            }
            return out line
        }
        { print subst($0) }
    ' "$1"
)
# Writes kit/game.txt, one name=value a line:
#   write_game_txt <file> <exe> <compiler> [<compiler_args>]
# with Windows line ends where GAME_TXT_CRLF=1. Every key is written, the
# launcher's defaults too, so the file says the whole story: the game's
# names, the data it builds from (the folder the game is installed in, or its
# Pirates!.exe; `build` is the supported release's title, which `qilin
# identify --build` checks), how it is recompiled (one step: qilin lift), what
# a compile needs (the biggest lifted files are 2 MB, which takes under 300 MB
# with zig's Clang at -O2), how the game starts (the game's folder, as
# qilin_run takes it), and where releases are published (tags vX.Y.Z).
write_game_txt() {
    {
        printf 'game=%s\ntitle=%s\nexe=%s\nboot=%s\n' "$game" "$TITLE" "$2" "$BOOT"
        printf 'build=%s\nproduct=%s\nrelease=%s\n' "$BUILD_TITLE" "$PRODUCT" "$RELEASE"
        printf 'package=%s\nrepo=%s\nrelease_tag_prefix=v\nrelease_asset_prefix=%s-\n' "$PACKAGE" "$REPO" "$PACKAGE"
        printf 'input=either\ninput_extensions=exe\ninput_inside=Pirates!.exe;Assets;miles;binkw32.dll\ninput_noun=game folder\n'
        printf 'input_hint=Choose the folder Sid Meier\047s Pirates! is installed in: it holds Pirates!.exe and the folders Assets and miles.\n'
        printf 'identify={qilin} identify {input} --json --build {game:build}\n'
        printf 'step.1={qilin} lift {input} --out {gen}\n'
        printf 'compile_memory_mb=400\nbuild_space_mb=2048\ncache_mb=2048\n'
        printf 'run_args={input}\n'
        printf 'crash_report=1\nsaves_commands=1\nprepare_shaders=1\n'
        printf 'run_options=In full screen:--fullscreen / In a window:--windowed; Without sound:--mute\n'
        printf 'compiler=%s\n' "$3"
        if [ -n "${4:-}" ]; then printf 'compiler_args=%s\n' "$4"; fi
    } | if [ "${GAME_TXT_CRLF:-0}" = 1 ]; then sed 's/$/\r/'; else cat; fi > "$1"
}

# CMake's configure step, which fetches SDL: twice more where the download, not
# the project, was at fault.
#   configure <cmake's arguments>   ($stage: a folder of this run's own)
configure() {
    for try in 1 2 3; do
        if cmake "$@" > "$stage/configure.log" 2>&1; then cat "$stage/configure.log"; return 0; fi
        cat "$stage/configure.log" >&2
        [ "$try" != 3 ] && grep -qiE 'download.*failed|status_code|timed? ?out|could not resolve' "$stage/configure.log" || return 1
        sleep 30
    done
}

# Where CMake has a part it fetched: fetched_source <build folder> <name>
fetched_source() {
    at=$(sed -n "s/^FETCHCONTENT_SOURCE_DIR_$(printf '%s' "$2" | tr '[:lower:]' '[:upper:]'):[A-Z]*=//p" "$1/CMakeCache.txt")
    printf '%s\n' "${at:-$1/_deps/$2-src}"
}
# Copies the licences every download shares into <LICENSES folder>, by
# component: SDL3 (fetched by CMake into <build>); and the vendored
# third_party/ code the kit's library and the launcher are built from
# (third_party/README.md): Dear ImGui, Vulkan-Headers, volk, Zydis with Zycore
# (qilin), FidelityFX FSR 1, FidelityFX FSR 3 and SMAA (the present
# passes).
# The project itself has no licence to copy: all rights are reserved.
#   common_licenses <LICENSES folder> <build folder> <repository root>
common_licenses() {
    lic=$1 build=$2 root=$3
    mkdir -p "$lic/SDL3" "$lic/Dear ImGui" "$lic/Vulkan-Headers" "$lic/volk" "$lic/Zydis" \
             "$lic/FidelityFX FSR" "$lic/FidelityFX FSR 3" "$lic/SMAA"
    cp "$(fetched_source "$build" sdl3)/LICENSE.txt" "$lic/SDL3/"
    cp "$root/third_party/imgui/LICENSE.txt" "$lic/Dear ImGui/"
    cp -R "$root/third_party/vulkan-headers/LICENSE.md" "$root/third_party/vulkan-headers/LICENSES" "$lic/Vulkan-Headers/"
    cp "$root/third_party/volk/LICENSE.md" "$lic/volk/"
    cp "$root/third_party/zydis/LICENSE" "$lic/Zydis/LICENSE.txt"
    cp "$root/third_party/zydis/dependencies/zycore/LICENSE" "$lic/Zydis/Zycore-LICENSE.txt"
    cp "$root/third_party/fsr1/LICENSE.txt" "$lic/FidelityFX FSR/"
    cp "$root/third_party/fsr3/LICENSE.txt" "$lic/FidelityFX FSR 3/"
    cp "$root/third_party/smaa/LICENSE.txt" "$lic/SMAA/"
}
