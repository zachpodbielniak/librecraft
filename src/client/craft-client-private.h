/* craft-client-private.h - the client's internals shared by its source files
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Everything here belongs to the main (render) thread: raylib draws and
 * reads input there.  The connection is the only object other threads
 * touch (its reader/writer), and it is thread safe by contract.
 */

#ifndef CRAFT_CLIENT_PRIVATE_H
/* how far a full dust storm dims Mars's day (0.80) */
#define CRAFT_CLIENT_DUST_DARK (0.6f)

#define CRAFT_CLIENT_PRIVATE_H

#include "librecraft-client.h"

#include <raylib.h>
#include "craft-client-input.h"

G_BEGIN_DECLS

#define CRAFT_HOTBAR_SIZE (9)
#define CRAFT_CHAT_LINES  (64)

/*
 * What the window shows: the title menu, a status screen while a world
 * starts or a server answers, the world, or why it ended.  LEAVING draws
 * "Saving..." for one frame before the session is torn down (which
 * blocks while the integrated server saves).
 */
typedef enum
{
	CRAFT_CLIENT_MENU,
	CRAFT_CLIENT_CONNECTING,
	CRAFT_CLIENT_PLAYING,
	CRAFT_CLIENT_DISCONNECTED,
	CRAFT_CLIENT_LEAVING
} CraftClientState;

/* the screens of the menu (craft-client-menu.c) */
typedef enum
{
	CRAFT_MENU_TITLE,
	CRAFT_MENU_WORLDS,
	CRAFT_MENU_NEW_WORLD,
	CRAFT_MENU_EDIT_WORLD,
	CRAFT_MENU_DELETE_WORLD,
	CRAFT_MENU_SERVERS,
	CRAFT_MENU_EDIT_SERVER,
	CRAFT_MENU_DELETE_SERVER,
	CRAFT_MENU_DIRECT_CONNECT,
	CRAFT_MENU_SETTINGS,
	CRAFT_MENU_PAUSE,
	CRAFT_MENU_KEYS,
	CRAFT_MENU_MODS,          /* every mod here (0.81) */
	CRAFT_MENU_WORLD_MODS,    /* the selected world's choices */
	CRAFT_MENU_INSTALL_MOD,
	CRAFT_N_MENUS
} CraftMenuScreen;

typedef struct _CraftClientMenu CraftClientMenu;
typedef struct _CraftClientPicture CraftClientPicture;  /* craft-client-picture.c */
typedef struct _CraftClientPhoto CraftClientPhoto;      /* craft-client-photo.h (0.88) */
typedef struct _CraftClientCutscenes CraftClientCutscenes; /* craft-client-cutscene.h (0.89) */
typedef struct _CraftControl CraftControl;         /* craft-control-private.h (0.97) */
typedef struct _CraftClientHands CraftClientHands; /* craft-client-hands.c (0.95) */
typedef struct _CraftClientTrace CraftClientTrace;      /* craft-client-photo-trace.c (0.88) */

/* an overhead wire span: two utility poles (craft-client-wires.c) */
typedef struct
{
	gint a[3];
	gint b[3];
} CraftClientWire;

/* the bindable actions, in the order of client.controls.keys */
typedef enum
{
	CRAFT_KEY_FORWARD,
	CRAFT_KEY_BACK,
	CRAFT_KEY_LEFT,
	CRAFT_KEY_RIGHT,
	CRAFT_KEY_JUMP,
	CRAFT_KEY_SNEAK,
	CRAFT_KEY_SPRINT,
	CRAFT_KEY_ATTACK,
	CRAFT_KEY_USE,
	CRAFT_KEY_PICK_BLOCK,
	CRAFT_KEY_INVENTORY,
	CRAFT_KEY_DROP,
	CRAFT_KEY_CHAT,
	CRAFT_KEY_COMMAND,
	CRAFT_KEY_DEBUG,
	CRAFT_KEY_SCREENSHOT,
	CRAFT_KEY_FULLSCREEN,
	CRAFT_KEY_RELOAD,
	CRAFT_KEY_ZOOM,
	CRAFT_KEY_RESEARCH,
	CRAFT_KEY_RECIPE_BOOK,
	CRAFT_KEY_TRACKER,
	CRAFT_KEY_TRAIN_REVERSE,
	CRAFT_KEY_HORN,
	CRAFT_KEY_PARTY_MARK,
	CRAFT_KEY_PHOTO,
	CRAFT_KEY_SWAP_HANDS,
	CRAFT_KEY_DRIVE_VIEW,   /* what one drives, from outside or from the seat (0.121) */
	CRAFT_KEY_GO_INSIDE,    /* from a train's cab into the car behind, and back (0.121) */
	CRAFT_KEY_LIGHT_HEAD,   /* a train's headlights (0.127) */
	CRAFT_KEY_LIGHT_CARS,   /* the lamps in and on its cars, one after the other */
	CRAFT_KEY_LIGHT_LEFT,   /* its floodlights to the left */
	CRAFT_KEY_LIGHT_RIGHT,  /* and to the right */
	CRAFT_N_KEYS
} CraftKey;

/* the code of an action bound to no key ("NONE", 0.70): raylib's KEY_NULL */
#define CRAFT_KEY_CODE_NONE (0)

/* the first gamepad (craft-client-pad.c, 0.51) */
typedef struct _CraftPad CraftPad;

/* what a pad's buttons do in the menus and windows, whatever the game
 * binds them to (0.70, craft-client-ui.c) */
typedef enum
{
	CRAFT_PAD_NAV_ACCEPT,   /* a click */
	CRAFT_PAD_NAV_BACK,     /* Escape */
	CRAFT_PAD_NAV_ALT,      /* a right click */
	CRAFT_PAD_NAV_SHIFT,    /* a shift-click */
	CRAFT_PAD_NAV_UP,
	CRAFT_PAD_NAV_DOWN,
	CRAFT_PAD_NAV_LEFT,
	CRAFT_PAD_NAV_RIGHT,
	CRAFT_PAD_NAV_PREV,     /* the tab or page before */
	CRAFT_PAD_NAV_NEXT,
	CRAFT_PAD_NAV_VIEW,     /* the on-screen keyboard */
	CRAFT_PAD_NAV_MENU,
	CRAFT_PAD_NAV_TURN,     /* turn the item held (the grid inventory) */
	CRAFT_PAD_NAV_QUICK,    /* bind the item to a quick slot (the grid inventory) */
	CRAFT_PAD_NAV_TAKE_ALL, /* everything out of the open container (0.119) */
	CRAFT_PAD_NAV_USE,      /* eat, drink or put on what the pointer is on (0.119) */
	CRAFT_N_PAD_NAV
} CraftPadNav;

typedef struct
{
	gchar  *text;
	gint64  when;   /* monotonic us it arrived */
} CraftChatLine;

/* an entity as the server describes it; drawn between its last two positions */
typedef struct
{
	guint    id;
	gchar   *kind;
	gdouble  pos[3];
	gdouble  prev[3];
	gdouble  yaw;
	gint64   moved_at;
	guint16  item;
	guint16  count;
	gint64   born;
	gfloat   anim;     /* walk-cycle frames played (models, see craft-client-assets.c) */
	guint    wake;     /* moves counted for wake rings (craft-client-splash.c) */
	gchar   *vehicle;  /* (nullable) a vehicle's name (craft-client-vehicle.c) */
	guint    towing;   /* the trailer on its hitch, 0: none (0.33) */
	guint    towed_by; /* a trailer's tug, 0: standing alone */
	gboolean seated;   /* a person who sits (0.97) */
	gboolean lights;   /* a light tower's lights are on */
	GVariant *extra;   /* (owned) (nullable) what the server last said of it (0.41: a projectile's flight) */
	gint64   hit_at;   /* (0.127) when it was last hit: it flinches */
	gint64   fell_at;  /* when it died, 0: it lives (craft-client-gore.c) */
	gdouble  thrown[3]; /* and where the blow throws it, blocks a second */
	guint    aboard;   /* (0.127) the camper or car it lies in, 0: none */
	gdouble  at[3];    /* where in that, in its own blocks */
} CraftClientEntity;

/* blood, stains and the dead one sees (craft-client-gore.c, 0.127) */
typedef struct _CraftClientGore CraftClientGore;

/* another player */
typedef struct
{
	guint   id;
	gchar  *name;
	gdouble pos[3];
	gdouble yaw;
	gdouble pitch;
	guint16 held[2];   /* the items in the hand and the off hand (0.95) */
	gboolean seated;   /* they ride something (0.97) */
	CraftClientEntity body;   /* what is drawn of them (0.97): where they were, their stride */
} CraftRemotePlayer;

/* a mob's model, loaded once (craft-client-assets.c) */
#define CRAFT_CLIENT_N_MOBS (34)

typedef struct
{
	gboolean        loaded;
	Model           model;
	ModelAnimation *anims;       /* (nullable) the walk cycle of a rigged model */
	gint            anim_count;
	guint           idle;         /* the frame of the walk one stands in: feet together (0.97) */
	Transform      *sit;          /* (owned) (nullable) the pose one sits in, a bone each (0.97) */
	gfloat          hips;         /* blocks from the feet up to the hips, standing */
	gfloat          scale;       /* model units to blocks */
	gfloat          lift;        /* blocks from the model origin up to its feet */
} CraftClientMob;

typedef struct _CraftClientModels CraftClientModels;

/* a vehicle drawn as a model (craft-client-vehicle.c) */
typedef struct
{
	gboolean loaded;
	Model    model;
	gfloat   scale;       /* model units to blocks */
	gfloat   lift;        /* blocks from the model origin up to its base */
	gfloat   centre[2];   /* model x, z of its middle, in blocks (subtracted) */
} CraftClientMachineModel;

/* a seated rider's eye above the seat, blocks */
#define CRAFT_CLIENT_SEATED_EYE (0.95)

/* vehicles drawn with models (craft-client-vehicle.c) */
#define CRAFT_CLIENT_N_VEHICLES (11)
#define CRAFT_CLIENT_INV_SLOTS  (96)  /* the most inventory slots the server sends (a grid player's, 0.55) */

/* a block the client keeps an eye on: machines with models or sounds */
typedef struct
{
	gint    x;
	gint    y;
	gint    z;
	guint16 id;
	guint16 state;
	gint64  since;     /* when its chunk came, 0 for one set down since (0.127) */
	gboolean shown;    /* the floor it stands on has been drawn */
} CraftClientMachine;

/* every sound effect under data/sounds (craft-client-audio.c) */
typedef enum
{
	CRAFT_SOUND_DIG_STONE,
	CRAFT_SOUND_DIG_DIRT,
	CRAFT_SOUND_DIG_WOOD,
	CRAFT_SOUND_DIG_GLASS,
	CRAFT_SOUND_PLACE,
	CRAFT_SOUND_STEP_GRASS,
	CRAFT_SOUND_STEP_STONE,
	CRAFT_SOUND_STEP_WOOD,
	CRAFT_SOUND_PICKUP,
	CRAFT_SOUND_EAT,
	CRAFT_SOUND_SPLASH,
	CRAFT_SOUND_CLICK,
	CRAFT_SOUND_HURT,
	CRAFT_SOUND_ZOMBIE,
	CRAFT_SOUND_SPIDER,
	CRAFT_SOUND_COW,
	CRAFT_SOUND_EXPLOSION,
	CRAFT_SOUND_COMPUTER_BEEP,
	CRAFT_SOUND_SPLASH_SMALL,
	CRAFT_SOUND_SPLASH_BIG,
	CRAFT_SOUND_SWIM,
	CRAFT_SOUND_LAVA_SPLASH,
	CRAFT_SOUND_OIL_SPLASH,
	CRAFT_SOUND_THUNDER_NEAR,
	CRAFT_SOUND_THUNDER_FAR,
	/* 0.38 */
	CRAFT_SOUND_ASH_WRAITH,
	CRAFT_SOUND_MAGMA_BRUTE,
	CRAFT_SOUND_BREAKER,
	CRAFT_SOUND_ARC,
	CRAFT_SOUND_INSERTER,
	CRAFT_SOUND_TRADER,
	CRAFT_SOUND_COINS,
	CRAFT_SOUND_CRAFTER,
	CRAFT_SOUND_PLUG,
	/* 0.41 */
	CRAFT_SOUND_SCRAP_GOLEM,
	CRAFT_SOUND_CINDER_CRAWLER,
	/* 0.42 */
	CRAFT_SOUND_PIG,
	CRAFT_SOUND_CHICKEN,
	CRAFT_SOUND_SHEEP,
	/* 0.44 */
	CRAFT_SOUND_COLOSSUS,
	CRAFT_N_SOUNDS
} CraftSound;

typedef struct _CraftClientAudio CraftClientAudio;
typedef struct _CraftClientTracked CraftClientTracked;  /* craft-client-recipes.c */

/* the phases of a frame the profiler times (F3, LIBRECRAFT_PROFILE) */
typedef enum
{
	CRAFT_PROF_PACKETS,
	CRAFT_PROF_PLAYER,
	CRAFT_PROF_LIGHTING,
	CRAFT_PROF_MESHING,
	CRAFT_PROF_SHADOWS,
	CRAFT_PROF_WORLD,
	CRAFT_PROF_HUD,
	CRAFT_PROF_PRESENT,
	CRAFT_PROF_FRAME,
	CRAFT_N_PROF
} CraftProfPhase;

typedef struct _CraftClientBoard CraftClientBoard;

struct _CraftClient
{
	GObject                 parent_instance;
	gdouble           origin[3];     /* this frame's render origin (camera-relative rendering) */

	CraftConfig               *config;       /* (owned) */
	CraftModHost              *mods;         /* (owned) (nullable) client-side mods */
	CraftClientState           state;
	gchar                  *status;       /* (owned) what the screen says while not playing */
	gchar                  *address;      /* (owned) (nullable) remote address */
	gchar                  *rejoin;        /* (owned) (nullable) the server to join again once this one is left (0.97) */

	/* key authentication (protocol 7): the keys offered to a server that
	 * asks, in order, and where the offering stands */
	LrgAuthKeyring         *keyring;      /* (owned) (nullable) loaded when a challenge comes */
	GBytes                 *auth_nonce;   /* (owned) (nullable) the server's challenge */
	gchar                  *auth_context; /* (owned) (nullable) */
	guint                   auth_next;    /* the next key to offer */
	CraftClientMenu        *menu;         /* (owned) the title and pause menus */
	gchar                  *mesh_signature;   /* (owned) (nullable) the mesh settings last applied */
	gchar                  *shadow_signature; /* (owned) (nullable) the shadow settings last applied */
	guint                   frames_in_menu;   /* for --screenshot of a menu */
	gchar                  *pending_world;  /* (owned) (nullable) a world to start after this frame */
	CraftLevelInfo         *pending_level;  /* (owned) (nullable) how to create it, when new */

	/* the connection, and the server when playing alone */
	CraftConnection           *conn;         /* (owned) (nullable) */
	CraftServer               *integrated;   /* (owned) (nullable) */
	GCancellable           *cancellable;  /* (owned) */
	GPtrArray              *pending_commands; /* (element-type utf8) sent once welcomed */

	/* the world as the server describes it */
	LrgVoxelBlockRegistry  *registry;     /* (owned) */
	CraftParts             *parts;        /* (owned) blocks two cells high */
	GHashTable             *usable;       /* (owned) (nullable) block ids that answer to use whatever is held, as the server says (0.97) */
	GHashTable             *used_on;      /* (owned) (nullable) item id → GVariant aq: the blocks it is used on, none for any */
	LrgVoxelWorld          *world;        /* (owned) */
	LrgVoxelLighting       *lighting;     /* (owned) */
	gint                    min_y;
	gint                    max_y;
	gint                    border;
	guint64                 world_time;
	GHashTable             *players;      /* id → CraftRemotePlayer */

	/* drawing */
	GrlWindow              *window;       /* (owned) */
	LrgCamera3D            *camera;       /* (owned) */
	LrgVoxelRenderer       *renderer;     /* (owned) */
	LrgLightSet            *lights;       /* (owned) */
	LrgSkyDome             *sky;          /* (owned) */
	LrgShadowRenderer      *shadows;      /* (owned) (nullable) */
	Texture2D               block_atlas;  /* the voxel atlas, for HUD icons (id 0: none) */
	Texture2D               item_atlas;   /* item icons (id 0: none) */
	CraftClientMob          mobs[CRAFT_CLIENT_N_MOBS];
	CraftModelTable        *model_table;   /* (owned) (nullable) data/models.yaml and the mods' */
	CraftClientModels      *models;        /* (owned) (nullable) craft-client-models.c */
	gboolean                models_one_by_one; /* no instancing: what an old driver gets, and the tests measure */
	GArray                 *machine_kinds; /* guint16 per block id: 0 not watched, 1 heard, else its model + 1 */
	GHashTable             *machines;     /* gint64 position key → CraftClientMachine (owned) */
	CraftClientAudio       *audio;        /* (owned) (nullable) sounds and music; NULL without a device */
	gboolean                no_audio;     /* --no-audio: never open a device */
	gfloat                  daylight;     /* 0 (night) .. 1 (day), from the sky this frame */
	LrgVoxelFluidFx        *fluid_fx;     /* (owned) splashes and ripples (craft-client-splash.c) */
	guint                   fluid_fx_level; /* client.graphics.particles applied: 0 off .. 3 all */
	CraftClientGore        *gore;         /* (owned) (nullable) blood and the fallen (craft-client-gore.c) */
	gdouble                 wake_timer;   /* seconds since the player's last wake ring */
	gdouble                 swim_timer;   /* seconds since the player's last swim stroke sound */
	LrgVoxelWeatherFx      *weather_fx;   /* (owned) rain and snow (craft-client-weather.c) */
	CraftControl           *control;      /* (owned) (nullable) librecraftctl, agents, the brain (craft-control.c) */
	CraftClientHands       *hands;        /* (owned) (nullable) what is held, as it is drawn (craft-client-hands.c) */
	CraftClientPicture     *picture;      /* (owned) (nullable) glow and film curve (craft-client-picture.c) */
	CraftClientPhoto       *photo;        /* (owned) (nullable) photo mode, while it is open (0.88) */
	gchar                  *photo_script; /* (owned) (nullable) --photo: how it opens once the --exec lines went */
	GPtrArray              *photo_files;  /* (owned) (nullable) pictures being written (craft-client-photo-shot.c) */
	CraftClientCutscenes   *cutscenes;    /* (owned) (nullable) the scenes, and the one that plays (0.89) */
	CraftClientTrace       *trace;        /* (owned) (nullable) the picture being traced */
	gboolean                drawn_before; /* this frame's world is drawn once more (a picture): nothing moves on */
	LrgVoxelWetness        *wet;          /* (owned) (nullable) wet ground (craft-client-wet.c) */
	CraftDimension          wet_where;    /* the world whose rain it is */
	gfloat                  wet_forced[2]; /* --wetness: how wet, how full the puddles are */
	gboolean                wet_is_forced;
	CraftVehicleTable      *vehicle_table;  /* (owned) (nullable) data/vehicles.yaml (craft-client-vehicle.c) */
	CraftVehicleGround     *vehicle_ground; /* (owned) */
	CraftClientMachineModel vehicle_models[CRAFT_CLIENT_N_VEHICLES];
	guint                   ttrailer;        /* the trailer the driver pulls, predicted here (0.33) */
	CraftVehicleState       tstate;          /* where the local physics has that trailer */
	GArray                 *spot_ids;        /* (element-type guint) the beams' spot lights this frame (craft-client-floodlights.c) */
	GArray                 *wires;           /* (element-type CraftClientWire) overhead spans (craft-client-wires.c, 0.36) */
	/* railways (0.48, craft-client-trains.c) */
	CraftRollingStockTable *rolling_stock;   /* (owned) (nullable) data/rolling-stock.yaml */
	gboolean                rolling_stock_modded;   /* it has a server's mods' cars (0.81) */
	GPtrArray              *rail_segs;       /* (owned) (nullable) the track, with its built meshes */
	GArray                 *rail_masts;      /* (owned) (nullable) gint[3] each */
	GArray                 *rail_signals;    /* (owned) (nullable) gint[5] each: x, y, z, facing, aspect */
	GHashTable             *trains;          /* (owned) (nullable) id → the trains near us */
	gpointer                train_models;    /* (owned) (nullable) a model per kind */
	guint                   train;           /* the train ridden, 0: none */
	guint                   train_car;
	guint                   train_seat;
	gboolean                train_driving;
	gboolean                holds_scope;     /* the gun in hand has a scope to look through */
	gdouble                 chase_zoom;      /* and how far one wants it: 1 as it comes */
	gdouble                 chase_far;       /* the driver's view from outside (0.121): how far off it may be now */
	gdouble                 chase_yaw;       /* which way what is driven pointed a frame ago */
	guint                   chase_seat;      /* what one sits at the controls of; 0: nothing */
	gint64                  going_in;        /* when one asked to go into the car behind; 0: not */
	gdouble                 train_throttle;  /* the driver's controls */
	gdouble                 train_brake;
	gboolean                train_backwards;
	gboolean                train_horn;
	gint64                  train_sent;
	gboolean                train_dismount_sent;
	gdouble                 train_dash[6];   /* speed, throttle, brake, fuel, water, power */
	gchar                  *train_status;    /* (owned) (nullable) */
	gboolean                train_engine_on;
	gboolean                pad_news;        /* a pad came or went: said in the chat (0.51) */
	gchar                  *pad_script;      /* (owned) (nullable) buttons a pretend pad presses (0.70, screenshots and tests) */
	LrgInputMock           *pad_mock;        /* (owned) (nullable) the pretend pad */
	guint                   pad_script_frame;
	gboolean                pad_script_done;
	CraftPad               *pad;             /* (owned) (nullable) the first gamepad (0.51, craft-client-pad.c) */
	/* radiation (0.49, craft-client-weather.c) */
	gdouble                 rad_rate;        /* mSv a minute where we stand */
	gdouble                 rad_dose;        /* mSv taken */
	gdouble                 ringing;         /* (0.94) seconds ears ring yet */
	gdouble                 room_fumes;       /* (0.94) GASES: percent of the air around */
	gdouble                 room_oxygen;
	gdouble                 room_gas;
	gboolean                room_meter;
	gdouble                 room_bad;         /* 0 to 1 */
	gdouble                 room_haze;        /* gliding there */
	CraftHearingTable      *hearing;         /* (owned) (nullable) data/hearing.yaml (0.94) */
	gboolean                rad_geiger;      /* a Geiger counter in hand */
	guint8                  o2_room;         /* how full of air the room is, percent (0.73) */
	gboolean                o2_leak;         /* and it is leaking out */
	guint                   horde_pursuit;   /* what follows the train (HORDE, 0.76) */
	guint                   horde_close;     /* 0 to 100 */
	gboolean                horde_here;
	guint                   horde_left;      /* seconds, 0: not getting closer */
	gint64                  horde_at;        /* when that came; 0: nothing follows */
	guint                   o2_left;         /* the suit's oxygen, seconds (OXYGEN, 0.52) */
	gboolean                o2_air;          /* life support in reach */
	gboolean                o2_suit;         /* a space suit worn */
	CraftVoyage             ship;            /* the ship to Mars one is aboard (SHIP, 0.79) */
	gint64                  ship_at;         /* when it was last told, monotonic; 0: never */
	gboolean ship_home;               /* it is bound for the Moon, or over it */
	gboolean                o2_shown;        /* on the Moon: the gauge is up */
	gchar                  *world_mode;      /* (owned) (nullable) the world mode (WELCOME, 0.54) */
	gchar                  *world_mode_label;/* (owned) (nullable) its name for people */
	gdouble                 thirst;          /* NEEDS (0.54): 0..20 */
	gdouble                 body_temp;       /* °C */
	gdouble                 wetness;         /* 0..1 */
	gdouble                 feels;           /* what the air feels like, °C */
	guint                   needs_flags;     /* 1 thirst, 2 warmth, 4 sick */
	gdouble                 rad_click;       /* seconds to the next click */
	GArray                 *plan;            /* (owned) (nullable) craft-client-plan.c (0.87) */
	struct _CraftClientRacks *racks;         /* (owned) (nullable) craft-client-racks.c (0.83) */
	CraftComputeTable      *compute_table;   /* (owned) (nullable) data/compute.yaml (0.83) */
	GHashTable             *monitors;        /* (nullable) monitor walls by their corner (craft-client-monitors.c, 0.39) */
	guint                   vehicle;      /* the entity id ridden, 0: on foot */
	gint                    dimension_shown; /* the world the mesher's light floor is set for, -1: none yet */
	gboolean                vivid;           /* client.graphics.palette is vivid (craft-client-palette.c) */
	gint                    sky_palette;     /* the palette the sky dome's keyframes are, -1: none yet */
	gboolean                driving;      /* in the driver's seat */
	const CraftVehicleSpec *vspec;        /* (nullable) what is ridden */
	CraftVehicleState       vstate;       /* the driven vehicle, as the local physics has it */
	gdouble                 vcrash;       /* the largest impact since the last VEHICLE_MOVE */
	gfloat   vlift;                   /* a lander's engine, 0 to 1 (0.79) */
	gdouble  vheight;                 /* its height over the ground, -1: not known */
	gint64                  vsent;
	gboolean                vdismount_sent;
	gdouble                 vfuel;
	gdouble                 vtank;
	gdouble                 vhealth;
	gdouble                 vhealth_max;
	CraftWeather            weather;      /* where the player is, from the server */
	gboolean                has_weather;
	gfloat                  weather_shown; /* 0 .. 1: the sky's darkening, eased toward the weather */
	gfloat                  flash;        /* 1 just after lightning, fading */
	/* the air (0.47, POLLUTION): the level where the player is, the marks,
	 * and the smog drawn (eased toward the level) */
	gdouble                 air_level;
	gdouble                 air_haze;
	gdouble                 air_acid;
	gdouble                 air_bad;
	gfloat                  smog_shown;   /* 0 .. 1 */
	gdouble                 bolt[3];      /* the last strike's top block */
	gfloat                  bolt_time;    /* seconds the bolt still shows */
	guint32                 bolt_seed;
	GArray                 *thunder;      /* (element-type CraftClientThunder) waiting to be heard */
	Shader                 *model_shader; /* (nullable) borrowed: what models draw with this pass */
	gboolean                shadow_pass;  /* drawing shadow casters: no animation advance */
	gint64                  prof_start[CRAFT_N_PROF];
	gdouble                 prof_sum[CRAFT_N_PROF];  /* µs this window */
	gdouble                 prof_avg[CRAFT_N_PROF];  /* ms per frame, last window */
	guint                   prof_frames;
	gint64                  prof_window;           /* monotonic µs the window began */
	gboolean                prof_log;              /* LIBRECRAFT_PROFILE: print each window */
	gdouble                 prof_insert;           /* µs this window: chunks inserted (signals: lighting, meshing) */

	/* chunk bytes decoded off the main thread (craft-client.c) */
	GThreadPool            *decode_pool;
	GAsyncQueue            *decoded;      /* CraftDecodedChunk*, finished */
	GHashTable             *decoding;     /* gint64* chunk key -> GUINT serial in flight */
	GHashTable             *held_changes; /* gint64* chunk key -> GArray of CraftHeldChange */
	guint                   decode_serial;
	gint                    width;
	gint                    height;

	/* the local player */
	guint                   player_id;
	CraftGameMode              mode;
	gdouble                 pos[3];       /* feet */
	gdouble                 vel[3];
	gdouble                 yaw;          /* degrees, 0 looks toward -Z */
	gdouble                 pitch;        /* degrees, up positive */
	gboolean                on_ground;
	gboolean                touched_ground; /* since the server was last told (0.97) */
	gboolean                flying;
	gdouble                 last_jump_tap;
	guint16                 swim_fluid;     /* the fluid the body is in (0: dry) */
	gdouble                 swim_fraction;  /* how much of the body is in it */
	guint16                 eye_fluid;      /* the fluid over the eyes (0: none) */
	gint64                  last_move_sent;
	gdouble                 sent_pos[3];
	gdouble                 attack_cooldown;
	guint                   selected;

	/* what the server says we have */
	CraftItemRegistry      *items;        /* (owned) */
	CraftMaterialTable     *materials;    /* (owned) break times for the dig progress */
	CraftItemStack          inv[CRAFT_CLIENT_INV_SLOTS]; /* 36, or a grid player's 96 (0.55) */
	/* the grid inventory (0.55, craft-client-grid.c) */
	gboolean                grid_on;
	CraftItemStack          grid_gear[3];      /* worn rig, backpack, secure container */
	struct { guint8 where; guint8 grid; guint8 x; guint8 y; gboolean rotated; } grid_place[CRAFT_CLIENT_INV_SLOTS];
	gint                    grid_open_case;
	GArray                 *grid_case;         /* (element-type CraftGridItem) the open case's contents */
	gboolean                grid_rot;          /* the cursor goes down turned */
	CraftGearTable         *gear_table;        /* (owned) (nullable) data/gear.yaml */
	GArray                 *body_marks;        /* (element-type gdouble) x, y, z of the player's bodies */
	CraftItemStack          grid[9];
	CraftItemStack          armour[CRAFT_ARMOUR_N_SLOTS]; /* head, chest, legs, feet, off hand (0.41), ears, face, back (0.94) */
	CraftCombatTable       *combat;          /* (owned) (nullable) data/combat.yaml (craft-client-combat.c) */
	GArray                 *claims;          /* (owned) (nullable) the claims around the player (craft-client-claims.c, 0.43) */
	CraftResearchTable     *research;        /* (owned) (nullable) data/research.yaml (craft-client-research.c, 0.44) */
	guint8                 *research_done;   /* (owned) a byte a node: researched */
	gchar                  *research_mode;   /* (owned) (nullable) off, player or team */
	gboolean                research_open;   /* the tree screen is up */
	gchar                  *player_name;     /* (owned) (nullable) who this client joined as */
	CraftClientBoard       *board;           /* (owned) (nullable) the job board (0.78) */
	gboolean                board_open;      /* its window is up */
	GVariant               *choices;          /* (owned) (nullable) the MENU that is open: board_open with it (0.97) */
	gboolean        digit_spent;     /* a number key chose a row of it this frame (0.97) */
	gchar                  *board_said;      /* (owned) (nullable) the server's last chat line while it is */
	gdouble                 research_pan[2];
	gint                    research_longest; /* pixels its longest name takes, this frame (0.97) */
	gboolean                research_placed;  /* it stands where it opened, or was dragged (0.97) */
	gdouble                 research_zoom;
	gchar                  *research_toast;  /* (owned) (nullable) */
	gdouble                 research_toast_until;

	/* the recipe book and tracker (0.45, craft-client-recipes.c) */
	CraftRecipeIndex       *recipe_index;     /* (owned) (nullable) the server's (RECIPES) */
	gboolean                book_open;
	GString                *book_query;       /* (owned) the search box */
	GPtrArray              *book_results;     /* (element-type utf8) names (owned by the registry) */
	gboolean                book_results_dirty;
	guint                   book_tab;         /* a category */
	gboolean                book_can_make;
	gboolean                book_unlocked_only;
	guint                   book_scroll;      /* first results row shown */
	guint                   book_cursor;      /* the keyboard's result */
	guint                   book_cols;
	guint                   book_rows;
	gchar                  *book_selected;    /* (owned) (nullable) the item in the middle */
	GPtrArray              *book_history;     /* (element-type utf8) (owned) back and forward */
	guint                   book_history_pos;
	guint                   book_view;        /* 0 how to make, 1 used in */
	guint                   book_variant;     /* which recipe of several */
	gboolean                book_track_prompt;
	guint                   book_track_count;
	GPtrArray              *tracked;          /* (element-type CraftClientTracked) (owned) */
	gboolean                tracker_hud;      /* the sidebar while playing (J) */
	gint                    tracker_scroll;
	gdouble                 replan_at;        /* GetTime() of the next plan refresh */
	gchar                  *track_toast;      /* (owned) (nullable) */
	gchar                  *pending_book_item;  /* (owned) (nullable) --show-recipes */
	gchar                  *pending_book_query; /* (owned) (nullable) --recipe-search */
	gchar                 **pending_track;      /* (owned) (nullable) --track */
	gdouble                 pending_resume;     /* GetTime() the queued --exec lines go on at (/sleep, 0.46) */
	gdouble                 track_toast_until;
	guint                   claim_here;      /* the claim the player stands in, 0: none */
	gchar                  *claim_toast;     /* (owned) (nullable) what the toast says */
	gdouble                 claim_toast_until;
	gint64                  next_shot;       /* monotonic us the held gun may fire again */
	gdouble                 zoom;            /* a scope's magnification now (1: none) */
	gdouble                 drawing;         /* a bow's draw, 0..1 */
	gdouble                 reloading;       /* seconds of a reload left */
	gdouble                 reload_total;
	guint16                 jammed[CRAFT_INVENTORY_HOTBAR]; /* the gun that is jammed in each key's slot (0.123) */
	CraftItemStack          cursor;
	CraftItemStack          output;
	guint                   grid_size;
	gdouble                 health;
	gint64                  hurt_at;        /* when it last fell, monotonic; 0: never (0.89) */
	gdouble                 food;
	gdouble                 air;            /* breath left, 0..1 */
	gboolean                dead;
	GHashTable             *entities;     /* id → CraftClientEntity */
	/* campers (0.60, craft-client-rv.c): their interiors, and the block of one aimed at */
	GHashTable             *rvs;          /* (nullable) entity id → its grid and systems */
	GVariant               *guide;        /* (owned) (nullable) the last GUIDE (0.71) */
	GVariant               *party;        /* (owned) (nullable) the last PARTY while in one (0.72) */
	gint                    left_hud_y;   /* where the list at the left goes on */
	gdouble                 guide_cheer;  /* seconds the "done" flash still has */
	gint                    guide_bottom; /* where its panel ends this frame, 0: not drawn */
	GVariant               *quests;       /* (owned) (nullable) the last QUESTS: a(ssddb) (0.64) */
	gboolean                rv_has_target;
	guint                   rv_target_id;
	LrgVoxelRayHit          rv_target;
	gdouble                 rv_dig_progress;
	gint                    rv_dig[3];
	gdouble                 shake;        /* seconds of explosion flash left */
	gboolean               boss_bar;      /* (0.97) one is drawn: other lines keep out of it */
	gint64                 ember_at;      /* (0.97) when an ember was last seen falling on where the player stands */
	gboolean               ember_surge;   /* it is lava that rises there */

	/* digging in survival */
	gboolean                digging;
	gint                    dig[3];
	gdouble                 dig_progress;

	/* the inventory screen */
	gboolean                inventory_open;
	gchar                  *container_kind;   /* (owned) (nullable) the open chest/furnace window */
	CraftItemStack          container[MAX(CRAFT_RACK_MAX_UNITS, 128)];   /* a rack, or a body */
	guint                   container_size;
	gfloat                  cab_wheel;        /* degrees the wheel in front of the driver is turned (0.97) */
	gchar                  *died_of;          /* (owned) (nullable) what the last death was of (0.97) */
	gboolean                weapon_pick;      /* a grid player just came into the world: a weapon into the hand (0.97) */
	CraftItemStack          tip;              /* what the box beside the mouse tells of this frame (0.97) */
	gchar                  *tip_more;
	gint                    hotbar_at[9][2];  /* the middles of the hotbar's slots in the window drawn last (0.97) */
	guint                   container_page;   /* a big one shows 27 slots at a time (a body, 0.96) */
	gdouble                 container_burn;   /* furnace fire left, 0..1 */
	gdouble                 container_cook;   /* furnace progress, 0..1 */
	GVariant               *container_props;  /* (owned) (nullable) a{sv}: bars and text of a machine window */
	guint                   palette_page;
	gchar                   palette_query[32]; /* (0.97) what the creative palette is searched for */
	gboolean                palette_typing;    /* its field has the keyboard */
	gboolean                has_target;
	guint                   looking_at;    /* the creature under the crosshair, 0 for none (0.77) */
	LrgVoxelRayHit          target;

	/* input and interface */
	gint                    keys[CRAFT_N_KEYS];
	gdouble                 sensitivity;
	gboolean                invert_y;
	gboolean                paused;
	gdouble                 fluid_clock;    /* seconds flowing textures have run (stops while paused) */
	gboolean                debug;
	gboolean                chat_open;
	GString                *chat_input;
	GPtrArray              *chat;         /* (element-type CraftChatLine) */
	gboolean                cursor_locked;
	guint                   look_settle;  /* frames of mouse movement ignored after capturing the cursor */

	/* scripted screenshots (--screenshot) */
	gchar                  *shot_path;
	guint                   shot_settle;
	guint                   shot_from;       /* frames played when the last --exec line went (0.74) */
	guint                   shot_count;     /* --sequence: frames to write (0, 1: one) */
	guint                   shot_step;      /* frames between them */
	guint                   shot_index;     /* written so far */
	guint64                 shot_next;      /* frames_playing of the next one */
	guint                   frames_playing;
	CraftClientEntity       own_body;      /* (0.97) the player as a camera outside sees them */
	gdouble                 look_about;    /* (0.97) seconds until one who is new here turns to where there is something to see; 0: no */
	gboolean                view_forced;
	gboolean                drive_forced;   /* --drive (0.60): the throttle and steering held */
	gdouble                 drive_throttle;
	gdouble                 drive_steer;
	gdouble                 drive_lift;     /* an aircraft's (0.63) */
	gboolean                quit;
	gint                    exit_status;
};

/* craft-client-assets.c: lighting of what is not voxel geometry */
gfloat   craft_client_light_at            (CraftClient     *self,
                                           gdouble          x,
                                           gdouble          y,
                                           gdouble          z,
                                           gboolean         with_daylight);
Color    craft_client_shade               (Color            c,
                                           gfloat           f);
void     craft_client_model_shader        (CraftClient     *self,
                                           Model           *model);
void     craft_client_draw_model_casters  (CraftClient     *self,
                                           GrlShader       *caster);

/* craft-client.c: the frame profiler */
#define CRAFT_PROF_BEGIN(self, phase) ((self)->prof_start[(phase)] = g_get_monotonic_time())
#define CRAFT_PROF_END(self, phase) \
	((self)->prof_sum[(phase)] += (gdouble)(g_get_monotonic_time() - (self)->prof_start[(phase)]))
gchar   *craft_client_profile_line        (CraftClient     *self);

/* craft-client-assets.c: things in the world that are not blocks go through
 * these, so that a traced picture has them too (0.88) */
void     craft_client_draw_cube           (CraftClient     *self,
                                           Vector3          centre,
                                           gfloat           width,
                                           gfloat           height,
                                           gfloat           length,
                                           Color            color,
                                           gfloat           light);
void     craft_client_draw_model          (CraftClient     *self,
                                           const Model     *model,
                                           Vector3          at,
                                           gfloat           degrees,
                                           Vector3          scale,
                                           Color            color,
                                           gfloat           light);

/* craft-client-models.c (what everybody may call is in craft-client-models.h) */
typedef void (*CraftClientModelsFunc)     (CraftClient     *self,
                                           const Model     *model,
                                           const Matrix    *place,
                                           const guint8    *glow,
                                           gpointer         data);
void     craft_client_models_foreach      (CraftClient     *self,
                                           CraftClientModelsFunc func,
                                           gpointer         data);
void     craft_client_models_load         (CraftClient     *self);
void     craft_client_models_unload       (CraftClient     *self);
void     craft_client_models_begin        (CraftClient     *self);
void     craft_client_models_draw         (CraftClient     *self);
const Texture2D *
         craft_client_models_icon         (CraftClient     *self,
                                           guint16          block);
/* craft-client-machines.c */
void     craft_client_machines_init       (CraftClient     *self);
void     craft_client_machines_chunk_added (CraftClient    *self,
                                           gint            cx,
                                           gint            cy,
                                           gint            cz);
void     craft_client_machines_chunk_removed (CraftClient  *self,
                                             gint          cx,
                                             gint          cy,
                                             gint          cz);
void     craft_client_set_block           (CraftClient     *self,
                                           gint             x,
                                           gint             y,
                                           gint             z,
                                           guint16          id,
                                           guint16          state);
void     craft_client_machines_models_loaded (CraftClient  *self);
void     craft_client_machines_gather     (CraftClient     *self);
guint    craft_client_machines_model_of   (CraftClient     *self,
                                           guint16          id,
                                           guint16          state,
                                           CraftClientModelInstance *instance,
                                           const CraftModelDef **def);
const CraftClientMachine *
         craft_client_nearest_machine     (CraftClient     *self,
                                           guint16          id,
                                           guint16          state_bit,
                                           gdouble          range,
                                           gdouble         *out_distance);

/* craft-client-audio.c */
/* what ears let through (0.94, craft-client-ears.c) */
typedef struct _CraftEarFilter CraftEarFilter;

CraftEarFilter *craft_ear_filter_new      (guint            rate);
void     craft_ear_filter_set             (CraftEarFilter  *self,
                                           gdouble          ring,
                                           gdouble          muffle,
                                           gdouble          guard,
                                           gboolean         electronic);
void     craft_ear_filter_run             (CraftEarFilter  *self,
                                           gfloat          *samples,
                                           guint            frames);
void     craft_client_ears_state          (CraftClient     *self,
                                           gdouble          ringing);
void     craft_client_ears_frame          (CraftClient     *self,
                                           CraftEarFilter  *filter,
                                           gdouble          dt);
void     craft_client_air_hud             (CraftClient     *self,
                                           gint             scale);
gboolean craft_client_wears               (CraftClient     *self,
                                           const gchar     *name);
void     craft_client_ears_hud            (CraftClient     *self,
                                           gint             scale);

/* sounds in the place they are in (0.94, craft-client-rooms.c) */
typedef struct _CraftSoundSpace CraftSoundSpace;

CraftSoundSpace *craft_sound_space_new    (LrgVoxelWorld   *world,
                                           guint            rate,
                                           gboolean         offline);
void     craft_sound_space_free           (CraftSoundSpace *self);
void     craft_sound_space_block          (CraftSoundSpace *self,
                                           gint             x,
                                           gint             y,
                                           gint             z);
void     craft_sound_space_update         (CraftSoundSpace *self,
                                           const gdouble   *eye,
                                           gdouble          yaw,
                                           gdouble          pitch,
                                           gdouble          under);
LrgVoxelWorld *craft_sound_space_get_world (CraftSoundSpace *self);
gdouble  craft_sound_space_level          (const gchar     *name);
guint    craft_sound_space_play           (CraftSoundSpace *self,
                                           LrgWaveData     *wave,
                                           gdouble          level,
                                           const gdouble   *pos,
                                           gboolean         loop);
void     craft_sound_space_move           (CraftSoundSpace *self,
                                           guint            id,
                                           const gdouble   *pos,
                                           gdouble          gain);
void     craft_sound_space_stop           (CraftSoundSpace *self,
                                           guint            id);
gboolean craft_sound_space_plays          (CraftSoundSpace *self,
                                           guint            id);
void     craft_sound_space_reset          (CraftSoundSpace *self);
gboolean craft_sound_space_ready          (CraftSoundSpace *self);
void     craft_sound_space_render         (CraftSoundSpace *self,
                                           gfloat          *out,
                                           guint            frames,
                                           guint            rate);

void     craft_client_audio_init          (CraftClient     *self);
void     craft_client_audio_shutdown      (CraftClient     *self);
void     craft_client_audio_play          (CraftClient     *self,
                                           CraftSound       sound,
                                           const gdouble   *pos);
void     craft_client_audio_block_changed (CraftClient     *self,
                                           gint             x,
                                           gint             y,
                                           gint             z,
                                           guint16          old_id,
                                           guint16          new_id);
void     craft_client_audio_state_changed (CraftClient     *self,
                                           gint             x,
                                           gint             y,
                                           gint             z,
                                           guint16          id,
                                           guint16          old_state,
                                           guint16          new_state);
void     craft_client_audio_window_opened (CraftClient     *self,
                                           const gchar     *kind);
void     craft_client_audio_inventory_changed (CraftClient *self);
void     craft_client_audio_update        (CraftClient     *self,
                                           gdouble          dt);
gchar   *craft_client_audio_describe      (CraftClient     *self);
void     craft_client_audio_splash        (CraftClient     *self,
                                           guint16          fluid,
                                           gfloat           strength,
                                           const gdouble   *pos);

/* craft-client-splash.c */
void     craft_client_entity_free         (gpointer         data);
void     craft_client_entity_place        (CraftClient             *self,
                                           const CraftClientEntity *e,
                                           gdouble                  f,
                                           gdouble                 *out);
void     craft_client_gore_reset          (CraftClient     *self);
void     craft_client_gore_hit            (CraftClient     *self,
                                           GVariant        *body);
gboolean craft_client_gore_gone           (CraftClient       *self,
                                           CraftClientEntity *e);
void     craft_client_gore_body           (CraftClient       *self,
                                           CraftClientEntity *body);
void     craft_client_gore_frame          (CraftClient     *self,
                                           gdouble          dt);
void     craft_client_gore_draw           (CraftClient     *self);
void     craft_client_gore_count          (CraftClient     *self,
                                           guint           *drops,
                                           guint           *stains,
                                           guint           *fallen);
gboolean craft_client_rv_to_world         (CraftClient     *self,
                                           guint            id,
                                           const gdouble   *at,
                                           gdouble         *out);
guint    craft_client_rv_train            (CraftClient     *self);
void     craft_client_trains_on_foot      (CraftClient     *self);
guint    craft_client_train_lights        (CraftClient     *self,
                                           guint            train);
guint    craft_client_train_switch        (CraftClient     *self,
                                           guint            lights,
                                           gboolean         turned);
typedef void (*CraftClientLampFunc)(const gdouble *pos,
                                    gdouble        heading,
                                    gdouble        tilt,
                                    guint          which,
                                    gpointer       user_data);
void     craft_client_trains_lamps        (CraftClient         *self,
                                           CraftClientLampFunc  func,
                                           gpointer             user_data);
void     craft_client_splash_init         (CraftClient     *self);
void     craft_client_splash_shutdown     (CraftClient     *self);
void     craft_client_splash_reset        (CraftClient     *self);
void     craft_client_splash_frame        (CraftClient     *self,
                                           const gdouble   *eye,
                                           gfloat           daylight);
void     craft_client_splash_draw         (CraftClient     *self);
void     craft_client_weather_init        (CraftClient     *self);
void     craft_client_vehicles_init       (CraftClient     *self);
void     craft_client_vehicles_shutdown   (CraftClient     *self);
void     craft_client_vehicles_reset      (CraftClient     *self);
const CraftVehicleSpec *craft_client_vehicle_spec (CraftClient       *self,
                                           CraftClientEntity *e);
void     craft_client_vehicles_packet     (CraftClient     *self,
                                           CraftPacketType  type,
                                           GVariant        *body);
void     craft_client_vehicles_interact   (CraftClient     *self,
                                           guint            id);
gboolean craft_client_vehicles_update     (CraftClient     *self,
                                           gdouble          dt);
gboolean craft_client_draw_vehicle        (CraftClient       *self,
                                           CraftClientEntity *e,
                                           Vector3            p);
gchar   *craft_client_vehicles_hud        (CraftClient     *self);
void     craft_client_rv_data             (CraftClient     *self,
                                           guint            id,
                                           GVariant        *extra);
void     craft_client_rv_forget           (CraftClient     *self,
                                           guint            id);
void     craft_client_rv_reset            (CraftClient     *self);
void     craft_client_rv_frame            (CraftClient     *self,
                                           gboolean         on_foot);
void     craft_client_rv_move             (CraftClient     *self,
                                           const gdouble   *motion,
                                           LrgVoxelMoveD   *out);
gboolean craft_client_rv_aim              (CraftClient     *self,
                                           const gdouble   *eye,
                                           const gdouble   *dir,
                                           gdouble          max_distance,
                                           LrgVoxelRayHit  *out_hit,
                                           guint           *out_id);
void     craft_client_rv_set_block        (CraftClient     *self,
                                           guint            id,
                                           gint             x,
                                           gint             y,
                                           gint             z,
                                           guint16          block,
                                           guint16          state);
guint16  craft_client_rv_voxel            (CraftClient     *self,
                                           const gdouble   *at);
gboolean craft_client_rv_find             (CraftClient     *self,
                                           const gchar     *what,
                                           gdouble          radius,
                                           guint           *out_id,
                                           gint            *cell);
gboolean craft_client_rv_middle           (CraftClient     *self,
                                           guint            id,
                                           const gint      *cell,
                                           gdouble         *at);
gboolean craft_client_rv_blocks           (CraftClient     *self,
                                           const gdouble   *from,
                                           const gdouble   *dir,
                                           gdouble          distance);
void     craft_client_rv_foreach          (CraftClient     *self,
                                           void           (*func) (CraftClient  *self,
                                                                   LrgVoxelGrid *grid,
                                                                   gpointer      data),
                                           gpointer         data);
void     craft_client_rv_gather           (CraftClient     *self);
void     craft_client_rv_draw             (CraftClient     *self,
                                           gboolean         transparent);
gboolean craft_client_rv_is_camper        (CraftClient     *self,
                                           guint            id);
gboolean craft_client_rv_hides            (CraftClient     *self,
                                           const gdouble   *from,
                                           const gdouble   *dir,
                                           gdouble          distance);
gboolean craft_client_rv_indoors          (CraftClient     *self);
guint    craft_client_move_steps          (gdouble          dt);
void     craft_client_place_cell          (LrgVoxelWorld         *world,
                                           LrgVoxelBlockRegistry *registry,
                                           const gdouble         *eye,
                                           const gdouble         *dir,
                                           const LrgVoxelRayHit  *hit,
                                           gint                  *out);
gboolean craft_client_rv_car              (CraftClient     *self,
                                           guint            id,
                                           guint           *train,
                                           guint           *car,
                                           gboolean        *below);
gboolean        craft_client_rv_car_side       (CraftClient        *self,
                                                guint               train,
                                                guint               car,
                                                const gdouble      *from,
                                                gdouble            *at);
gboolean craft_client_rv_has_car          (CraftClient     *self,
                                           guint            train,
                                           guint            car,
                                           gboolean        *inside);
gchar   *craft_client_rv_hud              (CraftClient     *self);
gboolean craft_client_rv_nearest_climate  (CraftClient     *self,
                                           gdouble          range,
                                           gdouble         *out_pos);
void     craft_client_quests_packet       (CraftClient     *self,
                                           GVariant        *body);
void     craft_client_quests_reset        (CraftClient     *self);
void     craft_client_guide_packet (CraftClient *self,
                                    GVariant    *body);
void     craft_client_guide_reset  (CraftClient *self);

/* craft-client-board.c: the job board's window (0.78) */
gint     craft_look_wrapped         (CraftClient *self, const gchar *text, gint x, gint y, gint w, gint size, Color color);
void     craft_client_choices_packet (CraftClient *self,
                                      GVariant    *body);
void     craft_client_choices_close (CraftClient *self);
void     craft_client_choices_input (CraftClient *self);
void     craft_client_choices_draw  (CraftClient *self,
                                     gint         scale);
void     craft_client_board_packet (CraftClient *self,
                                    GVariant    *body);
void     craft_client_board_reset  (CraftClient *self);
void     craft_client_board_input  (CraftClient *self);
void     craft_client_board_draw   (CraftClient *self,
                                    gint         scale);
const gchar *craft_client_bearing (CraftClient *self,
                                    gdouble      dx,
                                    gdouble      dz);
gchar   *craft_client_guide_text   (CraftClient *self,
                                    const gchar *text);
gboolean craft_client_guide_active (CraftClient *self);
void     craft_client_guide_hud    (CraftClient *self,
                                    gint         scale);
void     craft_client_party_packet        (CraftClient     *self,
                                           GVariant        *body);
void     craft_client_party_reset         (CraftClient     *self);
gboolean craft_client_party_has           (CraftClient     *self,
                                           const gchar     *name);
void     craft_client_party_mark          (CraftClient     *self);
void     craft_client_party_hud           (CraftClient     *self,
                                           gint             scale);
void     craft_client_quests_hud          (CraftClient     *self,
                                           gint             scale);
void     craft_client_audio_set_engine    (CraftClient     *self,
                                           const gchar     *loop,
                                           gfloat           gain,
                                           gfloat           pitch);
void     craft_client_picture_configure   (CraftClient     *self);
const gchar *craft_client_picture_preset (const gchar *quality, LrgControllerFamily host);
void     craft_client_picture_begin       (CraftClient     *self,
                                           const gdouble   *eye);
void     craft_client_picture_end         (CraftClient     *self);
gboolean craft_client_picture_glows       (CraftClient     *self);
gboolean craft_client_glow_shader (CraftClient *self, gfloat gain, Shader *out);
void     craft_client_glow_begin          (CraftClient     *self,
                                           gfloat           gain);
void     craft_client_glow_end            (CraftClient     *self);
void     craft_client_picture_draw_sun    (CraftClient     *self,
                                           const gfloat    *eye);
gchar   *craft_client_picture_describe    (CraftClient     *self);
void     craft_client_picture_shutdown    (CraftClient     *self);
gboolean craft_client_picture_ready       (CraftClient     *self);
LrgPostProcessor *craft_client_picture_new_chain (CraftClient *self);
void     craft_client_picture_set_glows   (CraftClient     *self,
                                           gboolean         glows);
void     craft_client_wet_configure       (CraftClient     *self,
                                           gboolean         on,
                                           gboolean         ripples,
                                           gboolean         mirror);
void     craft_client_wet_frame           (CraftClient     *self,
                                           const gdouble   *eye,
                                           gfloat           rain,
                                           gfloat           dt);
void     craft_client_wet_reset           (CraftClient     *self);
gchar   *craft_client_wet_describe        (CraftClient     *self);
void     craft_client_weather_shutdown    (CraftClient     *self);
void     craft_client_weather_reset       (CraftClient     *self);
void     craft_client_weather_packet      (CraftClient     *self,
                                           CraftPacketType  type,
                                           GVariant        *body);
void     craft_client_weather_sky         (CraftClient     *self,
                                           GrlColor        *horizon,
                                           GrlColor        *ambient,
                                           gfloat          *day);
void     craft_client_weather_frame       (CraftClient     *self,
                                           const gdouble   *eye,
                                           gfloat           daylight);
void     craft_client_weather_draw        (CraftClient     *self);
gchar   *craft_client_weather_describe    (CraftClient     *self);
GPtrArray *craft_client_audio_list_files (void);
void     craft_client_audio_set_weather   (CraftClient     *self,
                                           gfloat           rain,
                                           gfloat           wind,
                                           gfloat           blizzard,
                                           gfloat           heat,
                                           gfloat           roof);
void     craft_client_audio_thunder       (CraftClient     *self,
                                           gdouble          distance,
                                           gfloat           pan);
gchar   *craft_client_splash_describe     (CraftClient     *self);
void     craft_client_splash_player       (CraftClient               *self,
                                           gdouble                    was_fraction,
                                           const LrgVoxelFluidSample *wet,
                                           gdouble                    dt);
void     craft_client_splash_entity       (CraftClient       *self,
                                           CraftClientEntity *e);

/* craft-client-photo.c (0.88): what the other files ask of photo mode.  Each
 * has an answer while it is closed as well */
typedef void (*CraftClientSceneFunc)   (CraftClient     *self,
                                        gpointer         data);
void     craft_client_photo_enter      (CraftClient     *self);
void     craft_client_photo_leave      (CraftClient     *self,
                                        const gchar     *why);
void     craft_client_photo_update     (CraftClient     *self,
                                        gdouble          dt);
void     craft_client_photo_run        (CraftClient     *self,
                                        const gchar     *words);
gboolean craft_client_photo_eye        (CraftClient     *self,
                                        gdouble         *eye,
                                        gdouble         *dir);
void     craft_client_photo_lens       (CraftClient     *self,
                                        gfloat          *up,
                                        gfloat          *fov,
                                        gfloat          *aspect);
gdouble  craft_client_photo_zoom       (CraftClient     *self);
gdouble  craft_client_photo_hour       (CraftClient     *self,
                                        gdouble          hour);
gboolean craft_client_photo_sees_player (CraftClient    *self);
gboolean craft_client_photo_outside    (CraftClient     *self);
/* craft-client-chase.c (0.121) */
gboolean craft_client_chase_active     (CraftClient     *self);
gboolean craft_client_chase_eye        (CraftClient     *self,
                                        gdouble         *eye,
                                        gdouble         *dir);
void     craft_client_chase_frame      (CraftClient     *self,
                                        gdouble          dt,
                                        gboolean         keys);
gboolean craft_client_chase_scroll     (CraftClient     *self,
                                        gdouble          by);
gboolean craft_client_rv_settle        (CraftClient     *self,
                                        const gdouble   *near_,
                                        gdouble         *at);
gboolean craft_client_rv_in_car        (CraftClient     *self);
gboolean craft_client_photo_wants_pointer (CraftClient  *self);
gboolean craft_client_photo_pauses     (CraftClient     *self);
gboolean craft_client_photo_busy       (CraftClient     *self);
gboolean craft_client_photo_taking     (CraftClient     *self);
void     craft_client_photo_forget_target (CraftClient  *self);
void     craft_client_photo_draw_panel (CraftClient     *self,
                                        gint             scale);
void     craft_client_photo_lend       (CraftClient     *self,
                                        gboolean         show_player);
const gchar *craft_client_photo_broken (CraftClient     *self);
/* driving the client from outside (0.97, craft-control*.c) */
gint     craft_client_key_code         (const gchar        *name);
CraftControl *craft_control_new        (CraftClient        *client);
void     craft_control_free            (CraftControl       *self);
gboolean craft_control_listen          (CraftControl       *self,
                                        const gchar        *name,
                                        GError            **error);
void     craft_control_frame           (CraftControl       *self,
                                        gdouble             dt);
void     craft_control_said            (CraftControl       *self,
                                        const gchar        *text);
gboolean craft_control_blind        (CraftControl    *self);
void     craft_control_drawn           (CraftControl       *self);

/* craft-client-hands.c (0.95) */
void     craft_client_hands_clear      (CraftClient        *self);
gboolean craft_client_hands_light      (const CraftItemDef *def,
                                        guint              *glow,
                                        guint              *beam);
void     craft_client_hands_update     (CraftClient        *self,
                                        gdouble             dt);
void     craft_client_hands_swing      (CraftClient        *self,
                                        gboolean            offhand);
void     craft_client_hands_draw       (CraftClient        *self);
void     craft_client_hands_draw_player(CraftClient        *self,
                                        const gdouble      *feet,
                                        gdouble             yaw,
                                        const guint16      *held);
const CraftItemDef *craft_client_offhand (CraftClient      *self);
gboolean craft_client_offhand_acts     (CraftClient        *self);

/* craft-client-cutscene.c (0.89) */
void     craft_client_cutscene_asked   (CraftClient     *self);
void     craft_client_cutscene_packet  (CraftClient     *self,
                                        GVariant        *body);
void     craft_client_cutscene_configure (CraftClient   *self);
void     craft_client_cutscene_input   (CraftClient     *self);
gboolean craft_client_cutscene_skipped (CraftClient     *self);
void     craft_client_cutscene_update  (CraftClient     *self);
void     craft_client_cutscene_stop    (CraftClient     *self);
void     craft_client_cutscene_reset   (CraftClient     *self);
void     craft_client_cutscene_free    (CraftClient     *self);
gboolean craft_client_cutscene_playing (CraftClient     *self);
gdouble  craft_client_cutscene_lights  (CraftClient     *self,
                                        gdouble         *at);
gfloat   craft_client_cutscene_gain    (CraftClient     *self);
void     craft_client_cutscene_draw    (CraftClient     *self,
                                        gint             scale);
guint    craft_client_cutscene_shot    (CraftClient     *self);
guint    craft_client_claims_at        (CraftClient     *self,
                                        gint             x,
                                        gint             z);
/* craft-client-photo-shot.c */
void     craft_client_photo_draw       (CraftClient     *self,
                                        CraftClientSceneFunc scene,
                                        gpointer         data);
void     craft_client_photo_projection (CraftClient     *self);
void     craft_client_photo_files_wait (CraftClient     *self);
/* craft-client-photo-trace.c */
void     craft_client_trace_cancel     (CraftClient     *self);
void     craft_client_trace_finish     (CraftClient     *self);
void     craft_client_trace_set_light  (CraftClient     *self,
                                        const GrlVector3 *to_sun,
                                        const GrlColor  *sun,
                                        const GrlColor  *ambient,
                                        const GrlColor  *horizon,
                                        gfloat           fog);
void     craft_client_trace_add_cube   (CraftClient     *self,
                                        Vector3          centre,
                                        gfloat           width,
                                        gfloat           height,
                                        gfloat           length,
                                        Color            color);
void     craft_client_trace_add_model  (CraftClient     *self,
                                        const Model     *model,
                                        Vector3          at,
                                        gfloat           degrees,
                                        Vector3          scale,
                                        Color            color);
void     craft_client_trace_add_beam   (CraftClient     *self,
                                        const gdouble   *pos,
                                        const GrlVector3 *dir,
                                        gfloat           radius,
                                        gfloat           inner,
                                        gfloat           outer,
                                        gfloat           intensity);

/* craft-client.c */
void     craft_client_send             (CraftClient     *self,
                                     CraftPacket     *packet);
gchar   *craft_client_saves_dir        (CraftClient     *self);
gboolean craft_client_world_paused     (CraftClient     *self);
gchar   *craft_client_screenshots_dir  (CraftClient     *self);
void     craft_client_request_world    (CraftClient          *self,
                                        const gchar          *folder,
                                        const CraftLevelInfo *new_level);
void     craft_client_request_leave    (CraftClient     *self);
void     craft_client_request_rejoin   (CraftClient     *self);
void     craft_client_apply_settings   (CraftClient     *self);
void     craft_client_save_settings    (CraftClient     *self);

/* craft-client-menu.c */
CraftClientMenu *craft_client_menu_new (void);
void     craft_client_menu_free        (CraftClientMenu *menu);
void     craft_client_menu_open        (CraftClient     *self,
                                        CraftMenuScreen  screen);
CraftMenuScreen craft_client_menu_get_screen (CraftClient *self);
void     craft_client_menu_draw        (CraftClient     *self);
gint     craft_client_gui_scale        (CraftClient     *self);

/* craft-client-player.c */
void     craft_client_load_keys        (CraftClient     *self);
const gchar *craft_client_key_option   (CraftKey         key);
gchar   *craft_client_key_name         (gint             code);
gint     craft_client_poll_binding     (void);
gboolean craft_client_key_down         (CraftClient     *self,
                                     CraftKey         key);
gboolean craft_client_key_pressed      (CraftClient     *self,
                                     CraftKey         key);
gboolean craft_client_key_held         (CraftClient     *self,
                                     CraftKey         key);
gboolean craft_client_key_hit          (CraftClient     *self,
                                     CraftKey         key);
void     craft_client_player_eye       (CraftClient     *self,
                                     gdouble      *eye,
                                     gdouble      *dir);
void     craft_client_update_player    (CraftClient     *self,
                                     gdouble       dt);
void     craft_client_eye              (CraftClient     *self,
                                     gdouble      *eye,
                                     gdouble      *dir);
void     craft_client_set_selected     (CraftClient     *self,
                                     guint         slot);
const CraftItemDef *craft_client_held  (CraftClient     *self);

/* craft-client-look.c (0.97) */
typedef enum
{
	CRAFT_LOOK_HEART,
	CRAFT_LOOK_FOOD,
	CRAFT_LOOK_DROP,
	CRAFT_LOOK_BUBBLE,
	CRAFT_LOOK_N_SYMBOLS
} CraftLookSymbol;

const gchar *craft_client_item_label (CraftClient *self, guint16 item);
gchar   *craft_client_pretty        (CraftClient *self, const gchar *text);
gint     craft_client_window_scale  (CraftClient *self, gint w, gint h);
void     craft_look_panel           (gint x, gint y, gint w, gint h, gint scale);
void     craft_look_slot            (gint x, gint y, gint w, gint h, gint scale);
void     craft_look_ghost           (CraftClient *self, const gchar *name, gint x, gint y, gint size);
void     craft_look_symbol          (CraftLookSymbol symbol, gint x, gint y, gint scale, gdouble full, Color color);
gboolean craft_look_block           (CraftClient *self, guint16 block, gint x, gint y, gint size);
void     craft_client_tooltip       (CraftClient *self, const CraftItemStack *st, const gchar *more);
void     craft_client_tooltip_draw  (CraftClient *self, gint scale);
const gchar *craft_client_use_word (CraftClient *self, const CraftItemDef *def);
void         craft_client_use_hovered (CraftClient *self, guint slot);
gint     craft_client_grid_scale    (CraftClient *self, gint *cell);
void     craft_client_hands_draw_item (CraftClient *self, const CraftItemDef *def, const gdouble *at, gfloat turn, gfloat size);

/* craft-client-hud.c */
void     craft_client_computer_input (CraftClient     *self);
void     craft_client_emit_draw_hud (CraftClient     *self,
                                     gint             scale);
void     craft_client_draw_inventory (CraftClient     *self);
void     craft_client_draw_entities  (CraftClient     *self);
void     craft_client_assets_load    (CraftClient     *self);
void     craft_client_assets_unload  (CraftClient     *self);
void     craft_client_draw_stack_icon (CraftClient          *self,
                                      const CraftItemStack *st,
                                      gint                  x,
                                      gint                  y,
                                      gint                  size);
gboolean craft_client_draw_item_art  (CraftClient        *self,
                                      const CraftItemDef *def,
                                      gint                x,
                                      gint                y,
                                      gint                size);
void     craft_client_creature_size  (const gchar       *kind,
                                      gdouble           *hw,
                                      gdouble           *h);
gboolean craft_client_draw_lying     (CraftClient       *self,
                                      CraftClientEntity *e,
                                      Vector3            feet);
void     craft_client_person_moved   (CraftClientEntity *body,
                                      const gdouble     *pos,
                                      gdouble            yaw);
void     craft_client_draw_person    (CraftClient       *self,
                                      CraftClientEntity *body,
                                      const gchar       *name,
                                      gboolean           seated,
                                      gdouble           *at);
gboolean craft_client_draw_mob       (CraftClient       *self,
                                      CraftClientEntity *e,
                                      Vector3            feet);
void     craft_client_draw_hud         (CraftClient     *self);
void     craft_client_add_chat         (CraftClient     *self,
                                     const gchar  *text);
void     craft_client_handle_chat_input(CraftClient     *self);

/* craft-client-wires.c: overhead wires between utility poles (0.36) */
void     craft_client_wires_packet  (CraftClient *self,
                                     GVariant    *body);
void     craft_client_wires_reset   (CraftClient *self);
void     craft_client_research_load     (CraftClient *self);
void     craft_client_research_packet   (CraftClient *self,
                                         GVariant    *body);
void     craft_client_research_free     (CraftClient *self);
void     craft_client_boss_bar          (CraftClient *self,
                                         gint         scale);
void     craft_client_draw_lander_flame (CraftClient      *self,
                                         CraftClientEntity *e,
                                         Vector3           p,
                                         gfloat            age);
void     craft_client_draw_rocket_exhaust (CraftClient *self,
                                           Vector3      p,
                                           gfloat       age);
void     craft_client_research_draw     (CraftClient *self,
                                         gint         scale);
/* craft-client-recipes.c: the recipe book and tracker (0.45) */
void     craft_client_recipes_init      (CraftClient *self);
void     craft_client_recipes_packet    (CraftClient *self,
                                         GVariant    *body);
void     craft_client_recipes_free      (CraftClient *self);
void     craft_client_recipes_shutdown  (CraftClient *self);
void     craft_client_recipes_open      (CraftClient *self,
                                         const gchar *name);
void     craft_client_recipes_input     (CraftClient *self);
void     craft_client_recipes_draw      (CraftClient *self,
                                         gint         scale);
void     craft_client_recipes_fill      (CraftClient            *self,
                                         const CraftRecipeEntry *e,
                                         gboolean                all);
void     craft_client_recipes_save_tracked (CraftClient *self);
void     craft_client_recipes_load_tracked (CraftClient *self);
/* craft-client-weather.c: smog (0.47) */
/* craft-client-pad.c (0.51): gamepads */
gboolean     craft_ui_pad_edge             (CraftPadNav  nav);
gboolean     craft_ui_pad_fired            (CraftPadNav  nav);
CraftPad    *craft_pad_new                 (LrgInput    *input,
                                            CraftConfig *config);
void         craft_pad_free                (CraftPad    *self);
void         craft_pad_set_steam           (CraftPad    *self,
                                            LrgInputSteamController *steam);
void         craft_pad_look                (CraftPad    *self,
                                            gdouble     *yaw,
                                            gdouble     *pitch);
gboolean     craft_pad_has_gyro            (CraftPad    *self);
void         craft_pad_set_role            (CraftPad    *self,
                                            CraftKey     key,
                                            const gchar *role);
gboolean     craft_pad_poll                (CraftPad    *self);
gboolean     craft_pad_connected           (CraftPad    *self);
LrgControllerFamily craft_pad_family       (CraftPad    *self);
gboolean     craft_pad_down                (CraftPad    *self,
                                            CraftKey     key);
gboolean     craft_pad_same                (CraftPad    *self,
                                            CraftKey     a,
                                            CraftKey     b);
gboolean     craft_pad_pressed             (CraftPad    *self,
                                            CraftKey     key);
void         craft_pad_stick               (CraftPad    *self,
                                            gboolean     right,
                                            gdouble     *x,
                                            gdouble     *y);
gint         craft_pad_hotbar              (CraftPad    *self);
gboolean     craft_pad_menu_pressed        (CraftPad    *self);
const gchar *craft_pad_glyph               (CraftPad    *self,
                                            CraftKey     key);
void         craft_pad_rumble              (CraftPad    *self,
                                            gdouble      strong,
                                            gdouble      weak,
                                            guint        ms);
gchar       *craft_pad_describe            (CraftPad    *self);
gboolean     craft_pad_nav_down            (CraftPad    *self,
                                            CraftPadNav  nav);
const gchar *craft_pad_option              (CraftKey     key);
const gchar *craft_pad_get_role            (CraftPad    *self,
                                            CraftKey     key);
const gchar *craft_pad_role_label          (CraftPad    *self,
                                            const gchar *role);
void         craft_pad_load_roles          (CraftPad    *self,
                                            CraftConfig *config);
void         craft_pad_capture_begin       (CraftPad    *self);
const gchar *craft_pad_capture             (CraftPad    *self);
void         craft_pad_set_deadzone        (CraftPad    *self,
                                            gdouble      deadzone);

/* craft-client-ui.c (0.70): the menus' and windows' input */
void     craft_ui_reset           (void);
void     craft_ui_begin           (CraftPad *pad,
                                   gboolean  active,
                                   gint      width,
                                   gint      height,
                                   gdouble   dt);
gboolean craft_ui_takes_pad       (void);
gboolean craft_ui_pad_mode        (void);
void     craft_ui_set_capture     (gboolean capture);
void     craft_ui_snap            (void);
void     craft_ui_target          (Rectangle r);
void     craft_ui_target_in       (Rectangle r,
                                   Rectangle clip);
Vector2  craft_ui_mouse           (void);
Vector2  craft_ui_delta           (void);
void     craft_ui_warp            (gfloat x,
                                   gfloat y);
gboolean craft_ui_pressed         (gint button);
gboolean craft_ui_down            (gint button);
gboolean craft_ui_shift           (void);
gfloat   craft_ui_wheel           (void);
gfloat   craft_ui_take_scroll     (void);
gint     craft_ui_tab             (void);
gboolean craft_ui_nav_pressed     (CraftPadNav nav);
gboolean craft_ui_key_pressed     (gint key);
gboolean craft_ui_has_text        (void);
gint     craft_ui_char            (void);
void     craft_ui_text            (const gchar *text,
                                   gboolean     open);
void     craft_ui_keyboard_show   (void);
gint     craft_ui_keyboard_height (void);
void     craft_ui_draw            (CraftPad *pad,
                                   gboolean  window,
                                   gboolean  slots);

/* craft-client-trains.c (0.48) */
void     craft_client_trains_init       (CraftClient *self);
void     craft_client_trains_shutdown   (CraftClient *self);
void     craft_client_trains_reset      (CraftClient *self);
CraftModHost *craft_client_new_server_mods(CraftClient *self);
gchar   *craft_client_trains_set_mods   (CraftClient *self,
                                         GVariant    *stock);
void     craft_client_trains_packet     (CraftClient *self,
                                         CraftPacketType type,
                                         GVariant    *body);
gboolean craft_client_trains_update     (CraftClient *self,
                                         gdouble      dt);
void     craft_client_trains_draw       (CraftClient *self);
void     craft_client_trains_draw_track (CraftClient *self);
gboolean craft_client_trains_aim        (CraftClient *self,
                                         const gdouble *eye,
                                         const gdouble *dir,
                                         gdouble      reach,
                                         guint       *train,
                                         guint       *car);
typedef void (*CraftClientCarFunc)(guint                    train,
                                   guint                    car,
                                   const CraftRollingStock *kind,
                                   const gdouble           *pos,
                                   gdouble                  yaw,
                                   gdouble                  speed,
                                   gpointer                 user_data);
void     craft_client_trains_foreach      (CraftClient        *self,
                                           CraftClientCarFunc  func,
                                           gpointer            user_data);
void     craft_client_trains_frame      (void);
gboolean craft_client_trains_car_pose   (CraftClient *self,
                                         guint        train,
                                         guint        car,
                                         gdouble     *pos,
                                         gdouble     *yaw);
gchar   *craft_client_trains_hud        (CraftClient *self);

void     craft_client_radiation_frame   (CraftClient *self,
                                         gdouble      dt);
void     craft_client_horde_hud         (CraftClient *self,
                                         gint         scale);
void     craft_client_oxygen_hud        (CraftClient *self,
                                         gint         scale);
void     craft_client_grid_packet       (CraftClient *self,
                                         GVariant    *body);
void     craft_client_bodies_packet     (CraftClient *self,
                                         GVariant    *body);
void     craft_client_grid_draw         (CraftClient *self,
                                         gint        *right);
void     craft_client_bodies_hud        (CraftClient *self,
                                         gint         scale);
void     craft_client_grid_reset        (CraftClient *self);
void     craft_client_needs_hud         (CraftClient *self,
                                         gint         x0,
                                         gint         total,
                                         gint         bar_y,
                                         gint         scale);
void     craft_client_moon_draw_earth   (CraftClient *self);
/* craft-client-ship.c (0.79): what is outside the ship, and its gauges */
void     craft_client_ship_state        (CraftClient *self,
                                         GVariant    *body);
void     craft_client_ship_draw_sky     (CraftClient *self);
void     craft_client_ship_hud          (CraftClient *self,
                                         gint         scale);
void     craft_client_radiation_hud     (CraftClient *self,
                                         gint         scale);
void     craft_client_smog_frame        (CraftClient *self,
                                         gdouble      dt);
void     craft_client_smog_hud          (CraftClient *self,
                                         gint         scale);
void     craft_client_claims_packet     (CraftClient *self,
                                         GVariant    *body);
void     craft_client_claims_free       (CraftClient *self);
void     craft_client_claims_draw       (CraftClient *self);
void     craft_client_plan_packet       (CraftClient *self,
                                         GVariant    *body);
void     craft_client_plan_draw         (CraftClient *self);
void     craft_client_claims_hud        (CraftClient *self,
                                         gint         scale);
void     craft_client_combat_load       (CraftClient *self);
gboolean craft_client_combat_update     (CraftClient *self,
                                         gdouble      dt);
gdouble  craft_client_combat_reach      (CraftClient *self);
gboolean craft_client_gun_jammed        (CraftClient *self);
void     craft_client_combat_hud        (CraftClient *self,
                                         gint         scale);
void     craft_client_draw_projectile   (CraftClient       *self,
                                         CraftClientEntity *e,
                                         const gdouble     *at);
/* racks (0.83, craft-client-racks.c) */
const CraftRackSpec *craft_client_racks_spec (CraftClient *self,
                                              guint16      id);
void     craft_client_racks_hide_blocks      (CraftClient *self);
void     craft_client_racks_packet           (CraftClient *self,
                                              GVariant    *body);
guint craft_client_racks_busy (CraftClient *self, gdouble range, gdouble *where);
void     craft_client_racks_draw             (CraftClient *self);
const CraftRackSpec *craft_client_racks_aim  (CraftClient *self,
                                              gint        *base,
                                              gint        *unit);
gboolean craft_client_racks_use              (CraftClient *self);
void     craft_client_racks_draw_ghost       (CraftClient *self);
gchar   *craft_client_racks_hint             (CraftClient *self);
gint     craft_client_racks_window_width     (CraftClient *self,
                                              gint         scale);
gint     craft_client_racks_window_picture   (CraftClient *self,
                                              gint         x,
                                              gint         scale);
void     craft_client_racks_window_panel     (CraftClient *self,
                                              gint         x,
                                              gint         y,
                                              gint         w,
                                              gint         scale);
void     craft_client_racks_reset            (CraftClient *self);
void     craft_client_racks_shutdown         (CraftClient *self);
void     craft_client_monitors_packet   (CraftClient *self,
                                         GVariant    *body);
void     craft_client_monitors_update   (CraftClient *self);
void     craft_client_monitors_draw     (CraftClient *self);
void     craft_client_monitors_reset    (CraftClient *self);
void     craft_client_monitors_shutdown (CraftClient *self);
void     craft_client_audio_play_named  (CraftClient   *self,
                                         const gchar   *name,
                                         const gdouble *pos,
                                         gdouble        pitch);
void     craft_client_wires_shutdown(CraftClient *self);
void     craft_client_wires_draw    (CraftClient *self);

/* craft-client-floodlights.c: beams (0.33) */
void     craft_client_floodlights_frame(CraftClient   *self,
                                        const gdouble *eye);
void     craft_client_floodlights_clear(CraftClient *self);
void     craft_client_entity_apply_data(CraftClientEntity *e,
                                        GVariant          *extra);

/* craft-client-palette.c: the look (client.graphics.palette, 0.32) */
void     craft_client_palette_update(CraftClient *self);
void     craft_client_palette_sky(CraftClient *self);
void     craft_client_palette_ambient(CraftClient    *self,
                                      const GrlColor *zenith,
                                      const GrlColor *horizon,
                                      gfloat          day,
                                      GrlColor       *out);
void     craft_client_palette_deep(CraftClient *self,
                                   GrlColor    *zenith,
                                   GrlColor    *horizon,
                                   GrlColor    *ambient);
gfloat   craft_client_palette_min_light(CraftClient *self,
                                        gboolean     deep);
gfloat   craft_client_palette_ao_strength(CraftClient *self);
gchar   *craft_client_palette_graded_file (CraftClient     *self,
                                           const gchar     *path,
                                           const gchar     *base);
gchar   *craft_client_palette_graded_path(CraftClient *self,
                                          const gchar *relative);

G_END_DECLS

#endif /* CRAFT_CLIENT_PRIVATE_H */
