# Where the recompilation stands

Two things live in this repository, and this page keeps them apart:

- **The recompiled game** (`recomp/`, `tools/`): what players get. Its state comes first.
- **The earlier foundation** (`native/`, `tests/`): an x64 loader, a lifter in Python and a Direct3D 9 to Vulkan layer that were built and tested on fixtures of their own before it. It is a development reference and in no download. The 46 tickets of the [backlog](RECOMP_BACKLOG.md) belong to it.

## The recompiled game, January 2027

Nothing has been released. Version 0.1.0 is being prepared.

### What runs

- `qilin` translates GOG's `Pirates!.exe` and `binkw32.dll` into C++23 on the player's own computer: 10,898 and 645 functions, with every byte of the program's code accounted for. 85 functions for other processors are left out ([how this is counted](docs/code-analysis.md)).
- The game starts, plays its films and music, and plays on through its parts: the main menu, a new career, sailing, the map, a town's pages, walking in a town, the governor's house, the tavern, the battles at sea and on land, the duel, the dance, sneaking into a town, saving and loading.
- Its picture is drawn with Vulkan 1.3 ([graphics](docs/graphics.md)), its sound by the port's own Miles ([sound](docs/sound.md)), and its steps keep their pace at any frame rate ([time](docs/timing.md)).
- The F1 menu, controllers, the touch controls, wide pictures, FSR 1 and 3, texture packs, backups of the saves and the launcher are there ([controls](docs/controls.md), [downloads](docs/platforms.md)).

### What was verified, and how

| What | How |
| --- | --- |
| The translated code | `tools/difftest` runs functions of the original, emulated, and the translation with the same start and compares registers, flags, x87 and memory. Every instruction that can run has run in at least three matching trials, 909,490 of 909,496 in the game and all 60,860 in Bink, and no mismatch is left; the other six can't run. 84 % and 92 % were reached with made-up data alone, the rest by forcing branches the same way on both sides, which may be states the game never gets into. Calls get made-up answers, so how functions work together is seen only in the runs below |
| The runtime, the renderer, the menu, the launcher | 116 tests on Windows x64 with MSVC, none of which needs the game; all pass |
| The game's parts | runs started from a script (`--press`, `--unseen`), without a visible window, and their pictures looked at |
| The Windows download | made with the cross compiler, unpacked, and the game built from it with the launcher's command line (`--setup`); the built game ran to the main menu |
| The Android app | its library, its Java code and the app itself are built and checked; its import and build are tested on a PC, with stand-ins for Android |
| Linux and macOS | the source is checked with Clang for Linux x64 and ARM64 and for macOS, warnings as errors |

### What hasn't been tried

- A whole career played by hand, and the films' own subtitles.
- The launcher's window on a desktop, and any graphics card but the one it was developed on.
- Any run on Linux, a Steam Deck, a Raspberry Pi, macOS, an iPad or an Android device; the on-screen keyboard for names on any of them.
- The workflows on GitHub's machines with the present source: GCC's own warnings, Apple's linker and signing, and the packaging there are first seen in a real run.

## History, condensed

The day by day notes, with each commit's tests and figures, were in this file until January 2027 and are in its Git history.

- **Until 28 December 2026.** The foundation's base: exact entries, jump tables and tail calls in the lifter; calling conventions, stack probes and structured exceptions compared with native x86 fixtures; PE resources, thread-local storage and `WinMain`; PCM mixing and the Windows audio worker; the first Direct3D 9 shader translations and Vulkan copies, each compared pixel by pixel.
- **29 December.** Guest heaps, threads, mutexes, files, messages and window geometry behind the Win32 imports; a real Vulkan window for a synthetic guest; AMD's FSR 3.1.6 shaders rebuilt reproducibly from source; 27 tests.
- **30 December.** An emulated, headless diagnostic run of the installed game named one missing import after another (C runtime, version information, adapter and display queries), and each was added with fixtures. 64 tests, run with Vulkan's core and synchronization validation.
- **31 December.** The same run reached the game's audio start and its thread creation; controllers, audio devices and the lost swapchain got recovery tests; 73 tests, with the signed FSR frame generation skipped because the test card lacks an extension it needs.
- **1 January 2027.** The diagnostic reached the game's menu drawing. The recompiled game then took the foundation's place: the new recompiler, runtime, renderer, settings menu, launcher and packaging, in which the state above was reached.

## The foundation's tickets

As they were left. Green: the evidence covers the ticket's verification criteria. Partial: some of it does. Queued: not done. The recompiled game doesn't depend on them.

| ID | State | Evidence or outstanding work |
| --- | --- | --- |
| A01 | Green | `pe32_cfg_test.py` passed synthetic exact-entry and successor fixtures and the compiled Win32 pilot. |
| A02 | Green | Exact CFG and linked dispatch tests passed for guarded indexed absolute pointers and register-indirect DWORD relative tables. Other relative patterns, such as register-base/LEA and byte/word offsets, remain unresolved. |
| A03 | Green | Unclaimed `.text` diagnostics, shared-tail deduplication, and x86/lifted ESP and return-address parity passed. Linked direct tails skip shard routing while retaining dispatch-limit and code-write guarantees. |
| A04 | Green | Native and lifted differential fixtures passed fixed and variadic cdecl, stdcall, fastcall, and thiscall argument placement, ECX/EDX, return values, and stack cleanup. The linked typed ABI fixtures also passed. |
| A05 | Green | Named x86 ntdll probes, unaligned and nested stack access, alignment, ordered page probing, state restoration, and guard faults passed. Unnamed or statically linked compiler helper recognition remains outside the named-import path. |
| A06 | Green | Repeated clean emission, JSON/TOML equivalence, bounded deterministic helpers, and collision checks passed. The large sharded fixture linked and ran with MSVC and with Clang-cl generated objects. |
| A07 | Partial | Linked fixtures verify frame registration, the TLS callback leak guard, RaiseException, and precise UD2 search, resume, and bounded retry. Other guest faults, nested exceptions, unwinding, and try/except/finally ordering remain open. |
| A08 | Green | Clean builds and edits to an override, the packaged SDK, and the original SDK headers triggered the expected scoped compilation, archive refresh, and relink. Final no-op left 72 tracked files unchanged. |
| B09 | Partial | The 1,673 edge cases include x87 wrap, rounding, raw 80-bit loads, pseudo-denormal handling, and deferred masked/unmasked faults. Precision-controlled arithmetic and other exceptional operations remain. |
| B10 | Queued | Implement guarded x87 run lowering and measure equivalent results. |
| B11 | Partial | Linked and native Win32 tests cover FCOM, FCOMP, FUCOM, FNSTSW, and SAHF through branches and intervening flag uses. Chain fusion and asynchronous interruption proof remain. |
| B12 | Partial | Edge tests pass defined flags for current integer and shift fixtures. Complete width, instruction, and divide fault coverage. |
| B13 | Queued | The context reserves SIMD state. Add instruction and MXCSR parity. |
| B14 | Queued | Add DF, repeat, overlap, and page-fault parity for string operations. |
| B15 | Partial | Seeded arithmetic inputs and field-level edge diffs pass. Mixed-instruction generation, minimization, and archival remain. |
| C16 | Partial | `pirates-pe32-loader` passes mapping tests. Verify full permission and 4 GiB boundary enforcement through runtime dispatch. |
| C17 | Green | Linked tests passed precise guest stores and host raw-write instrumentation, including unsupported-code traps, cross-page writes, and bounded fallback at a patched tail target while surrounding generated helpers still ran. |
| C18 | Green | Linked bring-up verifies ANSI and UTF-16 resource names, numeric identifiers, neutral language selection, resource handles, ANSI string truncation, and missing and malformed resource errors. |
| C19 | Partial | Linked bring-up verifies static TLS and process attach. Dynamic TLS API slot allocation, per-thread values and reuse pass native and synthetic tests. Dynamic per-thread callbacks and DLL detach/error paths remain. |
| C20 | Green | Process and private heap fixtures cover aligned allocation, zeroing, realloc failure, wrong-heap pointers, guard corruption, double free and paired fixed Local/Global allocation. Movable allocations and linked-runner binding remain outside the tested subset. |
| D21 | Green | The Windows x64 thunk fixture covers mixed-case ANSI and UTF-16 paths, synchronous writes and readback, seeking, wildcard enumeration and attributes. It rejects traversal, UNC, ADS and a real junction escape. |
| D22 | Green | Guest registry open, query, set, enumeration, and close passed. The tests verified size negotiation, deterministic ordering after reload, and isolated hives and runtime instances. |
| D23 | Green | Guest timer tests cover both clock modes, real and zero delays, timed-out and signaled waits, timer-period limits, exact virtual advancement and DWORD wrap. Linked deterministic timer replay also passed. |
| D24 | Partial | Synthetic Win32 tests cover events, semaphores, mutex ownership and abandonment, critical sections, and single and multiple waits. Opt-in CreateThread, ResumeThread, GetExitCodeThread, suspended shutdown, dynamic TLS and finite-wait timeout reporting pass synthetic tests. |
| D25 | Partial | The linked Vulkan guest receives native messages. Tests cover startup geometry, resize, minimize clip release, restore, dispatch, close and destroy ordering, and rebinding a new primary window. Physical Alt-Tab and real desktop confinement remain unverified. |
| E26 | Green | `pirates-pcm-resampling` passes all 1,024 scenarios and queued rate change, seek, and stop. `pirates-win32-media` passes the guest DirectSound and WinMM thunk checks. |
| E27 | Partial | Simulated default-device notifications, full buffers, rejected acquisition/release, cancellation and endpoint replacement pass. Established recovery accepts playback and preserves confirmed retirement. Frames played after the final observed padding may repeat. |
| E28 | Green | The x86 guest multimedia test passes prepare/write/unprepare/reset, pause/restart, header completion, idempotent unprepare with a native WinMM comparison, all three partial-playback position units, short-buffer rejection and reset with partial and queued jobs. |
| E29 | Partial | Synthetic keyboard, mouse, and gamepad polling and buffering passed, including focus, overflow, acquisition, exclusive fallback and replay. Custom and SDK gamepad layouts pass through the known virtual instance. The XInput backend tracks all four host slots and clears stale input at replacement. |
| E30 | Green | Seeded PCM wraps and DirectInput FIFO bursts match independent sample and device-state models. Guard checks and both ASan runs passed with reproducible seeds and burst indices. |
| F31 | Partial | Native D3D9, SPIR-V and dedicated Vulkan readback pass for TEXREG2AR, TEXREG2GB, TEXDP3, TEXDP3TEX and TEXM3X2PAD paired with TEXM3X2TEX or TEXM3X2DEPTH, and TEXM3X3PAD paired with TEXM3X3. |
| F32 | Green | Vulkan GPU tests verify hashed normalized pipeline and sampler keys, dynamic draw state, creation, reuse, eviction and retained handles. Replay uses the shared cache and preserves frame hashes. Guest clockwise and counterclockwise culling and staged source-alpha blending match exact A8 and X8 readbacks. |
| F33 | Partial | Opt-in guest Direct3DCreate9, device and surface COM calls now reach an injected StretchRect backend. Vulkan fixtures verify guest D24/S8 and scaled BGRA results, including scheduled work that survives guest COM release through persistent surface leases. The owning factory creates a Vulkan device and queue. |
| F34 | Green | Timeline-gated two-slot tests and 36 three-slot readbacks verify wrap, capacity growth, fence-gated reuse and exact vertices and indices with synchronization validation. A real translated shader fixture consumes the staged indexed geometry. |
| F35 | Partial | Both full Windows MSVC recovery matrices pass after core WSI rebuild lifetime hardening, including consecutive rebuilds and two or three frame slots. Strict Clang direct runs still reproduced intermittent native access violations in both modes. An observer rerun passed all 12 core cases. |
| F36 | Green | Desktop frame cap and shared overlay pixels passed. RenderDoc exports of an original live Win32 frame and staged indexed draw verify pass, resource, draw and guest labels. |
| F37 | Partial | The integrated Windows MSVC suite passed every enabled Vulkan path with zero validation diagnostics and the expected signed FSR hardware skip. Later strict Clang recovery runs crashed natively without validation messages. The clean repeatable cross-configuration sweep remains open. |
| G38 | Green | A linked host exception, lifted guest faults, and the dispatch step cutoff preserve stop reason, guest register and symbol context, and the bounded recent call history. |
| G39 | Partial | Synthetic coverage verifies trap ranking and lookup misses. The local PC strict diagnostic passed GetModuleHandleA, __set_app_type, __p__fmode, __p__commode and the observed _controlfp call. The diagnostic then completed _initterm, _onexit, __getmainargs and GetSystemTimeAsFileTime. |
| G40 | Green | `x86recomp_manifest_test.py` passed JSON/TOML, function replacements, byte patches, jump overrides, labels, and selective rebuild checks. |
| G41 | Green | `x86recomp_replay_test.py --gpu` passed input/RNG/timer replay and mutated trace/frame rejection. |
| G42 | Green | `pirates-vulkan-replay-frame` passed exact RGBA, pinned hash, and changed-state checks. The GPU replay fixture and the CTest capture CLI check passed. |
| H43 | Partial | The strict Windows MSVC runtime build passed. Clang 23.1.5 built all 79 Windows x64 project translation units with warnings as errors. The separate strict Clang-generated linked replay matched the pinned Vulkan frame. Exact c7a496d and b7f1e9d passed every runnable strict MSVC CTest entry. |
| H44 | Partial | Windows diagnostic UBSan passed PCM, WASAPI, Win32 media, PE32 loading and Vulkan GPU and desktop suites. MSVC ASan passed the new audio generation path, project-owned offline shader tooling and the depth/stencil copy fixture in addition to earlier runtime and Vulkan suites. |
| H45 | Partial | Native x64 Windows preset and GPU/desktop tests pass. Portable PCM output and Vulkan portability extension handling are verified on Windows. Linux host WSI/audio and the iPadOS backend remain open. |
| H46 | Green | Manifest checks, real Windows x64 launch, and both opt-in preflight checks passed. Linux-format and signal behavior were exercised with fixtures on Windows. |

What none of them could show on the development computer: Linux, macOS and iPadOS runs, a change of the audio device by hand, a controller pulled out and put back, a second monitor with another scale, and the signed FSR frame generation.
