/* test-modes.c - world modes (0.54): mode files and `extends:`, the
 * schema's checks, classes and mob kinds registered by code, the game's
 * own modes, and a server running modes: the intro and kit, death rules,
 * respawning, can_build, spawn tables, signals, /mode, claims switched off;
 * thirst and warmth (the arithmetic and on a server)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "craft-test-bot.h"
#include "server/craft-server-private.h"

#include <math.h>
#include <string.h>

static void
write_file(
	const gchar *dir,
	const gchar *name,
	const gchar *text
){
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	g_autofree gchar *parent = g_path_get_dirname(path);

	g_assert_cmpint(g_mkdir_with_parents(parent, 0755), ==, 0);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

/* ── the table ───────────────────────────────────────────────────────── */

/* a child changes only what it names: mappings merge, plain values and lists replace */
static void
test_extends(void)
{
	g_autoptr(CraftWorldModeTable) t = craft_world_mode_table_new();
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftWorldModeSettings) base = NULL;
	g_autoptr(CraftWorldModeSettings) child = NULL;
	g_autoptr(CraftWorldModeSettings) grand = NULL;
	g_auto(GStrv) names = NULL;

	g_assert_true(craft_world_mode_table_add_data(t, "base",
		"label: Base\ndescription: the base\n"
		"world: { generator: flat }\n"
		"needs: { food: true, water: false, warmth: false, water_rate: 2 }\n"
		"death: { rule: drop, respawn_kit: { bread: 2, stick: 1 } }\n"
		"factions: [a, b]\n"
		"loot: { house: house }\n"
		"custom: { mine: { depth: 3 }, other: 1 }\n", &error));
	g_assert_no_error(error);
	g_assert_true(craft_world_mode_table_add_data(t, "child",
		"extends: base\nlabel: Child\n"
		"needs: { water: true }\n"
		"death: { rule: keep }\n"
		"factions: [c]\n"
		"loot: { shop: shop_rich }\n"
		"custom: { mine: { width: 5 } }\n", &error));
	g_assert_true(craft_world_mode_table_add_data(t, "grandchild", "extends: child\ninventory: { system: grid, melee_slot: true }\n", &error));

	base = craft_world_mode_table_resolve(t, "base", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(base->label, ==, "Base");
	g_assert_null(base->extends);
	g_assert_cmpstr(base->generator, ==, "flat");
	g_assert_false(base->need_water);
	g_assert_cmpuint(base->respawn_kit->len, ==, 2);
	g_assert_cmpint(base->death, ==, CRAFT_DEATH_RULE_DROP);

	child = craft_world_mode_table_resolve(t, "child", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(child->label, ==, "Child");
	g_assert_cmpstr(child->extends, ==, "base");
	g_assert_cmpstr(child->description, ==, "the base");    /* inherited */
	g_assert_cmpstr(child->generator, ==, "flat");
	g_assert_true(child->need_water);                       /* its own */
	g_assert_true(child->need_food);                        /* the parent's, merged in */
	g_assert_cmpfloat(child->water_rate, ==, 2.0);
	g_assert_cmpint(child->death, ==, CRAFT_DEATH_RULE_KEEP);
	g_assert_cmpuint(child->respawn_kit->len, ==, 2);       /* death merged: the kit stays */
	g_assert_cmpuint(g_strv_length(child->factions), ==, 1); /* a list replaces */
	g_assert_cmpstr(child->factions[0], ==, "c");
	g_assert_cmpstr(craft_world_mode_settings_get_loot(child, "house"), ==, "house");
	g_assert_cmpstr(craft_world_mode_settings_get_loot(child, "shop"), ==, "shop_rich");
	g_assert_cmpstr(craft_world_mode_settings_get_loot(child, "barn"), ==, "barn");
	/* a mod's own keys merged too */
	g_assert_nonnull(child->custom);
	{
		YamlMapping *mine = yaml_mapping_get_mapping_member(child->custom, "mine");

		g_assert_cmpint(yaml_mapping_get_int_member(mine, "depth"), ==, 3);
		g_assert_cmpint(yaml_mapping_get_int_member(mine, "width"), ==, 5);
		g_assert_true(yaml_mapping_has_member(child->custom, "other"));
	}

	grand = craft_world_mode_table_resolve(t, "grandchild", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(grand->extends, ==, "child");
	g_assert_cmpint(grand->inventory, ==, CRAFT_INVENTORY_SYSTEM_GRID);
	g_assert_true(grand->melee_slot);
	g_assert_cmpint(grand->death, ==, CRAFT_DEATH_RULE_KEEP);
	g_assert_true(grand->need_water);

	names = craft_world_mode_table_list(t);
	g_assert_cmpuint(g_strv_length(names), ==, 3);
}

/* cycles, unknown parents, bad values and names are errors; unknown keys warn */
static void
test_errors(void)
{
	g_autoptr(CraftWorldModeTable) t = craft_world_mode_table_new();
	g_autoptr(GError) error = NULL;
	CraftWorldModeSettings *s;
	static const struct { const gchar *name; const gchar *yaml; const gchar *says; } bad[] = {
		{ "loop-a", "extends: loop-b\n", "cycle" },
		{ "orphan", "extends: nobody\n", "no world mode called" },
		{ "badbool", "needs: { water: perhaps }\n", "true or false" },
		{ "badnum", "needs: { water_rate: 1000 }\n", "a number from" },
		{ "badenum", "inventory: { system: pockets }\n", "one of classic, grid" },
		{ "badbases", "bases: castle\n", "one of none, claims, hideout" },
		{ "badspawn", "spawns: [ { weight: 3 } ]\n", "needs a mob" },
		{ "badtime", "spawns: [ { mob: zombie, time: dusk } ]\n", "day, night or any" },
		{ "badkit", "death: { respawn_kit: [bread] }\n", "a mapping of item: count" }
	};
	guint i;

	g_assert_true(craft_world_mode_table_add_data(t, "loop-b", "extends: loop-a\n", NULL));
	for (i = 0; i < G_N_ELEMENTS(bad); i++)
	{
		g_clear_error(&error);
		g_assert_true(craft_world_mode_table_add_data(t, bad[i].name, bad[i].yaml, &error));
		s = craft_world_mode_table_resolve(t, bad[i].name, &error);
		g_assert_null(s);
		g_assert_nonnull(error);
		g_test_message("%s: %s", bad[i].name, error->message);
		g_assert_nonnull(strstr(error->message, bad[i].says));
	}
	g_clear_error(&error);
	g_assert_null(craft_world_mode_table_resolve(t, "missing", &error));
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT);
	/* names are lowercase, digits, - and _ */
	g_clear_error(&error);
	g_assert_false(craft_world_mode_table_add_data(t, "Bad Name", "label: x\n", &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	g_assert_false(craft_world_mode_table_add_data(t, "list", "- a\n- b\n", &error));
	g_assert_nonnull(error);
	/* a typo is warned about, and the mode still resolves */
	g_clear_error(&error);
	g_assert_true(craft_world_mode_table_add_data(t, "typo", "needs: { watter: true }\nlabell: x\n", &error));
	/* the warnings are structured logs: not fatal here (g_test_expect_message cannot see them) */
	g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
	s = craft_world_mode_table_resolve(t, "typo", &error);
	g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL | G_LOG_LEVEL_WARNING);
	g_assert_no_error(error);
	g_assert_nonnull(s);
	g_assert_false(s->need_water);
	craft_world_mode_settings_unref(s);
}

/* the game's modes: survival as it was, creative-world and wilderness built on it */
static void
test_data_modes(void)
{
	g_autoptr(CraftWorldModeTable) t = craft_world_mode_table_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_build_filename(craft_get_data_dir(), "modes", NULL);
	g_auto(GStrv) names = NULL;
	g_autoptr(CraftWorldModeSettings) survival = NULL;
	g_autoptr(CraftWorldModeSettings) creative = NULL;
	g_autoptr(CraftWorldModeSettings) wild = NULL;
	guint i;

	g_assert_true(craft_world_mode_table_load_dir(t, dir, &error));
	g_assert_no_error(error);
	names = craft_world_mode_table_list(t);
	g_assert_cmpstr(names[0], ==, "survival");
	/* every mode the game ships resolves, with no unknown keys */
	for (i = 0; names[i] != NULL; i++)
	{
		g_autoptr(CraftWorldModeSettings) s = craft_world_mode_table_resolve(t, names[i], &error);

		g_assert_no_error(error);
		g_assert_nonnull(s);
		g_assert_cmpstr(s->name, ==, names[i]);
		g_assert_true(*s->description != '\0');
	}
	survival = craft_world_mode_table_resolve(t, "survival", &error);
	g_assert_cmpstr(survival->generator, ==, "overworld4");
	g_assert_cmpint(survival->inventory, ==, CRAFT_INVENTORY_SYSTEM_CLASSIC);
	g_assert_cmpint(survival->death, ==, CRAFT_DEATH_RULE_DROP);
	g_assert_cmpint(survival->bases, ==, CRAFT_BASE_RULE_CLAIMS);
	g_assert_true(survival->need_food && !survival->need_water && !survival->need_warmth);
	g_assert_true(survival->monsters && survival->animals && survival->research && survival->pollution);
	g_assert_cmpuint(survival->respawn_kit->len, ==, 0);
	creative = craft_world_mode_table_resolve(t, "creative-world", &error);
	g_assert_cmpstr(creative->default_gamemode, ==, "creative");
	g_assert_false(creative->monsters);
	g_assert_true(creative->animals);
	wild = craft_world_mode_table_resolve(t, "wilderness", &error);
	g_assert_true(wild->need_water && wild->need_warmth);
	g_assert_nonnull(wild->intro);
	g_assert_cmpuint(wild->respawn_kit->len, ==, 2);
}

/* ── a class a "mod" registers ───────────────────────────────────────── */

#define TEST_TYPE_STRICT_MODE (test_strict_mode_get_type())
G_DECLARE_FINAL_TYPE(TestStrictMode, test_strict_mode, TEST, STRICT_MODE, CraftWorldMode)

struct _TestStrictMode
{
	CraftWorldMode parent_instance;
};

G_DEFINE_FINAL_TYPE(TestStrictMode, test_strict_mode, CRAFT_TYPE_WORLD_MODE)

/* no TNT may be placed; breaking is fine */
static gboolean
strict_can_build(
	CraftWorldMode   *self,
	CraftModeContext *ctx,
	gint              x,
	gint              y,
	gint              z,
	const gchar      *block,
	gboolean          placing
){
	(void)self;
	(void)x;
	(void)y;
	(void)z;
	g_assert_nonnull(craft_mode_context_get_player(ctx));
	return !(placing && g_strcmp0(block, "tnt") == 0);
}

/* everything is kept, and the player is told why */
static CraftDeathRule
strict_player_died(
	CraftWorldMode   *self,
	CraftModeContext *ctx
){
	g_autofree gchar *line = g_strdup_printf("strict: you died of %s and keep it all",
	                                         craft_mode_context_get_cause(ctx) != NULL ? craft_mode_context_get_cause(ctx) : "?");

	(void)self;
	craft_mode_context_tell(ctx, line);
	return CRAFT_DEATH_RULE_KEEP;
}

static gchar *
strict_describe(
	CraftWorldMode *self
){
	g_autofree gchar *base = CRAFT_WORLD_MODE_CLASS(test_strict_mode_parent_class)->describe(self);

	return g_strdup_printf("%s [strict]", base);
}

static void
test_strict_mode_class_init(
	TestStrictModeClass *klass
){
	CraftWorldModeClass *m = CRAFT_WORLD_MODE_CLASS(klass);

	m->can_build = strict_can_build;
	m->player_died = strict_player_died;
	m->describe = strict_describe;
}

static void
test_strict_mode_init(
	TestStrictMode *self
){
	(void)self;
}

/* a mob kind a "mod" adds: a zombie by another name */
static CraftEntity *
make_walker(
	const gchar *kind,
	gpointer     user_data
){
	g_assert_cmpstr(kind, ==, "test_walker");
	g_assert_true(user_data == GINT_TO_POINTER(7));
	return craft_mob_kind_new("zombie");
}

static void
test_classes_and_kinds(void)
{
	g_autoptr(CraftWorldModeTable) t = craft_world_mode_table_new();
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftWorldModeSettings) s = NULL;
	g_autoptr(CraftWorldMode) mode = NULL;
	g_autoptr(CraftEntity) walker = NULL;
	g_auto(GStrv) kinds = NULL;

	craft_world_mode_register_class("test-strict", TEST_TYPE_STRICT_MODE);
	g_assert_true(craft_world_mode_lookup_class("test-strict") == TEST_TYPE_STRICT_MODE);
	g_assert_true(craft_world_mode_lookup_class("nobody") == G_TYPE_INVALID);
	g_assert_true(craft_world_mode_table_add_data(t, "strict", "class: test-strict\nlabel: Strict\n", NULL));
	g_assert_true(craft_world_mode_table_add_data(t, "ghost", "class: not-registered\n", NULL));
	s = craft_world_mode_table_resolve(t, "strict", &error);
	mode = craft_world_mode_new(s, &error);
	g_assert_no_error(error);
	g_assert_true(TEST_IS_STRICT_MODE(mode));
	g_assert_cmpstr(craft_world_mode_get_name(mode), ==, "strict");
	{
		g_autofree gchar *line = CRAFT_WORLD_MODE_GET_CLASS(mode)->describe(mode);

		g_assert_nonnull(strstr(line, "Strict (strict)"));
		g_assert_nonnull(strstr(line, "[strict]"));
	}
	{
		g_autoptr(CraftWorldModeSettings) g = craft_world_mode_table_resolve(t, "ghost", &error);

		g_assert_null(craft_world_mode_new(g, &error));
		g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_MOD);
		g_clear_error(&error);
	}

	/* mob kinds: the game's, and one a mod adds */
	kinds = craft_mob_kind_list();
	g_assert_true(g_strv_contains((const gchar * const *)kinds, "zombie"));
	g_assert_true(g_strv_contains((const gchar * const *)kinds, "cow"));
	g_assert_null(craft_mob_kind_new("dragon"));
	craft_mob_kind_register("test_walker", make_walker, GINT_TO_POINTER(7));
	walker = craft_mob_kind_new("test_walker");
	g_assert_nonnull(walker);
	g_assert_true(CRAFT_IS_ZOMBIE(walker));
}

/* ── needs: the arithmetic ───────────────────────────────────────────── */

static void
test_needs_math(void)
{
	CraftNeedsWeather w;
	gdouble body;
	guint i;

	memset(&w, 0, sizeof(w));
	/* a mild day, dressed for nothing: about 21 °C, the body stays put */
	w.temperature = 0.75;
	g_assert_cmpfloat_with_epsilon(craft_needs_feels(&w), 21.25, 1e-9);
	g_assert_cmpfloat(fabs(craft_needs_body_target(craft_needs_feels(&w)) - 37.0), <, 0.5);
	/* a freezing wet night outside */
	w.temperature = 0.1;
	w.night = TRUE;
	w.raining = TRUE;
	w.wetness = 1.0;
	g_assert_cmpfloat(craft_needs_feels(&w), <, -25.0);
	g_assert_cmpfloat_with_epsilon(craft_needs_body_target(craft_needs_feels(&w)), 37.0 + 0.12 * (-31.5 - 18.0), 1e-9);
	/* the body cools slowly: not frozen in a minute, frozen in ten */
	body = 37.0;
	for (i = 0; i < 60; i++)
		body = craft_needs_body_step(body, craft_needs_body_target(craft_needs_feels(&w)), 1.0, 1.0);
	g_assert_cmpint(craft_needs_state(body), >=, CRAFT_NEEDS_STATE_COLD);
	g_assert_cmpfloat(body, <, 37.0);
	for (i = 0; i < 600; i++)
		body = craft_needs_body_step(body, craft_needs_body_target(craft_needs_feels(&w)), 1.0, 1.0);
	g_assert_cmpint(craft_needs_state(body), ==, CRAFT_NEEDS_STATE_FREEZING);
	/* a roof, dry clothes, a winter coat and a fire put it right */
	w.raining = FALSE;
	w.sheltered = TRUE;
	w.wetness = 0.0;
	w.insulation = 12.0;
	w.heat = 14.0;
	for (i = 0; i < 900; i++)
		body = craft_needs_body_step(body, craft_needs_body_target(craft_needs_feels(&w)), 1.0, 1.0);
	g_assert_cmpint(craft_needs_state(body), ==, CRAFT_NEEDS_STATE_COMFORTABLE);
	/* heat beyond 25 counts as 25; a step never moves more than 0.05 °C a second */
	w.heat = 1000.0;
	g_assert_cmpfloat(craft_needs_feels(&w), <=, -20.0 + 5.5 - 6.0 + 5.0 + 25.0 + 12.0 + 1e-9);
	g_assert_cmpfloat(craft_needs_body_step(30.0, 42.0, 1.0, 1.0), <=, 30.05 + 1e-9);
	g_assert_cmpfloat(craft_needs_body_step(NAN, 37.0, 1.0, 1.0), ==, 37.0);
	g_assert_cmpfloat(craft_needs_body_target(NAN), ==, 37.0);
	/* states and names */
	g_assert_cmpint(craft_needs_state(33.0), ==, CRAFT_NEEDS_STATE_FREEZING);
	g_assert_cmpint(craft_needs_state(34.5), ==, CRAFT_NEEDS_STATE_COLD);
	g_assert_cmpint(craft_needs_state(37.0), ==, CRAFT_NEEDS_STATE_COMFORTABLE);
	g_assert_cmpint(craft_needs_state(39.0), ==, CRAFT_NEEDS_STATE_HOT);
	g_assert_cmpint(craft_needs_state(40.5), ==, CRAFT_NEEDS_STATE_HEATSTROKE);
	g_assert_cmpstr(craft_needs_state_to_string(CRAFT_NEEDS_STATE_COLD), ==, "Cold");
	/* thirst: 1/75 a second (0.97, 1/40 before); twice hot, three times sick, times the rate */
	g_assert_cmpfloat_with_epsilon(craft_needs_thirst_per_second(37.0, FALSE, 1.0), 1.0 / 75.0, 1e-12);
	g_assert_cmpfloat_with_epsilon(craft_needs_thirst_per_second(39.0, FALSE, 1.0), 2.0 / 75.0, 1e-12);
	g_assert_cmpfloat_with_epsilon(craft_needs_thirst_per_second(37.0, TRUE, 2.0), 6.0 / 75.0, 1e-12);
}

/* ── a server running modes ──────────────────────────────────────────── */

typedef struct
{
	gchar             *dir;
	gchar             *mods;
	CraftConfig       *config;
	CraftServer       *server;
	CraftItemRegistry *items;
	LrgVoxelBlockRegistry *blocks;
	Bot               *bot;
	guint              died;
	gchar             *died_cause;
	guint              respawned;
	guint              ticks;
} World;

static void
on_died(
	CraftServer *server,
	const gchar *name,
	const gchar *cause,
	gpointer     data
){
	World *w = data;

	(void)server;
	g_assert_cmpstr(name, ==, "Hero");
	w->died++;
	g_free(w->died_cause);
	w->died_cause = g_strdup(cause);
}

static void
on_respawned(
	CraftServer *server,
	const gchar *name,
	gpointer     data
){
	World *w = data;

	(void)server;
	(void)name;
	w->respawned++;
}

static void
on_tick(
	CraftServer    *server,
	CraftWorldMode *mode,
	gpointer        data
){
	World *w = data;

	(void)server;
	g_assert_true(CRAFT_IS_WORLD_MODE(mode));
	w->ticks++;
}

/*
 * A world of the named mode at 100 ticks a second.  Its modes come from
 * the game's data and a test mod's modes/ (as a mod's would): `quick-wild`
 * (wilderness with thirst forty times as fast, a death that keeps,
 * zombies from a spawn table and no claims) and `strict` (the class above).
 */
static void
world_setup(
	World         *w,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	const gchar *mode = data;
	const gchar *paths[2];
	const gchar *disabled[] = { NULL };

	craft_world_mode_register_class("test-strict", TEST_TYPE_STRICT_MODE);
	w->dir = bot_tmp_dir();
	w->mods = g_build_filename(w->dir, "mods", NULL);
	write_file(w->mods, "testmodes/mod.yaml", "id: testmodes\nname: Test modes\nversion: \"1\"\nside: server\napi: 1\n");
	write_file(w->mods, "testmodes/modes/quick-wild.yaml",
	           "extends: wilderness\nlabel: Quick wild\ndescription: thirst at speed\n"
	           "world: { generator: flat }\n"
	           "needs: { water_rate: 40 }\n"
	           "death: { rule: keep, respawn_kit: { bread: 3 } }\n"
	           "spawns: [ { mob: zombie, weight: 1, time: any, group: 2 } ]\n"
	           "bases: none\n");
	write_file(w->mods, "testmodes/modes/strict.yaml",
	           "extends: survival\nclass: test-strict\nlabel: Strict\ndescription: no TNT\nworld: { generator: flat }\n");
	paths[0] = w->mods;
	paths[1] = NULL;
	w->config = craft_config_new();
	craft_config_set_string(w->config, "server.world.mode", mode, NULL);
	craft_config_set_string(w->config, "server.world.seed", "7", NULL);
	craft_config_set_int(w->config, "server.performance.view_distance", 2, NULL);
	craft_config_set_int(w->config, "server.gameplay.spawn_protection", 0, NULL);
	craft_config_set_int(w->config, "server.performance.vertical_view_distance", 1, NULL);
	craft_config_set_int(w->config, "server.performance.chunk_sends_per_tick", 64, NULL);
	craft_config_set_int(w->config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(w->config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_string(w->config, "server.gameplay.default_gamemode", "survival", NULL);
	craft_config_set_boolean(w->config, "server.gameplay.spawn_animals", FALSE, NULL);
	craft_config_set_int(w->config, "server.performance.tick_rate", 100, NULL);
	craft_config_set_string_list(w->config, "server.mods.paths", paths, NULL);
	craft_config_set_string_list(w->config, "server.mods.disabled", disabled, NULL);
	w->server = craft_server_new(w->config, w->dir);
	craft_server_set_owner(w->server, "Hero");
	g_signal_connect(w->server, "mode-player-died", G_CALLBACK(on_died), w);
	g_signal_connect(w->server, "mode-player-respawned", G_CALLBACK(on_respawned), w);
	g_signal_connect(w->server, "mode-tick", G_CALLBACK(on_tick), w);
	g_assert_true(craft_server_start(w->server, FALSE, &error));
	g_assert_no_error(error);
	w->blocks = craft_blocks_load(NULL, NULL);
	w->items = craft_item_registry_load(w->blocks, NULL, NULL);
	w->bot = bot_join(w->server, "Hero");
	BOT_WAIT(w->bot, w->bot->id != 0 && w->bot->inv_updates > 0);
	BOT_WAIT(w->bot, bot_block(w->bot, (gint)floor(w->bot->spawn[0]) + 1, 64, (gint)floor(w->bot->spawn[2])) > 0);
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->bot->spawn[0], 65.0, w->bot->spawn[2],
	                                         0.0, 0.0, TRUE));
	bot_pump(w->bot, 100);
}

static void
world_teardown(
	World         *w,
	gconstpointer  data
){
	(void)data;
	if (w->bot != NULL)
		bot_free(w->bot);
	craft_server_stop(w->server, NULL);
	g_object_unref(w->server);
	g_object_unref(w->config);
	g_object_unref(w->items);
	g_object_unref(w->blocks);
	bot_rm_rf(w->dir);
	g_free(w->dir);
	g_free(w->mods);
	g_free(w->died_cause);
}

#define ITEM(name) craft_item_registry_lookup(w->items, (name))

static void
command(
	World       *w,
	const gchar *line
){
	bot_send(w->bot, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	bot_pump(w->bot, 150);
}

#define WAIT_FOR(w, seconds, cond) \
	G_STMT_START { \
		guint _n; \
		for (_n = 0; _n < (guint)((seconds) * 40) && !(cond); _n++) \
			bot_pump((w)->bot, 25); \
		g_assert_true(cond); \
	} G_STMT_END

/* the inventory slot holding @item, -1 */
static gint
slot_with(
	Bot     *b,
	guint16  item
){
	guint i;

	for (i = 0; i < G_N_ELEMENTS(b->inv); i++)
		if (b->inv[i].item == item && b->inv[i].count > 0)
			return (gint)i;
	return -1;
}

static CraftSession *
the_session(
	World *w
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, w->server->sessions);
	g_assert_true(g_hash_table_iter_next(&iter, NULL, &v));
	return v;
}

/* the fuel of what the player sits in */
static void
set_fuel(
	World   *w,
	gdouble  fuel
){
	CraftSession *s = the_session(w);
	CraftEntity *e = craft_region_find_entity(s->region, s->vehicle);

	g_assert_nonnull(e);
	craft_vehicle_add_fuel(CRAFT_VEHICLE(e), fuel - craft_vehicle_get_fuel(CRAFT_VEHICLE(e)));
}

/*
 * quick-wild: the mode is named in WELCOME and level.yaml; a first-timer
 * hears the intro and gets the kit; NEEDS comes with thirst and warmth;
 * thirst runs down and a bottle of water brings it back (the bottle comes
 * back empty); an empty bottle at water fills with dirty water; death
 * keeps everything (the rule) and the respawn kit comes again; the
 * signals fire; zombies come from the mode's spawn table; there are no
 * claims; /mode says what the world is
 */
static void
test_server_quick_wild(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gdouble before;
	gint slot;
	guint bread;

	(void)data;
	/* 1. the mode, the intro, the kit */
	g_assert_cmpstr(b->world_mode, ==, "quick-wild");
	BOT_WAIT(b, bot_chat_contains(b, "Wilderness: you will need water"));
	BOT_WAIT(b, bot_count(b, ITEM("bread")) == 3);
	{
		g_autofree gchar *level = g_build_filename(w->dir, "level.yaml", NULL);
		g_autofree gchar *text = NULL;

		g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
		g_assert_nonnull(strstr(text, "mode: quick-wild\n"));
		g_assert_nonnull(strstr(text, "generator: flat\n"));
	}

	/* 2. thirst and warmth reported, thirst falling (forty times as fast) */
	WAIT_FOR(w, 5, b->needs_packets > 0 && (b->needs_flags & 3u) == 3u);
	before = b->thirst;
	WAIT_FOR(w, 5, b->thirst < before - 1.0);
	g_assert_cmpfloat(b->body_temp, >, 30.0);
	g_assert_cmpfloat(b->body_temp, <, 42.0);

	/* 2b. a closed cab is a roof, and warm while its engine has fuel (0.97):
	 * one froze to death at the wheel of a running engine */
	command(w, "/time set midnight");
	WAIT_FOR(w, 5, b->feels < 19.0);
	{
		g_autofree gchar *line = g_strdup_printf("/summon truck %d 65 %d", (gint)floor(b->spawn[0]) + 3, (gint)floor(b->spawn[2]));

		command(w, line);
	}
	WAIT_FOR(w, 5, bot_count_kind(b, "vehicle") == 1);
	command(w, "/ride truck");
	WAIT_FOR(w, 5, the_session(w)->vehicle != 0);
	set_fuel(w, 0.0);
	bot_pump(b, 1500);
	/* (dry tank: the roof only) */
	g_assert_cmpfloat(b->feels, <, 20.0);
	set_fuel(w, 5000.0);
	WAIT_FOR(w, 5, b->feels >= 20.0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 0));
	WAIT_FOR(w, 5, b->feels < 19.0);
	command(w, "/time set noon");

	/* 2c. (0.131) magma shut in by rock on every side warms nobody through it;
	 * laid bare it does, and who gets too hot is told of what */
	{
		const gint x = (gint)floor(b->spawn[0]);
		const gint z = (gint)floor(b->spawn[2]);
		g_autofree gchar *home = g_strdup_printf("/tp Hero %.2f 65 %.2f", b->spawn[0], b->spawn[2]);
		g_autofree gchar *rock = g_strdup_printf("/fill %d 61 %d %d 64 %d stone", x - 3, z - 3, x + 3, z + 3);
		g_autofree gchar *under = g_strdup_printf("/fill %d 63 %d %d 63 %d magma", x - 1, z - 1, x + 1, z + 1);
		g_autofree gchar *beside = g_strdup_printf("/fill %d 65 %d %d 65 %d magma", x + 1, z - 1, x + 1, z + 1);
		g_autofree gchar *other = g_strdup_printf("/fill %d 65 %d %d 65 %d magma", x - 1, z - 1, x - 1, z + 1);
		g_autofree gchar *gone = g_strdup_printf("/fill %d 65 %d %d 65 %d air", x - 1, z - 1, x + 1, z + 1);
		guint told = b->needs_packets;
		gdouble cool;

		command(w, home);
		command(w, rock);
		WAIT_FOR(w, 5, b->needs_packets > told + 2);
		cool = b->feels;
		command(w, under);
		BOT_WAIT(b, bot_block(b, x, 63, z) == (gint)lrg_voxel_block_registry_lookup(w->blocks, "magma"));
		told = b->needs_packets;
		WAIT_FOR(w, 5, b->needs_packets > told + 2);
		g_assert_cmpfloat(b->feels, <, cool + 2.0);
		g_assert_false(bot_chat_contains(b, "You are too hot"));
		command(w, beside);
		command(w, other);
		WAIT_FOR(w, 5, b->feels > cool + 15.0);
		/* (in a coat it does not take as long) */
		command(w, "/wear winter_coat");
		WAIT_FOR(w, 90, bot_chat_contains(b, "You are too hot: Magma is close by"));
		command(w, gone);
		WAIT_FOR(w, 5, b->feels < cool + 2.0);
	}

	/* 3. drinking: up again, the empty bottle back */
	command(w, "/give Hero water_bottle 1");
	BOT_WAIT(b, bot_count(b, ITEM("water_bottle")) == 1);
	slot = slot_with(b, ITEM("water_bottle"));
	g_assert_cmpint(slot, <, 9);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot));
	/* thirsty enough that a bottle (8 points) shows */
	WAIT_FOR(w, 20, b->thirst < 10.0);
	before = b->thirst;
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
	BOT_WAIT(b, bot_count(b, ITEM("empty_bottle")) >= 1 && bot_count(b, ITEM("water_bottle")) == 0);
	WAIT_FOR(w, 3, b->thirst > before + 4.0);

	/* 4. an empty bottle at water: dirty water */
	{
		gint x = (gint)floor(b->spawn[0]);
		gint z = (gint)floor(b->spawn[2]) - 2;
		g_autofree gchar *fill = g_strdup_printf("/fill %d 64 %d %d 64 %d water", x, z, x, z);

		command(w, fill);
		BOT_WAIT(b, bot_block(b, x, 64, z) == (gint)lrg_voxel_block_registry_lookup(w->blocks, "water"));
		slot = slot_with(b, ITEM("empty_bottle"));
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot));
		/* looking down and north at the water two blocks ahead */
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", b->spawn[0], 65.0, b->spawn[2], 0.0, -40.0, TRUE));
		bot_pump(b, 100);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
		BOT_WAIT(b, bot_count(b, ITEM("dirty_water_bottle")) == 1);
		/* 4b. (0.132) a tool in the hand: a handful, and the tool stays; with a
		 * loaf in it nobody drinks out of their hand */
		command(w, "/give Hero stone_shovel 1");
		BOT_WAIT(b, bot_count(b, ITEM("stone_shovel")) == 1);
		slot = slot_with(b, ITEM("stone_shovel"));
		g_assert_cmpint(slot, <, 9);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot));
		WAIT_FOR(w, 20, b->thirst < 12.0);
		before = b->thirst;
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
		WAIT_FOR(w, 3, b->thirst > before + 1.0);
		g_assert_cmpuint(bot_count(b, ITEM("stone_shovel")), ==, 1);
		/* and with nothing in it (the client sends that before the lake's bed
		 * is touched) */
		for (slot = 0; slot < 9 && b->inv[slot].count > 0; slot++)
			;
		g_assert_cmpint(slot, <, 9);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot));
		WAIT_FOR(w, 20, b->thirst < 12.0);
		before = b->thirst;
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
		WAIT_FOR(w, 3, b->thirst > before + 1.0);
		/* looking away from it there is none */
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", b->spawn[0], 65.0, b->spawn[2], 180.0, 40.0, TRUE));
		bot_pump(b, 100);
		before = b->thirst;
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
		bot_pump(b, 1200);
		g_assert_cmpfloat(b->thirst, <=, before);
		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", b->spawn[0], 65.0, b->spawn[2], 0.0, -40.0, TRUE));
	}

	/* 5. death keeps everything (the mode's rule); the kit comes again */
	bread = bot_count(b, ITEM("bread"));
	command(w, "/kill");
	BOT_WAIT(b, b->dead);
	BOT_WAIT(b, w->died == 1);
	g_assert_cmpstr(w->died_cause, ==, "command");
	g_assert_cmpuint(bot_count(b, ITEM("bread")), ==, bread);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RESPAWN, "(u)", 0u));
	BOT_WAIT(b, !b->dead);
	BOT_WAIT(b, w->respawned == 1);
	BOT_WAIT(b, bot_count(b, ITEM("bread")) == bread + 3);
	/* respawned full of water */
	WAIT_FOR(w, 3, b->thirst > 18.0);

	/* 6. zombies from the mode's table (it is its own spawner: any time of day) */
	command(w, "/time set noon");
	WAIT_FOR(w, 20, bot_count_kind(b, "zombie") >= 2);

	/* 7. no claims in this mode; /mode tells */
	command(w, "/claim");
	BOT_WAIT(b, bot_chat_contains(b, "has no land claims"));
	command(w, "/mode");
	BOT_WAIT(b, bot_chat_contains(b, "This world's mode: Quick wild (quick-wild), built on wilderness"));
	command(w, "/mode list");
	BOT_WAIT(b, bot_chat_contains(b, "World modes: survival"));
	BOT_WAIT(b, bot_chat_contains(b, "quick-wild"));
	command(w, "/mode info wilderness");
	BOT_WAIT(b, bot_chat_contains(b, "water on, warmth on"));
	/* mode-tick comes once a second */
	g_assert_cmpuint(w->ticks, >, 2);
}

/* strict: a class from code; it refuses TNT and keeps everything on death, telling why */
static void
test_server_strict(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bot;
	gint x = (gint)floor(b->spawn[0]) + 2;
	gint z = (gint)floor(b->spawn[2]);

	(void)data;
	g_assert_cmpstr(b->world_mode, ==, "strict");
	g_assert_true(TEST_IS_STRICT_MODE(w->server->world_mode));
	command(w, "/give Hero tnt 1");
	command(w, "/give Hero dirt 1");
	BOT_WAIT(b, bot_count(b, ITEM("tnt")) == 1 && bot_count(b, ITEM("dirt")) == 1);
	/* TNT: refused, with a word */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_with(b, ITEM("tnt"))));
	bot_pump(b, 50);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, 65, z, ITEM("tnt")));
	BOT_WAIT(b, bot_chat_contains(b, "You can't build that here."));
	g_assert_cmpint(bot_block(b, x, 65, z), ==, 0);
	g_assert_cmpuint(bot_count(b, ITEM("tnt")), ==, 1);
	/* dirt: fine */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_with(b, ITEM("dirt"))));
	bot_pump(b, 50);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, 65, z, ITEM("dirt")));
	BOT_WAIT(b, bot_block(b, x, 65, z) == (gint)ITEM("dirt"));
	/* death: kept, and told the cause */
	command(w, "/kill");
	BOT_WAIT(b, bot_chat_contains(b, "strict: you died of command and keep it all"));
	g_assert_cmpuint(bot_count(b, ITEM("tnt")), ==, 1);
	/* no thirst in a survival-based mode: no NEEDS */
	bot_pump(b, 1500);
	g_assert_cmpuint(b->needs_packets, ==, 0);
	command(w, "/mode");
	BOT_WAIT(b, bot_chat_contains(b, "[strict]"));
}

/* a world whose mode no longer exists (its mod removed) will not start */
static void
test_unknown_mode(void)
{
	g_autofree gchar *dir = bot_tmp_dir();
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autoptr(CraftServer) server = NULL;
	g_autoptr(GError) error = NULL;

	write_file(dir, "level.yaml",
	           "format: 27\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: gone-with-its-mod\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-22T00:00:00Z\"\nversion: \"0.54.0\"\n");
	craft_config_set_int(config, "server.world.autosave_interval", 0, NULL);
	server = craft_server_new(config, dir);
	g_assert_false(craft_server_start(server, FALSE, &error));
	g_assert_nonnull(error);
	g_test_message("%s", error->message);
	g_assert_nonnull(strstr(error->message, "gone-with-its-mod"));
	bot_rm_rf(dir);
}

/* where a new world of the open country begins (0.97): green land, level
 * enough to walk away from, not on the first dry column, which was a peak */
static void
test_spawn(void)
{
	static const gchar *const seeds[] = { "31415", "77", "99999", "librecraft" };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(seeds); i++)
	{
		g_autoptr(GError) error = NULL;
		g_autofree gchar *dir = bot_tmp_dir();
		g_autoptr(CraftConfig) c = craft_config_new();
		g_autoptr(CraftServer) server = NULL;
		const gchar *biome;
		gint x;
		gint z;
		gint h;
		guint k;

		craft_config_set_string(c, "server.world.seed", seeds[i], NULL);
		craft_config_set_int(c, "server.world.spawn_radius", 0, NULL);
		server = craft_server_new(c, dir);
		g_assert_true(craft_server_start(server, FALSE, &error));
		g_assert_no_error(error);
		x = (gint)floor(server->level->spawn[0]);
		z = (gint)floor(server->level->spawn[2]);
		h = craft_world_generator_surface_height(server->generator, x, z);
		biome = craft_world_generator_biome_at(server->generator, x, z);
		g_test_message("seed %s: %d %d %d, %s", seeds[i], x, h, z, biome);
		g_assert_true(strstr(biome, "forest") != NULL || strcmp(biome, "plains") == 0 || strcmp(biome, "flower_field") == 0 ||
		              strcmp(biome, "savanna") == 0);
		g_assert_cmpint(h, <=, 64 + 50);
		for (k = 0; k < 8; k++)
			g_assert_cmpint(ABS(craft_world_generator_surface_height(server->generator, x + (gint)lrint(cos(k * G_PI / 4.0) * 24.0),
			                                                         z + (gint)lrint(sin(k * G_PI / 4.0) * 24.0)) - h), <=, 10);
		craft_server_stop(server, NULL);
		g_clear_object(&server);
		bot_rm_rf(dir);
	}
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/modes/extends", test_extends);
	g_test_add_func("/modes/errors", test_errors);
	g_test_add_func("/modes/data", test_data_modes);
	g_test_add_func("/modes/classes-and-kinds", test_classes_and_kinds);
	g_test_add_func("/modes/needs-math", test_needs_math);
	g_test_add("/modes/server-quick-wild", World, "quick-wild", world_setup, test_server_quick_wild, world_teardown);
	g_test_add("/modes/server-strict", World, "strict", world_setup, test_server_strict, world_teardown);
	g_test_add_func("/modes/unknown-mode", test_unknown_mode);
	g_test_add_func("/modes/spawn", test_spawn);
	return g_test_run();
}
