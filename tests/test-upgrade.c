/* test-upgrade.c - world backups and the format upgrade chain
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <librecraft.h>

#include <glib/gstdio.h>
#include <string.h>


/* whether a level.yaml's text is at the current world format (the chain runs to the end) */
static gboolean
has_current_format(
	const gchar *text
){
	g_autofree gchar *line = g_strdup_printf("format: %u\n", (guint)CRAFT_WORLD_FORMAT_VERSION);

	return text != NULL && strstr(text, line) != NULL;
}

static gchar *
tmp_dir(void)
{
	g_autoptr(GError) error = NULL;
	gchar *d = g_dir_make_tmp("craft-upgrade-XXXXXX", &error);

	g_assert_no_error(error);
	return d;
}

static void
rm_rf(
	const gchar *path
){
	g_autoptr(GDir) d = g_dir_open(path, 0, NULL);
	const gchar *n;

	while (d != NULL && (n = g_dir_read_name(d)) != NULL)
	{
		g_autofree gchar *c = g_build_filename(path, n, NULL);

		if (g_file_test(c, G_FILE_TEST_IS_DIR))
			rm_rf(c);
		else
			g_remove(c);
	}
	g_rmdir(path);
}

static void
write_file(
	const gchar *dir,
	const gchar *rel,
	const gchar *text
){
	g_autofree gchar *path = g_build_filename(dir, rel, NULL);
	g_autofree gchar *parent = g_path_get_dirname(path);

	g_mkdir_with_parents(parent, 0755);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

static gchar *
read_file(
	const gchar *dir,
	const gchar *rel
){
	g_autofree gchar *path = g_build_filename(dir, rel, NULL);
	gchar *text = NULL;

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	return text;
}

/* a world as librecraft 0.1.0 wrote it: level.yaml without `format` */
static gchar *
make_v1_world(
	const gchar *parent
){
	gchar *dir = g_build_filename(parent, "oldworld", NULL);

	write_file(dir, "level.yaml",
	           "# librecraft world\nname: \"oldworld\"\nseed: 42\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 66, 0.5]\ngame_mode: creative\ndifficulty: normal\n"
	           "hardcore: false\ntime: 2000\ncreated: \"2026-12-01T00:00:00Z\"\nversion: \"0.1.0\"\n");
	write_file(dir, "players/Ancient.yaml",
	           "# librecraft player\nname: \"Ancient\"\nposition: [3.5, 66, 3.5]\nyaw: 10\npitch: 0\n"
	           "game_mode: creative\n");
	write_file(dir, "regions/notes.txt", "region files would be here\n");
	return dir;
}

/* a world as librecraft 0.3.0 wrote it: format 2, a furnace placed */
static gchar *
make_v2_world(
	const gchar *parent
){
	gchar *dir = g_build_filename(parent, "v2world", NULL);

	write_file(dir, "level.yaml",
	           "# librecraft world\nformat: 2\nname: \"v2world\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 66, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-18T00:00:00Z\"\nversion: \"0.3.0\"\n");
	write_file(dir, "players/Smith.yaml",
	           "# librecraft player\nname: \"Smith\"\nposition: [3.5, 66, 3.5]\nyaw: 0\npitch: 0\n"
	           "game_mode: survival\nhealth: 18\nfood: 20\ninventory: []\n");
	return dir;
}

/* ── backups ─────────────────────────────────────────────────────────── */

static void
test_backup_roundtrip(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = make_v1_world(root);
	g_autofree gchar *archive = NULL;
	g_autofree gchar *back = g_build_filename(root, "restored", NULL);
	g_autofree gchar *magic = NULL;
	g_autofree gchar *player = NULL;
	g_autoptr(GError) error = NULL;
	gsize len;

	/* the lock file is never archived */
	write_file(world, "session.lock", "");
	archive = craft_world_backup_create(world, NULL, "test", &error);
	g_assert_no_error(error);
	g_assert_true(g_str_has_suffix(archive, ".tar.zst"));
	g_assert_true(strstr(archive, "/backups/oldworld-test-") != NULL);
	/* zstd frame magic: 28 b5 2f fd */
	g_assert_true(g_file_get_contents(archive, &magic, &len, NULL));
	g_assert_cmpuint(len, >, 4);
	g_assert_cmpint((guint8)magic[0], ==, 0x28);
	g_assert_cmpint((guint8)magic[1], ==, 0xb5);
	g_assert_cmpint((guint8)magic[2], ==, 0x2f);
	g_assert_cmpint((guint8)magic[3], ==, 0xfd);

	g_assert_true(craft_world_backup_restore(archive, back, &error));
	g_assert_no_error(error);
	player = read_file(back, "players/Ancient.yaml");
	g_assert_nonnull(strstr(player, "Ancient"));
	{
		g_autofree gchar *lock = g_build_filename(back, "session.lock", NULL);

		g_assert_false(g_file_test(lock, G_FILE_TEST_EXISTS));
	}

	/* restoring over a changed world puts it back exactly */
	write_file(world, "players/Ancient.yaml", "garbage: true\n");
	write_file(world, "stray.txt", "should vanish\n");
	g_assert_true(craft_world_backup_restore(archive, world, &error));
	g_assert_no_error(error);
	{
		g_autofree gchar *again = read_file(world, "players/Ancient.yaml");
		g_autofree gchar *stray = g_build_filename(world, "stray.txt", NULL);

		g_assert_nonnull(strstr(again, "position"));
		g_assert_false(g_file_test(stray, G_FILE_TEST_EXISTS));
	}
	rm_rf(root);
}

/* ── the chain ───────────────────────────────────────────────────────── */

typedef struct
{
	GString *order;   /* which steps ran, in order */
	guint    fail_at; /* a step that fails (0: none) */
} Trace;

static gboolean
add_key(
	YamlMapping  *root,
	gpointer      user_data,
	GError      **error
){
	(void)error;
	yaml_mapping_set_string_member(root, user_data, "yes");
	return TRUE;
}

/*
 * test_step:
 *
 * Each test step records itself and leaves a mark (`stepN: yes`) in
 * level.yaml, so the test sees the order and the cumulative result.
 */
static gboolean
test_step(
	CraftWorldUpgradeContext  *ctx,
	gpointer                   user_data,
	GError                   **error
){
	Trace *t = user_data;
	g_autofree gchar *path = g_build_filename(ctx->world_dir, "level.yaml", NULL);
	g_autofree gchar *key = g_strdup_printf("step%u", ctx->from_version);

	g_string_append_printf(t->order, "%u>%u ", ctx->from_version, ctx->to_version);
	/* the world is exactly the step's input format */
	g_assert_cmpuint(craft_world_read_format_version(ctx->world_dir, NULL), ==, ctx->from_version);
	if (t->fail_at == ctx->from_version)
	{
		/* half-done damage the restore must undo */
		write_file(ctx->world_dir, "players/Ancient.yaml", "half: converted\n");
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_FAILED, "step %u exploded", ctx->from_version);
		return FALSE;
	}
	return craft_world_upgrade_edit_yaml(path, add_key, key, error);
}

static CraftWorldUpgrader *
four_step_upgrader(
	Trace *t
){
	CraftWorldUpgrader *u = craft_world_upgrader_new(1);
	guint v;

	for (v = 1; v <= 4; v++)
		craft_world_upgrader_add_step(u, v, "test step", test_step, t, NULL);
	return u;
}

/* a world four formats behind goes through every converter, in order, once */
static void
test_chain_several_versions(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = make_v1_world(root);
	Trace t = { g_string_new(NULL), 0 };
	g_autoptr(CraftWorldUpgrader) u = four_step_upgrader(&t);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *backup = NULL;
	g_autofree gchar *level = NULL;

	g_assert_cmpuint(craft_world_upgrader_get_target_version(u), ==, 5);
	g_assert_cmpuint(craft_world_read_format_version(world, NULL), ==, 1);
	g_assert_true(craft_world_upgrader_upgrade(u, world, &backup, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(t.order->str, ==, "1>2 2>3 3>4 4>5 ");
	g_assert_cmpuint(craft_world_read_format_version(world, NULL), ==, 5);
	level = read_file(world, "level.yaml");
	g_assert_nonnull(strstr(level, "step1:"));
	g_assert_nonnull(strstr(level, "step4:"));
	/* comments survive the edits */
	g_assert_nonnull(strstr(level, "# librecraft world"));
	g_assert_nonnull(backup);
	g_assert_true(strstr(backup, "-v1-") != NULL);
	g_assert_true(g_file_test(backup, G_FILE_TEST_IS_REGULAR));

	/* a current world is left alone: no steps, no backup */
	g_string_truncate(t.order, 0);
	g_clear_pointer(&backup, g_free);
	g_assert_true(craft_world_upgrader_upgrade(u, world, &backup, &error));
	g_assert_null(backup);
	g_assert_cmpstr(t.order->str, ==, "");

	/* a world from the middle starts where it is */
	g_assert_true(craft_world_write_format_version(world, 3, &error));
	g_assert_true(craft_world_upgrader_upgrade(u, world, NULL, &error));
	g_assert_cmpstr(t.order->str, ==, "3>4 4>5 ");
	g_string_free(t.order, TRUE);
	rm_rf(root);
}

/* a missing converter is found before anything changes */
static void
test_chain_gap(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = make_v1_world(root);
	Trace t = { g_string_new(NULL), 0 };
	g_autoptr(CraftWorldUpgrader) u = craft_world_upgrader_new(1);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *backups = g_build_filename(root, "backups", NULL);

	craft_world_upgrader_add_step(u, 1, "a", test_step, &t, NULL);
	craft_world_upgrader_add_step(u, 3, "c", test_step, &t, NULL);
	g_assert_false(craft_world_upgrader_upgrade(u, world, NULL, &error));
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_VERSION_MISMATCH);
	g_assert_cmpstr(t.order->str, ==, "");
	g_assert_cmpuint(craft_world_read_format_version(world, NULL), ==, 1);
	g_assert_false(g_file_test(backups, G_FILE_TEST_EXISTS));
	g_string_free(t.order, TRUE);
	rm_rf(root);
}

/* a world from a newer game is refused untouched */
static void
test_newer_world(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = make_v1_world(root);
	g_autoptr(CraftWorldUpgrader) u = craft_world_upgrader_new_default();
	g_autoptr(GError) error = NULL;

	g_assert_true(craft_world_write_format_version(world, CRAFT_WORLD_FORMAT_VERSION + 7, &error));
	g_assert_false(craft_world_upgrader_upgrade(u, world, NULL, &error));
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_VERSION_MISMATCH);
	g_assert_nonnull(strstr(error->message, "newer"));
	rm_rf(root);
}

/* a failing step leaves the world exactly as it was, and says where the backup is */
static void
test_failure_restores(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = make_v1_world(root);
	Trace t = { g_string_new(NULL), 3 };
	g_autoptr(CraftWorldUpgrader) u = four_step_upgrader(&t);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *player = NULL;
	g_autofree gchar *level = NULL;

	g_assert_false(craft_world_upgrader_upgrade(u, world, NULL, &error));
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD);
	g_assert_nonnull(strstr(error->message, "step 3 exploded"));
	g_assert_nonnull(strstr(error->message, ".tar.zst"));
	g_assert_cmpstr(t.order->str, ==, "1>2 2>3 3>4 ");
	/* back to format 1, steps 1 and 2 undone, the half-converted player restored */
	g_assert_cmpuint(craft_world_read_format_version(world, NULL), ==, 1);
	level = read_file(world, "level.yaml");
	g_assert_null(strstr(level, "step1"));
	player = read_file(world, "players/Ancient.yaml");
	g_assert_nonnull(strstr(player, "position"));
	g_string_free(t.order, TRUE);
	rm_rf(root);
}

/* the real chain: a 0.1.0 world opens in today's server */
static void
test_real_v1_world(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = make_v1_world(root);
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *player = NULL;
	g_autofree gchar *backups = g_build_filename(root, "backups", NULL);

	{
		g_autoptr(CraftServer) server = craft_server_new(config, world);

		g_assert_true(craft_server_start(server, FALSE, &error));
		g_assert_no_error(error);
		craft_server_stop(server, NULL);
	}
	g_assert_cmpuint(craft_world_read_format_version(world, NULL), ==, CRAFT_WORLD_FORMAT_VERSION);
	player = read_file(world, "players/Ancient.yaml");
	g_assert_nonnull(strstr(player, "health: 20"));
	g_assert_nonnull(strstr(player, "inventory"));
	g_assert_nonnull(strstr(player, "# librecraft player"));
	g_assert_true(g_file_test(backups, G_FILE_TEST_IS_DIR));
	{
		g_autoptr(CraftLevelInfo) level = NULL;
		g_autofree gchar *path = g_build_filename(world, "level.yaml", NULL);

		level = craft_level_info_load(path, &error);
		g_assert_no_error(error);
		g_assert_cmpuint(level->seed, ==, 42);
		g_assert_cmpint(level->max_y, ==, 255);
	}
	rm_rf(root);
}

/* a 0.3.0 (format 2) world gains blockdata/ and keeps its players */
static void
test_real_v2_world(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = make_v2_world(root);
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *player = NULL;
	g_autofree gchar *blockdata = g_build_filename(world, "blockdata", NULL);

	g_assert_cmpuint(craft_world_read_format_version(world, NULL), ==, 2);
	{
		g_autoptr(CraftServer) server = craft_server_new(config, world);

		g_assert_true(craft_server_start(server, FALSE, &error));
		g_assert_no_error(error);
		craft_server_stop(server, NULL);
	}
	g_assert_cmpuint(craft_world_read_format_version(world, NULL), ==, CRAFT_WORLD_FORMAT_VERSION);
	g_assert_true(g_file_test(blockdata, G_FILE_TEST_IS_DIR));
	{
		g_autofree gchar *oil = read_file(world, "oil.yaml");

		g_assert_nonnull(strstr(oil, "reservoirs"));
	}
	player = read_file(world, "players/Smith.yaml");
	g_assert_nonnull(strstr(player, "health: 18"));
	rm_rf(root);
}

/* a 0.8.0 (format 5) world: its chest contents renumbered past the new block, and named */
static void
test_real_v5_world(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v5world", NULL);
	g_autofree gchar *section = NULL;
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgVoxelBlockRegistry) blocks = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftItemRegistry) items = craft_item_registry_load(blocks, NULL, NULL);
	g_autoptr(GVariant) file = NULL;
	g_autoptr(GVariant) after = NULL;
	g_autoptr(GVariant) entities = NULL;
	g_autoptr(GVariant) state = NULL;
	g_autoptr(GVariant) slots = NULL;
	g_autoptr(GVariant) names = NULL;
	g_autofree gchar *contents = NULL;
	gsize length;
	guint16 beef = craft_item_registry_lookup(items, "cooked_beef");
	guint16 stone = craft_item_registry_lookup(items, "stone");
	guint16 id;
	guint16 count;
	guint16 damage;
	const gchar *name;

	/* 1. the world as 0.8.0 left it: cooked_beef was one id lower then */
	write_file(world, "level.yaml",
	           "# librecraft world\nformat: 5\nname: \"v5world\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 66, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-18T00:00:00Z\"\nversion: \"0.8.0\"\n");
	write_file(world, "oil.yaml", "reservoirs: []\n");
	write_file(world, "computers/.keep", "");
	{
		GVariantBuilder slots_b;
		GVariantDict chest;
		GVariantBuilder ents;
		GVariantBuilder root_b;

		g_variant_builder_init(&slots_b, G_VARIANT_TYPE("a(qqq)"));
		/* cooked_beef in 0.8's numbering: 57 blocks, then items.yaml entry 26 */
		g_variant_builder_add(&slots_b, "(qqq)", (guint16)84, (guint16)5, (guint16)0);
		g_variant_builder_add(&slots_b, "(qqq)", stone, (guint16)9, (guint16)0);
		g_variant_builder_add(&slots_b, "(qqq)", (guint16)0, (guint16)0, (guint16)0);
		g_variant_dict_init(&chest, NULL);
		g_variant_dict_insert_value(&chest, "items", g_variant_builder_end(&slots_b));
		g_variant_builder_init(&ents, G_VARIANT_TYPE("a(iiisa{sv})"));
		g_variant_builder_add(&ents, "(iiis@a{sv})", 1, 65, 1, "chest", g_variant_dict_end(&chest));
		g_variant_builder_init(&root_b, G_VARIANT_TYPE("a((iii)v)"));
		g_variant_builder_add(&root_b, "((iii)v)", 0, 2, 0,
		                      g_variant_new("(@a(iiisa{sv})@a(iiiu))", g_variant_builder_end(&ents),
		                                    g_variant_new_array(G_VARIANT_TYPE("(iiiu)"), NULL, 0)));
		file = g_variant_ref_sink(g_variant_builder_end(&root_b));
		section = g_build_filename(world, "blockdata", "s.0.0.gvariant", NULL);
		write_file(world, "blockdata/s.0.0.gvariant", "");
		g_assert_true(g_file_set_contents(section, g_variant_get_data(file), (gssize)g_variant_get_size(file), NULL));
	}

	/* 2. opened by this build */
	{
		g_autoptr(CraftServer) server = craft_server_new(config, world);

		g_assert_true(craft_server_start(server, FALSE, &error));
		g_assert_no_error(error);
		craft_server_stop(server, NULL);
	}
	g_assert_cmpuint(craft_world_read_format_version(world, NULL), ==, CRAFT_WORLD_FORMAT_VERSION);

	/* 3. the beef is beef again, the stone stone, and both are named */
	g_assert_true(g_file_get_contents(section, &contents, &length, NULL));
	after = g_variant_ref_sink(g_variant_new_from_data(G_VARIANT_TYPE("a((iii)v)"), contents, length, FALSE, NULL, NULL));
	{
		g_autoptr(GVariant) chunk = g_variant_get_child_value(after, 0);
		g_autoptr(GVariant) boxed = g_variant_get_child_value(chunk, 1);
		g_autoptr(GVariant) data = g_variant_get_variant(boxed);

		entities = g_variant_get_child_value(data, 0);
	}
	g_variant_get_child(entities, 0, "(iii&s@a{sv})", NULL, NULL, NULL, NULL, &state);
	slots = g_variant_lookup_value(state, "items", G_VARIANT_TYPE("a(qqq)"));
	names = g_variant_lookup_value(state, "item-names", G_VARIANT_TYPE("as"));
	g_assert_nonnull(names);
	g_variant_get_child(slots, 0, "(qqq)", &id, &count, &damage);
	g_assert_cmpuint(id, ==, beef);
	g_assert_cmpuint(count, ==, 5);
	g_variant_get_child(names, 0, "&s", &name);
	g_assert_cmpstr(name, ==, "cooked_beef");
	g_variant_get_child(slots, 1, "(qqq)", &id, &count, &damage);
	g_assert_cmpuint(id, ==, stone);
	g_variant_get_child(names, 1, "&s", &name);
	g_assert_cmpstr(name, ==, "stone");
	g_variant_get_child(names, 2, "&s", &name);
	g_assert_cmpstr(name, ==, "");
	rm_rf(root);
}

/* a format 5 world on disk, with @section as blockdata/s.0.0.gvariant (the raw bytes) */
static gchar *
make_v5_world(
	const gchar  *root,
	const guint8 *section,
	gsize         length
){
	g_autofree gchar *world = g_build_filename(root, "v5world", NULL);
	g_autofree gchar *path = NULL;

	write_file(world, "level.yaml",
	           "# librecraft world\nformat: 5\nname: \"v5world\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 66, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-18T00:00:00Z\"\nversion: \"0.8.0\"\n");
	write_file(world, "oil.yaml", "reservoirs: []\n");
	write_file(world, "computers/.keep", "");
	write_file(world, "blockdata/s.0.0.gvariant", "");
	path = g_build_filename(world, "blockdata", "s.0.0.gvariant", NULL);
	g_assert_true(g_file_set_contents(path, (const gchar *)section, (gssize)length, NULL));
	return g_steal_pointer(&world);
}

/* a chest's section: one entity with @slots (and @names when given) */
static GVariant *
chest_section(
	GVariant *slots,
	GVariant *names,
	GVariant *extra_chunk
){
	GVariantDict chest;
	GVariantBuilder ents;
	GVariantBuilder root_b;

	g_variant_dict_init(&chest, NULL);
	g_variant_dict_insert_value(&chest, "items", slots);
	if (names != NULL)
		g_variant_dict_insert_value(&chest, "item-names", names);
	g_variant_builder_init(&ents, G_VARIANT_TYPE("a(iiisa{sv})"));
	g_variant_builder_add(&ents, "(iiis@a{sv})", 1, 65, 1, "chest", g_variant_dict_end(&chest));
	g_variant_builder_init(&root_b, G_VARIANT_TYPE("a((iii)v)"));
	g_variant_builder_add(&root_b, "((iii)v)", 0, 2, 0,
	                      g_variant_new("(@a(iiisa{sv})@a(iiiu))", g_variant_builder_end(&ents),
	                                    g_variant_new_array(G_VARIANT_TYPE("(iiiu)"), NULL, 0)));
	if (extra_chunk != NULL)
		g_variant_builder_add(&root_b, "((iii)v)", 5, 5, 5, extra_chunk);
	return g_variant_ref_sink(g_variant_builder_end(&root_b));
}

/* opens @world in a server; returns whether it started */
static gboolean
open_once(
	const gchar  *world,
	GError      **error
){
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autoptr(CraftServer) server = craft_server_new(config, world);
	gboolean ok = craft_server_start(server, FALSE, error);

	if (ok)
		craft_server_stop(server, NULL);
	return ok;
}

/* a damaged blockdata file stops the upgrade (and the world is put back), it is not guessed at */
/* format 6 (0.14): `generator: default` becomes `classic`, the rest stays */
static void
test_real_v6_world(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v6world", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autoptr(GError) error = NULL;

	write_file(world, "level.yaml",
	           "# librecraft world\nformat: 6\nname: \"v6world\"\nseed: 7\ngenerator: default  # the old name\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-18T00:00:00Z\"\nversion: \"0.14.1\"\n");
	write_file(world, "oil.yaml", "reservoirs: []\n");
	write_file(world, "computers/.keep", "");
	write_file(world, "blockdata/.keep", "");
	{
		g_autoptr(CraftServer) server = craft_server_new(config, world);

		g_assert_true(craft_server_start(server, FALSE, &error));
		g_assert_no_error(error);
		craft_server_stop(server, NULL);
	}
	g_assert_cmpuint(craft_world_read_format_version(world, NULL), ==, CRAFT_WORLD_FORMAT_VERSION);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "generator: classic"));
	g_assert_null(strstr(text, "generator: default"));
	g_assert_nonnull(strstr(text, "seed: 7"));
}

/* format 7 (0.15 .. 0.19): the old flowing water and lava become simulated fluid holding as much as they looked */
static void
test_real_v7_world(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v7world", NULL);
	g_autofree gchar *regions = NULL;
	g_autoptr(LrgVoxelBlockRegistry) blocks = craft_blocks_load(NULL, NULL);
	guint16 water = lrg_voxel_block_registry_lookup(blocks, "water");
	guint16 lava = lrg_voxel_block_registry_lookup(blocks, "lava");
	guint16 stone = lrg_voxel_block_registry_lookup(blocks, "stone");
	g_autoptr(GError) error = NULL;

	write_file(world, "level.yaml",
	           "format: 7\nname: \"v7world\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-18T00:00:00Z\"\nversion: \"0.19.0\"\n");
	write_file(world, "oil.yaml", "reservoirs: []\n");
	write_file(world, "computers/.keep", "");
	write_file(world, "blockdata/.keep", "");
	/* a far chunk (no player loads it) with a source, flows and lava */
	regions = g_build_filename(world, "regions", NULL);
	g_assert_cmpint(g_mkdir_with_parents(regions, 0755), ==, 0);
	{
		g_autoptr(LrgVoxelRegionStore) store = lrg_voxel_region_store_new(regions);
		g_autoptr(LrgVoxelChunk) chunk = lrg_voxel_chunk_new();
		g_autoptr(LrgVoxelChunk) dry = lrg_voxel_chunk_new();

		lrg_voxel_region_store_set_registry(store, blocks);
		lrg_voxel_chunk_set(chunk, 0, 0, 0, water);
		lrg_voxel_chunk_set(chunk, 1, 0, 0, lrg_voxel_block_registry_lookup(blocks, "water_flow_1"));
		lrg_voxel_chunk_set(chunk, 7, 0, 0, lrg_voxel_block_registry_lookup(blocks, "water_flow_7"));
		lrg_voxel_chunk_set(chunk, 0, 5, 0, lrg_voxel_block_registry_lookup(blocks, "lava_flow_2"));
		lrg_voxel_chunk_set(chunk, 3, 3, 3, stone);
		lrg_voxel_chunk_set(dry, 4, 4, 4, stone);
		g_assert_true(lrg_voxel_region_store_save_chunk(store, 300, 0, 300, chunk, &error));
		g_assert_true(lrg_voxel_region_store_save_chunk(store, 301, 0, 300, dry, &error));
		g_assert_true(lrg_voxel_region_store_flush(store, &error));
		g_assert_no_error(error);
	}
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(craft_world_read_format_version(world, NULL), ==, CRAFT_WORLD_FORMAT_VERSION);
	{
		g_autoptr(LrgVoxelRegionStore) store = lrg_voxel_region_store_new(regions);
		g_autoptr(LrgVoxelChunk) chunk = NULL;
		g_autoptr(LrgVoxelChunk) dry = NULL;

		lrg_voxel_region_store_set_registry(store, blocks);
		g_assert_true(lrg_voxel_region_store_load_chunk(store, 300, 0, 300, &chunk, &error));
		g_assert_nonnull(chunk);
		/* the source is full and still (state 0); flows hold what they showed */
		g_assert_cmpuint(lrg_voxel_chunk_get(chunk, 0, 0, 0), ==, water);
		g_assert_cmpuint(lrg_voxel_chunk_get_state(chunk, 0, 0, 0), ==, 0);
		g_assert_cmpuint(lrg_voxel_chunk_get(chunk, 1, 0, 0), ==, water);
		g_assert_cmpuint(lrg_voxel_fluid_state_get_amount(lrg_voxel_chunk_get_state(chunk, 1, 0, 0)), ==, 875);
		g_assert_cmpuint(lrg_voxel_chunk_get(chunk, 7, 0, 0), ==, water);
		g_assert_cmpuint(lrg_voxel_fluid_state_get_amount(lrg_voxel_chunk_get_state(chunk, 7, 0, 0)), ==, 125);
		g_assert_cmpuint(lrg_voxel_chunk_get(chunk, 0, 5, 0), ==, lava);
		g_assert_cmpuint(lrg_voxel_fluid_state_get_amount(lrg_voxel_chunk_get_state(chunk, 0, 5, 0)), ==, 500);
		g_assert_cmpuint(lrg_voxel_chunk_get(chunk, 3, 3, 3), ==, stone);
		g_assert_true(lrg_voxel_region_store_load_chunk(store, 301, 0, 300, &dry, &error));
		g_assert_cmpuint(lrg_voxel_chunk_get(dry, 4, 4, 4), ==, stone);
		g_assert_no_error(error);
	}
	rm_rf(root);
}

/* a damaged format 8 blockdata file stops the upgrade (the world stays format 8), it is not guessed at */
static void
test_v8_damaged_blockdata(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v8bad", NULL);
	g_autofree gchar *path = NULL;
	g_autofree gchar *contents = NULL;
	const guint8 junk[] = { 0xff, 0xff, 0xff, 0x7f, 0x01, 0x02, 0x03 };
	g_autoptr(GError) error = NULL;
	gsize length = 0;

	write_file(world, "level.yaml",
	           "format: 8\nname: \"v8bad\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-18T00:00:00Z\"\nversion: \"0.24.0\"\n");
	write_file(world, "oil.yaml", "reservoirs: []\n");
	write_file(world, "computers/.keep", "");
	write_file(world, "blockdata/s.0.0.gvariant", "");
	path = g_build_filename(world, "blockdata", "s.0.0.gvariant", NULL);
	g_assert_true(g_file_set_contents(path, (const gchar *)junk, sizeof(junk), NULL));

	g_assert_false(open_once(world, &error));
	g_assert_nonnull(error);
	g_assert_nonnull(strstr(error->message, "damaged"));
	g_assert_cmpuint(craft_world_read_format_version(world, NULL), ==, 8);
	/* the file is as it was */
	g_assert_true(g_file_get_contents(path, &contents, &length, NULL));
	g_assert_cmpuint(length, ==, sizeof(junk));
	g_assert_cmpint(memcmp(contents, junk, sizeof(junk)), ==, 0);
	rm_rf(root);
}

static void
test_v5_damaged_blockdata(void)
{
	g_autofree gchar *root = tmp_dir();
	/* not a valid serialisation of a((iii)v): a length that runs past the data */
	const guint8 junk[] = { 0xff, 0xff, 0xff, 0x7f, 0x01, 0x02, 0x03 };
	g_autofree gchar *world = make_v5_world(root, junk, sizeof(junk));
	g_autoptr(GError) error = NULL;

	g_assert_false(open_once(world, &error));
	g_assert_nonnull(error);
	g_assert_nonnull(strstr(error->message, "damaged"));
	g_assert_cmpuint(craft_world_read_format_version(world, NULL), ==, 5);
	rm_rf(root);
}

/* what the step does not understand is carried over, and a state it already named is not shifted twice */
static void
test_v5_unknown_and_named(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autoptr(LrgVoxelBlockRegistry) blocks = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftItemRegistry) items = craft_item_registry_load(blocks, NULL, NULL);
	guint16 beef = craft_item_registry_lookup(items, "cooked_beef");
	GVariantBuilder slots_b;
	GVariantBuilder names_b;
	g_autoptr(GVariant) section = NULL;
	g_autoptr(GVariant) after = NULL;
	g_autoptr(GVariant) strange = g_variant_new_string("keep me");
	g_autofree gchar *world = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *contents = NULL;
	g_autoptr(GError) error = NULL;
	gsize length;
	guint found = 0;
	gsize i;

	/* a state that already has names (ids are this build's), next to a chunk of another shape */
	g_variant_builder_init(&slots_b, G_VARIANT_TYPE("a(qqq)"));
	g_variant_builder_add(&slots_b, "(qqq)", beef, (guint16)5, (guint16)0);
	g_variant_builder_init(&names_b, G_VARIANT_TYPE("as"));
	g_variant_builder_add(&names_b, "s", "cooked_beef");
	section = chest_section(g_variant_builder_end(&slots_b), g_variant_builder_end(&names_b), g_variant_ref(strange));
	world = make_v5_world(root, g_variant_get_data(section), g_variant_get_size(section));
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	path = g_build_filename(world, "blockdata", "s.0.0.gvariant", NULL);
	g_assert_true(g_file_get_contents(path, &contents, &length, NULL));
	after = g_variant_ref_sink(g_variant_new_from_data(G_VARIANT_TYPE("a((iii)v)"), contents, length, FALSE, NULL, NULL));
	for (i = 0; i < g_variant_n_children(after); i++)
	{
		g_autoptr(GVariant) chunk = g_variant_get_child_value(after, i);
		g_autoptr(GVariant) boxed = g_variant_get_child_value(chunk, 1);
		g_autoptr(GVariant) data = g_variant_get_variant(boxed);

		if (g_variant_is_of_type(data, G_VARIANT_TYPE_STRING))
		{
			g_assert_cmpstr(g_variant_get_string(data, NULL), ==, "keep me");
			found++;
		}
		else
		{
			g_autoptr(GVariant) entities = g_variant_get_child_value(data, 0);
			g_autoptr(GVariant) state = NULL;
			g_autoptr(GVariant) slots = NULL;
			guint16 id;
			guint16 count;
			guint16 damage;

			g_variant_get_child(entities, 0, "(iii&s@a{sv})", NULL, NULL, NULL, NULL, &state);
			slots = g_variant_lookup_value(state, "items", G_VARIANT_TYPE("a(qqq)"));
			g_variant_get_child(slots, 0, "(qqq)", &id, &count, &damage);
			g_assert_cmpuint(id, ==, beef);
			found += 10;
		}
	}
	g_assert_cmpuint(found, ==, 11);
	rm_rf(root);
}

/*
 * format 8 (0.20 .. 0.24): electricity (0.25) makes the combustion
 * generator a power unit (its burning fuel kept as heat) and drops the old
 * "energy" stores; other entities and odd chunks pass through
 */
static void
test_real_v8_world(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v8world", NULL);
	g_autofree gchar *path = NULL;
	g_autofree gchar *contents = NULL;
	g_autoptr(GVariant) section = NULL;
	g_autoptr(GVariant) after = NULL;
	g_autoptr(GError) error = NULL;
	GVariantDict gen;
	GVariantDict jack;
	GVariantDict chest;
	GVariantBuilder ents;
	GVariantBuilder root_b;
	gsize length;
	guint checked = 0;
	gsize i;

	g_variant_dict_init(&gen, NULL);
	g_variant_dict_insert(&gen, "energy", "u", 900u);
	g_variant_dict_insert(&gen, "burn", "u", 100u);
	g_variant_dict_insert(&gen, "burn-total", "u", 1600u);
	g_variant_dict_init(&jack, NULL);
	g_variant_dict_insert(&jack, "energy", "u", 50u);
	g_variant_dict_insert(&jack, "crude", "u", 1234u);
	g_variant_dict_init(&chest, NULL);
	g_variant_dict_insert(&chest, "note", "s", "untouched");
	g_variant_builder_init(&ents, G_VARIANT_TYPE("a(iiisa{sv})"));
	g_variant_builder_add(&ents, "(iiis@a{sv})", 1, 65, 1, "combustion_generator", g_variant_dict_end(&gen));
	g_variant_builder_add(&ents, "(iiis@a{sv})", 2, 65, 1, "pumpjack", g_variant_dict_end(&jack));
	g_variant_builder_add(&ents, "(iiis@a{sv})", 3, 65, 1, "chest", g_variant_dict_end(&chest));
	g_variant_builder_init(&root_b, G_VARIANT_TYPE("a((iii)v)"));
	g_variant_builder_add(&root_b, "((iii)v)", 0, 2, 0,
	                      g_variant_new("(@a(iiisa{sv})@a(iiiu))", g_variant_builder_end(&ents),
	                                    g_variant_new_array(G_VARIANT_TYPE("(iiiu)"), NULL, 0)));
	g_variant_builder_add(&root_b, "((iii)v)", 5, 5, 5, g_variant_new_string("keep me"));
	section = g_variant_ref_sink(g_variant_builder_end(&root_b));

	write_file(world, "level.yaml",
	           "format: 8\nname: \"v8world\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-18T00:00:00Z\"\nversion: \"0.24.0\"\n");
	write_file(world, "oil.yaml", "reservoirs: []\n");
	write_file(world, "computers/.keep", "");
	write_file(world, "blockdata/s.0.0.gvariant", "");
	path = g_build_filename(world, "blockdata", "s.0.0.gvariant", NULL);
	g_assert_true(g_file_set_contents(path, g_variant_get_data(section), (gssize)g_variant_get_size(section), NULL));

	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(path, &contents, &length, NULL));
	after = g_variant_ref_sink(g_variant_new_from_data(G_VARIANT_TYPE("a((iii)v)"), contents, length, FALSE, NULL, NULL));
	for (i = 0; i < g_variant_n_children(after); i++)
	{
		g_autoptr(GVariant) chunk = g_variant_get_child_value(after, i);
		g_autoptr(GVariant) boxed = g_variant_get_child_value(chunk, 1);
		g_autoptr(GVariant) data = g_variant_get_variant(boxed);
		g_autoptr(GVariant) entities = NULL;
		gsize j;

		if (g_variant_is_of_type(data, G_VARIANT_TYPE_STRING))
		{
			g_assert_cmpstr(g_variant_get_string(data, NULL), ==, "keep me");
			checked++;
			continue;
		}
		entities = g_variant_get_child_value(data, 0);
		for (j = 0; j < g_variant_n_children(entities); j++)
		{
			g_autoptr(GVariant) state = NULL;
			const gchar *kind = NULL;
			gint x;
			guint u = 0;
			gdouble heat = 0.0;
			const gchar *note = NULL;

			g_variant_get_child(entities, j, "(iii&s@a{sv})", &x, NULL, NULL, &kind, &state);
			g_assert_false(g_variant_lookup(state, "energy", "u", &u));
			if (x == 1)
			{
				/* the generator: a power unit, 100 ticks of fuel kept as 1.5 MJ of heat */
				g_assert_cmpstr(kind, ==, "power_unit");
				g_assert_true(g_variant_lookup(state, "heat-j", "d", &heat));
				g_assert_cmpfloat_with_epsilon(heat, 1.5e6, 1.0);
				g_assert_false(g_variant_lookup(state, "burn", "u", &u));
			}
			else if (x == 2)
			{
				g_assert_cmpstr(kind, ==, "pumpjack");
				g_assert_true(g_variant_lookup(state, "crude", "u", &u));
				g_assert_cmpuint(u, ==, 1234);
			}
			else
			{
				g_assert_cmpstr(kind, ==, "chest");
				g_assert_true(g_variant_lookup(state, "note", "&s", &note));
				g_assert_cmpstr(note, ==, "untouched");
			}
			checked += 10;
		}
	}
	g_assert_cmpuint(checked, ==, 31);
	rm_rf(root);
}

/* format 9 (0.25): opens as format 10, oil.yaml's reservoirs kept and a shale list added at the next save */
static void
test_real_v9_world(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v9world", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *oil = g_build_filename(world, "oil.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;

	write_file(world, "level.yaml",
	           "format: 9\nname: \"v9world\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-18T00:00:00Z\"\nversion: \"0.25.0\"\n");
	write_file(world, "oil.yaml", "reservoirs:\n  - { cell: [1, -2], pumped: 4242 }\n");
	write_file(world, "computers/.keep", "");
	write_file(world, "blockdata/.keep", "");
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));   /* up the whole chain */
	g_clear_pointer(&text, g_free);
	g_assert_true(g_file_get_contents(oil, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "4242"));
	rm_rf(root);
}

/* format 10 (0.26): its high-voltage line blocks (in a chunk nobody loads) are listed in networks.yaml */
static void
test_real_v10_world(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v10world", NULL);
	g_autofree gchar *regions = NULL;
	g_autofree gchar *nets = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(LrgVoxelBlockRegistry) blocks = craft_blocks_load(NULL, NULL);
	guint16 line = lrg_voxel_block_registry_lookup(blocks, "hv_line");
	g_autoptr(GError) error = NULL;

	write_file(world, "level.yaml",
	           "format: 10\nname: \"v10world\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-18T00:00:00Z\"\nversion: \"0.26.0\"\n");
	write_file(world, "oil.yaml", "reservoirs: []\n");
	write_file(world, "computers/.keep", "");
	write_file(world, "blockdata/.keep", "");
	regions = g_build_filename(world, "regions", NULL);
	g_assert_cmpint(g_mkdir_with_parents(regions, 0755), ==, 0);
	{
		g_autoptr(LrgVoxelRegionStore) store = lrg_voxel_region_store_new(regions);
		g_autoptr(LrgVoxelChunk) chunk = lrg_voxel_chunk_new();

		lrg_voxel_region_store_set_registry(store, blocks);
		lrg_voxel_chunk_set(chunk, 1, 2, 3, line);
		lrg_voxel_chunk_set(chunk, 2, 2, 3, line);
		g_assert_true(lrg_voxel_region_store_save_chunk(store, 300, 0, 300, chunk, &error));
		g_assert_true(lrg_voxel_region_store_flush(store, &error));
		g_assert_no_error(error);
	}
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	nets = g_build_filename(world, "networks.yaml", NULL);
	g_assert_true(g_file_get_contents(nets, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "[9601, 2, 9603]"));
	g_assert_nonnull(strstr(text, "[9602, 2, 9603]"));
	rm_rf(root);
}

/*
 * networks.yaml is input: out-of-range positions, unknown kinds, a loader
 * with a hostile owner, non-finite numbers and wrong types are skipped or
 * clamped, never a reason for the world not to open
 */
static void
test_hostile_networks(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v11world", NULL);
	g_autoptr(GError) error = NULL;

	write_file(world, "level.yaml",
	           "format: 11\nname: \"v11world\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-18T00:00:00Z\"\nversion: \"0.27.0\"\n");
	write_file(world, "oil.yaml", "reservoirs: []\n");
	write_file(world, "computers/.keep", "");
	write_file(world, "blockdata/.keep", "");
	write_file(world, "networks.yaml",
	           "power:\n  - [1, 2, 3]\n  - [99999999999, 2, 3]\n  - [1, 2]\n  - nope\n  - [1, 99999, 3]\n"
	           "pipe: 7\n"
	           "ends:\n"
	           "  - { at: [4, 5, 6], kind: chunk_loader, owner: \"a\\\"b\\nc\", sending: yes?, joules: .nan, fluid: \"x\\x01\", mb: 99999999999, running: true }\n"
	           "  - { at: [4, 5, 7], kind: no_such_kind, owner: 5 }\n"
	           "  - { at: [4000000000, 5, 7], kind: valve }\n"
	           "  - 12\n"
	           "  - { at: nope, kind: valve }\n");
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	rm_rf(root);
}

/* format 11 (0.27): opens as format 14, with no vehicles */
static void
test_real_v11_world(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v11w", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *vehicles = g_build_filename(world, "vehicles.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;

	write_file(world, "level.yaml",
	           "format: 11\nname: \"v11w\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-18T00:00:00Z\"\nversion: \"0.28.0\"\n");
	write_file(world, "oil.yaml", "reservoirs: []\n");
	write_file(world, "networks.yaml", "power:\n  []\npipe:\n  []\nends:\n");
	write_file(world, "computers/.keep", "");
	write_file(world, "blockdata/.keep", "");
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_clear_pointer(&text, g_free);
	/* saved with the world: an empty list */
	g_assert_true(g_file_get_contents(vehicles, &text, NULL, NULL));
	g_assert_null(strstr(text, "kind:"));
	rm_rf(root);
}

/* format 12 (0.30): opens as format 14; networks.yaml's portals are read
 * (a good one kept, a malformed and an out-of-range one dropped) and
 * written back under portals: at the next save */
static void
test_real_v12_world(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v12p", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *networks = g_build_filename(world, "networks.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;

	write_file(world, "level.yaml",
	           "format: 12\nname: \"v12p\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-18T00:00:00Z\"\nversion: \"0.30.0\"\n");
	write_file(world, "oil.yaml", "reservoirs: []\n");
	write_file(world, "vehicles.yaml", "vehicles: []\n");
	write_file(world, "networks.yaml",
	           "power:\n  - [3000, 70, 3000]\npipe:\n  []\n"
	           "portals:\n  - [3001, 70, 3000]\n  - [1, 2]\n  - [99999999, 70, 0]\n  - nonsense\n");
	write_file(world, "computers/.keep", "");
	write_file(world, "blockdata/.keep", "");
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_clear_pointer(&text, g_free);
	g_assert_true(g_file_get_contents(networks, &text, NULL, NULL));
	g_test_message("%s", text);
	g_assert_nonnull(strstr(text, "portals:\n  - [3001, 70, 3000]"));
	g_assert_null(strstr(text, "99999999"));
	rm_rf(root);
}

/* format 13 (0.31): opens as format 14; its vehicles (no uid, towed-by or
 * lights) come back unhitched and dark, and are written back with a uid;
 * a hostile uid or tug is ignored */
static void
test_real_v13_world(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v13w", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *vehicles = g_build_filename(world, "vehicles.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;

	write_file(world, "level.yaml",
	           "format: 13\nname: \"v13w\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-18T00:00:00Z\"\nversion: \"0.31.0\"\n");
	write_file(world, "oil.yaml", "reservoirs: []\n");
	write_file(world, "networks.yaml", "power:\n  []\npipe:\n  []\nportals:\n  []\n");
	write_file(world, "vehicles.yaml",
	           "vehicles:\n"
	           "  - { kind: light_tower, pos: [4000.5, 70, 4000.5], yaw: 0, fuel: 100, health: 80, uid: -5, towed-by: x, lights: maybe }\n");
	write_file(world, "computers/.keep", "");
	write_file(world, "blockdata/.keep", "");
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_clear_pointer(&text, g_free);
	g_assert_true(g_file_get_contents(vehicles, &text, NULL, NULL));
	g_test_message("%s", text);
	g_assert_nonnull(strstr(text, "kind: \"light_tower\""));
	g_assert_nonnull(strstr(text, "    uid: "));
	g_assert_null(strstr(text, "towed-by"));
	g_assert_null(strstr(text, "lights: true"));
	g_assert_null(strstr(text, "uid: -5"));
	rm_rf(root);
}

/*
 * a real format 14 world (0.35): networks.yaml without poles or spans opens
 * as 15; spans with an end that is no pole, too long, or doubled are
 * dropped, the good one kept through a save
 */
static void
test_real_v14_world(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v14w", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *nets = g_build_filename(world, "networks.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;

	write_file(world, "level.yaml",
	           "format: 14\nname: \"v14w\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-19T00:00:00Z\"\nversion: \"0.35.0\"\n");
	write_file(world, "oil.yaml", "reservoirs: []\n");
	write_file(world, "networks.yaml",
	           "power:\n  []\npipe:\n  []\nportals:\n  []\n"
	           "poles:\n  - [0, 70, 0]\n  - [10, 70, 0]\n  - [40, 70, 0]\n"
	           "spans:\n"
	           "  - [0, 70, 0, 10, 70, 0]\n"      /* good */
	           "  - [10, 70, 0, 0, 70, 0]\n"      /* the same span again */
	           "  - [10, 70, 0, 40, 70, 0]\n"     /* 30 blocks: too long */
	           "  - [0, 70, 0, 5, 70, 5]\n"       /* no pole there */
	           "  - [1, 2, 3]\n");                /* not a span */
	write_file(world, "vehicles.yaml", "vehicles:\n  []\n");
	write_file(world, "computers/.keep", "");
	write_file(world, "blockdata/.keep", "");
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_clear_pointer(&text, g_free);
	g_assert_true(g_file_get_contents(nets, &text, NULL, NULL));
	g_test_message("%s", text);
	g_assert_nonnull(strstr(text, "spans:\n  - [0, 70, 0, 10, 70, 0]\n"));
	g_assert_null(strstr(text, "[10, 70, 0, 40, 70, 0]"));
	g_assert_null(strstr(text, "5, 70, 5"));
	g_assert_null(strstr(text, "[10, 70, 0, 0, 70, 0]"));
	rm_rf(root);
}

/*
 * a real format 15 world (0.36) opens as the current format, its networks kept
 */
static void
test_real_v15_world(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v15w", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *nets = g_build_filename(world, "networks.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;

	write_file(world, "level.yaml",
	           "format: 15\nname: \"v15w\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-20T00:00:00Z\"\nversion: \"0.36.0\"\n");
	write_file(world, "oil.yaml", "reservoirs: []\n");
	write_file(world, "networks.yaml",
	           "power:\n  []\npipe:\n  []\nportals:\n  []\npoles:\n  - [0, 70, 0]\n  - [10, 70, 0]\n"
	           "spans:\n  - [0, 70, 0, 10, 70, 0]\n");
	write_file(world, "vehicles.yaml", "vehicles:\n  []\n");
	write_file(world, "computers/.keep", "");
	write_file(world, "blockdata/.keep", "");
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_clear_pointer(&text, g_free);
	g_assert_true(g_file_get_contents(nets, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "[0, 70, 0, 10, 70, 0]"));
	rm_rf(root);
}

/*
 * a real format 16 world (0.38) opens as the current format: its vehicles'
 * cargo, saved without stack data, is kept (data 0)
 */
static void
test_real_v16_world(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v16w", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *vehicles = g_build_filename(world, "vehicles.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;

	write_file(world, "level.yaml",
	           "format: 16\nname: \"v16w\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-21T00:00:00Z\"\nversion: \"0.38.0\"\n");
	write_file(world, "oil.yaml", "reservoirs: []\n");
	write_file(world, "networks.yaml", "power:\n  []\npipe:\n  []\nportals:\n  []\npoles:\n  []\nspans:\n  []\n");
	write_file(world, "vehicles.yaml",
	           "vehicles:\n  - kind: truck\n    uid: 3\n    pos: [4000.5, 70, 4000.5]\n    yaw: 0\n    fuel: 10\n"
	           "    health: 100\n    cargo:\n      - [0, \"coal\", 12, 0]\n");
	write_file(world, "computers/.keep", "");
	write_file(world, "blockdata/.keep", "");
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_clear_pointer(&text, g_free);
	g_assert_true(g_file_get_contents(vehicles, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "\"coal\", 12, 0]"));
	rm_rf(root);
}

/*
 * a real format 17 world (0.39) opens as 22; a robots.yaml (0.40) is input:
 * an unknown kind, a position out of the world and a slot of an unknown
 * item are dropped, the good robot is kept (parked: nobody loads its
 * area) with its battery, mode, pairing code and cargo by name
 */
static void
test_real_v17_world_robots(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v17w", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *robots = g_build_filename(world, "robots.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;

	write_file(world, "level.yaml",
	           "format: 17\nname: \"v17w\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-21T00:00:00Z\"\nversion: \"0.39.0\"\n");
	write_file(world, "oil.yaml", "reservoirs: []\n");
	write_file(world, "computers/.keep", "");
	write_file(world, "blockdata/.keep", "");
	write_file(world, "robots.yaml",
	           "robots:\n"
	           "  - { kind: worker_robot, uid: 77, owner: \"Ann\", block: [5000, 70, 5000], facing: 2, battery: 9999,"
	           " mode: 3, computer: 1234, on: false, pairing: \"424242\","
	           " slots: [[0, coal, 12, 0, 0], [1, no_such_item, 1, 0, 0], [2, coal, 900, 0, 0]] }\n"
	           "  - { kind: hovercraft_bot, uid: 78, block: [0, 70, 0] }\n"
	           "  - { kind: worker_robot, uid: 79, block: [0, 99999, 0] }\n");
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_clear_pointer(&text, g_free);
	g_assert_true(g_file_get_contents(robots, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "uid: 77"));
	g_assert_nonnull(strstr(text, "battery: 200.000"));
	g_assert_nonnull(strstr(text, "mode: 3"));
	g_assert_nonnull(strstr(text, "pairing: \"424242\""));
	g_assert_nonnull(strstr(text, "[0, coal, 12, 0, 0]"));
	g_assert_null(strstr(text, "no_such_item"));
	g_assert_null(strstr(text, "900"));
	g_assert_null(strstr(text, "uid: 78"));
	g_assert_null(strstr(text, "uid: 79"));
	rm_rf(root);
}

/*
 * a real format 18 world (0.40) with a robot and a player opens as 22:
 * the player file and robots.yaml are kept as they were
 */
static void
test_real_v18_world(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v18w", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *player = g_build_filename(world, "players", "Ann.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;

	write_file(world, "level.yaml",
	           "format: 18\nname: \"v18w\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-21T00:00:00Z\"\nversion: \"0.40.0\"\n");
	write_file(world, "oil.yaml", "reservoirs: []\n");
	write_file(world, "computers/.keep", "");
	write_file(world, "blockdata/.keep", "");
	write_file(world, "robots.yaml", "robots: []\n");
	write_file(world, "players/Ann.yaml", "name: Ann\nhealth: 20\n");
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_clear_pointer(&text, g_free);
	g_assert_true(g_file_get_contents(player, &text, NULL, NULL));
	g_assert_cmpstr(text, ==, "name: Ann\nhealth: 20\n");
	rm_rf(root);
}

/*
 * a real format 19 world (0.41) opens as 22; animals.yaml (0.42) is input:
 * an unknown kind, a position that is not a number or outside the world
 * are dropped, a post far from its animal is let go, numbers clamped; the
 * good animals are kept (parked: nobody loads their area)
 */
static void
test_real_v19_world_animals(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v19w", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *animals = g_build_filename(world, "animals.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;

	write_file(world, "level.yaml",
	           "format: 19\nname: \"v19w\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-21T00:00:00Z\"\nversion: \"0.41.0\"\n");
	write_file(world, "oil.yaml", "reservoirs: []\n");
	write_file(world, "computers/.keep", "");
	write_file(world, "blockdata/.keep", "");
	write_file(world, "animals.yaml",
	           "animals:\n"
	           "  - { kind: cow, pos: [5000.5, 65, 5000.5], health: 999, baby: 99999999, sheared: false }\n"
	           "  - { kind: sheep, pos: [5004.5, 65, 5000.5], health: 4, sheared: true, wool: 10, post: [5004, 65, 5002] }\n"
	           "  - { kind: pig, pos: [5008.5, 65, 5000.5], post: [0, 65, 0] }\n"
	           "  - { kind: dragon, pos: [0, 65, 0] }\n"
	           "  - { kind: chicken, pos: [nan, 65, 0] }\n"
	           "  - { kind: chicken, pos: [0, 99999, 0] }\n");
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_clear_pointer(&text, g_free);
	g_assert_true(g_file_get_contents(animals, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "kind: cow"));
	g_assert_nonnull(strstr(text, "health: 100.00"));
	g_assert_nonnull(strstr(text, "baby: 12000"));
	g_assert_nonnull(strstr(text, "post: [5004, 65, 5002]"));
	g_assert_nonnull(strstr(text, "kind: pig"));
	g_assert_null(strstr(text, "post: [0, 65, 0]"));
	g_assert_null(strstr(text, "dragon"));
	g_assert_null(strstr(text, "chicken"));
	rm_rf(root);
}

/*
 * a real format 20 world (0.42) opens as 22; claims.yaml (0.43) is input:
 * a bad owner name, a bad or oversized area, a repeated id and a claim
 * overlapping one read before are dropped; names and messages lose their
 * quotes; unknown flags and roles, and the owner trusted in their own
 * claim, are left out; a granted area for a bad name is ignored
 */
static void
test_real_v20_world_claims(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v20w", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *claims = g_build_filename(world, "claims.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;

	write_file(world, "level.yaml",
	           "format: 20\nname: \"v20w\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-21T00:00:00Z\"\nversion: \"0.42.0\"\n");
	write_file(world, "oil.yaml", "reservoirs: []\n");
	write_file(world, "computers/.keep", "");
	write_file(world, "blockdata/.keep", "");
	write_file(world, "claims.yaml",
	           "next-id: 9\n"
	           "claims:\n"
	           "  - { id: 1, name: \"Ann's farm\", owner: Ann, area: [0, 0, 20, 20], flags: [pvp, teleport], "
	           "message: \"hi \\\" there\", trust: { Bob: member, Cid: emperor, Ann: member, \"b@d\": member } }\n"
	           "  - { id: 2, name: overlap, owner: Bob, area: [10, 10, 30, 30] }\n"
	           "  - { id: 1, name: again, owner: Bob, area: [100, 100, 110, 110] }\n"
	           "  - { id: 3, name: huge, owner: Bob, area: [0, 500, 99999, 600] }\n"
	           "  - { id: 4, name: badowner, owner: \"Bob; rm\", area: [200, 200, 210, 210] }\n"
	           "  - { id: 5, name: badarea, owner: Bob, area: [nan, 0, 5, 5] }\n"
	           "  - { id: 6, name: \"Spawn\", owner: ~, area: [-50, -50, -40, -40], flags: [monsters] }\n"
	           "bonus: { Ann: 500, \"x y\": 99 }\n");
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_clear_pointer(&text, g_free);
	g_assert_true(g_file_get_contents(claims, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "owner: Ann"));
	g_assert_nonnull(strstr(text, "flags: [pvp]"));
	g_assert_nonnull(strstr(text, "Bob: member"));
	g_assert_null(strstr(text, "Cid"));
	g_assert_null(strstr(text, "Ann: member"));
	g_assert_null(strstr(text, "b@d"));
	g_assert_nonnull(strstr(text, "message: \"hi  there\""));
	g_assert_null(strstr(text, "overlap"));
	g_assert_null(strstr(text, "again"));
	g_assert_null(strstr(text, "huge"));
	g_assert_null(strstr(text, "badowner"));
	g_assert_null(strstr(text, "badarea"));
	g_assert_nonnull(strstr(text, "name: \"Spawn\"\n    owner: ~"));
	g_assert_nonnull(strstr(text, "next-id: 9"));
	g_assert_nonnull(strstr(text, "Ann: 500"));
	g_assert_null(strstr(text, "x y"));
	rm_rf(root);
}

/*
 * a real format 21 world (0.43) opens as 22 with progression off (it was
 * made before research); a hostile progression.yaml in another world is
 * input: unknown nodes, bad subject keys, a player in two teams, bad stats
 * and an orbit record with a bad name are left out
 */
static void
test_real_v21_world_progression(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v21w", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *prog = g_build_filename(world, "progression.yaml", NULL);
	g_autofree gchar *world2 = g_build_filename(root, "v22w", NULL);
	g_autofree gchar *prog2 = g_build_filename(world2, "progression.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;

	write_file(world, "level.yaml",
	           "format: 21\nname: \"v21w\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-21T00:00:00Z\"\nversion: \"0.43.0\"\n");
	write_file(world, "oil.yaml", "reservoirs: []\n");
	write_file(world, "computers/.keep", "");
	write_file(world, "blockdata/.keep", "");
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_clear_pointer(&text, g_free);
	g_assert_true(g_file_get_contents(prog, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "mode: off"));
	g_clear_pointer(&text, g_free);

	/* hostile input in a current world */
	write_file(world2, "level.yaml",
	           "format: 22\nname: \"v22w\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-21T00:00:00Z\"\nversion: \"0.44.0\"\n");
	write_file(world2, "oil.yaml", "reservoirs: []\n");
	write_file(world2, "computers/.keep", "");
	write_file(world2, "blockdata/.keep", "");
	write_file(world2, "progression.yaml",
	           "mode: team\nsatellites: 99999999999\nfirst-orbit: { by: \"x; y\", time: 5 }\n"
	           "research:\n  \"player:ann\": [research, farming, warp_drive]\n  \"evil:key\": [research]\n"
	           "  \"player:b@d\": [research]\n"
	           "teams:\n  reds: [Ann, Bob]\n  blues: [Bob, Cid]\n  \"bad team\": [Dee]\n"
	           "stats:\n  Ann: [5, 6, 7, 8, 9, 10]\n  \"b@d\": [1, 1, 1, 1, 1, 1]\n");
	g_assert_true(open_once(world2, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(prog2, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "mode: team"));
	g_assert_nonnull(strstr(text, "satellites: 1000000"));
	g_assert_null(strstr(text, "first-orbit"));
	g_assert_nonnull(strstr(text, "[research, farming]"));
	g_assert_null(strstr(text, "warp_drive"));
	g_assert_null(strstr(text, "evil"));
	g_assert_null(strstr(text, "b@d"));
	g_assert_null(strstr(text, "bad team"));
	g_assert_nonnull(strstr(text, "reds: [Ann, Bob]"));
	g_assert_nonnull(strstr(text, "blues: [Cid]"));
	g_assert_nonnull(strstr(text, "Ann: [5, 6, 7, 8, 9, 10]"));
	rm_rf(root);
}

/*
 * format 23 (0.46): a format 22 world gains an empty spills.yaml; a hostile
 * spills.yaml in a current world (an unknown kind, rows out of the world
 * or past what a cell key holds, absurd oil, times from the future) keeps
 * only its good rows, with their times no later than the world's
 */
static void
test_real_v22_world_spills(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v22s", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *spills = g_build_filename(world, "spills.yaml", NULL);
	g_autofree gchar *world2 = g_build_filename(root, "v23s", NULL);
	g_autofree gchar *spills2 = g_build_filename(world2, "spills.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;

	write_file(world, "level.yaml",
	           "format: 22\nname: \"v22s\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-22T00:00:00Z\"\nversion: \"0.45.0\"\n");
	write_file(world, "oil.yaml", "reservoirs: []\n");
	write_file(world, "progression.yaml", "mode: off\nsatellites: 0\nresearch: {}\nteams: {}\nstats: {}\n");
	write_file(world, "computers/.keep", "");
	write_file(world, "blockdata/.keep", "");
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_nonnull(strstr(text, "generator: flat"));
	g_clear_pointer(&text, g_free);
	g_assert_true(g_file_get_contents(spills, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "cells:"));
	g_clear_pointer(&text, g_free);

	write_file(world2, "level.yaml",
	           "format: 23\nname: \"v23s\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 5000\ncreated: \"2026-12-22T00:00:00Z\"\nversion: \"0.46.0\"\n");
	write_file(world2, "oil.yaml", "reservoirs: []\n");
	write_file(world2, "progression.yaml", "mode: off\nsatellites: 0\nresearch: {}\nteams: {}\nstats: {}\n");
	write_file(world2, "computers/.keep", "");
	write_file(world2, "blockdata/.keep", "");
	write_file(world2, "spills.yaml",
	           "cells:\n"
	           "  - [ground, 3, 63, 4, 700, 1000, 2000, false]\n"
	           "  - [ground, 5, 63, 4, 700, 18446744073709551615, 18446744073709551615, false]\n"
	           "  - [lava, 1, 63, 1, 5, 0, 0, false]\n"
	           "  - [ground, 1, 9999, 1, 5, 0, 0, false]\n"
	           "  - [ground, 33000000, 63, 1, 5, 0, 0, false]\n"
	           "  - [ground, -9223372036854775808, 63, 1, 5, 0, 0, false]\n"
	           "  - [ground, 1, 63, 1, 9999999, 0, 0, false]\n"
	           "  - [ground, 1, 63]\n"
	           "  - not a row\n");
	g_assert_true(open_once(world2, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(spills2, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "[ground, 3, 63, 4, 700, 1000, 2000, false]"));
	/* the row from the future comes back at the world's own time at most */
	g_assert_null(strstr(text, "18446744073709551615"));
	g_assert_nonnull(strstr(text, "[ground, 5, 63, 4, 700, "));
	g_assert_null(strstr(text, "lava"));
	g_assert_null(strstr(text, "9999"));
	g_assert_null(strstr(text, "33000000"));
	g_assert_null(strstr(text, "-9223372036854775808"));
	rm_rf(root);
}

/*
 * format 24 (0.47): a format 23 world gains a clean pollution.yaml; a
 * hostile one (columns out of the world, levels not numbers or absurd,
 * bad player names) keeps only its good rows
 */
static void
test_real_v23_world_pollution(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v23p", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *air = g_build_filename(world, "pollution.yaml", NULL);
	g_autofree gchar *world2 = g_build_filename(root, "v24p", NULL);
	g_autofree gchar *air2 = g_build_filename(world2, "pollution.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *head =
		"name: \"w\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
		"border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
		"hardcore: false\ntime: 100\ncreated: \"2026-12-22T00:00:00Z\"\nversion: \"0.46.0\"\n";
	g_autofree gchar *v23 = g_strconcat("format: 23\n", head, NULL);
	g_autofree gchar *v24 = g_strconcat("format: 24\n", head, NULL);

	write_file(world, "level.yaml", v23);
	write_file(world, "oil.yaml", "reservoirs: []\n");
	write_file(world, "progression.yaml", "mode: off\nsatellites: 0\nresearch: {}\nteams: {}\nstats: {}\n");
	write_file(world, "spills.yaml", "cells: []\n");
	write_file(world, "computers/.keep", "");
	write_file(world, "blockdata/.keep", "");
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_clear_pointer(&text, g_free);
	g_assert_true(g_file_get_contents(air, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "columns:"));
	g_clear_pointer(&text, g_free);

	write_file(world2, "level.yaml", v24);
	write_file(world2, "oil.yaml", "reservoirs: []\n");
	write_file(world2, "progression.yaml", "mode: off\nsatellites: 0\nresearch: {}\nteams: {}\nstats: {}\n");
	write_file(world2, "spills.yaml", "cells: []\n");
	write_file(world2, "computers/.keep", "");
	write_file(world2, "blockdata/.keep", "");
	write_file(world2, "pollution.yaml",
	           "columns:\n"
	           "  - [3, 4, 250.5]\n"
	           "  - [9999999, 1, 5]\n"
	           "  - [1, 1, nan]\n"
	           "  - [1, 2, -5]\n"
	           "  - [1, 3, 99999999]\n"
	           "  - [1, 4]\n"
	           "emitted:\n"
	           "  Ann: 1234\n"
	           "  \"bad name\": 5\n"
	           "  Bob: -1\n");
	g_assert_true(open_once(world2, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(air2, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "Ann: "));
	g_assert_null(strstr(text, "bad name"));
	g_assert_null(strstr(text, "Bob"));
	g_assert_null(strstr(text, "9999999"));
	g_assert_null(strstr(text, "nan"));
	rm_rf(root);
}

/*
 * format 29 (0.57) → 30 (0.58): zombie-survival.  Nothing to convert: the
 * world opens at the current format with its player intact, twice
 */
/* format 34 (0.64) → 35: a claim and a contract from before jobs were once a day */
static void
test_real_v34_world_jobs(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v34j", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *vpath = g_build_filename(world, "vehicles.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *vtext = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *const files[] = { "oil.yaml", "reservoirs: []\n", "progression.yaml",
	                               "mode: off\nsatellites: 0\nresearch: {}\nteams: {}\nstats: {}\n",
	                               "spills.yaml", "cells: []\n", "pollution.yaml", "columns: []\nemitted: {}\n",
	                               "railways.yaml", "nodes: []\nsegments: []\n",
	                               "economy.yaml", "accounts: {}\nfrozen: []\nledger: []\n",
	                               "containers.yaml", "next: 1\ncontainers: []\n", "bodies.yaml", "bodies: []\n",
	                               "settlements.yaml", "cleared: []\n", "hideouts.yaml", "hideouts: []\n",
	                               "vehicles.yaml",
	                               "vehicles:\n  - kind: \"teardrop_camper\"\n    pos: [3.5, 65.0, 3.5]\n    yaw: 90.0\n    fuel: 1200.0\n"
	                               "    battery: 600.0\n    water: 10000\n    owner: \"Hero\"\n    health: 60.0\n    uid: 77\n    cargo:\n      - [0, \"stick\", 3, 0]\n",
	                               "players/Hero.yaml", "name: \"Hero\"\nposition: [0.5, 70, 0.5]\nhealth: 18\nspawn: [1.5, 65, 1.5]\ninventory: []\n"
	                               "contracts:\n  - { template: \"fetch_food\", title: \"Bring 4 bread\", kind: 0, need: 4, have: 0, coins: 8, rep: 3, "
	                               "faction: \"villagers\", giver: [9.5, 65.0, 9.5], dest: [0.0, 0.0, 0.0], has_dest: false, token: 0, item: \"bread\" }\n",
	                               "computers/.keep", "", "blockdata/.keep", "", NULL };
	guint i;

	write_file(world, "level.yaml",
	           "format: 34\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-23T00:00:00Z\"\nversion: \"0.67.0\"\n");
	for (i = 0; files[i] != NULL; i += 2)
		write_file(world, files[i], files[i + 1]);
	{ gboolean ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok); }
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	{ g_autofree gchar *ppath = g_build_filename(world, "players", "Hero.yaml", NULL);
	g_autofree gchar *ptext = NULL;
	g_assert_true(g_file_get_contents(ppath, &ptext, NULL, NULL));
	g_assert_nonnull(strstr(ptext, "Bring 4 bread")); }
	/* the truck and its cargo come through as they were */
	g_assert_true(g_file_get_contents(vpath, &vtext, NULL, NULL));
	g_assert_nonnull(strstr(vtext, "teardrop_camper"));
	g_assert_nonnull(strstr(vtext, "stick"));
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	rm_rf(root);
}

/* format 35 (0.70) → 36: a player with jobs taken today and no guide:
 * theirs stays as it is, and nothing says they are to be shown one */
static void
test_real_v35_world_guides(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v35g", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *ppath = g_build_filename(world, "players", "Hero.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *ptext = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	write_file(world, "level.yaml",
	           "format: 35\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-23T00:00:00Z\"\nversion: \"0.70.0\"\n");
	write_file(world, "players/Hero.yaml",
	           "name: \"Hero\"\nposition: [0.5, 70, 0.5]\nhealth: 18\nspawn: [1.5, 65, 1.5]\ninventory:\n  - [0, \"stick\", 3, 0]\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_true(g_file_get_contents(ppath, &ptext, NULL, NULL));
	g_assert_nonnull(strstr(ptext, "stick"));
	g_assert_null(strstr(ptext, "guide:"));
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	rm_rf(root);
}

/* format 36 (0.71) → 37: a player with a guide, no parties yet; one made is kept */
static void
test_real_v36_world_parties(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v36p", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *ppath = g_build_filename(world, "players", "Hero.yaml", NULL);
	g_autofree gchar *parties = g_build_filename(world, "parties.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *ptext = NULL;
	g_autofree gchar *made = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	write_file(world, "level.yaml",
	           "format: 36\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-23T00:00:00Z\"\nversion: \"0.71.0\"\n");
	write_file(world, "players/Hero.yaml",
	           "name: \"Hero\"\nposition: [0.5, 70, 0.5]\nhealth: 18\nspawn: [1.5, 65, 1.5]\ninventory:\n  - [0, \"stick\", 3, 0]\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_true(g_file_get_contents(ppath, &ptext, NULL, NULL));
	g_assert_nonnull(strstr(ptext, "stick"));
	/* a party in the file is there after another visit */
	write_file(world, "parties.yaml", "parties:\n  - fire: true\n    members: [\"Hero\", \"Friend\"]\n    markers:\n      []\n");
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(parties, &made, NULL, NULL));
	g_assert_nonnull(strstr(made, "Friend"));
	rm_rf(root);
}

/* format 37 (0.72) → 38: a life support unit from before rooms opens as it was */
static void
test_real_v37_world_air(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v37a", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *parties = g_build_filename(world, "parties.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *kept = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	write_file(world, "level.yaml",
	           "format: 37\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-23T00:00:00Z\"\nversion: \"0.72.0\"\n");
	write_file(world, "parties.yaml", "parties:\n  - fire: true\n    members: [\"Hero\", \"Friend\"]\n    markers:\n      []\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_true(g_file_get_contents(parties, &kept, NULL, NULL));
	g_assert_nonnull(strstr(kept, "Friend"));
	rm_rf(root);
}

/* format 38 (0.73) → 39: a train and a camper from before livable cars are
 * kept, and a room no car has is not */
static void
test_real_v38_world_cars(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v38c", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *vpath = g_build_filename(world, "vehicles.yaml", NULL);
	g_autofree gchar *rpath = g_build_filename(world, "railways.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *vtext = NULL;
	g_autofree gchar *rtext = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	write_file(world, "level.yaml",
	           "format: 38\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-23T00:00:00Z\"\nversion: \"0.73.0\"\n");
	write_file(world, "vehicles.yaml",
	           "vehicles:\n  - kind: \"teardrop_camper\"\n    pos: [3.5, 65.0, 3.5]\n    yaw: 90.0\n    battery: 600.0\n"
	           "    owner: \"Hero\"\n    health: 60.0\n    uid: 77\n    cargo:\n      - [0, \"stick\", 3, 0]\n");
	write_file(world, "railways.yaml", "nodes: []\nsegments: []\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_true(g_file_get_contents(vpath, &vtext, NULL, NULL));
	g_assert_nonnull(strstr(vtext, "teardrop_camper"));
	g_assert_nonnull(strstr(vtext, "stick"));
	g_assert_true(g_file_get_contents(rpath, &rtext, NULL, NULL));
	g_assert_nonnull(strstr(rtext, "segments:"));
	rm_rf(root);
}

/* format 39 (0.74) → 40: track with five numbers a piece is kept, and written back with six */
static void
test_real_v39_world_track(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v39t", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *rpath = g_build_filename(world, "railways.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *rtext = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	write_file(world, "level.yaml",
	           "format: 39\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-23T00:00:00Z\"\nversion: \"0.74.0\"\n");
	write_file(world, "railways.yaml",
	           "nodes:\n  - [1, 0.5, 65.0, 0.5, 1.0, 0.0, 0, 0]\n  - [2, 40.5, 65.0, 0.5, 1.0, 0.0, 0, 0]\n"
	           "segments:\n  - [5, 1, 1, 2, 0]\nstations: []\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_true(g_file_get_contents(rpath, &rtext, NULL, NULL));
	g_assert_nonnull(strstr(rtext, "- [5, 1, 1, 2, 0, 0]"));
	g_assert_nonnull(strstr(rtext, "opened:"));
	rm_rf(root);
}

/* format 40 (0.75) → 41: the line's track is kept, no party has a train yet, and the horde is the mode's */
static void
test_real_v40_world_line(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v40l", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *rpath = g_build_filename(world, "railways.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *rtext = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	write_file(world, "level.yaml",
	           "format: 40\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-23T00:00:00Z\"\nversion: \"0.75.0\"\n");
	write_file(world, "railways.yaml",
	           "nodes:\n  - [1, 0.5, 65.0, 0.5, 1.0, 0.0, 0, 0]\n  - [2, 40.5, 65.0, 0.5, 1.0, 0.0, 0, 0]\n"
	           "segments:\n  - [5, 1, 1, 2, 0, 0]\nstations: []\nopened: []\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_true(g_file_get_contents(rpath, &rtext, NULL, NULL));
	g_assert_nonnull(strstr(rtext, "- [5, 1, 1, 2, 0, 0]"));
	g_assert_nonnull(strstr(rtext, "bases:"));
	g_assert_nonnull(strstr(text, "pursuit: mode"));
	rm_rf(root);
}

/* format 41 (0.76) → 42: a town nobody has wronged remembers nothing */
static void
test_real_v41_world_towns(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v41t", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *rpath = g_build_filename(world, "railways.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *rtext = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	write_file(world, "level.yaml",
	           "format: 41\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-23T00:00:00Z\"\nversion: \"0.76.0\"\n");
	write_file(world, "railways.yaml",
	           "nodes:\n  - [1, 0.5, 65.0, 0.5, 1.0, 0.0, 0, 0]\n  - [2, 40.5, 65.0, 0.5, 1.0, 0.0, 0, 0]\n"
	           "segments:\n  - [5, 1, 1, 2, 0, 0]\nstations: []\nopened: []\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_true(g_file_get_contents(rpath, &rtext, NULL, NULL));
	g_assert_nonnull(strstr(rtext, "- [5, 1, 1, 2, 0, 0]"));
	g_assert_nonnull(strstr(rtext, "bases:"));
	g_assert_nonnull(strstr(text, "pursuit: mode"));
	rm_rf(root);
}

/* format 42 (0.77) → 43: the ledger stays, the board starts empty */
static void
test_real_v42_world_jobs(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v42j", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *epath = g_build_filename(world, "economy.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *etext = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	write_file(world, "level.yaml",
	           "format: 42\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-23T00:00:00Z\"\nversion: \"0.77.0\"\n");
	write_file(world, "economy.yaml",
	           "accounts:\n  \"hero\": 70\nopening:\nfrozen:\nledger:\n  - [1, \"@bank\", \"Hero\", 70, \"granted\"]\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_true(g_file_get_contents(epath, &etext, NULL, NULL));
	g_assert_nonnull(strstr(etext, "\"hero\": 70"));
	g_assert_nonnull(strstr(etext, "jobs:"));
	g_assert_nonnull(strstr(etext, "plots:"));
	rm_rf(root);
}

/* format 43 (0.78) → 44: a player on the Moon stays there, and the world
 * has no ships yet */
static void
test_real_v43_world_ships(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v43s", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *player = g_build_filename(world, "players", "Hero.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *ptext = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	write_file(world, "level.yaml",
	           "format: 43\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-24T00:00:00Z\"\nversion: \"0.78.0\"\n");
	write_file(world, "players/Hero.yaml",
	           "name: \"Hero\"\nposition: [-2097152.5, 70, 0.5]\nhealth: 18\ninventory: []\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_true(g_file_get_contents(player, &ptext, NULL, NULL));
	g_assert_nonnull(strstr(ptext, "-2097152"));
	rm_rf(root);
}

/* format 44 (0.79) → 45: the orbit record stays, nobody has a base on Mars */
static void
test_real_v44_world_mars(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v44m", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *progress = g_build_filename(world, "progression.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *ptext = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	write_file(world, "level.yaml",
	           "format: 44\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-24T00:00:00Z\"\nversion: \"0.79.0\"\n");
	write_file(world, "progression.yaml",
	           "mode: \"off\"\nsatellites: 1\nfirst-orbit: { by: Hero, time: 90 }\nresearch: {}\nteams: {}\nstats: {}\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_true(g_file_get_contents(progress, &ptext, NULL, NULL));
	g_assert_nonnull(strstr(ptext, "first-orbit: { by: Hero, time: 90 }"));
	g_assert_null(strstr(ptext, "first-mars"));
	rm_rf(root);
}

/* format 45 (0.80) → 46: a cities world from before mods could add to one:
 * it is not given any, whatever is installed, and nothing is off in it */
static void
test_real_v45_world_mods(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v45m", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *worldgen = g_build_filename(world, "worldgen", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(CraftWorldMods) mods = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	write_file(world, "level.yaml",
	           "format: 45\nname: \"w\"\nseed: 7\ngenerator: city2\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-24T00:00:00Z\"\nversion: \"0.80.0\"\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_false(g_file_test(worldgen, G_FILE_TEST_EXISTS));
	mods = craft_world_mods_load(world);
	g_assert_cmpuint(g_hash_table_size(mods->on) + g_hash_table_size(mods->off), ==, 0);
	rm_rf(root);
}

/* format 46 (0.82) → 47: no racks yet, so no compute.yaml, and it opens */
static void
test_real_v46_world_racks(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v46r", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	write_file(world, "level.yaml",
	           "format: 46\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-24T00:00:00Z\"\nversion: \"0.82.0\"\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	rm_rf(root);
}

/* format 47 (0.83) → 48: racks and projects, and no internet yet */
static void
test_real_v47_world_internet(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v47i", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	write_file(world, "level.yaml",
	           "format: 47\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-24T00:00:00Z\"\nversion: \"0.83.0\"\n");
	write_file(world, "compute.yaml", "next_serial: 7\nowners:\n  - player: \"Hero\"\n    project: geology\n    projects:\n      - { id: geology, level: 2, done: 1.5 }\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	rm_rf(root);
}

/* format 48 (0.84) → 49: machines on the net, and no AI yet */
static void
test_real_v48_world_ai(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v48a", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *net = g_build_filename(world, "internet.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *saved = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	write_file(world, "level.yaml",
	           "format: 48\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-24T00:00:00Z\"\nversion: \"0.86.0\"\n");
	write_file(world, "internet.yaml",
	           "day: 1\nhosts:\n  - { id: \"4000000000000007\", kind: 0, computer: 7, wireless: false, at: [1, 65, 2], owner: \"hero\", name: \"desk\", "
	           "address: \"\", fixed: \"\", vlan: 0, trusted: true, day: 1, shared: [] }\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	/* the machine is kept, and nobody else has typed on it */
	g_assert_true(g_file_get_contents(net, &saved, NULL, NULL));
	g_assert_nonnull(strstr(saved, "desk"));
	g_assert_nonnull(strstr(saved, "trusted: true, visited: false"));
	rm_rf(root);
}

/* format 49 (0.87) → 50: a day of AI, a gateway, and nothing in the sky yet */
static void
test_real_v49_world_links(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v49l", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *net = g_build_filename(world, "internet.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *saved = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	write_file(world, "level.yaml",
	           "format: 49\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-24T00:00:00Z\"\nversion: \"0.88.0\"\n");
	write_file(world, "internet.yaml",
	           "day: 1\nhosts:\n  - { id: \"4000000000000007\", kind: 0, computer: 7, wireless: false, at: [1, 65, 2], owner: \"hero\", name: \"desk\", "
	           "address: \"\", fixed: \"\", vlan: 0, trusted: true, day: 1, shared: [] }\nrouters:\n  - at: [5, 65, 5]\n    owner: hero\n    gateway: true\n    powered: true\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_true(g_file_get_contents(net, &saved, NULL, NULL));
	g_assert_nonnull(strstr(saved, "desk"));
	/* a gateway stays one */
	g_assert_nonnull(strstr(saved, "gateway: true\n    kind: 1"));
	rm_rf(root);
}

/* format 50 (0.90) → 51: a ledger of coins stays one of coins, a lease is one in coins */
static void
test_real_v50_world_librecoin(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v50l", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *money = g_build_filename(world, "economy.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *saved = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	write_file(world, "level.yaml",
	           "format: 50\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-24T00:00:00Z\"\nversion: \"0.90.0\"\n");
	write_file(world, "economy.yaml",
	           "accounts:\n  \"hero\": 70\n  \"@held\": 30\nopening:\nfrozen:\nledger:\n"
	           "  - [1798000000, \"@bank\", \"Hero\", 100, \"deposit\"]\n  - [1798000001, \"Hero\", \"@held\", 30, \"compute\"]\n"
	           "next_let: 3\nlease_hour: 50\ncompute_offers:\n  - { id: 1, owner: \"Ann\", to: \"\", tf: 60.00, price: 5 }\n"
	           "compute_leases:\n  - { id: 2, offer: 1, owner: \"ann\", renter: \"Hero\", tf: 60.00, price: 30, held: 30, served: 0, missed: 0, "
	           "hours: 0, good: 0, bad: 0, ending: false }\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_true(g_file_get_contents(money, &saved, NULL, NULL));
	g_assert_nonnull(strstr(saved, "\"hero\": 70"));
	g_assert_nonnull(strstr(saved, "currency: coins"));
	g_assert_null(strstr(saved, "currency: librecoin"));
	g_assert_null(strstr(saved, ", lc]"));
	rm_rf(root);
}

/* format 51 (0.91) → 52: librecoin, the pool and a drop are still there */
static void
test_real_v51_world_extras(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v51e", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *money = g_build_filename(world, "economy.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *saved = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	write_file(world, "level.yaml",
	           "format: 51\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-24T00:00:00Z\"\nversion: \"0.91.0\"\n");
	write_file(world, "economy.yaml",
	           "accounts:\n  \"hero\": 70\n  \"@held\": 30\nopening:\nfrozen:\nledger:\n"
	           "  - [1798000000, \"@bank\", \"Hero\", 100, \"deposit\"]\n  - [1798000001, \"Hero\", \"@held\", 30, \"compute\"]\n"
	           "  - [1798000002, \"@bank\", \"Hero\", 12, \"mined\", lc]\n"
	           "librecoin:\n  hour: 30\n  moved: 5.5\n  miners:\n    - { player: \"Hero\", pending: 3.25, spare: true }\n"
	           "dealers_sold:\ndealers_drops:\n  - { player: \"hero\", item: \"coil_rifle\", count: 1, x: 40, z: -60 }\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_true(g_file_get_contents(money, &saved, NULL, NULL));
	g_assert_nonnull(strstr(saved, "\"hero\": 70"));
	g_assert_nonnull(strstr(saved, "\"hero#lc\": 12"));
	g_assert_nonnull(strstr(saved, "pending: 3.25"));
	g_assert_nonnull(strstr(saved, "coil_rifle"));
	rm_rf(root);
}

/* format 52 (0.92) → 53: a customer's record and what was said are still there */
static void
test_real_v52_world_bays(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v52b", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *money = g_build_filename(world, "economy.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *saved = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	write_file(world, "level.yaml",
	           "format: 52\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-24T00:00:00Z\"\nversion: \"0.92.0\"\n");
	write_file(world, "economy.yaml",
	           "accounts:\n  \"hero\": 70\n  \"@held\": 30\nopening:\nfrozen:\nledger:\n"
	           "  - [1798000000, \"@bank\", \"Hero\", 100, \"deposit\"]\n  - [1798000001, \"Hero\", \"@held\", 30, \"compute\"]\n"
	           "  - [1798000002, \"@bank\", \"Hero\", 12, \"mined\", lc]\n"
	           "librecoin:\n  hour: 30\n  moved: 5.5\n  miners:\n    - { player: \"Hero\", pending: 3.25, spare: true }\n"
	           "dealers_sold:\ndealers_drops:\n  - { player: \"hero\", item: \"coil_rifle\", count: 1, x: 40, z: -60 }\n");
	write_file(world, "talks.yaml", "talks:\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_true(g_file_get_contents(money, &saved, NULL, NULL));
	g_assert_nonnull(strstr(saved, "\"hero\": 70"));
	g_assert_nonnull(strstr(saved, "\"hero#lc\": 12"));
	g_assert_nonnull(strstr(saved, "pending: 3.25"));
	g_assert_nonnull(strstr(saved, "coil_rifle"));
	rm_rf(root);
}

/* format 53 (0.93) → 54: a player's file from before ears could ring is as it was */
static void
test_real_v53_world_ears(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v53", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *player = g_build_filename(world, "players", "Hero.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *saved = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	write_file(world, "level.yaml",
	           "format: 53\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-25T00:00:00Z\"\nversion: \"0.93.0\"\n");
	write_file(world, "players/Hero.yaml",
	           "name: \"Hero\"\nposition: [0.5, 80, 0.5]\nyaw: 0\npitch: 0\ngame_mode: survival\nhealth: 11\nfood: 20\n"
	           "saturation: 5\nselected: 0\narmour:\n  - { slot: 0, item: iron_helmet, damage: 3 }\ninventory: []\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_true(g_file_get_contents(player, &saved, NULL, NULL));
	g_assert_nonnull(strstr(saved, "iron_helmet"));
	g_assert_null(strstr(saved, "ringing"));
	rm_rf(root);
}

/* format 54 (0.94) → 55: a shield from before the off hand held stacks is one shield */
static void
test_real_v54_world_offhand(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v54", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *player = g_build_filename(world, "players", "Hero.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *saved = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	write_file(world, "level.yaml",
	           "format: 54\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-25T00:00:00Z\"\nversion: \"0.94.1\"\n");
	write_file(world, "players/Hero.yaml",
	           "name: \"Hero\"\nposition: [0.5, 80, 0.5]\nyaw: 0\npitch: 0\ngame_mode: survival\nhealth: 11\nfood: 20\n"
	           "saturation: 5\nselected: 0\narmour:\n  - { slot: 4, item: iron_shield, damage: 7 }\ninventory: []\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_true(g_file_get_contents(player, &saved, NULL, NULL));
	g_assert_nonnull(strstr(saved, "iron_shield"));
	rm_rf(root);
}

/* format 55 (0.95) → 56: a body from before they could lie in a car */
static void
test_real_v55_world_bodies(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v55", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *bodies = g_build_filename(world, "bodies.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *saved = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	write_file(world, "level.yaml",
	           "format: 55\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: scavenger\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-25T00:00:00Z\"\nversion: \"0.95.0\"\n");
	write_file(world, "bodies.yaml",
	           "bodies:\n  - uid: 77\n    owner: \"Hero\"\n    pos: [3.5, 65.0, 4.5]\n    yaw: 10.00\n    expires: 72000\n"
	           "    items:\n      - [torch, 9, 0, 0]\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_true(g_file_get_contents(bodies, &saved, NULL, NULL));
	g_assert_nonnull(strstr(saved, "[torch, 9, 0, 0]"));
	g_assert_null(strstr(saved, "aboard"));
	rm_rf(root);
}

/* format 56 (0.96) → 57: nothing lay on the ground in one before; and a
 * lying.yaml somebody spoiled keeps only its good lines */
static void
test_real_v56_world_lying(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v56", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *lying = g_build_filename(world, "lying.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *none = NULL;
	g_autofree gchar *saved = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	write_file(world, "level.yaml",
	           "format: 56\nname: \"w\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-26T00:00:00Z\"\nversion: \"0.96.0\"\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_true(g_file_get_contents(lying, &none, NULL, NULL));
	g_assert_nonnull(strstr(none, "[]"));
	write_file(world, "lying.yaml",
	           "lying:\n  - [900.5, 65.0, 4.5, 60, 72000, torch, 9, 0, 0, 1]\n  - [900.5, .nan, 4.5, 60, 72000, torch, 8, 0, 0, 1]\n"
	           "  - [900.5, 65.0, 4.5, 60, 72000, no_such_thing, 7, 0, 0, 0]\n  - [1, 2]\n  - nonsense\n"
	           "  - [900.5, 65.0, 4.5, -5, 99999999999, torch, 60000, 0, 0, 0]\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(lying, &saved, NULL, NULL));
	g_assert_nonnull(strstr(saved, "torch, 9, 0, 0, 1]"));
	g_assert_null(strstr(saved, "torch, 8,"));
	g_assert_null(strstr(saved, "no_such_thing"));
	g_assert_null(strstr(saved, "60000"));
	g_assert_null(strstr(saved, "99999999999"));
	rm_rf(root);
}

/* format 57 (0.97) → 58: a refinery may say what it fills canisters with */
static void
test_real_v57_world_tap(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v57", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	write_file(world, "level.yaml",
	           "format: 57\nname: \"w\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-31T00:00:00Z\"\nversion: \"0.112.0\"\n");
	write_file(world, "lying.yaml", "lying: []\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	rm_rf(root);
}

/* format 58 (0.113) → 59: a player may say where their own machines stand */
static void
test_real_v58_world_places(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v58", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *player = g_build_filename(world, "players", "Hero.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *kept = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	write_file(world, "level.yaml",
	           "format: 58\nname: \"w\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-31T00:00:00Z\"\nversion: \"0.114.0\"\n");
	write_file(world, "players/Hero.yaml", "name: \"Hero\"\nposition: [0.5, 70, 0.5]\nhealth: 18\ninventory: []\nguide:\n  on: true\n  steps:\n    \"logs\": -1\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_true(g_file_get_contents(player, &kept, NULL, NULL));
	g_assert_nonnull(strstr(kept, "\"logs\": -1"));
	rm_rf(root);
}

/* format 59 (0.115) → 60: a player may say in which car of a train they are */
static void
test_real_v59_world_aboard(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v59", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *player = g_build_filename(world, "players", "Hero.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *kept = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	write_file(world, "level.yaml",
	           "format: 59\nname: \"w\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-31T00:00:00Z\"\nversion: \"0.120.0\"\n");
	write_file(world, "players/Hero.yaml", "name: \"Hero\"\nposition: [0.5, 70, 0.5]\nhealth: 18\ninventory: []\nguide:\n  on: true\n  steps:\n    \"logs\": -1\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_true(g_file_get_contents(player, &kept, NULL, NULL));
	g_assert_nonnull(strstr(kept, "\"logs\": -1"));
	rm_rf(root);
}

/* format 60 (0.121) → 61: trains have lights, and what lies in a car says so */
static void
test_real_v60_world_lights(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v60", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *player = g_build_filename(world, "players", "Hero.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *kept = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	write_file(world, "level.yaml",
	           "format: 60\nname: \"w\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-31T00:00:00Z\"\nversion: \"0.126.0\"\n");
	write_file(world, "players/Hero.yaml", "name: \"Hero\"\nposition: [0.5, 70, 0.5]\nhealth: 18\ninventory: []\nguide:\n  on: true\n  steps:\n    \"logs\": -1\n");
	/* a row as it was, one in a car, and one in no place at all */
	write_file(world, "lying.yaml",
	           "lying:\n  - [900.5, 65.0, 4.5, 60, 72000, torch, 9, 0, 0, 1]\n"
	           "  - [900.5, 65.0, 4.5, 60, 72000, torch, 7, 0, 0, 0, \"77\", 2.5, 2.0, 3.5]\n"
	           "  - [900.5, 65.0, 4.5, 60, 72000, torch, 5, 0, 0, 0, \"78\", .nan, 2.0, 3.5]\n");
	ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_true(g_file_get_contents(player, &kept, NULL, NULL));
	g_assert_nonnull(strstr(kept, "\"logs\": -1"));
	{
		g_autofree gchar *path = g_build_filename(world, "lying.yaml", NULL);
		g_autofree gchar *lying = NULL;

		g_assert_true(g_file_get_contents(path, &lying, NULL, NULL));
		g_assert_nonnull(strstr(lying, "torch, 9, 0, 0, 1]"));
		g_assert_nonnull(strstr(lying, "torch, 7, 0, 0, 0, \"77\", 2.500, 2.000, 3.500]"));
		g_assert_nonnull(strstr(lying, "torch, 5, 0, 0, 0]"));
	}
	rm_rf(root);
}

/* format 33 (0.62) → 34: a locked camper, no contracts yet */
static void
test_real_v33_world_contracts(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v33c", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *vpath = g_build_filename(world, "vehicles.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *vtext = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *const files[] = { "oil.yaml", "reservoirs: []\n", "progression.yaml",
	                               "mode: off\nsatellites: 0\nresearch: {}\nteams: {}\nstats: {}\n",
	                               "spills.yaml", "cells: []\n", "pollution.yaml", "columns: []\nemitted: {}\n",
	                               "railways.yaml", "nodes: []\nsegments: []\n",
	                               "economy.yaml", "accounts: {}\nfrozen: []\nledger: []\n",
	                               "containers.yaml", "next: 1\ncontainers: []\n", "bodies.yaml", "bodies: []\n",
	                               "settlements.yaml", "cleared: []\n", "hideouts.yaml", "hideouts: []\n",
	                               "vehicles.yaml",
	                               "vehicles:\n  - kind: \"teardrop_camper\"\n    pos: [3.5, 65.0, 3.5]\n    yaw: 90.0\n    fuel: 1200.0\n"
	                               "    battery: 600.0\n    water: 10000\n    owner: \"Hero\"\n    health: 60.0\n    uid: 77\n    cargo:\n      - [0, \"stick\", 3, 0]\n",
	                               "players/Hero.yaml", "name: \"Hero\"\nposition: [0.5, 70, 0.5]\nhealth: 18\nspawn: [1.5, 65, 1.5]\ninventory: []\n",
	                               "computers/.keep", "", "blockdata/.keep", "", NULL };
	guint i;

	write_file(world, "level.yaml",
	           "format: 33\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-23T00:00:00Z\"\nversion: \"0.59.0\"\n");
	for (i = 0; files[i] != NULL; i += 2)
		write_file(world, files[i], files[i + 1]);
	{ gboolean ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok); }
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	/* the truck and its cargo come through as they were */
	g_assert_true(g_file_get_contents(vpath, &vtext, NULL, NULL));
	g_assert_nonnull(strstr(vtext, "teardrop_camper"));
	g_assert_nonnull(strstr(vtext, "stick"));
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	rm_rf(root);
}

/* format 32 (0.60) → 33: a world with a camper that has its interior, not yet a lock */
static void
test_real_v32_world_locks(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v32l", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *vpath = g_build_filename(world, "vehicles.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *vtext = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *const files[] = { "oil.yaml", "reservoirs: []\n", "progression.yaml",
	                               "mode: off\nsatellites: 0\nresearch: {}\nteams: {}\nstats: {}\n",
	                               "spills.yaml", "cells: []\n", "pollution.yaml", "columns: []\nemitted: {}\n",
	                               "railways.yaml", "nodes: []\nsegments: []\n",
	                               "economy.yaml", "accounts: {}\nfrozen: []\nledger: []\n",
	                               "containers.yaml", "next: 1\ncontainers: []\n", "bodies.yaml", "bodies: []\n",
	                               "settlements.yaml", "cleared: []\n", "hideouts.yaml", "hideouts: []\n",
	                               "vehicles.yaml",
	                               "vehicles:\n  - kind: \"teardrop_camper\"\n    pos: [3.5, 65.0, 3.5]\n    yaw: 90.0\n    fuel: 1200.0\n"
	                               "    battery: 600.0\n    water: 10000\n    owner: \"Hero\"\n    health: 60.0\n    uid: 77\n    cargo:\n      - [0, \"stick\", 3, 0]\n",
	                               "players/Hero.yaml", "name: \"Hero\"\nposition: [0.5, 70, 0.5]\nhealth: 18\nspawn: [1.5, 65, 1.5]\ninventory: []\n",
	                               "computers/.keep", "", "blockdata/.keep", "", NULL };
	guint i;

	write_file(world, "level.yaml",
	           "format: 32\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-23T00:00:00Z\"\nversion: \"0.59.0\"\n");
	for (i = 0; files[i] != NULL; i += 2)
		write_file(world, files[i], files[i + 1]);
	{ gboolean ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok); }
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	/* the truck and its cargo come through as they were */
	g_assert_true(g_file_get_contents(vpath, &vtext, NULL, NULL));
	g_assert_nonnull(strstr(vtext, "teardrop_camper"));
	g_assert_nonnull(strstr(vtext, "stick"));
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	rm_rf(root);
}

/* format 31 (0.59) → 32: a world with a truck and a hideout, no campers */
static void
test_real_v31_world_campers(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v31c", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *vpath = g_build_filename(world, "vehicles.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *vtext = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *const files[] = { "oil.yaml", "reservoirs: []\n", "progression.yaml",
	                               "mode: off\nsatellites: 0\nresearch: {}\nteams: {}\nstats: {}\n",
	                               "spills.yaml", "cells: []\n", "pollution.yaml", "columns: []\nemitted: {}\n",
	                               "railways.yaml", "nodes: []\nsegments: []\n",
	                               "economy.yaml", "accounts: {}\nfrozen: []\nledger: []\n",
	                               "containers.yaml", "next: 1\ncontainers: []\n", "bodies.yaml", "bodies: []\n",
	                               "settlements.yaml", "cleared: []\n", "hideouts.yaml", "hideouts: []\n",
	                               "vehicles.yaml",
	                               "vehicles:\n  - kind: \"truck\"\n    pos: [3.5, 65.0, 3.5]\n    yaw: 90.0\n    fuel: 1200.0\n"
	                               "    health: 100.0\n    uid: 77\n    cargo:\n      - [0, \"stick\", 3, 0]\n",
	                               "players/Hero.yaml", "name: \"Hero\"\nposition: [0.5, 70, 0.5]\nhealth: 18\nspawn: [1.5, 65, 1.5]\ninventory: []\n",
	                               "computers/.keep", "", "blockdata/.keep", "", NULL };
	guint i;

	write_file(world, "level.yaml",
	           "format: 31\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-23T00:00:00Z\"\nversion: \"0.59.0\"\n");
	for (i = 0; files[i] != NULL; i += 2)
		write_file(world, files[i], files[i + 1]);
	{ gboolean ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok); }
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	/* the truck and its cargo come through as they were */
	g_assert_true(g_file_get_contents(vpath, &vtext, NULL, NULL));
	g_assert_nonnull(strstr(vtext, "truck"));
	g_assert_nonnull(strstr(vtext, "stick"));
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	rm_rf(root);
}

static void
test_real_v30_world_hideouts(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v30h", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *player = g_build_filename(world, "players", "Hero.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *ptext = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *const files[] = { "oil.yaml", "reservoirs: []\n", "progression.yaml",
	                               "mode: off\nsatellites: 0\nresearch: {}\nteams: {}\nstats: {}\n",
	                               "spills.yaml", "cells: []\n", "pollution.yaml", "columns: []\nemitted: {}\n",
	                               "railways.yaml", "nodes: []\nsegments: []\n",
	                               "economy.yaml", "accounts: {}\nfrozen: []\nledger: []\n",
	                               "containers.yaml", "next: 1\ncontainers: []\n", "bodies.yaml", "bodies: []\n",
	                               "settlements.yaml", "cleared: []\n",
	                               "players/Hero.yaml", "name: \"Hero\"\nposition: [0.5, 70, 0.5]\nhealth: 18\nreputation: { villagers: 12 }\ninventory: []\n",
	                               "computers/.keep", "", "blockdata/.keep", "", NULL };
	guint i;

	write_file(world, "level.yaml",
	           "format: 30\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-22T00:00:00Z\"\nversion: \"0.58.0\"\n");
	for (i = 0; files[i] != NULL; i += 2)
		write_file(world, files[i], files[i + 1]);
	{ gboolean ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok); }
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_true(g_file_get_contents(player, &ptext, NULL, NULL));
	g_assert_nonnull(strstr(ptext, "villagers: 12"));
	{
		g_autofree gchar *hpath = g_build_filename(world, "hideouts.yaml", NULL);
		g_autofree gchar *htext = NULL;

		g_assert_true(g_file_get_contents(hpath, &htext, NULL, NULL));
		g_assert_nonnull(strstr(htext, "hideouts:"));
	}
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
}

static void
test_real_v29_world_zombies(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v29z", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *player = g_build_filename(world, "players", "Hero.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *ptext = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *const files[] = { "oil.yaml", "reservoirs: []\n", "progression.yaml",
	                               "mode: off\nsatellites: 0\nresearch: {}\nteams: {}\nstats: {}\n",
	                               "spills.yaml", "cells: []\n", "pollution.yaml", "columns: []\nemitted: {}\n",
	                               "railways.yaml", "nodes: []\nsegments: []\n",
	                               "economy.yaml", "accounts: {}\nfrozen: []\nledger: []\n",
	                               "containers.yaml", "next: 1\ncontainers: []\n", "bodies.yaml", "bodies: []\n",
	                               "settlements.yaml", "cleared: []\n",
	                               "players/Hero.yaml", "name: \"Hero\"\nposition: [0.5, 70, 0.5]\nhealth: 18\nreputation: { villagers: 12 }\ninventory: []\n",
	                               "computers/.keep", "", "blockdata/.keep", "", NULL };
	guint i;

	write_file(world, "level.yaml",
	           "format: 29\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-22T00:00:00Z\"\nversion: \"0.57.0\"\n");
	for (i = 0; files[i] != NULL; i += 2)
		write_file(world, files[i], files[i + 1]);
	{ gboolean ok = open_once(world, &error);
	g_assert_no_error(error);
	g_assert_true(ok); }
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_true(g_file_get_contents(player, &ptext, NULL, NULL));
	g_assert_nonnull(strstr(ptext, "villagers: 12"));
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
}

/*
 * format 28 (0.55) → 29 (0.57): people and factions.  settlements.yaml is
 * made with nothing cleared; a player file without standings keeps loading
 * (and gains them once earned); a second open changes nothing
 */
static void
test_real_v28_world_people(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v28p", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *settlements = g_build_filename(world, "settlements.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *stext = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *const files[] = { "oil.yaml", "reservoirs: []\n", "progression.yaml",
	                               "mode: off\nsatellites: 0\nresearch: {}\nteams: {}\nstats: {}\n",
	                               "spills.yaml", "cells: []\n", "pollution.yaml", "columns: []\nemitted: {}\n",
	                               "railways.yaml", "nodes: []\nsegments: []\n",
	                               "economy.yaml", "accounts: {}\nfrozen: []\nledger: []\n",
	                               "containers.yaml", "next: 1\ncontainers: []\n", "bodies.yaml", "bodies: []\n",
	                               "computers/.keep", "", "blockdata/.keep", "", NULL };
	guint i;

	write_file(world, "level.yaml",
	           "format: 28\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-22T00:00:00Z\"\nversion: \"0.55.0\"\n");
	for (i = 0; files[i] != NULL; i += 2)
		write_file(world, files[i], files[i + 1]);
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_true(g_file_get_contents(settlements, &stext, NULL, NULL));
	g_assert_nonnull(strstr(stext, "cleared:"));
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
}

/*
 * format 27 (0.54) → 28 (0.55): the grid inventory.  containers.yaml and
 * bodies.yaml are made, empty; the world opens; a second open changes
 * nothing
 */
static void
test_real_v27_world_grid(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v27g", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *containers = g_build_filename(world, "containers.yaml", NULL);
	g_autofree gchar *bodies = g_build_filename(world, "bodies.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *const files[] = { "oil.yaml", "reservoirs: []\n", "progression.yaml",
	                               "mode: off\nsatellites: 0\nresearch: {}\nteams: {}\nstats: {}\n",
	                               "spills.yaml", "cells: []\n", "pollution.yaml", "columns: []\nemitted: {}\n",
	                               "railways.yaml", "nodes: []\nsegments: []\n",
	                               "economy.yaml", "accounts: {}\nfrozen: []\nledger: []\n",
	                               "computers/.keep", "", "blockdata/.keep", "", NULL };
	guint i;

	write_file(world, "level.yaml",
	           "format: 27\nname: \"w\"\nseed: 7\ngenerator: flat\nmode: survival\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-22T00:00:00Z\"\nversion: \"0.54.0\"\n");
	for (i = 0; files[i] != NULL; i += 2)
		write_file(world, files[i], files[i + 1]);
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_true(g_file_test(containers, G_FILE_TEST_EXISTS));
	g_assert_true(g_file_test(bodies, G_FILE_TEST_EXISTS));
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
}

/*
 * format 26 (0.53) → 27 (0.54): world modes.  A world made before them is
 * survival: level.yaml gains `mode: survival`, the server runs the survival
 * mode, and the world's generator stays the one it was made with (not the
 * mode's)
 */
static void
test_real_v26_world_mode(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v26m", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *const files[] = { "oil.yaml", "reservoirs: []\n", "progression.yaml",
	                               "mode: off\nsatellites: 0\nresearch: {}\nteams: {}\nstats: {}\n",
	                               "spills.yaml", "cells: []\n", "pollution.yaml", "columns: []\nemitted: {}\n",
	                               "railways.yaml", "nodes: []\nsegments: []\n",
	                               "economy.yaml", "accounts: {}\nfrozen: []\nledger: []\n",
	                               "computers/.keep", "", "blockdata/.keep", "", NULL };
	guint i;

	write_file(world, "level.yaml",
	           "format: 26\nname: \"w\"\nseed: 7\ngenerator: classic\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-22T00:00:00Z\"\nversion: \"0.53.0\"");
	for (i = 0; files[i] != NULL; i += 2)
		write_file(world, files[i], files[i + 1]);
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_assert_nonnull(strstr(text, "\nmode: survival\n"));
	g_assert_nonnull(strstr(text, "generator: classic\n"));
	/* the step again changes nothing */
	g_clear_pointer(&text, g_free);
	g_assert_true(open_once(world, &error));
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_null(strstr(strstr(text, "\nmode: survival\n") + 1, "\nmode: survival\n"));
}

/*
 * format 25 (0.48): a format 24 world gains an empty railways.yaml; a
 * hostile one keeps only what is sound: no node out of the world or
 * without a heading, no piece on missing nodes, no station with a bad
 * name, no signal facing nowhere, no train of an unknown kind or on
 * missing track
 */
static void
test_real_v24_world_railways(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v24r", NULL);
	g_autofree gchar *level = g_build_filename(world, "level.yaml", NULL);
	g_autofree gchar *rail = g_build_filename(world, "railways.yaml", NULL);
	g_autofree gchar *world2 = g_build_filename(root, "v25r", NULL);
	g_autofree gchar *rail2 = g_build_filename(world2, "railways.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *head =
		"name: \"w\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
		"border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
		"hardcore: false\ntime: 100\ncreated: \"2026-12-22T00:00:00Z\"\nversion: \"0.47.0\"\n";
	g_autofree gchar *v24 = g_strconcat("format: 24\n", head, NULL);
	g_autofree gchar *v25 = g_strconcat("format: 25\n", head, NULL);
	const gchar *const files[] = { "oil.yaml", "reservoirs: []\n", "progression.yaml",
	                               "mode: off\nsatellites: 0\nresearch: {}\nteams: {}\nstats: {}\n",
	                               "spills.yaml", "cells: []\n", "pollution.yaml", "columns: []\nemitted: {}\n",
	                               "computers/.keep", "", "blockdata/.keep", "", NULL };
	guint i;

	write_file(world, "level.yaml", v24);
	for (i = 0; files[i] != NULL; i += 2)
		write_file(world, files[i], files[i + 1]);
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(level, &text, NULL, NULL));
	g_assert_true(has_current_format(text));
	g_clear_pointer(&text, g_free);
	g_assert_true(g_file_get_contents(rail, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "segments:"));
	g_clear_pointer(&text, g_free);

	write_file(world2, "level.yaml", v25);
	for (i = 0; files[i] != NULL; i += 2)
		write_file(world2, files[i], files[i + 1]);
	write_file(world2, "railways.yaml",
	           "nodes:\n"
	           "  - [1, 0.5, 65, 0.5, 0, -1, 0, 0]\n"
	           "  - [2, 0.5, 65, -39.5, 0, -1, 0, 0]\n"
	           "  - [3, 99999999, 65, 0.5, 0, -1, 0, 0]\n"
	           "  - [4, 5.5, 65, 0.5, 0, 0, 0, 0]\n"
	           "  - [5, nan, 65, 0.5, 0, -1, 0, 0]\n"
	           "segments:\n"
	           "  - [1, 1, 1, 2, 0]\n"
	           "  - [2, 1, 1, 77, 0]\n"
	           "  - [3, 2, 7, 1, 0]\n"
	           "stations:\n"
	           "  - { pos: [3, 65, -10], mode: load, name: \"Docks\" }\n"
	           "  - { pos: [3, 65, -20], mode: load, name: \"<script>\" }\n"
	           "  - { pos: [99999999, 65, -20], mode: load, name: \"Far\" }\n"
	           "signals:\n"
	           "  - [3, 65, -30, 9, 1, 0]\n"
	           "masts: []\ntowers: []\nlevers: []\n"
	           "trains:\n"
	           "  - id: 1\n    owner: \"Ann\"\n    front: 30\n    path:\n      - [1, 1]\n    cars:\n"
	           "      - kind: \"diesel_locomotive\"\n        fuel: 99999999\n"
	           "  - id: 2\n    front: 3\n    path:\n      - [9, 1]\n    cars:\n      - kind: \"boxcar\"\n"
	           "  - id: 3\n    front: 3\n    path:\n      - [1, 1]\n    cars:\n      - kind: \"spaceship\"\n      - kind: \"spaceship\"\n      - kind: \"zeppelin\"\n");
	/* 0.81: a car no table knows may be a mod's that is missing: the world is
	 * not opened, so that saving it cannot lose the car, until told to */
	g_assert_false(open_once(world2, &error));
	g_assert_nonnull(error);
	g_assert_nonnull(strstr(error->message, "2 spaceship, 1 zeppelin"));
	g_assert_nonnull(strstr(error->message, "drop_missing_cars"));
	g_clear_error(&error);
	g_assert_true(g_file_get_contents(rail2, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "spaceship"));
	g_clear_pointer(&text, g_free);
	write_file(world2, "mods.yaml", "drop_missing_cars: true\n");
	g_assert_true(open_once(world2, &error));
	g_assert_no_error(error);
	/* once: another mod missing another day is asked about again; and the
	 * world as it was is kept */
	{
		g_autoptr(CraftWorldMods) wm = craft_world_mods_load(world2);
		g_autofree gchar *kept = craft_world_backup_default_dir(world2);
		g_autoptr(GDir) dir = g_dir_open(kept, 0, NULL);
		const gchar *name;
		gboolean found = FALSE;

		g_assert_false(wm->drop_missing_cars);
		while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
			found |= strstr(name, "-cars-") != NULL;
		g_assert_true(found);
	}
	/* leave given when nothing is missing does not wait for later */
	write_file(world2, "mods.yaml", "drop_missing_cars: true\n");
	g_assert_true(open_once(world2, &error));
	g_assert_no_error(error);
	{
		g_autoptr(CraftWorldMods) wm = craft_world_mods_load(world2);

		g_assert_false(wm->drop_missing_cars);
	}
	g_assert_true(g_file_get_contents(rail2, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "  - [1, 1, 1, 2, 0, 0]"));
	g_assert_null(strstr(text, "  - [2, 1, 1, 77, 0]"));
	g_assert_null(strstr(text, "99999999"));
	g_assert_nonnull(strstr(text, "\"Docks\""));
	g_assert_null(strstr(text, "script"));
	g_assert_null(strstr(text, "  - [3, 65, -30, 9"));
	g_assert_nonnull(strstr(text, "kind: \"diesel_locomotive\""));
	/* the fuel clamped to the tank */
	g_assert_nonnull(strstr(text, "fuel: 16000.000"));
	g_assert_null(strstr(text, "boxcar"));
	g_assert_null(strstr(text, "spaceship"));
	rm_rf(root);
}

/*
 * vehicles.yaml is input: unknown kinds, positions that are not numbers
 * or out of the world, fuel past the tank, cargo of unknown items or out
 * of range are dropped or clamped; the good vehicle survives a save
 * (parked: nobody loads its area), cargo by name
 */
static void
test_hostile_vehicles(void)
{
	g_autofree gchar *root = tmp_dir();
	g_autofree gchar *world = g_build_filename(root, "v12w", NULL);
	g_autofree gchar *vehicles = g_build_filename(world, "vehicles.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;

	write_file(world, "level.yaml",
	           "format: 12\nname: \"v12w\"\nseed: 7\ngenerator: flat\nmin_y: -64\nmax_y: 255\n"
	           "border: 1000000\nspawn: [0.5, 80, 0.5]\ngame_mode: survival\ndifficulty: normal\n"
	           "hardcore: false\ntime: 100\ncreated: \"2026-12-18T00:00:00Z\"\nversion: \"0.30.0\"\n");
	write_file(world, "oil.yaml", "reservoirs: []\n");
	write_file(world, "computers/.keep", "");
	write_file(world, "blockdata/.keep", "");
	write_file(world, "vehicles.yaml",
	           "vehicles:\n"
	           "  - { kind: truck, pos: [5000.5, 70, 5000.5], yaw: 90, fuel: 99999999, health: .nan,\n"
	           "      cargo: [[0, iron_ingot, 5, 0], [1, no_such_item, 3, 0], [99, iron_ingot, 1, 0], [2, iron_ingot, 9999, 0], [3, coal, 2, 0],\n"
	           "              [4, iron_sword, 40, 0], [5, iron_ingot, -3, 0], [6, iron_ingot, 0, 0], [7, iron_ingot, 1, 70000]] }\n"
	           "  - { kind: hovercraft, pos: [1, 2, 3] }\n"
	           "  - { kind: atv, pos: [.nan, 2, 3] }\n"
	           "  - { kind: atv, pos: [1, 99999, 3] }\n"
	           "  - { kind: boat, pos: [1, 2] }\n"
	           "  - 12\n"
	           "  - { kind: boat, pos: nope }\n");
	g_assert_true(open_once(world, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(vehicles, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "fuel: 40000.0"));
	g_assert_nonnull(strstr(text, "[0, \"iron_ingot\", 5, 0]"));
	g_assert_nonnull(strstr(text, "[3, \"coal\", 2, 0]"));
	g_assert_null(strstr(text, "no_such_item"));
	/* a stack past its item's limit (40 swords), a negative or empty count and
	 * a damage past 16 bits are not stacks the game makes: dropped */
	g_assert_null(strstr(text, "iron_sword"));
	g_assert_null(strstr(text, "[5,"));
	g_assert_null(strstr(text, "[6,"));
	g_assert_null(strstr(text, "[7,"));
	g_assert_nonnull(strstr(text, "kind: \"truck\""));
	g_assert_null(strstr(text, "9999"));
	g_assert_null(strstr(text, "hovercraft"));
	g_assert_null(strstr(text, "kind: \"atv\""));
	g_assert_null(strstr(text, "kind: \"boat\""));
	rm_rf(root);
}

/* saved contents load by name: an item that moved keeps its slot */
static void
test_contents_by_name(void)
{
	g_autoptr(LrgVoxelBlockRegistry) blocks = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftItemRegistry) items = craft_item_registry_load(blocks, NULL, NULL);
	guint16 beef = craft_item_registry_lookup(items, "cooked_beef");
	GVariantBuilder slots_b;
	GVariantBuilder names_b;
	GVariantDict d;
	g_autoptr(GVariant) loaded = NULL;
	g_autoptr(GVariant) slots = NULL;
	guint16 id;
	guint16 count;
	guint16 damage;
	guint32 data;

	/* ids from some other numbering: the names win */
	g_variant_builder_init(&slots_b, G_VARIANT_TYPE("a(qqq)"));
	g_variant_builder_add(&slots_b, "(qqq)", (guint16)(beef + 7), (guint16)3, (guint16)0);
	g_variant_builder_add(&slots_b, "(qqq)", (guint16)1, (guint16)4, (guint16)0);
	g_variant_builder_init(&names_b, G_VARIANT_TYPE("as"));
	g_variant_builder_add(&names_b, "s", "cooked_beef");
	g_variant_builder_add(&names_b, "s", "no_such_item");
	g_variant_dict_init(&d, NULL);
	g_variant_dict_insert_value(&d, "items", g_variant_builder_end(&slots_b));
	g_variant_dict_insert_value(&d, "item-names", g_variant_builder_end(&names_b));
	/* the unknown name is dropped with a warning (structured logs: not fatal here) */
	g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
	loaded = craft_item_registry_resolve_state_items(items, g_variant_dict_end(&d));
	g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL | G_LOG_LEVEL_WARNING);
	/* an older `a(qqq)` comes back as the current `a(qqqu)`, data 0 (format 17) */
	slots = g_variant_lookup_value(loaded, "items", G_VARIANT_TYPE(CRAFT_ITEM_STACKS_VARIANT));
	g_assert_nonnull(slots);
	g_variant_get_child(slots, 0, CRAFT_ITEM_STACK_VARIANT, &id, &count, &damage, &data);
	g_assert_cmpuint(id, ==, beef);
	g_assert_cmpuint(count, ==, 3);
	g_assert_cmpuint(data, ==, 0);
	g_variant_get_child(slots, 1, CRAFT_ITEM_STACK_VARIANT, &id, &count, &damage, &data);
	g_assert_cmpuint(id, ==, CRAFT_ITEM_NONE);
	g_assert_cmpuint(count, ==, 0);
}

/* stacks carry their data (a disk id) through a save by name (format 17) */
static void
test_contents_keep_data(void)
{
	g_autoptr(LrgVoxelBlockRegistry) blocks = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftItemRegistry) items = craft_item_registry_load(blocks, NULL, NULL);
	guint16 beef = craft_item_registry_lookup(items, "cooked_beef");
	CraftItemStack st = { 0, 0, 0, 0 };
	g_autoptr(CraftInventory) inv = craft_inventory_new(2, items);
	g_autoptr(CraftInventory) back = craft_inventory_new(2, items);
	g_autoptr(GVariant) named = NULL;
	g_autoptr(GVariant) loaded = NULL;
	g_autoptr(GVariant) slots = NULL;
	GVariantDict d;

	st.item = beef;
	st.count = 2;
	st.data = 4242;
	craft_inventory_set(inv, 1, &st);
	g_variant_dict_init(&d, NULL);
	g_variant_dict_insert_value(&d, "items", craft_inventory_to_variant(inv));
	named = craft_item_registry_name_state_items(items, g_variant_dict_end(&d));
	loaded = craft_item_registry_resolve_state_items(items, g_variant_ref(named));
	slots = craft_item_stacks_lookup(loaded, "items");
	craft_inventory_set_from_variant(back, slots);
	g_assert_cmpuint(craft_inventory_get(back, 1)->item, ==, beef);
	g_assert_cmpuint(craft_inventory_get(back, 1)->data, ==, 4242);
	/* stacks with different data never merge */
	st.data = 7;
	st.count = 1;
	g_assert_false(craft_item_stack_can_merge(&st, craft_inventory_get(back, 1)));
	g_assert_cmpuint(craft_inventory_add(back, &st), ==, 0);
	g_assert_cmpuint(craft_inventory_get(back, 0)->data, ==, 7);
	g_assert_cmpuint(craft_inventory_get(back, 1)->count, ==, 2);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/upgrade/backup-roundtrip", test_backup_roundtrip);
	g_test_add_func("/upgrade/contents-keep-data", test_contents_keep_data);
	g_test_add_func("/upgrade/real-v16-world", test_real_v16_world);
	g_test_add_func("/upgrade/real-v17-world-robots", test_real_v17_world_robots);
	g_test_add_func("/upgrade/real-v18-world", test_real_v18_world);
	g_test_add_func("/upgrade/real-v19-world-animals", test_real_v19_world_animals);
	g_test_add_func("/upgrade/real-v20-world-claims", test_real_v20_world_claims);
	g_test_add_func("/upgrade/real-v21-world-progression", test_real_v21_world_progression);
	g_test_add_func("/upgrade/real-v22-world-spills", test_real_v22_world_spills);
	g_test_add_func("/upgrade/real-v23-world-pollution", test_real_v23_world_pollution);
	g_test_add_func("/upgrade/real-v24-world-railways", test_real_v24_world_railways);
	g_test_add_func("/upgrade/real-v26-world-mode", test_real_v26_world_mode);
	g_test_add_func("/upgrade/real-v27-world-grid", test_real_v27_world_grid);
	g_test_add_func("/upgrade/real-v28-world-people", test_real_v28_world_people);
	g_test_add_func("/upgrade/real-v29-world-zombies", test_real_v29_world_zombies);
	g_test_add_func("/upgrade/real-v36-world-parties", test_real_v36_world_parties);
	g_test_add_func("/upgrade/real-v37-world-air", test_real_v37_world_air);
	g_test_add_func("/upgrade/real-v38-world-cars", test_real_v38_world_cars);
	g_test_add_func("/upgrade/real-v39-world-track", test_real_v39_world_track);
	g_test_add_func("/upgrade/real-v40-world-line", test_real_v40_world_line);
	g_test_add_func("/upgrade/real-v41-world-towns", test_real_v41_world_towns);
	g_test_add_func("/upgrade/real-v42-world-jobs", test_real_v42_world_jobs);
	g_test_add_func("/upgrade/real-v43-world-ships", test_real_v43_world_ships);
	g_test_add_func("/upgrade/real-v45-world-mods", test_real_v45_world_mods);
	g_test_add_func("/upgrade/real-v46-racks", test_real_v46_world_racks);
	g_test_add_func("/upgrade/real-v47-internet", test_real_v47_world_internet);
	g_test_add_func("/upgrade/real-v48-ai", test_real_v48_world_ai);
	g_test_add_func("/upgrade/real-v49-links", test_real_v49_world_links);
	g_test_add_func("/upgrade/real-v50-librecoin", test_real_v50_world_librecoin);
	g_test_add_func("/upgrade/real-v51-extras", test_real_v51_world_extras);
	g_test_add_func("/upgrade/real-v52-bays", test_real_v52_world_bays);
	g_test_add_func("/upgrade/real-v53-world-ears", test_real_v53_world_ears);
	g_test_add_func("/upgrade/real-v54-offhand", test_real_v54_world_offhand);
	g_test_add_func("/upgrade/real-v55-bodies", test_real_v55_world_bodies);
	g_test_add_func("/upgrade/real-v56-lying", test_real_v56_world_lying);
	g_test_add_func("/upgrade/real-v57-tap", test_real_v57_world_tap);
	g_test_add_func("/upgrade/real-v58-places", test_real_v58_world_places);
	g_test_add_func("/upgrade/real-v59-world-aboard", test_real_v59_world_aboard);
	g_test_add_func("/upgrade/real-v60-world-lights", test_real_v60_world_lights);
	g_test_add_func("/upgrade/real-v44-world-mars", test_real_v44_world_mars);
	g_test_add_func("/upgrade/real-v35-world-guides", test_real_v35_world_guides);
	g_test_add_func("/upgrade/real-v34-world-jobs", test_real_v34_world_jobs);
	g_test_add_func("/upgrade/real-v33-world-contracts", test_real_v33_world_contracts);
	g_test_add_func("/upgrade/real-v32-world-locks", test_real_v32_world_locks);
	g_test_add_func("/upgrade/real-v31-world-campers", test_real_v31_world_campers);
	g_test_add_func("/upgrade/real-v30-world-hideouts", test_real_v30_world_hideouts);
	g_test_add_func("/upgrade/chain-several-versions", test_chain_several_versions);
	g_test_add_func("/upgrade/real-v2-world", test_real_v2_world);
	g_test_add_func("/upgrade/real-v5-world", test_real_v5_world);
	g_test_add_func("/upgrade/contents-by-name", test_contents_by_name);
	g_test_add_func("/upgrade/v5-damaged-blockdata", test_v5_damaged_blockdata);
	g_test_add_func("/upgrade/v5-unknown-and-named", test_v5_unknown_and_named);
	g_test_add_func("/upgrade/real-v6-world", test_real_v6_world);
	g_test_add_func("/upgrade/real-v7-world", test_real_v7_world);
	g_test_add_func("/upgrade/real-v8-world", test_real_v8_world);
	g_test_add_func("/upgrade/real-v9-world", test_real_v9_world);
	g_test_add_func("/upgrade/real-v10-world", test_real_v10_world);
	g_test_add_func("/upgrade/hostile-networks", test_hostile_networks);
	g_test_add_func("/upgrade/chain-gap", test_chain_gap);
	g_test_add_func("/upgrade/newer-world", test_newer_world);
	g_test_add_func("/upgrade/failure-restores", test_failure_restores);
	g_test_add_func("/upgrade/v8-damaged-blockdata", test_v8_damaged_blockdata);
	g_test_add_func("/upgrade/real-v1-world", test_real_v1_world);
	g_test_add_func("/upgrade/real-v11-world", test_real_v11_world);
	g_test_add_func("/upgrade/hostile-vehicles", test_hostile_vehicles);
	g_test_add_func("/upgrade/real-v12-world", test_real_v12_world);
	g_test_add_func("/upgrade/real-v13-world", test_real_v13_world);
	g_test_add_func("/upgrade/real-v14-world", test_real_v14_world);
	g_test_add_func("/upgrade/real-v15-world", test_real_v15_world);
	return g_test_run();
}
