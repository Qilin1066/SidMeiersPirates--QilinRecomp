# The controls

The original plays with the keyboard and the mouse, and has no controller support. The keyboard and the mouse reach the game unchanged, with the keys of its own `KeyMap.ini`; a copy of that file in the player's `documents/My Games/Pirates` folder is the game's to read, as before. A controller presses those same keys, so it works wherever the keys do and nothing in the game is changed for it. Every control can be given other keys under Controls in the F1 menu (`pirates.ini`, `[keys]`).

| Controller | Presses | Sailing | Ship battle | Sword fight | Dance | Land battle | Sneaking |
|---|---|---|---|---|---|---|---|
| Left stick, D-pad | keypad 8, 2, 4, 6 | turn, sails | turn, sails | jump, duck, thrust, taunt | the steps | move | walk |
| A | keypad 5 and F | attack | fire | parry | | fire | |
| X | keypad 7 | pause | chain shot | chop | a turn | move diagonally | |
| Y | keypad 9 | view | view | | a turn | move diagonally | |
| LB | keypad 1 | status | grape shot | slash | a turn | move diagonally | |
| RB | keypad 3 | map | round shot | | a turn | move diagonally | |
| Left stick pressed | left Shift | | | | | | run |
| Right stick pressed | V | view | | | | view | |
| Back | Tab | telescope | | | | the next target | |
| Start | Return | | | | | | |
| B | Escape | menus: back | | | | | |
| Right stick | the pointer | | | | | | |
| RT, LT | left and right mouse button | | | | | | |

At sea the game saves with Shift+S (a capital S) and loads that save with Shift+L: its `KeyMap.ini` tells capitals from small letters.

A save that can't be written, on a full disk for one, leaves the one before as it was, and a message says so; the same goes for the settings and for a picture taken with F12. What a save holds isn't checked by the game: one that is whole but has wrong bytes in it loads with whatever they say, as in the original. The backups are there for that.

The number pad works whether Num Lock is on or off. The game turns Num Lock off for itself and reads the pad as arrows; here only its own copy of that state changes, never the player's keyboard.

Why so: the keypad is the game's own pad. Its eight directions are what every scene steers with, so they are the stick and the D-pad; the corners and the centre, which the scenes use for their actions, are the face buttons and shoulders in the same arrangement. The game shows the same pad in the corner of the screen, so its pictures say what each button does. On land F fires and not the keypad's centre, so A presses both; no scene gives them two meanings. The menus are the mouse's: the right stick moves the pointer and RT clicks.

## Touching the picture

On a phone, a tablet or a computer's touch screen a finger on the game's picture is the mouse there (`PictureTouch`; `touch_controls.hpp`, `game_input.hpp`):

| Finger | Mouse |
|---|---|
| a short tap | a click |
| one that rests or is drawn along | the left button held, the pointer with it |
| two at once | the right button, where the first one is |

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
