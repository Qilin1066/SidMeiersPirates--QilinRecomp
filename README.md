# SidMeiersPirates--QilinRecomp

A static recompilation of **Sid Meier's Pirates!** (Firaxis Games, Windows, 2004): the game's own 32-bit program, translated into C++23 and compiled for your computer, with Windows, Direct3D 9 and the Miles sound library replaced by native code and a Vulkan 1.3 renderer. There is no emulator, interpreter or JIT in it.

It has the same requirements and scope as its sister projects, down to the same settings menu and launcher: [GBTGhoulies--QilinRecomp](https://github.com/Qilin1066/GBTGhoulies--QilinRecomp), [SimsponsRoadRage--QilinRecomp](https://github.com/Qilin1066/SimsponsRoadRage--QilinRecomp), [ToyCommander--QilinRecomp](https://github.com/Qilin1066/ToyCommander--QilinRecomp) (whose launcher the downloads share) and the other QilinRecomp projects.

> **No game data is included, and none ever will be.** You need your own copy of the game. The game's code is made from it on your own computer and is never distributed. `.gitignore` and a check in CI keep game files and generated code out of the repository.

**Version 0.2.0 is the first release of the recompiled game** (0.1.0 was the older [compatibility launcher](docs/compatibility-launcher.md)). What works and what hasn't been seen yet is under [Status](#status).

## Your copy of the game

One release is supported: **GOG's**, for Windows, installed. What counts is the SHA-256 of its `Pirates!.exe`:

| Release | `Pirates!.exe`, SHA-256 | This port |
|---|---|---|
| GOG | `6e88b90e4e2e30248d9e4de747b521cc03822b7ffeb214fd272b8ad1817447c9` | supported |
| Steam, the original disc (any language, patched or not), the Xbox, PSP, Wii and phone versions | other programs | refused |

Every other `Pirates!.exe` is refused with its name and the reason, before anything is built, and so is a GOG one that has been changed: the translated code and every address the runtime uses are this one program's.

Choose the folder the game is installed in, or the `Pirates!.exe` in it. The folder holds `Pirates!.exe`, `binkw32.dll` and the folders `Assets` and `miles`. It is only read: saves, settings and everything else go to a folder of this port's own. An installer (`setup_*.exe`) has to be installed first; on a computer without Windows, copy the installed folder from a PC.

## Playing

### Downloads

Each release has its downloads on the [Releases page](https://github.com/Qilin1066/SidMeiersPirates--QilinRecomp/releases):

| System | Download | Then |
|---|---|---|
| Windows 10 (1803 or later) or 11, x64 | `SidMeiersPirates--QilinRecomp-<version>-windows-x64.zip` | unzip it, double-click **Play Pirates.exe** |
| Linux x86-64 (glibc 2.35 or later), Steam Deck | `SidMeiersPirates--QilinRecomp-<version>-linux-x86_64.tar.gz` | unpack it, double-click **Play Pirates** |
| Linux ARM64: Raspberry Pi 4 or 5 (64-bit Raspberry Pi OS, Trixie or later) | `SidMeiersPirates--QilinRecomp-<version>-linux-arm64.tar.gz` | the same |
| macOS 14.5 or later, Apple silicon or Intel | `SidMeiersPirates--QilinRecomp-<version>-macos.dmg` | drag the app onto Applications and open it; the first time, Privacy & Security's **Open Anyway** |
| iPad and iPhone (iOS 16 or later) | from the Mac app | **Play on iPad** in its launcher; needs Xcode ([how](docs/platforms.md#the-ipad-and-iphone-from-the-mac)) |
| Android 13 or later, ARM64 | `SidMeiersPirates--QilinRecomp-<version>-android.apk` | install it, choose the game's folder copied to the device, then **Play** |

Everywhere a graphics driver with **Vulkan 1.3** is needed (on Macs, iPads and iPhones MoltenVK, which the download brings).

The launcher asks for the game's folder, says at once if it is another release, and builds the game: a few minutes on a desktop PC, longer on a Raspberry Pi or a phone. After that, **Play** starts it. An update compiles only what changed. Windows, Linux and Android bring their own compiler (LLVM-MinGW, zig); a Mac uses Apple's command line tools, which the app offers to install. The build needs about 2 GB of free disk space.

Without the window: `"Play Pirates" --setup <the game's folder>` builds it from a terminal. Each download's `README.txt` has the details, and [`docs/platforms.md`](docs/platforms.md) describes how the downloads are made.

### Controls

The keyboard and the mouse play as in the original, with the keys of its own `KeyMap.ini`: the number pad above all, with Num Lock on or off. The original knows no controller; here one presses those keys and moves the pointer:

| Controller | Presses |
|---|---|
| Left stick, D-pad | keypad 8, 2, 4, 6: steering, sails, walking |
| Right stick; right and left trigger | the mouse pointer; its left and right button |
| A, B | keypad 5 and F; Escape |
| X, Y, left and right shoulder | keypad 7, 9, 1, 3 |
| Start, Back | Return, Tab |
| Left and right stick pressed | left Shift, V |

On a phone or tablet without a controller, one is drawn on the screen. What each button does in each part of the game is in [`docs/controls.md`](docs/controls.md).

| Key | Does |
|---|---|
| F1, or Back and Start together | opens and closes the settings menu; the game stands still under it |
| F3 | the frame times |
| F11, Alt+Enter | full screen |
| F12 | a screenshot, in `screenshots` in the data folder |

With Shift, F1, F3, F9, F11 and F12 reach the game (Shift+F11 is its Quest Log).

### Settings

All in the F1 menu, in English, German, French, Spanish or Italian, and kept in `pirates.ini`. Everything is at the original's values until you change it, and **Compare with the original picture** shows the difference.

- **Display:** full screen or a window; any shape from an upright phone's to three screens in a row, with the cameras seeing more at the sides or above and below; where the HUD goes and how large it is; a wider view at sea and in battles; the resolution the game is drawn at; anisotropic filtering; SMAA, AMD FSR 1 and FSR 3 with frame generation; scanlines; vsync, low latency and the frame rate; texture packs.
- **Controls:** other keys for each control, rumble, dead zone, sensitivity and pointer speed, the controls on a touch screen.
- **Game:** the volume and balance, mono, a night mode, muting and pausing by itself; the saves with a name and a note of your own, copied, taken away and put back.
- **Mods** and **Search** (Ctrl+F): every option by its words, and those you have changed.

In sailing, the duel, the battles on land and walking in a town the game makes about 32 steps a second with every setting, because its work there goes by frames. With a higher frame rate chosen, the port draws pictures between those steps ([`docs/timing.md`](docs/timing.md)).

### Saves

Saves and settings are kept apart from the game and from the download, and an update doesn't touch them:

| System | The data folder |
|---|---|
| Windows | `%LOCALAPPDATA%\qilin\pirates` |
| Linux | `~/.local/share/qilin/pirates` (or under `$XDG_DATA_HOME`) |
| macOS | `~/Library/Application Support/qilin/pirates` |
| iPad, iPhone | `qilin/pirates` in the app's folder in the Files app |
| Android | the app's own storage; **Back up saves and settings** in the app writes them to a `.zip` |

`documents` in it is what the game sees as your Documents folder, with its saves in `My Games`. At sea, Shift+S saves and Shift+L loads that save. The port keeps backups (`save-backups`); the launcher's **More** page copies all saves to one file, takes them in again, and brings in the saves of the original game on this computer. These are copied, never moved or changed.

### Mods

A mod is a folder of files: textures (`.dds`, `.tga`), models, sounds (`.wav`; music and speech as `.mp3` or `.flac` too), films, the game's `.ini` files, or a whole `.fpk` archive. Drop the folder or its `.zip` on the window of the game, or put it into `mods` in the data folder; inside it the folders may be as they like, only the files' names count. The F1 menu's **Mods** page switches each on and off and puts them in order: where two have the same file, the first one wins, and the page says so. What the game couldn't use is named there with the reason. The game's own files are never changed, and nothing is loaded that is a program. Changes hold from the next start; after a run that stopped with mods the next starts without them.

Files in the `Custom` folders of the original game go on working as they did; the one in your Documents wins over mods.

- `mod.ini` in a mod may give its `name`, `version`, `author` and `description`.
- `texts.txt` in a mod, or in the data folder, puts other words in place of the game's, a line for each: `Gold: {0} = Gold: {0} pieces`. `{0}` to `{9}` stand for what changes, `\n` breaks a line, and a line that begins with `;` is a note. The **Mods** page can write down each text the game shows, as a file to fill in. The game's fonts have the letters of western Europe; others are written without their accents.
- PNG or DDS files named as the **Display** page's texture packs name them (`<width>x<height>_<hash>`) work in a mod too.

## Status

| Part | State |
|---|---|
| The recompiler | all 10,898 functions of `Pirates!.exe` and 645 of `binkw32.dll` that the game can reach on this port's processor are translated; 85 for other processors are left out, each with its reason; no byte of code unaccounted for ([`docs/code-analysis.md`](docs/code-analysis.md)) |
| Against the original's code | no mismatch in the differential test's trials, which ran 909,490 of the program's 909,496 translated instructions and all 60,860 of the video library's, each in three trials or more; the other six can never run ([`docs/code-analysis.md`](docs/code-analysis.md)) |
| The game | seen in pictures, started from a script: the films and the main menu, sailing, the map, a town's pages, the governor's house, the tavern, the battles at sea and on land, the duel, the dance and sneaking into a town ([`docs/graphics.md`](docs/graphics.md)) |
| Not seen yet | a whole career played by hand; the films' own subtitles |
| Windows x64 download | tried from the zip on Windows 11, with the launcher's command line: it takes the game's folder, builds the game and runs it to the main menu. Not tried: the launcher's window, and other PCs |
| Linux, Raspberry Pi, macOS, iPad, Android downloads | the same source and packaging as the sister projects'. GitHub's machines build the Linux, macOS and iPad ones on every push and check, without the game, that their programs start and that a small program builds with them; Android's code is compiled there. The game itself hasn't been played on any of them |

What the runtime doesn't provide stops the game with a message that names it, in the log as well (`work/run.log` and `work/run-errors.log` in the download). Please send both with a report.

## Building from the source

On Windows with Visual Studio 2022 (17.10 or later) and its "Desktop development with C++", double-click **`Play Pirates.bat`** in a clone: it builds the game from your copy and starts it. **`Update Pirates.bat`** gets the latest code first. On Linux and macOS:

```sh
sh tools/build-pirates.sh "<the game's folder>" --play
```

The project is **C++23** and needs CMake 3.25 and one of GCC 14, Clang 19, Xcode 16 or Visual Studio 2022 17.10. CMake uses an installed SDL3 (3.4 or later), or else downloads SDL 3.4.20, checks its SHA-256 and builds it in. The Vulkan C++ headers and 7-Zip's LZMA decoder (for the launcher) are downloaded too, pinned. On Linux, SDL needs these packages (Debian, Ubuntu, Raspberry Pi OS):

```sh
sudo apt install libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxfixes-dev libxi-dev libxss-dev libxtst-dev \
    libwayland-dev libxkbcommon-dev wayland-protocols libdecor-0-dev libegl-dev \
    libasound2-dev libpulse-dev libpipewire-0.3-dev libudev-dev libdbus-1-dev libusb-1.0-0-dev
```

Step by step, and for the tests, none of which needs the game:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DPIRATES_NATIVE=OFF
cmake --build build --parallel
ctest --test-dir build --output-on-failure
build/qilin lift "<the game's folder>" --out gen        # never commit gen/
cmake -B build -DQILIN_GEN_DIR=$PWD/gen && cmake --build build --target qilin_run
build/qilin_run "<the game's folder>"
```

CI builds and tests it with warnings as errors on Linux x64 (GCC 14, Clang 19), Linux ARM64 (GCC 14), macOS (Apple silicon and Intel) and Windows x64 (MSVC), and makes every download. No game data is there, so CI runs everything but the game itself.

## Layout

| Path | What |
|---|---|
| `recomp/src/` | the recompiler, `qilin`; `game.hpp` and `game_addresses.hpp` hold all that is known of this one program |
| `recomp/runtime/` | the runtime: `host/` (Windows, the C runtime, Miles, threads), `gfx/` (Direct3D 9, Vulkan, the presenter), `audio/`, `platform/` (SDL3), `ui/` (the settings menu) |
| `recomp/tests/` | the recompiler's tests; the runtime's are beside their parts |
| `tools/player-kit/` | the downloads and the launcher |
| `tools/check/`, `tools/difftest/` | the decoder's and the x87's checks, and the differential test against the original |
| `docs/` | [the recompiler and runtime](docs/recompiler-core.md), [the program's code](docs/code-analysis.md), [graphics](docs/graphics.md), [time](docs/timing.md), [controls](docs/controls.md), [the downloads](docs/platforms.md) |
| `third_party/` | vendored code with its own licences ([list](third_party/README.md)) |
| `src/`, `linux/` | the older [compatibility launcher](docs/compatibility-launcher.md), a separate tool: it starts the original program and isn't the recompiled game |
| `native/`, `tests/` | the earlier x64 foundation and its tests, a development reference ([README](native/README.md)); not in any download |

## Versions and changes

Releases are numbered `vX.Y.Z` and recorded in [`CHANGELOG.md`](CHANGELOG.md). The number lives in one place, `project(... VERSION ...)` in `CMakeLists.txt`.

## Licence

All rights reserved. No licence is granted for this project's own code or documentation: nobody may use, copy, change or distribute it without the owner's explicit written permission. Vendored code in `third_party/` keeps its own licences, and SDL3 its zlib licence.

The game itself belongs to its owners and is not covered by anything here: you need your own copy, and nothing built from it may be shared.

This is an unofficial fan project. It is not affiliated with, authorised or endorsed by Firaxis Games, Take-Two Interactive, 2K, Atari or GOG. Sid Meier's Pirates! and the other names here are trademarks of their owners, used only to say which game and systems this project works with.
