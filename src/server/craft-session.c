/* craft-session.c - one connected player on the server
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A session's persistent part (position, look, game mode) lives in
 * <world>/players/<name>.yaml, written when the player leaves and at
 * autosave.
 */

#include "craft-server-private.h"

#include <yaml-glib.h>

/**
 * craft_session_new: (skip)
 * @id: the session id (also the entity id other clients see)
 * @conn: the connection (referenced)
 * @name: the validated player name
 *
 * Returns: (transfer full): a new session at the origin
 */
CraftSession *
craft_session_new(
	guint         id,
	CraftConnection *conn,
	const gchar  *name
){
	CraftSession *s;

	s = g_new0(CraftSession, 1);
	s->id = id;
	s->conn = g_object_ref(conn);
	s->name = g_strdup(name);
	s->mode = CRAFT_GAME_MODE_SURVIVAL;
	s->sent = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	s->visible = g_hash_table_new(g_direct_hash, g_direct_equal);
	s->wanted = g_array_new(FALSE, FALSE, sizeof(gint64));
	s->last_heard = g_get_monotonic_time();
	s->rate_window = s->last_heard;
	return s;
}

/**
 * craft_session_free: (skip)
 * @session: (nullable): a session; its connection is closed
 */
void
craft_session_free(
	CraftSession *session
){
	if (session == NULL)
		return;
	if (!craft_connection_is_closed(session->conn))
		craft_connection_close(session->conn, session->kick != NULL ? session->kick : "server closed the session");
	g_object_unref(session->conn);
	g_hash_table_unref(session->sent);
	g_hash_table_unref(session->visible);
	g_array_unref(session->wanted);
	g_free(session->name);
	g_free(session->kick);
	g_free(session);
}

/**
 * craft_session_send: (skip)
 * @session: a session
 * @packet: (transfer full): a packet, consumed
 */
void
craft_session_send(
	CraftSession *session,
	CraftPacket  *packet
){
	craft_connection_send(session->conn, packet);
	craft_packet_unref(packet);
}

/*
 * player_path:
 *
 * <world>/players/<name>.yaml.  Names are validated at login to letters,
 * digits and underscores, so they are safe as file names.
 */
static gchar *
player_path(
	const gchar *world_dir,
	const gchar *name
){
	g_autofree gchar *file = g_strdup_printf("%s.yaml", name);

	return g_build_filename(world_dir, "players", file, NULL);
}

/**
 * craft_session_load: (skip)
 * @session: a new session
 * @world_dir: the world directory
 *
 * Restores the player's saved position, look and game mode.
 *
 * Returns: %TRUE when a saved player was found
 */
gboolean
craft_session_load(
	CraftSession   *session,
	const gchar *world_dir
){
	g_autofree gchar *path = player_path(world_dir, session->name);
	g_autoptr(YamlParser) parser = NULL;
	YamlNode *root;
	YamlMapping *m;
	YamlSequence *pos;

	if (!g_file_test(path, G_FILE_TEST_IS_REGULAR))
		return FALSE;
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_file(parser, path, NULL))
	{
		g_warning("%s: unreadable; the player starts at spawn", path);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
		return FALSE;
	m = yaml_node_get_mapping(root);
	pos = yaml_mapping_has_member(m, "position") ? yaml_mapping_get_sequence_member(m, "position") : NULL;
	if (pos == NULL || yaml_sequence_get_length(pos) != 3)
		return FALSE;
	session->pos[0] = yaml_sequence_get_double_element(pos, 0);
	session->pos[1] = yaml_sequence_get_double_element(pos, 1);
	session->pos[2] = yaml_sequence_get_double_element(pos, 2);
	if (yaml_mapping_has_member(m, "yaw"))
		session->yaw = yaml_mapping_get_double_member(m, "yaw");
	if (yaml_mapping_has_member(m, "pitch"))
		session->pitch = yaml_mapping_get_double_member(m, "pitch");
	if (yaml_mapping_has_member(m, "game_mode"))
		craft_game_mode_from_string(yaml_mapping_get_string_member(m, "game_mode"), &session->mode);
	return TRUE;
}

/**
 * craft_session_save: (skip)
 * @session: a session
 * @world_dir: the world directory
 */
void
craft_session_save(
	CraftSession   *session,
	const gchar *world_dir
){
	g_autofree gchar *path = player_path(world_dir, session->name);
	g_autofree gchar *dir = g_path_get_dirname(path);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	gchar v[5][G_ASCII_DTOSTR_BUF_SIZE];

	g_mkdir_with_parents(dir, 0755);
	g_ascii_dtostr(v[0], sizeof(v[0]), session->pos[0]);
	g_ascii_dtostr(v[1], sizeof(v[1]), session->pos[1]);
	g_ascii_dtostr(v[2], sizeof(v[2]), session->pos[2]);
	g_ascii_dtostr(v[3], sizeof(v[3]), session->yaw);
	g_ascii_dtostr(v[4], sizeof(v[4]), session->pitch);
	text = g_strdup_printf("# librecraft player\nname: \"%s\"\nposition: [%s, %s, %s]\nyaw: %s\npitch: %s\n"
	                       "game_mode: %s\n",
	                       session->name, v[0], v[1], v[2], v[3], v[4], craft_game_mode_to_string(session->mode));
	if (!g_file_set_contents_full(path, text, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0644, &error))
		g_warning("could not save player %s: %s", session->name, error->message);
}
