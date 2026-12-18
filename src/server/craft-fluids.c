/* craft-fluids.c - water and lava that flow
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A fluid cell is a source (water, lava) or a flowing block whose number
 * is its distance from a source (water_flow_1..7, lava_flow_1..3).  An
 * update, scheduled whenever a block at or next to a fluid changes:
 *
 *   1. lava touching water hardens: a source into obsidian, a flow into
 *      cobblestone;
 *   2. a flow with no fluid above it and no neighbour nearer to a source
 *      dries up;
 *   3. fluid with air below falls (into a flow of level 1) and does not
 *      spread sideways while it can fall;
 *   4. otherwise it spreads sideways into air (and into farther flows of
 *      its kind) one level farther out, up to the kind's limit.
 *
 * Every change goes through craft_region_apply_edits(), which broadcasts
 * it and schedules the neighbours, so a flow advances one cell per update
 * (water every 5 ticks, lava every 30) and comes to rest when no update
 * changes anything.  Only cells in the region's own chunks are touched.
 */

#include "craft-server-private.h"

#define WATER (0)
#define LAVA  (1)

static const gchar *const source_names[2] = { "water", "lava" };
static const guint delays[2] = { 5, 30 };

/**
 * craft_fluids_init: (skip)
 * @self: the server (its registry loaded)
 *
 * Looks up the fluid blocks.
 */
void
craft_fluids_init(
	CraftServer *self
){
	guint kind;
	guint level;

	memset(self->fluid_ids, 0, sizeof(self->fluid_ids));
	for (kind = 0; kind < 2; kind++)
	{
		self->fluid_ids[kind][0] = lrg_voxel_block_registry_lookup(self->registry, source_names[kind]);
		self->fluid_max[kind] = 0;
		for (level = 1; level < 8; level++)
		{
			g_autofree gchar *name = g_strdup_printf("%s_flow_%u", source_names[kind], level);
			guint16 id = lrg_voxel_block_registry_lookup(self->registry, name);

			if (id == LRG_VOXEL_AIR)
				break;
			self->fluid_ids[kind][level] = id;
			self->fluid_max[kind] = level;
		}
	}
}

/* the kind and level of @id; FALSE when it is no fluid */
static gboolean
classify(
	CraftServer *self,
	guint16      id,
	guint       *kind,
	guint       *level
){
	guint k;
	guint l;

	if (id == LRG_VOXEL_AIR)
		return FALSE;
	for (k = 0; k < 2; k++)
		for (l = 0; l <= self->fluid_max[k]; l++)
			if (self->fluid_ids[k][l] == id)
			{
				*kind = k;
				*level = l;
				return TRUE;
			}
	return FALSE;
}

/**
 * craft_fluid_is_fluid: (skip)
 * @self: the server
 * @id: a block
 *
 * Returns: whether @id is water or lava, still or flowing
 */
gboolean
craft_fluid_is_fluid(
	CraftServer *self,
	guint16      id
){
	guint k;
	guint l;

	return classify(self, id, &k, &l);
}

/**
 * craft_fluid_is_source: (skip)
 * @self: the server
 * @id: a block
 *
 * Returns: whether @id is a fluid source (a bucket can take it)
 */
gboolean
craft_fluid_is_source(
	CraftServer *self,
	guint16      id
){
	guint k;
	guint l;

	return classify(self, id, &k, &l) && l == 0;
}

/**
 * craft_fluid_delay: (skip)
 * @self: the server
 * @id: a fluid block
 *
 * Returns: ticks between its updates
 */
guint
craft_fluid_delay(
	CraftServer *self,
	guint16      id
){
	guint k = WATER;
	guint l;

	classify(self, id, &k, &l);
	return delays[k];
}

/* the block at (x, y, z), or FALSE when its chunk is not in the region */
static gboolean
peek(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint16         *id
){
	CraftChunkPos c;

	if (y < self->level->min_y || y > self->level->max_y)
		return FALSE;
	craft_chunk_pos_from_block(x, y, z, &c);
	if (!lrg_voxel_world_has_chunk(region->world, c.x, c.y, c.z))
		return FALSE;
	*id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	return TRUE;
}

/* queues a change of (x, y, z) from @old to @id */
static void
change(
	CraftTickRegion *region,
	GArray          *edits,
	gint             x,
	gint             y,
	gint             z,
	guint16          old,
	guint16          id
){
	CraftBlockEdit e;

	lrg_voxel_world_set_voxel(region->world, x, y, z, id);
	e.x = x;
	e.y = y;
	e.z = z;
	e.old_id = old;
	e.new_id = id;
	g_array_append_val(edits, e);
}

/*
 * may_flow_into:
 *
 * Whether fluid of @kind arriving at @level may take a cell holding
 * @id: air, or a flow of the same kind that is farther from its source.
 */
static gboolean
may_flow_into(
	CraftServer *self,
	guint16      id,
	guint        kind,
	guint        level
){
	guint k;
	guint l;

	if (id == LRG_VOXEL_AIR)
		return TRUE;
	return classify(self, id, &k, &l) && k == kind && l > level;
}

/**
 * craft_fluid_update: (skip)
 * @self: the server
 * @region: the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * One update of the fluid at (x, y, z), if any (see the file comment).
 */
void
craft_fluid_update(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	static const gint side[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
	g_autoptr(GArray) edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	guint16 id;
	guint16 n;
	guint kind;
	guint level;
	guint k;
	guint l;
	guint i;

	if (!peek(self, region, x, y, z, &id) || !classify(self, id, &kind, &level))
		return;

	/* 1. lava meets water */
	if (kind == LAVA)
	{
		static const gint around[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };

		for (i = 0; i < 6; i++)
		{
			if (peek(self, region, x + around[i][0], y + around[i][1], z + around[i][2], &n) &&
			    classify(self, n, &k, &l) && k == WATER)
			{
				const gchar *into = (level == 0) ? "obsidian" : "cobblestone";

				change(region, edits, x, y, z, id, lrg_voxel_block_registry_lookup(self->registry, into));
				craft_region_apply_edits(self, region, edits, 0.0);
				return;
			}
		}
	}

	/* 2. a flow cut off from its source dries up */
	if (level > 0)
	{
		gboolean fed = peek(self, region, x, y + 1, z, &n) && classify(self, n, &k, &l) && k == kind;

		for (i = 0; !fed && i < 4; i++)
			fed = peek(self, region, x + side[i][0], y, z + side[i][1], &n) && classify(self, n, &k, &l) && k == kind &&
			      l < level;
		if (!fed)
		{
			change(region, edits, x, y, z, id, LRG_VOXEL_AIR);
			craft_region_apply_edits(self, region, edits, 0.0);
			return;
		}
	}

	/* 3. fall */
	if (peek(self, region, x, y - 1, z, &n) && self->fluid_max[kind] > 0 && may_flow_into(self, n, kind, 1))
	{
		if (n != self->fluid_ids[kind][1])
			change(region, edits, x, y - 1, z, n, self->fluid_ids[kind][1]);
	}
	/* 4. spread */
	else if (level < self->fluid_max[kind])
	{
		for (i = 0; i < 4; i++)
		{
			gint sx = x + side[i][0];
			gint sz = z + side[i][1];

			if (peek(self, region, sx, y, sz, &n) && may_flow_into(self, n, kind, level + 1))
				change(region, edits, sx, y, sz, n, self->fluid_ids[kind][level + 1]);
		}
	}
	if (edits->len > 0)
		craft_region_apply_edits(self, region, edits, 0.0);
}
