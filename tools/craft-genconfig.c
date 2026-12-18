/* craft-genconfig.c - render data/default-config.yaml and the options reference
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Build-time tool run by `make config-files`.  It links only the schema
 * (never the embedded default it regenerates), so it can always run.
 */

#include "librecraft.h"

#include <stdlib.h>

static gchar *opt_yaml = NULL;
static gchar *opt_org = NULL;

static GOptionEntry entries[] = {
	{ "yaml", 0, 0, G_OPTION_ARG_FILENAME, &opt_yaml, "Write the default config to FILE", "FILE" },
	{ "org", 0, 0, G_OPTION_ARG_FILENAME, &opt_org, "Write the options reference to FILE", "FILE" },
	{ NULL, 0, 0, G_OPTION_ARG_NONE, NULL, NULL, NULL }
};

/*
 * write_file:
 *
 * Writes @text to @path atomically, reporting failure on stderr.
 */
static gboolean
write_file(
	const gchar *path,
	const gchar *text
){
	g_autoptr(GError) error = NULL;

	if (!g_file_set_contents(path, text, -1, &error))
	{
		g_printerr("craft-genconfig: %s\n", error->message);
		return FALSE;
	}
	return TRUE;
}

int
main(
	int   argc,
	char *argv[]
){
	g_autoptr(GOptionContext) ctx = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *org = NULL;

	ctx = g_option_context_new("- render librecraft's configuration files from the schema");
	g_option_context_add_main_entries(ctx, entries, NULL);
	g_option_context_set_description(ctx,
		"Examples:\n"
		"  craft-genconfig --yaml data/default-config.yaml --org docs/configuration/options.org\n"
		"  craft-genconfig            # print the YAML to stdout\n"
		"\n"
		"License: AGPL-3.0-or-later\n");
	if (!g_option_context_parse(ctx, &argc, &argv, &error))
	{
		g_printerr("craft-genconfig: %s\n", error->message);
		return EXIT_FAILURE;
	}

	yaml = craft_config_schema_render_yaml();
	org = craft_config_schema_render_org();
	if (opt_yaml == NULL && opt_org == NULL)
	{
		g_print("%s", yaml);
		return EXIT_SUCCESS;
	}
	if (opt_yaml != NULL && !write_file(opt_yaml, yaml))
		return EXIT_FAILURE;
	if (opt_org != NULL && !write_file(opt_org, org))
		return EXIT_FAILURE;
	return EXIT_SUCCESS;
}
