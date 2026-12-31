# Recompilation engineering backlog

Each ID matches the numbered engineering brief. [RECOMP_STATUS.md](RECOMP_STATUS.md) records the state, evidence, and blockers for each ticket. Mark a ticket green only when the evidence covers its verification criteria. Use original synthetic fixtures for native parity, bring-up, replay, and rendering. Keep local game inputs, generated guest code from local game binaries, and build products out of commits.

## Track A — Static analysis, CFG, and lifter

| ID | Ticket | Verification criteria |
| --- | --- | --- |
| A01 | Recursive descent and speculative prologue/epilogue discovery throughout `.text` | Recover exact entries and CFG edges for an entry point, export, direct callee, and unreferenced framed function. Reject prologue-like bytes inside instructions or detached data, and use epilogues as boundary evidence. |
| A02 | Recover indirect jumps and switch tables | Recover and compare the exact successor set for bounds-checked, scaled-index, relative-offset, and absolute pointer tables. Reject truncated tables and entries outside executable sections. |
| A03 | Prune dead blocks, isolate unreachable bytes, and optimize cross-function tail calls | Verify an unreachable opcode is absent from emitted code and remains identifiable in diagnostics. Compare native and lifted state through shared tails and cross-function jumps, including the return address and ESP. |
| A04 | Lower `__cdecl`, `__stdcall`, `__fastcall`, and `thiscall` | Compare arguments, return values, ECX/EDX, and caller/callee ESP against x86 fixtures. Include mixed register and stack arguments, a variadic call, and nested calls. |
| A05 | Handle unaligned stack access, `__chkstk`, stack probes, and dynamic `alloca` | Compare byte-level writes, stack alignment, probe steps, and return ESP across page boundaries. Test a guard-page fault and nesting with a dynamic allocation. |
| A06 | Tune code-generation shards and check deterministic symbol mangling | Generate twice from identical inputs and compare output hashes. Detect colliding normalized names, then build a large synthetic image with bounded shard sizes and capture build results on MSVC and Clang. |
| A07 | Register SEH frames and model unwinding and structured markers | Verify nested frame link/unlink against x86 FS state. Trigger a synthetic fault and check handler selection, unwind order, try/except/finally markers, and restored ESP. |
| A08 | Make the generated CMake graph incremental | Record compile inputs after no-op, one override edit, and one runtime header edit. Verify only dependents rebuild and all affected runtime libraries relink. |

## Track B — CPU, FPU, SIMD, and flag parity

| ID | Ticket | Verification criteria |
| --- | --- | --- |
| B09 | Model the 80-bit x87 stack, precision, rounding, status, and faults | Compare raw 80-bit registers, tags, TOP, control and status bits with an x86 CPU. Cover all precision/rounding modes, normal and exceptional values, wraparound, and masked/unmasked faults. |
| B10 | Optimize straight-line x87 runs in host locals | Compare optimized and unoptimized states at block exit and at every forced deoptimization or fault. Measure a representative synthetic run and verify write-back on traps and control-word changes. |
| B11 | Recognize x87 compare-to-branch flag chains | Compare branches and defined flags for FCOM, FCOMP, FUCOM, FNSTSW, and SAHF on ordered and unordered inputs. Keep flags correct when an intervening instruction consumes them or interrupts the chain. |
| B12 | Complete arithmetic EFLAGS parity | Cover ADD/SUB/ADC/SBB/INC/DEC/NEG/CMP/MUL/IMUL/DIV/IDIV, shifts, and rotates at every supported operand width. Compare CF, OF, SF, ZF, PF, and AF where defined, preserved flags, and divide faults. |
| B13 | Model MMX, SSE, SSE2, and MXCSR | Compare SIMD register and memory bits, MXCSR exceptions and rounding, signed zero, NaNs, denormals, DAZ/FTZ, and MMX/x87 aliasing on synthetic x86 fixtures. |
| B14 | Lower string operations with DF and safe bulk paths | Compare MOVS/STOS/CMPS/SCAS and repeat prefixes for both DF values, zero and large counts, overlap, early termination, and page-edge faults. Verify fast paths match scalar reference behavior. |
| B15 | Add seeded differential block fuzzing and failure reduction | Run reproducible randomized instruction sequences against an x86 oracle. Verify failure injection produces a minimized reproducer carrying the seed, input bytes, and field-level `GuestContext` diff with a replay command. |

## Track C — Guest memory, loader, and dynamic code

| ID | Ticket | Verification criteria |
| --- | --- | --- |
| C16 | Enforce guest address-space bounds, relocations, and permissions | Map a synthetic PE32 away from its preferred base and compare fixups. Exercise valid ranges and denied read/write/execute access at section boundaries and across the 4 GiB wrap. |
| C17 | Watch lifted code pages and invalidate stale dispatch | Write to synthetic lifted pages both through guest stores and the host instrumentation path. Verify affected entries invalidate, unaffected entries remain usable, and unsupported modified code yields a bounded, attributable trap. |
| C18 | Parse PE resources and expose Win32 resource thunks | Check FindResourceA/W, LoadResource, LockResource, SizeofResource, and LoadStringA against nested named and numeric resources, language variants, missing entries, and truncated resource tables. |
| C19 | Implement static/dynamic TLS and DLL lifecycle | Verify per-thread slot contents, callback order, process and thread attach/detach, and DllMain ordering including a failed attach. Use a synthetic image with observable callback markers. |
| C20 | Virtualize guest heaps and check guard bytes | Exercise HeapCreate/Alloc/ReAlloc/Free and GlobalAlloc/LocalAlloc, including alignment, zero-init, realloc failure, double free, heap ownership, and deterministic guard-byte corruption reporting. Compare first-fit addresses and arena bytes against the original allocator under append-heavy and fragmented workloads. |

## Track D — Win32, files, registry, and synchronization

| ID | Ticket | Verification criteria |
| --- | --- | --- |
| D21 | Virtualize case-insensitive file I/O beneath configured paths | Exercise CreateFileA/W, ReadFile, WriteFile, SetFilePointer, FindFirstFileA/NextFileA, and GetFileAttributesA over mixed-case paths. Verify valid file operations and deny writes outside the configured root, including link escape and traversal. |
| D22 | Sandbox registry reads, writes, enumeration, and persistence | Exercise RegOpenKeyExA, RegQueryValueExA, RegSetValueExA, RegEnumKeyExA, and RegCloseKey. Verify size negotiation, deterministic key ordering, JSON round trip, and isolation from the host registry. |
| D23 | Provide real and deterministic clock modes | Verify QueryPerformanceCounter/Frequency, timeGetTime, timeBeginPeriod, and Sleep for real monotonic time and exact deterministic advancement. Cover timeout/zero delays and 32-bit timer wrap. |
| D24 | Provide Win32 threading and synchronization with wait diagnostics | Exercise CreateThread, CreateEventA, CreateMutexA, CreateSemaphoreA, CriticalSection, and single/multiple waits. Verify CREATE_SUSPENDED, ResumeThread counts, waitable exit status, and shutdown with unresumed workers. Compare the CRT worker entry and return path against `_beginthreadex` with an x86 standard-call callback. Cover timeout, wait-any/all, ownership, abandoned mutexes, and a synthetic deadlock with useful diagnostics. |
| D25 | Complete windowing and the message pump | Verify create/dispatch/quit ordering, DPI change, signed coordinates, cursor clipping and release, focus loss, and Alt-Tab recovery on a real Windows desktop. |

## Track E — Multimedia and input

| ID | Ticket | Verification criteria |
| --- | --- | --- |
| E26 | Mix DirectSound and WinMM PCM | Verify 8/16-bit mono/stereo PCM, sub/equal/supra-48 kHz conversion, frequency changes, gain, stereo pan, looping and finite output against reference samples. Re-run guest DirectSound and WinMM tests at their public thunk entry points. For observed Miles calls, verify guest callback ownership, the shared voice pool, sandboxed WAV limits, concurrent stream lifetime, listener ownership and silence before playback. |
| E27 | Recover WASAPI output and maintain accurate cursors | Force empty and full endpoints, device invalidation, and reopen. Verify submitted versus retired cursor math, no queue corruption, and resumption on the new default endpoint. Record a hardware disconnect/reconnect and the corresponding simulated regressions. |
| E28 | Match waveOut job lifecycle | Verify prepare/write/unprepare/reset/position with x86 headers, back-to-back jobs, partial playback, invalid handles, pause/resume, and queue reset. Check flags and byte/sample/time positions. |
| E29 | Complete DirectInput8 input state and buffering | Test keyboard/mouse/gamepad polling, bounded buffered queues, acquire/unacquire, overflow, focus loss, and exclusive-mode fallback for multiple devices. Verify device enumeration class/type filtering, callback STOP, reentrant device queries and exact guest stack cleanup. Verify physical gamepad attachment and removal separately from the simulated transitions. |
| E30 | Stress deterministic headless audio and input | Run seeded wrapped locks, burst queue updates, and input bursts against independent models. Check exact output and queue order, guard bytes or sanitizers, and deterministic replay of any failure. |

## Track F — Vulkan 1.3 and shader translation

| ID | Ticket | Verification criteria |
| --- | --- | --- |
| F31 | Translate D3D shader models 1–3 and fixed-function texture stages | Validate SPIR-V for vertex/pixel fixtures across supported model versions and fixed-function combinations. Compare reference pixels, exercise stage linkage, and report unsupported tokens with offsets. Check that the advertised texture stage and sampler counts match the draw backend. Verify that writes through a managed texture level surface affect subsequent sampled pixels. |
| F32 | Cache pipelines by complete normalized state | Verify stable cache hit keys and that changing blend, depth/stencil, cull, bias, scissor, viewport, or sampler fields updates the appropriate key or dynamic state. Test create/reuse/evict behavior. Verify opposite cull windings and staged source-alpha blend factors across disable and re-enable in exact A8 and X8 readbacks. |
| F33 | Implement render targets, depth/stencil, blits, and conversions | Render synthetic color/depth targets and verify readback of nearest/linear StretchRect, clipping, format conversion, and depth/stencil results against expected pixels. |
| F34 | Stage dynamic vertex/index buffers with synchronization | Stress wrap, growth, reuse, and multi-frame writes. Verify GPU readback exactly matches source vertices and indices and the validation layer reports no hazards. |
| F35 | Recover swapchains and pace frames in flight | Exercise resize, minimize/restore, OUT_OF_DATE and SUBOPTIMAL with two and three slots. Verify continued presents and capture synchronization validation across error and recovery paths. |
| F36 | Expose frame cap, histogram overlay, and debug labels | Verify intervals respect an opt-in frame-rate cap and the overlay shows frame-time bins. Inspect a capture for labels on all passes, buffers, and draws with guest identity where available. |
| F37 | Run an error-free Vulkan validation-layer sweep | Run GPU smoke, readback, replay, legacy shaders, and desktop presentation with Khronos validation and synchronization validation. Prove the harness fails on injected warnings/errors and retain a zero-diagnostic result. |

## Track G — Diagnostics, bring-up, and regression

| ID | Ticket | Verification criteria |
| --- | --- | --- |
| G38 | Report guest crashes and hangs with context | Force a native exception, lifted fault, and bounded hang. Verify EIP, ESP, all GPRs, resolved name, and bounded recent calls are written without losing the original exit reason. |
| G39 | Rank bring-up blockers under a headless trap limit | Run a synthetic linked PE32 with missing IAT calls, lookup misses, and unhandled render states. Verify counts descending within priority, deterministic ties, distinct categories, and stop-before-dispatch at the configured trap limit. |
| G40 | Support JSON/TOML override manifests | Verify both formats, C++23 replacements, byte patches, table overrides, and symbol annotations. Reject conflicting overrides, and compare emitted changes and linked dispatch against synthetic expected results. |
| G41 | Record and replay input, RNG, and timers | Run a linked fixture that records those sources, replay it with the same outcome, and reject a mutated event, changed order, or incompatible frame expectation with the divergent sequence reported. |
| G42 | Run offscreen image and frame-hash comparison in CTest | Compare complete Vulkan readback against independently computed pixels and a pinned hash. Verify a changed state causes a mismatch and exercise deterministic replay comparison with Vulkan enabled. |

## Track H — Hardening, portability, and release

| ID | Ticket | Verification criteria |
| --- | --- | --- |
| H43 | Enable warnings-as-errors across runtime, lifter, and tests | Verify clean builds on MSVC and Clang or GCC with warnings fatal on owned C++ runtime/lifter/test targets. Keep any generated-shard suppressions local and documented. |
| H44 | Run ASan and UBSan on host-side code | Build the lifter, guest memory, media, and Vulkan host with requested sanitizers on supported toolchains. Run their synthetic tests and record zero diagnostics, with any unavailable combination recorded specifically. |
| H45 | Ship matching Windows and Linux native presets and host abstractions | Configure, build, and run both x64 presets. Verify native WSI resize/presentation and equivalent audio lifecycle/failure behavior on each OS using local or CI sessions. |
| H46 | Validate launch data, device features, and runtime settings before boot | Verify reproducible manifests and reject missing, changed, or escaping inputs. Gate Vulkan 1.3 feature checks and invalid runtime configs before guest boot, preserve version 1 manifests, and verify actual native launch and failing-probe paths. |

## Sequenced follow-on work

Queue these after the current numbered plan. Each entry tracks additional acceptance criteria for the related engineering ticket. The D: originals remain intact during the initial audit.

| ID | Work | Verification criteria |
| --- | --- | --- |
| Q01 | Audit the eight local D: changes | Compare all eight paths against main, classify each change and run clean and proposed isolated CTest builds. Record file hashes, regressions and the reconciliation outcome. |
| Q02 | Expand switch-table recovery (A02) | Assert exact successors for register-base and LEA-relative tables and byte or word offsets. Reject truncated tables and targets outside executable sections. |
| Q03 | Verify guest address and permission boundaries (C16) | Exercise reads, writes and execution at section boundaries and 4 GiB wrap. Require deterministic faults that identify the address and access kind. |
| Q04 | Complete guest TLS and DLL lifecycle (C19) | Use synthetic multi-callback PE32 fixtures to assert process and thread attach/detach order, slot lifetimes and rollback after failed attach. |
| Q05 | Optimize straight-line x87 runs (B10) | Compare optimized and ordinary execution state across exits, traps, exceptions and control-word changes. |
| Q06 | Fuse the x87 compare-to-branch chain (B11) | Compare direct and ordinary flags for supported chains, intervening readers and interruption or fault boundaries. |
| Q07 | Shrink mixed-instruction differential failures (B15) | Exercise seeded integer, branch, string and x87 sequences against a native x86 oracle. Save the minimized bytes, seed, context difference and replay command for an injected mismatch. |
| Q08 | Verify desktop focus and cursor confinement (D25) | Record DPI and signed multi-monitor geometry, focus loss, clip release and recovery after physical Alt-Tab. |
| Q09 | Verify live audio disconnect and overrun (E27) | Compare submitted and retired frame cursors across default-device switch, physical disconnect, teardown and forced overrun. |
| Q10 | Expose DirectInput enumeration and live device mapping (E29) | Check callback order, identity, hot-plug and exclusive fallback for physical devices and the existing buffered FIFO. |
| Q11 | Rank render-state gaps separately (G39) | Verify distinct counts and stable ties for render and sampler states, formats, shader instructions and unresolved imports. |
| Q12 | Finish fatal-warning builds on MSVC and Clang (H43) | Build and run lifter, runtime and Vulkan suites on both toolchains. Record any suppression local to a generated shard. |
| Q13 | Expand ASan and UBSan verification (H44) | Instrument CFG, lifter, runtime, media and Vulkan targets. Document third-party exclusions and capture clean retries for findings. |
| Q14 | Implement native Linux presentation and audio (H45) | Exercise a Linux Vulkan swapchain and buffered PipeWire or ALSA audio, including resize, input, close and underrun recovery. |
| Q15 | Verify campaign save round trips (D21, D22) | Compare saves across the two runtimes in both directions using local inputs confined to the virtual file and registry roots. |
| Q16 | Track PC hook signature work (G40) | Verify the generic manifest's guest addresses, calling conventions, arguments and returns with authored fixtures. Commercial mini-game recreation remains outside scope. |
| Q17 | Version the local console asset cache (H46) | Verify deterministic platform-neutral mesh, texture, animation, audio and UI metadata with synthetic fixtures and authorized local inputs where available. |
| Q18 | Verify iPadOS touch and controller input (H45, E29) | Test configurable controls, MFi/Bluetooth connect and disconnect, overlay visibility and guest buffered-input mapping on an Apple host. |
