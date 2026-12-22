/* craft-world-mode.h - world modes (0.54): the running mode, its hooks,
 * and the registries mods extend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_WORLD_MODE_H
#define CRAFT_WORLD_MODE_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include "craft-entity.h"
#include "craft-server.h"

G_BEGIN_DECLS

/**
 * CraftModeContext:
 *
 * What a world mode's hook is called about: the server, and for player
 * hooks the player.  Opaque, and valid only during the call: read it with
 * the craft_mode_context_*() functions.  Player and spawn hooks run on the
 * thread ticking the player's region; touch only what the context offers.
 */
typedef struct _CraftModeContext CraftModeContext;

#define CRAFT_TYPE_WORLD_MODE (craft_world_mode_get_type())
G_DECLARE_DERIVABLE_TYPE(CraftWorldMode, craft_world_mode, CRAFT, WORLD_MODE, GObject)

/**
 * CraftWorldModeClass:
 * @parent_class: the parent class
 * @player_joined: a player came into the world (@first_time: never
 *   before); the default tells the mode's intro and gives a first-timer
 *   the respawn kit
 * @player_died: a player died; returns what happens to what they carried
 *   (the default: the settings' death rule)
 * @player_respawn: a player came back after dying; the default gives the
 *   respawn kit
 * @spawn_tick: once a second for each region with players in it; return
 *   %TRUE to spawn nothing more there this second (the default spawns from
 *   the settings' spawn table, if it has one, and returns %FALSE)
 * @can_build: may the player place (@placing) or break the block named
 *   @block at (@x, @y, @z)?  The default allows everything (claims and the
 *   rest are checked as well)
 * @block_broken: a player broke the block named @block at (@x, @y, @z)
 * @describe: a line about the mode for /mode (transfer full)
 *
 * The hooks a mode may override.  A subclass registered with
 * craft_world_mode_register_class() and named by a mode file's `class:`
 * runs that mode; each hook it leaves alone keeps the settings-driven
 * default.  Player and spawn hooks run on region threads, several at a
 * time: a subclass with its own state must lock it.
 */
struct _CraftWorldModeClass
{
	GObjectClass parent_class;

	void           (*player_joined)  (CraftWorldMode   *self,
	                                  CraftModeContext *ctx,
	                                  gboolean          first_time);
	CraftDeathRule (*player_died)    (CraftWorldMode   *self,
	                                  CraftModeContext *ctx);
	void           (*player_respawn) (CraftWorldMode   *self,
	                                  CraftModeContext *ctx);
	gboolean       (*spawn_tick)     (CraftWorldMode   *self,
	                                  CraftModeContext *ctx);
	gboolean       (*can_build)      (CraftWorldMode   *self,
	                                  CraftModeContext *ctx,
	                                  gint              x,
	                                  gint              y,
	                                  gint              z,
	                                  const gchar      *block,
	                                  gboolean          placing);
	void           (*block_broken)   (CraftWorldMode   *self,
	                                  CraftModeContext *ctx,
	                                  gint              x,
	                                  gint              y,
	                                  gint              z,
	                                  const gchar      *block);
	gchar *        (*describe)       (CraftWorldMode   *self);

	/*< private >*/
	gpointer padding[12];
};

CraftWorldMode *
craft_world_mode_new(
	CraftWorldModeSettings  *settings,
	GError                 **error
);

const CraftWorldModeSettings *
craft_world_mode_get_settings(
	CraftWorldMode *self
);

const gchar *
craft_world_mode_get_name(
	CraftWorldMode *self
);

void
craft_world_mode_register_class(
	const gchar *name,
	GType        type
);

GType
craft_world_mode_lookup_class(
	const gchar *name
);

/* ── the context ─────────────────────────────────────────────────────── */

CraftServer *
craft_mode_context_get_server(
	CraftModeContext *ctx
);

const gchar *
craft_mode_context_get_player(
	CraftModeContext *ctx
);

gboolean
craft_mode_context_get_position(
	CraftModeContext *ctx,
	gdouble          *x,
	gdouble          *y,
	gdouble          *z
);

const gchar *
craft_mode_context_get_cause(
	CraftModeContext *ctx
);

gboolean
craft_mode_context_is_night(
	CraftModeContext *ctx
);

guint32
craft_mode_context_random(
	CraftModeContext *ctx
);

guint
craft_mode_context_give(
	CraftModeContext *ctx,
	const gchar      *item,
	guint             count
);

void
craft_mode_context_tell(
	CraftModeContext *ctx,
	const gchar      *text
);

guint
craft_mode_context_count_mobs(
	CraftModeContext *ctx,
	gboolean          hostile
);

gboolean
craft_mode_context_find_spawn(
	CraftModeContext *ctx,
	gdouble           near_min,
	gdouble           near_max,
	gdouble          *x,
	gdouble          *y,
	gdouble          *z
);

gboolean
craft_mode_context_spawn(
	CraftModeContext *ctx,
	const gchar      *kind,
	gdouble           x,
	gdouble           y,
	gdouble           z
);

/* ── mob kinds by name ───────────────────────────────────────────────── */

/**
 * CraftMobFactory:
 * @kind: the kind asked for
 * @user_data: the data it was registered with
 *
 * Makes a new mob of a registered kind (at full health, not yet placed).
 *
 * Returns: (transfer full) (nullable): the entity
 */
typedef CraftEntity *(*CraftMobFactory) (const gchar *kind,
                                         gpointer     user_data);

void
craft_mob_kind_register(
	const gchar     *kind,
	CraftMobFactory  factory,
	gpointer         user_data
);

CraftEntity *
craft_mob_kind_new(
	const gchar *kind
);

gchar **
craft_mob_kind_list(void);

G_END_DECLS

#endif /* CRAFT_WORLD_MODE_H */
