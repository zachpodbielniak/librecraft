/* craft-world-physics.c - explosions, collapse and falling blocks
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * All three are plain block edits on one LrgVoxelWorld (a server shard),
 * returned as CraftBlockEdit records so the server can broadcast them and
 * spawn drops.  They never reach further than 2 x CRAFT_MAX_EXPLOSION_POWER
 * + 3 blocks from where they start, inside a tick region's 64-block
 * margin, so a region never edits another's blocks.
 *
 * Explosion: rays from the centre in every direction (the 16 x 16 x 16
 * cube surface), each starting with power x (0.7..1.3) and losing
 * (resistance + 0.3) x 0.3 per 0.3-block step; a block is destroyed when
 * a ray reaches it with strength left.  Strong walls shelter what is
 * behind them.
 *
 * Collapse: after a blast, solid groups in the area that no longer touch
 * anything outside it (face-connected) fall straight down as a unit and
 * land: towers whose base was blown out come down, bridges whose piers
 * went drop.  Liquids hold nothing up.  Cells in chunks that are not
 * loaded count as solid support, so nothing falls because of streaming.
 *
 * Falling blocks: sand and gravel (materials with `falls`) with air or
 * liquid under them drop until they land, and those stacked on them
 * follow.
 */

#include "librecraft.h"

#include <math.h>
#include <string.h>

#define MAX_GROUP (32768)

static gboolean
loaded(
	LrgVoxelWorld *world,
	gint           x,
	gint           y,
	gint           z
){
	CraftChunkPos c;

	craft_chunk_pos_from_block(x, y, z, &c);
	return lrg_voxel_world_has_chunk(world, c.x, c.y, c.z);
}

/*
 * holds:
 *
 * Whether a cell is solid for support: a non-air, non-liquid block, or a
 * cell whose chunk is not loaded.
 */
static gboolean
holds(
	LrgVoxelWorld *world,
	gint           x,
	gint           y,
	gint           z
){
	guint16 id;

	if (!loaded(world, x, y, z))
		return TRUE;
	id = lrg_voxel_world_get_voxel(world, x, y, z);
	if (id == LRG_VOXEL_AIR)
		return FALSE;
	return lrg_voxel_block_registry_get_render_mode(lrg_voxel_world_get_registry(world), id) != LRG_VOXEL_RENDER_LIQUID;
}

static void
record(
	GArray  *edits,
	gint     x,
	gint     y,
	gint     z,
	guint16  old_id,
	guint16  new_id
){
	CraftBlockEdit e;

	if (edits == NULL || old_id == new_id)
		return;
	e.x = x;
	e.y = y;
	e.z = z;
	e.old_id = old_id;
	e.new_id = new_id;
	g_array_append_val(edits, e);
}

/**
 * craft_world_explode:
 * @world: the world (a shard)
 * @materials: blast resistances
 * @center: (array fixed-size=3): the centre
 * @power: blast power (TNT is 4; clamped to %CRAFT_MAX_EXPLOSION_POWER)
 * @seed: per-explosion randomness
 * @edits: (element-type CraftBlockEdit): destroyed blocks are appended
 *
 * Destroys blocks; the caller runs craft_world_collapse() over the area
 * afterwards and decides about drops and chained TNT from @edits.
 */
void
craft_world_explode(
	LrgVoxelWorld      *world,
	CraftMaterialTable *materials,
	const gdouble      *center,
	gdouble             power,
	guint32             seed,
	GArray             *edits
){
	g_autoptr(GRand) rand = g_rand_new_with_seed(seed);
	g_autoptr(GHashTable) gone = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	gint i;
	gint j;
	gint k;

	g_return_if_fail(LRG_IS_VOXEL_WORLD(world));
	power = CLAMP(power, 0.0, CRAFT_MAX_EXPLOSION_POWER);
	lrg_voxel_world_begin_batch(world);
	for (i = 0; i < 16; i++)
	{
		for (j = 0; j < 16; j++)
		{
			for (k = 0; k < 16; k++)
			{
				gdouble dx;
				gdouble dy;
				gdouble dz;
				gdouble len;
				gdouble strength;
				gdouble px = center[0];
				gdouble py = center[1];
				gdouble pz = center[2];

				/* only the cube's surface: one ray per direction */
				if (i != 0 && i != 15 && j != 0 && j != 15 && k != 0 && k != 15)
					continue;
				dx = i / 15.0 * 2.0 - 1.0;
				dy = j / 15.0 * 2.0 - 1.0;
				dz = k / 15.0 * 2.0 - 1.0;
				len = sqrt(dx * dx + dy * dy + dz * dz);
				dx /= len;
				dy /= len;
				dz /= len;
				strength = power * (0.7 + g_rand_double(rand) * 0.6);
				while (strength > 0.0)
				{
					gint bx = (gint)floor(px);
					gint by = (gint)floor(py);
					gint bz = (gint)floor(pz);

					if (loaded(world, bx, by, bz))
					{
						guint16 id = lrg_voxel_world_get_voxel(world, bx, by, bz);

						if (id != LRG_VOXEL_AIR)
						{
							strength -= (craft_material_table_get(materials, id)->resistance + 0.3) * 0.3;
							if (strength > 0.0 && craft_material_table_get(materials, id)->hardness >= 0.0)
							{
								CraftBlockPos bp = { bx, by, bz };
								gint64 key;
								CraftChunkPos c;

								c.x = bp.x;
								c.y = bp.y;
								c.z = bp.z;
								key = craft_chunk_pos_key(&c);
								if (!g_hash_table_contains(gone, &key))
								{
									g_hash_table_add(gone, g_memdup2(&key, sizeof(key)));
									lrg_voxel_world_set_voxel(world, bx, by, bz, LRG_VOXEL_AIR);
									record(edits, bx, by, bz, id, LRG_VOXEL_AIR);
								}
							}
						}
					}
					px += dx * 0.3;
					py += dy * 0.3;
					pz += dz * 0.3;
					strength -= 0.225;
				}
			}
		}
	}
	lrg_voxel_world_end_batch(world);
}

/*
 * Cells of the box are indexed densely; the BFS marks each solid cell
 * with its group (or ANCHORED when the group reaches the box's faces).
 */
#define UNSEEN   (0)
#define ANCHORED (1)

typedef struct
{
	gint     min[3];
	gint     size[3];
	guint32 *mark;
} Box;

static gsize
idx(
	Box *b,
	gint x,
	gint y,
	gint z
){
	return ((gsize)(z - b->min[2]) * b->size[1] + (gsize)(y - b->min[1])) * b->size[0] + (gsize)(x - b->min[0]);
}

static gboolean
inside(
	Box *b,
	gint x,
	gint y,
	gint z
){
	return x >= b->min[0] && y >= b->min[1] && z >= b->min[2] &&
	       x < b->min[0] + b->size[0] && y < b->min[1] + b->size[1] && z < b->min[2] + b->size[2];
}

/**
 * craft_world_collapse:
 * @world: the world (a shard)
 * @materials: the material table (unused today; per-material strength later)
 * @min: (array fixed-size=3): first cell of the area
 * @max: (array fixed-size=3): last cell (inclusive; edges up to 64)
 * @edits: (element-type CraftBlockEdit): changed cells are appended
 *
 * Drops every solid group inside the area that no longer connects to
 * anything outside it straight down until it lands.
 */
void
craft_world_collapse(
	LrgVoxelWorld      *world,
	CraftMaterialTable *materials,
	const gint         *min,
	const gint         *max,
	GArray             *edits
){
	Box b;
	gint x;
	gint y;
	gint z;
	guint32 next_group = 2;
	gsize total;
	GArray *queue;
	static const gint dirs[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };

	(void)materials;
	g_return_if_fail(LRG_IS_VOXEL_WORLD(world));
	for (x = 0; x < 3; x++)
	{
		b.min[x] = min[x];
		b.size[x] = CLAMP(max[x] - min[x] + 1, 1, 64);
	}
	total = (gsize)b.size[0] * b.size[1] * b.size[2];
	b.mark = g_new0(guint32, total);
	queue = g_array_new(FALSE, FALSE, sizeof(gint) * 3);

	for (z = b.min[2]; z < b.min[2] + b.size[2]; z++)
	{
		for (y = b.min[1]; y < b.min[1] + b.size[1]; y++)
		{
			for (x = b.min[0]; x < b.min[0] + b.size[0]; x++)
			{
				g_autoptr(GArray) members = NULL;
				gboolean anchored = FALSE;
				guint32 group;
				guint head;
				gint c[3];

				if (b.mark[idx(&b, x, y, z)] != UNSEEN || !holds(world, x, y, z))
					continue;

				/* flood one group; it is anchored if it touches the box's faces */
				group = next_group++;
				members = g_array_new(FALSE, FALSE, sizeof(gint) * 3);
				c[0] = x;
				c[1] = y;
				c[2] = z;
				g_array_set_size(queue, 0);
				g_array_append_val(queue, c);
				b.mark[idx(&b, x, y, z)] = group;
				for (head = 0; head < queue->len; head++)
				{
					gint cur[3];
					guint d;

					/*
					 * Copy the cell out: appending neighbours below may
					 * reallocate the queue, and a pointer into it would
					 * then read freed memory.
					 */
					memcpy(cur, &g_array_index(queue, gint, head * 3), sizeof(cur));
					g_array_append_vals(members, cur, 1);
					if (!loaded(world, cur[0], cur[1], cur[2]))
						anchored = TRUE;
					for (d = 0; d < 6; d++)
					{
						gint n[3];

						n[0] = cur[0] + dirs[d][0];
						n[1] = cur[1] + dirs[d][1];
						n[2] = cur[2] + dirs[d][2];
						if (!inside(&b, n[0], n[1], n[2]))
						{
							if (holds(world, n[0], n[1], n[2]))
								anchored = TRUE;
							continue;
						}
						if (b.mark[idx(&b, n[0], n[1], n[2])] != UNSEEN || !holds(world, n[0], n[1], n[2]))
							continue;
						b.mark[idx(&b, n[0], n[1], n[2])] = group;
						g_array_append_val(queue, n);
					}
				}
				if (anchored || members->len > MAX_GROUP)
					continue;

				/* the group floats: find how far it can fall as one piece */
				{
					gint drop = 64;
					guint m;
					guint16 *ids = g_new(guint16, members->len);

					for (m = 0; m < members->len; m++)
					{
						gint *cell = &g_array_index(members, gint, m * 3);
						gint d = 0;

						if (inside(&b, cell[0], cell[1] - 1, cell[2]) &&
						    b.mark[idx(&b, cell[0], cell[1] - 1, cell[2])] == group)
							continue;
						while (d < drop && !holds(world, cell[0], cell[1] - d - 1, cell[2]))
							d++;
						drop = MIN(drop, d);
					}
					if (drop > 0)
					{
						lrg_voxel_world_begin_batch(world);
						for (m = 0; m < members->len; m++)
						{
							gint *cell = &g_array_index(members, gint, m * 3);

							ids[m] = lrg_voxel_world_get_voxel(world, cell[0], cell[1], cell[2]);
							lrg_voxel_world_set_voxel(world, cell[0], cell[1], cell[2], LRG_VOXEL_AIR);
						}
						for (m = 0; m < members->len; m++)
						{
							gint *cell = &g_array_index(members, gint, m * 3);

							lrg_voxel_world_set_voxel(world, cell[0], cell[1] - drop, cell[2], ids[m]);
						}
						lrg_voxel_world_end_batch(world);
						/* net changes: vacated cells, then landed ones */
						for (m = 0; m < members->len; m++)
						{
							gint *cell = &g_array_index(members, gint, m * 3);
							guint16 now = lrg_voxel_world_get_voxel(world, cell[0], cell[1], cell[2]);

							record(edits, cell[0], cell[1], cell[2], ids[m], now);
						}
						for (m = 0; m < members->len; m++)
						{
							gint *cell = &g_array_index(members, gint, m * 3);

							record(edits, cell[0], cell[1] - drop, cell[2], LRG_VOXEL_AIR, ids[m]);
							/*
							 * The group came to rest on something: mark where it
							 * landed as seen, or the scan would find those cells
							 * again as a new group, split from the cells that
							 * landed on the group's old (already marked) places,
							 * and tear the structure apart.
							 */
							if (inside(&b, cell[0], cell[1] - drop, cell[2]))
								b.mark[idx(&b, cell[0], cell[1] - drop, cell[2])] = group;
						}
					}
					g_free(ids);
				}
			}
		}
	}
	g_array_unref(queue);
	g_free(b.mark);
}

/**
 * craft_world_settle_falling:
 * @world: the world (a shard)
 * @materials: which blocks fall
 * @x: a block X
 * @y: a block Y (usually just above a cell that emptied)
 * @z: a block Z
 * @edits: (element-type CraftBlockEdit): changed cells are appended
 *
 * Drops the falling blocks of the column from @y up, each until it lands.
 */
void
craft_world_settle_falling(
	LrgVoxelWorld      *world,
	CraftMaterialTable *materials,
	gint                x,
	gint                y,
	gint                z,
	GArray             *edits
){
	gint cy;

	g_return_if_fail(LRG_IS_VOXEL_WORLD(world));
	for (cy = y; cy < y + 64 && loaded(world, x, cy, z); cy++)
	{
		guint16 id = lrg_voxel_world_get_voxel(world, x, cy, z);
		gint land;

		if (id == LRG_VOXEL_AIR || !craft_material_table_get(materials, id)->falls)
			break;
		land = cy;
		while (land - 1 > cy - 64 && !holds(world, x, land - 1, z))
			land--;
		if (land == cy)
			continue;
		lrg_voxel_world_set_voxel(world, x, cy, z, LRG_VOXEL_AIR);
		lrg_voxel_world_set_voxel(world, x, land, z, id);
		record(edits, x, cy, z, id, LRG_VOXEL_AIR);
		record(edits, x, land, z, LRG_VOXEL_AIR, id);
	}
}
