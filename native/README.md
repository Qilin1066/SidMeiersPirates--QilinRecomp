# Native runtime scope

The target is a 64-bit C++23 runtime with Vulkan 1.3 graphics for the 2004 Windows PC release. The Windows x64 preset builds the PE32 compatibility runtime, lifter, diagnostic tools, and Vulkan backend. The Linux x64 preset builds the shared x86 execution helpers, shader translator, Vulkan backend, and headless diagnostics. The separate Win32 compatibility launcher runs the original executable.

The local GOG install is the initial PC reference. Its executable is PE32 x86, with Win32, Bink, Miles and Visual C++ 7.1 imports. The compatibility path already exercises Direct3D 9 through DXVK. Use a user-supplied installation for reference checks. Keep executable images, game assets, middleware binaries and copyrighted generated output out of source control and release packages.

## Milestones and acceptance

1. **Build and parity harness.** Compile native code as C++23 and use a separate x86 reference executable for differential tests. Check executable architecture before comparing deterministic edge cases and seeded inputs. The current fixture exercises synthetic arithmetic.
2. **Vulkan foundation.** Require Vulkan 1.3 and a hardware graphics queue. Submit work using synchronization2 and verify the results by reading GPU-written data back to the CPU. The Windows path also presents a diagnostic clear through a Vulkan swapchain. Reference frame capture remains a later milestone.
3. **Runtime compatibility.** Any authorized translated code should build ahead of time, with explicit 32-bit guest address and calling-convention boundaries where applicable. Report unsupported imports and indirect calls with their address or name. Prioritize platform, file and save handling, timing, input, audio, video and the graphics boundary before gameplay validation.
4. **Reference parity.** Verify startup, the title screen, input, audio and cinematics. Compare an original-settings playthrough across sailing, combat, ports and save/reload before enabling optional graphics changes. Record the reference build and settings with each result.
5. **Display enhancements.** Validate resolution scaling, widescreen and ultrawide HUD placement and optional higher refresh rates against the reference. Retain the original presentation and timing as defaults until enhancement parity is established.

The repository currently covers PE32 image mapping, Win32 and multimedia shims, synthetic parity fixtures, and the Vulkan readback and Windows presentation smoke tests. Game boot and gameplay parity are pending.

## Native x64 presets

Use CMake 3.25 or later and Python 3.9 or later for tests and the launch tool. Windows uses Visual Studio 2022 with the C++ workload. Linux uses Ninja and an x86-64 C++23 toolchain with `std::format` support, such as GCC 13 or later. Both presets use pinned Vulkan headers and load Vulkan at runtime. Offscreen work uses the Vulkan driver without a window. Surface creation takes an existing Win32 or Wayland window, and the Win32 diagnostic also exercises swapchain presentation.

```powershell
cmake --preset windows-x64
cmake --build --preset windows-x64
ctest --preset windows-x64
```

```sh
cmake --preset linux-x64
cmake --build --preset linux-x64
ctest --preset linux-x64
```

The presets leave driver-dependent tests opt-in. Configure with `-DPIRATES_ENABLE_GPU_TEST=ON` for GPU readback and `-DPIRATES_ENABLE_PRESENT_TEST=ON` for the Windows desktop tests. The native runtime, analyzer, and lifter treat compiler warnings as errors. Generated sources scope their diagnostic pragmas around generated code.

## Validated launch

Run the launcher on an already linked native program. Keep the launch manifest with the executable or choose an output directory with a stable relative layout. List the external files required by that build with repeatable `--require` options. Use `--require-dir` for required directories. Replace the example paths with your own local files.

```text
python tools/recomp_launcher.py emit launch.json --binary build/Release/recompiled.exe --data-dir "D:/Local Game Data" --require "Data/settings.dat"
python tools/recomp_launcher.py validate launch.json
python tools/recomp_launcher.py run launch.json
```

The emitted JSON records the format version and SHA-256 of the binary and required files. The binary must be a Windows x64 PE32+ or Linux x86-64 ELF with an entry point in a file-backed executable section or segment. Required paths must stay in the external data root. Paths resolve from the manifest location, with absolute paths used when Windows inputs are on separate drives. Change a file and validation fails until you restore it or emit a new manifest for the new inputs. The `run` command repeats the checks, verifies the native host matches the executable format, then passes the validated absolute `--data-dir` to the program. Append `--` followed by program arguments when emitting the manifest. Linux can validate a Windows manifest and launch an ELF x86-64 program that accepts `--data-dir`.

Install the launcher script from either configured build with `cmake --install <build-dir> --component RecompLauncher --prefix <package-dir>`.

Pass `--runtime-config` and `--vulkan-probe` to check the linked executable's options and the host Vulkan 1.3 graphics queue before boot. Use the same flags with `run` to require both checks for launch.

```text
python tools/recomp_launcher.py preflight launch.json --runtime-config --vulkan-probe out/native-x64/native/Release/PiratesVulkanSmoke.exe
```

### Optional local console inputs

Use --console-root for the local directory and --console-input PLATFORM
FILE SHA256 for each optional input. Supply a relative filename and an
expected digest from a separate record. Xbox accepts .xbe, .iso and .xiso
names. Wii accepts .dol, .iso and .wbfs names.

```powershell
python tools/recomp_launcher.py emit launch.json --binary build/Release/recompiled.exe --data-dir 'D:/Local PC Data' --console-root 'D:/Local Console Inputs' --console-input xbox 'Xbox/disc.iso' '<expected SHA-256>'
python tools/recomp_launcher.py validate launch.json
```

Console inputs use manifest version 2. Version 1 still works for PC inputs.
The launcher checks root confinement and hashes each input during emit,
validate, preflight and run. The manifest records only paths and digests.
Extraction and runtime asset loading remain separate work.

### Windows Vulkan presentation settings

Use `--display-size WIDTH HEIGHT` to set the Vulkan window's initial client
size in pixels. Each dimension accepts an integer from 1 to 16384. Use
`--frame-cap FPS` for an optional cap from 0 to 1000. The default is 0
for uncapped presentation. These options create a version 3 manifest, which can
also contain the optional console inputs. Build the Windows x64 linked runner
from a revision with version 3 presentation support before running the manifest.
The launcher enables Vulkan and passes the settings to the linked runtime.

```powershell
python tools/recomp_launcher.py emit display.json --binary build/Release/recompiled.exe --data-dir 'D:/Local PC Data' --display-size 1600 900 --frame-cap 60
python tools/recomp_launcher.py validate display.json
python tools/recomp_launcher.py run display.json
```

For planning an upscaled presentation, `--internal-size WIDTH HEIGHT` records a
scene render size up to the corresponding display dimensions. A distinct scene
size can be checked with `validate`. Running or preflighting that configuration
requires renderer support for a separate internal target. The `--runtime-config`
preflight checks runtime arguments without opening a Vulkan window.

## Windows x64 Vulkan smoke test

Run from the project root with Visual Studio 2022 Build Tools and a working 64-bit Vulkan driver.

```powershell
cmake -S . -B out/native-x64 -G "Visual Studio 17 2022" -A x64 -DPIRATES_ENABLE_GPU_TEST=ON -DPIRATES_ENABLE_PRESENT_TEST=ON
cmake --build out/native-x64 --config Release
ctest --test-dir out/native-x64 -C Release --output-on-failure
```

The driver supplies the Vulkan loader. The build uses an installed Vulkan-Headers CMake package or the existing pinned Khronos dependency. The test covers loader and device selection, queue submission, a transfer-to-host barrier and readback. [Khronos Vulkan device and queue specification](https://docs.vulkan.org/spec/latest/chapters/devsandqueues.html), [Khronos Vulkan synchronization specification](https://docs.vulkan.org/spec/latest/chapters/synchronization.html).

The Win32 tests require a desktop session and a Vulkan 1.3 GPU with dynamic rendering and synchronization2. Enable `PIRATES_ENABLE_PRESENT_TEST` to register `pirates-vulkan-present` and `pirates-vulkan-resize`. The first presents one diagnostic frame. The second exercises resize, minimize, and restore and checks swapchain recreation, frame coalescing, slot rotation, and the frame-rate cap. Out-of-date images trigger a rebuild. A suboptimal image is submitted and presented before the next rebuild.

```powershell
.\out\native-x64\native\Release\PiratesVulkanSmoke.exe --present --frames 0 --frames-in-flight 3 --fps 60 --histogram
.\out\native-x64\native\Release\PiratesVulkanSmoke.exe --present --frames 12 --frames-in-flight 2 --fps 120 --histogram --exercise-resize
.\out\native-x64\native\Release\PiratesVulkanSmoke.exe --present --width 709 --height 363 --fps 24 --frames 4
```

`--frames 0` runs until the window closes. Choose two or three frames in flight with `--frames-in-flight 2` or `--frames-in-flight 3` (the default). `--fps N` limits host presentations, with `0` leaving presentation paced by the swapchain. The `PiratesVulkanHost` library exposes `Win32Presenter::present()` as a frame handoff. It publishes the newest frame to a mailbox and returns without waiting for the GPU. For the smoke test, pass --width and --height together to select the initial client size in pixels. The finite-frame diagnostic reports the resulting client size and measures the requested frame cap. The current frame payload supplies the diagnostic clear color. A newer frame replaces any pending frame that the render thread has yet to submit. When the window is minimized, the presenter stops acquiring images and continues to accept new frames.

Each frame slot has an image-acquire semaphore and a submission fence. A render-ready semaphore belongs to each swapchain image and is reused after the image is reacquired and the submission waits on the new acquire semaphore. The presenter uses `VK_EXT_swapchain_maintenance1` presentation fences when available. The baseline path waits for queue idle during swapchain recreation and shutdown. [Khronos swapchain synchronization guide](https://docs.vulkan.org/guide/latest/swapchain_semaphore_reuse.html).

#### Cursor confinement lab check

Use a linked presenter that supports `--host-cursor-clip` and a guest program that calls `ClipCursor`. It was made for ticket D25 of [the backlog](../RECOMP_BACKLOG.md) and is not in the present tree. Run the presenter with `--vulkan --host-cursor-clip` and start the watcher with the linked program's process ID. Arrange the lab session so the presenter has foreground focus when the watcher begins sampling.

```powershell
python -B tools/watch_cursor_confinement.py --pid $presenterProcessId --seconds 60 --require-negative --require-dpi-change
python -B tools/watch_cursor_confinement.py --self-test
```

1. Record `foreground_lock` with a proper clip inside the signed client and virtual desktop bounds.
2. Physically Alt-Tab to an application that leaves the cursor unconfined, then back to the presenter. Record `background_release` and `foreground_relock`. A different background clip is logged separately because Windows exposes the rectangle without an owner.
3. For the two optional checks, use a monitor arrangement that provides a negative screen coordinate and a second monitor with different DPI. Move the presenter between the monitors during the watch and record signed bounds and DPI while the clip is active.
4. Keep the watcher log and record the physical action separately. Exit 0 requires all requested evidence. Exit 77 means the required sequence or monitor evidence was incomplete. Exit 1 indicates a query failure, a changed presenter identity, or a foreground return without a relock after an observed release.

The watcher queries the existing presenter window and desktop. Its DPI awareness change applies only to the watcher's thread. The self-test uses synthetic snapshots and runs without a desktop or a GPU.

`--histogram` draws the most recent 120 accepted host presentation intervals in 16 buckets. Each regular bucket spans 4 ms, and the final bucket includes 60 ms and up.

Export the synthetic replay frame on Windows or Linux by passing a decimal or hexadecimal 32-bit state and a PPM output path.

```powershell
.\out\native-x64\native\Release\PiratesVulkanSmoke.exe --capture-replay 0x12345678 replay.ppm
```

The command renders offscreen, writes a 64Ãƒâ€”64 RGB image, and prints the hash of the RGBA readback. It uses a Vulkan 1.3 graphics queue and also accepts software Vulkan implementations.

Configure with `-DPIRATES_ENABLE_VALIDATION_TEST=ON` on a host with the Khronos validation layer installed. The GPU CTest entries enable synchronization validation and fail on warning or error diagnostics. The dedicated validation test submits synthetic messages to verify the reporting path.

## Experimental FSR 3.1.6 upscaling

The optional Windows x64 PiratesVulkanFsr3 library records the AMD FSR 3.1.6
temporal upscaler on a caller-owned Vulkan device and command buffer. It
queries SDK providers, requests 3.1.6 explicitly, and checks the selected
provider after context creation. It accepts linear scene color, forward
depth and unjittered current-to-previous motion in render pixels. Give it
the projection jitter separately. Keep the context across frames, reset it
on camera cuts and wait for outstanding work before destroying it or
changing render sizes.

Use the headers and signed Vulkan loader and upscaler DLLs from
[FidelityFX SDK v2.4.0](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/7539ae8b6568ad29ed78a753404351daf3b5cca7/Kits/FidelityFX).
Keep the DLLs together outside the repo and pass the loader's absolute path.
The configuration below expects the SDK at the example path.

```powershell
$sdk = 'C:/Local SDKs/FidelityFX-SDK-2.4.0/Kits/FidelityFX'
cmake --preset windows-x64 "-DPIRATES_FSR_SDK_ROOT=$sdk" "-DPIRATES_FSR_LOADER_DLL=$sdk/signedbin/amd_fidelityfx_loader_vk.dll" -DPIRATES_ENABLE_GPU_TEST=ON -DPIRATES_ENABLE_VALIDATION_TEST=ON
cmake --build --preset windows-x64 --target PiratesVulkanFsr3Tests
ctest --preset windows-x64 -R '^pirates-vulkan-fsr3$' --output-on-failure
```

The SDK test checks output from three synthetic frames, including a reset
after a color cut. It skips if the device lacks VK_KHR_compute_shader_derivatives
with computeDerivativeGroupLinear or shaderStorageImageWriteWithoutFormat.
Callers pass the features enabled on the logical device to the adapter.
A separate feature-gate test verifies rejection before loading the SDK.
Validation diagnostics on eligible devices fail the dispatch test.

The portable temporal-input test checks the centered Halton jitter sequence
and current-to-previous motion in render pixels using unjittered clip
positions. It covers both Vulkan viewport height signs and invalid history.
The display-overlay GPU test blends two premultiplied linear RGBA8 layers
over an existing display-size scene image and reads back the result. This
composite works independently of the AMD SDK.

These components still need a linked scene frame source, per-draw motion
and depth buffers, and a separate HUD render target. Frame generation remains open.

### Source-built Vulkan shaders

Use the same pinned FidelityFX SDK source directory with DXC and
SPIRV-Tools. The tool verifies the input source closure, annotates only the
two atomic image declarations in a staged copy, compiles 13 compute modules
and validates each for Vulkan 1.3. The output directory contains a manifest
with content hashes, workgroup sizes and descriptor bindings. Keep the
generated artifacts outside Git.

```powershell
$out = 'C:/Local Builds/fsr316'
python -B tools/fsr3_compile.py --sdk-root $sdk --dxc 'C:/Tools/DXC/dxc.exe' --spirv-val 'C:/VulkanSDK/Bin/spirv-val.exe' --output-dir $out
$reactive = (Get-Content "$out/manifest.json" -Raw | ConvertFrom-Json).shaders | Where-Object name -eq 'autogen_reactive'
cmake --preset windows-x64 "-DPIRATES_FSR_REACTIVE_SPIRV=$out/$($reactive.file)" -DPIRATES_ENABLE_GPU_TEST=ON -DPIRATES_ENABLE_VALIDATION_TEST=ON
cmake --build --preset windows-x64 --target PiratesVulkanFsr3SourceTests
ctest --preset windows-x64 -R 'fsr3-source-reactive|fsr3-spirv-tools' --output-on-failure
```

The reactive-mask fixture checks 128 output pixels against the maximum RGB
difference. It exercises formatless R8 writes without the signed SDK DLL,
FP16 or compute derivatives.

### Source-built optical-flow luminance

The pinned FSR 3.1.6 optical-flow preparation pass can also run independently.
It converts synthetic color input to R8_UINT luminance and has no compute
shader derivative requirement. This fixture covers luminance preparation.
The opt-in luminance pyramid fixture checks the next six levels independently.
The scene-change histogram fixture checks 256 bins in each of nine regions
using typed R32_UINT image atomics. The portable divergence profile adds workgroup
barriers to the stock shader's shared-memory reductions in a temporary source
copy. The pinned SDK files remain intact, and the \`--divergence\` flag builds
the unchanged shader. The portable fixture verifies identical histograms,
history-bit updates, and counter resets. Cross-workgroup access to the previous
histogram when the input changes remains unverified. The stock V5 search fixture
checks a known luma translation and zeroed vectors after a scene cut. It requires
32- or 64-lane compute subgroup arithmetic and formatless storage access for
the motion and scene-change images. The stock V5 filter fixture exercises the
next pass with two motion regions and one isolated outlier. Vulkan robust image
access covers the shader's neighbor reads at the image edges. The stock V5 scale
fixture compares coarse predictions against the known luma translation and checks
that the winning vector doubles at the finer level.
The source-built interpolation fixtures exercise individual passes.

```powershell
$luma = "$out/prepare_luma.spv"
python -B tools/fsr3_framegen_luma.py --sdk-root $sdk --dxc 'C:/Tools/DXC/dxc.exe' --spirv-val 'C:/VulkanSDK/Bin/spirv-val.exe' --output $luma
cmake --preset windows-x64 "-DPIRATES_FSR_FRAMEGEN_LUMA_SPIRV=$luma" -DPIRATES_ENABLE_GPU_TEST=ON -DPIRATES_ENABLE_VALIDATION_TEST=ON
cmake --build --preset windows-x64 --target PiratesVulkanFsr3SourceTests
ctest --preset windows-x64 -R 'fsr3-source-framegen-luma' --output-on-failure

$pyramid = "$out/luminance_pyramid.spv"
python -B tools/fsr3_framegen_luma.py --pyramid --sdk-root $sdk --dxc 'C:/Tools/DXC/dxc.exe' --spirv-val 'C:/VulkanSDK/Bin/spirv-val.exe' --output $pyramid
cmake --preset windows-x64 "-DPIRATES_FSR_FRAMEGEN_PYRAMID_SPIRV=$pyramid" -DPIRATES_ENABLE_GPU_TEST=ON -DPIRATES_ENABLE_VALIDATION_TEST=ON
ctest --preset windows-x64 -R 'fsr3-source-framegen-pyramid' --output-on-failure

$histogram = "$out/scd_histogram.spv"
python -B tools/fsr3_framegen_luma.py --histogram --sdk-root $sdk --dxc 'C:/Tools/DXC/dxc.exe' --spirv-val 'C:/VulkanSDK/Bin/spirv-val.exe' --output $histogram
cmake --preset windows-x64 "-DPIRATES_FSR_FRAMEGEN_HISTOGRAM_SPIRV=$histogram" -DPIRATES_ENABLE_GPU_TEST=ON -DPIRATES_ENABLE_VALIDATION_TEST=ON
ctest --preset windows-x64 -R 'fsr3-source-framegen-histogram' --output-on-failure

$divergence = "$out/scd_divergence_portable.spv"
python -B tools/fsr3_framegen_luma.py --portable-divergence --sdk-root $sdk --dxc 'C:/Tools/DXC/dxc.exe' --spirv-val 'C:/VulkanSDK/Bin/spirv-val.exe' --output $divergence
cmake --preset windows-x64 "-DPIRATES_FSR_FRAMEGEN_DIVERGENCE_SPIRV=$divergence" -DPIRATES_ENABLE_GPU_TEST=ON -DPIRATES_ENABLE_VALIDATION_TEST=ON
ctest --preset windows-x64 -R 'fsr3-source-framegen-divergence' --output-on-failure

$flow = "$out/flow_v5.spv"
python -B tools/fsr3_framegen_luma.py --flow-v5 --sdk-root $sdk --dxc 'C:/Tools/DXC/dxc.exe' --spirv-val 'C:/VulkanSDK/Bin/spirv-val.exe' --output $flow
cmake --preset windows-x64 "-DPIRATES_FSR_FRAMEGEN_FLOW_V5_SPIRV=$flow" -DPIRATES_ENABLE_GPU_TEST=ON -DPIRATES_ENABLE_VALIDATION_TEST=ON
ctest --preset windows-x64 -R 'fsr3-source-framegen-flow-v5' --output-on-failure

$filter = "$out/filter_v5.spv"
python -B tools/fsr3_framegen_luma.py --filter-v5 --sdk-root $sdk --dxc 'C:/Tools/DXC/dxc.exe' --spirv-val 'C:/VulkanSDK/Bin/spirv-val.exe' --output $filter
cmake --preset windows-x64 "-DPIRATES_FSR_FRAMEGEN_FILTER_V5_SPIRV=$filter" -DPIRATES_ENABLE_GPU_TEST=ON -DPIRATES_ENABLE_VALIDATION_TEST=ON
ctest --preset windows-x64 -R 'fsr3-source-framegen-filter-v5' --output-on-failure

$scale = "$out/scale_v5.spv"
python -B tools/fsr3_framegen_luma.py --scale-v5 --sdk-root $sdk --dxc 'C:/Tools/DXC/dxc.exe' --spirv-val 'C:/VulkanSDK/Bin/spirv-val.exe' --output $scale
cmake --preset windows-x64 "-DPIRATES_FSR_FRAMEGEN_SCALE_V5_SPIRV=$scale" -DPIRATES_ENABLE_GPU_TEST=ON -DPIRATES_ENABLE_VALIDATION_TEST=ON
ctest --preset windows-x64 -R 'fsr3-source-framegen-scale-v5' --output-on-failure
```

### Source-built frame interpolation readback

The main interpolation fixture writes packed RGB and a separate R8 mask.
The output color pyramid uses these inputs to write weighted RGBA16F mip
levels. The final inpainting fixture fills holes from the pyramid and checks
HUD composition with separate present and HUD-less images. Its Vulkan device
needs formatless storage reads and writes for the RGB and mask formats.

```powershell
$main = "$out/frameinterpolation_interpolate.spv"
$outputPyramid = "$out/frameinterpolation_output_pyramid.spv"
$final = "$out/frameinterpolation_final.spv"
python -B tools/fsr3_framegen_luma.py --interpolation-main --sdk-root $sdk --dxc 'C:/Tools/DXC/dxc.exe' --spirv-val 'C:/VulkanSDK/Bin/spirv-val.exe' --output $main
python -B tools/fsr3_framegen_luma.py --interpolation-output-pyramid --sdk-root $sdk --dxc 'C:/Tools/DXC/dxc.exe' --spirv-val 'C:/VulkanSDK/Bin/spirv-val.exe' --output $outputPyramid
python -B tools/fsr3_framegen_luma.py --interpolation-final --sdk-root $sdk --dxc 'C:/Tools/DXC/dxc.exe' --spirv-val 'C:/VulkanSDK/Bin/spirv-val.exe' --output $final
cmake --preset windows-x64 "-DPIRATES_FSR_FRAMEGEN_INTERPOLATION_MAIN_SPIRV=$main" "-DPIRATES_FSR_FRAMEGEN_INTERPOLATION_OUTPUT_PYRAMID_SPIRV=$outputPyramid" "-DPIRATES_FSR_FRAMEGEN_INTERPOLATION_FINAL_SPIRV=$final" -DPIRATES_ENABLE_GPU_TEST=ON -DPIRATES_ENABLE_VALIDATION_TEST=ON
cmake --build --preset windows-x64 --target PiratesVulkanFsr3SourceTests
ctest --preset windows-x64 -R 'fsr3-source-framegen-interpolation-(main|output-pyramid|final|chain)$' --output-on-failure --no-tests=error
```

When all three shaders are configured, the chain test submits all three passes
with shared images and explicit Vulkan synchronization. It reads back the
provisional and final 64 by 64 frames and the pyramid's top mip. Linked frame
generation still needs game scene inputs, pass scheduling and presentation of
the generated frame.

The optional portable chain limits the pinned output shader to six levels.
A project-authored weighted reducer builds any coarser levels as separate
dispatches with Vulkan barriers. The fixture covers 128 by 128 and 256 by 256
inputs, including holes across tile boundaries and distinct colors in four tiles.
A separate 145 by 131 readback fixture requires Vulkan robust image access and
checks odd edges and partial tiles.

```powershell
$coarse = "$out/fsr3_weighted_coarse.spv"
python -B tools/fsr3_framegen_luma.py --interpolation-coarse --dxc 'C:/Tools/DXC/dxc.exe' --spirv-val 'C:/VulkanSDK/Bin/spirv-val.exe' --output $coarse
cmake --preset windows-x64 "-DPIRATES_FSR_FRAMEGEN_INTERPOLATION_COARSE_SPIRV=$coarse"
cmake --build --preset windows-x64 --target PiratesVulkanFsr3SourceTests
ctest --preset windows-x64 -R 'fsr3-source-framegen-interpolation-(portable|odd)-chain$' --output-on-failure --no-tests=error
```

The portable final shader profile preserves the stock descriptor interface.
It clamps the logical mip extent on each axis and keeps the provisional
color and mask when inpainting finds zero weight. Its separate 143 by 97
fixture checks recovery from the coarsest mip and the all-zero fallback.

```powershell
$portableFinal = "$out/frameinterpolation_final_portable.spv"
python -B tools/fsr3_framegen_luma.py --interpolation-final-portable --sdk-root $sdk --dxc 'C:/Tools/DXC/dxc.exe' --spirv-val 'C:/VulkanSDK/Bin/spirv-val.exe' --output $portableFinal
cmake --preset windows-x64 "-DPIRATES_FSR_FRAMEGEN_INTERPOLATION_FINAL_PORTABLE_SPIRV=$portableFinal"
cmake --build --preset windows-x64 --target PiratesVulkanFsr3SourceTests
ctest --preset windows-x64 -R 'fsr3-source-framegen-interpolation-final-portable(-aspect)?$' --output-on-failure --no-tests=error
```

### Source-built Vulkan upscaler

The optional Windows x64 source host builds AMD's Vulkan backend against
the pinned SDK and the shader table generated from the bundle above. Use
the byte-exact AMD source checkout and the amalgamated miniz 3.1.1 package.
CMake verifies the required source hashes before building. It stages the
AMD files locally, where it omits the private DLL-provider include unused
by the direct host.

```powershell
$miniz = 'C:/Local SDKs/miniz-3.1.1'
cmake --preset windows-x64 "-DPIRATES_FSR_SOURCE_SDK_ROOT=$sdk" "-DPIRATES_FSR_SOURCE_SHADER_MANIFEST=$out/manifest.json" "-DPIRATES_FSR_SOURCE_MINIZ_ROOT=$miniz" -DPIRATES_ENABLE_GPU_TEST=ON -DPIRATES_ENABLE_VALIDATION_TEST=ON
cmake --build --preset windows-x64 --target PiratesVulkanFsr3SourceUpscaleTests
ctest --preset windows-x64 -R 'fsr3-source-upscale|fsr3-embed' --output-on-failure
```

The direct adapter owns a stable per-device backend context, scratch memory,
and the three shared Vulkan images AMD requests for depth and motion.
It needs formatless storage reads and writes enabled on the device. The GPU
fixture uses a moving two-color scene, nonzero motion input and a color-cut
reset to verify 128 by 128 to 256 by 256 upscaling. It then composites a
premultiplied overlay at native resolution and checks all pixels against
the pre-composite scene, including one-pixel detail. This fixture uses the
source host without AMD's signed provider. The linked game still needs
scene color, depth, motion and a separate overlay input.

### Persistent Vulkan surface ownership

VulkanSurfaceStore owns single-sample Vulkan images and views. Releasing a
surface ID immediately prevents further lookups. Prepared work and acquired
leases keep the images alive through command submission and completion.

The opt-in Windows D3D9 surface adapter connects the existing guest COM
bridge to this store. It handles A8R8G8B8, D16 and D24S8 surfaces and delegates
StretchRect scheduling to the caller. The scheduler owns image layout
transitions and retains work through GPU completion. The synthetic COM
fixture exercises allocation, deferred recording after guest Release, and
readback. The standard linked runner does not instantiate this adapter yet.

### PCM output backends

Win32 media owns the native audio backend through the portable PcmOutput
contract. Backends provide interleaved PCM packets, report the queued frame
count and identify replacement streams with a new generation. Rendering
commits only after packet submission succeeds. Windows uses the WASAPI
implementation. CoreAudio remains a separate implementation and validation task.

## Guest process heap

The portable heap manages allocations within one writable guest mapping.
It tracks ownership and block extents on the host and quarantines blocks
after a guard-byte failure. The diagnostic PE32 runner reserves a dedicated
4 MiB mapping. The native thunk table can attach a caller-owned arena before
binding the heap imports. The mapping must outlive the table.

HeapCreate and HeapDestroy manage bounded regions within that arena.
Each private heap maintains separate allocation metadata. GlobalAlloc and
LocalAlloc support fixed allocations and zero initialization. Their matching
free functions check ownership. Movable allocations and heap-generated
exceptions remain unsupported.

## Windows x64 PE32 loader

The `PiratesPe32` library maps an x86 PE32 image into the current process. `Pe32Image::load` accepts the file bytes and a span of `Pe32ImportThunk` entries. Each entry identifies a module and an import name or ordinal, and supplies a 32-bit guest thunk address for the IAT. The returned image owns the mapping and exposes its base, size and entry RVA for use by the runtime. Mapping does not invoke the guest entry point.

The loader tries the preferred base first and applies PE32 relocations when it must map elsewhere. It sets executable sections to execute/read, writable data to read/write and read-only sections to read-only. It rejects writable executable sections, sub-page section alignment and delay imports. [Microsoft PE format](https://learn.microsoft.com/en-us/windows/win32/debug/pe-format).

Run the loader tests from the project root using synthetic images. The tests cover section placement, page protections, relocation math and import binding.

```powershell
cmake -S . -B out/native-x64 -G "Visual Studio 17 2022" -A x64 -DBUILD_TESTING=ON
cmake --build out/native-x64 --config Release --target PiratesPe32Tests
ctest --test-dir out/native-x64 -C Release -R '^pirates-pe32-loader$' --output-on-failure --no-tests=error
```

## Windows x64 Win32 thunks

Pass `Win32Thunks::imports()` to `Pe32Image::load` to bind the pilot imports. The runtime treats these IAT values as guest dispatch addresses. For an intercepted x86 call, supply an `X86ThreadState` with EIP at the thunk and ESP at the return address, and expose the stack and buffers through `X86Memory`. The thunk writes EAX and the guest last-error state, restores the return EIP and advances ESP by the stdcall frame size. Each memory access must fit in a registered region with the required permissions. Backing storage must stay valid during a call. Invoke each guest thread on its corresponding host thread for synchronization and window ownership.

File calls use synchronous I/O. Relative paths and rooted DOS paths resolve case-insensitively beneath the configured directory. For example, `D:\Data\Save.bin` maps to `Data\Save.bin` under that directory. Reparse points, parent traversal, UNC paths, alternate data streams and device names are rejected. The x86 security-attributes parser accepts default descriptors and non-inheritable handles. [Microsoft CreateFile documentation](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-createfilew).

Events and file handles use guest tokens. Event names are scoped to the runtime instance. Critical sections use 24 bytes of opaque guest storage with host-side ownership and recursion. The window stubs allocate virtual window handles and maintain posted messages for their owning thread. Dispatch forwards a decoded 28-byte x86 `MSG` to the configured callback and returns its 32-bit result. These stubs support posted messages and have no host window or native window procedure. [Microsoft PeekMessage documentation](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-peekmessagea).

Build and run the ABI tests from the Windows x64 build directory configuration above.

```powershell
cmake --build out/native-x64 --config Release --target PiratesWin32ThunkTests
ctest --test-dir out/native-x64 -C Release -R '^pirates-win32-thunks$' --output-on-failure --no-tests=error
```

## DirectSound, WinMM and DirectInput

Create a `Win32Media` instance and pass it to `Win32Thunks`. Register its dedicated guest arena as writable in `X86Memory` and keep it available for the lifetime of the multimedia objects. `Win32Thunks::imports()` includes the multimedia entry points. The x86 COM objects, vtables and lock addresses stay in guest memory.

- DirectSound implements PCM buffer creation, wrapped lock/unlock, play and stop, and byte play/write positions. The default WASAPI shared-mode endpoint consumes the same mixer used by the headless tests. The backend accepts mono and stereo 8-bit or 16-bit PCM and mixes to 48 kHz stereo. It interpolates between source frames at fractional positions, including the loop boundary. The play cursor follows retired endpoint frames, and the write cursor follows submitted frames. [DirectSound lock semantics](https://learn.microsoft.com/en-us/previous-versions/windows/desktop/mt708932%28v%3Dvs.85%29) and [WASAPI padding](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudioclient-getcurrentpadding).
- WinMM provides the timer calls and callback-free PCM `waveOut` with 32-byte x86 waveform headers. Pause holds queued audio after frames already submitted to the endpoint drain. Restart resumes at the saved position. The worker retires rendered frames without touching guest memory. Waveform calls, message polling and `Win32Media::service(memory)` publish completed header flags. Use `service` at a guest synchronization point if guest code polls header memory directly. Callback modes, waveform loops and capture are outside this pilot surface. [WinMM waveform headers](https://learn.microsoft.com/en-us/windows/win32/api/mmeapi/ns-mmeapi-wavehdr), [WinMM pause and restart](https://learn.microsoft.com/windows/win32/multimedia/stopping-pausing-and-restarting-playback).
- DirectInput8A polls the 256-byte keyboard state and the 16- and 20-byte relative mouse states. The shim consumes decoded window messages at dispatch. Focus loss clears held keys and buttons, and each acquired mouse consumes its own deltas. Configured device buffers also provide FIFO keyboard and relative mouse events through `GetDeviceData`. Buffered reads support peeking, flushing, overflow reporting, and both x86 record sizes. A known virtual gamepad supports standard 80- and 272-byte x86 joystick polling and validated custom absolute-axis, button, and POV layouts for immediate and buffered reads. Interactive runs keep the current XInput controller until it disappears, then select the lowest available slot. The virtual gamepad keeps its identity, reports input loss, and clears buffered events before sampling a replacement. Headless fixtures can inject snapshots. [DirectInput device state](https://learn.microsoft.com/en-us/previous-versions/windows/desktop/ee417897%28v%3Dvs.85%29).

The headless PCM suite checks 1,024 combinations of sample format, channel count, source rate, buffer length, loop mode, and gain or pan. It also verifies rate changes while frames are queued. The optional silent smoke test uses the default Windows audio endpoint.

```powershell
cmake --build out/native-x64 --config Release --target PiratesPcmTests PiratesWin32MediaTests
ctest --test-dir out/native-x64 -C Release -R '^pirates-(pcm-resampling|win32-media)$' --output-on-failure --no-tests=error
.\out\native-x64\native\Release\PiratesWin32MediaTests.exe --wasapi
```

### WASAPI endpoint recovery lab

Build the optional Windows x64 lab target and run its deterministic cursor control and live over-capacity probe.

```powershell
cmake --preset windows-x64 -DPIRATES_ENABLE_WASAPI_HARDWARE_TEST=ON
cmake --build out/native-x64 --config Release --target PiratesWasapiHardwareProbe
ctest --test-dir out/native-x64 -C Release -R '^pirates-wasapi-(hardware|handoff-control)$' --output-on-failure
.\out\native-x64\native\Release\PiratesWasapiHardwareProbe.exe --watch-handoff=30 | Tee-Object wasapi-handoff.log
```

The passive watch accepts 1 to 120 seconds and submits silent PCM through the production WASAPI worker. It uses read-only queries for the default console render endpoint.

1. Record the endpoint count and initial generation from `hardware_inventory` and `opened_generation`.
2. Capture the log during a separately arranged default switch or disconnect and reconnect. Look for `external_default_observed` or `external_default_unavailable`.
3. Verify `confirmed_after_external_transition` reports retirement in a newer generation on the observed endpoint. The watcher compares the production worker's selected endpoint with the default observed by the lab probe and omits both endpoint IDs from the log. The cumulative confirmed cursor must advance monotonically and `worker_joined` marks completed teardown.
4. Record exit status 77 as a skipped hardware transition when the default endpoint is unavailable or stays unchanged during the watch. Record the lab action separately to document a physical disconnect.

## Guest execution traces

`GuestHarness` writes one JSON object per line to a supplied stream. Faults record the guest EIP, EAX and ESP, the module and symbol when known, and the access details for memory faults. Windows exceptions include a separate host instruction address and exception code. Set `GuestTraceOptions::trace_import_calls` to include successful thunk calls and their return values.

For a diagnostic run, load the image with `Pe32Image::load(file, Win32Thunks::imports(), Pe32MissingImports::trap)` and pass `image.unimplemented_imports()` in `GuestTraceOptions`. Keep the image and any supplied symbol tables alive for the run. Unresolved IAT slots receive trap addresses with their module, name or ordinal retained for the trace. The default loader policy continues to reject unresolved imports at load time.

Supply a translated guest step callback to `GuestHarness::run`. The callback keeps `X86ThreadState` current, reports import calls at the thunk EIP and returns `unsupported_instruction` with the decoded instruction or opcode when it cannot execute it. The harness dispatches imports through `Win32Thunks`. It returns `GuestRunResult::fault` (exit status 1) on unrecoverable faults, so the executable can unwind its owners normally. Recoverable bad API arguments and unsupported COM methods retain their ordinary Win32 or HRESULT return values and emit warning events.

The vectored exception handler captures a fixed-size record only during the guest step on the current thread. The structured exception boundary stops the run on an escaping access violation, illegal or privileged instruction, or supported arithmetic fault. The handler leaves exceptions handled by the executing code alone. Keep native guest steps free of host locks and resources that require C++ unwinding across a hardware fault. Logging happens after leaving the exception boundary. The linked recompilation runner uses the same native fault guard around lifted block dispatch. Its coverage report records the native exception and host access details alongside guest registers, the resolved guest function, and recent calls. [Microsoft vectored exception handlers](https://learn.microsoft.com/en-us/windows/win32/api/errhandlingapi/nf-errhandlingapi-addvectoredexceptionhandler) and [structured exception handling](https://learn.microsoft.com/en-us/cpp/cpp/try-except-statement?view=msvc-170).

```powershell
cmake --build out/native-x64 --config Release --target PiratesGuestTraceTests
ctest --test-dir out/native-x64 -C Release -R '^pirates-guest-trace$' --output-on-failure --no-tests=error
.\out\native-x64\native\Release\PiratesGuestTraceTests.exe illegal
```

## Headless PE32 import diagnostic

The optional Windows x64 target runs a local x86 PE32 executable under Unicorn and sends its import diagnostics to standard error as JSON lines. Windows CI enables the target and exercises it with a synthetic PE32 fixture. [Unicorn Engine](https://github.com/unicorn-engine/unicorn).

```powershell
cmake -S . -B out/native-x64 -G "Visual Studio 17 2022" -A x64 -DPIRATES_BUILD_PE32_DIAGNOSTIC=ON
cmake --build out/native-x64 --config Release --target PiratesPe32Diagnostic
.\out\native-x64\native\Release\PiratesPe32Diagnostic.exe --report .\pe32-stubs.hpp --stub-abi .\stub-abi.json .\target.exe
ctest --test-dir out/native-x64 -C Release -R '^pirates-pe32-diagnostic$' --output-on-failure --no-tests=error
```

The first call to each unresolved import produces a trace record with its name or ordinal and a call count of 1. The C++23 report lists the accumulated counts in descending order. The default output is `pe32-stubs.hpp` in the current directory. It is a prioritization table for implementing thunks.

In a counting run, an ABI entry supplies the number of bytes the callee pops after removing the return address and the value to return in EAX. Export names decorated as `_Name@N` supply their own stdcall stack size. Imports without a known stack size stop the run and produce a partial report.

```json
{
  "example.dll": {
    "FetchValue": {"stack_bytes": 4, "eax": 0},
    "QueryStatus": {"stack_bytes": 0}
  }
}
```

Set `stack_bytes` to zero for cdecl or a zero-argument call. EAX defaults to zero. Pass `--strict-stubs` to stop at the first unresolved import even when its ABI is known. The trace includes the guest general-purpose, segment and SIMD registers and the active guest stack. Strict runs also write a partial report and return a nonzero exit status.

Pass `--vulkan-d3d9` to enable the headless Vulkan Direct3D9 bridge in the
diagnostic. It resolves the guest `d3d9.dll` and `Direct3DCreate9` lookup and
reports unsupported COM calls with their interface and vtable slot.
The GPU CTest `pirates-pe32-diagnostic-vulkan-d3d9` checks the loader and
factory on a Vulkan 1.3 adapter. The diagnostic factory supports explicit
surfaces and blits. Game drawing and presentation require further work.

The diagnostic CRT supplies the absolute target path as argv[0] and exposes
an empty guest environment by default. Repeat `--guest-arg TEXT` and
`--guest-env NAME=VALUE` to supply explicit guest startup inputs. These are
stored in guest memory and do not modify or inherit the host environment.
This startup path supports the observed non-wildcard ANSI CRT mode.
The diagnostic `GetCommandLineA` returns the same target and arguments as
a stable, quoted guest string.

Use `--data-dir DIR` to select the guest file root and `--max-instructions N` to set the execution budget. Diagnostic file calls open existing files read-only. The runtime uses an in-memory registry, headless audio, polling waits and a manual clock. It supplies a small guest TEB and maps through the PE32 loader. Binaries that need unsupported Windows loader services or thunks can stop before reaching their later imports.

## Virtual registry and guest clock

The four Advapi32 thunks operate on a registry owned by the runtime. The five standard predefined hives are available as separate virtual roots. Key and value names are case-insensitive, handles enforce query and set access, and the ANSI thunks preserve the exact value type and bytes. Unnamed values use the empty string. [Microsoft RegQueryValueExA documentation](https://learn.microsoft.com/en-us/windows/win32/api/winreg/nf-winreg-regqueryvalueexa).

The default registry is in memory. Set `Win32ThunkOptions::registry_file` to load and persist a JSON file. A relative path starts at the configured data directory. The following seed defines an existing subkey and a `REG_DWORD` value of 60.

```json
{
  "version": 1,
  "keys": {
    "HKEY_CURRENT_USER\\Software\\Pilot": {
      "RefreshRate": {"type": 4, "data": [60, 0, 0, 0]}
    }
  }
}
```

`RegOpenKeyExA` opens existing virtual keys. Seed subkeys in the file before starting the runtime. `RegEnumKeyExA` enumerates immediate subkeys in case-insensitive ordinal order and returns an empty class and a zero last-write time. A successful write replaces the file atomically. Use a single runtime writer per file.

`QueryPerformanceCounter`, `QueryPerformanceFrequency`, `timeGetTime`, and `Sleep` share a monotonic clock. The performance counter uses nanosecond ticks with a 1 GHz frequency, and `timeGetTime` returns elapsed milliseconds modulo 2Ã‚Â³Ã‚Â². WinMM timer-period requests are tracked within the runtime. [Microsoft performance counter documentation](https://learn.microsoft.com/en-us/windows/win32/api/profileapi/nf-profileapi-queryperformancecounter) and [Microsoft timeGetTime documentation](https://learn.microsoft.com/en-us/windows/win32/api/timeapi/nf-timeapi-timegettime).

Pass a shared `ManualWin32Clock` in `Win32ThunkOptions::clock` for deterministic execution. Finite guest sleeps advance the mock clock immediately. The real clock supports indefinite sleeps, and the mock reports an infinite sleep as an error. The Win32 thunk test covers registry persistence, buffer sizing, access rights, clock rollover, and finite sleep in both modes.

## Static PE32 control-flow analysis

The x64 analysis tool reads a local PE32 file and writes a JSON control-flow graph to standard output. It follows direct control transfers from the entry point and exports, discovers direct callees, and reports call sites through known IAT slots. For a speculative frame prologue, a bounded search looks for a reachable frame teardown followed by a near return or a direct jump to a known function. The scanner respects already decoded instruction boundaries and identified jump-table data. The output includes function origins, basic blocks and branch successors, recognized jump tables, and imported call sites. Unrecognized indirect branches stay unresolved. The analysis uses the x86 decoder in [Capstone](https://www.capstone-engine.org/).

The analyzer recognizes unsigned `JA` and `JAE` guards before indexed DWORD pointer tables and before a relative table dispatch that loads a DWORD, adds an immediate base, and jumps through the resulting register. It reports targets in table order, then lists distinct CFG successors. Alternate entries into a recognized guard sequence or targets outside executable code invalidate automated recovery.

`unclaimed_text_ranges` lists half-open RVA ranges in file-backed executable `.text` beyond the union of discovered function blocks. These ranges can contain padding, inline data, and code missed by static discovery.

In sharded builds, a direct jump from a uniquely owned block to another known function can dispatch directly to that function's generated entry helper. The runtime still observes the boundary for step limits, coverage, and executable-write invalidation. The shortcut preserves the guest stack and applies only to selected entries backed by generated code.

```powershell
cmake -S . -B out/native-x64 -G "Visual Studio 17 2022" -A x64 -DPIRATES_BUILD_PE32_ANALYZER=ON
cmake --build out/native-x64 --config Release --target PiratesPe32Analyze
.\out\native-x64\native\Release\PiratesPe32Analyze.exe .\out\parity-Win32\Release\pilot-reference.exe
ctest --test-dir out/native-x64 -C Release -R '^pirates-pe32-cfg$' --output-on-failure --no-tests=error
```

Use the Win32 parity build below to produce `pilot-reference.exe`. The CFG test runs a purpose-built PE32 fixture. To also verify the compiled pilot locally, pass both paths to the test script as Windows CI does.

```powershell
python tests/pe32_cfg_test.py out/native-x64/native/Release/PiratesPe32Analyze.exe out/parity-Win32/Release/pilot-reference.exe
```

## Windows synthetic parity fixture

```powershell
cmake -S tests/parity -B out/parity-win32 -G "Visual Studio 17 2022" -A Win32
cmake -S tests/parity -B out/parity-x64 -G "Visual Studio 17 2022" -A x64
cmake --build out/parity-win32 --config Release
cmake --build out/parity-x64 --config Release
python tests/parity/compare.py out/parity-win32/Release/pilot-reference.exe out/parity-x64/Release/pilot-translated.exe
```

## C++23 x86-32 lifter

Build `PiratesPe32Lift` alongside the analyzer with `PIRATES_BUILD_PE32_ANALYZER=ON`. The lifter can discover the CFG itself or consume a saved CFG from `PiratesPe32Analyze`. Select one function by export name or RVA to lift its reachable blocks and direct callees. The following commands write a header for the synthetic pilot export.

```powershell
$tools = '.\out\native-x64\native\Release'
$pilot = '.\out\parity-win32\Release\pilot-lifter-reference.exe'
& "$tools\PiratesPe32Analyze.exe" $pilot | Set-Content -Encoding UTF8 pilot.cfg.json
& "$tools\PiratesPe32Lift.exe" $pilot --cfg pilot.cfg.json --export lifter_reference_step | Set-Content -Encoding UTF8 lifted_pilot.hpp
```

The header exposes `pirates::lifted::entry_va` and `step(GuestContext&)`. Link `PiratesX86LiftRuntime` and provide the flat guest memory window and its guest base. Each emitted C++ function updates the explicit guest EIP, registers, and flags. A return from `step` indicates whether the current EIP was handled. The supported forms cover integer arithmetic and logic, shifts and rotates, two- and three-operand signed multiply, GPR and memory moves, LEA, stack operations, near calls and returns, near branches, CMOVcc, SETcc, and the x87 operations exercised below. The context also holds SSE registers for future instruction support. Unsupported instructions fail generation with their RVA. [Intel IA-32 instruction reference](https://www.intel.com/content/www/us/en/developer/articles/technical/intel-sdm.html).

The Win32 `pilot-lifter-reference` runs the existing 100,064 input pairs through a synthetic native x86 function. The parity script analyzes that PE32 file, emits and compiles the C++23 lift, and compares all eight GPRs, normalized ESP and the captured EFLAGS word for every case. The fixture ends with a compare that defines all six arithmetic flags.

```powershell
python -B tests/x86_lift_parity.py --analyzer "$tools\PiratesPe32Analyze.exe" --lifter "$tools\PiratesPe32Lift.exe" --reference $pilot --build-dir out/parity-x64
```

## Native x86 edge-case differential tests

The differential runner generates a synthetic PE32 fixture and builds a Win32 hardware oracle and the x64 executable containing its C++23 lift. It compares normalized GPRs and ESP, defined EFLAGS and x87 status bits, the x87 control and full tag words, occupied 80-bit stack values, and scratch memory. The cases cover x87 stack wrap and masked faults, FCOMP and FNSTSW, FLDCW and FRNDINT across all rounding modes, every CMOVcc and SETcc condition, and shift and rotate count boundaries. The x87 model covers these forms and reports unmasked exceptions as guest faults.

```powershell
python -B tests/x86_edge_diff.py --lifter "$tools\PiratesPe32Lift.exe" --build-dir out/x86-edge-diff
```

Failures emit one JSON line per case with only the fields that differ. Use `--case 'x87/round/*'` or an exact case name to reproduce a smaller run. `--max-failures` limits printed diffs while retaining the full mismatch count.

## Standalone x86 recompilation

`x86recomp` discovers the PE32 control-flow graph, emits the selected entry and its reachable code as sharded C++23 sources, and invokes CMake to link a Windows x64 executable against the project runtime. Configure the x64 project with `-DPIRATES_BUILD_PE32_ANALYZER=ON`. Run with CMake on `PATH` and Visual Studio 2022 x64 Build Tools installed. Keep the generated `x86recomp-sdk` folder next to the CLI. The linked executable requires the standard MSVC redistributable and runs headless by default. `--vulkan` requires a compatible Vulkan 1.3 driver. It presents an initial frame and keeps the host window open to forward messages to the first top-level guest window.

```powershell
cmake --build out/native-x64 --config Release --target x86recomp
$tool = '.\out\native-x64\native\Release\x86recomp.exe'
$pilot = '.\out\parity-win32\Release\pilot-lifter-reference.exe'
& $tool $pilot --entry lifter_reference_step --build-dir out/recompiled-pilot --shard-size 32
& '.\out\recompiled-pilot\recompiled.exe' --arg 0 --arg 0
```

The build directory contains the generated CMake project and sources in `generated`, CMake's build files in `build`, and `recompiled.exe` at its root. `--shard-size N` sets the requested maximum helper blocks per implementation source. The generator cuts long blocks into helpers of up to 256 guest instructions and caps each C++ implementation source at 128 helpers and 2,048 guest instructions. Dispatch and initialized section data use separate bounded sources. Generated implementations disable unity builds and precompiled headers. Compiler warning scopes open after runtime and standard-library includes and close before the end of each generated source. `--emit-only` skips the native configure and build. The two `--arg` options pass 32-bit arguments to the pilot, which returns `EAX=0x1BBCDCCF` for the inputs above.

The automatic build uses MSVC. To select an installed clang-cl toolset, generate into a fresh build directory with `--emit-only`, configure its `generated` directory with `-G 'Visual Studio 17 2022' -A x64 -T ClangCL`, and build with the SDK's configuration. `CMAKE_BUILD_PARALLEL_LEVEL` controls build concurrency. Import module and symbol names longer than 4,096 bytes are rejected before source generation.

Choose an entry by export name, manifest symbol, or RVA with `--entry`. The image entry is the default. `--manifest FILE` accepts `.json` and `.toml`, and `--map` remains an alias. Symbol names may contain characters such as hyphens. They appear alongside their RVAs and guest virtual addresses in `generated/symbols.json`. Generated C++ identifiers use guest RVAs. Manifest keys, normalized RVAs within each table, and symbol names must be unique. An explicit `--entry` takes precedence over the manifest entry. `stack_bytes` describes the argument bytes the guest callee removes, and `eax` supplies the 32-bit result of a constant override. The example RVAs are specific to the input binary you select.

```json
{
  "entry": "pilot",
  "symbols": {"0x1220": "pilot"},
  "abi": {"0x1220": {"convention": "__cdecl", "argument_words": 2}},
  "overrides": {"0x1234": {"stack_bytes": 0, "eax": 42}},
  "replacements": {"0x1240": {"stack_bytes": 4, "body": "overrides/read_value.inc"}},
  "patches": [{"rva": "0x1250", "nop": 3}, {"rva": "0x1260", "bytes": "31 C0"}],
  "jump_tables": {"0x1280": {"targets": ["0x12a0", "0x12d0"]}}
}
```

The TOML form uses tables and arrays of tables.

```toml
entry = "pilot"

[symbols]
"0x1220" = "pilot"

[replacements."0x1240"]
stack_bytes = 4
body = "overrides/read_value.inc"

[[patches]]
rva = 0x1250
nop = 3

[[patches]]
rva = 0x1260
bytes = "31 C0"

[jump_tables."0x1280"]
targets = [0x12a0, 0x12d0]
```

A replacement body is a trusted C++23 statement fragment. Paths are relative to the manifest directory unless absolute. The fragment receives `GuestContext& ctx` and can update guest registers or memory. For example, `ctx.gpr[0] = 42u;` sets EAX. The wrapper checks that ESP is balanced, then performs the guest return and configured argument cleanup. If the function has an ABI annotation, its cleanup must agree with `stack_bytes`.

Patches modify a private copy of the PE before analysis and lifting. Hex byte strings accept whitespace. A NOP patch fills an executable range with `90` bytes. Patches must remain inside a single file-backed section, and overlapping patches fail validation. Jump-table keys identify the RVA of an indexed DWORD `JMP`. The decoded index selects a zero-based entry from `targets`, and an out-of-range index faults.

The generated CMake project tracks the PE and manifest as configure dependencies. Regeneration preserves timestamps on unchanged sources. Each shard tracks the runtime headers and replacement body it uses, including when Visual Studio's include tracker skips those files. Rebuild an existing output with `cmake --build out/recompiled-pilot/build --config Release`. A generated project using the in-tree SDK refreshes affected SDK headers and libraries if a runtime header changes. To build a detached source snapshot, configure with `-DX86RECOMP_REGENERATE=OFF` and provide the staged SDK and any replacement bodies referenced by the snapshot.

`argument_words` counts fixed 32-bit arguments in declaration order, including arguments passed in registers and the `this` pointer. A recompiled entry with ABI metadata takes that number of `--arg` values. The runtime places entry arguments according to the declaration. Calls within lifted code use the argument setup from the original x86 instructions, and ABI metadata checks known call frames and callee cleanup. Functions without metadata follow the decoded x86 instruction semantics.

| Convention | Register arguments | Stack argument cleanup |
| --- | --- | --- |
| `__cdecl` | None | Caller |
| `__stdcall` | None | Callee |
| `__fastcall` | First two DWORD arguments in ECX and EDX | Callee |
| `__thiscall` | `this` in ECX | Callee |

`read_stack` and `write_stack` support unaligned guest addresses. `probe_stack` checks growth within the mapped reservation, and `allocate_stack` updates ESP after probing. The linked host backs the bottom guard with a no-access Windows page. A read or write that crosses it reports a guest memory fault before changing any bytes.

The linked x86 runtime handles the named `ntdll.dll` imports `_chkstk`, `_alloca_probe`, `_alloca_probe_8`, and `_alloca_probe_16`. It probes downward, applies the helper's alignment, and resumes the caller with the relocated return address and adjusted ESP. This path matches named imports. The stack reservation has a fixed lower boundary. [Microsoft's x86 stack-probe calling-convention notes](https://devblogs.microsoft.com/oldnewthing/20260312-00/?p=112136)

The modeled SEH chain at `FS:[0]` tracks guest registration records across lifted calls and Win32 thunks. `FS:[4]` and `FS:[8]` expose the configured stack top and bottom.

The linked runtime supports first-pass software dispatch for guest `RaiseException` calls through Kernel32 or KernelBase. List indirectly reached handler RVAs in the manifest's `seh_handlers` array. It follows the guest registration chain from newest to oldest and passes the x86 exception and context records to lifted cdecl handlers. A handler can continue the search or resume a continuable exception with updated integer registers, ESP, EIP, and guest flags. The initial continuation for `RaiseException` is the instruction after the import call. A lifted `UD2` uses the same chain and reports `EXCEPTION_ILLEGAL_INSTRUCTION` at the faulting instruction with its original ESP. A handler can retry that instruction or redirect to a lifted dispatch entry. Unhandled and noncontinuable faults have separate bring-up stop reasons. General guest fault dispatch, nested exceptions, and unwind processing remain open. [Win32 RaiseException](https://learn.microsoft.com/en-us/windows/win32/api/errhandlingapi/nf-errhandlingapi-raiseexception) and [x86 CONTEXT layout](https://learn.microsoft.com/en-us/windows/win32/api/winnt/ns-winnt-context-r2)

Supported instructions follow the integer subset above. Direct reads of original x86 code bytes, unresolved indirect branches and unimplemented imports limit which PE32 entry points can run. The integration test covers AMD64 linking, entry overrides, call conventions, SEH frame restoration across Win32 imports, and a synthetic PE32 with a long basic block, hundreds of branch targets, and 256 KiB of initialized section data.

```powershell
python -B tests/x86recomp_test.py $tool $pilot
```

### Coverage and trap limits

Run the linked `recompiled.exe` with `--coverage-dump FILE` to write a JSON report on return or a guest fault. Add `--trap-limit N` to allow up to `N` Win32, COM, or D3D thunk calls. If the guest reaches another call, the runner records it as `next_thunk` and stops before dispatch with a nonzero exit status. A limit of zero stops at the first thunk. Passing either flag without a dump path writes `coverage.json` in the current directory.

```powershell
& '.\out\recompiled-pilot\recompiled.exe' --coverage-dump bring-up.json --trap-limit 50 --arg 0 --arg 0
```

`function_hits` counts entries at lifted guest functions, with names when `generated/symbols.json` is available alongside the linked output. `recomp_lookup_misses` records missing guest dispatch addresses. The `thunk_calls` array gives the ordered call prefix, with the caller when known. D3D imports are identified by module, including unresolved imports. A dump without a trap limit keeps the first 256 calls and reports the full total in `thunk_call_count`. `bring_up_queue` puts lookup misses and unimplemented calls first, then the call held by the trap limit, then lifted functions by blocker, thunk, and entry counts. Guest addresses and RVAs in the JSON are numbers.

Use `--step-limit N` for a shorter diagnostic run. The default limit is 10 million dispatch steps. On a limit or fault, the report includes the current EIP, general-purpose registers, EFLAGS, resolved thunk or function where available, and the 32 most recent guest calls. The explicit step limit writes `coverage.json` by default.

### PE startup bring-up

The linked runner initializes the main module's static TLS slot for its guest thread. It copies the template, zero-fills the tail, exposes the slot vector through `FS:[0x2c]`, and invokes TLS callbacks in directory order with `DLL_PROCESS_ATTACH` before entry. `FindResourceA`, `FindResourceW`, `LoadResource`, `LockResource`, `SizeofResource`, and `LoadStringA` operate on the linked PE's guest resource tree. Lookups accept numeric IDs and names in ANSI or UTF-16, according to the entry point. Language selection prefers neutral resources, then the lowest available language ID. ANSI string loads decode the UTF-16 table, truncate to fit the guest buffer, and append a terminator. [Win32 resource lookup](https://learn.microsoft.com/en-us/windows/win32/api/libloaderapi/nf-libloaderapi-findresourcew) and [ANSI string resources](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-loadstringa).

Use `--bring-up FILE` to capture the startup and first-blocker call chains. The default file is `bring-up.json`. Pass `--winmain-rva RVA` to select a known lifted `WinMain`, or name it `WinMain` in the manifest. The report records the actual guest CALL sites, return addresses, and ESP. `startup_call_chains` lists TLS callback and entry roots. `winmain_call_chain` records the first arrival at the configured function, and `first_blocker_call_chain` retains the chain at the first missing lookup, unimplemented thunk, or thunk-limit trap.

### Modified guest code

The linked runner retains original executable bytes in guest memory. Lifted writes record the exact guest PC and byte range. Windows write-watch also checks unchecked writes from host thunks and hand-written C++ replacements. Those events identify the originating guest PC and the modified page. All lifted blocks overlapping a dirty executable page become ineligible for native dispatch for the rest of that run. When a write occurs mid-block, the lifter finishes that instruction and returns before executing another lifted instruction.

The bounded x86 fallback decodes current bytes inside the executable range. It covers core integer arithmetic, moves, stack operations and near branches. A custom `Program::fallback` hook can supply a different interpreter or re-lifter. Unsupported modified instructions stop with `code_fallback_unsupported`. `--coverage-dump` includes `code_writes` and `code_fallback_steps`.

## Input, RNG, and timer replay

The linked executable accepts `--record-trace FILE` and `--play-trace FILE`. Use the same initial guest arguments for both runs. The versioned JSON trace preserves the order of recorded input, RNG, and timer calls, including their API names, 32-bit arguments, EAX values, last-error values, and guest-memory output bytes. Playback checks each call against the trace, applies the recorded outputs, and compares the final guest EIP, general-purpose registers, EFLAGS, and process exit code. Sequence, argument, and outcome mismatches report a divergence and produce a nonzero exit status.

```powershell
& '.\out\recompiled-pilot\recompiled.exe' --record-trace trace.json --offscreen before.ppm --arg 0
& '.\out\recompiled-pilot\recompiled.exe' --play-trace trace.json --offscreen after.ppm --arg 0
```

`--offscreen FILE` renders a 64 Ãƒâ€” 64 diagnostic frame through Vulkan 1.3 and writes a binary PPM image. The diagnostic draw uses the trace and final guest CPU state as its seed. Running offscreen without a trace uses the final guest outcome. Recording stores the frame dimensions and hash in the trace. Playback automatically renders and compares the hash when the recorded trace contains a frame. Pass `--offscreen` on playback to keep the comparison image as well. The replay test checks a pinned trace of an authored PE32 fixture alongside fresh recording and playback. Its `--gpu` option checks the pinned frame hash and exact fresh-frame image equality on a host with an available Vulkan 1.3 device.

Windows CI runs the pinned replay and an independent pixel-reference test with the SwiftShader software Vulkan driver. [Chromium SwiftShader documentation](https://chromium.googlesource.com/chromium/src/+/main/docs/gpu/swiftshader.md)

## D3D shaders and Vulkan capture labels

`PiratesShaderTranslate` converts raw little-endian D3D9 shader tokens and JSON texture-stage state to Vulkan 1.3 SPIR-V. The C++ translator emits GLSL, compiles it through glslang, and validates the result with SPIRV-Tools before writing or creating a Vulkan shader module. [D3D instruction token format](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/instruction-token) Ã‚Â· [Khronos SPIRV-Tools](https://github.com/KhronosGroup/SPIRV-Tools)

```powershell
& '.\out\native-x64\native\Release\PiratesShaderTranslate.exe' d3d vertex.vso vertex.spv
& '.\out\native-x64\native\Release\PiratesShaderTranslate.exe' fixed texture-stages.json pixel.spv
& '.\out\native-x64\native\Release\PiratesShaderTranslate.exe' validate pixel.spv
```

The translator supports a straight-line subset of `vs_1_1`, `ps_1_1` through `ps_1_3`, and vertex and pixel shader models 2.0 and 3.0. It handles core arithmetic, register swizzles and masks, constants, model 2/3 declarations, and basic 2D texture samples. Unsupported opcodes, phases, and addressing modes produce an error that identifies the token offset. Vertex inputs use their D3D register index as the Vulkan attribute location. The shared varying layout assigns locations 0 and 1 to colors and starts texture coordinates at location 2. Fragment samplers occupy set 0 at the sampler or texture-stage index. Vertex samplers start at binding 16 of set 0. Referenced runtime float constants use set 1 at binding 0 for vertex shaders and binding 1 for fragment shaders. A D3D draw backend supplies its corresponding vertex data, descriptors, and viewport transform.

Fixed-function texture stages accept color and alpha operations, arguments, argument modifiers, texture coordinates, and a result register. Supported operations include select, modulate, add, subtract, alpha blends, dot product, and LERP. Stage arguments can use texture, diffuse, specular, current, temporary, texture factor, or stage constant values. [D3D texture stage operations](https://learn.microsoft.com/en-us/windows/win32/direct3d9/d3dtextureop)

```json
{
  "stages": [
    {
      "color_op": "modulate",
      "color_args": ["texture", "diffuse"],
      "alpha_op": "select1",
      "alpha_args": ["diffuse"],
      "texcoord": 0
    }
  ]
}
```

The runtime bridge `PiratesVulkanLegacyShaders` exposes `create_d3d_shader` and `create_fixed_function_shader`. The Vulkan host enables `VK_EXT_debug_utils` when available, names command buffers and resources, and labels its clear, overlay, and transfer passes. A translated draw can use `DebugUtils::ScopedLabel` with a `GuestDrawLabel` carrying the guest EIP, draw ID, and state key. [Vulkan debug labels and object names](https://registry.khronos.org/vulkan/specs/latest/man/html/VK_EXT_debug_utils.html)
