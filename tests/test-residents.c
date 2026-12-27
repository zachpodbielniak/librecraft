/* test-residents.c - the people of a living town (0.77)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A real server in the living-world mode, a player over a village: the
 * people the village should have are there, each once; at night they are
 * at home and the watch is out; in the morning they get up and walk to
 * work, through their doors; who is killed stays dead; and nobody is left
 * in the world once the player has gone.
 */

#include "librecraft.h"
#include "craft-test-bot.h"

#include <math.h>
#include <string.h>

typedef struct
{
	gchar                 *dir;
	CraftConfig           *config;
	CraftServer           *server;
	Bot                   *bot;
	LrgVoxelBlockRegistry *reg;
	CraftWorldGenerator   *gen;
	GArray                *lots;
	GArray                *people;
	gint                   cx;
	gint                   cz;
	gint                   half;
	gint                   ground;
} World;

#define WAIT_LONG(bot, cond, seconds) \
	G_STMT_START { \
		guint _n; \
		for (_n = 0; _n < (seconds) * 40 && !(cond); _n++) \
			bot_pump((bot), 25); \
		g_assert_true(cond); \
	} G_STMT_END

static void
commandf(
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

static void
start(
	World *w
){
	g_autoptr(GError) error = NULL;

	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0);
	bot_pump(w->bot, 300);
	commandf(w, "/gamemode creative");
}

static void
stop(
	World *w
){
	bot_free(w->bot);
	w->bot = NULL;
	craft_server_stop(w->server, NULL);
	g_clear_object(&w->server);
}

static void
setup(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	gint cell;
	gint i;
	gint j;
	gboolean found = FALSE;
	/* the class of settlement, a village unless told */
	const gchar *cls = (data != NULL) ? data : "village";

	w->dir = bot_tmp_dir();
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.mode", "living-world", NULL);
	craft_config_set_string(w->config, "server.world.seed", "librecraft", NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 5, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	craft_config_set_string(w->config, "server.gameplay.difficulty", data != NULL ? "easy" : "peaceful", NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_int(w->config, "server.performance.tick_rate", 100, NULL);
	w->reg = craft_blocks_load(NULL, &error);
	g_assert_no_error(error);
	w->gen = craft_world_generator_new(w->reg, "city3", craft_world_seed_from_string("librecraft"), -256, 511, &error);
	g_assert_no_error(error);
	cell = craft_world_generator_city_cell(w->gen);
	for (i = -5; i <= 5 && !found; i++)
		for (j = -5; j <= 5 && !found; j++)
			found = g_strcmp0(craft_world_generator_settlement(w->gen, i * cell, j * cell, &w->cx, &w->cz, &w->half, &w->ground, NULL),
			                  cls) == 0;
	g_assert_true(found);
	w->lots = craft_world_generator_town_lots(w->gen, w->cx, w->cz);
	w->people = craft_town_population(w->lots, 400);
	start(w);
}

static void
teardown(
	World         *w,
	gconstpointer  data
){
	(void)data;
	if (w->bot != NULL)
		stop(w);
	g_array_unref(w->lots);
	g_array_unref(w->people);
	g_object_unref(w->gen);
	g_object_unref(w->reg);
	g_object_unref(w->config);
	bot_rm_rf(w->dir);
	g_free(w->dir);
}

/* where a resident is, as the player sees them */
static gboolean
where(
	World                   *w,
	const CraftTownResident *r,
	gdouble                 *pos,
	guint                   *count
){
	g_autofree gchar *full = g_strdup_printf("%s %s", r->first, r->last);
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	guint n = 0;

	g_hash_table_iter_init(&iter, w->bot->entity_extra);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		const gchar *name = NULL;
		gdouble *at = g_hash_table_lookup(w->bot->entity_pos, k);

		if (!g_hash_table_contains(w->bot->entities, k) || at == NULL || !g_variant_lookup(v, "name", "&s", &name) ||
		    g_strcmp0(name, full) != 0)
			continue;
		memcpy(pos, at, 3 * sizeof(gdouble));
		n++;
	}
	if (count != NULL)
		*count = n;
	return n > 0;
}

/* how many of those with work indoors, or at home, are in the lot they should be in */
static guint
in_place(
	World          *w,
	CraftTownDoing  doing,
	guint64         time,
	guint          *of
){
	guint n = 0;
	guint i;

	*of = 0;
	for (i = 0; i < w->people->len; i++)
	{
		const CraftTownResident *r = &g_array_index(w->people, CraftTownResident, i);
		const CraftTownLot *l;
		gdouble pos[3];
		gint place;

		if (r->job == CRAFT_TOWN_JOB_GUARD || r->job == CRAFT_TOWN_JOB_BUILDER || craft_town_resident_plan(r, time, FALSE) != doing)
			continue;
		(*of)++;
		place = craft_town_resident_place(r, w->lots, doing, time);
		l = &g_array_index(w->lots, CraftTownLot, place);
		if (where(w, r, pos, NULL) && pos[0] >= l->x0 && pos[0] <= l->x1 + 1 && pos[2] >= l->z0 && pos[2] <= l->z1 + 1)
			n++;
		else if (g_test_verbose())
			g_test_message("%s %s (%s) should %s in %s %d..%d %d..%d, is at %.1f %.1f %.1f", r->first, r->last,
			               craft_town_job_to_string(r->job), craft_town_doing_to_string(doing), l->building, l->x0, l->x1, l->z0, l->z1,
			               pos[0], pos[1], pos[2]);
	}
	return n;
}

/* 1. everyone there, once; in bed at night; at work in the morning */
static void
test_day(
	World         *w,
	gconstpointer  data
){
	guint of = 0;
	guint i;
	guint n = 0;
	g_autofree guint *up = g_new0(guint, w->people->len);

	(void)data;
	commandf(w, "/weather clear");
	commandf(w, "/time set 20000");
	commandf(w, "/tp %d %d %d", w->cx, w->ground + 14, w->cz);
	WAIT_LONG(w->bot, bot_count_kind(w->bot, "human") >= w->people->len * 3 / 4, 60);
	bot_pump(w->bot, 2000);
	for (i = 0; i < w->people->len; i++)
	{
		gdouble pos[3];
		guint count = 0;

		n += where(w, &g_array_index(w->people, CraftTownResident, i), pos, &count);
		g_assert_cmpuint(count, <=, 1);
	}
	g_assert_cmpuint(n, ==, bot_count_kind(w->bot, "human"));
	g_assert_cmpuint(in_place(w, CRAFT_TOWN_DOING_SLEEP, 20000, &of), >=, of * 3 / 4);
	g_assert_cmpuint(of, >, 3);
	/* morning */
	commandf(w, "/time set 3000");
	for (i = 0; i < 60 && in_place(w, CRAFT_TOWN_DOING_WORK, 3500, &of) < of; i++)
		bot_pump(w->bot, 1000);
	n = in_place(w, CRAFT_TOWN_DOING_WORK, 3500, &of);
	g_test_message("%u of %u at work after %u seconds", n, of, i);
	g_assert_cmpuint(of, >, 1);
	g_assert_cmpuint(n, ==, of);
	/* around noon, with people coming and going: nobody of the shops and
	 * tables stands on the furniture */
	commandf(w, "/time set 5000");
	for (i = 0; i < 25; i++)
	{
		guint k;

		bot_pump(w->bot, 1000);
		for (k = 0; k < w->people->len; k++)
		{
			const CraftTownResident *r = &g_array_index(w->people, CraftTownResident, k);
			CraftTownDoing doing = craft_town_resident_plan(r, 5000 + i * 20, FALSE);
			gdouble pos[3];

			if ((doing == CRAFT_TOWN_DOING_WORK || doing == CRAFT_TOWN_DOING_SHOP) && r->job != CRAFT_TOWN_JOB_GUARD &&
			    r->job != CRAFT_TOWN_JOB_BUILDER && where(w, r, pos, NULL))
			{
				const CraftTownLot *l = &g_array_index(w->lots, CraftTownLot, craft_town_resident_place(r, w->lots, doing, 5000 + i * 20));

				if (pos[0] >= l->x0 && pos[0] <= l->x1 + 1 && pos[2] >= l->z0 && pos[2] <= l->z1 + 1 && pos[1] > l->ground + 1.6)
					up[k]++;
				else
					up[k] = 0;
				/* (a second or two may be a step or a jump) */
				if (up[k] >= 5)
					g_error("%s %s the %s stands on block %u at %.1f %.1f %.1f in %s", r->first, r->last, craft_town_job_to_string(r->job),
					        bot_block(w->bot, (gint)floor(pos[0]), (gint)floor(pos[1] - 0.1), (gint)floor(pos[2])), pos[0], pos[1], pos[2], l->building);
			}
		}
	}
}

/* 2. who is killed stays dead; who is left behind is gone from the world, and there again later */
static void
test_leave(
	World         *w,
	gconstpointer  data
){
	guint had;

	(void)data;
	commandf(w, "/time set 20000");
	commandf(w, "/tp %d %d %d", w->cx, w->ground + 14, w->cz);
	WAIT_LONG(w->bot, bot_count_kind(w->bot, "human") >= w->people->len * 3 / 4, 60);
	commandf(w, "/tp %d %d %d", w->cx + 700, w->ground + 60, w->cz);
	WAIT_LONG(w->bot, bot_count_kind(w->bot, "human") == 0, 30);
	commandf(w, "/tp %d %d %d", w->cx, w->ground + 14, w->cz);
	WAIT_LONG(w->bot, bot_count_kind(w->bot, "human") >= w->people->len * 3 / 4, 60);
	had = bot_count_kind(w->bot, "human");
	commandf(w, "/kill people 120");
	BOT_WAIT(w->bot, bot_count_kind(w->bot, "human") < had / 2);
	bot_pump(w->bot, 6000);
	g_assert_cmpuint(bot_count_kind(w->bot, "human"), <=, w->people->len - had);
}

/* the entity a resident is now, 0 for none */
static guint
entity_named(
	World                   *w,
	const CraftTownResident *r
){
	g_autofree gchar *full = g_strdup_printf("%s %s", r->first, r->last);
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	g_hash_table_iter_init(&iter, w->bot->entity_extra);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		const gchar *name = NULL;

		if (g_hash_table_contains(w->bot->entities, k) && g_variant_lookup(v, "name", "&s", &name) && g_strcmp0(name, full) == 0)
			return GPOINTER_TO_UINT(k);
	}
	return 0;
}

/* the first shopkeeper, who has come to work, with the player beside them; their entity */
static guint
at_the_shop(
	World                    *w,
	const CraftTownResident **out
){
	const CraftTownResident *r = NULL;
	guint id = 0;
	guint i;
	gdouble pos[3];

	for (i = 0; i < w->people->len && r == NULL; i++)
		if (g_array_index(w->people, CraftTownResident, i).job == CRAFT_TOWN_JOB_SHOPKEEPER)
			r = &g_array_index(w->people, CraftTownResident, i);
	g_assert_nonnull(r);
	commandf(w, "/weather clear");
	commandf(w, "/time set 5000");
	commandf(w, "/tp %d %d %d", w->cx, w->ground + 14, w->cz);
	WAIT_LONG(w->bot, (id = entity_named(w, r)) != 0, 60);
	bot_pump(w->bot, 1000);
	g_assert_true(where(w, r, pos, NULL));
	commandf(w, "/tp %.1f %.1f %.1f", pos[0], pos[1], pos[2]);
	bot_pump(w->bot, 1000);
	*out = r;
	return id;
}

static void
use(
	World    *w,
	guint     id,
	gboolean  sneak
){
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", id, sneak));
	bot_pump(w->bot, 200);
}

static guint
coins(
	World *w
){
	g_autoptr(CraftItemRegistry) items = craft_item_registry_load(w->reg, NULL, NULL);

	return bot_count(w->bot, craft_item_registry_lookup(items, "coin"));
}

/* 3. a word with a shopkeeper, and their wares, at a price that depends on you */
static void
test_shop(
	World         *w,
	gconstpointer  data
){
	const CraftTownResident *r;
	g_autofree gchar *path = g_build_filename(w->dir, "residents.yaml", NULL);
	g_autofree gchar *text = NULL;
	guint id;
	guint fair;
	guint before;

	(void)data;
	id = at_the_shop(w, &r);
	g_ptr_array_set_size(w->bot->chat, 0);
	use(w, id, TRUE);
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "(shopkeeper): "));
	g_assert_null(w->bot->container_kind);
	commandf(w, "/gamemode survival");
	commandf(w, "/give Hero coin 200");
	BOT_WAIT(w->bot, coins(w) == 200);
	use(w, id, FALSE);
	BOT_WAIT(w->bot, g_strcmp0(w->bot->container_kind, "trade_stall") == 0);
	fair = w->bot->container[0].count;
	g_assert_cmpuint(fair, >, 0);
	before = coins(w);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", 201u, (guint)CRAFT_CLICK_LEFT));
	BOT_WAIT(w->bot, coins(w) == before - fair);
	/* on disk: they think well of a customer */
	commandf(w, "/save");
	BOT_WAIT(w->bot, g_file_test(path, G_FILE_TEST_EXISTS));
	bot_pump(w->bot, 300);
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "player: \"Hero\""));
	/* disliked: dearer; loathed: nothing */
	stop(w);
	g_clear_pointer(&text, g_free);
	text = g_strdup_printf("towns:\n  - x: %d\n    z: %d\n    dead: []\n    memory:\n      - { player: \"Hero\", day: 0, who: [[%u, -20]] }\n",
	                       w->cx, w->cz, r->id);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
	start(w);
	id = at_the_shop(w, &r);
	use(w, id, FALSE);
	BOT_WAIT(w->bot, g_strcmp0(w->bot->container_kind, "trade_stall") == 0);
	g_assert_cmpuint(w->bot->container[0].count, >, fair);
	stop(w);
	g_clear_pointer(&text, g_free);
	text = g_strdup_printf("towns:\n  - x: %d\n    z: %d\n    dead: []\n    memory:\n      - { player: \"Hero\", day: 0, who: [[%u, -80]] }\n",
	                       w->cx, w->cz, r->id);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
	start(w);
	id = at_the_shop(w, &r);
	g_ptr_array_set_size(w->bot->chat, 0);
	use(w, id, FALSE);
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "Your money is no good here."));
	g_assert_null(w->bot->container_kind);
}

/* 4. murder: the town knows, the dead stay dead over a restart, and it fades */
static void
test_memory(
	World         *w,
	gconstpointer  data
){
	const CraftTownResident *r;
	g_autofree gchar *path = g_build_filename(w->dir, "residents.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *dead = NULL;
	guint id;
	guint i;

	(void)data;
	id = at_the_shop(w, &r);
	commandf(w, "/gamemode survival");
	for (i = 0; i < 200 && g_hash_table_contains(w->bot->entities, GUINT_TO_POINTER(id)); i++)
	{
		gdouble pos[3];

		if (where(w, r, pos, NULL) && i % 5 == 0)
			commandf(w, "/tp %.1f %.1f %.1f", pos[0], pos[1], pos[2]);
		bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_ATTACK, "(u)", id));
		bot_pump(w->bot, 100);
	}
	g_assert_false(g_hash_table_contains(w->bot->entities, GUINT_TO_POINTER(id)));
	commandf(w, "/gamemode creative");
	commandf(w, "/save");
	bot_pump(w->bot, 500);
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	dead = g_strdup_printf("dead: [[%u, -1]]", r->id);
	g_assert_nonnull(strstr(text, dead));
	g_assert_nonnull(strstr(text, "player: \"Hero\""));
	stop(w);
	start(w);
	commandf(w, "/time set 5000");
	commandf(w, "/tp %d %d %d", w->cx, w->ground + 14, w->cz);
	WAIT_LONG(w->bot, bot_count_kind(w->bot, "human") >= w->people->len / 2, 60);
	bot_pump(w->bot, 3000);
	g_assert_cmpuint(entity_named(w, r), ==, 0);
	/* thirty days on nobody holds it against them */
	commandf(w, "/time add %d", 30 * 24000);
	for (i = 0; i < w->people->len; i++)
	{
		const CraftTownResident *o = &g_array_index(w->people, CraftTownResident, i);
		gdouble pos[3];

		if ((id = entity_named(w, o)) == 0 || !where(w, o, pos, NULL))
			continue;
		commandf(w, "/tp %.1f %.1f %.1f", pos[0], pos[1], pos[2]);
		g_ptr_array_set_size(w->bot->chat, 0);
		use(w, id, TRUE);
		BOT_WAIT(w->bot, w->bot->chat->len > 0);
		break;
	}
	commandf(w, "/save");
	bot_pump(w->bot, 500);
	g_clear_pointer(&text, g_free);
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_null(strstr(text, "player:"));
}

/* 5. a damaged file: read for what it is worth, and nothing breaks */
static void
test_damaged(
	World         *w,
	gconstpointer  data
){
	g_autofree gchar *path = g_build_filename(w->dir, "residents.yaml", NULL);
	g_autofree gchar *text = NULL;

	(void)data;
	stop(w);
	text = g_strdup_printf("towns:\n  - 7\n  - { x: 99999999999999, z: 1 }\n  - { x: 5, z: 5, dead: [[0, 1]] }\n"
	                       "  - x: %d\n    z: %d\n    dead: [[-1, 2], [99999, 2], [x, y], 4, [1]]\n"
	                       "    memory: [ 3, { player: \"\" }, { player: \"A\", who: 4 }, { player: \"B\", day: -9, who: [[-4, 9], [0, 99999], [70000, 1]] } ]\n",
	                       w->cx, w->cz);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
	start(w);
	commandf(w, "/time set 20000");
	commandf(w, "/tp %d %d %d", w->cx, w->ground + 14, w->cz);
	WAIT_LONG(w->bot, bot_count_kind(w->bot, "human") >= w->people->len * 3 / 4, 60);
	commandf(w, "/save");
	bot_pump(w->bot, 500);
	g_clear_pointer(&text, g_free);
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_null(strstr(text, "99999"));
	g_assert_nonnull(strstr(text, "player: \"B\""));
	g_assert_nonnull(strstr(text, "[0, 100]"));
}

/* the middle of district @i of a town of two by two */
static void
district(
	World *w,
	guint  i,
	gint  *x,
	gint  *z
){
	gint side = w->half / 2;

	*x = w->cx - w->half + side + (gint)(i % 2) * w->half;
	*z = w->cz - w->half + side + (gint)(i / 2) * w->half;
}

/* starts the world over with the north-west held by @holder */
static void
hold(
	World       *w,
	const gchar *holder,
	gint        *x,
	gint        *z
){
	g_autofree gchar *path = g_build_filename(w->dir, "territory.yaml", NULL);
	g_autofree gchar *text = NULL;

	stop(w);
	district(w, 0, x, z);
	text = g_strdup_printf("districts:\n  - [%d, %d, %s, 0]\n  - 3\n  - [1, 2]\n  - [5, 5, \"a: b\", 0]\n", *x, *z, holder);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
	start(w);
	commandf(w, "/time set 5000");
	commandf(w, "/tp %d %d %d", *x, w->ground + 20, *z);
}

/* the first person of a kind about, 0: none */
static guint
one_of(
	World       *w,
	const gchar *kind
){
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	g_hash_table_iter_init(&iter, w->bot->entity_extra);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		const gchar *people = NULL;

		if (g_hash_table_contains(w->bot->entities, k) && g_variant_lookup(v, "people", "&s", &people) && g_strcmp0(people, kind) == 0)
			return GPOINTER_TO_UINT(k);
	}
	return 0;
}

/* 6. bandits hold a district: kill the last of them, and it is the town's again, on disk too */
static void
test_freed(
	World         *w,
	gconstpointer  data
){
	g_autofree gchar *path = g_build_filename(w->dir, "territory.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *row = NULL;
	gint x;
	gint z;
	guint i;

	(void)data;
	hold(w, "bandits", &x, &z);
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "held by the Bandits"));
	WAIT_LONG(w->bot, one_of(w, "bandit") != 0, 40);
	for (i = 0; i < 900 && !bot_chat_contains(w->bot, "has freed this ground"); i++)
	{
		guint id = one_of(w, "bandit");
		gdouble *at = (id != 0) ? g_hash_table_lookup(w->bot->entity_pos, GUINT_TO_POINTER(id)) : NULL;

		if (at != NULL)
		{
			if (i % 3 == 0)
				commandf(w, "/tp %.1f %.1f %.1f", at[0], at[1], at[2]);
			bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_ATTACK, "(u)", id));
		}
		bot_pump(w->bot, 60);
	}
	g_assert_true(bot_chat_contains(w->bot, "has freed this ground of the Bandits"));
	g_ptr_array_set_size(w->bot->chat, 0);
	commandf(w, "/town");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "north-west Villagers"));
	commandf(w, "/save");
	bot_pump(w->bot, 500);
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	row = g_strdup_printf("- [%d, %d, villagers, 0]", x, z);
	g_assert_nonnull(strstr(text, row));
	g_assert_null(strstr(text, "a: b"));
}

/* 7. the bandits come by day: a fight, and one side is left */
static void
test_fight(
	World         *w,
	gconstpointer  data
){
	gint x;
	gint z;

	(void)data;
	hold(w, "villagers", &x, &z);
	WAIT_LONG(w->bot, one_of(w, "villager_guard") != 0, 40);
	commandf(w, "/town attack bandits");
	WAIT_LONG(w->bot, bot_chat_contains(w->bot, "are attacking the Villagers in the north-west of town"), 30);
	WAIT_LONG(w->bot, bot_chat_contains(w->bot, "have been driven off") || bot_chat_contains(w->bot, "have taken this ground"), 100);
}

/* 7b. a resident who sees one of the dead calls the guards, who come by the
 * streets (0.97): they knew only what they saw themselves, and the dead went
 * about the stalls while both stood a street away */
static void
test_alarm(
	World         *w,
	gconstpointer  data
){
	guint round;

	(void)data;
	commandf(w, "/gamemode creative");
	commandf(w, "/time set 5000");
	commandf(w, "/tp %d %d %d", w->cx, w->ground + 25, w->cz);
	WAIT_LONG(w->bot, one_of(w, "villager_guard") != 0 && bot_count_kind(w->bot, "human") >= 8, 60);
	for (round = 0; round < 2; round++)
	{
		GHashTableIter iter;
		gpointer k;
		gpointer v;
		gdouble best = 0.0;
		gdouble at[3] = { 0.0, 0.0, 0.0 };

		bot_pump(w->bot, 2000);
		/* beside whoever is farthest from every guard */
		g_hash_table_iter_init(&iter, w->bot->entity_extra);
		while (g_hash_table_iter_next(&iter, &k, &v))
		{
			const gchar *people = NULL;
			gdouble *pos = g_hash_table_lookup(w->bot->entity_pos, k);
			gdouble near = 1000.0;
			GHashTableIter other;
			gpointer k2;
			gpointer v2;

			if (!g_hash_table_contains(w->bot->entities, k) || pos == NULL || !g_variant_lookup(v, "people", "&s", &people) ||
			    g_strcmp0(people, "villager_guard") == 0)
				continue;
			g_hash_table_iter_init(&other, w->bot->entity_extra);
			while (g_hash_table_iter_next(&other, &k2, &v2))
			{
				gdouble *g = g_hash_table_lookup(w->bot->entity_pos, k2);

				people = NULL;
				if (g_hash_table_contains(w->bot->entities, k2) && g != NULL && g_variant_lookup(v2, "people", "&s", &people) &&
				    g_strcmp0(people, "villager_guard") == 0)
					near = MIN(near, hypot(g[0] - pos[0], g[2] - pos[2]));
			}
			if (near < 1000.0 && near > best)
			{
				best = near;
				memcpy(at, pos, sizeof at);
			}
		}
		g_assert_cmpfloat(best, >, 0.0);
		g_test_message("round %u: %.0f blocks from a guard", round, best);
		commandf(w, "/summon zombie %.1f %.1f %.1f", at[0] + 1.5, at[1] + 0.2, at[2]);
		BOT_WAIT(w->bot, bot_count_kind(w->bot, "zombie") >= 1);
		{
			gint64 from = g_get_monotonic_time();

			/* (the longest way there is a hundred blocks of street) */
			WAIT_LONG(w->bot, bot_count_kind(w->bot, "zombie") == 0, 100);
			g_test_message("%.0f s", (gdouble)(g_get_monotonic_time() - from) / G_USEC_PER_SEC);
		}
	}
}

/* 7c. two of the dead at two ends of the village at once: both are seen to
 * (0.97): the guards are not called back and forth between them */
static void
test_two_alarms(
	World         *w,
	gconstpointer  data
){
	gdouble ends[2][3];
	guint round;

	(void)data;
	commandf(w, "/gamemode creative");
	commandf(w, "/time set 5000");
	commandf(w, "/tp %d %d %d", w->cx, w->ground + 25, w->cz);
	WAIT_LONG(w->bot, one_of(w, "villager_guard") != 0 && bot_count_kind(w->bot, "human") >= 8, 60);
	bot_pump(w->bot, 2000);
	/* the two residents farthest from each other */
	{
		GHashTableIter iter;
		GHashTableIter other;
		gpointer k;
		gpointer v;
		gpointer k2;
		gpointer v2;
		gdouble best = -1.0;

		g_hash_table_iter_init(&iter, w->bot->entity_pos);
		while (g_hash_table_iter_next(&iter, &k, &v))
		{
			if (g_strcmp0(g_hash_table_lookup(w->bot->entities, k), "human") != 0)
				continue;
			g_hash_table_iter_init(&other, w->bot->entity_pos);
			while (g_hash_table_iter_next(&other, &k2, &v2))
			{
				gdouble *a = v;
				gdouble *b = v2;
				gdouble d = hypot(a[0] - b[0], a[2] - b[2]);

				if (g_strcmp0(g_hash_table_lookup(w->bot->entities, k2), "human") != 0 || d <= best)
					continue;
				best = d;
				memcpy(ends[0], a, sizeof ends[0]);
				memcpy(ends[1], b, sizeof ends[1]);
			}
		}
		g_test_message("%.0f blocks apart", best);
		g_assert_cmpfloat(best, >, 20.0);
	}
	for (round = 0; round < 2; round++)
		commandf(w, "/summon zombie %.1f %.1f %.1f", ends[round][0] + 1.5, ends[round][1] + 0.2, ends[round][2]);
	BOT_WAIT(w->bot, bot_count_kind(w->bot, "zombie") == 2);
	WAIT_LONG(w->bot, bot_count_kind(w->bot, "zombie") == 0, 140);
}

/* where everyone first sets foot is left in peace, whoever holds it: a
 * patrol there killed people within seconds of joining */
static void
test_doorstep(
	World         *w,
	gconstpointer  data
){
	g_autoptr(CraftLevelInfo) level = NULL;
	g_autofree gchar *path = g_build_filename(w->dir, "level.yaml", NULL);
	g_autoptr(GError) error = NULL;
	gint x;
	gint z;
	guint i;

	(void)data;
	/* the world's spawn just outside the district the bandits hold */
	stop(w);
	level = craft_level_info_load(path, &error);
	g_assert_no_error(error);
	district(w, 0, &x, &z);
	level->spawn[0] = x;
	level->spawn[1] = w->ground + 1;
	level->spawn[2] = z - 110;
	g_assert_true(craft_level_info_save(level, path, &error));
	g_assert_no_error(error);
	start(w);
	hold(w, "bandits", &x, &z);
	for (i = 0; i < 12; i++)
	{
		bot_pump(w->bot, 1000);
		g_assert_cmpuint(one_of(w, "bandit"), ==, 0);
	}
	/* (0.97) nor is anybody welcomed with whose ground it would be */
	g_assert_false(bot_chat_contains(w->bot, "held by the Bandits"));
}

/* 8. a year of fights nobody saw: some ground changes hands, a player's never */
static void
test_owned(
	World         *w,
	gconstpointer  data
){
	guint changed = 0;
	gint x;
	gint z;
	guint i;

	(void)data;
	hold(w, "bandits", &x, &z);
	commandf(w, "/claim admin %d %d %d %d", x - 3, z - 3, x + 3, z + 3);
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "laim"));
	bot_pump(w->bot, 500);
	for (i = 0; i < 12; i++)
	{
		commandf(w, "/time add %d", 30 * 24000);
		bot_pump(w->bot, 1500);
		g_ptr_array_set_size(w->bot->chat, 0);
		commandf(w, "/town");
		BOT_WAIT(w->bot, bot_chat_contains(w->bot, "north-west "));
		g_assert_true(bot_chat_contains(w->bot, "north-west Bandits"));
		changed += bot_chat_contains(w->bot, "north-east Bandits") || bot_chat_contains(w->bot, "south-east Bandits") ||
		           bot_chat_contains(w->bot, "south-west Bandits");
	}
	g_assert_cmpuint(changed, >, 0);
}

/* how many of the street lights the player has seen are lit; @all: how many there are */
static guint
lit_lamps(
	World *w,
	guint *all
){
	guint16 lamp = lrg_voxel_block_registry_lookup(w->reg, "street_light");
	guint lit = 0;
	gint x;
	gint y;
	gint z;

	*all = 0;
	for (x = w->cx - 40; x <= w->cx + 40; x++)
		for (z = w->cz - 40; z <= w->cz + 40; z++)
			for (y = w->ground + 2; y <= w->ground + 5; y++)
				if (bot_block(w->bot, x, y, z) == (gint)lamp)
				{
					(*all)++;
					lit += (bot_state(w->bot, x, y, z) & 1) != 0;
				}
	return lit;
}

/* 9. the town's street lights: on in the evening, off by day */
static void
test_lamps(
	World         *w,
	gconstpointer  data
){
	guint all = 0;

	(void)data;
	commandf(w, "/time set 6000");
	commandf(w, "/tp %d %d %d", w->cx, w->ground + 14, w->cz);
	WAIT_LONG(w->bot, (lit_lamps(w, &all), all > 4), 40);
	bot_pump(w->bot, 3000);
	g_assert_cmpuint(lit_lamps(w, &all), ==, 0);
	commandf(w, "/time set 14000");
	WAIT_LONG(w->bot, lit_lamps(w, &all) == all, 30);
	commandf(w, "/time set 1000");
	WAIT_LONG(w->bot, lit_lamps(w, &all) == 0, 30);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/residents/day", World, NULL, setup, test_day, teardown);
	g_test_add("/residents/leave", World, NULL, setup, test_leave, teardown);
	g_test_add("/residents/shop", World, NULL, setup, test_shop, teardown);
	g_test_add("/residents/memory", World, NULL, setup, test_memory, teardown);
	g_test_add("/residents/damaged", World, NULL, setup, test_damaged, teardown);
	g_test_add("/residents/doorstep", World, "town", setup, test_doorstep, teardown);
	g_test_add("/residents/freed", World, "town", setup, test_freed, teardown);
	g_test_add("/residents/fight", World, "town", setup, test_fight, teardown);
	g_test_add("/residents/alarm", World, "village", setup, test_alarm, teardown);
	g_test_add("/residents/two-alarms", World, "village", setup, test_two_alarms, teardown);
	g_test_add("/residents/owned", World, "town", setup, test_owned, teardown);
	g_test_add("/residents/lamps", World, NULL, setup, test_lamps, teardown);
	return g_test_run();
}
