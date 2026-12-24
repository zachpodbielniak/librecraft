/* test-deep.c - the Deep: the dimension band and its terrain
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Which world a place is in, its border and where a portal leads (and
 * back); the Deep's generator: bedrock floor and lid, rock roof, lava
 * below the lava level, caverns open in the middle, basalt columns,
 * ores, vents on floors above the lava, the same chunk for the same seed,
 * floor heights; and the world generator sending the band to it (and
 * calling it "deep").
 */

#include <librecraft.h>

#include <math.h>
#include <string.h>

static LrgVoxelBlockRegistry *
blocks(void)
{
	g_autoptr(GError) error = NULL;
	LrgVoxelBlockRegistry *r = craft_blocks_load(NULL, &error);

	g_assert_no_error(error);
	return r;
}

/* test_band:
 * Which world, borders, portal targets there and back. */
static void
test_band(
	void
){
	gdouble x;
	gdouble z;

	g_assert_cmpint(craft_dimension_at(0.0, 0.0), ==, CRAFT_DIMENSION_OVERWORLD);
	g_assert_cmpint(craft_dimension_at(1048576.0, 0.0), ==, CRAFT_DIMENSION_OVERWORLD);
	g_assert_cmpint(craft_dimension_at(CRAFT_DEEP_ORIGIN_X, 0.0), ==, CRAFT_DIMENSION_DEEP);
	g_assert_cmpstr(craft_dimension_to_string(CRAFT_DIMENSION_DEEP), ==, "deep");
	g_assert_cmpfloat(craft_dimension_local_x(CRAFT_DEEP_ORIGIN_X + 5.0, 0.0), ==, 5.0);
	g_assert_cmpfloat(craft_dimension_local_x(7.0, 0.0), ==, 7.0);
	/* borders: the Deep's is an eighth, round its origin */
	g_assert_cmpint(craft_dimension_border(CRAFT_DIMENSION_DEEP, 1000000), ==, 125000);
	g_assert_true(craft_dimension_in_border(1000000, 999999.0, -999999.0));
	g_assert_false(craft_dimension_in_border(1000000, 1000001.0, 0.0));
	g_assert_true(craft_dimension_in_border(1000000, CRAFT_DEEP_ORIGIN_X + 124999.0, 124999.0));
	g_assert_false(craft_dimension_in_border(1000000, CRAFT_DEEP_ORIGIN_X - 125001.0, 0.0));
	g_assert_false(craft_dimension_in_border(1000000, NAN, 0.0));
	/* the gap between the worlds is outside both */
	g_assert_false(craft_dimension_in_border(1048576, 1400000.0, 0.0));
	/* portals: an eighth there, eight times back */
	craft_dimension_portal_target(800.0, -1600.0, &x, &z);
	g_assert_cmpfloat(x, ==, CRAFT_DEEP_ORIGIN_X + 100.0);
	g_assert_cmpfloat(z, ==, -200.0);
	craft_dimension_portal_target(x, z, &x, &z);
	g_assert_cmpfloat(x, ==, 800.0);
	g_assert_cmpfloat(z, ==, -1600.0);
	/* the far edge of the Deep stays inside a block key's 22 bits */
	g_assert_cmpint(CRAFT_DEEP_ORIGIN_X + craft_dimension_border(CRAFT_DIMENSION_DEEP, 1048576), <, 2097152);
	g_assert_cmpint(CRAFT_DEEP_START_X, >, 1048576);
}

/* test_terrain:
 * The shell, lava, caverns, columns, ores and vents. */
static void
test_terrain(
	void
){
	g_autoptr(LrgVoxelBlockRegistry) reg = blocks();
	g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "worldgen", "deep.yaml", NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftDeep) deep = craft_deep_new(reg, path, 1234, &error);
	guint16 bedrock = lrg_voxel_block_registry_lookup(reg, "bedrock");
	guint16 lava = lrg_voxel_block_registry_lookup(reg, "lava");
	guint16 rock = lrg_voxel_block_registry_lookup(reg, "deep_rock");
	guint16 basalt = lrg_voxel_block_registry_lookup(reg, "basalt");
	guint16 ember = lrg_voxel_block_registry_lookup(reg, "ember_ore");
	guint16 vent = lrg_voxel_block_registry_lookup(reg, "geothermal_vent");
	guint16 uranium = lrg_voxel_block_registry_lookup(reg, "uranium_ore");
	guint uranium_count = 0;
	guint counts[8] = { 0 };   /* air, rock, lava, bedrock, basalt, ember, vent, other */
	guint open_middle = 0;
	guint open_edges = 0;
	gint cx;
	gint cy;
	gint cz;

	g_assert_no_error(error);
	g_assert_nonnull(deep);
	g_assert_cmpint(craft_deep_lava_level(deep), ==, 24);
	for (cz = 0; cz < 4; cz++)
		for (cx = 0; cx < 4; cx++)
			for (cy = 0; cy < 4; cy++)
			{
				g_autoptr(LrgVoxelChunk) c = lrg_voxel_chunk_new();
				guint x;
				guint y;
				guint z;

				craft_deep_generate(deep, CRAFT_DEEP_ORIGIN_X / CRAFT_CHUNK_SIZE + cx, cy, cz, c);
				for (y = 0; y < CRAFT_CHUNK_SIZE; y++)
					for (z = 0; z < CRAFT_CHUNK_SIZE; z++)
						for (x = 0; x < CRAFT_CHUNK_SIZE; x++)
						{
							guint16 id = lrg_voxel_chunk_get(c, x, y, z);
							gint wy = cy * CRAFT_CHUNK_SIZE + (gint)y;

							counts[id == LRG_VOXEL_AIR ? 0 : id == rock ? 1 : id == lava ? 2 : id == bedrock ? 3 :
							       id == basalt ? 4 : id == ember ? 5 : id == vent ? 6 : 7]++;
							/* bedrock below and on top, nothing over the lid */
							if (wy < 3 || wy == 124 || wy == 125)
								g_assert_cmpuint(id, ==, bedrock);
							if (wy > 125)
								g_assert_cmpuint(id, ==, LRG_VOXEL_AIR);
							/* rock roof */
							if (wy >= 112 && wy < 124)
								g_assert_true(id == rock || id == ember || id == lrg_voxel_block_registry_lookup(reg, "sulfur_ore"));
							/* no air below the lava level: lava or solid */
							if (wy >= 3 && wy < 24)
								g_assert_cmpuint(id, !=, LRG_VOXEL_AIR);
							/* lava only below it */
							if (id == lava)
								g_assert_cmpint(wy, <, 24);
							/* pitchblende (0.49) only low down */
							if (id == uranium)
							{
								uranium_count++;
								g_assert_cmpint(wy, <, 64);
							}
							if (id == LRG_VOXEL_AIR && wy >= 50 && wy < 80)
								open_middle++;
							if (id == LRG_VOXEL_AIR && wy >= 100 && wy < 112)
								open_edges++;
						}
			}
	/* caverns: open in the middle, closing to the roof */
	g_assert_cmpuint(open_middle, >, 30000);
	g_assert_cmpuint(open_middle, >, open_edges * 3);
	g_assert_cmpuint(counts[2], >, 1000);   /* lava seas */
	g_assert_cmpuint(counts[4], >, 200);    /* columns */
	g_assert_cmpuint(counts[5], >, 20);     /* ember ore */
	g_assert_cmpuint(uranium_count, >, 5);  /* uranium ore (0.49) */
	g_test_message("open between y 50 and 80: %.1f %%", open_middle * 100.0 / (128.0 * 128.0 * 30.0));
	g_test_message("air %u rock %u lava %u bedrock %u basalt %u ember %u vent %u other %u", counts[0], counts[1],
	               counts[2], counts[3], counts[4], counts[5], counts[6], counts[7]);
}

/* test_vents_floors:
 * Vents sit on floors above the lava; floor heights are open above. */
static void
test_vents_floors(
	void
){
	g_autoptr(LrgVoxelBlockRegistry) reg = blocks();
	g_autoptr(CraftDeep) deep = craft_deep_new(reg, NULL, 99, NULL);
	guint vents = 0;
	guint floors = 0;
	gint x;
	gint z;

	for (z = -100; z < 100; z++)
		for (x = -100; x < 100; x++)
		{
			gint y;

			if (craft_deep_vent_at(deep, x, z, &y))
			{
				vents++;
				g_assert_cmpint(y, >, craft_deep_lava_level(deep));
				g_assert_cmpint(y, ==, craft_deep_floor_height(deep, x, z));
				if (vents == 1)
					g_test_message("a vent at deep %d %d %d (world x %d)", x, y, z, x + CRAFT_DEEP_ORIGIN_X);
			}
			if (x % 10 == 0 && z % 10 == 0 && craft_deep_floor_height(deep, x, z) > craft_deep_lava_level(deep))
				floors++;
		}
	g_assert_cmpuint(vents, >, 10);
	g_assert_cmpuint(floors, >, 50);
}

/* test_camps:
 * Trading camps (0.37): some in a few camp cells, each on a floor above
 * the lava, and the chunk at a camp holds its stall (a deep dealer's,
 * state low byte 2) on a basalt-brick pad. */
static void
test_camps(
	void
){
	g_autoptr(LrgVoxelBlockRegistry) reg = blocks();
	g_autoptr(CraftDeep) deep = craft_deep_new(reg, NULL, 99, NULL);
	guint16 stall = lrg_voxel_block_registry_lookup(reg, "trade_stall");
	guint16 bricks = lrg_voxel_block_registry_lookup(reg, "basalt_bricks");
	guint camps = 0;
	gboolean checked = FALSE;
	gint qx;
	gint qz;

	g_assert_cmpuint(stall, !=, LRG_VOXEL_AIR);
	for (qx = -6; qx < 6; qx++)
		for (qz = -6; qz < 6; qz++)
		{
			gint x;
			gint y;
			gint z;

			if (!craft_deep_camp_at(deep, qx, qz, &x, &y, &z))
				continue;
			camps++;
			g_assert_cmpint(y, >, craft_deep_lava_level(deep));
			if (!checked)
			{
				/* the chunk holding the stall: a stall and a pad under it */
				gint sx = x;
				gint sy = y + 1;
				gint sz = z - 1;
				gint cx = (sx + CRAFT_DEEP_ORIGIN_X) >> 5;
				gint cy = sy >> 5;
				gint cz = sz >> 5;
				g_autoptr(LrgVoxelChunk) c = lrg_voxel_chunk_new();
				guint lx = (guint)((sx + CRAFT_DEEP_ORIGIN_X) & 31);
				guint ly = (guint)(sy & 31);
				guint lz = (guint)(sz & 31);

				craft_deep_generate(deep, cx, cy, cz, c);
				g_test_message("a camp at deep %d %d %d", x, y, z);
				g_assert_cmpuint(lrg_voxel_chunk_get(c, lx, ly, lz), ==, stall);
				g_assert_cmpuint(lrg_voxel_chunk_get_state(c, lx, ly, lz) & 0xffu, ==, 2);
				if (ly > 0)
					g_assert_cmpuint(lrg_voxel_chunk_get(c, lx, ly - 1, lz), ==, bricks);
				checked = TRUE;
			}
		}
	g_test_message("%u camps in 144 cells", camps);
	g_assert_cmpuint(camps, >, 10);
	g_assert_true(checked);
}

/* test_same_seed:
 * The same seed gives the same chunk; another seed another. */
static void
test_same_seed(
	void
){
	g_autoptr(LrgVoxelBlockRegistry) reg = blocks();
	g_autoptr(CraftDeep) a = craft_deep_new(reg, NULL, 5, NULL);
	g_autoptr(CraftDeep) b = craft_deep_new(reg, NULL, 5, NULL);
	g_autoptr(LrgVoxelChunk) ca = lrg_voxel_chunk_new();
	g_autoptr(LrgVoxelChunk) cb = lrg_voxel_chunk_new();
	gint cx = CRAFT_DEEP_ORIGIN_X / CRAFT_CHUNK_SIZE + 3;
	guint diff = 0;
	guint i;

	craft_deep_generate(a, cx, 2, -1, ca);
	craft_deep_generate(b, cx, 2, -1, cb);
	for (i = 0; i < CRAFT_CHUNK_SIZE * CRAFT_CHUNK_SIZE * CRAFT_CHUNK_SIZE; i++)
		g_assert_cmpuint(lrg_voxel_chunk_get(ca, i % 32, (i / 32) % 32, i / 1024), ==,
		                 lrg_voxel_chunk_get(cb, i % 32, (i / 32) % 32, i / 1024));
	craft_deep_set_seed(b, 6);
	lrg_voxel_chunk_fill(cb, LRG_VOXEL_AIR);
	craft_deep_generate(b, cx, 2, -1, cb);
	for (i = 0; i < CRAFT_CHUNK_SIZE * CRAFT_CHUNK_SIZE * CRAFT_CHUNK_SIZE; i++)
		diff += lrg_voxel_chunk_get(ca, i % 32, (i / 32) % 32, i / 1024) != lrg_voxel_chunk_get(cb, i % 32, (i / 32) % 32, i / 1024);
	g_assert_cmpuint(diff, >, 1000);
}

/* test_generator_band:
 * The world generator sends the band to the Deep (every kind) and calls
 * it "deep"; the overworld side is untouched. */
static void
test_generator_band(
	void
){
	g_autoptr(LrgVoxelBlockRegistry) reg = blocks();
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftWorldGenerator) gen = craft_world_generator_new(reg, "flat", 1, -64, 255, &error);
	g_autoptr(LrgVoxelChunk) c = lrg_voxel_chunk_new();

	g_assert_no_error(error);
	g_assert_nonnull(craft_world_generator_get_deep(gen));
	g_assert_cmpstr(craft_world_generator_biome_at(gen, CRAFT_DEEP_ORIGIN_X + 10, 10), ==, "deep");
	g_assert_true(craft_world_generator_is_land(gen, CRAFT_DEEP_ORIGIN_X, 0));
	/* the bedrock floor of the Deep at y 0..2 */
	LRG_VOXEL_GENERATOR_GET_CLASS(gen)->generate_chunk(LRG_VOXEL_GENERATOR(gen), CRAFT_DEEP_ORIGIN_X / CRAFT_CHUNK_SIZE, 0, 0, c);
	g_assert_cmpuint(lrg_voxel_chunk_get(c, 5, 1, 5), ==, lrg_voxel_block_registry_lookup(reg, "bedrock"));
	g_assert_cmpint(craft_world_generator_surface_height(gen, CRAFT_DEEP_ORIGIN_X + 3, 3), >=, 24);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/deep/band", test_band);
	g_test_add_func("/deep/terrain", test_terrain);
	g_test_add_func("/deep/vents-floors", test_vents_floors);
	g_test_add_func("/deep/same-seed", test_same_seed);
	g_test_add_func("/deep/camps", test_camps);
	g_test_add_func("/deep/generator-band", test_generator_band);
	return g_test_run();
}
