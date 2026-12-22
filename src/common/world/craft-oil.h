/* craft-oil.h - oil reservoirs: where they are, how big, what grade
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_OIL_H
#define CRAFT_OIL_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * CRAFT_OIL_CELL:
 *
 * Reservoirs are placed one at most per square cell of this many blocks.
 */
#define CRAFT_OIL_CELL (128)

/**
 * CraftOilGrade:
 * @CRAFT_OIL_SWEET: light, low sulphur: the most fuel per barrel
 * @CRAFT_OIL_SOUR: sulphurous: more heavy fractions
 * @CRAFT_OIL_HEAVY: thick: slow to pump, mostly heavy oil and bitumen
 *
 * What kind of crude a reservoir holds.
 */
typedef enum
{
	CRAFT_OIL_SWEET,
	CRAFT_OIL_SOUR,
	CRAFT_OIL_HEAVY
} CraftOilGrade;

GType
craft_oil_grade_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_OIL_GRADE (craft_oil_grade_get_type())

/**
 * CraftOilReservoir:
 * @center: the middle of the reservoir (block coordinates)
 * @radius_h: horizontal radius in blocks
 * @radius_v: vertical radius in blocks
 * @grade: what it holds
 * @volume: what can be pumped from it, in millibuckets
 * @pressure: 0..1: how fast it flows to a well (falls as it is pumped)
 * @seep: whether it shows on the surface as an oil seep
 *
 * One reservoir, a flattened ellipsoid of crude in the rock.  Reservoirs
 * are a pure function of the world seed and the cell, so the generator,
 * the prospector and pumpjacks agree on them without loading chunks.
 */
typedef struct
{
	gint          center[3];
	gint          radius_h;
	gint          radius_v;
	CraftOilGrade grade;
	guint64       volume;
	gdouble       pressure;
	gboolean      seep;
} CraftOilReservoir;

GType
craft_oil_reservoir_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_OIL_RESERVOIR (craft_oil_reservoir_get_type())

CraftOilReservoir *
craft_oil_reservoir_copy(
	const CraftOilReservoir *self
);

void
craft_oil_reservoir_free(
	CraftOilReservoir *self
);

gboolean
craft_oil_reservoir_in_cell(
	guint32            seed,
	gint               cell_x,
	gint               cell_z,
	gint               min_y,
	CraftOilReservoir *out
);

/**
 * CRAFT_OIL_POOL_RING:
 *
 * Blocks of stained ground around an open oil pool's basin (0.46): a
 * tar rim one block wide, then stained ground.
 */
#define CRAFT_OIL_POOL_RING (3)

gboolean
craft_oil_reservoir_pool(
	guint32                  seed,
	const CraftOilReservoir *r,
	gint                    *radius
);

gboolean
craft_oil_reservoir_contains(
	const CraftOilReservoir *self,
	gint                     x,
	gint                     y,
	gint                     z
);

gboolean
craft_oil_reservoir_under(
	guint32            seed,
	gint               x,
	gint               z,
	gint               min_y,
	CraftOilReservoir *out
);

gboolean
craft_oil_reservoir_nearest(
	guint32            seed,
	gint               x,
	gint               z,
	gint               range,
	gint               min_y,
	CraftOilReservoir *out
);

const gchar *
craft_oil_grade_to_string(
	CraftOilGrade grade
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftOilReservoir, craft_oil_reservoir_free)

/* ── shale (0.26) ────────────────────────────────────────────────────── */

/**
 * CRAFT_SHALE_SECTOR:
 *
 * The square of shale (in blocks) one fracked well stimulates and drains;
 * a second well in the same sector shares what is left.
 */
#define CRAFT_SHALE_SECTOR (32)

/**
 * CraftShalePlay:
 * @center: the middle of the formation (its layer's middle Y)
 * @radius: how far it spreads, blocks
 * @thickness: the layer's thickness, blocks
 * @richness: oil a block of the rock gives when fracked, millibuckets
 * @gas_ratio: natural gas per millibucket of oil
 *
 * A shale formation: a thin, wide layer of tight rock holding oil and gas
 * that will not flow to a plain well (a pumpjack draws a trickle) until
 * it is fracked.  Like reservoirs, plays are a pure function of the seed
 * and a cell, never stored.
 */
typedef struct
{
	gint    center[3];
	gint    radius;
	gint    thickness;
	gdouble richness;
	gdouble gas_ratio;
} CraftShalePlay;

gboolean
craft_shale_play_in_cell(
	guint32         seed,
	gint            cell_x,
	gint            cell_z,
	gint            min_y,
	CraftShalePlay *out
);

gboolean
craft_shale_play_under(
	guint32         seed,
	gint            x,
	gint            z,
	gint            min_y,
	CraftShalePlay *out
);

guint64
craft_shale_play_sector_volume(
	const CraftShalePlay *self
);

G_END_DECLS

#endif /* CRAFT_OIL_H */
