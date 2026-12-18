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
#define CRAFT_CLIENT_PRIVATE_H

#include "librecraft-client.h"

#include <raylib.h>

G_BEGIN_DECLS

#define CRAFT_HOTBAR_SIZE (9)
#define CRAFT_CHAT_LINES  (64)

typedef enum
{
	CRAFT_CLIENT_CONNECTING,
	CRAFT_CLIENT_PLAYING,
	CRAFT_CLIENT_DISCONNECTED
} CraftClientState;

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
	CRAFT_N_KEYS
} CraftKey;

typedef struct
{
	guint   id;
	gchar  *name;
	gdouble pos[3];
	gdouble yaw;
	gdouble pitch;
} CraftRemotePlayer;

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
} CraftClientEntity;

/* a mob's model, loaded once (craft-client-assets.c) */
#define CRAFT_CLIENT_N_MOBS (3)

typedef struct
{
	gboolean        loaded;
	Model           model;
	ModelAnimation *anims;       /* (nullable) the walk cycle of a rigged model */
	gint            anim_count;
	gfloat          scale;       /* model units to blocks */
	gfloat          lift;        /* blocks from the model origin up to its feet */
} CraftClientMob;

struct _CraftClient
{
	GObject                 parent_instance;
	gdouble           origin[3];     /* this frame's render origin (camera-relative rendering) */

	CraftConfig               *config;       /* (owned) */
	CraftModHost              *mods;         /* (owned) (nullable) client-side mods */
	CraftClientState           state;
	gchar                  *status;       /* (owned) what the screen says while not playing */
	gchar                  *address;      /* (owned) (nullable) remote address */

	/* the connection, and the server when playing alone */
	CraftConnection           *conn;         /* (owned) (nullable) */
	CraftServer               *integrated;   /* (owned) (nullable) */
	GCancellable           *cancellable;  /* (owned) */
	GPtrArray              *pending_commands; /* (element-type utf8) sent once welcomed */

	/* the world as the server describes it */
	LrgVoxelBlockRegistry  *registry;     /* (owned) */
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
	gboolean                flying;
	gdouble                 last_jump_tap;
	gint64                  last_move_sent;
	gdouble                 sent_pos[3];
	gdouble                 attack_cooldown;
	guint                   selected;

	/* what the server says we have */
	CraftItemRegistry      *items;        /* (owned) */
	CraftMaterialTable     *materials;    /* (owned) break times for the dig progress */
	CraftItemStack          inv[36];
	CraftItemStack          grid[9];
	CraftItemStack          cursor;
	CraftItemStack          output;
	guint                   grid_size;
	gdouble                 health;
	gdouble                 food;
	gboolean                dead;
	GHashTable             *entities;     /* id → CraftClientEntity */
	gdouble                 shake;        /* seconds of explosion flash left */

	/* digging in survival */
	gboolean                digging;
	gint                    dig[3];
	gdouble                 dig_progress;

	/* the inventory screen */
	gboolean                inventory_open;
	gchar                  *container_kind;   /* (owned) (nullable) the open chest/furnace window */
	CraftItemStack          container[27];
	guint                   container_size;
	gdouble                 container_burn;   /* furnace fire left, 0..1 */
	gdouble                 container_cook;   /* furnace progress, 0..1 */
	GVariant               *container_props;  /* (owned) (nullable) a{sv}: bars and text of a machine window */
	guint                   palette_page;
	gboolean                has_target;
	LrgVoxelRayHit          target;

	/* input and interface */
	gint                    keys[CRAFT_N_KEYS];
	gdouble                 sensitivity;
	gboolean                invert_y;
	gboolean                paused;
	gboolean                debug;
	gboolean                chat_open;
	GString                *chat_input;
	GPtrArray              *chat;         /* (element-type CraftChatLine) */
	gboolean                cursor_locked;

	/* scripted screenshots (--screenshot) */
	gchar                  *shot_path;
	guint                   shot_settle;
	guint                   frames_playing;
	gboolean                view_forced;
	gboolean                quit;
	gint                    exit_status;
};

/* craft-client.c */
void     craft_client_send             (CraftClient     *self,
                                     CraftPacket     *packet);

/* craft-client-player.c */
void     craft_client_load_keys        (CraftClient     *self);
gboolean craft_client_key_down         (CraftClient     *self,
                                     CraftKey         key);
gboolean craft_client_key_pressed      (CraftClient     *self,
                                     CraftKey         key);
void     craft_client_update_player    (CraftClient     *self,
                                     gdouble       dt);
void     craft_client_eye              (CraftClient     *self,
                                     gdouble      *eye,
                                     gdouble      *dir);
void     craft_client_set_selected     (CraftClient     *self,
                                     guint         slot);
const CraftItemDef *craft_client_held  (CraftClient     *self);

/* craft-client-hud.c */
void     craft_client_computer_input (CraftClient     *self);
void     craft_client_emit_draw_hud (CraftClient     *self,
                                     gint             scale);
void     craft_client_draw_inventory (CraftClient     *self);
void     craft_client_draw_entities  (CraftClient     *self);
void     craft_client_assets_load    (CraftClient     *self);
void     craft_client_assets_unload  (CraftClient     *self);
gboolean craft_client_draw_item_art  (CraftClient        *self,
                                      const CraftItemDef *def,
                                      gint                x,
                                      gint                y,
                                      gint                size);
gboolean craft_client_draw_mob       (CraftClient       *self,
                                      CraftClientEntity *e,
                                      Vector3            feet);
void     craft_client_draw_hud         (CraftClient     *self);
void     craft_client_add_chat         (CraftClient     *self,
                                     const gchar  *text);
void     craft_client_handle_chat_input(CraftClient     *self);

G_END_DECLS

#endif /* CRAFT_CLIENT_PRIVATE_H */
