/* craft-oil.c - oil reservoirs: where they are, how big, what grade
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The world is cut into CRAFT_OIL_CELL-wide square cells; each holds a
 * reservoir with a 40 % chance.  Every number about it comes from
 * lrg_voxel_hash3() of the cell and the seed, so any thread, the world
 * generator and the server's machines compute the same reservoir without
 * storing it.  Depth stays clear of the bedrock band and of the surface:
 * the centre lies between 64 and 220 blocks below sea level (clamped to
 * the world's floor), the ellipsoid is wide and flat like a real trap.
 */

#include "librecraft.h"

#define CHANCE_PERCENT   (40)
#define SEA_LEVEL        (64)
#define FLOOR_MARGIN     (12)

G_DEFINE_BOXED_TYPE(CraftOilReservoir, craft_oil_reservoir, craft_oil_reservoir_copy, craft_oil_reservoir_free)

GType
craft_oil_grade_get_type(void)
{
	static gsize id = 0;
	static const GEnumValue values[] = {
		{ CRAFT_OIL_SWEET, "CRAFT_OIL_SWEET", "sweet" },
		{ CRAFT_OIL_SOUR, "CRAFT_OIL_SOUR", "sour" },
		{ CRAFT_OIL_HEAVY, "CRAFT_OIL_HEAVY", "heavy" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("CraftOilGrade"), values));
	return id;
}

/**
 * craft_oil_grade_to_string:
 * @grade: a grade
 *
 * Returns: (transfer none): "sweet", "sour" or "heavy"
 */
const gchar *
craft_oil_grade_to_string(
	CraftOilGrade grade
){
	switch (grade)
	{
	case CRAFT_OIL_SWEET: return "sweet";
	case CRAFT_OIL_SOUR: return "sour";
	case CRAFT_OIL_HEAVY: return "heavy";
	default: return "unknown";
	}
}

/**
 * craft_oil_reservoir_copy:
 * @self: a reservoir
 *
 * Returns: (transfer full): a copy
 */
CraftOilReservoir *
craft_oil_reservoir_copy(
	const CraftOilReservoir *self
){
	return g_memdup2(self, sizeof(*self));
}

/**
 * craft_oil_reservoir_free:
 * @self: (nullable): a reservoir
 */
void
craft_oil_reservoir_free(
	CraftOilReservoir *self
){
	g_free(self);
}

/**
 * craft_oil_reservoir_pool:
 * @seed: the world seed
 * @r: a reservoir
 * @radius: (out) (optional): the pool's basin radius in blocks (2 to 4)
 *
 * Whether a seeping reservoir opens on the surface as a pool of crude
 * instead of a seep (0.46, the overworld2 generator): one in four, by a
 * hash of the seed and the reservoir's centre, so the generator, the
 * prospector and the server agree without loading anything.  These are
 * part of the generator kind: changing them would change the terrain of
 * existing overworld2 worlds.
 *
 * Returns: %TRUE when @r opens as a pool
 */
gboolean
craft_oil_reservoir_pool(
	guint32                  seed,
	const CraftOilReservoir *r,
	gint                    *radius
){
	guint32 h;

	g_return_val_if_fail(r != NULL, FALSE);
	if (!r->seep)
		return FALSE;
	h = lrg_voxel_hash3(r->center[0], 0x0901, r->center[2], seed ^ 0x9e3779b9u);
	if (radius != NULL)
		*radius = 2 + (gint)((h >> 8) % 3u);
	return (h & 0xffu) < 64u;   /* 64 / 256: one in four */
}

/* whether a cell lies in a world where anything ever lived to become oil */
static gboolean
has_oil(
	gint cell_x,
	gint cell_z
){
	return craft_dimension_at(((gdouble)cell_x + 0.5) * CRAFT_OIL_CELL, ((gdouble)cell_z + 0.5) * CRAFT_OIL_CELL) == CRAFT_DIMENSION_OVERWORLD;
}

/**
 * craft_oil_reservoir_in_cell:
 * @seed: the world seed
 * @cell_x: cell X (block X / %CRAFT_OIL_CELL, rounded down)
 * @cell_z: cell Z
 * @min_y: the world's lowest Y
 * @out: (out caller-allocates): the reservoir, when there is one
 *
 * Only the overworld has oil: the other worlds are bands of the same map, and
 * until 0.97 a pumpjack on Mars pumped crude out of rock that held none.
 *
 * Returns: whether the cell has a reservoir
 */
gboolean
craft_oil_reservoir_in_cell(
	guint32            seed,
	gint               cell_x,
	gint               cell_z,
	gint               min_y,
	CraftOilReservoir *out
){
	guint32 h = lrg_voxel_hash3(cell_x, 0x0111, cell_z, seed ^ 0x0011u);
	gint lowest;
	gint depth;

	g_return_val_if_fail(out != NULL, FALSE);
	if (h % 100 >= CHANCE_PERCENT || !has_oil(cell_x, cell_z))
		return FALSE;

	/* size and shape */
	out->radius_h = 8 + (gint)(lrg_voxel_hash3(cell_x, 1, cell_z, seed ^ 0x0012u) % 13);   /* 8..20 */
	out->radius_v = 3 + (gint)(lrg_voxel_hash3(cell_x, 2, cell_z, seed ^ 0x0013u) % 5);    /* 3..7 */

	/* place: inside the cell with room for the radius, deep in the rock */
	out->center[0] = cell_x * CRAFT_OIL_CELL + out->radius_h +
	                 (gint)(lrg_voxel_hash3(cell_x, 3, cell_z, seed ^ 0x0014u) % (guint)(CRAFT_OIL_CELL - 2 * out->radius_h));
	out->center[2] = cell_z * CRAFT_OIL_CELL + out->radius_h +
	                 (gint)(lrg_voxel_hash3(cell_x, 4, cell_z, seed ^ 0x0015u) % (guint)(CRAFT_OIL_CELL - 2 * out->radius_h));
	depth = 64 + (gint)(lrg_voxel_hash3(cell_x, 5, cell_z, seed ^ 0x0016u) % 157);          /* 64..220 below sea */
	lowest = min_y + FLOOR_MARGIN + out->radius_v;
	out->center[1] = MAX(SEA_LEVEL - depth, lowest);

	/* contents */
	out->grade = (CraftOilGrade)(lrg_voxel_hash3(cell_x, 6, cell_z, seed ^ 0x0017u) % 3);
	out->volume = (guint64)(4.0 / 3.0 * G_PI * out->radius_h * out->radius_h * out->radius_v) * 1000u;
	out->pressure = 0.4 + (lrg_voxel_hash3(cell_x, 7, cell_z, seed ^ 0x0018u) % 61) / 100.0;   /* 0.4..1.0 */
	out->seep = (lrg_voxel_hash3(cell_x, 8, cell_z, seed ^ 0x0019u) % 3) == 0 || out->grade == CRAFT_OIL_HEAVY;
	return TRUE;
}

/**
 * craft_oil_reservoir_contains:
 * @self: a reservoir
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * Returns: whether the cell is inside the reservoir's ellipsoid
 */
gboolean
craft_oil_reservoir_contains(
	const CraftOilReservoir *self,
	gint                     x,
	gint                     y,
	gint                     z
){
	gdouble dx;
	gdouble dy;
	gdouble dz;

	g_return_val_if_fail(self != NULL, FALSE);
	dx = (gdouble)(x - self->center[0]) / self->radius_h;
	dy = (gdouble)(y - self->center[1]) / self->radius_v;
	dz = (gdouble)(z - self->center[2]) / self->radius_h;
	return dx * dx + dy * dy + dz * dz <= 1.0;
}

static gint
cell_of(
	gint v
){
	return (v >= 0) ? v / CRAFT_OIL_CELL : -((-v - 1) / CRAFT_OIL_CELL) - 1;
}

/**
 * craft_oil_reservoir_under:
 * @seed: the world seed
 * @x: block X
 * @z: block Z
 * @min_y: the world's lowest Y
 * @out: (out caller-allocates): the reservoir under the column
 *
 * Returns: whether the column (x, z) passes through a reservoir (where a
 *   well drilled straight down would strike oil)
 */
gboolean
craft_oil_reservoir_under(
	guint32            seed,
	gint               x,
	gint               z,
	gint               min_y,
	CraftOilReservoir *out
){
	CraftOilReservoir r;

	g_return_val_if_fail(out != NULL, FALSE);
	if (!craft_oil_reservoir_in_cell(seed, cell_of(x), cell_of(z), min_y, &r))
		return FALSE;
	if (!craft_oil_reservoir_contains(&r, x, r.center[1], z))
		return FALSE;
	*out = r;
	return TRUE;
}

/**
 * craft_oil_reservoir_nearest:
 * @seed: the world seed
 * @x: block X
 * @z: block Z
 * @range: how far to look horizontally, in blocks
 * @min_y: the world's lowest Y
 * @out: (out caller-allocates): the nearest reservoir
 *
 * Returns: whether a reservoir's centre lies within @range of (x, z)
 */
gboolean
craft_oil_reservoir_nearest(
	guint32            seed,
	gint               x,
	gint               z,
	gint               range,
	gint               min_y,
	CraftOilReservoir *out
){
	gint cx;
	gint cz;
	gdouble best = (gdouble)range * range;
	gboolean found = FALSE;

	g_return_val_if_fail(out != NULL, FALSE);
	for (cz = cell_of(z - range); cz <= cell_of(z + range); cz++)
	{
		for (cx = cell_of(x - range); cx <= cell_of(x + range); cx++)
		{
			CraftOilReservoir r;
			gdouble d;

			if (!craft_oil_reservoir_in_cell(seed, cx, cz, min_y, &r))
				continue;
			d = (gdouble)(r.center[0] - x) * (r.center[0] - x) + (gdouble)(r.center[2] - z) * (r.center[2] - z);
			if (d <= best)
			{
				best = d;
				*out = r;
				found = TRUE;
			}
		}
	}
	return found;
}

/* ── shale ───────────────────────────────────────────────────────────── */

#define SHALE_CHANCE_PERCENT (35)

/**
 * craft_shale_play_in_cell:
 * @seed: the world seed
 * @cell_x: cell X (blocks / %CRAFT_OIL_CELL, rounded down)
 * @cell_z: cell Z
 * @min_y: the world's lowest Y
 * @out: (out caller-allocates): the play
 *
 * Whether a cell holds a shale play (about a third do), and where: a layer
 * 4-9 blocks thick, 90-230 blocks below sea level, spreading 40-60 blocks
 * from its middle; 2-6 mB of oil per block of rock and 0.5-2 mB of gas
 * per mB of oil.  Every number is a hash of the seed and the cell, salted
 * apart from reservoirs, so a cell may hold both.
 *
 * Returns: whether the cell has one
 */
gboolean
craft_shale_play_in_cell(
	guint32         seed,
	gint            cell_x,
	gint            cell_z,
	gint            min_y,
	CraftShalePlay *out
){
	guint32 h = lrg_voxel_hash3(cell_x, 0x0222, cell_z, seed ^ 0x5a1eu);
	gint depth;

	g_return_val_if_fail(out != NULL, FALSE);
	if (h % 100 >= SHALE_CHANCE_PERCENT || !has_oil(cell_x, cell_z))
		return FALSE;
	out->radius = 40 + (gint)(lrg_voxel_hash3(cell_x, 11, cell_z, seed ^ 0x5a20u) % 21);         /* 40..60 */
	out->thickness = 4 + (gint)(lrg_voxel_hash3(cell_x, 12, cell_z, seed ^ 0x5a21u) % 6);       /* 4..9 */
	out->center[0] = cell_x * CRAFT_OIL_CELL + CRAFT_OIL_CELL / 2 +
	                 (gint)(lrg_voxel_hash3(cell_x, 13, cell_z, seed ^ 0x5a22u) % 9) - 4;
	out->center[2] = cell_z * CRAFT_OIL_CELL + CRAFT_OIL_CELL / 2 +
	                 (gint)(lrg_voxel_hash3(cell_x, 14, cell_z, seed ^ 0x5a23u) % 9) - 4;
	depth = 90 + (gint)(lrg_voxel_hash3(cell_x, 15, cell_z, seed ^ 0x5a24u) % 141);            /* 90..230 */
	out->center[1] = MAX(SEA_LEVEL - depth, min_y + FLOOR_MARGIN + out->thickness);
	out->richness = 2.0 + (lrg_voxel_hash3(cell_x, 16, cell_z, seed ^ 0x5a25u) % 41) / 10.0;     /* 2..6 */
	out->gas_ratio = 0.5 + (lrg_voxel_hash3(cell_x, 17, cell_z, seed ^ 0x5a26u) % 16) / 10.0;    /* 0.5..2 */
	return TRUE;
}

/**
 * craft_shale_play_under:
 * @seed: the world seed
 * @x: block X
 * @z: block Z
 * @min_y: the world's lowest Y
 * @out: (out caller-allocates): the play
 *
 * Returns: whether a well at (x, z) reaches a shale play
 */
gboolean
craft_shale_play_under(
	guint32         seed,
	gint            x,
	gint            z,
	gint            min_y,
	CraftShalePlay *out
){
	CraftShalePlay p;
	gdouble dx;
	gdouble dz;

	g_return_val_if_fail(out != NULL, FALSE);
	if (!craft_shale_play_in_cell(seed, cell_of(x), cell_of(z), min_y, &p))
		return FALSE;
	dx = (gdouble)(x - p.center[0]);
	dz = (gdouble)(z - p.center[2]);
	if (dx * dx + dz * dz > (gdouble)p.radius * p.radius)
		return FALSE;
	*out = p;
	return TRUE;
}

/**
 * craft_shale_play_sector_volume:
 * @self: a play
 *
 * Returns: the oil one fracked well's sector holds (a
 *   %CRAFT_SHALE_SECTOR square of the layer), millibuckets
 */
guint64
craft_shale_play_sector_volume(
	const CraftShalePlay *self
){
	g_return_val_if_fail(self != NULL, 0);
	return (guint64)((gdouble)CRAFT_SHALE_SECTOR * CRAFT_SHALE_SECTOR * self->thickness * self->richness);
}
