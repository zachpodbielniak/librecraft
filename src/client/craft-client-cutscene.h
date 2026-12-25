/* craft-client-cutscene.h - the cutscene player's own (0.89)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Private: craft-client-cutscene.c and its tests.  Everything here is the
 * main thread's.
 */

#ifndef CRAFT_CLIENT_CUTSCENE_H
#define CRAFT_CLIENT_CUTSCENE_H

#include "craft-client-private.h"

G_BEGIN_DECLS

/* how a shot is filmed here */
typedef struct
{
	LrgCameraPath          *path;      /* (owned) (nullable) from the anchor: right, up, ahead */
	gfloat                  length;
	const CraftCutsceneTry *way;       /* (borrowed from the scene) */
	guint                   turn_at;   /* of the scene's turns */
	gdouble                 turn;      /* degrees */
	gboolean                mirrored;
	gdouble                 open[3];   /* the point in the open it keeps a line to */
} CraftClientShotPlan;

struct _CraftClientCutscenes
{
	GHashTable          *table;        /* (owned) (nullable) name → CraftCutscene, read when the first comes */
	GPtrArray           *seen;         /* (element-type utf8) (owned) (nullable) */
	gint                 told;         /* what the server knows: 1 watches, -1 does not, 0 nothing */

	/* an event that waits for its moment */
	gchar               *wanted;       /* (owned) (nullable) the scene's name */
	guint                wanted_entity;
	gdouble              wanted_at[3];
	gdouble              wanted_yaw;
	gboolean             wanted_asked; /* /cutscene: whatever the settings say */
	gdouble              wanted_since; /* GetTime() */
	gdouble              try_until;    /* GetTime(): how long it may look for a way */
	gdouble              tried_at;     /* GetTime(): when it last looked for room */
	gdouble              asked_at;     /* GetTime(): when this player last asked for a scene */

	/* the scene that plays */
	CraftCutscene       *scene;        /* (owned) (nullable) */
	guint                entity;
	gdouble              entity_at[3]; /* where that is, or was last */
	gdouble              at[3];
	gdouble              yaw;
	gdouble              time;         /* seconds into it */
	gdouble              last;         /* GetTime() of that */
	guint                shot;
	CraftClientShotPlan  plan;
	guint                sound;        /* the next one */
	gboolean             stick_out;    /* the left stick was pushed last frame */
	guint                skipped_at;   /* the frame Escape skipped one in, + 1 */
	guint                began;        /* how many did (tests) */
	guint                ended;

	/* --cutscene */
	gchar               *script;       /* (owned) (nullable) the name; "": whichever comes */
	gdouble              script_at;    /* seconds into it; below 0: no matter */
	gboolean             script_sent;
	gdouble              script_since;
	gboolean             script_played;
	gboolean             script_done;
};

gboolean craft_client_cutscene_allows (CraftClient   *self,
                                       const gdouble *open,
                                       const gdouble *at);

G_END_DECLS

#endif /* CRAFT_CLIENT_CUTSCENE_H */
