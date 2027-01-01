# The recompiler and the runtime under the game

`qilin` translates `Pirates!.exe` and the libraries it needs from 32-bit x86 to C++ once, on the player's own
computer, from the player's own copy. The C++ is compiled with the runtime into `qilin_run`. There is no interpreter,
no JIT and no emulator in the product, and nothing generated from the game is ever part of this repository.

The recompiler, the lifted code's rules (`recomp/runtime/guest.hpp`) and the runtime's core come from
GBTGhoulies--QilinRecomp and SimsponsRoadRage--QilinRecomp. What is different here: a Windows program in place of an
Xbox one, more than one module, Windows' objects in the scheduler, and C++ and structured exceptions.

## Building it

    cmake -B build -G Ninja
    cmake --build build --target qilin
    build/qilin lift "<the game's folder>" --out gen
    cmake -B build -DQILIN_GEN_DIR=$PWD/gen
    cmake --build build --target qilin_run
    build/qilin_run "<the game's folder>"

| Option | Default | |
|---|---|---|
| `QILIN_GEN_DIR` | empty | `qilin lift`'s output, for `qilin_run` |
| `QILIN_WERROR` | OFF | warnings are errors in our own code |
| `QILIN_CHECKED_MEMORY` | OFF | checks the bounds of every guest access |
| `PIRATES_NATIVE` | ON | `native/`: the renderer, and the earlier tools |
| `PIRATES_COMPATIBILITY_LAUNCHER` | OFF | the earlier 32-bit launcher (`src/`), which needs a 32-bit compiler |

## The modules

`recomp/src/image.cpp` reads a PE32 file: sections, imports with their names or ordinals, exports, relocations,
thread-local storage, resources, the security cookie and the registered exception handlers. A malformed file is refused
with the reason. `recomp/src/game.hpp` names every supported module by SHA-256 and gives the address it is lifted for:

| Module | Base | |
|---|---|---|
| `Pirates!.exe` | `0x00400000` | the program; it has no relocations |
| `binkw32.dll` | `0x18000000` | the videos |

A further library is one more entry there. All of them become one table of functions, and a call from one to another
goes through the import table as on Windows. `host/load.cpp` puts the modules into guest memory, fills their import
tables and runs the libraries' `DllMain`.

## Guest memory and natives

The guest's 4 GB are reserved in one piece, and a page that isn't the guest's faults: a null pointer, an address above
2 GB. The stop names the address and the guest's calls (`host/crash.cpp`). An access at a register plus a small displacement
(below 32 KB either way) is added in 64 bits, so that the host's compiler folds it into the access; 64 KB before the 4 GB
and after them are reserved with them, for the sums that would have wrapped.

`esp` is a local variable that pushes and pops don't move: what it is behind is known at each instruction when the code is
translated, and becomes a displacement (`rt::st32(m, esp, -0x8, ...)`). The host's compiler sees the pushed arguments and
the frame's variables as constant offsets from one pointer. The local is set again after a call not proven to move `esp`
by a known amount, and by anything that does more to `esp` than move it by a constant (`FnEmitter::sp_step`).

What the game imports is registered by module and name:

    register_import("kernel32.dll", "CreateFileA", create_file);      // or by ordinal
    register_import_data("msvcr71.dll", "_acmdln", 4, init);          // a variable
    uint32_t at = native_callback("IDirect3D9::Release", release);    // an address for a COM method or a callback
    uint32_t table = native_vtable(c, methods, count);

Natives have guest addresses from `0xF0000000` to `0xF1000000`, and a call there reaches the host function. They read
their arguments with `arg(c, i)` and return with `ret(c, value, argument_bytes)`. `call_guest` is the way back: window
procedures, `qsort`'s comparison, `atexit`, threads and enumerations. An import nobody has registered gets an address
too, and a call to it ends the run naming the module, the function and the caller.

The game maps its eight archives of 100 MB. Their views are the host's own read-only mappings (`map_guest_file`), in a
part of the address space kept for them (`kViewsLo`); `VirtualQuery` doesn't know them. Other files' views are copies.

## The processor

`cpuid` answers as a Pentium III: MMX and SSE, neither SSE2 nor 3DNow!. The game's own code needs no more, and
Direct3DX chooses its SSE routines by it. The 83 3DNow! and 2 SSE2 routines are therefore not lifted; each is listed in
`not_lifted.txt` with its reason, and would stop the game by name. `rdtsc` counts at 1 GHz by the runtime's clock.

The approximations `rcpss`, `rcpps`, `rsqrtss` and `rsqrtps` are the correctly rounded quotient on every computer. Real
processors differ there from one maker to the next.

### The x87's precision

The game's x87 doesn't run at the full 64 bits, and the lifted code follows the control word:

* Direct3D's device is made without `D3DCREATE_FPU_PRESERVE` (flags 0x24 at `0x5C6144`), so Direct3D sets the thread to
  24 bits, rounding to nearest. Nearly all of the game runs so; it even logs the setting (`0x4D2C7E`).
* Before that, and on other threads, it is 53 bits (`_controlfp(0x10000, 0x30000)` at `0x5F0F20`).
* Direct3DX converts pixels with rounding towards zero (`or eax, 0xC00`, `fldcw`), and asks for 64 bits in three places
  (`0x60DCE7`, `0x6466EF`, `0x64688C`), putting the old setting back after.

An x87 register is a `double` here. At 24 and 53 bits, in all four roundings, `+ - * /` and `fsqrt` then give what the
processor gives, bit for bit, as do the stores, the integer stores, the compares, `frndint`, `fscale` and `fprem`.
Three things differ: at 64 bits a result is rounded to 53; a result outside a double's range (below 1e-308) becomes
zero, subnormal or infinite; and the transcendentals are the nearest double, where the processor gives 64 bits by its
own reduction (stored as a float, the two agreed in every case tried).

`tools/check/x87/hardware.cpp` compares all this with the x87 of the computer it runs on; `--write` and `--read` carry
the answers to compilers and processors that have none to ask.

The game runs Direct3D's way, with the x87 set to round to 24 bits. Straight stretches of x87 code with four
operations or more are lifted twice: in plain `float`s, and as everywhere else. The first is taken when the control word
says 24 bits and to the nearest; where a result is neither an ordinary `float` nor an exact zero, it goes over to the
second at that instruction. A sum that goes on into the next operation isn't tested by itself, as what has left the
range of a `float` upwards stays so: if the next test fails, the second copy goes on from the first sum not yet tested
(`FnEmitter::Single::retreat`). Both give the same bits (`qilin_tests` compares them on 400,000 operations, the differential
test on the game's functions).

A branch on floats is `fcom`, `fnstsw ax`, `test ah, n` and a jump. The lifted code compares the two operands for the
jump (`plan_compares`) and makes the status word beside it without a branch.

Two loops are helped by hand, except in virtual time, where each round counts. The search of a list for a pair of 16-bit
numbers (a shadow's edges, `0x50DED8`) passes over eight entries at a time first (`rt::skip_pairs`). The walk to where a
place belongs in the list of a search for the cheapest way (a ship's over the map, `0x503215`) begins at a place known to
lie before it (`rt::skip_cheaper`); the game's own loop goes on from there, so that the list is the same.

## Exceptions and `setjmp`

A caught C++ exception, an `__except` block and `longjmp` go on in the middle of a function further out. The 29
functions that can happen to are lifted as *resumable* (`guest_unwind.hpp`): the addresses where they can go on have
entries of their own, and the host's stack is unwound to the function first. The others pay nothing.

## Threads

One guest thread runs at a time, as on the single processor the game was written for, each on a host thread of its own
but for one kind: the game makes a thread for each file of a scene, over a hundred, and waits for it at once. Such a
thread runs on the waiting one's host thread, and the others reuse the host threads of those that are over.
`host/sched.cpp` has Windows' events, mutexes, semaphores, threads and APCs, priorities with their boost, and quanta of
20 ms. Lifted loops look at one flag to give way. With `--virtual-time` the clock moves only as the game works, so a run
takes the same course every time.

## Tests

| | |
|---|---|
| `qilin_tests`, `qilin_tool_*` | the recompiler, on a small program the tests make |
| `qilin_lifted_tests` | that program lifted, compiled and run by every compiler |
| `qilin_sched_test`, `qilin_sched_virtual_test` | the scheduler, in real and in virtual time |
| `qilin_bink_check` (by hand) | the lifted video library against the original's pictures |
| `tools/difftest/difftest.py` (by hand) | every lifted function against the original's code, under Unicorn |

The last two need the game. The differential test is built from a copy of the lifted code whose branches ask it where
to go (`hooks.py` lists the places; the game's own build never sees the copy), in a build folder of its own:

    python tools/difftest/hooks.py gen gen-hooked
    cmake -S . -B build-dt -G Ninja -DCMAKE_BUILD_TYPE=Release -DQILIN_GEN_DIR=$PWD/gen-hooked
    cmake --build build-dt --target qilin qilin_difftest
    python tools/difftest/difftest.py --qilin build-dt/qilin --game "<folder>" --lib build-dt/qilin_difftest.dll \
        --gen gen-hooked --work dt --jobs 3 --seconds 240   # again, until it has done every chunk; then --round 1, 2,
                                                            # then --force --round 3, 4 ...; and all of it with
                                                            # --module binkw32.dll and another --work

A trial starts the original (in Unicorn) and the lifted function from the same made-up state: memory comes to be as
the original touches it, arguments and registers point to made-up objects, some with a virtual table of the program's,
and a word the code is about to compare may hold what it is compared with. Calls are answered the same way on both
sides, and in every fourth trial the callee runs instead. Then the registers, the x87's stack, tags and control word,
the xmm and MMX registers and every page either could have written are compared. Only a trial both sides finish
counts.

`--work` holds one small file for each chunk of functions, written by a process of its own, so a run can be stopped or
cut short (`--seconds`) and gone on with. Each later round works on the functions that still have instructions no
matching trial ran, from the trials that got furthest. (Do the ordinary rounds before the forced ones.) `report.txt`
there lists those instructions' forms and functions. `--replay` runs one trial again, by the name the report gives it;
`--memory` and `--accesses` show more of it.

The library is compiled with checks the game's own build doesn't have, so the host compiler may make other code of it:
MSVC's SSA optimizer compiled a function wrongly in the game alone (`QILIN_LIFTED_MSVC`, `recomp.cmake`). After a change
to the lifter, compare whole scenes too, by `--state-log` and `--shots` in virtual time, with each compiler.

With `--force` a trial goes where instructions still lack `--want` trials (3), whatever its data says. At every
conditional jump and jump table the original's condition is noted first, then both sides are sent the same way; the
lifted code's own condition at the same place has to be the same, or the trial fails. A repeated `movs` or `stos` with a
huge count gets a small one on both sides, and a division that would fault is left out on both (and not counted as run).
Such a trial compares each instruction as strictly as any other, but its state may be one the game never gets into, so
the report says apart how much ran without a forced jump. It also says how much ran in a trial whose function returned,
the x87's instructions at each precision, the conditions seen both true and false, and the flags that something read.
`*` in its list marks code no way leads to from the function's entry: behind a call that never returns, for one.

What Unicorn itself does otherwise than a processor is put right in `engine.cpp` (the flags over `rep movs`, `fcomi`,
the transcendentals and others); a trial it can't be put right for is a *quirk* and counts for nothing.

--trials 3 --variants 1 --jobs 3 --fn-seconds 2     # and with --module binkw32.dll

## Where the time goes

- `--times` prints, every 250 frames, a frame's time, the part the game's thread computed, the part in Direct3D, the
  graphics card's time for drawing and for showing, and the memory of both. A frame over 50 ms gets a line of its own
  with what it loaded (files, programs, pipelines, pictures), and the end a line with their number, their sum, the
  longest, and when the first picture came.
- `QILIN_START_STEPS=1` prints how long each step of the start took.
- `QILIN_PROFILE=FILE` (Windows) samples the game's thread and writes its hottest functions, those of the slowest frames,
  each frame's time (`FILE.frames.csv`) and the stacks (`FILE.folded`). `QILIN_PROFILE_START=1` begins as soon as
  the graphics device is made.
- A scene that loads waits for its files. `host/read_ahead.hpp` reads a folder's small files as soon as the game opens
  the first of them, and the last 32 files closed stay open (`host/win32_files.cpp`). Pipelines of earlier runs are made
  on up to four threads at the start; a vertex stream's stride isn't part of one.
- The threads of the game's own that load a map nap 30 to 100 ms between rounds, and the game waits for them in sleeps of
  10 and 40 ms: a third to half of a scene's change. `host/win32_kernel.cpp` (`land_wait`, `queue_wait`) ends the nap of
  the one waited for and looks each millisecond. Only in real time: `--virtual-time` keeps the game's own sleeps, so
  look for waits like these without it. The 1.4 s before the sea are the game's (`0x42C4E0` shows a picture that long,
  or until a key).
- Most of a frame is waiting: every mode limits itself (`timing.md`). `kBusyFunctions` (`game.hpp`) lists the functions
  that run in most frames; they are written first, so that they lie together in the program.
