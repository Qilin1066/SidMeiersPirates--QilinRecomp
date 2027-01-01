# The controls

The original plays with the keyboard and the mouse; its controller support was left switched off. The keyboard and the mouse reach the game with the keys of its own `KeyMap.ini`; a copy of that file in the player's `documents/My Games/Pirates` folder is the game's to read, as before. A controller presses those same keys, so it works wherever the keys do. Every control can be given other keys under Controls in the F1 menu (`pirates.ini`, `[keys]`).

A control left at its default follows the scene: the port sees which keys the game is asking for (`kKeysFor` in `recomp/src/game_addresses.hpp`) and presses the one that fits.

| Controller | Everywhere else | Sailing | Ship battle | Sword fight | Dance | Land battle | Sneaking | Menus, stories |
|---|---|---|---|---|---|---|---|---|
| Left stick | keypad 8, 2, 4, 6 | turn, sails | turn, sails | jump, duck, thrust, taunt | the steps | all eight ways | walk | choose; held, it comes again |
| D-pad | the same | turn, sails | turn, sails | the same | the steps | all eight ways | walk | choose |
| A | keypad 5 and F | attack | fire | parry | | fire (F) | run (Shift) | Return; a click once the stick has moved the pointer |
| X | keypad 7 | pause | chain shot | chop | a turn | rest (Space) | | the page before |
| Y | keypad 9 | view | view | thrust | a turn | view (V) | | the page after |
| LB | keypad 1 | status | grape shot | slash | a turn | the next unit (N) | | scroll up |
| RB | keypad 3 | map | round shot | taunt | a turn | the next target (Tab) | | scroll down |
| Left stick pressed | left Shift | further off | further off | | | | run | |
| Right stick pressed | V | nearer | nearer | | | view | | |
| Back | Tab | telescope | | | | the next target | | |
| Start | Return | pause | pause | pause | pause | pause | pause | Return |
| B | Escape | | | | | | | back |
| Right stick | the pointer | | | | | | | |
| A PlayStation controller's touchpad | the pointer; pressed, the left mouse button | | | | | | | |
| RT, LT | left and right mouse button | | | | | | | |

**The buttons follow the scene** off (`scene_buttons` in `[controls]`) gives every control its first column everywhere. The Controls page lists what every button does in each part of the game, and the controls drawn on the screen say it on themselves. Two more boxes there swap A with B and X with Y, as their letters are on a Nintendo controller, and the two sticks.

- **The helm** (`stick_helm`, off by default): at sea and in ship battles the left stick pushed a third of the way turns the ship gently, and pushed over turns it hard. It is the original's own controller steering, which the port gives the stick's place.
- **Rumble**: in ship battles the game itself says how strongly a controller should shake, for its own broadsides and the hits it takes (`win::motors`). It goes to the controller last used, or to a phone's motor.
- **The pointer**: while a controller moves it the port draws it, in the game's own shape; the mouse's stays where it is, and goes away meanwhile.

Without a number pad, the digits 1 to 9 are its keys in every scene that is played, and so are the letters Q W E, A S D and Z X C (by their place on the keyboard) in a sword fight, a dance and a town to sneak through; S is the way down in the last two. The game uses none of them there. At sea and on land letters stay the game's own. `letter_keypad` turns it off.

## Keys of the player's own

Under **My own keys in each part of the game** on the Controls page every action of a scene (`recomp/runtime/platform/scene_actions.hpp`) can be given keys, mouse buttons and the wheel's two ways beside the game's own (`[keyboard]` in `pirates.ini`). A key that does two things in a scene, or that the game itself uses there for something else, says so in the list. Sets made ready put the steering on W A S D, or everything on the left hand or on the number pad. They go by the key's place, so W A S D is Z Q S D on a French keyboard. While a name is typed they are letters.

The game's letters are made from the keys themselves (`GameInput::type`) except while it asks for a name: a Russian or Greek keyboard gives the Latin letters by their place, Caps Lock doesn't turn an attack (a) into the loading of a save (A), and a Japanese or Chinese way of writing takes no key away.

More on the Controls page, each off until chosen unless it says otherwise:

- **In menus the wheel goes up and down** (`wheel_chooses`, on): on its pages the wheel scrolls as before. The original changed the view at sea behind the menu.
- **The ship follows the held button** (`follow_pointer`, on for phones and tablets): the game sets a course for a click on the water, and is given one after the other while the left button or a finger is held. In a town to sneak through the captain walks to the pointer.
- **One press turns, the next ends it** (`taps_hold`), **Ignore a second press within** (`key_bounce`), **Sticky Keys don't ask while I play** (`quiet_sticky`, Windows) and **The Windows key stays in the game** (`keep_system_keys`).
- **Show the keys over the picture** (`key_help`): the scene's keys, or the controller's buttons while one is used.
- For controllers: where a trigger presses (`trigger_point`), blows and broadsides that go on while a button is held (`strike_again`), a second use of A, B, X and Y at sea while Back is held (`back_layer`: back to the ship, quest log, quick save, quick load), rumble with the loud sounds (`rumble_more`), the pointer by turning the controller (`gyro`), steering by tilting it or the phone (`tilt_steers`), and keys for paddles, a touchpad's click and the share button (`paddle1_keys` and the like).

In full screen with more than one screen the mouse stays on the game's while it is played, so a click at the edge isn't another program's (`keep_pointer`). The menu and another window let it go.

A touchpad's and a fine wheel's small steps are put together to whole notches: the game goes one step for each message of the wheel.

At sea the game saves with Shift+S (a capital S) and loads that save with Shift+L: its `KeyMap.ini` tells capitals from small letters.

A save that can't be written, on a full disk for one, leaves the one before as it was; the new one is kept in memory and tried again every three seconds and as the game closes, and a message says so. Settings and a picture taken with F12 that can't be written leave what was there. A save, a `.zip` with saves or a folder dropped on the window is taken in, where no save has the name yet. What a save holds isn't checked by the game: one that is whole but has wrong bytes in it loads with whatever they say, as in the original. The backups are there for that.

The number pad works whether Num Lock is on or off. The game turns Num Lock off for itself and reads the pad as arrows; here only its own copy of that state changes, never the player's keyboard.

Why so: the keypad is the game's own pad. Its eight directions are what every scene steers with, and its corners are the face buttons and shoulders wherever the scene gives them an action; where it doesn't, they do what else the scene has keys for. The menus can be played with the D-pad and A, or with the right stick and A.

## Touching the picture

On a phone, a tablet or a computer's touch screen a finger on the game's picture is the mouse there (`PictureTouch`; `touch_controls.hpp`, `game_input.hpp`):

| Finger | Mouse |
|---|---|
| a short tap | a click |
| one that rests or is drawn along | the left button held, the pointer with it |
| two at once | the right button, where the first one is |
| two drawn apart or together, or both up or down | the wheel: nearer, further, a list's rows |

In menus one finger drawn up or down is the wheel too; on the Piracopedia's pages one drawn across turns the page. To hold the button there, let the finger rest first or draw it across.

A touch on one of the controls on the screen is never also a click, and one that lands on the bars beside the picture is nobody's. On iPads and iPhones the controls' two sticks come to the thumb wherever it lands, so while they are there only the tap is the mouse's; RT and LT are its buttons. On Android the rest of the screen is the picture's, also while another finger holds a control or a controller is connected; with the app's floating sticks on, the lower part of it is theirs, but for the tap.

## The window's own keys

| Key | Does |
|---|---|
| F1 | opens and closes the settings menu; the game stands still and silent under it |
| F3 | the performance overlay |
| F11, Alt+Enter | full screen |
| F12 | a screenshot |

These don't reach the game. F11 is the game's Quest Log: Shift+F11 is given to the game as F11, and so are Shift+F1, F3, F9 and F12.

In the menu, Ctrl+Page Up and Ctrl+Page Down turn its pages, as a controller's shoulder buttons do. An option that isn't at its default has a yellow bar at its left; Delete, the controller's Y or a right-click on it puts it back.

## Typing a name

The game asks for text in two places: the captain's name at the start of a career, and a ship's name. (Saves go into numbered slots and have no names to type.) It has no edit field of Windows': two loops of its own ask for one key after another. The port knows them by the place they ask from (`kNameFields` in `recomp/src/game_addresses.hpp`), and a field is open as long as its loop keeps asking (`win::typing_field`).

- **A phone or a tablet** shows its own keyboard while a name is asked for, and puts it away afterwards. The name stands in the upper part of the picture, above the keyboard. If the player closes the keyboard it stays away until they tap the picture, or come back from another app. The controls drawn on the screen are away meanwhile.
- **A controller**, where Steam started the game (a Steam Deck above all): Steam's keyboard opens if the controller was used after the last key. 
- **Everywhere else** the port has a keyboard of its own, drawn over the foot of the picture under the name: for a controller used after the last key without Steam, and on a phone, tablet or television whose own keyboard hasn't come 1.2 seconds after it was asked for, if no real one is connected. On a controller the D-pad or the left stick chooses a key, A types it, B deletes, X is the space, Y Shift, a shoulder button the accents, Start is Done; the game gets none of these. A finger and the mouse press its keys too, and a television's remote its arrows and OK. A key on a real keyboard puts it away. `name_keyboard` in `pirates.ini` (`[controls]`; **Keyboard for names** on the Controls page) is `automatic`, `always` or `never`.

What is typed comes the same way as from a real keyboard, accents included. The game takes letters, digits and spaces of Windows' code page 1252, and about 25 of them: a letter the code page lacks is given without its marks (`host/typed_letters.hpp`), and anything else isn't taken. The port keeps count of the characters that weren't, as a phone's keyboard takes those back too, and the name would lose as many letters of its own.

- `recomp/runtime/host/text_field.cpp` opens and closes the keyboards; a script with `--unseen` can use the port's own (`recomp/runtime/ui/name_keys.hpp`), never Steam's.
- On Android the system's keyboard types into `NameEdit.java`, in the place of SDL's own view: it starts from the name the game has, gives the game each change as Backspaces and characters (`TypedText.java`), and tells whether the keyboard is there.

## Playing by script

`qilin_run --press SCRIPT --shots DIR` plays without anybody at the keyboard: keys, clicks, typed text, controller buttons, the window's own keys and pictures at given frames or milliseconds (the grammar is at the top of `recomp/runtime/host/input_script.hpp`). With `--headless` there is no window and no sound, with `--hidden` a window nobody sees, which the F1 menu needs; with `--virtual-time` time passes as the game's own work does. From the start to the main menu:

    qilin_run --headless --press "ms:3000:Escape,+1500:Escape,+1500:Escape,+1500:Escape,+4000:shot=menu,+500:quit" --shots out <game>

`--unseen` is `--hidden` played as a real window is: it can be sized, minimised, put on a screen with another refresh rate and lose the focus, all from the script (`size@900x500`, `minimize`, `restore`, `screen=144`, `focus-off`), and `controller-on` plugs in a controller of SDL's own making that every later `pad-...` goes through. No window, focus or device of the desktop is touched. What the game or the runtime would ask in a message box is answered by `--answers`, in order, by the buttons' words (`--answers "Copy them,OK"`), then by the box's way out (Escape). `--documents DIR` stands in for the player's Documents, where the original game's saves are looked for.

A full disk is played with `room=BYTES` in the script: that much can still be written of saves, settings and pictures, then no more, until `room=all`. `QILIN_DISK_FULL=BYTES` does the same from the start.

## Against Windows' Direct3D

`qilin_run --record 840-9000/90 --record-dir DIR` writes the Direct3D 9 calls of those frames, with everything they need, one file each (about 14 MB). `qilin_d3d9_replay` (Windows, `cmake --build DIR --target qilin_d3d9_replay`) draws them twice, with the system's own Direct3D 9 and with this project's, in no visible window, and says how many pixels differ:

    qilin_d3d9_replay DIR/frame_000840.p3d9 --out pictures
    qilin_d3d9_replay DIR/frame_000840.p3d9 --draws --on12

`--draws` judges each draw by itself, `--on12` uses Microsoft's Direct3D 9 on 12 where the driver's own is in doubt, `--state N` and `--save N` show a draw, and `--at X,Y,RIGHT,BOTTOM` names the draws that touch a part of the picture. A pixel counts as unexplained when its colour isn't near any of its neighbours' in the other picture. Recordings hold the game's pictures: never pass them on.
