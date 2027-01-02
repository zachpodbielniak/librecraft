/* craft-test-bot.h - a scripted player for server tests
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Header-only (static functions) so each test binary compiles its own
 * copy; G_GNUC_UNUSED keeps suites that use part of it warning-free.
 */

#ifndef CRAFT_TEST_BOT_H
#define CRAFT_TEST_BOT_H

#include <librecraft.h>

#include <glib/gstdio.h>
#include <string.h>

typedef struct
{
	CraftConnection *conn;
	guint            id;
	gdouble          spawn[3];
	gchar           *mode;
	GHashTable      *chunks;     /* chunk key → LrgVoxelChunk */
	GPtrArray       *chat;
	GHashTable      *entities;   /* id → kind (string) */
	GHashTable      *entity_items; /* id → item id (items) */
	GHashTable      *entity_pos;   /* id → gdouble[4]: x, y, z, yaw (0.33) */
	GHashTable      *entity_towed; /* id → the id towing it (0.33) */
	GHashTable      *entity_lights; /* ids whose lights are on (0.33) */
	GHashTable      *entity_extra;  /* id → its latest data, a{sv} (0.42) */
	guint            entity_datas; /* ENTITY_DATA packets (0.33) */
	guint            block_changes;
	gint             last_change[4];
	guint16          last_state;    /* the state of the last block change */
	CraftItemStack   inv[96];         /* 36, or a grid player's 96 (0.55) */
	CraftItemStack   grid[9];
	CraftItemStack   armour[CRAFT_ARMOUR_N_SLOTS];
	guint            held_by;      /* the last HELD (0.95): whose hands, and what is in them */
	guint16          held[2];
	guint            helds;
	gdouble          ringing;      /* HEARING (0.94) */
	guint            hearings;
	guint16          jammed[9];    /* JAM (0.123): the gun in each key's slot */
	guint            hordes;       /* HORDE packets: what follows the train */
	guint            hits;         /* HIT (0.127): how many, and the last of them */
	guint            hit_id;
	gdouble          hit_way[2];
	gdouble          hit_hard;
	guint            hit_dead;     /* the last that died of one */
	guint            train_lights; /* the last TRAINS' first train's */
	gdouble          room_fumes;   /* GASES (0.94) */
	gdouble          room_oxygen;
	gdouble          room_gas;
	gboolean         room_meter;
	CraftItemStack   cursor;
	CraftItemStack   output;
	guint            selected;
	guint            grid_size;
	guint            inv_updates;
	gdouble          health;
	gdouble          food;
	gdouble          air;
	gboolean         dead;
	guint            explosions;
	gdouble          teleported[3];
	guint            teleports;
	gchar           *container_kind;  /* the open window, NULL when closed */
	CraftItemStack   container[128];
	guint            container_updates;
	gdouble          container_burn;
	gdouble          air_level;       /* the last POLLUTION (0.47) */
	guint            rail_pieces;     /* the last RAILWAY's pieces of track (0.48) */
	guint            rail_signals;    /* the last RAIL_SIGNALS' signals */
	guint            rail_red;        /* ... of which red */
	guint            trains_seen;     /* the last TRAINS' trains */
	guint            trains_packets;
	guint            train_ride;      /* the last TRAIN_RIDE's train (0: on foot) */
	gboolean         train_driving;
	gdouble          train_speed;     /* the last TRAIN_STATE's speed */
	guint            train_states;
	gdouble          rad_rate;        /* the last RADIATION (0.49) */
	gdouble          rad_dose;
	gboolean         rad_geiger;
	guint            rad_packets;
	guint            o2_left;         /* the last OXYGEN (0.52) */
	gboolean         o2_air;
	gboolean         o2_suit;
	guint8           o2_room;         /* percent of air in the room (0.73) */
	gboolean         o2_leak;
	guint            o2_packets;
	gdouble          thirst;          /* the last NEEDS (0.54) */
	gdouble          body_temp;
	gdouble          wetness;
	gdouble          feels;
	guint            needs_flags;
	guint            needs_packets;
	gchar           *world_mode;      /* WELCOME's world-mode (0.54) */
	GVariant        *welcome;         /* all of it (0.97) */
	gboolean         grid_on;         /* GRID_STATE (0.55) */
	CraftItemStack   grid_gear[3];
	guint8           grid_where[96];
	guint8           grid_cell[96][3];  /* grid, x, y */
	gboolean         grid_rot[96];
	gint             open_case;
	guint            case_items;
	guint            grid_states;
	guint            body_marks;      /* the last BODIES's count */
	gdouble          body_mark[3];    /* its first */
	guint            bodies_packets;
	gdouble          container_cook;
	GVariant        *container_props;
	guint            weathers;        /* WEATHER packets */
	guchar           weather_kind;
	guchar           weather_season;
	gdouble          weather_intensity;
	guint            strikes;         /* LIGHTNING packets */
	guint            wire_lists;      /* WIRES packets (0.36) */
	guint            wire_spans;      /* spans in the last one */
	guint            cell_fluids;     /* CELL_FLUIDS entries (0.36) */
	gint             strike[3];
	gboolean         strike_rod;
	guint            mounts;          /* MOUNT packets */
	guint            mount_id;        /* the vehicle ridden, 0: on foot */
	guint            mate_id;         /* the other player heard of last: whether they sit, and where to (0.97) */
	gboolean         mate_seated;
	guint            mates_gone;      /* how often one was gone from sight */
	gdouble          mate_seat_yaw;
	gboolean         mount_driver;
	gdouble          mount_pos[4];    /* where the server keeps it: x, y, z, yaw */
	guint            vstates;         /* VEHICLE_STATE packets */
	guint            quests_packets;  /* QUESTS packets (0.64) */
	guint            quests_count;    /* ... and the contracts in the last */
	guint            guide_packets;   /* GUIDE packets (0.71); the last one: */
	guint            guide_state;     /* 0 nothing, 1 a step, 2 finished */
	gchar           *guide_chapter;
	gchar           *guide_title;
	gchar           *guide_text;
	gchar           *guide_own;
	gchar           *guide_progress;
	guint            guide_number;
	guint            guide_total;
	gboolean         guide_place;
	gdouble          guide_at[2];     /* and where its marker is, x and z */
	guint            guide_cheers;    /* packets that said "just done" */
	guint            party_packets;   /* PARTY packets (0.72); the last one: */
	gboolean         party_in;
	GVariant        *party_members;   /* a(sdddddb) (nullable) */
	GVariant        *party_markers;   /* a(ussddd) (nullable) */
	gdouble          vfuel;
	gdouble          vtank;
	gdouble          vhealth;
	guint            monitors;        /* MONITOR packets (0.39) */
	guint            monitor_width;   /* the last one's wall, in blocks */
	guint            monitor_cols;
	gchar           *monitor_row;     /* its first row of text */
	guint            rack_packets;    /* RACK packets (0.83); the last one: */
	gint             rack_at[3];
	guint            rack_flags;
	guint16          rack_item[64];   /* by the lowest unit of each */
	guint8           rack_state[64];
	guint            sounds;          /* SOUND packets (0.39) */
	gchar           *last_sound;
	guint            scenes;          /* CUTSCENE packets with a name (0.89); the last one: */
	gchar           *scene;
	guint            scene_entity;
	gdouble          scene_at[4];     /* x, y, z, yaw */
	gboolean         scene_wait;
	gboolean         scene_asked;
	guint            scene_stops;     /* those without one */
} Bot;

static G_GNUC_UNUSED gchar *
bot_tmp_dir(void)
{
	g_autoptr(GError) error = NULL;
	gchar *dir = g_dir_make_tmp("craft-test-XXXXXX", &error);

	g_assert_no_error(error);
	return dir;
}

static G_GNUC_UNUSED void
bot_rm_rf(
	const gchar *path
){
	g_autoptr(GDir) d = g_dir_open(path, 0, NULL);
	const gchar *n;

	while (d != NULL && (n = g_dir_read_name(d)) != NULL)
	{
		g_autofree gchar *c = g_build_filename(path, n, NULL);

		if (g_file_test(c, G_FILE_TEST_IS_DIR) && !g_file_test(c, G_FILE_TEST_IS_SYMLINK))
			bot_rm_rf(c);
		else
			g_remove(c);
	}
	g_rmdir(path);
}

static G_GNUC_UNUSED Bot *
bot_new(
	CraftConnection *conn
){
	Bot *b = g_new0(Bot, 1);

	b->conn = conn;
	b->chunks = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_object_unref);
	b->chat = g_ptr_array_new_with_free_func(g_free);
	b->entities = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
	b->entity_pos = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
	b->entity_towed = g_hash_table_new(g_direct_hash, g_direct_equal);
	b->entity_lights = g_hash_table_new(g_direct_hash, g_direct_equal);
	b->entity_items = g_hash_table_new(g_direct_hash, g_direct_equal);
	b->entity_extra = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, (GDestroyNotify)g_variant_unref);
	b->health = 20.0;
	b->food = 20.0;
	b->grid_size = 2;
	return b;
}

static G_GNUC_UNUSED void
bot_free(
	Bot *b
){
	if (!craft_connection_is_closed(b->conn))
		craft_connection_close(b->conn, "bye");
	g_object_unref(b->conn);
	g_clear_pointer(&b->welcome, g_variant_unref);
	g_free(b->world_mode);
	g_free(b->guide_chapter);
	g_free(b->guide_title);
	g_free(b->guide_text);
	g_free(b->guide_own);
	g_free(b->guide_progress);
	g_hash_table_unref(b->chunks);
	g_ptr_array_unref(b->chat);
	g_hash_table_unref(b->entities);
	g_hash_table_unref(b->entity_pos);
	g_hash_table_unref(b->entity_towed);
	g_hash_table_unref(b->entity_lights);
	g_hash_table_unref(b->entity_items);
	g_hash_table_unref(b->entity_extra);
	g_free(b->mode);
	g_free(b->container_kind);
	g_free(b->monitor_row);
	g_free(b->last_sound);
	g_free(b->scene);
	g_clear_pointer(&b->container_props, g_variant_unref);
	g_clear_pointer(&b->party_members, g_variant_unref);
	g_clear_pointer(&b->party_markers, g_variant_unref);
	g_free(b);
}

static void
bot_read_stacks(
	GVariant       *arr,
	CraftItemStack *out,
	guint           n
){
	GVariantIter iter;
	guint i = 0;

	g_variant_iter_init(&iter, arr);
	while (i < n && g_variant_iter_next(&iter, "(qqqu)", &out[i].item, &out[i].count, &out[i].damage, &out[i].data))
		i++;
}

/* bot_entity_data: what a vehicle tows or is towed by, and its lights (0.33) */
static void
bot_entity_data(
	Bot      *b,
	guint     id,
	GVariant *extra
){
	guint towed = 0;
	gboolean lights = FALSE;

	if (extra == NULL)
		return;
	g_hash_table_replace(b->entity_extra, GUINT_TO_POINTER(id), g_variant_ref(extra));
	if (g_variant_lookup(extra, "towed-by", "u", &towed))
		g_hash_table_replace(b->entity_towed, GUINT_TO_POINTER(id), GUINT_TO_POINTER(towed));
	if (g_variant_lookup(extra, "lights", "b", &lights))
	{
		if (lights)
			g_hash_table_add(b->entity_lights, GUINT_TO_POINTER(id));
		else
			g_hash_table_remove(b->entity_lights, GUINT_TO_POINTER(id));
	}
}

/* bot_entity_has: whether an entity's latest data has @key (0.42: baby, leash-player, sheared) */
static G_GNUC_UNUSED gboolean
bot_entity_has(
	Bot         *b,
	guint        id,
	const gchar *key
){
	GVariant *extra = g_hash_table_lookup(b->entity_extra, GUINT_TO_POINTER(id));
	g_autoptr(GVariant) v = (extra != NULL) ? g_variant_lookup_value(extra, key, NULL) : NULL;

	return v != NULL;
}

/* reads what arrived within @ms milliseconds */
static G_GNUC_UNUSED gboolean
bot_pump(
	Bot  *b,
	guint ms
){
	gint64 until = g_get_monotonic_time() + (gint64)ms * 1000;

	for (;;)
	{
		gint64 left = until - g_get_monotonic_time();
		g_autoptr(CraftPacket) p = craft_connection_receive(b->conn, MAX(left, 0));
		GVariant *body;

		if (p == NULL)
			return !craft_connection_is_closed(b->conn) || left > 0;
		body = craft_packet_get_body(p);
		switch (craft_packet_get_packet_type(p))
		{
		case CRAFT_PACKET_WELCOME:
			g_clear_pointer(&b->welcome, g_variant_unref);
			b->welcome = g_variant_ref(body);
			g_variant_lookup(body, "player-id", "u", &b->id);
			g_variant_lookup(body, "spawn", "(ddd)", &b->spawn[0], &b->spawn[1], &b->spawn[2]);
			g_clear_pointer(&b->world_mode, g_free);
			g_variant_lookup(body, "world-mode", "s", &b->world_mode);
			g_free(b->mode);
			g_variant_lookup(body, "gamemode", "s", &b->mode);
			break;
		case CRAFT_PACKET_CHUNK:
			{
				gint x, y, z;
				g_autoptr(GVariant) blob = NULL;
				g_autoptr(GBytes) bytes = NULL;
				CraftChunkPos cp;
				gint64 key;

				g_variant_get(body, "(iii@ay)", &x, &y, &z, &blob);
				bytes = g_variant_get_data_as_bytes(blob);
				cp.x = x;
				cp.y = y;
				cp.z = z;
				key = craft_chunk_pos_key(&cp);
				g_hash_table_insert(b->chunks, g_memdup2(&key, sizeof(key)), lrg_voxel_chunk_new_from_bytes(bytes, NULL));
				break;
			}
		/* (0.97) a window to choose from: read as lines, the rows numbered */
		case CRAFT_PACKET_MENU:
			{
				const gchar *title;
				const gchar *words;
				g_autoptr(GVariantIter) rows = NULL;
				const gchar *label;
				const gchar *line;
				gboolean may;
				guint n = 0;

				g_variant_get(body, "(&s&sa(ssb))", &title, &words, &rows);
				g_ptr_array_add(b->chat, g_strdup(title));
				g_ptr_array_add(b->chat, g_strdup(words));
				while (g_variant_iter_next(rows, "(&s&sb)", &label, &line, &may))
					g_ptr_array_add(b->chat, g_strdup_printf("  %u. %s", ++n, label));
				break;
			}
		case CRAFT_PACKET_GASES:
			g_variant_get(body, "(dddbd)", &b->room_fumes, &b->room_oxygen, &b->room_gas, &b->room_meter, NULL);
			break;
		case CRAFT_PACKET_PLAYER_REMOVE:
			b->mates_gone++;
			break;
		case CRAFT_PACKET_PLAYER_MOVE:
			g_variant_get(body, "(udddddbd)", &b->mate_id, NULL, NULL, NULL, NULL, NULL, &b->mate_seated, &b->mate_seat_yaw);
			break;
		case CRAFT_PACKET_HELD:
			g_variant_get(body, "(uqq)", &b->held_by, &b->held[0], &b->held[1]);
			b->helds++;
			break;
		case CRAFT_PACKET_HIT:
			{
				gdouble at[3];
				gboolean died;

				g_variant_get(body, "(uddddddb)", &b->hit_id, &at[0], &at[1], &at[2], &b->hit_way[0], &b->hit_way[1], &b->hit_hard, &died);
				b->hits++;
				if (died)
					b->hit_dead = b->hit_id;
				break;
			}
		case CRAFT_PACKET_HORDE:
			b->hordes++;
			break;
		case CRAFT_PACKET_JAM:
		{
			guint slot;
			guint16 gun;

			g_variant_get(body, "(uq)", &slot, &gun);
			g_assert_cmpuint(slot, <, G_N_ELEMENTS(b->jammed));
			b->jammed[slot] = gun;
			break;
		}
		case CRAFT_PACKET_HEARING:
			g_variant_get(body, "(d)", &b->ringing);
			b->hearings++;
			break;
		case CRAFT_PACKET_BLOCK_CHANGE:
			{
				guint16 id;
				CraftChunkPos cp;
				gint64 key;
				LrgVoxelChunk *chunk;

				g_variant_get(body, "(iiiqq)", &b->last_change[0], &b->last_change[1], &b->last_change[2], &id, &b->last_state);
				b->last_change[3] = id;
				b->block_changes++;
				craft_chunk_pos_from_block(b->last_change[0], b->last_change[1], b->last_change[2], &cp);
				key = craft_chunk_pos_key(&cp);
				chunk = g_hash_table_lookup(b->chunks, &key);
				if (chunk != NULL)
					lrg_voxel_chunk_set_full(chunk, (guint)(b->last_change[0] & 31), (guint)(b->last_change[1] & 31),
					                         (guint)(b->last_change[2] & 31), id, b->last_state);
				break;
			}
		case CRAFT_PACKET_BLOCK_STATES:
			{
				g_autoptr(GVariant) list = g_variant_get_child_value(body, 0);
				GVariantIter iter;
				gint x;
				gint y;
				gint z;
				guint16 id;
				guint16 state;

				/* a tick of flowing fluid */
				g_variant_iter_init(&iter, list);
				while (g_variant_iter_next(&iter, "(iiiqq)", &x, &y, &z, &id, &state))
				{
					CraftChunkPos cp;
					gint64 key;
					LrgVoxelChunk *chunk;

					b->block_changes++;
					craft_chunk_pos_from_block(x, y, z, &cp);
					key = craft_chunk_pos_key(&cp);
					chunk = g_hash_table_lookup(b->chunks, &key);
					if (chunk != NULL)
						lrg_voxel_chunk_set_full(chunk, (guint)(x & 31), (guint)(y & 31), (guint)(z & 31), id, state);
				}
				break;
			}
		case CRAFT_PACKET_RAILWAY:
			{
				g_autoptr(GVariant) segs = g_variant_get_child_value(body, 0);

				b->rail_pieces = (guint)g_variant_n_children(segs);
				break;
			}
		case CRAFT_PACKET_RAIL_SIGNALS:
			{
				g_autoptr(GVariant) list = g_variant_get_child_value(body, 0);
				GVariantIter it;
				gint sx;
				gint sy;
				gint sz;
				guchar facing;
				guchar aspect;

				b->rail_signals = (guint)g_variant_n_children(list);
				b->rail_red = 0;
				g_variant_iter_init(&it, list);
				while (g_variant_iter_next(&it, "(iiiyy)", &sx, &sy, &sz, &facing, &aspect))
					if (aspect == 0)
						b->rail_red++;
				break;
			}
		case CRAFT_PACKET_TRAINS:
			{
				g_autoptr(GVariant) list = g_variant_get_child_value(body, 0);

				b->trains_seen = (guint)g_variant_n_children(list);
				b->trains_packets++;
				if (b->trains_seen > 0)
				{
					g_autoptr(GVariant) first = g_variant_get_child_value(list, 0);
					g_autoptr(GVariant) flags = g_variant_get_child_value(first, 1);

					b->train_lights = g_variant_get_uint16(flags) >> 8;
				}
				break;
			}
		case CRAFT_PACKET_RADIATION:
			g_variant_get(body, "(ddb)", &b->rad_rate, &b->rad_dose, &b->rad_geiger);
			b->rad_packets++;
			break;
		case CRAFT_PACKET_OXYGEN:
			g_variant_get(body, "(ubbyb)", &b->o2_left, &b->o2_air, &b->o2_suit, &b->o2_room, &b->o2_leak);
			b->o2_packets++;
			break;
		case CRAFT_PACKET_GRID_STATE:
			{
				g_autoptr(GVariant) gear = NULL;
				g_autoptr(GVariant) places = NULL;
				g_autoptr(GVariant) items = NULL;
				GVariantIter it;
				guint8 w;
				guint8 g;
				guint8 x;
				guint8 y;
				gboolean r;
				guint i = 0;

				g_variant_get(body, "(@a(qqqu)@a(yyyyb)i@a(qqquyyyb))", &gear, &places, &b->open_case, &items);
				b->grid_on = TRUE;
				memset(b->grid_gear, 0, sizeof(b->grid_gear));
				bot_read_stacks(gear, b->grid_gear, 3);
				g_variant_iter_init(&it, places);
				while (i < 96 && g_variant_iter_next(&it, "(yyyyb)", &w, &g, &x, &y, &r))
				{
					b->grid_where[i] = w;
					b->grid_cell[i][0] = g;
					b->grid_cell[i][1] = x;
					b->grid_cell[i][2] = y;
					b->grid_rot[i] = r;
					i++;
				}
				b->case_items = (guint)g_variant_n_children(items);
				b->grid_states++;
				break;
			}
		case CRAFT_PACKET_BODIES:
			{
				g_autoptr(GVariant) list = NULL;

				g_variant_get(body, "(@a(ddd))", &list);
				b->body_marks = (guint)g_variant_n_children(list);
				if (b->body_marks > 0)
					g_variant_get_child(list, 0, "(ddd)", &b->body_mark[0], &b->body_mark[1], &b->body_mark[2]);
				b->bodies_packets++;
				break;
			}
		case CRAFT_PACKET_NEEDS:
			g_variant_get(body, "(ddddu)", &b->thirst, &b->body_temp, &b->wetness, &b->feels, &b->needs_flags);
			b->needs_packets++;
			break;
		case CRAFT_PACKET_TRAIN_RIDE:
			{
				guint car;
				guint seat;

				g_variant_get(body, "(uuub)", &b->train_ride, &car, &seat, &b->train_driving);
				break;
			}
		case CRAFT_PACKET_TRAIN_STATE:
			{
				gdouble rest[5];
				const gchar *status;

				g_variant_get(body, "(dddddd&s)", &b->train_speed, &rest[0], &rest[1], &rest[2], &rest[3], &rest[4], &status);
				b->train_states++;
				break;
			}
		case CRAFT_PACKET_POLLUTION:
			{
				gdouble haze;
				gdouble acid;
				gdouble bad;

				g_variant_get(body, "(dddd)", &b->air_level, &haze, &acid, &bad);
				break;
			}
		case CRAFT_PACKET_CHAT:
			{
				const gchar *text;

				g_variant_get(body, "(&s)", &text);
				g_ptr_array_add(b->chat, g_strdup(text));
				break;
			}
		case CRAFT_PACKET_GAME_MODE:
			g_free(b->mode);
			g_variant_get(body, "(s)", &b->mode);
			break;
		case CRAFT_PACKET_INVENTORY:
			{
				g_autoptr(GVariant) inv = NULL;
				g_autoptr(GVariant) grid = NULL;

				g_autoptr(GVariant) armour = NULL;

				g_variant_get(body, "(@a(qqqu)@a(qqqu)(qqqu)(qqqu)uu@a(qqqu))", &inv, &grid,
				              &b->cursor.item, &b->cursor.count, &b->cursor.damage, &b->cursor.data,
				              &b->output.item, &b->output.count, &b->output.damage, &b->output.data, &b->selected,
				              &b->grid_size, &armour);
				memset(b->inv, 0, sizeof(b->inv));
				bot_read_stacks(inv, b->inv, G_N_ELEMENTS(b->inv));
				bot_read_stacks(grid, b->grid, 9);
				bot_read_stacks(armour, b->armour, CRAFT_ARMOUR_N_SLOTS);
				b->inv_updates++;
				break;
			}
		case CRAFT_PACKET_HEALTH:
			g_variant_get(body, "(ddbd)", &b->health, &b->food, &b->dead, &b->air);
			break;
		case CRAFT_PACKET_ENTITY_ADD:
			{
				guint id;
				const gchar *kind;
				g_autoptr(GVariant) extra = NULL;
				guint16 item = 0;

				gdouble *p = g_new0(gdouble, 4);

				g_variant_get(body, "(u&sdddd@a{sv})", &id, &kind, &p[0], &p[1], &p[2], &p[3], &extra);
				g_hash_table_replace(b->entities, GUINT_TO_POINTER(id), g_strdup(kind));
				g_hash_table_replace(b->entity_pos, GUINT_TO_POINTER(id), p);
				if (g_variant_lookup(extra, "item", "q", &item))
					g_hash_table_replace(b->entity_items, GUINT_TO_POINTER(id), GUINT_TO_POINTER(item));
				bot_entity_data(b, id, extra);
				break;
			}
		case CRAFT_PACKET_ENTITY_MOVE:
			{
				guint id;
				gdouble *p = g_new0(gdouble, 4);

				g_variant_get(body, "(udddd)", &id, &p[0], &p[1], &p[2], &p[3]);
				g_hash_table_replace(b->entity_pos, GUINT_TO_POINTER(id), p);
				break;
			}
		case CRAFT_PACKET_ENTITY_DATA:
			{
				guint id;
				g_autoptr(GVariant) extra = NULL;

				g_variant_get(body, "(u@a{sv})", &id, &extra);
				bot_entity_data(b, id, extra);
				b->entity_datas++;
				break;
			}
		case CRAFT_PACKET_ENTITY_REMOVE:
			{
				guint id;

				g_variant_get(body, "(u)", &id);
				g_hash_table_remove(b->entities, GUINT_TO_POINTER(id));
				g_hash_table_remove(b->entity_items, GUINT_TO_POINTER(id));
				g_hash_table_remove(b->entity_pos, GUINT_TO_POINTER(id));
				g_hash_table_remove(b->entity_towed, GUINT_TO_POINTER(id));
				g_hash_table_remove(b->entity_extra, GUINT_TO_POINTER(id));
				g_hash_table_remove(b->entity_lights, GUINT_TO_POINTER(id));
				break;
			}
		case CRAFT_PACKET_TELEPORT:
			g_variant_get(body, "(ddddd)", &b->teleported[0], &b->teleported[1], &b->teleported[2], NULL, NULL);
			b->teleports++;
			break;
		case CRAFT_PACKET_MONITOR:
			{
				g_autoptr(GVariant) cells = NULL;
				gint o[3];
				guint8 f;
				guint8 wd;
				guint8 ht;
				guint16 cols;
				guint16 rows;
				GString *row = g_string_new(NULL);
				guint i;

				g_variant_get(body, "(iiiyyyqq@a(uyy))", &o[0], &o[1], &o[2], &f, &wd, &ht, &cols, &rows, &cells);
				for (i = 0; i < cols && i < g_variant_n_children(cells); i++)
				{
					guint32 c;
					guint8 fg;
					guint8 bg;

					g_variant_get_child(cells, i, "(uyy)", &c, &fg, &bg);
					g_string_append_unichar(row, (gunichar)c);
				}
				b->monitors++;
				b->monitor_width = wd;
				b->monitor_cols = cols;
				g_free(b->monitor_row);
				b->monitor_row = g_string_free(row, FALSE);
				break;
			}
		case CRAFT_PACKET_SOUND:
			{
				const gchar *name;
				gdouble at[4];

				g_variant_get(body, "(&sdddd)", &name, &at[0], &at[1], &at[2], &at[3]);
				b->sounds++;
				g_free(b->last_sound);
				b->last_sound = g_strdup(name);
				break;
			}
		case CRAFT_PACKET_WIRES:
			{
				g_autoptr(GVariant) list = g_variant_get_child_value(body, 0);

				b->wire_spans = (guint)g_variant_n_children(list);
				b->wire_lists++;
				break;
			}
		case CRAFT_PACKET_CELL_FLUIDS:
			{
				g_autoptr(GVariant) list = g_variant_get_child_value(body, 0);

				b->cell_fluids += (guint)g_variant_n_children(list);
				break;
			}
		case CRAFT_PACKET_WEATHER:
			g_variant_get(body, "(yydddd)", &b->weather_kind, &b->weather_season, &b->weather_intensity, NULL, NULL, NULL);
			b->weathers++;
			break;
		case CRAFT_PACKET_LIGHTNING:
			g_variant_get(body, "(iiib)", &b->strike[0], &b->strike[1], &b->strike[2], &b->strike_rod);
			b->strikes++;
			break;
		case CRAFT_PACKET_MOUNT:
			g_variant_get(body, "(ubdddd)", &b->mount_id, &b->mount_driver, &b->mount_pos[0], &b->mount_pos[1],
			              &b->mount_pos[2], &b->mount_pos[3]);
			b->mounts++;
			break;
		case CRAFT_PACKET_QUESTS:
			{
				g_autoptr(GVariant) list = g_variant_get_child_value(body, 0);

				b->quests_count = (guint)g_variant_n_children(list);
				b->quests_packets++;
				break;
			}
		case CRAFT_PACKET_PARTY:
			g_clear_pointer(&b->party_members, g_variant_unref);
			g_clear_pointer(&b->party_markers, g_variant_unref);
			g_variant_get(body, "(b@a(sdddddb)@a(ussddd))", &b->party_in, &b->party_members, &b->party_markers);
			b->party_packets++;
			break;
		case CRAFT_PACKET_GUIDE:
			{
				gboolean cheer;

				g_free(b->guide_chapter);
				g_free(b->guide_title);
				g_free(b->guide_text);
				g_free(b->guide_progress);
				g_free(b->guide_own);
				g_variant_get(body, "(ssssuuubddbs)", &b->guide_chapter, &b->guide_title, &b->guide_text, &b->guide_progress,
				              &b->guide_number, &b->guide_total, &b->guide_state, &cheer, &b->guide_at[0],
				              &b->guide_at[1], &b->guide_place, &b->guide_own);
				b->guide_cheers += cheer ? 1 : 0;
				b->guide_packets++;
				break;
			}
		case CRAFT_PACKET_VEHICLE_STATE:
			g_variant_get(body, "(udddd)", NULL, &b->vfuel, &b->vtank, &b->vhealth, NULL);
			b->vstates++;
			break;
		case CRAFT_PACKET_EXPLOSION:
			b->explosions++;
			break;
		case CRAFT_PACKET_CONTAINER:
			{
				const gchar *kind;
				g_autoptr(GVariant) slots = NULL;
				g_autoptr(GVariant) props = NULL;

				g_variant_get(body, "(&s@a(qqqu)@a{sv})", &kind, &slots, &props);
				g_free(b->container_kind);
				b->container_kind = (*kind != '\0') ? g_strdup(kind) : NULL;
				memset(b->container, 0, sizeof(b->container));
				bot_read_stacks(slots, b->container, G_N_ELEMENTS(b->container));
				g_variant_lookup(props, "burn", "d", &b->container_burn);
				g_variant_lookup(props, "cook", "d", &b->container_cook);
				g_clear_pointer(&b->container_props, g_variant_unref);
				b->container_props = g_variant_ref(props);
				b->container_updates++;
				break;
			}
		case CRAFT_PACKET_CUTSCENE:
			{
				g_autoptr(GVariant) more = NULL;
				const gchar *name;
				guint entity;
				gdouble at[4];

				g_variant_get(body, "(&sudddd@a{sv})", &name, &entity, &at[0], &at[1], &at[2], &at[3], &more);
				if (*name == '\0')
				{
					b->scene_stops++;
					break;
				}
				g_free(b->scene);
				b->scene = g_strdup(name);
				b->scene_entity = entity;
				memcpy(b->scene_at, at, sizeof(at));
				b->scene_wait = b->scene_asked = FALSE;
				g_variant_lookup(more, "wait", "b", &b->scene_wait);
				g_variant_lookup(more, "asked", "b", &b->scene_asked);
				b->scenes++;
				break;
			}
		case CRAFT_PACKET_RACK:
			{
				g_autoptr(GVariantIter) it = NULL;
				guint8 flags;
				guint8 unit;
				guint16 item;
				guint8 state;

				memset(b->rack_item, 0, sizeof(b->rack_item));
				memset(b->rack_state, 0, sizeof(b->rack_state));
				g_variant_get(body, "(iiiya(yqy))", &b->rack_at[0], &b->rack_at[1], &b->rack_at[2], &flags, &it);
				b->rack_flags = flags;
				while (g_variant_iter_next(it, "(yqy)", &unit, &item, &state))
					if (unit < 64)
					{
						b->rack_item[unit] = item;
						b->rack_state[unit] = state;
					}
				b->rack_packets++;
				break;
			}
		case CRAFT_PACKET_KEEPALIVE:
			craft_connection_send(b->conn, p);
			break;
		case CRAFT_PACKET_DISCONNECT:
			return FALSE;
		default:
			break;
		}
	}
}

static G_GNUC_UNUSED gint
bot_block(
	Bot *b,
	gint x,
	gint y,
	gint z
){
	CraftChunkPos cp;
	gint64 key;
	LrgVoxelChunk *chunk;

	craft_chunk_pos_from_block(x, y, z, &cp);
	key = craft_chunk_pos_key(&cp);
	chunk = g_hash_table_lookup(b->chunks, &key);
	if (chunk == NULL)
		return -1;
	return lrg_voxel_chunk_get(chunk, (guint)(x & 31), (guint)(y & 31), (guint)(z & 31));
}

/* the block state the bot last heard for (x, y, z), -1 when not loaded */
static G_GNUC_UNUSED gint
bot_state(
	Bot *b,
	gint x,
	gint y,
	gint z
){
	CraftChunkPos cp;
	gint64 key;
	LrgVoxelChunk *chunk;

	craft_chunk_pos_from_block(x, y, z, &cp);
	key = craft_chunk_pos_key(&cp);
	chunk = g_hash_table_lookup(b->chunks, &key);
	if (chunk == NULL)
		return -1;
	return lrg_voxel_chunk_get_state(chunk, (guint)(x & 31), (guint)(y & 31), (guint)(z & 31));
}

static G_GNUC_UNUSED gboolean
bot_chat_contains(
	Bot         *b,
	const gchar *needle
){
	guint i;

	for (i = 0; i < b->chat->len; i++)
	{
		if (strstr(g_ptr_array_index(b->chat, i), needle) != NULL)
			return TRUE;
	}
	return FALSE;
}

static G_GNUC_UNUSED guint
bot_count(
	Bot     *b,
	guint16  item
){
	guint n = 0;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(b->inv); i++)
	{
		if (b->inv[i].item == item)
			n += b->inv[i].count;
	}
	return n;
}

static G_GNUC_UNUSED guint
bot_count_kind(
	Bot         *b,
	const gchar *kind
){
	GHashTableIter iter;
	gpointer v;
	guint n = 0;

	g_hash_table_iter_init(&iter, b->entities);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		if (g_strcmp0(v, kind) == 0)
			n++;
	}
	return n;
}

static G_GNUC_UNUSED void
bot_send(
	Bot         *b,
	CraftPacket *packet
){
	craft_connection_send(b->conn, packet);
	craft_packet_unref(packet);
}

static G_GNUC_UNUSED Bot *
bot_join(
	CraftServer *server,
	const gchar *name
){
	CraftConnection *client = NULL;
	CraftConnection *server_end = NULL;
	Bot *b;

	craft_local_connection_new_pair(&client, &server_end);
	craft_server_add_connection(server, server_end);
	g_object_unref(server_end);
	b = bot_new(client);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_HELLO, "(uss)", CRAFT_PROTOCOL_VERSION, name, "test"));
	return b;
}

/* waits until @cond holds, pumping the bot */
#define BOT_WAIT(bot, cond) \
	G_STMT_START { \
		guint _n; \
		for (_n = 0; _n < 400 && !(cond); _n++) \
			bot_pump((bot), 25); \
		g_assert_true(cond); \
	} G_STMT_END

#endif /* CRAFT_TEST_BOT_H */
