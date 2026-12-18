/* test-config-schema.c - the schema, the embedded default and the checked-in files agree
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <librecraft.h>

#include <string.h>

/* every default validates against its own option */
static void
test_defaults_valid(void)
{
	guint i;

	for (i = 0; i < craft_config_schema_get_n_options(); i++)
	{
		const CraftConfigOption *opt = craft_config_schema_get_option(i);
		g_autoptr(GError) error = NULL;

		if (opt->type == CRAFT_CONFIG_TYPE_SECTION || opt->type == CRAFT_CONFIG_TYPE_STRING_LIST)
			continue;
		g_assert_true(craft_config_option_validate(opt, opt->default_value, &error));
		g_assert_no_error(error);
	}
}

/* a section row precedes its children, and every option has a section */
static void
test_sections_precede_children(void)
{
	guint i;

	for (i = 0; i < craft_config_schema_get_n_options(); i++)
	{
		const CraftConfigOption *opt = craft_config_schema_get_option(i);
		const gchar *dot = strrchr(opt->key, '.');
		g_autofree gchar *parent = NULL;
		const CraftConfigOption *sec;
		guint j;
		gboolean before;

		g_assert_nonnull(opt->doc);
		if (dot == NULL)
		{
			g_assert_cmpint(opt->type, ==, CRAFT_CONFIG_TYPE_SECTION);
			continue;
		}
		parent = g_strndup(opt->key, (gsize)(dot - opt->key));
		sec = craft_config_schema_lookup(parent);
		g_assert_nonnull(sec);
		g_assert_cmpint(sec->type, ==, CRAFT_CONFIG_TYPE_SECTION);
		before = FALSE;
		for (j = 0; j < i; j++)
		{
			if (craft_config_schema_get_option(j) == sec)
				before = TRUE;
		}
		g_assert_true(before);
	}
}

/* the embedded default is exactly what the schema renders */
static void
test_embedded_matches_schema(void)
{
	g_autofree gchar *rendered = craft_config_schema_render_yaml();

	g_assert_cmpstr(craft_config_get_default_yaml(), ==, rendered);
}

/* the checked-in files are current: `make config-files` was run */
static void
test_files_current(void)
{
	g_autofree gchar *yaml_path = g_build_filename(CRAFT_TEST_SRCDIR, "data", "default-config.yaml", NULL);
	g_autofree gchar *org_path = g_build_filename(CRAFT_TEST_SRCDIR, "docs", "configuration", "options.org", NULL);
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *org = NULL;
	g_autofree gchar *want_yaml = craft_config_schema_render_yaml();
	g_autofree gchar *want_org = craft_config_schema_render_org();

	g_assert_true(g_file_get_contents(yaml_path, &yaml, NULL, NULL));
	g_assert_cmpstr(yaml, ==, want_yaml);
	g_assert_true(g_file_get_contents(org_path, &org, NULL, NULL));
	g_assert_cmpstr(org, ==, want_org);
}

/* the default parses cleanly: no warnings, every option readable */
static void
test_default_loads_clean(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftConfig) config = craft_config_new_from_data(craft_config_get_default_yaml(), &error);

	g_assert_no_error(error);
	g_assert_nonnull(config);
	g_assert_cmpuint(craft_config_get_warnings(config)->len, ==, 0);
	g_assert_cmpint(craft_config_get_int(config, "server.network.port"), ==, CRAFT_DEFAULT_PORT);
	g_assert_cmpint(craft_config_get_int(config, "server.world.min_y"), ==, -256);
	g_assert_cmpint(craft_config_get_int(config, "server.world.max_y"), ==, 511);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/config-schema/defaults-valid", test_defaults_valid);
	g_test_add_func("/config-schema/sections-precede-children", test_sections_precede_children);
	g_test_add_func("/config-schema/embedded-matches-schema", test_embedded_matches_schema);
	g_test_add_func("/config-schema/files-current", test_files_current);
	g_test_add_func("/config-schema/default-loads-clean", test_default_loads_clean);
	return g_test_run();
}
