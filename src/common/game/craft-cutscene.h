/* craft-cutscene.h - a cutscene as data/cutscenes/NAME.yaml tells it (0.89)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_CUTSCENE_H
#define CRAFT_CUTSCENE_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <libregnum.h>

G_BEGIN_DECLS

/* how far from what a scene is about its camera may be, blocks */
#define CRAFT_CUTSCENE_FAR      (40.0)
/* the longest a scene may be, seconds */
#define CRAFT_CUTSCENE_LONGEST  (30.0)

/**
 * CraftCutsceneTry:
 * @path: (array length=n_points): the camera's way: right, up and ahead of
 *   the anchor for each point, blocks
 * @n_points: how many; one: it stands still
 * @at_entity: it looks at the entity the scene is about, not at the anchor
 * @follow: how much of the entity's way from the anchor it goes along with,
 *   first and last: 1 keeps the entity in the middle, less leaves the ground
 *   in the picture
 * @look: what it looks at, first and last: right, up, ahead of that
 * @fov: the view from top to bottom, degrees, first and last
 * @roll: degrees, first and last
 * @exposure: stops, first and last
 * @shake: how much it trembles, degrees, first and last
 * @lens: an f-number; 0: everything is sharp
 *
 * One way to film a shot.  A shot has several: the first whose whole path is
 * free is taken.
 */
typedef struct
{
	gfloat  *path;
	guint    n_points;
	gboolean at_entity;
	gdouble  follow[2];
	gdouble  look[2][3];
	gdouble  fov[2];
	gdouble  roll[2];
	gdouble  exposure[2];
	gdouble  shake[2];
	gdouble  lens;
} CraftCutsceneTry;

/**
 * CraftCutsceneShot:
 * @seconds: how long it is
 * @ease: how the camera gets from first to last
 * @tries: (array length=n_tries): the ways to film it, the best first
 * @n_tries: how many
 */
typedef struct
{
	gdouble           seconds;
	LrgEasingType     ease;
	CraftCutsceneTry *tries;
	guint             n_tries;
} CraftCutsceneShot;

/**
 * CraftCutsceneLine:
 * @at: seconds into the scene
 * @seconds: how long it shows
 * @text: a subtitle
 */
typedef struct
{
	gdouble  at;
	gdouble  seconds;
	gchar   *text;
} CraftCutsceneLine;

/**
 * CraftCutsceneSound:
 * @at: seconds into the scene
 * @name: a file under data/sounds, without .ogg
 * @pitch: 1 as recorded
 */
typedef struct
{
	gdouble  at;
	gchar   *name;
	gdouble  pitch;
} CraftCutsceneSound;

/**
 * CraftCutscene:
 * @name: what it is called: its file's name
 * @title: for people
 * @needs_entity: it is about an entity: without one it does not play
 * @once: each place has it once (a client remembers)
 * @player: the player is in the picture
 * @letterbox: the picture's width over its height between the bars; 0: none
 * @fade: seconds from black at the start, and to black at the end
 * @open: a point beside the anchor (2 blocks at most) that is in the open: the
 *   camera always has a clear line to it
 * @turns: (array length=n_turns): degrees the whole scene may be turned round
 *   its anchor, tried in this order
 * @n_turns: how many
 * @mirror: right and left may change places
 * @shrink: (array length=n_shrink): how much nearer the camera may come,
 *   tried in this order
 * @n_shrink: how many
 * @lights: seconds from which to which the lights of racks come on, the
 *   nearest first; both 0: they are left alone
 * @shots: (array length=n_shots): in their order
 * @n_shots: how many
 * @lines: (array length=n_lines): subtitles
 * @n_lines: how many
 * @sounds: (array length=n_sounds): sounds
 * @n_sounds: how many
 * @seconds: the length of all shots
 *
 * Read once, then only read.
 */
typedef struct
{
	gchar              *name;
	gchar              *title;
	gboolean            needs_entity;
	gboolean            once;
	gboolean            player;
	gdouble             letterbox;
	gdouble             fade[2];
	gdouble             open[3];
	gdouble            *turns;
	guint               n_turns;
	gboolean            mirror;
	gdouble            *shrink;
	guint               n_shrink;
	gdouble             lights[2];
	CraftCutsceneShot  *shots;
	guint               n_shots;
	CraftCutsceneLine  *lines;
	guint               n_lines;
	CraftCutsceneSound *sounds;
	guint               n_sounds;
	gdouble             seconds;

	/*< private >*/
	gatomicrefcount     refs;
} CraftCutscene;

GType
craft_cutscene_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_CUTSCENE (craft_cutscene_get_type())

CraftCutscene *
craft_cutscene_load(
	const gchar *path,
	GError     **error
);

CraftCutscene *
craft_cutscene_parse(
	const gchar *name,
	const gchar *text,
	GError     **error
);

CraftCutscene *
craft_cutscene_ref(
	CraftCutscene *self
);

void
craft_cutscene_unref(
	CraftCutscene *self
);

guint
craft_cutscene_load_dir(
	GHashTable  *table,
	const gchar *dir,
	GPtrArray   *problems
);

GHashTable *
craft_cutscene_table_new(void);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftCutscene, craft_cutscene_unref)

G_END_DECLS

#endif /* CRAFT_CUTSCENE_H */
