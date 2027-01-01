# The game's picture, and what the settings menu does to it

Addresses are those of the GOG program at its own base (`recomp/src/game_addresses.hpp` holds the ones the runtime uses). They were read in the program. Seen in frames, at 4:3, 16:9 and 21:9: the menu, a page, the tavern, a town's page and sailing; the map at 4:3, 16:9 and 21:9, the governor's house at 16:9 only; both battles, the duel, the dance and sneaking at 4:3 and 21:9. Not seen yet: the films' own subtitles. At 21:9 a piece of plain light blue shows at the ballroom's left: a doorway's daylight of the game's own, which its 4:3 picture never reaches.

## How the game draws

**Its display mode.** `Config.ini`'s window size, full screen flag, gamma and filtering are read by `0x4D1A60` into `0x8CAC18` (width), `0x8CAC1C` (height) and `0x7263A4` (full screen). A width of 0 gives 800x600. `0x4D3AB0` changes the size while the game runs: the window, the 2D's camera and the device (`0x5C6870`) follow. The options page (`0x4B3640`, `0x4B40B0`) offers the modes Direct3D lists for the adapter, and asks for a confirmation within ten seconds. A flag for 16:9 (`0x8CAC36`) is read in two places and never set: the game always works in 4:3.

**Its cameras.** The engine keeps a camera's view as a frustum at a distance of 1: left, right, top, bottom, near and far at `+0x128`, and a byte for a parallel one at `+0x140`. Near is never under far / 10000 or 0.1 (`0x4CCE40`).

| Function | What it does with the frustum |
| --- | --- |
| `0x4FF510` | makes one from a diagonal field of view and a shape |
| `0x5373F0` | the planes that decide what is drawn |
| `0x5366D0` | the matrix from the world to the picture |
| `0x536EC0` | the ray under a pixel |
| `0x4FF9A0` | a Direct3DX projection, for what is laid over the picture: the water's mirror image |
| `0x5C6C70` | Direct3D's view, projection and viewport, before anything is drawn with the camera |

The world has one camera (`0x8E9FD8`). Every mode puts its own view in it: sailing and the battles by code, the town, the dance, the duel and the sneaking by copying the cameras their scenes bring. The water's mirror image is drawn into a texture by `0x4D4FE0` with the same lens.

**Its 2D** is a plane in front of cameras of its own: 640x480 units for the game's pages, labels and dials (`0x8E9FE0`, 640 units away), 1024x768 for its windows (first member of `0x8CAC40`). Both see exactly their plane: a frustum of ±0.5 by ±0.375. Text and pictures are quads in those planes. Films are copied into a texture and drawn as such a quad.

**A frame** (`0x4D1240`): a 2D backdrop if there is one, the depth cleared, the mirror image, then the world in passes (sky, sea, land, ships, effects), then the depth cleared and the 2D, then the windows.

**The pointer** is Windows' own. `0x42C170` takes the mouse's messages and keeps its place in 640x480 units (`0x8DC30C`, `0x8DC310`; a click's in `0x86C33C`, `0x86C340`), and the windows are asked first, with pixels (`0x5045A0`). `0x535B40` says where a place of the world is in the picture, for `0x4AE7D0` in the 2D's units; `0x4AE900` the ground under a place in the 2D. Every text of the 2D comes from `0x4B06C0`.

## How the options act

`host/game_picture.cpp` connects them: it fills in the menu's hooks (`ui/game_hooks.hpp`) and stands between Direct3D's front end and its renderer.

With each option at its default, every draw, clear and copy reaches the renderer as the game made it, and no word of the game's is changed.

### The picture's shape

The game goes on drawing a 4:3 picture of its own size, and the presenter shows that picture wider. So its cameras have to see more at the sides, and its 2D has to be drawn narrower.

`host/aspect.cpp` widens the frustum when one of the last five functions above reads it, and puts it back when the function returns. Nothing else in the game knows: a mode that copies, compares or animates its camera finds what it put there. Widened are cameras of the picture's own shape: one that draws into a texture (a portrait, a shadow) isn't, but for the water's mirror image, which lies over the picture, and for the game's second drawing of its whole picture at a cut from one view to another (`0x4AB800`, 1024x1024, faded out over the new view), for a glow (`0x4955D0`) and for what stands still behind a question or a message (`0x4CDA50`). In those the 2D goes where it does in the picture, and what is beside a page is as in the picture (`GamePicture::finish_copy`).

The last of them is read back and written to a plain texture of 1024x1024. `PictureRenderer::set_frozen` knows that texture again by its pixels and draws the picture itself in its place, as finely as it was rendered; it goes from side to side.

The plunder's division has nothing behind it, and shows the colour the sea was cleared with at a wider picture's rim: there it is cleared black (`GameView::clear_black`).

A picture narrower than 4:3 (5:4, an upright phone) sees as much more above and below instead, and its HUD goes to the top and the bottom. Shapes from 2:5 to 6:1 are filled; Auto is the window's own shape.

`open_view` ("View at sea and in battles") makes the same frustums up to half as large again, both ways, while sailing and in battles at sea and on land (`GameView::open_scene`, told by the loops' own question for the time). A battle on land scrolls where the pointer is at the picture's own rim, not anywhere beside the plane.

The 2D's cameras aren't widened. Each 2D draw gets its place by its viewport (`host/hud_layout.hpp`), so nothing is stretched, and the plane's sides are no longer a border. A place in the picture that the game asks for (`0x535B40`) is given to it in its plane's units, so what it writes beside troops or a town's way out is seen there, also past the plane's sides (`kWorldTexts`); the names of towns out of sight, which it puts at its picture's rim towards them, go to the wider picture's (`kRimText`). What the game keeps parked beside its plane isn't drawn. (A card cuts off whatever lies outside its viewport, which is the plane: a piece that reaches past it is drawn within and its viewport moved as far, `DrawPlan::slide`.)

A page or a backdrop that covers the plane, as one piece or many, has black beside it, whatever the world behind it shows there: the rooms people are met in are such a backdrop behind a few things of the world, and a town is a painting that the world's own camera sees, 2% larger than its view. A plain colour from one side of the plane to the other (a fade, a film's black bars) goes from side to side of the picture. A film, or anything else drawn from a texture written over and over, keeps its shape also with "Stretched". The game stretches its films over the picture without a draw (`StretchRect` at `0x4ABFDE`); `PictureRenderer::set_films` gives those copies their place. They have black bars of 40 of their 480 lines: where there is room beside a film these are cut off and the film is shown up to 1.2 times larger, unless something else is drawn on it (`host/film_bars.hpp`).

`beside_pages = blurred` shows the page itself there, blurred and half as bright (`gfx/d3d9/blurred_sides.hpp`): copies through four small images.

### The map

The game's map is a drawing 2048, 4096 or 6144 pixels wide, by the zoom. `0x4458D0` copies 1024 by 646 of them into a texture and draws it on 640 by 440 of the plane. On a wider picture `host/wide_map.cpp` has that function fill a texture for each side too and draws what lies beside the plane, as large as the middle (Hor+). The place it is scrolled to, which the loop keeps in its frame, goes only so far that the picture ends where the drawing does.

What stands on the map is drawn past the plane's sides by the game itself. The torn lower edge is drawn in strips: its corner with the buttons at the picture's right, its flat part beside it, turned round each time. `HudLayout` knows the map by the shape of its sides and moves what is drawn over that corner; the game's zones for the buttons (`0x86C010`) and its test whether a town is under them (`0x444770`) are moved as far, and the windows of the buttons get the pointer where they have them. The map scrolls where the pointer is at the picture's own rim. The page's row of pictures stays in the middle, where the other pages have it.

The drawing is twice the plane's width at the smallest zoom: on a picture wider than 8:3 the map ends there, with black beside it. With the HUD stretched, and on a picture narrower than 4:3, the map is the game's own. The treasure maps are another page, and stay 4:3.

### The HUD

* **Edges**: pieces that touch form a group, by where the last frame's were. A group in the outer third goes to the picture's side with the margin it had. A panel in a corner is a group of its own with what lies on it, also where a piece from the middle reaches it. What lies on a page that covers the plane stays on it, as does all of a 2D without the world behind it, and a text that stands at a place of the world stays there. The world's first picture after a page has its HUD at the sides at once.
* **Middle**: the plane stays in the middle.
* **Stretched**: the plane is as wide as the picture, but for a room's backdrop or a town's painting and what is on it: the things of the world in front have to fit it, and the places to click are its.
* **Insets**: the piece nearest to each corner goes to the distance asked for, and the rest of that corner's pieces with it; what stands by itself at the middle of a side goes to that distance too.
* **Size**: 50-150% for what stands at a side or in a corner, which keeps to it.
* On a phone nothing of it is under the camera or in the rounded corners (`SDL_GetWindowSafeArea`), unless it has insets of its own.

The mouse goes the other way: a message's place in the picture becomes the place of the plane that is seen there, through the group under it. A place past the plane's sides is beside everything for the game's own windows; for the world it is what is seen there. A controller's or finger's pointer is moved by the port and reaches all of the picture.

### The render resolution

`gfx/d3d9/d3d9_picture_renderer.cpp` makes the picture's image, its depth and any texture of the picture's size so many times larger, and takes viewports, scissors, clears and copies along. The game's own sizes are all it ever reads; a readback gets the average. Direct3D 9's half a pixel, which the vertex programs add, is one of the game's: it is taken back, and what fills the picture is laid so that the first and last pixel show what they do at 1x, without the line that lies beside a page in its texture. Changed while the game runs, the picture is resized and goes on. Without the memory for it the next lower one is used, and the menu says so.

### Anisotropic filtering

Textures with smaller levels that the world is drawn with are sampled with as many as asked for. The 2D isn't, nor a texture the game samples by its nearest texel.

### Finer textures

* **Less glitter far away.** About half of the game's textures come without smaller sizes: floors, walls, decks, sails and ropes among them. `host/texture_levels.hpp` makes them, in the texture's own format, on a thread of its own; one texture is read a frame. Its own size stays as it is. A cut-out keeps as much of itself at every size.
* **Textures far away.** The levels of the scene's textures are put off by half a level or a whole one.
* **Enlarged textures.** A program's variant (`Program::fine`) draws a texture that is shown larger than it is with a bicubic filter of sixteen texels, and makes sharp edges of its alpha (letters) as narrow as the picture allows. Where the texture is shown at about its own size or smaller nothing changes.

Textures the game draws into (the ships' mirror images, shadows, portraits; 256 or 512 pixels wide) are made larger by the render resolution's multiple, and their depth with them.

### Finer steps of colour

`fine_colours` gives what the game draws into without alpha (its picture, the sea's mirror and the shadows, which have 5 and 6 bits) 10 bits a colour (`PictureRenderer::set_fine_colors`); what it reads back is as it asked for. FSR 1 and FSR 3 then write half floats. The window takes a 10-bit format where its screen has one. Where it has 8 bits, the level between two is made of both, by a sequence that no two neighbours are near each other in. SMAA's last image follows the picture's; frame generation stays at 8 bits.

### The screen's own colours

`screen_colours` reads the ICC profile of the window's screen (`platform/screen_colours.hpp`). From its red, green and blue the last pass mixes those of an ordinary screen, in light; greys stay as they are. A profile of ordinary colours, or none, changes nothing.

### Films

`enlarged_films` draws the game's `StretchRect` of a film (`FilmEnlarger`): `finer` by a cubic filter that never goes past the four pixels around a place, `cleaner` with the edges of the 8x8 squares and the grain smoothed first, where a pixel differs little from its neighbours.

### Over the 3D scene

Soft shade in corners and a glow around what is bright (`gfx/d3d9/d3d9_scene_effects.hpp`) are laid over the finished scene, where FSR 3 would take it, before the 2D. The shade is worked out from the scene's depth with the projection most of it is drawn with, at every pixel from 16 places around it, and fades out towards the far plane. What is blended over the scene (smoke) is shaded with what is behind it.

### FSR 3

The draws of the world's camera, up to the first of the 2D's or to where the game empties the depth under it, go into the top left of the picture's image at the size and with the jitter the presenter asks for (`Presenter::scene`), textures' levels moved with it. `Presenter::end_scene` then makes the whole picture, and the 2D is drawn on that. The camera's motion is from this and the last frame's view and projection (`host/scene_motion.hpp`), of the camera most of the scene is drawn with: a sky has its own. A frame without the world (a page, a film) isn't touched.

**What moves.** The camera's motion and the depth are right only for what stands still and is in the depth. The sea, labels in the world, foam and flags write no depth, and ships, figures and balls move. So at the scene's end `host/object_motion.hpp` draws such things once more, into an image of motions of the scene's size, over its depth: each with the numbers and vertices of this picture, and with those the same thing had in the last one. The same thing is the one of the engine's object, as between two steps (timing.md). "The last one" is the last picture shown, so it is the same whether the game drew both or one is between two steps.

The programs for it are variants of the draw's own (`Program::motion`): the vertex program places a point twice, and the pixel program drops what the draw's alpha test drops and, for what is blended and not in the depth, what covers less than half. They are made when they are first needed, and kept with the other pipelines. Further back than a quarter of the picture's width counts as a jump, and has the camera's motion.

**What has no motion.** Particles and what adds light are drawn into a second image, of how much they cover. (Not land's own textures, which are added to one another on the same triangles: those are in the depth.) `fsr3_motion.comp` joins it all: the motion, and a mask of where FSR 3's history counts less, up to 0.9. The mask also has the places something fast has just left. FSR 3 sees those by itself for large things, but a sword's blade left a row of copies.

Shadows are not in it: they have the motion of the ground.

**Cost.** `--times` prints how many draws were made again and the processor's time for it.

**Frame generation** is off while pictures between two steps are drawn (timing.md): those are the game's own things at their own places, and a gap is filled once. It works in the other parts of the game, and with `frame_rate = original`. Its history starts again after each change.

### Texture packs

A texture is known by its size and a hash of its first level as the game wrote it, its format included. Files are `<width>x<height>_<hash>.png`, or `.dds` (DXT1 to DXT5, or 32 bits a pixel; its largest size is used), read from `textures/load` in the data folder and the folders in it, and saved to `textures/dump` (`host/texture_packs.hpp`). A texture written more than eight times (a film, a canvas), one written in parts, cubes and volumes are left out. Every replacement gets its smaller sizes, whatever its sides.

### Language

The GOG copy brings one language: `Assets/lang0.FPK` is the only language file there is. The menu therefore offers none.

## Less work for the graphics card

A tiled card (phones, the Raspberry Pi, Apple's) draws a pass in its own small memory and pays for what it loads at the start and stores at the end. So:

* **Passes** (`begin_pass`, `end_pass` in `gfx/d3d9/d3d9_vulkan_renderer.cpp`). A pass's commands are held until it ends and recorded then, when it is known what it needs. A clear of everything before the first draw is its load operation. A texture drawn earlier in the frame is made ready to be sampled as its own pass ends; before, the draw that sampled it split the picture's pass.
* **Depth.** Without FSR 3 nobody reads the picture's depth after the frame, and the next frame clears it. Once eight passes in a row began that way it isn't stored, except on a card with memory of its own, which gains nothing by that. If one doesn't after all, the log says so and every depth image is stored for the rest of the run; that one pass starts with the far depth. A stencil of one value everywhere isn't stored either. Where the device has lazily allocated memory the depth images are made in it and take none.
* **The picture isn't copied** to be shown: the presenter reads the renderer's own image, which `Frame::again` keeps (`gfx/present.hpp`).
* **Delay.** With low latency on, no more than one picture waits while the card draws another (`stay_close`), and with vsync the wait for the screen comes before the game reads its input where a turn and its picture fit in half a refresh (`ui/early_wait.hpp`).
* **Memory.** Once the card's is full, textures go to the computer's; what is drawn into never does, a lower resolution takes its place. What was refused for want of it (SMAA, FSR) is tried again with a smaller picture, or when it is turned on again.
* **The pass that shows it** samples each pixel once where the picture is as large as in the window, and the gamma ramp only once a ramp or a picture setting has changed a level.
* **A card too slow** for its pictures for five seconds (`ui/card_ease.hpp`) is spared first those above 60 a second, if the rate is the display's, then a multiple of the resolution at a time, if that is Auto. What the player chose stays, and the menu says what was lowered. The last thing lowered is raised again once the card's work for a picture (the resolution's: as it would be at the next multiple) has fitted the rate twice over for 15 seconds, longer each time it has to be lowered after all. Waiting for the screen is not counted as work. Another setting, or a phone that has cooled down, starts it afresh.

`--times` prints a frame's passes, the bytes they load and store, copies, clears outside a pass and barriers (`gfx/gpu_work.hpp`). FSR 3's own work isn't counted.
