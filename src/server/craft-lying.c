/* craft-lying.c - what lies on the ground where nobody is (0.97)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A thing on the ground lasts five minutes.  It used to be gone at once when
 * its area had no player any more: who died far from their spawn point lost
 * everything in the moment they came back, and so did everyone who left the
 * game with things lying about.  Now it is parked like vehicles, animals and
 * bodies: its five minutes stand still until somebody is near again, and
 * lying.yaml keeps it over a restart.  What somebody lost by dying is kept
 * for KEEP_DAYS game days, with somebody near as well (0.100), everything else for one; and when there is too
 * much, what nobody died for goes first, so that no litter, dropped on
 * purpose or not, pushes out anybody's belongings.
 *
 * Only the global tick touches the list, with the regions idle.
 */

#include "craft-server-private.h"

#include <math.h>

#define MAX_LYING (4096)
#define GIVE_UP     (1200u)  /* ticks a thing waits for the car it lay in, with somebody near */
#define KEEP_DAYS CRAFT_LYING_DAYS
#define FELL_WITHIN (96.0) /* blocks from where somebody died that their things roll, or a river carries them */

typedef struct
{
	gdouble        pos[3];
	guint          age;       /* ticks of its five minutes that are over */
	guint64        expires;   /* world time (ticks) it is forgotten at */
	guint32        of_dead;   /* who dropped it by dying (craft_lying_owner()), 0: nobody */
	CraftItemStack stack;
	guint64        aboard;    /* (0.127) the camper or car it lies in, 0: none */
	gdouble        at[3];     /* where in it */
	guint          waited;    /* ticks somebody was where it lay and that car was not (not saved) */
} Lying;

/* what a thing on the ground is, to be put down again */
static void
lying_record(
	CraftServer     *self,
	CraftItemEntity *item,
	Lying           *out
){
	craft_entity_get_position(CRAFT_ENTITY(item), out->pos);
	out->age = (guint)craft_entity_get_age(CRAFT_ENTITY(item));
	out->of_dead = craft_item_entity_get_of_dead(item);
	out->expires = craft_server_get_level_time(self) + (out->of_dead ? KEEP_DAYS : 1) * 24000;
	out->stack = *craft_item_entity_get_stack(item);
	craft_item_entity_aboard(item, &out->aboard, out->at);
	out->waited = 0;
}

/**
 * craft_lying_park: (skip)
 * @self: the server
 * @item: a thing whose area is unloading (the global tick)
 *
 * Keeps it for later.  When there are too many, the oldest go, those first
 * that nobody lost by dying.
 */
void
craft_lying_park(
	CraftServer     *self,
	CraftItemEntity *item
){
	Lying l;

	if (self->lying == NULL)
		self->lying = g_array_new(FALSE, FALSE, sizeof(Lying));
	lying_record(self, item, &l);
	if (l.stack.item == CRAFT_ITEM_NONE || l.stack.count == 0)
		return;
	/* Fix: CWE-770 - one player's litter must not push out what another died with */
	if (self->lying->len >= MAX_LYING)
	{
		guint i;

		for (i = 0; i < self->lying->len && g_array_index(self->lying, Lying, i).of_dead; i++)
			;
		if (i == self->lying->len && !l.of_dead)
			return;
		g_array_remove_index(self->lying, (i < self->lying->len) ? i : 0);
	}
	g_array_append_val(self->lying, l);
}

/**
 * craft_lying_unpark: (skip)
 * @self: the server
 *
 * What lies where a region is again goes back into it; what was kept too
 * long is forgotten (the global tick).
 */
void
craft_lying_unpark(
	CraftServer *self
){
	guint64 now = craft_server_get_level_time(self);
	guint left = 0;
	guint i;

	/* (what stays moves up as it goes: one pass, however many come back) */
	for (i = 0; self->lying != NULL && i < self->lying->len; i++)
	{
		Lying *l = &g_array_index(self->lying, Lying, i);
		CraftChunkPos c;
		CraftChunkPos under;
		gint64 skey;
		CraftTickRegion *owner;
		CraftEntity *e;

		if (now > l->expires)
			continue;
		/* (0.127) what lay in a car waits for the car, wherever that is now */
		if (l->aboard != 0)
		{
			guint k;

			for (k = 0; k < self->regions->len; k++)
			{
				CraftTickRegion *r = g_ptr_array_index(self->regions, k);
				CraftVehicle *car = craft_car_room_find(r, l->aboard);

				if (car != NULL && craft_vehicle_get_camper(car) != NULL)
				{
					lrg_voxel_grid_to_world(((CraftCamper *)craft_vehicle_get_camper(car))->grid, l->at, l->pos);
					break;
				}
			}
			if (k == self->regions->len)
			{
				CraftChunkPos lay;
				gint64 key;

				/* a car that is no more: then it lies where the car last was */
				craft_chunk_pos_from_block((gint)floor(l->pos[0]), (gint)floor(l->pos[1]), (gint)floor(l->pos[2]), &lay);
				key = craft_server_section_of_chunk(self, lay.x, lay.z);
				if (g_hash_table_lookup(self->section_owner, &key) != NULL && ++l->waited > GIVE_UP)
					l->aboard = 0;
				if (left != i)
					g_array_index(self->lying, Lying, left) = *l;
				left++;
				continue;
			}
		}
		craft_chunk_pos_from_block((gint)floor(l->pos[0]), (gint)floor(l->pos[1]), (gint)floor(l->pos[2]), &c);
		skey = craft_server_section_of_chunk(self, c.x, c.z);
		owner = g_hash_table_lookup(self->section_owner, &skey);
		/* not before there is ground for it to lie on, which may be the chunk
		 * below its own: it fell through before that had come */
		craft_chunk_pos_from_block((gint)floor(l->pos[0]), (gint)floor(l->pos[1] - 0.5), (gint)floor(l->pos[2]), &under);
		if (owner == NULL || !lrg_voxel_world_has_chunk(owner->world, c.x, c.y, c.z) ||
		    !lrg_voxel_world_has_chunk(owner->world, under.x, under.y, under.z))
		{
			if (left != i)
				g_array_index(self->lying, Lying, left) = *l;
			left++;
			continue;
		}
		e = craft_item_entity_new(&l->stack);
		craft_entity_set_position(e, l->pos[0], l->pos[1], l->pos[2]);
		craft_entity_set_age(e, l->age);
		craft_item_entity_set_of_dead(CRAFT_ITEM_ENTITY(e), l->of_dead);
		if (l->aboard != 0)
			craft_item_entity_set_aboard(CRAFT_ITEM_ENTITY(e), l->aboard, l->at);
		craft_entity_set_id(e, craft_server_next_id(self));
		g_ptr_array_add(owner->entities, e);
	}
	if (self->lying != NULL)
		g_array_set_size(self->lying, left);
}

/* a thing somebody lost by dying */
typedef struct
{
	gdouble pos[3];
	guint32 owner;
} OfDead;

/**
 * craft_lying_owner: (skip)
 * @name: a player's name
 *
 * The number that stands for a player on what they lost by dying, in
 * lying.yaml too: 0 is nobody and 1 somebody not known (files from before).
 *
 * Returns: 2 or more
 */
guint32
craft_lying_owner(
	const gchar *name
){
	return MAX(g_str_hash(name), 2u);
}

/**
 * craft_lying_of_dead: (skip)
 * @self: the server
 *
 * All that was lost by dying and still lies somewhere, near a player or
 * parked: gone through once, however many look for theirs in it.  Only the
 * global tick calls it, with the regions idle.
 *
 * Returns: (transfer full): for craft_lying_find()
 */
GArray *
craft_lying_of_dead(
	CraftServer *self
){
	GArray *out = g_array_new(FALSE, FALSE, sizeof(OfDead));
	guint i;
	guint j;

	for (i = 0; i < self->regions->len; i++)
	{
		CraftTickRegion *r = g_ptr_array_index(self->regions, i);

		for (j = 0; j < r->entities->len; j++)
		{
			CraftEntity *e = g_ptr_array_index(r->entities, j);
			OfDead d;

			if (!CRAFT_IS_ITEM_ENTITY(e) || craft_entity_is_removed(e))
				continue;
			d.owner = craft_item_entity_get_of_dead(CRAFT_ITEM_ENTITY(e));
			if (d.owner == 0)
				continue;
			craft_entity_get_position(e, d.pos);
			g_array_append_val(out, d);
		}
	}
	for (i = 0; self->lying != NULL && i < self->lying->len; i++)
	{
		const Lying *l = &g_array_index(self->lying, Lying, i);
		OfDead d;

		if (l->of_dead == 0)
			continue;
		d.owner = l->of_dead;
		memcpy(d.pos, l->pos, sizeof(d.pos));
		g_array_append_val(out, d);
	}
	return out;
}

/**
 * craft_lying_find: (skip)
 * @of_dead: what craft_lying_of_dead() found
 * @owner: whose things (craft_lying_owner())
 * @fell: (array fixed-size=3): where they died
 * @from: (array fixed-size=3): where they are now
 * @out: (out caller-allocates) (array fixed-size=3): the nearest to @from
 *
 * The way back leads to the things themselves.  They hang on a ledge or roll
 * down a shaft, and the arrow to the place of the death went out with nothing
 * found (0.97).
 *
 * Returns: whether anything of it is left
 */
gboolean
craft_lying_find(
	const GArray  *of_dead,
	guint32        owner,
	const gdouble *fell,
	const gdouble *from,
	gdouble       *out
){
	gdouble best = G_MAXDOUBLE;
	guint i;

	for (i = 0; i < of_dead->len; i++)
	{
		const OfDead *d = &g_array_index(of_dead, OfDead, i);
		gdouble away;

		/* Fix: CWE-200 - another's things are not shown: they gave away where
		 * somebody else had died */
		if ((d->owner != owner && d->owner != 1) || fabs(d->pos[0] - fell[0]) > FELL_WITHIN || fabs(d->pos[2] - fell[2]) > FELL_WITHIN)
			continue;
		away = hypot(hypot(d->pos[0] - from[0], d->pos[2] - from[2]), d->pos[1] - from[1]);
		if (away < best)
		{
			best = away;
			memcpy(out, d->pos, sizeof(d->pos));
		}
	}
	return best < G_MAXDOUBLE;
}

/* one line of lying.yaml */
static void
lying_write(
	CraftServer *self,
	GString     *out,
	const Lying *l
){
	const CraftItemDef *def = craft_item_registry_get(self->items, l->stack.item);

	if (def != NULL && l->stack.count > 0)
		g_string_append_printf(out, "  - [%.3f, %.3f, %.3f, %u, %" G_GUINT64_FORMAT ", %s, %u, %u, %u, %u",
		                       l->pos[0], l->pos[1], l->pos[2], l->age, l->expires, def->name,
		                       l->stack.count, l->stack.damage, l->stack.data, l->of_dead);
	else
		return;
	/* (world format 61) and in which camper or car */
	if (l->aboard != 0)
		g_string_append_printf(out, ", \"%" G_GUINT64_FORMAT "\", %.3f, %.3f, %.3f", l->aboard, l->at[0], l->at[1], l->at[2]);
	g_string_append(out, "]\n");
}

/**
 * craft_lying_save: (skip)
 * @self: the server
 *
 * Writes lying.yaml: everything on the ground, near somebody or not.
 */
void
craft_lying_save(
	CraftServer *self
){
	g_autofree gchar *path = NULL;
	g_autoptr(GString) out = NULL;
	g_autoptr(GError) error = NULL;
	gsize empty;
	guint pass;
	guint n = 0;
	guint i;
	guint j;

	if (self->world_dir == NULL)
		return;
	path = g_build_filename(self->world_dir, "lying.yaml", NULL);
	out = g_string_new("# What lies on the ground (0.97), written by the server: [x, y, z, age, forgotten at, item, count, wear, data, who lost it by dying]\nlying:\n");
	empty = out->len;
	/* what somebody lost by dying first, near a player or not: when there is
	 * more than fits, it is the litter that is left out */
	for (pass = 0; pass < 2; pass++)
	{
		for (i = 0; self->lying != NULL && i < self->lying->len && n < MAX_LYING; i++)
		{
			const Lying *l = &g_array_index(self->lying, Lying, i);

			if ((l->of_dead != 0) != (pass == 0))
				continue;
			lying_write(self, out, l);
			n++;
		}
		for (i = 0; i < self->regions->len; i++)
		{
			CraftTickRegion *r = g_ptr_array_index(self->regions, i);

			for (j = 0; j < r->entities->len && n < MAX_LYING; j++)
			{
				CraftEntity *e = g_ptr_array_index(r->entities, j);
				Lying l;

				if (!CRAFT_IS_ITEM_ENTITY(e) || craft_entity_is_removed(e) ||
				    (craft_item_entity_get_of_dead(CRAFT_ITEM_ENTITY(e)) != 0) != (pass == 0))
					continue;
				lying_record(self, CRAFT_ITEM_ENTITY(e), &l);
				lying_write(self, out, &l);
				n++;
			}
		}
	}
	if (out->len == empty)
		g_string_append(out, "  []\n");
	if (!g_file_set_contents_full(path, out->str, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0644, &error))
		g_warning("could not save lying.yaml: %s", error->message);
}

/**
 * craft_lying_load: (skip)
 * @self: the server
 * @error: return location for a #GError
 *
 * Reads lying.yaml.  A damaged line or an unknown item is skipped.
 *
 * Returns: whether the file (if any) could be read
 */
gboolean
craft_lying_load(
	CraftServer  *self,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(self->world_dir, "lying.yaml", NULL);
	g_autoptr(YamlParser) parser = NULL;
	guint64 last = craft_server_get_level_time(self) + KEEP_DAYS * 24000;
	YamlNode *root;
	YamlMapping *top;
	YamlSequence *list;
	guint i;

	if (self->lying == NULL)
		self->lying = g_array_new(FALSE, FALSE, sizeof(Lying));
	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return TRUE;
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_file(parser, path, error))
		return FALSE;
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	list = (top != NULL) ? yaml_mapping_get_sequence_member(top, "lying") : NULL;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && self->lying->len < MAX_LYING; i++)
	{
		YamlSequence *row = yaml_sequence_get_sequence_element(list, i);
		const CraftItemDef *def;
		const gchar *name;
		Lying l = { { 0.0, 0.0, 0.0 }, 0, 0, 0, { 0, 0, 0, 0 }, 0, { 0.0, 0.0, 0.0 }, 0 };
		guint k;

		if (row == NULL || (yaml_sequence_get_length(row) != 10 && yaml_sequence_get_length(row) != 14))
			continue;
		for (k = 0; k < 3; k++)
			l.pos[k] = yaml_sequence_get_double_element(row, k);
		name = yaml_sequence_get_string_element(row, 5);
		l.stack.item = (name != NULL) ? craft_item_registry_lookup(self->items, name) : CRAFT_ITEM_NONE;
		/* Fix: CWE-1284 - a place that is no number or out of the world, or an
		 * item nobody knows, is skipped; a count is never more than a stack */
		if (l.stack.item == CRAFT_ITEM_NONE || !isfinite(l.pos[0]) || !isfinite(l.pos[1]) || !isfinite(l.pos[2]) ||
		    !craft_dimension_in_border(self->level->border, l.pos[0], l.pos[2]) ||
		    l.pos[1] < self->level->min_y || l.pos[1] > self->level->max_y + 1)
			continue;
		def = craft_item_registry_get(self->items, l.stack.item);
		l.age = (guint)CLAMP(yaml_sequence_get_int_element(row, 3), 0, G_MAXINT32);
		l.expires = MIN((guint64)MAX(yaml_sequence_get_int_element(row, 4), 0), last);
		l.stack.count = (guint16)CLAMP(yaml_sequence_get_int_element(row, 6), 1, MAX(1, (gint)def->max_stack));
		l.stack.damage = (guint16)CLAMP(yaml_sequence_get_int_element(row, 7), 0, G_MAXUINT16);
		l.stack.data = (guint32)CLAMP(yaml_sequence_get_int_element(row, 8), 0, (gint64)G_MAXUINT32);
		l.of_dead = (guint32)CLAMP(yaml_sequence_get_int_element(row, 9), 0, (gint64)G_MAXUINT32);
		if (yaml_sequence_get_length(row) == 14)
		{
			const gchar *uid = yaml_sequence_get_string_element(row, 10);

			l.aboard = (uid != NULL) ? g_ascii_strtoull(uid, NULL, 10) : 0;
			for (k = 0; k < 3; k++)
			{
				l.at[k] = yaml_sequence_get_double_element(row, 11 + k);
				/* Fix: CWE-1284 - no place in any car: it lies where it was */
				if (!isfinite(l.at[k]) || l.at[k] < 0.0 || l.at[k] > 256.0)
					l.aboard = 0;
			}
		}
		g_array_append_val(self->lying, l);
	}
	return TRUE;
}
