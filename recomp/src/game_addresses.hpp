// Where the supported build keeps what the runtime reads and changes of it
// (docs/graphics.md, docs/timing.md): the part of game.hpp that needs no tool
// headers. Addresses of the program at its own base, 0x400000.
#pragma once

#include <cstdint>

namespace qilin::game::at {

// ---- Its picture
inline constexpr uint32_t kWidth = 0x8CAC18, kHeight = 0x8CAC1C;  // of its picture, in pixels
inline constexpr uint32_t kRenderer = 0x8EA08C;                   // the engine's renderer
inline constexpr uint32_t kRendererTarget = 0x5A4;                // in it: what it draws into, whose
inline constexpr uint32_t kTargetWidth = 4, kTargetHeight = 8;    // size is there
inline constexpr float kLayoutWidth = 640, kLayoutHeight = 480;   // what its 2D is laid out in

// ---- Cameras: a frustum is six floats, left, right, top, bottom, near and far at a distance of 1, and a byte for a parallel one
inline constexpr uint32_t kMainCamera = 0x8E9FD8, kPlaneCamera = 0x8E9FE0;  // what points at them
inline constexpr uint32_t kInterface = 0x8CAC40;                            // at the windows, whose camera comes first
inline constexpr uint32_t kCameraFrustum = 0x128;
inline constexpr uint32_t kFrustumParallel = 0x18;
// (camera in ecx; its frustum): the planes that decide what is drawn
inline constexpr uint32_t kCameraPlanes = 0x5373F0;
// (camera in ecx): the matrix from the world to its picture, from its frustum
inline constexpr uint32_t kCameraUpdate = 0x5366D0;
// (camera in ecx; x, y in pixels): the ray a place in the picture stands for
inline constexpr uint32_t kCameraRay = 0x536EC0;
// (camera, matrix): Direct3DX's projection for a camera
inline constexpr uint32_t kCameraProjection = 0x4FF9A0;
// (renderer in ecx; position, direction, up, right, frustum, port): Direct3D's view, projection and viewport
inline constexpr uint32_t kSetCamera = 0x5C6C70;
// (its camera and texture): what the water or a floor mirrors, drawn into a texture that is laid over the picture
inline constexpr uint32_t kReflection = 0x4D4FE0;
// What is behind everything: the colour a scene asks for, three floats, and the renderer's own (D3DCOLOR), which
// kReflection leaves at a sky's blue.
inline constexpr uint32_t kBackground = 0x8CADE0, kRendererBackground = 0x288;
// Two that have the whole picture drawn a second time (0x4D1240), into a texture that is then laid over the picture:
// at a cut from one view to another, to fade from the old one, and for a glow.
inline constexpr uint32_t kDissolve = 0x4AB800, kGlow = 0x4955D0;

// ---- The pointer and the 2D layout
// (message in eax, wParam in edi; lParam): the mouse and the keys
inline constexpr uint32_t kWindowInput = 0x42C170;
inline constexpr uint32_t kPointerX = 0x8DC30C, kPointerY = 0x8DC310;  // in the 2D's units
inline constexpr uint32_t kClickX = 0x86C33C, kClickY = 0x86C340;
// (camera in ecx; place, &x, &y): where a place of the world is in its picture, 0 to 1, y up. False: outside it, and x and
// y are -1 to 1 within it, or not set for what is behind. All but one go on to the 2D's units; the sneaking asks at
// kUnseenPlace whether a guard could be seen to appear.
inline constexpr uint32_t kPlaceOf = 0x535B40, kUnseenPlace = 0x48BE7C;
inline constexpr uint32_t kLayoutToWorld = 0x4AE900;  // (x, y, &x, &y): and the ground under a place in the 2D
// (text, x, y, size, colour, alignment, -1, 0): a text at a place in the 2D. Where the calls return to that write beside
// something in the world: the troops of a battle on land, the ways out of a town one sneaks in; and the one (0x428500)
// that puts a town's name at the picture's rim, towards where it lies.
inline constexpr uint32_t kText = 0x4B06C0;
inline constexpr uint32_t kWorldTexts[] = {0x436100, 0x4361D0, 0x4377A3, 0x437801, 0x43A96A, 0x41280A, 0x48FF22, 0x490290, 0x4904B3};
inline constexpr uint32_t kRimText = 0x428522;

// ---- Its clock
inline constexpr uint32_t kLandWait = 0x4E79FB;  // behind the Sleep of a loop that waits for a map's land (0x4E7950)
// Behind the other Sleeps of loops that wait for the thread that makes the land: 10 ms each for a piece of it
// (0x4E7510 and, twice, 0x4E7060).
inline constexpr uint32_t kPieceWaits[] = {0x4E76A6, 0x4E72A2, 0x4E7428};
// The queue of up to 100 things to do for a second thread (0x497D30): where the next goes and where it takes from. All
// 26 places that sleep 40 ms, and no other, wait for it: 24 until it is empty, two (0x4A4C0E, 0x4A8901) for it to get
// on after many were put in. Some sleep 1 ms for it.
inline constexpr uint32_t kQueueIn = 0x8E8EC4, kQueueOut = 0x8E8EC8;
// Behind the Sleep of the loop that waits up to 5 s for music asked of the queue (0x4A21C0), 5 ms at a time: the
// thread has it ready some rounds after the queue is empty.
inline constexpr uint32_t kMusicWait = 0x4A22C5;
// Behind the naps of the thread that makes the land (100 ms after a round in 0x516C70, 30 ms between two pieces in
// 0x517B80) and of the queue's (30 ms after a round).
inline constexpr uint32_t kLandNaps[] = {0x516DCE, 0x517CD2}, kQueueNap = 0x497E19;
inline constexpr uint32_t kClock = 0x4AAFD0;      // a frame's time taken
inline constexpr uint32_t kFrameSeconds = 0x8C8498, kFrameMilliseconds = 0x8C8490;  // a double; the same in whole ms

// ---- Where the player types. All of the game's input goes through one function (0x42E1D0), which looks for messages:
// where it goes on after that, and how far above the place it then returns to lies its own caller's. The two loops that
// take a name ask it for a key and go on here; the name stands at left, top, width and height of the 2D's layout.
// (Saves have no names to type: they go into numbered slots.)
inline constexpr uint32_t kInputLooked = 0x42E20C, kInputCaller = 0x50;
inline constexpr uint32_t kInputName = 0x1C;  // above the caller's place, in both: the name's first character (its length lies before it)
struct NameField {
    uint32_t asked;
    float left, top, width, height;
};
inline constexpr NameField kNameFields[] = {
    {0x470E55, 237, 68, 300, 36},   // the captain's, 0x470B90
    {0x47156A, 140, 150, 360, 36},  // a ship's, 0x471120
};

// The word it is called with names the keys it looks for, and lies this far above the place it returns to. (None, for a
// message or a story: any key will do.)
inline constexpr uint32_t kInputKeys = 4;
struct KeysFor {
    uint32_t name;
    uint8_t scene;  // platform::Scene
};
inline constexpr KeysFor kKeysFor[] = {
    {0x6F588C, 1}, {0x6FF55C, 1}, {0x6FED08, 1}, {0x6FED04, 1},  // "Menu", "menu", "Shell", "Map"
    {0x6FECFC, 2}, {0x6FECE4, 3}, {0x6FECEC, 4}, {0x6FECF4, 5},  // "Sail", "Battle", "Fight", "Sneak"
    {0x6FBE38, 6}, {0x6FB8A8, 7},                                // "Duel", "Dance"
};

// ---- A controller, which the game still has all the code for; only its look at the joystick (0x4F0BA0) is switched
// off in this build. The first one's state, as that look would leave it: whether there is one, the left stick across
// (16 bits), and the speeds it wants of the two motors (16 bits each; 0x4F0AF0 sets them).
inline constexpr uint32_t kPadThere = 0x8CA338, kPadLeftAcross = 0x8CA34A, kPadMotors = 0x8CA398;
inline constexpr float kPadDeadZone = 0.375f;  // of its sticks, the rest stretched over the whole way

// ---- Loops that wait for a step's time: where each goes on after it asked for the time and after its Sleep, and the
// step in milliseconds
struct StepWait {
    uint32_t asked;
    uint32_t slept;
    uint32_t step;
};
inline constexpr StepWait kStepWaits[] = {
    {0x472888, 0x47289D, 31},  // sailing, 0x471E00
    {0x424389, 0x4243AC, 31},  // the duel, 0x41B1D0
    {0x439B58, 0x439B6D, 30},  // the battle on land, 0x438E30
    {0x48E5A9, 0x48E5BE, 31},  // a town to walk in, 0x48C160
};

// ---- The engine's objects, by their tables of functions
inline constexpr uint32_t kTriShape = 0x6C2478, kTriStrips = 0x6C1A00, kParticles = 0x6C5A90;

// ---- What points at the engine's store of effects. Its two words from kEffectsLost on are the number of device resets
// its effects last let go for, and took up again after; its constructor leaves both unset
inline constexpr uint32_t kEffects = 0x72909C, kEffectsLost = 8;

// ---- The Piracopedia: a flag of one byte, whether its page came from a link. Where the link last pointed at isn't on a
// new page, the whole word there is taken for a string's pointer (0x4CCAB0). kNoString is such a pointer, its first byte
// the flag's: a word of the program's own constants whose length, before it, is negative, which copies as nothing
inline constexpr uint32_t kPiracopediaFlag = 0x8E96C8, kNoString = 0x6C0201;

}  // namespace qilin::game::at
