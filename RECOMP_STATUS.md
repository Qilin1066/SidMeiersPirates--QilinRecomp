# Recompilation engineering status

The [backlog](RECOMP_BACKLOG.md) defines verification for all 46 tickets. Update the ticket row and the dated checkpoint when work lands. A green row covers the ticket's verification criteria. Partial means some behavior has evidence. Queued means the required implementation or verification still needs work.

## Checkpoint, 2026-12-28

- The initial checkpoint used `9061b49` and the existing local work in `D:/Recompilation Projects/SidMeiersPirates project`. Verification builds run on C: because D: has limited free space.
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
- A03 now skips generated shard routing for eligible direct cross-function tails. The linked regression exercised the shortcut across shards, verified that a dispatch limit stops before the destination runs, and proved that an overwritten destination executes the replacement guest bytes through the fallback. All 14 enabled CTest entries and 1,562 native/lifted edge cases passed.
- A04 added six native Win32 versus generated x64 ABI snapshots. Nested cdecl covers zero, one, and three variadic words. Stdcall, fastcall, and thiscall cover mixed argument locations and cleanup. The full 1,565-case differential and both typed linked suites passed. The variadic fixture exercises guest-to-guest cdecl calls.
- A05's nested stack fixture passed unaligned DWORD writes across a 4 KiB boundary, a non-mutating probe, nested allocations and exact ESP/EBP restoration. A one-byte reservation overrun raised the expected fault without changing the stack or its contents.
- A06 reproduced SHA-256 hashes for 18 generated implementation, header, build-list and symbol files across two clean output directories and equivalent JSON/TOML manifests. The larger fixture reproduced all 22 reusable files, with 411 unique helpers across five implementation shards. Display names `a-b` and `a_b` retained distinct RVA-derived internal identities.
- The large A06 fixture built and ran with MSVC. Clang-cl 21 compiled all 83 generated C++ units across the bounded and routed layouts with warnings as errors. Both sets of objects linked through the Windows x64 SDK and returned `EAX=0x12340901`.
- A08's manifest regression verified an unchanged build outside Windows `TEMP` touched no objects or executable, an override edit rebuilt only its helper, and an x87 header edit rebuilt only the x87 shard and relinked an executable with the expected result. MSBuild sometimes relinks unchanged outputs under `TEMP` because its tracker omits the linker output there. The test still checks for zero recompiled objects in that location.
- A08 also passed in a clean native source snapshot on C:. The original x87 header edit rebuilt its runtime object and archive, refreshed the staged SDK, recompiled one generated consumer, and relinked. The original common runtime header edit rebuilt seven SDK objects, both dependent runtime archives, and 13 generated consumers before relinking. PE32 and Vulkan archives were unchanged, the linked fixture returned its expected results, and a final no-op left 72 tracked files untouched.
- A05's linked fixture passed 12 allocations through three named x86 ntdll imports, covering zero, page boundaries, and multi-page sizes. An oversized probe and two four-byte accesses across the no-access guest guard raised guest faults. Strict MSVC and ASan tests verified downward probe order, rejection without mutation, and retry. A separate native Win32 oracle confirmed expected ESP and continuation EAX for all four ntdll variants and observed the real Windows guard move down 98,304 bytes in each fresh thread.
- A07's new TLS fixture balanced its callback stack and left an SEH registration active. The linked runtime reported the fault at the callback-return sentinel with the expected ESP and EAX, before dispatching further callbacks, the process entry, or any import thunk.
- The guarded-stack build passed all 14 enabled Windows x64 CTest entries and 1,565 native/lifted edge cases. Linked startup, coverage and trap limits, Vulkan replay, and executable-write detection also passed.
- C17 passed precise guest stores and raw override writes, including clean traps for unsupported modified instructions in either path. The optimized tail fixture executed exactly four fallback instructions across two visits to the patched helper and preserved the surrounding generated dispatch.
- H43 added warnings-as-errors to eight owned native C++ test targets. All eight passed MSVC x64 `/W4 /WX`, including Vulkan replay and GPU shader tests with synchronization validation. Four portable test sources also passed strict Clang 21 syntax checks using the x86-64 Android target.
- H43 also applied warnings-as-errors to the standalone parity project. Both Win32 and x64 built cleanly, with 100,064 arithmetic results, 100,064 lift register/EFLAGS snapshots, and all 1,565 edge snapshots matching.

- A07 linked seven synthetic checks through Kernel32 and KernelBase using JSON and TOML manifests. They verified nested search, exact exception records and post-stdcall ESP, edited EAX, EIP and carry flag on resume, and distinct stops for unhandled and noncontinuable exceptions. The duplicate handler fixture rejected repeated normalized RVAs before emission.
- B09 matched 1,574 native Win32 and lifted x64 edge cases. The added cases covered observable deferred exceptions, stack and result commit behavior, and WAIT with no pending status. The runtime unit test confirmed that FNSTSW can observe an unmasked stack fault before WAIT delivers it.
- E30 matched an independent circular PCM model over 1,024 bursts with 482 wrapped writes, 15,401 frames and 57 seeks. Seeded DirectInput matched FIFO and device-state models over 128 bursts with 1,533 messages, 14 focus losses and 12 reacquisitions. Both suites passed strict MSVC x64 and AddressSanitizer and check output sentinel bytes. Each failure reports its seed and burst index.
- B11 added FCOM, FUCOM and SAHF lowering. The linked fixture matched 64 native Win32 compare/status/branch chains across ordered and unordered inputs, intervening calls, and overwritten AH. The standalone fixture matched 512 SAHF flag inputs with overflow set and clear, and the 1,574-case differential still passed.
- C18's linked startup fixture exercised FindResourceA/W, LoadResource, LockResource, SizeofResource, and LoadStringA. It matched numeric, case-insensitive named and UTF-16 decimal identifiers, preferred the neutral payload over a second language, and preserved the buffer guard when truncating a string. Missing names and truncated directory/string data returned distinct errors through GetLastError.
- D22 passed the guest registry API matrix. Enumeration returned immediate keys in case-insensitive ordinal order and kept the same names and indices after a JSON reload. Tests covered permission masks, short and read-only buffers, invalid parameters, output guards, end of enumeration, and hive and runtime isolation.
- D23's guest timing suite passed three consecutive Windows x64 runs. It checks both clock modes, real monotonic delay and timed waits, virtual wrap and fractional time, shared WinMM/performance-counter epochs, and timer-period limits. Virtual infinite Sleep without a scheduler is rejected without advancing the clock.
- F35 passed all four registered Win32 desktop CTests on the GTX 1080 Ti with synchronization validation enabled. Eight injected acquire/present status cases each rebuilt once and completed a fresh rotation through two or three slots. Real desktop resize, minimize, and restore tests presented 12 frames with each slot count. Present injection substitutes the reported status after the real Vulkan present call.
- F36 passed a full 71,680-pixel comparison of the shared Vulkan histogram recorder in colored and empty offscreen frames. The 11 enabled Vulkan CTests in the GPU verification build passed with synchronization validation, including desktop presentation and the unchanged replay hash. Live frame capture and inspection of RenderDoc labels remain open.
- E29 now supports buffered keyboard and relative mouse events through the guest DirectInput device calls. Strict MSVC tests verified FIFO order, peek and flush, overflow, both x86 record sizes, output guards, focus and reacquisition, and independent virtual exclusive requests. Modern replay verifies recorded writes, and a version 1 report reproduced the legacy unsupported result through the production replay reader. Gamepad input remains open.
- F32's fixed-function shader regression verified that unused texture factors and stage constants yield identical GLSL, while consumed constants and sampler coordinates still produce distinct source. The direct state test, offline shader compiler suite and GPU shader CTest passed. Pipeline object caching remains open.
- G39's linked coverage fixture verified frequency order across three workers, stable guest-address ordering for the two-way tie, and stop-before-dispatch at a six-thunk limit. The earlier lookup-miss and missing D3D import cases still passed.
- G38's linked replacement fixture raised a host access fault after 40 guest thunk calls. The report preserved the original exit code and native stop reason, the Windows fault code and access details, exact guest EIP, all GPRs and EFLAGS, the resolved symbol, and the last 32 guest calls. The bounded-step hang and lifted-fault regressions still passed.
- The final Windows x64 Release build passed all 20 enabled CTests with Khronos core and synchronization validation enabled. The linked startup/resources, guest SEH dispatch, native fault reporting, coverage and trap limits, and GPU replay fixtures passed. The separate executable write detection suite and all 1,574 native CPU differential cases passed.

The synthetic bring-up checks can be reproduced from the repository root. Configure a Windows x64 Release build with the PE32 analyzer and GPU tests enabled.

```powershell
$build = 'out/native-x64'
$tool = "$build/native/Release/x86recomp.exe"
ctest --test-dir $build -C Release --output-on-failure --no-tests=error
python -B tests/x86recomp_bringup_test.py $tool
python -B tests/x86recomp_seh_test.py $tool
python -B tests/x86recomp_coverage_test.py $tool
python -B tests/x86recomp_native_fault_test.py $tool
python -B tests/x86recomp_replay_test.py $tool --gpu
```

## Ticket evidence

| ID | State | Evidence or outstanding work |
| --- | --- | --- |
| A01 | Green | `pe32_cfg_test.py` passed synthetic exact-entry and successor fixtures and the compiled Win32 pilot. |
| A02 | Green | Exact CFG and linked dispatch tests passed for guarded indexed absolute pointers and register-indirect DWORD relative tables. Other relative patterns, such as register-base/LEA and byte/word offsets, remain unresolved. |
| A03 | Green | Unclaimed `.text` diagnostics, shared-tail deduplication, and x86/lifted ESP and return-address parity passed. Linked direct tails skip shard routing while retaining dispatch-limit and code-write guarantees. |
| A04 | Green | Native and lifted differential fixtures passed fixed and variadic cdecl, stdcall, fastcall, and thiscall argument placement, ECX/EDX, return values, and stack cleanup. The linked typed ABI fixtures also passed. |
| A05 | Green | Named x86 ntdll probes, unaligned and nested stack access, alignment, ordered page probing, state restoration, and guard faults passed. Unnamed or statically linked compiler helper recognition remains outside the named-import path. |
| A06 | Green | Repeated clean emission, JSON/TOML equivalence, bounded deterministic helpers, and collision checks passed. The large sharded fixture linked and ran with MSVC and with Clang-cl generated objects. |
| A07 | Partial, next | Linked fixtures verify frame registration, the TLS callback leak guard, and RaiseException search and context resume. Hardware and reentrant exception dispatch, unwinding, and try/except/finally ordering remain open. |
| A08 | Green | Clean builds and edits to an override, the packaged SDK, and the original SDK headers triggered the expected scoped compilation, archive refresh, and relink. Final no-op left 72 tracked files unchanged. |
| B09 | Partial | The 1,574 edge cases include x87 wrap, rounding, raw stack state and deferred masked/unmasked fault behavior. Full precision-control and exceptional arithmetic parity remain. |
| B10 | Queued | Implement guarded x87 run lowering and measure equivalent results. |
| B11 | Partial | Linked and native Win32 tests cover FCOM, FCOMP, FUCOM, FNSTSW, and SAHF through branches and intervening flag uses. Chain fusion and asynchronous interruption proof remain. |
| B12 | Partial | Edge tests pass defined flags for current integer and shift fixtures. Complete width, instruction, and divide fault coverage. |
| B13 | Queued | The context reserves SIMD state. Add instruction and MXCSR parity. |
| B14 | Queued | Add DF, repeat, overlap, and page-fault parity for string operations. |
| B15 | Partial | Seeded arithmetic inputs and field-level edge diffs pass. Mixed-instruction generation, minimization, and archival remain. |
| C16 | Partial | `pirates-pe32-loader` passes mapping tests. Verify full permission and 4 GiB boundary enforcement through runtime dispatch. |
| C17 | Green | Linked tests passed precise guest stores and host raw-write instrumentation, including unsupported-code traps, cross-page writes, and bounded fallback at a patched tail target while surrounding generated helpers still ran. |
| C18 | Green | Linked bring-up verifies ANSI and UTF-16 resource names, numeric identifiers, neutral language selection, resource handles, ANSI string truncation, and missing and malformed resource errors. |
| C19 | Partial | Linked bring-up verifies static TLS and process attach. Dynamic per-thread callbacks and DLL detach/error paths remain. |
| C20 | Queued | Audit allocation coverage and implement the guard-byte and guest-heap ownership cases. |
| D21 | Partial | Existing thunk tests exercise file operations. Complete case-insensitive enumeration, configured-root isolation, and link escape coverage. |
| D22 | Green | Guest registry open, query, set, enumeration, and close passed. The tests verified size negotiation, deterministic ordering after reload, and isolated hives and runtime instances. |
| D23 | Green | Guest timer tests cover both clock modes, real and zero delays, timed-out and signaled waits, timer-period limits, exact virtual advancement and DWORD wrap. Linked deterministic timer replay also passed. |
| D24 | Queued | Implement and verify the guest threading and wait lifetime semantics. |
| D25 | Partial | Win32 message and presentation tests pass. Verify full DPI, cursor, focus, and guest dispatch transitions. |
| E26 | Green | `pirates-pcm-resampling` passes all 1,024 scenarios and queued rate change, seek, and stop. `pirates-win32-media` passes the guest DirectSound and WinMM thunk checks. |
| E27 | Partial | Playback retirement and write cursors pass, as do automatic reopen simulations and silent endpoint playback. Physical disconnect/reopen and hardware overrun proof remain. |
| E28 | Green | The x86 guest multimedia test passes prepare/write/unprepare/reset, pause/restart, header completion, and all three partial-playback position units. |
| E29 | Partial | Immediate and buffered keyboard and relative mouse passed, including focus, overflow, virtual exclusive fallback, and modern and legacy replay. Gamepads remain. |
| E30 | Green | Seeded PCM wraps and DirectInput FIFO bursts match independent sample and device-state models. Guard checks and both ASan runs passed with reproducible seeds and burst indices. |
| F31 | Partial | Shader compiler tests and Vulkan pixel fixture pass for the supported subset. Complete model coverage and stage linkage. |
| F32 | Partial | Fixed-function GLSL normalizes unused color state. Direct equivalence and variation tests passed with offline shader compilation and GPU readback. Pipeline object caching and other state families remain. |
| F33 | Partial | Offscreen integer target and readback are verified. Guest depth/stencil, format conversions, and StretchRect remain. |
| F34 | Queued | Add dynamic staging and verify wrap and in-flight reuse. |
| F35 | Green | Desktop resize, minimize and restore passed with two and three slots. Eight injected acquire/present outcomes recovered with exactly one rebuild and complete slot rotation under synchronization validation. |
| F36 | Partial | The resize smoke verifies frame pacing. Offscreen comparisons verify that the shared overlay commands produce the expected pixels. Live capture and debug-label inspection remain open. |
| F37 | Green | Required Khronos and synchronization validation passed smoke, readback, replay, translated-shader rendering and desktop presentation. The injected-message test verified warning/error escalation. |
| G38 | Green | A linked host exception, lifted guest faults, and the dispatch step cutoff preserve stop reason, guest register and symbol context, and the bounded recent call history. |
| G39 | Partial | Synthetic coverage fixture passes trap limit, missing imports, lookup misses, and a D3D import blocker. The linked fixture verifies frequency ordering, address ties and pending-thunk priority. Dedicated render-state blockers remain. |
| G40 | Green | `x86recomp_manifest_test.py` passed JSON/TOML, function replacements, byte patches, jump overrides, labels, and selective rebuild checks. |
| G41 | Green | `x86recomp_replay_test.py --gpu` passed input/RNG/timer replay and mutated trace/frame rejection. |
| G42 | Green | `pirates-vulkan-replay-frame` passed exact RGBA, pinned hash, and changed-state checks. The GPU replay fixture and the CTest capture CLI check passed. |
| H43 | Partial | The native and standalone parity projects passed MSVC warnings-as-errors, and the portable test sources passed strict Clang syntax checks. A complete Linux build and removal of Vulkan aggregate warning exceptions remain. |
| H44 | Partial | MSVC x64 ASan passed the portable mixer, simulated WASAPI worker, x86 lift runtime, PE32 loader, Vulkan readback and replay. Clang-cl UBSan in trap mode passed the mixer and recovery suites. Complete the diagnostic UBSan matrix and broader live media coverage. |
| H45 | Partial | Native x64 Windows preset and GPU/desktop tests pass. Linux host WSI/audio implementation and execution proof remain. |
| H46 | Green | Manifest checks, real Windows x64 launch, and both opt-in preflight checks passed. Linux-format and signal behavior were exercised with fixtures on Windows. |

## External blockers

| Affects | Condition | Work that can continue |
| --- | --- | --- |
| H45 and Linux portions of H43/H44 | This Windows verification host has no installed WSL distro or local container runtime. A Linux runner is required for Linux execution proof. | Linux source and CI coverage can be developed here. Record the first actual Linux run separately. |
| E27 physical disconnect | The available endpoint can play silent samples. A controlled disconnect/reconnect was unavailable during this run. | Keep exercising cancellation and reopen against the simulated endpoint and verify on a dedicated endpoint when available. |
| H44 diagnostic UBSan | The local clang-cl toolchain ran audio tests in UBSan trap mode with vptr checks excluded. The diagnostic runtime failed to link because the installed libraries lack the `__coe_win::ContinueOnError` and `__coe_win::RawWrite` providers. | Retain trap-mode and MSVC ASan coverage. A matching diagnostic UBSan runtime is needed for the full sweep. |
| F36 RenderDoc inspection | A RenderDoc executable or installation was unavailable on this verification host. | The shared overlay passes offscreen pixel comparison. Inspect live capture labels on a RenderDoc-equipped host. |
| Native game boot and gameplay parity | Current linked and graphics proofs use synthetic inputs. | Continue generic compatibility, tooling, and runtime regressions with synthetic fixtures. |
