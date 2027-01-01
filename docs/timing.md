# The game's time

Addresses are those of the GOG program at its own base. This is what its code does; only what is marked so was measured.

## Its clock

`0x4AAFD0` takes a frame's time from the performance counter: the seconds since the last frame in `0x8C84A0`, the same times the game's speed (`0x7260C0`) and at most 0.2 in `0x8C8498`, the sum in `0x8C84B0`. Whole milliseconds of both are in `0x8C8490` (the frame's, rounded down) and `0x8C8494` (the sum). Two switches of its command line record these times and play them back. The general timer is `timeGetTime` since the start (`0x8ED618`).

## Its frame

There is no common main loop. Each mode has its own, some fifty of them, and each calls `0x4D0CD0` for a frame: clock, scene graph, sound, drawing, Present.

| Loop | A frame lasts at least | What moves by frames |
| --- | --- | --- |
| sailing, `0x471E00` | 31 ms | the ships by the frame's whole milliseconds, in whole units; countdowns count frames (`0x8CA9D4`, `0x8CA994`) |
| the duel, `0x41B1D0` | 31 ms (120 ms with a debugging flag) | a step of the milliseconds since the last frame x 2/5, held between 5 and 20; what leads from one pose to the next counts frames |
| the battle on land, `0x438E30` | 30 ms | counts frames (`0x8CA96C`) |
| a scene of a town to walk in, `0x48C160` | 31 ms | not read |
| the battle at sea, `0x47A040` | 31 ms (100 ms with a debugging flag); measured: 32 | the clock's seconds and milliseconds |
| the tavern and the governor's (`0x4842F0`, `0x484BD0`) | 30 ms; measured: 30 | the milliseconds of `timeGetTime` |
| the dance, `0x415860` | 10 ms | not read |
| the others | no limit of their own | the clock's seconds and milliseconds: the sneaking, the pages |

The limits are loops that sleep 2 ms at a time until `timeGetTime` says so, in the middle of the loop's own function. The tavern's and the dance's only ask, without a Sleep, which kept a processor busy all the time: `polled_tick_count` (`host/win32_kernel.cpp`) sleeps until the next millisecond for a loop that has had the same answer 200 times in a row.

## The frame rate option

* **Original**: the game's own pace, sixty a second at most, and the display's where vsync is on.
* **60, the display's, a limit of your own**: a frame waits for its time after it is shown (`pace` in `host/shell.cpp`). It is the modes without a limit of their own that follow it up to the rate asked for.
* **Unlimited**: no wait.

The five loops with a limit stay at about 32 frames a second with every setting. Their work goes by frames, so a shorter wait would speed the game up: at 60 frames a second the duel's step would be a tenth too short by its rounding while what counts frames ran twice as fast, and above 80 its least step would be too long. Pictures are made between their steps instead.

Some work goes by the frame's whole milliseconds (`0x425600`, `0x46F860`, `0x471E00`) and loses the rest: 3% at 32 frames a second, all of it past 1000. With another setting than "Original" the rest is carried to the next frame, so this work keeps its speed at any rate.

## The player's own speeds

`[play]` in `pirates.ini` (the menu's Play page, `host/comfort.cpp`) gives sailing, battles at sea, duels, battles on land and sneaking a speed of their own, 25% to 400%. The time the game asks for (`timeGetTime`, the performance counter) then goes as much faster or slower while that loop runs (`set_game_speed`), its sleeps don't: the steps are the same ones, and there are more or fewer of them in a second. The loop is known by where it asks for the time, and a picture without such a question ends it. A dance has no speed: it goes by its music.

Two things go by the picture and not by the time. The map (`0x4461C0`) moves by a fixed amount with each at its edges, so it gets sixty a second at most. In the dance the camera's distance and a partner's stumble do (`0x417B59`, `0x417ECA`); with another frame rate than "Original" they are moved by the time passed (`host/scenes.cpp`). The governor's half second of sleep after his map (`0x40D9F2`) is left out.

## Between two steps

With a frame rate setting above the steps' own, the loops with a limit show more pictures than they make steps (`host/between.hpp`, `host/between_clock.hpp`, `wait_for_step` in `host/d3d9_game.cpp`). Their steps, waits and countdowns stay as they are. With "Original" nothing of this runs, unless the player made the game so fast that its steps come faster than sixty a second: shown one by one they would hold it back.

- While such a loop runs, the draws and clears of a step are kept, with copies of the constants and of vertices that change, and not drawn. A picture is the last step's draws with numbers between its own and the step before's. A picture due in the loop's wait is made there, on the game's thread, which has nothing else to do. One due as the game draws its next step is drawn on a thread of its own (`host/aside.hpp`) while the game goes on, FSR 3's part and its handing over to the graphics card included. So is one that is due as a step begins, where the steps and a picture take more than a quarter of their time, and one that the rest of the wait is too short for. The game's thread shows it at the first draw after it is done, in its next wait, or before anything else is shown; whatever needs the renderer or the presenter meanwhile (a new texture, a setting, the step's end) waits for it. With texture packs, on two processor cores or fewer and for the one picture that changes the render resolution it is drawn on the game's thread too; there one that wouldn't be done by the end of the step is put off. Any other sleep of the game's in such a step is used the same way: a frame has one of 20 ms while there is something to load (`0x4D147F`). A picture that comes late isn't followed by another at once: the next is due in step with those before.
- A step done sooner than those before it is there before its time. The pictures go on evenly, up to 0.3 of a step back on the same way, and don't stand until then.
- What is shown trails the game by about one step. Input is read when the game reads it. The F1 menu and the overlay are drawn with every picture.
- A draw's partner in the step before is the one of the same engine object (found among the arguments on the game's stack), vertex program and number of vertices. Worlds and cameras are mixed; the fixed function's matrices are made anew from them, with what turns turned on by a part of the way (`host/turning.hpp`), so that it keeps its size; a turn of more than 120 degrees in a step, which has no way to tell, stands as it ends, in the place between. So do a vertex shader's matrix, once it is known, and the corners of particles. Other shader constants are mixed register by register.
- Vertices the game writes anew are mixed where they have moved a little against the object's size, particles quad by quad, and the 2D only where it has moved as one piece with the same characters.
- Without a partner, or after a jump, a draw stands where the last step has it, seen by the camera between (the same camera in whichever of its images the game draws the picture). Where a vertex shader keeps its matrix is learned from its constants, each row to the rounding of floats: looser, water and light constants pass for one. After a cut nothing is mixed. Something that reads a picture back during a step has all of it drawn at once, and the next 60 frames are drawn as they come.
- FSR 3 takes each of these pictures as the next one after the last shown, with the motion between the two. Its frame generation makes none while they are drawn (graphics.md).
- The tavern's, the governor's and the dance's loops don't sleep: their pictures are made in the first question for the time after a step, up to a millisecond before the step is over (`kPolledWaits`, `step_asked`). The dance's steps of 10 ms have some above 100 pictures a second only.
- Colours of vertices (fades, smoke) are mixed too. A name over troops, which the game puts at whole units of its 2D, stands between them where the picture has the pixels (`HudLayout::label`).
- The loops are known by where they ask for the time (`kStepWaits` in `game_addresses.hpp`).

`--virtual-time --state-log FILE` writes a hash of the game's variables for each of its frames, and of all its memory for every 25th. With a limit of 30 (no pictures between) and of 120 the files are the same for sailing, the duel, the battle on land and the town. `--virtual-rate 120` and a script's `shot=name*16` give pictures in a row; `--times` says how many pictures there were and what they cost.
