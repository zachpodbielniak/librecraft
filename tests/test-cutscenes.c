/* test-cutscenes.c - the scenes' files, and whom the server tells of what (0.89)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 *   /cutscenes/files        every scene of the game loads, and is safe to play
 *   /cutscenes/refused      what is wrong with a file is said, and where
 *   /cutscenes/place        an anchor's sides: a blast door faces outwards
 *   /cutscenes/who          those who take part, are near and watch; nobody else
 *   /cutscenes/danger       not in danger; danger ends it
 *   /cutscenes/datacenter   once, when enough of it runs
 *   /cutscenes/command      /cutscene is an operator's
 *
 * What each event does is where the event is: test-survival (rockets, the
 * Colossus), test-train-sites (blast doors), test-crossing (landers).
 * tests/client/test-cutscenes.c plays them.
 */
#include "librecraft.h"
#include <glib/gstdio.h>
#include "server/craft-server-private.h"
#include "craft-test-bot.h"

#include <math.h>
#include <string.h>

typedef struct
{
	gchar                 *dir;
	CraftConfig           *config;
	CraftServer           *server;
	CraftItemRegistry     *items;
	LrgVoxelBlockRegistry *blocks;
	Bot                   *bot;
	gint                   x;
	gint                   z;
} World;

#define BLOCK(name) lrg_voxel_block_registry_lookup(w->blocks, (name))
#define ITEM(name)  craft_item_registry_lookup(w->items, (name))

/* ── the files ─────────────────────────────────────────────────────────── */

/* what the server names, and what each is about */
static const struct { const gchar *name; gboolean entity; gboolean once; gdouble most; } told[] = {
	{ "rocket_launch", TRUE, FALSE, 12.0 }, { "crew_launch", TRUE, FALSE, 11.5 }, { "mars_landing", TRUE, FALSE, 15.0 },
	{ "mars_touchdown", TRUE, FALSE, 10.0 }, { "blast_door", FALSE, FALSE, 10.0 }, { "colossus", TRUE, FALSE, 4.5 },
	{ "datacenter", FALSE, TRUE, 10.0 }
};

static void
test_files(void)
{
	g_autofree gchar *dir = g_build_filename(craft_get_data_dir(), "cutscenes", NULL);
	g_autoptr(GHashTable) table = craft_cutscene_table_new();
	g_autoptr(GPtrArray) problems = g_ptr_array_new_with_free_func(g_free);
	guint n = craft_cutscene_load_dir(table, dir, problems);
	guint i;
	guint k;
	guint t;

	for (i = 0; i < problems->len; i++)
		g_test_message("%s", (const gchar *)g_ptr_array_index(problems, i));
	g_assert_cmpuint(problems->len, ==, 0);
	g_assert_cmpuint(n, ==, G_N_ELEMENTS(told));
	for (i = 0; i < G_N_ELEMENTS(told); i++)
	{
		const CraftCutscene *s = g_hash_table_lookup(table, told[i].name);

		g_test_message("%s", told[i].name);
		g_assert_nonnull(s);
		g_assert_cmpint(s->needs_entity, ==, told[i].entity);
		g_assert_cmpint(s->once, ==, told[i].once);
		/* a crew waits 12 seconds at most; the Colossus moves after 4.5 */
		g_assert_cmpfloat(s->seconds, <=, told[i].most);
		g_assert_cmpfloat(s->seconds, >, 3.0);
		for (k = 0; k < s->n_shots; k++)
		{
			/* a simpler way for where the best has no room */
			g_assert_cmpuint(s->shots[k].n_tries, >=, 2);
			for (t = 0; t < s->shots[k].n_tries; t++)
				g_assert_cmpuint(s->shots[k].tries[t].n_points, >=, 1);
		}
	}
}

#define SHOT "shots: [ { seconds: 2, path: [0, 1, 3] } ]\n"

static void
test_refused(void)
{
	static const struct { const gchar *text; const gchar *says; } bad[] = {
		{ "", "it is no mapping" },
		{ "[1, 2]", "it is no mapping" },
		{ "title: [", "cutscene t: " },
		{ "title: x", "it has no shots" },
		{ "shots: 3", "shots wants a list" },
		{ "shots: [ 3 ]", "number 1 is no mapping" },
		{ SHOT "leterbox: 2", "there is no \"leterbox\" (known: title" },
		{ SHOT "letterbox: 0.5", "higher than wide" },
		{ SHOT "letterbox: wide", "letterbox wants a number" },
		{ SHOT "about: me", "about wants place or entity" },
		{ SHOT "once: maybe", "once wants true or false" },
		{ SHOT "open: [1, 2]", "open wants 3 to 3 numbers, not 2" },
		{ SHOT "open: [0, 1, 3]", "more than 2 blocks beside" },
		{ SHOT "nearer: [1, 2]", "2 is not within 0.1 and 1" },
		{ SHOT "lights: [3, 1]", "end before they begin" },
		{ "shots: [ { path: [0, 1, 3] } ]", "shot 1: seconds is missing" },
		{ "shots: [ { seconds: 2, path: [0, 1] } ]", "shot 1: path: place 1 is not [right, up, ahead]" },
		{ "shots: [ { seconds: 2, path: [0, x, 1] } ]", "shot 1: path: place 1 is not three numbers" },
		{ "shots: [ { seconds: 2, path: [0, 1, 60] } ]", "more than 40 blocks away" },
		{ "shots: [ { seconds: 2 } ]", "either a path, or ways" },
		{ "shots: [ { seconds: 2, path: [0, 1, 1], ways: [ { path: [0, 1, 2] } ] } ]", "either a path, or ways" },
		{ "shots: [ { seconds: 2, path: [0, 1, 1], speed: 3 } ]", "shot 1: there is no \"speed\"" },
		{ "shots: [ { seconds: 2, ways: [ { path: [0, 1, 1] }, { path: [0, 1, 1], fov: 200 } ] } ]", "shot 1, way 2: fov: 200 is not within" },
		{ "shots: [ { seconds: 2, path: [0, 1, 1], ease: gently } ]", "there is no ease \"gently\"" },
		{ "shots: [ { seconds: 2, path: [0, 1, 1], look: [0, 1, 1], look_entity: [0, 1, 1] } ]", "do not go together" },
		{ "shots: [ { seconds: 2, path: [0, 1, 1], follow: 0.5 } ]", "follow goes with look_entity" },
		{ "shots: [ { seconds: 20, path: [0, 1, 1] }, { seconds: 20, path: [0, 1, 1] } ]", "40 seconds are too long" },
		{ SHOT "subtitles: [ { at: 1 } ]", "subtitle 1: text wants" },
		{ SHOT "subtitles: [ { at: 9, text: hello } ]", "subtitle 1: at 9 is after the end (2)" },
		{ SHOT "sounds: [ { at: 1, name: fanfare } ]", "sound 1: there is no sound \"fanfare\"" },
		{ SHOT "sounds: [ { at: 1, name: ../alarm } ]", "there is no sound" }
	};
	static const gchar *const names[] = { "", "Big", "a b", "../x" };
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftCutscene) good = NULL;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(bad); i++)
	{
		g_autoptr(GError) why = NULL;

		g_test_message("%s", bad[i].text);
		g_assert_null(craft_cutscene_parse("t", bad[i].text, &why));
		g_assert_error(why, CRAFT_ERROR, CRAFT_ERROR_CONFIG);
		g_test_message("  %s", why->message);
		g_assert_true(g_str_has_prefix(why->message, "cutscene t: "));
		g_assert_nonnull(strstr(why->message, bad[i].says));
	}
	/* (0.93) too many ways to try before it begins: 24 ways, 16 of nearer, 16 turns, both hands */
	{
		g_autoptr(GString) text = g_string_new("nearer: [");
		g_autoptr(GError) why = NULL;

		for (i = 0; i < 16; i++)
			g_string_append(text, i > 0 ? ", 0.5" : "0.5");
		g_string_append(text, "]\nturns: [");
		for (i = 0; i < 16; i++)
			g_string_append(text, i > 0 ? ", 5" : "5");
		g_string_append(text, "]\nshots: [ { seconds: 2, ways: [ ");
		for (i = 0; i < 12; i++)
			g_string_append(text, i > 0 ? ", { path: [0, 1, 1] }" : "{ path: [0, 1, 1] }");
		g_string_append(text, " ] } ]\n");
		g_assert_null(craft_cutscene_parse("t", text->str, &why));
		g_test_message("%s", why->message);
		g_assert_nonnull(strstr(why->message, "ways to film it are too many"));
	}
	/* no file at all: a folder; one that could be read for ever is refused alike */
	{
		g_autoptr(GError) why = NULL;
		g_autofree gchar *dir = g_dir_make_tmp("craft-scene-XXXXXX.yaml", NULL);

		g_assert_null(craft_cutscene_load(dir, &why));
		g_assert_nonnull(strstr(why->message, "it is no file"));
		g_rmdir(dir);
	}
	for (i = 0; i < G_N_ELEMENTS(names); i++)
	{
		g_autoptr(GError) why = NULL;

		g_assert_null(craft_cutscene_parse(names[i], SHOT, &why));
		g_assert_nonnull(strstr(why->message, "a name is"));
	}
	/* and the least there can be */
	good = craft_cutscene_parse("t", SHOT "sounds: [ { at: 1, name: alarm } ]\n", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(good->n_shots, ==, 1);
	g_assert_cmpfloat(good->seconds, ==, 2.0);
	g_assert_cmpstr(good->sounds[0].name, ==, "alarm");
}

static void
test_place(void)
{
	/* the bunker: 3 thick, 9 wide, in the low end of what it guards */
	static const gint doors[4][6] = { { 73, 1, 28, 75, 8, 36 }, { 165, 1, 28, 167, 8, 36 }, { 28, 1, 73, 36, 8, 75 }, { 28, 1, 165, 36, 8, 167 } };
	static const gint guards[4][6] = { { 66, 0, 20, 174, 14, 44 }, { 66, 0, 20, 174, 14, 44 }, { 20, 0, 66, 44, 14, 174 }, { 20, 0, 66, 44, 14, 174 } };
	static const gdouble feet[4][3] = { { 73.0, 1.0, 32.5 }, { 168.0, 1.0, 32.5 }, { 32.5, 1.0, 73.0 }, { 32.5, 1.0, 168.0 } };
	static const gdouble out[4][2] = { { -1.0, 0.0 }, { 1.0, 0.0 }, { 0.0, -1.0 }, { 0.0, 1.0 } };
	guint i;
	guint k;

	for (i = 0; i < 4; i++)
	{
		gdouble at[3];
		gdouble yaw = craft_cutscenes_door_place(doors[i], guards[i], at) * G_PI / 180.0;

		for (k = 0; k < 3; k++)
			g_assert_cmpfloat(at[k], ==, feet[i][k]);
		g_assert_cmpfloat(fabs(-sin(yaw) - out[i][0]) + fabs(-cos(yaw) - out[i][1]), <, 1e-6);
	}
}

/* ── a world ───────────────────────────────────────────────────────────── */

static void
world_setup(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;

	(void)data;
	w->dir = bot_tmp_dir();
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.generator", "flat", NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 3, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", "survival", NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_monsters", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	craft_config_set_boolean(w->config, "server.weather.enabled", FALSE, NULL);
	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->blocks = craft_blocks_load(NULL, NULL);
	w->items = craft_item_registry_load(w->blocks, NULL, NULL);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0 && w->bot->inv_updates > 0);
	w->x = (gint)floor(w->bot->spawn[0]);
	w->z = (gint)floor(w->bot->spawn[2]);
	BOT_WAIT(w->bot, bot_block(w->bot, w->x + 1, 64, w->z) > 0);
}

static void
world_teardown(
	World         *w,
	gconstpointer  data
){
	(void)data;
	bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_object_unref(w->server);
	g_object_unref(w->config);
	g_object_unref(w->items);
	g_object_unref(w->blocks);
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
	g_autofree gchar *line = NULL;
	va_list args;

	va_start(args, format);
	line = g_strdup_vprintf(format, args);
	va_end(args);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	bot_pump(w->bot, 200);
}

static void
watch(
	Bot   *b,
	guint  state
){
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CUTSCENE_STATE, "(u)", state));
	bot_pump(b, 200);
}

/* a bot at @dx, @dz from the spawn, on the ground */
static Bot *
join_at(
	World       *w,
	const gchar *name,
	gint         dx,
	gint         dz
){
	Bot *b = bot_join(w->server, name);
	guint i;

	BOT_WAIT(b, b->id != 0 && b->inv_updates > 0);
	g_test_message("%s joins at %.1f %.1f %.1f, the world is about %d %d", name, b->spawn[0], b->spawn[1], b->spawn[2], w->x, w->z);
	/* no more than ten blocks at a time: further is no walk */
	for (i = 1; i <= 10; i++)
	{
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 0.5 + (gdouble)dx * i / 10.0, 65.0, w->z + 0.5 + (gdouble)dz * i / 10.0, 0.0, 0.0, TRUE));
		bot_pump(b, 60);
	}
	BOT_WAIT(b, bot_block(b, w->x + dx, 64, w->z + dz) > 0);
	g_assert_cmpuint(b->teleports, ==, 0);
	return b;
}

/* /happen WHO: something nobody made up, on the global tick: no region ticks */
static gchar *
happen(
	CraftServer         *server,
	const gchar         *player,
	const gchar * const *args,
	gpointer             data
){
	const World *w = data;
	const gdouble at[3] = { w->x + 4.5, 65.0, w->z + 0.5 };
	CraftSession *s = craft_server_find_session(server, player);
	const gchar *who = args[0];

	return g_strdup_printf("told %u", craft_cutscenes_tell(server, s->region, "blast_door", 0, at, NAN, who, NULL));
}

/* /tea: as a mod does it */
static gchar *
tea(
	CraftServer         *server,
	const gchar         *player,
	const gchar * const *args,
	gpointer             data
){
	const World *w = data;
	const gdouble at[3] = { w->x + 3.5, 65.0, w->z + 0.5 };

	(void)args;
	g_assert_false(craft_server_play_cutscene(server, "Nobody", "tea_time", 0, at, 90.0));
	return g_strdup(craft_server_play_cutscene(server, player, "tea_time", 0, at, 90.0) ? "tea" : "no tea");
}

/* ── whom ──────────────────────────────────────────────────────────────── */

static void
test_who(
	World         *w,
	gconstpointer  data
){
	Bot *ann = join_at(w, "Ann", 2, 2);     /* in Hero's party */
	Bot *bob = join_at(w, "Bob", -2, 2);    /* a stranger */
	Bot *cid = join_at(w, "Cid", 2, -2);    /* in the party, but does not watch */
	Bot *far = join_at(w, "Fay", 0, 60);    /* in the party, far away */
	Bot *all[4];
	guint i;

	(void)data;
	all[0] = ann;
	all[1] = bob;
	all[2] = cid;
	all[3] = far;
	craft_server_add_command(w->server, "happen", NULL, happen, w, NULL);
	watch(w->bot, CRAFT_CUTSCENE_STATE_ON);
	watch(ann, CRAFT_CUTSCENE_STATE_ON);
	watch(bob, CRAFT_CUTSCENE_STATE_ON);
	watch(far, CRAFT_CUTSCENE_STATE_ON);
	/* a number that is none changes nothing */
	watch(ann, 77);
	command(w, "/party invite Ann");
	command(w, "/party invite Cid");
	command(w, "/party invite Fay");
	for (i = 0; i < 4; i++)
		if (all[i] != bob)
		{
			bot_send(all[i], craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/party join"));
			BOT_WAIT(all[i], all[i]->party_in);
		}

	command(w, "/happen Hero");
	BOT_WAIT(w->bot, bot_chat_contains(w->bot, "told 2"));
	BOT_WAIT(w->bot, w->bot->scenes == 1);
	BOT_WAIT(ann, ann->scenes == 1);
	for (i = 1; i < 4; i++)
	{
		bot_pump(all[i], 300);
		g_assert_cmpuint(all[i]->scenes, ==, 0);
	}
	/* a place without a front faces whoever looks */
	{
		gdouble yaw = ann->scene_at[3] * G_PI / 180.0;
		gdouble dx = w->x + 2.5 - ann->scene_at[0];
		gdouble dz = w->z + 2.5 - ann->scene_at[2];

		g_assert_cmpfloat(fabs(-sin(yaw) - dx / hypot(dx, dz)) + fabs(-cos(yaw) - dz / hypot(dx, dz)), <, 0.05);
	}
	/* nobody's doing is everybody's */
	command(w, "/happen");
	BOT_WAIT(bob, bob->scenes == 1);
	/* and off is off */
	watch(ann, CRAFT_CUTSCENE_STATE_OFF);
	i = ann->scenes;
	command(w, "/happen Hero");
	bot_pump(ann, 500);
	g_assert_cmpuint(ann->scenes, ==, i);
	for (i = 0; i < 4; i++)
		bot_free(all[i]);
}

/* ── danger ────────────────────────────────────────────────────────────── */

static void
test_danger(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint n;

	(void)data;
	craft_server_add_command(w->server, "happen", NULL, happen, w, NULL);
	watch(b, CRAFT_CUTSCENE_STATE_ON);
	command(w, "/time set 14000");
	/* 1. something hunts them: a wall between does not count as far off */
	command(w, "/summon zombie %d 65 %d", w->x + 9, w->z);
	BOT_WAIT(b, bot_count_kind(b, "zombie") == 1);
	command(w, "/happen Hero");
	BOT_WAIT(b, bot_chat_contains(b, "told 0"));
	g_assert_cmpuint(b->scenes, ==, 0);
	/* gone (nobody is hunted on peaceful), but it may have hit them */
	command(w, "/difficulty peaceful");
	BOT_WAIT(b, bot_count_kind(b, "zombie") == 0);
	command(w, "/difficulty normal");
	command(w, "/heal");
	bot_pump(b, 5500);
	g_ptr_array_set_size(b->chat, 0);
	command(w, "/happen Hero");
	BOT_WAIT(b, bot_chat_contains(b, "told 1"));
	g_assert_cmpuint(b->scenes, ==, 1);
	/* 2. one comes while they watch: it is called off, once */
	g_assert_cmpuint(b->scene_stops, ==, 0);
	command(w, "/summon zombie %d 65 %d", w->x + 9, w->z);
	BOT_WAIT(b, b->scene_stops == 1);
	bot_pump(b, 800);
	g_assert_cmpuint(b->scene_stops, ==, 1);
	command(w, "/difficulty peaceful");
	/* 3. a tame creature is no danger */
	command(w, "/difficulty normal");
	command(w, "/summon cow %d 65 %d", w->x + 3, w->z);
	bot_pump(b, 5500);
	n = b->scenes;
	command(w, "/heal");
	command(w, "/happen Hero");
	BOT_WAIT(b, b->scenes == n + 1);
	/* 4. creative players are in none */
	command(w, "/gamemode creative");
	command(w, "/summon zombie %d 65 %d", w->x + 5, w->z);
	bot_pump(b, 800);
	command(w, "/happen Hero");
	BOT_WAIT(b, b->scenes == n + 2);
	g_assert_cmpuint(b->scene_stops, ==, 1);
	/* 5. an open window is one's own business */
	command(w, "/fill %d 65 %d %d 65 %d chest", w->x + 2, w->z, w->x + 2, w->z);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", w->x + 2, 65, w->z));
	BOT_WAIT(b, g_strcmp0(b->container_kind, "chest") == 0);
	command(w, "/happen Hero");
	bot_pump(b, 500);
	g_assert_cmpuint(b->scenes, ==, n + 2);
}

/* ── a datacenter ──────────────────────────────────────────────────────── */

/* takes @name in hand (an operator's gift when there is none) */
static void
hold(
	World       *w,
	const gchar *name
){
	guint i;

	if (bot_count(w->bot, ITEM(name)) == 0)
	{
		command(w, "/give Hero %s 8", name);
		BOT_WAIT(w->bot, bot_count(w->bot, ITEM(name)) > 0);
	}
	for (i = 0; i < 9 && w->bot->inv[i].item != ITEM(name); i++)
		;
	g_assert_cmpuint(i, <, 9);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", i));
	bot_pump(w->bot, 100);
}

static void
place(
	World       *w,
	const gchar *name,
	gint         dx,
	gint         dz
){
	hold(w, name);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", w->x + dx, 65, w->z + dz, BLOCK(name)));
	BOT_WAIT(w->bot, bot_block(w->bot, w->x + dx, 65, w->z + dz) == (gint)BLOCK(name));
}

static void
server_into(
	World *w,
	gint   dx,
	guint  unit
){
	hold(w, "server_cpu_1");
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_RACK_USE, "(iiiyb)", w->x + dx, 65, w->z + 3, (guchar)unit, FALSE));
	bot_pump(w->bot, 200);
}

static void
test_datacenter(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	guint i;

	(void)data;
	watch(b, CRAFT_CUTSCENE_STATE_ON);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 0.5, 65.0, w->z + 0.5, 180.0, 0.0, TRUE));
	/* two racks and the controller, a wire behind them, a generator each */
	place(w, "rack_full", 0, 3);
	place(w, "rack_full", 1, 3);
	place(w, "site_controller", 2, 3);
	command(w, "/fill %d 65 %d %d 65 %d cable", w->x, w->z + 4, w->x + 2, w->z + 4);
	command(w, "/fill %d 65 %d %d 65 %d small_generator", w->x, w->z + 5, w->x + 2, w->z + 5);
	for (i = 0; i < 3; i++)
		command(w, "/put %d 65 %d gasoline_canister 16", w->x + (gint)i, w->z + 5);
	/* it runs, but there is next to nothing in it */
	server_into(w, 0, 0);
	server_into(w, 1, 0);
	bot_pump(b, 4000);
	g_assert_cmpuint(b->scenes, ==, 0);
	/* the third */
	server_into(w, 1, 6);
	BOT_WAIT(b, b->scenes == 1);
	g_assert_cmpstr(b->scene, ==, "datacenter");
	/* before the racks, not in them, and it looks the way their fronts do */
	g_assert_cmpfloat(fabs(b->scene_at[0] - (w->x + 1.0)), <, 0.6);
	g_assert_cmpfloat(b->scene_at[1], ==, 65.0);
	g_assert_cmpfloat(fabs(fabs(b->scene_at[2] - (w->z + 3.5)) - 0.55), <, 0.01);
	g_assert_cmpfloat(fabs(sin(b->scene_at[3] * G_PI / 180.0)), <, 1e-6);
	/* once: not for another server, and not when the lights went out between */
	server_into(w, 0, 6);
	command(w, "/fill %d 65 %d %d 65 %d air", w->x, w->z + 4, w->x + 2, w->z + 4);
	bot_pump(b, 2500);
	command(w, "/fill %d 65 %d %d 65 %d cable", w->x, w->z + 4, w->x + 2, w->z + 4);
	bot_pump(b, 4000);
	g_assert_cmpuint(b->scenes, ==, 1);
	/* asked for, looking at it: the racks again, and not the controller */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 2.5, 65.0, w->z + 0.5, 180.0, 0.0, TRUE));
	command(w, "/cutscene datacenter");
	BOT_WAIT(b, b->scenes == 2 && b->scene_asked);
	g_assert_cmpfloat(fabs(b->scene_at[0] - (w->x + 1.0)), <, 0.6);
}

/* ── the command ───────────────────────────────────────────────────────── */

static void
test_command(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	Bot *ann;

	(void)data;
	command(w, "/cutscene colossus");
	BOT_WAIT(b, bot_chat_contains(b, "switched off"));
	watch(b, CRAFT_CUTSCENE_STATE_ON);
	command(w, "/cutscene ../../etc");
	BOT_WAIT(b, bot_chat_contains(b, "a name is made of"));
	/* the sky is about nothing */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 0.5, 65.0, w->z + 0.5, 0.0, 80.0, TRUE));
	command(w, "/cutscene colossus");
	BOT_WAIT(b, bot_chat_contains(b, "look at what it is about"));
	g_assert_cmpuint(b->scenes, ==, 0);
	/* the ground is a block, and a cow is a cow */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 0.5, 65.0, w->z + 0.5, 0.0, -45.0, TRUE));
	command(w, "/cutscene blast_door");
	BOT_WAIT(b, b->scenes == 1);
	g_assert_true(b->scene_asked);
	g_assert_cmpuint(b->scene_entity, ==, 0);
	g_assert_cmpfloat(b->scene_at[1], ==, 64.0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 0.5, 65.0, w->z + 0.5, 0.0, 0.0, TRUE));
	command(w, "/summon cow %d 65 %d", w->x, w->z - 5);
	BOT_WAIT(b, bot_count_kind(b, "cow") == 1);
	command(w, "/cutscene colossus");
	BOT_WAIT(b, b->scenes == 2);
	g_assert_cmpstr(g_hash_table_lookup(b->entities, GUINT_TO_POINTER(b->scene_entity)), ==, "cow");
	/* a mod's own */
	craft_server_add_command(w->server, "tea", NULL, tea, w, NULL);
	command(w, "/tea");
	BOT_WAIT(b, bot_chat_contains(b, "tea"));
	g_assert_cmpstr(b->scene, ==, "tea_time");
	g_assert_cmpfloat(b->scene_at[3], ==, 90.0);
	g_assert_false(b->scene_asked);
	/* only an operator's */
	ann = join_at(w, "Ann", 1, 1);
	watch(ann, CRAFT_CUTSCENE_STATE_ON);
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 1.5, 65.0, w->z + 1.5, 0.0, -45.0, TRUE));
	bot_send(ann, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/cutscene blast_door"));
	bot_pump(ann, 800);
	g_assert_cmpuint(ann->scenes, ==, 0);
	bot_free(ann);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/cutscenes/files", test_files);
	g_test_add_func("/cutscenes/refused", test_refused);
	g_test_add_func("/cutscenes/place", test_place);
	g_test_add("/cutscenes/who", World, NULL, world_setup, test_who, world_teardown);
	g_test_add("/cutscenes/danger", World, NULL, world_setup, test_danger, world_teardown);
	g_test_add("/cutscenes/datacenter", World, NULL, world_setup, test_datacenter, world_teardown);
	g_test_add("/cutscenes/command", World, NULL, world_setup, test_command, world_teardown);
	return g_test_run();
}
