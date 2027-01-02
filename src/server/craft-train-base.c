/* craft-train-base.c - a train to live on (0.76)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * In a world mode with `bases: train` every party has a train, and the
 * train is its base.  The first of them to come in founds it: the mode's
 * `train.start` is set down at the first clear stop of a row of the endless
 * line that no other party has, so that no two trains are in each other's
 * way.  Everyone of the party gets a bed aboard and wakes there.
 *
 * A base is known by the lasting id of its car's room: trains are renumbered
 * when they couple and uncouple, rooms are not.  When that car is gone the
 * base moves to any other livable car its founder has.
 *
 * Everything here runs on the global tick while the regions rest, under the
 * railway's lock.  Saved in railways.yaml (`bases`, world format 41).
 */

#include "librecraft.h"
#include "craft-server-private.h"
#include "craft-railway-private.h"
#include "craft-vehicle-entity.h"

#include <math.h>
#include <string.h>

#define MAX_BASES   (4096)
#define STOP_LOOKS  (24)      /* stops looked at each way for a clear one */

static void
base_free(
	gpointer data
){
	TrainBase *b = data;

	g_array_unref(b->leads);
	g_free(b->who);
	g_free(b);
}

/**
 * craft_train_base_active: (skip)
 * @self: the server
 *
 * Returns: whether this world's players live on trains
 */
gboolean
craft_train_base_active(
	CraftServer *self
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);

	return ms != NULL && ms->bases == CRAFT_BASE_RULE_TRAIN && self->railway != NULL && craft_rail_line_active(self);
}

/**
 * craft_train_base_clear: (skip)
 * @rail: the railway
 */
void
craft_train_base_clear(
	CraftRailway *rail
){
	g_clear_pointer(&rail->bases, g_ptr_array_unref);
}

/**
 * craft_train_base_of: (skip)
 * @self: the server
 * @rail: the railway (locked)
 * @s: a player
 *
 * Returns: (transfer none) (nullable): their base: whoever leads their party
 *   has it, else their own, else anyone's of the party
 */
TrainBase *
craft_train_base_of(
	CraftServer  *self,
	CraftRailway *rail,
	CraftSession *s
){
	guint party = craft_party_id_of(self, s->name);
	const gchar *leader = craft_party_leader_of(self, s->name);
	TrainBase *own = NULL;
	TrainBase *any = NULL;
	guint i;

	for (i = 0; rail->bases != NULL && i < rail->bases->len; i++)
	{
		TrainBase *b = g_ptr_array_index(rail->bases, i);

		if (leader != NULL && g_ascii_strcasecmp(b->who, leader) == 0)
			return b;
		if (g_ascii_strcasecmp(b->who, s->name) == 0)
			own = b;
		else if (any == NULL && party != 0 && craft_party_id_of(self, b->who) == party)
			any = b;
	}
	return (own != NULL) ? own : any;
}

/**
 * craft_train_base_party_changed: (skip)
 * @self: the server
 * @s: a player who just joined or left a party
 * @joined: which
 *
 * Their bed moves with them.  Who joins is brought aboard the party's train;
 * who leaves (or is made to) stays where they are and wakes on their own
 * train the next time: leaving is no way out of a tight corner.
 */
void
craft_train_base_party_changed(
	CraftServer  *self,
	CraftSession *s,
	gboolean      joined
){
	if (!craft_train_base_active(self))
		return;
	s->has_spawn = FALSE;
	s->spawn_vehicle = 0;
	s->bed_only = !joined;
	/* (0.97) it happened without a word.  (Who stays when the leader goes is
	 * still in a party, and lives on its next train.) */
	if (joined)
		craft_rail_tell(s, "You are brought aboard your party's train. Everyone in the party may drive it, build in it and wake there.");
	else if (craft_party_id_of(self, s->name) != 0)
		craft_rail_tell(s, "Your party lives on another train now. You wake there next time.");
	else
		craft_rail_tell(s, "You stay here for now. You wake on a train of your own next time.");
}

/* the lowest row nobody has: 0, 1, -1, 2, ... */
static gint
free_row(
	CraftRailway *rail
){
	guint n;

	for (n = 0; n <= MAX_BASES; n++)
	{
		gint row = (n % 2 == 1) ? (gint)(n / 2) + 1 : -(gint)(n / 2);
		gboolean taken = FALSE;
		guint i;

		for (i = 0; rail->bases != NULL && i < rail->bases->len && !taken; i++)
			taken = ((TrainBase *)g_ptr_array_index(rail->bases, i))->row == row;
		if (!taken)
			return row;
	}
	return 0;
}

/* a stop of row @row whose track, and the line beside it, nothing blocks */
static gboolean
clear_stop(
	CraftServer   *self,
	gint           row,
	CraftLineStop *out
){
	gint z = (gint)floor(self->level->spawn[2]) + row * craft_world_generator_line_spacing(self->generator);
	guint n;

	for (n = 0; n <= 2 * STOP_LOOKS; n++)
	{
		gint o = (n % 2 == 1) ? (gint)(n / 2) + 1 : -(gint)(n / 2);
		g_autoptr(GArray) pieces = NULL;
		gboolean clear = TRUE;
		guint i;

		if (!craft_world_generator_line_stop(self->generator, (gint)floor(self->level->spawn[0]), z, o, out) || out->hidden)
			continue;
		pieces = craft_world_generator_line_pieces(self->generator, out->x, out->z, 128);
		for (i = 0; i < pieces->len && clear; i++)
			clear = !g_array_index(pieces, CraftLinePiece, i).blocked;
		if (clear && pieces->len > 0)
			return TRUE;
	}
	return FALSE;
}

/* sets the mode's starting train down at @st; its last car's train, or NULL */
static Train *
set_down(
	CraftServer         *self,
	CraftRailway        *rail,
	const CraftLineStop *st,
	const gchar         *owner
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);
	const CraftRailLimits *lim = craft_rolling_stock_table_get_limits(rail->stock);
	gdouble at[3] = { st->x + 0.5, st->y, st->z + 0.5 };
	Train *t = NULL;
	guint seg = 0;
	gdouble s = 0.0;
	gdouble d;
	gint8 facing = 1;
	guint i;

	craft_rail_line_lay_near(self, rail, st->x, st->z);
	if (!craft_rail_nearest(rail, at, 8.0, &seg, &s, &d))
		return NULL;
	for (i = 0; ms->start_train != NULL && ms->start_train[i] != NULL; i++)
	{
		gint k = craft_rolling_stock_table_find(rail->stock, ms->start_train[i]);
		const CraftRollingStock *rs = (k >= 0) ? craft_rolling_stock_table_get(rail->stock, (guint)k) : NULL;
		g_autofree gchar *why = NULL;
		Train *now;
		guint c;

		if (rs == NULL)
		{
			g_message("librecraft: world mode %s: train.start: no rolling stock called %s", ms->name, ms->start_train[i]);
			continue;
		}
		if (t != NULL && !craft_railway_behind(self, t, lim->coupler + rs->length * 0.5 + 0.05, &seg, &s, &facing))
			break;
		/* set down full, then drained to what the mode gives */
		now = craft_train_place(self, rail, (guint16)k, seg, s, facing, owner, TRUE, &why);
		if (now == NULL)
		{
			g_message("librecraft: %s's first train: %s: %s", owner, rs->name, why != NULL ? why : "no room");
			break;
		}
		t = now;
		for (c = 0; c < t->cars->len; c++)
		{
			TrainCar *car = &g_array_index(t->cars, TrainCar, c);

			if (car->kind == (guint16)k)
				car->fuel = MAX(rs->tank, rs->firebox) * ms->start_fuel;
		}
	}
	/* (0.127) it stands there lit: one finds it, and sees what is in it */
	if (t != NULL)
		t->lights = CRAFT_TRAIN_LIGHTS_HEAD | CRAFT_TRAIN_LIGHTS_INSIDE;
	return t;
}

/* the train and car with room @room; NULL when it is on none */
static Train *
train_of_room(
	CraftRailway *rail,
	guint64       room,
	const gchar  *who,
	guint        *index
){
	GHashTableIter iter;
	gpointer v;
	Train *other = NULL;
	guint i;

	g_hash_table_iter_init(&iter, rail->trains);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Train *t = v;

		for (i = 0; i < t->cars->len; i++)
		{
			guint64 r = g_array_index(t->cars, TrainCar, i).room;

			if (r == 0)
				continue;
			if (r == room)
			{
				*index = i;
				return t;
			}
			/* the first car is gone (or not made yet): any other of the founder's */
			if (other == NULL && t->owner != NULL && g_ascii_strcasecmp(t->owner, who) == 0)
			{
				other = t;
				*index = i;
			}
		}
	}
	return other;
}

/**
 * craft_train_base_train: (skip)
 * @rail: the railway (locked)
 * @b: a base
 * @index: (out): which of its cars
 *
 * Returns: (transfer none) (nullable): the train it is on
 */
Train *
craft_train_base_train(
	CraftRailway *rail,
	TrainBase    *b,
	guint        *index
){
	return train_of_room(rail, b->room, b->who, index);
}

/*
 * furnish:
 *
 * What a party's first car has in it (0.119): the heater on, and the mode's
 * `train.start_cargo` in its cabinets.  Whoever began in the snow froze within
 * minutes, beside a heater that was off and that nothing spoke of.
 */
static void
furnish(
	CraftServer  *self,
	CraftVehicle *v
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);
	CraftCamper *c = craft_vehicle_get_camper(v);
	CraftBlockEntity *cargo = craft_vehicle_get_cargo(v);
	guint i;

	if (ms == NULL)
		return;
	if (c != NULL && ms->start_heater && craft_vehicle_get_spec(v)->climate)
	{
		c->climate = TRUE;
		c->battery = craft_vehicle_get_spec(v)->battery;
		craft_entity_mark_data_changed(CRAFT_ENTITY(v));
	}
	for (i = 0; cargo != NULL && ms->start_cargo != NULL && i < ms->start_cargo->len; i++)
	{
		const CraftWorldModeKitItem *k = g_ptr_array_index(ms->start_cargo, i);
		CraftItemStack st = { 0, 0, 0, 0 };

		st.item = craft_item_registry_lookup(self->items, k->item);
		st.count = (guint16)MIN(k->count, 999u);
		if (st.item == CRAFT_ITEM_NONE)
			g_message("librecraft: world mode %s: train.start_cargo: there is no %s", ms->name, k->item);
		else
			craft_inventory_add(craft_block_entity_get_inventory(cargo), &st);
	}
}

/* a bed of @v nobody of the party wakes in yet, else its aisle */
static void
pick_bed(
	CraftServer  *self,
	CraftVehicle *v,
	gint         *cell
){
	CraftCamper *c = craft_vehicle_get_camper(v);
	guint16 bed = lrg_voxel_block_registry_lookup(self->registry, "camper_bed");
	guint64 uid = craft_vehicle_get_uid(v);
	guint size[3];
	gint x;
	gint y;
	gint z;

	lrg_voxel_grid_get_size(c->grid, &size[0], &size[1], &size[2]);
	cell[0] = (gint)size[0] / 2;
	cell[1] = 2;
	cell[2] = (gint)size[2] / 2;
	for (y = 0; y < (gint)size[1]; y++)
		for (z = 0; z < (gint)size[2]; z++)
			for (x = 0; x < (gint)size[0]; x++)
			{
				GHashTableIter iter;
				gpointer o;
				gboolean taken = FALSE;

				if (lrg_voxel_grid_get_voxel(c->grid, x, y, z, NULL) != bed)
					continue;
				g_hash_table_iter_init(&iter, self->sessions);
				while (!taken && g_hash_table_iter_next(&iter, NULL, &o))
				{
					CraftSession *s = o;

					taken = s->has_spawn && s->spawn_vehicle == uid && s->spawn_cell[0] == x && s->spawn_cell[1] == y &&
					        s->spawn_cell[2] == z;
				}
				if (taken)
					continue;
				cell[0] = x;
				cell[1] = y;
				cell[2] = z;
				return;
			}
}

/**
 * craft_train_base_global_tick: (skip)
 * @self: the server
 *
 * Once a second, while the regions rest and after the cars' rooms followed
 * their trains: founds the bases of players without one, tells each train
 * which party it is, and gives whoever has no bed one aboard and puts them
 * there (a newcomer, or someone whose bed was gone when they died).
 */
void
craft_train_base_global_tick(
	CraftServer *self
){
	CraftRailway *rail = self->railway;
	GHashTableIter iter;
	gpointer value;

	if (!craft_train_base_active(self))
		return;
	/* (the rooms' own count: they passed just before) */
	if (rail->room_pass % MAX(self->tick_rate, 1u) != 0)
		return;
	g_rec_mutex_lock(&rail->lock);
	if (rail->bases == NULL)
		rail->bases = g_ptr_array_new_with_free_func(base_free);
	/* 1. who else may drive each train: its owner's party, as it is now */
	g_hash_table_iter_init(&iter, rail->trains);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		((Train *)value)->party = craft_party_id_of(self, ((Train *)value)->owner);

	/* 2. a base and a bed for everyone */
	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		CraftSession *s = value;
		TrainBase *b;
		Train *t;
		TrainCar *car;
		CraftVehicle *v;
		guint index = 0;
		gdouble at[3];

		if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR)
			continue;
		b = craft_train_base_of(self, rail, s);
		if (b == NULL)
		{
			CraftLineStop st;

			if (rail->bases->len >= MAX_BASES)
				continue;
			b = g_new0(TrainBase, 1);
			b->leads = craft_train_leads_new();
			b->who = g_ascii_strdown(s->name, -1);
			b->bare = TRUE;
			b->row = free_row(rail);
			g_ptr_array_add(rail->bases, b);
			if (!clear_stop(self, b->row, &st) || set_down(self, rail, &st, s->name) == NULL)
				g_message("librecraft: no place for %s's train on row %d of the line", s->name, b->row);
			else
				g_message("%s's train stands at %s, %d %d %d", s->name, st.name, st.x, st.y, st.z);
			continue;     /* its room is made on the next pass */
		}
		t = train_of_room(rail, b->room, b->who, &index);
		if (t == NULL)
			continue;
		car = &g_array_index(t->cars, TrainCar, index);
		b->room = car->room;
		v = g_hash_table_lookup(self->car_rooms, &car->room);
		if (b->bare && v != NULL && !craft_entity_is_removed(CRAFT_ENTITY(v)))
		{
			b->bare = FALSE;
			furnish(self, v);
		}
		if (s->has_spawn)
			continue;
		if (v == NULL || craft_entity_is_removed(CRAFT_ENTITY(v)))
			continue;
		pick_bed(self, v, s->spawn_cell);
		s->spawn_vehicle = car->room;
		if (!craft_car_room_bed(self, s, at))
		{
			s->spawn_vehicle = 0;
			continue;
		}
		s->has_spawn = TRUE;
		memcpy(s->spawn, at, sizeof(at));
		if (!s->bed_only)
			craft_server_teleport(s, at[0], at[1], at[2]);
		s->bed_only = FALSE;
	}
	g_rec_mutex_unlock(&rail->lock);
}

/**
 * craft_train_base_save: (skip)
 * @rail: the railway (locked)
 * @out: railways.yaml
 */
void
craft_train_base_save(
	CraftRailway *rail,
	GString      *out
){
	guint i;

	g_string_append(out, "bases:\n");
	for (i = 0; rail->bases != NULL && i < rail->bases->len; i++)
	{
		TrainBase *b = g_ptr_array_index(rail->bases, i);

		g_string_append(out, "  - who: ");
		craft_railway_quoted(out, b->who);
		g_string_append_printf(out, "\n    room: %" G_GUINT64_FORMAT "\n    row: %d\n    chase: %.1f\n    here: %s\n", b->room, b->row,
		                       b->chase, b->here ? "true" : "false");
		{
			guint k;

			g_string_append(out, "    leads: [");
			for (k = 0; k < b->leads->len; k++)
				g_string_append_printf(out, "%s%d, %d", k > 0 ? ", " : "", g_array_index(b->leads, CraftTrainLead, k).x,
				                       g_array_index(b->leads, CraftTrainLead, k).z);
			g_string_append(out, "]\n");
		}
	}
}

/**
 * craft_train_base_load: (skip)
 * @rail: the railway (locked)
 * @list: (nullable): railways.yaml's `bases`
 *
 * Reads them back; a row without a player's name, or a second one of the
 * same player, is left out.
 */
void
craft_train_base_load(
	CraftRailway *rail,
	YamlSequence *list
){
	guint i;

	g_clear_pointer(&rail->bases, g_ptr_array_unref);
	rail->bases = g_ptr_array_new_with_free_func(base_free);
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && rail->bases->len < MAX_BASES; i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		const gchar *who = (m != NULL) ? yaml_mapping_get_string_member(m, "who") : NULL;
		const gchar *room = (m != NULL) ? yaml_mapping_get_string_member(m, "room") : NULL;
		const gchar *row = (m != NULL) ? yaml_mapping_get_string_member(m, "row") : NULL;
		gint64 n = 0;
		guint64 uid = 0;
		TrainBase *b;
		guint k;
		gboolean twice = FALSE;

		if (who == NULL || *who == '\0' || strlen(who) > 16 || row == NULL ||
		    !g_ascii_string_to_signed(row, 10, -MAX_BASES, MAX_BASES, &n, NULL))
			continue;
		if (room == NULL || !g_ascii_string_to_unsigned(room, 10, 0, G_MAXUINT64, &uid, NULL))
			uid = 0;
		for (k = 0; k < rail->bases->len && !twice; k++)
			twice = g_ascii_strcasecmp(((TrainBase *)g_ptr_array_index(rail->bases, k))->who, who) == 0;
		if (twice)
			continue;
		b = g_new0(TrainBase, 1);
		b->leads = craft_train_leads_new();
		b->who = g_ascii_strdown(who, -1);
		b->room = uid;
		b->row = (gint)n;
		/* the hidden stops they heard of: x and z, one after the other */
		{
			YamlSequence *q = yaml_mapping_get_sequence_member(m, "leads");
			guint n_q = (q != NULL) ? MIN(yaml_sequence_get_length(q), 16u) : 0;

			for (k = 0; k + 1 < n_q; k += 2)
			{
				CraftTrainLead l;

				l.x = (gint)CLAMP(yaml_sequence_get_int_element(q, k), -2000000, 2000000);
				l.z = (gint)CLAMP(yaml_sequence_get_int_element(q, k + 1), -2000000, 2000000);
				g_array_append_val(b->leads, l);
			}
		}
		/* how close the horde was (0 to 100) */
		{
			const gchar *chase = yaml_mapping_get_string_member(m, "chase");
			gdouble c = (chase != NULL) ? g_ascii_strtod(chase, NULL) : 0.0;

			b->chase = isfinite(c) ? CLAMP(c, 0.0, 100.0) : 0.0;
			b->here = b->chase >= 85.0 && g_strcmp0(yaml_mapping_get_string_member(m, "here"), "true") == 0;
		}
		g_ptr_array_add(rail->bases, b);
	}
}
