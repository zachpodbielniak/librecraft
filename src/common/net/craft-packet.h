/* craft-packet.h - protocol messages and their wire framing
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A packet is a type and a GVariant body of that type's fixed signature.
 * On the wire it is framed as
 *
 *   u32 length (big-endian, bytes after this field)
 *   u16 type   (big-endian)
 *   u8  flags  (bit 0: the body is zlib-compressed)
 *   ...        the body's GVariant serialisation
 *
 * Bodies are parsed as untrusted data: a body that is not of its type's
 * signature, or not in normal form, is a protocol error.
 */

#ifndef CRAFT_PACKET_H
#define CRAFT_PACKET_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * CRAFT_PROTOCOL_VERSION:
 *
 * Bumped on every incompatible protocol change; a client and server with
 * different versions refuse each other at the handshake.
 */
#define CRAFT_PROTOCOL_VERSION (47)

/**
 * CRAFT_GRID_TIDY:
 *
 * In GRID_OPEN, instead of a case's slot: tidy the grids up (0.97).  A server
 * that does not know it closes the open case and does nothing else.
 */
#define CRAFT_GRID_TIDY (-2)

/**
 * CRAFT_PACKET_HEADER_SIZE:
 *
 * Bytes before a packet's body: length, type and flags.
 */
#define CRAFT_PACKET_HEADER_SIZE (7)

/**
 * CRAFT_PACKET_MAX_SIZE:
 *
 * The largest frame accepted (after the length field), compressed or not.
 */
#define CRAFT_PACKET_MAX_SIZE (4 * 1024 * 1024)

/**
 * CraftPacketType:
 * @CRAFT_PACKET_HELLO: client → server `(uss)`: protocol version, player name, client version
 * @CRAFT_PACKET_WELCOME: server → client `a{sv}`: the session (player-id u, blocks as, items as,
 *   min-y i, max-y i, border i, spawn (ddd), gamemode s, motd s,
 *   view-distance u, crispy-computers b)
 * @CRAFT_PACKET_DISCONNECT: either way `(s)`: the reason
 * @CRAFT_PACKET_KEEPALIVE: either way `(t)`: a timestamp echoed back
 * @CRAFT_PACKET_CHUNK: server → client `(iiiay)`: chunk x, y, z and its libregnum
 *   chunk bytes (LVCK)
 * @CRAFT_PACKET_CHUNK_UNLOAD: server → client `(iii)`: forget a chunk
 * @CRAFT_PACKET_BLOCK_CHANGE: server → client `(iiiqq)`: x, y, z, block id,
 *   block state (0 for most blocks; protocol 5)
 * @CRAFT_PACKET_MOVE: client → server `(dddddb)`: feet x, y, z, yaw, pitch, on ground
 * @CRAFT_PACKET_TELEPORT: server → client `(ddddd)`: x, y, z, yaw, pitch the client must adopt
 * @CRAFT_PACKET_DIG: client → server `(iii)`: break the block
 * @CRAFT_PACKET_PLACE: client → server `(iiiq)`: place block id at x, y, z
 * @CRAFT_PACKET_PLAYER_ADD: server → client `(usdddddbd)`: id, name, x, y, z, yaw, pitch,
 *   whether they sit in something (0.97) and the way their seat faces
 * @CRAFT_PACKET_PLAYER_MOVE: server → client `(udddddbd)`: id, x, y, z, yaw, pitch, seated, seat yaw
 * @CRAFT_PACKET_PLAYER_REMOVE: server → client `(u)`: id
 * @CRAFT_PACKET_CHAT: either way `(s)`: a message (client: what it typed;
 *   server: the line to show)
 * @CRAFT_PACKET_GAME_MODE: server → client `(s)`: the player's new game mode
 * @CRAFT_PACKET_TIME: server → client `(t)`: world time in ticks
 * @CRAFT_PACKET_INVENTORY: server → client `(a(qqqu)a(qqqu)(qqqu)(qqqu)uua(qqqu))`: the 36
 *   inventory slots, the 9 crafting-grid slots, the cursor, the crafting
 *   output, the selected hotbar slot and the grid size (2, or 3 while a
 *   crafting table is open)
 * @CRAFT_PACKET_SELECT_SLOT: client → server `(u)`: the selected hotbar slot
 * @CRAFT_PACKET_INV_CLICK: client → server `(uu)`: slot (0-35 inventory,
 *   36-44 grid, 45 output) and #CraftClickButton; to throw (0.112), one of 0-35
 *   or 100, the cursor
 * @CRAFT_PACKET_CLOSE_WINDOW: client → server `(u)`: the inventory screen
 *   closed (grid and cursor go back to the inventory)
 * @CRAFT_PACKET_CREATIVE_SET: client → server `(uqq)`: creative only: put
 *   item id and count into a slot (100: the cursor)
 * @CRAFT_PACKET_DROP: client → server `(b)`: drop the selected stack (TRUE)
 *   or one item
 * @CRAFT_PACKET_USE_BLOCK: client → server `(iii)`: use a block (crafting
 *   table, TNT)
 * @CRAFT_PACKET_USE_ITEM: client → server `(u)`: use the held item (eat)
 * @CRAFT_PACKET_DIG_START: client → server `(iii)`: started breaking a block
 * @CRAFT_PACKET_HEALTH: server → client `(ddbd)`: health, food, dead, and
 *   (protocol 8) breath left, 0..1 (1: not under water)
 * @CRAFT_PACKET_RESPAWN: client → server `(u)`: respawn after death
 * @CRAFT_PACKET_ATTACK: client → server `(u)`: hit an entity or player id
 * @CRAFT_PACKET_ENTITY_ADD: server → client `(usdddda{sv})`: id, kind,
 *   position, yaw and kind-specific data (`item`: an item id)
 * @CRAFT_PACKET_ENTITY_MOVE: server → client `(udddd)`: id, position, yaw
 * @CRAFT_PACKET_ENTITY_REMOVE: server → client `(u)`: id
 * @CRAFT_PACKET_EXPLOSION: server → client `(dddd)`: centre and power, for
 *   effects (the blocks come as block changes)
 * @CRAFT_PACKET_CONTAINER: server → client `(sa(qqqu)a{sv})`: the open
 *   container window: kind ("chest", "furnace"; "" closes it), its slots,
 *   and what it shows beyond them (a furnace's `burn` and `cook`, 0..1)
 * @CRAFT_PACKET_COMPUTER_INPUT: client → server `(ss)`: input to the open
 *   computer: kind ("char", "key", "paste", "terminate", "reboot") and
 *   value
 * @CRAFT_PACKET_VIEW_DISTANCE: client → server `(uu)`: how many chunks the
 *   client draws horizontally and vertically (sent once WELCOME arrives,
 *   and again when it changes); the server sends no further, nor further
 *   than its own view distance (protocol 6; after WELCOME since 7)
 * @CRAFT_PACKET_AUTH_CHALLENGE: server → client `(ays)`: the server wants
 *   a key: a fresh nonce and the context to sign it in (protocol 7)
 * @CRAFT_PACKET_AUTH_KEY: client → server `(sayss)`: a public key line
 *   (`ssh-ed25519 ...`), its signature of lrg_auth_build_message(context,
 *   nonce, player name) where the context is
 *   craft_auth_context_for_host(the server name the player dialed), its
 *   fingerprint for the server's log, and that server name (protocol 9)
 * @CRAFT_PACKET_AUTH_REFUSED: server → client `(us)`: that key was not
 *   accepted: attempts left and a reason; the client offers its next key
 * @CRAFT_PACKET_BLOCK_STATES: server → client `(a(iiiqq))`: many block
 *   changes at once, each as in %CRAFT_PACKET_BLOCK_CHANGE (a tick of
 *   flowing fluid; protocol 8). A fluid's state carries only what the
 *   client draws: its amount, rounded and at most full, and its flow.
 * @CRAFT_PACKET_WEATHER: server → client `(yydddd)`: the weather where the
 *   player is: kind (#CraftWeatherKind), season (#CraftSeason), intensity
 *   0..1, temperature 0..1, sunlight 0..1, wind factor (protocol 10)
 * @CRAFT_PACKET_LIGHTNING: server → client `(iiib)`: lightning struck the
 *   top of block (x, y, z); whether a lightning rod took it (protocol 10)
 * @CRAFT_PACKET_INTERACT: client → server `(ub)`: use an entity (a
 *   vehicle: get in, fuel it, repair it); whether sneaking (its cargo box)
 *   (protocol 11)
 * @CRAFT_PACKET_VEHICLE_MOVE: client → server `(uddddd)`: the driver's
 *   vehicle got to x, y, z heading yaw; the largest impact its physics saw
 *   since the last one, blocks per second (protocol 11)
 * @CRAFT_PACKET_DISMOUNT: client → server `(u)`: get out (protocol 11); 1:
 *   not out but through the train, from its cab into the nearest car with a
 *   room, or from there into the cab (0.121)
 * @CRAFT_PACKET_MOUNT: server → client `(ubdddd)`: the vehicle the player
 *   rides (0: none), whether they drive it, and where the server keeps it
 *   (x, y, z, yaw): sent on getting in and out, and when a move is refused
 *   (protocol 11)
 * @CRAFT_PACKET_VEHICLE_STATE: server → client `(udddd)`: a ridden
 *   vehicle's fuel and tank (mB) and its health and full health
 *   (protocol 11)
 * @CRAFT_PACKET_ENTITY_DATA: server → client `(ua{sv})`: an entity the
 *   player already sees changed its kind-specific data (the same
 *   dictionary ENTITY_ADD carries: a trailer hitched or unhitched, a light
 *   tower's lights on or off) (protocol 12)
 * @CRAFT_PACKET_CELL_FLUIDS: server → client `(a(iiiqq))`: fluid in cells
 *   that hold a box block (waterlogged: a fence in a pond): x, y, z, the
 *   fluid (0: none) and its state; the block stays (protocol 13)
 * @CRAFT_PACKET_WIRES: server → client `(a(iiiiii))`: every overhead wire
 *   span between two utility poles (both ends), the whole list each time
 *   it changes and on joining (protocol 13)
 * @CRAFT_PACKET_CONTAINER_ACTION: client → server `(ss)`: a button in the
 *   open window was pressed: its id (from a `button:<n>:<id>` property)
 *   and an argument (protocol 15)
 * @CRAFT_PACKET_MONITOR: server → client `(iiiyyyqqa(uyy))`: a monitor
 *   wall's picture: its lower corner block x, y, z, the facing (0 north,
 *   1 east, 2 south, 3 west), its width and height in blocks, its columns
 *   and rows, then every cell row by row (character, foreground and
 *   background colour 0-15).  Width 0 removes the wall (protocol 15)
 * @CRAFT_PACKET_SOUND: server → client `(sdddd)`: play a sound by name
 *   (a file under data/sounds without its extension) at x, y, z with a
 *   pitch (1: as recorded) (protocol 15)
 * @CRAFT_PACKET_SHOOT: client → server `(ddd)`: fire the held gun or bow:
 *   the aim's yaw and pitch, a bow's draw 0..1 (protocol 16)
 * @CRAFT_PACKET_RELOAD: client → server `()`: reload the held gun, or
 *   clear its jam (protocol 16)
 * @CRAFT_PACKET_CLAIMS: server → client `(a(uiiiisssu))`: the land claims
 *   near the player: id, west, north, east and south edges, name, owner
 *   ("" for an admin claim), entry message, and the player's role in it
 *   (a #CraftClaimRole) (protocol 17)
 * @CRAFT_PACKET_RESEARCH: server → client `(sass)`: the world's progression
 *   mode (off, player, team), the tech tree nodes the player (or their
 *   team) has researched, and the one just researched ("" for none: a
 *   toast) (protocol 18)
 * @CRAFT_PACKET_RECIPES: server → client `((a(ussuuasa(su)a(su)ddss)a{sas}a{s(ss)}))`:
 *   the recipe book's index, sent once at login (craft_recipe_index_serialize)
 *   (protocol 19)
 * @CRAFT_PACKET_RECIPE_FILL: client → server `(asb)`: fill the crafting
 *   grid for a recipe: its cells row by row (an item name or "" for
 *   empty, grid size squared), and %TRUE to fill as many times as the
 *   inventory allows (protocol 19)
 * @CRAFT_PACKET_POLLUTION: server → client `(dddd)`: the air where the
 *   player is: its level, and the haze, acid rain and bad air marks
 *   (every two seconds; protocol 20)
 * @CRAFT_PACKET_RAILWAY: server → client `(a(udddddddddb)a(iii))`: every
 *   piece of railway track (id; start x, y, z; heading x, z; end x, y,
 *   z; whether an overhead line feeds it) and every overhead line mast,
 *   the whole network each time it changes and on joining (protocol 21)
 * @CRAFT_PACKET_RAIL_SIGNALS: server → client `(a(iiiyy))`: every block
 *   signal (x, y, z, facing 0-3) and its aspect (0 red, 1 green), when
 *   any changes and on joining (protocol 21)
 * @CRAFT_PACKET_TRAINS: server → client `(a(uqda(qudddd)))`: the trains
 *   near the player, ten times a second: id, flags (1 horn, 2 derailed,
 *   4 moving, 8 lights), speed, and every car front to back (its kind,
 *   +0x8000 when it faces backwards; its middle x, y, z at the rail head;
 *   its heading in degrees) (protocol 21)
 * @CRAFT_PACKET_TRAIN_RIDE: server → client `(uuub)`: the train the
 *   player rides (0: none), the car, the seat and whether they drive
 *   (protocol 21)
 * @CRAFT_PACKET_TRAIN_STATE: server → client `(dddddds)`: for a rider,
 *   four times a second: speed, throttle, brake, fuel (0-1, -1 none),
 *   water (0-1, -1 none), power (0-1: the line's supply or the battery,
 *   -1 none) and a status line (protocol 21)
 * @CRAFT_PACKET_TRAIN_CONTROL: client → server `(uddyb)`: the driver's
 *   train, throttle 0-1, brake 0-1, direction (0 forwards, 1 backwards)
 *   and the horn (protocol 21)
 * @CRAFT_PACKET_TRAIN_USE: client → server `(uuy)`: a train's car was
 *   used: train, car, and how (0 use: get in, fuel it, show its load; 1
 *   sneaking: uncouple behind it; 2 hit: pick it up) (protocol 21)
 * @CRAFT_PACKET_RADIATION: server → client `(ddb)`: the radiation where
 *   the player is (mSv a minute), their dose (mSv) and whether a Geiger
 *   counter is in hand, once a second while any of them matters
 *   (protocol 22)
 * @CRAFT_PACKET_OXYGEN: server → client `(ubbyb)`: on the Moon, once a
 *   second: the suit's oxygen left (seconds), whether there is air to
 *   breathe, whether a suit is worn, how full of air the room is (percent,
 *   0 outside) and whether it is leaking out; off the Moon one with air
 *   and no suit clears the gauge (protocol 23; the room since 31)
 *
 * @CRAFT_PACKET_NEEDS: server → client `(ddddu)`: thirst (0-20), body
 *   temperature (°C), wetness (0-1), what the air feels like (°C) and
 *   flags (1 thirst on, 2 warmth on, 4 sick), once a second where the
 *   world mode has needs (protocol 24)
 *
 * @CRAFT_PACKET_GRID_STATE: server → client
 *   `(a(qqqu)a(yyyyb)ia(qqquyyyb))`: a grid player's worn gear (rig,
 *   backpack, secure), where each inventory slot sits (where, grid, x, y,
 *   turned), the open case's slot (-1) and what is in it (stack, grid, x,
 *   y, turned) (protocol 25)
 * @CRAFT_PACKET_GRID_TAKE: client → server `(uu)`: a slot (inventory,
 *   100- gear, 110- armour, 200- the open case) to the cursor, and how
 *   (#CraftClickButton; shift: into the open container) (protocol 25)
 * @CRAFT_PACKET_GRID_PUT: client → server `(uuiib)`: the cursor to a
 *   place: where, grid (or slot), x, y, turned (protocol 25)
 * @CRAFT_PACKET_GRID_QUICK: client → server `(uu)`: bind an inventory slot
 *   to a quick slot (4-8) (protocol 25)
 * @CRAFT_PACKET_GRID_OPEN: client → server `(i)`: open a case in the grids
 *   beside them (-1: close it) (protocol 25)
 * @CRAFT_PACKET_BODIES: server → client `(a(ddd))`: where the player's
 *   bodies lie, every five seconds (protocol 25)
 * @CRAFT_PACKET_RV_DIG: client → server `(uiii)`: break a block inside a
 *   camper's interior: the vehicle, the cell in its grid (protocol 26)
 * @CRAFT_PACKET_RV_PLACE: client → server `(uiiiq)`: place the held block
 *   into a cell of a camper's interior (protocol 26)
 * @CRAFT_PACKET_RV_USE: client → server `(uiiib)`: use a block of a
 *   camper's interior (a bed, the stove, the panel...), sneaking or not;
 *   a block that does nothing uses the vehicle itself (protocol 26)
 * @CRAFT_PACKET_QUESTS: server → client `(a(ssddb))`: the player's
 *   contracts: each one's title, its progress, and where it leads (x, z;
 *   the last says whether it has a place) (protocol 27)
 * @CRAFT_PACKET_GUIDE: server → client `(ssssuuubddbs)`: the player's
 *   guide step (0.71): its chapter, its title, how to do it, the progress
 *   ("2/4", or empty), its number in the chapter, how many the chapter
 *   has, 0 (nothing to show), 1 (a step) or 2 (the guide is finished),
 *   whether the step before was just done, and where it leads (x, z; the
 *   last says whether it has a place) (protocol 29), and the block that
 *   stands there when it is the player's own, or empty (protocol 43)
 * @CRAFT_PACKET_PARTY: server → client `(ba(sdddddb)a(ussddd))`: the
 *   player's party (0.72), twice a second: whether they are in one; the
 *   others in it (name, x, y, z, health, yaw, whether they are online);
 *   its markers (number, name, who made it, x, y, z) (protocol 30)
 * @CRAFT_PACKET_BOARD: server → client `(bxa(uyyssssx)a(ussssxuxxs)a(su))`:
 *   a job board (0.78): whether its window opens, the player's coins; the
 *   jobs (number, kind, state, poster, worker, work, pay, seconds left);
 *   the places to rent (number, name, landlord, tenant, state, price, days,
 *   deposit, seconds until due, where); what is kept for the player
 * @CRAFT_PACKET_SHIP: server → client `(ddddddddu)`: aboard the ship to Mars,
 *   once a second (0.79): seconds of the way done, seconds it takes, then
 *   air, power, heat, water and hull from 0 to 1, seconds of storm to come,
 *   and a bit for each #CraftVoyageFault that is on
 * @CRAFT_PACKET_HORDE: server → client `(yybu)`: what follows the train the
 *   player lives on (0.76), once a second: the pursuit (#CraftPursuit), how
 *   close, 0 to 100, whether it is there, and seconds till it is at this
 *   rate (0: it is not getting closer)
 * @CRAFT_PACKET_RACK: server → client `(iiiya(yqy))`: what is in a rack near
 *   the player (0.83): its lowest block, flags (1 shut off, 2 too hot, 4 no
 *   power, 8 a workstation is busy), and for each thing in it the unit, the
 *   item and a #CraftServerState
 * @CRAFT_PACKET_RACK_USE: client → server `(iiiyb)`: a rack, the unit the
 *   player points at, and whether to take out what is there (else what they
 *   hold goes in)
 * @CRAFT_PACKET_BUILD_PLAN: server → client `(a(iiiq))`: the blocks an AI
 *   would place (block 0: remove) for the player (0.87), shown as a ghost;
 *   none when it is over
 * @CRAFT_PACKET_CUTSCENE: server → client `(sudddda{sv})`: something worth
 *   watching happens (0.89): the scene's name (empty: whatever plays has to
 *   stop, there is danger), the entity it is about (0: none), the place it is
 *   about and the way that faces (degrees, as a player's yaw), and more:
 *   `wait` b, the server waits for CUTSCENE_STATE before it goes on; `asked`
 *   b, an operator asked for it
 * @CRAFT_PACKET_CUTSCENE_STATE: client → server `(u)`: a #CraftCutsceneState
 * @CRAFT_PACKET_HEARING: server → client `(d)`: seconds the player's ears ring yet (0.94)
 * @CRAFT_PACKET_GASES: server → client `(dddbd)`: percent of fumes, oxygen and
 *   coal gas around the player, whether they carry a meter, how bad it is (0.94)
 * @CRAFT_PACKET_SWAP_HANDS: client → server `()`: what is in the hand goes
 *   into the off hand, and the other way round (0.95)
 * @CRAFT_PACKET_USE_OFFHAND: client → server `()`: the next PLACE or USE_ITEM
 *   is made with the off hand (0.95)
 * @CRAFT_PACKET_HELD: server → client `(uqq)`: what a player in view holds:
 *   their id, the item in the hand and in the off hand (0: nothing) (0.95)
 * @CRAFT_PACKET_MENU: server → client `(ssa(ssb))`: a window of things to
 *   choose: its title, a line or two, and for each row what is on its button,
 *   the command it says and whether it can be chosen (0.97)
 * @CRAFT_PACKET_INV_USE: client → server `(u)`: eat, drink, use (medicine) or
 *   put on what is in that inventory slot, without holding it (0.119)
 * @CRAFT_PACKET_AGAINST: client → server `(y)`: which side of its cell the
 *   next PLACE sets its block against, as craft_blocks_laid_as() counts them
 *   (0.126; only for what hangs on walls)
 * @CRAFT_PACKET_JAM: server → client `(uq)`: the gun (its item) in that slot of
 *   the keys is jammed until it is reloaded or cleaned; 0: it is not (0.123)
 * @CRAFT_PACKET_HIT: server → client `(uddddddb)`: a creature was hit: its id,
 *   where (x, y, z), which way the blow went and how fast (x, z), the health
 *   it took (0: nothing to bleed of) and whether it died of it (0.127)
 * @CRAFT_PACKET_TRAIN_LIGHTS: client → server `(uy)`: a train and which of its
 *   lights are to be on, #CraftTrainLights (0.127)
 *
 * Every packet type.  Numbers are part of the protocol: only append.
 */
typedef enum
{
	CRAFT_PACKET_HELLO = 1,
	CRAFT_PACKET_WELCOME,
	CRAFT_PACKET_DISCONNECT,
	CRAFT_PACKET_KEEPALIVE,
	CRAFT_PACKET_CHUNK,
	CRAFT_PACKET_CHUNK_UNLOAD,
	CRAFT_PACKET_BLOCK_CHANGE,
	CRAFT_PACKET_MOVE,
	CRAFT_PACKET_TELEPORT,
	CRAFT_PACKET_DIG,
	CRAFT_PACKET_PLACE,
	CRAFT_PACKET_PLAYER_ADD,
	CRAFT_PACKET_PLAYER_MOVE,
	CRAFT_PACKET_PLAYER_REMOVE,
	CRAFT_PACKET_CHAT,
	CRAFT_PACKET_GAME_MODE,
	CRAFT_PACKET_TIME,
	CRAFT_PACKET_INVENTORY,
	CRAFT_PACKET_SELECT_SLOT,
	CRAFT_PACKET_INV_CLICK,
	CRAFT_PACKET_CLOSE_WINDOW,
	CRAFT_PACKET_CREATIVE_SET,
	CRAFT_PACKET_DROP,
	CRAFT_PACKET_USE_BLOCK,
	CRAFT_PACKET_USE_ITEM,
	CRAFT_PACKET_DIG_START,
	CRAFT_PACKET_HEALTH,
	CRAFT_PACKET_RESPAWN,
	CRAFT_PACKET_ATTACK,
	CRAFT_PACKET_ENTITY_ADD,
	CRAFT_PACKET_ENTITY_MOVE,
	CRAFT_PACKET_ENTITY_REMOVE,
	CRAFT_PACKET_EXPLOSION,
	CRAFT_PACKET_CONTAINER,
	CRAFT_PACKET_COMPUTER_INPUT,
	CRAFT_PACKET_VIEW_DISTANCE,
	CRAFT_PACKET_AUTH_CHALLENGE,
	CRAFT_PACKET_AUTH_KEY,
	CRAFT_PACKET_AUTH_REFUSED,
	CRAFT_PACKET_BLOCK_STATES,
	CRAFT_PACKET_WEATHER,
	CRAFT_PACKET_LIGHTNING,
	CRAFT_PACKET_INTERACT,
	CRAFT_PACKET_VEHICLE_MOVE,
	CRAFT_PACKET_DISMOUNT,
	CRAFT_PACKET_MOUNT,
	CRAFT_PACKET_VEHICLE_STATE,
	CRAFT_PACKET_ENTITY_DATA,
	CRAFT_PACKET_CELL_FLUIDS,
	CRAFT_PACKET_WIRES,
	CRAFT_PACKET_CONTAINER_ACTION,
	CRAFT_PACKET_MONITOR,
	CRAFT_PACKET_SOUND,
	CRAFT_PACKET_SHOOT,
	CRAFT_PACKET_RELOAD,
	CRAFT_PACKET_CLAIMS,
	CRAFT_PACKET_RESEARCH,
	CRAFT_PACKET_RECIPES,
	CRAFT_PACKET_RECIPE_FILL,
	CRAFT_PACKET_POLLUTION,
	CRAFT_PACKET_RAILWAY,
	CRAFT_PACKET_RAIL_SIGNALS,
	CRAFT_PACKET_TRAINS,
	CRAFT_PACKET_TRAIN_RIDE,
	CRAFT_PACKET_TRAIN_STATE,
	CRAFT_PACKET_TRAIN_CONTROL,
	CRAFT_PACKET_TRAIN_USE,
	CRAFT_PACKET_RADIATION,
	CRAFT_PACKET_OXYGEN,
	CRAFT_PACKET_NEEDS,
	CRAFT_PACKET_GRID_STATE,
	CRAFT_PACKET_GRID_TAKE,
	CRAFT_PACKET_GRID_PUT,
	CRAFT_PACKET_GRID_QUICK,
	CRAFT_PACKET_GRID_OPEN,
	CRAFT_PACKET_BODIES,
	CRAFT_PACKET_RV_DIG,
	CRAFT_PACKET_RV_PLACE,
	CRAFT_PACKET_RV_USE,
	CRAFT_PACKET_QUESTS,
	CRAFT_PACKET_GUIDE,
	CRAFT_PACKET_PARTY,
	CRAFT_PACKET_HORDE,
	CRAFT_PACKET_BOARD,
	CRAFT_PACKET_SHIP,
	CRAFT_PACKET_RACK,
	CRAFT_PACKET_RACK_USE,
	CRAFT_PACKET_BUILD_PLAN,
	CRAFT_PACKET_CUTSCENE,
	CRAFT_PACKET_CUTSCENE_STATE,
	CRAFT_PACKET_HEARING,
	CRAFT_PACKET_GASES,
	CRAFT_PACKET_SWAP_HANDS,
	CRAFT_PACKET_USE_OFFHAND,
	CRAFT_PACKET_HELD,
	CRAFT_PACKET_MENU,
	CRAFT_PACKET_INV_USE,
	CRAFT_PACKET_JAM,
	CRAFT_PACKET_AGAINST,
	CRAFT_PACKET_HIT,
	CRAFT_PACKET_TRAIN_LIGHTS,
	CRAFT_PACKET_TYPE_LAST
} CraftPacketType;

/**
 * CraftCutsceneState:
 * @CRAFT_CUTSCENE_STATE_OFF: this player watches no cutscenes (until told
 *   otherwise nobody does)
 * @CRAFT_CUTSCENE_STATE_ON: they do
 * @CRAFT_CUTSCENE_STATE_OVER: the last one they were sent is over, or was
 *   never begun
 *
 * What a client says in CRAFT_PACKET_CUTSCENE_STATE (0.89).  A number that is
 * none of these is ignored.
 */
typedef enum
{
	CRAFT_CUTSCENE_STATE_OFF,
	CRAFT_CUTSCENE_STATE_ON,
	CRAFT_CUTSCENE_STATE_OVER
} CraftCutsceneState;

GType
craft_cutscene_state_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_CUTSCENE_STATE (craft_cutscene_state_get_type())

GType
craft_packet_type_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_PACKET_TYPE (craft_packet_type_get_type())

const gchar *
craft_packet_type_get_signature(
	CraftPacketType type
);

/**
 * CraftPacket:
 *
 * An immutable, reference-counted message.  Safe to share between
 * threads: send the same packet to many connections.
 */
typedef struct _CraftPacket CraftPacket;

GType
craft_packet_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_PACKET (craft_packet_get_type())

CraftPacket *
craft_packet_new(
	CraftPacketType  type,
	GVariant     *body
);

CraftPacket *
craft_packet_new_printf(
	CraftPacketType  type,
	const gchar  *format,
	...
);

CraftPacket *
craft_packet_ref(
	CraftPacket *packet
);

void
craft_packet_unref(
	CraftPacket *packet
);

CraftPacketType
craft_packet_get_packet_type(
	CraftPacket *packet
);

GVariant *
craft_packet_get_body(
	CraftPacket *packet
);

GBytes *
craft_packet_encode(
	CraftPacket *packet,
	gsize     compress_threshold
);

CraftPacket *
craft_packet_decode(
	const guint8  *frame,
	gsize          length,
	GError       **error
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftPacket, craft_packet_unref)

G_END_DECLS

#endif /* CRAFT_PACKET_H */
