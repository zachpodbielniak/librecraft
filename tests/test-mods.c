/* test-mods.c - mods: discovery, sides, crispy compilation, data, sharing
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <librecraft.h>

#include "craft-test-bot.h"
#include "../src/server/craft-server-private.h"

#include <archive.h>
#include <archive_entry.h>
#include <glib/gstdio.h>
#include <math.h>
#include <string.h>

static gchar *cache_root;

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

/* the example server mod, compiled by crispy, adds commands and greets */
static void
test_server_mod(void)
{
	g_autofree gchar *world = bot_tmp_dir();
	g_autofree gchar *mods = g_build_filename(g_getenv("CRAFT_TEST_SOURCE_DIR") != NULL ? g_getenv("CRAFT_TEST_SOURCE_DIR") : ".",
	                                          "mods", NULL);
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autoptr(CraftServer) server = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *paths[] = { mods, NULL };
	const gchar *disabled[] = { NULL };
	GPtrArray *loaded;
	Bot *b;

	craft_config_set_string(config, "server.world.generator", "flat", NULL);
	craft_config_set_int(config, "server.performance.view_distance", 2, NULL);
	craft_config_set_int(config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_string_list(config, "server.mods.paths", paths, NULL);
	craft_config_set_string_list(config, "server.mods.disabled", disabled, NULL);
	server = craft_server_new(config, world);
	craft_server_set_owner(server, "Hero");
	g_assert_true(craft_server_start(server, FALSE, &error));
	g_assert_no_error(error);

	/* all but example_hud, which is client side */
	loaded = craft_server_get_mods(server);
	g_assert_nonnull(loaded);
	{
		static const gchar *const ids[] = { "example_buildings", "example_bunk_car", "example_command", "example_mode",
		                                    "example_mode_class", "example_night_express", "example_recipes" };
		guint i;

		g_assert_cmpuint(loaded->len, ==, G_N_ELEMENTS(ids));
		for (i = 0; i < G_N_ELEMENTS(ids); i++)
			g_assert_cmpstr(craft_mod_get_id(g_ptr_array_index(loaded, i)), ==, ids[i]);
	}

	b = bot_join(server, "Hero");
	BOT_WAIT(b, bot_chat_contains(b, "Welcome, Hero! Try /hello."));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/hello oil is up"));
	BOT_WAIT(b, bot_chat_contains(b, "Hello, Hero! You said: oil is up"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/mods"));
	BOT_WAIT(b, bot_chat_contains(b, "  example_command 1.0 (running): code, by The librecraft project"));
	BOT_WAIT(b, bot_chat_contains(b, "  example_night_express 1.0 (running): "));
	/* the mods' world modes are there to make worlds with (0.54) */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/mode info hard-winter"));
	BOT_WAIT(b, bot_chat_contains(b, "Hard winter (hard-winter), built on wilderness"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/mode list"));
	BOT_WAIT(b, bot_chat_contains(b, "tree-friendly"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/help"));
	BOT_WAIT(b, bot_chat_contains(b, "/hello: greets you (mod)"));

	/* the compiled mod is cached for the next start */
	{
		g_autofree gchar *cache = g_build_filename(cache_root, "librecraft", "mods", NULL);
		g_autoptr(GDir) dir = g_dir_open(cache, 0, NULL);
		const gchar *name;
		gboolean found = FALSE;

		while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
			found |= g_str_has_prefix(name, "example_command-") && g_str_has_suffix(name, ".so");
		g_assert_true(found);
	}
	bot_free(b);
	craft_server_stop(server, NULL);
	bot_rm_rf(world);
}

/*
 * the example world mode mods (0.54): a world made in tree-friendly runs
 * the mod's compiled class (logs will not break; /mode says so) and its
 * mode-player-died handler; hard-winter (data only) gives its kit
 */
static void
test_mode_mods(void)
{
	g_autofree gchar *world = bot_tmp_dir();
	g_autofree gchar *world2 = bot_tmp_dir();
	g_autofree gchar *mods = g_build_filename(g_getenv("CRAFT_TEST_SOURCE_DIR") != NULL ? g_getenv("CRAFT_TEST_SOURCE_DIR") : ".",
	                                          "mods", NULL);
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autoptr(CraftServer) server = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgVoxelBlockRegistry) blocks = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftItemRegistry) items = craft_item_registry_load(blocks, NULL, NULL);
	const gchar *paths[] = { mods, NULL };
	const gchar *disabled[] = { NULL };
	Bot *b;
	gint x;
	gint z;

	craft_config_set_string(config, "server.world.generator", "flat", NULL);
	craft_config_set_string(config, "server.world.mode", "tree-friendly", NULL);
	craft_config_set_int(config, "server.performance.view_distance", 2, NULL);
	craft_config_set_int(config, "server.world.spawn_radius", 0, NULL);
	craft_config_set_int(config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_string(config, "server.gameplay.default_gamemode", "survival", NULL);
	craft_config_set_string_list(config, "server.mods.paths", paths, NULL);
	craft_config_set_string_list(config, "server.mods.disabled", disabled, NULL);
	server = craft_server_new(config, world);
	craft_server_set_owner(server, "Hero");
	g_assert_true(craft_server_start(server, FALSE, &error));
	g_assert_no_error(error);
	b = bot_join(server, "Hero");
	BOT_WAIT(b, bot_chat_contains(b, "Tree-friendly: the forests are protected."));
	g_assert_cmpstr(b->world_mode, ==, "tree-friendly");
	x = (gint)floor(b->spawn[0]) + 1;
	z = (gint)floor(b->spawn[2]);
	BOT_WAIT(b, bot_block(b, x, 64, z) > 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", b->spawn[0], 65.0, b->spawn[2], 0.0, 0.0, TRUE));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/gamemode creative"));
	{
		g_autofree gchar *fill = g_strdup_printf("/fill %d 65 %d %d 65 %d oak_log", x, z, x, z);

		bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", fill));
	}
	BOT_WAIT(b, bot_block(b, x, 65, z) == (gint)craft_item_registry_lookup(items, "oak_log"));
	/* creative breaks at once; the class still says no */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", x, 65, z));
	BOT_WAIT(b, bot_chat_contains(b, "The forests are protected here."));
	bot_pump(b, 200);
	g_assert_cmpint(bot_block(b, x, 65, z), ==, (gint)craft_item_registry_lookup(items, "oak_log"));
	/* the grass beside it breaks */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", x, 64, z + 1));
	BOT_WAIT(b, bot_block(b, x, 64, z + 1) == 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/mode"));
	BOT_WAIT(b, bot_chat_contains(b, "(logs cannot be broken)"));
	/* the signal handler speaks when someone dies */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/gamemode survival"));
	bot_pump(b, 100);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/kill"));
	BOT_WAIT(b, bot_chat_contains(b, "Hero was lost to command. The forest remembers."));
	bot_free(b);
	craft_server_stop(server, NULL);
	g_clear_object(&server);

	/* hard-winter, data only: its kit on first joining */
	craft_config_set_string(config, "server.world.mode", "hard-winter", NULL);
	server = craft_server_new(config, world2);
	craft_server_set_owner(server, "Hero");
	g_assert_true(craft_server_start(server, FALSE, &error));
	g_assert_no_error(error);
	b = bot_join(server, "Hero");
	BOT_WAIT(b, bot_chat_contains(b, "Hard winter: the cold bites twice as fast."));
	BOT_WAIT(b, bot_count(b, craft_item_registry_lookup(items, "winter_coat")) == 1);
	BOT_WAIT(b, b->needs_packets > 0 && (b->needs_flags & 3u) == 3u);
	bot_free(b);
	craft_server_stop(server, NULL);
	bot_rm_rf(world);
	bot_rm_rf(world2);
}

/* a data mod's recipes merge into the game's */
static void
test_data_mod(void)
{
	g_autoptr(LrgVoxelBlockRegistry) blocks = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftItemRegistry) items = craft_item_registry_load(blocks, NULL, NULL);
	g_autoptr(CraftRecipeBook) book = craft_recipe_book_load(items, NULL, NULL);
	g_autofree gchar *dir = g_build_filename(g_getenv("CRAFT_TEST_SOURCE_DIR") != NULL ? g_getenv("CRAFT_TEST_SOURCE_DIR") : ".",
	                                         "mods", "example_recipes", NULL);
	g_autoptr(CraftRecipeBook) extra = craft_recipe_book_load(items, dir, NULL);
	CraftItemStack grid[4];
	guint16 gravel = craft_item_registry_lookup(items, "gravel");
	CraftRecipe *r;
	guint before = craft_recipe_book_get_count(book);

	memset(grid, 0, sizeof(grid));
	grid[0].item = gravel;
	grid[0].count = 1;
	grid[1] = grid[0];
	grid[2] = grid[0];
	g_assert_null(craft_recipe_book_find(book, grid, 2));
	craft_recipe_book_merge(book, extra);
	/* (one of gravel, and one for each kind of planks) */
	g_assert_cmpuint(craft_recipe_book_get_count(book), ==, before + 6);
	r = craft_recipe_book_find(book, grid, 2);
	g_assert_nonnull(r);
	{
		CraftItemStack out = { 0, 0, 0, 0 };

		craft_recipe_get_result(r, &out);
		g_assert_cmpuint(out.item, ==, craft_item_registry_lookup(items, "flint"));
	}
	/* (0.97) a mod may name the game's tags, and what they stand for mixes */
	{
		static const gchar *const cells[9] = { "oak_planks", NULL, "birch_planks", NULL, "oak_planks", NULL, "spruce_planks", NULL, "oak_planks" };
		CraftItemStack nine[9];
		CraftItemStack out = { 0, 0, 0, 0 };
		guint i;

		memset(nine, 0, sizeof(nine));
		for (i = 0; i < 9; i++)
			if (cells[i] != NULL)
			{
				nine[i].item = craft_item_registry_lookup(items, cells[i]);
				nine[i].count = 1;
			}
		r = craft_recipe_book_find(book, nine, 3);
		g_assert_nonnull(r);
		craft_recipe_get_result(r, &out);
		g_assert_cmpuint(out.item, ==, craft_item_registry_lookup(items, "barrel"));
	}
}

/* sides, the disabled list, broken manifests, and what clients must match */
static void
test_sides_and_sharing(void)
{
	g_autofree gchar *root = bot_tmp_dir();
	g_autofree gchar *cache = g_build_filename(root, "cache", NULL);
	const gchar *paths[] = { root, NULL };
	const gchar *off[] = { "gone", NULL };
	GObject *fake_host = g_object_new(G_TYPE_OBJECT, NULL);
	g_autoptr(CraftModHost) server = craft_mod_host_new(CRAFT_MOD_SIDE_SERVER, fake_host, cache);
	g_autoptr(CraftModHost) client = craft_mod_host_new(CRAFT_MOD_SIDE_CLIENT, fake_host, cache);
	g_autoptr(GVariant) shared = NULL;
	g_autofree gchar *ok = NULL;
	g_autofree gchar *bad = NULL;

	write_file(root, "shared/mod.yaml", "id: shared\nversion: \"2\"\nside: both\n");
	write_file(root, "srv/mod.yaml", "id: srv\nside: server\n");
	write_file(root, "cli/mod.yaml", "id: cli\nside: client\n");
	write_file(root, "gone/mod.yaml", "id: gone\nside: both\n");
	write_file(root, "broken/mod.yaml", "id: Bad Id\nside: server\n");
	write_file(root, "future/mod.yaml", "id: future\nside: server\napi: 99\n");
	write_file(root, "escape/mod.yaml", "id: escape\nside: server\nsource: ../../x.c\n");

	/* the three bad mods are skipped with warnings (structured logs: not fatal here) */
	g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
	g_assert_cmpuint(craft_mod_host_load(server, paths, off, NULL), ==, 2);   /* shared, srv */
	g_assert_cmpuint(craft_mod_host_load(client, paths, off, NULL), ==, 2);   /* cli, shared */
	g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL | G_LOG_LEVEL_WARNING);

	shared = g_variant_ref_sink(craft_mod_host_describe_shared(server));
	g_assert_cmpstr(g_variant_print(shared, FALSE), ==, "[('shared', '2')]");
	ok = craft_mod_host_check_shared(client, shared);
	g_assert_null(ok);
	{
		g_autoptr(GVariant) other = g_variant_ref_sink(g_variant_new_parsed("[('shared', '3'), ('extra', '1')]"));

		bad = craft_mod_host_check_shared(client, other);
		g_assert_nonnull(strstr(bad, "shared 2 (server has 3)"));
		g_assert_nonnull(strstr(bad, "missing extra 1"));
	}
	g_object_unref(fake_host);
	bot_rm_rf(root);
}

/* ── 0.81: changing mods while the server runs ───────────────────────── */

static const gchar CODE_MOD[] =
	"#include <librecraft.h>\n"
	"#include <gmodule.h>\n"
	"static gchar *\n"
	"say_it(CraftServer *s, const gchar *p, const gchar * const *a, gpointer u)\n"
	"{ (void)s; (void)p; (void)a; (void)u; return g_strdup(\"%s\"); }\n"
	"static void\n"
	"on_joined(CraftServer *s, const gchar *n, gpointer u)\n"
	"{ g_autofree gchar *t = g_strdup_printf(\"%s greets %%s\", n); (void)u; craft_server_broadcast(s, t); }\n"
	"G_MODULE_EXPORT gboolean\n"
	"craft_mod_init(CraftMod *mod, GError **error)\n"
	"{\n"
	"	CraftServer *s = CRAFT_SERVER(craft_mod_get_host(mod));\n"
	"	(void)error;\n"
	"	craft_server_add_command(s, \"%s\", \"speaks\", say_it, NULL, NULL);\n"
	"	craft_mod_connect(mod, s, \"player-joined\", G_CALLBACK(on_joined), NULL);\n"
	"	%s\n"
	"}\n";

static void
write_code_mod(
	const gchar *root,
	const gchar *version,
	const gchar *word,
	const gchar *command,
	const gchar *end
){
	g_autofree gchar *yaml = g_strdup_printf("id: talker\nversion: \"%s\"\nside: server\nsource: .//talker.c\n", version);
	g_autofree gchar *code = g_strdup_printf(CODE_MOD, word, word, command, end);

	write_file(root, "talker/mod.yaml", yaml);
	write_file(root, "talker/talker.c", code);
}

static CraftServer *
serve(
	const gchar *root,
	const gchar *world
){
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autoptr(CraftServer) server = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *paths[] = { root, NULL };
	const gchar *disabled[] = { NULL };

	craft_config_set_string(config, "server.world.generator", "flat", NULL);
	craft_config_set_int(config, "server.performance.view_distance", 2, NULL);
	craft_config_set_int(config, "server.world.autosave_interval", 0, NULL);
	craft_config_set_string_list(config, "server.mods.paths", paths, NULL);
	craft_config_set_string_list(config, "server.mods.disabled", disabled, NULL);
	server = craft_server_new(config, world);
	craft_server_set_owner(server, "Hero");
	g_assert_true(craft_server_start(server, FALSE, &error));
	g_assert_no_error(error);
	return g_steal_pointer(&server);
}

static void
type(
	Bot         *b,
	const gchar *line
){
	/* what was said before does not answer this */
	g_ptr_array_set_size(b->chat, 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
}

/* a mod's code changed and reloaded, broken, and mended, while others play */
static void
test_reload_code(void)
{
	g_autofree gchar *root = bot_tmp_dir();
	g_autofree gchar *world = bot_tmp_dir();
	g_autoptr(CraftServer) server = NULL;
	Bot *b;
	Bot *other;
	Bot *late;
	guint i;

	write_code_mod(root, "1", "one", "chatter", "return TRUE;");
	server = serve(root, world);
	b = bot_join(server, "Hero");
	other = bot_join(server, "Other");
	type(b, "/chatter");
	BOT_WAIT(b, bot_chat_contains(b, "one"));

	/* 1. new code under another command: the old command is gone */
	write_code_mod(root, "2", "two", "chat2", "return TRUE;");
	type(b, "/mods reload talker");
	BOT_WAIT(b, bot_chat_contains(b, "compiling talker..."));
	BOT_WAIT(b, bot_chat_contains(b, "mod talker 2: reloaded"));
	type(b, "/chat2");
	BOT_WAIT(b, bot_chat_contains(b, "two"));
	type(b, "/chatter");
	BOT_WAIT(b, bot_chat_contains(b, "nknown command"));

	/* 2. its handler ran once, not once for every version */
	g_ptr_array_set_size(b->chat, 0);
	late = bot_join(server, "Late");
	BOT_WAIT(b, bot_chat_contains(b, "two greets Late"));
	bot_pump(b, 200);
	g_assert_false(bot_chat_contains(b, "one greets Late"));

	/* 3. code that does not compile: the one that ran goes on */
	write_file(root, "talker/talker.c", "this is not C\n");
	type(b, "/mods reload talker");
	BOT_WAIT(b, bot_chat_contains(b, "(the one that ran goes on running)"));
	type(b, "/chat2");
	BOT_WAIT(b, bot_chat_contains(b, "two"));

	/* 4. code that compiles and will not start: the same */
	write_code_mod(root, "3", "three", "chat3",
	               "g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, \"not today\"); return FALSE;");
	type(b, "/mods reload talker");
	BOT_WAIT(b, bot_chat_contains(b, "not today"));
	type(b, "/chat3");
	BOT_WAIT(b, bot_chat_contains(b, "nknown command"));
	type(b, "/chat2");
	BOT_WAIT(b, bot_chat_contains(b, "two"));

	/* 5. again and again while people walk about */
	for (i = 0; i < 4; i++)
	{
		g_autofree gchar *word = g_strdup_printf("round%u", i);
		guint k;

		write_code_mod(root, word, word, "chatter", "return TRUE;");
		type(b, "/mods reload talker");
		for (k = 0; k < 20; k++)
		{
			bot_send(other, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", other->spawn[0] + (gdouble)(k % 5) * 0.2,
			                                        other->spawn[1], other->spawn[2], 0.0, 0.0, TRUE));
			type(other, "/chatter");
			bot_pump(other, 10);
			bot_pump(late, 1);
		}
		BOT_WAIT(b, bot_chat_contains(b, ": reloaded"));
		type(b, "/chatter");
		BOT_WAIT(b, bot_chat_contains(b, word));
	}

	/* 6. nobody but an operator changes mods, or sees what is broken */
	type(other, "/mods off talker");
	BOT_WAIT(other, bot_chat_contains(other, "you need to be an operator to change mods"));
	type(b, "/chatter");
	BOT_WAIT(b, bot_chat_contains(b, "round3"));
	type(b, "/mods reload nothing");
	BOT_WAIT(b, bot_chat_contains(b, "there is no mod called nothing"));

	/* 7. off, and on again; the world remembers */
	type(b, "/mods off talker");
	BOT_WAIT(b, bot_chat_contains(b, "mod talker: off"));
	type(b, "/chatter");
	BOT_WAIT(b, bot_chat_contains(b, "nknown command"));
	bot_free(late);
	bot_free(other);
	bot_free(b);
	craft_server_stop(server, NULL);
	g_clear_object(&server);
	{
		g_autoptr(CraftWorldMods) wm = craft_world_mods_load(world);

		g_assert_cmpint(craft_world_mods_get(wm, "talker"), ==, CRAFT_WORLD_MOD_OFF);
	}
	server = serve(root, world);
	g_assert_cmpuint(craft_server_get_mods(server)->len, ==, 0);
	b = bot_join(server, "Hero");
	type(b, "/mods on talker");
	BOT_WAIT(b, bot_chat_contains(b, ": on"));
	type(b, "/chatter");
	BOT_WAIT(b, bot_chat_contains(b, "round3"));
	bot_free(b);
	craft_server_stop(server, NULL);
	bot_rm_rf(world);
	bot_rm_rf(root);
}

/* data: checked in full, then swapped; a mistake changes nothing */
static void
test_reload_data(void)
{
	g_autofree gchar *root = bot_tmp_dir();
	g_autofree gchar *world = bot_tmp_dir();
	g_autoptr(CraftServer) server = NULL;
	guint before;
	Bot *b;

	write_file(root, "food/mod.yaml", "id: food\nversion: \"1\"\nside: server\n");
	write_file(root, "food/recipes/a.yaml",
	           "recipes:\n  - { type: shapeless, ingredients: [gravel, gravel, gravel], result: flint }\n");
	server = serve(root, world);
	b = bot_join(server, "Hero");
	before = craft_recipe_index_get_count(craft_server_get_recipe_index(server));

	/* 1. one more recipe */
	write_file(root, "food/recipes/b.yaml",
	           "recipes:\n  - { type: shapeless, ingredients: [dirt, dirt, gravel], result: flint }\n");
	type(b, "/mods reload food");
	BOT_WAIT(b, bot_chat_contains(b, "mod food 1: reloaded"));
	g_assert_cmpuint(craft_recipe_index_get_count(craft_server_get_recipe_index(server)), ==, before + 1);

	/* 2. a bad one beside a good one: neither comes in, and the old stay */
	write_file(root, "food/recipes/c.yaml",
	           "recipes:\n  - { type: shapeless, ingredients: [dirt, gravel], result: flint }\n"
	           "  - { type: shapeless, ingredients: [no_such_thing], result: flint }\n");
	type(b, "/mods reload food");
	BOT_WAIT(b, bot_chat_contains(b, "no_such_thing"));
	g_assert_true(bot_chat_contains(b, "(the one that ran goes on running)"));
	g_assert_cmpuint(craft_recipe_index_get_count(craft_server_get_recipe_index(server)), ==, before + 1);

	/* 3. off: the game's own recipes are left */
	type(b, "/mods off food");
	BOT_WAIT(b, bot_chat_contains(b, "mod food: off"));
	g_assert_cmpuint(craft_recipe_index_get_count(craft_server_get_recipe_index(server)), ==, before - 1);

	/* 4. what is read at the start only is not taken in halfway */
	{
		g_autofree gchar *bad = g_build_filename(root, "food", "recipes", "c.yaml", NULL);

		g_assert_cmpint(g_unlink(bad), ==, 0);
	}
	type(b, "/mods on food");
	BOT_WAIT(b, bot_chat_contains(b, "mod food 1: on"));
	write_file(root, "food/rolling-stock.yaml", "stock:\n  - { name: food_van, label: Food van, model: boxcar.glb }\n");
	type(b, "/mods reload food");
	BOT_WAIT(b, bot_chat_contains(b, "restart"));
	bot_free(b);
	craft_server_stop(server, NULL);
	bot_rm_rf(world);
	bot_rm_rf(root);
}

/* ── installing ──────────────────────────────────────────────────────── */

typedef struct
{
	const gchar *name;
	const gchar *text;      /* NULL: a folder */
	const gchar *link;      /* a symbolic link to this */
	const gchar *hard;      /* a hard link to this */
	gint64       claims;    /* the size its header gives, when not the text's */
} Entry;

static void
pack(
	const gchar *path,
	gboolean     zip,
	const Entry *e,
	guint        n
){
	struct archive *a = archive_write_new();
	guint i;

	if (zip)
		archive_write_set_format_zip(a);
	else
	{
		archive_write_set_format_pax_restricted(a);
		archive_write_add_filter_gzip(a);
	}
	g_assert_cmpint(archive_write_open_filename(a, path), ==, ARCHIVE_OK);
	for (i = 0; i < n; i++)
	{
		struct archive_entry *entry = archive_entry_new();
		gsize size = (e[i].text != NULL) ? strlen(e[i].text) : 0;

		archive_entry_set_pathname(entry, e[i].name);
		archive_entry_set_perm(entry, 0644);
		archive_entry_set_filetype(entry, e[i].link != NULL ? AE_IFLNK : e[i].text != NULL ? AE_IFREG : AE_IFDIR);
		archive_entry_set_size(entry, (e[i].claims > 0) ? e[i].claims : (gint64)size);
		if (e[i].link != NULL)
			archive_entry_set_symlink(entry, e[i].link);
		if (e[i].hard != NULL)
		{
			archive_entry_set_size(entry, 0);
			archive_entry_set_hardlink(entry, e[i].hard);
		}
		g_assert_cmpint(archive_write_header(a, entry), ==, ARCHIVE_OK);
		if (e[i].claims > 0)
		{
			g_autofree gchar *zero = g_malloc0(1 << 20);
			gint64 left;

			for (left = e[i].claims; left > 0; left -= 1 << 20)
				archive_write_data(a, zero, (gsize)MIN(left, 1 << 20));
		}
		else if (size > 0 && e[i].hard == NULL)
			archive_write_data(a, e[i].text, size);
		archive_entry_free(entry);
	}
	g_assert_cmpint(archive_write_close(a), ==, ARCHIVE_OK);
	archive_write_free(a);
}

/* files directly in @dir, hidden ones too */
static guint
entries_in(
	const gchar *dir
){
	g_autoptr(GDir) d = g_dir_open(dir, 0, NULL);
	guint n = 0;

	while (d != NULL && g_dir_read_name(d) != NULL)
		n++;
	return n;
}

static void
test_install(void)
{
	g_autofree gchar *root = bot_tmp_dir();
	g_autofree gchar *mods = g_build_filename(root, "mods", NULL);
	g_autofree gchar *source = g_build_filename(root, "src", "pack", NULL);
	g_autofree gchar *tar = g_build_filename(root, "pack.tar.gz", NULL);
	g_autofree gchar *zip = g_build_filename(root, "pack.zip", NULL);
	g_autofree gchar *installed = g_build_filename(mods, "pack", NULL);
	g_autofree gchar *recipe = g_build_filename(installed, "recipes", "a.yaml", NULL);
	g_autofree gchar *kept = g_build_filename(mods, ".replaced", NULL);
	static const Entry flat[] = {
		{ "mod.yaml", "id: pack\nversion: \"2\"\nside: server\n", NULL, NULL, 0 },
		{ "recipes/a.yaml", "recipes: []\n", NULL, NULL, 0 },
	};
	static const Entry nested[] = {
		{ "pack-3/", NULL, NULL, NULL, 0 },
		{ "pack-3/mod.yaml", "id: pack\nversion: \"3\"\nside: server\n", NULL, NULL, 0 },
		{ "pack-3/recipes/a.yaml", "recipes: []\n", NULL, NULL, 0 },
	};
	const struct { const gchar *from; const gchar *version; } ways[] = { { source, "1" }, { tar, "2" }, { zip, "3" } };
	guint i;

	write_file(source, "mod.yaml", "id: pack\nversion: \"1\"\nside: server\n");
	write_file(source, "recipes/a.yaml", "recipes: []\n");
	pack(tar, FALSE, flat, G_N_ELEMENTS(flat));
	pack(zip, TRUE, nested, G_N_ELEMENTS(nested));
	for (i = 0; i < G_N_ELEMENTS(ways); i++)
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(CraftMod) staged = craft_mod_install_stage(ways[i].from, mods, &error);
		g_autoptr(CraftMod) now = NULL;
		g_autofree gchar *at = NULL;

		g_assert_no_error(error);
		g_assert_cmpstr(craft_mod_get_version(staged), ==, ways[i].version);
		/* one that is there is only replaced when asked to */
		if (i > 0)
		{
			g_autoptr(GError) there = NULL;

			g_assert_null(craft_mod_install_finish(staged, mods, FALSE, &there));
			g_assert_nonnull(there);
		}
		at = craft_mod_install_finish(staged, mods, TRUE, &error);
		g_assert_no_error(error);
		g_assert_cmpstr(at, ==, installed);
		g_assert_true(g_file_test(recipe, G_FILE_TEST_IS_REGULAR));
		now = craft_mod_new_from_directory(at, &error);
		g_assert_no_error(error);
		g_assert_cmpstr(craft_mod_get_version(now), ==, ways[i].version);
		/* and the one before it is kept */
		g_assert_cmpuint(entries_in(kept), ==, i);
	}
	/* thought better of: nothing is left behind */
	{
		g_autoptr(CraftMod) staged = craft_mod_install_stage(tar, mods, NULL);

		g_assert_nonnull(staged);
		craft_mod_install_cancel(staged);
	}
	g_assert_cmpuint(entries_in(mods), ==, 2);   /* pack, .replaced */
	bot_rm_rf(root);
}

/* archives made to write elsewhere, to fill the disk, or that are no archive */
static void
test_install_hostile(void)
{
	static const gchar manifest[] = "id: evil\nside: server\n";
	const Entry cases[][2] = {
		{ { "mod.yaml", manifest, NULL, NULL, 0 }, { "../outside", "x", NULL, NULL, 0 } },
		{ { "mod.yaml", manifest, NULL, NULL, 0 }, { "a/../../outside", "x", NULL, NULL, 0 } },
		{ { "mod.yaml", manifest, NULL, NULL, 0 }, { "/tmp/craft-mods-outside", "x", NULL, NULL, 0 } },
		{ { "mod.yaml", manifest, NULL, NULL, 0 }, { "recipes", NULL, "/etc", NULL, 0 } },
		{ { "mod.yaml", manifest, NULL, NULL, 0 }, { "again", "", NULL, "mod.yaml", 0 } },
		{ { "mod.yaml", manifest, NULL, NULL, 0 }, { "big", "", NULL, NULL, G_GINT64_CONSTANT(80) << 20 } },
		{ { "mod.yaml", "id: ../evil\nside: server\n", NULL, NULL, 0 }, { "b", "x", NULL, NULL, 0 } },
		{ { "mod.yaml", "id: evil\nside: server\nsource: ../../x.c\n", NULL, NULL, 0 }, { "b", "x", NULL, NULL, 0 } },
		/* entries that name the archive's own top */
		{ { "mod.yaml", manifest, NULL, NULL, 0 }, { ".", "x", NULL, NULL, 0 } },
		{ { "mod.yaml", manifest, NULL, NULL, 0 }, { "././", "", NULL, NULL, G_GINT64_CONSTANT(80) << 20 } },
		{ { "readme", "no manifest", NULL, NULL, 0 }, { "b", "x", NULL, NULL, 0 } },
	};
	g_autofree gchar *root = bot_tmp_dir();
	g_autofree gchar *mods = g_build_filename(root, "deep", "mods", NULL);
	g_autofree gchar *deep = g_build_filename(root, "deep", NULL);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *path = g_strdup_printf("%s/bad%u.tar.gz", root, i);
		g_autoptr(GError) error = NULL;

		pack(path, FALSE, cases[i], 2);
		g_assert_null(craft_mod_install_stage(path, mods, &error));
		g_assert_nonnull(error);
		g_test_message("%u: %s", i, error->message);
		/* nothing beside it, and nothing left of it */
		g_assert_cmpuint(entries_in(mods), ==, 0);
		g_assert_cmpuint(entries_in(deep), ==, 1);
	}
	g_assert_false(g_file_test("/tmp/craft-mods-outside", G_FILE_TEST_EXISTS));
	/* more files than any mod has */
	{
		g_autofree Entry *many = g_new0(Entry, CRAFT_MOD_INSTALL_MAX_FILES + 8);
		g_autoptr(GStringChunk) names = g_string_chunk_new(4096);
		g_autofree gchar *path = g_build_filename(root, "many.zip", NULL);
		g_autoptr(GError) error = NULL;

		for (i = 0; i < CRAFT_MOD_INSTALL_MAX_FILES + 8; i++)
		{
			g_autofree gchar *name = g_strdup_printf("f%u", i);

			many[i].name = g_string_chunk_insert(names, name);
			many[i].text = "";
		}
		pack(path, TRUE, many, CRAFT_MOD_INSTALL_MAX_FILES + 8);
		g_assert_null(craft_mod_install_stage(path, mods, &error));
		g_assert_nonnull(error);
	}
	/* cut short, and no archive at all */
	{
		g_autofree gchar *path = g_build_filename(root, "bad5.tar.gz", NULL);
		g_autofree gchar *cut = g_build_filename(root, "cut.tar.gz", NULL);
		g_autofree gchar *data = NULL;
		gsize len = 0;

		g_assert_true(g_file_get_contents(path, &data, &len, NULL));
		g_assert_true(g_file_set_contents(cut, data, (gssize)(len / 2), NULL));
		g_assert_null(craft_mod_install_stage(cut, mods, NULL));
		write_file(root, "text.zip", "not a zip");
		g_free(g_steal_pointer(&path));
		path = g_build_filename(root, "text.zip", NULL);
		g_assert_null(craft_mod_install_stage(path, mods, NULL));
		/* the folder that holds the mods */
		g_assert_null(craft_mod_install_stage(root, mods, NULL));
	}
	g_assert_cmpuint(entries_in(mods), ==, 0);
	bot_rm_rf(root);
}

/* ── buildings ───────────────────────────────────────────────────────── */

/* a hall 38 deep (longer than a chunk) whose front left corner is marked */
static void
write_hall(
	const gchar *root
){
	g_autoptr(GString) s = g_string_new("name: test_hall\nlike: warehouse\n"
	                                    "zones: [downtown, commercial, suburb, industrial, village, crossroads, farm]\n"
	                                    "weight: 1000\nsize: [12, 4, 38]\ndoor: [5, 0]\n"
	                                    "legend:\n  m: moss_block\n  b: bricks\n  s: steel_block\nlayers:\n");
	gint y;
	gint v;

	for (y = 0; y < 4; y++)
	{
		g_string_append(s, "  - [");
		for (v = 0; v < 38; v++)
		{
			const gchar *row = (y == 0 || y == 3) ? "ssssssssssss" : (v == 0) ? (y == 1 ? "mbbbb..bbbbb" : "bbbbb..bbbbb")
			                   : (v == 37) ? "bbbbbbbbbbbb" : "b..........b";

			g_string_append_printf(s, "%s\"%s\"", v > 0 ? ", " : "", row);
		}
		g_string_append(s, "]\n");
	}
	write_file(root, "halls/mod.yaml", "id: halls\nside: server\n");
	write_file(root, "halls/buildings/hall.yaml", s->str);
}

static guint16
gen_block(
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
 * a drawn building stands whole in a new city, over chunk borders, and
 * the world keeps it when the mod is gone
 */
static void
test_building_in_city(void)
{
	g_autofree gchar *root = bot_tmp_dir();
	g_autofree gchar *world = bot_tmp_dir();
	g_autofree gchar *dir = g_build_filename(root, "halls", NULL);
	g_autofree gchar *file = g_build_filename(dir, "buildings", "hall.yaml", NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftWorldGenerator) gen = NULL;
	g_autoptr(CraftWorldGenerator) plain = NULL;
	g_autoptr(CraftBuilding) hall = NULL;
	g_autoptr(GHashTable) chunks = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	g_autoptr(GPtrArray) mods = g_ptr_array_new_with_free_func(g_object_unref);
	guint16 moss = lrg_voxel_block_registry_lookup(reg, "moss_block");
	guint whole = 0;
	guint crossing = 0;
	gint x;
	gint y;
	gint z;

	write_hall(root);
	hall = craft_building_load(file, reg, &error);
	g_assert_no_error(error);
	g_ptr_array_add(mods, craft_mod_new_from_directory(dir, &error));
	g_assert_no_error(error);
	g_assert_cmpint(craft_world_generator_collect_extras(reg, "city2", mods, world, &error), ==, 1);
	g_assert_no_error(error);
	bot_rm_rf(root);                         /* the mod is gone */
	gen = craft_world_generator_new_for_world(reg, "city2", 77, -64, 255, world, &error);
	g_assert_no_error(error);
	for (x = -160; x < 160; x++)
		for (z = -160; z < 160; z++)
			for (y = 60; y < 100; y++)
			{
				static const gint fronts[4][2] = { { 0, 1 }, { 0, -1 }, { 1, 0 }, { -1, 0 } };
				guint k;

				if (gen_block(gen, chunks, x, y, z) != moss)
					continue;
				for (k = 0; k < 4; k++)
				{
					gint dx = fronts[k][0];
					gint dz = fronts[k][1];
					gboolean same = TRUE;
					gint u;
					gint v;
					gint h;

					for (h = 0; h < 4 && same; h++)
						for (v = 0; v < 38 && same; v++)
							for (u = 0; u < 12 && same; u++)
							{
								gint bx = (dx != 0) ? x + dx * v : x + u;
								gint bz = (dx != 0) ? z + u : z + dz * v;

								same = gen_block(gen, chunks, bx, y - 1 + h, bz) == craft_building_cell(hall, u, h, v)->block;
							}
					if (same)
					{
						whole++;
						crossing += (x >> 5 != (x + dx * 37) >> 5 || z >> 5 != (z + dz * 37) >> 5) ? 1u : 0u;
					}
				}
			}
	g_test_message("%u halls stand whole, %u over a chunk border", whole, crossing);
	g_assert_cmpuint(whole, >, 0);
	g_assert_cmpuint(crossing, ==, whole);
	/* a world of the same seed without the mod has none */
	g_hash_table_remove_all(chunks);
	plain = craft_world_generator_new(reg, "city2", 77, -64, 255, &error);
	for (x = -64; x < 64; x++)
		for (z = -64; z < 64; z++)
			for (y = 60; y < 100; y++)
				g_assert_cmpuint(gen_block(plain, chunks, x, y, z), !=, moss);
	bot_rm_rf(world);
}

/* put in a world, taken out of it again, from each side: the same building */
static void
test_building_round_trip(void)
{
	static const gchar *const fronts[] = { "north", "south", "east", "west" };
	g_autofree gchar *world = bot_tmp_dir();
	g_autofree gchar *root = bot_tmp_dir();
	g_autofree gchar *saved = g_build_filename(root, "again.yaml", NULL);
	g_autofree gchar *file = g_build_filename(g_getenv("CRAFT_TEST_SOURCE_DIR") != NULL ? g_getenv("CRAFT_TEST_SOURCE_DIR") : ".",
	                                          "mods", "example_buildings", "buildings", "corner_kiosk.yaml", NULL);
	g_autoptr(GError) error = NULL;
	guint k;

	/* a world with ground to stand on: made, joined and left */
	{
		g_autoptr(CraftServer) server = serve(root, world);
		Bot *b = bot_join(server, "Hero");

		BOT_WAIT(b, bot_block(b, (gint)floor(b->spawn[0]), 64, (gint)floor(b->spawn[2])) > 0);
		bot_free(b);
		craft_server_stop(server, NULL);
	}
	for (k = 0; k < G_N_ELEMENTS(fronts); k++)
	{
		g_autoptr(CraftWorldEdit) edit = craft_world_edit_open(world, &error);
		g_autoptr(CraftBuilding) b = NULL;
		g_autoptr(CraftBuilding) back = NULL;
		g_autoptr(CraftBuilding) again = NULL;
		g_autofree gchar *text = NULL;
		LrgVoxelBlockRegistry *reg;
		CraftBlockPos at = { 0, 0, 0 };
		CraftBlockPos max;
		gint n;
		gint i;

		g_assert_no_error(error);
		reg = craft_world_edit_get_registry(edit);
		b = craft_building_load(file, reg, &error);
		g_assert_no_error(error);
		at.x = 20;                          /* over the border at 32 */
		at.y = 70;
		at.z = 28;
		max.x = at.x + (k >= 2 ? b->size[2] : b->size[0]) - 1;
		max.y = at.y + b->size[1] - 1;
		max.z = at.z + (k >= 2 ? b->size[0] : b->size[2]) - 1;
		g_assert_cmpint(craft_building_place(b, edit, &at, fronts[k], &error), >, 0);
		g_assert_no_error(error);
		back = craft_building_capture(edit, &at, &max, fronts[k], "again", &error);
		g_assert_no_error(error);
		n = b->size[0] * b->size[1] * b->size[2];
		for (i = 0; i < 3; i++)
			g_assert_cmpint(back->size[i], ==, b->size[i]);
		g_assert_cmpint(back->door[0], ==, b->door[0]);
		g_assert_cmpint(back->door[1], ==, b->door[1]);
		for (i = 0; i < n; i++)
		{
			g_assert_cmpuint(back->cells[i].block, ==, b->cells[i].block);
			g_assert_cmpuint(back->cells[i].face, ==, b->cells[i].face);
			g_assert_cmpuint(back->cells[i].state, ==, b->cells[i].state);
		}
		/* and through its file */
		g_free(back->like);
		back->like = g_strdup("store");         /* what a capture cannot know */
		text = craft_building_to_yaml(back, reg);
		g_assert_true(g_file_set_contents(saved, text, -1, NULL));
		again = craft_building_load(saved, reg, &error);
		g_assert_no_error(error);
		for (i = 0; i < n; i++)
			g_assert_cmpmem(&again->cells[i], sizeof again->cells[i], &back->cells[i], sizeof back->cells[i]);
		{
			g_autoptr(GPtrArray) bad = craft_building_check(again, reg);

			g_assert_cmpuint(bad->len, ==, 0);
		}
		/* with its door taken out the way in is the open doorway, found by
		 * itself: the kiosk's, on whichever side the street is */
		{
			g_autoptr(CraftBuilding) open = NULL;
			guint16 door = lrg_voxel_block_registry_lookup(reg, "door");

			for (i = 0; i < n; i++)
				if (b->cells[i].block == door)
				{
					b->cells[i].block = LRG_VOXEL_AIR;
					b->cells[i].face = 0;
					b->cells[i].state = 0;
				}
			g_assert_cmpint(craft_building_place(b, edit, &at, fronts[k], &error), >, 0);
			open = craft_building_capture(edit, &at, &max, fronts[k], "open", &error);
			g_assert_no_error(error);
			g_assert_cmpint(open->door[0], ==, b->door[0]);
			g_assert_cmpint(open->door[1], ==, 0);
		}
		/* clean for the next side */
		g_assert_cmpint(craft_world_edit_fill(edit, &at, &max, LRG_VOXEL_AIR, &error), >=, 0);
		g_assert_true(craft_world_edit_save(edit, &error));
		craft_world_edit_close(edit);
	}
	bot_rm_rf(world);
	bot_rm_rf(root);
}

/* a world keeps a mod's building though the game has one of its name now */
static void
test_same_name(void)
{
	g_autofree gchar *world = bot_tmp_dir();
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftWorldGenerator) gen = NULL;
	g_autoptr(GPtrArray) files = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *at = g_build_filename(world, "halls", "buildings", "hall.yaml", NULL);
	g_autoptr(GString) named = NULL;

	write_hall(world);
	g_assert_true(g_file_get_contents(at, &text, NULL, NULL));
	named = g_string_new(text);
	g_assert_cmpuint(g_string_replace(named, "name: test_hall", "name: warehouse", 1), ==, 1);
	write_file(world, "worldgen/buildings/000-old.yaml", named->str);
	gen = craft_world_generator_new_for_world(reg, "city2", 77, -64, 255, world, &error);
	g_assert_no_error(error);
	g_assert_nonnull(gen);
	/* a new mod with that name is still told */
	g_ptr_array_add(files, g_build_filename(world, "worldgen", "buildings", "000-old.yaml", NULL));
	g_assert_false(craft_world_generator_check_extra(reg, files, NULL, NULL));
	bot_rm_rf(world);
}

/* a world is not left without a mod it cannot open without */
static void
test_needed(void)
{
	const gchar *src = g_getenv("CRAFT_TEST_SOURCE_DIR") != NULL ? g_getenv("CRAFT_TEST_SOURCE_DIR") : ".";
	g_autofree gchar *cars = g_build_filename(src, "mods", "example_bunk_car", NULL);
	g_autofree gchar *world = bot_tmp_dir();
	g_autofree gchar *mode = g_build_filename(world, "moder", NULL);
	g_autoptr(CraftMod) bunk = craft_mod_new_from_directory(cars, NULL);
	g_autoptr(CraftMod) moder = NULL;
	g_autoptr(GHashTable) names = craft_world_mods_dup_cars(bunk);
	g_autoptr(GPtrArray) list = g_hash_table_get_keys_as_ptr_array(names);
	g_autofree gchar *rails = NULL;
	g_autofree gchar *why = NULL;

	g_assert_cmpuint(list->len, >=, 1);
	write_file(world, "moder/mod.yaml", "id: moder\nside: server\n");
	write_file(world, "moder/modes/odd.yaml", "extends: survival\nlabel: Odd\n");
	moder = craft_mod_new_from_directory(mode, NULL);
	write_file(world, "level.yaml", "mode: \"survival\"\n");
	g_assert_null(craft_world_mods_dup_need(world, bunk));
	g_assert_null(craft_world_mods_dup_need(world, moder));
	rails = g_strdup_printf("trains:\n  - id: 1\n    cars:\n      - kind: \"boxcar\"\n      - kind: \"%s\"\n", (const gchar *)list->pdata[0]);
	write_file(world, "railways.yaml", rails);
	write_file(world, "level.yaml", "mode: \"odd\"\n");
	why = craft_world_mods_dup_need(world, bunk);
	g_assert_nonnull(why);
	g_assert_nonnull(strstr(why, list->pdata[0]));
	g_free(why);
	why = craft_world_mods_dup_need(world, moder);
	g_assert_nonnull(why);
	g_assert_nonnull(strstr(why, "odd"));
	bot_rm_rf(world);
}

/* the world's own mode, changed under it; and code that ends for good */
static void
test_reload_fails(void)
{
	g_autofree gchar *root = bot_tmp_dir();
	g_autofree gchar *world = bot_tmp_dir();
	g_autofree gchar *flag = g_build_filename(root, "stop", NULL);
	g_autofree gchar *body = g_strdup_printf("return !g_file_test(\"%s\", G_FILE_TEST_EXISTS);", flag);
	g_autoptr(CraftServer) server = NULL;
	Bot *b;

	write_code_mod(root, "1", "one", "chatter", body);
	write_file(root, "moder/mod.yaml", "id: moder\nside: server\n");
	write_file(root, "moder/factions.yaml", "factions:\n  oddfolk: { label: Odd folk }\n");
	write_file(root, "moder/modes/survival.yaml", "label: Survival\ndescription: Ours\n");
	server = serve(root, world);
	b = bot_join(server, "Hero");
	/* 1. a class nobody registers: refused, and the mode there was goes on */
	write_file(root, "moder/modes/survival.yaml", "label: Survival\nclass: nobody-has-this\n");
	type(b, "/mods reload moder");
	BOT_WAIT(b, bot_chat_contains(b, "nobody-has-this"));
	type(b, "/chatter");
	BOT_WAIT(b, bot_chat_contains(b, "one"));
	write_file(root, "moder/modes/survival.yaml", "label: Survival\n");
	/* 2. neither the new code nor the old starts: that is what is said */
	write_file(root, "stop", "");
	write_code_mod(root, "2", "two", "chatter", body);
	type(b, "/mods reload talker");
	BOT_WAIT(b, bot_chat_contains(b, "(it has stopped)"));
	g_assert_false(bot_chat_contains(b, "goes on running"));
	g_ptr_array_set_size(b->chat, 0);
	type(b, "/chatter");
	BOT_WAIT(b, bot_chat_contains(b, "nknown command"));
	bot_free(b);
	craft_server_stop(server, NULL);
	bot_rm_rf(world);
	bot_rm_rf(root);
}

/* what a mod says of itself cannot rewrite the line it is shown in */
static void
test_plain_text(void)
{
	g_autofree gchar *root = bot_tmp_dir();
	g_autofree gchar *mods = g_build_filename(root, "mods", NULL);
	g_autofree gchar *src = g_build_filename(root, "src", NULL);
	g_autofree gchar *old = g_build_filename(mods, "renamed", NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftMod) staged = NULL;

	write_file(src, "mod.yaml", "id: turner\nname: \"A\\u202Eb\\u009Bc\\e[2J\"\nside: server\n");
	staged = craft_mod_install_stage(src, mods, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(craft_mod_get_name(staged), ==, "Ab c [2J");
	/* the same mod under another folder's name: not a second one beside it */
	write_file(old, "mod.yaml", "id: turner\nside: server\n");
	g_assert_null(craft_mod_install_finish(staged, mods, TRUE, &error));
	g_assert_nonnull(error);
	g_assert_nonnull(strstr(error->message, "renamed"));
	craft_mod_install_cancel(staged);
	bot_rm_rf(root);
}

/* every example, and every template, has no mistakes; mistakes are told */
static void
test_check(void)
{
	static const gchar *const kinds[] = { "data", "code", "hud", "mode", "building" };
	const gchar *src = g_getenv("CRAFT_TEST_SOURCE_DIR") != NULL ? g_getenv("CRAFT_TEST_SOURCE_DIR") : ".";
	g_autofree gchar *mods = g_build_filename(src, "mods", NULL);
	g_autofree gchar *tool = g_build_filename(src, "tools", "craft-newmod.sh", NULL);
	g_autofree gchar *root = bot_tmp_dir();
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autoptr(GPtrArray) dirs = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GDir) dir = g_dir_open(mods, 0, NULL);
	const gchar *name;
	guint i;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
		g_ptr_array_add(dirs, g_build_filename(mods, name, NULL));
	g_assert_cmpuint(dirs->len, >=, 8);
	for (i = 0; i < G_N_ELEMENTS(kinds); i++)
	{
		g_autofree gchar *id = g_strdup_printf("new_%s", kinds[i]);
		gchar *argv[] = { tool, "--kind", (gchar *)kinds[i], "--author", "A \"B\" \\c: #d", "--dir", root, id, NULL };
		gint status = -1;

		g_assert_true(g_spawn_sync(NULL, argv, NULL, G_SPAWN_STDOUT_TO_DEV_NULL, NULL, NULL, NULL, NULL, &status, NULL));
		g_assert_cmpint(status, ==, 0);
		g_ptr_array_add(dirs, g_build_filename(root, id, NULL));
	}
	for (i = 0; i < dirs->len; i++)
	{
		g_autoptr(GPtrArray) problems = g_ptr_array_new_with_free_func(g_free);
		g_autoptr(CraftMod) mod = craft_server_check_mod(config, g_ptr_array_index(dirs, i), problems);

		if (problems->len > 0)
			g_error("%s: %s", (const gchar *)g_ptr_array_index(dirs, i), (const gchar *)g_ptr_array_index(problems, 0));
		g_assert_nonnull(mod);
		if (g_str_has_prefix(craft_mod_get_id(mod), "new_"))
			g_assert_cmpstr(craft_mod_get_author(mod), ==, "A \"B\" \\c: #d");
	}
	/* a mistake of each kind */
	{
		static const struct { const gchar *file; const gchar *text; const gchar *said; } wrong[] = {
			{ "recipes/a.yaml", "recipes:\n  - { type: shapeless, ingredients: [no_such_thing], result: flint }\n", NULL },
			{ "modes/m.yaml", "extends: no-such-mode\n", NULL },
			{ "guides/g.yaml", "extends: no-such-guide\n", NULL },
			{ "buildings/b.yaml", "name: b\nsize: [5, 5]\n", NULL },
			{ "sites/s.yaml", "name: s\ntracks:\n  - { from: -63, to: 5, at: 1, join: west }\n", NULL },
			{ "rolling-stock.yaml", "stock:\n  - { name: living_car }\n", NULL },
			/* 0.81's review: a lot too small divided by zero */
			{ "sites/t.yaml", "name: t\narea: [-20, -8, 60, 60]\ndraw:\n  - { building: [10, 14, 15, 18], name: factory, face: north }\n", "blocks along its front" },
			{ "factions.yaml", "people:\n  zombie: { faction: raiders }\n", NULL },
			{ "factions.yaml", "people:\n  \"a}b\": { faction: raiders }\n", NULL },
			{ "factions.yaml", "factions:\n  \"a: b\": { label: X }\n", NULL },
			{ "loadouts.yaml", "loadouts:\n  \"a, b\": { melee: knife }\n", NULL },
		};

		for (i = 0; i < G_N_ELEMENTS(wrong); i++)
		{
			g_autofree gchar *at = g_strdup_printf("%s/wrong%u", root, i);
			g_autoptr(GPtrArray) problems = g_ptr_array_new_with_free_func(g_free);
			g_autoptr(CraftMod) mod = NULL;

			write_file(at, "mod.yaml", "id: wrong\nside: both\n");
			write_file(at, wrong[i].file, wrong[i].text);
			mod = craft_server_check_mod(config, at, problems);
			g_test_message("%s: %s", wrong[i].file, problems->len > 0 ? (const gchar *)g_ptr_array_index(problems, 0) : "nothing");
			g_assert_cmpuint(problems->len, >, 0);
			if (wrong[i].said != NULL)
				g_assert_nonnull(strstr(g_ptr_array_index(problems, 0), wrong[i].said));
		}
	}
	bot_rm_rf(root);
}

int
main(
	int   argc,
	char *argv[]
){
	gint status;

	/* compiled mods go to a scratch cache, not the user's */
	cache_root = g_dir_make_tmp("craft-mods-cache-XXXXXX", NULL);
	g_setenv("XDG_CACHE_HOME", cache_root, TRUE);
	g_setenv("XDG_DATA_HOME", cache_root, TRUE);
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/mods/server-mod", test_server_mod);
	g_test_add_func("/mods/data-mod", test_data_mod);
	g_test_add_func("/mods/mode-mods", test_mode_mods);
	g_test_add_func("/mods/sides-and-sharing", test_sides_and_sharing);
	g_test_add_func("/mods/reload-code", test_reload_code);
	g_test_add_func("/mods/reload-data", test_reload_data);
	g_test_add_func("/mods/install", test_install);
	g_test_add_func("/mods/install-hostile", test_install_hostile);
	g_test_add_func("/mods/building-in-city", test_building_in_city);
	g_test_add_func("/mods/building-round-trip", test_building_round_trip);
	g_test_add_func("/mods/check", test_check);
	g_test_add_func("/mods/same-name", test_same_name);
	g_test_add_func("/mods/needed", test_needed);
	g_test_add_func("/mods/reload-fails", test_reload_fails);
	g_test_add_func("/mods/plain-text", test_plain_text);
	status = g_test_run();
	bot_rm_rf(cache_root);
	g_free(cache_root);
	return status;
}
