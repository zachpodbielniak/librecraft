/* craft-server-private.h - the server's internals shared by its source files
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Ownership and threads (docs/architecture/threading.org):
 *
 *   - The *global tick* thread owns CraftServer's fields, the session table,
 *     the region list and the section map.  It runs between region ticks
 *     only: while it works no region ticks.
 *   - During the parallel phase each CraftTickRegion is ticked by exactly one
 *     pool thread, which owns that region's world shard, its sessions and
 *     their per-session state.  Regions never touch each other.
 *   - Worker threads (chunk load/generate, region-file writes) see only
 *     chunk objects nobody else holds, the generator (pure) and the region
 *     store (internally locked); they report through `loaded` (an async
 *     queue) and `pending` (a mutex-guarded set).
 *   - Connections are thread safe by contract.
 */

#ifndef CRAFT_SERVER_PRIVATE_H
#define CRAFT_SERVER_PRIVATE_H

#include "librecraft.h"
#include <yaml-glib.h>
#include "craft-portal-private.h"

G_BEGIN_DECLS

typedef struct _CraftSession    CraftSession;
typedef struct _CraftTradeTable CraftTradeTable;
typedef struct _CraftTickRegion CraftTickRegion;
typedef struct _CraftPowerGrid CraftPowerGrid;
typedef struct _CraftGlobalNet CraftGlobalNet;

/*
 * CraftSession:
 *
 * One player in the world.  Created by the global tick when a HELLO is
 * accepted, then owned by its region's thread during region ticks.
 */
/* container_vehicle when the open window is the player's pocket computer (0.39) */
#define CRAFT_CONTAINER_POCKET (G_MAXUINT)

/* the grid inventory (0.55, craft-grid-inv.c) */
#define CRAFT_GRID_PLAYER_SLOTS  (96)    /* a grid player's slot inventory */
#define CRAFT_GRID_WEAPON_SLOTS  (4)     /* 0 primary, 1 secondary, 2 holster, 3 melee */
#define CRAFT_GRID_WEAPON_BACK   (1)   /* the second long gun, or a tool (0.122) */
#define CRAFT_GRID_WEAPON_MELEE  (3)
#define CRAFT_GRID_FIRST_LOOSE   (9)     /* 4-8 quick slots, 9- the rest */
#define CRAFT_GRID_GEAR_SLOTS    (3)
#define CRAFT_GRID_GEAR_RIG      (0)
#define CRAFT_GRID_GEAR_BACKPACK (1)
#define CRAFT_GRID_GEAR_SECURE   (2)
#define CRAFT_GRID_SLOT_GEAR     (100)   /* GRID_TAKE: 100-102 the gear */
#define CRAFT_GRID_SLOT_ARMOUR   (110)   /* 110-114 the armour */
#define CRAFT_GRID_SLOT_CASE     (200)   /* 200- the open case's items */

/* where a grid player's slot sits (CraftGridPlace.where; GRID_PUT's where) */
enum
{
	CRAFT_GRID_AT_NONE,
	CRAFT_GRID_AT_WEAPON,
	CRAFT_GRID_AT_POCKETS,
	CRAFT_GRID_AT_RIG,
	CRAFT_GRID_AT_BACKPACK,
	CRAFT_GRID_AT_SECURE,
	CRAFT_GRID_PUT_GEAR = 10,
	CRAFT_GRID_PUT_ARMOUR,
	CRAFT_GRID_PUT_CASE,
	CRAFT_GRID_PUT_DROP,
	CRAFT_GRID_PUT_TOOLBAR      /* (0.119) @grid: 0 to 4, the keys 5 to 9 */
};

typedef struct
{
	guint8   where;
	guint8   grid;
	guint8   x;
	guint8   y;
	gboolean rotated;
} CraftGridPlace;

/* gases in rooms (0.94, craft-gases.c) */
typedef struct _CraftGases CraftGases;

struct _CraftSession
{
	guint          id;
	CraftConnection  *conn;          /* (owned) */
	gchar         *name;          /* (owned) */
	CraftGameMode     mode;
	gboolean       op;
	guint64        research_rev;      /* (0.44) the research revision it was last sent + 1 */
	guint          research_seen;     /* the node it was last told it researched + 1 */
	gboolean       claim_corner_set;  /* (0.43) a claim stake's first corner is set */
	gint           claim_corner[2];   /* its X and Z */
	gint           rent_corner[2][2]; /* (0.78) x, z: the last two /rent corner, the newest second */
	guint          rent_corners;
	gboolean       board_open;        /* (0.78) send BOARD and open its window */
	gboolean       board_dirty;       /* send BOARD again */
	guint64        board_sent;        /* the tick it was sent last */
	gint64         sprayed_at;        /* (0.92) an extinguisher; monotonic */
	gint64         talked_at;         /* (0.92) */
	gint64         traded_at;         /* (0.91) at an exchange, monotonic */
	gdouble        vehicle_air;       /* (0.91) seconds a land vehicle has had nothing under it, and from what height */
	gdouble        vehicle_air_from;
	guint64        vehicle_put_tick;  /* the region tick the server last looked for ground under it */
	gboolean       ground_moved;      /* (0.97) they took or dropped things since the last save: all is saved when they leave */
	gboolean       board_moved;       /* things or coins went to or from the board or bank: all is saved when they leave */
	gboolean       claim_admin;       /* an operator's next stake makes an admin claim */
	gboolean       claims_dirty;      /* send it the claims around it */
	gdouble        claims_center[2];  /* where it was when last sent them */
	gint64         claim_denied_us;   /* when it was last told it may not (once a second) */
	gdouble        played;            /* seconds played in this world (claim budgets) */

	gdouble        pos[3];        /* feet */
	gdouble        yaw;
	gdouble        pitch;
	gboolean       on_ground;
	gboolean       moved;         /* since the last broadcast */

	gint           view_h;        /* chunks: the smaller of the server's and the client's */
	gint           view_v;
	GHashTable    *sent;          /* chunk key set the client holds */
	GArray        *wanted;        /* (element-type gint64) chunk keys in view, nearest first */
	CraftChunkPos     wanted_center; /* the chunk @wanted was computed around */
	gboolean       wanted_valid;
	guint             wanted_next;   /* 0.72: every chunk of @wanted before this one is sent */
	gboolean          wanted_fresh;  /* @wanted changed: what left it is still to be unloaded */
	guint             view_down_for; /* (0.97) ticks for which it still counts as flying a lander */
	gint              wanted_down;   /* (0.97) chunks downwards @wanted has under a lander that is flown, 0: none */
	CraftChunkPos     wanted_lead;   /* 0.61: the chunk ahead (where it will be in LEAD seconds) @wanted leans to */
	gdouble           stream_prev[3]; /* its position at the last view update, and its speed since */
	gdouble           stream_vel[3];
	gboolean          stream_seen;
	GHashTable    *visible;       /* session id set the client was told about */

	gint64         rate_window;   /* start of the current second (monotonic us) */
	guint          rate_count;    /* packets in it */
	gint64         last_heard;    /* monotonic us of the last packet */

	gchar         *kick;          /* (nullable) set by a region: drop with this reason */
	CraftTickRegion  *region;        /* (unowned) the region that ticks this player */

	/* survival (craft-player.c) */
	CraftInventory   *inventory;     /* (owned) 36 slots, hotbar first */
	CraftInventory   *grid;          /* (owned) 9 slots; the first grid_size x grid_size, row-major */
	guint             grid_size;     /* 2, or 3 at a crafting table */
	CraftItemStack    cursor;        /* held on the mouse in the inventory screen */
	CraftItemStack    output;        /* what the grid crafts */
	guint16           locked_told;   /* the last thing one was told has to be researched (0.97) */
	guint             selected;      /* hotbar slot */
	gdouble           health;
	gdouble           food;
	gdouble           saturation;   /* (0.42) eaten up before food; never more than food */
	guint             food_ticks;
	guint             still_ticks;  /* (0.98) how long they have not stirred */
	gdouble           still_at[3];
	guint             regen_ticks;
	guint             starve_ticks;
	gboolean          dead;
	gboolean          airborne;
	gdouble           fall_peak;
	guint             air;           /* ticks of breath left (CRAFT_PLAYER_AIR_TICKS full) */
	guint             drown_ticks;   /* since the last drowning hurt */
	gboolean          thin_air;      /* (0.94) too little oxygen where they are (craft-gases.c) */
	gboolean          fume_warned;   /* told of a headache */
	guint             fume_seconds;  /* in fumes that harm */
	gboolean          gases_told;    /* with a meter, last time */
	gboolean          gases_shown;   /* GASES said there was something */
	CraftEars         ears;          /* (0.94) what they had lately, how long they ring (craft-ears.c) */
	guint             ears_ticks;    /* since they healed last */
	guint             ears_told;     /* seconds since HEARING was sent */
	gboolean          ears_dirty;
	CraftSoundWay     way;           /* the way of the last shot to them, for half a second */
	gint              way_key[6];    /* from where to where */
	guint64           way_tick;
	gboolean          way_known;
	guint             burn_ticks;    /* ticks still burning after leaving lava (or fire, lightning) */
	CraftWeather      weather;       /* what it was last told (craft-weather-tick.c) */
	gboolean          weather_sent;
	guint             vehicle;       /* the entity id of the vehicle ridden, 0: on foot (craft-vehicles.c) */
	guint             seat;          /* 0: driving, 1: a passenger */
	guint64           prospect_tick; /* (0.97) the region tick from which the prospector looks into the ground again */
	guint64           vehicle_tick;  /* the region tick the move credits were last topped up (craft-vehicles.c) */
	guint             vehicle_rejects;
	gdouble           vehicle_credit[3]; /* what the driver may still cover: blocks across, up, down */
	guint             mount_again;       /* ticks until MOUNT is sent once more: a vehicle made this tick is not known to the client yet (0.79) */
	gdouble           lander_v;          /* a lander's speed up as the server saw it (0.79) */
	gdouble           lander_dy;         /* its way up since, */
	gdouble           lander_top;        /* how high it can be at most with its tank empty */
	guint             lander_ticks;      /* and in how many ticks */
	gboolean          lander_down;       /* standing on its legs */
	gdouble           vehicle_coast;     /* blocks an empty tank may still roll */
	guint64           vehicle_crash_tick; /* the region tick of the last impact taken from the driver */
	guint             container_vehicle; /* the open window is this vehicle's cargo box (0: a block's;
	                                        CRAFT_CONTAINER_POCKET: the pocket computer's screen) */
	CraftComputer    *pocket;        /* (owned) (nullable) the pocket computer running (craft-pocket.c, 0.39) */
	GObject          *pocket_host;   /* (owned) (nullable) its host: this player */
	guint             portal_ticks;  /* ticks stood in a portal (craft-portals.c) */
	guint             portal_cooldown;
	gboolean          portal_pending; /* travelled: waiting at @portal_target for the ground */
	gint              portal_target[3];
	gdouble           portal_from[3];   /* and where they set out */
	gboolean          portal_flight; /* not by a portal but by craft_portals_send(): none is looked for or built */
	gboolean          wire_started;  /* a wire spool was used on a pole (0.36): */
	gint              wire_from[3];  /* that pole */
	gboolean          use_sneak;     /* the last USE_ITEM was made sneaking (0.48) */
	guint             against;       /* what the next PLACE is set against, one more; 0: not said (0.126) */
	gboolean          use_offhand;   /* the next PLACE or USE_ITEM is the off hand's (0.95) */
	guint16           held_told[2];  /* the items those who see them were told they hold (0.95) */
	gboolean          held_changed;  /* and they changed this tick */
	gboolean          sits;          /* in something (0.97), looked up once a tick for all who see them */
	gdouble           seat_yaw;      /* and the way that faces; a train car sets it as it moves them */
	gboolean          oxygen_told;   /* an OXYGEN gauge is up on their screen (0.52) */
	/* world modes (0.54) */
	const gchar      *last_hurt_kind; /* (static) the kind of creature that did it, NULL for none (0.97) */
	const gchar      *last_hurt_by;  /* (static) what hurt them last: "fall", "zombie", ... for player_died */
	gdouble           thirst;        /* 0 (parched) .. 20 (quenched), when the mode has water */
	GHashTable       *reputation;    /* (0.57) (nullable) faction name → standing (GINT_TO_POINTER) */
	gboolean          infected;      /* (0.58) a zombie's bite: health drains until antibiotics */
	guint             infection_seconds;
	gdouble           body_temp;     /* °C, when the mode has warmth */
	gdouble           wetness;       /* 0 .. 1: soaked by rain or water, drying */
	guint             needs_ticks;   /* ticks to the next needs update */
	gboolean          sick;          /* drank dirty water: food and thirst drain fast for a while */
	guint             sick_seconds;
	guint64              scooped;         /* the tick of their last handful of water (0.132) */
	guint64              dry_told;        /* the tick they were told where there is water (0.132) */
	guint64              hot_told;        /* the tick they were told why they are too hot (0.131) */
	guint64              heater_told;     /* the tick they were told that the heater beside them is off (0.119) */
	gboolean          track_started; /* a track layer was used once (0.48): */
	gdouble           track_from[3]; /* where the track begins */
	gdouble           joined_at[3];  /* (0.97) where they came into the world: a seat they left in is theirs again */
	guint             joined_ticks;  /* ticks that is still looked for */
	guint             placed_ticks;  /* (0.106) put down at the world's spawn: ticks they may yet be moved out of a tree */
	gdouble       rail_told[2];  /* (0.75) where they were when last told of the track around them (an endless line) */
	guint             track_node;    /* the track end it carries on from (0: a fresh start) */
	guint             train;         /* the train ridden (0.48, craft-train.c), 0: none */
	guint             train_car;     /* its car */
	guint             train_seat;    /* the seat (0 in a locomotive: the driver's) */
	gboolean          train_driving;
	gdouble           rad_dose;      /* mSv taken in (0.49, craft-nuclear.c) */
	gdouble           rad_rate;      /* mSv a minute, the last second */
	gboolean          hidden;            /* (0.91) wears a stealth suit: seen at half the distance */
	guint             rad_ticks;
	gboolean          rad_told;
	gboolean          raw_told;       /* (0.108) that raw food is better cooked: once a visit */
	gboolean          digging;
	gint              dig[3];
	guint             dig_ticks;     /* this player's ticks since the dig started */
	gboolean          dig_done;      /* the client finished early: held until dig_ticks catch up */
	guint             hurt_cooldown;
	guint             struck_ticks;  /* (0.128) a train just threw them aside: it does not hurt them again yet */
	guint64           full_told;     /* (0.97) when they were last told of no room for what lies here */
	/* just come (back) into the world (0.96, craft-player.c) */
	guint             shelter_ticks;  /* nobody attacks them, 0: over */
	guint             shelter_wait;   /* ticks it may yet wait for them to move */
	gdouble           shelter_at[3];  /* where they came in */
	gboolean          shelter_clear;  /* who prowled there is sent away */
	guint             quiet_ticks;    /* nothing hostile appears round them */
	gboolean          fell;           /* they come back from dying: the horde that did it has had its fill (0.123) */
	/* combat (0.41, craft-combat-server.c) */
	CraftInventory   *armour;        /* (owned) head, chest, legs, feet, off hand */
	gboolean          grid_on;       /* the grid inventory (0.55): inventory has CRAFT_GRID_PLAYER_SLOTS */
	CraftInventory   *gear;          /* (owned) (nullable) worn rig, backpack and secure container */
	CraftGridPlace    place[CRAFT_GRID_PLAYER_SLOTS]; /* where each slot sits */
	guint16           tidy_no[16];  /* (0.97) what did not fit even with everything moved up */
	guint             tidy_no_n;
	guint32           tidy_no_sum;  /* and with what in the grids that was */
	gint              open_case;     /* the slot of a case open beside the grids, -1 */
	guint64           last_swing;    /* region tick of the last melee swing */
	guint             bleed_ticks;
	gdouble           bleed_rate;    /* hit points a tick while bleeding */
	guint             reload_ticks;  /* a reload under way */
	guint             reload_slot;   /* the hotbar slot of the gun being reloaded */
	guint16           reload_item;   /* the gun's item when the reload began (a swap cancels it) */
	guint64           ready_tick;    /* the held gun may fire from this region tick */
	guint16           jammed[CRAFT_INVENTORY_HOTBAR]; /* the gun that is jammed in each key's slot, 0: none (0.123) */
	const gchar      *ground_of;     /* (interned) (nullable) whose ground it is on (0.77) */
	guint64           theft_at;      /* the tick a resident last saw it steal (0.77) */
	gboolean          inv_dirty;
	gboolean          health_dirty;
	GHashTable       *visible_entities; /* entity id set the client was told about */

	/* an open container window (chest, furnace): its block, or none */
	gboolean          container_open;
	gint              container[3];
	gboolean          container_dirty;  /* send it at the end of the region tick */
	guint64           no_room_said;     /* region tick until which "no room" is not said again (0.97) */
	guint16           left_items[6]; /* (0.128) what a box kept for want of room, not told yet */
	guint             left_n;        /* how many, those past the array too */

	/* beds (craft-nature.c) */
	gboolean          has_spawn;        /* a bed set this player's own spawn */
	gdouble           spawn[3];
	gboolean          sleeping;
	gboolean          sleep_told;       /* the others know that they are in bed (0.97) */
	/* 0.60: a camper's bed set it: the camper (lasting id) and the bed's cell
	 * in its grid, so the spawn travels with the camper (spawn[] is where it
	 * was last, for when the camper is not around) */
	guint64           spawn_vehicle;
	gdouble           fell_at[3];   /* (0.97) where their things fell when they died */
	guint64           fell_until;   /* and until when they are told the way there (world time), 0: nowhere */
	gboolean          bed_only;     /* (0.76) their next bed on a train is given without bringing them there */
	gint              spawn_cell[3];
	guint64           aboard;       /* (0.121) the car of a train they left the game in, 0: none */
	gdouble           aboard_at[3]; /* and where in it, in the car's own cells */
	guint             put_ticks;    /* (0.121) they were put off a train or into a car so short a time ago: where their client still says they are does not count */
	guint64           put_room;     /* the car's room they were put in, 0: beside the train */
	gdouble           put_at[3];    /* and where in it */
	guint             aboard_wait;  /* ticks it has been looked for since they came back */
	/* contracts (0.64, craft-quests.c): the ones taken, and the last trader's offers */
	GPtrArray        *contracts;        /* (element-type CraftContract) (owned) (nullable) */
	GPtrArray        *contract_offers;  /* (element-type CraftContract) (owned) (nullable) */
	gdouble           offers_at[3];     /* where the trader that made them stands */
	GPtrArray        *jobs_today;       /* (element-type utf8) (owned) (nullable): the offers taken today, job_key() (0.68) */
	gboolean          contracts_dirty;  /* send QUESTS at the end of the tick */
	/* parties (0.72, craft-party.c): written by the global tick only */
	guint             party_id;         /* 0: none */
	gboolean          party_fire;       /* its members can hurt each other */
	gboolean          party_dirty;      /* PARTY goes out at the next global tick */
	/* the guide (0.71, craft-guide-server.c) */
	GHashTable       *guide_have;       /* (element-type utf8 guint) (owned) (nullable): step id → how far, G_MAXUINT: done */
	gchar            *guide_chapter;    /* (owned) (nullable): the chapter they asked for */
	gboolean          guide_on;         /* they are shown it */
	gboolean          guide_known;      /* their file says (or they are new) */
	gboolean          guide_dirty;      /* send GUIDE at the end of the tick */
	const CraftGuideStep *guide_shown; /* (0.97) the step last found to be theirs, of the server's guide */
	gboolean          guide_cheer;      /* a step was done since the last GUIDE */
	gboolean          guide_night;      /* they have lived since dusk */
	guint             guide_ticks;      /* ticks to the next look at what they carry */
	gboolean          guide_drove;      /* (0.97) they were driving at the last look, and where */
	gdouble           guide_was[2];
	guint             guide_place_age;  /* looks since the place was looked up */
	gboolean          guide_has_place;
	guint             guide_near_ring;  /* (0.97) how far out a building was looked for, in rings */
	guint             guide_near_cell;    /* and how much of that ring is done */
	gint              guide_near_from[2]; /* and from where */
	gint              guide_been[24][2];   /* buildings they have looked through for this step */
	guint             guide_been_kind[24]; /* and of what kind each is (g_str_hash()) */
	guint             guide_near_kind;    /* that of the one the marker leads to */
	const CraftGuideStep *guide_near_step; /* (unowned) (nullable): the step all this is for, only compared */
	guint             guide_near_wide;    /* how often the search was made wider (0.134) */
	guint             guide_been_n;
	guint             guide_near_for;     /* looks they have been at the one it leads to */
	gdouble           guide_oil[2];       /* x and z of what their prospector found last (0.100) */
	gboolean          guide_has_oil;
	gdouble           guide_place[3];   /* the settlement a `reach` step leads to */
	GHashTable       *guide_places;     /* (element-type utf8 CraftBlockPos) (owned) (nullable): where their own machines stand (0.115) */
	const gchar      *guide_own;        /* (nullable) (static): the one the marker leads back to now, */
	gdouble           guide_own_at[2];  /* its x and z */
	guint             guide_own_looks;
	const CraftGuideStep *guide_fetched; /* (unowned) (nullable): the step whose `back` they have been to, only compared */
	/* cutscenes (0.89, craft-cutscenes.c) */
	gboolean          watches;          /* their client plays them */
	guint             watching;         /* ticks the one they were sent may still run, 0: none does */
	guint             watching_entity;  /* what it is about: that is no danger to them */
	gint64            hurt_at;          /* when they were last hurt, monotonic; 0: never */
	gdouble           lander_high;      /* how high the lander they are in has been since it last stood */
	gboolean          lander_told;      /* its landing was told already */
	guint             crew_wait;        /* ticks till the rocket they are in has gone, 0: in none */
	gint              crew_to[3];       /* where it takes them */
};

/*
 * CraftTickRegion:
 *
 * A connected group of sections ticked together on one thread.  Its world
 * shard holds exactly the loaded chunks of its sections.
 */
/*
 * CraftProgressionMode:
 *
 * A world's progression (0.44): off, each player alone, or by team.
 */
typedef enum
{
	CRAFT_PROGRESSION_OFF,
	CRAFT_PROGRESSION_PLAYER,
	CRAFT_PROGRESSION_TEAM
} CraftProgressionMode;

typedef struct _CraftProgress CraftProgress;
typedef struct _CraftSpills CraftSpills;   /* craft-spills.c (0.46) */
typedef struct _CraftPollution CraftPollution;   /* craft-pollution.c (0.47) */
typedef struct _CraftRailway CraftRailway;       /* craft-railway.c, craft-train.c (0.48) */
typedef struct _CraftNuclear CraftNuclear;       /* craft-nuclear.c (0.49) */
typedef struct _CraftSpace CraftSpace;           /* craft-space.c (0.52) */
typedef struct _CraftShips CraftShips;
typedef struct _CraftParties CraftParties;       /* craft-party.c (0.72) */
typedef struct _CraftJobs CraftJobs;             /* craft-jobs.c (0.78) */
typedef struct _CraftRent CraftRent;             /* craft-rent.c (0.78) */
typedef struct _CraftEconomy CraftEconomy;       /* craft-economy.c (0.50) */

typedef struct _CraftPistons CraftPistons;       /* craft-piston.c (0.126) */
typedef enum
{
	CRAFT_PISTON_DONE,
	CRAFT_PISTON_WAITS,   /* somebody stands in its way: again in a moment */
	CRAFT_PISTON_STUCK    /* what is before it does not move */
} CraftPistonResult;
typedef struct _CraftGplstone CraftGplstone;     /* craft-gplstone.c (0.124) */

struct _CraftTickRegion
{
	guint64        ways_tick;     /* (0.94) the tick after which ways were counted (craft-ears.c) */
	guint          ways;          /* looked for in it */
	guint64        windows_tick;  /* the same for windows in a blast */
	guint          id;
	CraftServer   *server;        /* (unowned) */
	LrgVoxelWorld *world;         /* (owned) the shard */
	GHashTable    *sections;      /* section key set */
	GPtrArray     *sessions;      /* (element-type CraftSession) unowned */
	gboolean       claimed;       /* scratch for regrouping */
	gint64         tick_us;       /* duration of its last tick */
	gint64         phase_us[CRAFT_TICK_N_PHASES]; /* since the global tick last took them (0.72) */
	gboolean       busy;          /* running a tick on the pool (guarded by the server's barrier_lock) */
	guint64        lagged;        /* ticks it skipped because it was still running */
	GHashTable    *chunk_packets; /* (owned) chunk key → ChunkPacket: CHUNKs lately sent (0.72) */
	GArray        *coords;        /* (owned) (nullable) see craft_region_chunk_coords() (0.72) */
	guint64        coords_at;     /* the tick it was made in */
	GPtrArray      *growing;      /* (element-type LrgVoxelChunk) (owned) (nullable) chunks random ticks have work in (craft-nature.c) */
	GArray         *growing_at;   /* (element-type gint) (owned) (nullable) x, y, z of each */
	guint64         growing_when; /* the tick that was looked at */
	guint8         *grows;        /* (owned) (nullable) by block id: 1 it grows, 2 it cleans the air */
	guint          view_first;    /* whose view is looked after first this tick */
	GPtrArray     *entities;      /* (element-type CraftEntity) owned */
	GHashTable    *block_entities;/* block key → CraftBlockEntity (owned) */
	GHashTable    *ticking;       /* block key set of block entities that tick (furnaces) */
	GSequence     *block_ticks;   /* (element-type CraftBlockTick) owned, by due tick */
	LrgVoxelFluidSim *fluids;     /* (owned) (nullable) created on first use (craft-fluids.c) */
	GHashTable    *tick_index;    /* block key → GSequenceIter in @ticks */
	guint64        tick_seq;      /* insertion order among equal due ticks */
	guint64        ticks;         /* ticks run (spawning cadence) */
	guint32        rng;           /* per-region randomness */
	CraftPowerGrid *power;        /* (owned) (nullable) its electricity (craft-power-grid.c) */
	GHashTable     *belts;        /* (owned) (nullable) running belt key → (speed << 32 | last tick marked) */
	guint           pistons_moved; /* in this tick */
	gboolean        piston_moves; /* a piston is at work: what it takes away is not broken */
	gint            gpl_budget;   /* dust it may still look at in this tick */
	GHashTable     *gpl_waking;   /* (owned) (nullable) cells whose GPLstone is to be looked at; empty between ticks (craft-gplstone.c) */
	GHashTable     *fires;        /* (owned) (nullable) block key set of its fires (craft-weather-tick.c) */
	guint           spill_ticks;  /* ticks counted towards the next spill pass (craft-spills.c) */
	guint           pollution_ticks; /* towards the next POLLUTION packets (craft-pollution.c) */
	GHashTable     *stalls;       /* (owned) block key set of trade stalls near its players (craft-trade.c) */
	GHashTable     *stall_scans;  /* (owned) chunk key → its revision + 1 when last searched for stalls */
	gdouble        blow[3];       /* (0.127) which way, and how fast, what deals the next hit goes; zero: from its attacker */
	gboolean       dry_hit;       /* (0.127) the next hit draws no blood (the sun, lightning) */
};

/*
 * CraftEntityTick:
 *
 * The context an entity tick (and a player action) gets: the region it
 * runs in, on that region's thread.
 */
/* people and factions (0.57, craft-people.c): opaque */
typedef struct _CraftPeople CraftPeople;
typedef struct _CraftTerritory CraftTerritory;   /* craft-territory.c (0.77) */
typedef struct _CraftResidents CraftResidents;   /* craft-residents.c (0.77) */
typedef struct _CraftTownLife CraftTownLife;

/* what a player did to a resident (0.77) */
typedef enum
{
	CRAFT_TOWN_DEED_TRADE,
	CRAFT_TOWN_DEED_HELP,
	CRAFT_TOWN_DEED_THEFT,
	CRAFT_TOWN_DEED_ASSAULT,
	CRAFT_TOWN_DEED_KILLING
} CraftTownDeed;

/* the hideout (0.59, craft-hideout.c): opaque */
typedef struct _CraftHideout CraftHideout;

/*
 * CraftContract (0.64, craft-quests.c): a trader's job, offered or taken.
 */
typedef struct
{
	gchar    *template_id;
	gchar    *title;
	gint      kind;          /* CRAFT_CONTRACT_FETCH .. HUNT */
	guint16   item;          /* fetch: what to bring */
	guint     need;          /* how many to bring or to kill */
	guint     have;          /* how many so far (clear, hunt) */
	gchar    *target;        /* clear: a faction or "zombies" */
	guint     coins;
	gint      rep;
	gchar    *faction;       /* whose job it is: the standing goes there */
	gdouble   giver[3];      /* the trader's stall, where fetch jobs are handed in */
	gdouble   dest[3];       /* deliver: the other settlement; hunt: the compound */
	gboolean  has_dest;
	guint32   token;         /* deliver: the parcel's data word */
	gboolean  done;          /* clear and hunt: finished, paid */
} CraftContract;

#define CRAFT_CONTRACT_FETCH   (0)
#define CRAFT_CONTRACT_DELIVER (1)
#define CRAFT_CONTRACT_CLEAR   (2)
#define CRAFT_CONTRACT_HUNT    (3)
#define CRAFT_CONTRACT_MAX     (5)

typedef struct _CraftQuests CraftQuests;

void           craft_quests_init             (CraftServer       *self);
void           craft_quests_free             (CraftServer       *self);
void           craft_contract_free           (gpointer           data);
/* parties (0.72, craft-party.c) */
void           craft_party_init              (CraftServer       *self);
void           craft_party_free              (CraftServer       *self);
gboolean       craft_party_load              (CraftServer       *self,
                                              GError           **error);
void           craft_party_save              (CraftServer       *self);
void           craft_party_player_joined     (CraftServer       *self,
                                              CraftSession      *s);
void           craft_party_global_tick       (CraftServer       *self);
gchar         *craft_party_command           (CraftServer       *self,
                                              CraftSession      *s,
                                              gint               argc,
                                              gchar            **argv);
gboolean       craft_party_say               (CraftServer       *self,
                                              CraftSession      *s,
                                              const gchar       *text);
gboolean       craft_party_friends           (const CraftSession *a,
                                              const CraftSession *b);
guint          craft_party_id_of             (CraftServer       *self,
                                              const gchar       *name);
const gchar   *craft_party_leader_of         (CraftServer       *self,
                                              const gchar       *name);
GPtrArray     *craft_party_places            (CraftServer       *self);

GArray        *craft_region_chunk_coords     (CraftTickRegion   *region);

/* the tick profiler (0.72, craft-tick-profile.c) */
void           craft_tick_profile_region     (CraftServer       *self,
                                              CraftTickRegion   *region);
void           craft_tick_profile_tick       (CraftServer       *self,
                                              gint64             us);

/* the guide (0.71) */
void           craft_guide_start             (CraftServer       *self);
void           craft_guide_stop              (CraftServer       *self);
void           craft_guide_player_joined     (CraftServer       *self,
                                              CraftSession      *s,
                                              gboolean           first_time);
void           craft_guide_event             (CraftServer       *self,
                                              CraftSession      *s,
                                              CraftGuideGoal     goal,
                                              const gchar       *name,
                                              guint              count);
void           craft_guide_own_place         (CraftServer       *self,
                                              CraftSession      *s,
                                              const gchar       *name,
                                              gint               x,
                                              gint               y,
                                              gint               z);
void           craft_guide_oil_found         (CraftServer       *self,
                                              CraftSession      *s,
                                              gint               x,
                                              gint               z);
void           craft_guide_event_item        (CraftServer       *self,
                                              CraftSession      *s,
                                              CraftGuideGoal     goal,
                                              guint16            item,
                                              guint              count);
void           craft_guide_session_tick      (CraftServer       *self,
                                              CraftSession      *s);
void           craft_guide_send              (CraftServer       *self,
                                              CraftSession      *s);
gchar         *craft_guide_command           (CraftServer       *self,
                                              CraftSession      *s,
                                              gint               argc,
                                              gchar            **argv);
void           craft_guide_save_lines        (CraftSession      *s,
                                              GString           *out);
void           craft_guide_read              (CraftSession      *s,
                                              YamlMapping       *m);
void           craft_guide_session_clear     (CraftSession      *s);
gboolean       craft_quests_nearest_place    (CraftServer       *self,
                                              gdouble            x,
                                              gdouble            z,
                                              const gchar *const *kinds,
                                              gdouble           *out);
gboolean       craft_quests_trader           (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              CraftEntity       *trader);
void           craft_quests_on_kill          (CraftServer       *self,
                                              CraftSession      *s,
                                              CraftEntity       *victim);
gchar         *craft_quests_command          (CraftServer       *self,
                                              CraftSession      *from,
                                              gint               argc,
                                              gchar            **argv);
void           craft_quests_send             (CraftServer       *self,
                                              CraftSession      *s);
void           craft_quests_save_lines       (CraftSession      *s,
                                              CraftItemRegistry *items,
                                              GString           *out);
void           craft_quests_load             (CraftItemRegistry *items,
                                              CraftSession      *s,
                                              YamlMapping       *m);
void           craft_people_rep_add          (CraftServer       *self,
                                              CraftSession      *s,
                                              const gchar       *faction,
                                              gint               delta);
gboolean       craft_human_is_boss           (CraftHuman        *self);

/* ticks a train car's room remembers: a player's client shows the train a
 * little late, and what they do is meant for the car where they saw it */
#define CRAFT_CAMPER_PAST (12)

/*
 * CraftCamper (0.60, craft-mobile-grid.c):
 *
 * A camper's interior and its systems, owned by its CraftVehicle and
 * ticked with it on its region's thread.
 */
typedef struct
{
	LrgVoxelGrid *grid;        /* (owned) the interior, grid space */
	gdouble       battery;     /* Wh in the battery */
	gdouble       water;       /* mB in the fresh water tank */
	gboolean      generator;   /* the generator runs */
	gboolean      climate;     /* the heater/AC runs */
	guint         told_serial; /* the grid's serial the clients were last sent */
	gdouble       told_battery; /* the battery when last described (a percent's change re-sends) */
	gchar        *owner;       /* (owned) (nullable) who set it down: only they fit it out */
	GPtrArray    *trusted;     /* (owned) (element-type utf8) players the owner lets in as themselves (0.62) */
	gboolean      locked;      /* (0.62) its door, beds, seats and fittings are the owner's and the trusted's */
	guint         party;       /* its train's owner's party (0.76), 0: none */
	gdouble       pose[4];     /* the grid's pose last tick (x, y, z, yaw): what riders moved by */
	gboolean      posed;
	/* a railway car's room (0.74, craft-car-room.c) */
	gdouble       past[CRAFT_CAMPER_PAST][4]; /* where it was in the last ticks (x, y, z, yaw in degrees) */
	guint         past_at;     /* the newest of them */
	guint         past_n;      /* how many are known; 0: not a car */
	guint64       seen;        /* the railway tick its car was last there */
	gboolean      in_region;   /* a region has it among its entities */
	guint         train;       /* its train, and which car of it */
	guint         car;
	gdouble       grown;       /* seconds since its planters were looked at */
} CraftCamper;

/* craft-car-room.c (0.74): the rooms of livable railway cars */
void           craft_car_rooms_init          (CraftServer       *self);
void           craft_car_rooms_clear         (CraftServer       *self);
gboolean       craft_car_rooms_adopt         (CraftServer       *self,
                                              CraftVehicle      *v);
void           craft_car_rooms_foreach_aside (CraftServer       *self,
                                              GFunc              func,
                                              gpointer           data);
CraftVehicle  *craft_car_room_find           (CraftTickRegion   *region,
                                              guint64            uid);
gboolean       craft_car_room_seats          (CraftTickRegion   *region,
                                              CraftSession      *s,
                                              guint64            uid);
gboolean       craft_car_room_bed            (CraftServer       *self,
                                              CraftSession      *s,
                                              gdouble           *out);
void           craft_car_rooms_global_tick   (CraftServer       *self);
/* (0.121) where in a train somebody is, for when they come back; and getting out of the cab at the end */
void           craft_car_room_note           (CraftServer       *self,
                                              CraftSession      *s);
gboolean       craft_car_room_move_counts    (CraftTickRegion   *region,
                                              CraftSession      *s,
                                              const gdouble     *to);
void           craft_car_room_hold           (CraftTickRegion   *region,
                                              CraftSession      *s);
void           craft_car_room_wake           (CraftServer       *self,
                                              CraftSession      *s);
void           craft_car_room_put            (CraftServer       *self,
                                              CraftSession      *s,
                                              CraftVehicle      *v,
                                              const gdouble     *at);
gboolean       craft_railway_nearest_room    (CraftServer       *self,
                                              CraftSession      *s,
                                              guint64           *uid,
                                              gdouble           *at);
gboolean       craft_car_room_inside_end     (CraftVehicle      *v,
                                              const gdouble     *from,
                                              gdouble           *out);
/* craft-train-leads.c (0.76) */
void         craft_train_leads_ask        (CraftServer     *self,
                                           CraftSession    *s,
                                           const gchar     *name,
                                           gint             x,
                                           gint             z);
gboolean     craft_train_leads_place      (CraftServer     *self,
                                           CraftSession    *s,
                                           gdouble         *at);
void         craft_train_leads_append     (CraftServer     *self,
                                           CraftSession    *s,
                                           GVariantBuilder *b);
/* craft-train-horde.c (0.76) */
typedef struct _CraftTrainHorde CraftTrainHorde;

/* the car a zombie is on, and where on it: along, up, across */
typedef struct
{
	gboolean on;
	guint    train;
	guint    car;
	gdouble  at[3];
} CraftTrainCling;

CraftPursuit craft_train_horde_pursuit    (CraftServer     *self);
gchar       *craft_train_horde_command    (CraftServer     *self,
                                           gboolean         op,
                                           const gchar     *arg);
void         craft_train_horde_noise      (CraftServer     *self,
                                           const gdouble   *pos,
                                           gdouble          radius);
gboolean     craft_train_horde_shields    (CraftServer     *self,
                                           const gdouble   *from,
                                           const gdouble   *to);
void         craft_train_horde_person     (CraftEntity     *e,
                                           CraftEntityTick *ctx);
gboolean     craft_train_horde_stops      (CraftServer     *self,
                                           const gdouble   *a,
                                           const gdouble   *b,
                                           gdouble         *t);
gboolean     craft_train_horde_zombie     (CraftEntity     *e,
                                           CraftEntityTick *ctx,
                                           CraftTrainCling *c,
                                           gdouble          strength);
void         craft_train_horde_global_tick (CraftServer    *self);
void         craft_zombies_send           (CraftServer     *self,
                                           CraftTickRegion *region,
                                           gdouble          x,
                                           gdouble          y,
                                           gdouble          z,
                                           const gdouble   *goal);
/* craft-train-sites.c (0.76) */
gboolean       craft_train_sites_guards      (CraftServer       *self,
                                              gint               x,
                                              gint               y,
                                              gint               z);
gboolean       craft_train_sites_use         (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              const gchar       *name,
                                              gint               x,
                                              gint               y,
                                              gint               z);
void           craft_train_sites_exploded    (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              const gdouble     *pos,
                                              gdouble            power);
void           craft_train_base_global_tick  (CraftServer       *self);
void           craft_train_base_party_changed (CraftServer      *self,
                                              CraftSession      *s,
                                              gboolean           joined);
void           craft_car_room_grow           (CraftServer       *self,
                                              CraftVehicle      *v,
                                              gdouble            dt);
void           craft_car_room_plant          (CraftServer       *self,
                                              CraftSession      *s,
                                              CraftCamper       *c,
                                              gint               x,
                                              gint               y,
                                              gint               z);
gboolean       craft_car_room_harvest        (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              CraftCamper       *c,
                                              gint               x,
                                              gint               y,
                                              gint               z);
gboolean       craft_car_room_take           (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              guint64            uid);
void           craft_mobile_grid_systems     (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftVehicle      *v,
                                              gdouble            dt);

void           craft_camper_free             (CraftCamper       *camper);
void           craft_mobile_grid_attach      (CraftServer       *self,
                                              CraftVehicle      *v,
                                              const gchar       *owner);
void           craft_mobile_grid_describe    (CraftVehicle      *v,
                                              GVariantBuilder   *extra);
void           craft_mobile_grid_tick        (CraftVehicle      *v,
                                              CraftEntityTick   *ctx);
gboolean       craft_mobile_grid_handle      (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              CraftPacketType    type,
                                              GVariant          *body);
gboolean       craft_mobile_grid_stand       (CraftServer       *self,
                                              CraftVehicle      *v,
                                              guint              seat,
                                              gdouble           *out);
CraftVehicle  *craft_mobile_grid_aboard_at   (CraftTickRegion   *region,
                                              const gdouble     *feet,
                                              gdouble           *at);
CraftVehicle  *craft_mobile_grid_aboard      (CraftTickRegion   *region,
                                              const gdouble     *feet);
gboolean       craft_mobile_grid_comfort     (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              gboolean          *out_sheltered);
gboolean       craft_mobile_grid_respawn     (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              gdouble           *out);
void           craft_mobile_grid_save        (CraftCamper       *camper,
                                              GString           *text);
void           craft_mobile_grid_load        (CraftServer       *self,
                                              CraftCamper       *camper,
                                              const CraftVehicleSpec *spec,
                                              YamlMapping       *m);
CraftCamper   *craft_camper_copy             (CraftCamper       *camper);
gboolean       craft_mobile_grid_may_touch   (CraftVehicle      *v,
                                              CraftSession      *s);
gboolean       craft_mobile_grid_owner_may   (CraftVehicle      *v,
                                              CraftSession      *s);
gchar         *craft_mobile_grid_command     (CraftServer       *self,
                                              CraftSession      *from,
                                              gint               argc,
                                              gchar            **argv);

struct _CraftEntityTick
{
	CraftServer     *server;
	CraftTickRegion *region;
	gdouble          dt;
};

/* craft-hits.c (0.127) */
void         craft_hits_tell              (CraftEntityTick *ctx,
                                           CraftEntity     *e,
                                           gdouble          taken,
                                           guint            attacker);
void         craft_hits_run_over          (CraftServer     *self,
                                           CraftTickRegion *region,
                                           CraftSession    *s,
                                           CraftVehicle    *v,
                                           const gdouble   *from,
                                           gdouble          speed);
void         craft_hits_by_car            (CraftServer     *self,
                                           CraftTickRegion *region,
                                           const gdouble   *at,
                                           gdouble          yaw,
                                           gdouble          length,
                                           gdouble          width,
                                           gdouble          height,
                                           gboolean         room,
                                           gdouble          velocity);
gboolean     craft_mob_struck             (CraftMob        *self,
                                           guint            ticks);
void         craft_item_entity_aboard     (CraftItemEntity *self,
                                           guint64         *uid,
                                           gdouble         *at);
void         craft_item_entity_set_aboard (CraftItemEntity *self,
                                           guint64          uid,
                                           const gdouble   *at);
gchar       *craft_grid_inv_needs         (CraftServer          *self,
                                          CraftSession         *s,
                                          guint16               item);
gboolean     craft_grid_inv_dress         (CraftServer          *self,
                                           CraftSession         *s,
                                           const CraftItemStack *stack);

/*
 * CraftBlockTick:
 *
 * A block due for an update (fluids flowing), in its region's queue.
 */
typedef struct
{
	gint    x;
	gint    y;
	gint    z;
	guint64 due;      /* region tick it runs on */
	guint64 seq;      /* scheduling order, for ties */
} CraftBlockTick;

/*
 * ChunkResult:
 *
 * A worker's answer to a chunk request: a chunk nobody else holds yet.
 */
typedef struct
{
	gint64         key;
	LrgVoxelChunk *chunk;         /* (owned) */
	gboolean       from_disk;     /* loaded (modified once) rather than generated */
	gboolean       mended;      /* a hole in the Deep, filled (0.97) */
	GVariant      *block_data;    /* (owned) (nullable) its block entities and ticks */
} ChunkResult;

/*
 * ChatLine:
 *
 * Chat and commands cross regions through the global tick.
 */
typedef struct
{
	guint                   session_id; /* 0: the console */
	gchar                  *text;
	gboolean                announce;   /* a line to show everyone as is (deaths) */
	gchar                  *only;       /* (owned) (nullable) (0.97) with @announce: to this player alone, wherever they are */
	CraftPortalCommandDone  done;       /* (nullable) a portal command: gets its replies */
	gpointer                done_data;
} ChatLine;

struct _CraftServer
{
	GObject                 parent_instance;

	/* fixed after start (any thread may read) */
	CraftConfig               *config;       /* (owned) */
	gchar                  *world_dir;    /* (owned) */
	LrgVoxelBlockRegistry  *registry;     /* (owned) shared read-only by every shard */
	CraftParts             *parts;        /* (owned) blocks two cells high; read-only */
	CraftWreckBlocks    wreck;           /* (0.120) cars left in the street */
	gboolean            wrecks;          /* whether the registry has them */
	guint16             wreck_old[5];    /* what generators place for one: two bodies, tyre, trunk, glass */
	guint16             wreck_walls[5];  /* wagon walls, the containers in their place, road barriers */
	CraftWorldGenerator       *generator;    /* (owned) pure, thread safe */
	LrgVoxelRegionStore    *store;        /* (owned) internally locked */
	CraftBlockDataStore    *block_data;   /* (owned) internally locked */
	gint                    section_size; /* chunks */
	gint                    merge_radius; /* sections */
	gint                    view_h;       /* chunks */
	gint                    view_v;       /* chunks */
	guint                   chunk_sends_per_tick;
	gint64                  unload_delay_us;
	guint                   tick_rate;
	guint                   max_players;
	gsize                   compress_threshold;
	guint                   max_packets_per_second;
	gint64                  timeout_us;
	gboolean                single_threaded;
	gboolean                profile;
	guint16                 port;
	gchar                  *owner;        /* (nullable) single-player owner, always an operator */
	CraftLevelInfo         *new_level;    /* (owned) (nullable) what a world created now is made with */
	CraftItemRegistry      *items;        /* (owned) read-only */
	CraftMaterialTable     *materials;    /* (owned) read-only */
	CraftRecipeBook        *recipes;      /* (owned) read-only */
	CraftSmeltingTable     *smelting;     /* (owned) read-only */
	CraftRecipeIndex       *recipe_index; /* (owned) the recipe book's index: game and mods (0.45) */
	CraftSpills            *spills;       /* (owned) oil on the ground (0.46, craft-spills.c; its own lock) */
	CraftPollution         *pollution;    /* (owned) the air (0.47, craft-pollution.c; its own lock) */
	CraftRailway           *railway;      /* (owned) track and trains (0.48, craft-railway.c; its own lock) */
	CraftJobs              *jobs;         /* (owned) the job board and what it keeps (0.78, its own lock) */
	CraftRent              *rent;         /* (owned) places to rent (0.78, its own lock) */
	CraftEconomy           *economy;      /* (owned) accounts, the ledger, the market (0.50, craft-economy.c; its own lock) */
	CraftNuclear           *nuclear;      /* (owned) radiation sources, meltdowns (0.49, craft-nuclear.c; its own lock) */
	GPtrArray              *mars_logs;    /* (owned) (element-type utf8) (nullable elements) pages by number: read only once loaded (0.80) */
	GMutex                  mars_lock;    /* guards mars_guards */
	GHashTable             *mars_guards;  /* (owned) gint64 a base's core → guint64 the tick a guard last came (0.80) */
	CraftShips             *ships;        /* (owned) the ships to Mars (0.79, craft-ship.c; its own lock) */
	CraftSpace             *space;        /* (owned) life support units (0.52, craft-space.c; its own lock) */
	CraftGearTable         *gear;         /* (owned) (nullable) data/gear.yaml: sizes and containers (0.55) */
	CraftTerritory         *territory;    /* (owned) who holds which part of a town (0.77, craft-territory.c) */
	CraftResidents         *residents;    /* (owned) the people of living towns (0.77, craft-residents.c) */
	CraftPeople            *people;       /* (owned) (nullable) data/factions.yaml + loadouts.yaml (0.57, craft-people.c) */
	CraftHideout           *hideout;      /* (owned) zones, stations' data, travels (0.59, craft-hideout.c) */
	GHashTable             *grid_store;   /* (owned) container store id → GArray of CraftGridItem (0.55; grid_store_lock) */
	GMutex                  grid_store_lock;
	guint32                 grid_store_next;
	GArray                 *lying;        /* (owned) (nullable) things on the ground where nobody is (0.97, craft-lying.c) */
	GPtrArray              *parked_bodies;/* (owned) bodies whose area is unloaded (0.55, craft-body.c) */
	guint64                 bodies_ticks;
	CraftWorldModeTable    *mode_table;   /* (owned) every world mode known: data/modes and mods' (0.54) */
	CraftWorldMode         *world_mode;   /* (owned) the world's mode, running (0.54); its settings are immutable */
	GAsyncQueue            *mode_events;  /* (owned) died/respawned events from region threads, for the global tick's signals */
	guint64                 mode_ticks;   /* global ticks, for the once-a-second mode-tick */
	GVariant               *recipes_wire; /* (owned) (nullable) recipe_index serialized once for RECIPES */
	struct
	{
		guint16 water;
		guint16 lava;
		guint16 oil;
		guint16 obsidian;
		guint16 cobblestone;
		guint16 legacy[2][8];  /* the old water_flow_N / lava_flow_N blocks, by level */
		guint   max_cells;     /* server.fluids.max_cells_per_tick */
	}                       fluid;        /* craft-fluids.c */
	CraftRefiningTable     *refining;     /* (owned) read-only */
	GHashTable             *loot;         /* (owned) read-only: table name → loot table (craft-nature.c) */
	CraftTradeTable        *trade;        /* (owned) read-only: data/trade.yaml (craft-trade.c, 0.37) */
	struct
	{
		guint16 wheat;
		guint16 sapling;
		guint16 sugar_cane;
		guint16 farmland;
		guint16 dirt;
		guint16 grass;
		guint16 bed;
		guint16 loot_chest;
		guint16 chest;
	}                       nature;       /* block ids craft-nature.c uses */
	CraftCropTable         *crops;        /* (owned) read-only: data/crops.yaml (craft-farming.c, 0.42) */
	struct
	{
		guint16 water;
		guint16 heater;
	}                       farming;      /* block ids craft-farming.c uses */
	struct
	{
		guint16           fire;
		guint16           rain_barrel;
		guint16           lightning_rod;
		guint16           snow;
		guint16           ice;
		guint16           grass;
		GHashTable       *flammable;      /* (owned) block id set (tags.yaml: flammable) */
		/* settings (global tick writes, regions read while it waits) */
		gboolean          enabled;
		guint             season_days;
		gboolean          lightning;
		gboolean          change_blocks;
		gboolean          fire_spreads;
		gboolean          extremes;       /* blizzards, heat waves, storm damage, floods (0.65) */
		GHashTable       *fragile;        /* (owned) block ids a storm's wind tears off (0.65) */
		/* an operator's /weather */
		gboolean          forced;
		CraftWeatherKind  forced_kind;
		guint64           forced_until;   /* world time */
	}                       weather;      /* craft-weather-tick.c */
	CraftVehicleTable      *vehicle_table;  /* (owned) data/vehicles.yaml (craft-vehicles.c) */
	GHashTable             *car_rooms;      /* (owned) lasting id → CraftVehicle: livable cars' rooms (0.74) */
	CraftCamperTable       *camper_table;   /* (owned) data/campers.yaml: camper interiors (0.60) */
	struct _CraftCustomers *customers;      /* (owned) (nullable) who else rents compute: craft-customers.c (0.92) */
	struct _CraftTalks     *talks;          /* (owned) what was said to townspeople: craft-talk.c (0.92) */
	struct _CraftOutages   *outages;        /* (owned) what goes wrong: craft-outages.c (0.92) */
	struct _CraftLets      *lets;           /* (owned) compute let to others: craft-let.c (0.90) */
	struct _CraftDealers   *dealers;        /* (owned) (nullable) who takes only librecoin: craft-dealers.c (0.91) */
	struct _CraftLibrecoin *librecoin;   /* (0.91) craft-librecoin.c; %NULL: none in this world */
	struct _CraftAiBuilds  *ai_builds;      /* (owned) what it wants to build: craft-ai-build.c (0.87) */
	struct _CraftAi        *ai;             /* (owned) AI in computers: craft-ai.c (0.87) */
	struct _CraftInternet  *internet;       /* (owned) the game's own internet: craft-internet.c (0.84) */
	struct _CraftCompute   *compute;        /* (owned) racks and sites: craft-datacenter.c (0.83) */
	CraftQuests            *quests;         /* (owned) data/quests.yaml: contract templates (0.64) */
	CraftGuide            *guide;         /* (owned) (nullable) the world mode's guide (0.71) */
	CraftParties          *parties;       /* (owned) the global tick's (0.72) */
	gint64                 profile_sum[CRAFT_TICK_N_PHASES];   /* this tick; the global tick's */
	gint64                 profile_done[CRAFT_TICK_N_PHASES];  /* from here on under stats_lock */
	guint64                profile_ticks;
	guint                  profile_at;
	guint32                profile_ring[CRAFT_TICK_PROFILE_TICKS]; /* us */
	CraftVehicleGround     *vehicle_ground; /* (owned) what vehicles make of each block */
	GPtrArray              *parked;         /* (owned) vehicles of unloaded areas; global tick */
	CraftModHost           *mods;          /* (owned) (nullable) */
	struct _CraftServerMods *mod_state;    /* (owned) (nullable) craft-mods-server.c */
	GHashTable             *commands;      /* name → ModCommand (owned); global tick only */
	CraftComputerLimits     computer_limits;   /* its strings point at the two below */
	gint64                  computer_region_budget_us; /* server.computers.region_budget_ms */
	GMutex                  computer_ids_lock;
	GHashTable             *computer_ids;      /* (guarded) computer id → block key of its owner (gint64, owned) */
	gboolean                computers_enabled;
	gboolean                crispy_computers;  /* native computers allowed (told to clients) */
	gchar                  *computer_shared_dir;   /* (nullable) */
	gchar                  *computer_native_cache;

	/* computer networking (craft-computer-net.c) */
	GAsyncQueue            *modem_queue;   /* ModemMessage, any thread → global tick */
	GAsyncQueue            *http_results;  /* HttpResult, http thread → global tick */
	GAsyncQueue            *net_events;    /* NetEvent (websocket events), http thread → global tick */
	GHashTable             *sockets;       /* http thread only: (computer << 32 | id) → WsConn */
	gint                    modem_range;
	gint                    radio_mast_range;  /* blocks each antenna mast adds (0.39) */
	gint                    radio_max_range;   /* the farthest a radio reaches */
	gint                    pocket_radio_range; /* a pocket computer's own radio */
	CraftRobotTable        *robot_table;       /* (owned) data/robots.yaml (0.40) */
	CraftCombatTable       *combat;            /* (owned) data/combat.yaml (0.41) */
	CraftProcessingTable   *processing;        /* (owned) data/processing.yaml (0.41) */
	gboolean                firearms;          /* server.combat.firearms */
	gdouble                 fouling;           /* server.combat.fouling */
	CraftPistons           *pistons;           /* (owned) (nullable) craft-piston.c (0.126) */
	CraftGplstone          *gplstone;          /* (owned) what blocks are to a signal (craft-gplstone.c, 0.124) */
	CraftHearingTable      *hearing;           /* (owned) data/hearing.yaml (0.94) */
	CraftGases             *gases;             /* (owned) craft-gases.c (0.94) */
	gdouble                 tinnitus;          /* server.gameplay.tinnitus */
	guint8                 *glass;             /* (owned) by block id: breaks in a blast */
	guint                   n_glass;
	GPtrArray              *parked_robots;     /* (owned) robots whose area is unloaded (craft-robots.c) */
	CraftResearchTable     *research;          /* (owned) read-only: data/research.yaml (0.44) */
	CraftProgress          *progress;          /* (owned) research, teams, stats (craft-progression.c) */
	gboolean                orbit_map;         /* the map was widened for a satellite */
	GPtrArray              *claim_list;        /* (owned) the claims: global tick only (craft-claims-server.c, 0.43) */
	CraftClaimSet          *claims;            /* (owned) published copy: regions read it, the portal under claims_lock */
	GMutex                  claims_lock;
	guint                   claim_next_id;
	GHashTable             *claim_bonus;       /* (owned) player name → gint64 columns bought or granted */
	gboolean                claims_enabled;
	gboolean                claims_ops_bypass;
	gboolean                claims_changed;    /* the portal's map needs them again */
	GMutex                  audit_lock;
	GQueue                  audit;             /* (element-type utf8) the claims audit log's latest lines */
	GPtrArray              *parked_animals;    /* (owned) tame animals whose area is unloaded (craft-animals.c, 0.42) */
	guint                   robots_per_player; /* server.robots.max_per_player, 0: no limit */
	GHashTable             *robot_counts;      /* owner → robots, counted by the global tick (robot_counts_lock) */
	GMutex                  robot_counts_lock;
	GMutex                  http_lock;
	GThread                *http_thread;   /* (nullable) started on first request */
	GMainContext           *http_context;
	GMainLoop              *http_loop;
	guint16                 cable_id;
	guint16                 pipe_id;
	CraftPowerTable        *power;             /* (owned) (nullable) data/power.yaml */
	GHashTable             *shale_pumped;
	CraftGlobalNet         *net;               /* (owned) pipelines, transmission lines, chunk loaders */      /* (guarded by oil_lock) shale sector key → guint64 mB drawn */
	GHashTable             *power_wire_of;     /* block id → const CraftPowerWire * */
	GHashTable             *power_spec_of;     /* block id → const CraftPowerSpec * */
	CraftPowerFailures      power_failures_survival;
	CraftPowerFailures      power_failures_creative;
	guint16                 power_scrap;       /* the item a burnt-out device leaves */

	/* oil drawn per reservoir cell (craft-grid.c); any region thread, under oil_lock */
	GMutex                  oil_lock;
	GHashTable             *oil_pumped;   /* gint64 cell key → guint64 mB */
	gboolean                oil_dirty;
	gint                    next_id;      /* atomic: player and entity ids */
	gboolean                spawn_monsters;
	gboolean                spawn_animals;
	gboolean                keep_inventory;
	gboolean                pvp;

	/* owned by the global tick thread */
	CraftLevelInfo            *level;        /* (owned) guarded by level_lock for readers */
	GMutex                  level_lock;
	guint64                *biome_cells;  /* (owned) (nullable) biomes already worked out (craft-weather-tick.c, craft_server_biome_at()) */
	GPtrArray              *biome_names;  /* (element-type utf8) (nullable) what they are called; under level_lock */
	GPtrArray              *regions;      /* (element-type CraftTickRegion) owned */
	GHashTable             *section_owner;/* section key → CraftTickRegion */
	GHashTable             *section_seen; /* section key → monotonic us last wanted */
	GHashTable             *sessions;     /* id → CraftSession, owned */
	GPtrArray              *handshakes;   /* (element-type CraftConnection) awaiting HELLO */
	GHashTable             *handshake_started; /* CraftConnection → monotonic us */
	guint                   next_session_id;
	guint                   next_region_id;
	gint64                  last_autosave;
	gboolean                save_later;   /* someone left who had taken things from the ground or left some (0.97) */
	gboolean                save_soon;    /* someone left with things from the board or bank */
	guint64                 ticks;
	gboolean                daylight_cycle;  /* server.world.daylight_cycle, read once a second */
	gint                    lock_fd;

	/* cross-thread */
	GAsyncQueue            *incoming;     /* (element-type CraftConnection) new connections */
	GAsyncQueue            *loaded;       /* (element-type ChunkResult) */
	GAsyncQueue            *chat;         /* (element-type ChatLine) */
	GMutex                  pending_lock;
	GHashTable             *pending;      /* chunk key set requested from workers */
	GThreadPool            *tick_pool;
	GThreadPool            *gen_pool;
	GThreadPool            *io_pool;
	/* chunks on their way to the region files (serialised and compressed on
	 * the I/O thread, not the tick): a chunk reloaded before its save lands
	 * comes from here.  save_outstanding counts I/O jobs not finished. */
	GMutex                  save_lock;
	GCond                   save_cond;
	GHashTable             *pending_saves; /* gint64* key → SaveItem* (a reference) */
	guint                   save_outstanding;
	GMutex                  barrier_lock;  /* guards every region's busy flag and barrier_left */
	GCond                   barrier_cond;
	guint                   barrier_left;  /* regions still running a tick */
	GQueue                 *held_chunks;   /* ChunkResult for regions that were busy; global tick only */
	guint64                 lagged_ticks;  /* region ticks skipped because the region was still busy */
	CraftRegionTickHook     region_hook;   /* (nullable) set before start */
	gpointer                region_hook_data;
	guint                   partial_phases;/* global phases in a row that waited for a lagging region */
	GMutex                  stats_lock;
	CraftServerStats           stats;

	GThread                *tick_thread;
	gint                    running;      /* atomic */
	gint                    pause_wanted; /* atomic: the single-player host's pause menu is open */
	gint                    paused;       /* atomic: written by the global tick */
	guint64                 paused_ticks; /* global tick only: ticks spent paused this time */
	gchar                  *stop_reason;

	GMainContext           *net_context;
	GMainLoop              *net_loop;
	GThread                *net_thread;
	GSocketService         *service;
	CraftWeb               *web;          /* (owned) (nullable) server.web: WebSockets and routes */
	gchar                  *web_motd;     /* (owned) server.motd as read at start, for /api/status */

	/* player authentication (server.access.auth): global tick only */
	LrgAuthPolicy          *auth;            /* (owned) */
	gchar                  *auth_keys_path;  /* (owned) (nullable) the authorized_keys file */
	guint                   auth_max_attempts;
	gchar                 **auth_server_names; /* (owned) server.access.auth.server_names, normalised */
	GHashTable             *auth_waits;      /* CraftConnection (in handshakes) -> AuthWait */

	/* the web portal (server.web.portal): its state is the network thread's */
	CraftPortal            *portal;          /* (owned) (nullable) */
	CraftPortalAccounts    *portal_accounts; /* (owned) (nullable) thread safe */
	CraftMap               *map;             /* (owned) (nullable) thread safe */
	gchar                  *portal_url;      /* (owned) (nullable) server.web.portal.public_url */
	GHashTable             *map_seen;        /* global tick: chunk key -> revision handed to the map */
	gint64                  map_scan_us;     /* how often loaded chunks are checked for edits */
	gint64                  last_map_scan;   /* global tick: monotonic us */
	GString                *capture;         /* global tick: replies of the portal command running */
	GAsyncQueue            *late_replies;    /* LateReply: answers that took a thread (password hashing) */
};

/* sections and keys */
gint64       craft_server_section_key        (gint            sx,
                                           gint            sz);
void         craft_server_section_unpack     (gint64          key,
                                           gint           *sx,
                                           gint           *sz);
gint64       craft_server_section_of_chunk   (CraftServer       *self,
                                           gint            cx,
                                           gint            cz);

/* sessions (craft-session.c) */
CraftSession   *craft_session_new               (guint           id,
                                           CraftConnection   *conn,
                                           const gchar    *name);
void         craft_session_free              (CraftSession      *session);
void         craft_session_send              (CraftSession      *session,
                                           CraftPacket       *packet);
gboolean     craft_session_load              (CraftSession      *session,
                                           const gchar    *world_dir,
                                           CraftItemRegistry *items);
void         craft_session_save              (CraftSession      *session,
                                           const gchar    *world_dir,
                                           CraftItemRegistry *items);

/* region ticks (craft-tick-region.c) */
CraftTickRegion *craft_tick_region_new          (guint                  id,
                                           LrgVoxelBlockRegistry *registry);
void         craft_tick_region_free          (CraftTickRegion   *region);
void         craft_tick_region_tick          (CraftServer       *self,
                                           CraftTickRegion   *region);
void         craft_server_request_chunk      (CraftServer       *self,
                                           gint64          key);
guint        craft_server_next_id            (CraftServer       *self);

/* region helpers shared with craft-player.c (craft-tick-region.c) */
void         craft_region_broadcast_block    (CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              guint16            id);
void         craft_region_broadcast_block_state (CraftTickRegion *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              guint16            id,
                                              guint16            state);
void         craft_region_apply_edits        (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              GArray            *edits,
                                              gdouble            drop_chance);
void         craft_region_sound              (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              const gchar       *name,
                                              gdouble            x,
                                              gdouble            y,
                                              gdouble            z);
void         craft_region_spawn              (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftEntity       *entity);
void         craft_region_spawn_item         (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              const gdouble     *pos,
                                              const CraftItemStack *stack,
                                              const gdouble     *velocity);
void         craft_region_explode            (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              const gdouble     *pos,
                                              gdouble            power,
                                              guint              party,
                                              guint              owner);
CraftEntity *craft_region_find_entity        (CraftTickRegion   *region,
                                              guint              id);

/* block entities and block ticks (craft-block-data.c) */
gint64       craft_block_key                 (gint               x,
                                              gint               y,
                                              gint               z);
void         craft_block_key_to_pos          (gint64             key,
                                              gint              *x,
                                              gint              *y,
                                              gint              *z);

/* global networks (craft-network.c) */
CraftGlobalNet *craft_net_new                (void);
void         craft_net_free                  (CraftGlobalNet    *n);
gboolean     craft_net_add_span              (CraftServer       *self,
                                              const gint        *a,
                                              const gint        *b,
                                              const gchar      **why);
GVariant    *craft_net_spans                 (CraftServer       *self,
                                              gboolean           dirty_only);
void         craft_net_span_counts           (CraftServer       *self,
                                              guint             *out_poles,
                                              guint             *out_spans);
gboolean     craft_net_has_room              (CraftServer       *self,
                                              const gchar       *block);
void         craft_net_set_placer            (const gchar       *name);
void         craft_net_block_changed         (CraftServer       *self,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              guint16            old_id,
                                              guint16            new_id);
guint        craft_net_owner_loaders         (CraftServer       *self,
                                              const gchar       *owner);
void         craft_net_tick                  (CraftServer       *self);
void         craft_net_loaders_wanted        (CraftServer       *self,
                                              GHashTable        *wanted,
                                              gint64             now);
void         craft_net_save                  (CraftServer       *self);
gboolean     craft_net_load                  (CraftServer       *self,
                                              GError           **error);
void         craft_net_endpoint_append_state (CraftNetEndpoint  *self,
                                              GString           *text);
void         craft_net_endpoint_load_state   (CraftNetEndpoint  *self,
                                              YamlMapping       *m);

/* electricity (craft-power-grid.c) */
CraftPowerGrid *craft_power_grid_new         (void);
void         craft_power_grid_free           (CraftPowerGrid    *g);
void         craft_power_grid_mark_dirty     (CraftPowerGrid    *g);
void         craft_power_region_tick         (CraftServer       *self,
                                              CraftTickRegion   *region);
gchar       *craft_power_describe_at         (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z);
void         craft_power_grid_summarize      (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              GPtrArray         *out,
                                              guint              max);
void         craft_power_init                (CraftServer       *self);
void         craft_power_clear               (CraftServer       *self);
gboolean     craft_power_is_power_block      (CraftServer       *self,
                                              guint16            id);
void         craft_region_blocks_init        (CraftTickRegion   *region);
void         craft_region_blocks_free        (CraftTickRegion   *region);
CraftBlockEntity *craft_region_block_entity_at (CraftTickRegion *region,
                                              gint               x,
                                              gint               y,
                                              gint               z);
void         craft_server_claim_computer_id  (CraftServer       *self,
                                              CraftComputer     *computer,
                                              gint64             key);
void         craft_server_release_computer_id (CraftServer      *self,
                                              CraftComputer     *computer,
                                              gint64             key);
gdouble      craft_combat_armour_of_player   (CraftServer       *self,
                                              CraftSession      *s,
                                              CraftDamageType    type);
void         craft_combat_hurt_player        (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              const CraftDamage *dmg,
                                              const gdouble     *from);
void         craft_combat_hurt_entity        (CraftEntityTick   *ctx,
                                              CraftEntity       *e,
                                              const CraftDamage *dmg);
void         craft_combat_noise              (CraftEntityTick   *ctx,
                                              const gdouble     *pos,
                                              gdouble            radius);
void         craft_combat_fire               (CraftEntityTick   *ctx,
                                              guint              owner,
                                              gboolean           owner_player,
                                              const gdouble     *pos,
                                              const gdouble     *dir,
                                              const CraftAmmoSpec *ammo,
                                              gdouble            spread,
                                              gdouble            scale);
void         craft_combat_melee              (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              CraftEntity       *target,
                                              CraftSession      *victim);
gdouble      craft_combat_reach              (CraftServer       *self,
                                              CraftSession      *s);
void         craft_combat_shoot              (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              gdouble            yaw,
                                              gdouble            pitch,
                                              gdouble            draw);
void         craft_combat_reload             (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
gboolean     craft_combat_clean              (CraftServer       *self,
                                              CraftSession      *s);
gboolean     craft_gases_init                (CraftServer       *self,
                                              GError           **error);
void         craft_gases_free                (CraftServer       *self);
void         craft_gases_smoke               (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              gdouble            units);
void         craft_gases_dug                 (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              guint16            old,
                                              CraftSession      *who);
void         craft_gases_let                 (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              gdouble            amount,
                                              gboolean           gas);
guint        craft_gases_get_n_rooms         (CraftServer       *self);
void         craft_gases_spark               (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              const gdouble     *pos);
gboolean     craft_gases_smothers            (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z);
void         craft_gases_session_tick        (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
gboolean     craft_diving_breathes           (CraftServer       *self,
                                              CraftSession      *s);
gboolean     craft_diving_tick               (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              gboolean           under);
gboolean     craft_ears_init                 (CraftServer       *self,
                                              GError           **error);
void         craft_ears_clear                (CraftServer       *self);
gdouble      craft_ears_worn                 (CraftServer       *self,
                                              CraftSession      *s);
void         craft_ears_shot                 (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              guint16            item,
                                              const gdouble     *eye,
                                              const gdouble     *dir,
                                              gboolean           brake,
                                              gboolean           suppressed);
void         craft_ears_bang                 (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              guint16            item,
                                              const gdouble     *eye,
                                              const gdouble     *dir);
gdouble      craft_ears_shelter              (CraftTickRegion   *region,
                                              const gdouble     *from,
                                              const gdouble     *to,
                                              gdouble           *out_distance);
void         craft_ears_blast                (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              const gdouble     *pos,
                                              gdouble            power);
void         craft_ears_windows              (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              const gdouble     *pos,
                                              gdouble            power,
                                              GArray            *edits);
void         craft_ears_session_tick         (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
void         craft_combat_session_tick       (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
gboolean     craft_robots_init               (CraftServer       *self,
                                              GError           **error);
void         craft_robots_clear              (CraftServer       *self);
gboolean     craft_robots_load               (CraftServer       *self,
                                              GError           **error);
void         craft_robots_save               (CraftServer       *self);
void         craft_robots_park               (CraftServer       *self,
                                              CraftRobot        *robot);
void         craft_robots_unpark             (CraftServer       *self);
void         craft_robots_count              (CraftServer       *self);
gboolean     craft_robots_summon             (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              const gchar       *kind,
                                              const gint        *block,
                                              gint               facing,
                                              const gchar       *owner);
gboolean     craft_robots_use_item           (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
gboolean     craft_robots_interact           (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              guint              id,
                                              gboolean           sneak);
CraftBlockEntity *craft_robots_container     (CraftTickRegion   *region,
                                              guint              id);
CraftRobot  *craft_robots_find               (CraftServer       *self,
                                              guint64            uid);
GVariant    *craft_robots_command            (CraftRobot        *r,
                                              CraftComputer     *from,
                                              const gchar       *method,
                                              GVariant          *args,
                                              GError           **error);
void         craft_pocket_use                (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
void         craft_pocket_session_tick       (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
void         craft_pocket_session_left       (CraftServer       *self,
                                              CraftSession      *s);
void         craft_region_adopt_computer_id  (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftComputer     *computer,
                                              guint32            id);
CraftBlockEntity *craft_region_ensure_block_entity (CraftServer *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z);
void         craft_region_block_changed      (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              guint16            old_id,
                                              guint16            new_id);
void         craft_region_schedule_tick      (CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              guint              delay);
GVariant    *craft_region_chunk_data         (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               cx,
                                              gint               cy,
                                              gint               cz,
                                              gboolean           take);
void         craft_region_add_chunk_data     (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              GVariant          *data);
/* craft-progression.c (0.44) */
CraftServer *craft_server_get_default        (void);
/* craft-server.c (0.45): the recipe book's index; read-only once the server
 * has started, so any thread (the portal's) may read it */
CraftRecipeIndex *craft_server_get_recipe_index (CraftServer     *self);
gboolean     craft_endgame_is_ember          (CraftEntity       *entity);
gboolean     craft_endgame_colossus_near     (CraftTickRegion   *region,
                                              const gdouble     *pos);
gboolean     craft_endgame_use_altar         (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              gint               x,
                                              gint               y,
                                              gint               z);
void         craft_launch_pad_middle         (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint              *x,
                                              gint               y,
                                              gint              *z);
CraftProgressionMode craft_progression_get_mode (CraftServer       *self);
gboolean     craft_progression_has           (CraftServer       *self,
                                              const gchar       *player,
                                              guint              node);
gboolean     craft_progression_allows        (CraftServer       *self,
                                              const gchar       *player,
                                              gboolean           creative,
                                              guint16            item);
guint8      *craft_progression_done          (CraftServer       *self,
                                              const gchar       *player);
gboolean     craft_progression_complete      (CraftServer       *self,
                                              const gchar       *player,
                                              guint              node);
void         craft_progression_stat          (CraftServer       *self,
                                              const gchar       *player,
                                              const gchar       *which,
                                              guint              delta);
void         craft_progression_orbit         (CraftServer       *self,
                                              const gchar       *player);
guint        craft_progression_satellites    (CraftServer       *self);
void         craft_progression_relay         (CraftServer       *self,
                                              const gchar       *player);
guint        craft_progression_relays        (CraftServer       *self);
gchar       *craft_progression_record        (CraftServer       *self,
                                              guint64           *time);
GPtrArray   *craft_progression_leaderboard   (CraftServer       *self);
void         craft_progression_sync          (CraftServer       *self);
void         craft_progression_command       (CraftServer       *self,
                                              CraftSession      *from,
                                              gboolean           op,
                                              gboolean           team,
                                              gint               argc,
                                              gchar            **argv);
void         craft_progression_save          (CraftServer       *self);
/* (0.91) what an account holds is of one of these */
typedef enum
{
	CRAFT_CURRENCY_COIN,
	CRAFT_CURRENCY_LIBRECOIN
} CraftCurrency;

/* craft-jobs.c (0.78): the job board, storage, coins held */
void         craft_jobs_init                 (CraftServer          *self);
void         craft_jobs_free                 (CraftServer          *self);
void         craft_jobs_load                 (CraftServer          *self,
                                              YamlMapping          *top);
void         craft_jobs_save                 (CraftServer          *self,
                                              GString              *out);
void         craft_jobs_tick                 (CraftServer          *self);
void         craft_jobs_command              (CraftServer          *self,
                                              CraftSession         *from,
                                              gboolean              op,
                                              gint                  argc,
                                              gchar               **argv);
void         craft_jobs_send                 (CraftServer          *self,
                                              CraftSession         *s,
                                              gboolean              open);
gchar       *craft_jobs_html                 (CraftServer          *self);
gint64       craft_jobs_clock                (CraftServer          *self);
void         craft_jobs_skip                 (CraftServer          *self,
                                              guint                 seconds);
void         craft_storage_add               (CraftServer          *self,
                                              const gchar          *who,
                                              const CraftItemStack *stack);
guint        craft_storage_count             (CraftServer          *self,
                                              const gchar          *who);
void         craft_held_pay_in               (CraftServer          *self,
                                              CraftCurrency         currency,
                                              const gchar          *to,
                                              gint64                amount,
                                              const gchar          *why);
void         craft_held_pay                  (CraftServer          *self,
                                              const gchar          *to,
                                              gint64                amount,
                                              const gchar          *why);

/* craft-rent.c (0.78): places to rent */
typedef enum
{
	CRAFT_RENT_NONE,    /* no lease says anything */
	CRAFT_RENT_NO,
	CRAFT_RENT_YES
} CraftRentRights;

void         craft_rent_init                 (CraftServer       *self);
void         craft_rent_free                 (CraftServer       *self);
void         craft_rent_load                 (CraftServer       *self,
                                              YamlMapping       *top);
void         craft_rent_save                 (CraftServer       *self,
                                              GString           *out);
void         craft_rent_second               (CraftServer       *self);
void         craft_rent_region_tick          (CraftServer       *self,
                                              CraftTickRegion   *region);
const gchar *craft_rent_tenant_at            (CraftServer       *self,
                                              gint               x,
                                              gint               z);
CraftRentRights craft_rent_rights            (CraftServer       *self,
                                              const gchar       *player,
                                              gint               x,
                                              gint               z);
gboolean     craft_rent_claim_let            (CraftServer       *self,
                                              guint              claim);
gboolean     craft_rent_same                 (CraftServer       *self,
                                              gint               ax,
                                              gint               az,
                                              gint               bx,
                                              gint               bz);
gboolean     craft_rent_area_let             (CraftServer       *self,
                                              gint               x0,
                                              gint               z0,
                                              gint               x1,
                                              gint               z1,
                                              gboolean           any);
void         craft_rent_note_box             (CraftServer       *self,
                                              gint               x,
                                              gint               y,
                                              gint               z);
void         craft_rent_note_vehicle         (CraftServer       *self,
                                              const gchar       *who,
                                              guint64            uid,
                                              gdouble            x,
                                              gdouble            z);
gboolean     craft_vehicles_empty_for        (CraftServer       *self,
                                              guint64            uid,
                                              const gchar       *who,
                                              gint               x0,
                                              gint               z0,
                                              gint               x1,
                                              gint               z1);
void         craft_rent_command              (CraftServer       *self,
                                              CraftSession      *from,
                                              gboolean           op,
                                              gint               argc,
                                              gchar            **argv);
GVariant    *craft_rent_describe             (CraftServer       *self,
                                              CraftSession      *s);
gchar       *craft_rent_html                 (CraftServer       *self);

/* craft-economy.c (0.50): accounts, the ledger, vending machines */
gboolean     craft_economy_near_block        (CraftServer       *self,
                                              CraftSession      *s,
                                              const gchar       *name,
                                              gint               reach);
CraftInventory *craft_economy_vending_stock  (CraftBlockEntity  *entity);
void         craft_economy_init              (CraftServer       *self);
void         craft_economy_free              (CraftServer       *self);
gboolean     craft_economy_load              (CraftServer       *self,
                                              GError           **error);
void         craft_economy_save              (CraftServer       *self);
gint64       craft_economy_balance           (CraftServer       *self,
                                              const gchar       *name);
gint64       craft_economy_balance_in        (CraftServer       *self,
                                              CraftCurrency      currency,
                                              const gchar       *name);
gboolean     craft_economy_transfer_in       (CraftServer       *self,
                                              CraftCurrency      currency,
                                              const gchar       *from,
                                              const gchar       *to,
                                              gint64             amount,
                                              const gchar       *why,
                                              gchar            **error);
gboolean     craft_economy_transfer          (CraftServer       *self,
                                              const gchar       *from,
                                              const gchar       *to,
                                              gint64             amount,
                                              const gchar       *why,
                                              gchar            **error);
/* craft-help.c (0.97) */
gchar       **craft_help_lines                (const gchar       *what,
                                              gboolean           op);
/* craft-choices.c (0.97) */
typedef struct _CraftChoices CraftChoices;
CraftChoices *craft_choices_new              (void);
void         craft_choices_add               (CraftChoices      *c,
                                              gboolean           may,
                                              const gchar       *command,
                                              const gchar       *format,
                                              ...) G_GNUC_PRINTF(4, 5);
void         craft_choices_send              (CraftChoices      *c,
                                              CraftSession      *s,
                                              const gchar       *title,
                                              const gchar       *words);
gboolean     craft_economy_vending_own       (CraftServer       *self,
                                              CraftSession      *s,
                                              CraftBlockEntity  *entity);
void         craft_economy_bank_menu         (CraftServer       *self,
                                              CraftSession      *s);
gboolean craft_economy_charge(
	CraftServer  *self,
	CraftSession *s,
	guint16       coin,
	guint         amount,
	const gchar  *why
);
gboolean     craft_economy_vending_action    (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              CraftBlockEntity  *entity,
                                              const gchar       *id);
void         craft_economy_block_changed     (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z);
void         craft_economy_command           (CraftServer       *self,
                                              CraftSession      *from,
                                              gboolean           op,
                                              const gchar       *cmd,
                                              gint               argc,
                                              gchar            **argv);
gchar       *craft_economy_market_html       (CraftServer       *self,
                                              const gchar       *query);
gchar       *craft_economy_account_html      (CraftServer       *self,
                                              const gchar       *name);

/* craft-world-mode.c (0.54): what a mode's hooks see; valid during one call */
struct _CraftModeContext
{
	CraftServer     *server;
	CraftTickRegion *region;    /* (nullable) the thread's region (NULL: the global tick) */
	CraftSession    *session;   /* (nullable) the player, for player hooks */
	const gchar     *cause;     /* (nullable) player_died: what killed them */
};
/* craft-mods-server.c (0.81) */
typedef struct _CraftServerMods CraftServerMods;
gboolean     craft_server_mods_discover      (CraftServer       *self,
                                              GError           **error);
gboolean     craft_server_mods_start         (CraftServer       *self,
                                              GError           **error);
gboolean     craft_server_mods_make_world    (CraftServer       *self,
                                              GError           **error);
GPtrArray   *craft_server_mod_data_dirs      (CraftServer       *self,
                                              const gchar       *file);
GVariant    *craft_server_mods_describe_stock(CraftServer       *self);
void         craft_server_mods_tick          (CraftServer       *self);
void         craft_server_mods_command       (CraftServer       *self,
                                              CraftSession      *from,
                                              gboolean           op,
                                              gint               argc,
                                              gchar            **argv);
void         craft_server_mods_free          (CraftServer       *self);
void         craft_server_mods_forget_drop   (CraftServer       *self);
gboolean     craft_train_room_broken         (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              guint64            room);
gchar       *craft_railway_dup_car_of        (CraftServer       *self,
                                              GHashTable        *names);
gboolean     craft_mob_kind_is_taken         (const gchar       *kind,
                                              CraftMobFactory    factory);
void         craft_server_drop_mod_commands  (CraftServer       *self,
                                              const gchar       *id);
GHashTable  *craft_nature_loot_new           (void);
gboolean     craft_nature_loot_add           (CraftServer       *self,
                                              GHashTable        *loot,
                                              const gchar       *path,
                                              GError           **error);
GPtrArray   *craft_quests_templates_new      (void);
gboolean     craft_quests_templates_add      (CraftServer       *self,
                                              GPtrArray         *list,
                                              const gchar       *path,
                                              gboolean           strict,
                                              GError           **error);
void         craft_quests_set_templates      (CraftServer       *self,
                                              GPtrArray         *list);
GArray      *craft_jobs_goods_new            (void);
gboolean     craft_jobs_goods_add            (CraftServer       *self,
                                              GArray            *list,
                                              const gchar       *path,
                                              gboolean           strict,
                                              GError           **error);
void         craft_jobs_set_goods            (CraftServer       *self,
                                              GArray            *list);
void         craft_people_check_files        (CraftServer       *self,
                                              const gchar       *dir,
                                              GPtrArray         *problems);
gboolean     craft_server_mode_start         (CraftServer       *self,
                                              gboolean           fresh,
                                              GError           **error);
void         craft_server_mode_free          (CraftServer       *self);
void         craft_server_mode_player_joined (CraftServer       *self,
                                              CraftSession      *s,
                                              gboolean           first_time);
CraftDeathRule craft_server_mode_player_died (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
void         craft_server_mode_player_respawned (CraftServer    *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
gboolean     craft_server_mode_spawn_tick    (CraftServer       *self,
                                              CraftTickRegion   *region);
gboolean     craft_server_mode_can_build     (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              guint16            block,
                                              gboolean           placing);
void         craft_server_mode_block_broken  (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              guint16            block);
void         craft_server_mode_global_tick   (CraftServer       *self);
void         craft_server_mode_command       (CraftServer       *self,
                                              CraftSession      *from,
                                              gboolean           op,
                                              gint               argc,
                                              gchar            **argv);
const CraftWorldModeSettings *craft_server_mode_settings (CraftServer *self);
/* craft-server.c: emits a mode event's signal (the global tick only) */
void         craft_server_emit_mode_event    (CraftServer       *self,
                                              gint               kind,
                                              const gchar       *player,
                                              const gchar       *cause);
/* craft-player.c: puts a stack into a player's inventory; returns what did not fit (dropped at their feet with a region) */
guint        craft_session_give_item         (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              const CraftItemStack *stack);
/* craft-grid-inv.c (0.55): the grid inventory */
void         craft_grid_store_init           (CraftServer       *self);
void         craft_grid_store_free           (CraftServer       *self);
guint        craft_grid_store_count          (CraftServer       *self,
                                              guint32            id);
void         craft_grid_store_save           (CraftServer       *self);
gboolean     craft_grid_store_load           (CraftServer       *self,
                                              GError           **error);
gboolean     craft_grid_inv_wanted           (CraftServer       *self);
void         craft_grid_inv_enable           (CraftServer       *self,
                                              CraftSession      *s);
void         craft_grid_inv_give_secure      (CraftServer       *self,
                                              CraftSession      *s);
gboolean       craft_grid_inv_has_room       (CraftServer          *self,
                                              CraftSession         *s,
                                              const CraftItemStack *stack);
gboolean     craft_grid_inv_place_hand       (CraftServer          *self,
                                              CraftSession         *s,
                                              const CraftItemStack *stack);
gboolean     craft_grid_inv_reconcile        (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
void         craft_grid_inv_send             (CraftServer       *self,
                                              CraftSession      *s);
void         craft_grid_inv_take             (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              guint              slot,
                                              guint              button);
void         craft_grid_inv_put              (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              guint              where,
                                              guint              grid,
                                              gint               x,
                                              gint               y,
                                              gboolean           rotated);
void         craft_grid_inv_quick            (CraftServer       *self,
                                              CraftSession      *s,
                                              guint              slot,
                                              guint              quick);
gboolean     craft_player_hunger_counts      (guint              still_ticks,
                                              guint              tps);
void         craft_player_insert_into        (CraftServer       *self,
                                              CraftBlockEntity  *be,
                                              CraftItemStack    *st);
gboolean       craft_grid_inv_put_on_stack   (CraftServer       *self,
                                               CraftSession      *s,
                                               const CraftItemStack *stack);
gboolean       craft_grid_inv_put_on         (CraftServer       *self,
                                              CraftSession      *s,
                                              guint16            item);
gchar       *craft_grid_inv_wear             (CraftServer       *self,
                                              CraftSession      *s,
                                              const gchar       *name);
void         craft_grid_inv_open_case        (CraftServer       *self,
                                              CraftSession      *s,
                                              gint               slot);
void         craft_grid_inv_tidy             (CraftServer       *self,
                                              CraftSession      *s);
void         craft_player_throw              (CraftServer          *self,
                                              CraftTickRegion      *region,
                                              CraftSession         *s,
                                              const gdouble        *pos,
                                              const CraftItemStack *stack,
                                              const gdouble        *vel);
gboolean     craft_grid_inv_swap_melee       (CraftServer       *self,
                                              CraftSession      *s,
                                              CraftInventory    *inv,
                                              guint              slot);
gboolean     craft_grid_inv_lay_out          (CraftServer       *self,
                                              CraftSession      *s,
                                              CraftInventory    *inv);
gboolean     craft_grid_inv_spare_rig        (CraftServer       *self,
                                              CraftSession      *s,
                                              CraftInventory    *inv);
void         craft_grid_inv_die              (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              GArray            *keep);
void         craft_grid_inv_save_lines       (CraftItemRegistry *items,
                                              CraftSession      *s,
                                              GString           *out);
void         craft_grid_inv_load             (CraftItemRegistry *items,
                                              CraftSession      *s,
                                              YamlMapping       *m);
/* craft-body.c (0.55): bodies */
#define CRAFT_TYPE_BODY (craft_body_get_type())
G_DECLARE_FINAL_TYPE(CraftBody, craft_body, CRAFT, BODY, CraftEntity)
void         craft_bodies_init               (CraftServer       *self);
void         craft_bodies_free               (CraftServer       *self);
/* the hideout (0.59): a station block entity */
#define CRAFT_TYPE_HIDEOUT_STATION (craft_hideout_station_get_type())
G_DECLARE_FINAL_TYPE(CraftHideoutStation, craft_hideout_station, CRAFT, HIDEOUT_STATION, CraftBlockEntity)

void         craft_hideout_init              (CraftServer       *self);
void         craft_hideout_free              (CraftServer       *self);
gchar       *craft_hideout_owner_at          (CraftServer       *self,
                                              gint               x,
                                              gint               z);
gboolean     craft_hideout_safe              (CraftServer       *self,
                                              const gdouble     *pos);
void         craft_hideout_keep_out          (CraftServer       *self,
                                              const gdouble     *pos,
                                              gdouble           *vel,
                                              gdouble            dt);
gboolean     craft_hideout_may_build         (CraftServer       *self,
                                              CraftSession      *s,
                                              gint               x,
                                              gint               z);
gboolean     craft_hideout_may_use           (CraftServer       *self,
                                              CraftSession      *s,
                                              gint               x,
                                              gint               z);
gboolean     craft_hideout_home              (CraftServer       *self,
                                              CraftSession      *s,
                                              gdouble           *at);
gboolean     craft_hideout_may_place         (CraftServer       *self,
                                              CraftSession      *s,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              guint16            id);
gboolean     craft_hideout_link_allows       (CraftServer       *self,
                                              gint               ax,
                                              gint               az,
                                              gint               bx,
                                              gint               bz);
void         craft_region_sound_near         (CraftTickRegion   *region,
                                              const gchar       *name,
                                              gdouble            x,
                                              gdouble            y,
                                              gdouble            z);
void         craft_hideout_block_changed     (CraftServer       *self,
                                              CraftSession      *s,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              guint16            old,
                                              guint16            id);
CraftBlockEntity *craft_hideout_station_new  (const gchar       *block,
                                              CraftItemRegistry *items);
gboolean     craft_hideout_action            (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              CraftBlockEntity  *be,
                                              const gchar       *id);
gchar       *craft_hideout_travel_lines      (CraftServer       *self,
                                              CraftSession      *s,
                                              gint               x,
                                              gint               z);
gchar       *craft_hideout_command           (CraftServer       *self,
                                              CraftSession      *from,
                                              gint               argc,
                                              gchar            **argv);
void         craft_hideout_global_tick       (CraftServer       *self);
void         craft_hideout_save              (CraftServer       *self,
                                              const gchar       *dir);
void         craft_hideout_load              (CraftServer       *self,
                                              const gchar       *dir);
void         craft_server_teleport           (CraftSession      *s,
                                              gdouble            x,
                                              gdouble            y,
                                              gdouble            z);
CraftEntity *craft_zombies_new               (const gchar       *kind);
void         craft_zombies_region_tick       (CraftServer       *self,
                                              CraftTickRegion   *region);
guint        craft_zombies_horde             (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              guint              size);
void         craft_zombies_bitten            (CraftServer       *self,
                                              CraftSession      *s);
void         craft_zombies_session_tick      (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
gboolean     craft_zombies_cure              (CraftSession      *s);
gdouble      craft_people_reaction           (gdouble            accuracy);
gdouble      craft_people_spread             (gdouble            accuracy,
                                              gdouble            seconds,
                                              gdouble            speed);
void         craft_people_init               (CraftServer       *self);
void         craft_people_free               (CraftServer       *self);
gint         craft_people_reputation         (CraftServer       *self,
                                              CraftSession      *s,
                                              const gchar       *faction);
void         craft_people_save_lines         (CraftSession      *s,
                                              GString           *out);
void         craft_people_load               (CraftSession      *s,
                                              YamlMapping       *m);
gchar       *craft_people_command            (CraftServer       *self,
                                              CraftSession      *from,
                                              gboolean           op,
                                              gint               argc,
                                              gchar            **argv);
void         craft_people_region_tick        (CraftServer       *self,
                                              CraftTickRegion   *region);
/* living towns (0.77, craft-residents.c) */
void         craft_residents_init            (CraftServer       *self);
void         craft_residents_free            (CraftServer       *self);
gboolean     craft_residents_peopled         (CraftServer       *self,
                                              const gchar       *cls);
gboolean     craft_residents_anywhere        (CraftServer       *self);
gboolean     craft_residents_poster          (CraftServer       *self,
                                              gdouble            x,
                                              gdouble            z,
                                              gint               reach,
                                              gint              *middle,
                                              gchar            **who);
gboolean     craft_residents_vacant          (CraftServer       *self,
                                              gint               x,
                                              gint               z,
                                              gint              *box,
                                              gint              *floors,
                                              gchar            **name);
void         craft_residents_region_tick     (CraftServer       *self,
                                              CraftTickRegion   *region);
gboolean     craft_town_life_same_town       (CraftTownLife     *a,
                                              CraftTownLife     *b);
void         craft_town_life_alarm           (CraftTownLife     *life,
                                              CraftServer       *self,
                                              CraftTickRegion   *region,
                                              const gdouble     *at);
gboolean     craft_town_life_alarm_near      (CraftTownLife     *life,
                                              const gdouble     *at);
gboolean     craft_town_life_other_house     (CraftTownLife     *life,
                                              const gdouble     *from,
                                              const gdouble     *at);
gboolean     craft_town_life_alarmed         (CraftTownLife     *life,
                                              CraftTickRegion   *region);
gboolean     craft_town_life_tick            (CraftTownLife     *life,
                                              CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gdouble           *pos,
                                              gdouble           *goal);
void         craft_town_life_free            (CraftTownLife     *life);
void         craft_town_life_died            (CraftTownLife     *life,
                                              CraftServer       *self,
                                              const gchar       *killer);
gint         craft_town_life_standing        (CraftTownLife     *life,
                                              CraftServer       *self,
                                              const gchar       *player);
void         craft_town_life_deed            (CraftTownLife     *life,
                                              CraftServer       *self,
                                              const gchar       *player,
                                              CraftTownDeed      deed);
void         craft_residents_helped          (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              const gdouble     *pos);
void         craft_residents_took            (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              gint               x,
                                              gint               y,
                                              gint               z);
gboolean     craft_residents_interact        (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              CraftEntity       *entity,
                                              gboolean           sneak);
CraftBlockEntity *craft_residents_container  (CraftTickRegion   *region,
                                              CraftSession      *s);
void         craft_residents_traded          (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
gchar       *craft_residents_describe        (CraftServer       *self,
                                              CraftSession      *s);
void         craft_territory_init            (CraftServer       *self);
void         craft_territory_free            (CraftServer       *self);
void         craft_territory_save            (CraftServer       *self);
void         craft_territory_region_tick     (CraftServer       *self,
                                              CraftTickRegion   *region);
void         craft_territory_lost            (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint64             key,
                                              const gchar       *faction,
                                              gboolean           killed,
                                              CraftSession      *killer);
gboolean     craft_territory_by_the_door     (CraftServer       *self,
                                              gdouble            x,
                                              gdouble            z);
gboolean     craft_territory_is_occupied     (CraftServer       *self,
                                              gint               x,
                                              gint               z);
gchar       *craft_territory_describe        (CraftServer       *self,
                                              gint               x,
                                              gint               z);
gchar       *craft_territory_command         (CraftServer       *self,
                                              CraftSession      *from,
                                              const gchar       *faction);
gboolean     craft_hideout_in_area           (CraftServer       *self,
                                              gint               x,
                                              gint               z,
                                              gint               half);
const gchar *craft_people_faction_label      (CraftServer       *self,
                                              const gchar       *faction);
gint64       craft_human_get_district        (CraftHuman        *self);
gboolean     craft_human_belongs             (CraftHuman        *self);
void         craft_human_set_district        (CraftHuman        *self,
                                              gint64             district,
                                              const gdouble     *post);
void         craft_residents_save            (CraftServer       *self);
void         craft_residents_load            (CraftServer       *self);
gboolean     craft_human_sees                (CraftHuman        *self,
                                              CraftServer       *server,
                                              CraftTickRegion   *region,
                                              const gdouble     *feet);
CraftBlockEntity *craft_trade_stall_new_named (CraftServer      *self,
                                              const gchar       *table);
void         craft_trade_stall_set_markup    (CraftTradeStall   *self,
                                              gdouble            markup);
gboolean     craft_trade_take_coins          (CraftServer       *self,
                                              CraftSession      *s,
                                              guint              count);
const gchar *craft_human_job (CraftEntity *entity);
const CraftTownResident *craft_town_life_get_resident (CraftTownLife *life);
CraftTownDoing craft_town_life_get_doing     (CraftTownLife     *life,
                                              gboolean          *settled);
void         craft_human_set_life            (CraftHuman        *self,
                                              CraftTownLife     *life);
CraftTownLife *craft_human_get_life          (CraftHuman        *self);
void         craft_people_save               (CraftServer       *self,
                                              const gchar       *dir);
void         craft_people_load_settlements   (CraftServer       *self,
                                              const gchar       *dir);
void         craft_bodies_create_at          (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              const gchar       *owner,
                                              const gchar       *model,
                                              const gdouble     *pos,
                                              gdouble            yaw,
                                              GArray            *items);
CraftEntity *craft_bodies_nearest            (CraftTickRegion   *region,
                                              const gdouble     *pos,
                                              gdouble            radius);
void         craft_bodies_create             (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              GArray            *items);
gdouble      craft_bodies_ground_under       (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              const gdouble     *pos);
gboolean     craft_bodies_interact           (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              guint              id);
CraftBlockEntity *craft_bodies_container     (CraftTickRegion   *region,
                                              guint              id);
const gchar *craft_body_get_owner            (CraftBody         *self);
CraftBlockEntity *craft_body_get_cargo       (CraftBody         *self);
gboolean     craft_body_may_pick             (CraftBody         *self,
                                              guint64            now);
void         craft_body_picked               (CraftBody         *self,
                                              guint64            now);
void         craft_bodies_park               (CraftServer       *self,
                                              CraftBody         *body);
void         craft_bodies_unpark             (CraftServer       *self);
void         craft_bodies_global_tick        (CraftServer       *self);
void         craft_bodies_save               (CraftServer       *self);
gboolean     craft_bodies_load               (CraftServer       *self,
                                              GError           **error);
/* craft-lying.c (0.97): what lies on the ground where nobody is */
#define CRAFT_LYING_DAYS (7)    /* game days it is kept, when somebody lost it by dying; else one */
void         craft_lying_park                (CraftServer       *self,
                                              CraftItemEntity   *item);
void         craft_lying_unpark              (CraftServer       *self);
guint32      craft_lying_owner               (const gchar       *name);
GArray      *craft_lying_of_dead             (CraftServer       *self);
gboolean     craft_lying_find                (const GArray      *of_dead,
                                              guint32            owner,
                                              const gdouble     *fell,
                                              const gdouble     *from,
                                              gdouble           *out);
void         craft_lying_save                (CraftServer       *self);
gboolean     craft_lying_load                (CraftServer       *self,
                                              GError           **error);
/* craft-needs.c (0.54): thirst and body warmth */
void         craft_needs_session_tick        (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
gboolean     craft_needs_is_drink            (CraftServer       *self,
                                              guint16            item);
gboolean     craft_needs_drink               (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
void         craft_needs_reset               (CraftServer       *self,
                                              CraftSession      *s);
/* craft-space.c (0.52): the Moon's crew flights, air, suits */
void         craft_space_init                (CraftServer       *self);
gboolean craft_space_fills (CraftServer *self, guint16 id);
void         craft_space_free                (CraftServer       *self);
void         craft_space_global_tick         (CraftServer       *self);
void         craft_space_region_tick         (CraftServer       *self,
                                              CraftTickRegion   *region);
void         craft_space_block_changed       (CraftServer       *self,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              guint16            old_id,
                                              guint16            new_id);
void         craft_space_door_opened         (CraftServer       *self,
                                              gint               x,
                                              gint               y,
                                              gint               z);
/* craft-gplstone.c (0.124) */
gboolean     craft_gplstone_init             (CraftServer       *self,
                                              GError           **error);
void         craft_gplstone_clear            (CraftServer       *self);
/* craft-piston.c (0.126) */
void         craft_pistons_init              (CraftServer       *self);
void         craft_pistons_clear             (CraftServer       *self);
gboolean     craft_piston_front              (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              gint              *dir,
                                              gboolean          *out);
CraftPistonResult craft_piston_move          (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              gboolean           out);
void         craft_piston_block_changed      (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              guint16            old_id);
void         craft_gplstone_region_tick      (CraftServer       *self,
                                              CraftTickRegion   *region);
void         craft_gplstone_settle           (CraftServer       *self,
                                              CraftTickRegion   *region);
gboolean     craft_gplstone_block_tick       (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z);
void         craft_gplstone_block_changed    (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              guint16            old_id,
                                              guint16            new_id);
void         craft_gplstone_wake             (CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              guint              was);
gboolean     craft_gplstone_use              (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              gint               x,
                                              gint               y,
                                              gint               z);
void         craft_nature_swing_door         (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z);
void         craft_nature_toggle_door        (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z);
void         craft_space_session_tick        (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
guint        craft_space_launch_crew         (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z);
gboolean     craft_space_use_block           (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              const gchar       *name);
/* for the ship (0.79): air in the room round a cell, whether the room at a
 * block has air, whether a player wears a space suit */
void         craft_space_ship_air            (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              gboolean           giving);
gboolean     craft_space_room_has_air        (CraftServer       *self,
                                              gint               x,
                                              gint               y,
                                              gint               z);
gboolean     craft_space_has_suit            (CraftServer       *self,
                                              CraftSession      *s);
gboolean     craft_player_take_held          (CraftServer       *self,
                                              CraftSession      *s,
                                              const gchar       *item);
/* craft-mars-base.c (0.80): the lost base's guards and its log */
gboolean       craft_mars_base_load          (CraftServer       *self,
                                              GError           **error);
void           craft_mars_base_region_tick   (CraftServer       *self,
                                              CraftTickRegion   *region);
gboolean       craft_mars_base_use_block     (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              const gchar       *name,
                                              gint               x,
                                              gint               y,
                                              gint               z);
gboolean       craft_mobile_grid_has_air     (CraftServer       *self,
                                              CraftVehicle      *v);
void           craft_progression_mars        (CraftServer       *self,
                                              const gchar       *player);
gchar         *craft_progression_mars_record (CraftServer       *self,
                                              guint64           *time);

/* craft-ship.c (0.79): the ships to Mars */
typedef enum
{
	CRAFT_SHIP_COMMAND,
	CRAFT_SHIP_LIVING,
	CRAFT_SHIP_CARGO,
	CRAFT_SHIP_ENGINEERING,
	CRAFT_SHIP_ENGINE,
	CRAFT_SHIP_N_SECTIONS
} CraftShipSection;

#define CRAFT_TYPE_MISSION_CONTROL (craft_mission_control_get_type())
G_DECLARE_FINAL_TYPE(CraftMissionControl, craft_mission_control, CRAFT, MISSION_CONTROL, CraftBlockEntity)

CraftBlockEntity *craft_mission_control_new  (CraftItemRegistry *items);
#define CRAFT_LANDER_DOCK (6)   /* blocks under the top of the world where a lander meets its ship at the latest, */
#define CRAFT_LANDER_ORBIT (180) /* and blocks over the ground where it does if there is room */
#define CRAFT_TYPE_SHIP_HELM (craft_ship_helm_get_type())
G_DECLARE_FINAL_TYPE(CraftShipHelm, craft_ship_helm, CRAFT, SHIP_HELM, CraftBlockEntity)
CraftBlockEntity *craft_ship_helm_new        (void);
gboolean     craft_ships_helm_action         (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              CraftBlockEntity  *entity,
                                              const gchar       *id);
gboolean     craft_ships_dock                (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              CraftVehicle      *v);
void         craft_vehicles_hard_landing     (CraftEntityTick   *ctx,
                                              CraftVehicle      *v,
                                              gdouble            speed);
gboolean     craft_vehicles_in_cabin         (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
gboolean     craft_vehicles_flies_lander     (CraftTickRegion   *region,
                                              CraftSession      *s);
gboolean     craft_vehicles_may_leave        (CraftTickRegion   *region,
                                              CraftSession      *s);
void         craft_ships_init                (CraftServer       *self);
void         craft_ships_free                (CraftServer       *self);
gboolean     craft_ships_load                (CraftServer       *self,
                                              GError           **error);
void         craft_ships_save                (CraftServer       *self);
void         craft_ships_global_tick         (CraftServer       *self);
void         craft_ships_region_tick         (CraftServer       *self,
                                              CraftTickRegion   *region);
gboolean     craft_ships_bunk                (CraftServer       *self,
                                              const gdouble     *pos);
gboolean     craft_ships_wake                (CraftServer       *self,
                                              const gchar       *name,
                                              const gdouble     *died,
                                              gdouble           *out);
gboolean     craft_ships_window              (CraftServer       *self,
                                              guint64           *out_ticks);
gboolean     craft_ships_use_block           (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              const gchar       *name,
                                              gint               x,
                                              gint               y,
                                              gint               z);
gchar       *craft_ships_command             (CraftServer       *self,
                                              CraftSession      *from,
                                              gint               argc,
                                              gchar            **argv);
/* craft-portals.c: sends a player far, held until the ground loads (0.52) */
void         craft_portals_send              (CraftServer       *self,
                                              CraftSession      *s,
                                              gint               x,
                                              gint               y,
                                              gint               z);
/* craft-nuclear.c (0.49): reactors, radiation */
void         craft_nuclear_init              (CraftServer       *self);
void         craft_nuclear_free              (CraftServer       *self);
void         craft_nuclear_global_tick       (CraftServer       *self);
gboolean     craft_player_aimed_block        (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              gdouble            reach,
                                              gint              *out);
void         craft_session_sound             (CraftSession      *s,
                                              const gchar       *name);
gboolean     craft_session_wears             (CraftServer       *self,
                                              CraftSession      *s,
                                              const gchar       *name);
void         craft_nuclear_session_tick      (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
gdouble      craft_nuclear_dose_rate         (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              const gdouble     *at);
void         craft_nuclear_command           (CraftServer       *self,
                                              CraftSession      *from,
                                              gboolean           op,
                                              gint               argc,
                                              gchar            **argv);
void         craft_nuclear_block_changed     (CraftServer       *self,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              guint16            old_id);

/* craft-railway.c, craft-train.c (0.48): track and trains */
gboolean     craft_railway_init              (CraftServer       *self,
                                              GError           **error);
void         craft_railway_free              (CraftServer       *self);
gboolean     craft_railway_load              (CraftServer       *self,
                                              GError           **error);
void         craft_railway_save              (CraftServer       *self);
void         craft_railway_global_tick       (CraftServer       *self);
void         craft_railway_session_joined    (CraftServer       *self,
                                              CraftSession      *s);
guint        craft_railway_longest           (CraftServer       *self,
                                              const CraftSession *s);
void         craft_railway_session_tick      (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
void         craft_railway_session_left      (CraftServer       *self,
                                              CraftSession      *s);
gboolean     craft_railway_use_item          (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
gboolean     craft_railway_use_block         (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              const gchar       *name,
                                              gint               x,
                                              gint               y,
                                              gint               z);
gboolean     craft_railway_handle            (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              CraftPacket       *packet);
void         craft_railway_halt              (CraftServer       *self);
void         craft_railway_through           (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
gboolean     craft_railway_dismount          (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
void         craft_train_sites_restock       (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              gint               x,
                                              gint               y,
                                              gint               z);
void         craft_railway_block_changed     (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              guint16            old_id,
                                              guint16            new_id);
void         craft_railway_command           (CraftServer       *self,
                                              CraftSession      *from,
                                              gboolean           op,
                                              const gchar       *cmd,
                                              gint               argc,
                                              gchar            **argv);
gboolean     craft_railway_set_schedule      (CraftServer       *self,
                                              guint              id,
                                              const gchar *const *stops,
                                              gchar            **why);
gint         craft_railway_throw_points      (CraftServer       *self,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              gint               which,
                                              gchar            **why);
gchar       *craft_railway_portal_html       (CraftServer       *self);
CraftRollingStockTable *craft_railway_get_stock (CraftServer    *self);
gboolean       craft_railway_is_stock        (CraftServer       *self,
                                              guint16            item);

/* craft-pollution.c (0.47): the air */
gboolean     craft_pollution_init            (CraftServer       *self,
                                              GError           **error);
void         craft_pollution_free            (CraftServer       *self);
gboolean     craft_pollution_load            (CraftServer       *self,
                                              GError           **error);
void         craft_pollution_save            (CraftServer       *self);
void         craft_pollution_step            (CraftServer       *self);
void         craft_pollution_region_tick     (CraftServer       *self,
                                              CraftTickRegion   *region);
void         craft_pollution_emit            (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              gdouble            units,
                                              const gchar       *owner);
void         craft_pollution_emit_fuel       (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              const gchar       *fuel,
                                              gdouble            mb,
                                              const gchar       *owner);
void         craft_pollution_emit_item       (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              const gchar       *item,
                                              guint              count,
                                              const gchar       *owner);
void         craft_pollution_emit_machine    (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              const gchar       *block,
                                              guint              runs,
                                              const gchar       *owner);
void         craft_pollution_emit_fire       (CraftServer       *self,
                                              gint               x,
                                              gint               z);
void         craft_pollution_absorb          (CraftServer       *self,
                                              gint               x,
                                              gint               z);
gdouble      craft_pollution_at              (CraftServer       *self,
                                              gint               x,
                                              gint               z);
gboolean     craft_pollution_acid_rain       (CraftServer       *self,
                                              gint               x,
                                              gint               z);
gboolean     craft_pollution_bad_air         (CraftServer       *self,
                                              gint               x,
                                              gint               z);
void         craft_pollution_thresholds      (CraftServer       *self,
                                              gdouble           *haze,
                                              gdouble           *acid,
                                              gdouble           *bad_air);
GPtrArray   *craft_pollution_report          (CraftServer       *self,
                                              GPtrArray        **owners);
/* craft-spills.c (0.46): oil on the ground */
gboolean     craft_spills_init               (CraftServer       *self,
                                              GError           **error);
void         craft_spills_free               (CraftServer       *self);
gboolean     craft_spills_load               (CraftServer       *self,
                                              GError           **error);
void         craft_spills_save               (CraftServer       *self);
void         craft_spills_tick               (CraftServer       *self,
                                              CraftTickRegion   *region);
void         craft_spills_watch              (CraftServer       *self,
                                              gint               x,
                                              gint               y,
                                              gint               z);
void         craft_spills_queue              (CraftServer       *self,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              guint              amount);
void         craft_spills_chunk_arrived      (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               cx,
                                              gint               cy,
                                              gint               cz);
gboolean     craft_spills_burnt              (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z);
gboolean     craft_spills_use_item           (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
void         craft_spills_command            (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              guint              amount);
gboolean     craft_spills_is_porous          (CraftServer       *self,
                                              guint16            id);
guint        craft_spills_stage_of           (CraftServer       *self,
                                              guint16            id);
guint        craft_spills_count              (CraftServer       *self,
                                              gboolean           ground);
guint        craft_spills_ground_oil         (CraftServer       *self,
                                              gint               x,
                                              gint               y,
                                              gint               z);
gboolean     craft_progression_load          (CraftServer       *self,
                                              gboolean           fresh,
                                              GError           **error);
gboolean     craft_progression_init          (CraftServer       *self,
                                              GError           **error);
void         craft_progression_clear         (CraftServer       *self);

/* craft-claims-server.c (0.43) */
void         craft_server_reply              (CraftServer       *self,
                                              CraftSession      *to,
                                              const gchar       *text);
void         craft_claims_audit              (CraftServer       *self,
                                              const gchar       *format,
                                              ...) G_GNUC_PRINTF(2, 3);
gchar      **craft_claims_get_audit          (CraftServer       *self);
CraftClaimSet *craft_claims_get              (CraftServer       *self);
gboolean     craft_claims_allows             (CraftServer       *self,
                                              const gchar       *player,
                                              gboolean           op,
                                              gint               x,
                                              gint               z,
                                              CraftClaimAction   action,
                                              const CraftClaim **claim);
gboolean     craft_claims_flag               (CraftServer       *self,
                                              gint               x,
                                              gint               z,
                                              guint              flag);
gboolean     craft_claims_area_allows        (CraftServer       *self,
                                              gint               x0,
                                              gint               z0,
                                              gint               x1,
                                              gint               z1,
                                              guint              flag);
gboolean     craft_claims_check              (CraftServer       *self,
                                              CraftSession      *s,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              CraftClaimAction   action);
gboolean     craft_claims_link_allows        (CraftServer       *self,
                                              gint               ax,
                                              gint               az,
                                              gint               bx,
                                              gint               bz);
gboolean     craft_claims_robot_allows       (CraftServer       *self,
                                              const gchar       *owner,
                                              gint               x,
                                              gint               z,
                                              CraftClaimAction   action);
gint64       craft_claims_budget             (CraftServer       *self,
                                              const gchar       *player,
                                              CraftSession      *s);
void         craft_claims_use_stake          (CraftServer       *self,
                                              CraftSession      *s,
                                              gint               x,
                                              gint               z);
void         craft_claims_command            (CraftServer       *self,
                                              CraftSession      *from,
                                              gboolean           op,
                                              gint               argc,
                                              gchar            **argv);
void         craft_claims_sync               (CraftServer       *self);
void         craft_claims_save               (CraftServer       *self);
gboolean     craft_claims_load               (CraftServer       *self,
                                              GError           **error);
void         craft_claims_init               (CraftServer       *self);
void         craft_claims_clear              (CraftServer       *self);

/* craft-animals.c (0.42) */
CraftEntity *craft_animals_new               (const gchar       *kind);
gboolean     craft_animals_is_post           (CraftServer       *self,
                                              guint16            id);
gboolean     craft_animals_interact          (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              guint              id);
guint        craft_animals_tie               (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              gint               x,
                                              gint               y,
                                              gint               z);
void         craft_animals_park              (CraftServer       *self,
                                              CraftAnimal       *animal);
void         craft_animals_unpark            (CraftServer       *self);
void         craft_animals_save              (CraftServer       *self);
gboolean     craft_animals_load              (CraftServer       *self,
                                              GError           **error);
void         craft_animals_init              (CraftServer       *self);
void         craft_animals_clear             (CraftServer       *self);

/* craft-farming.c (0.42) */
gdouble      craft_farming_growth            (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              const CraftCrop   *crop);
void         craft_farming_grow              (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              const CraftCrop   *crop,
                                              gboolean           force);
void         craft_farming_farmland_tick     (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z);
guint        craft_farming_water             (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              gint               reach);
void         craft_farming_dig               (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              const CraftCrop   *crop,
                                              guint16            state);
void         craft_farming_support_drop      (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              const CraftCrop   *crop);
gboolean     craft_farming_can_plant         (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              const CraftCrop   *crop);
gboolean     craft_farming_plant             (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              const CraftCrop   *crop);
gboolean     craft_farming_pick              (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z);
gboolean     craft_farming_harvest           (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              GArray            *into);
gboolean     craft_farming_till              (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z);
gboolean     craft_farming_fertilise         (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              const gchar       *item);
/* craft-usable.c (0.97) */
void         craft_usable_describe           (CraftServer       *self,
                                              GVariantBuilder   *b);
gboolean     craft_farming_use_block         (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              const CraftItemDef *held);

/* craft-nature.c */
gboolean     craft_nature_init               (CraftServer       *self,
                                              GError           **error);
void         craft_nature_lookup             (CraftServer       *self);
void         craft_nature_fill_loot          (CraftServer       *self,
                                              CraftInventory    *inv,
                                              const gchar       *table,
                                              guint32            seed);
gboolean     craft_nature_can_place          (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              guint16            id);
gboolean     craft_nature_is_grass           (CraftServer       *self,
                                              guint16            id);
void         craft_nature_support            (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z);
gboolean     craft_nature_dig                (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              guint16            old,
                                              guint16            state);
void         craft_nature_random_ticks       (CraftServer       *self,
                                              CraftTickRegion   *region);
gboolean     craft_nature_use_block          (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              const CraftItemDef *held);
void         craft_nature_sleep_check        (CraftServer       *self);
gboolean     craft_nature_grow               (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z);
void         craft_server_broadcast_time     (CraftServer       *self);

void         craft_region_tick_blocks        (CraftServer       *self,
                                              CraftTickRegion   *region);

/* cables, pipes and oil (craft-grid.c) */
void         craft_grid_init                 (CraftServer       *self);
void         craft_grid_clear                (CraftServer       *self);
gboolean     craft_grid_load_oil             (CraftServer       *self,
                                              GError           **error);
void         craft_grid_save_oil             (CraftServer       *self);

/* the level's time; regions read it while the global tick may advance it */
guint64      craft_server_get_level_time     (CraftServer       *self);

/* computer networking (craft-computer-net.c) */
void         craft_computer_net_init         (CraftServer       *self);
void         craft_computer_net_clear        (CraftServer       *self);
void         craft_computer_net_deliver      (CraftServer       *self);
void         craft_computer_net_robot        (CraftServer       *self,
                                              guint32            sender,
                                              const gint        *pos,
                                              gint               range,
                                              guint64            robot,
                                              const gchar       *code,
                                              const gchar       *command,
                                              GVariant          *args);
void         craft_computer_net_transmit     (CraftServer       *self,
                                              guint32            sender,
                                              const gint        *pos,
                                              gint               range,
                                              guint              channel,
                                              guint              reply,
                                              const gchar       *message);
gboolean     craft_computer_net_http_get     (CraftServer       *self,
                                              guint32            computer,
                                              guint              id,
                                              const gchar       *url,
                                              GError           **error);
gboolean     craft_computer_net_websocket_open (CraftServer     *self,
                                              guint32            computer,
                                              guint              id,
                                              const gchar       *url,
                                              GError           **error);
gboolean     craft_computer_net_websocket_send (CraftServer     *self,
                                              guint32            computer,
                                              guint              id,
                                              const guint8      *data,
                                              gsize              len,
                                              GError           **error);
void         craft_computer_net_websocket_close (CraftServer    *self,
                                              guint32            computer,
                                              guint              id);
void         craft_computer_net_websocket_close_all (CraftServer *self,
                                              guint32            computer);
void         craft_computer_websocket_forget (CraftComputer     *self,
                                              guint              id);

/* portals (craft-portals.c) */
gboolean     craft_portals_ignite            (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              gint               x,
                                              gint               y,
                                              gint               z);
void         craft_portals_block_changed     (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              guint16            old_id,
                                              guint16            new_id);
void         craft_portals_session_tick      (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);

/* vehicles (craft-vehicles.c) */
gboolean     craft_vehicles_init             (CraftServer       *self,
                                              GError           **error);
void         craft_vehicles_clear            (CraftServer       *self);
gboolean     craft_vehicles_load             (CraftServer       *self,
                                              GError           **error);
void         craft_vehicles_save             (CraftServer       *self);
void         craft_vehicles_park             (CraftServer       *self,
                                              CraftVehicle      *vehicle);
void         craft_vehicles_unpark           (CraftServer       *self);
gboolean     craft_vehicles_use_item         (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
void         craft_vehicles_mount            (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              CraftVehicle      *v,
                                              guint              seat);
void         craft_vehicles_open_cargo       (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              CraftVehicle      *v);
void         craft_vehicles_interact         (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              guint              id,
                                              gboolean           sneak);
const gchar *craft_jerry_can_look            (guint32            data,
                                              guint             *mb);
guint32      craft_jerry_can_pack            (guint              mb,
                                              const gchar       *fluid);
gboolean     craft_vehicles_fill_can         (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              gint               x,
                                              gint               y,
                                              gint               z);
gboolean     craft_vehicles_use_pump         (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              gint               x,
                                              gint               y,
                                              gint               z);
void         craft_vehicles_move             (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              GVariant          *body);
void         craft_vehicles_unhitch          (CraftTickRegion   *region,
                                              CraftVehicle      *vehicle);
gboolean     craft_vehicles_light_tower_near (CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z);
gboolean     craft_vehicles_cab              (CraftTickRegion   *region,
                                              CraftSession      *s,
                                              gboolean          *out_warm);
gboolean     craft_railway_cab               (CraftServer       *self,
                                              CraftSession      *s,
                                              gboolean          *out_warm);
void         craft_vehicles_dismount         (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
void         craft_vehicles_session_tick     (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
void         craft_vehicles_session_left     (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
void         craft_vehicles_reconcile        (CraftServer       *self);
CraftBlockEntity *craft_session_container    (CraftTickRegion   *region,
                                              CraftSession      *s);

/* weather (craft-weather-tick.c) */
void         craft_weather_lookup            (CraftServer       *self);
void         craft_weather_configure         (CraftServer       *self);
void         craft_weather_force             (CraftServer       *self,
                                              CraftWeatherKind   kind,
                                              guint              seconds);
void         craft_weather_flood             (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z);
const gchar *craft_server_biome_at           (CraftServer       *self,
                                              gint               x,
                                              gint               z);
void         craft_server_weather_at         (CraftServer       *self,
                                              gint               x,
                                              gint               z,
                                              CraftWeather      *out);
void         craft_weather_region_tick       (CraftServer       *self,
                                              CraftTickRegion   *region);
gboolean     craft_weather_fire_tick         (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z);
gboolean     craft_weather_strike            (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               z,
                                              gint               near_y,
                                              gint              *out,
                                              gboolean          *out_rod);
gint         craft_weather_apply_column      (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               z);
void         craft_weather_send              (CraftSession      *s,
                                              const CraftWeather *w);
gdouble      craft_weather_growth            (CraftServer       *self,
                                              gint               x,
                                              gint               z);
gboolean     craft_weather_use_barrel        (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              gboolean           fill);
guint        craft_power_surge               (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              gint               radius);
gboolean     craft_power_unguarded           (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              gint               radius,
                                              gint              *at);

/* fluids (craft-fluids.c) */
void         craft_fluids_init               (CraftServer       *self);
gboolean     craft_fluid_is_fluid            (CraftServer       *self,
                                              guint16            id);
LrgVoxelFluidSim *craft_region_fluids        (CraftServer       *self,
                                              CraftTickRegion   *region);
void         craft_fluids_wake               (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z);
void         craft_fluids_tick               (CraftServer       *self,
                                              CraftTickRegion   *region);
guint        craft_fluids_take               (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              guint16            fluid,
                                              guint              want);
gboolean     craft_fluids_pour               (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z,
                                              guint16            fluid,
                                              guint              amount);
void         craft_fluids_chunk_was_saved    (LrgVoxelChunk     *chunk);
void         craft_fluids_chunk_arrived      (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               cx,
                                              gint               cy,
                                              gint               cz);
void         craft_fluids_mark_awake_chunks  (CraftServer       *self,
                                              CraftTickRegion   *region);
guint16      craft_fluid_visible_state       (CraftServer       *self,
                                              guint16            id,
                                              guint16            state);
void         craft_region_broadcast_block_states (CraftTickRegion *region,
                                              GArray            *changes);
void         craft_region_broadcast_cell_fluids (CraftTickRegion *region,
                                                 GArray          *changes);

/* players (craft-player.c) */
void         craft_player_use_block          (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              gint               x,
                                              gint               y,
                                              gint               z);
/* traders (craft-trade.c, 0.37) */
gboolean     craft_trade_init                (CraftServer       *self,
                                              GError           **error);
void         craft_trade_clear               (CraftServer       *self);
gchar       *craft_trade_goods               (CraftServer       *self,
                                              CraftTrader       *trader);
void         craft_trade_region_tick         (CraftServer       *self,
                                              CraftTickRegion   *region);
void         craft_trade_prepare             (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftTradeStall   *stall);
void         craft_trade_click               (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              CraftTradeStall   *stall,
                                              guint              slot,
                                              gboolean           shift);
gboolean     craft_trade_interact            (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              CraftEntity       *entity);
gboolean     craft_monitor_touch             (CraftMonitor      *self,
                                              CraftTickRegion   *region,
                                              const gdouble     *eye,
                                              const gdouble     *dir);
void         craft_player_open_block         (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              gint               x,
                                              gint               y,
                                              gint               z);
void         craft_player_send_container     (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
void         craft_player_init               (CraftServer       *self,
                                              CraftSession      *s);
gboolean     craft_player_swap_hands         (CraftServer       *self,
                                              CraftSession      *s);
gboolean     craft_player_handle             (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              CraftPacket       *packet);
void         craft_player_tick               (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
void         craft_player_hurt               (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              gdouble            amount);
void         craft_player_shelter            (CraftServer       *self,
                                              CraftSession      *s,
                                              gboolean           clear);
void         craft_player_end_shelter        (CraftSession      *s);
gboolean     craft_player_untouchable        (CraftServer       *self,
                                              CraftSession      *s);
gboolean     craft_player_quiet_near         (CraftTickRegion   *region,
                                              const gdouble     *pos);
void         craft_player_hurt_by            (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              gdouble            amount,
                                              const gchar       *cause);
gboolean     craft_player_in_fluid           (CraftSession      *s,
                                              LrgVoxelFluidSample *out);
void         craft_player_moved              (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
void         craft_player_send_state         (CraftSession      *s);
gboolean     craft_player_fill_grid          (CraftServer         *self,
                                              CraftTickRegion     *region,
                                              CraftSession        *s,
                                              const gchar * const *cells,
                                              guint                n,
                                              gboolean             all);
void         craft_player_return_grid        (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);

/* the web portal (craft-server.c): any thread */
void         craft_server_queue_portal_chat  (CraftServer       *self,
                                              const gchar       *name,
                                              const gchar       *text);
void         craft_server_queue_portal_command (CraftServer          *self,
                                                const gchar          *line,
                                                CraftPortalCommandDone done,
                                                gpointer              user_data);

/* craft-parts-server.c: blocks two cells high */
gint      craft_parts_main_y          (CraftServer *self, CraftTickRegion *region, gint x, gint y, gint z);
gboolean  craft_parts_has_room        (CraftServer *self, CraftTickRegion *region, gint x, gint y, gint z, guint16 id);
void      craft_parts_stand           (CraftServer *self, CraftTickRegion *region, gint x, gint y, gint z);
void      craft_parts_block_changed   (CraftServer *self, CraftTickRegion *region, gint x, gint y, gint z,
                                       guint16 old_id, guint16 new_id);
gboolean  craft_parts_is_spare_drop   (CraftServer *self, const GArray *edits, guint index);
void      craft_parts_chunk_arrived   (CraftServer *self, CraftTickRegion *region, gint cx, gint cy, gint cz);

/* craft-wrecks.c (0.120): cars left in the street */
void      craft_wrecks_init           (CraftServer *self);
void      craft_wrecks_main           (CraftServer *self, CraftTickRegion *region, gint *x, gint *y, gint *z);
gboolean  craft_wrecks_has_room       (CraftServer *self, CraftTickRegion *region, gint x, gint y, gint z, guint16 id,
                                       guint16 state);
void      craft_wrecks_stand          (CraftServer *self, CraftTickRegion *region, gint x, gint y, gint z);
void      craft_wrecks_block_changed  (CraftServer *self, CraftTickRegion *region, gint x, gint y, gint z,
                                       guint16 old_id, guint16 new_id);
gboolean  craft_wrecks_is_spare_drop  (CraftServer *self, const GArray *edits, guint index);
gint      craft_wrecks_siphon         (CraftServer *self, CraftTickRegion *region, gint x, gint y, gint z, guint room,
                                       guint *left);
void      craft_wrecks_mend_chunk     (CraftServer *self, LrgVoxelChunk *chunk);
void      craft_wrecks_chunk_arrived  (CraftServer *self, CraftTickRegion *region, gint cx, gint cy, gint cz);

/* (0.83) craft-network.c: keeps the chunks around blocks named @block loaded; @gone gets those that are not there */
void         craft_net_keep_loaded           (CraftServer       *self,
                                              GArray            *at,
                                              const gchar       *block,
                                              GHashTable        *wanted,
                                              gint64             now,
                                              GArray            *gone);
gboolean     craft_weather_put_out           (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z);
gboolean     craft_weather_light             (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              gint               x,
                                              gint               y,
                                              gint               z);
CraftSession *craft_server_find_session      (CraftServer       *self,
                                              const gchar       *name);
/* (0.84) craft-computer-net.c: every computer of every region; the regions rest */
void         craft_computer_net_each         (CraftServer       *self,
                                              void             (*fn) (CraftComputer *c, gpointer data),
                                              gpointer           data);
/* (0.84) craft-economy.c: the market as a few lines of text */
gchar       *craft_economy_market_text       (CraftServer       *self);
void         craft_weather_forecast          (CraftServer       *self,
                                              CraftSession      *s);

/* craft-cutscenes.c (0.89): tells players' clients what there is to watch */
#define CRAFT_CUTSCENES_REACH (48.0)
gboolean     craft_cutscenes_send            (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              const gchar       *name,
                                              guint              entity,
                                              const gdouble     *at,
                                              gdouble            yaw,
                                              guint              wait);
guint        craft_cutscenes_tell            (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              const gchar       *name,
                                              guint              entity,
                                              const gdouble     *at,
                                              gdouble            yaw,
                                              const gchar       *who,
                                              const gchar       *also);
gboolean     craft_cutscenes_in_danger       (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              guint              except);
void         craft_cutscenes_state           (CraftServer       *self,
                                              CraftSession      *s,
                                              guint              state);
void         craft_cutscenes_session_tick    (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s);
void         craft_cutscenes_lander          (CraftServer       *self,
                                              CraftTickRegion   *region,
                                              CraftSession      *s,
                                              CraftVehicle      *v,
                                              gint               ground);
gchar       *craft_cutscenes_command         (CraftServer       *self,
                                              CraftSession      *s,
                                              const gchar       *name);
gdouble      craft_cutscenes_door_place      (const gint        *door,
                                              const gint        *guard,
                                              gdouble           *at);
void         craft_space_crew_go             (CraftServer       *self,
                                              CraftSession      *s);
gboolean     craft_human_fights              (CraftHuman        *self,
                                              CraftServer       *server,
                                              CraftSession      *s);
guint        craft_site_controller_view      (CraftTickRegion   *region,
                                              CraftBlockEntity  *controller,
                                              gdouble           *at,
                                              gdouble           *yaw);

G_END_DECLS

#include "craft-rack.h"
#include "craft-internet.h"
#include "craft-ai-private.h"

/* ── compute let to others (craft-let.c, 0.90) ───────────────────────── */

typedef struct _CraftLets CraftLets;
typedef struct _CraftLibrecoin CraftLibrecoin;
typedef struct _CraftDealers CraftDealers;
typedef struct _CraftCustomers CraftCustomers;
typedef struct _CraftOutages CraftOutages;
typedef struct _CraftTalks CraftTalks;

/* what a player has leased of another's */
typedef struct
{
	gchar  *owner;      /* (owned) lower case */
	gdouble tf;
} CraftLetShare;

struct _YamlMapping;

/* craft-customers.c (0.92): towns and companies that rent compute */
gboolean     craft_customers_init            (CraftServer         *self,
                                              GError             **error);
void         craft_customers_free            (CraftServer         *self);
gdouble      craft_customers_out             (CraftServer         *self,
                                              const gchar         *owner);
void         craft_customers_take            (CraftServer         *self,
                                              const gchar         *owner,
                                              gdouble             *left,
                                              gdouble             *want);
void         craft_customers_tick            (CraftServer         *self);
gboolean     craft_customers_command         (CraftServer         *self,
                                              CraftSession        *from,
                                              gint                 argc,
                                              gchar              **argv);
void         craft_customers_save            (CraftServer         *self,
                                              GString             *out);
void         craft_customers_load            (CraftServer         *self,
                                              YamlMapping         *top);

/* craft-talk.c (0.92): townspeople who answer */
void         craft_talk_init                 (CraftServer         *self);
void         craft_talk_free                 (CraftServer         *self);
void         craft_talk_command              (CraftServer         *self,
                                              CraftSession        *s,
                                              const gchar         *words);
void         craft_talk_save                 (CraftServer         *self);
void         craft_talk_load                 (CraftServer         *self);

/* craft-outages.c (0.92): wear, fires, thieves, break-ins */
/* the "district" of raiders who came for a rack */
#define CRAFT_THIEF_DISTRICT (G_MININT64 + 1)
void         craft_outages_init              (CraftServer         *self);
void         craft_outages_free              (CraftServer         *self);
guint        craft_outages_wear              (CraftServer         *self,
                                              gdouble              load,
                                              gdouble              temperature,
                                              gdouble              dt);
gboolean     craft_outages_locked            (CraftServer         *self,
                                              const gchar         *owner);
gboolean     craft_outages_break_in          (CraftServer         *self,
                                              CraftSession        *s,
                                              guint                strength);
void         craft_outages_tick              (CraftServer         *self);
gboolean     craft_outages_use_item          (CraftServer         *self,
                                              CraftTickRegion     *region,
                                              CraftSession        *s);
gboolean     craft_outages_mend              (CraftServer         *self,
                                              CraftSession        *s,
                                              CraftBlockEntity    *entity,
                                              const gchar         *id,
                                              const gchar         *arg);
guint        craft_outages_rob               (CraftServer         *self,
                                              CraftTickRegion     *region,
                                              CraftBlockEntity    *rack,
                                              guint                count);
void         craft_outages_rack_tick         (CraftServer         *self,
                                              CraftTickRegion     *region,
                                              CraftBlockEntity    *rack,
                                              const gchar         *owner,
                                              gdouble              tf,
                                              guint               *thief);
gboolean     craft_people_present_kind       (CraftServer         *self,
                                              const gchar         *kind);
gboolean     craft_human_carry               (CraftHuman          *self,
                                              const CraftItemStack *what);

/* craft-dealers.c (0.91): who takes only librecoin, and drops */
gboolean     craft_dealers_init              (CraftServer         *self,
                                              GError             **error);
void         craft_dealers_free              (CraftServer         *self);
void         craft_dealers_region_tick       (CraftServer         *self,
                                              CraftTickRegion     *region);
gboolean     craft_dealers_is_one            (CraftEntity         *entity);
gboolean     craft_dealers_interact          (CraftServer         *self,
                                              CraftTickRegion     *region,
                                              CraftSession        *s,
                                              CraftEntity         *entity);
CraftBlockEntity *craft_dealers_container    (CraftTickRegion     *region,
                                              CraftSession        *s);
gboolean     craft_dealers_offer             (CraftServer         *self,
                                              guint                index,
                                              guint                row,
                                              guint16             *item,
                                              guint               *count,
                                              guint               *price,
                                              guint               *left);
void         craft_dealers_buy               (CraftServer         *self,
                                              CraftSession        *s,
                                              guint                index,
                                              guint                row,
                                              guint16              expects);
void         craft_dealers_append            (CraftServer         *self,
                                              CraftSession        *s,
                                              GVariantBuilder     *b);
void         craft_dealers_tell              (CraftServer         *self,
                                              CraftSession        *s);
void         craft_dealers_save              (CraftServer         *self,
                                              GString             *out);
void         craft_dealers_load              (CraftServer         *self,
                                              YamlMapping         *top);
void         craft_trade_give                (CraftServer         *self,
                                              CraftTickRegion     *region,
                                              CraftSession        *s,
                                              guint16              item,
                                              guint                count);
CraftBlockEntity *craft_trade_stall_new_dealer (guint              index,
                                              const gchar         *label);

/* craft-librecoin.c (0.91): mining and the exchange */
gboolean     craft_librecoin_init            (CraftServer         *self,
                                              GError             **error);
gboolean     craft_librecoin_is_on           (CraftServer         *self);
gdouble      craft_librecoin_day_reward      (CraftServer         *self);
void         craft_librecoin_free            (CraftServer         *self);
gboolean     craft_librecoin_work            (CraftServer         *self,
                                              const gchar         *owner,
                                              gdouble              kept,
                                              gdouble              spare,
                                              gboolean            *any);
void         craft_librecoin_tick            (CraftServer         *self);
gchar       *craft_librecoin_trade           (CraftServer         *self,
                                              const gchar         *name,
                                              gint64               count);
gboolean     craft_librecoin_is_exchange     (CraftBlockEntity    *entity);
gboolean     craft_librecoin_window_action   (CraftServer         *self,
                                              CraftSession        *s,
                                              CraftBlockEntity    *entity,
                                              const gchar         *id);
void         craft_librecoin_command         (CraftServer         *self,
                                              CraftSession        *from,
                                              gboolean             op,
                                              gint                 argc,
                                              gchar              **argv);
void         craft_librecoin_save            (CraftServer         *self,
                                              GString             *out);
void         craft_librecoin_load            (CraftServer         *self,
                                              YamlMapping         *top);

void         craft_let_init                  (CraftServer         *self);
void         craft_let_free                  (CraftServer         *self);
void         craft_let_of                    (CraftServer         *self,
                                              const gchar         *renter,
                                              GArray              *out);
gdouble      craft_let_out                   (CraftServer         *self,
                                              const gchar         *owner);
void         craft_let_tick                  (CraftServer         *self);
gboolean     craft_let_command               (CraftServer         *self,
                                              CraftSession        *from,
                                              gint                 argc,
                                              gchar              **argv);
gchar       *craft_let_html                  (CraftServer         *self);
void         craft_let_bay_settle            (CraftServer         *self,
                                              gint64               key,
                                              const gchar         *owner,
                                              gdouble              share);
void         craft_let_bay_wanted            (CraftServer         *self,
                                              gint64               key);
gboolean     craft_let_bay_pay               (CraftServer         *self,
                                              gint64               key,
                                              const gchar         *tenant,
                                              gint64               amount,
                                              gchar              **why);
void         craft_let_save                  (CraftServer         *self,
                                              GString             *out);
void         craft_let_load                  (CraftServer         *self,
                                              struct _YamlMapping *top);

#endif /* CRAFT_SERVER_PRIVATE_H */
