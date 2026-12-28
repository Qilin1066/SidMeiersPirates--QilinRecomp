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
| A01 | Partial | `pirates-pe32-cfg` covers entry, exports, direct exploration, and frame prologues. Epilogue evidence and false positives need verification. |
| A02 | Partial | The CFG fixture covers jump-table recovery. Complete the relative-offset and malformed/ambiguous table matrix. |
| A03 | Queued | Add reachability, dead-byte diagnostics, and tail-transfer parity fixtures. |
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
| E27 | Partial | Playback retirement and write cursor checks pass. Endpoint recovery and physical disconnect/reopen evidence remain. |
| E28 | Partial | `pirates-win32-media` passes job lifecycle and pause/restart. Complete all three position units under partial playback. |
| E29 | Partial | Immediate DirectInput keyboard/mouse and acquire state tests pass. Buffered events, gamepads, and exclusive fallback remain. |
| E30 | Partial | Headless mixer and input integration tests pass. Add seeded burst stress and corruption evidence. |
| F31 | Partial | Shader compiler tests and Vulkan pixel fixture pass for the supported subset. Complete model coverage and stage linkage. |
| F32 | Queued | Add state normalization, caching, and variation tests. |
| F33 | Partial | Offscreen integer target and readback are verified. Guest depth/stencil, format conversions, and StretchRect remain. |
| F34 | Queued | Add dynamic staging and verify wrap and in-flight reuse. |
| F35 | Partial | Desktop smoke and resize/minimize/restore pass. Deterministic OUT_OF_DATE/SUBOPTIMAL injection and validation-layer proof remain. |
| F36 | Partial | The resize smoke verifies frame pacing and histogram statistics. Prove visible overlay and complete debug labeling in a capture. |
| F37 | Partial | Driver-level GPU tests pass. A validation-layer-required run with zero diagnostics remains. |
| G38 | Partial | Guest trace and linked coverage include fault location and call-chain context. Full registers, bounded recent history, and unified native exception/hang proof remain. |
| G39 | Partial | Synthetic coverage fixture passes trap limit, missing imports, lookup misses, and a D3D import blocker. Dedicated render-state blockers and mixed ranking proof remain. |
| G40 | Green | `x86recomp_manifest_test.py` passed JSON/TOML, function replacements, byte patches, jump overrides, labels, and selective rebuild checks. |
| G41 | Green | `x86recomp_replay_test.py --gpu` passed input/RNG/timer replay and mutated trace/frame rejection. |
| G42 | Green | `pirates-vulkan-replay-frame` passed exact RGBA, pinned hash, and changed-state checks. The GPU replay fixture and the CTest capture CLI check passed. |
| H43 | Partial | Windows x64 Release passed for current strict targets. Extend warning enforcement to all owned tests and verify a second compiler. |
| H44 | Queued | Configure sanitizer builds and capture separate toolchain results. |
| H45 | Partial | Native x64 Windows preset and GPU/desktop tests pass. Linux host WSI/audio implementation and execution proof remain. |
| H46 | Partial | Manifest checks and real Windows x64 launch pass. Verify the Vulkan and runtime-config preflight through the launch entry point. |

## External blockers

| Affects | Condition | Work that can continue |
| --- | --- | --- |
| H45 and Linux portions of H43/H44 | This Windows verification host has no installed WSL distro or local container runtime. A Linux runner is required for Linux execution proof. | Linux source and CI coverage can be developed here. Record the first actual Linux run separately. |
| Native game boot and gameplay parity | Current linked and graphics proofs use synthetic inputs. | Continue generic compatibility, tooling, and runtime regressions with synthetic fixtures. |
