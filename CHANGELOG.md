# Changelog

All notable changes to this project are recorded here. The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the project uses [Semantic Versioning](https://semver.org/). A minor bump (0.**x**) marks a milestone and a patch bump (0.x.**y**) a fix. Past entries are never rewritten.

## [Unreleased]

## [0.2.0] - 2027-01-02

The first version of the recompiled game. (0.1.0 was the compatibility launcher.)

- Sid Meier's Pirates! (Windows, 2004) runs as a native 64-bit program: your own computer translates the game's program into C++ and compiles it. GOG's release is supported; any other is named and refused.
- Downloads for Windows, Linux (x86-64, and ARM64 for the Raspberry Pi), macOS and Android, and for the iPad and iPhone from the Mac. Each has a launcher that asks for your game's folder, builds the game once, and starts it. They bring or fetch the compiler they need.
- Vulkan 1.3 graphics, and the game's own films, sound and music.
- A settings menu in the game (F1, or Back and Start on a controller), in five languages.
- Pictures of any shape from an upright phone's to three screens in a row, which show more at the sides or above and below, with the HUD at the edges, in the middle or stretched, and as large as you like. Beside pages and films it is black, or the page itself, blurred.
- Finer steps of colour (10 bits, no bands in the sky), films enlarged by a better filter, and the right colours on a wide-gamut screen: each an option.
- Higher resolutions, anisotropic filtering, SMAA, AMD FSR 1, and FSR 3 with frame generation.
- Frame rates above the original's: in the parts of the game that go by steps, pictures are drawn between them, and the game's speed stays as it was. Where the computer is too slow for the screen's whole rate, an even part of it.
- The map fills a wide picture and shows more of the sea at both sides.
- A photo mode, films of your play, an album of screenshots, goals, and a record of every career with its voyage on a map.
- A Play page in the settings menu, all of it off until you choose: speeds and a difficulty for each part of the game, autosaves, a pause key, no films, and word of your food and crew. A Journal page keeps the messages at sea and your own notes.
- Help in duels and dances, off until you choose it: what answers the opponent's move and which step comes next in large letters, steps that count when pressed early, and no waiting for the views before and after. Dolphins and parrots at sea, which the original has and never shows. The Journal keeps what you were told and the prices of the towns you know.
- A Captain page with what your captain knows: prices, ports, nations, the fleet, the people you look for, the career; a course to a port, warnings at sea, and prices and "all at once" at the merchant's.
- Mods: a folder of them, each switched on and off and put in order in the settings menu, laid over the game's files without changing them. The game's own texts can be put in other words or another language.
- Texture packs, and the game's textures saved out to make them.
- Controllers, which the original doesn't support: they press the game's own keys and move the pointer, and the buttons follow the scene: the zoom at sea, the next unit on land, a thrust in a sword fight. Every control can be given other keys. Phones and tablets have a controller on the screen, and their own keyboard when the game asks for a name; with a controller, or where there is none, the port draws one.
- A laptop's digits and letters stand in for the number pad, two fingers zoom and scroll, and the controls on the screen say what they do.
- On Android the game can come as a `.zip`, a copy or a build that was cut short goes on where it was, and saves are backed up into a folder of your choice.
- Keys of your own for every action in each part of the game, mouse buttons and wheel included, with word of a key used twice, and ready sets for W A S D or one hand. The game's letters work on Russian and Greek keyboards and with Caps Lock on.
- Steering with the mouse or a finger held, by tilting, or by one press to turn and one to stop; a pointer moved by turning the controller; keys for paddles; the scene's keys shown over the picture.
- Full screen and back at any time, screenshots, frame times, a night mode, and a pause when you leave the window.
- Kind to batteries and hot phones: fewer pictures or a lower resolution while the system saves power, whenever it isn't charging if you wish, and step by step as a phone heats up. The time and the battery's charge in a corner, if you choose.
- A voyage is saved as you leave the app on a phone, and as a battery runs out.
- Saves, settings and the game's registry are kept in a folder of their own; the folder the game is installed in is only read. Saves are backed up by themselves, and the original game's saves can be copied in, from a Wine, Proton or CrossOver prefix too.
- The saves with names and notes of your own, sorted, filtered, copied, taken away and put back; and each says which mods it was made with.
- Every option of the settings menu found by its words (Ctrl+F), explained where its name doesn't say enough, and read aloud for a screen reader's user on Windows.

The compatibility launcher, which starts the original 32-bit program, is an older and separate tool and stays as it was: [docs/compatibility-launcher.md](docs/compatibility-launcher.md).

[Unreleased]: https://github.com/Qilin1066/SidMeiersPirates--QilinRecomp/compare/v0.2.0...HEAD
[0.2.0]: https://github.com/Qilin1066/SidMeiersPirates--QilinRecomp/releases/tag/v0.2.0
