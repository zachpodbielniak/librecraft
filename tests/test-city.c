/* test-city.c - the city world generator (0.56)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Generates real chunks with the shipped recipe (data/worldgen/city.yaml)
 * and checks what a city world must have: the same chunks whatever order
 * they are made in; a town at the origin on level ground, with streets,
 * zones and lots; highways graded smoothly between settlements; railways
 * on a level bed; buildings drawn whole with their fixtures, the ones that
 * hold things carrying a loot table that data/loot.yaml has; and, on a
 * real server, a shelf filled from its table the first time it is opened
 * and a door that opens and shuts.
 */

#include "librecraft.h"
#include "craft-test-bot.h"

#include <string.h>

/* the seed whose maps docs/world/city.org shows: a town at the origin
 * with a highway east and south, a railway row at z = 512 */
#define SEED_TEXT "librecraft"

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
	f->gen = craft_world_generator_new(f->reg, "city", craft_world_seed_from_string(SEED_TEXT), -256, 511, &error);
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

static guint16
id_of(
	Fixture     *f,
	const gchar *name
){
	guint16 id = lrg_voxel_block_registry_lookup(f->reg, name);

	g_assert_cmpuint(id, !=, LRG_VOXEL_AIR);
	return id;
}

/* the first point of a scan around the origin whose description has @needle */
static gboolean
find_place(
	Fixture     *f,
	const gchar *needle,
	gint         reach,
	gint        *out_x,
	gint        *out_z
){
	gint r;

	/* rings outward so the nearest is found first */
	for (r = 0; r <= reach; r += 2)
	{
		gint x;
		gint z;

		for (x = -r; x <= r; x += 2)
			for (z = -r; z <= r; z += 2)
			{
				g_autofree gchar *what = NULL;

				if (MAX(ABS(x), ABS(z)) != r)
					continue;
				what = craft_world_generator_city_at(f->gen, x, z);
				if (what != NULL && strstr(what, needle) != NULL)
				{
					*out_x = x;
					*out_z = z;
					return TRUE;
				}
			}
	}
	return FALSE;
}

/* the same chunks from two generators warmed in different orders: identical */
static void
test_deterministic(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftWorldGenerator) other = craft_world_generator_new(f->reg, "city", craft_world_seed_from_string(SEED_TEXT),
	                                                                 -256, 511, &error);
	gint cx;
	gint cz;

	(void)data;
	g_assert_no_error(error);
	/* warm the other generator elsewhere first */
	for (cx = 3; cx >= 0; cx--)
	{
		g_autoptr(LrgVoxelChunk) w = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(other), cx, 2, 1);

		(void)w;
	}
	for (cx = -1; cx <= 1; cx++)
		for (cz = -2; cz <= 0; cz++)
		{
			g_autoptr(LrgVoxelChunk) a = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(f->gen), cx, 2, cz);
			g_autoptr(LrgVoxelChunk) b = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(other), cx, 2, cz);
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
}

/* the origin is a town: streets in a grid on level ground, zones in rings */
static void
test_origin_town(
	Fixture       *f,
	gconstpointer  data
){
	g_autofree gchar *centre = craft_world_generator_city_at(f->gen, 0, 0);
	g_autofree gchar *downtown = craft_world_generator_city_at(f->gen, 20, 20);
	gint base = craft_world_generator_surface_height(f->gen, 0, 0);
	gint x;
	gint z;
	gint x0;
	gint z0;

	(void)data;
	g_assert_cmpint(craft_world_generator_city_cell(f->gen), ==, 1024);
	/* the crossing of the two avenues */
	g_assert_cmpstr(centre, ==, "town street");
	g_assert_nonnull(strstr(downtown, "town lot:downtown:"));
	/* the whole town is level */
	for (x = -130; x <= 130; x += 13)
		for (z = -130; z <= 130; z += 13)
			g_assert_cmpint(craft_world_generator_surface_height(f->gen, x, z), ==, base);
	/* streets every 44 blocks both ways */
	for (x = -132; x <= 132; x += 44)
	{
		g_autofree gchar *a = craft_world_generator_city_at(f->gen, x, 20);
		g_autofree gchar *b = craft_world_generator_city_at(f->gen, 20, x);

		g_assert_cmpstr(a, ==, "town street");
		g_assert_cmpstr(b, ==, "town street");
	}
	/* rings of zones: shops round the middle, homes outside */
	g_assert_true(find_place(f, "lot:commercial:", 100, &x0, &z0));
	g_assert_cmpint(MAX(ABS(x0), ABS(z0)), >, 40);
	g_assert_true(find_place(f, "lot:suburb:", 140, &x0, &z0));
	g_assert_cmpint(MAX(ABS(x0), ABS(z0)), >, 80);
	/* outside the town, a cell's wilderness or highways */
	{
		g_autofree gchar *out = craft_world_generator_city_at(f->gen, 300, 300);

		g_assert_null(strstr(out, "lot:"));
	}
}

/* a highway leaves the town and is graded: no step of more than one block */
static void
test_highways(
	Fixture       *f,
	gconstpointer  data
){
	gint run = 0;
	gint prev = G_MININT;
	gint x;

	(void)data;
	/* east along the avenue, out of the town and across the open land */
	for (x = 140; x < 900; x++)
	{
		g_autofree gchar *what = craft_world_generator_city_at(f->gen, x, 0);
		gint h;

		if (strstr(what, "highway") == NULL && strstr(what, "street") == NULL)
			continue;
		h = craft_world_generator_surface_height(f->gen, x, 0);
		if (prev != G_MININT)
			g_assert_cmpint(ABS(h - prev), <=, 1);
		prev = h;
		run++;
	}
	g_assert_cmpint(run, >, 700);
	/* the highway's surface: asphalt with a yellow middle line */
	{
		gint h = craft_world_generator_surface_height(f->gen, 500, 0);
		g_autoptr(LrgVoxelChunk) c = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(f->gen), 500 >> 5, h >> 5, 0);

		g_assert_cmpuint(lrg_voxel_chunk_get(c, 500 & 31, (guint)(h & 31), 0), ==, id_of(f, "road_line_yellow"));
		g_assert_cmpuint(lrg_voxel_chunk_get(c, 500 & 31, (guint)(h & 31), 2), ==, id_of(f, "road"));
	}
}

/* railways: some rows have one, on a level ballast bed */
static void
test_railways(
	Fixture       *f,
	gconstpointer  data
){
	gint line = 0;
	gint bed = 0;
	gint found = 0;
	gint z;

	(void)data;
	for (z = -4096; z <= 4096; z += 1024)
		if (craft_world_generator_rail_row(f->gen, z + 512, &line, &bed))
		{
			gint x;

			found++;
			g_assert_cmpint(line % 1024, ==, (line >= 0) ? 512 : -512);
			/* the bed is level along the row, and ballast */
			for (x = -64; x <= 64; x += 32)
			{
				g_autoptr(LrgVoxelChunk) c = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(f->gen), x >> 5, bed >> 5, line >> 5);
				gint lz = 0;
				gint by = 0;

				g_assert_true(craft_world_generator_rail_row(f->gen, line, &lz, &by));
				g_assert_cmpint(by, ==, bed);
				g_assert_cmpuint(lrg_voxel_chunk_get(c, (guint)(x & 31), (guint)(bed & 31), (guint)(line & 31)), ==,
				                 id_of(f, "ballast"));
				/* the way is clear over it */
				if (((bed + 3) >> 5) == (bed >> 5))
					g_assert_cmpuint(lrg_voxel_chunk_get(c, (guint)(x & 31), (guint)((bed + 3) & 31), (guint)(line & 31)), ==,
					                 LRG_VOXEL_AIR);
			}
		}
	g_assert_cmpint(found, >, 0);
}

/* counts blocks named @name in the box, and how many carry a loot table */
static guint
count_in(
	Fixture     *f,
	gint         x0,
	gint         x1,
	gint         y0,
	gint         y1,
	gint         z0,
	gint         z1,
	const gchar *name,
	guint       *with_loot
){
	guint16 id = id_of(f, name);
	guint n = 0;
	gint cx;
	gint cy;
	gint cz;

	if (with_loot != NULL)
		*with_loot = 0;
	for (cx = x0 >> 5; cx <= x1 >> 5; cx++)
		for (cy = y0 >> 5; cy <= y1 >> 5; cy++)
			for (cz = z0 >> 5; cz <= z1 >> 5; cz++)
			{
				g_autoptr(LrgVoxelChunk) c = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(f->gen), cx, cy, cz);
				gint x;
				gint y;
				gint z;

				for (x = MAX(x0, cx * 32); x <= MIN(x1, cx * 32 + 31); x++)
					for (y = MAX(y0, cy * 32); y <= MIN(y1, cy * 32 + 31); y++)
						for (z = MAX(z0, cz * 32); z <= MIN(z1, cz * 32 + 31); z++)
							if (lrg_voxel_chunk_get(c, (guint)(x & 31), (guint)(y & 31), (guint)(z & 31)) == id)
							{
								n++;
								if (with_loot != NULL && (lrg_voxel_chunk_get_state(c, (guint)(x & 31), (guint)(y & 31),
								                                                    (guint)(z & 31)) & 0xffu) != 0)
									(*with_loot)++;
							}
			}
	return n;
}

/* a lot's box around a point of it: as far as the description holds */
static void
lot_box(
	Fixture *f,
	gint     x,
	gint     z,
	gint    *x0,
	gint    *x1,
	gint    *z0,
	gint    *z1
){
	g_autofree gchar *what = craft_world_generator_city_at(f->gen, x, z);

	*x0 = x; *x1 = x; *z0 = z; *z1 = z;
	for (;;)
	{
		g_autofree gchar *w = craft_world_generator_city_at(f->gen, *x0 - 1, z);

		if (g_strcmp0(w, what) != 0)
			break;
		(*x0)--;
	}
	for (;;)
	{
		g_autofree gchar *w = craft_world_generator_city_at(f->gen, *x1 + 1, z);

		if (g_strcmp0(w, what) != 0)
			break;
		(*x1)++;
	}
	for (;;)
	{
		g_autofree gchar *w = craft_world_generator_city_at(f->gen, x, *z0 - 1);

		if (g_strcmp0(w, what) != 0)
			break;
		(*z0)--;
	}
	for (;;)
	{
		g_autofree gchar *w = craft_world_generator_city_at(f->gen, x, *z1 + 1);

		if (g_strcmp0(w, what) != 0)
			break;
		(*z1)++;
	}
}

/* buildings are drawn whole, across chunk borders, with their fixtures and loot */
static void
test_buildings(
	Fixture       *f,
	gconstpointer  data
){
	static const struct
	{
		const gchar *building;
		const gchar *fixture;
		guint        at_least;
	} kinds[] = {
		{ ":grocery", "food_shelf", 4 },
		{ ":gun_shop", "gun_rack", 4 },
		{ ":pharmacy", "fridge", 3 },
		{ ":office_tower", "office_desk", 8 },
		{ ":house_small", "kitchen_cabinet", 2 },
		{ ":apartments", "kitchen_cabinet", 4 },
	};
	gint base = craft_world_generator_surface_height(f->gen, 0, 0);
	guint i;

	(void)data;
	for (i = 0; i < G_N_ELEMENTS(kinds); i++)
	{
		gint x;
		gint z;
		gint x0;
		gint x1;
		gint z0;
		gint z1;
		guint loot = 0;
		guint n;

		g_test_message("%s", kinds[i].building);
		g_assert_true(find_place(f, kinds[i].building, 140, &x, &z));
		lot_box(f, x, z, &x0, &x1, &z0, &z1);
		/* lots are 11 to 33 across: the box is the lot */
		g_assert_cmpint(x1 - x0, >=, 9);
		g_assert_cmpint(z1 - z0, >=, 9);
		n = count_in(f, x0, x1, base, base + 64, z0, z1, kinds[i].fixture, &loot);
		g_assert_cmpuint(n, >=, kinds[i].at_least);
		g_assert_cmpuint(loot, >, 0);
		/* a door on the ground floor, both halves */
		g_assert_cmpuint(count_in(f, x0, x1, base + 1, base + 2, z0, z1, "door", NULL), >=, 2);
	}
}

/* the block at a place, from chunks made once */
static guint16
made_at(
	CraftWorldGenerator *gen,
	GHashTable          *chunks,
	gint                 x,
	gint                 y,
	gint                 z
){
	g_autofree gchar *key = g_strdup_printf("%d %d %d", x >> 5, y >> 5, z >> 5);
	LrgVoxelChunk *c = g_hash_table_lookup(chunks, key);

	if (c == NULL)
	{
		c = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(gen), x >> 5, y >> 5, z >> 5);
		g_hash_table_insert(chunks, g_steal_pointer(&key), c);
	}
	return lrg_voxel_chunk_get(c, (guint)(x & 31), (guint)(y & 31), (guint)(z & 31));
}

/*
 * every door of a city leads somewhere (0.97): a body gets up to it, through
 * it and on from it.  A cabinet stood right behind a hospital's, and one
 * does not jump under a lintel.
 */
static void
test_ways_in(
	Fixture       *f,
	gconstpointer  data
){
	static const gint along[2][2] = { { 1, 0 }, { 0, 1 } };
	g_autoptr(GError) error = NULL;
	g_autoptr(GHashTable) chunks = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	g_auto(GStrv) which = g_strsplit(data, " ", 2);
	g_autoptr(CraftWorldGenerator) gen = craft_world_generator_new(f->reg, which[0], craft_world_seed_from_string(which[1]), -256, 511, &error);
	guint16 door = id_of(f, "door");
	guint doors = 0;
	guint shut = 0;
	gint base;
	gint x;
	gint y;
	gint z;

	g_assert_no_error(error);
	base = craft_world_generator_surface_height(gen, 0, 0);
	for (x = -256; x < 256; x++)
		for (z = -256; z < 256; z++)
			for (y = base - 2; y <= base + 8; y++)
			{
				gboolean open = FALSE;
				guint a;

				if (made_at(gen, chunks, x, y, z) != door || made_at(gen, chunks, x, y + 1, z) != door || made_at(gen, chunks, x, y - 1, z) == door)
					continue;
				doors++;
				for (a = 0; a < 2 && !open; a++)
				{
					gint k;

					open = TRUE;
					for (k = -1; k <= 1 && open; k += 2)
					{
						gint h;

						for (h = 0; h < 2 && open; h++)
						{
							guint16 id = made_at(gen, chunks, x + along[a][0] * k, y + h, z + along[a][1] * k);

							open = id == LRG_VOXEL_AIR || id == door || !lrg_voxel_block_registry_is_collidable(f->reg, id);
						}
					}
				}
				if (!open)
				{
					g_autofree gchar *what = craft_world_generator_city_at(gen, x, z);

					shut++;
					g_test_message("door at %d %d %d leads nowhere: %s (%s %s | %s %s)", x, y, z, what,
					               lrg_voxel_block_registry_get_name(f->reg, made_at(gen, chunks, x + 1, y, z)),
					               lrg_voxel_block_registry_get_name(f->reg, made_at(gen, chunks, x - 1, y, z)),
					               lrg_voxel_block_registry_get_name(f->reg, made_at(gen, chunks, x, y, z + 1)),
					               lrg_voxel_block_registry_get_name(f->reg, made_at(gen, chunks, x, y, z - 1)));
				}
			}
	g_test_message("%u doors, %u lead nowhere", doors, shut);
	g_assert_cmpuint(doors, >, 60);
	g_assert_cmpuint(shut, ==, 0);
}

#define REACH_W (288)
#define REACH_H (40)
#define REACH(X, Y, Z) (((gsize)(Y) * REACH_W + (gsize)(Z)) * REACH_W + (gsize)(X))

/*
 * on foot from the street one gets to whatever a city has to find (0.97):
 * steps of one block up, falls of three, two blocks of headroom, doors.
 * Kitchens lay behind walls without a way through, and storeys without one
 * up.
 */
static void
test_reach(
	Fixture       *f,
	gconstpointer  data
){
	static const gint side[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) which = g_strsplit(data, " ", 2);
	g_autoptr(CraftWorldGenerator) gen = craft_world_generator_new(f->reg, which[0], craft_world_seed_from_string(which[1]), -256, 511, &error);
	g_autofree guint8 *solid = g_new0(guint8, REACH_W * REACH_W * REACH_H);
	g_autofree guint8 *been = g_new0(guint8, REACH_W * REACH_W * REACH_H);
	g_autofree guint8 *stock = g_new0(guint8, REACH_W * REACH_W * REACH_H);
	g_autoptr(GArray) todo = g_array_new(FALSE, FALSE, sizeof(guint32));
	g_autoptr(GHashTable) missed = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	guint shelves = 0;
	guint lost = 0;
	guint i;
	gint base;
	gint x0 = -REACH_W / 2;
	gint y0;
	gint cx;
	gint cy;
	gint cz;
	gint x;
	gint y;
	gint z;

	g_assert_no_error(error);
	base = craft_world_generator_surface_height(gen, 0, 0);
	y0 = base - 3;
	for (cx = x0 >> 5; cx <= (x0 + REACH_W - 1) >> 5; cx++)
		for (cz = x0 >> 5; cz <= (x0 + REACH_W - 1) >> 5; cz++)
			for (cy = y0 >> 5; cy <= (y0 + REACH_H - 1) >> 5; cy++)
			{
				g_autoptr(LrgVoxelChunk) c = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(gen), cx, cy, cz);

				for (x = MAX(cx * 32, x0); x < MIN(cx * 32 + 32, x0 + REACH_W); x++)
					for (z = MAX(cz * 32, x0); z < MIN(cz * 32 + 32, x0 + REACH_W); z++)
						for (y = MAX(cy * 32, y0); y < MIN(cy * 32 + 32, y0 + REACH_H); y++)
						{
							guint16 id = lrg_voxel_chunk_get(c, (guint)(x & 31), (guint)(y & 31), (guint)(z & 31));
							const gchar *name = (id != LRG_VOXEL_AIR) ? lrg_voxel_block_registry_get_name(f->reg, id) : NULL;
							gsize at = REACH(x - x0, y - y0, z - x0);

							if (id == LRG_VOXEL_AIR)
								continue;
							solid[at] = lrg_voxel_block_registry_is_collidable(f->reg, id) && strstr(name, "door") == NULL;
							stock[at] = craft_block_entity_is_storage(name) &&
							            (lrg_voxel_chunk_get_state(c, (guint)(x & 31), (guint)(y & 31), (guint)(z & 31)) & 0xffu) != 0;
						}
			}
	/* 1. from every place under the open sky at the edge of a road: the ground */
	for (x = 1; x < REACH_W - 1; x++)
		for (z = 1; z < REACH_W - 1; z++)
			for (y = REACH_H - 3; y > 0; y--)
				if (solid[REACH(x, y, z)])
				{
					if (ABS(y - 3) <= 1)
					{
						guint32 at = (guint32)REACH(x, y + 1, z);

						been[at] = 1;
						g_array_append_val(todo, at);
					}
					break;
				}
	/* 2. and on from there */
	for (i = 0; i < todo->len; i++)
	{
		guint32 at = g_array_index(todo, guint32, i);
		gint px = (gint)(at % REACH_W);
		gint pz = (gint)(at / REACH_W % REACH_W);
		gint py = (gint)(at / REACH_W / REACH_W);
		guint d;

		for (d = 0; d < 4; d++)
		{
			gint nx = px + side[d][0];
			gint nz = pz + side[d][1];
			gint up;

			if (nx < 1 || nz < 1 || nx >= REACH_W - 1 || nz >= REACH_W - 1)
				continue;
			for (up = 1; up >= -3; up--)
			{
				gint ny = py + up;
				guint32 to;

				if (ny < 1 || ny + 2 >= REACH_H)
					continue;
				if (solid[REACH(nx, ny, nz)] || solid[REACH(nx, ny + 1, nz)] || !solid[REACH(nx, ny - 1, nz)] ||
				    (up > 0 && solid[REACH(px, py + 2, pz)]) || (up < 0 && solid[REACH(nx, py + 1, nz)]))
					continue;
				to = (guint32)REACH(nx, ny, nz);
				if (!been[to])
				{
					been[to] = 1;
					g_array_append_val(todo, to);
				}
				break;
			}
		}
	}
	/* 3. what is nowhere near any of it */
	for (y = 1; y < REACH_H - 3; y++)
		/* (what stands at the edge may have its door beyond it) */
		for (z = 36; z < REACH_W - 36; z++)
			for (x = 36; x < REACH_W - 36; x++)
			{
				gboolean near = FALSE;
				gint dx;
				gint dy;
				gint dz;

				if (!stock[REACH(x, y, z)])
					continue;
				shelves++;
				/* one stands before it, or a step off with nothing between */
				for (dy = -1; dy <= 1 && !near; dy++)
					for (i = 0; i < 4 && !near; i++)
					{
						dx = side[i][0];
						dz = side[i][1];
						near = been[REACH(x + dx, y + dy, z + dz)] ||
						       (!solid[REACH(x + dx, y, z + dz)] && been[REACH(x + 2 * dx, y + dy, z + 2 * dz)]);
					}
				if (!near)
				{
					g_autofree gchar *what = craft_world_generator_city_at(gen, x + x0, z + x0);
					gchar *key = g_strdup_printf("%s, storey %d", what, (y - 4) / 4);

					lost++;
					g_hash_table_insert(missed, key, GUINT_TO_POINTER(GPOINTER_TO_UINT(g_hash_table_lookup(missed, key)) + 1));
					if (lost <= 12)
						g_test_message("out of reach at %d %d %d: %s", x + x0, y + y0, z + x0, what);
				}
			}
	g_hash_table_iter_init(&iter, missed);
	while (g_hash_table_iter_next(&iter, &k, &v))
		g_test_message("  %u in %s", GPOINTER_TO_UINT(v), (const gchar *)k);
	g_test_message("%u stocked, %u out of reach", shelves, lost);
	g_assert_cmpuint(shelves, >, 60);
	g_assert_cmpuint(lost, ==, 0);
}

/* every loot table a city names is in data/loot.yaml */
static void
test_loot_tables(
	void
){
	static const gchar *const city_tables[] = {
		"house", "kitchen", "bedroom", "grocery", "convenience", "pharmacy", "gun_shop", "hardware",
		"police", "hospital", "office", "warehouse", "gas_station", "garage", "wreck", "dumpster",
		"military", "restaurant", "farm", "rail_parts", "car_repair"
	};
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "loot.yaml", NULL);
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftItemRegistry) items = craft_item_registry_load(reg, NULL, NULL);
	YamlMapping *tables;
	guint i;

	g_assert_true(yaml_parser_load_from_file(parser, path, &error));
	g_assert_no_error(error);
	tables = yaml_mapping_get_mapping_member(yaml_node_get_mapping(yaml_parser_get_root(parser)), "tables");
	g_assert_nonnull(tables);
	for (i = 0; i < G_N_ELEMENTS(city_tables); i++)
	{
		YamlMapping *t = yaml_mapping_get_mapping_member(tables, city_tables[i]);
		YamlSequence *entries;
		guint k;

		g_test_message("%s", city_tables[i]);
		g_assert_nonnull(t);
		entries = yaml_mapping_get_sequence_member(t, "entries");
		g_assert_nonnull(entries);
		/* and every item in it exists */
		for (k = 0; k < yaml_sequence_get_length(entries); k++)
		{
			const gchar *item = yaml_mapping_get_string_member(yaml_sequence_get_mapping_element(entries, k), "item");

			g_test_message("  %s", item);
			g_assert_cmpuint(craft_item_registry_lookup(items, item), !=, CRAFT_ITEM_NONE);
		}
	}
}

/* (0.123) what the haul-or-nothing guide sends people to warehouses and garages
 * for is there, and often enough: a warehouse had no steel at all, and nobody
 * found five ingots in 166 boxes */
static void
test_core_parts(
	void
){
	static const struct { const gchar *table; const gchar *item; gdouble least; } wants[] = {
		{ "warehouse", "steel_ingot", 0.8 }, { "garage", "steel_ingot", 0.6 }, { "warehouse", "iron_ingot", 0.8 },
		{ "warehouse", "copper_wire", 0.8 }, { "garage", "car_battery", 0.15 }
	};
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "loot.yaml", NULL);
	YamlMapping *tables;
	guint i;

	g_assert_true(yaml_parser_load_from_file(parser, path, &error));
	g_assert_no_error(error);
	tables = yaml_mapping_get_mapping_member(yaml_node_get_mapping(yaml_parser_get_root(parser)), "tables");
	for (i = 0; i < G_N_ELEMENTS(wants); i++)
	{
		YamlMapping *t = yaml_mapping_get_mapping_member(tables, wants[i].table);
		YamlSequence *entries = yaml_mapping_get_sequence_member(t, "entries");
		YamlSequence *rolls = yaml_mapping_get_sequence_member(t, "rolls");
		gdouble all = 0.0;
		gdouble of = 0.0;
		guint k;

		for (k = 0; k < yaml_sequence_get_length(entries); k++)
		{
			YamlMapping *e = yaml_sequence_get_mapping_element(entries, k);
			gdouble weight = (gdouble)yaml_mapping_get_int_member(e, "weight");

			all += weight;
			if (g_strcmp0(yaml_mapping_get_string_member(e, "item"), wants[i].item) == 0)
				of += weight * (gdouble)(yaml_mapping_get_int_member(e, "min") + yaml_mapping_get_int_member(e, "max")) / 2.0;
		}
		of = of / all * (gdouble)(yaml_sequence_get_int_element(rolls, 0) + yaml_sequence_get_int_element(rolls, 1)) / 2.0;
		g_test_message("%s in a box of a %s: %.2f", wants[i].item, wants[i].table, of);
		g_assert_cmpfloat(of, >=, wants[i].least);
	}
}

/* ── on a server: a shelf filled on first opening, a door ─────────────── */

typedef struct
{
	gchar       *dir;
	CraftConfig *config;
	CraftServer *server;
	Bot         *bot;
} World;

static void
world_setup(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;

	(void)data;
	w->dir = bot_tmp_dir();
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.generator", "city", NULL);
	craft_config_set_string(w->config, "server.world.seed", SEED_TEXT, NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 2, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", "survival", NULL);
	craft_config_set_int(w->config, "server.performance.tick_rate", 100, NULL);
	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0);
}

static void
world_teardown(
	World         *w,
	gconstpointer  data
){
	(void)data;
	bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_clear_object(&w->server);
	g_object_unref(w->config);
	bot_rm_rf(w->dir);
	g_free(w->dir);
}

/* the first block named @name with a loot table (or any, @loot FALSE) in the box */
static gboolean
find_block(
	Fixture     *f,
	const gchar *name,
	gboolean     loot,
	gint         x0,
	gint         x1,
	gint         y0,
	gint         y1,
	gint         z0,
	gint         z1,
	gint        *ox,
	gint        *oy,
	gint        *oz
){
	guint16 id = id_of(f, name);
	gint x;
	gint y;
	gint z;

	for (y = y0; y <= y1; y++)
		for (x = x0; x <= x1; x++)
			for (z = z0; z <= z1; z++)
			{
				g_autoptr(LrgVoxelChunk) c = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(f->gen), x >> 5, y >> 5, z >> 5);

				if (lrg_voxel_chunk_get(c, (guint)(x & 31), (guint)(y & 31), (guint)(z & 31)) == id &&
				    (!loot || (lrg_voxel_chunk_get_state(c, (guint)(x & 31), (guint)(y & 31), (guint)(z & 31)) & 0xffu) != 0))
				{
					*ox = x;
					*oy = y;
					*oz = z;
					return TRUE;
				}
			}
	return FALSE;
}

static void
command(
	World       *w,
	const gchar *line
){
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	bot_pump(w->bot, 150);
}

static void
test_server(
	World         *w,
	gconstpointer  data
){
	Fixture f;
	Bot *b = w->bot;
	gint base;
	gint gx;
	gint gz;
	gint x0;
	gint x1;
	gint z0;
	gint z1;
	gint sx;
	gint sy;
	gint sz;
	gint dx;
	gint dy;
	gint dz;
	guint16 door;
	guint16 open;
	guint i;
	guint items = 0;

	(void)data;
	fixture_setup(&f, NULL);
	base = craft_world_generator_surface_height(f.gen, 0, 0);
	door = id_of(&f, "door");
	open = id_of(&f, "door_open");

	/* 1. the nearest grocery's first stocked shelf */
	g_assert_true(find_place(&f, ":grocery", 140, &gx, &gz));
	lot_box(&f, gx, gz, &x0, &x1, &z0, &z1);
	g_assert_true(find_block(&f, "food_shelf", TRUE, x0, x1, base + 1, base + 2, z0, z1, &sx, &sy, &sz) ||
	              find_block(&f, "snack_shelf", TRUE, x0, x1, base + 1, base + 2, z0, z1, &sx, &sy, &sz));
	/* stand beside it (spectator walks through shelves) and open it */
	command(w, "/gamemode creative");
	{
		g_autofree gchar *tp = g_strdup_printf("/tp %d %d %d", sx, sy, sz + 1);

		command(w, tp);
	}
	BOT_WAIT(b, bot_block(b, sx, sy, sz) >= 0);
	command(w, "/gamemode survival");
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", sx, sy, sz));
	BOT_WAIT(b, g_strcmp0(b->container_kind, "chest") == 0);
	bot_pump(b, 100);
	for (i = 0; i < G_N_ELEMENTS(b->container); i++)
		items += b->container[i].count;
	/* a grocery rolls three to seven times */
	g_assert_cmpuint(items, >, 0);
	/* the table is used up: the shelf keeps its facing, its loot byte goes */
	BOT_WAIT(b, (bot_state(b, sx, sy, sz) & 0xff) == 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0u));
	bot_pump(b, 60);

	/* 2. the grocery's door opens, its top half with it, and shuts again */
	g_assert_true(find_block(&f, "door", FALSE, x0, x1, base + 1, base + 1, z0, z1, &dx, &dy, &dz));
	BOT_WAIT(b, bot_block(b, dx, dy, dz) == (gint)door);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", dx, dy, dz));
	BOT_WAIT(b, bot_block(b, dx, dy, dz) == (gint)open && bot_block(b, dx, dy + 1, dz) == (gint)open);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", dx, dy + 1, dz));
	BOT_WAIT(b, bot_block(b, dx, dy, dz) == (gint)door && bot_block(b, dx, dy + 1, dz) == (gint)door);

	/* 3. a railway row: near it, the server lays real track on its bed */
	{
		gint line = 0;
		gint bed = 0;
		gint z;
		gboolean laid = FALSE;
		gint tries;

		for (z = 512; z < 512 + 8 * 1024; z += 1024)
			if (craft_world_generator_rail_row(f.gen, z, &line, &bed))
				break;
		g_assert_true(craft_world_generator_rail_row(f.gen, line, &line, &bed));
		command(w, "/gamemode spectator");
		{
			g_autofree gchar *tp = g_strdup_printf("/tp 0 %d %d", bed + 2, line);

			command(w, tp);
		}
		BOT_WAIT(b, bot_block(b, 0, bed, line) >= 0);
		for (tries = 0; tries < 60 && !laid; tries++)
		{
			g_ptr_array_set_size(b->chat, 0);
			command(w, "/track info");
			bot_pump(b, 200);
			laid = bot_chat_contains(b, "railway: ") && !bot_chat_contains(b, "railway: 0 pieces");
		}
		g_assert_true(laid);
	}
	fixture_teardown(&f, NULL);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/city/deterministic", Fixture, NULL, fixture_setup, test_deterministic, fixture_teardown);
	g_test_add("/city/origin-town", Fixture, NULL, fixture_setup, test_origin_town, fixture_teardown);
	g_test_add("/city/highways", Fixture, NULL, fixture_setup, test_highways, fixture_teardown);
	g_test_add("/city/railways", Fixture, NULL, fixture_setup, test_railways, fixture_teardown);
	g_test_add("/city/buildings", Fixture, NULL, fixture_setup, test_buildings, fixture_teardown);
	g_test_add("/city/ways-in/town", Fixture, "city3 librecraft", fixture_setup, test_ways_in, fixture_teardown);
	g_test_add("/city/ways-in/hospital", Fixture, "city3 777", fixture_setup, test_ways_in, fixture_teardown);
	g_test_add("/city/ways-in/downtown", Fixture, "city3 4242", fixture_setup, test_ways_in, fixture_teardown);
	g_test_add("/city/reach/town", Fixture, "city3 librecraft", fixture_setup, test_reach, fixture_teardown);
	g_test_add("/city/reach/hospital", Fixture, "city3 777", fixture_setup, test_reach, fixture_teardown);
	g_test_add("/city/reach/downtown", Fixture, "city3 4242", fixture_setup, test_reach, fixture_teardown);
	g_test_add("/city/reach/line", Fixture, "mainline2 777", fixture_setup, test_reach, fixture_teardown);
	g_test_add("/city/ways-in/line", Fixture, "mainline2 777", fixture_setup, test_ways_in, fixture_teardown);
	g_test_add_func("/city/loot-tables", test_loot_tables);
	g_test_add_func("/city/core-parts", test_core_parts);
	g_test_add("/city/server", World, NULL, world_setup, test_server, world_teardown);
	return g_test_run();
}
