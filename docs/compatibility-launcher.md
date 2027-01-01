# The compatibility launcher (the older tool)

This is not the recompiled game ([README](../README.md)). It is a separate, earlier program for Windows, `PiratesLauncher.exe`, which starts the **original** 32-bit game from your own copy. Nothing of it is in the recompiled game's downloads, and neither needs the other.

A C++23 launcher for the original 32-bit Windows release of Sid Meier’s Pirates! (2004). It starts a copy you supply and provides display settings, Vulkan translation through DXVK, and optional AMD FidelityFX Super Resolution through Magpie.

## Download

Open a successful run of the [Windows launcher workflow](https://github.com/Qilin1066/SidMeiersPirates--QilinRecomp/actions/workflows/windows-launcher.yml) for `main` and download **PiratesLauncher-Windows-x86** under **Artifacts**. Extract the archive and run `PiratesLauncher.exe`.

## Build

Use Visual Studio 2022 Build Tools with the Desktop development with C++ workload and a recent CMake. Build the launcher for Win32 so the Vulkan check uses the same 32-bit driver as the game. CMake uses installed Vulkan headers when available and fetches a pinned Khronos revision otherwise.

    cmake -S . -B build -G "Visual Studio 17 2022" -A Win32 -DPIRATES_COMPATIBILITY_LAUNCHER=ON
    cmake --build build --config Release

Run build\Release\PiratesLauncher.exe. The recommended hosts are Windows 10 and 11.

## Select your copy

- **Steam or GOG.** Choose **Find installed game** to locate app 3920 across registered Steam libraries, or a GOG copy (registered by GOG's installer or GOG Galaxy, or in their default folders); the launcher also looks at its first start. You can also choose the game’s folder, its executable, or the Steam library root. Keep the Steam client available if your game needs it. [Steam app configuration](https://steamdb.info/app/3920/config/).
- **GOG or an installed PC disc copy.** Paste, browse to, or drop the folder containing Pirates!.exe or the executable itself. A quoted path on the command line also preselects the source.
- **PC release media.** Choose an ISO or ZIP and select **Open ISO or ZIP**. Windows mounts the ISO or opens the ZIP. Install from the mounted disc or extract the archive and use the installer it contains, then select the installed game folder. [Windows ISO mounting](https://devblogs.microsoft.com/scripting/use-powershell-to-work-with-windows-explorer/).

Select **Play Pirates!**. F1 opens the separate launcher settings window while the game launched by this launcher has focus. **Return to game** restores the game window. Display and Vulkan changes apply after the game exits and is launched again.

## Display

The preset list offers the nearest monitor’s reported native resolution, the current desktop mode when it differs, 4:3 options, and other reported modes. Enter both dimensions for a custom size. Select **Windowed** or **Fullscreen** and choose **Save display settings**. You can use **Browse** to point to a different Config.ini. The launcher edits the game’s display keys and preserves other settings. Some widescreen sizes can stretch or clip the game’s interface. [GOG support](https://support.gog.com/hc/en-us/articles/213530669-Sid-Meier-s-Pirates), [widescreen behavior](https://www.wsgf.org/dr/sid-meiers-pirates-2004).

## Vulkan 1.3

Download [DXVK 2.6.2](https://github.com/doitsujin/dxvk/releases/tag/v2.6.2), extract it, and select its x32\d3d9.dll. Choose **Install DXVK** to enable Vulkan for that installed copy. This copies the selected DLL beside Pirates!.exe and preserves any pre-existing wrapper. The game folder must be writable and on a volume that supports named file streams, such as NTFS. Keep the original DLL from the package for **Remove DXVK**, which checks the launcher’s ownership marker and verifies the DLL against the selected source before removal. The launcher checks for a 32-bit Vulkan 1.3 GPU. DXVK also has driver feature requirements. [DXVK on Windows](https://github.com/doitsujin/dxvk/wiki/Windows), [DXVK driver support](https://github.com/doitsujin/dxvk/wiki/Driver-support).

## Vulkan graphics options

Open **F1 → Graphics options** to set vertical sync, the frame-rate limit, anisotropic filtering, swapchain MSAA, or an FPS overlay. The options apply at the next game launch through DXVK. **Restore defaults** clears the launcher's overrides and leaves DXVK's own configuration in effect. [DXVK options](https://github.com/doitsujin/dxvk/blob/v2.6.2/dxvk.conf).

## Ultrawide

Choose your monitor's native mode or one of the explicit ultrawide presets and save the display settings. Original Pirates! menus and HUD have a 4:3 layout, and some widescreen settings can stretch or clip them. Use a 4:3 window with aspect-preserving scaling in Magpie for the original layout on an ultrawide monitor. [Widescreen behavior](https://www.wsgf.org/dr/sid-meiers-pirates-2004).

## Linux with Wine or Proton

For a standalone PC installation under Wine, copy the built Windows launcher to Linux and use the same Wine prefix you used to install the game. The helper accepts the installed game folder or executable and the built Windows launcher.

    WINEPREFIX="$HOME/.wine-pirates" sh linux/run-pirates.sh \
        "/path/to/Pirates!/Pirates!.exe" "/path/to/PiratesLauncher.exe"

Configure the Wine prefix for DXVK to use Vulkan and the launcher graphics options. Use a DXVK build appropriate for your 32-bit Vulkan driver. For the Steam edition, use Steam's compatibility settings to select Proton, which manages its own DXVK and prefix. [DXVK setup for Wine](https://github.com/doitsujin/dxvk/tree/v2.6.2), [Valve Proton](https://github.com/ValveSoftware/Proton).

## AMD FSR

Extract a [Magpie release](https://github.com/Blinue/Magpie/releases/latest), select Magpie.exe, and choose **Open Magpie**. Use a game profile with the **FSR** scaling mode or select it in Magpie’s default profile. Save the game in windowed mode at a resolution below the target display resolution, launch, then use Magpie’s configured scaling shortcut. In Magpie 0.13, Alt+Shift+Q toggles windowed scaling and Alt+Shift+A toggles fullscreen scaling. Magpie performs spatial FSR on the game window, including the interface. [Magpie documentation](https://github.com/Blinue/Magpie).

Game files, installer archives, third-party executables, and build output are kept local.
