/* craft-portals.c - portals between the overworld and the Deep: lighting
 * a frame, travelling, finding or building the portal on the other side,
 * and portals collapsing when their frame breaks
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 *   a frame    portal_frame blocks round a hole 2 wide and 3 tall, upright
 *              along X or along Z (the corners may be anything).  Using a
 *              portal igniter on one of its blocks fills the hole with
 *              portal (state bit 0: the plane runs along Z).
 *   breaking   a frame or portal block that goes takes every portal block
 *              joined to it with it.
 *   travel     standing in a portal (feet or head) for two seconds takes
 *              the player to the other world: an eighth of the distance in
 *              the Deep, eight times it back (craft-dimension.c).  They
 *              arrive where it leads and wait, unseen to harm, until the
 *              chunks around it are loaded; then they step out of a portal
 *              within 12 blocks there, or of a new one built on a small
 *              basalt brick platform in a cleared room 8 by 9 (on the ground
 *              above, on the floor above the lava below).  Five seconds
 *              must pass before a portal takes them again.
 *
 * Everything runs on the region thread of the player and the blocks.
 */

#include "craft-server-private.h"

#include <math.h>
#include <string.h>

#define TRAVEL_SECONDS   (2)
#define COOLDOWN_SECONDS (5)
#define SEARCH_RADIUS    (12)
#define SEARCH_DEPTH     (32)
#define MAX_COLLAPSE     (64)
#define AXIS_Z           (1u)    /* portal state bit 0 */

/* ── helpers ─────────────────────────────────────────────────────────── */

static guint16
block_id(
	CraftServer *self,
	const gchar *name
){
	return lrg_voxel_block_registry_lookup(self->registry, name);
}

static gboolean
loaded(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	return lrg_voxel_world_has_chunk(region->world, x >> CRAFT_CHUNK_SHIFT, y >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT);
}

static guint16
at(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	return loaded(region, x, y, z) ? lrg_voxel_world_get_voxel(region->world, x, y, z) : LRG_VOXEL_AIR;
}

/* edits: queued block changes, applied (broadcast, physics) at once */
static void
put(
	GArray          *edits,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint16          id,
	guint16          state
){
	CraftBlockEdit e;

	/* (0.97: into a chunk that is not there one would be made of this alone,
	 * and the ground never put into it) */
	if (!loaded(region, x, y, z))
		return;
	e.x = x;
	e.y = y;
	e.z = z;
	e.old_id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	e.new_id = id;
	if (e.old_id == id && lrg_voxel_world_get_state(region->world, x, y, z) == state)
		return;
	lrg_voxel_world_set_voxel(region->world, x, y, z, id);
	lrg_voxel_world_set_state(region->world, x, y, z, state);
	g_array_append_val(edits, e);
}

/* ── lighting a frame ────────────────────────────────────────────────── */

/* frame_at: the frame round the hole whose bottom corner is (x, y, z),
 * along X (@along_z FALSE) or Z, is whole and its hole open */
static gboolean
frame_at(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	gboolean         along_z,
	guint16          frame
){
	gint u;
	gint v;

	for (v = -1; v <= 3; v++)
		for (u = -1; u <= 2; u++)
		{
			gint bx = along_z ? x : x + u;
			gint bz = along_z ? z + u : z;
			gboolean ring = (u == -1 || u == 2 || v == -1 || v == 3);
			gboolean corner = (u == -1 || u == 2) && (v == -1 || v == 3);
			guint16 id;

			if (!loaded(region, bx, y + v, bz))
				return FALSE;
			id = lrg_voxel_world_get_voxel(region->world, bx, y + v, bz);
			if (corner)
				continue;
			if (ring && id != frame)
				return FALSE;
			if (!ring && id != LRG_VOXEL_AIR && !craft_blocks_is_replaceable(self->registry, id))
				return FALSE;
		}
	return TRUE;
}

/**
 * craft_portals_ignite: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player using a block
 * @x: the block's X
 * @y: its Y
 * @z: its Z
 *
 * A portal igniter on a portal frame: when the block is part of a whole
 * frame, its hole fills with portal.
 *
 * Returns: whether the use was an igniter on a frame (consumed)
 */
gboolean
craft_portals_ignite(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gint             x,
	gint             y,
	gint             z
){
	const CraftItemStack *held = craft_inventory_get(s->inventory, s->selected);
	const CraftItemDef *def = (held != NULL && !craft_item_stack_is_empty(held)) ? craft_item_registry_get(self->items, held->item) : NULL;
	guint16 frame = block_id(self, "portal_frame");
	guint16 portal = block_id(self, "portal");
	guint axis;

	if (def == NULL || g_strcmp0(def->name, "portal_igniter") != 0 || frame == LRG_VOXEL_AIR || portal == LRG_VOXEL_AIR ||
	    at(region, x, y, z) != frame)
		return FALSE;
	/* the clicked block is one of the ring's: try every hole it could be round */
	for (axis = 0; axis < 2; axis++)
	{
		gint u;
		gint v;

		for (v = -1; v <= 3; v++)
			for (u = -1; u <= 2; u++)
			{
				gint hx = (axis == 0) ? x - u : x;
				gint hz = (axis == 0) ? z : z - u;
				gint hy = y - v;

				if ((u >= 0 && u <= 1 && v >= 0 && v <= 2) || ((u == -1 || u == 2) && (v == -1 || v == 3)))
					continue;
				if (frame_at(self, region, hx, hy, hz, axis == 1, frame))
				{
					g_autoptr(GArray) edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
					gint a;
					gint b;

					for (b = 0; b < 3; b++)
						for (a = 0; a < 2; a++)
							put(edits, region, (axis == 0) ? hx + a : hx, hy + b, (axis == 0) ? hz : hz + a, portal,
							    (axis == 1) ? AXIS_Z : 0);
					craft_region_apply_edits(self, region, edits, 0.0);
					return TRUE;
				}
			}
	}
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)",
	                                              "A portal needs a frame 4 wide and 5 tall round an empty hole 2 wide and 3 tall."));
	return TRUE;
}

/**
 * craft_portals_block_changed: (skip)
 * @self: the server
 * @region: the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @old_id: what was there
 * @new_id: what is there now
 *
 * A frame or portal block gone: the portal blocks joined to it go too.
 */
void
craft_portals_block_changed(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint16          old_id,
	guint16          new_id
){
	static const gint dirs[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
	guint16 frame = block_id(self, "portal_frame");
	guint16 portal = block_id(self, "portal");
	g_autoptr(GArray) todo = NULL;
	g_autoptr(GArray) edits = NULL;
	guint n = 0;

	if (portal == LRG_VOXEL_AIR || old_id == new_id || (old_id != frame && old_id != portal))
		return;
	todo = g_array_new(FALSE, FALSE, sizeof(gint) * 3);
	edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	{
		gint p[3] = { x, y, z };

		g_array_append_val(todo, p);
	}
	while (todo->len > 0 && n < MAX_COLLAPSE)
	{
		gint p[3];
		guint d;

		memcpy(p, &g_array_index(todo, gint, (todo->len - 1) * 3), sizeof(p));
		g_array_set_size(todo, todo->len - 1);
		for (d = 0; d < 6; d++)
		{
			gint q[3] = { p[0] + dirs[d][0], p[1] + dirs[d][1], p[2] + dirs[d][2] };

			if (at(region, q[0], q[1], q[2]) != portal)
				continue;
			put(edits, region, q[0], q[1], q[2], LRG_VOXEL_AIR, 0);
			g_array_append_val(todo, q);
			n++;
		}
	}
	if (edits->len > 0)
		craft_region_apply_edits(self, region, edits, 0.0);
}

/* ── travelling ──────────────────────────────────────────────────────── */

static gboolean
in_portal(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	guint16 portal = block_id(self, "portal");
	gint x = (gint)floor(s->pos[0]);
	gint y = (gint)floor(s->pos[1]);
	gint z = (gint)floor(s->pos[2]);

	return portal != LRG_VOXEL_AIR && (at(region, x, y, z) == portal || at(region, x, y + 1, z) == portal);
}

static void
teleport(
	CraftSession *s,
	gdouble       x,
	gdouble       y,
	gdouble       z
){
	s->pos[0] = x;
	s->pos[1] = y;
	s->pos[2] = z;
	s->fall_peak = y;
	s->airborne = FALSE;
	s->moved = TRUE;
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_TELEPORT, "(ddddd)", x, y, z, s->yaw, s->pitch));
}

/* the height of the hole's bottom of a portal in the Deep: two over the
 * cavern's floor, or over the lava */
static gint
deep_level(
	CraftDeep *deep,
	gint       x,
	gint       z
){
	return MAX(craft_deep_floor_height(deep, x - CRAFT_DEEP_ORIGIN_X, z), craft_deep_lava_level(deep) + 2) + 2;
}

/* the column of the arrival and the band above and below it are loaded */
static gboolean
arrival_loaded(
	CraftTickRegion *region,
	gint             x,
	gint             lo,
	gint             hi,
	gint             z
){
	gint y;

	for (y = lo; y <= hi + CRAFT_CHUNK_SIZE; y += CRAFT_CHUNK_SIZE)
		/* (each of the four corners: over the corner of four chunks two of them
		 * were not asked for, and half a portal was built) */
		if (!loaded(region, x, MIN(y, hi), z) ||
		    !loaded(region, x - SEARCH_RADIUS, MIN(y, hi), z - SEARCH_RADIUS) || !loaded(region, x + SEARCH_RADIUS, MIN(y, hi), z + SEARCH_RADIUS) ||
		    !loaded(region, x - SEARCH_RADIUS, MIN(y, hi), z + SEARCH_RADIUS) || !loaded(region, x + SEARCH_RADIUS, MIN(y, hi), z - SEARCH_RADIUS))
			return FALSE;
	return TRUE;
}

/* build: a cleared space, a basalt brick platform, a frame along X with
 * its portal, at (x, y, z) its hole's bottom left; the player's spot */
static void
build(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	gdouble         *spot
){
	g_autoptr(GArray) edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	guint16 frame = block_id(self, "portal_frame");
	guint16 portal = block_id(self, "portal");
	guint16 floor = block_id(self, "basalt_bricks");
	gint bx;
	gint by;
	gint bz;

	/* a room 8 by 9 round it, so the far side is not a cupboard */
	for (bz = z - 4; bz <= z + 4; bz++)
		for (bx = x - 3; bx <= x + 4; bx++)
		{
			put(edits, region, bx, y - 2, bz, floor, 0);
			for (by = y - 1; by <= y + 5; by++)
				put(edits, region, bx, by, bz, LRG_VOXEL_AIR, 0);
		}
	for (by = y - 1; by <= y + 3; by++)
		for (bx = x - 1; bx <= x + 2; bx++)
		{
			gboolean ring = (bx == x - 1 || bx == x + 2 || by == y - 1 || by == y + 3);

			put(edits, region, bx, by, z, ring ? frame : portal, 0);
		}
	craft_region_apply_edits(self, region, edits, 0.0);
	/* in front of it, on the platform */
	spot[0] = x + 1.0;
	spot[1] = y - 1.0;
	spot[2] = z + 1.5;
}

/* arrive: find a portal near the target, or build one; FALSE while the
 * chunks are not there yet */
/* where a flight (craft_portals_send()) sets its passenger down: on the
 * ground at its target, or, in the crossing, on the ship's floor once that
 * is there.  Nothing is built.  FALSE: not yet */
static gboolean
land(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	gint tx = s->portal_target[0];
	gint ty = s->portal_target[1];
	gint tz = s->portal_target[2];
	gint lo = MAX(ty - SEARCH_DEPTH, self->level->min_y);
	gint hi = MIN(ty + SEARCH_DEPTH, self->level->max_y);
	gint d;

	if (!arrival_loaded(region, tx, lo, hi, tz))
		return FALSE;
	/* the nearest floor with room for a body, up or down */
	for (d = 0; d <= SEARCH_DEPTH; d++)
	{
		gint k;

		for (k = 0; k < ((d > 0) ? 2 : 1); k++)
		{
			gint y = ty + ((k == 0) ? d : -d);

			if (y - 1 < lo || y + 1 > hi ||
			    !lrg_voxel_block_registry_is_collidable(self->registry, at(region, tx, y - 1, tz)) ||
			    lrg_voxel_block_registry_is_collidable(self->registry, at(region, tx, y, tz)) ||
			    lrg_voxel_block_registry_is_collidable(self->registry, at(region, tx, y + 1, tz)))
				continue;
			teleport(s, tx + 0.5, y, tz + 0.5);
			return TRUE;
		}
	}
	/* in space there is no ground to wait for but the ship's */
	if (craft_dimension_at(tx, tz) == CRAFT_DIMENSION_TRANSIT)
		return FALSE;
	teleport(s, tx + 0.5, ty, tz + 0.5);
	return TRUE;
}

static gboolean
arrive(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	guint16 portal = block_id(self, "portal");
	gint tx = s->portal_target[0];
	gint ty = s->portal_target[1];
	gint tz = s->portal_target[2];
	gboolean below = craft_dimension_at(tx, tz) == CRAFT_DIMENSION_DEEP;
	CraftDeep *deep = below ? craft_world_generator_get_deep(self->generator) : NULL;
	gint lo;
	gint hi;
	gdouble spot[3];
	gint best = G_MAXINT;
	gint dx;
	gint dz;
	gint y;

	/* where it is built down there is known: that is what has to be loaded, and
	 * where one that stands already is looked for.  (0.97: it was the band round
	 * the target's height, and the cavern's floor may be under that: the
	 * platform was laid into a chunk that was not there yet, which then had
	 * nothing else in it, and who stepped off it fell out of the world) */
	if (deep != NULL)
		ty = deep_level(deep, tx, tz);
	lo = MAX(ty - SEARCH_DEPTH, self->level->min_y);
	hi = MIN(ty + SEARCH_DEPTH, self->level->max_y);
	if (!arrival_loaded(region, tx, lo, hi, tz))
		return FALSE;

	/* (one somebody built higher up is looked for as well, where that is loaded) */
	if (deep != NULL)
	{
		lo = MIN(lo, 64 - SEARCH_DEPTH);
		hi = MAX(hi, 64 + SEARCH_DEPTH);
	}
	/* 1. a portal within reach: step out in front of it */
	for (dz = -SEARCH_RADIUS; dz <= SEARCH_RADIUS; dz++)
		for (dx = -SEARCH_RADIUS; dx <= SEARCH_RADIUS; dx++)
			for (y = lo; y <= hi; y++)
			{
				gint d = dx * dx + dz * dz + (y - ty) * (y - ty) / 4;

				if (d >= best || at(region, tx + dx, y, tz + dz) != portal || at(region, tx + dx, y - 1, tz + dz) == portal)
					continue;
				best = d;
				spot[0] = tx + dx + 0.5;
				spot[1] = y;
				spot[2] = tz + dz + 0.5;
				/* out of the plane, onto the side that is open */
				if ((lrg_voxel_world_get_state(region->world, tx + dx, y, tz + dz) & AXIS_Z) != 0)
					spot[0] += lrg_voxel_block_registry_is_collidable(self->registry, at(region, tx + dx + 1, y, tz + dz)) ? -1.0 : 1.0;
				else
					spot[2] += lrg_voxel_block_registry_is_collidable(self->registry, at(region, tx + dx, y, tz + dz + 1)) ? -1.0 : 1.0;
			}
	if (best == G_MAXINT)
	{
		/* 2. none: build one where there is ground (or the Deep's floor) */
		gint gy = G_MININT;

		if (below)
			gy = (deep != NULL) ? ty - 2 : ty;
		else
		{
			for (y = hi; y > lo; y--)
				if (lrg_voxel_block_registry_is_collidable(self->registry, at(region, tx, y, tz)) &&
				    at(region, tx, y + 1, tz) == LRG_VOXEL_AIR)
				{
					gy = y;
					break;
				}
			if (gy == G_MININT)
				gy = ty;
		}
		/* the hole's bottom is two above the platform */
		build(self, region, tx, gy + 2, tz, spot);
	}
	teleport(s, spot[0], spot[1], spot[2]);
	return TRUE;
}

/**
 * craft_portals_session_tick: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player
 *
 * Each tick: counting time in a portal, setting off, arriving.
 */
void
craft_portals_session_tick(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	guint tps = MAX(self->tick_rate, 1u);

	if (s->portal_cooldown > 0)
		s->portal_cooldown--;
	if (s->portal_pending)
	{
		if (s->portal_flight ? land(self, region, s) : arrive(self, region, s))
			s->portal_pending = FALSE;
		return;
	}
	/* (0.52) a portal off the Earth leads nowhere: the way home is a capsule or a ship */
	if (s->dead || s->vehicle != 0 || s->mode == CRAFT_GAME_MODE_SPECTATOR || craft_dimension_at(s->pos[0], s->pos[2]) >= CRAFT_DIMENSION_MOON ||
	    !in_portal(self, region, s))
	{
		s->portal_ticks = 0;
		return;
	}
	if (++s->portal_ticks < TRAVEL_SECONDS * tps || s->portal_cooldown > 0)
		return;

	/* off: to where the portal leads, waiting there for the ground */
	{
		gdouble tx;
		gdouble tz;
		gint ty;
		CraftDimension to;
		gint b;

		craft_dimension_portal_target(s->pos[0], s->pos[2], &tx, &tz);
		to = craft_dimension_at(tx, tz);
		b = craft_dimension_border(to, self->level->border) - 16;
		if (to == CRAFT_DIMENSION_DEEP)
			tx = CRAFT_DEEP_ORIGIN_X + CLAMP(tx - CRAFT_DEEP_ORIGIN_X, -b, b);
		else
			tx = CLAMP(tx, -b, b);
		tz = CLAMP(tz, -b, b);
		/* (they wait at the height they arrive at, so that this is what is loaded:
		 * who sees only one chunk up and down waited for it at 64 for ever) */
		if (to == CRAFT_DIMENSION_DEEP)
		{
			CraftDeep *deep = craft_world_generator_get_deep(self->generator);

			ty = (deep != NULL) ? deep_level(deep, (gint)floor(tx), (gint)floor(tz)) : 64;
		}
		else
			ty = craft_world_generator_surface_height(self->generator, (gint)floor(tx), (gint)floor(tz)) + 1;
		memcpy(s->portal_from, s->pos, sizeof(s->portal_from));
		s->portal_target[0] = (gint)floor(tx);
		s->portal_target[1] = ty;
		s->portal_target[2] = (gint)floor(tz);
		s->portal_pending = TRUE;
		s->portal_flight = FALSE;
		s->portal_ticks = 0;
		s->portal_cooldown = COOLDOWN_SECONDS * tps;
		g_message("%s travels to the %s (%d %d %d)", s->name, craft_dimension_to_string(to), s->portal_target[0], ty,
		          s->portal_target[2]);
		teleport(s, tx + 0.5, ty + 0.5, tz + 0.5);
	}
}

/**
 * craft_portals_send: (skip)
 * @self: the server
 * @s: a player (its region's thread, or the global tick)
 * @x: block X to arrive at
 * @y: block Y (feet)
 * @z: block Z
 *
 * Sends a player somewhere far, as a portal does: they wait there, held,
 * until the ground around has loaded (0.52: the crew capsule, the return
 * capsule).
 */
void
craft_portals_send(
	CraftServer  *self,
	CraftSession *s,
	gint          x,
	gint          y,
	gint          z
){
	/* (or the seat would pull them back) */
	if (s->vehicle != 0 && s->region != NULL)
		craft_vehicles_dismount(self, s->region, s);
	s->portal_target[0] = x;
	s->portal_target[1] = y;
	s->portal_target[2] = z;
	s->portal_pending = TRUE;
	s->portal_flight = TRUE;
	s->portal_ticks = 0;
	s->portal_cooldown = COOLDOWN_SECONDS * MAX(self->tick_rate, 1u);
	teleport(s, x + 0.5, y + 0.5, z + 0.5);
}
