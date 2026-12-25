/* test-audio.c - the sounds and music are all there (0.66)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A missing file is silence, not an error, so a sound added to the code
 * but not shipped (or a name mistyped) would go unnoticed: every file the
 * client loads by itself, and every sound the server names in a SOUND
 * packet, must be under data/ and be Ogg Vorbis.
 */

#include <librecraft.h>
#include <librecraft-client.h>
#include "client/craft-client-private.h"

#include <string.h>

/* is_vorbis: an Ogg stream whose first page carries a Vorbis header */
static gboolean
is_vorbis(
	const gchar *path
){
	g_autofree gchar *bytes = NULL;
	gsize len = 0;

	if (!g_file_get_contents(path, &bytes, &len, NULL) || len < 64)
		return FALSE;
	/* binary: memmem, not a string search (the header has NUL bytes) */
	return memcmp(bytes, "OggS", 4) == 0 && memmem(bytes, MIN(len, (gsize)128), "vorbis", 6) != NULL;
}

/* the source tree (CRAFT_TEST_SOURCE_DIR), or the current directory */
static const gchar *
source_dir(void)
{
	const gchar *dir = g_getenv("CRAFT_TEST_SOURCE_DIR");

	return (dir != NULL && *dir != '\0') ? dir : ".";
}

/* every file the client loads by itself */
static void
test_files(void)
{
	g_autoptr(GPtrArray) files = craft_client_audio_list_files();
	guint i;

	g_assert_cmpuint(files->len, >, 80);
	for (i = 0; i < files->len; i++)
	{
		g_autofree gchar *path = g_build_filename(source_dir(), "data", (const gchar *)g_ptr_array_index(files, i), NULL);

		if (!is_vorbis(path))
			g_error("missing or not Ogg Vorbis: %s", path);
	}
	/* the echo of a far gunshot, which the client picks itself */
	{
		g_autofree gchar *echo = g_build_filename(source_dir(), "data", "sounds", "gunshot_echo.ogg", NULL);

		g_assert_true(is_vorbis(echo));
	}
}

/* every sound the server names: SOUND packets, region sounds, a vehicle's */
static void
test_server_names(void)
{
	g_autofree gchar *dir = g_build_filename(source_dir(), "src", "server", NULL);
	g_autoptr(GDir) d = g_dir_open(dir, 0, NULL);
	g_autoptr(GRegex) re = NULL;
	g_autoptr(GHashTable) names = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	const gchar *entry;
	GHashTableIter iter;
	gpointer key;

	g_assert_nonnull(d);
	/* a quoted plain word straight after the packet's format, as the
	 * name argument of craft_region_sound(), or of a vehicle's hear() */
	re = g_regex_new("(?:\"\\(sdddd\\)\",\\s*|craft_region_sound\\([^\";]*?\"|craft_session_sound\\([^\";]*?\"|hear\\(s,\\s*\")\"?([a-z0-9_]+)\"",
	                 G_REGEX_MULTILINE, 0, NULL);
	g_assert_nonnull(re);
	while ((entry = g_dir_read_name(d)) != NULL)
	{
		g_autofree gchar *path = NULL;
		g_autofree gchar *text = NULL;
		g_autoptr(GMatchInfo) m = NULL;

		if (!g_str_has_suffix(entry, ".c"))
			continue;
		path = g_build_filename(dir, entry, NULL);
		g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
		g_regex_match(re, text, 0, &m);
		while (g_match_info_matches(m))
		{
			gchar *name = g_match_info_fetch(m, 1);

			g_hash_table_add(names, name);
			g_match_info_next(m, NULL);
		}
	}
	/* the new ones (0.66) must be among them: the scan itself works */
	g_assert_true(g_hash_table_contains(names, "person_shout"));
	g_assert_true(g_hash_table_contains(names, "door_open"));
	g_assert_true(g_hash_table_contains(names, "siphon"));
	g_assert_true(g_hash_table_contains(names, "contract_done"));
	/* (0.93) */
	g_assert_true(g_hash_table_contains(names, "break_in"));
	g_assert_true(g_hash_table_contains(names, "rack_trip"));
	/* those this scan cannot read: chosen on the way, or the client's own */
	{
		static const gchar *const more[] = { "server_in", "server_out", "shot_coil_rifle", "rack_open", "rack_close", "camera_shutter" };
		guint i;

		for (i = 0; i < G_N_ELEMENTS(more); i++)
			g_hash_table_add(names, g_strdup(more[i]));
	}
	g_hash_table_iter_init(&iter, names);
	while (g_hash_table_iter_next(&iter, &key, NULL))
	{
		g_autofree gchar *file = g_strconcat((const gchar *)key, ".ogg", NULL);
		g_autofree gchar *path = g_build_filename(source_dir(), "data", "sounds", file, NULL);

		if (!is_vorbis(path))
			g_error("the server names a sound that is not shipped: %s", path);
	}
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/audio/files", test_files);
	g_test_add_func("/audio/server-names", test_server_names);
	return g_test_run();
}
