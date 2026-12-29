/* craft-entity.h - things in the world that are not blocks or players
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_ENTITY_H
#define CRAFT_ENTITY_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <libregnum.h>
#include "../common/core/craft-types.h"
#include "../common/game/craft-item.h"
#include "../common/game/craft-material.h"
#include "../common/game/craft-recipe.h"

G_BEGIN_DECLS

/**
 * CraftEntityTick:
 *
 * What an entity's tick may do to the world around it.  Provided by the
 * server for the region the entity is in, valid only during the tick
 * (opaque).
 */
typedef struct _CraftEntityTick CraftEntityTick;

#define CRAFT_TYPE_ENTITY (craft_entity_get_type())
G_DECLARE_DERIVABLE_TYPE(CraftEntity, craft_entity, CRAFT, ENTITY, GObject)

/**
 * CraftEntityClass:
 * @parent_class: the parent class
 * @kind: the name clients draw it by ("item", "zombie", ...)
 * @tick: advances it one server tick (the default only applies physics)
 * @hurt: takes damage; the default lowers health and dies at zero
 * @die: drops loot and the like before it is removed
 * @describe: kind-specific data sent to clients with it (a vardict
 *   builder to add to)
 *
 * The base of every entity.  Entities belong to the tick region they are
 * in and are ticked by that region's thread; they move between regions
 * with the regrouping like players.
 */
struct _CraftEntityClass
{
	GObjectClass  parent_class;

	const gchar  *kind;

	void (*tick)     (CraftEntity      *self,
	                  CraftEntityTick  *ctx);
	void (*hurt)     (CraftEntity      *self,
	                  CraftEntityTick  *ctx,
	                  gdouble           amount,
	                  guint             attacker);
	void (*die)      (CraftEntity      *self,
	                  CraftEntityTick  *ctx);
	void (*describe) (CraftEntity      *self,
	                  GVariantBuilder  *extra);
	void (*action)   (CraftEntity      *self,
	                  gpointer          session,
	                  const gchar      *id,
	                  const gchar      *arg);

	/*< private >*/
	gpointer _reserved[7];
};

const gchar *
craft_entity_get_kind(
	CraftEntity *self
);

void
craft_entity_action(
	CraftEntity *self,
	gpointer     session,
	const gchar *id,
	const gchar *arg
);

guint
craft_entity_get_id(
	CraftEntity *self
);

void
craft_entity_set_id(
	CraftEntity *self,
	guint        id
);

void
craft_entity_get_position(
	CraftEntity *self,
	gdouble     *out
);

void
craft_entity_set_position(
	CraftEntity *self,
	gdouble      x,
	gdouble      y,
	gdouble      z
);

void
craft_entity_get_velocity(
	CraftEntity *self,
	gdouble     *out
);

void
craft_entity_set_velocity(
	CraftEntity *self,
	gdouble      x,
	gdouble      y,
	gdouble      z
);

void
craft_entity_set_density(
	CraftEntity *self,
	gdouble      density
);

gdouble
craft_entity_get_density(
	CraftEntity *self
);

gdouble
craft_entity_get_yaw(
	CraftEntity *self
);

void
craft_entity_set_yaw(
	CraftEntity *self,
	gdouble      yaw
);

void
craft_entity_set_size(
	CraftEntity *self,
	gdouble      half_width,
	gdouble      height
);

void
craft_entity_get_size(
	CraftEntity *self,
	gdouble     *half_width,
	gdouble     *height
);

gdouble
craft_entity_get_health(
	CraftEntity *self
);

void
craft_entity_set_health(
	CraftEntity *self,
	gdouble      health
);

gboolean
craft_entity_is_removed(
	CraftEntity *self
);

void
craft_entity_remove(
	CraftEntity *self
);

gboolean
craft_entity_is_on_ground(
	CraftEntity *self
);

guint64
craft_entity_get_age(
	CraftEntity *self
);

void
craft_entity_set_age(
	CraftEntity *self,
	guint64      age
);

void
craft_entity_mark_data_changed(
	CraftEntity *self
);

gboolean
craft_entity_take_data_changed(
	CraftEntity *self
);

gboolean
craft_entity_take_moved(
	CraftEntity *self
);

void
craft_entity_tick(
	CraftEntity     *self,
	CraftEntityTick *ctx
);

void
craft_entity_hurt(
	CraftEntity     *self,
	CraftEntityTick *ctx,
	gdouble          amount,
	guint            attacker
);

GVariant *
craft_entity_describe(
	CraftEntity *self
);

void
craft_entity_physics(
	CraftEntity     *self,
	CraftEntityTick *ctx,
	gdouble          gravity,
	gdouble          step_height
);

/* the tick context (implemented by the server) */

LrgVoxelWorld *
craft_entity_tick_get_world(
	CraftEntityTick *ctx
);

CraftRecipeBook *
craft_entity_tick_get_recipes(
	CraftEntityTick *ctx
);

gdouble
craft_entity_tick_get_dt(
	CraftEntityTick *ctx
);

guint64
craft_entity_tick_get_time(
	CraftEntityTick *ctx
);

CraftDifficulty
craft_entity_tick_get_difficulty(
	CraftEntityTick *ctx
);

CraftItemRegistry *
craft_entity_tick_get_items(
	CraftEntityTick *ctx
);

gboolean
craft_entity_tick_can_strike(
	CraftEntityTick *ctx,
	const gdouble   *from,
	gdouble          tall,
	const gdouble   *to
);

gboolean
craft_entity_tick_walled(
	CraftEntityTick *ctx,
	const gdouble   *from,
	const gdouble   *to
);

void
craft_entity_tick_crowd(
	CraftEntityTick *ctx,
	CraftEntity     *entity,
	const gdouble   *pos,
	gdouble         *vel
);

void
craft_entity_tick_keep_out(
	CraftEntityTick *ctx,
	const gdouble   *pos,
	gdouble         *vel
);

gboolean
craft_entity_tick_anyone_near(
	CraftEntityTick *ctx,
	const gdouble   *pos,
	gdouble          range
);

gboolean
craft_entity_tick_find_player(
	CraftEntityTick *ctx,
	const gdouble   *pos,
	gdouble          range,
	guint           *out_id,
	gdouble         *out_pos
);

void
craft_entity_tick_hurt_player(
	CraftEntityTick *ctx,
	guint            player,
	gdouble          amount
);

void
craft_entity_tick_hurt_player_typed(
	CraftEntityTick *ctx,
	guint            player,
	gdouble          amount,
	gint             type,
	guint            attacker,
	const gdouble   *from
);

void
craft_entity_tick_spawn(
	CraftEntityTick *ctx,
	CraftEntity     *entity
);

void
craft_entity_tick_spawn_item(
	CraftEntityTick      *ctx,
	const gdouble        *pos,
	const CraftItemStack *stack
);

void
craft_entity_tick_explode(
	CraftEntityTick *ctx,
	const gdouble   *pos,
	gdouble          power
);

G_END_DECLS

#endif /* CRAFT_ENTITY_H */
