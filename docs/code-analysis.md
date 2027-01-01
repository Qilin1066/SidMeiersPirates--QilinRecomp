# The code of Pirates!.exe and binkw32.dll

How `qilin` accounts for the code of the one supported release (GOG; `recomp/src/build.hpp` has its SHA-256). Every
address the analysis needs is in `recomp/src/game.hpp`; `qilin lift` stops if one of them no longer fits.

## The numbers

| | Pirates!.exe | binkw32.dll |
|---|---|---|
| functions lifted | 10,898 | 645 |
| functions not lifted, with the reason | 85 | 0 |
| bytes of code nobody can account for | 0 | 0 |

`qilin coverage` counts every byte of the code regions as an instruction, a jump table, data or padding, and ends with
an error while one is left over:

| Region of Pirates!.exe | Code | Tables | Padding |
|---|---|---|---|
| the game and its engine | 1,953,937 | 15,596 | 60,193 |
| the C runtime's glue | 1,780 | 0 | 18 |
| Direct3DX 9, with libpng, zlib and a JPEG library | 809,605 | 7,302 | 2,913 |
| exception handlers | 2,894 | 0 | 946 |
| static initialisers | 18,820 | 0 | 4,598 |

## How functions are found

From the entry point, calls and jumps, addresses in the data, exception tables and callbacks, until nothing new turns
up. Where the compiler aligned its functions, an address off the grid isn't taken for one. `qilin suspects` lists the
calls whose targets look unlike functions: 2, both kept.

430 jump tables are read, 413 of them bounded by a comparison and 13 by the range of their index; 4 are bounded by
their own contents. Two switches index their byte tables from before the table's start, and game.hpp names those.

## Exceptions

* C++: 102 `FuncInfo` tables, 167 clean-up funclets, 14 places where a catch goes on.
* `__try`: 9 scope tables, and the helpers `__SEH_prolog`, `__SEH_epilog` and `_EH_prolog`, which return with another
  stack frame than they were called with (`stack_glue`).
* `_setjmp3`: libpng and the JPEG library in Direct3DX.

## Against the original

* The differential test (`tools/difftest`: rounds 0 to 2, then three that force their way), counting only trials that
  both sides finished with the same registers, flags, x87, MMX and SSE state, memory and conditions at every jump:

  | | `Pirates!.exe` | `binkw32.dll` |
  |---|---|---|
  | lifted instructions that ran in one | 909,490 of 909,496 | 60,860 of 60,860 |
  | ... in three or more, with other values | 909,490 | 60,860 |
  | ... in eight or more | 907,672 (99.8 %) | 60,860 |
  | ... without a forced jump in the trial | 766,213 (84.2 %) | 56,012 (92.0 %) |
  | ... in a trial whose function returned | 909,211 (99.97 %) | 60,734 (99.8 %) |
  | functions with a finished trial of their own | 10,897 of 10,898 | 645 of 645 |
  | instruction forms | 419 of 419 | 254 of 254 |
  | x87 instructions at 24 bits, at 53 bits | 64,813 and 64,816 of 64,816 | all 3,800 at both |
  | instructions whose flags are read, and were | 86,363 of 86,365 | 3,248 of 3,248 |
  | conditional jumps both true and false by themselves | 86.6 % | 87.1 % |
  | mismatches | 0 | 0 |

  Six instructions of the exe ran in none, and none of them can: `0x694261`, `0x694265`, `0x69462C`, `0x694630` and
  `0x69480F` follow calls of libpng's error function, which ends in `longjmp`, and no jump leads to them; `0x5D9118`
  divides by a register that was just set to zero. `0x5C5720` has no finished trial of its own; its instructions ran in
  other functions' trials.

  A trial with a forced jump compares each instruction like any other, but the game may never get into its state. Calls
  and imports are answered with the same made-up results on both sides, so what a callee does is compared in its own
  trials, not through its callers. The 85 functions that aren't lifted aren't in the count.
* Another decoder (Capstone) reads all 978,199 reachable instructions of both modules with the same lengths.
* The lifted Bink library gives the original's pictures: three videos, compared by SHA-256 at frames 75, 135 and 250.

## The processor's variants

Direct3DX fills a table of routines by the processor (`0x653CD7` asks, `0x653DBD` fills). The 3DNow! set needs both MMX
and 3DNow!, the SSE set SSE. `rt::cpuid` reports MMX and SSE, so the SSE set is the one used. The Bink library looks at
`cpuid` as well, at `0x1800125E`, and uses MMX.

## Imports

348 imports from 13 libraries: kernel32 87, user32 33, gdi32 2, advapi32 6, shell32 3, ole32 4, oleaut32 3 (by
ordinal), version 3, winmm 8, mss32 71, binkw32 10, msvcp71 5, msvcr71 113. Direct3D 9 isn't among them: the game loads
`d3d9.dll` by name and asks for `Direct3DCreate9`.

binkw32.dll imports 20 more functions that the host doesn't have: ten of gdi32's for bitmaps, user32's
`ChangeDisplaySettingsA` and nine `waveOut` functions. The game can't reach any of them. It imports ten of the library's 56
exports (`BinkOpen`, `BinkClose`, `BinkDoFrame`, `BinkNextFrame`, `BinkWait`, `BinkCopyToBuffer`, `BinkGetError`,
`BinkSetVolume`, `BinkSetSoundSystem` and `BinkOpenDirectSound`), and no code reachable from those or from the library's
entry refers to one of the 20, with every code address in an operand or in data that is referred to counted as a call.
Walked the same way from all 56 exports, all 20 are reached: they belong to `BinkBufferOpen` and its kind and to
`BinkOpenWaveOut`.

## The modes behind the main menu

The main menu's choices go through a table of bytes at `0x7253C0` (the line chosen) to a switch at `0x42BBC1`. Six of its
cases are not on the menu but are still whole, each with menus of its own: the developers' way into single scenes.

| Case | Starts |
|---|---|
| 1 | a sword fight: stage, time of day, difficulty, opponent |
| 2 | sneaking ("Escape From Cartagena Prison"), in or out of a town |
| 3 | a sea battle ("Ship Battle Simulator") |
| 4 | a dance |
| 5 | a land battle with 200 men |
| 9 | the Piracopedia |

A script can use them: `poke=7253C0:01` at the main menu makes "Play Sid Meier's Pirates!" start case 1.
`DebugKeys = 1` under `[User Settings]` in `Config.ini` turns on the keys Ctrl+A, C, D, E, F, O, S and V, which show frame
rate, memory and triangle counts and reload data; there is no cheat among them.

Numbers of the game's that bring a scene about sooner, for `poke=` and `peek=`:

| Address | What it is |
|---|---|
| `0x85A150` | the career's time, 6000 to a month. Set while a game loads it makes "Divide the Plunder" possible, which needs 6 months for an apprentice and 2 otherwise |
| `0x8BC46C`, `0x8BC470` | in a sea battle: where the player's ship is |
| `0x8BD70C`, `0x8BD710` | ... and the enemy's. The player's place there means boarding |
| `0x8BD720`, `0x8BD724` | the enemy's guns and crew |
| `0x8BD730`, `0x8BD734` | the damage to the enemy's hull (enough of it sinks her) and sails (and she gives up) |
| `0x869A78` | 16 bits for each nation: how it takes the player. At -20 its towns open fire, and offer to be attacked |
| `0x869A88` | 2 bytes for each nation: the player's rank with it |
| `0x869AB0`, `0x869AB4` | the crew, and the gold |
| `0x869A76` (and the time at `0x85A158`) | how content the crew is: very low (`1E`) and it mutinies or deserts |
| `0x869B1A` | the months since the plunder was last divided |
| `0x869B2E` | the clothes and things worn |
| `0x85A270` and on, `0x85A500`, `0x85A648` | the maps to a treasure, the lost cities and Montalban's hideout; `0x85A3B8` to relatives, `0x869B1C` which of them is next |
| `0x876CFC`, `0x876CF8` | on foot: the tile the party is on |
| `0x860B60` | the towns, `0x20` bytes each |
| `0x8CA974` | the balance of a battle on land: `D0070000` is won, `30F8FFFF` lost |
| `0x8C23C4`, `0x8C23C8` | sneaking: the player's place, Y and X by 1000; the way out's tile is at `0x8C2D10`, `0x8C2D14` |
| `0x8C06CC` | sneaking: the alarm. Above 1000 the player is caught |
| `0x85A140`, `0x85A158` | the years of the career, and the difficulty (0 is apprentice). 30 years (`1E000000`) make the next division of the plunder the last: the player retires |
| `0x8142F8` | the ships, `0x45C` bytes each: the player's flagship, seven more of the fleet, then the others. `+6` the mission (a word), `+0xC` and `+0x10` the place, `+0x28` the men, `+0x58` flags (`0x2400`: a villain is aboard). `0x869AD0` counts the fleet, `0x8B9988` is the nearest ship's number |
| `0x85A970` | the missions, `0x20` bytes each: `+0xC` the ship, `+0x14` the kind (`28h` a villain at sea), `+0x1C` the villain's record, of `0x24` bytes from `0x861B7C` |
| `0x85BF78` | the governors' daughters, `0x94` bytes a town: a word for how far it has come (7: she may be asked for her hand, 5: she was abducted), a word for the romance, a word for the visits |
| `0x8CA92C` | the skill chosen: 0 fencing (the opponent one step weaker), 1 gunnery (how near the aim must be, a step easier), 2 navigation (half the difficulty's loss against the wind, so nothing for an apprentice), 3 medicine (slower ageing), 4 wit and charm (the rank a governor's daughter asks for is `beauty + 2`, and `2 * beauty + 2` without it; and the dance). 4 was seen in play, the others read in the code |
| `0x85A270`, `0x85A2B0` | the tile of the treasure on the map bought from a tavern's traveller (`0x85A380` the pieces missing, `0x85A384` whose it is). He sells one in about every second talk, to who has the gold; bit 3 of `0x72C650` is that he was talked to on this visit. The party digs when it stands still on the tile |
| `0x43E550` | the Fleet Status page. One left click on a ship's row makes her the flagship, at sea and from "Change flagship" when attacking; in a town the page is opened with its argument 0 and only renames |
