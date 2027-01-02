/* craft-needs.c - thirst and body warmth on the server (0.54)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Only where the world mode switches them on (needs: water, warmth).
 * Once a second, on the player's region thread:
 *
 *   thirst   drops (craft_needs_thirst_per_second(): faster hot or sick);
 *            at nothing it hurts a point every four seconds ("thirst").
 *            Peaceful worlds never get thirsty, as they never starve.
 *   warmth   the air around the player (the weather's temperature, night,
 *            rain reaching them, a roof, how wet they are, fires and
 *            heaters near them from data/needs.yaml, the insulation of
 *            what they wear) sets where their body heads
 *            (craft-needs.c in common).  Cold makes hunger come faster,
 *            freezing hurts ("cold"); hot makes thirst come faster,
 *            heatstroke hurts ("heat").
 *   wetness  soaked in water, wetter in rain, drying slowly (faster by a
 *            fire).
 *
 * Drinks (data/needs.yaml) are used like food; dirty water may make the
 * drinker sick for a minute (hunger and thirst three times as fast).  An
 * empty bottle used on water fills with dirty water; a furnace boils it
 * clean (data/smelting.yaml).
 *
 * The player is told once a second (NEEDS, protocol 24).
 */

#include "craft-server-private.h"

#include <math.h>
#include <string.h>

typedef struct
{
	gdouble  radius;
	gdouble  heat;
	gboolean lit;
} HeatSource;

typedef struct
{
	gdouble  thirst;
	gdouble  sick;
	gchar   *returns;
} Drink;

static GMutex      data_lock;
static GHashTable *heat_by_block;     /* block id (guint) → HeatSource */
static GHashTable *insulation_by_item;/* item id → gdouble* */
static GHashTable *drink_by_item;     /* item id → Drink */
static gdouble     heat_reach;        /* the largest radius */
static gdouble     scoop_thirst = 3.0;    /* what a handful of water quenches, and how likely it makes sick (0.132) */
static gdouble     scoop_sick = 0.25;

static void
drink_free(
	gpointer data
){
	Drink *d = data;

	g_free(d->returns);
	g_free(d);
}

/* reads data/needs.yaml once (every server shares it: it is data, like the item tables) */
static void
load_data(
	CraftServer *self
){
	g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "needs.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) error = NULL;
	YamlNode *root;
	YamlMapping *top;
	YamlMapping *m;
	guint i;

	g_mutex_lock(&data_lock);
	if (heat_by_block != NULL)
	{
		g_mutex_unlock(&data_lock);
		return;
	}
	heat_by_block = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
	insulation_by_item = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
	drink_by_item = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, drink_free);
	heat_reach = 0.0;
	if (!yaml_parser_load_from_file(parser, path, &error))
	{
		g_warning("needs: %s: %s", path, error->message);
		g_mutex_unlock(&data_lock);
		return;
	}
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	/* heat sources by block */
	m = (top != NULL) ? yaml_mapping_get_mapping_member(top, "heat") : NULL;
	for (i = 0; m != NULL && i < yaml_mapping_get_size(m); i++)
	{
		guint16 id = lrg_voxel_block_registry_lookup(self->registry, yaml_mapping_get_key(m, i));
		YamlNode *v = yaml_mapping_get_value(m, i);
		YamlMapping *e = (v != NULL && yaml_node_get_node_type(v) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(v) : NULL;
		HeatSource *h;

		if (id == LRG_VOXEL_AIR || e == NULL)
			continue;
		h = g_new0(HeatSource, 1);
		h->radius = CLAMP(yaml_mapping_get_double_member(e, "radius"), 1.0, 8.0);
		h->heat = CLAMP(yaml_mapping_get_double_member(e, "heat"), 0.0, 40.0);
		h->lit = yaml_mapping_has_member(e, "lit") && yaml_mapping_get_boolean_member(e, "lit");
		heat_reach = MAX(heat_reach, h->radius);
		g_hash_table_replace(heat_by_block, GUINT_TO_POINTER((guint)id), h);
	}
	/* insulation by item */
	m = (top != NULL) ? yaml_mapping_get_mapping_member(top, "insulation") : NULL;
	for (i = 0; m != NULL && i < yaml_mapping_get_size(m); i++)
	{
		guint16 id = craft_item_registry_lookup(self->items, yaml_mapping_get_key(m, i));
		YamlNode *v = yaml_mapping_get_value(m, i);
		gdouble *c;

		if (id == CRAFT_ITEM_NONE || v == NULL)
			continue;
		c = g_new(gdouble, 1);
		*c = CLAMP(yaml_node_get_double(v), 0.0, 40.0);
		g_hash_table_replace(insulation_by_item, GUINT_TO_POINTER((guint)id), c);
	}
	/* drinks */
	m = (top != NULL) ? yaml_mapping_get_mapping_member(top, "drinks") : NULL;
	for (i = 0; m != NULL && i < yaml_mapping_get_size(m); i++)
	{
		guint16 id = craft_item_registry_lookup(self->items, yaml_mapping_get_key(m, i));
		YamlNode *v = yaml_mapping_get_value(m, i);
		YamlMapping *e = (v != NULL && yaml_node_get_node_type(v) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(v) : NULL;
		Drink *d;

		if (id == CRAFT_ITEM_NONE || e == NULL)
			continue;
		d = g_new0(Drink, 1);
		d->thirst = CLAMP(yaml_mapping_get_double_member(e, "thirst"), 0.0, 20.0);
		d->sick = yaml_mapping_has_member(e, "sick") ? CLAMP(yaml_mapping_get_double_member(e, "sick"), 0.0, 1.0) : 0.0;
		d->returns = yaml_mapping_has_member(e, "returns") ? g_strdup(yaml_mapping_get_string_member(e, "returns")) : NULL;
		g_hash_table_replace(drink_by_item, GUINT_TO_POINTER((guint)id), d);
	}
	/* water out of the hand */
	m = (top != NULL) ? yaml_mapping_get_mapping_member(top, "by-hand") : NULL;
	if (m != NULL && yaml_mapping_has_member(m, "thirst"))
		scoop_thirst = CLAMP(yaml_mapping_get_double_member(m, "thirst"), 0.0, 20.0);
	if (m != NULL && yaml_mapping_has_member(m, "sick"))
		scoop_sick = CLAMP(yaml_mapping_get_double_member(m, "sick"), 0.0, 1.0);
	g_mutex_unlock(&data_lock);
}

/**
 * craft_needs_reset: (skip)
 * @self: the server
 * @s: a player (new, or respawned)
 *
 * Full of water, at a normal temperature, dry and well.
 */
void
craft_needs_reset(
	CraftServer  *self,
	CraftSession *s
){
	(void)self;
	s->thirst = 20.0;
	s->body_temp = CRAFT_NEEDS_BODY_NORMAL;
	s->wetness = 0.0;
	s->sick = FALSE;
	s->sick_seconds = 0;
	s->dry_told = 0;
	s->hot_told = 0;
}

/* what the worn items insulate, °C */
static gdouble
insulation_of(
	CraftSession *s
){
	gdouble sum = 0.0;
	guint i;

	for (i = 0; s->armour != NULL && i < craft_inventory_get_size(s->armour); i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->armour, i);
		gdouble *c = craft_item_stack_is_empty(st) ? NULL : g_hash_table_lookup(insulation_by_item, GUINT_TO_POINTER((guint)st->item));

		/* (0.95) what is carried in the off hand warms nobody */
		if (c != NULL && i != CRAFT_ARMOUR_OFFHAND)
			sum += *c;
	}
	return sum;
}

/* whether a block has a side that is not against rock: magma shut in on all six
 * warms nobody (0.131: in a mine it did through three blocks of stone, and a
 * player died of heat with nothing hot in sight) */
static gboolean
lies_bare(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	static const gint sides[6][3] = { { 0, 1, 0 }, { 0, -1, 0 }, { 1, 0, 0 }, { -1, 0, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(sides); i++)
	{
		const gint at[3] = { x + sides[i][0], y + sides[i][1], z + sides[i][2] };

		/* (what is not loaded is not known to be open) */
		if (lrg_voxel_world_has_chunk(region->world, at[0] >> CRAFT_CHUNK_SHIFT, at[1] >> CRAFT_CHUNK_SHIFT, at[2] >> CRAFT_CHUNK_SHIFT) &&
		    !lrg_voxel_block_registry_is_opaque(self->registry, lrg_voxel_world_get_voxel(region->world, at[0], at[1], at[2])))
			return TRUE;
	}
	return FALSE;
}

/* heat from fires and heaters near the player, °C; @hottest (out): the block
 * that gives most of it, 0 for none */
static gdouble
heat_near(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	guint16         *hottest
){
	gdouble most = 0.0;
	gint r = (gint)ceil(heat_reach);
	gint px = (gint)floor(s->pos[0]);
	gint py = (gint)floor(s->pos[1]);
	gint pz = (gint)floor(s->pos[2]);
	gdouble sum = 0.0;
	gint x;
	gint y;
	gint z;

	*hottest = LRG_VOXEL_AIR;
	if (r <= 0)
		return 0.0;
	for (y = py - 2; y <= py + 3; y++)
		for (z = pz - r; z <= pz + r; z++)
			for (x = px - r; x <= px + r; x++)
			{
				guint16 id;
				HeatSource *h;
				gdouble d;

				if (!lrg_voxel_world_has_chunk(region->world, x >> CRAFT_CHUNK_SHIFT, y >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT))
					continue;
				id = lrg_voxel_world_get_voxel(region->world, x, y, z);
				if (id == LRG_VOXEL_AIR)
					continue;
				/* fluids are blocks too: lava warms by its own entry */
				h = g_hash_table_lookup(heat_by_block, GUINT_TO_POINTER((guint)id));
				if (h == NULL)
					continue;
				d = sqrt((x + 0.5 - s->pos[0]) * (x + 0.5 - s->pos[0]) + (y + 0.5 - s->pos[1] - 1.0) * (y + 0.5 - s->pos[1] - 1.0) +
				         (z + 0.5 - s->pos[2]) * (z + 0.5 - s->pos[2]));
				if (d > h->radius)
					continue;
				if (h->lit && (lrg_voxel_world_get_state(region->world, x, y, z) & CRAFT_MACHINE_STATE_RUNNING) == 0)
					continue;
				if (!lies_bare(self, region, x, y, z))
					continue;
				d = h->heat * (1.0 - d / h->radius);
				sum += d;
				if (d > most)
				{
					most = d;
					*hottest = id;
				}
			}
	/* (0.97) and those in the room of the car or camper they are in: a
	 * campfire on a deck car warmed nobody */
	{
		CraftVehicle *v = craft_mobile_grid_aboard(region, s->pos);
		CraftCamper *c = (v != NULL) ? craft_vehicle_get_camper(v) : NULL;
		gdouble l[3];
		guint sx;
		guint sy;
		guint sz;

		if (c != NULL)
		{
			lrg_voxel_grid_to_local(c->grid, s->pos, l);
			lrg_voxel_grid_get_size(c->grid, &sx, &sy, &sz);
			for (y = 0; y < (gint)sy; y++)
				for (z = MAX(0, (gint)floor(l[2]) - r); z <= MIN((gint)sz - 1, (gint)floor(l[2]) + r); z++)
					for (x = 0; x < (gint)sx; x++)
					{
						guint16 id = lrg_voxel_grid_get_voxel(c->grid, x, y, z, NULL);
						HeatSource *h = (id != LRG_VOXEL_AIR) ? g_hash_table_lookup(heat_by_block, GUINT_TO_POINTER((guint)id)) : NULL;
						gdouble d;

						if (h == NULL || h->lit)
							continue;
						d = sqrt((x + 0.5 - l[0]) * (x + 0.5 - l[0]) + (y - 0.5 - l[1]) * (y - 0.5 - l[1]) + (z + 0.5 - l[2]) * (z + 0.5 - l[2]));
						if (d <= h->radius)
							sum += h->heat * (1.0 - d / h->radius);
					}
		}
	}
	return MIN(sum, 25.0);
}

/*
 * tell_hot:
 *
 * Who is too hot learns why, and what to do about it (0.131), once a minute:
 * the number in the corner says neither.  @hottest is what warms them most, or
 * 0; without one it is what they wear, or the weather.
 */
static void
tell_hot(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	guint16          hottest
){
	const guint tps = MAX(self->tick_rate, 1u);
	const gchar *worn = NULL;
	gdouble best = 3.0;
	g_autofree gchar *what = NULL;
	g_autofree gchar *line = NULL;
	guint i;

	if (s->hot_told != 0 && region->ticks < s->hot_told + 60u * tps)
		return;
	s->hot_told = MAX(region->ticks, 1u);
	for (i = 0; s->armour != NULL && i < craft_inventory_get_size(s->armour); i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->armour, i);
		const gdouble *c = craft_item_stack_is_empty(st) ? NULL : g_hash_table_lookup(insulation_by_item, GUINT_TO_POINTER((guint)st->item));

		if (c != NULL && i != CRAFT_ARMOUR_OFFHAND && *c > best)
		{
			best = *c;
			worn = craft_item_registry_get(self->items, st->item)->name;
		}
	}
	if (hottest != LRG_VOXEL_AIR)
	{
		what = craft_recipe_humanize(lrg_voxel_block_registry_get_name(self->registry, hottest));
		line = g_strdup_printf("You are too hot: %s is close by. Get away from it.", what);
	}
	else if (worn != NULL)
	{
		what = craft_recipe_humanize(worn);
		line = g_strdup_printf("You are too hot: take off your %s.", what);
	}
	else
		line = g_strdup("You are too hot: go into the shade or into water.");
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
}

/* a roof: something solid within 24 blocks over the head */
static gboolean
sheltered(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	gint x = (gint)floor(s->pos[0]);
	gint z = (gint)floor(s->pos[2]);
	gint y;

	for (y = (gint)floor(s->pos[1]) + 2; y <= (gint)floor(s->pos[1]) + 24; y++)
	{
		if (!lrg_voxel_world_has_chunk(region->world, x >> CRAFT_CHUNK_SHIFT, y >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT))
			return FALSE;
		if (lrg_voxel_block_registry_is_collidable(self->registry, lrg_voxel_world_get_voxel(region->world, x, y, z)))
			return TRUE;
	}
	return FALSE;
}

/**
 * craft_needs_session_tick: (skip)
 * @self: the server
 * @region: the player's region (its thread)
 * @s: a player
 *
 * Every tick; does its work once a second while the mode has thirst or
 * warmth.
 */
void
craft_needs_session_tick(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);
	guint tps = MAX(self->tick_rate, 1u);
	gboolean survival = (s->mode == CRAFT_GAME_MODE_SURVIVAL && !s->dead);
	CraftNeedsWeather air;
	CraftWeather weather;
	LrgVoxelFluidSample wet;
	gboolean in_water;
	gdouble feels = 18.0;
	guint flags = 0;
	gboolean comfort = FALSE;
	gboolean cab_warm = FALSE;
	guint16 hottest = LRG_VOXEL_AIR;

	if (ms == NULL || (!ms->need_water && !ms->need_warmth))
		return;
	if (++s->needs_ticks < tps)
		return;
	s->needs_ticks = 0;
	load_data(self);
	memset(&air, 0, sizeof(air));
	in_water = craft_player_in_fluid(s, &wet) && wet.fluid == self->fluid.water && wet.volume > 0.0;
	craft_server_weather_at(self, (gint)floor(s->pos[0]), (gint)floor(s->pos[2]), &weather);

	/* 1. wetness: soaked in water, wetter in rain that reaches them, else drying */
	air.sheltered = sheltered(self, region, s);
	/* 0.60: inside a camper is under a roof; its running heater/AC holds it at 20 °C */
	{
		gboolean in_camper = FALSE;

		comfort = craft_mobile_grid_comfort(self, region, s, &in_camper);
		air.sheltered = air.sheltered || in_camper;
		/* (0.97) in a closed cab too: a driver froze to death, and got soaked,
		 * at the wheel of a running engine */
		if (craft_vehicles_cab(region, s, &cab_warm) || craft_railway_cab(self, s, &cab_warm))
			air.sheltered = TRUE;
	}
	air.raining = (weather.kind == CRAFT_WEATHER_RAIN || weather.kind == CRAFT_WEATHER_STORM) && !air.sheltered;
	air.heat = heat_near(self, region, s, &hottest);
	if (in_water)
		s->wetness = 1.0;
	else if (air.raining)
		s->wetness = MIN(1.0, s->wetness + 0.05);
	else
		s->wetness = MAX(0.0, s->wetness - (air.heat > 5.0 ? 0.05 : 0.01));

	/* 2. warmth */
	if (ms->need_warmth)
	{
		guint64 day_tick = craft_server_get_level_time(self) % 24000;

		air.temperature = weather.temperature;
		air.night = day_tick >= 13000 && day_tick < 23000;
		air.wetness = s->wetness;
		air.insulation = insulation_of(s);
		feels = craft_needs_feels(&air);
		if (comfort || (cab_warm && feels < 20.0))
			feels = 20.0;
		if (survival)
			s->body_temp = craft_needs_body_step(s->body_temp, craft_needs_body_target(feels), ms->warmth_rate, 1.0);
		else
			s->body_temp = CRAFT_NEEDS_BODY_NORMAL;
		switch (craft_needs_state(s->body_temp))
		{
		case CRAFT_NEEDS_STATE_FREEZING:
			if (region->ticks / tps % 5 == 0)
				craft_player_hurt_by(self, region, s, 1.0, "cold");
			/* freezing is cold too */
			G_GNUC_FALLTHROUGH;
		case CRAFT_NEEDS_STATE_COLD:
			s->food = MAX(0.0, s->food - 0.02);
			/* (0.119) in a car or a camper whose heater is off: nobody knows what
			 * the grille on the wall is.  Once a minute, and not as it warms up */
			if (!comfort && survival && (s->heater_told == 0 || region->ticks >= s->heater_told + 60u * tps))
			{
				CraftVehicle *v = craft_mobile_grid_aboard(region, s->pos);

				if (v != NULL && craft_vehicle_get_spec(v)->climate)
				{
					s->heater_told = MAX(region->ticks, 1u);
					craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)",
					                                              "You are cold, and the heater in here is off: it is the grille on the wall. Use it."));
				}
			}
			break;
		case CRAFT_NEEDS_STATE_HEATSTROKE:
			if (region->ticks / tps % 5 == 0)
				craft_player_hurt_by(self, region, s, 1.0, "heat");
			G_GNUC_FALLTHROUGH;
		case CRAFT_NEEDS_STATE_HOT:
			/* (not while it cools down already) */
			if (survival && craft_needs_body_target(feels) > s->body_temp)
				tell_hot(self, region, s, hottest);
			break;
		default:
			break;
		}
		flags |= 2u;
	}

	/* 3. thirst */
	if (ms->need_water)
	{
		if (survival && self->level->difficulty != CRAFT_DIFFICULTY_PEACEFUL)
			s->thirst = MAX(0.0, s->thirst - craft_needs_thirst_per_second(s->body_temp, s->sick, ms->water_rate));
		/* (0.132) before it hurts, and then every few minutes: what to do */
		if (survival && s->thirst <= 4.0 && self->level->difficulty != CRAFT_DIFFICULTY_PEACEFUL &&
		    (s->dry_told == 0 || region->ticks >= s->dry_told + 180u * tps))
		{
			s->dry_told = MAX(region->ticks, 1u);
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)",
			                                              "You are very thirsty. With nothing to drink, look at a lake or a river with an empty hand or a tool and use it."));
		}
		if (survival && s->thirst <= 0.0 && region->ticks / tps % 4 == 0)
			craft_player_hurt_by(self, region, s, 1.0, "thirst");
		flags |= 1u;
	}

	/* 4. sickness wears off */
	if (s->sick)
	{
		s->food = MAX(0.0, s->food - 0.05);
		if (s->sick_seconds > 0)
			s->sick_seconds--;
		if (s->sick_seconds == 0)
		{
			s->sick = FALSE;
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "You feel better."));
		}
		flags |= 4u;
	}
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_NEEDS, "(ddddu)", s->thirst, s->body_temp, s->wetness, feels, flags));
	s->health_dirty = TRUE;
}

/* whether the player looks at water within five blocks, with nothing before it */
static gboolean
looks_at_water(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	gdouble yaw = s->yaw * G_PI / 180.0;
	gdouble pitch = s->pitch * G_PI / 180.0;
	gdouble eye[3] = { s->pos[0], s->pos[1] + 1.62, s->pos[2] };
	gdouble dir[3] = { -sin(yaw) * cos(pitch), sin(pitch), -cos(yaw) * cos(pitch) };
	gdouble t;

	for (t = 0.0; t <= 5.0; t += 0.1)
	{
		gint c[3] = { (gint)floor(eye[0] + dir[0] * t), (gint)floor(eye[1] + dir[1] * t), (gint)floor(eye[2] + dir[2] * t) };
		guint16 id;

		if (!lrg_voxel_world_has_chunk(region->world, c[0] >> CRAFT_CHUNK_SHIFT, c[1] >> CRAFT_CHUNK_SHIFT, c[2] >> CRAFT_CHUNK_SHIFT))
			return FALSE;
		id = lrg_voxel_world_get_voxel(region->world, c[0], c[1], c[2]);
		if (id == self->fluid.water)
			return TRUE;
		if (id != LRG_VOXEL_AIR && lrg_voxel_block_registry_is_collidable(self->registry, id))
			return FALSE;
	}
	return FALSE;
}

/* fills an empty bottle from water the player looks at (dirty water) */
static gboolean
fill_bottle(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftItemStack held = *craft_inventory_get(s->inventory, s->selected);
	CraftItemStack dirty = { 0, 1, 0, 0 };

	dirty.item = craft_item_registry_lookup(self->items, "dirty_water_bottle");
	if (dirty.item == CRAFT_ITEM_NONE || !looks_at_water(self, region, s))
		return FALSE;
	held.count--;
	craft_inventory_set(s->inventory, s->selected, held.count > 0 ? &held : NULL);
	craft_session_give_item(self, region, s, &dirty);
	return TRUE;
}

/* the water was bad, by chance */
static void
turns_sick(
	CraftSession *s,
	gdouble       chance
){
	if (chance <= 0.0 || g_random_double() >= chance)
		return;
	s->sick = TRUE;
	s->sick_seconds = 60;
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "That water was bad: you feel sick."));
}

/*
 * scoops:
 *
 * Drinks out of the hand (0.132): with nothing in it, or a tool, at any water.
 * Who had no bottle died of thirst beside a lake.  Less than a bottle holds, and
 * as dirty.
 *
 * Returns: whether they drank
 */
static gboolean
scoops(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);
	guint64 now = region->ticks;

	if (ms == NULL || !ms->need_water || s->mode != CRAFT_GAME_MODE_SURVIVAL || s->thirst >= 20.0)
		return FALSE;
	/* (a handful takes a moment, however fast the key is pressed) */
	if (s->scooped != 0 && now >= s->scooped && now < s->scooped + MAX(self->tick_rate, 2u) / 2u)
		return FALSE;
	if (!looks_at_water(self, region, s))
		return FALSE;
	s->scooped = MAX(now, 1u);
	s->thirst = MIN(20.0, s->thirst + scoop_thirst);
	turns_sick(s, scoop_sick);
	s->health_dirty = TRUE;
	return TRUE;
}

/**
 * craft_needs_is_drink: (skip)
 * @self: the server
 * @item: an item's id
 *
 * Returns: whether it is something to drink (data/needs.yaml)
 */
gboolean
craft_needs_is_drink(
	CraftServer *self,
	guint16      item
){
	gboolean is;

	load_data(self);
	g_mutex_lock(&data_lock);
	is = g_hash_table_contains(drink_by_item, GUINT_TO_POINTER((guint)item));
	g_mutex_unlock(&data_lock);
	return is;
}

/**
 * craft_needs_drink: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player using what they hold
 *
 * Drinks what they hold if it is a drink (in any mode: water is still
 * water), or fills an empty bottle at water.
 *
 * Returns: whether the use was a drink or a fill
 */
gboolean
craft_needs_drink(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	const CraftItemStack *st = craft_inventory_get(s->inventory, s->selected);
	const CraftItemDef *def;
	Drink copy;
	Drink *d;
	CraftItemStack held;

	if (s->dead)
		return FALSE;
	load_data(self);
	def = craft_item_stack_is_empty(st) ? NULL : craft_item_registry_get(self->items, st->item);
	if (def == NULL || (def->kind == CRAFT_ITEM_KIND_TOOL && craft_combat_table_gun(self->combat, st->item) == NULL))
		return scoops(self, region, s);
	if (def != NULL && g_strcmp0(def->name, "empty_bottle") == 0)
		return fill_bottle(self, region, s);
	g_mutex_lock(&data_lock);
	d = g_hash_table_lookup(drink_by_item, GUINT_TO_POINTER((guint)st->item));
	if (d != NULL)
		copy = *d;
	g_mutex_unlock(&data_lock);
	if (d == NULL)
		return FALSE;
	/* without thirst in this mode (or full), a drink does nothing; leave it */
	{
		const CraftWorldModeSettings *ms = craft_server_mode_settings(self);

		if (ms == NULL || !ms->need_water || s->thirst >= 20.0)
			return FALSE;
	}
	s->thirst = MIN(20.0, s->thirst + copy.thirst);
	turns_sick(s, copy.sick);
	held = *st;
	held.count--;
	craft_inventory_set(s->inventory, s->selected, held.count > 0 ? &held : NULL);
	if (copy.returns != NULL)
	{
		CraftItemStack back = { 0, 1, 0, 0 };

		back.item = craft_item_registry_lookup(self->items, copy.returns);
		if (back.item != CRAFT_ITEM_NONE)
			craft_session_give_item(self, region, s, &back);
	}
	s->inv_dirty = TRUE;
	s->health_dirty = TRUE;
	return TRUE;
}
