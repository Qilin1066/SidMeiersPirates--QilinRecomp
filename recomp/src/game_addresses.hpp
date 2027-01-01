// Where the supported build keeps what the runtime reads and changes of it
// (docs/graphics.md, docs/timing.md): the part of game.hpp that needs no tool
// headers. Addresses of the program at its own base, 0x400000.
#pragma once

#include <array>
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
// (width, height): one more, drawn and read back into a plain texture: what stands still behind a question or a message.
inline constexpr uint32_t kFreeze = 0x4CDA50;
// Where a question's loop (0x430190) goes on after each of its frames, how far above that on the stack is where the
// question goes back to, and where that is for the three of the plunder's division (0x4102A0), which asks for no colour
// behind everything.
inline constexpr uint32_t kQuestionFrame = 0x43106D, kQuestionReturn = 4 + 3 * 4 + 4 * 4 + 0xEB4;
inline constexpr std::array<uint32_t, 3> kDivisionQuestions{0x410469, 0x4105CB, 0x410653};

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
inline constexpr uint32_t kLandPointer = 0x439A56;    // where that returns to for the pointer in a battle on land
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
// Behind the SleepEx (10 ms) of the loop that waits for that thread to be through with a round (0x515CB0).
inline constexpr uint32_t kRoundWait = 0x515FFE;
// Where a thread of the engine's own is told to end and is waited for (0x4FA9F0): it looks when its nap is over.
inline constexpr uint32_t kThreadEnd = 0x4FAA43;
// Behind the Sleep (20 ms) of a frame (0x4D1240) while there is something to load: for the threads that load it, one of
// which a frame begins.
inline constexpr uint32_t kFrameLoads = 0x4D1485;
// Behind the Sleeps (10 or 5 ms) that end each round of the loops without a length of their own: the pages (0x430190),
// the cuts aboard and ashore, the stories.
inline constexpr uint32_t kFrameNaps[] = {0x431097, 0x41922D, 0x425427, 0x426602, 0x427BBD, 0x44B689, 0x44F78E, 0x44FF7E,
                                          0x450A8E, 0x451472, 0x452576, 0x452E87, 0x4C5BE6, 0x4C9AD3, 0x4F0A8D};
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
inline constexpr uint32_t kMapKeys = 0x6FED04;  // the map's, which moves by a fixed amount with every picture (0x448F29)
struct KeysFor {
    uint32_t name;
    uint8_t scene;  // platform::Scene
};
inline constexpr KeysFor kKeysFor[] = {
    {0x6F588C, 1}, {0x6FF55C, 1}, {0x6FED08, 1}, {0x6FED04, 1},  // "Menu", "menu", "Shell", "Map"
    {0x6FECFC, 2}, {0x6FECE4, 3}, {0x6FECEC, 4}, {0x6FECF4, 5},  // "Sail", "Battle", "Fight", "Sneak"
    {0x6FBE38, 6}, {0x6FB8A8, 7},                                // "Duel", "Dance"
};

// A byte that is 0 while the main menu's page is up (0x42BB50), and 1 otherwise.
inline constexpr uint32_t kNoMainMenu = 0x72540C;

// "Disable Shaders" of the game's own options: as this start took it over (read from Config.ini), and as the page has it.
inline constexpr uint32_t kShadersOff = 0x8CAD10, kDisableShaders = 0x8CAC35;

// ---- A controller, which the game still has all the code for; only its look at the joystick (0x4F0BA0) is switched
// off in this build. The first one's state, as that look would leave it: whether there is one, the left stick across
// (16 bits), and the speeds it wants of the two motors (16 bits each; 0x4F0AF0 sets them).
inline constexpr uint32_t kPadThere = 0x8CA338, kPadLeftAcross = 0x8CA34A, kPadMotors = 0x8CA398;
// What the pointer is over as the game last worked it out: a panel's number at sea and in a ship battle (-1: none, so the
// world), and with no panel what of the world (1: a ship in reach, which a click attacks). And a byte: the wheel scrolls a page.
inline constexpr uint32_t kSeaPanel = 0x72568C, kSeaUnderPointer = 0x725720, kBattlePanel = 0x725828, kWheelScrolls = 0x8E8FE8;
inline constexpr float kPadDeadZone = 0.375f;  // of its sticks, the rest stretched over the whole way

// ---- The archives: some bytes of an entry read on from where it was (the archive in edi, the entry in esi, how many in
// eax, 0 for all of them; where to): 300,000 times as the menu's scene is loaded. The archive's file is an object of the
// engine's with these two functions in its table, and the mutex at kArchiveMutex.
inline constexpr uint32_t kArchiveRead = 0x4FE190, kFileSeek = 0x4F1220, kFileRead = 0x4F10F0;
inline constexpr uint32_t kFileSeekSlot = 0x1C, kFileReadSlot = 0x20;
inline constexpr uint32_t kFileOpen = 4, kFileInMemory = 8, kFileFirst = 0xC, kFileLast = 0x10, kFileAt = 0x14, kArchiveMutex = 0x30;
inline constexpr uint32_t kEntryAt = 0x14, kEntrySize = 0x18, kEntryPlace = 0x1C;
// The thread storage with the engine's own thread, none on the first (-1: not in use yet); of it, its state (0 and 3:
// it isn't to be stopped) and the event that stops it.
inline constexpr uint32_t kThreadSlot = 0x726C28, kThreadState = 0x14, kThreadStop = 0x20;

// ---- Work on the points of a mesh. One of the pieces the ground ashore is joined of (in ecx; al: in its own place)
// times its own transform: the rotation, the place and the scale at kMeshTransform, the points and normals of the data
// at kMeshData. And the sphere around points (the sphere in ecx; how many points, the points).
inline constexpr uint32_t kTurnPiece = 0x501B40, kSphereAround = 0x548120;
inline constexpr uint32_t kMeshTransform = 0x6C, kMeshData = 0xBC;
inline constexpr uint32_t kDataCount = 0xC, kDataPoints = 0x20, kDataNormals = 0x24, kDataFlags = 0x32;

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
    {0x47F269, 0x47F295, 31},  // the battle at sea, 0x47A040
};
// The dance's loop (0x415860) waits by asking alone, 10 ms: where it goes on after that. So does what is called for each
// frame in the tavern and the governor's house (0x4842F0 and 0x484BD0), 30 ms.
inline constexpr uint32_t kDanceAsked = 0x418629;
inline constexpr StepWait kPolledWaits[] = {{0x484B48, 0, 30}, {0x485328, 0, 30}, {kDanceAsked, 0, 10}};
// As it asks, its own variables above the stack's top: the beat, where it is in its table of steps (8 in a row), and two
// that go on by a fixed amount with every picture, 25 (a partner that stumbles) and -5 or 10 (the camera's distance).
inline constexpr uint32_t kDanceBeat = 0x50, kDanceRow = 0x64, kDanceColumn = 0x6C, kDanceStumble = 0xB8, kDanceCamera = 0x54;
inline constexpr uint32_t kDanceBeats = 0x722AA0;  // in a measure: 3 or 4
inline constexpr uint32_t kDanceTable = 0x722A50;  // steps of 1 to 6, a byte each
// The step of this measure, the key pressed as a step, and whether it is made.
inline constexpr uint32_t kDanceStep = 0x72C79C, kDancePressed = 0x72C7A4, kDanceRight = 0x72C778;
// What the captain has seen: with kHasDanced the dance shows its steps on the lowest difficulty alone.
inline constexpr uint32_t kSeenFlags = 0x869AAC, kHasDanced = 2;
// The duel: what the captain does and what the opponent does (1 a high blow, 7 a low one, 8 a thrust, 9 a taunt), and for
// how long already.
inline constexpr uint32_t kCaptainDoes = 0x72CCD8, kFoeDoes = 0x72CD24, kFoeTime = 0x72CD2C;
// Behind the Sleeps of scenes that are the same every time: a dance's beginning and end (0x418DD0), a duel's first views
// (0x424F10), its turn (0x425AD0) and its end (0x426F50).
inline constexpr uint32_t kSceneSleeps[] = {0x41922D, 0x425427, 0x426602, 0x427BBD};
// Behind a Sleep of half a second once the map that a governor shows is closed: nothing happens in it.
inline constexpr uint32_t kAfterGovernorsMap = 0x40D9F8;
// The dolphins and the parrots at sea (0x496410): three numbers each, how many at most (0, and no Config.ini has another),
// one in how many steps comes, and how far from land from or up to (0x72CD80's numbers).
inline constexpr uint32_t kDolphins = 0x8CAB34, kParrots = 0x8CAB40;

// ---- The career
inline constexpr uint32_t kDifficulty = 0x85A158;  // 0 (Apprentice) to 4 (Swashbuckler)
inline constexpr uint32_t kSkill = 0x8CA92C;       // what the captain is best at, 0 to 4
// The year it begins. While a new one is being chosen (0x471A40) the time's number instead, 0 to 4.
inline constexpr uint32_t kFirstYear = 0x7253B4;
inline constexpr uint32_t kCareerTime = 0x85A150, kMonth = 6000;  // a month's steps of it
inline constexpr uint32_t kCareerFlags = 0x85A164;               // kPausedAtSea, kAshore
inline constexpr uint32_t kPausedAtSea = 4, kAshore = 0x80;
inline constexpr uint32_t kCrew = 0x869AB0, kGold = 0x869AB4, kFood = 0x869AB8;
inline constexpr uint32_t kFoodOver = 0x8CA9EC;   // what is left of a ton that was opened
inline constexpr uint32_t kDiscontent = 0x869A76;  // (a word) months since the last division count in it
inline constexpr uint32_t kUndivided = 0x869B1A;   // (a word) months since the plunder was divided
inline constexpr uint32_t kCheer = 0x869B27;       // (a byte) what the captain has that pleases the crew
inline constexpr uint32_t kSpecialists = 0x869B34, kCooper = 4, kQuartermaster = 0x80;
// Sailing: the wind's direction and the flagship's kind (a word) and heading, and the nearest ship (-1: none in sight)
// and how far it is; the game offers to attack it from 150 on. How well each kind of ship sails at an angle to the
// wind: 16 bytes for each of nine (0x477450).
inline constexpr uint32_t kWind = 0x7253BC, kShipKind = 0x8142F8, kHeading = 0x81430C, kWindTable = 0x724238;
// The size the game's texts and signs are placed by.
inline constexpr uint32_t kScreenAcross = 0x72637C, kScreenDown = 0x726380;
// The game's own volumes, 0 to 1.
inline constexpr uint32_t kMasterVolume = 0x726388, kMusicVolume = 0x72638C;
inline constexpr uint32_t kNearestShip = 0x8B9988, kNearestDistance = 0x8B9984;
// The ships at sea, the captain's first (kShipKind): so many, each of so many bytes.
inline constexpr uint32_t kFleetMost = 256, kFleetShipSize = 0x45C;
// A battle at sea (0x47A040): its ships, four places for each side; what is where in one. Reload and the steps since the last
// shot count steps of 31 ms; damage is in percent.
inline constexpr uint32_t kBattleShips = 0x8BC468, kBattleShipSize = 0x4A8;
inline constexpr uint32_t kBattleX = 4, kBattleY = 8, kShipHeading = 0xC, kShipSpeed = 0x10, kShipGuns = 0x18, kShipCrew = 0x1C, kShipWorth = 0x20, kShipHull = 0x28,
                          kShipSails = 0x2C, kShipReload = 0x3C, kShipShot = 0x48, kShipNation = 0x60, kShipFlags = 0x64, kShipExtras = 0x68;
// How far each shot carries, in hundreds of thousands (round, grape, chain, and the same with longer guns); who turns to
// what, by whose ship is the better; the wind there; the steps since a shot; the sun's hour.
inline constexpr uint32_t kShotReach = 0x7257D4, kEnemyMeans = 0x725839 - 13, kBattleWind = 0x725800, kBattleQuiet = 0x8B99A8, kHour = 0x7253B8;
inline constexpr uint32_t kPlayMode = 0x8CA92C;
// A battle on land (0x438E30): two sides of 16 companies; whose turn it is, the company chosen, and how it ends (0: not yet).
// Who can be fired at, and which of them is picked. How many men stand for one in the picture.
inline constexpr uint32_t kCompanies = 0x86E9E8, kCompanySize = 0x14C, kCompanyMen = 2, kCompanyLost = 4, kCompanyMoves = 0x1C, kCompanyFlags = 0x20;
inline constexpr uint32_t kCompanyScale = 0x86C36C, kCompanyKinds = 0x725418;
inline constexpr uint32_t kLandSide = 0x8CA960, kLandChosen = 0x8CA95C, kLandBalance = 0x8CA974;
inline constexpr uint32_t kLandPicked = 0x86C588, kLandTargets = 0x86C58C, kLandTargetList = 0x86C590;
// A town at night (0x489E70): the alarm, caught above 1000; its people, the captain first, and what is where in one.
inline constexpr uint32_t kAlarm = 0x8C06CC, kPeople = 0x8C23C0, kPersonSize = 0x44, kPersonHeading = 0x1C, kPersonSees = 0x24, kPersonFlags = 0x2C;
// At sea these letters read a save at once, without asking, and what was played since is gone: the one of the quick save
// (Shift+S), and the one the game writes as it enters a port. (With Caps Lock on, the second is the key that attacks.)
inline constexpr uint32_t kLoadsQuick = 'L', kLoadsArrival = 'A';
// The message on paper at sea: its text, and for how many more steps it is shown (a byte), 100 from its start.
inline constexpr uint32_t kSeaMessage = 0x876BF8, kSeaMessageSteps = 0x8CA9E8;
// A month's end (0x460480) writes one of these two (of 3 months and less, and more) with the months of food left, and
// shows it nowhere: the next text takes its place. kFormat (format, its values; the game's texts in esi) writes into
// kTextWritten, and kWrap (letters in a line, 0) breaks its lines.
inline constexpr uint32_t kFoodLow = 0x707C3C, kFoodMonths = 0x707C28;
// The scene aboard a ship where a governor's daughter is held writes its first sentence into kTextWritten and then starts the
// text anew; where that returns to from kShowText (0x487E90), which breaks its lines.
inline constexpr uint32_t kShowText = 0x487E90, kDaughterText = 0x44E32E, kDaughterSentence = 0x703880;
inline constexpr uint32_t kTextMost = 1000;  // bytes of kTextWritten
inline constexpr uint32_t kCaptainsName = 0x726640;  // points at its letters
inline constexpr uint32_t kFormat = 0x4F6090, kTexts = 0x8E9F58, kTextWritten = 0x869B48, kWrap = 0x4879F0;
// (name, whether to ask before one is replaced, whether to say so): the game saved; whether it was, in al
inline constexpr uint32_t kSave = 0x401EE0;
// Flags of a byte from Config.ini: without the makers' films (read once, after the start), without any.
inline constexpr uint32_t kSkipLogos = 0x8CA929, kSkipFilms = 0x8CAB6E;

// ---- The career's world, for the captain's book (host/captains_book.cpp). Of each table, where it begins and how far
// one of it is from the next.
inline constexpr uint32_t kTowns = 0x860B68, kTownSize = 0x20, kTownCount = 128, kPortCount = 44;  // the ports come first
inline constexpr uint32_t kTownX = 0, kTownY = 4, kTownFlags = 8, kTownNation = 0xC, kTownPeople = 0xD, kTownSoldiers = 0xE;
inline constexpr uint32_t kTownWealth = 0x14, kTownKind = 0x18;      // kind: below 4 a nation's port
inline constexpr uint32_t kTownVisited = 1, kTownKnown = 0x101;      // what its map tells of a town by (0x4461C0)
inline constexpr uint32_t kTownInRuins = 0x80000000, kNoShipwright = 0xC0000000;
inline constexpr uint32_t kAllTownsKnown = 0x20;                     // of kCareerFlags
inline constexpr uint32_t kTrades = 0x85BF70, kTradeSize = 0x94;     // the same towns' trade and governors
inline constexpr uint32_t kTradeNumber = 4, kTradeDaughter = 8, kTradeMerchantsGold = 0x24, kTradeStock = 0x2C;
inline constexpr uint32_t kTradePrices = 0x46, kTradeRecruits = 0x52, kTradeAcres = 0x20;
inline constexpr uint32_t kTownNames = 0x8DBD08, kShipNames = 0x8DB618, kPirateNames = 0x8CB100, kNameSize = 12, kNameText = 8;
inline constexpr uint32_t kWantedNames = 0x8CB19C, kEvilNames = 0x8CB178, kCaptainEntry = 0x726638;
inline constexpr uint32_t kFleet = 0x8142F8, kFleetSize = 0x45C, kFleetCount = 8;
inline constexpr uint32_t kFleetX = 0xC, kFleetY = 0x10, kFleetSails = 0x20, kFleetHull = 0x22, kFleetCrew = 0x26, kFleetUpgrades = 0x2C;
inline constexpr uint32_t kShipCount = 256, kFleetRole = 2, kEscort = 6, kFleetGold = 0x30;  // the ships of others come after the fleet's
inline constexpr uint32_t kFleetGuards = 0x62;  // (a word) the number of its escort; an escort's: minus that of the ship it guards
inline constexpr uint32_t kShipX = 0x814304, kShipY = 0x814308, kMapUnit = 1000000;  // the flagship's place, in a town's measure; y goes north
// What each place of the map is, a byte: 0 sea, above it land. All from the south up for the first from the west, then the next.
inline constexpr uint32_t kGround = 0x7B10A0, kGroundAcross = 462, kGroundUp = 293;
inline constexpr uint32_t kShipKinds = 0x723B08, kShipKindSize = 0x44, kShipKindCount = 27;
inline constexpr uint32_t kKindNeeds = 0, kKindCrew = 0xC, kKindGuns = 0x10, kKindHold = 0x14;
inline constexpr uint32_t kStanding = 0x869A78, kRank = 0x869A88, kAccords = 0x85A168;  // accords: 8 numbers for each nation
inline constexpr uint32_t kPlunderOfAll = 0x869B14;
inline constexpr uint32_t kSought = 0x861B78, kSoughtSize = 0x24, kSoughtCount = 32;
inline constexpr uint32_t kSoughtHome = 4, kSoughtKnown = 8, kSoughtWho = 0x10, kSoughtTime = 0x14, kSoughtGoing = 0x20, kSoughtSeen = 0x22;
inline constexpr uint32_t kSoughtShip = 2;  // (a word) the ship such a person sails in
inline constexpr uint32_t kQuests = 0x85A270, kQuestSize = 0x148, kQuestPieces = 0x110;
inline constexpr uint32_t kDeeds = 0x862D10, kDeedSize = 0x1C, kDeedCount = 0x85A100, kDeedText = 0x43B8E0;
// Functions that the faults of their rules are put right around (host/original_faults.hpp): (ship or quest, how it ended)
// what a ship brought or didn't bring; a month's end; one more ship at sea, its number in eax; (sought person) a rumour
// about them; the crew's mood, in eax; (kind, its numbers) a deed kept, its place in the log in eax.
inline constexpr uint32_t kDelivery = 0x44D2E0, kMonthEnd = 0x460480, kNewShip = 0x413710, kRumour = 0x4497D0, kMood = 0x404810;
inline constexpr uint32_t kDeedKept = 0x43A970, kDeedsMost = 999;
// In kTexts: the names its texts can have in them, of a kind (a list of words), a name and, for that kind, its list.
inline constexpr uint32_t kTextNames = 0x3C, kTextNameCount = 0x44, kTextNameList = 3;
// The merchant's window (0x4DCF20): the return into its maker, its numbers, and its two buttons' work: one sold, one bought.
inline constexpr uint32_t kMerchantMade = 0x4DD065, kMerchantKept = 0x28, kSellOne = 0x4DFF80, kBuyOne = 0x4E0030;
inline constexpr uint32_t kMerchantMarked = 0x48;  // in its numbers: the good the arrow keys chose, 1 to 6
// The pages of a port and the captain's own (host/port_desk.hpp). A key or button waiting for the page that is up, as its
// number (512 and on: the page's own buttons), and which port the captain is in.
inline constexpr uint32_t kKeyWaiting = 0x86C338, kInPort = 0x72C774, kMenInTavern = 0x72C65C;
// The captain's pages (their current one first, a byte at +12: their buttons are there); what shows one of them, the one
// before and after, a port on the map (+ its number), a ship at the shipwright's (+ its number).
inline constexpr uint32_t kStatusPages = 0x8CABE8, kFirstTab = 368, kTabBefore = 378, kTabAfter = 379, kShowPort = 523, kShowShip = 305;
inline constexpr uint32_t kShipwrightsShip = 0x7263C0, kFleetShips = 0x869AD0;  // the ship shown there; (a word) how many there are
// What they cost there, for a ship (ecx) in a port (eax).
inline constexpr uint32_t kRepairCosts = 0x4D8960, kShipSells = 0x4D8A90, kUpgradeCosts = 0x4D8B30;
// Where kText returns to while each of those pages draws: a question's words and lines, with its caller, lines and barred
// lines in its frame, the port's menu's, the tavern, the shipwright's page, the map with its ports' names and signboard, and
// the titles of the pages that load and save.
inline constexpr uint32_t kQuestion = 0x430190, kQuestionEnd = 0x4311D0, kQuestionWords = 0x43096D, kQuestionBarredLine = 0x4309BA,
                          kQuestionMarkedLine = 0x430A1D, kQuestionLine = 0x430AB1;
inline constexpr uint32_t kAskedFrom = 0xEC4, kQuestionMarked = 0x14, kQuestionChoices = 0x5C, kQuestionBarred = 0xED4, kAskedInPort = 0x410CC7, kPortAsks = 0x411923;
inline constexpr uint32_t kTavern = 0x406F60, kTavernEnd = 0x40A600, kTavernLeft = 0x411DA3, kTavernLeftByNight = 0x405C73, kShipwright = 0x4D6600, kShipwrightEnd = 0x4D8060;
inline constexpr uint32_t kMap = 0x4461C0, kMapEnd = 0x449330, kMapName = 0x447866, kMapNameSlanted = 0x4478A2, kMapNameFar = 0x447BED, kMapSign = 0x4489CD;
// That page's picture: 1024 by 646 pixels of a drawing 2048, 4096 or 6144 wide, from a place in its 1024 by 646 units, on
// 640 by 440 of the 2D (0x4458D0: zoom, x, y, left, top, width, height, colour). The loop keeps the place in its frame.
inline constexpr uint32_t kMapPicture = 0x4458D0, kMapPictureFrom = 0x446F5A, kMapFrame = 0x24, kMapFrameY = 0x18, kMapFrameX = 0x1C, kMapFrameButtons = 0x120;
inline constexpr uint32_t kMapTexture = 0x8DC920, kMapDrawn = 0x72554C;  // and the zoom, x and y it was filled for
inline constexpr uint32_t kMapRelease = 0x449320;
inline constexpr uint32_t kMapPlace = 0x444A90, kMapPlaceOfTown = 0x4471F0;  // where a place of the world is on it; the loop's first call after its zones
inline constexpr uint32_t kMapUnderButtons = 0x444770;  // whether a place (edi, esi) is under its buttons or its lower edge
inline constexpr uint32_t kSpriteAt = 0x4BBA60, kMapEdgeFrom = 0x448362, kMapPlainEdgeFrom = 0x4484B2;  // the torn edge: with its corner for the buttons, and without
inline constexpr uint32_t kSpriteNode = 0x1C, kNodeChildren = 0xB8, kShapeProperties = 0xA4;  // what a sprite draws; a list: next, before, property
inline constexpr uint32_t kTexturing = 0x6C13F4, kTexturingMaps = 0x2C;  // that kind of them, and its textures
inline constexpr uint32_t kPictureAt = 0x4AF080;  // texture, four of its pixels, four of the 2D, colour, flags
// What can be clicked: how many zones, and their sides. (esi, edx) is in which: 0x42C6F0.
inline constexpr uint32_t kZoneAt = 0x42C6F0, kZones = 0x86C330, kZoneLeft = 0x86C010, kZoneRight = 0x86BCF0;
inline constexpr uint32_t kCourseColour = 0xC00000, kLoadTitle = 0x4B629A, kSaveTitle = 0x4B718A;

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
