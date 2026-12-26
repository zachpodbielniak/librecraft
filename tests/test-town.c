/* test-town.c - what the server is told about a settlement (0.77)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The generator lists a settlement's buildings and the way along its
 * streets (craft-town.h) without making a chunk.  These check both
 * against the chunks it does make: front doors are where it says, no two
 * buildings overlap, every step of a way is on a street, and there is a
 * way from every door to every other.
 */

#include "librecraft.h"
#include "craft-test-bot.h"

#include <string.h>

typedef struct
{
	LrgVoxelBlockRegistry *reg;
	CraftWorldGenerator   *gen;
	GHashTable            *chunks;   /* gint64 → LrgVoxelChunk */
} Fixture;

static void
setup(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;

	f->reg = craft_blocks_load(NULL, &error);
	g_assert_no_error(error);
	f->gen = craft_world_generator_new(f->reg, data, craft_world_seed_from_string("librecraft"), -256, 511, &error);
	g_assert_no_error(error);
	f->chunks = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, (GDestroyNotify)g_object_unref);
}

static void
teardown(
	Fixture       *f,
	gconstpointer  data
){
	(void)data;
	g_hash_table_unref(f->chunks);
	g_object_unref(f->gen);
	g_object_unref(f->reg);
}

static const gchar *
block(
	Fixture *f,
	gint     x,
	gint     y,
	gint     z
){
	gint64 key = ((gint64)(x >> CRAFT_CHUNK_SHIFT) * 4000037 + (z >> CRAFT_CHUNK_SHIFT)) * 64 + (y >> CRAFT_CHUNK_SHIFT);
	LrgVoxelChunk *c = g_hash_table_lookup(f->chunks, &key);
	guint16 id;

	if (c == NULL)
	{
		c = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(f->gen), x >> CRAFT_CHUNK_SHIFT, y >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT);
		g_hash_table_insert(f->chunks, g_memdup2(&key, sizeof key), c);
	}
	id = lrg_voxel_chunk_get(c, (guint)(x & (CRAFT_CHUNK_SIZE - 1)), (guint)(y & (CRAFT_CHUNK_SIZE - 1)), (guint)(z & (CRAFT_CHUNK_SIZE - 1)));
	return (id == LRG_VOXEL_AIR) ? "air" : lrg_voxel_block_registry_get_name(f->reg, id);
}

/* the nearest settlement of a class: its cell's middle */
static gboolean
nearest(
	Fixture     *f,
	const gchar *cls,
	gint        *x,
	gint        *z
){
	gint cell = craft_world_generator_city_cell(f->gen);
	gint r;
	gint i;
	gint j;

	for (r = 0; r <= 8; r++)
		for (i = -r; i <= r; i++)
			for (j = -r; j <= r; j++)
			{
				const gchar *kind;

				if (MAX(ABS(i), ABS(j)) != r)
					continue;
				kind = craft_world_generator_settlement(f->gen, i * cell, j * cell, NULL, NULL, NULL, NULL, NULL);
				if (g_strcmp0(kind, cls) != 0)
					continue;
				*x = i * cell;
				*z = j * cell;
				return TRUE;
			}
	return FALSE;
}

static const gchar *const classes[] = { "village", "town", "metro" };

/* 1. the doors are there, the buildings apart, each with a sidewalk before it */
static void
test_lots(
	Fixture       *f,
	gconstpointer  data
){
	guint k;

	(void)data;
	for (k = 0; k < G_N_ELEMENTS(classes); k++)
	{
		g_autoptr(GArray) lots = NULL;
		gint x;
		gint z;
		guint i;
		guint j;
		guint homes = 0;
		guint doors = 0;

		if (!nearest(f, classes[k], &x, &z))
		{
			g_assert_cmpstr(classes[k], ==, "metro");
			continue;
		}
		lots = craft_world_generator_town_lots(f->gen, x, z);
		g_assert_cmpuint(lots->len, >, 5);
		for (i = 0; i < lots->len; i++)
		{
			const CraftTownLot *l = &g_array_index(lots, CraftTownLot, i);
			g_autofree gchar *what = craft_world_generator_city_at(f->gen, l->front[0], l->front[1]);

			g_assert_nonnull(what);
			if (l->floors > 0 && !g_str_has_suffix(what, " street"))
				g_error("%s at %d %d: its front, %d %d, is %s", l->building, l->x0, l->z0, l->front[0], l->front[1], what);
			homes += g_str_equal(l->layout, "house") || g_str_equal(l->layout, "apartment");
			if (l->floors == 0)
				continue;
			for (j = 0; j < i; j++)
			{
				const CraftTownLot *o = &g_array_index(lots, CraftTownLot, j);

				g_assert_true(o->floors == 0 || l->x1 < o->x0 || o->x1 < l->x0 || l->z1 < o->z0 || o->z1 < l->z0);
			}
			/* the shops' and homes' doors, one in three (chunks take time to make) */
			if (i % 3 != 0 || g_str_equal(l->layout, "gas_station") || g_str_equal(l->layout, "barn") ||
			    g_str_equal(l->layout, "church") || g_str_equal(l->layout, "car_park") || g_str_equal(l->layout, "strip_mall") ||
			    g_str_equal(l->layout, "warehouse") || g_str_equal(l->layout, "garage"))
				continue;
			if (!g_str_equal(block(f, l->door[0], l->ground + 1, l->door[1]), "door"))
				g_error("%s at %d..%d %d..%d: no door at %d %d but %s", l->building, l->x0, l->x1, l->z0, l->z1, l->door[0], l->door[1],
				        block(f, l->door[0], l->ground + 1, l->door[1]));
			doors++;
		}
		g_assert_cmpuint(homes, >, 1);
		g_assert_cmpuint(doors, >, 1);
	}
}

/* 2. from every door to every other, on the streets all the way */
static void
test_routes(
	Fixture       *f,
	gconstpointer  data
){
	guint k;

	for (k = 0; k < G_N_ELEMENTS(classes); k++)
	{
		g_autoptr(GArray) lots = NULL;
		gint x;
		gint z;
		guint i;

		if (!nearest(f, classes[k], &x, &z))
			continue;
		lots = craft_world_generator_town_lots(f->gen, x, z);
		for (i = 0; i < lots->len; i++)
		{
			const CraftTownLot *a = &g_array_index(lots, CraftTownLot, i);
			const CraftTownLot *b = &g_array_index(lots, CraftTownLot, (i * 7 + 3) % lots->len);
			g_autoptr(GArray) way = craft_world_generator_town_route(f->gen, a->front[0], a->front[1], b->front[0], b->front[1]);
			guint n;
			guint rails = 0;

			g_assert_nonnull(way);
			g_assert_cmpuint(way->len, >, 0);
			for (n = 0; n < way->len; n++)
			{
				const CraftTownPoint *q = &g_array_index(way, CraftTownPoint, n);
				g_autofree gchar *what = craft_world_generator_city_at(f->gen, q->x, q->z);

				/* (over the tracks, where an endless line runs through) */
				if (what != NULL && (g_str_has_prefix(what, "mainline") || g_str_has_suffix(what, "railway")))
					rails++;
				else if (what == NULL || !g_str_has_suffix(what, " street"))
					g_error("%s: from %d %d to %d %d, step %u of %u at %d %d is %s", classes[k], a->front[0], a->front[1],
					        b->front[0], b->front[1], n, way->len, q->x, q->z, what);
				if (n > 0)
				{
					const CraftTownPoint *o = &g_array_index(way, CraftTownPoint, n - 1);

					g_assert_cmpint(MAX(ABS(o->x - q->x), ABS(o->z - q->z)), <=, 20);
				}
			}
			g_assert_cmpuint(rails, <=, g_str_equal((const gchar *)data, "mainline") ? 24 : 0);
			/* it ends where it should */
			if (b->floors > 0)
			{
				const CraftTownPoint *q = &g_array_index(way, CraftTownPoint, way->len - 1);

				g_assert_cmpint(MAX(ABS(q->x - b->front[0]), ABS(q->z - b->front[1])), <=, 3);
			}
		}
	}
}

/* 4. who lives there: the same each time, in homes, the shops staffed, and a day that makes sense */
static void
test_people(
	Fixture       *f,
	gconstpointer  data
){
	guint k;

	(void)data;
	for (k = 0; k < G_N_ELEMENTS(classes); k++)
	{
		g_autoptr(GArray) lots = NULL;
		g_autoptr(GArray) people = NULL;
		g_autoptr(GArray) again = NULL;
		guint at_work[2] = { 0, 0 };
		guint asleep[2] = { 0, 0 };
		guint jobs[CRAFT_TOWN_N_JOBS] = { 0 };
		gint x;
		gint z;
		guint i;

		if (!nearest(f, classes[k], &x, &z))
			continue;
		lots = craft_world_generator_town_lots(f->gen, x, z);
		people = craft_town_population(lots, 400);
		again = craft_town_population(lots, 400);
		g_assert_cmpuint(people->len, >, 3);
		g_assert_cmpuint(people->len, <=, 400);
		g_assert_cmpuint(people->len, ==, again->len);
		for (i = 0; i < people->len; i++)
		{
			const CraftTownResident *r = &g_array_index(people, CraftTownResident, i);
			const CraftTownResident *q = &g_array_index(again, CraftTownResident, i);
			const CraftTownLot *home = &g_array_index(lots, CraftTownLot, r->home);
			guint t;

			g_assert_cmpuint(r->id, ==, i);
			g_assert_cmpstr(r->first, ==, q->first);
			g_assert_cmpint(r->work, ==, q->work);
			g_assert_true(g_str_equal(home->layout, "house") || g_str_equal(home->layout, "apartment"));
			g_assert_true(r->job != CRAFT_TOWN_JOB_NONE || r->work == -1);
			jobs[r->job]++;
			/* every hour of three days leads somewhere there is */
			for (t = 0; t < 72000; t += 1000)
			{
				CraftTownDoing d = craft_town_resident_plan(r, t, (t / 1000) % 3 == 0);
				gint place = craft_town_resident_place(r, lots, d, t);

				g_assert_cmpint(place, <, (gint)lots->len);
				g_assert_cmpint(place, >=, -1);
				g_assert_true(d != CRAFT_TOWN_DOING_SLEEP || place == r->home);
			}
			at_work[0] += craft_town_resident_plan(r, 5000, FALSE) == CRAFT_TOWN_DOING_WORK;
			at_work[1] += craft_town_resident_plan(r, 20000, FALSE) == CRAFT_TOWN_DOING_WORK;
			asleep[0] += craft_town_resident_plan(r, 10000, FALSE) == CRAFT_TOWN_DOING_SLEEP;
			asleep[1] += craft_town_resident_plan(r, 20000, FALSE) == CRAFT_TOWN_DOING_SLEEP;
		}
		/* guarded everywhere; at work by day, in bed by night but for the watch */
		g_assert_cmpuint(jobs[CRAFT_TOWN_JOB_GUARD], >, 1);
		g_assert_cmpuint(at_work[0], >, at_work[1]);
		g_assert_cmpuint(at_work[1], >, 0);
		g_assert_cmpuint(asleep[0], ==, 0);
		g_assert_cmpuint(asleep[1] + at_work[1], ==, people->len);
		g_test_message("%s: %u people, %u shopkeepers, %u guards, %u at work by day", classes[k], people->len,
		               jobs[CRAFT_TOWN_JOB_SHOPKEEPER], jobs[CRAFT_TOWN_JOB_GUARD], at_work[0]);
	}
}

/* 3. nothing where nobody lives, nor in worlds of other kinds */
static void
test_none(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, &error);
	g_autoptr(CraftWorldGenerator) gen = craft_world_generator_new(reg, "overworld3", 5, -256, 511, &error);
	g_autoptr(GArray) lots = craft_world_generator_town_lots(gen, 0, 0);

	g_assert_no_error(error);
	g_assert_cmpuint(lots->len, ==, 0);
	g_assert_null(craft_world_generator_town_route(gen, 0, 0, 20, 20));
}

/* a flight's steps in a chunk's column: over each one two cells for a body, and a third where one jumps to the next */
static void
test_stairs(
	Fixture       *f,
	gconstpointer  data
){
	guint k;
	guint steps = 0;
	guint blocked = 0;

	for (k = 0; k < G_N_ELEMENTS(classes); k++)
	{
		g_autoptr(GArray) lots = NULL;
		gint x;
		gint z;
		guint i;
		guint houses = 0;

		if (!nearest(f, classes[k], &x, &z))
			continue;
		lots = craft_world_generator_town_lots(f->gen, x, z);
		for (i = 0; i < lots->len && houses < 14; i++)
		{
			const CraftTownLot *l = &g_array_index(lots, CraftTownLot, i);
			gint sx;
			gint sz;
			gint y;
			gint ground;

			if (l->floors < 3)
				continue;
			houses++;
			ground = l->ground;
			for (sx = MIN(l->x0, l->x1); sx <= MAX(l->x0, l->x1); sx++)
				for (sz = MIN(l->z0, l->z1); sz <= MAX(l->z0, l->z1); sz++)
					for (y = ground; y < ground + l->floor_height * MIN(l->floors, 5); y++)
					{
						gint up;
						gboolean clear = TRUE;

						if (g_strcmp0(block(f, sx, y, sz), "planks_stairs") != 0)
							continue;
						steps++;
						for (up = 1; up <= 3; up++)
						{
							const gchar *over = block(f, sx, y + up, sz);

							/* (the next flight's own step may be the fourth) */
							clear = clear && (g_str_equal(over, "air") || g_str_equal(over, "ceiling_light"));
						}
						blocked += clear ? 0 : 1;
					}
		}
	}
	g_test_message("%s: %u steps, %u without room over them", (const gchar *)data, steps, blocked);
	g_assert_cmpuint(steps, >, 100);
	if (g_str_equal(data, "city3"))
		g_assert_cmpuint(blocked, ==, 0);
	else
		g_assert_cmpuint(blocked, >, 0);    /* what city3 is for */
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/town/lots", Fixture, "city2", setup, test_lots, teardown);
	g_test_add("/town/routes", Fixture, "city2", setup, test_routes, teardown);
	g_test_add("/town/mainline-lots", Fixture, "mainline", setup, test_lots, teardown);
	g_test_add("/town/mainline-routes", Fixture, "mainline", setup, test_routes, teardown);
	g_test_add("/town/people", Fixture, "city2", setup, test_people, teardown);
	g_test_add("/town/mainline-people", Fixture, "mainline", setup, test_people, teardown);
	g_test_add("/town/stairs", Fixture, "city3", setup, test_stairs, teardown);
	g_test_add("/town/stairs-before", Fixture, "city2", setup, test_stairs, teardown);
	g_test_add_func("/town/none", test_none);
	return g_test_run();
}
