/* craft-building.h - buildings drawn block by block, for mods and lrgeditor
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_BUILDING_H
#define CRAFT_BUILDING_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include <libregnum.h>

#include "craft-world-edit.h"

G_BEGIN_DECLS

/**
 * CRAFT_BUILDING_MAX_SIDE:
 *
 * The most blocks a drawn building is wide or deep: what a lot holds.
 */
#define CRAFT_BUILDING_MAX_SIDE   (48)

/**
 * CRAFT_BUILDING_MAX_HEIGHT:
 *
 * The most layers a drawn building has, its floor slab counted.
 */
#define CRAFT_BUILDING_MAX_HEIGHT (64)

/**
 * CraftBuildingFace:
 * @CRAFT_BUILDING_FACE_STREET: it looks at the street
 * @CRAFT_BUILDING_FACE_BACK: … at the back of the lot
 * @CRAFT_BUILDING_FACE_LEFT: … to the left, seen from the street
 * @CRAFT_BUILDING_FACE_RIGHT: … to the right
 *
 * Which way a block of a drawn building looks, whichever way the building
 * stands.
 */
typedef enum
{
	CRAFT_BUILDING_FACE_STREET,
	CRAFT_BUILDING_FACE_BACK,
	CRAFT_BUILDING_FACE_LEFT,
	CRAFT_BUILDING_FACE_RIGHT
} CraftBuildingFace;

/**
 * CraftBuildingCell:
 * @block: the block (0: air)
 * @keep: leave whatever stands there; @block is ignored
 * @face: a #CraftBuildingFace, for blocks that have a front
 * @state: the rest of its state: a container's loot table (an index), or
 *   what the block itself keeps there
 *
 * One block of a drawn building.
 */
typedef struct
{
	guint16 block;
	guint8  keep;
	guint8  face;
	guint8  state;
} CraftBuildingCell;

/**
 * CraftBuilding:
 * @name: a plain name, unique among a world's buildings
 * @like: the kind of building it counts as (`house`, `store`, …): who
 *   lives or works there
 * @zones: (array zero-terminated=1): where it may stand
 * @weight: how often, beside the others that fit a lot
 * @size: width along the street, height, depth back from it
 * @floors: how many floors people look for beds and desks on
 * @floor_height: … each this high
 * @door: the front door: blocks from the left, and back from the street
 * @cells: (array): @size[0] × @size[1] × @size[2] blocks, by
 *   craft_building_cell()
 *
 * A building drawn from blocks.  Layer 0 is the floor slab, level with
 * the ground outside.
 */
typedef struct _CraftBuilding
{
	gchar             *name;
	gchar             *like;
	gchar            **zones;
	gdouble            weight;
	gint               size[3];
	gint               floors;
	gint               floor_height;
	gint               door[2];
	CraftBuildingCell *cells;
} CraftBuilding;

GType
craft_building_get_type(void) G_GNUC_CONST;

#define CRAFT_TYPE_BUILDING (craft_building_get_type())

CraftBuilding *
craft_building_copy(
	const CraftBuilding *self
);

void
craft_building_free(
	CraftBuilding *self
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftBuilding, craft_building_free)

CraftBuildingCell *
craft_building_cell(
	const CraftBuilding *self,
	gint                 u,
	gint                 y,
	gint                 v
);

CraftBuilding *
craft_building_load(
	const gchar            *path,
	LrgVoxelBlockRegistry  *registry,
	GError                **error
);

gchar *
craft_building_to_yaml(
	const CraftBuilding    *self,
	LrgVoxelBlockRegistry  *registry
);

GPtrArray *
craft_building_check(
	const CraftBuilding    *self,
	LrgVoxelBlockRegistry  *registry
);

CraftBuilding *
craft_building_capture(
	CraftWorldEdit       *edit,
	const CraftBlockPos  *min,
	const CraftBlockPos  *max,
	const gchar          *front,
	const gchar          *name,
	GError              **error
);

gboolean
craft_building_mark_loot(
	CraftBuilding          *self,
	LrgVoxelBlockRegistry  *registry,
	gint                    u,
	gint                    y,
	gint                    v,
	const gchar            *table,
	GError                **error
);

gboolean
craft_building_fill_loot(
	CraftBuilding          *self,
	LrgVoxelBlockRegistry  *registry,
	const gchar            *table,
	GError                **error
);

gint64
craft_building_mark_world_loot(
	CraftWorldEdit       *edit,
	const CraftBlockPos  *at,
	const gchar          *table,
	GError              **error
);

gint64
craft_building_place(
	const CraftBuilding  *self,
	CraftWorldEdit       *edit,
	const CraftBlockPos  *at,
	const gchar          *front,
	GError              **error
);

const gchar *const *
craft_building_get_likes(void);

const gchar *const *
craft_building_get_zones(void);

const gchar *const *
craft_building_get_loot_tables(void);

G_END_DECLS

#endif /* CRAFT_BUILDING_H */
