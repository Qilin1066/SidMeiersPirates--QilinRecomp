# Recompilation engineering status

The [backlog](RECOMP_BACKLOG.md) defines verification for all 46 tickets. Update the ticket row and the dated checkpoint when work lands. A green row covers the ticket's verification criteria. Partial means some behavior has evidence. Queued means the required implementation or verification still needs work.

## Checkpoint, 2026-12-28

- Active checkout at `D:/Recompilation Projects/SidMeiersPirates project`, based on `9061b49` plus existing local work. The D: volume had about 70 MB free, so verification builds used a temporary directory on C:.
- Windows x64 Release passed 18 of 18 CTest entries. The run included Vulkan 1.3 queue readback, offscreen pixel checks, translated legacy shader rendering, presentation, and resize on the GTX 1080 Ti. Separately, the Win32 compatibility launcher built and staged successfully.
- New PCM tests passed 1,024 named-by-configuration combinations plus a queued rate change, seek, and stop. WinMM pause and restart passed through the x86 multimedia thunk fixture.
- The standalone Vulkan replay command passed 16 argument and six GPU scenarios, including exact PPM pixels, the pinned `bcab5869f672b325` RGBA hash, and a Unicode Windows output path.
- The launcher rejected 29 malformed PE/ELF images in regression tests. A real Windows x64 fixture launched through a manifest with its verified data directory, working directory, required file, and runtime argument.
- Synthetic parity matched 100,064 x86/x64 outputs, 100,064 lifted register/EFLAGS snapshots, and 1,557 x86 edge cases. Those are separate pre-existing parity checks.
- The linked bring-up suites passed for standalone code generation and ABI/SEH frames, JSON/TOML overrides and selective rebuilds, ranked coverage and trap limits, TLS/resources/WinMain call chains, modified-code fallback, and input/RNG/timer replay with Vulkan frame comparison.
- E27 recovery passed six isolated synthetic worker scenarios under MSVC x64 with warnings treated as errors, plus silent playback through the real default WASAPI endpoint. Physical disconnect remains outstanding. Samples submitted to the old endpoint before invalidation may be dropped during recovery.
- E28 now checks byte, sample, and millisecond positions at eight points in partial playback, pause/resume, header completion, and reset. The x86 stdcall multimedia fixture passed in an isolated Windows x64 build.
- H46 preflight passed on a linked synthetic x64 guest and the GTX 1080 Ti. Preflight produced no guest coverage file, an invalid 32-bit argument blocked launch, and a valid preflight plus run produced the expected EAX and coverage file. The native probe suite also exercised malformed or missing probes, subprocess errors, and timeouts.
- A01 passed the exact CFG fixture and a compiled Win32 pilot. The fixture covers named and ordinal exports, direct callees, detached framed routines with reachable epilogues, a frame-restoring tail jump, and rejection of embedded signatures, unreachable epilogues and detached prologue-like data. The finalized analyzer and lifter matched all 100,064 x86 register and EFLAGS snapshots.
- The linked coverage harness verified full guest registers, resolved thunk metadata, the bounded 32-call history, and an explicit dispatch-step cutoff. Native exception handler integration remains outstanding for G38.
- The integrated x64 build passed 20 of 20 CTest entries. The Khronos 1.4.357 layer was loaded from a temporary local directory. With synchronization validation enabled, six real GPU/desktop CTest targets and the separate linked Vulkan replay completed without warnings or errors. A seventh GPU-labeled test independently verified detection of one injected warning and one injected error, and ignored an informational message. Silent WASAPI playback also passed on the default hardware endpoint.
- H44 MSVC x64 AddressSanitizer checks passed. An isolated RelWithDebInfo build using `/EHsc /fsanitize=address`, `/DEBUG /INCREMENTAL:NO` and `ASAN_OPTIONS=halt_on_error=1` passed eight CTest entries, including x86 lift runtime, PE32 loading, and Vulkan host/readback/replay. Vulkan ran with synchronization validation. The separate ASan audio build passed the PCM matrix and simulated WASAPI recovery. The live WASAPI worker and full UBSan matrix remain outside this evidence.
- A02 passed a fresh Windows x64 build with all 14 enabled CTest entries, plus the compiled Win32 CFG pilot and the standalone x64 recompilation suite. The previous analyzer failed the new relative fixture. The new analyzer recovered ordered table entries and distinct CFG successors for JA/JAE, including signed offsets and a duplicate target, and rejected truncated tables, invalid targets, register mismatches, and immediate or late guard bypasses. The standalone executable returned the expected EAX for selectors 0, 1, 2, 3 and `0xffffffff` after the original synthetic input was removed.
- A03's analyzer reported the exact unclaimed UD2 range `[0x1019, 0x101b)` and retained both owners of the shared tail. The native Win32 reference and generated x64 lift matched all 1,559 edge cases, including both new tail-transfer modes. The linked fixture generated one tail helper, skipped the trap, and returned the expected continuation-address delta after removal of the synthetic PE32 source. All 14 enabled CTest entries passed again.
- Windows x64 clang-cl 21 UBSan trap-mode audio tests also passed, with `vptr` checks excluded. The PCM and WASAPI worker objects were verified to contain sanitizer traps before running the suites.

The synthetic bring-up checks can be reproduced from the repository root. Configure a Windows x64 Release build with the PE32 analyzer and GPU tests enabled.

```powershell
$build = 'out/native-x64'
$tool = "$build/native/Release/x86recomp.exe"
ctest --test-dir $build -C Release --output-on-failure --no-tests=error
python -B tests/x86recomp_bringup_test.py $tool
python -B tests/x86recomp_coverage_test.py $tool
python -B tests/x86recomp_replay_test.py $tool --gpu
```

## Ticket evidence

| ID | State | Evidence or outstanding work |
| --- | --- | --- |
| A01 | Green | `pe32_cfg_test.py` passed synthetic exact-entry and successor fixtures and the compiled Win32 pilot. |
| A02 | Green | Exact CFG and linked dispatch tests passed for guarded indexed absolute pointers and register-indirect DWORD relative tables. Other relative patterns, such as register-base/LEA and byte/word offsets, remain unresolved. |
| A03 | Partial, next | Unclaimed `.text` diagnostics, omission of unreachable instructions in generated code, shared-tail deduplication, and native x86/lifted ESP and return-address parity passed. The cross-function tail-call optimization is still open. |
| A04 | Partial | The linked pilot and x86 runtime tests cover calling-convention machinery. Full variadic, nesting, and native argument/ESP parity remain. |
| A05 | Queued | Add probe and dynamic stack-allocation handling with a page-boundary fixture. |
| A06 | Partial | The linked pilot builds a large sharded fixture with MSVC. Cross-compiler resource, naming collision, and reproducibility evidence remain. |
| A07 | Partial | The linked pilot verifies SEH frame registration across synthetic calls. Exception selection, unwind/finally ordering, and markers remain. |
| A08 | Partial | `x86recomp_manifest_test.py` passes selective override rebuilds. Verify dependency scope after a runtime header change. |
| B09 | Partial | The 1,557 edge cases include x87 wrap, masked faults, rounding, and raw stack values. Full precision-control and exceptional arithmetic parity remain. |
| B10 | Queued | Implement guarded x87 run lowering and measure equivalent results. |
| B11 | Partial | x87 compare/status instructions have edge fixtures. Verify full compare/status-to-branch chains and intervening uses. |
| B12 | Partial | Edge tests pass defined flags for current integer and shift fixtures. Complete width, instruction, and divide fault coverage. |
| B13 | Queued | The context reserves SIMD state. Add instruction and MXCSR parity. |
| B14 | Queued | Add DF, repeat, overlap, and page-fault parity for string operations. |
| B15 | Partial | Seeded arithmetic inputs and field-level edge diffs pass. Mixed-instruction generation, minimization, and archival remain. |
| C16 | Partial | `pirates-pe32-loader` passes mapping tests. Verify full permission and 4 GiB boundary enforcement through runtime dispatch. |
| C17 | Partial | `x86recomp_codewatch_test.py` passes immediate invalidation and fallback. Complete unaffected-dispatch and unsupported-code proof for both instrumentation paths. |
| C18 | Partial | Linked bring-up verifies resource lookup and use. Complete FindResourceA/W and LoadStringA language and malformed-resource proof. |
| C19 | Partial | Linked bring-up verifies static TLS and process attach. Dynamic per-thread callbacks and DLL detach/error paths remain. |
| C20 | Queued | Audit allocation coverage and implement the guard-byte and guest-heap ownership cases. |
| D21 | Partial | Existing thunk tests exercise file operations. Complete case-insensitive enumeration, configured-root isolation, and link escape coverage. |
| D22 | Partial | Existing thunk tests and virtual registry provide basic data paths. Verify RegEnumKeyExA, size negotiation, and stable JSON round trips. |
| D23 | Partial | Virtual clock and replay checks pass. Verify the complete timer API matrix, real clock mode, and wraparound. |
| D24 | Queued | Implement and verify the guest threading and wait lifetime semantics. |
| D25 | Partial | Win32 message and presentation tests pass. Verify full DPI, cursor, focus, and guest dispatch transitions. |
| E26 | Green | `pirates-pcm-resampling` passes all 1,024 scenarios and queued rate change, seek, and stop. `pirates-win32-media` passes the guest DirectSound and WinMM thunk checks. |
| E27 | Partial | Playback retirement and write cursors pass, as do automatic reopen simulations and silent endpoint playback. Physical disconnect/reopen and hardware overrun proof remain. |
| E28 | Green | The x86 guest multimedia test passes prepare/write/unprepare/reset, pause/restart, header completion, and all three partial-playback position units. |
| E29 | Partial | Immediate DirectInput keyboard/mouse and acquire state tests pass. Buffered events, gamepads, and exclusive fallback remain. |
| E30 | Partial | Headless mixer and input integration tests pass. Add seeded burst stress and corruption evidence. |
| F31 | Partial | Shader compiler tests and Vulkan pixel fixture pass for the supported subset. Complete model coverage and stage linkage. |
| F32 | Queued | Add state normalization, caching, and variation tests. |
| F33 | Partial | Offscreen integer target and readback are verified. Guest depth/stencil, format conversions, and StretchRect remain. |
| F34 | Queued | Add dynamic staging and verify wrap and in-flight reuse. |
| F35 | Partial | Desktop smoke and resize/minimize/restore pass. Deterministic OUT_OF_DATE/SUBOPTIMAL injection and validation-layer proof remain. |
| F36 | Partial | The resize smoke verifies frame pacing and histogram statistics. Prove visible overlay and complete debug labeling in a capture. |
| F37 | Green | Required Khronos and synchronization validation passed smoke, readback, replay, translated-shader rendering and desktop presentation. The injected-message test verified warning/error escalation. |
| G38 | Partial | Linked coverage verifies EIP, ESP, all GPRs, EFLAGS, resolved thunks and a bounded 32-call history for guest faults and the new `--step-limit`. Integrating and testing native exception capture remains. |
| G39 | Partial | Synthetic coverage fixture passes trap limit, missing imports, lookup misses, and a D3D import blocker. Dedicated render-state blockers and mixed ranking proof remain. |
| G40 | Green | `x86recomp_manifest_test.py` passed JSON/TOML, function replacements, byte patches, jump overrides, labels, and selective rebuild checks. |
| G41 | Green | `x86recomp_replay_test.py --gpu` passed input/RNG/timer replay and mutated trace/frame rejection. |
| G42 | Green | `pirates-vulkan-replay-frame` passed exact RGBA, pinned hash, and changed-state checks. The GPU replay fixture and the CTest capture CLI check passed. |
| H43 | Partial | Windows x64 Release passed for current strict targets. Extend warning enforcement to all owned tests and verify a second compiler. |
| H44 | Partial | MSVC x64 ASan passed the portable mixer, simulated WASAPI worker, x86 lift runtime, PE32 loader, Vulkan readback and replay. Clang-cl UBSan in trap mode passed the mixer and recovery suites. Complete the diagnostic UBSan matrix and broader live media coverage. |
| H45 | Partial | Native x64 Windows preset and GPU/desktop tests pass. Linux host WSI/audio implementation and execution proof remain. |
| H46 | Green | Manifest checks, real Windows x64 launch, and both opt-in preflight checks passed. Linux-format and signal behavior were exercised with fixtures on Windows. |

## External blockers

| Affects | Condition | Work that can continue |
| --- | --- | --- |
| H45 and Linux portions of H43/H44 | This Windows verification host has no installed WSL distro or local container runtime. A Linux runner is required for Linux execution proof. | Linux source and CI coverage can be developed here. Record the first actual Linux run separately. |
| E27 physical disconnect | The available endpoint can play silent samples. A controlled disconnect/reconnect was unavailable during this run. | Keep exercising cancellation and reopen against the simulated endpoint and verify on a dedicated endpoint when available. |
| H44 diagnostic UBSan | The local clang-cl toolchain ran audio tests in UBSan trap mode with vptr checks excluded. The diagnostic runtime failed to link because the installed libraries lack the `__coe_win::ContinueOnError` and `__coe_win::RawWrite` providers. | Retain trap-mode and MSVC ASan coverage. A matching diagnostic UBSan runtime is needed for the full sweep. |
| Native game boot and gameplay parity | Current linked and graphics proofs use synthetic inputs. | Continue generic compatibility, tooling, and runtime regressions with synthetic fixtures. |
