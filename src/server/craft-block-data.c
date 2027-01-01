/* craft-block-data.c - block entities and block ticks of a tick region
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Like its chunks, a region owns the block entities and pending block
 * ticks inside them, and only the region's thread touches them.  They
 * travel with their chunk: serialised when a chunk unloads or moves to
 * another region, restored when it loads or arrives.  A pending tick is
 * stored as ticks left rather than an absolute tick, since every region
 * counts its own ticks.
 *
 * Every block change of the region passes craft_region_block_changed(),
 * which keeps block entities in step with the blocks (dropping a broken
 * chest's contents, creating a placed furnace's state) and wakes the
 * fluid around the change (craft-fluids.c).  Pending block ticks are
 * fluid cells still moving, saved with their chunk.
 */

#include "craft-server-private.h"

#define MAX_BLOCK_TICKS_PER_TICK (4096)

/**
 * craft_block_key: (skip)
 * @x: block X (within ±2^21)
 * @y: block Y (within ±2^11)
 * @z: block Z (within ±2^21)
 *
 * Returns: a key unique to the block inside the world's bounds
 */
gint64
craft_block_key(
	gint x,
	gint y,
	gint z
){
	return ((gint64)(x & 0x3fffff) << 34) | ((gint64)(y & 0xfff) << 22) | (gint64)(z & 0x3fffff);
}

/**
 * craft_block_key_to_pos: (skip)
 * @key: a key craft_block_key() made
 * @x: (out): block X
 * @y: (out): block Y
 * @z: (out): block Z
 *
 * The block a key names (the bits sign-extended back).
 */
void
craft_block_key_to_pos(
	gint64  key,
	gint   *x,
	gint   *y,
	gint   *z
){
	gint64 kx = (key >> 34) & 0x3fffff;
	gint64 ky = (key >> 22) & 0xfff;
	gint64 kz = key & 0x3fffff;

	*x = (gint)((kx & 0x200000) ? kx - 0x400000 : kx);
	*y = (gint)((ky & 0x800) ? ky - 0x1000 : ky);
	*z = (gint)((kz & 0x200000) ? kz - 0x400000 : kz);
}

static gint
tick_compare(
	gconstpointer a,
	gconstpointer b,
	gpointer      data
){
	const CraftBlockTick *ta = a;
	const CraftBlockTick *tb = b;

	(void)data;
	if (ta->due != tb->due)
		return (ta->due < tb->due) ? -1 : 1;
	return (ta->seq < tb->seq) ? -1 : (ta->seq > tb->seq);
}

/**
 * craft_region_blocks_init: (skip)
 * @region: a new region
 */
void
craft_region_blocks_init(
	CraftTickRegion *region
){
	region->block_entities = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_object_unref);
	region->ticking = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	region->block_ticks = g_sequence_new(g_free);
	region->tick_index = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	region->stalls = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	region->stall_scans = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
}

static void
disconnect_entity(
	gpointer key,
	gpointer value,
	gpointer region
){
	(void)key;
	g_signal_handlers_disconnect_by_data(value, region);
}

/**
 * craft_region_blocks_free: (skip)
 * @region: a region being freed (its chunks already saved or moved)
 */
void
craft_region_blocks_free(
	CraftTickRegion *region
){
	/* the grid holds references to the region's devices */
	g_clear_pointer(&region->power, craft_power_grid_free);
	g_clear_pointer(&region->belts, g_hash_table_unref);
	g_clear_pointer(&region->fires, g_hash_table_unref);
	g_clear_pointer(&region->gpl_waking, g_hash_table_unref);
	g_clear_pointer(&region->stalls, g_hash_table_unref);
	g_clear_pointer(&region->stall_scans, g_hash_table_unref);
	g_hash_table_foreach(region->block_entities, disconnect_entity, region);
	g_clear_pointer(&region->tick_index, g_hash_table_unref);
	g_clear_pointer(&region->block_ticks, g_sequence_free);
	g_clear_pointer(&region->ticking, g_hash_table_unref);
	g_clear_pointer(&region->block_entities, g_hash_table_unref);
	g_clear_object(&region->fluids);
}

/**
 * craft_region_block_entity_at: (skip)
 * @region: a region
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * Returns: (transfer none) (nullable): the block entity there
 */
CraftBlockEntity *
craft_region_block_entity_at(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	gint64 key = craft_block_key(x, y, z);

	return g_hash_table_lookup(region->block_entities, &key);
}

static void add_entity (CraftServer      *self,
                        CraftTickRegion  *region,
                        CraftBlockEntity *entity);

/**
 * craft_region_ensure_block_entity: (skip)
 * @self: the server
 * @region: a region
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * The block entity at (x, y, z), created when the block should have one
 * and has none (a furnace placed before block entities existed).
 *
 * Returns: (transfer none) (nullable): the block entity
 */
CraftBlockEntity *
craft_region_ensure_block_entity(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	CraftBlockEntity *e = craft_region_block_entity_at(region, x, y, z);
	guint16 id;

	if (e != NULL)
		return e;
	id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	e = craft_block_entity_new_for_block(lrg_voxel_block_registry_get_name(self->registry, id), self->items, self->smelting);
	if (e == NULL)
		return NULL;
	craft_block_entity_set_position(e, x, y, z);
	/* (0.97) one that somebody placed has its entity from then on: this one
	 * stood here before anyone, and there is some fuel left in it */
	if (id == lrg_voxel_block_registry_lookup(self->registry, "fuel_pump"))
	{
		static const gint along[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
		const gchar *beside = NULL;
		gint i;

		for (i = 0; i < 4 * 12 && beside == NULL; i++)
		{
			CraftBlockEntity *o = craft_region_block_entity_at(region, x + along[i & 3][0] * (i / 4 + 1), y, z + along[i & 3][1] * (i / 4 + 1));

			if (o != NULL && CRAFT_IS_TANK(o) &&
			    lrg_voxel_world_get_voxel(region->world, x + along[i & 3][0] * (i / 4 + 1), y, z + along[i & 3][1] * (i / 4 + 1)) == id)
				beside = craft_tank_get_fluid(CRAFT_TANK(o));
		}
		craft_tank_leave_some(e, (guint64)(craft_block_key(x, y, z) ^ (gint64)self->level->seed), beside);
	}
	add_entity(self, region, e);
	/* (0.78) a generated cupboard is a container from its first use */
	craft_rent_note_box(self, x, y, z);
	return e;
}

/* ── changes ─────────────────────────────────────────────────────────── */

/*
 * on_entity_changed:
 *
 * A block entity's state changed: its chunk needs saving and every
 * player looking into it needs the new state.
 */
static void
on_entity_changed(
	CraftBlockEntity *entity,
	gpointer          data
){
	CraftTickRegion *region = data;
	gint x;
	gint y;
	gint z;
	CraftChunkPos c;
	guint i;

	craft_block_entity_get_position(entity, &x, &y, &z);
	craft_chunk_pos_from_block(x, y, z, &c);
	if (lrg_voxel_world_has_chunk(region->world, c.x, c.y, c.z))
		lrg_voxel_world_set_chunk_modified(region->world, c.x, c.y, c.z, TRUE);
	/* (0.78) whoever or whatever put it there: in a rented place it is the tenant's */
	craft_rent_note_box(region->server, x, y, z);
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (s->container_open && s->container[0] == x && s->container[1] == y && s->container[2] == z)
			s->container_dirty = TRUE;
	}
}

/*
 * claim_computer_id:
 *
 * Records that the computer at block @key owns its id.  An id another
 * position already owns (two computers copied with their data, by a world
 * edit or the editor) gets a fresh one: the second computer starts with
 * an empty disk instead of sharing (and fighting over) the first's files.
 * Positions keep their claims until the computer is broken, so a chunk
 * unloading and loading again finds its own claim.  Any region thread may
 * call this: the table is under its own lock.
 */
static void
claim_computer_id(
	CraftServer   *self,
	CraftComputer *computer,
	gint64         key
){
	guint32 id = craft_computer_get_id(computer);
	gint64 *owner;

	g_mutex_lock(&self->computer_ids_lock);
	owner = g_hash_table_lookup(self->computer_ids, GUINT_TO_POINTER(id));
	if (owner != NULL && *owner != key)
	{
		guint32 fresh;

		do
			fresh = g_random_int();
		while (fresh == 0 || g_hash_table_contains(self->computer_ids, GUINT_TO_POINTER(fresh)));
		g_warning("computer %08x is in the world twice; the copy at %" G_GINT64_FORMAT " is now %08x with an empty disk",
		          id, key, fresh);
		craft_computer_set_id(computer, fresh);
		id = fresh;
		owner = NULL;
	}
	if (owner == NULL)
		g_hash_table_insert(self->computer_ids, GUINT_TO_POINTER(id), g_memdup2(&key, sizeof(key)));
	g_mutex_unlock(&self->computer_ids_lock);
}

static void release_computer_id (CraftServer *self, CraftComputer *computer, gint64 key);

/**
 * craft_server_claim_computer_id: (skip)
 * @self: the server
 * @computer: a computer not placed as a block (a pocket computer, a robot's)
 * @key: what it is claimed for: any number no block position gives
 *   (negative, made from what carries it)
 *
 * As a placed computer's claim (claim_computer_id()): a copy of an id
 * already in the world gets a fresh one.
 */
void
craft_server_claim_computer_id(
	CraftServer   *self,
	CraftComputer *computer,
	gint64         key
){
	claim_computer_id(self, computer, key);
}

/**
 * craft_server_release_computer_id: (skip)
 * @self: the server
 * @computer: a computer claimed with craft_server_claim_computer_id()
 * @key: the key it was claimed for
 */
void
craft_server_release_computer_id(
	CraftServer   *self,
	CraftComputer *computer,
	gint64         key
){
	release_computer_id(self, computer, key);
}

/*
 * release_computer_id:
 *
 * The computer at @key was broken: its id is free again.
 */
static void
release_computer_id(
	CraftServer   *self,
	CraftComputer *computer,
	gint64         key
){
	guint32 id = craft_computer_get_id(computer);
	gint64 *owner;

	g_mutex_lock(&self->computer_ids_lock);
	owner = g_hash_table_lookup(self->computer_ids, GUINT_TO_POINTER(id));
	if (owner != NULL && *owner == key)
		g_hash_table_remove(self->computer_ids, GUINT_TO_POINTER(id));
	g_mutex_unlock(&self->computer_ids_lock);
}

/**
 * craft_region_adopt_computer_id: (skip)
 * @self: the server
 * @region: the region of the computer
 * @computer: a computer just placed
 * @id: the id its item carried
 *
 * A computer placed from an item that remembers its id (0.39) takes that
 * id back, and with it its files.  If another computer in the world
 * already owns @id (the item was copied), it keeps its fresh one.
 */
void
craft_region_adopt_computer_id(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftComputer   *computer,
	guint32          id
){
	gint x;
	gint y;
	gint z;
	gint64 key;

	(void)region;
	if (id == 0 || id == craft_computer_get_id(computer))
		return;
	craft_block_entity_get_position(CRAFT_BLOCK_ENTITY(computer), &x, &y, &z);
	key = craft_block_key(x, y, z);
	g_mutex_lock(&self->computer_ids_lock);
	if (g_hash_table_contains(self->computer_ids, GUINT_TO_POINTER(id)))
	{
		g_mutex_unlock(&self->computer_ids_lock);
		return;
	}
	g_hash_table_remove(self->computer_ids, GUINT_TO_POINTER(craft_computer_get_id(computer)));
	g_hash_table_insert(self->computer_ids, GUINT_TO_POINTER(id), g_memdup2(&key, sizeof(key)));
	g_mutex_unlock(&self->computer_ids_lock);
	craft_computer_set_id(computer, id);
}

/* adopts @entity (owned) at its position */
static void
add_entity(
	CraftServer      *self,
	CraftTickRegion  *region,
	CraftBlockEntity *entity
){
	gint x;
	gint y;
	gint z;
	gint64 key;

	craft_block_entity_get_position(entity, &x, &y, &z);
	key = craft_block_key(x, y, z);

	/*
	 * Fix: CWE-401 - an entity this one replaces is dropped without
	 * block_changed(): its claim on a computer id would stay for good.
	 * Released before the new one claims, since both may hold the same id.
	 */
	{
		CraftBlockEntity *old = g_hash_table_lookup(region->block_entities, &key);

		if (old != NULL && old != entity && CRAFT_IS_COMPUTER(old))
			release_computer_id(self, CRAFT_COMPUTER(old), key);
	}
	/* a computer learns where its files go and what it may use, and keeps
	 * an id of its own (a copied build would otherwise share one disk) */
	if (CRAFT_IS_COMPUTER(entity))
	{
		g_autofree gchar *rom = g_build_filename(craft_get_data_dir(), "computers", "rom", NULL);

		claim_computer_id(self, CRAFT_COMPUTER(entity), key);
		craft_computer_configure(CRAFT_COMPUTER(entity), self->world_dir, rom, &self->computer_limits);
	}
	g_signal_connect(entity, "changed", G_CALLBACK(on_entity_changed), region);
	g_hash_table_replace(region->block_entities, g_memdup2(&key, sizeof(key)), entity);
	if (CRAFT_BLOCK_ENTITY_GET_CLASS(entity)->tick != NULL)
		g_hash_table_add(region->ticking, g_memdup2(&key, sizeof(key)));
}

/*
 * sync_block_state:
 *
 * Writes the state a block entity asks for (CraftBlockEntityClass
 * block_state) into its voxel and tells the clients that hold the chunk,
 * when it changed.  The chunk is marked modified by the world, so the
 * state is saved with it.
 */
static void
sync_block_state(
	CraftTickRegion  *region,
	CraftBlockEntity *e
){
	CraftBlockEntityClass *klass = CRAFT_BLOCK_ENTITY_GET_CLASS(e);
	guint16 cur;
	guint16 want;
	gint x;
	gint y;
	gint z;

	if (klass->block_state == NULL)
		return;
	craft_block_entity_get_position(e, &x, &y, &z);
	/* the entity owns the low byte (lit); the rest (facing) stays */
	cur = lrg_voxel_world_get_state(region->world, x, y, z);
	want = (guint16)((cur & ~CRAFT_BLOCK_STATE_OWN_MASK) | (klass->block_state(e) & CRAFT_BLOCK_STATE_OWN_MASK));
	if (cur == want)
		return;
	lrg_voxel_world_set_state(region->world, x, y, z, want);
	craft_region_broadcast_block_state(region, x, y, z, lrg_voxel_world_get_voxel(region->world, x, y, z), want);
}

/* closes every window onto the block at (x, y, z) */
static void
close_windows(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint i;

	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (s->container_open && s->container_vehicle == 0 && s->container[0] == x && s->container[1] == y &&
		    s->container[2] == z)
		{
			s->container_open = FALSE;
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CONTAINER, "(sa(qqqu)@a{sv})", "",
			                                              NULL, g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0)));
		}
	}
}

/**
 * craft_region_schedule_tick: (skip)
 * @region: a region
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @delay: ticks from now (at least 1)
 *
 * Schedules a block update.  A block already waiting keeps the earlier of
 * the two times.
 */
void
craft_region_schedule_tick(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint            delay
){
	gint64 key = craft_block_key(x, y, z);
	GSequenceIter *it = g_hash_table_lookup(region->tick_index, &key);
	CraftBlockTick *t;
	guint64 due = region->ticks + MAX(delay, 1u);

	if (it != NULL)
	{
		t = g_sequence_get(it);
		if (t->due <= due)
			return;
		g_sequence_remove(it);
	}
	t = g_new(CraftBlockTick, 1);
	t->x = x;
	t->y = y;
	t->z = z;
	t->due = due;
	t->seq = region->tick_seq++;
	it = g_sequence_insert_sorted(region->block_ticks, t, tick_compare, NULL);
	g_hash_table_replace(region->tick_index, g_memdup2(&key, sizeof(key)), it);
}

/**
 * craft_region_block_changed: (skip)
 * @self: the server
 * @region: the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @old_id: what was there
 * @new_id: what is there now
 *
 * Keeps block entities and fluids in step with a block change that has
 * been made: the old block's entity drops its contents and goes, the new
 * block's entity is created, and fluids at and around the block wake.
 */
void
craft_region_block_changed(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint16          old_id,
	guint16          new_id
){
	gint64 key = craft_block_key(x, y, z);
	CraftBlockEntity *entity;
	guint i;

	if (old_id == new_id)
		return;
	/* a hideout's core, outpost or expansion gone (0.59): its zone follows */
	craft_hideout_block_changed(self, NULL, x, y, z, old_id, new_id);

	/* a pipeline, line or one of their devices joins or leaves the global graph */
	craft_net_block_changed(self, x, y, z, old_id, new_id);
	craft_internet_block_changed(self, x, y, z, old_id, new_id);

	/* a portal's frame or portal broken: the portal goes */
	craft_portals_block_changed(self, region, x, y, z, old_id, new_id);

	/* a station, signal, points lever, mast or water tower (0.48) */
	craft_railway_block_changed(self, region, x, y, z, old_id, new_id);
	/* a wall on the Moon opened or closed (0.73) */
	craft_space_block_changed(self, x, y, z, old_id, new_id);
	/* a reactor or corium dug out (0.49) */
	craft_nuclear_block_changed(self, x, y, z, old_id);
	/* a vending machine broken leaves the market (0.50) */
	if (g_strcmp0(lrg_voxel_block_registry_get_name(self->registry, old_id), "vending_machine") == 0)
		craft_economy_block_changed(self, region, x, y, z);

	/* a wire or a power device changed: the region's networks are found again */
	if (craft_power_is_power_block(self, old_id) || craft_power_is_power_block(self, new_id))
		craft_power_grid_mark_dirty(region->power);

	/* 1. the old block's entity goes, scattering what it held */
	entity = g_hash_table_lookup(region->block_entities, &key);
	if (entity != NULL)
	{
		CraftInventory *inv = craft_block_entity_get_inventory(entity);
		gdouble pos[3] = { x + 0.5, y + 0.5, z + 0.5 };

		close_windows(region, x, y, z);
		/* a broken tank of crude spills it (0.46): poured on the next spill pass */
		{
			const gchar *fluid = NULL;
			guint amount = craft_tank_get_contents(entity, &fluid);

			if (amount > 0 && fluid != NULL && (g_str_has_suffix(fluid, "_crude") || g_strcmp0(fluid, "crude_oil") == 0))
				craft_spills_queue(self, x, y, z, amount);
		}
		for (i = 0; inv != NULL && i < craft_inventory_get_size(inv); i++)
		{
			const CraftItemStack *st = craft_inventory_get(inv, i);

			if (!craft_item_stack_is_empty(st))
				craft_region_spawn_item(self, region, pos, st, NULL);
		}
		g_signal_handlers_disconnect_by_data(entity, region);
		if (CRAFT_IS_COMPUTER(entity))
			release_computer_id(self, CRAFT_COMPUTER(entity), key);
		if (CRAFT_IS_RACK(entity))
			craft_rack_vacate(self, CRAFT_RACK(entity));
		if (CRAFT_IS_RACK(entity) || CRAFT_IS_SITE_CONTROLLER(entity))
			craft_compute_forget(self, key);
		g_hash_table_remove(region->ticking, &key);
		g_hash_table_remove(region->block_entities, &key);
	}

	/* 2. the new block's entity, if it has one */
	entity = craft_block_entity_new_for_block(lrg_voxel_block_registry_get_name(self->registry, new_id), self->items,
	                                          self->smelting);
	if (entity != NULL)
	{
		craft_block_entity_set_position(entity, x, y, z);
		add_entity(self, region, entity);
		craft_rent_note_box(self, x, y, z);
	}

	/* the other half of a fridge or a door goes with this one */
	craft_parts_block_changed(self, region, x, y, z, old_id, new_id);
	/* and the rest of a wrecked car (0.120) */
	craft_wrecks_block_changed(self, region, x, y, z, old_id, new_id);

	/* what has to do with GPLstone (0.124) */
	craft_piston_block_changed(self, region, x, y, z, old_id);
	craft_gplstone_block_changed(self, region, x, y, z, old_id, new_id);

	/* 3. a plant standing on a block that went (or turned soft) breaks */
	if (!lrg_voxel_block_registry_is_collidable(self->registry, new_id))
		craft_nature_support(self, region, x, y, z);

	/* 4. fluids here and around flow into (or out of) the change */
	craft_fluids_wake(self, region, x, y, z);
}

/* ── moving with chunks ──────────────────────────────────────────────── */

/**
 * craft_region_chunk_data: (skip)
 * @self: the server
 * @region: the region holding the chunk
 * @cx: chunk X
 * @cy: chunk Y
 * @cz: chunk Z
 * @take: also remove them from the region (the chunk unloads or moves)
 *
 * Returns: (transfer full) (nullable): the chunk's block entities and
 *   pending ticks as %CRAFT_BLOCK_DATA_TYPE_STRING, %NULL when it has none.
 *   Fluid cells still moving are pending ticks too (due at once): they
 *   wake again where the chunk is restored.
 */
GVariant *
craft_region_chunk_data(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             cx,
	gint             cy,
	gint             cz,
	gboolean         take
){
	GVariantBuilder be;
	GVariantBuilder tk;
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	GSequenceIter *it;
	guint n = 0;
	gint x0 = cx * LRG_VOXEL_CHUNK_SIZE;
	gint y0 = cy * LRG_VOXEL_CHUNK_SIZE;
	gint z0 = cz * LRG_VOXEL_CHUNK_SIZE;

	(void)self;
	g_variant_builder_init(&be, G_VARIANT_TYPE("a(iiisa{sv})"));
	g_variant_builder_init(&tk, G_VARIANT_TYPE("a(iiiu)"));

	/* block entities inside the chunk (few per region: a scan is fine) */
	g_hash_table_iter_init(&iter, region->block_entities);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		gint x;
		gint y;
		gint z;

		craft_block_entity_get_position(v, &x, &y, &z);
		if (x < x0 || x >= x0 + LRG_VOXEL_CHUNK_SIZE || y < y0 || y >= y0 + LRG_VOXEL_CHUNK_SIZE ||
		    z < z0 || z >= z0 + LRG_VOXEL_CHUNK_SIZE)
			continue;
		{
			/* contents carry item names too: ids move when blocks are added */
			g_autoptr(GVariant) named = craft_item_registry_name_state_items(self->items, craft_block_entity_save(v));

			g_variant_builder_add(&be, "(iiis@a{sv})", x, y, z, craft_block_entity_get_kind(v), named);
		}
		n++;
		if (take)
		{
			g_signal_handlers_disconnect_by_data(v, region);
			g_hash_table_remove(region->ticking, k);
			g_hash_table_iter_remove(&iter);
		}
	}

	/* pending ticks inside it, as ticks left */
	it = g_sequence_get_begin_iter(region->block_ticks);
	while (!g_sequence_iter_is_end(it))
	{
		CraftBlockTick *t = g_sequence_get(it);
		GSequenceIter *next = g_sequence_iter_next(it);

		if (t->x >= x0 && t->x < x0 + LRG_VOXEL_CHUNK_SIZE && t->y >= y0 && t->y < y0 + LRG_VOXEL_CHUNK_SIZE &&
		    t->z >= z0 && t->z < z0 + LRG_VOXEL_CHUNK_SIZE)
		{
			g_variant_builder_add(&tk, "(iiiu)", t->x, t->y, t->z,
			                      (guint32)(t->due > region->ticks ? t->due - region->ticks : 1));
			n++;
			if (take)
			{
				gint64 key = craft_block_key(t->x, t->y, t->z);

				g_hash_table_remove(region->tick_index, &key);
				g_sequence_remove(it);
			}
		}
		it = next;
	}

	/* fluid still moving in it: saved as ticks due at once */
	if (region->fluids != NULL)
	{
		g_autoptr(GArray) awake = lrg_voxel_fluid_sim_take_chunk(region->fluids, cx, cy, cz, take);
		guint i;

		for (i = 0; i + 2 < awake->len; i += 3)
		{
			g_variant_builder_add(&tk, "(iiiu)", g_array_index(awake, gint, i), g_array_index(awake, gint, i + 1),
			                      g_array_index(awake, gint, i + 2), (guint32)1);
			n++;
		}
	}

	if (n == 0)
	{
		g_variant_builder_clear(&be);
		g_variant_builder_clear(&tk);
		return NULL;
	}
	return g_variant_ref_sink(g_variant_new("(@a(iiisa{sv})@a(iiiu))", g_variant_builder_end(&be),
	                                        g_variant_builder_end(&tk)));
}

/**
 * craft_region_add_chunk_data: (skip)
 * @self: the server
 * @region: the region now holding the chunk
 * @data: (nullable): what craft_region_chunk_data() or the block data
 *   store gave for it
 *
 * Restores a chunk's block entities and pending ticks.  Entries of an
 * unknown kind, or whose block no longer matches, are dropped.
 */
void
craft_region_add_chunk_data(
	CraftServer     *self,
	CraftTickRegion *region,
	GVariant        *data
){
	g_autoptr(GVariant) entities = NULL;
	g_autoptr(GVariant) ticks = NULL;
	GVariantIter iter;
	gint x;
	gint y;
	gint z;
	const gchar *kind;
	GVariant *state;
	guint32 left;

	if (data == NULL || !g_variant_is_of_type(data, G_VARIANT_TYPE(CRAFT_BLOCK_DATA_TYPE_STRING)))
		return;
	entities = g_variant_get_child_value(data, 0);
	ticks = g_variant_get_child_value(data, 1);

	g_variant_iter_init(&iter, entities);
	while (g_variant_iter_next(&iter, "(iii&s@a{sv})", &x, &y, &z, &kind, &state))
	{
		guint16 id = lrg_voxel_world_get_voxel(region->world, x, y, z);
		g_autoptr(CraftBlockEntity) e = craft_block_entity_new_for_block(lrg_voxel_block_registry_get_name(self->registry, id),
		                                                                 self->items, self->smelting);

		if (e != NULL && g_strcmp0(craft_block_entity_get_kind(e), kind) == 0)
		{
			g_autoptr(GVariant) resolved = craft_item_registry_resolve_state_items(self->items, state);

			craft_block_entity_set_position(e, x, y, z);
			craft_block_entity_load(e, resolved);
			add_entity(self, region, g_steal_pointer(&e));
		}
		else
		{
			g_debug("dropping a stale %s at %d,%d,%d", kind, x, y, z);
		}
		g_variant_unref(state);
	}

	g_variant_iter_init(&iter, ticks);
	while (g_variant_iter_next(&iter, "(iiiu)", &x, &y, &z, &left))
		craft_region_schedule_tick(region, x, y, z, left);
}

/* ── the tick ────────────────────────────────────────────────────────── */

/**
 * craft_region_tick_blocks: (skip)
 * @self: the server
 * @region: the region
 *
 * Runs the block updates that are due (up to a cap; the rest wait a
 * tick), ticks block entities that tick, and refreshes open windows.
 */
void
craft_region_tick_blocks(
	CraftServer     *self,
	CraftTickRegion *region
){
	CraftEntityTick ctx;
	GHashTableIter iter;
	gpointer k;
	guint n;
	guint i;

	/* 0. random ticks: crops, saplings and cane grow */
	craft_nature_random_ticks(self, region);

	/* 1. due block ticks wake their fluid (cells restored with a chunk) */
	for (n = 0; n < MAX_BLOCK_TICKS_PER_TICK && g_sequence_get_length(region->block_ticks) > 0; n++)
	{
		GSequenceIter *first = g_sequence_get_begin_iter(region->block_ticks);
		CraftBlockTick t = *(CraftBlockTick *)g_sequence_get(first);
		gint64 key;

		if (t.due > region->ticks)
			break;
		key = craft_block_key(t.x, t.y, t.z);
		g_hash_table_remove(region->tick_index, &key);
		g_sequence_remove(first);
		/* a fire burns on; anything else is fluid waking */
		if (!craft_gplstone_block_tick(self, region, t.x, t.y, t.z) && !craft_weather_fire_tick(self, region, t.x, t.y, t.z))
			lrg_voxel_fluid_sim_wake_cell(craft_region_fluids(self, region), t.x, t.y, t.z);
	}
	craft_fluids_tick(self, region);
	craft_spills_tick(self, region);
	craft_pollution_region_tick(self, region);
	craft_space_region_tick(self, region);
	craft_ships_region_tick(self, region);
	craft_cooling_region_tick(self, region);

	/* (0.124) signals before what they switch */
	craft_gplstone_region_tick(self, region);

	/* 2. electricity first: devices tick knowing what they got */
	craft_power_region_tick(self, region);

	/* 3. block entities that tick (a snapshot: a tick may remove one) */
	ctx.server = self;
	ctx.region = region;
	ctx.dt = 1.0 / self->tick_rate;
	if (g_hash_table_size(region->ticking) > 0)
	{
		g_autoptr(GArray) keys = g_array_new(FALSE, FALSE, sizeof(gint64));

		guint first;

		g_hash_table_iter_init(&iter, region->ticking);
		while (g_hash_table_iter_next(&iter, &k, NULL))
			g_array_append_val(keys, *(gint64 *)k);
		/* computers share the region's budget: each tick starts one further
		 * along, so the ones the budget leaves waiting differ every tick and
		 * none waits for good */
		first = (guint)(region->ticks % keys->len);
		craft_computer_set_deadline(self->computer_region_budget_us > 0
		                            ? g_get_monotonic_time() + self->computer_region_budget_us : 0);
		for (i = 0; i < keys->len; i++)
		{
			CraftBlockEntity *e = g_hash_table_lookup(region->block_entities,
			                                          &g_array_index(keys, gint64, (first + i) % keys->len));

			if (e != NULL)
			{
				craft_block_entity_tick(e, &ctx);
				sync_block_state(region, e);
			}
		}
		craft_computer_set_deadline(0);
	}

	/* 4. windows: closed when the player walked off, refreshed when changed */
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);
		gboolean in_it = FALSE;

		/* contracts that changed (0.64), window or none */
		if (s->contracts_dirty)
			craft_quests_send(self, s);
		if (s->guide_dirty)
			craft_guide_send(self, s);
		if (!s->container_open)
			continue;
		/* a vehicle's cargo box follows the vehicle */
		if (s->container_vehicle != 0)
		{
			CraftEntity *v = craft_region_find_entity(region, s->container_vehicle);
			gdouble vp[3];

			if (v != NULL)
			{
				craft_entity_get_position(v, vp);
				s->container[0] = (gint)floor(vp[0]);
				s->container[1] = (gint)floor(vp[1]);
				s->container[2] = (gint)floor(vp[2]);
				/* 0.74: who stands in a train car at speed is seen blocks behind
				 * it: in it is near enough */
				in_it = CRAFT_IS_VEHICLE(v) && craft_vehicle_get_camper(CRAFT_VEHICLE(v)) != NULL &&
				        craft_mobile_grid_aboard(region, s->pos) == (CraftVehicle *)v;
			}
		}
		if (craft_session_container(region, s) == NULL ||
		    s->dead ||
		    (!in_it && (fabs(s->pos[0] - s->container[0] - 0.5) > 8.0 || fabs(s->pos[1] - s->container[1]) > 8.0 ||
		                fabs(s->pos[2] - s->container[2] - 0.5) > 8.0)))
		{
			if (s->container_vehicle != 0)
			{
				s->container_open = FALSE;
				s->container_vehicle = 0;
				craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CONTAINER, "(sa(qqqu)@a{sv})", "",
				                                              NULL, g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0)));
			}
			else
				close_windows(region, s->container[0], s->container[1], s->container[2]);
			continue;
		}
		if (s->container_dirty)
			craft_player_send_container(self, region, s);
	}
}
