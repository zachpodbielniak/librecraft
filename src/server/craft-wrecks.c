/* craft-wrecks.c - cars left in the street, on the server
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Keeps a wreck (src/common/world/craft-wreck.c) one thing: it is laid
 * whole, whatever takes a cell of it takes all of it, and its boot is
 * searched from any cell at its back.
 *
 * It is also where wrecks come from.  The generators still place the heap
 * of cubes that stood for a car until 0.119, since terrain that is out is
 * never changed (tests/test-golden.c), and older worlds have them saved.  A
 * heap nobody has touched becomes a wreck as soon as the chunks it is in
 * are loaded; one that somebody took a piece of stays as it is.
 */

#include "librecraft.h"
#include "craft-server-private.h"

#define MAX_LITRES    (31u)  /* what bits 10-14 of a wreck's state count */
#define TAKEN_SHIFT   (10)

static gboolean
cell_loaded(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	return lrg_voxel_world_has_chunk(region->world, x >> CRAFT_CHUNK_SHIFT, y >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT);
}

/* puts a block and notes the change */
static void
put(
	CraftTickRegion *region,
	GArray          *edits,
	gint             x,
	gint             y,
	gint             z,
	guint16          id,
	guint16          state
){
	CraftBlockEdit e;

	e.x = x;
	e.y = y;
	e.z = z;
	e.old_id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	e.new_id = id;
	lrg_voxel_world_set_voxel_full(region->world, x, y, z, id, state);
	g_array_append_val(edits, e);
}

static gboolean
is_any(
	CraftServer *self,
	guint16      id
){
	return craft_wreck_is_look(&self->wreck, id) || craft_wreck_is_part(&self->wreck, id);
}

/**
 * craft_wrecks_init: (skip)
 * @self: the server, its registry loaded
 *
 * Looks the blocks up once.
 */
void
craft_wrecks_init(
	CraftServer *self
){
	self->wrecks = craft_wreck_blocks_init(&self->wreck, self->registry);
	self->wreck_old[0] = lrg_voxel_block_registry_lookup(self->registry, "car_body_red");
	self->wreck_old[1] = lrg_voxel_block_registry_lookup(self->registry, "car_body_rust");
	self->wreck_old[2] = lrg_voxel_block_registry_lookup(self->registry, "car_tyre");
	self->wreck_old[3] = lrg_voxel_block_registry_lookup(self->registry, "car_trunk");
	self->wreck_old[4] = lrg_voxel_block_registry_lookup(self->registry, "glass");
	self->wreck_walls[0] = lrg_voxel_block_registry_lookup(self->registry, "car_wall_red");
	self->wreck_walls[1] = lrg_voxel_block_registry_lookup(self->registry, "car_wall_steel");
	self->wreck_walls[2] = lrg_voxel_block_registry_lookup(self->registry, "container_red");
	self->wreck_walls[3] = lrg_voxel_block_registry_lookup(self->registry, "container_green");
	self->wreck_walls[4] = lrg_voxel_block_registry_lookup(self->registry, "jersey_barrier");
}

/* ── one thing ───────────────────────────────────────────────────────── */

/**
 * craft_wrecks_main: (skip)
 * @self: the server
 * @region: the region
 * @x: (inout): block X
 * @y: (inout): block Y
 * @z: (inout): block Z
 *
 * From a cell at the back of a wreck to the half of its boot that holds
 * something.  Anything else stays as it is.
 */
void
craft_wrecks_main(
	CraftServer     *self,
	CraftTickRegion *region,
	gint            *x,
	gint            *y,
	gint            *z
){
	guint16 id = lrg_voxel_world_get_voxel(region->world, *x, *y, *z);
	CraftWreckCell cells[CRAFT_WRECK_CELLS];
	gint at[3];
	guint side;

	if (!self->wrecks || (id != self->wreck.tail && id != self->wreck.boot) ||
	    !craft_wreck_find(&self->wreck, region->world, *x, *y, *z, id, at))
		return;
	for (side = 0; side < 2; side++)
	{
		const CraftWreckCell *c = &cells[CRAFT_WRECK_CELLS - 1];

		craft_wreck_lay(&self->wreck, self->wreck.looks[0],
		                lrg_voxel_world_get_state(region->world, at[0], at[1], at[2]) >> CRAFT_BLOCK_STATE_FACING_SHIFT, side, cells);
		if (!cell_loaded(region, at[0] + c->dx, at[1] + c->dy, at[2] + c->dz) ||
		    lrg_voxel_world_get_voxel(region->world, at[0] + c->dx, at[1] + c->dy, at[2] + c->dz) != self->wreck.trunk)
			continue;
		*x = at[0] + c->dx;
		*y = at[1] + c->dy;
		*z = at[2] + c->dz;
		return;
	}
}

/**
 * craft_wrecks_has_room: (skip)
 * @self: the server
 * @region: the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @id: a wreck's block to place there
 * @state: its state
 *
 * Returns: whether all of it fits; %TRUE for any other block
 */
gboolean
craft_wrecks_has_room(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint16          id,
	guint16          state
){
	CraftWreckCell cells[CRAFT_WRECK_CELLS];
	guint i;

	if (!self->wrecks || !craft_wreck_is_look(&self->wreck, id))
		return TRUE;
	craft_wreck_lay(&self->wreck, id, state >> CRAFT_BLOCK_STATE_FACING_SHIFT, 0, cells);
	for (i = 1; i < CRAFT_WRECK_CELLS; i++)
		if (y + cells[i].dy > self->level->max_y || !cell_loaded(region, x + cells[i].dx, y + cells[i].dy, z + cells[i].dz) ||
		    !craft_blocks_is_replaceable(self->registry,
		                                 lrg_voxel_world_get_voxel(region->world, x + cells[i].dx, y + cells[i].dy, z + cells[i].dz)))
			return FALSE;
	return TRUE;
}

/**
 * craft_wrecks_stand: (skip)
 * @self: the server
 * @region: the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * Lays the rest of a wreck round its block, which is in place already.  Does
 * nothing for other blocks or without room.
 */
void
craft_wrecks_stand(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint16 id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	guint16 state = lrg_voxel_world_get_state(region->world, x, y, z);
	CraftWreckCell cells[CRAFT_WRECK_CELLS];
	g_autoptr(GArray) edits = NULL;
	guint i;

	if (!self->wrecks || !craft_wreck_is_look(&self->wreck, id) || !craft_wrecks_has_room(self, region, x, y, z, id, state))
		return;
	edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	craft_wreck_lay(&self->wreck, id, state >> CRAFT_BLOCK_STATE_FACING_SHIFT, 0, cells);
	for (i = 1; i < CRAFT_WRECK_CELLS; i++)
		put(region, edits, x + cells[i].dx, y + cells[i].dy, z + cells[i].dz, cells[i].id, cells[i].state);
	craft_region_apply_edits(self, region, edits, 0.0);
}

/**
 * craft_wrecks_block_changed: (skip)
 * @self: the server
 * @region: the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @old_id: what was there
 * @new_id: what is there now
 *
 * A cell of a wreck went: the rest of it goes too.  Whatever took the cell
 * has dropped what a wreck is worth (every part is worth the same); what was
 * in the boot and never looked at falls out here.
 */
void
craft_wrecks_block_changed(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint16          old_id,
	guint16          new_id
){
	CraftWreckCell cells[CRAFT_WRECK_CELLS];
	g_autoptr(GArray) edits = NULL;
	gint at[3] = { x, y, z };
	gint facing;
	guint i;

	if (!self->wrecks || !is_any(self, old_id) || is_any(self, new_id))
		return;
	if (craft_wreck_is_look(&self->wreck, old_id))
		facing = craft_wreck_facing_gone(&self->wreck, region->world, x, y, z);
	else if (craft_wreck_find(&self->wreck, region->world, x, y, z, old_id, at))
		facing = (gint)((lrg_voxel_world_get_state(region->world, at[0], at[1], at[2]) >> CRAFT_BLOCK_STATE_FACING_SHIFT) & 3u);
	else
		return;
	if (facing < 0)
		return;
	edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	craft_wreck_lay(&self->wreck, self->wreck.looks[0], (guint)facing, 0, cells);
	for (i = 0; i < CRAFT_WRECK_CELLS; i++)
	{
		gint px = at[0] + cells[i].dx;
		gint py = at[1] + cells[i].dy;
		gint pz = at[2] + cells[i].dz;
		guint16 id;

		if (!cell_loaded(region, px, py, pz))
			continue;
		id = lrg_voxel_world_get_voxel(region->world, px, py, pz);
		if (!is_any(self, id))
			continue;
		if (id == self->wreck.trunk)
			(void)craft_nature_dig(self, region, px, py, pz, id, lrg_voxel_world_get_state(region->world, px, py, pz));
		put(region, edits, px, py, pz, LRG_VOXEL_AIR, 0);
	}
	/* (each of these comes back here, and finds nothing left to take) */
	if (edits->len > 0)
		craft_region_apply_edits(self, region, edits, 0.0);
}

/**
 * craft_wrecks_is_spare_drop: (skip)
 * @self: the server
 * @edits: (element-type CraftBlockEdit): blocks removed together
 * @index: one of them
 *
 * A blast takes many cells of a wreck in one go; only the first may drop.
 *
 * Returns: whether the edit is part of a wreck one before it was part of
 */
gboolean
craft_wrecks_is_spare_drop(
	CraftServer  *self,
	const GArray *edits,
	guint         index
){
	const CraftBlockEdit *e = &g_array_index(edits, CraftBlockEdit, index);
	guint i;

	if (!self->wrecks || !is_any(self, e->old_id))
		return FALSE;
	for (i = 0; i < index; i++)
	{
		const CraftBlockEdit *o = &g_array_index(edits, CraftBlockEdit, i);

		if (is_any(self, o->old_id) && ABS(o->x - e->x) < CRAFT_WRECK_LENGTH && ABS(o->z - e->z) < CRAFT_WRECK_LENGTH &&
		    ABS(o->y - e->y) < 2)
			return TRUE;
	}
	return FALSE;
}

/**
 * craft_wrecks_siphon: (skip)
 * @self: the server
 * @region: the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @room: how much the can still takes, in mB; 0 to only ask
 * @left: (out): what is in the tank after that, in mB
 *
 * Draws fuel from the wreck a cell belongs to.  A tank holds 4 to 30
 * litres by where the wreck lies, and its block remembers how many were
 * taken, so one comes back with a second can.
 *
 * Returns: how much came out, in mB; -1 when that is no wreck
 */
gint
craft_wrecks_siphon(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint            room,
	guint           *left
){
	guint16 id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	guint16 state;
	gint at[3];
	guint held;
	guint taken;
	guint take;

	*left = 0;
	if (!self->wrecks || !is_any(self, id) || !craft_wreck_find(&self->wreck, region->world, x, y, z, id, at))
		return -1;
	state = lrg_voxel_world_get_state(region->world, at[0], at[1], at[2]);
	held = 4u + lrg_voxel_hash3(at[0], at[1], at[2], (guint32)self->level->seed ^ 0xf0e1u) % 27u;
	taken = ((guint)state >> TAKEN_SHIFT) & MAX_LITRES;
	take = (taken < held) ? MIN(held - taken, room / 1000u) : 0;
	if (take > 0)
	{
		state = (guint16)((state & ~(MAX_LITRES << TAKEN_SHIFT)) | ((taken + take) << TAKEN_SHIFT));
		lrg_voxel_world_set_state(region->world, at[0], at[1], at[2], state);
		craft_region_broadcast_block_state(region, at[0], at[1], at[2], lrg_voxel_world_get_voxel(region->world, at[0], at[1], at[2]), state);
		taken += take;
	}
	*left = (taken < held) ? (held - taken) * 1000u : 0;
	return (gint)(take * 1000u);
}

/* ── what stands at the line's stops ─────────────────────────────────── */

/**
 * craft_wrecks_mend_chunk: (skip)
 * @self: the server
 * @chunk: a chunk just loaded or made, not yet in a world
 *
 * Two things the sites of the endless line got wrong, put right without a
 * change to their terrain.  Wagons there are built of the walls of cars one
 * lives in, painted on the one side that looks out and wood on the others,
 * and all of them looked north: a container is painted all round.  And a
 * row of road barriers stands along the row, not across it.  Runs on the
 * loader's threads; reads only what never changes.
 */
void
craft_wrecks_mend_chunk(
	CraftServer   *self,
	LrgVoxelChunk *chunk
){
	guint16 walls[2] = { self->wreck_walls[0], self->wreck_walls[1] };
	guint16 barrier = self->wreck_walls[4];
	const gchar *kind = (self->generator != NULL) ? craft_world_generator_get_kind(self->generator) : NULL;
	gboolean any = FALSE;
	guint x;
	guint y;
	guint z;
	guint i;

	if (kind == NULL || !g_str_has_prefix(kind, "mainline"))
		return;
	for (i = 0; i < 2; i++)
		any = any || (walls[i] != LRG_VOXEL_AIR && self->wreck_walls[2 + i] != LRG_VOXEL_AIR && lrg_voxel_chunk_count_id(chunk, walls[i]) > 0);
	any = any || (barrier != LRG_VOXEL_AIR && lrg_voxel_chunk_count_id(chunk, barrier) > 1);
	if (!any)
		return;
	for (z = 0; z < LRG_VOXEL_CHUNK_SIZE; z++)
		for (y = 0; y < LRG_VOXEL_CHUNK_SIZE; y++)
			for (x = 0; x < LRG_VOXEL_CHUNK_SIZE; x++)
			{
				guint16 id = lrg_voxel_chunk_get(chunk, x, y, z);

				if (id == LRG_VOXEL_AIR)
					continue;
				for (i = 0; i < 2; i++)
					if (id == walls[i] && self->wreck_walls[2 + i] != LRG_VOXEL_AIR)
					{
						lrg_voxel_chunk_set(chunk, x, y, z, self->wreck_walls[2 + i]);
						lrg_voxel_chunk_set_state(chunk, x, y, z, 0);
					}
				if (id == barrier && lrg_voxel_block_registry_facing_of(self->registry, id, lrg_voxel_chunk_get_state(chunk, x, y, z)) % 2 == 0 &&
				    ((z > 0 && lrg_voxel_chunk_get(chunk, x, y, z - 1) == barrier) ||
				     (z + 1 < LRG_VOXEL_CHUNK_SIZE && lrg_voxel_chunk_get(chunk, x, y, z + 1) == barrier)) &&
				    (x == 0 || lrg_voxel_chunk_get(chunk, x - 1, y, z) != barrier) &&
				    (x + 1 == LRG_VOXEL_CHUNK_SIZE || lrg_voxel_chunk_get(chunk, x + 1, y, z) != barrier))
					lrg_voxel_chunk_set_state(chunk, x, y, z, (guint16)(1u << CRAFT_BLOCK_STATE_FACING_SHIFT));
			}
}

/* ── out of the old heaps ────────────────────────────────────────────── */

/*
 * old_heap:
 *
 * Whether the heap of cubes that city_draw_car() places lies with its
 * lowest corner at a place, along X or along Z, and nobody took any of it.
 */
static gboolean
old_heap(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	gboolean         along_x
){
	LrgVoxelWorld *w = region->world;
	guint16 body = lrg_voxel_world_get_voxel(w, along_x ? x + 1 : x, y, along_x ? z : z + 1);
	gint i;
	gint j;

	if (body == LRG_VOXEL_AIR || (body != self->wreck_old[0] && body != self->wreck_old[1]))
		return FALSE;
	for (i = 0; i < CRAFT_WRECK_LENGTH; i++)
		for (j = 0; j < 2; j++)
		{
			gint px = along_x ? x + i : x + j;
			gint pz = along_x ? z + j : z + i;
			gboolean end = i == 0 || i == CRAFT_WRECK_LENGTH - 1;
			gboolean trunk = i == CRAFT_WRECK_LENGTH - 1 && j == 0;

			if (lrg_voxel_world_get_voxel(w, px, y, pz) != (end ? self->wreck_old[2] : body) ||
			    lrg_voxel_world_get_voxel(w, px, y + 1, pz) != (trunk ? self->wreck_old[3] : end ? body : self->wreck_old[4]))
				return FALSE;
		}
	return TRUE;
}

/* puts a wreck where such a heap is */
static void
replace_heap(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	gboolean         along_x
){
	/* a red heap becomes one of four, a rusty one one of two */
	static const guint8 painted[] = { 0, 0, 1, 1, 4, 4, 3 };
	static const guint8 rusty[] = { 2, 2, 5 };
	LrgVoxelWorld *w = region->world;
	guint16 body = lrg_voxel_world_get_voxel(w, along_x ? x + 1 : x, y, along_x ? z : z + 1);
	guint32 h = lrg_voxel_hash3(x, y, z, (guint32)self->level->seed ^ 0xca75u);
	guint16 look = self->wreck.looks[(body == self->wreck_old[0]) ? painted[h % G_N_ELEMENTS(painted)] : rusty[h % G_N_ELEMENTS(rusty)]];
	gint trunk[3] = { along_x ? x + CRAFT_WRECK_LENGTH - 1 : x, y + 1, along_x ? z : z + CRAFT_WRECK_LENGTH - 1 };
	guint16 table = (guint16)(lrg_voxel_world_get_state(w, trunk[0], trunk[1], trunk[2]) & CRAFT_BLOCK_STATE_OWN_MASK);
	CraftBlockEntity *be = craft_region_block_entity_at(region, trunk[0], trunk[1], trunk[2]);
	g_autoptr(GArray) edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	g_autoptr(GArray) held = g_array_new(FALSE, TRUE, sizeof(CraftItemStack));
	CraftWreckCell cells[CRAFT_WRECK_CELLS];
	CraftInventory *inv = (be != NULL) ? craft_block_entity_get_inventory(be) : NULL;
	/* the nose is at the low end: west or north.  Side 1 is at its right
	 * hand, which is north of one that looks west, so that one's own block
	 * is the southern of the two */
	gint ax = x;
	gint az = along_x ? z + 1 : z;
	guint i;

	/* 1. what somebody left in the trunk comes along */
	for (i = 0; inv != NULL && i < craft_inventory_get_size(inv); i++)
	{
		CraftItemStack st = *craft_inventory_get(inv, i);

		g_array_append_val(held, st);
		craft_inventory_set(inv, i, NULL);
	}
	/* 2. the bonnet is lower than the heap was there */
	for (i = 0; i < 2; i++)
		put(region, edits, along_x ? x : x + (gint)i, y + 1, along_x ? z + (gint)i : z, LRG_VOXEL_AIR, 0);
	/* 3. the trunk stays in its cell: what it is filled with goes by that */
	craft_wreck_lay(&self->wreck, look, along_x ? 3 : 0, along_x ? 1 : 0, cells);
	for (i = 0; i < CRAFT_WRECK_CELLS; i++)
		put(region, edits, ax + cells[i].dx, y + cells[i].dy, az + cells[i].dz, cells[i].id,
		    (guint16)(cells[i].state | ((cells[i].id == self->wreck.trunk) ? table : 0)));
	craft_region_apply_edits(self, region, edits, 0.0);
	be = craft_region_block_entity_at(region, trunk[0], trunk[1], trunk[2]);
	inv = (be != NULL) ? craft_block_entity_get_inventory(be) : NULL;
	for (i = 0; i < held->len; i++)
	{
		const CraftItemStack *st = &g_array_index(held, CraftItemStack, i);

		if (craft_item_stack_is_empty(st))
			continue;
		if (inv != NULL && i < craft_inventory_get_size(inv))
			craft_inventory_set(inv, i, st);
		else
		{
			gdouble pos[3] = { trunk[0] + 0.5, trunk[1] + 0.5, trunk[2] + 0.5 };

			craft_region_spawn_item(self, region, pos, st, NULL);
		}
	}
}

/**
 * craft_wrecks_chunk_arrived: (skip)
 * @self: the server
 * @region: the region, idle
 * @cx: chunk X
 * @cy: chunk Y
 * @cz: chunk Z
 *
 * Puts wrecks where the old heaps of cubes lie in a chunk that was loaded,
 * also those that reach into its neighbours: whichever chunk comes last
 * settles it.  Called on the global thread.
 */
void
craft_wrecks_chunk_arrived(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             cx,
	gint             cy,
	gint             cz
){
	LrgVoxelChunk *chunk = lrg_voxel_world_get_chunk(region->world, cx, cy, cz);
	gint x0 = cx * LRG_VOXEL_CHUNK_SIZE;
	gint y0 = cy * LRG_VOXEL_CHUNK_SIZE;
	gint z0 = cz * LRG_VOXEL_CHUNK_SIZE;
	gint x;
	gint y;
	gint z;

	/* (a slice of a heap always has a tyre, a body or the trunk in it) */
	if (!self->wrecks || chunk == NULL || self->wreck_old[2] == LRG_VOXEL_AIR ||
	    (lrg_voxel_chunk_count_id(chunk, self->wreck_old[2]) == 0 && lrg_voxel_chunk_count_id(chunk, self->wreck_old[0]) == 0 &&
	     lrg_voxel_chunk_count_id(chunk, self->wreck_old[1]) == 0))
		return;
	for (y = y0 - 1; y < y0 + LRG_VOXEL_CHUNK_SIZE; y++)
		for (z = z0 - CRAFT_WRECK_LENGTH + 1; z < z0 + LRG_VOXEL_CHUNK_SIZE; z++)
			for (x = x0 - CRAFT_WRECK_LENGTH + 1; x < x0 + LRG_VOXEL_CHUNK_SIZE; x++)
			{
				if (lrg_voxel_world_get_voxel(region->world, x, y, z) != self->wreck_old[2])
					continue;
				if (old_heap(self, region, x, y, z, TRUE))
					replace_heap(self, region, x, y, z, TRUE);
				else if (old_heap(self, region, x, y, z, FALSE))
					replace_heap(self, region, x, y, z, FALSE);
			}
}
