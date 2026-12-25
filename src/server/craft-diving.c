/* craft-diving.c - what one breathes under water with (0.94): mask, snorkel, tank
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A diving mask on the face and a tank on the back: then the tank's air is
 * breathed under water, in fumes and in thin air, a second of it a second.  Its
 * wear is what is gone of it, and an empty tank stays a tank.  Above water a
 * small pump in its valve fills it again.  The mask alone has a snorkel, which
 * is enough with the surface a block above the eyes.
 *
 * The bends, and what depth does to gases, are left out on purpose.
 *
 * On the thread of the player's region.
 */

#include "craft-server-private.h"

#include <math.h>

#define REFILL    (5)      /* seconds of air pumped a second */
#define SNORKEL   (1.05)   /* blocks from the eyes to the air */

/* the tank worn and what is left in it, seconds; -1: none, or no mask to it */
static gint
tank(
	CraftServer    *self,
	CraftSession   *s,
	CraftItemStack *out
){
	const CraftItemDef *def;

	if (s->armour == NULL || !craft_session_wears(self, s, "diving_mask"))
		return -1;
	*out = *craft_inventory_get(s->armour, CRAFT_ARMOUR_BACK);
	def = craft_item_stack_is_empty(out) ? NULL : craft_item_registry_get(self->items, out->item);
	if (def == NULL || g_strcmp0(def->name, "scuba_tank") != 0)
		return -1;
	return MAX((gint)def->durability - (gint)out->damage, 0);
}

/**
 * craft_diving_breathes: (skip)
 * @self: the server
 * @s: a player
 *
 * Returns: whether they breathe air of their own from a tank
 */
gboolean
craft_diving_breathes(
	CraftServer  *self,
	CraftSession *s
){
	CraftItemStack st;

	return tank(self, s, &st) > 0;
}

/**
 * craft_diving_tick: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player
 * @under: their eyes are under water or oil
 *
 * Once a tick, before breath is counted.
 *
 * Returns: whether they have air to breathe although @under, or in air that is
 *   bad
 */
gboolean
craft_diving_tick(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gboolean         under
){
	guint tps = MAX(self->tick_rate, 1u);
	gboolean second = (region->ticks + s->id) % tps == 0;
	CraftItemStack st;
	gint left = tank(self, s, &st);

	/* the snorkel first: it costs nothing */
	if (under && craft_session_wears(self, s, "diving_mask") &&
	    lrg_voxel_fluid_at_point(region->world, s->pos[0], s->pos[1] + CRAFT_PLAYER_EYE_HEIGHT + SNORKEL, s->pos[2], NULL) == LRG_VOXEL_AIR &&
	    lrg_voxel_world_get_voxel(region->world, (gint)floor(s->pos[0]), (gint)floor(s->pos[1] + CRAFT_PLAYER_EYE_HEIGHT + SNORKEL),
	                              (gint)floor(s->pos[2])) == LRG_VOXEL_AIR)
		return TRUE;
	if (left < 0)
		return FALSE;
	if (under || s->thin_air || s->fume_seconds > 0 || s->fume_warned)
	{
		if (left == 0)
			return FALSE;
		if (second && s->mode == CRAFT_GAME_MODE_SURVIVAL)
		{
			st.damage++;
			craft_inventory_set(s->armour, CRAFT_ARMOUR_BACK, &st);
			s->inv_dirty = TRUE;
			if (left == 61 || left == 1)
				craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", left == 1 ? "Your tank is empty." : "One minute of air left in your tank."));
		}
		return TRUE;
	}
	/* above water: the pump */
	if (second && st.damage > 0)
	{
		st.damage = (guint16)MAX((gint)st.damage - REFILL, 0);
		craft_inventory_set(s->armour, CRAFT_ARMOUR_BACK, &st);
		s->inv_dirty = TRUE;
	}
	return FALSE;
}
