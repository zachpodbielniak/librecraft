/* lc-client-private.h - the client's internals shared by its source files
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Everything here belongs to the main (render) thread: raylib draws and
 * reads input there.  The connection is the only object other threads
 * touch (its reader/writer), and it is thread safe by contract.
 */

#ifndef LC_CLIENT_PRIVATE_H
#define LC_CLIENT_PRIVATE_H

#include "librecraft-client.h"

#include <raylib.h>

G_BEGIN_DECLS

#define LC_HOTBAR_SIZE (9)
#define LC_CHAT_LINES  (64)

typedef enum
{
	LC_CLIENT_CONNECTING,
	LC_CLIENT_PLAYING,
	LC_CLIENT_DISCONNECTED
} LcClientState;

/* the bindable actions, in the order of client.controls.keys */
typedef enum
{
	LC_KEY_FORWARD,
	LC_KEY_BACK,
	LC_KEY_LEFT,
	LC_KEY_RIGHT,
	LC_KEY_JUMP,
	LC_KEY_SNEAK,
	LC_KEY_SPRINT,
	LC_KEY_ATTACK,
	LC_KEY_USE,
	LC_KEY_PICK_BLOCK,
	LC_KEY_INVENTORY,
	LC_KEY_DROP,
	LC_KEY_CHAT,
	LC_KEY_COMMAND,
	LC_KEY_DEBUG,
	LC_KEY_SCREENSHOT,
	LC_KEY_FULLSCREEN,
	LC_N_KEYS
} LcKey;

typedef struct
{
	guint   id;
	gchar  *name;
	gdouble pos[3];
	gdouble yaw;
	gdouble pitch;
} LcRemotePlayer;

typedef struct
{
	gchar  *text;
	gint64  when;   /* monotonic us it arrived */
} LcChatLine;

struct _LcClient
{
	GObject                 parent_instance;

	LcConfig               *config;       /* (owned) */
	LcClientState           state;
	gchar                  *status;       /* (owned) what the screen says while not playing */
	gchar                  *address;      /* (owned) (nullable) remote address */

	/* the connection, and the server when playing alone */
	LcConnection           *conn;         /* (owned) (nullable) */
	LcServer               *integrated;   /* (owned) (nullable) */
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
	GHashTable             *players;      /* id → LcRemotePlayer */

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
	LcGameMode              mode;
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
	guint16                 hotbar[LC_HOTBAR_SIZE];
	guint                   selected;
	gboolean                has_target;
	LrgVoxelRayHit          target;

	/* input and interface */
	gint                    keys[LC_N_KEYS];
	gdouble                 sensitivity;
	gboolean                invert_y;
	gboolean                paused;
	gboolean                debug;
	gboolean                chat_open;
	GString                *chat_input;
	GPtrArray              *chat;         /* (element-type LcChatLine) */
	gboolean                cursor_locked;

	/* scripted screenshots (--screenshot) */
	gchar                  *shot_path;
	guint                   shot_settle;
	guint                   frames_playing;
	gboolean                view_forced;
	gboolean                quit;
	gint                    exit_status;
};

/* lc-client.c */
void     lc_client_send             (LcClient     *self,
                                     LcPacket     *packet);

/* lc-client-player.c */
void     lc_client_load_keys        (LcClient     *self);
gboolean lc_client_key_down         (LcClient     *self,
                                     LcKey         key);
gboolean lc_client_key_pressed      (LcClient     *self,
                                     LcKey         key);
void     lc_client_update_player    (LcClient     *self,
                                     gdouble       dt);
void     lc_client_eye              (LcClient     *self,
                                     gdouble      *eye,
                                     gdouble      *dir);

/* lc-client-hud.c */
void     lc_client_draw_hud         (LcClient     *self);
void     lc_client_add_chat         (LcClient     *self,
                                     const gchar  *text);
void     lc_client_handle_chat_input(LcClient     *self);

G_END_DECLS

#endif /* LC_CLIENT_PRIVATE_H */
