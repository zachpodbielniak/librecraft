/* craft-farming.h - crops by data/crops.yaml, farmland, sprinklers (0.42)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_FARMING_H
#define CRAFT_FARMING_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include "craft-block-entity.h"

G_BEGIN_DECLS

#define CRAFT_CROP_MAX_DROPS (4)

/**
 * CraftCropDrop:
 * @item: the item
 * @min: at least this many
 * @max: at most this many
 *
 * One line of what a ripe crop gives.
 */
typedef struct
{
	guint16 item;
	guint16 min;
	guint16 max;
} CraftCropDrop;

/**
 * CraftCrop:
 * @name: the crop block's name
 * @block: the crop block
 * @seed: the item that plants it
 * @farmland: grows on farmland (else on grass and dirt: bushes)
 * @stages: growth stages, the last ripe (2..4)
 * @chance: of growing a stage on a random tick, before the weather, water
 *   and fertility scale it
 * @ripe: what a ripe crop gives
 * @n_ripe: how many lines of @ripe
 * @unripe: what an unripe one gives (one of it)
 * @regrow: a bush picked by hand when ripe goes back to this stage (0: the
 *   crop is harvested by breaking it)
 * @cold: how well it bears winter, 0..1
 *
 * A crop from data/crops.yaml.  Its block's state is its stage.
 */
typedef struct
{
	gchar         *name;
	guint16        block;
	guint16        seed;
	gboolean       farmland;
	guint          stages;
	gdouble        chance;
	CraftCropDrop  ripe[CRAFT_CROP_MAX_DROPS];
	guint          n_ripe;
	guint16        unripe;
	guint          regrow;
	gdouble        cold;
} CraftCrop;

#define CRAFT_TYPE_CROP_TABLE (craft_crop_table_get_type())
G_DECLARE_FINAL_TYPE(CraftCropTable, craft_crop_table, CRAFT, CROP_TABLE, GObject)

CraftCropTable *
craft_crop_table_load(
	const gchar            *data_dir,
	LrgVoxelBlockRegistry  *blocks,
	CraftItemRegistry      *items,
	GError                **error
);

const CraftCrop *
craft_crop_table_for_block(
	CraftCropTable *self,
	guint16         block
);

const CraftCrop *
craft_crop_table_for_seed(
	CraftCropTable *self,
	guint16         item
);

guint
craft_crop_table_get_count(
	CraftCropTable *self
);

const CraftCrop *
craft_crop_table_get(
	CraftCropTable *self,
	guint           index
);

/* ── the sprinkler ───────────────────────────────────────────────────── */

#define CRAFT_TYPE_SPRINKLER (craft_sprinkler_get_type())
G_DECLARE_FINAL_TYPE(CraftSprinkler, craft_sprinkler, CRAFT, SPRINKLER, CraftBlockEntity)

CraftBlockEntity *
craft_sprinkler_new(void);

G_END_DECLS

#endif /* CRAFT_FARMING_H */
