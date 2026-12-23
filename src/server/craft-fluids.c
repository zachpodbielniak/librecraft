/* craft-fluids.c - water, lava and crude oil, simulated
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Fluids are libregnum's volumetric fluids (LrgVoxelFluidSim): every fluid
 * cell holds an amount (1000 mB fills it) in its block state, and the
 * simulation moves a finite amount around: it falls, spreads level, keeps
 * its momentum, is pushed by pressure through U-bends and out of holes at
 * the foot of a dam, and denser fluids sink through lighter ones (crude oil
 * floats on water).  What each fluid is like (density, viscosity, ...) is
 * in data/blocks.yaml (`fluid:`).
 *
 * Each tick region runs one simulation over its own shard, created on
 * first use.  Cells are woken by every block change of the region
 * (craft_region_block_changed()) and stay awake while they move.  Awake
 * cells persist as the region's pending block ticks: craft_region_chunk_data()
 * saves them with their chunk (and hands them to another region when the
 * chunk moves), and a due block tick wakes its cell again.  Fluid stops at
 * the edge of a region's chunks until regions merge.
 *
 * What a step changes is broadcast in one BLOCK_STATES packet per player
 * and tick, and only where it changes what a client draws: an amount
 * rounded to 10 mB and at most full, and the flow.  Lava meeting water
 * hardens (obsidian where deep, cobblestone where thin), and fluid sweeps
 * away plants, torches and other blocks that do not collide, dropping them.
 */

#include "craft-server-private.h"

#include <string.h>

#define VISIBLE_STEP (10)   /* mB a client needs to see a change of */

/**
 * craft_fluids_init: (skip)
 * @self: the server (its registry loaded, its config read)
 *
 * Looks up the fluid blocks and the reaction products.
 */
void
craft_fluids_init(
	CraftServer *self
){
	guint level;

	self->fluid.water = lrg_voxel_block_registry_lookup(self->registry, "water");
	self->fluid.lava = lrg_voxel_block_registry_lookup(self->registry, "lava");
	self->fluid.oil = lrg_voxel_block_registry_lookup(self->registry, "crude_oil");
	self->fluid.obsidian = lrg_voxel_block_registry_lookup(self->registry, "obsidian");
	self->fluid.cobblestone = lrg_voxel_block_registry_lookup(self->registry, "cobblestone");
	memset(self->fluid.legacy, 0, sizeof(self->fluid.legacy));
	for (level = 1; level < 8; level++)
	{
		g_autofree gchar *w = g_strdup_printf("water_flow_%u", level);
		g_autofree gchar *l = g_strdup_printf("lava_flow_%u", level);

		self->fluid.legacy[0][level] = lrg_voxel_block_registry_lookup(self->registry, w);
		self->fluid.legacy[1][level] = lrg_voxel_block_registry_lookup(self->registry, l);
	}
	self->fluid.max_cells = (guint)craft_config_get_int(self->config, "server.fluids.max_cells_per_tick");
}

/**
 * craft_fluid_is_fluid: (skip)
 * @self: the server
 * @id: a block
 *
 * Returns: whether @id is a fluid (blocks.yaml gives it `fluid:`)
 */
gboolean
craft_fluid_is_fluid(
	CraftServer *self,
	guint16      id
){
	return id != LRG_VOXEL_AIR && lrg_voxel_block_registry_is_fluid(self->registry, id);
}

/**
 * craft_region_fluids: (skip)
 * @self: the server
 * @region: a region
 *
 * The region's fluid simulation, set up on first use: its cell budget,
 * the blocks fluid washes away (everything that does not collide and is
 * neither air nor a fluid) and lava hardening in water.
 *
 * Returns: (transfer none): the simulation
 */
LrgVoxelFluidSim *
craft_region_fluids(
	CraftServer     *self,
	CraftTickRegion *region
){
	guint n;
	guint i;

	if (region->fluids != NULL)
		return region->fluids;
	region->fluids = lrg_voxel_fluid_sim_new(region->world);
	lrg_voxel_fluid_sim_set_max_cells(region->fluids, MAX(self->fluid.max_cells, 1u));
	n = lrg_voxel_block_registry_get_count(self->registry);
	for (i = 1; i < n; i++)
	{
		guint16 id = (guint16)i;

		if (!lrg_voxel_block_registry_is_collidable(self->registry, id) &&
		    !lrg_voxel_block_registry_is_fluid(self->registry, id))
			lrg_voxel_fluid_sim_set_washable(region->fluids, id, TRUE);
	}
	if (self->fluid.lava != LRG_VOXEL_AIR && self->fluid.water != LRG_VOXEL_AIR &&
	    self->fluid.obsidian != LRG_VOXEL_AIR && self->fluid.cobblestone != LRG_VOXEL_AIR)
		lrg_voxel_fluid_sim_add_reaction(region->fluids, self->fluid.lava, self->fluid.water,
		                                 self->fluid.obsidian, self->fluid.cobblestone);
	return region->fluids;
}

/**
 * craft_fluids_wake: (skip)
 * @self: the server
 * @region: the region holding the cell
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * Wakes the fluid at and around a cell (something there changed).
 */
void
craft_fluids_wake(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	lrg_voxel_fluid_sim_wake(craft_region_fluids(self, region), x, y, z);
}

/**
 * craft_fluid_visible_state: (skip)
 * @self: the server
 * @id: a block
 * @state: its state
 *
 * Returns: what a client needs of a fluid cell's state to draw it: the
 *   amount at most full and rounded to %VISIBLE_STEP, and the flow (other
 *   blocks' states are returned as they are)
 */
guint16
craft_fluid_visible_state(
	CraftServer *self,
	guint16      id,
	guint16      state
){
	guint amount;

	if (!craft_fluid_is_fluid(self, id))
		return state;
	amount = MIN(lrg_voxel_fluid_state_get_amount(state), (guint)LRG_VOXEL_FLUID_FULL);
	amount = MAX((amount + VISIBLE_STEP / 2) / VISIBLE_STEP * VISIBLE_STEP, (guint)VISIBLE_STEP);
	return lrg_voxel_fluid_state_new(MIN(amount, (guint)LRG_VOXEL_FLUID_FULL),
	                                 lrg_voxel_fluid_state_get_flow(state),
	                                 lrg_voxel_fluid_state_is_source(state));
}

/* drop_washed:
 * A block the fluid swept away drops what breaking it by hand would. */
static void
drop_washed(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint16          block
){
	g_autoptr(GArray) items = craft_material_table_roll_drops(self->materials, block, NULL, region->rng++);
	gdouble pos[3] = { x + 0.5, y + 0.5, z + 0.5 };
	guint i;

	for (i = 0; i < items->len; i++)
		craft_region_spawn_item(self, region, pos, &g_array_index(items, CraftItemStack, i), NULL);
}

/**
 * craft_fluids_tick: (skip)
 * @self: the server
 * @region: the region
 *
 * One fluid step of the region: the simulation runs, washed-away blocks
 * drop, block entities follow block changes, and players are told what
 * they can see change.
 */
void
craft_fluids_tick(
	CraftServer     *self,
	CraftTickRegion *region
){
	LrgVoxelFluidSim *sim = craft_region_fluids(self, region);
	g_autoptr(GArray) changes = NULL;
	g_autoptr(GArray) visible = NULL;
	g_autoptr(GArray) logged = NULL;
	guint i;

	if (lrg_voxel_fluid_sim_get_awake_count(sim) == 0)
	{
		/* keep the simulation's clock with the region's: intervals stay in step */
		lrg_voxel_fluid_sim_step(sim, NULL);
		return;
	}
	changes = g_array_new(FALSE, FALSE, sizeof(LrgVoxelFluidChange));
	if (lrg_voxel_fluid_sim_step(sim, changes) == 0)
		return;
	visible = g_array_new(FALSE, FALSE, sizeof(LrgVoxelFluidChange));
	logged = g_array_new(FALSE, FALSE, sizeof(LrgVoxelFluidChange));
	for (i = 0; i < changes->len; i++)
	{
		LrgVoxelFluidChange c = g_array_index(changes, LrgVoxelFluidChange, i);

		/* a waterlogged cell (0.35.1, libregnum 0.32): the fluid beside a box
		 * block changed; the block stays (nothing washes away, no edit) */
		if (c.block != LRG_VOXEL_AIR)
		{
			c.old_state = craft_fluid_visible_state(self, c.old_id, c.old_state);
			c.new_state = craft_fluid_visible_state(self, c.new_id, c.new_state);
			if (c.old_id != c.new_id || c.old_state != c.new_state)
				g_array_append_val(logged, c);
			continue;
		}

		/* a plant or torch swept away drops; a block entity would follow */
		if (c.old_id != c.new_id)
		{
			if (c.old_id != LRG_VOXEL_AIR && !craft_fluid_is_fluid(self, c.old_id))
				drop_washed(self, region, c.x, c.y, c.z, c.old_id);
			craft_region_block_changed(self, region, c.x, c.y, c.z, c.old_id, c.new_id);
		}
		/* crude came to rest or moved here: the spill rules watch it (0.46) */
		if (c.new_id == self->fluid.oil && c.old_id != c.new_id)
			craft_spills_watch(self, c.x, c.y, c.z);
		c.old_state = craft_fluid_visible_state(self, c.old_id, c.old_state);
		c.new_state = craft_fluid_visible_state(self, c.new_id, c.new_state);
		if (c.old_id != c.new_id || c.old_state != c.new_state)
			g_array_append_val(visible, c);
	}
	craft_region_broadcast_block_states(region, visible);
	craft_region_broadcast_cell_fluids(region, logged);
}

/* ── buckets ─────────────────────────────────────────────────────────── */

/* set_amount:
 * Writes @amount of @fluid (0: air) into a cell and records the edit. */
static void
set_amount(
	CraftTickRegion *region,
	GArray          *edits,
	gint             x,
	gint             y,
	gint             z,
	guint16          fluid,
	guint            amount,
	gboolean         source
){
	CraftBlockEdit e;

	e.x = x;
	e.y = y;
	e.z = z;
	e.old_id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	e.new_id = (amount > 0) ? fluid : LRG_VOXEL_AIR;
	lrg_voxel_world_set_voxel_full(region->world, x, y, z, e.new_id,
	                               (amount > 0) ? lrg_voxel_fluid_state_new(amount, LRG_VOXEL_FLUID_FLOW_NONE, source) : 0);
	g_array_append_val(edits, e);
}

/* set_cell_fluid:
 * Writes @amount of @fluid (0: none) into a waterlogged cell (the box block
 * stays) and tells the players who hold its chunk (CELL_FLUIDS). */
static gboolean
set_cell_fluid(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint16          fluid,
	guint            amount
){
	g_autoptr(GArray) one = g_array_new(FALSE, TRUE, sizeof(LrgVoxelFluidChange));
	LrgVoxelFluidChange c;
	guint16 state = (amount > 0) ? lrg_voxel_fluid_state_new(amount, LRG_VOXEL_FLUID_FLOW_NONE, FALSE) : 0;
	guint16 id = (amount > 0) ? fluid : LRG_VOXEL_AIR;

	memset(&c, 0, sizeof(c));
	c.x = x;
	c.y = y;
	c.z = z;
	c.block = lrg_voxel_world_get_voxel(region->world, x, y, z);
	lrg_voxel_world_get_fluid(region->world, x, y, z, &c.old_id, &c.old_state);
	if (!lrg_voxel_world_set_fluid(region->world, x, y, z, id, state))
		return FALSE;
	c.new_id = id;
	c.new_state = state;
	g_array_append_val(one, c);
	craft_region_broadcast_cell_fluids(region, one);
	return TRUE;
}

/**
 * craft_fluids_take: (skip)
 * @self: the server
 * @region: the region
 * @x: block X of a cell holding @fluid
 * @y: block Y
 * @z: block Z
 * @fluid: the fluid to take
 * @want: how much (a bucket: 1000 mB)
 *
 * Takes @want of @fluid from the cell and, when it holds less, from the
 * cells of that fluid connected to it through the fluid (up to two
 * blocks away, nearest first).  Nothing is taken unless all of it is
 * there. A source cell gives without running dry.
 *
 * Returns: the amount taken (@want or 0)
 */
guint
craft_fluids_take(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint16          fluid,
	guint            want
){
	g_autoptr(GArray) cells = g_array_new(FALSE, FALSE, sizeof(gint) * 4);
	g_autoptr(GArray) edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	guint have = 0;
	guint i;

	/* a waterlogged cell (0.35.1): taken from the cell itself, when it holds
	 * all of it (a source gives without running dry); the block stays */
	{
		guint16 lid = LRG_VOXEL_AIR;
		guint16 lstate = 0;
		guint16 at = lrg_voxel_world_get_voxel(region->world, x, y, z);

		if (at != fluid && craft_fluid_is_fluid(self, fluid) && !craft_fluid_is_fluid(self, at) &&
		    lrg_voxel_world_get_fluid(region->world, x, y, z, &lid, &lstate) && lid == fluid)
		{
			guint holds = lrg_voxel_fluid_state_get_amount(lstate);

			if (lrg_voxel_fluid_state_is_source(lstate))
				return want;
			if (holds < want)
				return 0;
			set_cell_fluid(region, x, y, z, fluid, holds - want);
			craft_fluids_wake(self, region, x, y, z);
			return want;
		}
	}
	if (lrg_voxel_world_get_voxel(region->world, x, y, z) != fluid || !craft_fluid_is_fluid(self, fluid))
		return 0;

	/*
	 * The cells of this fluid connected to the one hit, through cells of
	 * the fluid only, within two blocks of it (breadth first, so nearest
	 * first): a bucket never reaches through a wall or a floor.
	 */
	{
		g_autoptr(GHashTable) seen = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
		guint head = 0;
		gint first[4] = { x, y, z, 0 };

		g_array_append_val(cells, first);
		g_hash_table_add(seen, g_memdup2(&(gint64){ craft_block_key(x, y, z) }, sizeof(gint64)));
		while (head < cells->len && have < want)
		{
			gint *cell = &g_array_index(cells, gint, head * 4);
			gint cx = cell[0];
			gint cy = cell[1];
			gint cz = cell[2];
			guint16 state = lrg_voxel_world_get_state(region->world, cx, cy, cz);
			guint a;
			guint i;

			head++;
			a = lrg_voxel_fluid_state_is_source(state) ? want : lrg_voxel_fluid_state_get_amount(state);
			cell[3] = lrg_voxel_fluid_state_is_source(state) ? -1 : (gint)a;
			have += a;
			for (i = 0; i < 6; i++)
			{
				static const gint around[6][3] = { { 0, 1, 0 }, { 1, 0, 0 }, { -1, 0, 0 }, { 0, 0, 1 }, { 0, 0, -1 }, { 0, -1, 0 } };
				gint n[4] = { cx + around[i][0], cy + around[i][1], cz + around[i][2], 0 };
				gint64 key = craft_block_key(n[0], n[1], n[2]);

				if (ABS(n[0] - x) > 2 || ABS(n[1] - y) > 2 || ABS(n[2] - z) > 2 ||
				    g_hash_table_contains(seen, &key) ||
				    lrg_voxel_world_get_voxel(region->world, n[0], n[1], n[2]) != fluid)
					continue;
				g_hash_table_add(seen, g_memdup2(&key, sizeof(key)));
				g_array_append_val(cells, n);
			}
		}
		/* only the cells counted take part */
		g_array_set_size(cells, head);
	}
	if (have < want)
		return 0;

	/* take from them in that order */
	have = 0;
	for (i = 0; i < cells->len && have < want; i++)
	{
		gint *cell = &g_array_index(cells, gint, i * 4);
		guint take;

		if (cell[3] < 0)
		{
			/* a source: it stays as it is */
			have = want;
			break;
		}
		take = MIN((guint)cell[3], want - have);
		set_amount(region, edits, cell[0], cell[1], cell[2], fluid, (guint)cell[3] - take, FALSE);
		have += take;
	}
	craft_region_apply_edits(self, region, edits, 0.0);
	for (i = 0; i < edits->len; i++)
	{
		CraftBlockEdit *e = &g_array_index(edits, CraftBlockEdit, i);

		craft_fluids_wake(self, region, e->x, e->y, e->z);
	}
	return want;
}

/**
 * craft_fluids_pour: (skip)
 * @self: the server
 * @region: the region
 * @x: block X of the cell to pour into
 * @y: block Y
 * @z: block Z
 * @fluid: what to pour
 * @amount: how much (a bucket: 1000 mB)
 *
 * Pours into an open cell (air, or a block fluid sweeps away, which
 * drops) or adds to a cell of the same fluid (which then pushes its
 * excess on).  Nothing happens into another fluid, a solid block, a
 * source, or a cell that cannot hold it all (the bucket stays full).
 *
 * Returns: whether it was poured
 */
gboolean
craft_fluids_pour(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint16          fluid,
	guint            amount
){
	g_autoptr(GArray) edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	LrgVoxelFluidSim *sim = craft_region_fluids(self, region);
	guint16 at = lrg_voxel_world_get_voxel(region->world, x, y, z);

	if (!craft_fluid_is_fluid(self, fluid) || amount == 0)
		return FALSE;
	if (at == fluid)
	{
		guint16 state = lrg_voxel_world_get_state(region->world, x, y, z);
		guint total = lrg_voxel_fluid_state_get_amount(state) + amount;

		/* a source is always full, and a cell holds no more than the
		 * maximum: refused rather than losing the bucket's fluid */
		if (lrg_voxel_fluid_state_is_source(state) || total > (guint)LRG_VOXEL_FLUID_MAX_AMOUNT)
			return FALSE;
		set_amount(region, edits, x, y, z, fluid, total, FALSE);
	}
	else if (at == LRG_VOXEL_AIR || lrg_voxel_fluid_sim_is_washable(sim, at))
	{
		if (at != LRG_VOXEL_AIR)
			drop_washed(self, region, x, y, z, at);
		set_amount(region, edits, x, y, z, fluid, MIN(amount, (guint)LRG_VOXEL_FLUID_MAX_AMOUNT), FALSE);
	}
	else if (lrg_voxel_block_registry_is_fluid_passable(self->registry, at))
	{
		/* a box block that holds fluid (0.35.1): poured in beside it */
		guint16 lid = LRG_VOXEL_AIR;
		guint16 lstate = 0;
		guint total;

		lrg_voxel_world_get_fluid(region->world, x, y, z, &lid, &lstate);
		if (lid != LRG_VOXEL_AIR && lid != fluid)
			return FALSE;
		total = ((lid == fluid) ? lrg_voxel_fluid_state_get_amount(lstate) : 0) + amount;
		if ((lid == fluid && lrg_voxel_fluid_state_is_source(lstate)) || total > (guint)LRG_VOXEL_FLUID_MAX_AMOUNT)
			return FALSE;
		if (!set_cell_fluid(region, x, y, z, fluid, total))
			return FALSE;
		craft_fluids_wake(self, region, x, y, z);
		return TRUE;
	}
	else
		return FALSE;
	craft_region_apply_edits(self, region, edits, 0.0);
	craft_fluids_wake(self, region, x, y, z);
	/* poured crude (a bucket, a spill, a broken tank) is watched by the
	 * spill rules (0.46) even if it never moves */
	if (fluid == self->fluid.oil)
		craft_spills_watch(self, x, y, z);
	return TRUE;
}

/* opens:
 * Whether fluid may run into a block: air, or one that does not collide. */
static gboolean
opens(
	CraftServer *self,
	guint16      id
){
	return id == LRG_VOXEL_AIR ||
	       (!lrg_voxel_block_registry_is_collidable(self->registry, id) && !craft_fluid_is_fluid(self, id));
}

/* on a chunk: it has been in a save, so it is not as it was generated */
static const gchar saved_key[] = "craft-saved";

/**
 * craft_fluids_chunk_was_saved: (skip)
 * @chunk: a chunk read from the save, or written to it
 *
 * Notes that the world has changed the chunk since it was generated
 * (its modified mark goes when it is saved); see
 * craft_fluids_chunk_arrived().
 */
void
craft_fluids_chunk_was_saved(
	LrgVoxelChunk *chunk
){
	g_object_set_data(G_OBJECT(chunk), saved_key, GINT_TO_POINTER(1));
}

/* touched: whether anything has changed the chunk since it was generated */
static gboolean
touched(
	CraftTickRegion *region,
	LrgVoxelChunk   *chunk,
	gint             cx,
	gint             cy,
	gint             cz
){
	return lrg_voxel_world_is_chunk_modified(region->world, cx, cy, cz) || g_object_get_data(G_OBJECT(chunk), saved_key) != NULL;
}

/**
 * craft_fluids_chunk_arrived: (skip)
 * @self: the server
 * @region: the region the chunk is now in
 * @cx: chunk X
 * @cy: chunk Y
 * @cz: chunk Z
 *
 * A chunk joined the region (loaded, or moved in from a merging region):
 * fluid on either side of its faces had stopped at what was an unloaded
 * wall.  Wakes the fluid cells facing an open cell across a face; fluid
 * next to fluid (a sea streaming in) wakes nothing.
 *
 * Nor does a face between two chunks as the generator made them (0.72):
 * a cave lake may stand beside an open cell there as anywhere inside a
 * chunk, and waking it set the water and lava under every new land
 * flowing for good, which took half of each tick. It stands until
 * something touches it.
 */
void
craft_fluids_chunk_arrived(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             cx,
	gint             cy,
	gint             cz
){
	static const gint dirs[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
	LrgVoxelChunk *here = lrg_voxel_world_get_chunk(region->world, cx, cy, cz);
	LrgVoxelFluidSim *sim;
	const gint S = LRG_VOXEL_CHUNK_SIZE;
	gboolean changed;
	guint d;

	if (here == NULL)
		return;
	/* an open oil pool reaching into it (0.46) */
	craft_spills_chunk_arrived(self, region, cx, cy, cz);
	sim = craft_region_fluids(self, region);
	changed = touched(region, here, cx, cy, cz);
	for (d = 0; d < 6; d++)
	{
		LrgVoxelChunk *next = lrg_voxel_world_get_chunk(region->world, cx + dirs[d][0], cy + dirs[d][1],
		                                                cz + dirs[d][2]);
		gint axis = (dirs[d][0] != 0) ? 0 : (dirs[d][1] != 0) ? 1 : 2;
		gint in = (dirs[d][axis] > 0) ? S - 1 : 0;      /* the face's layer here */
		gint out = (dirs[d][axis] > 0) ? 0 : S - 1;     /* and in the next chunk */
		gint u;
		gint v;

		if (next == NULL || (!changed && !touched(region, next, cx + dirs[d][0], cy + dirs[d][1], cz + dirs[d][2])))
			continue;
		for (v = 0; v < S; v++)
			for (u = 0; u < S; u++)
			{
				gint a[3];
				gint b[3];
				guint16 ia;
				guint16 ib;

				a[axis] = in;
				b[axis] = out;
				a[(axis + 1) % 3] = b[(axis + 1) % 3] = u;
				a[(axis + 2) % 3] = b[(axis + 2) % 3] = v;
				ia = lrg_voxel_chunk_get(here, (guint)a[0], (guint)a[1], (guint)a[2]);
				ib = lrg_voxel_chunk_get(next, (guint)b[0], (guint)b[1], (guint)b[2]);
				if (craft_fluid_is_fluid(self, ia) && opens(self, ib))
					lrg_voxel_fluid_sim_wake_cell(sim, cx * S + a[0], cy * S + a[1], cz * S + a[2]);
				else if (craft_fluid_is_fluid(self, ib) && opens(self, ia))
					lrg_voxel_fluid_sim_wake_cell(sim, (cx + dirs[d][0]) * S + b[0], (cy + dirs[d][1]) * S + b[1],
					                              (cz + dirs[d][2]) * S + b[2]);
			}
	}
}

/**
 * craft_fluids_mark_awake_chunks: (skip)
 * @self: the server
 * @region: a region
 *
 * Marks the chunks holding moving fluid modified, so a save stores them
 * (and their awake cells, as pending block ticks) even when nothing else
 * in them changed.
 */
void
craft_fluids_mark_awake_chunks(
	CraftServer     *self,
	CraftTickRegion *region
){
	g_autoptr(GArray) chunks = NULL;
	guint i;

	(void)self;
	if (region->fluids == NULL)
		return;
	chunks = lrg_voxel_fluid_sim_get_awake_chunks(region->fluids);
	for (i = 0; i + 2 < chunks->len; i += 3)
	{
		gint cx = g_array_index(chunks, gint, i);
		gint cy = g_array_index(chunks, gint, i + 1);
		gint cz = g_array_index(chunks, gint, i + 2);

		if (lrg_voxel_world_has_chunk(region->world, cx, cy, cz))
			lrg_voxel_world_set_chunk_modified(region->world, cx, cy, cz, TRUE);
	}
}
