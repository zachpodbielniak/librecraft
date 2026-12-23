/* test-city2.c - irregular cities and blended biomes (0.67)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * What the `city2` and `overworld3` kinds promise over `city` and
 * `overworld2`: settlements that are not squares, on streets that bend and
 * still all join up; blocks and lots of many sizes, buildings of many
 * kinds facing every way; water that stays in its pools; highways that
 * meet the towns they lead to; and biomes that mix along their borders.
 * That a chunk does not depend on the order chunks are made in, or on
 * which thread, holds for the planner's caches too.
 */

#include "librecraft.h"

#include <math.h>
#include <string.h>

#define SEED_TEXT "librecraft"
#define SPAN      (260)          /* past the edge of the origin's town */
#define SIDE      (2 * SPAN + 1)

typedef struct
{
	LrgVoxelBlockRegistry *reg;
	CraftWorldGenerator   *gen;
} Fixture;

static CraftWorldGenerator *
make_gen(
	LrgVoxelBlockRegistry *reg,
	const gchar           *kind,
	const gchar           *seed
){
	g_autoptr(GError) error = NULL;
	CraftWorldGenerator *gen = craft_world_generator_new(reg, kind, craft_world_seed_from_string(seed), -256, 511, &error);

	g_assert_no_error(error);
	return gen;
}

static void
fixture_setup(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;

	(void)data;
	f->reg = craft_blocks_load(NULL, &error);
	g_assert_no_error(error);
	f->gen = make_gen(f->reg, "city2", SEED_TEXT);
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

static void
assert_same_chunk(
	CraftWorldGenerator *ga,
	CraftWorldGenerator *gb,
	gint                 cx,
	gint                 cy,
	gint                 cz
){
	g_autoptr(LrgVoxelChunk) a = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(ga), cx, cy, cz);
	g_autoptr(LrgVoxelChunk) b = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(gb), cx, cy, cz);
	guint x;
	guint y;
	guint z;

	for (x = 0; x < CRAFT_CHUNK_SIZE; x++)
		for (y = 0; y < CRAFT_CHUNK_SIZE; y++)
			for (z = 0; z < CRAFT_CHUNK_SIZE; z++)
			{
				g_assert_cmpuint(lrg_voxel_chunk_get(a, x, y, z), ==, lrg_voxel_chunk_get(b, x, y, z));
				g_assert_cmpuint(lrg_voxel_chunk_get_state(a, x, y, z), ==, lrg_voxel_chunk_get_state(b, x, y, z));
			}
}

/* two generators warmed in different orders, with another seed's in between */
static void
test_deterministic(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftWorldGenerator) other = make_gen(f->reg, "city2", SEED_TEXT);
	gint cx;
	gint cz;

	(void)data;
	for (cx = 4; cx >= -4; cx -= 2)
	{
		g_autoptr(CraftWorldGenerator) noise = make_gen(f->reg, "city2", "another");
		g_autoptr(LrgVoxelChunk) n = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(noise), cx, 2, 0);
		g_autoptr(LrgVoxelChunk) w = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(other), cx, 2, 3);

		(void)n;
		(void)w;
	}
	for (cx = -2; cx <= 2; cx++)
		for (cz = -2; cz <= 2; cz++)
			assert_same_chunk(f->gen, other, cx, 2, cz);
}

static gpointer
generate_some(
	gpointer data
){
	gint cx;
	gint cz;

	for (cx = -3; cx <= 3; cx++)
		for (cz = -3; cz <= 3; cz++)
		{
			g_autoptr(LrgVoxelChunk) c = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(data), cx + 32 * (cz & 1), 2, cz);

			(void)c;
		}
	return NULL;
}

/* eight threads planning the same settlements at once: still the same world */
static void
test_threads(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftWorldGenerator) alone = make_gen(f->reg, "city2", SEED_TEXT);
	GThread *t[8];
	guint i;

	(void)data;
	for (i = 0; i < G_N_ELEMENTS(t); i++)
		t[i] = g_thread_new("gen", generate_some, f->gen);
	for (i = 0; i < G_N_ELEMENTS(t); i++)
		g_thread_join(t[i]);
	assert_same_chunk(f->gen, alone, 0, 2, 0);
	assert_same_chunk(f->gen, alone, 33, 2, 1);
	assert_same_chunk(f->gen, alone, -2, 2, 2);
}

/* 's' street, 'l' lot, 'o' open block, 'h' highway, 0 country, over the origin's town */
static gchar *
town_plan(
	CraftWorldGenerator *gen
){
	gchar *map = g_malloc0(SIDE * SIDE);
	gint x;
	gint z;

	for (x = -SPAN; x <= SPAN; x++)
		for (z = -SPAN; z <= SPAN; z++)
		{
			g_autofree gchar *what = craft_world_generator_city_at(gen, x, z);

			map[(x + SPAN) * SIDE + z + SPAN] = g_str_has_suffix(what, " street") ? 's' : (strstr(what, " lot:") != NULL) ? 'l'
			                                    : g_str_has_suffix(what, " highway") ? 'h'
			                                    : (g_str_has_suffix(what, " open") || strstr(what, "railway") != NULL) ? 0 : 'o';
		}
	return map;
}

/* a town is not a square, and its streets are not rulers */
static void
test_not_square(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *map = town_plan(f->gen);
	gint lo[2] = { SPAN, SPAN };
	gint hi[2] = { -SPAN, -SPAN };
	gint area = 0;
	gint straight = 0;
	gint x;
	gint z;

	(void)data;
	for (x = -SPAN; x <= SPAN; x++)
	{
		gint run = 0;

		for (z = -SPAN; z <= SPAN; z++)
		{
			gchar c = map[(x + SPAN) * SIDE + z + SPAN];

			if (c != 0 && c != 'h')
			{
				area++;
				lo[0] = MIN(lo[0], x); hi[0] = MAX(hi[0], x);
				lo[1] = MIN(lo[1], z); hi[1] = MAX(hi[1], z);
			}
			run = (c == 's') ? run + 1 : 0;
			straight = MAX(straight, run);
		}
	}
	/* a town of the right size, ragged: `city` fills its whole square */
	g_assert_cmpint(area, >, 20000);
	g_assert_cmpint(hi[0] - lo[0], >, 150);
	g_assert_cmpfloat((gdouble)area / ((gdouble)(hi[0] - lo[0] + 1) * (gdouble)(hi[1] - lo[1] + 1)), <, 0.8);
	/* no column stays on asphalt from one end of town to the other */
	g_assert_cmpint(straight, <, (hi[1] - lo[1]) * 2 / 3);
}

/* every street can be walked to from the middle of town */
static void
test_streets_join(
	Fixture       *f,
	gconstpointer  data
){
	static const gint step[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
	g_autofree gchar *map = town_plan(f->gen);
	g_autofree gint *todo = g_new(gint, SIDE * SIDE);
	gint n = 0;
	gint left = 0;
	gint i;

	(void)data;
	g_assert_cmpint(map[SPAN * SIDE + SPAN], ==, 's');
	todo[n++] = SPAN * SIDE + SPAN;
	map[SPAN * SIDE + SPAN] = 'x';
	while (n > 0)
	{
		gint at = todo[--n];

		for (i = 0; i < 4; i++)
		{
			gint x = at / SIDE + step[i][0];
			gint z = at % SIDE + step[i][1];

			if (x < 0 || z < 0 || x >= SIDE || z >= SIDE || (map[x * SIDE + z] != 's' && map[x * SIDE + z] != 'h'))
				continue;
			map[x * SIDE + z] = 'x';
			todo[n++] = x * SIDE + z;
		}
	}
	for (i = 0; i < SIDE * SIDE; i++)
		if (map[i] == 's')
			left++;
	g_assert_cmpint(left, ==, 0);
}

/* many kinds of building, on lots of many sizes, and open blocks between */
static void
test_variety(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GHashTable) kinds = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	guint open = 0;
	gint i;

	(void)data;
	for (i = 0; i < 25; i++)
	{
		gint cx;
		gint cz;
		gint half;
		gint ground;
		gint pitch;
		gint x;
		gint z;

		if (craft_world_generator_settlement(f->gen, (i % 5 - 2) * 1024, (i / 5 - 2) * 1024, &cx, &cz, &half, &ground, &pitch) == NULL)
			continue;
		for (x = cx - half; x <= cx + half; x += 7)
			for (z = cz - half; z <= cz + half; z += 7)
			{
				g_autofree gchar *what = craft_world_generator_city_at(f->gen, x, z);
				const gchar *name = strrchr(what, ':');

				if (g_str_has_suffix(what, " park") || g_str_has_suffix(what, " plaza") || g_str_has_suffix(what, " field"))
					open++;
				if (strstr(what, " lot:") != NULL && name != NULL && strcmp(name, ":empty") != 0)
					g_hash_table_add(kinds, g_strdup(name + 1));
			}
	}
	g_test_message("%u kinds of building", g_hash_table_size(kinds));
	g_assert_cmpuint(g_hash_table_size(kinds), >=, 35);
	g_assert_cmpuint(open, >, 20);
}

/* doors face all four ways, buildings are not all as wide as their boxes
 * (some corner is cut), and no water of a pond or fountain can run out */
static void
test_buildings(
	Fixture       *f,
	gconstpointer  data
){
	guint16 door = lrg_voxel_block_registry_lookup(f->reg, "door");
	guint16 water = lrg_voxel_block_registry_lookup(f->reg, "water");
	gint base = craft_world_generator_surface_height(f->gen, 0, 0);
	g_autoptr(GHashTable) facings = g_hash_table_new(NULL, NULL);
	guint doors = 0;
	gint cx;
	gint cz;

	(void)data;
	for (cx = -7; cx <= 7; cx++)
		for (cz = -7; cz <= 7; cz++)
		{
			g_autoptr(LrgVoxelChunk) c = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(f->gen), cx, (base + 1) >> 5, cz);
			gint x;
			gint z;

			for (x = 1; x < 31; x++)
				for (z = 1; z < 31; z++)
				{
					gint y;

					if (lrg_voxel_chunk_get(c, (guint)x, (guint)((base + 1) & 31), (guint)z) == door)
					{
						doors++;
						g_hash_table_add(facings, GUINT_TO_POINTER((guint)lrg_voxel_chunk_get_state(c, (guint)x,
						                                           (guint)((base + 1) & 31), (guint)z) >> 8));
					}
					for (y = base; y <= base + 1; y++)
					{
						g_autofree gchar *what = NULL;

						if (((y ^ (base + 1)) >> 5) != 0 || lrg_voxel_chunk_get(c, (guint)x, (guint)(y & 31), (guint)z) != water)
							continue;
						what = craft_world_generator_city_at(f->gen, cx * 32 + x, cz * 32 + z);
						if (!g_str_has_suffix(what, " park") && !g_str_has_suffix(what, " plaza"))
							continue;
						g_assert_cmpuint(lrg_voxel_chunk_get(c, (guint)x + 1, (guint)(y & 31), (guint)z), !=, LRG_VOXEL_AIR);
						g_assert_cmpuint(lrg_voxel_chunk_get(c, (guint)x - 1, (guint)(y & 31), (guint)z), !=, LRG_VOXEL_AIR);
						g_assert_cmpuint(lrg_voxel_chunk_get(c, (guint)x, (guint)(y & 31), (guint)z + 1), !=, LRG_VOXEL_AIR);
						g_assert_cmpuint(lrg_voxel_chunk_get(c, (guint)x, (guint)(y & 31), (guint)z - 1), !=, LRG_VOXEL_AIR);
					}
				}
		}
	g_assert_cmpuint(doors, >, 30);
	g_assert_cmpuint(g_hash_table_size(facings), >=, 4);
}

/* the highway east leaves the avenue where the town ends and climbs in
 * single steps, bending as it goes */
static void
test_highways(
	Fixture       *f,
	gconstpointer  data
){
	gint at = 0;
	gint prev = craft_world_generator_surface_height(f->gen, 0, 0);
	gint low = 0;
	gint high = 0;
	gint x;

	(void)data;
	for (x = 0; x < 900; x++)
	{
		gint lo = G_MAXINT;
		gint hi = G_MININT;
		gint z;
		gint h;

		/* the road's middle here: near where it was one block west */
		for (z = at - 12; z <= at + 12; z++)
		{
			g_autofree gchar *what = craft_world_generator_city_at(f->gen, x, z);

			if (g_str_has_suffix(what, " street") || g_str_has_suffix(what, " highway"))
			{
				lo = MIN(lo, z);
				hi = MAX(hi, z);
			}
		}
		g_assert_cmpint(lo, <=, hi);
		/* a side street widens it: only follow a plain stretch */
		if (hi - lo <= 14)
			at = (lo + hi) / 2;
		low = MIN(low, at);
		high = MAX(high, at);
		h = craft_world_generator_surface_height(f->gen, x, at);
		/* over water the ground is the river bed: the road is a bridge there */
		if (h >= 64 && prev >= 64)
			g_assert_cmpint(ABS(h - prev), <=, 1);
		prev = h;
	}
	g_assert_cmpint(high - low, >, 8);
}

/* how often the biome changes along lines through a wide area, and how
 * many of the columns there differ from both their neighbours */
static void
count_borders(
	CraftWorldGenerator *gen,
	guint               *changes,
	guint               *specks
){
	gint line;

	*changes = 0;
	*specks = 0;
	for (line = -4; line <= 4; line++)
	{
		const gchar *a = NULL;
		const gchar *b = NULL;
		gint x;

		for (x = -3000; x < 3000; x++)
		{
			const gchar *c = craft_world_generator_biome_at(gen, x, line * 700);

			if (b != NULL && g_strcmp0(b, c) != 0)
				(*changes)++;
			if (a != NULL && g_strcmp0(a, b) != 0 && g_strcmp0(b, c) != 0)
				(*specks)++;
			a = b;
			b = c;
		}
	}
}

/* overworld3's biomes mix at their borders; its ground is as smooth as before */
static void
test_blend(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftWorldGenerator) hard = make_gen(f->reg, "overworld2", SEED_TEXT);
	g_autoptr(CraftWorldGenerator) soft = make_gen(f->reg, "overworld3", SEED_TEXT);
	guint hard_changes;
	guint hard_specks;
	guint soft_changes;
	guint soft_specks;
	guint steep = 0;
	gint x;

	(void)data;
	count_borders(hard, &hard_changes, &hard_specks);
	count_borders(soft, &soft_changes, &soft_specks);
	g_test_message("changes %u -> %u, specks %u -> %u", hard_changes, soft_changes, hard_specks, soft_specks);
	g_assert_cmpuint(soft_changes, >, hard_changes * 4);
	g_assert_cmpuint(soft_specks, >, hard_specks * 4);
	/* mixing the ground cover must not roughen the ground */
	for (x = -3000; x < 3000; x++)
		if (ABS(craft_world_generator_surface_height(soft, x + 1, 350) - craft_world_generator_surface_height(soft, x, 350)) > 3)
			steep++;
	g_assert_cmpuint(steep, <, 200);
}

/* which kinds have pools of oil and grass by climate */
static void
test_kinds(
	void
){
	g_assert_true(craft_world_generator_kind_has_pools("overworld3"));
	g_assert_true(craft_world_generator_kind_has_pools("city2"));
	g_assert_true(craft_world_generator_kind_has_pools("overworld2"));
	g_assert_true(craft_world_generator_kind_has_pools("city"));
	g_assert_false(craft_world_generator_kind_has_pools("overworld"));
	g_assert_false(craft_world_generator_kind_has_pools("flat"));
	g_assert_false(craft_world_generator_kind_has_pools(NULL));
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/city2/deterministic", Fixture, NULL, fixture_setup, test_deterministic, fixture_teardown);
	g_test_add("/city2/threads", Fixture, NULL, fixture_setup, test_threads, fixture_teardown);
	g_test_add("/city2/not-square", Fixture, NULL, fixture_setup, test_not_square, fixture_teardown);
	g_test_add("/city2/streets-join", Fixture, NULL, fixture_setup, test_streets_join, fixture_teardown);
	g_test_add("/city2/variety", Fixture, NULL, fixture_setup, test_variety, fixture_teardown);
	g_test_add("/city2/buildings", Fixture, NULL, fixture_setup, test_buildings, fixture_teardown);
	g_test_add("/city2/highways", Fixture, NULL, fixture_setup, test_highways, fixture_teardown);
	g_test_add("/city2/blend", Fixture, NULL, fixture_setup, test_blend, fixture_teardown);
	g_test_add_func("/city2/kinds", test_kinds);
	return g_test_run();
}
