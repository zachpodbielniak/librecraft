/* test-mods.c - mods: discovery, sides, crispy compilation, data, sharing
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <librecraft.h>

#include "craft-test-bot.h"

#include <math.h>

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

	/* example_command (code) and example_recipes (data); example_hud is client side */
	loaded = craft_server_get_mods(server);
	g_assert_nonnull(loaded);
	g_assert_cmpuint(loaded->len, ==, 2);
	g_assert_cmpstr(craft_mod_get_id(g_ptr_array_index(loaded, 0)), ==, "example_command");
	g_assert_cmpstr(craft_mod_get_id(g_ptr_array_index(loaded, 1)), ==, "example_recipes");

	b = bot_join(server, "Hero");
	BOT_WAIT(b, bot_chat_contains(b, "Welcome, Hero! Try /hello."));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/hello oil is up"));
	BOT_WAIT(b, bot_chat_contains(b, "Hello, Hero! You said: oil is up"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/mods"));
	BOT_WAIT(b, bot_chat_contains(b, "mods: example_command 1.0 example_recipes 1.0"));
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
	g_assert_cmpuint(craft_recipe_book_get_count(book), ==, before + 1);
	r = craft_recipe_book_find(book, grid, 2);
	g_assert_nonnull(r);
	{
		CraftItemStack out = { 0, 0, 0, 0 };

		craft_recipe_get_result(r, &out);
		g_assert_cmpuint(out.item, ==, craft_item_registry_lookup(items, "flint"));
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

int
main(
	int   argc,
	char *argv[]
){
	gint status;

	/* compiled mods go to a scratch cache, not the user's */
	cache_root = g_dir_make_tmp("craft-mods-cache-XXXXXX", NULL);
	g_setenv("XDG_CACHE_HOME", cache_root, TRUE);
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/mods/server-mod", test_server_mod);
	g_test_add_func("/mods/data-mod", test_data_mod);
	g_test_add_func("/mods/sides-and-sharing", test_sides_and_sharing);
	status = g_test_run();
	bot_rm_rf(cache_root);
	g_free(cache_root);
	return status;
}
