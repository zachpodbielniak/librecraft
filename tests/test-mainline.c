/* test-mainline.c - the endless railway of `mainline` worlds (0.75)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * What the `mainline` kind promises: a railway without an end, within the
 * track's limits, on a bed that is really there; somewhere to stop in
 * every cell; hidden sites whose spurs reach the line; chunks that do not
 * depend on the order they are made in.  And of the server: real track
 * around players and trains, no more of it than that however far they go,
 * blocked pieces laid once they are clear, all of it kept over a restart.
 */

#include "librecraft.h"
#include "craft-test-bot.h"
#include "../src/server/craft-railway-private.h"

#include <math.h>
#include <string.h>

#define SEED_TEXT "librecraft"

typedef struct
{
	LrgVoxelBlockRegistry *reg;
	CraftWorldGenerator   *gen;
	GHashTable            *chunks;   /* "cx cy cz" → LrgVoxelChunk */
} Fixture;

static CraftWorldGenerator *
make_gen(
	LrgVoxelBlockRegistry *reg,
	const gchar           *seed
){
	g_autoptr(GError) error = NULL;
	CraftWorldGenerator *gen = craft_world_generator_new(reg, "mainline", craft_world_seed_from_string(seed), -256, 511, &error);

	g_assert_no_error(error);
	return gen;
}

static void
setup(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;

	(void)data;
	f->reg = craft_blocks_load(NULL, &error);
	g_assert_no_error(error);
	f->gen = make_gen(f->reg, SEED_TEXT);
	f->chunks = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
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

/* the block at a place, making its chunk when needed */
static const gchar *
block_at(
	Fixture *f,
	gint     x,
	gint     y,
	gint     z
){
	g_autofree gchar *key = g_strdup_printf("%d %d %d", x >> 5, y >> 5, z >> 5);
	LrgVoxelChunk *c = g_hash_table_lookup(f->chunks, key);
	guint16 id;

	if (c == NULL)
	{
		if (g_hash_table_size(f->chunks) > 600)
			g_hash_table_remove_all(f->chunks);
		c = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(f->gen), x >> 5, y >> 5, z >> 5);
		g_hash_table_insert(f->chunks, g_steal_pointer(&key), c);
	}
	id = lrg_voxel_chunk_get(c, (guint)(x & 31), (guint)(y & 31), (guint)(z & 31));
	return (id == LRG_VOXEL_AIR) ? "air" : lrg_voxel_block_registry_get_name(f->reg, id);
}

/* every piece within the limits; TRUE when each starts where some other ends */
static void
check_limits(
	Fixture *f,
	GArray  *pieces
){
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftRollingStockTable) stock = craft_rolling_stock_table_load(craft_get_data_dir(), &error);
	const CraftRailLimits *lim;
	guint i;

	(void)f;
	g_assert_no_error(error);
	lim = craft_rolling_stock_table_get_limits(stock);
	for (i = 0; i < pieces->len; i++)
	{
		const CraftLinePiece *p = &g_array_index(pieces, CraftLinePiece, i);

		g_assert_cmpfloat(p->geom.length, <=, lim->max_length + 1e-6);
		g_assert_cmpfloat(p->geom.length, >=, 4.0);
		g_assert_cmpfloat(fabs(craft_rail_geom_grade(&p->geom)), <=, lim->max_grade);
		if (p->geom.arc)
			g_assert_cmpfloat(p->geom.radius, >=, p->side ? 60.0 : 250.0);
	}
}

/* the main piece that starts at @from (and heads as it does, as near as laying track by hand asks), or NULL */
static const CraftLinePiece *
piece_after(
	GArray               *pieces,
	const CraftLinePiece *from
){
	guint i;

	for (i = 0; i < pieces->len; i++)
	{
		const CraftLinePiece *p = &g_array_index(pieces, CraftLinePiece, i);

		if (p->side || p->key == from->key)
			continue;
		if (fabs(p->geom.pa[0] - from->geom.pb[0]) < 0.01 && fabs(p->geom.pa[1] - from->geom.pb[1]) < 0.01 &&
		    fabs(p->geom.pa[2] - from->geom.pb[2]) < 0.01 &&
		    p->geom.ha[0] * from->geom.hb[0] + p->geom.ha[1] * from->geom.hb[1] > cos(1.0 * G_PI / 180.0))
			return p;
	}
	return NULL;
}

/* 1. a hundred thousand blocks without a gap, every piece within the rules */
static void
test_joined(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GArray) near = craft_world_generator_line_pieces(f->gen, 0, 0, 80);
	CraftLinePiece at;
	gdouble run = 0.0;
	guint i;
	gboolean found = FALSE;

	(void)data;
	memset(&at, 0, sizeof at);
	for (i = 0; i < near->len && !found; i++)
	{
		at = g_array_index(near, CraftLinePiece, i);
		found = !at.side;
	}
	g_assert_true(found);
	while (run < 100000.0)
	{
		g_autoptr(GArray) here = craft_world_generator_line_pieces(f->gen, (gint)at.geom.pb[0], (gint)at.geom.pb[2], 128);
		const CraftLinePiece *next = piece_after(here, &at);

		check_limits(f, here);
		if (next == NULL)
			g_error("the line ends at %.1f %.1f %.1f after %.0f blocks", at.geom.pb[0], at.geom.pb[1], at.geom.pb[2], run);
		at = *next;
		run += at.geom.length;
	}
	g_assert_cmpfloat(at.geom.pb[0], >, 90000.0);
}

/* 2. at the world's edge it turns round and comes back as the next line */
static void
test_turn(
	Fixture       *f,
	gconstpointer  data
){
	gint side;

	(void)data;
	for (side = -1; side <= 1; side += 2)
	{
		gint row = (side > 0) ? 0 : -4096;     /* rows 0 and 1 meet in the east, -1 and 0 in the west */
		gint x = side * 960 * 1024;
		gdouble p[3] = { x + 0.5, 0.0, row + 0.5 };
		guint n = 0;
		gboolean more = TRUE;

		/* follow the half circle by its ends */
		while (more && n < 400)
		{
			g_autoptr(GArray) here = craft_world_generator_line_pieces(f->gen, (gint)p[0], (gint)p[2], 100);
			guint i;

			more = FALSE;
			check_limits(f, here);
			for (i = 0; i < here->len; i++)
			{
				const CraftLinePiece *q = &g_array_index(here, CraftLinePiece, i);

				if (fabs(q->geom.pa[0] - p[0]) < 0.01 && fabs(q->geom.pa[2] - p[2]) < 0.01 && q->geom.pb[2] > p[2] + 1e-6 &&
				    side * (q->geom.pb[0] - x) > -1.0)
				{
					memcpy(p, q->geom.pb, sizeof p);
					more = TRUE;
					n++;
					break;
				}
			}
		}
		g_assert_cmpfloat(fabs(p[2] - (row + 4096.5)), <, 0.01);
		g_assert_cmpfloat(fabs(p[0] - (x + 0.5)), <, 0.01);
		/* and the next row's line starts there */
		{
			g_autoptr(GArray) here = craft_world_generator_line_pieces(f->gen, (gint)p[0], (gint)p[2], 100);
			gboolean on = FALSE;
			guint i;

			for (i = 0; i < here->len; i++)
			{
				const CraftLinePiece *q = &g_array_index(here, CraftLinePiece, i);
				const gdouble *e = (side > 0) ? q->geom.pb : q->geom.pa;

				on |= fabs(e[0] - p[0]) < 0.01 && fabs(e[1] - p[1]) < 0.01 && fabs(e[2] - p[2]) < 0.01 && fabs(q->geom.ha[0]) > 0.999;
			}
			g_assert_true(on);
		}
	}
}

/* what may lie under track */
static gboolean
is_bed(
	const gchar *name
){
	static const gchar *const ok[] = { "ballast", "trestle", "road", "road_line_yellow", "road_line_white", "road_line_yellow_ns",
	                                   "road_line_white_ns", "crosswalk", "crosswalk_ew", "asphalt", NULL };

	return g_strv_contains(ok, name);
}

/* 3. every piece the generator offers has its bed and open space over it, in the
 * chunks as they are made (what is blocked is not, and only that) */
static void
test_beds(
	Fixture       *f,
	gconstpointer  data
){
	gint ci;
	guint looked = 0;
	guint blocked = 0;
	guint bad = 0;

	(void)data;
	for (ci = -9; ci <= 12; ci++)
	{
		g_autoptr(GArray) here = craft_world_generator_line_pieces(f->gen, ci * 1024, 0, 420);
		guint i;

		for (i = 0; i < here->len; i++)
		{
			const CraftLinePiece *p = &g_array_index(here, CraftLinePiece, i);
			gdouble s;
			gboolean whole = TRUE;

			for (s = 0.5; s < p->geom.length; s += 3.0)
			{
				gdouble pos[3];
				gdouble h[2];
				gint x;
				gint y;
				gint z;
				gint k;
				const gchar *name;

				craft_rail_geom_at(&p->geom, s, pos, h);
				x = (gint)floor(pos[0]);
				y = (gint)floor(pos[1] + 1e-6) - 1;
				z = (gint)floor(pos[2]);
				name = block_at(f, x, y, z);
				/* (right where the bed steps up, the column's own middle decides) */
				if (!is_bed(name) && !(pos[1] - floor(pos[1]) < 0.05 && is_bed(block_at(f, x, y - 1, z))) &&
				    !(pos[1] - floor(pos[1]) > 0.95 && is_bed(block_at(f, x, y + 1, z))))
				{
					whole = FALSE;
					if (!p->blocked && bad++ < 12)
						{
							CraftLineStop st;
							g_autofree gchar *what = craft_world_generator_city_at(f->gen, x, z);

							craft_world_generator_line_stop(f->gen, x, z, 0, &st);
							g_printerr("no bed at %d %d %d (%s; %s) at %s, %.2f from the line, u %d: %s\n", x, y, z, name, p->side ? "side" : "main",
							           st.site, craft_world_generator_line_distance(f->gen, x, z), x - st.x, what);
						}
				}
				/* and never over them: the rails would be buried */
				if (pos[1] - floor(pos[1]) < 0.95 && strcmp(block_at(f, x, y + 1, z), "air") != 0 && is_bed(block_at(f, x, y + 1, z)))
				{
					whole = FALSE;
					if (!p->blocked && bad++ < 12)
						g_printerr("rails buried at %d %d %d\n", x, y + 1, z);
				}
				for (k = 2; k <= 6; k++)
					if (strcmp(block_at(f, x, y + k, z), "air") != 0)
					{
						whole = FALSE;
						if (!p->blocked && bad++ < 12)
							g_printerr("%s in the way at %d %d %d (%s) in cell %d\n", block_at(f, x, y + k, z), x, y + k, z, p->side ? "side" : "main", ci);
					}
			}
			looked++;
			if (p->blocked)
			{
				CraftLineStop st;

				blocked++;
				g_assert_true(craft_world_generator_line_stop(f->gen, ci * 1024, 0, 0, &st));
				if (whole)
					g_printerr("%s in cell %d blocks nothing from %.0f to %.0f, %.0f beside the line\n", st.site, ci, p->geom.pa[0] - st.x, p->geom.pb[0] - st.x, p->geom.pa[2] - st.z);
				g_assert_false(whole);
			}
		}
	}
	g_assert_cmpuint(bad, ==, 0);
	g_assert_cmpuint(looked, >, 250);
	g_assert_cmpuint(blocked, >, 0);
}

/* 3b. what is blocked is blocked in the ground as it is made, by the very rule
 * the server opens it by (craft-railway-line.c), and could be cleared: two of
 * every kind of stop with something in its way */
static void
test_blocked(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	gint ci;
	guint bad = 0;

	(void)data;
	for (ci = 1; ci <= 400; ci++)
	{
		CraftLineStop st;
		g_autoptr(GArray) here = NULL;
		guint i;
		guint n;

		if (!craft_world_generator_line_stop(f->gen, ci * 1024, 0, 0, &st))
			continue;
		n = GPOINTER_TO_UINT(g_hash_table_lookup(seen, st.site));
		if (n >= 2)
			continue;
		here = craft_world_generator_line_pieces(f->gen, st.x, st.z, 260);
		for (i = 0; i < here->len; i++)
		{
			const CraftLinePiece *p = &g_array_index(here, CraftLinePiece, i);
			guint wrong = 0;
			gdouble s;

			if (!p->blocked)
				continue;
			g_hash_table_replace(seen, g_strdup(st.site), GUINT_TO_POINTER(n + 1));
			for (s = 0.0; s <= p->geom.length; s += 0.5)
			{
				gdouble pos[3];
				gdouble h[2];
				gint lat;
				gint k;

				craft_rail_geom_at(&p->geom, s, pos, h);
				for (lat = -1; lat <= 1; lat++)
					for (k = 0; k <= 6; k++)
					{
						const gchar *name = block_at(f, (gint)floor(pos[0] - h[1] * lat), (gint)floor(pos[1] + 1e-6) - 1 + k, (gint)floor(pos[2] + h[0] * lat));
						guint16 id = lrg_voxel_block_registry_lookup(f->reg, name);
						gboolean fluid = strcmp(name, "air") != 0 && lrg_voxel_block_registry_is_fluid(f->reg, id);
						gboolean solid = strcmp(name, "air") != 0 && !fluid && lrg_voxel_block_registry_is_collidable(f->reg, id);

						wrong += (k == 0) ? !solid : (solid || fluid);
						/* nothing there a player could not take away */
						g_assert_cmpstr(name, !=, "bedrock");
					}
			}
			if (wrong == 0)
			{
				bad++;
				g_printerr("%s in cell %d blocks nothing from %.0f to %.0f, %.0f beside the line\n", st.site, ci, p->geom.pa[0] - st.x, p->geom.pb[0] - st.x, p->geom.pa[2] - st.z);
			}
		}
	}
	g_test_message("%u kinds of stop with something in the way", g_hash_table_size(seen));
	g_assert_cmpuint(g_hash_table_size(seen), ==, 11);
	g_assert_cmpuint(bad, ==, 0);
}

/* 4. somewhere to stop in every cell; every kind of site comes up; hidden spurs meet the line */
static void
test_stops(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GHashTable) kinds = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_autoptr(GHashTable) names = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	gint ci;
	guint hidden = 0;
	guint empty = 0;
	CraftLineStop st;

	(void)data;
	g_assert_true(craft_world_generator_line_stop(f->gen, 0, 0, 1, &st));
	g_assert_cmpstr(st.site, ==, "overgrown_siding");
	g_assert_true(craft_world_generator_line_stop(f->gen, 0, 0, 0, &st));
	g_assert_cmpstr(st.site, ==, "station");
	for (ci = -400; ci <= 400; ci++)
	{
		if (!craft_world_generator_line_stop(f->gen, ci * 1024, 0, 0, &st))
		{
			empty++;
			continue;
		}
		g_hash_table_add(kinds, g_strdup(st.site));
		g_hash_table_add(names, g_strdup(st.name));
		g_assert_cmpfloat(craft_world_generator_line_distance(f->gen, st.x, st.z), <, 0.5);
		if (st.hidden)
		{
			g_autoptr(GArray) here = craft_world_generator_line_pieces(f->gen, st.x, st.z, 300);
			gboolean joined = FALSE;
			guint i;
			guint k;

			hidden++;
			for (i = 0; i < here->len; i++)
			{
				const CraftLinePiece *p = &g_array_index(here, CraftLinePiece, i);

				if (!p->side)
					continue;
				for (k = 0; k < here->len; k++)
				{
					const CraftLinePiece *q = &g_array_index(here, CraftLinePiece, k);

					joined |= !q->side && fabs(q->geom.pa[0] - p->geom.pa[0]) < 0.01 && fabs(q->geom.pa[2] - p->geom.pa[2]) < 0.01 &&
					          fabs(q->geom.pa[1] - p->geom.pa[1]) < 0.01;
				}
			}
			g_assert_true(joined);
		}
	}
	g_test_message("%u kinds of stop, %u names, %u hidden, %u cells empty", g_hash_table_size(kinds), g_hash_table_size(names), hidden, empty);
	g_assert_cmpuint(g_hash_table_size(kinds), ==, 24);
	g_assert_cmpuint(g_hash_table_size(names), >, 300);
	g_assert_cmpuint(hidden, >, 80);
	g_assert_cmpuint(empty, ==, 0);
}

/* 5. a chunk does not depend on which were made before it, nor on the thread */
static void
test_deterministic(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftWorldGenerator) other = make_gen(f->reg, SEED_TEXT);
	g_autoptr(CraftWorldGenerator) noise = make_gen(f->reg, "another");
	gint i;
	guint differ = 0;

	(void)data;
	for (i = 23; i >= 0; i--)
	{
		gint cx = (i % 6) * 32 / 6 * 6 - 64 + i;
		gint cz = (i % 4) - 1;
		gint cy = craft_world_generator_surface_height(other, cx * 32 + 16, cz * 32 + 16) >> 5;
		g_autoptr(LrgVoxelChunk) a = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(other), cx, cy, cz);
		g_autoptr(LrgVoxelChunk) b = NULL;
		g_autoptr(LrgVoxelChunk) c = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(noise), cx, cy, cz);
		guint x;
		guint y;
		guint z;
		gboolean same = TRUE;

		b = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(f->gen), cx, cy, cz);
		for (x = 0; x < 32; x++)
			for (y = 0; y < 32; y++)
				for (z = 0; z < 32; z++)
				{
					g_assert_cmpuint(lrg_voxel_chunk_get(a, x, y, z), ==, lrg_voxel_chunk_get(b, x, y, z));
					g_assert_cmpuint(lrg_voxel_chunk_get_state(a, x, y, z), ==, lrg_voxel_chunk_get_state(b, x, y, z));
					same = same && lrg_voxel_chunk_get(a, x, y, z) == lrg_voxel_chunk_get(c, x, y, z);
				}
		differ += !same;
	}
	g_assert_cmpuint(differ, >, 12);
}

/* 6. zones rise with the distance either way */
static void
test_zones(
	Fixture       *f,
	gconstpointer  data
){
	gdouble loot = 0.0;
	gdouble danger = 0.0;
	gdouble last_loot = 0.0;
	gdouble last_danger = 0.0;
	guint last = 0;
	gint ci;

	(void)data;
	g_assert_cmpuint(craft_world_generator_zone_at(f->gen, 0, 0, &loot, &danger), ==, 0);
	g_assert_cmpfloat(danger, <, 1.0);
	for (ci = 0; ci < 100; ci++)
	{
		guint zone = craft_world_generator_zone_at(f->gen, ci * 1024, 0, &loot, &danger);

		g_assert_cmpuint(zone, >=, last);
		g_assert_cmpfloat(loot, >=, last_loot);
		g_assert_cmpfloat(danger, >=, last_danger);
		g_assert_cmpuint(craft_world_generator_zone_at(f->gen, -ci * 1024, 4096, NULL, NULL), ==, zone);
		last = zone;
		last_loot = loot;
		last_danger = danger;
	}
	g_assert_cmpuint(last, >=, 5);
}

/* 7. worlds of other kinds have no such line */
static void
test_others(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, &error);
	g_autoptr(CraftWorldGenerator) gen = craft_world_generator_new(reg, "city2", 5, -256, 511, &error);
	g_autoptr(GArray) none = NULL;
	CraftLineStop st;

	g_assert_no_error(error);
	none = craft_world_generator_line_pieces(gen, 0, 0, 2000);
	g_assert_false(craft_world_generator_has_mainline(gen));
	g_assert_cmpuint(none->len, ==, 0);
	g_assert_false(craft_world_generator_line_stop(gen, 0, 0, 0, &st));
	g_assert_cmpfloat(craft_world_generator_line_distance(gen, 0, 0), ==, G_MAXDOUBLE);
}

/* ── the server ──────────────────────────────────────────────────────── */

typedef struct
{
	gchar       *dir;
	CraftConfig *config;
	CraftServer *server;
	Bot         *bot;
	LrgVoxelBlockRegistry *reg;
	CraftWorldGenerator   *gen;
} World;

#define RAIL(w) ((w)->server->railway)

#define WAIT_FOR(w, seconds, cond) \
	G_STMT_START { \
		guint _n; \
		for (_n = 0; _n < (guint)((seconds) * 40) && !(cond); _n++) \
			bot_pump((w)->bot, 25); \
		g_assert_true(cond); \
	} G_STMT_END

static void
world_start(
	World *w
){
	g_autoptr(GError) error = NULL;

	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0 && w->bot->inv_updates > 0);
}

static void
world_stop(
	World *w
){
	bot_free(w->bot);
	w->bot = NULL;
	craft_server_stop(w->server, NULL);
	g_clear_object(&w->server);
}

static void
world_setup(
	World         *w,
	gconstpointer  data
){
	(void)data;
	w->dir = bot_tmp_dir();
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.generator", "mainline", NULL);
	craft_config_set_string(w->config, "server.world.seed", SEED_TEXT, NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 4, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", "creative", NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	w->reg = craft_blocks_load(NULL, NULL);
	w->gen = make_gen(w->reg, SEED_TEXT);
	world_start(w);
}

static void
world_teardown(
	World         *w,
	gconstpointer  data
){
	(void)data;
	if (w->bot != NULL)
		world_stop(w);
	g_object_unref(w->config);
	g_object_unref(w->gen);
	g_object_unref(w->reg);
	bot_rm_rf(w->dir);
	g_free(w->dir);
}

static void
command(
	World       *w,
	const gchar *format,
	...
) G_GNUC_PRINTF(2, 3);

static void
command(
	World       *w,
	const gchar *format,
	...
){
	va_list args;
	g_autofree gchar *line = NULL;

	va_start(args, format);
	line = g_strdup_vprintf(format, args);
	va_end(args);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	bot_pump(w->bot, 150);
}

/* how much track the server has; with @key, how many pieces of it that is */
static guint
track(
	World  *w,
	gint64  key
){
	GHashTableIter iter;
	gpointer v;
	guint n = 0;

	g_rec_mutex_lock(&RAIL(w)->lock);
	g_hash_table_iter_init(&iter, RAIL(w)->segments);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		n += key == 0 || ((RailSegment *)v)->line == key;
	g_rec_mutex_unlock(&RAIL(w)->lock);
	return n;
}

/* 8. track lies round the spawn, with the town's station on record; signals and
 * the track layer do not break the line */
static void
test_laid(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GArray) here = craft_world_generator_line_pieces(w->gen, 0, 0, 300);
	CraftLineStop st;
	guint i;
	guint side = 0;
	guint halves = 0;

	(void)data;
	g_assert_true(craft_world_generator_line_stop(w->gen, 0, 0, 0, &st));
	command(w, "/tp %d %d %d", st.x, st.y + 2, st.z - 5);
	WAIT_FOR(w, 20, track(w, 0) > 10);
	bot_pump(w->bot, 1500);
	for (i = 0; i < here->len; i++)
	{
		const CraftLinePiece *p = &g_array_index(here, CraftLinePiece, i);

		g_assert_cmpuint(track(w, p->key), ==, p->blocked ? 0 : 1);
		side += p->side;
	}
	g_assert_cmpuint(side, >=, 4);
	/* the station has its name, and its track */
	WAIT_FOR(w, 20, (command(w, "/station list"), bot_chat_contains(w->bot, st.name)));
	g_rec_mutex_lock(&RAIL(w)->lock);
	{
		RailStation *rs = craft_rail_station_named(RAIL(w), st.name);

		g_assert_nonnull(rs);
		g_assert_cmpuint(rs->seg, !=, 0);
		g_assert_cmpint(rs->pos[0], ==, st.board[0]);
	}
	g_assert_cmpuint(g_hash_table_size(RAIL(w)->levers), >=, 2);
	g_assert_cmpuint(g_hash_table_size(RAIL(w)->towers), >=, 2);
	/* every set of points is set for the line */
	{
		GHashTableIter iter;
		gpointer v;
		guint points = 0;

		g_hash_table_iter_init(&iter, RAIL(w)->nodes);
		while (g_hash_table_iter_next(&iter, NULL, &v))
		{
			RailNode *n = v;
			guint k;

			for (k = 0; k < 2; k++)
				if (n->n[k] == 2)
				{
					RailSegment *sg = craft_rail_segment(RAIL(w), n->ends[k][n->points[k]].seg);

					/* a siding's pieces are numbered from 1024 in their cell */
					g_assert_cmpint(sg->line & 0xfff, <, 1024);
					points++;
				}
		}
		g_assert_cmpuint(points, >=, 2);
	}
	g_rec_mutex_unlock(&RAIL(w)->lock);
	/* a signal splits a piece: the halves are the line's still, and it is not laid twice */
	command(w, "/fill %d %d %d %d %d %d rail_signal", st.x + 20, st.y + 1, st.z - 2, st.x + 20, st.y + 1, st.z - 2);
	bot_pump(w->bot, 2500);
	for (i = 0; i < here->len; i++)
	{
		const CraftLinePiece *p = &g_array_index(here, CraftLinePiece, i);

		g_assert_cmpuint(track(w, p->key), <=, 2);
		halves += track(w, p->key) == 2;
	}
	g_assert_cmpuint(halves, ==, 1);
	/* and none of it can be taken up */
	i = track(w, 0);
	{
		guint id;
		GHashTableIter iter;
		gpointer v;

		g_rec_mutex_lock(&RAIL(w)->lock);
		g_hash_table_iter_init(&iter, RAIL(w)->segments);
		g_assert_true(g_hash_table_iter_next(&iter, NULL, &v));
		id = ((RailSegment *)v)->id;
		g_rec_mutex_unlock(&RAIL(w)->lock);
		command(w, "/track remove %u", id);
	}
	g_assert_true(bot_chat_contains(w->bot, "belongs to the line"));
	g_assert_cmpuint(track(w, 0), ==, i);
}

/* 9. far down the line there is as much track as at the start, no more; a train
 * left behind keeps its own */
static void
test_flat(
	World         *w,
	gconstpointer  data
){
	guint most = 0;
	guint told = 0;
	guint missing = 0;
	gint ci;

	(void)data;
	WAIT_FOR(w, 20, track(w, 0) > 10);
	for (ci = 1; ci <= 24; ci++)
	{
		CraftLineStop st;

		/* both ways from the start */
		g_assert_true(craft_world_generator_line_stop(w->gen, ((ci & 1) ? ci : -ci) * 1024, 0, 0, &st));
		command(w, "/tp %d %d %d", st.x, st.y + 30, st.z);
		bot_pump(w->bot, 1300);
		most = MAX(most, track(w, 0));
		told = MAX(told, w->bot->rail_pieces);
		/* and all of it that should be there */
		{
			g_autoptr(GArray) here = craft_world_generator_line_pieces(w->gen, st.x, st.z, 600);
			guint i;

			for (i = 0; i < here->len; i++)
			{
				const CraftLinePiece *p = &g_array_index(here, CraftLinePiece, i);

				if (!p->blocked && track(w, p->key) != 1)
					{
					missing++;
					g_printerr("no track from %.1f %.1f to %.1f %.1f near %s\n", p->geom.pa[0], p->geom.pa[2], p->geom.pb[0], p->geom.pb[2], st.site);
				}
			}
		}
	}
	g_assert_cmpuint(missing, ==, 0);
	/* drops run every ten seconds: at most what a run of them saw */
	bot_pump(w->bot, 11000);
	g_test_message("at most %u pieces, %u told; %u at the end", most, told, track(w, 0));
	g_assert_cmpuint(track(w, 0), <, 160);
	g_assert_cmpuint(told, <, 160);
	g_assert_cmpuint(told, >, 15);
	g_assert_cmpuint(w->bot->rail_pieces, >, 15);
	/* and back at the start it is laid again */
	{
		g_autoptr(GArray) here = craft_world_generator_line_pieces(w->gen, 0, 0, 200);
		CraftLineStop st;

		g_assert_true(craft_world_generator_line_stop(w->gen, 0, 0, 0, &st));
		command(w, "/tp %d %d %d", st.x, st.y + 30, st.z);
		WAIT_FOR(w, 10, track(w, g_array_index(here, CraftLinePiece, 0).key) == 1);
	}
}

/* 10. the first hidden siding: overgrown, so not track; cut it free and it is, and
 * stays so over a restart */
static void
test_opened(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GArray) here = NULL;
	CraftLineStop st;
	gint64 key = 0;
	CraftRailGeom g;
	guint i;

	(void)data;
	memset(&g, 0, sizeof g);
	g_assert_true(craft_world_generator_line_stop(w->gen, 1024, 0, 0, &st));
	g_assert_cmpstr(st.site, ==, "overgrown_siding");
	here = craft_world_generator_line_pieces(w->gen, st.x, st.z, 200);
	for (i = 0; i < here->len; i++)
		if (g_array_index(here, CraftLinePiece, i).blocked)
		{
			key = g_array_index(here, CraftLinePiece, i).key;
			g = g_array_index(here, CraftLinePiece, i).geom;
			break;
		}
	g_assert_cmpint(key, !=, 0);
	command(w, "/tp %d %d %d", st.x + 10, st.y + 12, st.z + 4);
	BOT_WAIT(w->bot, bot_block(w->bot, st.x + 10, st.y, st.z + 10) > 0);
	bot_pump(w->bot, 2500);
	g_assert_cmpuint(track(w, key), ==, 0);
	command(w, "/track blocked");
	g_assert_true(bot_chat_contains(w->bot, "the siding is blocked"));
	/* clear it */
	{
		gint x0 = (gint)floor(g.pa[0]) - 1;
		gint x1 = (gint)floor(g.pb[0]) + 1;

		/* the lower half first: what hangs over the track is told (0.97) */
		command(w, "/fill %d %d %d %d %d %d air", x0, st.y + 1, st.z + 8, x1, st.y + 3, st.z + 12);
		WAIT_FOR(w, 15, bot_chat_contains(w->bot, "In the way of the track yet: "));
		g_assert_cmpuint(track(w, key), ==, 0);
		command(w, "/fill %d %d %d %d %d %d air", x0, st.y + 1, st.z + 8, x1, st.y + 7, st.z + 12);
	}
	WAIT_FOR(w, 30, track(w, key) == 1);
	/* (the track is seen in the server itself, the word is still under way) */
	WAIT_FOR(w, 10, bot_chat_contains(w->bot, "The siding is clear"));
	/* a restart keeps it, blocked again or not */
	world_stop(w);
	world_start(w);
	command(w, "/tp %d %d %d", st.x + 10, st.y + 12, st.z + 4);
	WAIT_FOR(w, 20, track(w, key) == 1);
	bot_pump(w->bot, 1500);
	g_assert_cmpuint(track(w, key), ==, 1);
}

/* 10b. a bridge that is out on the line itself: those stopped before it are told
 * how far it is and what to do (0.97), and doing just that opens the line */
static void
test_advice(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GArray) here = NULL;
	CraftRailway *rail = w->server->railway;
	CraftLineStop st;
	const CraftLinePiece *gap = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *after = NULL;
	gdouble pos[3];
	gint ci;
	guint i;

	(void)data;
	for (ci = 1; ci <= 400; ci++)
		if (craft_world_generator_line_stop(w->gen, ci * 1024, 0, 0, &st) && g_strcmp0(st.site, "broken_bridge") == 0)
			break;
	g_assert_cmpint(ci, <=, 400);
	here = craft_world_generator_line_pieces(w->gen, st.x, st.z, 100);
	for (i = 0; i < here->len; i++)
	{
		const CraftLinePiece *p = &g_array_index(here, CraftLinePiece, i);

		if (p->blocked && !p->side && (gap == NULL || MIN(p->geom.pa[0], p->geom.pb[0]) < MIN(gap->geom.pa[0], gap->geom.pb[0])))
			gap = p;
	}
	g_assert_nonnull(gap);
	command(w, "/tp %d %d %d", st.x, st.y + 12, st.z);
	BOT_WAIT(w->bot, bot_block(w->bot, st.x - 20, st.y, st.z) > 0);
	bot_pump(w->bot, 2500);
	g_assert_cmpuint(track(w, gap->key), ==, 0);
	pos[0] = MIN(gap->geom.pa[0], gap->geom.pb[0]) - 3.0;
	pos[1] = st.y + 1.0;
	pos[2] = gap->geom.pa[2];
	g_rec_mutex_lock(&rail->lock);
	text = craft_rail_line_advice(w->server, rail, pos);
	g_rec_mutex_unlock(&rail->lock);
	g_assert_nonnull(text);
	g_test_message("%s", text);
	g_assert_nonnull(strstr(text, "Part of its bed is gone"));
	g_assert_null(strstr(text, "Dig away"));
	/* from its other end it is as near as it is from there */
	{
		g_autofree gchar *west = NULL;
		gdouble other[3] = { MAX(gap->geom.pa[0], gap->geom.pb[0]) + 3.0, pos[1], pos[2] };
		guint i;

		/* (the gap may be two pieces: the last of them ends it) */
		for (i = 0; i < here->len; i++)
		{
			const CraftLinePiece *p = &g_array_index(here, CraftLinePiece, i);

			if (p->blocked && !p->side)
				other[0] = MAX(other[0], MAX(p->geom.pa[0], p->geom.pb[0]) + 3.0);
		}
		g_rec_mutex_lock(&rail->lock);
		west = craft_rail_line_advice(w->server, rail, other);
		g_rec_mutex_unlock(&rail->lock);
		g_test_message("from the other end: %s", west);
		g_assert_nonnull(strstr(west, "Part of its bed is gone"));
		g_assert_null(strstr(west, " 1 blocks ahead"));
	}
	command(w, "/fill %d %d %d %d %d %d cobblestone", st.x - 9, st.y, (gint)floor(pos[2]) - 1, st.x + 9, st.y, (gint)floor(pos[2]) + 1);
	WAIT_FOR(w, 30, track(w, gap->key) == 1);
	/* (the track is there before the word of it has come over) */
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "The line is clear"));
	g_rec_mutex_lock(&rail->lock);
	after = craft_rail_line_advice(w->server, rail, pos);
	g_rec_mutex_unlock(&rail->lock);
	g_assert_null(after);
}

/* 11. a train runs the line: the track is there before it, over cell borders and
 * further than anyone loaded */
static void
test_run(
	World         *w,
	gconstpointer  data
){
	CraftLineStop st;
	gdouble pos[3] = { 0.0, 0.0, 0.0 };
	gdouble yaw;
	gdouble from;
	guint n;
	gboolean held = FALSE;

	(void)data;
	g_assert_true(craft_world_generator_line_stop(w->gen, 0, 0, 0, &st));
	command(w, "/tp %d %d %d", st.x, st.y + 1, st.z);
	WAIT_FOR(w, 20, track(w, 0) > 10);
	command(w, "/train spawn diesel_locomotive");
	g_rec_mutex_lock(&RAIL(w)->lock);
	g_assert_cmpuint(g_hash_table_size(RAIL(w)->trains), ==, 1);
	g_rec_mutex_unlock(&RAIL(w)->lock);
	from = st.x;
	for (n = 0; n < 1200; n++)
	{
		Train *t;
		GHashTableIter iter;
		gpointer v;

		g_rec_mutex_lock(&RAIL(w)->lock);
		g_hash_table_iter_init(&iter, RAIL(w)->trains);
		g_assert_true(g_hash_table_iter_next(&iter, NULL, &v));
		t = v;
		t->speed = 22.0;
		craft_train_car_pose(RAIL(w), t, 0, pos, &yaw);
		held |= t->derailed;
		g_rec_mutex_unlock(&RAIL(w)->lock);
		if (fabs(pos[0] - from) > 1900.0)
			break;
		bot_pump(w->bot, 100);
	}
	g_assert_false(held);
	g_assert_cmpfloat(fabs(pos[0] - from), >, 1900.0);
	g_assert_cmpfloat(craft_world_generator_line_distance(w->gen, (gint)floor(pos[0]), (gint)floor(pos[2])), <, 2.0);
}

/* whatever a site puts loot into can be opened (0.97): pallets, toolboxes and
 * barrels could not, and the parts for the hidden cars were in them */
static void
test_loot_in_boxes(void)
{
	g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "worldgen", "mainline.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_auto(GStrv) lines = NULL;
	guint n = 0;
	guint i;

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	lines = g_strsplit(text, "\n", -1);
	for (i = 0; lines[i] != NULL; i++)
	{
		const gchar *block = strstr(lines[i], "block: ");
		g_autofree gchar *name = NULL;

		if (block == NULL || strstr(lines[i], "loot: ") == NULL)
			continue;
		name = g_strndup(block + 7, strcspn(block + 7, ", }"));
		/* (a pump has fuel, whatever the table says) */
		if (g_strcmp0(name, "fuel_pump") == 0)
			continue;
		g_test_message("%s", lines[i]);
		g_assert_true(g_strcmp0(name, "loot_chest") == 0 || craft_block_entity_is_storage(name));
		n++;
	}
	g_assert_cmpuint(n, >, 30);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/mainline/joined", Fixture, NULL, setup, test_joined, teardown);
	g_test_add("/mainline/turn", Fixture, NULL, setup, test_turn, teardown);
	g_test_add("/mainline/beds", Fixture, NULL, setup, test_beds, teardown);
	g_test_add("/mainline/blocked", Fixture, NULL, setup, test_blocked, teardown);
	g_test_add("/mainline/stops", Fixture, NULL, setup, test_stops, teardown);
	g_test_add("/mainline/deterministic", Fixture, NULL, setup, test_deterministic, teardown);
	g_test_add("/mainline/zones", Fixture, NULL, setup, test_zones, teardown);
	g_test_add_func("/mainline/others", test_others);
	g_test_add_func("/mainline/loot-in-boxes", test_loot_in_boxes);
	g_test_add("/mainline/laid", World, NULL, world_setup, test_laid, world_teardown);
	g_test_add("/mainline/flat", World, NULL, world_setup, test_flat, world_teardown);
	g_test_add("/mainline/opened", World, NULL, world_setup, test_opened, world_teardown);
	g_test_add("/mainline/advice", World, NULL, world_setup, test_advice, world_teardown);
	g_test_add("/mainline/run", World, NULL, world_setup, test_run, world_teardown);
	return g_test_run();
}
