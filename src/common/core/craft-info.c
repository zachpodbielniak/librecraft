/* craft-info.c - version, license and data locations
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "librecraft.h"

static const gchar license_text[] =
	"librecraft " CRAFT_VERSION_STRING "\n"
	"Copyright (C) 2026 Zach Podbielniak\n"
	"\n"
	"This program is free software: you can redistribute it and/or modify\n"
	"it under the terms of the GNU Affero General Public License as published\n"
	"by the Free Software Foundation, either version 3 of the License, or\n"
	"(at your option) any later version.\n"
	"\n"
	"This program is distributed in the hope that it will be useful,\n"
	"but WITHOUT ANY WARRANTY; without even the implied warranty of\n"
	"MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the\n"
	"GNU Affero General Public License for more details.\n"
	"\n"
	"You should have received a copy of the GNU Affero General Public License\n"
	"along with this program.  If not, see <https://www.gnu.org/licenses/>.\n"
	"\n"
	"If you run a modified version of this program as a network server, the\n"
	"AGPL requires you to offer its source code to the players of that server.\n";

/**
 * craft_get_version:
 *
 * Returns: (transfer none): the version, e.g. "0.1.0"
 */
const gchar *
craft_get_version(void)
{
	return CRAFT_VERSION_STRING;
}

/**
 * craft_get_license_text:
 *
 * The AGPLv3-or-later notice printed by `--license`.
 *
 * Returns: (transfer none): the notice
 */
const gchar *
craft_get_license_text(void)
{
	return license_text;
}

/**
 * craft_get_data_dir:
 *
 * The directory holding the game's data (blocks, recipes, textures),
 * searched in order: `$LIBRECRAFT_DATADIR`, `$XDG_DATA_HOME/librecraft`
 * (where `make install-local` puts it), the system data directories'
 * `librecraft`, the install prefix, and finally the source tree's `data/`
 * so an uninstalled build runs from its checkout.  The first directory
 * holding `blocks.yaml` wins.  Computed once.
 *
 * Returns: (transfer none): the directory
 */
const gchar *
craft_get_data_dir(void)
{
	static gchar *dir = NULL;

	if (g_once_init_enter_pointer(&dir))
	{
		GPtrArray *candidates;
		const gchar * const *sys;
		const gchar *env;
		gchar *found;
		guint i;

		candidates = g_ptr_array_new_with_free_func(g_free);
		env = g_getenv("LIBRECRAFT_DATADIR");
		if (env != NULL && *env != '\0')
			g_ptr_array_add(candidates, g_strdup(env));
		g_ptr_array_add(candidates, g_build_filename(g_get_user_data_dir(), "librecraft", NULL));
		for (sys = g_get_system_data_dirs(); *sys != NULL; sys++)
			g_ptr_array_add(candidates, g_build_filename(*sys, "librecraft", NULL));
		g_ptr_array_add(candidates, g_strdup(CRAFT_DATADIR));
		g_ptr_array_add(candidates, g_strdup(CRAFT_SOURCE_DATADIR));

		found = NULL;
		for (i = 0; i < candidates->len && found == NULL; i++)
		{
			g_autofree gchar *probe = g_build_filename(g_ptr_array_index(candidates, i), "blocks.yaml", NULL);

			if (g_file_test(probe, G_FILE_TEST_IS_REGULAR))
				found = g_strdup(g_ptr_array_index(candidates, i));
		}
		if (found == NULL)
			found = g_strdup(CRAFT_SOURCE_DATADIR);
		g_ptr_array_unref(candidates);
		g_once_init_leave_pointer(&dir, found);
	}
	return dir;
}

/**
 * craft_get_user_data_dir:
 *
 * Where per-user state lives: `$XDG_DATA_HOME/librecraft` (saves, mods,
 * screenshots by default).
 *
 * Returns: (transfer full): the directory
 */
gchar *
craft_get_user_data_dir(void)
{
	return g_build_filename(g_get_user_data_dir(), "librecraft", NULL);
}
