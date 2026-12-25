/* craft-outages.c - what can go wrong with a datacenter (0.92)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Four things, each with a setting of its own (server.outages.*) and each
 * with an answer:
 *
 *   wear       servers wear out, the hotter the sooner; a circuit board
 *              mends one
 *   fires      a rack hot enough burns (craft-rack.c); an extinguisher puts
 *              it out
 *   thieves    in worlds with raiders, some come for the racks of somebody
 *              who is near; what they carry off is on their body when they
 *              are stopped
 *   break-ins  who has a gateway on the public net is tried now and then;
 *              firewalls hold them off, and disk shelves with backups make
 *              it short when they do not
 *
 * A break-in is an event of the game and no more: nobody gets to see or
 * change anything of anybody's, and no real network has a part in it.
 *
 * Nothing here comes near a hideout or somebody who is not playing.
 *
 * Threads: wear and thieves are on region threads; break-ins on the global
 * tick.  The table of who is locked out has a lock of its own, and nothing
 * is called under it.
 */
#include "craft-server-private.h"
#include "craft-internet.h"
#include "craft-rack.h"

#include <math.h>
#include <string.h>

#define DAY            (24000u)
#define WEAR_SECONDS   (150.0)    /* for one of CRAFT_SERVER_WORN steps, busy at 45 degrees */
#define THIEF_SECONDS  (8u)       /* it takes one to get a server out */
#define THIEF_REACH    (3.0)
#define THIEF_FROM     (26.0)     /* blocks from the rack they come from */
#define THIEF_TO       (40.0)
#define THIEF_LEAST_TF (100.0)    /* nobody comes for less */
#define SPRAY_REACH    (5.0)
#define LOCKED_HOURS   (3.0)      /* of the game's day */
#define LEAST_BREAK_TF (100.0)

struct _CraftOutages
{
	GMutex      lock;
	GHashTable *locked;     /* player, lower case → gint64*: monotonic time it is over */
	GHashTable *raided;     /* player, lower case → guint64*: the night thieves were rolled for */
	guint64     day;        /* break-ins of it are done */
	gboolean    wear;
	gboolean    thieves;
	gboolean    breakins;
};

/**
 * craft_outages_init: (skip)
 * @self: the server
 */
void
craft_outages_init(
	CraftServer *self
){
	CraftOutages *o = g_new0(CraftOutages, 1);

	g_mutex_init(&o->lock);
	o->locked = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	o->raided = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	o->day = G_MAXUINT64;
	o->wear = craft_config_get_boolean(self->config, "server.outages.wear");
	o->thieves = craft_config_get_boolean(self->config, "server.outages.thieves");
	o->breakins = craft_config_get_boolean(self->config, "server.outages.breakins");
	self->outages = o;
}

/**
 * craft_outages_free: (skip)
 * @self: the server, its regions stopped
 */
void
craft_outages_free(
	CraftServer *self
){
	if (self->outages == NULL)
		return;
	g_hash_table_unref(self->outages->locked);
	g_hash_table_unref(self->outages->raided);
	g_mutex_clear(&self->outages->lock);
	g_clear_pointer(&self->outages, g_free);
}

static void say (CraftSession *to, const gchar *format, ...) G_GNUC_PRINTF(2, 3);

static void
say(
	CraftSession *to,
	const gchar  *format,
	...
){
	g_autofree gchar *line = NULL;
	va_list args;

	if (to == NULL)
		return;
	va_start(args, format);
	line = g_strdup_vprintf(format, args);
	va_end(args);
	craft_session_send(to, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
}

/* ── wear ────────────────────────────────────────────────────────────── */

/**
 * craft_outages_wear: (skip)
 * @self: the server
 * @load: how busy a server is, 0 to 1
 * @temperature: its rack's
 * @dt: seconds
 *
 * A rack's region thread.
 *
 * Returns: steps of wear, of the CRAFT_SERVER_WORN it has in it, a server
 *   gathers in that time: a chance, so that they do not all go at once
 */
guint
craft_outages_wear(
	CraftServer *self,
	gdouble      load,
	gdouble      temperature,
	gdouble      dt
){
	gdouble steps;

	if (self->outages == NULL || !self->outages->wear)
		return 0;
	/* twice as quick for every twelve degrees more; idle a quarter of it */
	steps = dt / WEAR_SECONDS * pow(2.0, CLAMP((temperature - 45.0) / 12.0, -2.0, 5.0)) * (0.25 + 0.75 * CLAMP(load, 0.0, 1.0));
	return (guint)floor(steps + g_random_double());
}

/* ── break-ins ───────────────────────────────────────────────────────── */

/**
 * craft_outages_locked: (skip)
 * @self: the server
 * @owner: (nullable): a player
 *
 * Any thread.
 *
 * Returns: whether somebody broke into their network and their racks stand
 *   still
 */
gboolean
craft_outages_locked(
	CraftServer *self,
	const gchar *owner
){
	CraftOutages *o = self->outages;
	g_autofree gchar *key = NULL;
	gint64 *until;
	gboolean locked;

	if (o == NULL || owner == NULL)
		return FALSE;
	key = g_utf8_strdown(owner, -1);
	g_mutex_lock(&o->lock);
	until = g_hash_table_lookup(o->locked, key);
	locked = until != NULL && *until > g_get_monotonic_time();
	g_mutex_unlock(&o->lock);
	return locked;
}

/**
 * craft_outages_break_in: (skip)
 * @self: the server (its global tick)
 * @s: whose network
 * @strength: 1 to 5
 *
 * One attempt.  It has to be stronger than all firewalls on their network
 * together; with backups it is over in a third of the time.
 *
 * Returns: whether it got in
 */
gboolean
craft_outages_break_in(
	CraftServer  *self,
	CraftSession *s,
	guint         strength
){
	CraftOutages *o = self->outages;
	g_autofree gchar *who = g_utf8_strdown(s->name, -1);
	guint wall = craft_internet_firewalls(self, who);
	gdouble backup = craft_compute_storage(self, who);
	gdouble seconds;
	gint64 *until;

	if (o == NULL)
		return FALSE;
	if (wall >= strength)
	{
		craft_session_sound(s, "firewall");
		say(s, "Somebody tried to get into your network (strength %u). Your firewalls (%u) held.", strength, wall);
		return FALSE;
	}
	/* (however long an hour is made: ten minutes at most) */
	seconds = MIN(LOCKED_HOURS * craft_config_get_int(self->config, "server.compute.lease_hour_seconds"), 600.0) / (backup > 0.0 ? 3.0 : 1.0);
	until = g_new(gint64, 1);
	*until = g_get_monotonic_time() + (gint64)(seconds * G_USEC_PER_SEC);
	g_mutex_lock(&o->lock);
	g_hash_table_replace(o->locked, g_steal_pointer(&who), until);
	g_mutex_unlock(&o->lock);
	craft_session_sound(s, "break_in");
	say(s, "Somebody broke into your network (strength %u, your firewalls %u)! Your racks stand still for %.0f minutes%s.", strength, wall, ceil(seconds / 60.0),
	    backup > 0.0 ? ", with a backup to go back to" : "; a disk shelf with a backup would make that a third");
	return TRUE;
}

/**
 * craft_outages_tick: (skip)
 * @self: the server (its global tick)
 *
 * Once a game day, somebody tries the networks that are open to the public.
 */
void
craft_outages_tick(
	CraftServer *self
){
	CraftOutages *o = self->outages;
	guint64 day;
	GHashTableIter iter;
	gpointer v;

	if (o == NULL || !o->breakins || self->ticks % MAX(self->tick_rate, 1u) != 0)
		return;
	day = craft_server_get_level_time(self) / DAY;
	if (o->day == G_MAXUINT64)
		o->day = day;
	if (day == o->day)
		return;
	o->day = day;
	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftSession *s = v;
		g_autofree gchar *who = g_utf8_strdown(s->name, -1);
		CraftComputeTotals have;

		craft_compute_totals(self, who, &have);
		/* the more there is to have, the better who comes for it */
		if (have.gpu < LEAST_BREAK_TF || !craft_internet_is_public(self, who) || g_random_int_range(0, 3) != 0)
			continue;
		(void)craft_outages_break_in(self, s, (guint)CLAMP(g_random_int_range(1, 3) + (gint)floor(log10(have.gpu / LEAST_BREAK_TF)), 1, 5));
	}
}

/* ── fires ───────────────────────────────────────────────────────────── */

/**
 * craft_outages_use_item: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player who uses what they hold
 *
 * A fire extinguisher: puts out what burns where they point, and cools a
 * rack.
 *
 * Returns: whether they hold one (handled)
 */
gboolean
craft_outages_use_item(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	const CraftItemStack *held = craft_inventory_get(s->inventory, s->selected);
	const CraftItemDef *def = craft_item_stack_is_empty(held) ? NULL : craft_item_registry_get(self->items, held->item);
	gdouble yaw = s->yaw * G_PI / 180.0;
	gdouble pitch = s->pitch * G_PI / 180.0;
	gdouble dir[3] = { -sin(yaw) * cos(pitch), sin(pitch), -cos(yaw) * cos(pitch) };
	gdouble t;
	guint out = 0;

	if (def == NULL || g_strcmp0(def->name, "fire_extinguisher") != 0)
		return FALSE;
	/* Fix: CWE-770 - a burst takes its time */
	if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR || g_get_monotonic_time() - s->sprayed_at < G_USEC_PER_SEC / 2)
		return TRUE;
	s->sprayed_at = g_get_monotonic_time();
	for (t = 0.5; t <= SPRAY_REACH; t += 0.5)
	{
		gint c[3] = { (gint)floor(s->pos[0] + dir[0] * t), (gint)floor(s->pos[1] + CRAFT_PLAYER_EYE_HEIGHT + dir[1] * t), (gint)floor(s->pos[2] + dir[2] * t) };
		CraftBlockEntity *be;
		gint dx;
		gint dy;
		gint dz;

		if (!lrg_voxel_world_has_chunk(region->world, c[0] >> CRAFT_CHUNK_SHIFT, c[1] >> CRAFT_CHUNK_SHIFT, c[2] >> CRAFT_CHUNK_SHIFT))
			break;
		for (dx = -1; dx <= 1; dx++)
			for (dy = -1; dy <= 1; dy++)
				for (dz = -1; dz <= 1; dz++)
					out += craft_weather_put_out(self, region, c[0] + dx, c[1] + dy, c[2] + dz) ? 1 : 0;
		be = craft_region_block_entity_at(region, c[0], craft_parts_main_y(self, region, c[0], c[1], c[2]), c[2]);
		if (be != NULL && CRAFT_IS_RACK(be))
		{
			out += craft_rack_put_out(CRAFT_RACK(be)) ? 1 : 0;
			break;
		}
		/* not through a wall */
		if (lrg_voxel_block_registry_is_collidable(self->registry, lrg_voxel_world_get_voxel(region->world, c[0], c[1], c[2])))
			break;
	}
	craft_region_sound(self, region, "extinguisher", s->pos[0], s->pos[1] + 1.0, s->pos[2]);
	if (s->mode != CRAFT_GAME_MODE_CREATIVE)
	{
		CraftItemStack st = *held;

		st.damage++;
		craft_inventory_set(s->inventory, s->selected, (def->durability > 0 && st.damage >= def->durability) ? NULL : &st);
		s->inv_dirty = TRUE;
	}
	if (out > 0)
		say(s, "It is out.");
	return TRUE;
}

/**
 * craft_outages_mend: (skip)
 * @self: the server
 * @s: a player with a rack's window open
 * @entity: what their window shows
 * @id: the button
 * @arg: a unit
 *
 * On the player's region thread: a circuit board out of their pack mends a
 * worn server.
 *
 * Returns: whether that was the button (handled)
 */
gboolean
craft_outages_mend(
	CraftServer      *self,
	CraftSession     *s,
	CraftBlockEntity *entity,
	const gchar      *id,
	const gchar      *arg
){
	guint16 board = craft_item_registry_lookup(self->items, "circuit_board");
	guint i;

	if (!CRAFT_IS_RACK(entity) || g_strcmp0(id, "server:mend") != 0)
		return FALSE;
	for (i = 0; i < craft_inventory_get_size(s->inventory); i++)
	{
		CraftItemStack st = *craft_inventory_get(s->inventory, i);

		if (st.item != board || st.count == 0 || board == CRAFT_ITEM_NONE)
			continue;
		if (!craft_rack_mend(CRAFT_RACK(entity), (guint)g_ascii_strtoull(arg, NULL, 10)))
			return TRUE;
		st.count--;
		craft_inventory_set(s->inventory, i, st.count > 0 ? &st : NULL);
		s->inv_dirty = TRUE;
		s->container_dirty = TRUE;
		craft_session_sound(s, "mend");
		return TRUE;
	}
	say(s, "Mending a server takes a circuit board.");
	return TRUE;
}

/* ── thieves ─────────────────────────────────────────────────────────── */

/**
 * craft_outages_rob: (skip)
 * @self: the server
 * @region: a region (its thread)
 * @rack: a rack in it
 * @count: how many come
 *
 * Raiders at some distance from a rack, who make for it.
 *
 * Returns: how many there was room for
 */
guint
craft_outages_rob(
	CraftServer      *self,
	CraftTickRegion  *region,
	CraftBlockEntity *rack,
	guint             count
){
	const gchar *kind = craft_people_present_kind(self, "raider") ? "raider" : craft_people_present_kind(self, "bandit") ? "bandit" : NULL;
	gdouble post[3];
	guint n = 0;
	guint tries;
	gint x;
	gint y;
	gint z;

	if (kind == NULL)
		return 0;
	craft_block_entity_get_position(rack, &x, &y, &z);
	post[0] = x + 0.5;
	post[1] = y;
	post[2] = z + 0.5;
	for (tries = 0; tries < 60 * count && n < count; tries++)
	{
		gdouble a = g_random_double_range(0.0, 2.0 * G_PI);
		gdouble far = g_random_double_range(THIEF_FROM, THIEF_TO);
		gint px = (gint)floor(x + cos(a) * far);
		gint pz = (gint)floor(z + sin(a) * far);
		gint h;
		g_autoptr(CraftEntity) e = NULL;

		/* on the ground, under the open sky if there is one near this height */
		for (h = y + 12; h > y - 12; h--)
			if (lrg_voxel_world_has_chunk(region->world, px >> CRAFT_CHUNK_SHIFT, h >> CRAFT_CHUNK_SHIFT, pz >> CRAFT_CHUNK_SHIFT) &&
			    lrg_voxel_block_registry_is_collidable(self->registry, lrg_voxel_world_get_voxel(region->world, px, h, pz)))
				break;
		if (h <= y - 12 || h == y + 12 || lrg_voxel_world_get_voxel(region->world, px, h + 1, pz) != LRG_VOXEL_AIR ||
		    lrg_voxel_world_get_voxel(region->world, px, h + 2, pz) != LRG_VOXEL_AIR)
			continue;
		e = craft_human_new(kind);
		craft_human_set_district(CRAFT_HUMAN(e), CRAFT_THIEF_DISTRICT, post);
		craft_entity_set_position(e, px + 0.5, h + 1.0, pz + 0.5);
		craft_region_spawn(self, region, e);
		n++;
	}
	return n;
}

/* whether this is the first time tonight that thieves think of @owner */
static gboolean
first_tonight(
	CraftOutages *o,
	const gchar  *owner,
	guint64       day
){
	g_autofree gchar *key = g_utf8_strdown(owner, -1);
	guint64 *was;
	gboolean first;

	g_mutex_lock(&o->lock);
	was = g_hash_table_lookup(o->raided, key);
	first = was == NULL || *was != day;
	if (first)
		g_hash_table_replace(o->raided, g_steal_pointer(&key), g_memdup2(&day, sizeof(day)));
	g_mutex_unlock(&o->lock);
	return first;
}

/**
 * craft_outages_rack_tick: (skip)
 * @self: the server
 * @region: the rack's region (its thread)
 * @rack: a rack, once a second
 * @owner: (nullable): whose
 * @tf: graphics compute it has
 * @thief: (inout): seconds a thief has been at it
 */
void
craft_outages_rack_tick(
	CraftServer      *self,
	CraftTickRegion  *region,
	CraftBlockEntity *rack,
	const gchar      *owner,
	gdouble           tf,
	guint            *thief
){
	CraftOutages *o = self->outages;
	guint64 now = craft_server_get_level_time(self);
	gboolean at_it = FALSE;
	gdouble at[3];
	gint x;
	gint y;
	gint z;
	guint i;

	if (o == NULL || !o->thieves || owner == NULL)
		return;
	craft_block_entity_get_position(rack, &x, &y, &z);
	at[0] = x + 0.5;
	at[1] = y;
	at[2] = z + 0.5;
	if (craft_hideout_safe(self, at))
		return;
	/* 1. one who got here takes something */
	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		gdouble p[3];
		CraftItemStack st;

		if (!CRAFT_IS_HUMAN(e) || craft_entity_is_removed(e) || craft_human_get_district(CRAFT_HUMAN(e)) != CRAFT_THIEF_DISTRICT)
			continue;
		craft_entity_get_position(e, p);
		if (hypot(p[0] - at[0], p[2] - at[2]) > THIEF_REACH || fabs(p[1] - at[1]) > 3.0)
			continue;
		at_it = TRUE;
		if (++*thief < THIEF_SECONDS)
			break;
		*thief = 0;
		/* (a pack that is full takes nothing: it stays in the rack) */
		if (!craft_rack_steal(CRAFT_RACK(rack), &st))
			break;
		if (craft_human_carry(CRAFT_HUMAN(e), &st))
			say(craft_server_find_session(self, owner), "Somebody is stealing servers out of your rack at %d %d %d!", x, y, z);
		else
			craft_rack_give_back(CRAFT_RACK(rack), &st);
		break;
	}
	if (!at_it)
		*thief = 0;
	/* 2. by night, when the owner is about */
	if (now % DAY < 13000 || now % DAY > 20000 || tf < THIEF_LEAST_TF)
		return;
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (g_ascii_strcasecmp(s->name, owner) != 0 || s->dead || s->mode != CRAFT_GAME_MODE_SURVIVAL ||
		    hypot(s->pos[0] - at[0], s->pos[2] - at[2]) > 64.0)
			continue;
		/* Fix: CWE-799 - one roll a night for each player, not for each rack
		 * and not again for one who comes back */
		if (!first_tonight(o, s->name, now / DAY) || g_random_int_range(0, 6) != 0)
			break;
		if (craft_outages_rob(self, region, rack, 3) > 0)
			say(s, "Somebody has heard about your racks. Raiders are on their way!");
		break;
	}
}
