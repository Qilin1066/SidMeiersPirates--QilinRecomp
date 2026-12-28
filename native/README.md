# Native runtime scope

The target is a 64-bit C++23 runtime with Vulkan 1.3 graphics for the 2004 Windows PC release. Windows x64 is the first validation platform. The same native smoke target is available for 64-bit Linux, with validation pending. The Win32 compatibility launcher remains a separate build for the original executable.

The local GOG install is the initial PC reference. Its executable is PE32 x86, with Win32, Bink, Miles and Visual C++ 7.1 imports. The compatibility path already exercises Direct3D 9 through DXVK. Use a user-supplied installation for reference checks. Keep executable images, game assets, middleware binaries and copyrighted generated output out of source control and release packages.

## Milestones and acceptance

1. **Build and parity harness.** Compile native code as C++23 and use a separate x86 reference executable for differential tests. Check executable architecture before comparing deterministic edge cases and seeded inputs. The current fixture exercises synthetic arithmetic.
2. **Vulkan foundation.** Require Vulkan 1.3 and a hardware graphics queue. Submit work using synchronization2 and verify the results by reading GPU-written data back to the CPU. The Windows path also presents a diagnostic clear through a Vulkan swapchain. Reference frame capture remains a later milestone.
3. **Runtime compatibility.** Any authorized translated code should build ahead of time, with explicit 32-bit guest address and calling-convention boundaries where applicable. Report unsupported imports and indirect calls with their address or name. Prioritize platform, file and save handling, timing, input, audio, video and the graphics boundary before gameplay validation.
4. **Reference parity.** Verify startup, the title screen, input, audio and cinematics. Compare an original-settings playthrough across sailing, combat, ports and save/reload before enabling optional graphics changes. Record the reference build and settings with each result.
5. **Display enhancements.** Validate resolution scaling, widescreen and ultrawide HUD placement and optional higher refresh rates against the reference. Retain the original presentation and timing as defaults until enhancement parity is established.

The repository currently covers the synthetic parity fixture, GPU queue/readback smoke test and Windows swapchain smoke test. Game boot and gameplay parity are pending.

## Windows x64 Vulkan smoke test

Run from the project root with Visual Studio 2022 Build Tools and a working 64-bit Vulkan driver.

```powershell
cmake -S . -B out/native-x64 -G "Visual Studio 17 2022" -A x64 -DPIRATES_ENABLE_GPU_TEST=ON -DPIRATES_ENABLE_PRESENT_TEST=ON
cmake --build out/native-x64 --config Release
ctest --test-dir out/native-x64 -C Release --output-on-failure
```

The driver supplies the Vulkan loader. The build uses an installed Vulkan-Headers CMake package or the existing pinned Khronos dependency. The test covers loader and device selection, queue submission, a transfer-to-host barrier and readback. [Khronos Vulkan device and queue specification](https://docs.vulkan.org/spec/latest/chapters/devsandqueues.html), [Khronos Vulkan synchronization specification](https://docs.vulkan.org/spec/latest/chapters/synchronization.html).

The presentation test briefly opens a Win32 window. Its Vulkan swapchain requires a desktop session and support for transfer clears on the surface. Omit `PIRATES_ENABLE_PRESENT_TEST` for a headless build or invoke `PiratesVulkanSmoke.exe --present` directly on a desktop. The test submits one frame and uses queue idle at shutdown with the baseline swapchain extension. [Khronos swapchain synchronization guide](https://docs.vulkan.org/guide/latest/swapchain_semaphore_reuse.html).

## Windows synthetic parity fixture

```powershell
cmake -S tests/parity -B out/parity-win32 -G "Visual Studio 17 2022" -A Win32
cmake -S tests/parity -B out/parity-x64 -G "Visual Studio 17 2022" -A x64
cmake --build out/parity-win32 --config Release
cmake --build out/parity-x64 --config Release
python tests/parity/compare.py out/parity-win32/Release/pilot-reference.exe out/parity-x64/Release/pilot-translated.exe
```
