/* craft-grid.c - cables, pipes and the oil in the ground (server side)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The tick-context functions machines use:
 *
 *   push_fluid: a breadth-first walk from the machine through touching
 *     pipe blocks finds the handlers they reach, in a stable order, and
 *     offers each an even share (electricity is craft-power-grid.c's
 *     since 0.25).  The walk
 *     stays inside the region's shard (a network longer than the region's
 *     margin is cut there) and stops after 1024 conductor blocks.
 *
 *   pump_oil: what has been drawn from each reservoir is one number per
 *     reservoir cell, shared by every well on it under a mutex (regions
 *     tick in parallel) and saved in oil.yaml.
 */

#include "craft-server-private.h"

#include <math.h>
#include <yaml-glib.h>

#define MAX_CONDUCTORS (1024)

static const gint around[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };

/**
 * craft_grid_init: (skip)
 * @self: the server (registry loaded)
 */
void
craft_grid_init(
	CraftServer *self
){
	self->cable_id = lrg_voxel_block_registry_lookup(self->registry, "cable");
	self->pipe_id = lrg_voxel_block_registry_lookup(self->registry, "pipe");
	g_mutex_init(&self->oil_lock);
	self->oil_pumped = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	self->shale_pumped = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
}

/**
 * craft_grid_clear: (skip)
 * @self: the server
 */
void
craft_grid_clear(
	CraftServer *self
){
	if (self->oil_pumped == NULL)
		return;
	g_clear_pointer(&self->oil_pumped, g_hash_table_unref);
	g_clear_pointer(&self->shale_pumped, g_hash_table_unref);
	g_mutex_clear(&self->oil_lock);
}

static gboolean
loaded(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	CraftChunkPos c;

	craft_chunk_pos_from_block(x, y, z, &c);
	return lrg_voxel_world_has_chunk(region->world, c.x, c.y, c.z);
}

/*
 * reach_at:
 *
 * The block entities implementing @iface that the block @start reaches
 * directly or through a run of @conductor blocks, nearest first, never
 * @from itself (a multiblock pushes from one of its other blocks).
 */
static GPtrArray *
reach_at(
	CraftTickRegion  *region,
	const gint       *at,
	CraftBlockEntity *from,
	guint16          conductor,
	GType            iface
){
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	g_autoptr(GArray) queue = g_array_new(FALSE, FALSE, sizeof(gint) * 3);
	GPtrArray *found = g_ptr_array_new();
	gint start[3];
	guint head;
	guint conductors = 0;

	memcpy(start, at, sizeof(start));
	{
		gint64 key = craft_block_key(start[0], start[1], start[2]);

		g_hash_table_add(seen, g_memdup2(&key, sizeof(key)));
	}
	g_array_append_vals(queue, start, 1);
	for (head = 0; head < queue->len; head++)
	{
		gint cur[3];
		guint d;

		memcpy(cur, &g_array_index(queue, gint, head * 3), sizeof(cur));
		for (d = 0; d < 6; d++)
		{
			gint n[3] = { cur[0] + around[d][0], cur[1] + around[d][1], cur[2] + around[d][2] };
			gint64 key = craft_block_key(n[0], n[1], n[2]);
			CraftBlockEntity *e;

			if (g_hash_table_contains(seen, &key) || !loaded(region, n[0], n[1], n[2]))
				continue;
			g_hash_table_add(seen, g_memdup2(&key, sizeof(key)));
			e = craft_region_block_entity_at(region, n[0], n[1], n[2]);
			if (e != NULL && e != from && g_type_is_a(G_OBJECT_TYPE(e), iface))
			{
				g_ptr_array_add(found, e);
				continue;
			}
			if (conductor != LRG_VOXEL_AIR && lrg_voxel_world_get_voxel(region->world, n[0], n[1], n[2]) == conductor &&
			    conductors < MAX_CONDUCTORS)
			{
				conductors++;
				g_array_append_vals(queue, n, 1);
			}
		}
	}
	return found;
}


/**
 * craft_entity_tick_push_fluid:
 * @ctx: the tick context
 * @from: the block entity giving
 * @fluid: the fluid
 * @amount: millibuckets to give
 *
 * Shares @amount among the fluid handlers @from reaches by pipe.  A store
 * (a tank) does not give to other stores.
 *
 * Returns: millibuckets given
 */
guint
craft_entity_tick_push_fluid(
	CraftEntityTick  *ctx,
	CraftBlockEntity *from,
	const gchar      *fluid,
	guint             amount
){
	gint at[3];

	g_return_val_if_fail(ctx != NULL && CRAFT_IS_BLOCK_ENTITY(from), 0);
	craft_block_entity_get_position(from, &at[0], &at[1], &at[2]);
	return craft_entity_tick_push_fluid_at(ctx, from, at[0], at[1], at[2], fluid, amount);
}

/**
 * craft_entity_tick_push_fluid_at:
 * @ctx: the tick context
 * @from: the block entity giving (never given to itself)
 * @x: the block it gives from: X (one of its multiblock's blocks)
 * @y: Y
 * @z: Z
 * @fluid: the fluid
 * @amount: millibuckets to give
 *
 * As craft_entity_tick_push_fluid(), from another block than @from's own
 * (a distillation column's trays each feed their own pipes).
 *
 * Returns: millibuckets given
 */
guint
craft_entity_tick_push_fluid_at(
	CraftEntityTick  *ctx,
	CraftBlockEntity *from,
	gint              x,
	gint              y,
	gint              z,
	const gchar      *fluid,
	guint             amount
){
	g_autoptr(GPtrArray) to = NULL;
	gboolean from_store;
	gint at[3] = { x, y, z };
	guint left = amount;
	guint n = 0;
	guint i;

	g_return_val_if_fail(ctx != NULL && CRAFT_IS_BLOCK_ENTITY(from), 0);
	if (amount == 0 || fluid == NULL)
		return 0;
	from_store = CRAFT_IS_FLUID_HANDLER(from) && craft_fluid_handler_is_storage(CRAFT_FLUID_HANDLER(from));
	to = reach_at(ctx->region, at, from, ctx->server->pipe_id, CRAFT_TYPE_FLUID_HANDLER);
	/* keep only those that would take some */
	for (i = 0; i < to->len; i++)
	{
		CraftFluidHandler *h = g_ptr_array_index(to, i);

		if ((from_store && craft_fluid_handler_is_storage(h)) || craft_fluid_handler_fill(h, fluid, 1, TRUE) == 0)
			continue;
		g_ptr_array_index(to, n++) = h;
	}
	for (i = 0; i < n && left > 0; i++)
	{
		guint share = (left + (n - i) - 1) / (n - i);

		left -= craft_fluid_handler_fill(g_ptr_array_index(to, i), fluid, share, FALSE);
	}
	return amount - left;
}

/**
 * craft_entity_tick_get_smelting:
 * @ctx: the tick context
 *
 * Returns: (transfer none): the furnace recipes and fuels
 */
CraftSmeltingTable *
craft_entity_tick_get_smelting(
	CraftEntityTick *ctx
){
	g_return_val_if_fail(ctx != NULL, NULL);
	return ctx->server->smelting;
}

/**
 * craft_entity_tick_get_refining:
 * @ctx: the tick context
 *
 * Returns: (transfer none): what refineries make
 */
CraftRefiningTable *
craft_entity_tick_get_refining(
	CraftEntityTick *ctx
){
	g_return_val_if_fail(ctx != NULL, NULL);
	return ctx->server->refining;
}

/**
 * craft_entity_tick_reservoir_under:
 * @ctx: the tick context
 * @x: block X
 * @z: block Z
 * @out: (out caller-allocates): the reservoir
 *
 * Returns: whether a well at (x, z) strikes oil
 */
gboolean
craft_entity_tick_reservoir_under(
	CraftEntityTick   *ctx,
	gint               x,
	gint               z,
	CraftOilReservoir *out
){
	g_return_val_if_fail(ctx != NULL, FALSE);
	return craft_oil_reservoir_under(ctx->server->level->seed, x, z, ctx->server->level->min_y, out);
}

static gint64
reservoir_key(
	const CraftOilReservoir *r
){
	gint cx = (r->center[0] >= 0) ? r->center[0] / CRAFT_OIL_CELL : -((-r->center[0] - 1) / CRAFT_OIL_CELL) - 1;
	gint cz = (r->center[2] >= 0) ? r->center[2] / CRAFT_OIL_CELL : -((-r->center[2] - 1) / CRAFT_OIL_CELL) - 1;

	return ((gint64)cx << 32) | (guint32)cz;
}

/**
 * craft_entity_tick_pump_oil:
 * @ctx: the tick context
 * @reservoir: the reservoir a well taps
 * @wanted: millibuckets wanted
 * @remaining: (out) (optional): what is left of it afterwards, 0..1
 *
 * Draws crude from a reservoir shared by every well on it.
 *
 * Returns: millibuckets drawn (less than @wanted when it runs dry)
 */
guint64
craft_entity_tick_pump_oil(
	CraftEntityTick         *ctx,
	const CraftOilReservoir *reservoir,
	guint64                  wanted,
	gdouble                 *remaining
){
	CraftServer *self;
	g_autoptr(GMutexLocker) locker = NULL;
	gint64 key;
	guint64 *pumped;
	guint64 got;

	g_return_val_if_fail(ctx != NULL && reservoir != NULL, 0);
	self = ctx->server;
	key = reservoir_key(reservoir);
	locker = g_mutex_locker_new(&self->oil_lock);
	pumped = g_hash_table_lookup(self->oil_pumped, &key);
	if (pumped == NULL)
	{
		pumped = g_new0(guint64, 1);
		g_hash_table_insert(self->oil_pumped, g_memdup2(&key, sizeof(key)), pumped);
	}
	got = MIN(wanted, reservoir->volume - MIN(reservoir->volume, *pumped));
	*pumped += got;
	self->oil_dirty = TRUE;
	if (remaining != NULL)
		*remaining = reservoir->volume > 0 ? (gdouble)(reservoir->volume - MIN(reservoir->volume, *pumped)) / reservoir->volume : 0.0;
	return got;
}

static gint
sector_of(
	gint v
){
	return (v >= 0) ? v / CRAFT_SHALE_SECTOR : -((-v - 1) / CRAFT_SHALE_SECTOR) - 1;
}

/**
 * craft_entity_tick_shale_under:
 * @ctx: the tick context
 * @x: block X
 * @z: block Z
 * @out: (out caller-allocates): the play
 *
 * Returns: whether a well at (x, z) reaches a shale play
 */
gboolean
craft_entity_tick_shale_under(
	CraftEntityTick *ctx,
	gint             x,
	gint             z,
	CraftShalePlay  *out
){
	g_return_val_if_fail(ctx != NULL, FALSE);
	return craft_shale_play_under(ctx->server->level->seed, x, z, ctx->server->level->min_y, out);
}

/**
 * craft_entity_tick_pump_shale:
 * @ctx: the tick context
 * @play: the play a fracked well taps
 * @x: the well's X
 * @z: the well's Z
 * @wanted: millibuckets of oil wanted
 * @remaining: (out) (optional): what is left of its sector, 0..1
 *
 * Draws oil from the %CRAFT_SHALE_SECTOR square of shale around a well,
 * shared by every well in that square (a rig pulled down and put back
 * does not find fresh rock), saved in oil.yaml.
 *
 * Returns: millibuckets drawn
 */
guint64
craft_entity_tick_pump_shale(
	CraftEntityTick      *ctx,
	const CraftShalePlay *play,
	gint                  x,
	gint                  z,
	guint64               wanted,
	gdouble              *remaining
){
	CraftServer *self;
	g_autoptr(GMutexLocker) locker = NULL;
	guint64 volume;
	guint64 *pumped;
	guint64 got;
	gint64 key;

	g_return_val_if_fail(ctx != NULL && play != NULL, 0);
	self = ctx->server;
	volume = craft_shale_play_sector_volume(play);
	key = ((gint64)sector_of(x) << 32) | (guint32)sector_of(z);
	locker = g_mutex_locker_new(&self->oil_lock);
	pumped = g_hash_table_lookup(self->shale_pumped, &key);
	if (pumped == NULL)
	{
		pumped = g_new0(guint64, 1);
		g_hash_table_insert(self->shale_pumped, g_memdup2(&key, sizeof(key)), pumped);
	}
	got = MIN(wanted, volume - MIN(volume, *pumped));
	*pumped += got;
	self->oil_dirty = TRUE;
	if (remaining != NULL)
		*remaining = volume > 0 ? (gdouble)(volume - MIN(volume, *pumped)) / volume : 0.0;
	return got;
}

/**
 * craft_entity_tick_block_is:
 * @ctx: the tick context
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @block: a block name
 *
 * Returns: whether the block at (x, y, z) is loaded and is @block (a
 *   multiblock checking its parts)
 */
gboolean
craft_entity_tick_block_is(
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z,
	const gchar     *block
){
	g_return_val_if_fail(ctx != NULL, FALSE);
	if (!loaded(ctx->region, x, y, z))
		return FALSE;
	return lrg_voxel_world_get_voxel(ctx->region->world, x, y, z) ==
	       lrg_voxel_block_registry_lookup(ctx->server->registry, block);
}

/**
 * craft_grid_load_oil: (skip)
 * @self: the server
 * @error: return location for a #GError
 *
 * Reads oil.yaml (absent: nothing pumped yet).
 *
 * Returns: %TRUE on success
 */
gboolean
craft_grid_load_oil(
	CraftServer  *self,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(self->world_dir, "oil.yaml", NULL);
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlSequence *list;
	guint i;

	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return TRUE;
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: %s", path, local->message);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	list = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING &&
	        yaml_mapping_has_member(yaml_node_get_mapping(root), "reservoirs"))
	       ? yaml_mapping_get_sequence_member(yaml_node_get_mapping(root), "reservoirs") : NULL;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		YamlSequence *cell = (m != NULL && yaml_mapping_has_member(m, "cell")) ? yaml_mapping_get_sequence_member(m, "cell") : NULL;
		gint64 key;
		guint64 pumped;

		if (cell == NULL || yaml_sequence_get_length(cell) != 2)
			continue;
		key = ((gint64)yaml_sequence_get_int_element(cell, 0) << 32) | (guint32)yaml_sequence_get_int_element(cell, 1);
		pumped = (guint64)MAX(yaml_mapping_get_int_member(m, "pumped"), 0);
		g_hash_table_replace(self->oil_pumped, g_memdup2(&key, sizeof(key)), g_memdup2(&pumped, sizeof(pumped)));
	}
	/* fracked shale sectors (format 10) */
	list = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING &&
	        yaml_mapping_has_member(yaml_node_get_mapping(root), "shale"))
	       ? yaml_mapping_get_sequence_member(yaml_node_get_mapping(root), "shale") : NULL;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		YamlSequence *sector = (m != NULL && yaml_mapping_has_member(m, "sector"))
		                       ? yaml_mapping_get_sequence_member(m, "sector") : NULL;
		gint64 key;
		guint64 pumped;

		if (sector == NULL || yaml_sequence_get_length(sector) != 2)
			continue;
		key = ((gint64)yaml_sequence_get_int_element(sector, 0) << 32) | (guint32)yaml_sequence_get_int_element(sector, 1);
		pumped = (guint64)MAX(yaml_mapping_get_int_member(m, "pumped"), 0);
		g_hash_table_replace(self->shale_pumped, g_memdup2(&key, sizeof(key)), g_memdup2(&pumped, sizeof(pumped)));
	}
	return TRUE;
}

/**
 * craft_grid_save_oil: (skip)
 * @self: the server
 *
 * Writes oil.yaml when anything was pumped since the last save.  It is a
 * generated file (not configuration), so it is written whole.
 */
void
craft_grid_save_oil(
	CraftServer *self
){
	g_autofree gchar *path = g_build_filename(self->world_dir, "oil.yaml", NULL);
	g_autoptr(GString) text = g_string_new("# Oil drawn from each reservoir (by reservoir cell), in millibuckets.\n"
	                                       "# Written by the server; reservoirs not listed are untouched.\n"
	                                       "reservoirs:\n");
	g_autoptr(GError) error = NULL;
	g_autoptr(GMutexLocker) locker = g_mutex_locker_new(&self->oil_lock);
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	if (!self->oil_dirty)
		return;
	g_hash_table_iter_init(&iter, self->oil_pumped);
	while (g_hash_table_iter_next(&iter, &k, &v))
		g_string_append_printf(text, "  - { cell: [%d, %d], pumped: %" G_GUINT64_FORMAT " }\n", (gint)(*(gint64 *)k >> 32),
		                       (gint)(guint32)*(gint64 *)k, *(guint64 *)v);
	if (g_hash_table_size(self->oil_pumped) == 0)
		g_string_append(text, "  []\n");
	g_string_append(text, "# Oil drawn from each fracked shale sector (32-block squares), in millibuckets.\nshale:\n");
	g_hash_table_iter_init(&iter, self->shale_pumped);
	while (g_hash_table_iter_next(&iter, &k, &v))
		g_string_append_printf(text, "  - { sector: [%d, %d], pumped: %" G_GUINT64_FORMAT " }\n", (gint)(*(gint64 *)k >> 32),
		                       (gint)(guint32)*(gint64 *)k, *(guint64 *)v);
	if (g_hash_table_size(self->shale_pumped) == 0)
		g_string_append(text, "  []\n");
	if (!g_file_set_contents(path, text->str, (gssize)text->len, &error))
		g_warning("saving %s: %s", path, error->message);
	else
		self->oil_dirty = FALSE;
}

/**
 * craft_entity_tick_take_fluid:
 * @ctx: the tick context
 * @x: block X of the fluid
 * @y: block Y
 * @z: block Z
 * @fluid: the fluid's block name ("water")
 * @want: millibuckets wanted
 *
 * Takes fluid from the world (a pump), as a bucket does: from the cell
 * and its connected neighbours within two blocks.
 *
 * Returns: millibuckets taken
 */
guint
craft_entity_tick_take_fluid(
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z,
	const gchar     *fluid,
	guint            want
){
	guint16 id;

	g_return_val_if_fail(ctx != NULL, 0);
	if (want == 0 || !loaded(ctx->region, x, y, z))
		return 0;
	id = lrg_voxel_block_registry_lookup(ctx->server->registry, fluid);
	if (id == LRG_VOXEL_AIR)
		return 0;
	return craft_fluids_take(ctx->server, ctx->region, x, y, z, id, want);
}

/**
 * craft_entity_tick_pour_fluid:
 * @ctx: the tick context
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @fluid: the fluid's block name
 * @amount: millibuckets
 *
 * Puts fluid back into the world (what a pump took but could not pass on).
 *
 * Returns: whether it was poured
 */
gboolean
craft_entity_tick_pour_fluid(
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z,
	const gchar     *fluid,
	guint            amount
){
	guint16 id;

	g_return_val_if_fail(ctx != NULL, FALSE);
	if (amount == 0 || !loaded(ctx->region, x, y, z))
		return FALSE;
	id = lrg_voxel_block_registry_lookup(ctx->server->registry, fluid);
	if (id == LRG_VOXEL_AIR)
		return FALSE;
	return craft_fluids_pour(ctx->server, ctx->region, x, y, z, id, amount);
}

/* ── logistics (0.28) ────────────────────────────────────────────────── */

/* a belt stays running this many ticks after its drive last marked it */
#define BELT_HOLD (30)

/**
 * craft_entity_tick_mark_belt:
 * @ctx: the tick context
 * @x: the belt's X
 * @y: its Y
 * @z: its Z
 * @speed: blocks a second it moves items
 *
 * A powered conveyor drive keeps a belt running (for BELT_HOLD ticks).
 */
void
craft_entity_tick_mark_belt(
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z,
	gdouble          speed
){
	gint64 key = craft_block_key(x, y, z);
	guint64 value;

	g_return_if_fail(ctx != NULL);
	if (ctx->region->belts == NULL)
		ctx->region->belts = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	value = ((guint64)(guint32)(CLAMP(speed, 0.0, 64.0) * 1000.0) << 32) | (guint32)ctx->region->ticks;
	g_hash_table_insert(ctx->region->belts, g_memdup2(&key, sizeof(key)), g_memdup2(&value, sizeof(value)));
}

/**
 * craft_entity_tick_belt_speed:
 * @ctx: the tick context
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * Returns: blocks a second a running belt at (x, y, z) moves items; 0
 *   when it is no running belt
 */
gdouble
craft_entity_tick_belt_speed(
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z
){
	gint64 key = craft_block_key(x, y, z);
	guint64 *v;

	g_return_val_if_fail(ctx != NULL, 0.0);
	if (ctx->region->belts == NULL || (v = g_hash_table_lookup(ctx->region->belts, &key)) == NULL)
		return 0.0;
	if ((guint32)ctx->region->ticks - (guint32)*v > BELT_HOLD)
	{
		g_hash_table_remove(ctx->region->belts, &key);
		return 0.0;
	}
	return (gdouble)(*v >> 32) / 1000.0;
}

/**
 * craft_entity_tick_place_item:
 * @ctx: the tick context
 * @pos: (array fixed-size=3): where, world coordinates
 * @stack: what
 *
 * Puts an item stack into the world at rest (an inserter onto a belt),
 * where craft_entity_tick_spawn_item() would scatter it.
 */
void
craft_entity_tick_place_item(
	CraftEntityTick      *ctx,
	const gdouble        *pos,
	const CraftItemStack *stack
){
	gdouble still[3] = { 0.0, 0.0, 0.0 };

	g_return_if_fail(ctx != NULL && pos != NULL && stack != NULL);
	craft_region_spawn_item(ctx->server, ctx->region, pos, stack, still);
}

/**
 * craft_entity_tick_take_item:
 * @ctx: the tick context
 * @x: the block X whose space is searched (an item rests on a belt in the
 *   space above the belt block, so callers pass the belt's Y + 1)
 * @y: block Y
 * @z: block Z
 * @filter: an item to take only, or 0 for any
 * @out: (out caller-allocates): one item taken
 *
 * Takes one item from a dropped stack lying in the block's space (an
 * inserter picking from a belt).
 *
 * Returns: whether one was taken
 */
gboolean
craft_entity_tick_take_item(
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z,
	guint16          filter,
	CraftItemStack  *out
){
	guint i;

	g_return_val_if_fail(ctx != NULL && out != NULL, FALSE);
	for (i = 0; i < ctx->region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(ctx->region->entities, i);
		const CraftItemStack *st;
		gdouble p[3];

		if (!CRAFT_IS_ITEM_ENTITY(e) || craft_entity_is_removed(e))
			continue;
		craft_entity_get_position(e, p);
		if (floor(p[0]) != x || floor(p[2]) != z || p[1] < y - 0.1 || p[1] >= y + 1.0)
			continue;
		st = craft_item_entity_get_stack(CRAFT_ITEM_ENTITY(e));
		if (craft_item_stack_is_empty(st) || (filter != 0 && st->item != filter))
			continue;
		*out = *st;
		out->count = 1;
		if (st->count <= 1)
			craft_entity_remove(e);
		else
			craft_item_entity_set_count(CRAFT_ITEM_ENTITY(e), (guint16)(st->count - 1));
		return TRUE;
	}
	return FALSE;
}

/**
 * craft_entity_tick_insert_via_pipes:
 * @ctx: the tick context
 * @from: the block entity giving (never given to itself)
 * @x: the item pipe it gives into: X
 * @y: Y
 * @z: Z
 * @stack: one item
 *
 * Sends an item down a run of item pipes into the nearest inventory that
 * takes it.
 *
 * Returns: whether it found a place
 */
gboolean
craft_entity_tick_insert_via_pipes(
	CraftEntityTick      *ctx,
	CraftBlockEntity     *from,
	gint                  x,
	gint                  y,
	gint                  z,
	const CraftItemStack *stack
){
	g_autoptr(GPtrArray) to = NULL;
	guint16 pipe;
	gint at[3] = { x, y, z };
	guint i;

	g_return_val_if_fail(ctx != NULL && stack != NULL, FALSE);
	pipe = lrg_voxel_block_registry_lookup(ctx->server->registry, "item_pipe");
	if (pipe == LRG_VOXEL_AIR || !loaded(ctx->region, x, y, z) || lrg_voxel_world_get_voxel(ctx->region->world, x, y, z) != pipe)
		return FALSE;
	to = reach_at(ctx->region, at, from, pipe, CRAFT_TYPE_BLOCK_ENTITY);
	for (i = 0; i < to->len; i++)
		if (craft_logistics_insert(g_ptr_array_index(to, i), stack, ctx->server->items))
			return TRUE;
	return FALSE;
}

/**
 * craft_entity_tick_block_entity_at:
 * @ctx: the tick context
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * Returns: (transfer none) (nullable): the block entity at (x, y, z) in
 *   the region, if it has one
 */
CraftBlockEntity *
craft_entity_tick_block_entity_at(
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z
){
	g_return_val_if_fail(ctx != NULL, NULL);
	if (!loaded(ctx->region, x, y, z))
		return NULL;
	return craft_region_block_entity_at(ctx->region, x, y, z);
}

/**
 * craft_entity_tick_claims_link:
 * @ctx: the tick context
 * @ax: block X of the device that moves items
 * @az: block Z of it
 * @bx: block X of the inventory it reaches
 * @bz: block Z of it
 *
 * Fix: CWE-284: an inserter or sorter must not pull from, or push into, a
 * container inside a claim it does not stand in.
 *
 * Returns: whether claims allow the device to reach that block
 */
gboolean
craft_entity_tick_claims_link(
	CraftEntityTick *ctx,
	gint             ax,
	gint             az,
	gint             bx,
	gint             bz
){
	g_return_val_if_fail(ctx != NULL, FALSE);
	return craft_claims_link_allows(ctx->server, ax, az, bx, bz);
}

/**
 * craft_entity_tick_may_make:
 * @ctx: the tick context
 * @owner: (nullable): who the machine belongs to
 * @item: what it would make
 *
 * (0.44) A machine makes only what its owner has researched (an owner
 * unknown, from before 0.44, makes anything).
 *
 * Returns: whether @item may be made
 */
gboolean
craft_entity_tick_may_make(
	CraftEntityTick *ctx,
	const gchar     *owner,
	guint16          item
){
	g_return_val_if_fail(ctx != NULL, FALSE);
	return craft_progression_allows(ctx->server, owner, FALSE, item);
}

/**
 * craft_entity_tick_block_is_loaded:
 * @ctx: the tick context
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * Returns: whether the block is in a chunk the region holds
 */
gboolean
craft_entity_tick_block_is_loaded(
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z
){
	g_return_val_if_fail(ctx != NULL, FALSE);
	return loaded(ctx->region, x, y, z);
}

/**
 * craft_entity_tick_items_at:
 * @ctx: the tick context
 * @x: block X whose space is looked at
 * @y: block Y
 * @z: block Z
 *
 * Returns: how many dropped stacks lie in the block's space (an inserter
 *   waits for a clear spot on a belt)
 */
guint
craft_entity_tick_items_at(
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z
){
	guint n = 0;
	guint i;

	g_return_val_if_fail(ctx != NULL, 0);
	for (i = 0; i < ctx->region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(ctx->region->entities, i);
		gdouble p[3];

		if (!CRAFT_IS_ITEM_ENTITY(e) || craft_entity_is_removed(e))
			continue;
		craft_entity_get_position(e, p);
		if (floor(p[0]) == x && floor(p[2]) == z && p[1] >= y - 0.1 && p[1] < y + 1.0)
			n++;
	}
	return n;
}
