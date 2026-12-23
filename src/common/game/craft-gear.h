/* craft-gear.h - the grid inventory's data and placement rules (0.55)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_GEAR_H
#define CRAFT_GEAR_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include "craft-item.h"

G_BEGIN_DECLS

/**
 * CRAFT_GRID_MAX_GRIDS:
 *
 * The most grids one container (or the pockets) has.
 */
#define CRAFT_GRID_MAX_GRIDS (8)

/**
 * CRAFT_GRID_MAX_SIDE:
 *
 * The longest side of a grid or an item, cells.
 */
#define CRAFT_GRID_MAX_SIDE (16)

/**
 * CraftGearKind:
 * @CRAFT_GEAR_KIND_NONE: not a container
 * @CRAFT_GEAR_KIND_RIG: worn in the rig slot; gives grids
 * @CRAFT_GEAR_KIND_BACKPACK: worn in the backpack slot; gives grids
 * @CRAFT_GEAR_KIND_SECURE: worn in the secure container slot; kept through
 *   death with what is in it
 * @CRAFT_GEAR_KIND_CASE: carried in a grid; opened to use what is inside
 *
 * What sort of container an item is.
 */
typedef enum
{
	CRAFT_GEAR_KIND_NONE,
	CRAFT_GEAR_KIND_RIG,
	CRAFT_GEAR_KIND_BACKPACK,
	CRAFT_GEAR_KIND_SECURE,
	CRAFT_GEAR_KIND_CASE
} CraftGearKind;

/**
 * CraftGearAccepts:
 * @CRAFT_GEAR_ACCEPTS_ANY: anything
 * @CRAFT_GEAR_ACCEPTS_AMMO: rounds, arrows and shells
 * @CRAFT_GEAR_ACCEPTS_MEDS: medicine
 * @CRAFT_GEAR_ACCEPTS_WEAPONS: guns and melee weapons
 *
 * What a container's grids take.
 */
typedef enum
{
	CRAFT_GEAR_ACCEPTS_ANY,
	CRAFT_GEAR_ACCEPTS_AMMO,
	CRAFT_GEAR_ACCEPTS_MEDS,
	CRAFT_GEAR_ACCEPTS_WEAPONS
} CraftGearAccepts;

/**
 * CraftGridSize:
 * @w: width, cells
 * @h: height, cells
 *
 * The size of a grid or an item.
 */
typedef struct
{
	guint8 w;
	guint8 h;
} CraftGridSize;

/**
 * CraftGearContainer:
 * @kind: what sort
 * @n_grids: how many grids
 * @grids: their sizes
 * @accepts: what they take
 *
 * A container item's grids.
 */
typedef struct
{
	CraftGearKind    kind;
	guint            n_grids;
	CraftGridSize    grids[CRAFT_GRID_MAX_GRIDS];
	CraftGearAccepts accepts;
} CraftGearContainer;

/**
 * CraftGridItem:
 * @stack: the items
 * @size: its size unrotated (from the gear table when placed)
 * @grid: which grid of the container
 * @x: column of its top left cell
 * @y: row
 * @rotated: turned a quarter (width and height swapped)
 *
 * One stack placed in a container's grids.
 */
typedef struct
{
	CraftItemStack stack;
	CraftGridSize  size;
	guint8         grid;
	guint8         x;
	guint8         y;
	gboolean       rotated;
} CraftGridItem;

#define CRAFT_TYPE_GEAR_TABLE (craft_gear_table_get_type())
G_DECLARE_FINAL_TYPE(CraftGearTable, craft_gear_table, CRAFT, GEAR_TABLE, GObject)

CraftGearTable *
craft_gear_table_load(
	const gchar        *data_dir,
	CraftItemRegistry  *items,
	GError            **error
);

CraftGridSize
craft_gear_table_size_of(
	CraftGearTable *self,
	guint16         item
);

const CraftGearContainer *
craft_gear_table_container(
	CraftGearTable *self,
	guint16         item
);

const CraftGearContainer *
craft_gear_table_pockets(
	CraftGearTable *self
);

gboolean
craft_gear_table_accepts(
	CraftGearTable           *self,
	const CraftGearContainer *container,
	guint16                   item
);

/* ── placing in grids (pure) ─────────────────────────────────────────── */

gboolean
craft_grid_fits(
	const CraftGearContainer *container,
	const CraftGridItem      *placed,
	guint                     n_placed,
	gint                      skip,
	CraftGridSize             size,
	guint                     grid,
	gint                      x,
	gint                      y,
	gboolean                  rotated
);

gboolean
craft_grid_find_space(
	const CraftGearContainer *container,
	const CraftGridItem      *placed,
	guint                     n_placed,
	CraftGridSize             size,
	guint                    *grid,
	guint                    *x,
	guint                    *y,
	gboolean                 *rotated
);

gint
craft_grid_item_at(
	const CraftGridItem      *placed,
	guint                     n_placed,
	guint                     grid,
	gint                      x,
	gint                      y
);

G_END_DECLS

#endif /* CRAFT_GEAR_H */
