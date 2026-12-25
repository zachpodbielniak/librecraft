/* craft-ears.c - who hears a shot or a blast how loud, and what walls keep off (0.94)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * craft-hearing.c knows how loud things are; this asks the world for it.
 *
 *   shots     craft_ears_shot() for each round fired: everybody near whose ears
 *             it could harm gets a dose, the shooter too.
 *   blasts    craft_ears_blast() the same, and craft_ears_shelter(): how much of
 *             a blast gets round or through what stands between.
 *   windows   craft_ears_windows(): glass goes where the pressure is enough for
 *             it, by the published chance.
 *   healing   craft_ears_session_tick(): once a second; HEARING tells the
 *             client, which plays what is left (craft-client-ears.c).
 *
 * All of it runs on the thread of the region the noise is in, and touches only
 * that region's world and sessions.  Who is in another region is not harmed,
 * as they do not hear it either.
 *
 * What it costs: a way round is looked for only where the noise could still
 * harm in the open, and is remembered for half a second (automatic guns).
 */

#include "craft-server-private.h"

#include <math.h>
#include <string.h>

#define WAY_REACH     (24.0)   /* blocks */
#define WAY_TICKS     (10)     /* region ticks a way counts for */
#define WAYS_A_TICK   (12)
#define HARMLESS      (134.0)  /* decibels: a hundred of these are nothing */
#define WINDOW_REACH  (24)     /* blocks */
#define WINDOWS_MOST  (96)     /* of one blast */
#define TOLD_EVERY    (3)      /* seconds between HEARING while ears ring */

/* ── what is a wall ──────────────────────────────────────────────────── */

static gboolean
probe(
	gint     x,
	gint     y,
	gint     z,
	gpointer user_data
){
	CraftTickRegion *region = user_data;
	guint16 id = lrg_voxel_world_get_voxel(region->world, x, y, z);

	return id != LRG_VOXEL_AIR && craft_hearing_block_stops(lrg_voxel_world_get_registry(region->world), id,
	                                                        lrg_voxel_world_get_state(region->world, x, y, z));
}

/* Fix: CWE-770 - a way round is dear: so many are looked for in a region's
 * tick; whoever comes after that hears it straight or through the wall */
static gdouble
reach_left(
	CraftTickRegion *region,
	gdouble          wanted
){
	if (region->ways_tick != region->ticks + 1)
	{
		region->ways_tick = region->ticks + 1;
		region->ways = 0;
	}
	return (region->ways++ < WAYS_A_TICK) ? wanted : 0.0;
}

/* no air, no sound: outside on the Moon and Mars */
static gboolean
silent(
	CraftServer   *self,
	const gdouble *at
){
	return craft_dimension_airless(craft_dimension_at(at[0], at[2])) &&
	       !craft_space_room_has_air(self, (gint)floor(at[0]), (gint)floor(at[1]), (gint)floor(at[2]));
}

static void
ear_of(
	const CraftSession *s,
	gdouble            *out
){
	out[0] = s->pos[0];
	out[1] = s->pos[1] + CRAFT_PLAYER_EYE_HEIGHT;
	out[2] = s->pos[2];
}

/* the way from @from to @s's ears, not older than half a second */
static void
way_to(
	CraftTickRegion *region,
	CraftSession    *s,
	const gdouble   *from,
	CraftSoundWay   *out
){
	gdouble ear[3];
	gint key[6];
	guint k;

	ear_of(s, ear);
	for (k = 0; k < 3; k++)
	{
		key[k] = (gint)floor(from[k] * 2.0);
		key[3 + k] = (gint)floor(ear[k] * 2.0);
	}
	/* (ticks are a region's own: a later one that is far ahead is another's) */
	if (!s->way_known || memcmp(key, s->way_key, sizeof(key)) != 0 || region->ticks - s->way_tick >= WAY_TICKS)
	{
		gdouble d = sqrt((from[0] - ear[0]) * (from[0] - ear[0]) + (from[1] - ear[1]) * (from[1] - ear[1]) + (from[2] - ear[2]) * (from[2] - ear[2]));

		/* (the shooter's own ear is a metre off: nothing to look for) */
		(void)craft_hearing_way(from, ear, d < 2.0 ? 0.0 : reach_left(region, WAY_REACH), probe, region, &s->way);
		memcpy(s->way_key, key, sizeof(key));
		s->way_tick = region->ticks;
		s->way_known = TRUE;
	}
	*out = s->way;
}

/* ── what is worn ────────────────────────────────────────────────────── */

/**
 * craft_ears_worn: (skip)
 * @self: the server
 * @s: a player
 *
 * Returns: decibels the best of what they wear keeps off their ears
 */
gdouble
craft_ears_worn(
	CraftServer  *self,
	CraftSession *s
){
	gdouble best = 0.0;
	guint i;

	for (i = 0; self->hearing != NULL && s->armour != NULL && i < CRAFT_ARMOUR_N_SLOTS; i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->armour, i);
		const CraftEarSpec *e = craft_item_stack_is_empty(st) ? NULL : craft_hearing_table_ears(self->hearing, st->item);

		if (e != NULL)
			best = MAX(best, e->protects);
	}
	return best;
}

static void
expose(
	CraftServer  *self,
	CraftSession *s,
	gdouble       level
){
	if (craft_hearing_table_expose(self->hearing, &s->ears, level - craft_ears_worn(self, s), self->tinnitus))
		s->ears_dirty = TRUE;
}

/* whether @s has ears that can be harmed */
static gboolean
has_ears(
	const CraftSession *s
){
	return !s->dead && s->mode == CRAFT_GAME_MODE_SURVIVAL;
}

/* ── shots and blasts ────────────────────────────────────────────────── */

/**
 * craft_ears_shot: (skip)
 * @self: the server
 * @region: where it was fired
 * @item: the gun
 * @eye: (array fixed-size=3): the eye of whoever fires, or where the barrel begins
 * @dir: (array fixed-size=3): where it points (a unit vector)
 * @brake: a muzzle brake is fitted
 * @suppressed: a suppressor is
 *
 * What one round does to the ears around it.
 */
void
craft_ears_shot(
	CraftServer     *self,
	CraftTickRegion *region,
	guint16          item,
	const gdouble   *eye,
	const gdouble   *dir,
	gboolean         brake,
	gboolean         suppressed
){
	const CraftGunNoise *gun = (self->hearing != NULL) ? craft_hearing_table_gun(self->hearing, item) : NULL;
	gdouble muzzle[3];
	gdouble around;
	gdouble gain = 0.0;
	gdouble radius = 0.0;
	gboolean roomed = FALSE;
	guint i;
	guint k;

	if (gun == NULL || self->tinnitus <= 0.0)
		return;
	for (k = 0; k < 3; k++)
		muzzle[k] = eye[k] + dir[k] * gun->barrel;
	/* (a barrel poked into a wall ends before it) */
	if (probe((gint)floor(muzzle[0]), (gint)floor(muzzle[1]), (gint)floor(muzzle[2]), region))
		for (k = 0; k < 3; k++)
			muzzle[k] = eye[k] + dir[k] * 0.3;
	if (silent(self, muzzle))
		return;
	around = craft_hearing_table_gun_level(self->hearing, gun, -1.0, brake, suppressed);
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);
		gdouble ear[3];
		gdouble to[3];
		gdouble d;
		gdouble ahead;
		CraftSoundWay way;

		if (!has_ears(s))
			continue;
		ear_of(s, ear);
		for (k = 0; k < 3; k++)
			to[k] = ear[k] - muzzle[k];
		d = sqrt(to[0] * to[0] + to[1] * to[1] + to[2] * to[2]);
		/* the loudest it can be there, in the worst room */
		if (!isfinite(d) || around + 14.0 - 22.0 * log10(MAX(d / 6.0, 1.0)) < HARMLESS || silent(self, ear))
			continue;
		if (!roomed)
			craft_hearing_room(muzzle, probe, region, &gain, &radius);
		roomed = TRUE;
		way_to(region, s, muzzle, &way);
		ahead = craft_hearing_table_gun_level(self->hearing, gun,
		                                      acos(CLAMP((to[0] * dir[0] + to[1] * dir[1] + to[2] * dir[2]) / MAX(d, 1.0e-6), -1.0, 1.0)) *
		                                      180.0 / G_PI, brake, suppressed);
		expose(self, s, craft_hearing_at_ear(ahead, around, &way, gain, radius));
	}
}

/**
 * craft_ears_bang: (skip)
 * @self: the server
 * @region: where it was fired
 * @item: the gun
 * @eye: (array fixed-size=3): the eye of whoever fires, or where the barrel begins
 * @dir: (array fixed-size=3): where it points (a unit vector)
 *
 * A shot of somebody who is no player: heard, felt by ears, and a spark where
 * there is gas.  (A bow makes a sound and nothing else.)
 */
void
craft_ears_bang(
	CraftServer     *self,
	CraftTickRegion *region,
	guint16          item,
	const gdouble   *eye,
	const gdouble   *dir
){
	const CraftItemDef *def = craft_item_registry_get(self->items, item);
	g_autofree gchar *sound = g_strdup_printf("shot_%s", def != NULL ? def->name : "gun");
	guint i;

	for (i = 0; i < region->sessions->len; i++)
		craft_session_send(g_ptr_array_index(region->sessions, i),
		                   craft_packet_new_printf(CRAFT_PACKET_SOUND, "(sdddd)", sound, eye[0] + dir[0], eye[1] + dir[1], eye[2] + dir[2], 1.0));
	craft_ears_shot(self, region, item, eye, dir, FALSE, FALSE);
	if (self->hearing != NULL && craft_hearing_table_gun(self->hearing, item) != NULL)
		craft_gases_spark(self, region, eye);
}

/**
 * craft_ears_shelter: (skip)
 * @region: where a blast is
 * @from: (array fixed-size=3): the blast
 * @to: (array fixed-size=3): the middle of who or what is hit
 * @out_distance: (out): how far the blast goes to get there
 *
 * Returns: the part of its force that gets there, 1 in the open
 */
gdouble
craft_ears_shelter(
	CraftTickRegion *region,
	const gdouble   *from,
	const gdouble   *to,
	gdouble         *out_distance
){
	CraftSoundWay way;
	gdouble d = sqrt((to[0] - from[0]) * (to[0] - from[0]) + (to[1] - from[1]) * (to[1] - from[1]) + (to[2] - from[2]) * (to[2] - from[2]));

	/* (harm goes with the root of the pressure's part: a wall that takes 45
	 * decibels leaves a thirteenth, a corner half) */
	/* (a way much longer than the straight one brings nothing: not looked for) */
	if (craft_hearing_way(from, to, reach_left(region, CLAMP(2.5 * d, 4.0, 10.0)), probe, region, &way))
	{
		*out_distance = way.length;
		return 1.0;
	}
	*out_distance = way.length;
	return pow(10.0, -way.loss / 40.0);
}

/**
 * craft_ears_blast: (skip)
 * @self: the server
 * @region: where it is
 * @pos: (array fixed-size=3): the blast
 * @power: its power
 *
 * What it does to the ears around it.  After its hole is made: it is heard
 * through what it opened.
 */
void
craft_ears_blast(
	CraftServer     *self,
	CraftTickRegion *region,
	const gdouble   *pos,
	gdouble          power
){
	guint i;

	if (self->hearing == NULL || self->tinnitus <= 0.0 || silent(self, pos))
		return;
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);
		gdouble ear[3];
		CraftSoundWay way;
		gdouble d;

		if (!has_ears(s))
			continue;
		ear_of(s, ear);
		d = sqrt((ear[0] - pos[0]) * (ear[0] - pos[0]) + (ear[1] - pos[1]) * (ear[1] - pos[1]) + (ear[2] - pos[2]) * (ear[2] - pos[2]));
		if (!isfinite(d) || craft_hearing_table_blast_level(self->hearing, power, d) < HARMLESS || silent(self, ear))
			continue;
		(void)craft_hearing_way(pos, ear, reach_left(region, WAY_REACH), probe, region, &way);
		expose(self, s, craft_hearing_table_blast_level(self->hearing, power, MAX(way.length, d)) - way.loss);
	}
}

/**
 * craft_ears_windows: (skip)
 * @self: the server
 * @region: where the blast is
 * @pos: (array fixed-size=3): the blast
 * @power: its power
 * @edits: (element-type CraftBlockEdit): the panes that break are added
 *
 * Glass in sight of a blast goes by the pressure there.  The caller has asked
 * whether blocks may break.
 */
void
craft_ears_windows(
	CraftServer     *self,
	CraftTickRegion *region,
	const gdouble   *pos,
	gdouble          power,
	GArray          *edits
){
	gint at[3];
	gint reach;
	gint x;
	gint y;
	gint z;
	gdouble charge;
	guint broken = 0;

	if (self->hearing == NULL || self->glass == NULL || !isfinite(power) || silent(self, pos))
		return;
	/* Fix: CWE-770 - it reads seventy thousand blocks: once a tick for all blasts
	 * of a region (a pile of TNT goes off over many) */
	if (region->windows_tick == region->ticks + 1)
		return;
	region->windows_tick = region->ticks + 1;
	charge = craft_hearing_table_blast_charge(self->hearing);
	/* as far as one pane in twenty goes */
	for (reach = WINDOW_REACH; reach > 0; reach -= 2)
		if (lrg_blast_get_window_probability(craft_hearing_blast_pressure(power, charge, reach), 1.0) >= 0.05)
			break;
	at[0] = (gint)floor(pos[0]);
	at[1] = (gint)floor(pos[1]);
	at[2] = (gint)floor(pos[2]);
	for (y = -MIN(reach, 12); y <= MIN(reach, 16); y++)
		for (z = -reach; z <= reach; z++)
			for (x = -reach; x <= reach; x++)
			{
				guint16 id = lrg_voxel_world_get_voxel(region->world, at[0] + x, at[1] + y, at[2] + z);
				gdouble pane[3];
				gdouble d;
				CraftSoundWay way;
				CraftBlockEdit e;

				if (id == LRG_VOXEL_AIR || id >= self->n_glass || !self->glass[id] || broken >= WINDOWS_MOST)
					continue;
				/* Fix: CWE-863 - the blast may be outside a claim that keeps explosions
				 * out, the pane is not; and a bunker's stand like its walls */
				if (!craft_claims_area_allows(self, at[0] + x, at[2] + z, at[0] + x, at[2] + z, CRAFT_CLAIM_FLAG_EXPLOSIONS) ||
				    craft_train_sites_guards(self, at[0] + x, at[1] + y, at[2] + z))
					continue;
				pane[0] = at[0] + x + 0.5;
				pane[1] = at[1] + y + 0.5;
				pane[2] = at[2] + z + 0.5;
				d = sqrt((pane[0] - pos[0]) * (pane[0] - pos[0]) + (pane[1] - pos[1]) * (pane[1] - pos[1]) +
				         (pane[2] - pos[2]) * (pane[2] - pos[2]));
				if (d > reach || g_random_double() >= lrg_blast_get_window_probability(craft_hearing_blast_pressure(power, charge, d), 1.0))
					continue;
				/* in sight: a reach of 0 looks for no way round (the pane is no wall to itself) */
				if (!craft_hearing_way(pane, pos, 0.0, probe, region, &way))
					continue;
				e.x = at[0] + x;
				e.y = at[1] + y;
				e.z = at[2] + z;
				e.old_id = id;
				e.new_id = LRG_VOXEL_AIR;
				lrg_voxel_world_set_voxel(region->world, e.x, e.y, e.z, LRG_VOXEL_AIR);
				g_array_append_val(edits, e);
				broken++;
			}
}

/* ── healing ─────────────────────────────────────────────────────────── */

/**
 * craft_ears_session_tick: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player
 *
 * Ears heal by the second, and the client is told.
 */
void
craft_ears_session_tick(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	guint tps = MAX(self->tick_rate, 1u);

	(void)region;
	if (self->hearing == NULL)
		return;
	if (++s->ears_ticks >= tps)
	{
		gboolean rang = s->ears.ringing > 0.0;

		s->ears_ticks = 0;
		craft_hearing_table_recover(self->hearing, &s->ears, 1.0);
		if (rang && (s->ears.ringing <= 0.0 || ++s->ears_told >= TOLD_EVERY))
			s->ears_dirty = TRUE;
	}
	if (s->ears_dirty)
	{
		s->ears_dirty = FALSE;
		s->ears_told = 0;
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_HEARING, "(d)", s->ears.ringing));
	}
}

/**
 * craft_ears_init: (skip)
 * @self: the server
 * @error: return location for a #GError
 *
 * Loads data/hearing.yaml and finds the blocks that are glass.
 *
 * Returns: %FALSE when the file is broken
 */
gboolean
craft_ears_init(
	CraftServer  *self,
	GError      **error
){
	guint i;

	self->hearing = craft_hearing_table_load(NULL, self->items, error);
	if (self->hearing == NULL)
		return FALSE;
	self->tinnitus = craft_config_get_double(self->config, "server.gameplay.tinnitus");
	self->n_glass = lrg_voxel_block_registry_get_count(self->registry);
	self->glass = g_new0(guint8, self->n_glass);
	for (i = 1; i < self->n_glass; i++)
	{
		const gchar *name = lrg_voxel_block_registry_get_name(self->registry, (guint16)i);

		self->glass[i] = (name != NULL && strstr(name, "glass") != NULL && !g_str_has_prefix(name, "car_")) ? 1 : 0;
	}
	return TRUE;
}

/**
 * craft_ears_clear: (skip)
 * @self: the server
 */
void
craft_ears_clear(
	CraftServer *self
){
	g_clear_object(&self->hearing);
	g_clear_pointer(&self->glass, g_free);
	self->n_glass = 0;
}
