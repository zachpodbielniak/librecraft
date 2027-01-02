/* craft-config-schema.c - every configuration option librecraft knows
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Adding an option is one row here.  Then run `make config-files` to
 * regenerate data/default-config.yaml and docs/configuration/options.org;
 * test-config-schema fails until you do, so the shipped default config can
 * never fall out of sync with what the program reads.
 *
 * Rows are ordered as they render: a section row precedes its children and
 * children are contiguous.  Keys are snake_case.  The client reads
 * ~/.config/librecraft/config.yaml; a dedicated server reads ./server.yaml.
 * Both use this one schema: the integrated (single-player) server takes its
 * settings from the client file's `server` section.
 */

#include "librecraft.h"

#include <string.h>
#include <stdlib.h>

#define S  CRAFT_CONFIG_TYPE_SECTION
#define B  CRAFT_CONFIG_TYPE_BOOLEAN
#define I  CRAFT_CONFIG_TYPE_INT
#define D  CRAFT_CONFIG_TYPE_DOUBLE
#define T  CRAFT_CONFIG_TYPE_STRING
#define E  CRAFT_CONFIG_TYPE_ENUM
#define L  CRAFT_CONFIG_TYPE_STRING_LIST
#define NF CRAFT_CONFIG_FLAG_NONE
#define CM CRAFT_CONFIG_FLAG_COMMENTED
#define RS CRAFT_CONFIG_FLAG_RESTART
#define SC CRAFT_CONFIG_FLAG_SECURITY

static const CraftConfigOption schema[] = {
	/* ── client ─────────────────────────────────────────────────────── */
	{ "client", S, NF, NULL, NULL, 0, 0, NULL,
	  "Settings of the game client (the `librecraft` program)." },

	{ "client.player", S, NF, NULL, NULL, 0, 0, NULL,
	  "Who you are in game." },
	{ "client.player.name", T, NF, "Player", NULL, 0, 0, NULL,
	  "Your player name: 3 to 16 letters, digits or underscores. Shown to other players and used as your save key on servers." },
	{ "client.auth", S, NF, NULL, NULL, 0, 0, NULL,
	  "Keys that prove who you are to servers that ask (as SSH keys do). Make one with `librecraft --generate-key` and give the server's operator its .pub line." },
	{ "client.auth.keys_directory", T, NF, "", NULL, 0, 0, NULL,
	  "Where your keys are (unencrypted Ed25519 keys in OpenSSH format, offered in file-name order); empty: keys/ beside this configuration file." },
	{ "client.auth.offer_ssh_key", B, NF, "false", NULL, 0, 0, NULL,
	  "Also offer ~/.ssh/id_ed25519 (unencrypted), after your own keys." },

	{ "client.display", S, NF, NULL, NULL, 0, 0, NULL,
	  "The game window." },
	{ "client.display.width", I, RS, "1280", NULL, 320, 16384, NULL,
	  "Window width in pixels (ignored in fullscreen)." },
	{ "client.display.height", I, RS, "720", NULL, 240, 16384, NULL,
	  "Window height in pixels (ignored in fullscreen)." },
	{ "client.display.fullscreen", B, NF, "false", NULL, 0, 0, NULL,
	  "Start in fullscreen (toggle in game with the fullscreen key)." },
	{ "client.display.vsync", B, RS, "true", NULL, 0, 0, NULL,
	  "Synchronise frames with the display refresh." },
	{ "client.display.fps_limit", I, NF, "0", NULL, 0, 1000, NULL,
	  "Frame rate cap; 0 leaves it to vsync (or unlimited without vsync)." },
	{ "client.display.gui_scale", I, NF, "0", NULL, 0, 6, NULL,
	  "Scale of menus and the HUD; 0 picks one from the window size." },

	{ "client.graphics", S, NF, NULL, NULL, 0, 0, NULL,
	  "Rendering quality and performance." },
	{ "client.graphics.view_distance", I, NF, "10", NULL, 2, 48, NULL,
	  "How many chunks (32 blocks each) you see horizontally; the server sends no more (and never more than its own view distance). Each step adds a ring of chunks to send, light, mesh and draw: lower it on slow machines." },
	{ "client.graphics.vertical_view_distance", I, NF, "4", NULL, 1, 24, NULL,
	  "How many chunks you see above and below you (sent by the server the same way)." },
	{ "client.graphics.fov", I, NF, "75", NULL, 30, 120, NULL,
	  "Vertical field of view in degrees." },
	{ "client.graphics.ambient_occlusion", B, NF, "true", NULL, 0, 0, NULL,
	  "Darken corners where blocks meet." },
	{ "client.graphics.smooth_lighting", B, NF, "true", NULL, 0, 0, NULL,
	  "Blend light between neighbouring blocks instead of flat per-face light." },
	{ "client.graphics.texture_array", B, NF, "true", NULL, 0, 0, NULL,
	  "Draw block textures from a GPU texture array, so textured faces merge into far fewer triangles. Turn off if blocks look wrong on an old GPU; the atlas is used then." },
	{ "client.graphics.animated_fluids", B, NF, "true", NULL, 0, 0, NULL,
	  "Flowing water, lava and crude oil move their texture the way they run, waterfalls pour, still water drifts (needs texture_array). Off freezes them." },
	{ "client.graphics.clouds", E, NF, "fancy", "off|fast|fancy", 0, 0, NULL,
	  "Cloud rendering." },
	{ "client.graphics.palette", E, RS, "vivid", "vivid|classic", 0, 0, NULL,
	  "The look of the world. vivid: bright and cool, a saturated azure sky with pale cyan horizons, lavender dawns and dusks, blue-lit nights, a brighter cooler light out of the sun, softer corner shading, brighter caves, the art lifted and a little cool, the Deep under an indigo haze. classic: the look before 0.32 (orange dawns and dusks, darker shade, the art as painted, the Deep in red). The sky and light change at once; textures and shading at the next start." },
	{ "client.graphics.particles", E, NF, "all", "all|decreased|minimal|off", 0, 0, NULL,
	  "Splash spray and ripples on water, lava and oil. all: waterfalls spray and ring and rivers ripple within 32 blocks; decreased: the same within 20 blocks, fewer at once; minimal: only splashes from something falling in and swimmers' wakes; off: none." },
	{ "client.graphics.blood", B, NF, "true", NULL, 0, 0, NULL,
	  "Blood when a creature is shot, hit or run over, and the stains it leaves for a minute and a half (0.127). Off: they still flinch and fall. How much there is follows client.graphics.particles." },
	{ "client.graphics.shadow_quality", E, RS, "medium", "low|medium|high", 0, 0, NULL,
	  "How far and how sharp sun shadows are. Each cascade draws the terrain again: low is one 1024 px cascade over 64 blocks, medium two over 96, high three 2048 px cascades over 220." },
	{ "client.graphics.shadows", B, NF, "true", NULL, 0, 0, NULL,
	  "Sun shadows (cascaded shadow maps). Turn off on slow GPUs." },
	{ "client.graphics.quality", E, NF, "auto", "auto|off|low|medium|high", 0, 0, NULL,
	  "The picture. auto: low on a Steam Deck or Steam Frame, else medium. off: the world drawn plainly, without any of the following. low, medium and high draw it with more than white: lamps, lava, screens and the sun glow, a film curve keeps bright places from washing out, the exposure follows slowly between light and dark, and rain leaves wet streets and puddles. They differ in what they cost: smoother edges and a wider glow from medium up, rings in the puddles, and with high puddles that mirror the houses. low suits a Steam Deck. A graphics card that cannot do it draws the picture of off." },
	{ "client.graphics.mesh_workers", I, RS, "0", NULL, 0, 256, NULL,
	  "Threads that build chunk meshes off the main thread; 0 uses one per CPU core minus two (at least one)." },
	{ "client.graphics.chunk_uploads_per_frame", I, NF, "8", NULL, 1, 256, NULL,
	  "Chunk meshes sent to the GPU per frame. Higher fills the world in faster, lower keeps frame times even." },
	{ "client.graphics.lod_levels", I, RS, "2", NULL, 0, 3, NULL,
	  "Levels of detail for far chunks: 0 draws every chunk at full detail; each level halves the resolution once more, so far terrain costs a quarter (then a sixteenth) of the triangles." },
	{ "client.graphics.lod_distance", I, RS, "4", NULL, 1, 48, NULL,
	  "Chunks around you drawn at full detail; beyond them level 1, beyond twice as far level 2, and so on." },
	{ "client.graphics.occlusion_culling", B, RS, "true", NULL, 0, 0, NULL,
	  "Skip chunks you cannot see through open cells (caves under the ground, the inside of hills). Turn off only to debug rendering." },
	{ "client.graphics.shadow_sky_culling", B, RS, "true", NULL, 0, 0, NULL,
	  "Leave chunks no sunlight reaches (deep rock, dark caves) out of the sun's shadow maps: they cannot shadow anything sunlit." },
	{ "client.graphics.lighting_thread", B, RS, "true", NULL, 0, 0, NULL,
	  "Compute block and sky light on a thread of its own instead of the main thread. Turn off only to debug lighting." },
	{ "client.graphics.light_updates_per_frame", I, NF, "131072", NULL, 4096, 16777216, NULL,
	  "With lighting_thread off: light cells the main thread may update per frame. Higher lights new terrain sooner, lower keeps frame times even." },
	{ "client.graphics.show_hands", B, NF, "true", NULL, 0, 0, NULL,
	  "Draw your arm and what you hold at the lower corners of the view (0.95)." },
	{ "client.graphics.show_fps", B, NF, "false", NULL, 0, 0, NULL,
	  "Show frames per second in the corner." },

	{ "client.audio", S, NF, NULL, NULL, 0, 0, NULL,
	  "Sound volumes from 0.0 (muted) to 1.0 (full)." },
	{ "client.audio.master_volume", D, NF, "1.0", NULL, 0.0, 1.0, NULL,
	  "Overall volume." },
	{ "client.audio.music_volume", D, NF, "0.5", NULL, 0.0, 1.0, NULL,
	  "Music volume." },
	{ "client.audio.effects_volume", D, NF, "1.0", NULL, 0.0, 1.0, NULL,
	  "Block, mob and machine sounds." },
	{ "client.audio.tinnitus_volume", D, NF, "0.5", NULL, 0.0, 1.0, NULL,
	  "How loud the ringing itself is played after a bang too many. 0 leaves only the dullness and the mark on the screen: for anybody whose own ears ring." },
	{ "client.audio.rooms", B, NF, "true", NULL, 0, 0, NULL,
	  "Sound goes round corners and through doors, is dull behind walls and rings in rooms and caves (0.94). Off, only distance and side count." },
	{ "client.audio.ambient_volume", D, NF, "0.8", NULL, 0.0, 1.0, NULL,
	  "Wind, water, caves and weather." },

	{ "client.controls", S, NF, NULL, NULL, 0, 0, NULL,
	  "Mouse and keyboard." },
	{ "client.controls.mouse_sensitivity", D, NF, "1.0", NULL, 0.05, 5.0, NULL,
	  "Mouse look speed multiplier." },
	{ "client.controls.invert_y", B, NF, "false", NULL, 0, 0, NULL,
	  "Moving the mouse up looks down." },
	{ "client.controls.train_view", E, NF, "outside", "outside|inside", 0, 0, NULL,
	  "Driving a train you see it from outside, behind and above the cab, or from the seat (0.121). The drive_view key changes it." },
	{ "client.controls.vehicle_view", E, NF, "inside", "outside|inside", 0, 0, NULL,
	  "The same for cars, trucks, boats and aircraft (0.121)." },
	{ "client.controls.keys", S, NF, NULL, NULL, 0, 0, NULL,
	  "Key bindings by key name: A-Z, 0-9, F1-F12, SPACE, ESCAPE, ENTER, TAB, BACKSPACE, LEFT_SHIFT, RIGHT_SHIFT, LEFT_CONTROL, RIGHT_CONTROL, LEFT_ALT, RIGHT_ALT, UP, DOWN, LEFT, RIGHT, SLASH, GRAVE, MOUSE_LEFT, MOUSE_RIGHT, MOUSE_MIDDLE." },
	{ "client.controls.keys.forward", T, NF, "W", NULL, 0, 0, NULL, "Walk forward." },
	{ "client.controls.keys.back", T, NF, "S", NULL, 0, 0, NULL, "Walk backward." },
	{ "client.controls.keys.left", T, NF, "A", NULL, 0, 0, NULL, "Strafe left." },
	{ "client.controls.keys.right", T, NF, "D", NULL, 0, 0, NULL, "Strafe right." },
	{ "client.controls.keys.jump", T, NF, "SPACE", NULL, 0, 0, NULL, "Jump; double tap to fly in creative." },
	{ "client.controls.keys.sneak", T, NF, "LEFT_SHIFT", NULL, 0, 0, NULL, "Sneak; descend while flying." },
	{ "client.controls.keys.sprint", T, NF, "LEFT_CONTROL", NULL, 0, 0, NULL, "Sprint." },
	{ "client.controls.keys.attack", T, NF, "MOUSE_LEFT", NULL, 0, 0, NULL, "Break blocks and attack." },
	{ "client.controls.keys.use", T, NF, "MOUSE_RIGHT", NULL, 0, 0, NULL, "Place blocks and use things." },
	{ "client.controls.keys.pick_block", T, NF, "MOUSE_MIDDLE", NULL, 0, 0, NULL, "Select the block you are looking at." },
	{ "client.controls.keys.inventory", T, NF, "E", NULL, 0, 0, NULL, "Open the inventory." },
	{ "client.controls.keys.drop", T, NF, "Q", NULL, 0, 0, NULL, "Drop the held item." },
	{ "client.controls.keys.chat", T, NF, "T", NULL, 0, 0, NULL, "Open chat." },
	{ "client.controls.keys.command", T, NF, "SLASH", NULL, 0, 0, NULL, "Open chat with a `/` typed." },
	{ "client.controls.keys.debug", T, NF, "F3", NULL, 0, 0, NULL, "Toggle the debug overlay." },
	{ "client.controls.keys.screenshot", T, NF, "F2", NULL, 0, 0, NULL, "Save a screenshot." },
	{ "client.controls.keys.fullscreen", T, NF, "F11", NULL, 0, 0, NULL, "Toggle fullscreen." },
	{ "client.controls.keys.reload", T, NF, "R", NULL, 0, 0, NULL, "Reload the held gun, or clear its jam (0.41)." },
	{ "client.controls.keys.zoom", T, NF, "Z", NULL, 0, 0, NULL, "Look through a scoped gun's scope while held (0.41)." },
	{ "client.controls.keys.party_mark", T, NF, "N", NULL, 0, 0, NULL,
	  "Mark what you look at for your party (0.72)." },
	{ "client.controls.keys.research", T, NF, "K", NULL, 0, 0, NULL, "Open the tech tree (0.44)." },
	{ "client.controls.keys.recipe_book", T, NF, "B", NULL, 0, 0, NULL,
	  "Open the recipe book: search every item, see how it is made and what it is for (0.45)." },
	{ "client.controls.keys.tracker", T, NF, "J", NULL, 0, 0, NULL,
	  "Show or hide the recipe tracker's sidebar while playing (0.45)." },
	{ "client.controls.keys.train_reverse", T, NF, "X", NULL, 0, 0, NULL,
	  "Driving a train: change direction (standing still) (0.48)." },
	{ "client.controls.keys.horn", T, NF, "H", NULL, 0, 0, NULL,
	  "Driving a train: sound the horn (or whistle) while held (0.48)." },
	{ "client.controls.keys.photo", T, NF, "P", NULL, 0, 0, NULL,
	  "Photo mode: a camera that flies free of you, and pictures without the HUD (0.88)." },
	{ "client.controls.keys.swap_hands", T, NF, "F", NULL, 0, 0, NULL,
	  "Swap what is in your hand with your off hand (0.95)." },
	{ "client.controls.keys.drive_view", T, NF, "F5", NULL, 0, 0, NULL,
	  "Driving: see the train or vehicle from outside, or from the seat (0.121)." },
	{ "client.controls.keys.go_inside", T, NF, "G", NULL, 0, 0, NULL,
	  "From a train's cab into the nearest car with a room, also while it runs, and from that car back into the cab (0.121)." },
	{ "client.controls.keys.light_head", T, NF, "L", NULL, 0, 0, NULL,
	  "In a train's cab or its cars: the headlights on or off (0.127)." },
	{ "client.controls.keys.light_cars", T, NF, "O", NULL, 0, 0, NULL,
	  "In a train's cab or its cars: the cars' lamps, one after the other: inside, inside and outside, outside, off (0.127)." },
	{ "client.controls.keys.light_left", T, NF, "COMMA", NULL, 0, 0, NULL,
	  "In a train's cab or its cars: the floodlights to the left (0.127)." },
	{ "client.controls.keys.light_right", T, NF, "PERIOD", NULL, 0, 0, NULL,
	  "In a train's cab or its cars: the floodlights to the right (0.127)." },
	{ "client.controls.pad", S, NF, NULL, NULL, 0, 0, NULL,
	  "Gamepads (0.51): every controller libregnum knows (Xbox, PlayStation, Switch Pro, the Steam Controller, the Steam Deck and the Steam Frame, any other as generic). The left stick moves, the right looks, the bumpers step the hotbar, menu pauses; each action below is a role of the controller presets (face-south, face-east, face-west, face-north, trigger-left, trigger-right, page-previous, page-next, stick-left-click, stick-right-click, dpad-up, dpad-down, dpad-left, dpad-right, view, menu; on Valve's pads also back-left-upper, back-right-upper, back-left-lower, back-right-lower (the grips: L4 R4 L5 R5), quick-access, left-trackpad-click and right-trackpad-click (0.53); empty: none). See docs/gameplay/controllers.org." },
	{ "client.controls.pad.enabled", B, NF, "true", NULL, 0, 0, NULL,
	  "Read the first gamepad." },
	{ "client.controls.pad.preset", T, NF, "auto", NULL, 0, 0, NULL,
	  "auto (a Steam Deck's or Steam Frame's own controls are labelled as theirs), deck, frame or none." },
	{ "client.controls.pad.look_speed", D, NF, "160", NULL, 10, 720, NULL,
	  "Degrees a second the right stick turns the view, pushed all the way." },
	{ "client.controls.pad.deadzone", D, NF, "0.15", NULL, 0, 0.9, NULL,
	  "How far a stick moves before it counts." },
	{ "client.controls.pad.invert_y", B, NF, "false", NULL, 0, 0, NULL,
	  "Push the right stick up to look down." },
	{ "client.controls.pad.rumble", B, NF, "true", NULL, 0, 0, NULL,
	  "Shake the pad when hurt, in explosions, firing, and driving a train." },
	{ "client.controls.pad.steam", B, NF, "true", NULL, 0, 0, NULL,
	  "Read Valve's pads (the 2015 and 2026 Steam Controllers, the Steam Deck's controls) straight from the kernel's hid-steam driver, without the Steam client: their back grips, quick access button, trackpads, gyro and rumble (0.53). Under the Steam client the pad is Steam's virtual one instead." },
	{ "client.controls.pad.gyro", T, NF, "always", NULL, 0, 0, NULL,
	  "Aim with the pad's gyro where it has one (the 2026 Steam Controller, the Steam Deck): always, off, or touch (only while a thumb is on the right trackpad) (0.53)." },
	{ "client.controls.pad.gyro_sensitivity", D, NF, "2", NULL, 0.1, 10, NULL,
	  "View degrees per degree the pad turns (1: the view turns as far as the pad; 2-4 for a screen across the room)." },
	{ "client.controls.pad.gyro_space", T, NF, "player", NULL, 0, 0, NULL,
	  "player: turning left turns the view left however the pad is tilted (by gravity); local: around the pad's own axes." },
	{ "client.controls.pad.gyro_ratchet", T, NF, "back-right-upper", NULL, 0, 0, NULL,
	  "Hold this button to stop the gyro while you re-centre the pad, like lifting a mouse (a role, as above; empty: none)." },
	{ "client.controls.pad.gyro_invert_y", B, NF, "false", NULL, 0, 0, NULL,
	  "Tilt the pad up to look down." },
	{ "client.controls.pad.trackpad_speed", D, NF, "180", NULL, 10, 720, NULL,
	  "Degrees the view turns for a swipe across the whole right trackpad (Steam Deck, 2026 Steam Controller), like a mouse." },
	{ "client.controls.pad.jump", T, NF, "face-south", NULL, 0, 0, NULL,
	  "Jump." },
	{ "client.controls.pad.sneak", T, NF, "face-east", NULL, 0, 0, NULL,
	  "Sneak; out of a vehicle or train." },
	{ "client.controls.pad.sprint", T, NF, "stick-left-click", NULL, 0, 0, NULL,
	  "Sprint." },
	{ "client.controls.pad.attack", T, NF, "trigger-right", NULL, 0, 0, NULL,
	  "Attack, dig, fire." },
	{ "client.controls.pad.use", T, NF, "trigger-left", NULL, 0, 0, NULL,
	  "Use, place, aim a gun." },
	{ "client.controls.pad.pick_block", T, NF, "back-left-upper", NULL, 0, 0, NULL,
	  "Creative: pick the block aimed at (a Valve pad's L4 grip; none on pads without grips)." },
	{ "client.controls.pad.inventory", T, NF, "face-north", NULL, 0, 0, NULL,
	  "The inventory." },
	{ "client.controls.pad.drop", T, NF, "dpad-down", NULL, 0, 0, NULL,
	  "Drop the held item." },
	{ "client.controls.pad.chat", T, NF, "dpad-up", NULL, 0, 0, NULL,
	  "Open the chat." },
	{ "client.controls.pad.reload", T, NF, "face-west", NULL, 0, 0, NULL,
	  "Reload the held gun." },
	{ "client.controls.pad.zoom", T, NF, "stick-right-click", NULL, 0, 0, NULL,
	  "Look through a scope." },
	{ "client.controls.pad.research", T, NF, "dpad-left", NULL, 0, 0, NULL,
	  "The tech tree." },
	{ "client.controls.pad.recipe_book", T, NF, "dpad-right", NULL, 0, 0, NULL,
	  "The recipe book." },
	{ "client.controls.pad.tracker", T, NF, "view", NULL, 0, 0, NULL,
	  "The recipe tracker's sidebar." },
	{ "client.controls.pad.party_mark", T, NF, "", NULL, 0, 0, NULL,
	  "Mark what you look at for your party (0.72)." },
	{ "client.controls.pad.quick", T, NF, "quick-access", NULL, 0, 0, NULL,
	  "Valve's pads: the quick access (...) button opens the recipe book too (0.53)." },
	{ "client.controls.pad.train_reverse", T, NF, "face-west", NULL, 0, 0, NULL,
	  "Driving a train: change direction." },
	{ "client.controls.pad.horn", T, NF, "stick-left-click", NULL, 0, 0, NULL,
	  "Driving a train: the horn." },
	{ "client.controls.pad.photo", T, NF, "back-left-lower", NULL, 0, 0, NULL,
	  "Photo mode (0.88); on a pad without back buttons it is in the pause menu." },
	{ "client.controls.pad.swap_hands", T, NF, "back-right-lower", NULL, 0, 0, NULL,
	  "Swap what is in your hand with your off hand (0.95); on a pad without back buttons bind it, or type /swap." },
	{ "client.controls.pad.drive_view", T, NF, "view", NULL, 0, 0, NULL,
	  "Driving: see the train or vehicle from outside, or from the seat (0.121). In a seat the button does not show or hide the recipe tracker." },
	{ "client.controls.pad.go_inside", T, NF, "stick-right-click", NULL, 0, 0, NULL,
	  "From a train's cab into the nearest car with a room, and back (0.121)." },
	{ "client.controls.pad.light_head", T, NF, "dpad-up", NULL, 0, 0, NULL,
	  "Driving a train: the headlights on or off (0.127). The four light buttons mean this only in a train's cab." },
	{ "client.controls.pad.light_cars", T, NF, "dpad-down", NULL, 0, 0, NULL,
	  "Driving a train: the cars' lamps: inside, inside and outside, outside, off (0.127)." },
	{ "client.controls.pad.light_left", T, NF, "dpad-left", NULL, 0, 0, NULL,
	  "Driving a train: the floodlights to the left (0.127)." },
	{ "client.controls.pad.light_right", T, NF, "dpad-right", NULL, 0, 0, NULL,
	  "Driving a train: the floodlights to the right (0.127)." },
	{ "client.recipes", S, NF, NULL, NULL, 0, 0, NULL,
	  "The recipe book (B) and the recipe tracker (0.45)." },
	{ "client.recipes.hud_tracker", B, NF, "true", NULL, 0, 0, NULL,
	  "Show the recipe tracker's goals (what to gather, what to make next) at the side of the screen while playing (0.45)." },

	{ "client.guide", S, NF, NULL, NULL, 0, 0, NULL,
	  "The guide for new players (0.71)." },
	{ "client.guide.show", B, NF, "true", NULL, 0, 0, NULL,
	  "Show the guide's current step at the side of the screen (0.71). /guide off stops it for one world." },

	{ "client.brain", S, NF, NULL, NULL, 0, 0, NULL,
	  "The game playing itself (0.97, docs/control/brain.org): only ever on in a game started with --control, when librecraftctl or an MCP client says so." },
	{ "client.brain.provider", E, NF, "auto", "auto|typesafe|ollama|none", 0, 0, NULL,
	  "Who reads what the guide asks for. typesafe: Jev, with the key in the environment's TYPESAFE_API_KEY. ollama: a model on this machine. none: the game's own list of words. auto: typesafe when there is a key, else none. Only the guide's own text is ever sent." },
	{ "client.brain.model", T, NF, "", NULL, 0, 0, NULL,
	  "The decision model; empty is the provider's own choice." },

	{ "client.multiplayer", S, NF, NULL, NULL, 0, 0, NULL,
	  "Joining servers." },
	{ "client.multiplayer.servers", L, CM, "", NULL, 0, 0, "Home=play.example.com,LAN=192.168.1.10:26565",
	  "Your server list as name=address entries. An address is host, host:port or [ipv6]:port; without a port the _librecraft._tcp SRV record of host is looked up, then port 26565 is used." },
	{ "client.multiplayer.last_server", T, NF, "", NULL, 0, 0, NULL,
	  "The address joined last (filled in by the game)." },
	{ "client.multiplayer.resolve_srv", B, NF, "true", NULL, 0, 0, NULL,
	  "Look up _librecraft._tcp SRV records for addresses given without a port." },
	{ "client.multiplayer.connect_timeout", I, NF, "10", NULL, 1, 300, NULL,
	  "Seconds to wait for a server to answer." },

	{ "client.computers", S, NF, NULL, NULL, 0, 0, NULL,
	  "In-game computers, as far as this client is concerned." },
	{ "client.computers.crispy_enabled", B, SC, "false", NULL, 0, 0, NULL,
	  "Allow computers in single-player worlds to run crispy (native C) programs. Native programs run with this program's full privileges: enable only for code you trust." },
	{ "client.computers.allow_joining_crispy_servers", B, SC, "false", NULL, 0, 0, NULL,
	  "Join servers that run crispy computers without asking first. Native programs run on the server, not on your machine, but such servers trust every player with native code." },

	{ "client.mods", S, NF, NULL, NULL, 0, 0, NULL,
	  "Client-side mods (side `client` or `both`)." },
	{ "client.mods.enabled", B, RS, "true", NULL, 0, 0, NULL,
	  "Load mods at all." },
	{ "client.mods.paths", L, CM, "", NULL, 0, 0, "~/.local/share/librecraft/mods",
	  "More directories searched for mods, before ~/.local/share/librecraft/mods, where the Mods screen installs them." },
	{ "client.mods.disabled", L, CM, "", NULL, 0, 0, "example_hud",
	  "Mod ids never loaded, even when found." },

	{ "client.screenshots", S, NF, NULL, NULL, 0, 0, NULL,
	  "Screenshots." },
	{ "client.screenshots.directory", T, NF, "", NULL, 0, 0, NULL,
	  "Where screenshots go; empty uses the XDG pictures directory's librecraft folder." },

	{ "client.photo", S, NF, NULL, NULL, 0, 0, NULL,
	  "Photo mode (0.88): the photo key, or Photo Mode in the pause menu." },
	{ "client.photo.distance", D, NF, "32", NULL, 4, 64, NULL,
	  "How far the camera may fly from its player, in blocks. It needs a clear line to the player as well." },
	{ "client.photo.pause", B, NF, "true", NULL, 0, 0, NULL,
	  "Stop the world while photo mode is open, where a world can be paused: alone in single player." },
	{ "client.photo.show_player", B, NF, "true", NULL, 0, 0, NULL,
	  "Show yourself in the picture. Photo mode's own switch changes this." },
	{ "client.photo.speed", D, NF, "6", NULL, 0.5, 30, NULL,
	  "How fast the camera flies, blocks a second; sprint is three times that, Alt a quarter." },
	{ "client.photo.size", E, NF, "window", "window|1080p|1440p|4k", 0, 0, NULL,
	  "How large pictures are: as the window, 1920 x 1080, 2560 x 1440 or 3840 x 2160." },
	{ "client.photo.trace_samples", I, NF, "128", NULL, 1, 4096, NULL,
	  "Ray traced pictures: light paths for each pixel. Four times as many halve the noise." },
	{ "client.photo.trace_seconds", I, NF, "180", NULL, 5, 3600, NULL,
	  "Ray traced pictures: the longest one may take; it is then finished with the paths it has." },
	{ "client.photo.trace_threads", I, NF, "0", NULL, 0, 256, NULL,
	  "Ray traced pictures: processor threads to use; 0 takes half of them and leaves the rest to the game." },
	{ "client.photo.trace_distance", I, NF, "96", NULL, 32, 512, NULL,
	  "Ray traced pictures: how many blocks around the camera are in them." },
	{ "client.photo.trace_memory", I, NF, "1536", NULL, 256, 16384, NULL,
	  "Ray traced pictures: about how many MB one may use. The picture gets smaller, then what is far is left out, to stay within it." },

	{ "client.cutscenes", S, NF, NULL, NULL, 0, 0, NULL,
	  "Cutscenes (0.89): a few seconds of film when something worth watching happens. The world goes on meanwhile; any movement key ends one." },
	{ "client.cutscenes.enabled", B, NF, "true", NULL, 0, 0, NULL,
	  "Play cutscenes at all." },
	{ "client.cutscenes.letterbox", B, NF, "true", NULL, 0, 0, NULL,
	  "Black bars above and below, as in a cinema." },
	{ "client.cutscenes.subtitles", B, NF, "true", NULL, 0, 0, NULL,
	  "Show a scene's lines of text." },
	{ "client.cutscenes.once", B, NF, "false", NULL, 0, 0, NULL,
	  "Seen once is enough: no scene plays a second time." },
	{ "client.cutscenes.disabled", L, CM, "", NULL, 0, 0, "blast_door",
	  "Scenes that never play, by name: rocket_launch, crew_launch, mars_landing, mars_touchdown, blast_door, colossus, datacenter, or a mod's." },

	{ "client.integrated_server", S, NF, NULL, NULL, 0, 0, NULL,
	  "The server single-player worlds run on inside the client. Its gameplay settings are in the `server` section of this file." },
	{ "client.integrated_server.saves_directory", T, NF, "", NULL, 0, 0, NULL,
	  "Where single-player worlds are kept; empty uses ~/.local/share/librecraft/saves." },
	{ "client.integrated_server.open_to_lan", B, NF, "false", NULL, 0, 0, NULL,
	  "Let others on your network join your single-player world on server.network.port." },

	/* ── server ─────────────────────────────────────────────────────── */
	{ "server", S, NF, NULL, NULL, 0, 0, NULL,
	  "Settings of a server: `librecraft-server` and the single-player server inside the client." },
	{ "server.motd", T, NF, "A librecraft server", NULL, 0, 0, NULL,
	  "Message shown in the server list." },

	{ "server.network", S, NF, NULL, NULL, 0, 0, NULL,
	  "Listening and connections." },
	{ "server.network.bind_address", T, RS, "::", NULL, 0, 0, NULL,
	  "Address to listen on; `::` is every IPv6 and IPv4 address." },
	{ "server.network.port", I, RS, "26565", NULL, 0, 65535, NULL,
	  "TCP port; 0 picks a free one (printed at startup). Publish an SRV record (_librecraft._tcp.example.com. SRV 0 5 PORT host.example.com.) so players can join with just a host name on a non-default port." },
	{ "server.network.max_players", I, NF, "20", NULL, 1, 100000, NULL,
	  "Players allowed online at once." },
	{ "server.network.timeout", I, NF, "30", NULL, 5, 600, NULL,
	  "Seconds without traffic before a player is disconnected." },
	{ "server.network.compression_threshold", I, NF, "256", NULL, 0, 1048576, NULL,
	  "Packets at least this many bytes are zlib-compressed; 0 compresses everything." },
	{ "server.network.max_packets_per_second", I, NF, "500", NULL, 10, 100000, NULL,
	  "Packets a player may send per second before being disconnected for flooding." },
	{ "server.network.tls", S, NF, NULL, NULL, 0, 0, NULL,
	  "Encrypt connections with TLS." },
	{ "server.network.tls.enabled", B, RS, "false", NULL, 0, 0, NULL,
	  "Require TLS; clients connect with TLS automatically when the server asks." },
	{ "server.network.tls.certificate", T, RS, "", NULL, 0, 0, NULL,
	  "PEM certificate chain file." },
	{ "server.network.tls.key", T, RS, "", NULL, 0, 0, NULL,
	  "PEM private key file." },

	{ "server.web", S, NF, NULL, NULL, 0, 0, NULL,
	  "The web listener: plain HTTP for an HTTPS terminator in front of it (nginx, Caddy, a Cloudflare Tunnel). Players connect with a WebSocket (wss://your.domain/librecraft through the proxy); /api/status answers health checks; the web portal (server.web.portal: a live map, who is online, chat) is served here too." },
	{ "server.web.enabled", B, RS, "false", NULL, 0, 0, NULL,
	  "Listen for the web (the TCP port keeps working either way)." },
	{ "server.web.bind_address", T, RS, "127.0.0.1", NULL, 0, 0, NULL,
	  "Address the web listener binds: 127.0.0.1 for a proxy on this machine (cloudflared, nginx), `::` for every address." },
	{ "server.web.port", I, RS, "26580", NULL, 0, 65535, NULL,
	  "HTTP port; 0 picks a free one (printed at startup). Point the proxy at http://127.0.0.1:PORT (it must forward WebSocket upgrades)." },
	{ "server.web.websocket_path", T, RS, CRAFT_WEBSOCKET_PATH, NULL, 0, 0, NULL,
	  "Path players connect to: ws://HOST:PORT/librecraft directly, or wss://your.domain/librecraft through the proxy." },
	{ "server.web.status_api", B, RS, "true", NULL, 0, 0, NULL,
	  "Answer GET /api/status with JSON (version, protocol, motd, players online), for health checks and monitoring." },
	{ "server.web.trusted_proxies", L, RS, "127.0.0.1,::1", NULL, 0, 0, NULL,
	  "Proxies (addresses or networks such as 10.0.0.0/8) allowed to name the real client in CF-Connecting-IP, X-Real-IP or X-Forwarded-For; the logs then show the player's address instead of the proxy's. Headers from anyone else are ignored." },
	{ "server.web.address_header", E, RS, "x-forwarded-for", "x-forwarded-for|cf-connecting-ip|x-real-ip", 0, 0, NULL,
	  "Which header a trusted proxy names the client in; only that one is read. x-forwarded-for (the rightmost address no trusted proxy added) suits nginx and Caddy, which append to it but pass a client's own X-Real-IP and CF-Connecting-IP through; cf-connecting-ip only when every request comes through Cloudflare (which overwrites it); x-real-ip only when the proxy sets it itself." },

	{ "server.web.portal", S, NF, NULL, NULL, 0, 0, NULL,
	  "The web portal at / of the web listener: a live map with every player on it, who is online, the chat (read and write) and, for administrators, the console, kicks and portal accounts. Players sign in with /portal code or /portal password in game; the first administrator with the setup code the server prints at startup." },
	{ "server.web.portal.enabled", B, RS, "false", NULL, 0, 0, NULL,
	  "Serve the portal (needs server.web.enabled). Without it / answers a line of plain text." },
	{ "server.web.portal.title", T, RS, "", NULL, 0, 0, "My Server",
	  "The portal's title; empty uses server.motd." },
	{ "server.web.portal.public_url", T, RS, "", NULL, 0, 0, "https://play.example.com",
	  "Where players reach the portal, told with /portal code (\"Sign in at ...\"). Informational only." },
	{ "server.web.portal.auth", S, NF, NULL, NULL, 0, 0, NULL,
	  "Who may see and do what. Roles: viewer (map, players, chat to read), player (also chat), admin (also console commands, kicks, accounts)." },
	{ "server.web.portal.auth.enabled", B, SC, "true", NULL, 0, 0, NULL,
	  "Require signing in. Off lets every visitor in as anonymous_role: only for a private network, never behind a public proxy." },
	{ "server.web.portal.auth.anonymous_role", E, SC, "viewer", "viewer|player|admin", 0, 0, NULL,
	  "The role of every visitor while auth is off (guests pick a name to chat)." },
	{ "server.web.portal.auth.public_map", B, SC, "false", NULL, 0, 0, NULL,
	  "With auth on, let visitors who are not signed in see the map, the players and the chat (read only)." },
	{ "server.web.portal.auth.accounts_file", T, RS, "portal-accounts.yaml", NULL, 0, 0, NULL,
	  "Where portal accounts are kept (PBKDF2 password verifiers, mode 0600); a relative path is beside the configuration file. Empty keeps them in memory only." },
	{ "server.web.portal.auth.session_hours", I, SC, "168", NULL, 1, 8760, NULL,
	  "How long a sign-in lasts." },
	{ "server.web.portal.auth.secure_cookies", B, SC, "false", NULL, 0, 0, NULL,
	  "Mark the sign-in cookie Secure (sent over HTTPS only): turn on when the portal is reached through an HTTPS proxy." },
	{ "server.web.portal.auth.login_attempts_per_minute", I, SC, "10", NULL, 1, 1000, NULL,
	  "Sign-in attempts (password, code or setup) allowed per client address per minute." },
	{ "server.web.portal.chat", S, NF, NULL, NULL, 0, 0, NULL,
	  "The chat on the portal." },
	{ "server.web.portal.chat.enabled", B, RS, "true", NULL, 0, 0, NULL,
	  "Show the chat, and let players and administrators write to it (as [web] <name>)." },
	{ "server.web.portal.chat.history", I, RS, "200", NULL, 10, 10000, NULL,
	  "Chat lines a page shows when it opens." },
	{ "server.web.portal.map", S, NF, NULL, NULL, 0, 0, NULL,
	  "The live map: the world from above, drawn on the server as PNG tiles (128 pixels, 1, 2 or 4 blocks a pixel)." },
	{ "server.web.portal.map.enabled", B, RS, "true", NULL, 0, 0, NULL,
	  "Draw the map." },
	{ "server.web.portal.map.show_players", B, RS, "true", NULL, 0, 0, NULL,
	  "Show where players are to everyone; off shows positions to administrators only." },
	{ "server.web.portal.map.radius", I, RS, "16384", NULL, 0, 1000000, NULL,
	  "Draw only this many blocks around the spawn (0: everywhere). Far tiles cost CPU to generate; this keeps a visitor from making the server draw the whole world." },
	{ "server.web.portal.map.refresh_seconds", I, RS, "5", NULL, 1, 3600, NULL,
	  "How often edited chunks are copied to the map (building shows up within this time)." },
	{ "server.web.portal.map.threads", I, RS, "2", NULL, 1, 64, NULL,
	  "Threads drawing map tiles." },
	{ "server.web.portal.map.cache_columns", I, RS, "4096", NULL, 0, 1000000, NULL,
	  "Chunk columns (32 x 32 blocks) kept summarised, about 4 KiB each." },
	{ "server.web.portal.map.cache_tiles", I, RS, "1024", NULL, 0, 1000000, NULL,
	  "Drawn tiles kept, some 10 to 30 KiB each." },

	{ "server.world", S, NF, NULL, NULL, 0, 0, NULL,
	  "The world a dedicated server plays, and defaults for new worlds. Height limits are fixed when a world is created." },
	{ "server.world.directory", T, RS, "world", NULL, 0, 0, NULL,
	  "World save directory, relative to the server's working directory." },
	{ "server.world.seed", T, CM, "", NULL, 0, 0, "librecraft",
	  "Seed for a new world: a number, or any text (hashed). Empty picks a random seed." },
	{ "server.world.daylight_cycle", B, NF, "true", NULL, 0, 0, NULL,
	  "The time of day moves on (a day is 20 minutes). Off holds it where it is, for building or screenshots; /time set still changes it." },
	{ "server.world.mode", T, NF, "survival", NULL, 0, 0, NULL,
	  "World mode for a new world (0.54): survival, or any mode in data/modes/ or a mod's modes/ (zombie-survival, haul-or-nothing, ...). A mode is a world-wide ruleset: its generator, the inventory players carry, what death does, thirst and warmth, what spawns, how players hold ground. A world keeps the mode it was made with. See docs/gameplay/modes.org." },
	{ "server.world.generator", E, NF, "mode", "mode|overworld4|city4|mainline3|overworld3|city3|mainline2|city2|mainline|overworld2|city|overworld|classic|default|flat|void", 0, 0, NULL,
	  "Terrain generator for a new world: mode (0.54: the world mode's own; survival's is overworld4), overworld4 (0.97: grass by climate, open oil pools and biomes that blend into each other in patches), city4 (0.97: overworld4's land with cities, towns, villages, farms, highways and railways; data/worldgen/city2.yaml), mainline3 (0.97: city4's land with railways that never end through its towns, and stops along them; data/worldgen/mainline.yaml), overworld3, city3 and mainline2 (the same three with biomes that mix column by column), city2 and mainline (the older two, whose upper floors no stairs reach), overworld2 and city (the same two before 0.67, with hard biome edges and square towns), overworld (biomes of many sizes, rivers, vast caves, structures), classic (the terrain before 0.15; `default` is its old name), flat or void. A world keeps the generator it was made with." },
	{ "server.world.min_y", I, NF, "-256", NULL, -8192, 0, NULL,
	  "Lowest block of a new world. Rounded down to a multiple of 32 (one chunk)." },
	{ "server.world.max_y", I, NF, "511", NULL, 31, 8191, NULL,
	  "Highest block of a new world. Rounded up to one below a multiple of 32." },
	{ "server.world.sea_level", I, NF, "64", NULL, -8192, 8191, NULL,
	  "Water surface height for the classic generator (the overworld's is in data/worldgen/overworld.yaml)." },
	{ "server.world.border", I, NF, "1000000", NULL, 1024, 1048576, NULL,
	  "Distance from 0,0 to the world border along X and Z, in blocks." },
	{ "server.world.spawn_radius", I, NF, "16", NULL, 0, 1024, NULL,
	  "New players appear within this many blocks of the spawn point." },
	{ "server.world.backup_directory", T, NF, "", NULL, 0, 0, NULL,
	  "Where a world is backed up (as a .tar.zst archive) before an upgrade to a newer save format. Empty uses a `backups` directory beside the world." },
	{ "server.world.autosave_interval", I, NF, "300", NULL, 0, 86400, NULL,
	  "Seconds between saves of changed chunks; 0 saves only on shutdown and after players leave: shortly after one who used a job board or bank terminal, at most once a minute for others." },

	{ "server.gameplay", S, NF, NULL, NULL, 0, 0, NULL,
	  "Rules of play. Worlds keep their own values once created; these are the defaults." },
	{ "server.gameplay.default_gamemode", E, NF, "survival", "survival|creative|spectator", 0, 0, NULL,
	  "Mode for players joining for the first time." },
	{ "server.gameplay.difficulty", E, NF, "normal", "peaceful|easy|normal|hard", 0, 0, NULL,
	  "Peaceful spawns no monsters and regenerates health; harder levels mean more and stronger monsters." },
	{ "server.gameplay.hardcore", B, NF, "false", NULL, 0, 0, NULL,
	  "Death is permanent: a dead player becomes a spectator." },
	{ "server.gameplay.pvp", B, NF, "true", NULL, 0, 0, NULL,
	  "Players can hurt each other." },
	{ "server.gameplay.allow_flight", B, NF, "false", NULL, 0, 0, NULL,
	  "Do not kick survival players who appear to fly (needed by some mods)." },
	{ "server.gameplay.chunk_loaders_per_player", I, NF, "2", NULL, 0, 64, NULL,
	  "Chunk loaders a player may place (operators any number). A powered chunk loader keeps the 3 x 3 x 3 chunks around it loaded and ticking with nobody near: remote pump stations, wells, farms. Each loaded area costs the server its ticking; 0 lets only operators place them." },
	{ "server.gameplay.inventory", E, NF, "mode", "mode|classic|grid", 0, 0, NULL,
	  "The inventory players carry (0.55): mode (the world mode's: classic in survival, grid in zombie-survival and haul-or-nothing), classic (36 slots and armour) or grid (Tarkov-like: pockets, a rig, a backpack and a secure container, items by size). Applies to players as they join. See docs/gameplay/inventory-grid.org." },
	{ "server.gameplay.keep_inventory", B, NF, "false", NULL, 0, 0, NULL,
	  "Players keep their items when they die." },
	{ "server.gameplay.spawn_protection", I, NF, "15", NULL, 0, 300, NULL,
	  "Seconds nobody can attack a player who respawned or just joined (0.96). It starts when they move, at the latest after a minute, and ends at once when they attack. Whoever prowled near a respawn is sent away, and nothing hostile appears round it for another minute. 0 turns all of that off." },
	{ "server.gameplay.spawn_monsters", B, NF, "true", NULL, 0, 0, NULL,
	  "Monsters spawn in the dark (never on peaceful), and in the world modes the people and zombies of their spawn lists." },
	{ "server.gameplay.spawn_animals", B, NF, "true", NULL, 0, 0, NULL,
	  "Animals spawn on grass." },
	{ "server.gameplay.territory", B, NF, "true", NULL, 0, 0, NULL,
	  "In the world modes with towns, factions hold districts, patrol them and fight over them (0.77)." },
	{ "server.gameplay.day_length", I, NF, "1200", NULL, 60, 86400, NULL,
	  "Seconds in one full day and night." },
	{ "server.gameplay.explosions_break_blocks", B, NF, "true", NULL, 0, 0, NULL,
	  "Explosions destroy terrain (structural collapse follows)." },
	{ "server.gameplay.gases", B, NF, "true", NULL, 0, 0, NULL,
	  "Fumes of what burns stay in closed rooms and use up their oxygen, and deep coal seams may let gas out that a flame sets off (docs/gameplay/gases.org)." },
	{ "server.gameplay.tinnitus", D, NF, "1.0", NULL, 0, 5, NULL,
	  "How long ears ring after loud shots and blasts without ear protection (docs/gameplay/combat/hearing.org): 1 as they would, 0 never." },
	{ "server.gameplay.fire_spreads", B, NF, "true", NULL, 0, 0, NULL,
	  "Fire spreads to flammable blocks." },
	{ "server.pollution", S, NF, NULL, NULL, 0, 0, NULL,
	  "The air (0.47): what burning and industry put in it is in data/pollution.yaml; see docs/gameplay/pollution.org." },
	{ "server.pollution.enabled", B, NF, "true", NULL, 0, 0, NULL,
	  "Generators, furnaces, vehicles, machines and fires pollute the air: smog, acid rain that slows crops and wears farmland, and bad air that slows healing. Off: the air stays clean." },
	{ "server.pollution.rate_scale", D, NF, "1.0", NULL, 0, 100, NULL,
	  "Multiplies every emission: 0.5 halves how dirty everything is, 2 doubles it." },
	{ "server.economy", S, NF, NULL, NULL, 0, 0, NULL,
	  "The player economy (0.50): accounts, payments, vending machines; see docs/gameplay/economy.org." },
	{ "server.economy.transfer_cap", I, NF, "100000", NULL, 0, 1000000000, NULL,
	  "The most coins one payment or purchase may move (0: no limit; deposits and withdrawals at a bank terminal are not capped)." },
	{ "server.librecoin", S, NF, NULL, NULL, 0, 0, NULL,
	  "Librecoin (0.91): spare compute mines it, an exchange swaps it for coins. All simulated; see docs/gameplay/librecoin.org." },
	{ "server.librecoin.enabled", B, NF, "true", NULL, 0, 0, NULL,
	  "Whether there is any. Off: racks kept for mining rest, the exchange is closed; what players have stays theirs." },
	{ "server.librecoin.hour_seconds", I, NF, "50", NULL, 1, 86400, NULL,
	  "Real seconds until the next share of the day's reward (50: an hour of the game's day). data/librecoin.yaml has the reward and the prices." },
	{ "server.nuclear", S, NF, NULL, NULL, 0, 0, NULL,
	  "Nuclear power (0.49): reactors, meltdowns and radiation; see docs/gameplay/nuclear.org." },
	{ "server.nuclear.meltdowns", T, NF, "on", NULL, 0, 0, NULL,
	  "What a reactor's core does at 1800 degrees: on (a steam explosion, the core left as radioactive corium), contained (only the corium) or off (it is held just below, its rods dropped in)." },
	{ "server.nuclear.radiation_scale", D, NF, "1.0", NULL, 0, 100, NULL,
	  "Multiplies the radiation of reactors and corium: 0 turns radiation off." },
	{ "server.trains", S, NF, NULL, NULL, 0, 0, NULL,
	  "Railways (0.48): the railway's rules and every locomotive and car are in data/rolling-stock.yaml; see docs/gameplay/trains.org." },
	{ "server.trains.derailments", B, NF, "true", NULL, 0, 0, NULL,
	  "Trains leave the track when they take a curve far too fast, hit the end of the track hard or crash into each other (tank cars of crude spill it). Off: they stop instead." },
	{ "server.oil", S, NF, NULL, NULL, 0, 0, NULL,
	  "Oil on the ground (0.46): how spills behave is in data/spills.yaml; see docs/gameplay/spills.org." },
	{ "server.oil.spills", B, NF, "true", NULL, 0, 0, NULL,
	  "Spilled crude soaks into porous ground, stains it and spreads deeper day by day; on concrete and other sealed floors it settles as a film. Off: oil stays a fluid and never touches the ground." },

	{ "server.performance", S, NF, NULL, NULL, 0, 0, NULL,
	  "Threads and limits. The world is split into tick regions that run in parallel; see docs/architecture/threading.org." },
	{ "server.performance.tick_rate", I, RS, "20", NULL, 1, 100, NULL,
	  "Simulation ticks per second." },
	{ "server.performance.tick_threads", I, RS, "0", NULL, 0, 1024, NULL,
	  "Threads that tick regions in parallel; 0 uses one per CPU core." },
	{ "server.performance.worker_threads", I, RS, "0", NULL, 0, 1024, NULL,
	  "Threads for world generation, lighting and compression; 0 uses half the CPU cores (at least two)." },
	{ "server.performance.io_threads", I, RS, "2", NULL, 1, 64, NULL,
	  "Threads that read and write region files." },
	{ "server.performance.region_section_size", I, RS, "4", NULL, 1, 64, NULL,
	  "Width of a region section in chunks; sections are the unit tick regions are built from." },
	{ "server.performance.region_merge_radius", I, RS, "2", NULL, 1, 32, NULL,
	  "Sections within this many sections of each other tick together in one region. Must keep at least 64 blocks between regions." },
	{ "server.performance.view_distance", I, NF, "12", NULL, 2, 48, NULL,
	  "Chunks sent around each player horizontally." },
	{ "server.performance.vertical_view_distance", I, NF, "6", NULL, 1, 24, NULL,
	  "Chunks sent above and below each player." },
	{ "server.performance.simulation_distance", I, NF, "8", NULL, 2, 48, NULL,
	  "Chunks around players in which blocks, fluids, machines and mobs are ticked." },
	{ "server.performance.chunk_sends_per_tick", I, NF, "16", NULL, 1, 1024, NULL,
	  "Chunks sent to one player per tick." },
	{ "server.performance.chunk_unload_delay", I, NF, "30", NULL, 0, 3600, NULL,
	  "Seconds a chunk with no player nearby stays loaded." },

	{ "server.fluids", S, NF, NULL, NULL, 0, 0, NULL,
	  "Water, lava and crude oil are simulated: each cell holds an amount that falls, spreads level, keeps its momentum and is pushed by pressure. What each fluid is like is in blocks.yaml." },
	{ "server.fluids.max_cells_per_tick", I, RS, "8192", NULL, 64, 1048576, NULL,
	  "Fluid cells each tick region updates per tick at most. A flood beyond this slows down instead of slowing the server." },

	{ "server.weather", S, NF, NULL, NULL, 0, 0, NULL,
	  "Weather and seasons: rain, storms with lightning, snow, and the seasons that shift them. See docs/gameplay/weather.org." },
	{ "server.weather.enabled", B, NF, "true", NULL, 0, 0, NULL,
	  "Weather changes. Off, the sky stays clear (an operator's /weather still works)." },
	{ "server.weather.season_days", I, NF, "8", NULL, 1, 365, NULL,
	  "Days in each season (a year is four). Winter is colder (snow where it is cool, water freezing), with a weaker sun for solar panels and stronger wind; crops barely grow." },
	{ "server.weather.lightning", B, NF, "true", NULL, 0, 0, NULL,
	  "Storms strike lightning near players: it hurts, can start fires (server.gameplay.fire_spreads) and sends surges through power networks that trip breakers or burn devices. A lightning rod takes strikes nearby." },
	{ "server.weather.extremes", B, NF, "true", NULL, 0, 0, NULL,
	  "The extremes (0.65): blizzards in cold storms (bitter cold, crops frozen), heat waves in summer (heat, dry crops wither), storm winds that tear leaves, glass panes and wool off the tops of things, and floods where heavy storms spill water onto low ground. Off, a storm is a storm and summer just summer." },
	{ "server.weather.change_blocks", B, NF, "true", NULL, 0, 0, NULL,
	  "Weather changes blocks: snow settles on grass, water freezes in the cold and thaws, rain refills ponds and rain barrels." },

	{ "server.power", S, NF, NULL, NULL, 0, 0, NULL,
	  "Electricity (data/power.yaml; docs/gameplay/power): generators, solar panels, wind turbines, batteries, inverters and the rest, joined by wires into networks the server solves every tick." },
	{ "server.power.enabled", B, RS, "true", NULL, 0, 0, NULL,
	  "Simulate electricity. Off, no network is solved: machines that need power (pumpjacks, refineries, lamps) stay off and computers run without it." },
	{ "server.power.failures_survival", E, NF, "damage", "forgiving|damage|harsh", 0, 0, NULL,
	  "What miswiring does in a survival world: forgiving (overloads brown out, wrong voltages and AC/DC simply do not work), damage (an overloaded wire without a breaker melts after two seconds; a device fed more than 110 % of its voltage burns out and leaves scrap) or harsh (as damage, and burning devices and overloaded high-voltage lines explode)." },
	{ "server.power.failures_creative", E, NF, "forgiving", "forgiving|damage|harsh", 0, 0, NULL,
	  "The same for a creative world." },

	{ "server.compute", S, NF, NULL, NULL, 0, 0, NULL,
	  "Racks of servers and datacenters (docs/computers/datacenters.org)." },
	{ "server.compute.sites_per_player", I, NF, "2", NULL, 0, 64, NULL,
	  "Site controllers a player may place (operators any number). A powered one keeps the 3 x 3 x 3 chunks around it loaded with nobody near, as a chunk loader does; 0 lets only operators place them." },
	{ "server.compute.customers", B, NF, "true", NULL, 0, 0, NULL,
	  "Whether towns and companies ask for compute too (0.92; data/customers.yaml, docs/gameplay/customers.org)." },
	{ "server.compute.lease_hour_seconds", I, NF, "50", NULL, 1, 86400, NULL,
	  "Real seconds an hour of leased compute lasts, paid ahead (50: an hour of the game's day)." },

	{ "server.outages", S, NF, NULL, NULL, 0, 0, NULL,
	  "What can go wrong with a datacenter (0.92); see docs/gameplay/outages.org." },
	{ "server.outages.wear", B, NF, "true", NULL, 0, 0, NULL,
	  "Servers wear out, the hotter the sooner; a circuit board mends one." },
	{ "server.outages.thieves", B, NF, "true", NULL, 0, 0, NULL,
	  "In worlds with raiders or bandits, some come for the racks of somebody who is near them." },
	{ "server.outages.breakins", B, NF, "true", NULL, 0, 0, NULL,
	  "Who has a gateway on the public in-game net is tried now and then; firewalls hold it off. An event of the game: nobody sees or changes anything of anybody's." },

	{ "server.network", S, NF, NULL, NULL, 0, 0, NULL,
	  "The game's own internet (docs/computers/internet.org). All of it is simulated: nothing here opens a connection outside the game." },
	{ "server.network.public_price", I, NF, "5", NULL, 0, 100000, NULL,
	  "Coins a gateway on the public in-game net costs its owner each game day, from their account; 0 makes it free." },
	{ "server.network.public_anywhere", B, NF, "false", NULL, 0, 0, NULL,
	  "A gateway may join the public in-game net anywhere, not only near a town (worlds without towns need this)." },

	{ "server.computers", S, NF, NULL, NULL, 0, 0, NULL,
	  "Programmable in-game computers. Programs run on the server in a sandbox with nothing but the game's own API unless a capability below grants more." },
	{ "server.computers.enabled", B, NF, "true", NULL, 0, 0, NULL,
	  "Computers can be crafted and run." },
	{ "server.computers.default_runtime", E, NF, "lua", "lua|tallow|crispy", 0, 0, NULL,
	  "Language of a newly placed computer: lua (sandboxed LuaJIT), tallow (the sandboxed suet VM) or crispy (native C, only when crispy_enabled)." },
	{ "server.computers.lua_enabled", B, NF, "true", NULL, 0, 0, NULL,
	  "Allow Lua computers." },
	{ "server.computers.tallow_enabled", B, NF, "true", NULL, 0, 0, NULL,
	  "Allow tallow computers." },
	{ "server.computers.crispy_enabled", B, SC, "false", NULL, 0, 0, NULL,
	  "Allow crispy computers: native C with this server's full privileges, no sandbox. Every player who can place a computer can then run any code on the server. Clients are warned before joining." },
	{ "server.computers.instructions_per_tick", I, NF, "100000", NULL, 1000, 100000000, NULL,
	  "Instructions one computer may run per tick before it is paused until the next." },
	{ "server.computers.need_power", B, NF, "true", NULL, 0, 0, NULL,
	  "Computers run only while powered (100-250 V AC, 120 W; data/power.yaml), like any other device; a program waits while the power is out and carries on when it is back. Off, they run without power (as before 0.25)." },
	{ "server.computers.region_budget_ms", I, NF, "20", NULL, 0, 1000, NULL,
	  "Milliseconds of each tick (50 ms at 20 ticks a second) all the computers of one tick region may use together. Past it the rest wait for the next tick, starting one further along each tick so none waits for good; 0 for no limit (one busy region could then lag the server)." },
	{ "server.computers.max_memory", I, NF, "1048576", NULL, 65536, 1073741824, NULL,
	  "Bytes of memory one computer may use." },
	{ "server.computers.max_disk", I, NF, "2097152", NULL, 0, 1073741824, NULL,
	  "Bytes of files one computer may store." },
	{ "server.computers.shelf_bytes_per_gb", I, NF, "65536", NULL, 0, 1048576, NULL,
	  "Bytes of files more that each of a player's computers may store for every GB of storage running in their racks (disk shelves, docs/computers/racks.org); 0 for none." },
	{ "server.computers.max_shelf", I, NF, "16777216", NULL, 0, 1073741824, NULL,
	  "The most bytes more a computer gets that way (real space on the server's disk)." },
	{ "server.computers.max_per_player", I, NF, "0", NULL, 0, 100000, NULL,
	  "Running computers one player may own; 0 is unlimited." },
	{ "server.computers.modem_range", I, NF, "64", NULL, 0, 100000, NULL,
	  "How far, in blocks, a computer's modem message reaches other computers." },
	{ "server.computers.radio_mast_range", I, NF, "48", NULL, 0, 100000, NULL,
	  "Blocks each antenna mast stacked on a radio adds to its range (0.39). A radio also reaches 2 blocks further for every block its antenna's top is above sea level (y 64); storms halve the range, rain and snow take 15%." },
	{ "server.computers.radio_max_range", I, NF, "2048", NULL, 0, 1000000, NULL,
	  "The farthest, in blocks, any radio reaches however tall its antenna (0.39)." },
	{ "server.computers.pocket_radio_range", I, NF, "128", NULL, 0, 100000, NULL,
	  "Blocks a pocket computer's own radio reaches (0.39), for its modem and gps." },
	{ "server.computers.floppy_size", I, NF, "262144", NULL, 4096, 1073741824, NULL,
	  "Bytes of files one floppy disk holds (0.39). A disk's files are kept in the world's disks/ folder under its id." },
	{ "server.computers.capabilities", S, NF, NULL, NULL, 0, 0, NULL,
	  "Opt-in access beyond the game for Lua and tallow programs. Each is off unless enabled here." },
	{ "server.computers.capabilities.http", S, NF, NULL, NULL, 0, 0, NULL,
	  "The `http` API: programs make web requests through the server, answered as events." },
	{ "server.computers.capabilities.http.enabled", B, SC, "false", NULL, 0, 0, NULL,
	  "Enable the http API." },
	{ "server.computers.capabilities.http.allow_hosts", L, SC, "", NULL, 0, 0, NULL,
	  "Host name patterns programs may reach (`*` and `?` wildcards). Empty allows none." },
	{ "server.computers.capabilities.http.deny_private_ranges", B, SC, "true", NULL, 0, 0, NULL,
	  "Refuse addresses on loopback, private, link-local and unique-local ranges even when a host name matches." },
	{ "server.computers.capabilities.http.max_response_bytes", I, NF, "1048576", NULL, 1024, 1073741824, NULL,
	  "Largest response body delivered to a program." },
	{ "server.computers.capabilities.http.requests_per_minute", I, NF, "60", NULL, 1, 100000, NULL,
	  "Requests one computer may start per minute." },
	{ "server.computers.capabilities.websocket", S, NF, NULL, NULL, 0, 0, NULL,
	  "The `websocket` API (uses http.allow_hosts and http.deny_private_ranges)." },
	{ "server.computers.capabilities.websocket.enabled", B, SC, "false", NULL, 0, 0, NULL,
	  "Enable the websocket API." },
	{ "server.computers.capabilities.real_time_clock", S, NF, NULL, NULL, 0, 0, NULL,
	  "The real wall-clock time, not just game time." },
	{ "server.computers.capabilities.real_time_clock.enabled", B, NF, "false", NULL, 0, 0, NULL,
	  "Let programs read the server's real date and time." },
	{ "server.computers.capabilities.shared_fs", S, NF, NULL, NULL, 0, 0, NULL,
	  "A directory every computer can read and write, for sharing programs." },
	{ "server.computers.capabilities.shared_fs.enabled", B, SC, "false", NULL, 0, 0, NULL,
	  "Mount the shared directory at /shared in every computer." },
	{ "server.computers.capabilities.shared_fs.directory", T, NF, "computers-shared", NULL, 0, 0, NULL,
	  "The shared directory, relative to the world directory." },
	{ "server.computers.capabilities.shared_fs.max_size", I, NF, "16777216", NULL, 65536, 1073741824, NULL,
	  "Bytes the shared directory may hold, across all computers." },
	{ "server.ai", S, NF, NULL, NULL, 0, 0, NULL,
	  "AI in the game's computers (docs/configuration/ai.org). Answers come from a command line program on this machine, under YOUR account with its provider, for everyone you let use it." },
	{ "server.ai.enabled", B, SC, "false", NULL, 0, 0, NULL,
	  "Let players' computers ask an AI. Off, nothing is ever started or sent." },
	{ "server.ai.requests_per_day", I, SC, "500", NULL, 0, 1000000, NULL,
	  "Requests a real day for the whole server; 0 is no limit." },
	{ "server.ai.tokens_per_day", I, SC, "2000000", NULL, 0, 1000000000000, NULL,
	  "Tokens a real day for the whole server, questions and answers; 0 is no limit." },
	{ "server.ai.player_requests_per_day", I, SC, "100", NULL, 0, 1000000, NULL,
	  "Requests a real day for one player; 0 is no limit." },
	{ "server.ai.player_tokens_per_day", I, SC, "500000", NULL, 0, 1000000000000, NULL,
	  "Tokens a real day for one player; 0 is no limit." },
	{ "server.ai.townspeople", B, NF, "true", NULL, 0, 0, NULL,
	  "Townspeople and traders answer /talk in their own words, by the smallest model and on the player's compute (0.92). They only talk." },
	{ "server.ai.timeout_seconds", I, NF, "300", NULL, 10, 3600, NULL,
	  "An answer that takes longer is given up." },
	{ "server.ai.tiers_directory", T, NF, "", NULL, 0, 0, NULL,
	  "A folder with an ai.yaml of your own: which model how much compute buys. Empty: the game's own." },
	{ "server.ai.build_blocks", I, SC, "512", NULL, 0, 8192, NULL,
	  "Blocks an AI may place or remove in one plan, after its player accepted it; 0: it never builds." },
	{ "server.ai.claude_home", T, NF, "", NULL, 0, 0, NULL,
	  "A folder of its own for Claude Code (a full path), with a file named token in it from `claude setup-token`. Without one it uses your own login, and then answers only you: a personal login tells the model your e-mail address." },
	{ "server.ai.grok_home", T, NF, "", NULL, 0, 0, NULL,
	  "A folder of its own for grok-build, logged in there (GROK_HOME=FOLDER grok). Needed for it: with your own configuration it would start your own tool servers for players." },
	{ "server.combat", S, NF, NULL, NULL, 0, 0, NULL,
	  "Fighting (0.41; docs/gameplay/combat/): weapons, armour, bows and guns." },
	{ "server.combat.firearms", B, NF, "true", NULL, 0, 0, NULL,
	  "Guns fire. Off, every firearm is a club; bows and crossbows still shoot." },
	{ "server.combat.fouling", D, NF, "1.0", NULL, 0, 10, NULL,
	  "How fast barrels foul (black powder and cast lead most) and how often a fouled gun jams; 0 turns fouling and jams off." },
	{ "server.progression", S, NF, NULL, NULL, 0, 0, NULL,
	  "Progression (0.44): a tech tree researched at research desks gates what can be made (docs/gameplay/progression.org)." },
	{ "server.progression.mode", E, NF, "player", "off|player|team", 0, 0, NULL,
	  "For a new world: off (everything can be made from the start), player (each researches alone) or team (a team shares its research). A world keeps the mode it was made with; an operator changes it with /research mode. Worlds from before 0.44 start off." },
	{ "server.progression.research_speed", D, NF, "1.0", NULL, 0, 100, NULL,
	  "How fast research desks work: 2 halves every node's time." },
	{ "server.guide", S, NF, NULL, NULL, 0, 0, NULL,
	  "The guide (0.71): steps shown to new players, each world mode its own (docs/gameplay/guide.org)." },
	{ "server.guide.enabled", B, NF, "true", NULL, 0, 0, NULL,
	  "New players are shown the world mode's guide. Each can turn it off, on or skip steps with /guide." },
	{ "server.party", S, NF, NULL, NULL, 0, 0, NULL,
	  "Parties (0.72): players who play together see each other and share markers (docs/gameplay/parties.org)." },
	{ "server.party.enabled", B, NF, "true", NULL, 0, 0, NULL,
	  "Players may form parties with /party. Off, those there are stay but nobody can change them." },
	{ "server.party.max_size", I, NF, "8", NULL, 2, 32, NULL,
	  "The most players in a party." },
	{ "server.space", S, NF, NULL, NULL, 0, 0, NULL,
	  "Air off the Earth (0.73, docs/gameplay/moon.org) and the way to Mars (0.79, docs/gameplay/spaceship.org)." },
	{ "server.space.airtight", B, NF, "true", NULL, 0, 0, NULL,
	  "Air is held by closed rooms that life support fills. Off: there is air within eight blocks of working life support, room or none, as before 0.73." },
	{ "server.space.max_room", I, NF, "4096", NULL, 64, 32768, NULL,
	  "The most blocks of space a room may have to hold air. Bigger ones cost the server more each time a wall changes." },
	{ "server.space.transit_minutes", I, NF, "10", NULL, 1, 120, NULL,
	  "Real minutes the ship takes to Mars when nothing goes wrong (0.79, docs/gameplay/spaceship.org). It waits while nobody is aboard." },
	{ "server.space.window_days", I, NF, "10", NULL, 1, 1000, NULL,
	  "Game days from one launch window to Mars to the next." },
	{ "server.space.window_open_days", I, NF, "1", NULL, 1, 1000, NULL,
	  "Game days a launch window stays open." },
	{ "server.claims", S, NF, NULL, NULL, 0, 0, NULL,
	  "Land claims (0.43): a claim stake marks two corners; inside, only the owner and those trusted build and use (docs/gameplay/claims.org)." },
	{ "server.claims.enabled", B, NF, "true", NULL, 0, 0, NULL,
	  "Players may claim land. Off, no new claims are made and existing ones protect nothing." },
	{ "server.claims.base_area", I, NF, "4096", NULL, 0, 100000000, NULL,
	  "Columns (blocks across times blocks along) every player may claim to start with: 4096 is a 64 x 64 square." },
	{ "server.claims.area_per_hour", I, NF, "1024", NULL, 0, 100000000, NULL,
	  "Columns more a player may claim for each hour played." },
	{ "server.claims.max_area", I, NF, "262144", NULL, 0, 1000000000, NULL,
	  "The most columns one player may hold however long they play or however much they buy (bought and granted area included)." },
	{ "server.claims.max_claims", I, NF, "8", NULL, 1, 10000, NULL,
	  "Claims one player may own." },
	{ "server.claims.min_size", I, NF, "5", NULL, 1, 1024, NULL,
	  "A claim's shortest side, in blocks." },
	{ "server.claims.max_side", I, NF, "1024", NULL, 16, 4096, NULL,
	  "A claim's longest side, in blocks (admin claims too)." },
	{ "server.claims.coins_per_1000", I, NF, "10", NULL, 0, 1000000, NULL,
	  "Coins /claim buy takes for every 1000 columns more; 0 turns buying off." },
	{ "server.claims.ops_bypass", B, NF, "true", NULL, 0, 0, NULL,
	  "Operators may build and use in every claim (they always manage them)." },
	{ "server.claims.default_pvp", B, NF, "false", NULL, 0, 0, NULL,
	  "A new claim allows players to hurt each other in it (when the server allows it at all)." },
	{ "server.claims.default_explosions", B, NF, "false", NULL, 0, 0, NULL,
	  "Explosions break blocks in a new claim." },
	{ "server.claims.default_fire", B, NF, "false", NULL, 0, 0, NULL,
	  "Fire spreads in a new claim." },
	{ "server.claims.default_monsters", B, NF, "true", NULL, 0, 0, NULL,
	  "Monsters spawn in a new claim." },
	{ "server.claims.default_storms", B, NF, "false", NULL, 0, 0, NULL,
	  "A storm's wind breaks fragile blocks in a new claim, and its floods spill into it." },
	{ "server.robots", S, NF, NULL, NULL, 0, 0, NULL,
	  "Robots (0.40): mobile computers that move, dig, build and carry (docs/computers/robots.org)." },
	{ "server.robots.max_per_player", I, NF, "8", NULL, 0, 100000, NULL,
	  "Robots one player may own (put down or parked); 0 is unlimited. Operators are not limited." },

	{ "server.mods", S, NF, NULL, NULL, 0, 0, NULL,
	  "Server-side mods (side `server` or `both`)." },
	{ "server.mods.enabled", B, RS, "true", NULL, 0, 0, NULL,
	  "Load mods at all." },
	{ "server.mods.paths", L, CM, "", NULL, 0, 0, "mods",
	  "More directories searched for mods, before ~/.local/share/librecraft/mods. A dedicated server's own could be `mods`." },
	{ "server.mods.disabled", L, CM, "", NULL, 0, 0, "example_command",
	  "Mod ids never loaded, even when found." },
	{ "server.mods.require_matching_client_mods", B, NF, "true", NULL, 0, 0, NULL,
	  "Refuse clients whose `both` mods differ from the server's (id, version and hash)." },

	{ "server.access", S, NF, NULL, NULL, 0, 0, NULL,
	  "Who may join and who administers the server." },
	{ "server.access.whitelist_enabled", B, NF, "false", NULL, 0, 0, NULL,
	  "Only players listed in whitelist may join." },
	{ "server.access.whitelist", L, CM, "", NULL, 0, 0, "alice,bob",
	  "Player names allowed to join while the whitelist is enabled." },
	{ "server.access.operators", L, CM, "", NULL, 0, 0, "alice",
	  "Player names allowed to use administrator commands. In single-player the world's owner always is one." },
	{ "server.access.auth", S, NF, NULL, NULL, 0, 0, NULL,
	  "How a player proves who they are before joining. Without it a player is whoever they say they are." },
	{ "server.access.auth.methods", L, SC, "none", NULL, 0, 0, "key,address",
	  "Ways in, any of which admits a player: none (everyone), key (a key listed in authorized_keys, proven by signing a challenge, as SSH does), address (an address or network listed in allowed_addresses). The single-player host is always in." },
	{ "server.access.auth.authorized_keys", T, SC, "authorized_keys", NULL, 0, 0, NULL,
	  "The public keys the key method accepts, in OpenSSH's authorized_keys format (name=\"alice\" before a key ties it to that player name). A relative path is beside the configuration file. Edits apply at the next join." },
	{ "server.access.auth.allowed_addresses", L, SC, "", NULL, 0, 0, "192.168.1.0/24,::1",
	  "Addresses and networks the address method admits (the real client of a WebSocket, through trusted proxies)." },
	{ "server.access.auth.max_attempts", I, SC, "6", NULL, 1, 64, NULL,
	  "Keys a client may offer before it is disconnected." },
	{ "server.access.auth.server_names", L, SC, "", NULL, 0, 0, "play.example.com,192.0.2.10",
	  "The names (and addresses) players connect to this server by, as they type them (before any SRV lookup; for a WebSocket the URL's host). A player's key signature names the server they dialed, and one for any other name is refused, so a server your players also join cannot relay their keys to this one. Empty accepts any name (the server warns at start when the key method is on)." },

	/* ── logging and debugging ──────────────────────────────────────── */
	{ "logging", S, NF, NULL, NULL, 0, 0, NULL,
	  "Diagnostic output." },
	{ "logging.level", E, NF, "message", "error|warning|message|info|debug", 0, 0, NULL,
	  "Least severe messages printed. G_MESSAGES_DEBUG=all overrides it." },
	{ "logging.file", T, NF, "", NULL, 0, 0, NULL,
	  "Also append messages to this file; empty writes to stderr only." },

	{ "debug", S, NF, NULL, NULL, 0, 0, NULL,
	  "Developer aids. Leave these off for normal play." },
	{ "debug.single_threaded_ticks", B, RS, "false", NULL, 0, 0, NULL,
	  "Tick every region one after another on one thread (same code path), to tell threading bugs from logic bugs." },
	{ "debug.profile_ticks", B, NF, "false", NULL, 0, 0, NULL,
	  "Log regions whose tick takes longer than its budget." },
	{ "debug.show_regions", B, NF, "false", NULL, 0, 0, NULL,
	  "Draw tick region borders in the debug overlay." },
	{ "debug.log_packets", B, NF, "false", NULL, 0, 0, NULL,
	  "Log every packet sent and received at debug level." }
};

G_DEFINE_ENUM_TYPE(CraftConfigType, craft_config_type,
	G_DEFINE_ENUM_VALUE(CRAFT_CONFIG_TYPE_SECTION, "section"),
	G_DEFINE_ENUM_VALUE(CRAFT_CONFIG_TYPE_BOOLEAN, "boolean"),
	G_DEFINE_ENUM_VALUE(CRAFT_CONFIG_TYPE_INT, "int"),
	G_DEFINE_ENUM_VALUE(CRAFT_CONFIG_TYPE_DOUBLE, "double"),
	G_DEFINE_ENUM_VALUE(CRAFT_CONFIG_TYPE_STRING, "string"),
	G_DEFINE_ENUM_VALUE(CRAFT_CONFIG_TYPE_ENUM, "enum"),
	G_DEFINE_ENUM_VALUE(CRAFT_CONFIG_TYPE_STRING_LIST, "string-list"))

G_DEFINE_FLAGS_TYPE(CraftConfigFlags, craft_config_flags,
	G_DEFINE_ENUM_VALUE(CRAFT_CONFIG_FLAG_NONE, "none"),
	G_DEFINE_ENUM_VALUE(CRAFT_CONFIG_FLAG_COMMENTED, "commented"),
	G_DEFINE_ENUM_VALUE(CRAFT_CONFIG_FLAG_RESTART, "restart"),
	G_DEFINE_ENUM_VALUE(CRAFT_CONFIG_FLAG_SECURITY, "security"))

/*
 * The option boxed type copies by identity: every instance is a static
 * schema row, so there is nothing to duplicate or free.
 */
static gpointer
option_copy(
	gpointer boxed
){
	return boxed;
}

static void
option_free(
	gpointer boxed
){
	(void)boxed;
}

G_DEFINE_BOXED_TYPE(CraftConfigOption, craft_config_option, option_copy, option_free)

/**
 * craft_config_schema_get_n_options:
 *
 * Returns: the number of schema entries, sections included
 */
guint
craft_config_schema_get_n_options(void)
{
	return G_N_ELEMENTS(schema);
}

/**
 * craft_config_schema_get_option:
 * @index: entry index, below craft_config_schema_get_n_options()
 *
 * Returns: (transfer none) (nullable): the entry, or %NULL out of range
 */
const CraftConfigOption *
craft_config_schema_get_option(
	guint index
){
	if (index >= G_N_ELEMENTS(schema))
		return NULL;
	return &schema[index];
}

/**
 * craft_config_schema_lookup:
 * @key: a dotted option key
 *
 * Returns: (transfer none) (nullable): the entry for @key, or %NULL
 */
const CraftConfigOption *
craft_config_schema_lookup(
	const gchar *key
){
	guint i;

	if (key == NULL)
		return NULL;
	for (i = 0; i < G_N_ELEMENTS(schema); i++)
	{
		if (strcmp(schema[i].key, key) == 0)
			return &schema[i];
	}
	return NULL;
}

/**
 * craft_config_option_get_choices:
 * @option: a schema entry
 *
 * Returns: (transfer full) (array zero-terminated=1): an enum option's
 *   values in schema order (empty for other types)
 */
gchar **
craft_config_option_get_choices(
	const CraftConfigOption *option
){
	g_return_val_if_fail(option != NULL, NULL);
	if (option->type != CRAFT_CONFIG_TYPE_ENUM || option->choices == NULL)
		return g_new0(gchar *, 1);
	return g_strsplit(option->choices, "|", -1);
}

/**
 * craft_config_option_get_title:
 * @option: a schema entry
 *
 * A short title for a settings row from the last part of the key:
 * `client.graphics.view_distance` is "View distance".
 *
 * Returns: (transfer full): the title
 */
gchar *
craft_config_option_get_title(
	const CraftConfigOption *option
){
	const gchar *last;
	gchar *title;
	gchar *p;

	g_return_val_if_fail(option != NULL, NULL);
	last = strrchr(option->key, '.');
	last = (last != NULL) ? last + 1 : option->key;
	title = g_strdup(last);
	for (p = title; *p != '\0'; p++)
	{
		if (*p == '_')
			*p = ' ';
	}
	if (title[0] != '\0')
		title[0] = g_ascii_toupper(title[0]);
	return title;
}

/**
 * craft_config_option_validate:
 * @option: a schema entry
 * @value: (nullable): the value as YAML scalar text
 * @error: return location for a #GError
 *
 * Checks that @value is acceptable for @option: booleans are `true` or
 * `false`, numbers parse fully and sit within min..max, enums are one of
 * the choices.  Strings accept anything.  String lists are validated
 * element-wise by the caller (every element is a string).
 *
 * Returns: %TRUE if valid
 */
gboolean
craft_config_option_validate(
	const CraftConfigOption  *option,
	const gchar           *value,
	GError               **error
){
	g_return_val_if_fail(option != NULL, FALSE);

	if (option->type == CRAFT_CONFIG_TYPE_SECTION)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG,
		            "%s is a section and takes no value", option->key);
		return FALSE;
	}
	if (value == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG, "%s: missing value", option->key);
		return FALSE;
	}

	switch (option->type)
	{
	case CRAFT_CONFIG_TYPE_BOOLEAN:
		if (g_ascii_strcasecmp(value, "true") == 0 || g_ascii_strcasecmp(value, "false") == 0)
			return TRUE;
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG,
		            "%s must be true or false, not \"%s\"", option->key, value);
		return FALSE;

	case CRAFT_CONFIG_TYPE_INT:
		{
			gint64 n;
			gchar *end;

			end = NULL;
			n = g_ascii_strtoll(value, &end, 10);
			if (*value == '\0' || end == NULL || *end != '\0')
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG,
				            "%s must be an integer, not \"%s\"", option->key, value);
				return FALSE;
			}
			if ((gdouble)n < option->min || (gdouble)n > option->max)
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG,
				            "%s must be between %.0f and %.0f, not %" G_GINT64_FORMAT,
				            option->key, option->min, option->max, n);
				return FALSE;
			}
			return TRUE;
		}

	case CRAFT_CONFIG_TYPE_DOUBLE:
		{
			gdouble d;
			gchar *end;

			end = NULL;
			d = g_ascii_strtod(value, &end);
			if (*value == '\0' || end == NULL || *end != '\0' || d != d)
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG,
				            "%s must be a number, not \"%s\"", option->key, value);
				return FALSE;
			}
			if (d < option->min || d > option->max)
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG,
				            "%s must be between %g and %g, not %g",
				            option->key, option->min, option->max, d);
				return FALSE;
			}
			return TRUE;
		}

	case CRAFT_CONFIG_TYPE_ENUM:
		{
			g_auto(GStrv) choices = craft_config_option_get_choices(option);

			if (g_strv_contains((const gchar * const *)choices, value))
				return TRUE;
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG,
			            "%s must be one of %s, not \"%s\"", option->key, option->choices, value);
			return FALSE;
		}

	case CRAFT_CONFIG_TYPE_STRING:
	case CRAFT_CONFIG_TYPE_STRING_LIST:
	case CRAFT_CONFIG_TYPE_SECTION:
	default:
		return TRUE;
	}
}

/* ── rendering ───────────────────────────────────────────────────────── */

/*
 * key_depth:
 *
 * The nesting depth of @key: the number of dots in it.
 */
static guint
key_depth(
	const gchar *key
){
	guint depth;

	depth = 0;
	for (; *key != '\0'; key++)
	{
		if (*key == '.')
			depth++;
	}
	return depth;
}

/*
 * key_leaf:
 *
 * The last component of a dotted key.
 */
static const gchar *
key_leaf(
	const gchar *key
){
	const gchar *dot;

	dot = strrchr(key, '.');
	return (dot != NULL) ? dot + 1 : key;
}

/*
 * append_indent:
 *
 * YAML forbids tabs for indentation, so nesting is two spaces per level.
 */
static void
append_indent(
	GString *out,
	guint    depth
){
	guint i;

	for (i = 0; i < depth; i++)
		g_string_append(out, "  ");
}

/*
 * append_quoted:
 *
 * A double-quoted YAML string with backslash and quote escaped.
 */
static void
append_quoted(
	GString     *out,
	const gchar *text
){
	g_string_append_c(out, '"');
	for (; *text != '\0'; text++)
	{
		if (*text == '"' || *text == '\\')
			g_string_append_c(out, '\\');
		g_string_append_c(out, *text);
	}
	g_string_append_c(out, '"');
}

/*
 * append_scalar:
 *
 * The YAML form of @text for an option of @type: strings are quoted, the
 * other scalars are written plain.
 */
static void
append_scalar(
	GString      *out,
	CraftConfigType  type,
	const gchar  *text
){
	if (type == CRAFT_CONFIG_TYPE_STRING)
		append_quoted(out, text);
	else
		g_string_append(out, text);
}

/*
 * append_doc:
 *
 * The option's documentation as `#` comment lines at @depth, one per
 * paragraph.  Enum choices and number ranges are appended so the file is
 * self-describing.
 */
static void
append_doc(
	GString              *out,
	const CraftConfigOption *opt,
	guint                 depth
){
	g_auto(GStrv) lines = NULL;
	guint i;

	lines = g_strsplit(opt->doc, "\n", -1);
	for (i = 0; lines[i] != NULL; i++)
	{
		append_indent(out, depth);
		g_string_append_printf(out, "# %s\n", lines[i]);
	}
	append_indent(out, depth);
	switch (opt->type)
	{
	case CRAFT_CONFIG_TYPE_ENUM:
		g_string_append_printf(out, "# One of: %s. Default: %s.", opt->choices, opt->default_value);
		break;
	case CRAFT_CONFIG_TYPE_INT:
		g_string_append_printf(out, "# Range %.0f to %.0f. Default: %s.", opt->min, opt->max, opt->default_value);
		break;
	case CRAFT_CONFIG_TYPE_DOUBLE:
		g_string_append_printf(out, "# Range %g to %g. Default: %s.", opt->min, opt->max, opt->default_value);
		break;
	case CRAFT_CONFIG_TYPE_BOOLEAN:
		g_string_append_printf(out, "# true or false. Default: %s.", opt->default_value);
		break;
	case CRAFT_CONFIG_TYPE_STRING_LIST:
		g_string_append(out, "# A list of strings. Default: empty.");
		break;
	case CRAFT_CONFIG_TYPE_STRING:
		g_string_append_printf(out, "# Default: \"%s\".", opt->default_value);
		break;
	case CRAFT_CONFIG_TYPE_SECTION:
	default:
		g_string_truncate(out, out->len - depth * 2);
		return;
	}
	if ((opt->flags & CRAFT_CONFIG_FLAG_RESTART) != 0)
		g_string_append(out, " Needs a restart.");
	if ((opt->flags & CRAFT_CONFIG_FLAG_SECURITY) != 0)
		g_string_append(out, " SECURITY: read the description before changing.");
	g_string_append_c(out, '\n');
}

/*
 * append_list:
 *
 * A string list option: `key: []` when empty, else a block sequence.
 * @prefix is "" or "# " for commented-out options.
 */
static void
append_list(
	GString     *out,
	const gchar *leaf,
	const gchar *csv,
	guint        depth,
	const gchar *prefix
){
	g_auto(GStrv) items = NULL;
	guint i;

	append_indent(out, depth);
	if (csv == NULL || *csv == '\0')
	{
		g_string_append_printf(out, "%s%s: []\n", prefix, leaf);
		return;
	}
	g_string_append_printf(out, "%s%s:\n", prefix, leaf);
	items = g_strsplit(csv, ",", -1);
	for (i = 0; items[i] != NULL; i++)
	{
		append_indent(out, depth + 1);
		g_string_append_printf(out, "%s- ", prefix);
		append_quoted(out, items[i]);
		g_string_append_c(out, '\n');
	}
}

/**
 * craft_config_schema_render_yaml:
 *
 * Renders every option as the commented default configuration: the
 * content of data/default-config.yaml, embedded in the binaries and
 * printed by `--generate-yaml-config`.
 *
 * Returns: (transfer full): the YAML document
 */
gchar *
craft_config_schema_render_yaml(void)
{
	GString *out;
	guint i;

	out = g_string_new(
		"# librecraft configuration\n"
		"#\n"
		"# Generated from src/common/config/craft-config-schema.c by `make config-files`.\n"
		"# Every option is listed with its default.  The client reads\n"
		"# ~/.config/librecraft/config.yaml ($LIBRECRAFT_CONFIG overrides); a dedicated\n"
		"# server reads ./server.yaml (--config overrides).  Write your own with:\n"
		"#\n"
		"#   librecraft --generate-yaml-config > ~/.config/librecraft/config.yaml\n"
		"#\n"
		"# Missing options use their defaults, so you may delete any you do not change.\n"
		"# Comments you add are kept when the game saves settings changed in its menus.\n");

	for (i = 0; i < G_N_ELEMENTS(schema); i++)
	{
		const CraftConfigOption *opt;
		guint depth;
		const gchar *leaf;
		gboolean commented;

		opt = &schema[i];
		depth = key_depth(opt->key);
		leaf = key_leaf(opt->key);
		commented = (opt->flags & CRAFT_CONFIG_FLAG_COMMENTED) != 0;

		g_string_append_c(out, '\n');
		append_doc(out, opt, depth);
		if (opt->type == CRAFT_CONFIG_TYPE_SECTION)
		{
			append_indent(out, depth);
			g_string_append_printf(out, "%s:\n", leaf);
			continue;
		}
		if (opt->type == CRAFT_CONFIG_TYPE_STRING_LIST)
		{
			append_list(out, leaf, commented ? opt->example : opt->default_value,
			            depth, commented ? "# " : "");
			continue;
		}
		append_indent(out, depth);
		g_string_append_printf(out, "%s%s: ", commented ? "# " : "", leaf);
		append_scalar(out, opt->type,
		              (commented && opt->example != NULL) ? opt->example : opt->default_value);
		g_string_append_c(out, '\n');
	}
	return g_string_free(out, FALSE);
}

/*
 * type_name:
 *
 * The human name of an option type for the org reference.
 */
static const gchar *
type_name(
	CraftConfigType type
){
	switch (type)
	{
	case CRAFT_CONFIG_TYPE_BOOLEAN:     return "boolean";
	case CRAFT_CONFIG_TYPE_INT:         return "integer";
	case CRAFT_CONFIG_TYPE_DOUBLE:      return "number";
	case CRAFT_CONFIG_TYPE_STRING:      return "string";
	case CRAFT_CONFIG_TYPE_ENUM:        return "choice";
	case CRAFT_CONFIG_TYPE_STRING_LIST: return "list";
	case CRAFT_CONFIG_TYPE_SECTION:
	default:                         return "section";
	}
}

/**
 * craft_config_schema_render_org:
 *
 * Renders the option reference: docs/configuration/options.org.  Each
 * section is a heading (nested by depth) and each option a description
 * list item with its type, default, range or choices and flags.
 *
 * Returns: (transfer full): the org document
 */
gchar *
craft_config_schema_render_org(void)
{
	GString *out;
	guint i;

	out = g_string_new(
		"#+title: Configuration options\n"
		"#+description: Every librecraft configuration option, generated from the schema\n"
		"#+authors: Zach Podbielniak\n"
		"#+categories: librecraft configuration reference\n"
		"#+created: 2026-12-18T00:00:00-0500\n"
		"#+updated: 2026-12-18T00:00:00-0500\n"
		"#+version: " CRAFT_VERSION_STRING "\n"
		"\n"
		"Generated from =src/common/config/craft-config-schema.c= by =make config-files=; do not edit by hand. "
		"See [[file:index.org][configuration]] for where files live and how saving keeps your comments.\n");

	for (i = 0; i < G_N_ELEMENTS(schema); i++)
	{
		const CraftConfigOption *opt;
		guint d;

		opt = &schema[i];
		if (opt->type == CRAFT_CONFIG_TYPE_SECTION)
		{
			g_string_append_c(out, '\n');
			for (d = 0; d <= key_depth(opt->key); d++)
				g_string_append_c(out, '*');
			g_string_append_printf(out, " =%s=\n\n%s\n\n", opt->key, opt->doc);
			continue;
		}
		g_string_append_printf(out, "- =%s= (%s", opt->key, type_name(opt->type));
		if (opt->type == CRAFT_CONFIG_TYPE_INT)
			g_string_append_printf(out, ", %.0f to %.0f", opt->min, opt->max);
		else if (opt->type == CRAFT_CONFIG_TYPE_DOUBLE)
			g_string_append_printf(out, ", %g to %g", opt->min, opt->max);
		else if (opt->type == CRAFT_CONFIG_TYPE_ENUM)
			g_string_append_printf(out, ": %s", opt->choices);
		if (opt->type == CRAFT_CONFIG_TYPE_STRING_LIST)
			g_string_append(out, ", default empty");
		else
			g_string_append_printf(out, ", default =%s=", (*opt->default_value != '\0') ? opt->default_value : "\"\"");
		if ((opt->flags & CRAFT_CONFIG_FLAG_RESTART) != 0)
			g_string_append(out, ", restart");
		if ((opt->flags & CRAFT_CONFIG_FLAG_SECURITY) != 0)
			g_string_append(out, ", *security*");
		g_string_append(out, ") :: ");
		{
			g_autofree gchar *doc = g_strdup(opt->doc);
			gchar *p;

			/* org list items are one line: paragraphs become sentences */
			for (p = doc; *p != '\0'; p++)
			{
				if (*p == '\n')
					*p = ' ';
			}
			g_string_append(out, doc);
		}
		g_string_append_c(out, '\n');
	}
	return g_string_free(out, FALSE);
}
