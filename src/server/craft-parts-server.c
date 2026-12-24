/* craft-parts-server.c - blocks two cells high, on the server
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Keeps the halves of a tall block (craft-parts.c) together: they are
 * placed together, whatever removes one removes the other, and loading a
 * chunk completes the ones generators and older worlds left as one block.
 *
 * The removal rule sits in craft_region_block_changed(), which every
 * change of a block passes through, so blasts, robots, zombies and
 * commands follow it without knowing about it.
 */

#include "librecraft.h"
#include "craft-server-private.h"

static gboolean
cell_loaded(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	return lrg_voxel_world_has_chunk(region->world, x >> CRAFT_CHUNK_SHIFT, y >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT);
}

/**
 * craft_parts_main_y: (skip)
 * @self: the server
 * @region: the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * Returns: the Y of the cell that stands for the block at (@x, @y, @z): the
 *   lower half for the top of a fridge (its contents and item are there),
 *   @y itself for anything else, doors included
 */
gint
craft_parts_main_y(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	/* down from part to part, to the one that has none below */
	while (cell_loaded(region, x, y, z) && cell_loaded(region, x, y - 1, z))
	{
		guint16 id = lrg_voxel_world_get_voxel(region->world, x, y, z);
		guint16 lower = craft_parts_lower(self->parts, id);

		if (lower == LRG_VOXEL_AIR || lower == id || lrg_voxel_world_get_voxel(region->world, x, y - 1, z) != lower)
			break;
		y--;
	}
	return y;
}

/**
 * craft_parts_has_room: (skip)
 * @self: the server
 * @region: the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @id: the block to place there
 *
 * Returns: whether the upper half of @id fits over (@x, @y, @z); %TRUE for a
 *   block that has none
 */
gboolean
craft_parts_has_room(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint16          id
){
	gint n = (gint)craft_parts_height(self->parts, id);
	gint i;

	for (i = 1; i < n; i++)
		if (y + i > self->level->max_y || !cell_loaded(region, x, y + i, z) ||
		    !craft_blocks_is_replaceable(self->registry, lrg_voxel_world_get_voxel(region->world, x, y + i, z)))
			return FALSE;
	return TRUE;
}

/**
 * craft_parts_stand: (skip)
 * @self: the server
 * @region: the region
 * @x: block X
 * @y: block Y of the lower half, already placed
 * @z: block Z
 *
 * Stands the upper half on a tall block, facing as the lower one does, and
 * tells the clients.  Does nothing for other blocks or without room.
 */
void
craft_parts_stand(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint16 id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	guint16 upper = craft_parts_upper(self->parts, id);
	guint16 state;
	g_autoptr(GArray) edits = NULL;
	CraftBlockEdit e;

	{
		gint dx;
		gint dz;
		guint16 lies = lrg_voxel_world_get_state(region->world, x, y, z);
		guint16 head = craft_parts_head_of(self->parts, id, lies, &dx, &dz);

		/* a bed's foot: its head goes behind it */
		if (head != LRG_VOXEL_AIR)
		{
			if (!cell_loaded(region, x + dx, y, z + dz) ||
			    !craft_blocks_is_replaceable(self->registry, lrg_voxel_world_get_voxel(region->world, x + dx, y, z + dz)))
				return;
			e.x = x + dx;
			e.y = y;
			e.z = z + dz;
			e.old_id = lrg_voxel_world_get_voxel(region->world, x + dx, y, z + dz);
			e.new_id = head;
			lrg_voxel_world_set_voxel(region->world, e.x, y, e.z, head);
			lrg_voxel_world_set_state(region->world, e.x, y, e.z, lies);
			edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
			g_array_append_val(edits, e);
			craft_region_apply_edits(self, region, edits, 0.0);
			return;
		}
	}
	if (upper == LRG_VOXEL_AIR || !craft_parts_has_room(self, region, x, y, z, id))
		return;
	/* the low byte belongs to the lower half's block entity */
	state = (guint16)((lrg_voxel_world_get_state(region->world, x, y, z) & ~(guint)CRAFT_BLOCK_STATE_OWN_MASK) |
	                  ((upper == id) ? CRAFT_DOOR_STATE_UPPER : 0u));
	e.x = x;
	e.y = y + 1;
	e.z = z;
	e.old_id = lrg_voxel_world_get_voxel(region->world, x, y + 1, z);
	e.new_id = upper;
	lrg_voxel_world_set_voxel(region->world, x, y + 1, z, upper);
	lrg_voxel_world_set_state(region->world, x, y + 1, z, state);
	edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	g_array_append_val(edits, e);
	craft_region_apply_edits(self, region, edits, 0.0);
	/* the middle of something three high carries its top */
	if (upper != id)
		craft_parts_stand(self, region, x, y + 1, z);
}

/**
 * craft_parts_block_changed: (skip)
 * @self: the server
 * @region: the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @old_id: what was there
 * @new_id: what is there now
 *
 * Half of a tall block went: the other half goes too.  When that is the
 * lower half, nobody has dropped the block yet (an upper half drops
 * nothing), so it drops here and is never lost.
 */
void
craft_parts_block_changed(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint16          old_id,
	guint16          new_id
){
	gint dx = 0;
	gint dy = 0;
	gint dz = 0;
	guint16 other;
	gboolean bed = craft_parts_is_bed(self->parts, old_id) && !craft_parts_is_bed(self->parts, new_id);
	g_autoptr(GArray) edits = NULL;
	CraftBlockEdit e;

	/* a door that opens or shuts is still a door */
	if (!bed && (!craft_parts_is_tall(self->parts, old_id) || craft_parts_is_tall(self->parts, new_id)))
		return;
	if (bed)
	{
		if (!craft_parts_bed_other(self->parts, region->world, x, y, z, old_id, &dx, &dz))
			return;
	}
	else
	{
		guint16 up = craft_parts_upper(self->parts, old_id);

		dy = craft_parts_other_half(self->parts, region->world, x, y, z, old_id);
		/* the middle of something three high went: its top goes too (which
		 * finds nothing below it any more), then what is under it */
		if (up != LRG_VOXEL_AIR && up != old_id && craft_parts_lower(self->parts, old_id) != LRG_VOXEL_AIR &&
		    cell_loaded(region, x, y + 1, z) && lrg_voxel_world_get_voxel(region->world, x, y + 1, z) == up)
		{
			g_autoptr(GArray) above = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));

			e.x = x;
			e.y = y + 1;
			e.z = z;
			e.old_id = up;
			e.new_id = LRG_VOXEL_AIR;
			lrg_voxel_world_set_voxel(region->world, x, y + 1, z, LRG_VOXEL_AIR);
			g_array_append_val(above, e);
			craft_region_apply_edits(self, region, above, 0.0);
		}
	}
	if ((dx == 0 && dy == 0 && dz == 0) || !cell_loaded(region, x + dx, y + dy, z + dz))
		return;
	other = lrg_voxel_world_get_voxel(region->world, x + dx, y + dy, z + dz);
	/* the half that carries the item: a lower half, a bed's foot */
	if (bed ? craft_material_table_get(self->materials, old_id)->drops_nothing : (dy < 0 && other != old_id))
	{
		g_autoptr(GArray) drops = craft_material_table_roll_drops(self->materials, other, NULL, g_random_int());
		gdouble pos[3] = { x + 0.5, y - 0.5, z + 0.5 };
		guint i;

		if (drops->len == 0 && !craft_material_table_get(self->materials, other)->drops_nothing)
		{
			CraftItemStack whole = { craft_item_registry_for_block(self->items, other), 1, 0, 0 };

			if (whole.item != CRAFT_ITEM_NONE)
				g_array_append_val(drops, whole);
		}
		for (i = 0; i < drops->len; i++)
			craft_region_spawn_item(self, region, pos, &g_array_index(drops, CraftItemStack, i), NULL);
	}
	e.x = x + dx;
	e.y = y + dy;
	e.z = z + dz;
	e.old_id = other;
	e.new_id = LRG_VOXEL_AIR;
	lrg_voxel_world_set_voxel(region->world, e.x, e.y, e.z, LRG_VOXEL_AIR);
	edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	g_array_append_val(edits, e);
	craft_region_apply_edits(self, region, edits, 0.0);
}

/**
 * craft_parts_is_spare_drop: (skip)
 * @self: the server
 * @edits: (element-type CraftBlockEdit): blocks removed together
 * @index: one of them
 *
 * A blast takes both halves of a door in one go; only one may drop.
 *
 * Returns: whether the edit is the upper half of a door also in @edits
 */
gboolean
craft_parts_is_spare_drop(
	CraftServer  *self,
	const GArray *edits,
	guint         index
){
	const CraftBlockEdit *e = &g_array_index(edits, CraftBlockEdit, index);
	guint under = 0;
	gboolean found = TRUE;

	if (craft_parts_upper(self->parts, e->old_id) != e->old_id || e->old_id == LRG_VOXEL_AIR)
		return FALSE;
	/* pair the column off from the bottom, as craft_parts_other_half() does */
	while (found && under < edits->len)
	{
		guint i;

		found = FALSE;
		for (i = 0; i < edits->len && !found; i++)
		{
			const CraftBlockEdit *o = &g_array_index(edits, CraftBlockEdit, i);

			found = o->x == e->x && o->z == e->z && o->y == e->y - 1 - (gint)under && o->old_id == e->old_id;
		}
		if (found)
			under++;
	}
	return (under & 1u) != 0;
}

/* completes the tall blocks of one layer; both chunks it joins are loaded */
static void
complete_layer(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             cx,
	gint             y,
	gint             cz
){
	gint x;
	gint z;

	for (z = cz * LRG_VOXEL_CHUNK_SIZE; z < (cz + 1) * LRG_VOXEL_CHUNK_SIZE; z++)
		for (x = cx * LRG_VOXEL_CHUNK_SIZE; x < (cx + 1) * LRG_VOXEL_CHUNK_SIZE; x++)
		{
			guint16 id = lrg_voxel_world_get_voxel(region->world, x, y, z);

			if (craft_parts_upper(self->parts, id) == LRG_VOXEL_AIR)
				continue;
			/* the upper half of an older door looks like one from now on */
			if (craft_parts_upper(self->parts, id) == id &&
			    craft_parts_other_half(self->parts, region->world, x, y, z, id) < 0)
			{
				guint16 state = lrg_voxel_world_get_state(region->world, x, y, z);

				if ((state & CRAFT_DOOR_STATE_UPPER) == 0)
				{
					state |= CRAFT_DOOR_STATE_UPPER;
					lrg_voxel_world_set_state(region->world, x, y, z, state);
					craft_region_broadcast_block_state(region, x, y, z, id, state);
				}
				continue;
			}
			if (lrg_voxel_world_get_voxel(region->world, x, y + 1, z) != LRG_VOXEL_AIR ||
			    craft_parts_other_half(self->parts, region->world, x, y, z, id) != 0)
				continue;
			/* two shelves already stacked are as tall as they should be */
			if (craft_parts_upper(self->parts, id) != id && lrg_voxel_world_get_voxel(region->world, x, y - 1, z) == id)
				continue;
			craft_parts_stand(self, region, x, y, z);
		}
}

/**
 * craft_parts_chunk_arrived: (skip)
 * @self: the server
 * @region: the region, idle
 * @cx: chunk X
 * @cy: chunk Y
 * @cz: chunk Z
 *
 * Completes the tall blocks standing across the border to the chunks above
 * and below, which the loader could not see (the rest it has done).
 * Called on the global thread; whichever chunk comes second settles it.
 */
void
craft_parts_chunk_arrived(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             cx,
	gint             cy,
	gint             cz
){
	gint i;

	for (i = 0; i <= 1; i++)
	{
		gint border = (cy + i) * LRG_VOXEL_CHUNK_SIZE;

		if (!lrg_voxel_world_has_chunk(region->world, cx, cy + i - 1, cz) ||
		    !lrg_voxel_world_has_chunk(region->world, cx, cy + i, cz))
			continue;
		complete_layer(self, region, cx, border - 1, cz);
		complete_layer(self, region, cx, border, cz);
	}
}
