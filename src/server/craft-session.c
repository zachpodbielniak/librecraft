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

#include <math.h>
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
	s->visible_entities = g_hash_table_new(g_direct_hash, g_direct_equal);
	s->grid_size = 2;
	s->health = 20.0;
	s->food = 20.0;
	s->saturation = 5.0;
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
	g_hash_table_unref(session->visible_entities);
	g_clear_object(&session->inventory);
	g_clear_object(&session->armour);
	g_clear_pointer(&session->reputation, g_hash_table_unref);
	g_clear_pointer(&session->contracts, g_ptr_array_unref);
	g_clear_pointer(&session->contract_offers, g_ptr_array_unref);
	g_clear_pointer(&session->jobs_today, g_ptr_array_unref);
	craft_guide_session_clear(session);
	/* a pocket computer still running when the server stops (0.39) */
	if (session->pocket != NULL)
		craft_computer_set_host(session->pocket, NULL);
	g_clear_object(&session->pocket);
	g_clear_object(&session->pocket_host);
	g_clear_object(&session->grid);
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
	CraftSession      *session,
	const gchar       *world_dir,
	CraftItemRegistry *items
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

	/* format 2: survival state; items by name so ids may change between versions */
	if (yaml_mapping_has_member(m, "health"))
		session->health = CLAMP(yaml_mapping_get_double_member(m, "health"), 0.0, 20.0);
	if (yaml_mapping_has_member(m, "food"))
		session->food = CLAMP(yaml_mapping_get_double_member(m, "food"), 0.0, 20.0);
	/* thirst and body temperature (0.54; absent before: full and normal) */
	if (yaml_mapping_has_member(m, "thirst"))
		session->thirst = CLAMP(yaml_mapping_get_double_member(m, "thirst"), 0.0, 20.0);
	if (yaml_mapping_has_member(m, "body_temp"))
		session->body_temp = CLAMP(yaml_mapping_get_double_member(m, "body_temp"), 28.0, 44.0);
	/* saturation (0.42): never more than the food it rides on */
	if (yaml_mapping_has_member(m, "saturation"))
	{
		gdouble sat = yaml_mapping_get_double_member(m, "saturation");

		session->saturation = isfinite(sat) ? CLAMP(sat, 0.0, session->food) : 0.0;
	}
	/* 0.15: a bed's spawn point */
	if (yaml_mapping_has_member(m, "spawn"))
	{
		YamlSequence *sp = yaml_mapping_get_sequence_member(m, "spawn");

		if (sp != NULL && yaml_sequence_get_length(sp) == 3)
		{
			gdouble sv[3];
			guint k;

			for (k = 0; k < 3; k++)
				sv[k] = yaml_sequence_get_double_element(sp, k);
			/* Fix: CWE-20/CWE-681 — respawn() floors these into gints and teleports there: refuse
			 * NaN, inf and absurd values from a hand-edited player file instead of trusting them */
			if (isfinite(sv[0]) && isfinite(sv[1]) && isfinite(sv[2]) && fabs(sv[0]) <= 2.0e6 &&
			    fabs(sv[1]) <= 1.0e5 && fabs(sv[2]) <= 2.0e6)
			{
				session->has_spawn = TRUE;
				session->spawn[0] = sv[0];
				session->spawn[1] = sv[1];
				session->spawn[2] = sv[2];
			}
		}
	}
	/* 0.121: the car of a train they were in */
	if (yaml_mapping_has_member(m, "aboard"))
	{
		YamlSequence *sv = yaml_mapping_get_sequence_member(m, "aboard");

		if (sv != NULL && yaml_sequence_get_length(sv) == 4)
		{
			const gchar *uid = yaml_sequence_get_string_element(sv, 0);
			gboolean sane = uid != NULL;
			guint k;

			/* Fix: CWE-20 - a place in a car from a file: a number, and inside any grid there is */
			for (k = 0; k < 3; k++)
			{
				session->aboard_at[k] = yaml_sequence_get_double_element(sv, k + 1);
				sane = sane && isfinite(session->aboard_at[k]) && session->aboard_at[k] >= 0.0 && session->aboard_at[k] <= LRG_VOXEL_GRID_MAX_EDGE;
			}
			session->aboard = sane ? g_ascii_strtoull(uid, NULL, 10) : 0;
			session->aboard_wait = (session->aboard != 0) ? 1 : 0;
		}
	}
	/* 0.60: the spawn is a camper's bed */
	if (session->has_spawn && yaml_mapping_has_member(m, "spawn-vehicle"))
	{
		YamlSequence *sv = yaml_mapping_get_sequence_member(m, "spawn-vehicle");

		if (sv != NULL && yaml_sequence_get_length(sv) == 4)
		{
			const gchar *uid = yaml_sequence_get_string_element(sv, 0);
			gint64 c[3];
			guint k;

			for (k = 0; k < 3; k++)
				c[k] = yaml_sequence_get_int_element(sv, k + 1);
			/* Fix: CWE-20 — the cell is looked up in a grid: keep it in a grid's range */
			if (uid != NULL && c[0] >= 0 && c[0] < LRG_VOXEL_GRID_MAX_EDGE && c[1] >= 0 && c[1] < LRG_VOXEL_GRID_MAX_EDGE &&
			    c[2] >= 0 && c[2] < LRG_VOXEL_GRID_MAX_EDGE)
			{
				session->spawn_vehicle = g_ascii_strtoull(uid, NULL, 10);
				session->spawn_cell[0] = (gint)c[0];
				session->spawn_cell[1] = (gint)c[1];
				session->spawn_cell[2] = (gint)c[2];
			}
		}
	}
	/* seconds played (0.43: claim budgets grow with it) */
	if (yaml_mapping_has_member(m, "played"))
	{
		gdouble played = yaml_mapping_get_double_member(m, "played");

		session->played = isfinite(played) ? CLAMP(played, 0.0, 1.0e10) : 0.0;
	}
	if (yaml_mapping_has_member(m, "selected"))
		session->selected = (guint)CLAMP(yaml_mapping_get_int_member(m, "selected"), 0, CRAFT_INVENTORY_HOTBAR - 1);
	session->dead = session->health <= 0.0;
	if (session->inventory != NULL && yaml_mapping_has_member(m, "inventory"))
	{
		YamlSequence *inv = yaml_mapping_get_sequence_member(m, "inventory");
		guint i;

		for (i = 0; inv != NULL && i < yaml_sequence_get_length(inv); i++)
		{
			YamlMapping *e = yaml_sequence_get_mapping_element(inv, i);
			CraftItemStack st = { 0, 0, 0, 0 };
			gint64 slot;
			const gchar *name;

			if (e == NULL || !yaml_mapping_has_member(e, "slot") || !yaml_mapping_has_member(e, "item"))
				continue;
			slot = yaml_mapping_get_int_member(e, "slot");
			name = yaml_mapping_get_string_member(e, "item");
			st.item = craft_item_registry_lookup(items, name);
			st.count = (guint16)(yaml_mapping_has_member(e, "count") ? CLAMP(yaml_mapping_get_int_member(e, "count"), 1, 64) : 1);
			st.damage = (guint16)(yaml_mapping_has_member(e, "damage") ? CLAMP(yaml_mapping_get_int_member(e, "damage"), 0, 65535) : 0);
			/* data (format 17) is absent from older players: 0 */
			st.data = (guint32)(yaml_mapping_has_member(e, "data") ? CLAMP(yaml_mapping_get_int_member(e, "data"), 0, G_MAXUINT32) : 0);
			if (st.item == CRAFT_ITEM_NONE)
			{
				g_warning("player %s: unknown item \"%s\" dropped from the inventory", session->name, name);
				continue;
			}
			/* (0.55) a grid player has more slots */
			if (slot >= 0 && slot < (gint64)craft_inventory_get_size(session->inventory))
				craft_inventory_set(session->inventory, (guint)slot, &st);
		}
	}
	/* what the player wears (0.41): `armour:` entries like the inventory's */
	if (session->armour != NULL && yaml_mapping_has_member(m, "armour"))
	{
		YamlSequence *worn = yaml_mapping_get_sequence_member(m, "armour");
		guint i;

		for (i = 0; worn != NULL && i < yaml_sequence_get_length(worn); i++)
		{
			YamlMapping *e = yaml_sequence_get_mapping_element(worn, i);
			CraftItemStack st = { 0, 0, 0, 0 };
			gint64 slot;

			if (e == NULL || !yaml_mapping_has_member(e, "slot") || !yaml_mapping_has_member(e, "item"))
				continue;
			slot = yaml_mapping_get_int_member(e, "slot");
			st.item = craft_item_registry_lookup(items, yaml_mapping_get_string_member(e, "item"));
			/* (0.95) the off hand holds whole stacks of anything */
			st.count = (guint16)((slot == CRAFT_ARMOUR_OFFHAND && yaml_mapping_has_member(e, "count"))
			                     ? CLAMP(yaml_mapping_get_int_member(e, "count"), 1, 64) : 1);
			st.data = (guint32)(yaml_mapping_has_member(e, "data") ? CLAMP(yaml_mapping_get_int_member(e, "data"), 0, G_MAXUINT32) : 0);
			st.damage = (guint16)(yaml_mapping_has_member(e, "damage") ? CLAMP(yaml_mapping_get_int_member(e, "damage"), 0, 65535) : 0);
			if (st.item != CRAFT_ITEM_NONE && slot >= 0 && slot < CRAFT_ARMOUR_N_SLOTS)
				craft_inventory_set(session->armour, (guint)slot, &st);
		}
	}
	/* the grid inventory's placements and gear (0.55; reconcile checks them) */
	craft_grid_inv_load(items, session, m);
	/* standings with the factions (0.57) */
	craft_people_load(session, m);
	/* contracts (0.64) */
	craft_quests_load(items, session, m);
	craft_guide_read(session, m);
	/* (0.94) how long their ears ring yet */
	/* (0.97) the way back to what they dropped */
	if (yaml_mapping_has_member(m, "fell"))
	{
		YamlSequence *fell = yaml_mapping_get_sequence_member(m, "fell");
		guint k;

		if (fell != NULL && yaml_sequence_get_length(fell) == 4)
		{
			gboolean fine = TRUE;

			for (k = 0; k < 3; k++)
			{
				session->fell_at[k] = yaml_sequence_get_double_element(fell, k);
				fine = fine && isfinite(session->fell_at[k]);
			}
			session->fell_until = fine ? (guint64)MAX(yaml_sequence_get_int_element(fell, 3), 0) : 0;
		}
	}
	if (yaml_mapping_has_member(m, "ringing"))
	{
		gdouble rings = yaml_mapping_get_double_member(m, "ringing");

		session->ears.ringing = isfinite(rings) ? CLAMP(rings, 0.0, 86400.0) : 0.0;
		session->ears_dirty = session->ears.ringing > 0.0;
	}
	/* a zombie's infection (0.58) */
	session->infected = yaml_mapping_has_member(m, "infected") && yaml_mapping_get_boolean_member(m, "infected");
	return TRUE;
}

/**
 * craft_session_save: (skip)
 * @session: a session
 * @world_dir: the world directory
 */
void
craft_session_save(
	CraftSession      *session,
	const gchar       *world_dir,
	CraftItemRegistry *items
){
	/* (0.97: who waits at a portal's other end for the ground there is saved where
	 * they set out: joining again they stood over lava, with nothing built) */
	const gdouble *at = (session->portal_pending && !session->portal_flight) ? session->portal_from : session->pos;
	g_autofree gchar *path = player_path(world_dir, session->name);
	g_autofree gchar *dir = g_path_get_dirname(path);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	gchar v[8][G_ASCII_DTOSTR_BUF_SIZE];
	g_autofree gchar *spawn = NULL;
	GString *inv = g_string_new(NULL);
	g_autoptr(GString) armour = g_string_new(NULL);
	guint i;

	g_mkdir_with_parents(dir, 0755);
	/* (0.89) whoever is in a rocket has as good as arrived */
	g_ascii_dtostr(v[0], sizeof(v[0]), session->crew_wait > 0 ? session->crew_to[0] + 0.5 : at[0]);
	g_ascii_dtostr(v[1], sizeof(v[1]), session->crew_wait > 0 ? session->crew_to[1] + 0.5 : at[1]);
	g_ascii_dtostr(v[2], sizeof(v[2]), session->crew_wait > 0 ? session->crew_to[2] + 0.5 : at[2]);
	g_ascii_dtostr(v[3], sizeof(v[3]), session->yaw);
	g_ascii_dtostr(v[4], sizeof(v[4]), session->pitch);
	g_ascii_dtostr(v[5], sizeof(v[5]), session->health);
	g_ascii_dtostr(v[6], sizeof(v[6]), session->food);
	g_ascii_dtostr(v[7], sizeof(v[7]), session->saturation);
	for (i = 0; session->inventory != NULL && i < craft_inventory_get_size(session->inventory); i++)
	{
		const CraftItemStack *st = craft_inventory_get(session->inventory, i);
		const CraftItemDef *def = craft_item_registry_get(items, st->item);

		if (craft_item_stack_is_empty(st) || def == NULL)
			continue;
		if (st->data != 0)
			g_string_append_printf(inv, "  - { slot: %u, item: %s, count: %u, damage: %u, data: %u }\n", i, def->name,
			                       st->count, st->damage, st->data);
		else
			g_string_append_printf(inv, "  - { slot: %u, item: %s, count: %u, damage: %u }\n", i, def->name, st->count,
			                       st->damage);
	}
	/* what the player wears (0.41) */
	if (session->armour != NULL)
	{
		gboolean first = TRUE;

		for (i = 0; i < CRAFT_ARMOUR_N_SLOTS; i++)
		{
			const CraftItemStack *st = craft_inventory_get(session->armour, i);
			const CraftItemDef *def = craft_item_registry_get(items, st->item);

			if (craft_item_stack_is_empty(st) || def == NULL)
				continue;
			if (first)
				g_string_append(armour, "armour:\n");
			first = FALSE;
			g_string_append_printf(armour, "  - { slot: %u, item: %s, count: %u, damage: %u, data: %u }\n", i, def->name, st->count,
			                       st->damage, st->data);
		}
	}
	/* the grid inventory's placements and gear (0.55) */
	craft_grid_inv_save_lines(items, session, armour);
	craft_people_save_lines(session, armour);
	craft_quests_save_lines(session, items, armour);
	craft_guide_save_lines(session, armour);
	if (session->infected)
		g_string_append(armour, "infected: true\n");
	if (session->fell_until != 0)
		g_string_append_printf(armour, "fell: [%.2f, %.2f, %.2f, %" G_GUINT64_FORMAT "]\n", session->fell_at[0], session->fell_at[1],
		                       session->fell_at[2], session->fell_until);
	if (session->ears.ringing >= 1.0)
		g_string_append_printf(armour, "ringing: %d\n", (gint)session->ears.ringing);
	if (session->aboard != 0)
	{
		gchar ab[3][G_ASCII_DTOSTR_BUF_SIZE];

		g_ascii_formatd(ab[0], sizeof(ab[0]), "%.3f", session->aboard_at[0]);
		g_ascii_formatd(ab[1], sizeof(ab[1]), "%.3f", session->aboard_at[1]);
		g_ascii_formatd(ab[2], sizeof(ab[2]), "%.3f", session->aboard_at[2]);
		g_string_append_printf(armour, "aboard: [%" G_GUINT64_FORMAT ", %s, %s, %s]\n", session->aboard, ab[0], ab[1], ab[2]);
	}
	if (session->has_spawn)
	{
		gchar sp[3][G_ASCII_DTOSTR_BUF_SIZE];

		g_ascii_dtostr(sp[0], sizeof(sp[0]), session->spawn[0]);
		g_ascii_dtostr(sp[1], sizeof(sp[1]), session->spawn[1]);
		g_ascii_dtostr(sp[2], sizeof(sp[2]), session->spawn[2]);
		/* 0.60 (world format 32): a camper's bed: the camper and the bed's cell */
		if (session->spawn_vehicle != 0)
			spawn = g_strdup_printf("spawn: [%s, %s, %s]\nspawn-vehicle: [%" G_GUINT64_FORMAT ", %d, %d, %d]\n",
			                        sp[0], sp[1], sp[2], session->spawn_vehicle, session->spawn_cell[0],
			                        session->spawn_cell[1], session->spawn_cell[2]);
		else
			spawn = g_strdup_printf("spawn: [%s, %s, %s]\n", sp[0], sp[1], sp[2]);
	}
	text = g_strdup_printf("# librecraft player\nname: \"%s\"\nposition: [%s, %s, %s]\nyaw: %s\npitch: %s\n"
	                       "game_mode: %s\nhealth: %s\nfood: %s\nsaturation: %s\nthirst: %.2f\nbody_temp: %.2f\n"
	                       "played: %.0f\nselected: %u\n%s%sinventory:%s%s",
	                       session->name, v[0], v[1], v[2], v[3], v[4], craft_game_mode_to_string(session->mode),
	                       v[5], v[6], v[7], session->thirst, session->body_temp, session->played, session->selected, (spawn != NULL) ? spawn : "", armour->str,
	                       inv->len > 0 ? "\n" : " []\n", inv->str);
	g_string_free(inv, TRUE);
	if (!g_file_set_contents_full(path, text, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0644, &error))
		g_warning("could not save player %s: %s", session->name, error->message);
}
