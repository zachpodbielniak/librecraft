/* craft-car-room.c - the rooms of livable railway cars (0.74): which room
 * belongs to which car, keeping them where the train is, sharing power and
 * water along a train, planters, and taking a car off the track
 *
 * A livable car (rolling-stock.yaml: room) is a TrainCar like any other:
 * the railway runs it on the global tick.  Its room is a CraftVehicle of
 * the kind with the car's name (vehicles.yaml: car-room), with a camper's
 * grid and systems, so beds, stoves, doors, locks and cargo are the code
 * campers have (craft-mobile-grid.c).  The two know each other by the
 * vehicle's lasting id, kept in railways.yaml with the car.
 *
 * Threads.  `car_rooms` and who has which room change only in the global
 * phase, while the regions rest.  There every room is put where its car
 * now is and, when a region owns that ground, is one of its entities; the
 * region then ticks it and handles what players do in it, as it does a
 * camper.  A room with no region is ticked here, a second at a time.
 *
 * A room without a car (picked up, or a car lost with its track) is let go
 * of in the next global tick.  A car without a room gets a new one.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#define G_LOG_DOMAIN "Librecraft"

#include "librecraft.h"
#include "craft-server-private.h"
#include "craft-railway-private.h"

#include <math.h>
#include <string.h>

#define CROP_SECONDS  (60.0)   /* a crop in a planter gets a chance to grow this often */
#define CROP_WATER_MB (50.0)   /* what a stage of growth drinks */

/* ── which room is whose ─────────────────────────────────────────────── */

/**
 * craft_car_rooms_init: (skip)
 * @self: the server
 */
void
craft_car_rooms_init(
	CraftServer *self
){
	self->car_rooms = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_object_unref);
}

/**
 * craft_car_rooms_clear: (skip)
 * @self: the server
 */
void
craft_car_rooms_clear(
	CraftServer *self
){
	g_clear_pointer(&self->car_rooms, g_hash_table_unref);
}

/**
 * craft_car_rooms_adopt: (skip)
 * @self: the server
 * @v: a car's room: just made, or read from vehicles.yaml
 *
 * Keeps it by its lasting id until a car asks for it.
 *
 * Returns: whether it is kept (not when it has no id or another has the same)
 */
gboolean
craft_car_rooms_adopt(
	CraftServer  *self,
	CraftVehicle *v
){
	guint64 uid = craft_vehicle_get_uid(v);

	if (uid == 0 || craft_vehicle_get_camper(v) == NULL || g_hash_table_contains(self->car_rooms, &uid))
		return FALSE;
	g_hash_table_insert(self->car_rooms, g_memdup2(&uid, sizeof(uid)), g_object_ref(v));
	return TRUE;
}

/**
 * craft_car_rooms_foreach_aside: (skip)
 * @self: the server
 * @func: (scope call): what to do with each
 * @data: for @func
 *
 * Every room that is in no region now (for saving; global tick).
 */
void
craft_car_rooms_foreach_aside(
	CraftServer *self,
	GFunc        func,
	gpointer     data
){
	GHashTableIter iter;
	gpointer v;

	if (self->car_rooms == NULL)
		return;
	g_hash_table_iter_init(&iter, self->car_rooms);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (!((CraftCamper *)craft_vehicle_get_camper(v))->in_region)
			func(v, data);
}

/* the room of a car: the one it names, or a new one */
static CraftVehicle *
room_for(
	CraftServer             *self,
	CraftRailway            *rail,
	Train                   *t,
	TrainCar                *car,
	const CraftRollingStock *rs
){
	const CraftVehicleSpec *spec = craft_vehicle_table_lookup(self->vehicle_table, rs->name);
	CraftVehicle *v = (car->room != 0) ? g_hash_table_lookup(self->car_rooms, &car->room) : NULL;
	guint64 uid;

	if (spec == NULL || spec->car_room == CRAFT_CAR_ROOM_NONE)
		return NULL;
	/* Fix: CWE-694 -- two cars of a damaged save may name one room: the first
	 * has it, or what is in it would be in both */
	if (v != NULL && !craft_entity_is_removed(CRAFT_ENTITY(v)) && craft_vehicle_get_spec(v) == spec &&
	    ((CraftCamper *)craft_vehicle_get_camper(v))->seen != rail->room_pass)
		return v;
	v = craft_vehicle_new(spec, self->items);
	craft_mobile_grid_attach(self, v, t->owner);
	if (!craft_car_rooms_adopt(self, v))
	{
		g_object_unref(v);
		return NULL;
	}
	uid = craft_vehicle_get_uid(v);
	car->room = uid;
	g_object_unref(v);   /* the table has it */
	return v;
}

/* where a car is becomes where its room is; the last half second is
 * remembered (see craft_mobile_grid_aboard) */
static void
follow(
	CraftRailway *rail,
	Train        *t,
	guint         index,
	CraftVehicle *v
){
	CraftCamper *c = craft_vehicle_get_camper(v);
	CraftVehicleState st;

	craft_vehicle_get_state(v, &st);
	craft_train_car_pose(rail, t, index, st.pos, &st.yaw);
	st.speed = t->speed * t->moving;
	st.vy = 0.0;
	st.on_ground = TRUE;
	craft_vehicle_set_state(v, &st);
	c->past_at = (c->past_at + 1) % CRAFT_CAMPER_PAST;
	c->past_n = MIN(c->past_n + 1, CRAFT_CAMPER_PAST);
	memcpy(c->past[c->past_at], st.pos, sizeof(gdouble) * 3);
	c->past[c->past_at][3] = st.yaw;
	c->seen = rail->room_pass;
	c->party = t->party;
	/* a train nobody owned that someone has now: its rooms are theirs too */
	if (c->owner == NULL && t->owner != NULL)
		c->owner = g_strdup(t->owner);
	if (c->train != t->id || c->car != index)
	{
		c->train = t->id;
		c->car = index;
		craft_entity_mark_data_changed(CRAFT_ENTITY(v));
	}
}

/* a second of a train: cables and hoses run through its couplings, so the
 * rooms of one owner share their batteries' charge and their water */
static void
share(
	Train     *t,
	GPtrArray *rooms
){
	gdouble have[2] = { 0.0, 0.0 };
	gdouble hold[2] = { 0.0, 0.0 };
	const gchar *owner = NULL;
	guint pass;
	guint i;

	(void)t;
	if (rooms->len < 2)
		return;
	for (pass = 0; pass < 2; pass++)
		for (i = 0; i < rooms->len; i++)
		{
			CraftVehicle *v = g_ptr_array_index(rooms, i);
			CraftCamper *c = craft_vehicle_get_camper(v);
			const CraftVehicleSpec *spec = craft_vehicle_get_spec(v);

			if (i == 0)
				owner = c->owner;
			if (g_strcmp0(owner, c->owner) != 0)
				continue;
			if (pass == 0)
			{
				have[0] += c->battery;
				have[1] += c->water;
				hold[0] += spec->battery;
				hold[1] += spec->water;
				continue;
			}
			c->battery = (hold[0] > 0.0) ? spec->battery * MIN(have[0] / hold[0], 1.0) : 0.0;
			c->water = (hold[1] > 0.0) ? spec->water * MIN(have[1] / hold[1], 1.0) : 0.0;
		}
}

static void bring_back(CraftServer *self);

/**
 * craft_car_rooms_global_tick: (skip)
 * @self: the server
 *
 * Every livable car's room goes where the car is, into the region that
 * owns the ground there, and rooms whose car is gone are let go.
 *
 * Fix: CWE-362 -- only while every region rests (the full global phase): it
 * adds to their entities and writes to rooms they tick.
 */
void
craft_car_rooms_global_tick(
	CraftServer *self
){
	CraftRailway *rail = self->railway;
	g_autoptr(GPtrArray) rooms = g_ptr_array_new();
	guint rate = MAX(self->tick_rate, 1u);
	GHashTableIter iter;
	gpointer value;

	if (rail == NULL || self->car_rooms == NULL || self->vehicle_table == NULL)
		return;
	g_rec_mutex_lock(&rail->lock);
	/* its own count: the railway's stands still while no train moves on */
	rail->room_pass++;
	g_hash_table_iter_init(&iter, rail->trains);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		Train *t = value;
		guint i;

		g_ptr_array_set_size(rooms, 0);
		for (i = 0; i < t->cars->len; i++)
		{
			TrainCar *car = &g_array_index(t->cars, TrainCar, i);
			const CraftRollingStock *rs = craft_rolling_stock_table_get(rail->stock, car->kind);
			CraftVehicle *v = (rs != NULL && rs->room) ? room_for(self, rail, t, car, rs) : NULL;
			CraftCamper *c;

			if (v == NULL)
				continue;
			c = craft_vehicle_get_camper(v);
			follow(rail, t, i, v);
			g_ptr_array_add(rooms, v);
			if (!c->in_region)
			{
				CraftVehicleState st;
				CraftChunkPos at;
				gint64 skey;
				CraftTickRegion *owner;

				craft_vehicle_get_state(v, &st);
				craft_chunk_pos_from_block((gint)floor(st.pos[0]), 0, (gint)floor(st.pos[2]), &at);
				skey = craft_server_section_of_chunk(self, at.x, at.z);
				owner = g_hash_table_lookup(self->section_owner, &skey);
				if (owner != NULL)
				{
					craft_region_spawn(self, owner, CRAFT_ENTITY(v));
					c->in_region = TRUE;
				}
				/* once a second each, but not all in the same tick */
				else if ((rail->room_pass + car->room) % rate == 0)
					craft_mobile_grid_systems(self, NULL, v, 1.0);
			}
		}
		if ((rail->room_pass + t->id) % rate == 0)
			share(t, rooms);
	}

	/* rooms whose car is gone.  One no car has asked for since the world was
	 * loaded is kept (and saved) instead: its train may be missing from a
	 * damaged railways.yaml, and what is in it with it */
	g_hash_table_iter_init(&iter, self->car_rooms);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		CraftCamper *c = craft_vehicle_get_camper(value);

		if (c->seen == rail->room_pass)
			continue;
		if (c->past_n == 0)
		{
			if (rail->room_pass == 1)
				g_message("librecraft: no train has the room %" G_GUINT64_FORMAT " (%s of %s) of vehicles.yaml: kept aside",
				          craft_vehicle_get_uid(value), craft_vehicle_get_spec(value)->name,
				          c->owner != NULL ? c->owner : "nobody");
			continue;
		}
		craft_entity_remove(CRAFT_ENTITY(value));
		g_hash_table_iter_remove(&iter);
	}
	bring_back(self);
	g_rec_mutex_unlock(&rail->lock);
}

/**
 * craft_car_room_find: (skip)
 * @region: a region, from its own thread (or while it rests)
 * @uid: a room's lasting id
 *
 * Returns: (transfer none) (nullable): the room, when this region ticks it:
 *   another thread has any other
 */
CraftVehicle *
craft_car_room_find(
	CraftTickRegion *region,
	guint64          uid
){
	guint i;

	for (i = 0; region != NULL && uid != 0 && i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);

		if (CRAFT_IS_VEHICLE(e) && !craft_entity_is_removed(e) && craft_vehicle_get_uid(CRAFT_VEHICLE(e)) == uid &&
		    craft_vehicle_get_camper(CRAFT_VEHICLE(e)) != NULL)
			return CRAFT_VEHICLE(e);
	}
	return NULL;
}

/**
 * craft_car_room_seats: (skip)
 * @region: the player's region
 * @s: a player about to sit in a car
 * @uid: its room
 *
 * Returns: whether they may: not in a locked car of someone who does not
 *   trust them (they are told)
 */
gboolean
craft_car_room_seats(
	CraftTickRegion *region,
	CraftSession    *s,
	guint64          uid
){
	CraftVehicle *v = craft_car_room_find(region, uid);

	if (v == NULL)
	{
		craft_rail_tell(s, "Get closer to it.");
		return FALSE;
	}
	if (craft_mobile_grid_may_touch(v, s))
		return TRUE;
	craft_rail_tell(s, "That car is locked.");
	return FALSE;
}

/* puts a room's grid where its car is now: nobody does until it is asked for */
static void
pose_now(
	CraftVehicle *v
){
	CraftCamper *c = craft_vehicle_get_camper(v);
	CraftVehicleState st;

	craft_vehicle_get_state(v, &st);
	lrg_voxel_grid_set_pose(c->grid, st.pos[0], st.pos[1] + craft_vehicle_get_spec(v)->grid_y, st.pos[2], st.yaw * G_PI / 180.0);
}

/**
 * craft_car_room_inside_end: (skip)
 * @v: the room of a car
 * @from: (array fixed-size=3): where somebody comes from
 * @out: (out) (array fixed-size=3): where they stand in it, in the world
 *
 * A place to stand in @v's room, at the end nearest to @from: the first free
 * one of the aisle behind the door.  The room is its region's to read.
 *
 * Returns: whether there is room (0.121)
 */
gboolean
craft_car_room_inside_end(
	CraftVehicle  *v,
	const gdouble *from,
	gdouble       *out
){
	CraftCamper *c = craft_vehicle_get_camper(v);
	gdouble best = G_MAXDOUBLE;
	guint size[3];
	gint x;
	gint y;
	gint z;

	pose_now(v);
	lrg_voxel_grid_get_size(c->grid, &size[0], &size[1], &size[2]);
	for (z = 1; z + 1 < (gint)size[2]; z++)
		for (y = 1; y + 1 < (gint)size[1]; y++)
			for (x = 1; x + 1 < (gint)size[0]; x++)
			{
				gdouble l[3] = { x + 0.5, y + 0.05, z + 0.5 };
				gdouble p[3];
				gdouble d;

				if (lrg_voxel_grid_get_voxel(c->grid, x, y, z, NULL) != LRG_VOXEL_AIR ||
				    lrg_voxel_grid_get_voxel(c->grid, x, y + 1, z, NULL) != LRG_VOXEL_AIR ||
				    lrg_voxel_grid_get_voxel(c->grid, x, y - 1, z, NULL) == LRG_VOXEL_AIR)
					continue;
				lrg_voxel_grid_to_world(c->grid, l, p);
				/* (on its floor: not on a cabinet or the roof) */
				d = hypot(p[0] - from[0], p[2] - from[2]) + 6.0 * y + ABS(x - (gint)size[0] / 2) * 0.5;
				if (d >= best)
					continue;
				best = d;
				memcpy(out, p, sizeof(p));
			}
	return best < G_MAXDOUBLE;
}

/**
 * craft_car_room_put: (skip)
 * @self: the server
 * @s: a player
 * @v: the room of a car
 * @at: (array fixed-size=3): a place in it, in the world
 *
 * Puts somebody into a car that may be running.  Until their client has heard
 * of it they ride along at that place, whatever it says: its last word from
 * the cab came after, put them back there, and the train ran over them (0.121).
 */
void
craft_car_room_put(
	CraftServer   *self,
	CraftSession  *s,
	CraftVehicle  *v,
	const gdouble *at
){
	pose_now(v);
	lrg_voxel_grid_to_local(((CraftCamper *)craft_vehicle_get_camper(v))->grid, at, s->put_at);
	craft_server_teleport(s, at[0], at[1], at[2]);
	s->fall_peak = at[1];
	s->put_room = craft_vehicle_get_uid(v);
	s->put_ticks = 2 * MAX(self->tick_rate, 1u);
}

/**
 * craft_car_room_move_counts: (skip)
 * @region: the player's region
 * @s: a player
 * @to: (array fixed-size=3): where their client says they are
 *
 * Returns: whether that is to be believed: not a word from before they were
 *   put somewhere else (0.121)
 */
gboolean
craft_car_room_move_counts(
	CraftTickRegion *region,
	CraftSession    *s,
	const gdouble   *to
){
	if (s->put_ticks == 0)
		return TRUE;
	if (s->put_room != 0)
	{
		CraftVehicle *v = craft_mobile_grid_aboard(region, to);

		if (v == NULL || craft_vehicle_get_uid(v) != s->put_room)
			return FALSE;
	}
	else if (fabs(to[0] - s->pos[0]) + fabs(to[2] - s->pos[2]) > 1.2)
		return FALSE;
	s->put_ticks = 0;
	s->put_room = 0;
	return TRUE;
}

/**
 * craft_car_room_hold: (skip)
 * @region: the player's region
 * @s: a player
 *
 * Every tick: who was put into a car and has not said so yet goes along with
 * it (0.121).
 */
void
craft_car_room_hold(
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftVehicle *v;

	if (s->put_ticks == 0)
		return;
	s->put_ticks--;
	v = (s->put_room != 0) ? craft_car_room_find(region, s->put_room) : NULL;
	if (v != NULL)
	{
		pose_now(v);
		lrg_voxel_grid_to_world(((CraftCamper *)craft_vehicle_get_camper(v))->grid, s->put_at, s->pos);
		s->fall_peak = s->pos[1];
	}
	if (s->put_ticks == 0)
		s->put_room = 0;
}

/**
 * craft_car_room_note: (skip)
 * @self: the server, its regions at rest
 * @s: a player about to be saved
 *
 * Notes the car of a train they are in, and where in it: of a seat the
 * nearest room of that train.  A place in the world is no good for that: by
 * the time they are back the train is elsewhere, or coming along (0.121).
 */
void
craft_car_room_note(
	CraftServer  *self,
	CraftSession *s
){
	CraftVehicle *v = NULL;
	guint64 uid = 0;
	gdouble at[3];

	/* (they are on their way back into one: that stands) */
	if (s->aboard != 0 && s->aboard_wait > 0)
		return;
	s->aboard = 0;
	if (self->car_rooms == NULL || s->dead)
		return;
	if (s->train != 0)
	{
		if (craft_railway_nearest_room(self, s, &uid, at))
			v = g_hash_table_lookup(self->car_rooms, &uid);
	}
	else if (s->vehicle == 0 && s->region != NULL)
	{
		v = craft_mobile_grid_aboard(s->region, s->pos);
		uid = (v != NULL) ? craft_vehicle_get_uid(v) : 0;
		/* (a camper stays where it is parked) */
		if (uid == 0 || g_hash_table_lookup(self->car_rooms, &uid) != v)
			v = NULL;
		memcpy(at, s->pos, sizeof(at));
	}
	if (v == NULL)
		return;
	pose_now(v);
	lrg_voxel_grid_to_local(((CraftCamper *)craft_vehicle_get_camper(v))->grid, at, s->aboard_at);
	s->aboard = uid;
}

/**
 * craft_car_room_wake: (skip)
 * @self: the server
 * @s: a player come back from dying, put where their spawn is
 *
 * Whose bed is in a car of a train is taken to it the way somebody coming back
 * into the game is, and goes along with it until their client has heard.  They
 * were put where the bed was at that moment: a running train left them on the
 * track, before its own next car (0.128).
 */
void
craft_car_room_wake(
	CraftServer  *self,
	CraftSession *s
){
	if (!s->has_spawn || s->spawn_vehicle == 0 || self->car_rooms == NULL ||
	    !g_hash_table_contains(self->car_rooms, &s->spawn_vehicle))
		return;
	/* (woken somewhere else after all: on a ship, at the world's spawn) */
	if (fabs(s->pos[0] - s->spawn[0]) + fabs(s->pos[2] - s->spawn[2]) > 1.0)
		return;
	s->aboard = s->spawn_vehicle;
	s->aboard_at[0] = s->spawn_cell[0] + 0.5;
	s->aboard_at[1] = s->spawn_cell[1] + 0.6;
	s->aboard_at[2] = s->spawn_cell[2] + 0.5;
	/* (no second's grace for a seat: there is none to go back to) */
	s->aboard_wait = MAX(self->tick_rate, 1u);
}

/* puts whoever left the game in a car back into it, as soon as the car is
 * there; after ten seconds without it they stay where they are */
static void
bring_back(
	CraftServer *self
){
	GHashTableIter iter;
	gpointer value;

	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		CraftSession *s = value;
		CraftVehicle *v;
		gdouble at[3];

		if (s->aboard == 0 || s->aboard_wait == 0)
			continue;
		if (s->dead || s->train != 0 || s->vehicle != 0 || ++s->aboard_wait > 10 * MAX(self->tick_rate, 1u))
		{
			s->aboard = 0;
			s->aboard_wait = 0;
			continue;
		}
		/* (a second for their own seat, if the train still stands where they left) */
		if (s->aboard_wait < MAX(self->tick_rate, 1u))
			continue;
		v = g_hash_table_lookup(self->car_rooms, &s->aboard);
		if (v == NULL || craft_entity_is_removed(CRAFT_ENTITY(v)) || ((CraftCamper *)craft_vehicle_get_camper(v))->past_n == 0)
			continue;
		pose_now(v);
		lrg_voxel_grid_to_world(((CraftCamper *)craft_vehicle_get_camper(v))->grid, s->aboard_at, at);
		craft_car_room_put(self, s, v, at);
		s->aboard = 0;
		s->aboard_wait = 0;
	}
}

/**
 * craft_car_room_bed: (skip)
 * @self: the server
 * @s: a player respawning whose spawn is a train car's bed
 * @out: (out caller-allocates): where to put them
 *
 * Where the bed is now, wherever the train went: also in another region or
 * in none.  Which rooms there are and where changes only while the regions
 * rest, so any region's thread may read that much; what is in another
 * region's room is not looked at (the bed may have been taken out: the
 * player wakes in the car all the same).
 *
 * Returns: whether the car is still on a train
 */
gboolean
craft_car_room_bed(
	CraftServer  *self,
	CraftSession *s,
	gdouble      *out
){
	CraftVehicle *v = (self->car_rooms != NULL) ? g_hash_table_lookup(self->car_rooms, &s->spawn_vehicle) : NULL;
	g_autoptr(LrgVoxelGrid) like = NULL;
	CraftVehicleState st;
	gdouble l[3];

	if (v == NULL || craft_entity_is_removed(CRAFT_ENTITY(v)) || ((CraftCamper *)craft_vehicle_get_camper(v))->past_n == 0)
		return FALSE;
	/* a grid of its size to measure with: the room's own is its region's */
	like = craft_camper_table_build(self->camper_table, craft_vehicle_get_spec(v)->grid);
	if (like == NULL)
		return FALSE;
	craft_vehicle_get_state(v, &st);
	lrg_voxel_grid_set_pose(like, st.pos[0], st.pos[1] + craft_vehicle_get_spec(v)->grid_y, st.pos[2], st.yaw * G_PI / 180.0);
	l[0] = s->spawn_cell[0] + 0.5;
	l[1] = s->spawn_cell[1] + 0.6;
	l[2] = s->spawn_cell[2] + 0.5;
	lrg_voxel_grid_to_world(like, l, out);
	return TRUE;
}

/* ── planters ────────────────────────────────────────────────────────── */

/* one crop's stage */
static guint
stage_of(
	const CraftCrop *crop,
	guint16          state
){
	return MIN((guint)(state & 3u), crop->stages - 1);
}

/**
 * craft_car_room_grow: (skip)
 * @self: the server
 * @v: a car's room
 * @dt: seconds
 *
 * What stands in its planters grows, as fast as on good wet farmland at
 * its best season, drinking from the car's tank; none of it does when the
 * tank is dry.  Glass and lamps do for light, so it grows by night too.
 */
void
craft_car_room_grow(
	CraftServer  *self,
	CraftVehicle *v,
	gdouble       dt
){
	CraftCamper *c = craft_vehicle_get_camper(v);
	guint16 planter;
	guint sx;
	guint sy;
	guint sz;
	guint x;
	guint y;
	guint z;
	gdouble went;

	c->grown += dt;
	if (c->grown < 1.0 || self->crops == NULL)
		return;
	went = c->grown;
	c->grown = 0.0;
	planter = lrg_voxel_block_registry_lookup(self->registry, "car_planter");
	lrg_voxel_grid_get_size(c->grid, &sx, &sy, &sz);
	for (y = 2; y + 1 < sy; y++)
		for (z = 0; z < sz; z++)
			for (x = 0; x < sx; x++)
			{
				const CraftCrop *crop;
				guint16 state = 0;
				guint16 id;
				guint stage;

				if (lrg_voxel_grid_get_voxel(c->grid, (gint)x, (gint)y, (gint)z, NULL) != planter)
					continue;
				id = lrg_voxel_grid_get_voxel(c->grid, (gint)x, (gint)y + 1, (gint)z, &state);
				crop = craft_crop_table_for_block(self->crops, id);
				if (crop == NULL || c->water < CROP_WATER_MB)
					continue;
				stage = stage_of(crop, state);
				if (stage + 1 >= crop->stages || g_random_double() >= crop->chance * 1.5 * went / CROP_SECONDS)
					continue;
				c->water -= CROP_WATER_MB;
				lrg_voxel_grid_set_voxel(c->grid, (gint)x, (gint)y + 1, (gint)z, id, (guint16)(stage + 1));
			}
}

/* gives a player @n of an item, the rest at their feet */
static void
give(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	guint16          item,
	guint            n
){
	const CraftItemDef *def = craft_item_registry_get(self->items, item);

	while (def != NULL && n > 0)
	{
		CraftItemStack st = { item, (guint16)MIN(n, MAX(def->max_stack, 1)), 0, 0 };
		guint left;

		n -= st.count;
		left = craft_inventory_add(s->inventory, &st);
		if (left > 0)
		{
			st.count = (guint16)left;
			craft_region_spawn_item(self, region, s->pos, &st, NULL);
		}
		s->inv_dirty = TRUE;
	}
}

/**
 * craft_car_room_plant: (skip)
 * @self: the server
 * @s: a player
 * @c: the room (@s may change it)
 * @x: the planter's cell
 * @y: its height
 * @z: its depth
 *
 * Plants the seed held in a planter, in the cell above it.
 */
void
craft_car_room_plant(
	CraftServer  *self,
	CraftSession *s,
	CraftCamper  *c,
	gint          x,
	gint          y,
	gint          z
){
	const CraftItemStack *held = craft_inventory_get(s->inventory, s->selected);
	const CraftCrop *crop = (held != NULL && !craft_item_stack_is_empty(held) && self->crops != NULL)
	                        ? craft_crop_table_for_seed(self->crops, held->item) : NULL;

	if (crop == NULL)
	{
		craft_rail_tell(s, "A planter: use it with seeds. It is watered from the car's tank (%.0f L in it).", c->water / 1000.0);
		return;
	}
	if (!lrg_voxel_grid_contains(c->grid, x, y + 1, z) ||
	    lrg_voxel_grid_get_voxel(c->grid, x, y + 1, z, NULL) != LRG_VOXEL_AIR)
	{
		craft_rail_tell(s, "Something is on it already.");
		return;
	}
	lrg_voxel_grid_set_voxel(c->grid, x, y + 1, z, crop->block, 0);
	if (s->mode == CRAFT_GAME_MODE_SURVIVAL)
	{
		CraftItemStack left = *held;

		left.count--;
		craft_inventory_set(s->inventory, s->selected, left.count > 0 ? &left : NULL);
		s->inv_dirty = TRUE;
	}
}

/**
 * craft_car_room_harvest: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player
 * @c: the room (@s may change it)
 * @x: a cell
 * @y: its height
 * @z: its depth
 *
 * Takes the crop in a cell: what it gives ripe, or its seed.  One that
 * bears again stays, back at the stage it regrows from.
 *
 * Returns: whether the cell held a crop
 */
gboolean
craft_car_room_harvest(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftCamper     *c,
	gint             x,
	gint             y,
	gint             z
){
	guint16 state = 0;
	guint16 id = lrg_voxel_grid_get_voxel(c->grid, x, y, z, &state);
	const CraftCrop *crop = (self->crops != NULL) ? craft_crop_table_for_block(self->crops, id) : NULL;
	gboolean ripe;
	guint i;

	if (crop == NULL)
		return FALSE;
	ripe = stage_of(crop, state) + 1 >= crop->stages;
	if (ripe && crop->regrow > 0)
		lrg_voxel_grid_set_voxel(c->grid, x, y, z, id, (guint16)crop->regrow);
	else
		lrg_voxel_grid_set_voxel(c->grid, x, y, z, LRG_VOXEL_AIR, 0);
	if (s->mode != CRAFT_GAME_MODE_SURVIVAL)
		return TRUE;
	for (i = 0; ripe && i < crop->n_ripe; i++)
		give(self, region, s, crop->ripe[i].item,
		     (guint)g_random_int_range(crop->ripe[i].min, (gint32)crop->ripe[i].max + 1));
	if (!ripe)
		give(self, region, s, (crop->unripe != CRAFT_ITEM_NONE) ? crop->unripe : crop->seed, 1);
	return TRUE;
}

/* ── off the track ───────────────────────────────────────────────────── */

/* what the fittings of a grid are as items: item → how many */
static GHashTable *
count_fittings(
	CraftServer  *self,
	LrgVoxelGrid *grid
){
	GHashTable *n = g_hash_table_new(g_direct_hash, g_direct_equal);
	guint sx;
	guint sy;
	guint sz;
	guint x;
	guint y;
	guint z;

	lrg_voxel_grid_get_size(grid, &sx, &sy, &sz);
	for (y = 0; y < sy; y++)
		for (z = 0; z < sz; z++)
			for (x = 0; x < sx; x++)
			{
				guint16 id = lrg_voxel_grid_get_voxel(grid, (gint)x, (gint)y, (gint)z, NULL);
				const CraftCrop *crop = (self->crops != NULL) ? craft_crop_table_for_block(self->crops, id) : NULL;
				guint16 shut;
				guint16 item;

				if (id == LRG_VOXEL_AIR || craft_camper_is_shell(self->registry, id))
					continue;
				/* 0.82: the top of something tall goes with its lower half */
				if (craft_parts_whole(self->parts, id) != id)
					continue;
				if (craft_camper_door_of(self->registry, id, &shut, NULL))
				{
					guint16 other;
					guint below = 0;

					/* a door of two cells is one: count every other cell of a
					 * stack of the same door */
					while (below < y &&
					       craft_camper_door_of(self->registry,
					                            lrg_voxel_grid_get_voxel(grid, (gint)x, (gint)(y - below) - 1, (gint)z, NULL),
					                            &other, NULL) &&
					       other == shut)
						below++;
					if (below % 2 == 1)
						continue;
					id = shut;
				}
				item = (crop != NULL) ? crop->seed : craft_item_registry_for_block(self->items, id);
				if (item != CRAFT_ITEM_NONE)
					g_hash_table_insert(n, GUINT_TO_POINTER(item),
					                    GUINT_TO_POINTER(GPOINTER_TO_UINT(g_hash_table_lookup(n, GUINT_TO_POINTER(item))) + 1));
			}
	return n;
}

/**
 * craft_car_room_take: (skip)
 * @self: the server
 * @region: the player's region
 * @s: the car's owner, picking it up
 * @uid: its room, 0: it has none yet
 *
 * Empties a car's room before the car becomes an item: what was built in
 * it comes out, and it must have all it was made with, or a car could be
 * stripped, picked up and set down whole again and again.
 *
 * The railway is locked.
 *
 * Returns: whether the car may be picked up (the player is told why not)
 */
gboolean
craft_car_room_take(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	guint64          uid
){
	CraftVehicle *v = NULL;
	CraftCamper *c;
	CraftBlockEntity *cargo;
	g_autoptr(LrgVoxelGrid) fresh = NULL;
	g_autoptr(GHashTable) has = NULL;
	g_autoptr(GHashTable) made = NULL;
	GHashTableIter iter;
	gpointer k;
	gpointer n;
	guint i;

	if (uid == 0)
		return TRUE;
	v = craft_car_room_find(region, uid);
	c = (v != NULL) ? craft_vehicle_get_camper(v) : NULL;
	if (c == NULL)
	{
		craft_rail_tell(s, "Get closer to it.");
		return FALSE;
	}
	/* Fix: CWE-862 -- the train's owner need not be the room's */
	if (!craft_mobile_grid_owner_may(v, s))
		return FALSE;
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *o = g_ptr_array_index(region->sessions, i);

		if (!o->dead && craft_mobile_grid_aboard(region, o->pos) == v)
		{
			craft_rail_tell(s, "Somebody is in it.");
			return FALSE;
		}
	}
	cargo = craft_vehicle_get_cargo(v);
	for (i = 0; cargo != NULL && i < craft_inventory_get_size(craft_block_entity_get_inventory(cargo)); i++)
		if (!craft_item_stack_is_empty(craft_inventory_get(craft_block_entity_get_inventory(cargo), i)))
		{
			craft_rail_tell(s, "Empty its cabinets first.");
			return FALSE;
		}
	fresh = craft_camper_table_build(self->camper_table, craft_vehicle_get_spec(v)->grid);
	if (fresh == NULL)
		return FALSE;
	has = count_fittings(self, c->grid);
	made = count_fittings(self, fresh);
	g_hash_table_iter_init(&iter, made);
	while (g_hash_table_iter_next(&iter, &k, &n))
	{
		guint want = GPOINTER_TO_UINT(n);
		guint got = GPOINTER_TO_UINT(g_hash_table_lookup(has, k));
		const CraftItemDef *def = craft_item_registry_get(self->items, (guint16)GPOINTER_TO_UINT(k));

		if (got < want && s->mode == CRAFT_GAME_MODE_SURVIVAL)
		{
			craft_rail_tell(s, "It misses %u of what it was made with: %s. Put that back first.", want - got,
			                def != NULL ? def->name : "?");
			return FALSE;
		}
	}
	g_hash_table_iter_init(&iter, has);
	while (g_hash_table_iter_next(&iter, &k, &n))
	{
		guint got = GPOINTER_TO_UINT(n);
		guint want = GPOINTER_TO_UINT(g_hash_table_lookup(made, k));

		if (got > want && s->mode == CRAFT_GAME_MODE_SURVIVAL)
			give(self, region, s, (guint16)GPOINTER_TO_UINT(k), got - want);
	}
	/* bare from here on: nothing in it can be taken twice before the
	 * global tick lets it go */
	craft_entity_remove(CRAFT_ENTITY(v));
	return TRUE;
}
