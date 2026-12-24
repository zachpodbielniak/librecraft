/* craft-train-fit.c - what engines and cars are fitted with (0.76)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Parts found along the line make an engine or a car better, three levels of
 * each: level one takes one part, level two two more, level three three more.
 * They go on at a train that stands with a workshop car in it.  What a car is
 * fitted with is one number (TrainCar.fit, two bits a kind) that goes with it
 * wherever it is coupled, is saved, and is sent to clients to draw.
 *
 * craft_train_fitted() is the only place the levels become figures: the
 * driving code asks it for a car's own CraftRollingStock.
 */

#include "librecraft.h"
#include "craft-server-private.h"
#include "craft-railway-private.h"

#include <string.h>

#define FIT_LEVELS (3)

static const struct
{
	const gchar *item;
	const gchar *what;    /* "more power" */
	gboolean     engine;  /* goes on an engine */
	gboolean     car;     /* goes on a car */
} fits[CRAFT_TRAIN_FITS] = {
	{ "engine_piston",   "more power",                    TRUE,  FALSE },
	{ "engine_gears",    "a stronger pull",               TRUE,  FALSE },
	{ "turbocharger",    "a higher top speed",            TRUE,  FALSE },
	{ "lean_injector",   "less fuel burnt",               TRUE,  FALSE },
	{ "long_range_tank", "a bigger tank",                 TRUE,  FALSE },
	{ "engine_muffler",  "a quieter engine",              TRUE,  FALSE },
	{ "plough_blade",    "a plough that clears the track", TRUE, FALSE },
	{ "hull_plate",      "armour",                        TRUE,  TRUE },
	{ "window_shutter",  "shutters nothing climbs through", FALSE, TRUE },
	{ "spike_rail",      "spikes that throw off what climbs", TRUE, TRUE }
};

/**
 * craft_train_fit_level: (skip)
 * @car: a car
 * @fit: a CRAFT_TRAIN_FIT_*
 *
 * Returns: 0 to 3
 */
guint
craft_train_fit_level(
	const TrainCar *car,
	guint           fit
){
	return (car->fit >> (fit * 2)) & 3u;
}

/**
 * craft_train_fitted: (skip)
 * @rs: a kind of engine or car
 * @car: one of them
 * @out: (out caller-allocates): its figures with what it is fitted with
 *
 * The strings stay the table's.
 */
void
craft_train_fitted(
	const CraftRollingStock *rs,
	const TrainCar          *car,
	CraftRollingStock       *out
){
	*out = *rs;
	if (car->fit == 0)
		return;
	out->power *= 1.0 + 0.2 * craft_train_fit_level(car, CRAFT_TRAIN_FIT_POWER);
	out->effort *= 1.0 + 0.2 * craft_train_fit_level(car, CRAFT_TRAIN_FIT_PULL);
	if (rs->traction != CRAFT_TRACTION_NONE)
		out->max_speed = MIN(40.0, out->max_speed * (1.0 + 0.1 * craft_train_fit_level(car, CRAFT_TRAIN_FIT_SPEED)));
	out->burn *= 1.0 - 0.15 * craft_train_fit_level(car, CRAFT_TRAIN_FIT_ECONOMY);
	out->idle *= 1.0 - 0.15 * craft_train_fit_level(car, CRAFT_TRAIN_FIT_ECONOMY);
	out->draw *= 1.0 - 0.15 * craft_train_fit_level(car, CRAFT_TRAIN_FIT_ECONOMY);
	out->tank *= 1.0 + craft_train_fit_level(car, CRAFT_TRAIN_FIT_TANK) / 3.0;
	out->firebox *= 1.0 + craft_train_fit_level(car, CRAFT_TRAIN_FIT_TANK) / 3.0;
	/* steel plate is not free to pull */
	out->mass += 3.0 * craft_train_fit_level(car, CRAFT_TRAIN_FIT_ARMOUR) + 2.0 * craft_train_fit_level(car, CRAFT_TRAIN_FIT_PLOUGH);
}

/**
 * craft_train_fit_set: (skip)
 * @car: a car
 * @part: a part's item name
 * @level: 0 to 3
 *
 * An operator's way.
 *
 * Returns: %FALSE when there is no such part
 */
gboolean
craft_train_fit_set(
	TrainCar    *car,
	const gchar *part,
	guint        level
){
	guint i;

	for (i = 0; i < CRAFT_TRAIN_FITS; i++)
		if (g_strcmp0(fits[i].item, part) == 0)
		{
			car->fit = (car->fit & ~(3u << (i * 2))) | (MIN(level, 3u) << (i * 2));
			return TRUE;
		}
	return FALSE;
}

/**
 * craft_train_fit_describe: (skip)
 * @car: a car
 *
 * Returns: (transfer full) (nullable): "more power II, armour I"
 */
gchar *
craft_train_fit_describe(
	const TrainCar *car
){
	static const gchar *const roman[] = { "", "I", "II", "III" };
	GString *out;
	guint i;

	if (car->fit == 0)
		return NULL;
	out = g_string_new(NULL);
	for (i = 0; i < CRAFT_TRAIN_FITS; i++)
		if (craft_train_fit_level(car, i) > 0)
			g_string_append_printf(out, "%s%s %s", out->len > 0 ? ", " : "", fits[i].what, roman[craft_train_fit_level(car, i)]);
	return g_string_free(out, FALSE);
}

/**
 * craft_train_fit_part: (skip)
 * @self: the server
 * @region: the player's region
 * @s: the player, holding @def
 * @t: a train of theirs
 * @index: the car they used
 * @def: (nullable): the item in their hand
 *
 * Fits a part, if that is what they hold.  On the player's region's thread,
 * under the railway's lock.
 *
 * Returns: whether it was a part (fitted or not)
 */
gboolean
craft_train_fit_part(
	CraftServer        *self,
	CraftTickRegion    *region,
	CraftSession       *s,
	Train              *t,
	guint               index,
	const CraftItemDef *def
){
	TrainCar *car = &g_array_index(t->cars, TrainCar, index);
	const CraftRollingStock *rs = craft_rolling_stock_table_get(self->railway->stock, car->kind);
	CraftItemStack held = *craft_inventory_get(s->inventory, s->selected);
	gboolean workshop = FALSE;
	guint level;
	guint i;
	guint k;

	for (i = 0; i < CRAFT_TRAIN_FITS && (def == NULL || g_strcmp0(def->name, fits[i].item) != 0); i++)
		;
	if (i == CRAFT_TRAIN_FITS || rs == NULL || rs->traction == CRAFT_TRACTION_HAND)
		return FALSE;
	for (k = 0; k < t->cars->len; k++)
	{
		const CraftRollingStock *o = craft_rolling_stock_table_get(self->railway->stock, g_array_index(t->cars, TrainCar, k).kind);

		workshop = workshop || (o != NULL && g_strcmp0(o->name, "workshop_car") == 0);
	}
	level = craft_train_fit_level(car, i);
	if (rs->traction != CRAFT_TRACTION_NONE ? !fits[i].engine : !fits[i].car)
		craft_rail_tell(s, "That goes on %s.", rs->traction != CRAFT_TRACTION_NONE ? "a car, not an engine" : "an engine, not a car");
	else if (!workshop)
		craft_rail_tell(s, "Parts are fitted with a workshop car coupled to the train.");
	else if (t->speed > 0.1)
		craft_rail_tell(s, "It is moving.");
	else if (level >= FIT_LEVELS)
		craft_rail_tell(s, "%s: %s, as far as it goes.", rs->label, fits[i].what);
	else if (s->mode != CRAFT_GAME_MODE_CREATIVE && held.count < level + 1)
		craft_rail_tell(s, "The next level takes %u of these; you hold %u.", level + 1, held.count);
	else
	{
		if (s->mode != CRAFT_GAME_MODE_CREATIVE)
		{
			held.count = (guint16)(held.count - (level + 1));
			craft_inventory_set(s->inventory, s->selected, held.count > 0 ? &held : NULL);
			s->inv_dirty = TRUE;
		}
		car->fit += 1u << (i * 2);
		craft_region_sound(self, region, "breaker", s->pos[0], s->pos[1] + 1.0, s->pos[2]);
		craft_rail_tell(s, "%s: %s, level %u of %u.", rs->label, fits[i].what, level + 1, FIT_LEVELS);
	}
	return TRUE;
}

/**
 * craft_train_fit_strip: (skip)
 * @self: the server
 * @region: the player's region
 * @s: who takes the car off the rails
 * @car: the car, about to become an item
 *
 * An item has no room for what was fitted to it: every part comes back.
 */
void
craft_train_fit_strip(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	TrainCar        *car
){
	guint i;

	for (i = 0; i < CRAFT_TRAIN_FITS; i++)
	{
		guint level = craft_train_fit_level(car, i);
		CraftItemStack back = { craft_item_registry_lookup(self->items, fits[i].item), 0, 0, 0 };

		back.count = (guint16)(level * (level + 1) / 2);
		if (back.count == 0 || back.item == CRAFT_ITEM_NONE || s->mode == CRAFT_GAME_MODE_CREATIVE)
			continue;
		back.count = (guint16)craft_inventory_add(s->inventory, &back);
		if (back.count > 0)
			craft_region_spawn_item(self, region, s->pos, &back, NULL);
		s->inv_dirty = TRUE;
	}
	car->fit = 0;
}
