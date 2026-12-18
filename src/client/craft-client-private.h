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

struct _CraftClient
{
	GObject                 parent_instance;

	CraftConfig               *config;       /* (owned) */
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
	guint16                 hotbar[CRAFT_HOTBAR_SIZE];
	guint                   selected;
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

/* craft-client-hud.c */
void     craft_client_draw_hud         (CraftClient     *self);
void     craft_client_add_chat         (CraftClient     *self,
                                     const gchar  *text);
void     craft_client_handle_chat_input(CraftClient     *self);

G_END_DECLS

#endif /* CRAFT_CLIENT_PRIVATE_H */
