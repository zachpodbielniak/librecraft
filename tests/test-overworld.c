/* test-overworld.c - the overworld generator
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Generates real chunks with the shipped recipe and checks what a world
 * must have: determinism across threads and order, many biomes of
 * different sizes, oceans and land, open caves underground, the new ores
 * and rock, plants and trees on the surface, and structures that
 * `locate` finds and that are actually built where it says.
 */

#include "librecraft.h"

#include <string.h>

typedef struct
{
	LrgVoxelBlockRegistry *reg;
	CraftWorldGenerator   *gen;
} Fixture;

static void
fixture_setup(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;

	(void)data;
	f->reg = craft_blocks_load(NULL, &error);
	g_assert_no_error(error);
	f->gen = craft_world_generator_new(f->reg, "overworld", 1234, -256, 511, &error);
	g_assert_no_error(error);
	g_assert_nonnull(f->gen);
}

static void
fixture_teardown(
	Fixture       *f,
	gconstpointer  data
){
	(void)data;
	g_clear_object(&f->gen);
	g_clear_object(&f->reg);
}

static LrgVoxelChunk *
gen(
	Fixture *f,
	gint     cx,
	gint     cy,
	gint     cz
){
	return lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(f->gen), cx, cy, cz);
}

/* the same chunk twice, from a fresh generator and after others: identical */
static void
test_deterministic(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftWorldGenerator) other = craft_world_generator_new(f->reg, "overworld", 1234, -256, 511, &error);
	g_autoptr(LrgVoxelChunk) a = NULL;
	g_autoptr(LrgVoxelChunk) b = NULL;
	gint i;

	(void)data;
	g_assert_no_error(error);
	a = gen(f, 3, 2, -4);
	/* warm the other generator's cache in a different order first */
	for (i = 0; i < 4; i++)
	{
		g_autoptr(LrgVoxelChunk) x = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(other), i, 2, -4);

		(void)x;
	}
	b = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(other), 3, 2, -4);
	g_assert_cmpuint(lrg_voxel_chunk_checksum(a), ==, lrg_voxel_chunk_checksum(b));
	g_assert_cmpstr(craft_world_generator_get_kind(f->gen), ==, "overworld");
}

/* the old name still makes the classic terrain */
static void
test_classic_alias(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftWorldGenerator) old = craft_world_generator_new(f->reg, "default", 42, -256, 511, &error);

	(void)data;
	g_assert_no_error(error);
	g_assert_cmpstr(craft_world_generator_get_kind(old), ==, "classic");
	g_assert_nonnull(craft_world_generator_biome_at(old, 0, 0));
	g_assert_null(craft_world_generator_new(f->reg, "nonsense", 42, -256, 511, &error));
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD);
}

/* a 12 km square holds many biomes, oceans and land, of different sizes */
static void
test_biomes(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GHashTable) seen = g_hash_table_new(g_str_hash, g_str_equal);
	gint land = 0;
	gint water = 0;
	gint x;
	gint z;
	guint large = 0;
	guint small = 0;

	(void)data;
	for (x = -6000; x <= 6000; x += 96)
		for (z = -6000; z <= 6000; z += 96)
		{
			const gchar *b = craft_world_generator_biome_at(f->gen, x, z);
			guint n;

			g_assert_nonnull(b);
			n = GPOINTER_TO_UINT(g_hash_table_lookup(seen, b));
			g_hash_table_insert(seen, (gpointer)b, GUINT_TO_POINTER(n + 1));
			if (craft_world_generator_is_land(f->gen, x, z))
				land++;
			else
				water++;
		}
	g_test_message("%u biomes, %d land, %d water samples", g_hash_table_size(seen), land, water);
	g_assert_cmpuint(g_hash_table_size(seen), >=, 14);
	g_assert_cmpint(land, >, 1000);
	g_assert_cmpint(water, >, 300);
	/* a large biome covers far more ground than a small one */
	large = GPOINTER_TO_UINT(g_hash_table_lookup(seen, "plains")) + GPOINTER_TO_UINT(g_hash_table_lookup(seen, "forest"));
	small = GPOINTER_TO_UINT(g_hash_table_lookup(seen, "flower_field")) + GPOINTER_TO_UINT(g_hash_table_lookup(seen, "oasis"));
	g_assert_cmpuint(large, >, 4 * small);
}

/* underground there are big open spaces, rock strata and the new ores */
static void
test_underground(
	Fixture       *f,
	gconstpointer  data
){
	guint16 stone = lrg_voxel_block_registry_lookup(f->reg, "stone");
	guint16 granite = lrg_voxel_block_registry_lookup(f->reg, "granite");
	guint16 lead = lrg_voxel_block_registry_lookup(f->reg, "lead_ore");
	guint16 coal = lrg_voxel_block_registry_lookup(f->reg, "coal_ore");
	guint16 lava = lrg_voxel_block_registry_lookup(f->reg, "lava");
	guint64 air = 0;
	guint64 total = 0;
	guint64 n_granite = 0;
	guint64 n_lead = 0;
	guint64 n_coal = 0;
	guint64 n_lava = 0;
	gint cx;
	gint cz;
	gint cy;

	(void)data;
	for (cx = 0; cx < 4; cx++)
		for (cz = 0; cz < 4; cz++)
			for (cy = -7; cy <= 0; cy++)
			{
				g_autoptr(LrgVoxelChunk) c = gen(f, cx, cy, cz);

				total += 32 * 32 * 32;
				air += 32 * 32 * 32 - lrg_voxel_chunk_count_non_air(c);
				n_granite += lrg_voxel_chunk_count_id(c, granite);
				n_lead += lrg_voxel_chunk_count_id(c, lead);
				n_coal += lrg_voxel_chunk_count_id(c, coal);
				n_lava += lrg_voxel_chunk_count_id(c, lava);
				(void)stone;
			}
	g_test_message("underground: %.1f%% open, granite %" G_GUINT64_FORMAT ", lead %" G_GUINT64_FORMAT
	               ", coal %" G_GUINT64_FORMAT ", lava %" G_GUINT64_FORMAT,
	               100.0 * (gdouble)air / (gdouble)total, n_granite, n_lead, n_coal, n_lava);
	/* caves: a few percent of the rock is open, not swiss cheese */
	g_assert_cmpfloat((gdouble)air / (gdouble)total, >, 0.02);
	g_assert_cmpfloat((gdouble)air / (gdouble)total, <, 0.35);
	g_assert_cmpuint(n_granite, >, 0);
	g_assert_cmpuint(n_lead, >, 0);
	g_assert_cmpuint(n_coal, >, 0);
}

/* the surface around a forest or plains has plants and trees */
static void
test_surface(
	Fixture       *f,
	gconstpointer  data
){
	guint16 grass = lrg_voxel_block_registry_lookup(f->reg, "tall_grass");
	guint16 oak = lrg_voxel_block_registry_lookup(f->reg, "oak_log");
	guint16 birch = lrg_voxel_block_registry_lookup(f->reg, "birch_log");
	gint x;
	gint y;
	gint z;
	guint64 plants = 0;
	guint64 logs = 0;
	gint cx;
	gint cz;

	(void)data;
	g_assert_true(craft_world_generator_locate(f->gen, "biome", "forest", 0, 0, 8000, &x, &y, &z));
	for (cx = x / 32 - 2; cx <= x / 32 + 2; cx++)
		for (cz = z / 32 - 2; cz <= z / 32 + 2; cz++)
		{
			gint cy;

			for (cy = (y - 40) / 32; cy <= (y + 40) / 32; cy++)
			{
				g_autoptr(LrgVoxelChunk) c = gen(f, cx, cy, cz);

				plants += lrg_voxel_chunk_count_id(c, grass);
				logs += lrg_voxel_chunk_count_id(c, oak) + lrg_voxel_chunk_count_id(c, birch);
			}
		}
	g_test_message("forest at %d %d %d: %" G_GUINT64_FORMAT " grass, %" G_GUINT64_FORMAT " logs", x, y, z, plants, logs);
	g_assert_cmpuint(logs, >, 50);
	g_assert_cmpuint(plants, >, 10);
}

/* locate finds every structure, and the chunk there contains it */
static void
test_structures(
	Fixture       *f,
	gconstpointer  data
){
	static const struct
	{
		const gchar *name;
		const gchar *marker;
	} kinds[] = {
		{ "dungeon", "loot_chest" },
		{ "mineshaft", "oak_planks" },
		{ "desert_pyramid", "loot_chest" },
		{ "ruined_cabin", "loot_chest" },
		{ "ruined_lab", "loot_chest" },
		{ "watchtower", "loot_chest" },
		{ "oil_derrick", "loot_chest" },
		/* settlements (0.37): their trade stalls */
		{ "village", "trade_stall" },
		{ "fuel_outpost", "trade_stall" },
	};
	guint i;

	(void)data;
	for (i = 0; i < G_N_ELEMENTS(kinds); i++)
	{
		guint16 marker = lrg_voxel_block_registry_lookup(f->reg, kinds[i].marker);
		guint64 found = 0;
		gint x;
		gint y;
		gint z;
		gint dx;
		gint dz;
		gint dy;

		if (!craft_world_generator_locate(f->gen, "structure", kinds[i].name, 0, 0, 12000, &x, &y, &z))
		{
			g_test_message("no %s within 12000 blocks", kinds[i].name);
			g_assert_not_reached();
		}
		for (dx = -1; dx <= 1; dx++)
			for (dz = -1; dz <= 1; dz++)
				for (dy = -1; dy <= 1; dy++)
				{
					g_autoptr(LrgVoxelChunk) c = gen(f, (x >> 5) + dx, (y >> 5) + dy, (z >> 5) + dz);

					found += lrg_voxel_chunk_count_id(c, marker);
				}
		g_test_message("%s at %d %d %d (%" G_GUINT64_FORMAT " %s)", kinds[i].name, x, y, z, found, kinds[i].marker);
		g_assert_cmpuint(found, >, 0);
	}
	{
		gint x;
		gint y;
		gint z;

		g_assert_false(craft_world_generator_locate(f->gen, "structure", "castle", 0, 0, 1000, &x, &y, &z));
	}
}

/* fast enough to stream: a column of chunks in well under a second */
static void
test_speed(
	Fixture       *f,
	gconstpointer  data
){
	gint64 t0 = g_get_monotonic_time();
	gdouble ms;
	gint cy;
	gint cx;

	(void)data;
	for (cx = 40; cx < 44; cx++)
		for (cy = -8; cy < 16; cy++)
		{
			g_autoptr(LrgVoxelChunk) c = gen(f, cx, cy, 17);

			(void)c;
		}
	ms = (gdouble)(g_get_monotonic_time() - t0) / 1000.0 / 96.0;
	g_test_message("%.2f ms per chunk", ms);
	g_assert_cmpfloat(ms, <, 60.0);
}

/* overworld2 (0.46): open oil pools, the same every time, and grass by climate */
static void
test_overworld2(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftWorldGenerator) g2 = craft_world_generator_new(f->reg, "overworld2", 1234, -256, 511, &error);
	g_autoptr(CraftWorldGenerator) again = craft_world_generator_new(f->reg, "overworld2", 1234, -256, 511, &error);
	guint16 oil = lrg_voxel_block_registry_lookup(f->reg, "crude_oil");
	guint16 tar = lrg_voxel_block_registry_lookup(f->reg, "tar_sand");
	guint16 seep = lrg_voxel_block_registry_lookup(f->reg, "oil_seep");
	g_autoptr(GHashTable) grasses = g_hash_table_new(g_direct_hash, g_direct_equal);
	CraftOilReservoir r;
	gint radius = 0;
	gint found = 0;
	gint cx;
	gint cz;
	gint i;
	gint k;

	(void)data;
	g_assert_no_error(error);
	g_assert_cmpstr(craft_world_generator_get_kind(g2), ==, "overworld2");
	/* 1. a pool: the first seeping reservoir the hash opens */
	for (cz = -12; cz <= 12 && !found; cz++)
		for (cx = -12; cx <= 12 && !found; cx++)
			if (craft_oil_reservoir_in_cell(1234, cx, cz, -256, &r) && craft_world_generator_pool(g2, &r, &radius))
				found = 1;
	g_assert_true(found);
	g_assert_cmpint(radius, >=, 2);
	g_assert_cmpint(radius, <=, 4);
	{
		gint top = craft_world_generator_surface_height(g2, r.center[0], r.center[2]);
		gint ccx = r.center[0] >> 5;
		gint ccy = top >> 5;
		gint ccz = r.center[2] >> 5;
		g_autoptr(LrgVoxelChunk) a = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(g2), ccx, ccy, ccz);
		g_autoptr(LrgVoxelChunk) b = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(again), ccx, ccy, ccz);
		g_autoptr(LrgVoxelChunk) old = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(f->gen), ccx, ccy, ccz);
		gint lx = r.center[0] - ccx * 32;
		gint ly = top - ccy * 32;
		gint lz = r.center[2] - ccz * 32;
		guint tars = 0;
		guint16 state;

		/* pure: two generators agree */
		g_assert_cmpuint(lrg_voxel_chunk_checksum(a), ==, lrg_voxel_chunk_checksum(b));
		/* crude at the centre, a source (a pool that fills from below) */
		g_assert_cmpuint(lrg_voxel_chunk_get(a, (guint)lx, (guint)ly, (guint)lz), ==, oil);
		state = lrg_voxel_chunk_get_state(a, (guint)lx, (guint)ly, (guint)lz);
		g_assert_true(lrg_voxel_fluid_state_is_source(state));
		/* a tar rim around it (in this chunk's part of the ring) */
		for (k = 0; k < 32; k++)
			for (i = 0; i < 32; i++)
			{
				gint y;

				for (y = MAX(0, ly - 4); y < MIN(32, ly + 4); y++)
					if (lrg_voxel_chunk_get(a, (guint)i, (guint)y, (guint)k) == tar)
						tars++;
			}
		g_assert_cmpuint(tars, >, 0);
		/* the old overworld has no pool there (a seep at most) */
		g_assert_true(lrg_voxel_chunk_get(old, (guint)lx, (guint)ly, (guint)lz) != oil);
		(void)seep;
	}
	/* 2. grass by climate: a coarse sample of surfaces finds the new kinds */
	g_hash_table_add(grasses, GUINT_TO_POINTER((guint)lrg_voxel_block_registry_lookup(f->reg, "meadow_grass")));
	g_hash_table_add(grasses, GUINT_TO_POINTER((guint)lrg_voxel_block_registry_lookup(f->reg, "dry_grass")));
	g_hash_table_add(grasses, GUINT_TO_POINTER((guint)lrg_voxel_block_registry_lookup(f->reg, "tundra_grass")));
	g_hash_table_add(grasses, GUINT_TO_POINTER((guint)lrg_voxel_block_registry_lookup(f->reg, "marsh_grass")));
	found = 0;
	for (k = -6; k <= 6 && found < 2; k++)
		for (i = -6; i <= 6 && found < 2; i++)
		{
			gint x = i * 600 + 7;
			gint z = k * 600 + 7;
			gint top = craft_world_generator_surface_height(g2, x, z);
			g_autoptr(LrgVoxelChunk) c = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(g2), x >> 5, top >> 5, z >> 5);
			guint16 id = lrg_voxel_chunk_get(c, (guint)(x & 31), (guint)(top & 31), (guint)(z & 31));

			if (g_hash_table_contains(grasses, GUINT_TO_POINTER((guint)id)))
				found++;
		}
	g_assert_cmpint(found, >=, 1);
}

/* (0.97) the lava pools the guide leads to are there, in several worlds: the
 * finder asks what the generator digs without digging it */
static void
test_lava_pools(
	Fixture       *f,
	gconstpointer  data
){
	guint16 lava = lrg_voxel_block_registry_lookup(f->reg, "lava");
	guint found = 0;
	guint seed;

	(void)data;
	for (seed = 1; seed <= 6; seed++)
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(CraftWorldGenerator) g = craft_world_generator_new(f->reg, "overworld4", seed * 7919u, -256, 511, &error);
		gint i;
		gint j;

		g_assert_no_error(error);
		for (i = -20; i < 20; i++)
			for (j = -20; j < 20; j++)
			{
				gint x;
				gint z;

				if (craft_world_generator_lava_pool_in(g, i * 32, j * 32, 32, &x, &z))
				{
					gint y = craft_world_generator_surface_height(g, x, z);
					g_autoptr(LrgVoxelChunk) c = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(g), x >> 5, y >> 5, z >> 5);

					g_assert_true(x >= i * 32 && x < i * 32 + 32 && z >= j * 32 && z < j * 32 + 32);
					g_assert_cmpuint(lrg_voxel_chunk_get(c, (guint)(x & 31), (guint)(y & 31), (guint)(z & 31)), ==, lava);
					found++;
				}
			}
	}
	g_test_message("%u pools", found);
	g_assert_cmpuint(found, >=, 3);
}

/* (0.99) the same for the oil seeps: each one the guide leads to is there, dry
 * and on top, and there are enough of them for a player on foot */
static void
test_oil_seeps(
	Fixture       *f,
	gconstpointer  data
){
	guint16 seep = lrg_voxel_block_registry_lookup(f->reg, "oil_seep");
	guint found = 0;
	guint seed;

	(void)data;
	for (seed = 1; seed <= 4; seed++)
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(CraftWorldGenerator) g = craft_world_generator_new(f->reg, "overworld4", seed * 7919u, -256, 511, &error);
		gint i;
		gint j;

		g_assert_no_error(error);
		for (i = -32; i < 32; i++)
			for (j = -32; j < 32; j++)
			{
				gint x;
				gint z;

				if (craft_world_generator_oil_seep_in(g, i * 32, j * 32, 32, &x, &z))
				{
					gint y = craft_world_generator_surface_height(g, x, z);
					g_autoptr(LrgVoxelChunk) c = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(g), x >> 5, y >> 5, z >> 5);

					g_assert_true(x >= i * 32 && x < i * 32 + 32 && z >= j * 32 && z < j * 32 + 32);
					g_assert_cmpint(y, >=, craft_world_generator_get_sea_level(g));
					if (lrg_voxel_chunk_get(c, (guint)(x & 31), (guint)(y & 31), (guint)(z & 31)) != seep)
						g_error("seed %u: no seep at %d %d %d", seed * 7919u, x, y, z);
					found++;
				}
			}
	}
	g_test_message("%u seeps", found);
	g_assert_cmpuint(found, >=, 40);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/overworld/deterministic", Fixture, NULL, fixture_setup, test_deterministic, fixture_teardown);
	g_test_add("/overworld/classic-alias", Fixture, NULL, fixture_setup, test_classic_alias, fixture_teardown);
	g_test_add("/overworld/biomes", Fixture, NULL, fixture_setup, test_biomes, fixture_teardown);
	g_test_add("/overworld/underground", Fixture, NULL, fixture_setup, test_underground, fixture_teardown);
	g_test_add("/overworld/surface", Fixture, NULL, fixture_setup, test_surface, fixture_teardown);
	g_test_add("/overworld/structures", Fixture, NULL, fixture_setup, test_structures, fixture_teardown);
	g_test_add("/overworld/speed", Fixture, NULL, fixture_setup, test_speed, fixture_teardown);
	g_test_add("/overworld/overworld2", Fixture, NULL, fixture_setup, test_overworld2, fixture_teardown);
	g_test_add("/overworld/lava-pools", Fixture, NULL, fixture_setup, test_lava_pools, fixture_teardown);
	g_test_add("/overworld/oil-seeps", Fixture, NULL, fixture_setup, test_oil_seeps, fixture_teardown);
	return g_test_run();
}
