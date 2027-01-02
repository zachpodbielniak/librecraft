/* craft-vehicles.c - vehicles on the server: putting them down, riding,
 * the driver's moves checked, fuel, repairs, cargo, wrecks, and keeping
 * them in vehicles.yaml
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 *   put down   using a vehicle's item puts it on the block looked at (a
 *              boat on water, a minecart on rail), heading the way the
 *              player looks: empty, or full in creative.
 *   use        (INTERACT) sneaking: its cargo box opens; with its canister
 *              held: a bucket's worth of fuel (1000 mB) in, the empty
 *              canister back; with an iron ingot: a quarter of its health
 *              back; otherwise the player gets in (the driver's seat, or
 *              the passenger's of a two-seater).
 *   driving    the driver's client steps the shared physics and sends
 *              where the vehicle got to (VEHICLE_MOVE) each tick.  The
 *              server keeps a credit of distance per driver (what the
 *              top speed, on the best ground, earns each tick, saved up
 *              for two seconds at most; moves sent in the same tick do
 *              not earn another) and accepts a move only within it; the
 *              path between the two positions must be free of solid
 *              blocks (a thin wall is not skipped), the end must be in a
 *              loaded chunk, the vehicle may only climb as far as it
 *              drove (a step per block) and fall as fast as gravity;
 *              with an empty tank only the coast of an engine that cut
 *              out at top speed is left; fuel burns by the distance.
 *              Anything else is answered with MOUNT carrying where the
 *              server keeps it, and the client snaps back.  Riders sit in
 *              its seats: their own MOVEs only turn their heads.
 *   crashes    a driver reports the impacts its physics saw (a liar only
 *              spares its own vehicle); they hurt the vehicle and, past
 *              12 blocks a second, the riders; a motorcycle throws its
 *              rider past 14.
 *   wrecks     at no health a vehicle is gone: riders get out, cargo
 *              spills; broken by a player's hand it drops its item,
 *              wrecked any other way two iron ingots.
 *   trailers   (0.33) a trailer has no engine and no seats.  Used, it is
 *              hitched to the truck or ATV whose tow hitch is within
 *              HITCH_REACH of its coupler (back one up to its tongue), or
 *              unhitched; a hitched trailer is pulled along every move its
 *              tug's driver makes (craft_vehicle_tow(), the same step the
 *              driver's client draws), goes into the region its tug goes
 *              into, and comes unhitched when either is wrecked or parked.
 *              A light tower's lights switch with a sneaking use: its
 *              generator burns its diesel while they are on, and no
 *              monster spawns within LIGHT_TOWER_REACH of one that is lit.
 *   saving     every vehicle (in loaded areas and parked in unloaded
 *              ones) goes to vehicles.yaml with its fuel, health and cargo
 *              by item name; one whose area unloads is parked, not lost,
 *              and comes back when its area is loaded again.
 *
 * Everything here runs on the thread of the region that owns the vehicle
 * and its riders, but for loading, saving and parking: the global tick,
 * while the regions rest.
 */

#include "craft-server-private.h"

#include <math.h>
#include <string.h>
#include <yaml-glib.h>

#define USE_REACH        (5.0)
#define FILL_MB          (1000)
#define MOVE_SLACK       (1.3)     /* × the top speed's reach between moves */
#define MOVE_JITTER      (0.6)     /* blocks the credit starts with */
#define MAX_WINDOW_TICKS (40)      /* the credit saves up this many ticks at most */
#define CLIMB_START      (1.2)     /* blocks a driver may climb or drop right after getting in */
#define CLIMB_CAP        (6.0)     /* the most climb credit a drive can save up */
#define FALL_RATE        (52.0)    /* blocks per second a vehicle may fall (terminal speed 50) */
#define SWEEP_STEP       (0.25)    /* blocks between the boxes tried along a move */
#define MAX_SWEEP        (1024)    /* boxes tried along one move at most */
#define CRASH_COOLDOWN   (10)      /* ticks between two impacts taken from a driver */
#define MAX_CRASH        (50.0)    /* terminal speed: no impact is faster */
#define RIDER_HURT_FROM  (12.0)
#define THROWN_FROM      (14.0)
#define MAX_PARKED       (4096)
#define MAX_VEHICLES     (1024)    /* vehicles in one region */
#define HITCH_REACH      (2.5)     /* blocks between a coupler and a hitch that hitch */
#define LIGHT_TOWER_REACH (32.0)   /* blocks round a lit light tower where no monster spawns */

typedef struct
{
	gchar            *kind;
	CraftVehicleState st;
	gdouble           health;
	GArray           *cargo;    /* (element-type CraftItemStack) slots by index */
	guint64           uid;      /* its lasting id (0.34) */
	guint64           tug_uid;  /* a trailer's tug, by lasting id: hitched again when both are back */
	gboolean          lights;   /* a light tower's lights */
	CraftCamper      *camper;   /* (owned) (nullable) a camper's interior and systems (0.60) */
} Parked;

static void
parked_free(
	gpointer data
){
	Parked *p = data;

	g_free(p->kind);
	if (p->cargo != NULL)
		g_array_unref(p->cargo);
	craft_camper_free(p->camper);
	g_free(p);
}

/* ── setup ───────────────────────────────────────────────────────────── */

/**
 * craft_vehicles_init: (skip)
 * @self: the server
 * @error: return location for a #GError
 *
 * Reads data/vehicles.yaml and works out the ground table.
 *
 * Returns: whether the table loaded
 */
gboolean
craft_vehicles_init(
	CraftServer  *self,
	GError      **error
){
	self->vehicle_table = craft_vehicle_table_load(NULL, error);
	if (self->vehicle_table == NULL)
		return FALSE;
	self->vehicle_ground = craft_vehicle_ground_new(self->registry);
	self->parked = g_ptr_array_new_with_free_func(parked_free);
	craft_car_rooms_init(self);
	/* 0.60: camper interiors; a camper whose layout is missing is refused here */
	self->camper_table = craft_camper_table_load(NULL, self->registry, error);
	if (self->camper_table == NULL)
		return FALSE;
	{
		g_autoptr(GPtrArray) dirs = craft_server_mod_data_dirs(self, "car-rooms.yaml");
		guint i;

		for (i = 0; i < dirs->len; i++)
			if (!craft_camper_table_add_dir(self->camper_table, g_ptr_array_index(dirs, i), error) ||
			    !craft_vehicle_table_add_rooms(self->vehicle_table, g_ptr_array_index(dirs, i), error))
				return FALSE;
	}
	{
		guint i;

		for (i = 0; i < craft_vehicle_table_get_count(self->vehicle_table); i++)
		{
			const CraftVehicleSpec *spec = craft_vehicle_table_get(self->vehicle_table, i);

			if (spec->grid != NULL && !craft_camper_table_has(self->camper_table, spec->grid))
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "vehicles.yaml: %s's grid %s is not in campers.yaml",
				            spec->name, spec->grid);
				return FALSE;
			}
		}
	}
	return TRUE;
}

/**
 * craft_vehicles_clear: (skip)
 * @self: the server
 */
void
craft_vehicles_clear(
	CraftServer *self
){
	g_clear_pointer(&self->parked, g_ptr_array_unref);
	craft_car_rooms_clear(self);
	g_clear_pointer(&self->vehicle_ground, craft_vehicle_ground_free);
	g_clear_pointer(&self->vehicle_table, craft_vehicle_table_free);
	g_clear_pointer(&self->camper_table, craft_camper_table_free);
}

/**
 * craft_entity_tick_vehicle_ground: (skip)
 * @ctx: a tick context
 *
 * Returns: (transfer none) (nullable): the server's ground table
 */
CraftVehicleGround *
craft_entity_tick_vehicle_ground(
	CraftEntityTick *ctx
){
	return (ctx != NULL && ctx->server != NULL) ? ctx->server->vehicle_ground : NULL;
}

/* ── helpers ─────────────────────────────────────────────────────────── */

static CraftVehicle *
vehicle_in(
	CraftTickRegion *region,
	guint            id
){
	CraftEntity *e = (id != 0) ? craft_region_find_entity(region, id) : NULL;

	return (e != NULL && CRAFT_IS_VEHICLE(e) && !craft_entity_is_removed(e)) ? CRAFT_VEHICLE(e) : NULL;
}

static CraftSession *
session_in(
	CraftTickRegion *region,
	guint            id
){
	guint i;

	for (i = 0; id != 0 && i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (s->id == id)
			return s;
	}
	return NULL;
}

/* count_vehicles: how many live vehicles a region ticks */
static guint
count_vehicles(
	CraftTickRegion *region
){
	guint n = 0;
	guint i;

	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);

		/* 0.74: not train cars: the railway has its own limits */
		if (CRAFT_IS_VEHICLE(e) && !craft_entity_is_removed(e) &&
		    craft_vehicle_get_spec(CRAFT_VEHICLE(e))->car_room == CRAFT_CAR_ROOM_NONE)
			n++;
	}
	return n;
}

/* rider_of: the session in @seat of @v, but only when it agrees that it
 * rides there; a seat held by anyone else (gone, in another region, or in
 * another vehicle) is emptied.
 *
 * Fix: CWE-664 / CWE-362 (dangling session ids) — a seat keeping the id of
 * a session that left or went to another vehicle or region would keep
 * dragging that player to the seat (seat_riders), hold the seat for ever,
 * or hurt/throw the wrong player; the seat must be confirmed by the
 * rider's own record every time it is used */
static CraftSession *
rider_of(
	CraftTickRegion *region,
	CraftVehicle    *v,
	guint            seat
){
	guint id = craft_vehicle_get_rider(v, seat);
	CraftSession *r;

	if (id == 0)
		return NULL;
	r = session_in(region, id);
	if (r == NULL || r->vehicle != craft_entity_get_id(CRAFT_ENTITY(v)) || r->seat != seat)
	{
		craft_vehicle_set_rider(v, seat, 0);
		return NULL;
	}
	return r;
}

static void
say(
	CraftSession *s,
	const gchar  *text
){
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", text));
}

/* sayf: say() with a format */
static void G_GNUC_PRINTF(2, 3)
sayf(
	CraftSession *s,
	const gchar  *format,
	...
){
	g_autofree gchar *text = NULL;
	va_list ap;

	va_start(ap, format);
	text = g_strdup_vprintf(format, ap);
	va_end(ap);
	say(s, text);
}

/* send_mount: where the server keeps the rider's vehicle (0: on foot) */
static void
send_mount(
	CraftSession *s,
	CraftVehicle *v
){
	CraftVehicleState st;

	if (v == NULL)
	{
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_MOUNT, "(ubdddd)", 0, FALSE, s->pos[0], s->pos[1],
		                                              s->pos[2], s->yaw));
		return;
	}
	craft_vehicle_get_state(v, &st);
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_MOUNT, "(ubdddd)", craft_entity_get_id(CRAFT_ENTITY(v)),
	                                              s->seat == 0, st.pos[0], st.pos[1], st.pos[2], st.yaw));
}

static void
send_state(
	CraftSession *s,
	CraftVehicle *v
){
	const CraftVehicleSpec *spec = craft_vehicle_get_spec(v);

	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_STATE, "(udddd)", craft_entity_get_id(CRAFT_ENTITY(v)),
	                                              craft_vehicle_get_fuel(v), (gdouble)spec->tank,
	                                              craft_entity_get_health(CRAFT_ENTITY(v)), spec->health));
}

/* box_clear: nothing solid in the vehicle's box at @p, shrunk by @inset
 * on each side and @vinset at the base and the top (a hair: resting on a
 * floor or against a wall is no overlap; the boxes tried along a move are
 * shrunk more, see path_clear) */
static gboolean
box_clear(
	CraftServer            *self,
	CraftTickRegion        *region,
	const CraftVehicleSpec *spec,
	const gdouble          *p,
	gdouble                 inset,
	gdouble                 vinset
){
	CraftVehicleProbeData pd = { self->vehicle_ground, region->world };
	gdouble hi = MIN(inset, spec->half_width - 0.01);
	gdouble vi = MIN(vinset, spec->height * 0.5 - 0.01);
	gint x0 = (gint)floor(p[0] - spec->half_width + hi);
	gint x1 = (gint)floor(p[0] + spec->half_width - hi);
	gint y0 = (gint)floor(p[1] + vi);
	gint y1 = (gint)floor(p[1] + spec->height - vi);
	gint z0 = (gint)floor(p[2] - spec->half_width + hi);
	gint z1 = (gint)floor(p[2] + spec->half_width - hi);
	gint x;
	gint y;
	gint z;

	for (y = y0; y <= y1; y++)
		for (z = z0; z <= z1; z++)
			for (x = x0; x <= x1; x++)
			{
				CraftVehicleCell c;

				craft_vehicle_ground_probe(x, y, z, &c, &pd);
				if (c.solid)
					return FALSE;
			}
	return TRUE;
}

/* over_water: a hovering vehicle at @p has water under it, which it rides on (0.91) */
static gboolean
over_water(
	CraftServer            *self,
	CraftTickRegion        *region,
	const CraftVehicleSpec *spec,
	const gdouble          *p
){
	CraftVehicleProbeData pd = { self->vehicle_ground, region->world };
	gint k;

	for (k = 0; spec->hover && k < 9; k++)
	{
		CraftVehicleCell c;

		craft_vehicle_ground_probe((gint)floor(p[0] + (k % 3 - 1) * spec->half_width), (gint)floor(p[1] - 0.15),
		                           (gint)floor(p[2] + (k / 3 - 1) * spec->half_width), &c, &pd);
		if (c.water)
			return TRUE;
	}
	return FALSE;
}

/* standing_level: how far down a vehicle at @from comes to stand on something
 * with its own box; @otherwise when that is nowhere in the world that is loaded */
static gdouble
standing_level(
	CraftServer            *self,
	CraftTickRegion        *region,
	const CraftVehicleSpec *spec,
	const gdouble          *from,
	gdouble                 otherwise
){
	gdouble p[3] = { from[0], floor(from[1]), from[2] };

	for (; p[1] > self->level->min_y; p[1] -= 1.0)
	{
		gdouble below[3] = { p[0], p[1] - 0.15, p[2] };

		if (!lrg_voxel_world_has_chunk(region->world, (gint)floor(p[0]) >> CRAFT_CHUNK_SHIFT, (gint)floor(below[1]) >> CRAFT_CHUNK_SHIFT,
		                               (gint)floor(p[2]) >> CRAFT_CHUNK_SHIFT))
			break;
		if (!box_clear(self, region, spec, below, 0.05, 0.05) || over_water(self, region, spec, p))
			return p[1];
	}
	return otherwise;
}

/* leg_clear: the boxes along the straight line @a to @b are free */
static gboolean
leg_clear(
	CraftServer            *self,
	CraftTickRegion        *region,
	const CraftVehicleSpec *spec,
	const gdouble          *a,
	const gdouble          *b
){
	gdouble len = sqrt((b[0] - a[0]) * (b[0] - a[0]) + (b[1] - a[1]) * (b[1] - a[1]) + (b[2] - a[2]) * (b[2] - a[2]));
	guint n = (guint)MIN(ceil(len / SWEEP_STEP), (gdouble)MAX_SWEEP);
	guint k;

	for (k = 1; k <= n; k++)
	{
		gdouble f = (gdouble)k / (gdouble)n;
		gdouble p[3];

		p[0] = a[0] + (b[0] - a[0]) * f;
		p[1] = a[1] + (b[1] - a[1]) * f;
		p[2] = a[2] + (b[2] - a[2]) * f;
		/* half the width, so a wheel brushing a wall on a bend is no hit, but
		 * any block in the way of the middle (a wall of one block) is */
		if (!box_clear(self, region, spec, p, spec->half_width * 0.5, 0.15))
			return FALSE;
	}
	return TRUE;
}

/* path_clear: the vehicle can get from @a to @b: up first and then across
 * when it climbs (the physics steps up onto a block as it meets it), across
 * first and then down when it drops (gravity acts after the move).
 *
 * Fix: CWE-367 / CWE-840 (moving through walls) — only the end of a move
 * was tested, so a driver could jump any distance its credit allowed
 * through a wall, a mountain or a floor: the way there is tried too */
static gboolean
path_clear(
	CraftServer            *self,
	CraftTickRegion        *region,
	const CraftVehicleSpec *spec,
	const gdouble          *a,
	const gdouble          *b
){
	gdouble mid[3];

	mid[0] = (b[1] > a[1]) ? a[0] : b[0];
	mid[1] = (b[1] > a[1]) ? b[1] : a[1];
	mid[2] = (b[1] > a[1]) ? a[2] : b[2];
	return leg_clear(self, region, spec, a, mid) && leg_clear(self, region, spec, mid, b);
}

/* seat the riders of @v where its seats are now */
static void
seat_riders(
	CraftTickRegion *region,
	CraftVehicle    *v
){
	CraftVehicleState st;
	guint seat;

	craft_vehicle_get_state(v, &st);
	for (seat = 0; seat < 2; seat++)
	{
		CraftSession *r = rider_of(region, v, seat);

		if (r == NULL)
			continue;
		craft_vehicle_seat(craft_vehicle_get_spec(v), &st, seat, r->pos);
		r->on_ground = TRUE;
		r->fall_peak = r->pos[1];
		r->moved = TRUE;
	}
}

/**
 * craft_vehicles_cab: (skip)
 * @region: the player's region
 * @s: a player
 * @out_warm: (out): whether its engine keeps it warm
 *
 * Returns: whether they sit in a vehicle's closed cab (0.97)
 */
gboolean
craft_vehicles_cab(
	CraftTickRegion *region,
	CraftSession    *s,
	gboolean        *out_warm
){
	CraftVehicle *v = (s->vehicle != 0) ? vehicle_in(region, s->vehicle) : NULL;

	*out_warm = FALSE;
	if (v == NULL || !craft_vehicle_get_spec(v)->heated)
		return FALSE;
	*out_warm = craft_vehicle_get_fuel(v) > 0.0;
	return TRUE;
}

/**
 * craft_vehicles_dismount: (skip)
 * @self: the server
 * @region: the rider's region
 * @s: a rider
 *
 * Gets the player out beside the vehicle (its right, its left, or on
 * top), on foot, and tells the client.
 */
void
craft_vehicles_dismount(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftVehicle *v;

	if (s->vehicle == 0)
		return;
	v = vehicle_in(region, s->vehicle);
	/* Fix: CWE-639 / CWE-664 — only the seat's own rider empties it (a stale record
	 * of the player must not throw out whoever sits there now, or move them) */
	if (v != NULL && craft_vehicle_get_rider(v, s->seat) != s->id)
		v = NULL;
	if (v != NULL)
	{
		const CraftVehicleSpec *spec = craft_vehicle_get_spec(v);
		CraftVehicleState st;
		gdouble yaw;
		gdouble side = spec->half_width + 0.6;
		gint k;

		craft_vehicle_set_rider(v, s->seat, 0);
		craft_vehicle_get_state(v, &st);
		if (s->seat == 0)
		{
			CraftVehicleFlight *f = craft_vehicle_flight(v);

			f->known = TRUE;
			f->air = s->vehicle_air;
			f->from = s->vehicle_air_from;
			f->left_at = g_get_monotonic_time();
			memcpy(f->credit, s->vehicle_credit, sizeof(f->credit));
		}
		/* (0.78) parked in a rented place: its load is looked after there */
		if (s->seat == 0 && craft_vehicle_get_camper(v) == NULL)
			craft_rent_note_vehicle(self, s->name, craft_vehicle_get_uid(v), st.pos[0], st.pos[2]);
		yaw = st.yaw * G_PI / 180.0;
		/* (0.97) in a room on wheels one gets up into the room */
		for (k = craft_mobile_grid_stand(self, v, s->seat, s->pos) ? 3 : 0; k < 3; k++)
		{
			gdouble p[3];
			gint bx;
			gint by;
			gint bz;

			p[0] = st.pos[0] + ((k == 0) ? -cos(yaw) * side : (k == 1) ? cos(yaw) * side : 0.0);
			p[1] = st.pos[1] + ((k == 2) ? spec->height : 0.0);
			p[2] = st.pos[2] + ((k == 0) ? sin(yaw) * side : (k == 1) ? -sin(yaw) * side : 0.0);
			bx = (gint)floor(p[0]);
			by = (gint)floor(p[1] + 0.05);
			bz = (gint)floor(p[2]);
			/* Fix: CWE-367 (placing a player in the unknown) — beside the vehicle may be
			 * a chunk this region has not got: air by default, so the player would
			 * stand in a chunk nobody owns; only a loaded, free spot will do (and
			 * the vehicle's own place, on top, is always loaded: it is validated) */
			if (k != 2 && !lrg_voxel_world_has_chunk(region->world, bx >> CRAFT_CHUNK_SHIFT, by >> CRAFT_CHUNK_SHIFT,
			                                          bz >> CRAFT_CHUNK_SHIFT))
				continue;
			if (k == 2 || (!lrg_voxel_block_registry_is_collidable(self->registry, lrg_voxel_world_get_voxel(region->world, bx, by, bz)) &&
			               !lrg_voxel_block_registry_is_collidable(self->registry,
			                                                      lrg_voxel_world_get_voxel(region->world, bx, by + 1, bz))))
			{
				memcpy(s->pos, p, sizeof(p));
				break;
			}
		}
	}
	s->vehicle = 0;
	s->seat = 0;
	s->fall_peak = s->pos[1];
	s->airborne = FALSE;
	s->moved = TRUE;
	send_mount(s, NULL);
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_TELEPORT, "(ddddd)", s->pos[0], s->pos[1], s->pos[2],
	                                              s->yaw, s->pitch));
}

/* ── wrecks ──────────────────────────────────────────────────────────── */

/**
 * craft_vehicles_destroyed: (skip)
 * @ctx: the tick context
 * @vehicle: a vehicle with no health left
 *
 * Gone: its riders get out, its cargo spills, and it leaves its item
 * (broken by a player) or two iron ingots (wrecked).
 */
void
craft_vehicles_destroyed(
	CraftEntityTick *ctx,
	CraftVehicle    *vehicle
){
	CraftServer *self;
	CraftTickRegion *region;
	CraftBlockEntity *cargo = craft_vehicle_get_cargo(vehicle);
	CraftItemStack drop = { 0, 0, 0, 0 };
	gdouble pos[3];
	guint seat;

	if (ctx == NULL || craft_entity_is_removed(CRAFT_ENTITY(vehicle)))
		return;
	self = ctx->server;
	region = ctx->region;
	craft_vehicles_unhitch(region, vehicle);
	for (seat = 0; seat < 2; seat++)
	{
		CraftSession *r = rider_of(region, vehicle, seat);

		if (r != NULL)
			craft_vehicles_dismount(self, region, r);
		craft_vehicle_set_rider(vehicle, seat, 0);
	}
	craft_entity_get_position(CRAFT_ENTITY(vehicle), pos);
	pos[1] += 0.5;
	if (cargo != NULL)
	{
		CraftInventory *inv = craft_block_entity_get_inventory(cargo);
		guint i;

		for (i = 0; i < craft_inventory_get_size(inv); i++)
		{
			const CraftItemStack *st = craft_inventory_get(inv, i);

			if (!craft_item_stack_is_empty(st))
			{
				craft_region_spawn_item(self, region, pos, st, NULL);
				/* Fix: CWE-672 / CWE-841 (item duplication) — what spilled is no longer in
				 * the box: a window opened on it the same tick, or any holder of the
				 * object, must not be able to take it a second time */
				craft_inventory_set(inv, i, NULL);
			}
		}
	}
	memset(&drop, 0, sizeof(drop));
	if (craft_vehicle_was_hit_by_player(vehicle))
	{
		drop.item = craft_item_registry_lookup(self->items, craft_vehicle_get_spec(vehicle)->name);
		drop.count = 1;
	}
	else
	{
		drop.item = craft_item_registry_lookup(self->items, "iron_ingot");
		drop.count = 2;
	}
	if (drop.item != CRAFT_ITEM_NONE)
		craft_region_spawn_item(self, region, pos, &drop, NULL);
	craft_entity_remove(CRAFT_ENTITY(vehicle));
}

/* ── trailers (0.33) ─────────────────────────────────────────────────── */

/**
 * craft_vehicles_unhitch: (skip)
 * @region: the region of the vehicle
 * @vehicle: a tug or a trailer
 *
 * Undoes its hitch, on both ends (a partner not in @region has its own end
 * undone when it notices: see pull_trailer and craft_vehicles_tug_present).
 */
void
craft_vehicles_unhitch(
	CraftTickRegion *region,
	CraftVehicle    *vehicle
){
	CraftVehicle *other;

	other = vehicle_in(region, craft_vehicle_get_towing(vehicle));
	if (other != NULL)
		craft_vehicle_set_towed_by(other, 0);
	other = vehicle_in(region, craft_vehicle_get_towed_by(vehicle));
	if (other != NULL)
		craft_vehicle_set_towing(other, 0);
	craft_vehicle_set_towing(vehicle, 0);
	craft_vehicle_set_towed_by(vehicle, 0);
	craft_vehicle_set_tug_uid(vehicle, 0);
}

/**
 * craft_vehicles_tug_present: (skip)
 * @ctx: a region's tick
 * @tug: a trailer's tug's id
 * @trailer: the trailer's id
 *
 * Returns: whether the vehicle @tug is in the region and still tows
 *   @trailer (a trailer whose tug is gone unhitches itself)
 */
gboolean
craft_vehicles_tug_present(
	CraftEntityTick *ctx,
	guint            tug,
	guint            trailer
){
	CraftVehicle *v = (ctx != NULL) ? vehicle_in(ctx->region, tug) : NULL;

	return v != NULL && craft_vehicle_get_towing(v) == trailer;
}

/* pull_trailer: a tug moved: its trailer follows (the step its driver's
 * client draws too); a trailer that is gone comes off the hitch */
static void
pull_trailer(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftVehicle    *tug
){
	CraftVehicle *trailer = vehicle_in(region, craft_vehicle_get_towing(tug));
	CraftVehicleProbeData pd = { self->vehicle_ground, region->world };
	CraftVehicleState ts;
	CraftVehicleState rs;

	if (craft_vehicle_get_towing(tug) == 0)
		return;
	if (trailer == NULL || craft_vehicle_get_towed_by(trailer) != craft_entity_get_id(CRAFT_ENTITY(tug)))
	{
		craft_vehicle_set_towing(tug, 0);
		return;
	}
	craft_vehicle_get_state(tug, &ts);
	craft_vehicle_get_state(trailer, &rs);
	craft_vehicle_tow(craft_vehicle_get_spec(tug), &ts, craft_vehicle_get_spec(trailer), &rs, craft_vehicle_ground_probe, &pd);
	craft_vehicle_set_state(trailer, &rs);
}

/* hitch_or_unhitch: a player used a trailer */
static void
hitch_or_unhitch(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftVehicle    *trailer
){
	const CraftVehicleSpec *spec = craft_vehicle_get_spec(trailer);
	CraftVehicleState rs;
	CraftVehicle *best = NULL;
	gdouble best_d = HITCH_REACH;
	gdouble coupler[3];
	guint i;

	/* hitched: off it comes, where it stands */
	if (craft_vehicle_get_towed_by(trailer) != 0)
	{
		craft_vehicles_unhitch(region, trailer);
		say(s, "Unhitched.");
		return;
	}

	/* the tug whose hitch is nearest its coupler, free, within reach */
	craft_vehicle_get_state(trailer, &rs);
	craft_vehicle_coupler_point(spec, &rs, coupler);
	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		const CraftVehicleSpec *ts;
		CraftVehicleState st;
		gdouble hitch[3];
		gdouble d;

		if (!CRAFT_IS_VEHICLE(e) || craft_entity_is_removed(e) || e == CRAFT_ENTITY(trailer))
			continue;
		ts = craft_vehicle_get_spec(CRAFT_VEHICLE(e));
		if (ts->tow <= 0.0 || ts->trailer || craft_vehicle_get_towing(CRAFT_VEHICLE(e)) != 0)
			continue;
		craft_vehicle_get_state(CRAFT_VEHICLE(e), &st);
		craft_vehicle_hitch_point(ts, &st, hitch);
		if (fabs(hitch[1] - coupler[1]) > 1.5)
			continue;
		d = sqrt((hitch[0] - coupler[0]) * (hitch[0] - coupler[0]) + (hitch[2] - coupler[2]) * (hitch[2] - coupler[2]));
		if (d < best_d)
		{
			best_d = d;
			best = CRAFT_VEHICLE(e);
		}
	}
	if (best == NULL)
	{
		say(s, "Back a truck or an ATV up to its tongue to hitch it.");
		return;
	}
	craft_vehicle_set_towing(best, craft_entity_get_id(CRAFT_ENTITY(trailer)));
	craft_vehicle_set_towed_by(trailer, craft_entity_get_id(CRAFT_ENTITY(best)));
	craft_vehicle_set_tug_uid(trailer, craft_vehicle_get_uid(best));
	/* the coupler drops onto the hitch */
	pull_trailer(self, region, best);
	sayf(s, "Hitched to the %s.", craft_vehicle_get_spec(best)->label);
}

/**
 * craft_vehicles_light_tower_near: (skip)
 * @region: a region
 * @x: a block X
 * @y: its Y
 * @z: its Z
 *
 * Returns: whether a lit light tower stands within LIGHT_TOWER_REACH of
 *   the block (no monster spawns there)
 */
gboolean
craft_vehicles_light_tower_near(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint i;

	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		gdouble p[3];
		gdouble dx;
		gdouble dz;

		if (!CRAFT_IS_VEHICLE(e) || craft_entity_is_removed(e) || !craft_vehicle_get_lights(CRAFT_VEHICLE(e)))
			continue;
		craft_entity_get_position(e, p);
		dx = p[0] - (x + 0.5);
		dz = p[2] - (z + 0.5);
		if (dx * dx + dz * dz <= LIGHT_TOWER_REACH * LIGHT_TOWER_REACH && fabs(p[1] - y) <= 16.0)
			return TRUE;
	}
	return FALSE;
}

/* ── putting one down ────────────────────────────────────────────────── */


/* ── jerry cans and siphoning (0.60) ─────────────────────────────────── */

/* A jerry can keeps its fuel in its stack's data: the mB in the low 24
 * bits, the fluid in bits 24-25 (1 gasoline, 2 diesel; 0: empty). */
#define JERRY_MB        (20000u)
#define JERRY_GASOLINE  (1u)
#define JERRY_DIESEL    (2u)

static guint
jerry_mb(
	guint32 data
){
	return MIN(data & 0xffffffu, JERRY_MB);
}

static guint
jerry_fluid(
	guint32 data
){
	return (jerry_mb(data) == 0) ? 0u : (data >> 24) & 3u;
}

static guint32
jerry_pack(
	guint mb,
	guint fluid
){
	return (mb == 0) ? 0u : ((guint32)(fluid & 3u) << 24) | MIN(mb, JERRY_MB);
}

static guint
fluid_code(
	const gchar *fluid
){
	return (g_strcmp0(fluid, "gasoline") == 0) ? JERRY_GASOLINE : (g_strcmp0(fluid, "diesel") == 0) ? JERRY_DIESEL : 0u;
}

/* Fix: CWE-841 / CWE-770 — the "dry" state bit lives in the block, and a
 * block can be broken and set down again (every block is an item) with a
 * fresh state: siphon, break, place, siphon again was endless fuel at a
 * place whose hash gives 6 litres. The places siphoned are kept here too
 * (this process, any region's thread: under a lock, and capped: a full
 * table refuses, it does not grow without bound) */
#define MAX_SIPHONED (65536)

static GMutex      siphoned_lock;
static GHashTable *siphoned = NULL;   /* (owned) gint64 keys (block key ^ seed) */

/**
 * craft_jerry_can_look: (skip)
 * @data: a jerry can's data
 * @mb: (out): how much is in it
 *
 * Returns: (transfer none) (nullable): the fluid, %NULL for an empty can (0.97)
 */
const gchar *
craft_jerry_can_look(
	guint32  data,
	guint   *mb
){
	guint fluid = jerry_fluid(data);

	*mb = jerry_mb(data);
	return (fluid == JERRY_GASOLINE) ? "gasoline" : (fluid == JERRY_DIESEL) ? "diesel" : NULL;
}

/**
 * craft_jerry_can_pack: (skip)
 * @mb: how much
 * @fluid: (nullable): of what
 *
 * Returns: the data of a can with that in it (0.97)
 */
guint32
craft_jerry_can_pack(
	guint        mb,
	const gchar *fluid
){
	return jerry_pack(mb, fluid_code(fluid));
}

/* hear: a sound (0.66) for the one player doing something to a vehicle */
static void
hear(
	CraftSession *s,
	const gchar  *name
){
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_SOUND, "(sdddd)", name, s->pos[0], s->pos[1] + 1.0,
	                                              s->pos[2], 1.0));
}

/* siphoned_take: marks @key siphoned; FALSE when it was already (or the table is full) */
static gboolean
siphoned_take(
	gint64 key
){
	gboolean fresh = FALSE;

	g_mutex_lock(&siphoned_lock);
	if (siphoned == NULL)
		siphoned = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	if (g_hash_table_size(siphoned) < MAX_SIPHONED && !g_hash_table_contains(siphoned, &key))
	{
		gint64 *k = g_new(gint64, 1);

		*k = key;
		g_hash_table_add(siphoned, k);
		fresh = TRUE;
	}
	g_mutex_unlock(&siphoned_lock);
	return fresh;
}

/* siphoned_has: whether @key was siphoned already */
static gboolean
siphoned_has(
	gint64 key
){
	gboolean has;

	g_mutex_lock(&siphoned_lock);
	has = siphoned != NULL && g_hash_table_contains(siphoned, &key);
	g_mutex_unlock(&siphoned_lock);
	return has;
}

/* siphon: a siphon hose at a wrecked car's body or trunk fills the first
 * jerry can that has room (gasoline only, once a block: state bit 15) */
static gboolean
siphon(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	gdouble yaw = s->yaw * G_PI / 180.0;
	gdouble pitch = s->pitch * G_PI / 180.0;
	gdouble eye[3] = { s->pos[0], s->pos[1] + 1.62, s->pos[2] };
	gdouble dir[3] = { -sin(yaw) * cos(pitch), sin(pitch), -cos(yaw) * cos(pitch) };
	guint16 red = lrg_voxel_block_registry_lookup(self->registry, "car_body_red");
	guint16 rust = lrg_voxel_block_registry_lookup(self->registry, "car_body_rust");
	guint16 trunk = lrg_voxel_block_registry_lookup(self->registry, "car_trunk");
	guint16 jerry = craft_item_registry_lookup(self->items, "jerry_can");
	gdouble t;

	for (t = 0.0; t <= USE_REACH; t += 0.05)
	{
		gint c[3] = { (gint)floor(eye[0] + dir[0] * t), (gint)floor(eye[1] + dir[1] * t), (gint)floor(eye[2] + dir[2] * t) };
		guint16 id;
		guint16 state;
		guint i;
		guint got;

		if (!lrg_voxel_world_has_chunk(region->world, c[0] >> CRAFT_CHUNK_SHIFT, c[1] >> CRAFT_CHUNK_SHIFT, c[2] >> CRAFT_CHUNK_SHIFT))
			return TRUE;
		id = lrg_voxel_world_get_voxel(region->world, c[0], c[1], c[2]);
		if (id == LRG_VOXEL_AIR)
			continue;
		/* (0.120) a wreck has one tank, whichever part the hose is put to */
		{
			guint left;
			gint wreck = craft_wrecks_siphon(self, region, c[0], c[1], c[2], 0, &left);

			if (wreck >= 0 && left == 0)
			{
				say(s, "This wreck's tank is dry.");
				return TRUE;
			}
			for (i = 0; wreck >= 0 && i < craft_inventory_get_size(s->inventory); i++)
			{
				const CraftItemStack *st = craft_inventory_get(s->inventory, i);
				CraftItemStack can;

				if (st == NULL || st->item != jerry || jerry == CRAFT_ITEM_NONE ||
				    (jerry_fluid(st->data) != 0 && jerry_fluid(st->data) != JERRY_GASOLINE) || JERRY_MB - jerry_mb(st->data) < 1000u)
					continue;
				can = *st;
				wreck = craft_wrecks_siphon(self, region, c[0], c[1], c[2], JERRY_MB - jerry_mb(st->data), &left);
				can.data = jerry_pack(jerry_mb(st->data) + (guint)MAX(wreck, 0), JERRY_GASOLINE);
				craft_inventory_set(s->inventory, i, &can);
				s->inv_dirty = TRUE;
				hear(s, "siphon");
				sayf(s, "You siphon %.0f L of gasoline (the can holds %.1f L). %s", MAX(wreck, 0) / 1000.0, jerry_mb(can.data) / 1000.0,
				     left > 0 ? "There is more in the tank." : "That was all of it.");
				return TRUE;
			}
			if (wreck >= 0)
			{
				say(s, "You need a jerry can with room in it.");
				return TRUE;
			}
		}
		if (id != red && id != rust && id != trunk)
		{
			say(s, "A siphon hose draws fuel from a wrecked car.");
			return TRUE;
		}
		state = lrg_voxel_world_get_state(region->world, c[0], c[1], c[2]);
		if ((state & 0x8000u) || siphoned_has(craft_block_key(c[0], c[1], c[2]) ^ (gint64)self->level->seed))
		{
			say(s, "This wreck's tank is dry.");
			return TRUE;
		}
		/* what is left in it: a hash of the place, 0 to 6 litres */
		got = (guint)((craft_block_key(c[0], c[1], c[2]) ^ (gint64)self->level->seed) & 0x7fffffff) % 7u * 1000u;
		for (i = 0; i < craft_inventory_get_size(s->inventory); i++)
		{
			const CraftItemStack *st = craft_inventory_get(s->inventory, i);
			CraftItemStack can;
			guint room;

			if (st == NULL || st->item != jerry || jerry == CRAFT_ITEM_NONE ||
			    (jerry_fluid(st->data) != 0 && jerry_fluid(st->data) != JERRY_GASOLINE) || jerry_mb(st->data) >= JERRY_MB)
				continue;
			if (!siphoned_take(craft_block_key(c[0], c[1], c[2]) ^ (gint64)self->level->seed))
			{
				say(s, "This wreck's tank is dry.");
				return TRUE;
			}
			lrg_voxel_world_set_voxel_full(region->world, c[0], c[1], c[2], id, (guint16)(state | 0x8000u));
			if (got == 0)
			{
				say(s, "The wreck's tank is empty.");
				return TRUE;
			}
			room = JERRY_MB - jerry_mb(st->data);
			can = *st;
			can.data = jerry_pack(jerry_mb(st->data) + MIN(room, got), JERRY_GASOLINE);
			craft_inventory_set(s->inventory, i, &can);
			s->inv_dirty = TRUE;
			hear(s, "siphon");
			sayf(s, "You siphon %.1f L of gasoline (the can holds %.1f L).", MIN(room, got) / 1000.0,
			     jerry_mb(can.data) / 1000.0);
			return TRUE;
		}
		say(s, "You need a jerry can with room in it.");
		return TRUE;
	}
	return TRUE;
}

/* jerry_into: a jerry can held at a vehicle pours its fuel in, or (sneaking)
 * draws its fuel out into the can */
static gboolean
jerry_into(
	CraftServer     *self,
	CraftSession    *s,
	CraftVehicle    *v,
	gboolean         sneak
){
	const CraftVehicleSpec *spec = craft_vehicle_get_spec(v);
	const CraftItemStack *held = craft_inventory_get(s->inventory, s->selected);
	guint fluid = fluid_code(spec->fluid);
	CraftItemStack can;
	guint mb;

	if (held == NULL || held->item != craft_item_registry_lookup(self->items, "jerry_can") || held->item == CRAFT_ITEM_NONE)
		return FALSE;
	if (spec->tank == 0 || fluid == 0)
	{
		say(s, "It has no tank a jerry can fits.");
		return TRUE;
	}
	can = *held;
	mb = jerry_mb(held->data);
	if (sneak)
	{
		guint take;

		if (mb > 0 && jerry_fluid(held->data) != fluid)
		{
			say(s, "The can holds another fuel.");
			return TRUE;
		}
		take = (guint)MIN((gdouble)(JERRY_MB - mb), floor(craft_vehicle_get_fuel(v)));
		if (take == 0)
		{
			say(s, (mb >= JERRY_MB) ? "The can is full." : "Its tank is empty.");
			return TRUE;
		}
		craft_vehicle_add_fuel(v, -(gdouble)take);
		can.data = jerry_pack(mb + take, fluid);
		sayf(s, "You draw %.1f L into the can.", take / 1000.0);
	}
	else
	{
		guint put;

		if (mb == 0)
		{
			say(s, "The can is empty: siphon a wreck, or sneak to draw from a tank.");
			return TRUE;
		}
		if (jerry_fluid(held->data) != fluid)
		{
			say(s, "That is the wrong fuel for it.");
			return TRUE;
		}
		put = (guint)MIN((gdouble)mb, floor(spec->tank - craft_vehicle_get_fuel(v)));
		if (put == 0)
		{
			say(s, "The tank is full.");
			return TRUE;
		}
		craft_vehicle_add_fuel(v, (gdouble)put);
		can.data = jerry_pack(mb - put, fluid);
		hear(s, "fuel_pour");
		sayf(s, "You pour %.1f L in.", put / 1000.0);
	}
	craft_inventory_set(s->inventory, s->selected, &can);
	s->inv_dirty = TRUE;
	return TRUE;
}

/**
 * craft_vehicles_use_item: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player using what they hold
 *
 * When they hold a vehicle: puts it down on the block they look at (a
 * boat on water, a minecart on rail), facing their way.
 *
 * Returns: whether the held item was a vehicle (the use is consumed)
 */
gboolean
craft_vehicles_use_item(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	const CraftItemStack *held = craft_inventory_get(s->inventory, s->selected);
	const CraftItemDef *def = (held != NULL && !craft_item_stack_is_empty(held)) ? craft_item_registry_get(self->items, held->item) : NULL;
	const CraftVehicleSpec *spec = (def != NULL && self->vehicle_table != NULL) ? craft_vehicle_table_lookup(self->vehicle_table, def->name) : NULL;
	gdouble yaw;
	gdouble pitch;
	gdouble eye[3];
	gdouble dir[3];
	gdouble t;

	/* 0.60: a siphon hose at a wreck */
	if (def != NULL && g_strcmp0(def->name, "siphon_hose") == 0 && !s->dead && s->mode != CRAFT_GAME_MODE_SPECTATOR)
		return siphon(self, region, s);
	/* 0.74: a livable car goes on the track (craft_railway_use_item) */
	if (spec == NULL || spec->car_room != CRAFT_CAR_ROOM_NONE)
		return FALSE;
	if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR || s->vehicle != 0)
		return TRUE;
	yaw = s->yaw * G_PI / 180.0;
	pitch = s->pitch * G_PI / 180.0;
	eye[0] = s->pos[0];
	eye[1] = s->pos[1] + 1.62;
	eye[2] = s->pos[2];
	dir[0] = -sin(yaw) * cos(pitch);
	dir[1] = sin(pitch);
	dir[2] = -cos(yaw) * cos(pitch);
	for (t = 0.0; t <= USE_REACH; t += 0.05)
	{
		gint c[3] = { (gint)floor(eye[0] + dir[0] * t), (gint)floor(eye[1] + dir[1] * t), (gint)floor(eye[2] + dir[2] * t) };
		CraftVehicleCell cell;
		CraftVehicleProbeData pd = { self->vehicle_ground, region->world };
		CraftVehicleState st;
		g_autoptr(CraftVehicle) v = NULL;

		if (!lrg_voxel_world_has_chunk(region->world, c[0] >> CRAFT_CHUNK_SHIFT, c[1] >> CRAFT_CHUNK_SHIFT, c[2] >> CRAFT_CHUNK_SHIFT))
			return TRUE;
		craft_vehicle_ground_probe(c[0], c[1], c[2], &cell, &pd);
		if (!cell.solid && !(cell.water && spec->mode == CRAFT_VEHICLE_WATER))
			continue;
		/* boats go on water, carts on rails, the rest on anything solid */
		if ((spec->mode == CRAFT_VEHICLE_RAIL && !cell.rail) || (spec->mode == CRAFT_VEHICLE_WATER && !cell.water && !cell.solid))
		{
			say(s, (spec->mode == CRAFT_VEHICLE_RAIL) ? "A minecart goes on a rail." : "Put it down on water or the ground.");
			return TRUE;
		}
		/* Fix: CWE-863 - a vehicle (a light tower, a cart on someone's rail) is not set down
		 * in a claim its player may not build in */
		if (!craft_claims_check(self, s, c[0], c[1], c[2], CRAFT_CLAIM_ACTION_BUILD))
			return TRUE;
		memset(&st, 0, sizeof(st));
		st.pos[0] = c[0] + 0.5;
		st.pos[1] = cell.water ? c[1] + cell.surface - 0.25 : c[1] + 1.0;
		st.pos[2] = c[2] + 0.5;
		/* a quarter turn of the player's heading for carts, the heading for the rest */
		st.yaw = (spec->mode == CRAFT_VEHICLE_RAIL) ? lrint(s->yaw / 90.0) * 90.0 : s->yaw;
		st.on_ground = !cell.water;
		st.fuel = (s->mode == CRAFT_GAME_MODE_CREATIVE) ? spec->tank : 0.0;
		if (!box_clear(self, region, spec, st.pos, 0.05, 0.05))
		{
			say(s, "There is no room for it there.");
			return TRUE;
		}
		/* Fix: CWE-770 (allocation without limits) — the cap counted every entity of the
		 * region (items and mobs too), so it neither bounded the vehicles nor let
		 * a full region of drops be told apart from one full of vehicles: count
		 * the vehicles, and refuse the item (kept in the hand) at the limit */
		if (count_vehicles(region) >= MAX_VEHICLES)
		{
			say(s, "There are too many vehicles here.");
			return TRUE;
		}
		v = craft_vehicle_new(spec, self->items);
		craft_vehicle_set_state(v, &st);
		/* 0.60: a camper's interior, fitted out by whoever set it down */
		craft_mobile_grid_attach(self, v, s->name);
		craft_region_spawn(self, region, CRAFT_ENTITY(v));
		if (s->mode == CRAFT_GAME_MODE_SURVIVAL)
		{
			CraftItemStack left = *held;

			left.count--;
			craft_inventory_set(s->inventory, s->selected, left.count > 0 ? &left : NULL);
			s->inv_dirty = TRUE;
		}
		return TRUE;
	}
	return TRUE;
}

/* ── using one ───────────────────────────────────────────────────────── */

/* "diesel_canister": diesel */
static const gchar *
fuel_word(
	const gchar *canister
){
	static const struct { const gchar *item; const gchar *word; } fuels[] = {
		{ "gasoline_canister", "gasoline" }, { "diesel_canister", "diesel" }, { "ethanol_canister", "ethanol" }, { "biodiesel_canister", "biodiesel" },
		{ "kerosene_canister", "kerosene" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(fuels); i++)
		if (g_strcmp0(fuels[i].item, canister) == 0)
			return fuels[i].word;
	return "that";
}

/**
 * craft_vehicles_interact: (skip)
 * @self: the server
 * @region: the player's region
 * @s: the player
 * @id: the vehicle's entity id
 * @sneak: the player sneaks (opens its cargo box)
 *
 * Fuel in, a repair, the cargo box, or getting in (see the top of the
 * file).
 */
void
craft_vehicles_interact(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	guint            id,
	gboolean         sneak
){
	CraftVehicle *v = vehicle_in(region, id);
	const CraftVehicleSpec *spec;
	const CraftItemStack *held;
	const CraftItemDef *def;
	gdouble pos[3];
	gdouble d;

	/* (0.97: at its own wheel one may pour fuel in, and no more) */
	if (v == NULL || s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR || (s->vehicle != 0 && (s->vehicle != id || s->seat != 0 || sneak)))
		return;
	if (s->vehicle != 0)
	{
		const CraftItemStack *in_hand = craft_inventory_get(s->inventory, s->selected);
		const CraftItemDef *what = craft_item_stack_is_empty(in_hand) ? NULL : craft_item_registry_get(self->items, in_hand->item);

		if (what == NULL || !g_str_has_suffix(what->name, "_canister"))
			return;
	}
	spec = craft_vehicle_get_spec(v);
	craft_entity_get_position(CRAFT_ENTITY(v), pos);
	d = sqrt((pos[0] - s->pos[0]) * (pos[0] - s->pos[0]) + (pos[1] - s->pos[1]) * (pos[1] - s->pos[1]) +
	         (pos[2] - s->pos[2]) * (pos[2] - s->pos[2]));
	if (d > USE_REACH + spec->half_width)
		return;
	held = craft_inventory_get(s->inventory, s->selected);
	def = (held != NULL && !craft_item_stack_is_empty(held)) ? craft_item_registry_get(self->items, held->item) : NULL;

	/* 0.62: a locked camper is its owner's and the trusted's to hitch, fuel,
	 * mend or open (a client may name it in INTERACT, not only through its walls) */
	if (!craft_mobile_grid_may_touch(v, s))
	{
		say(s, "That camper is locked.");
		return;
	}
	/* Fix: CWE-862 -- its cabinets and its fuel are its owner's even when it is
	 * not locked: RV_USE asks the same, but a client may send INTERACT */
	if (sneak && !craft_mobile_grid_owner_may(v, s))
		return;
	/* 0. a jerry can (0.60): pour it in, or sneaking, draw fuel out */
	if (jerry_into(self, s, v, sneak))
	{
		send_state(s, v);
		return;
	}
	/* 1. sneaking: its cargo box, whatever is held */
	if (sneak)
	{
		/* a light tower (0.33): its lights, and its generator with them */
		if (craft_vehicle_get_cargo(v) == NULL && spec->floodlights > 0)
		{
			gboolean on = !craft_vehicle_get_lights(v);

			craft_vehicle_set_lights(v, on);
			if (on && !craft_vehicle_get_lights(v))
				say(s, "Its generator has no diesel: fill it with a diesel canister.");
			else if (on)
				sayf(s, "Lights on (%.0f mB of diesel, about %.0f minutes).", craft_vehicle_get_fuel(v),
				     spec->idle_burn > 0.0 ? craft_vehicle_get_fuel(v) / spec->idle_burn / 60.0 : 0.0);
			else
				say(s, "Lights off.");
			return;
		}
		if (craft_vehicle_get_cargo(v) == NULL)
		{
			say(s, "It has no cargo box.");
			return;
		}
		craft_vehicles_open_cargo(self, region, s, v);
		return;
	}
	/* 2. its fuel's canister: a bucket's worth in (0.42: a gasoline engine
	 * runs on ethanol too, a diesel on biodiesel) */
	if (def != NULL && spec->fuel != NULL &&
	    (g_strcmp0(def->name, spec->fuel) == 0 ||
	     (g_strcmp0(spec->fuel, "gasoline_canister") == 0 && g_strcmp0(def->name, "ethanol_canister") == 0) ||
	     (g_strcmp0(spec->fuel, "diesel_canister") == 0 && g_strcmp0(def->name, "biodiesel_canister") == 0)))
	{
		CraftItemStack empty = { craft_item_registry_lookup(self->items, "canister"), 1, 0, 0 };
		CraftItemStack left = *held;

		if (craft_vehicle_get_fuel(v) + FILL_MB > spec->tank)
		{
			say(s, "The tank is full.");
			return;
		}
		craft_vehicle_add_fuel(v, FILL_MB);
		craft_guide_event(self, s, CRAFT_GUIDE_GOAL_FUEL, spec->name, 1);
		hear(s, "fuel_pour");
		if (s->mode == CRAFT_GAME_MODE_SURVIVAL)
		{
			left.count--;
			craft_inventory_set(s->inventory, s->selected, left.count > 0 ? &left : NULL);
			/* Fix: CWE-682 — craft_inventory_add() returns what did not fit: the
			 * empty canister was dropped as well when it did fit (a duplicate) */
			if (empty.item != CRAFT_ITEM_NONE && craft_inventory_add(s->inventory, &empty) > 0)
				craft_region_spawn_item(self, region, s->pos, &empty, NULL);
			s->inv_dirty = TRUE;
		}
		send_state(s, v);
		return;
	}
	/* (0.97) the wrong fuel is said, not answered by getting in */
	if (def != NULL && spec->fuel != NULL && g_str_has_suffix(def->name, "_canister"))
	{
		sayf(s, "%s: it runs on %s, not on %s.", spec->label, fuel_word(spec->fuel), fuel_word(def->name));
		return;
	}
	/* 0.74: a train car: the rest (seats, couplings) is the railway's */
	if (spec->car_room != CRAFT_CAR_ROOM_NONE)
		return;
	/* 3. an iron ingot: a quarter of its health back */
	if (def != NULL && g_strcmp0(def->name, "iron_ingot") == 0 && craft_entity_get_health(CRAFT_ENTITY(v)) < spec->health)
	{
		CraftItemStack left = *held;

		craft_entity_set_health(CRAFT_ENTITY(v), MIN(spec->health, craft_entity_get_health(CRAFT_ENTITY(v)) + spec->health / 4.0));
		if (s->mode == CRAFT_GAME_MODE_SURVIVAL)
		{
			left.count--;
			craft_inventory_set(s->inventory, s->selected, left.count > 0 ? &left : NULL);
			s->inv_dirty = TRUE;
		}
		send_state(s, v);
		return;
	}
	/* 4. a trailer (0.33): hitched to the tug backed up to it, or unhitched */
	if (spec->trailer)
	{
		hitch_or_unhitch(self, region, s, v);
		return;
	}
	/* 5. in: the driver's seat, or the passenger's (a seat counts as taken only
	 * when its rider agrees: see rider_of) */
	if (rider_of(region, v, 0) == NULL)
		s->seat = 0;
	else if (spec->seats > 1 && rider_of(region, v, 1) == NULL)
		s->seat = 1;
	else
	{
		say(s, "There is no room in it.");
		return;
	}
	craft_vehicles_mount(self, region, s, v, s->seat);
	if (s->vehicle != 0 && s->seat == 0 && spec->fuel != NULL && spec->tank > 0.0 && craft_vehicle_get_fuel(v) <= 0.0)
		sayf(s, "The tank is empty. It runs on %s: hold a canister of it and press use.", fuel_word(spec->fuel));
}


/**
 * craft_vehicles_open_cargo: (skip)
 * @self: the server
 * @region: the player's region
 * @s: the player
 * @v: a vehicle with a cargo box
 *
 * Opens its cargo box's window (0.60: also a camper's cabinets and fridge).
 */
void
craft_vehicles_open_cargo(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftVehicle    *v
){
	gdouble pos[3];

	if (craft_vehicle_get_cargo(v) == NULL)
	{
		say(s, "It has no cargo box.");
		return;
	}
	craft_entity_get_position(CRAFT_ENTITY(v), pos);
	if (craft_vehicle_get_camper(v) == NULL)
		craft_rent_note_vehicle(self, s->name, craft_vehicle_get_uid(v), pos[0], pos[2]);
	s->container_open = TRUE;
	s->container_vehicle = craft_entity_get_id(CRAFT_ENTITY(v));
	s->container[0] = (gint)floor(pos[0]);
	s->container[1] = (gint)floor(pos[1]);
	s->container[2] = (gint)floor(pos[2]);
	craft_player_send_container(self, region, s);
}

/**
 * craft_vehicles_mount: (skip)
 * @self: the server
 * @region: the player's region
 * @s: the player, on foot
 * @v: a vehicle
 * @seat: 0 (driving) or 1
 *
 * Puts the player in a seat (0.60: the motorhome's cab seats call this);
 * a seat someone holds already is refused.
 */
void
craft_vehicles_mount(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftVehicle    *v,
	guint            seat
){
	const CraftVehicleSpec *spec = craft_vehicle_get_spec(v);
	guint id = craft_entity_get_id(CRAFT_ENTITY(v));

	(void)self;
	/* Fix: CWE-20 — a trailer has no seat: /ride (or any other caller) must
	 * not seat a player in one */
	if (spec->trailer || spec->car_room != CRAFT_CAR_ROOM_NONE)
		return;
	if (s->vehicle != 0 || s->dead || seat >= MAX(spec->seats, 1u) || rider_of(region, v, seat) != NULL)
	{
		if (s->vehicle == 0 && !s->dead)
			say(s, "That seat is taken.");
		return;
	}
	s->seat = seat;
	craft_vehicle_set_rider(v, s->seat, s->id);
	s->vehicle = id;
	/* Fix: CWE-770 / CWE-840 — the move credits start small: a driver earns what
	 * the vehicle can cover from now on, not what it could have covered
	 * while the player was somewhere else; a tank that is empty has no
	 * coast to roll */
	s->vehicle_tick = region->ticks;
	s->vehicle_credit[0] = MOVE_JITTER;
	s->vehicle_credit[1] = CLIMB_START;
	/* Fix: CWE-840 - getting out and in again is no second start in the air:
	 * where it stands, the first move finds that */
	{
		const CraftVehicleFlight *f = craft_vehicle_flight(v);
		CraftVehicleState now;

		craft_vehicle_get_state(v, &now);
		s->vehicle_air = f->known ? MAX(f->air, 1.5) : 1.5;
		/* (where it began to fall counts only while it does) */
		s->vehicle_air_from = (f->known && f->air > 0.0) ? MAX(f->from, now.pos[1]) : now.pos[1];
	}
	s->vehicle_credit[2] = CLIMB_START;
	/* Fix: CWE-770 - out and in again at once is no new start: what was used up is */
	{
		const CraftVehicleFlight *f = craft_vehicle_flight(v);
		guint i;

		for (i = 0; seat == 0 && f->known && g_get_monotonic_time() - f->left_at < G_USEC_PER_SEC / 2 && i < 3; i++)
			s->vehicle_credit[i] = MIN(s->vehicle_credit[i], f->credit[i]);
	}
	s->vehicle_coast = (spec->tank == 0 || craft_vehicle_get_fuel(v) > 0.0) ? craft_vehicle_coast_distance(spec) : 0.0;
	s->vehicle_rejects = 0;
	{
		CraftVehicleState at;

		craft_vehicle_get_state(v, &at);
		s->lander_v = at.vy;
		s->lander_dy = 0.0;
		s->lander_top = at.pos[1];
		s->lander_ticks = 0;
		s->lander_down = at.on_ground;
		s->lander_high = at.pos[1];
		s->lander_told = FALSE;
	}
	seat_riders(region, v);
	send_mount(s, v);
	send_state(s, v);
}

/**
 * craft_vehicles_fill_can: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player using a fuel pump, a tank or a refinery with a canister or a jerry can in hand
 * @x: the pump's block X
 * @y: its Y
 * @z: its Z
 *
 * Fills what they hold from the pump (0.97): what anybody tries first.
 *
 * Returns: whether they hold something to fill (the use is consumed)
 */
gboolean
craft_vehicles_fill_can(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gint             x,
	gint             y,
	gint             z
){
	const CraftItemStack *held = craft_inventory_get(s->inventory, s->selected);
	CraftBlockEntity *be;
	CraftItemStack st;
	const gchar *fluid;
	gboolean tank;

	if (held == NULL || craft_item_stack_is_empty(held))
		return FALSE;
	st = *held;
	if (st.item != craft_item_registry_lookup(self->items, "canister") && st.item != craft_item_registry_lookup(self->items, "jerry_can"))
		return FALSE;
	be = craft_region_ensure_block_entity(self, region, x, y, z);
	if (be == NULL)
		return FALSE;
	/* (a refinery gives what it has most of: once that is out, the next) */
	tank = CRAFT_IS_TANK(be);
	if (tank)
		fluid = (craft_tank_get_amount(CRAFT_TANK(be)) >= FILL_MB) ? craft_tank_get_fluid(CRAFT_TANK(be)) : NULL;
	else
		fluid = craft_refinery_most(be, FILL_MB);
	if (fluid == NULL && craft_refinery_get_tap(be) != NULL)
	{
		const gchar *full = craft_refinery_get_full(be);
		g_autofree gchar *words = craft_recipe_humanize(craft_refinery_get_tap(be));

		if (full != NULL)
		{
			g_autofree gchar *of = g_strdelimit(g_strdup(full), "_", ' ');

			sayf(s, "%s: not a canister of it yet, and the refinery has stopped: it is full of %s. Take some of that out first.", words, of);
		}
		else
			sayf(s, "%s: not a canister of it in there yet. Its window sets what it fills.", words);
		return TRUE;
	}
	if (fluid == NULL)
	{
		say(s, tank ? "It is dry: a canister takes a bucket's worth." : "Not a canister of anything in it yet.");
		return TRUE;
	}
#define DRAIN(WANT) (tank ? craft_tank_drain(CRAFT_TANK(be), fluid, (WANT)) : craft_refinery_drain(be, fluid, (WANT)))
	if (st.item == craft_item_registry_lookup(self->items, "jerry_can"))
	{
		guint mb = jerry_mb(st.data);
		guint took;

		if (fluid_code(fluid) == 0 || (mb > 0 && jerry_fluid(st.data) != fluid_code(fluid)))
		{
			sayf(s, "It has %s: not what is in the can.", fluid);
			return TRUE;
		}
		took = DRAIN(JERRY_MB - mb);
		if (took == 0)
		{
			say(s, "The can is full.");
			return TRUE;
		}
		st.data = jerry_pack(mb + took, fluid_code(fluid));
		craft_inventory_set(s->inventory, s->selected, &st);
		sayf(s, "%.1f L of %s: the can holds %.1f L.", took / 1000.0, fluid, (mb + took) / 1000.0);
	}
	else
	{
		g_autofree gchar *name = g_strdup_printf("%s_canister", fluid);
		CraftItemStack full = { craft_item_registry_lookup(self->items, name), 1, 0, 0 };

		if (full.item == CRAFT_ITEM_NONE)
		{
			sayf(s, "No canister holds %s: pipe it.", fluid);
			return TRUE;
		}
		if (DRAIN(FILL_MB) < FILL_MB)
			return TRUE;
		st.count--;
		craft_inventory_set(s->inventory, s->selected, st.count > 0 ? &st : NULL);
		/* (what does not fit falls at their feet) */
		(void)craft_session_give_item(self, region, s, &full);
		{
			g_autofree gchar *words = craft_recipe_humanize(name);

			sayf(s, "Filled: %s.", words);
		}
	}
	craft_block_entity_changed(be);
	hear(s, "fuel_pour");
	s->inv_dirty = TRUE;
#undef DRAIN
	return TRUE;
}

/**
 * craft_vehicles_use_pump: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player using a fuel pump
 * @x: the pump's block X
 * @y: its Y
 * @z: its Z
 *
 * Fills the player's vehicle (or, on foot, the nearest within five
 * blocks of the pump that burns what it holds) from the pump.
 *
 * Returns: whether any fuel went in (otherwise the pump's window opens)
 */
gboolean
craft_vehicles_use_pump(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gint             x,
	gint             y,
	gint             z
){
	CraftBlockEntity *be;
	const gchar *fluid;
	CraftVehicle *best = NULL;
	gdouble best_d = 25.0;
	guint i;

	be = craft_region_ensure_block_entity(self, region, x, y, z);
	if (be == NULL || !CRAFT_IS_TANK(be))
		return FALSE;
	fluid = craft_tank_get_fluid(CRAFT_TANK(be));
	if (fluid == NULL)
		return FALSE;
	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		const CraftVehicleSpec *spec;
		gdouble p[3];
		gdouble d;

		if (!CRAFT_IS_VEHICLE(e) || craft_entity_is_removed(e))
			continue;
		spec = craft_vehicle_get_spec(CRAFT_VEHICLE(e));
		if (spec->fluid == NULL || g_strcmp0(spec->fluid, fluid) != 0 || craft_vehicle_get_fuel(CRAFT_VEHICLE(e)) >= spec->tank)
			continue;
		craft_entity_get_position(e, p);
		d = (p[0] - x - 0.5) * (p[0] - x - 0.5) + (p[1] - y) * (p[1] - y) + (p[2] - z - 0.5) * (p[2] - z - 0.5);
		if (craft_entity_get_id(e) == s->vehicle)
			d = 0.0;
		if (d <= best_d)
		{
			best_d = d;
			best = CRAFT_VEHICLE(e);
		}
	}
	if (best == NULL)
		return FALSE;
	{
		const CraftVehicleSpec *spec = craft_vehicle_get_spec(best);
		guint room = (guint)floor(spec->tank - craft_vehicle_get_fuel(best));
		guint took = craft_tank_drain(CRAFT_TANK(be), fluid, room);
		g_autofree gchar *line = NULL;

		craft_vehicle_add_fuel(best, took);
		if (took > 0)
			craft_guide_event(self, s, CRAFT_GUIDE_GOAL_FUEL, spec->name, 1);
		line = g_strdup_printf("Pumped %u mB of %s into the %s.", took, fluid, spec->label);
		say(s, line);
		if (s->vehicle == craft_entity_get_id(CRAFT_ENTITY(best)))
			send_state(s, best);
		return took > 0;
	}
}

/**
 * craft_session_container: (skip)
 * @region: the player's region
 * @s: a player
 *
 * Returns: (transfer none) (nullable): the block entity of the player's
 *   open window: a block's, or a vehicle's cargo box
 */
CraftBlockEntity *
craft_session_container(
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftVehicle *v;

	if (!s->container_open)
		return NULL;
	if (s->container_vehicle == 0)
		return craft_region_block_entity_at(region, s->container[0], s->container[1], s->container[2]);
	/* a pocket computer's screen (0.39) */
	if (s->container_vehicle == CRAFT_CONTAINER_POCKET)
		return (s->pocket != NULL) ? CRAFT_BLOCK_ENTITY(s->pocket) : NULL;
	v = vehicle_in(region, s->container_vehicle);
	if (v == NULL && craft_robots_container(region, s->container_vehicle) != NULL)
		return craft_robots_container(region, s->container_vehicle); /* a robot's panel (0.40) */
	if (v == NULL && craft_dealers_container(region, s) != NULL)
		return craft_dealers_container(region, s); /* what a dealer has (0.91) */
	if (v == NULL && craft_residents_container(region, s) != NULL)
		return craft_residents_container(region, s); /* a shopkeeper's wares (0.77) */
	if (v == NULL)
		return craft_bodies_container(region, s->container_vehicle); /* a body's box (0.55) */
	return craft_vehicle_get_cargo(v);
}

#define LANDER_LATE (8.0)       /* blocks an empty one may be over where it should have fallen to */

static gint landing_level (CraftServer     *self,
                           CraftTickRegion *region,
                           const gdouble   *from);

/* ── landers (0.79) ──────────────────────────────────────────────────── */

/**
 * craft_vehicles_hard_landing: (skip)
 * @ctx: the tick
 * @v: a lander
 * @speed: how fast it came down, blocks a second
 *
 * What the legs do not take: the riders are hurt, the lander is damaged,
 * and a really hard one bursts the hold open.
 */
void
craft_vehicles_hard_landing(
	CraftEntityTick *ctx,
	CraftVehicle    *v,
	gdouble          speed
){
	gdouble over = craft_vehicle_lander_impact(MIN(speed, MAX_CRASH));
	CraftBlockEntity *cargo = craft_vehicle_get_cargo(v);
	gdouble pos[3];
	guint seat;
	guint i;

	if (over <= 0.0)
		return;
	craft_entity_get_position(CRAFT_ENTITY(v), pos);
	for (seat = 0; seat < 2; seat++)
	{
		CraftSession *r = rider_of(ctx->region, v, seat);

		if (r != NULL)
		{
			say(r, over > 4.0 ? "That was no landing." : "A hard landing.");
			craft_player_hurt_by(ctx->server, ctx->region, r, over * 1.2, "crash");
		}
	}
	craft_region_sound(ctx->server, ctx->region, "explosion", pos[0], pos[1], pos[2]);
	pos[1] += 0.5;
	for (i = 0; over > 4.0 && cargo != NULL && i < craft_inventory_get_size(craft_block_entity_get_inventory(cargo)); i++)
	{
		CraftItemStack st = *craft_inventory_get(craft_block_entity_get_inventory(cargo), i);

		if (craft_item_stack_is_empty(&st))
			continue;
		craft_inventory_set(craft_block_entity_get_inventory(cargo), i, NULL);
		craft_region_spawn_item(ctx->server, ctx->region, pos, &st, NULL);
	}
	craft_vehicle_set_hit_by_player(v, FALSE);
	craft_entity_hurt(CRAFT_ENTITY(v), ctx, over * 6.0, 0);
}

/**
 * craft_vehicles_in_cabin: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player
 *
 * Returns: whether they sit in a cabin with its own air
 */
gboolean
craft_vehicles_in_cabin(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftVehicle *v = vehicle_in(region, s->vehicle);

	if (v != NULL && craft_vehicle_get_spec(v)->mode == CRAFT_VEHICLE_LANDER)
		return TRUE;
	/* 0.80: a pressurised rover, in a seat or on their feet */
	if (v == NULL)
		v = craft_mobile_grid_aboard(region, s->pos);
	return v != NULL && craft_mobile_grid_has_air(self, v);
}

/**
 * craft_vehicles_flies_lander: (skip)
 * @region: the player's region
 * @s: a player
 *
 * Returns: whether they sit in a lander that is not down yet: the ground
 *   under it is what they need to see (0.97)
 */
gboolean
craft_vehicles_flies_lander(
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftVehicle *v = (s->vehicle != 0) ? vehicle_in(region, s->vehicle) : NULL;
	CraftVehicleState st;

	if (v == NULL || craft_vehicle_get_spec(v)->mode != CRAFT_VEHICLE_LANDER)
		return FALSE;
	craft_vehicle_get_state(v, &st);
	return !st.on_ground;
}

/**
 * craft_vehicles_may_leave: (skip)
 * @region: the rider's region
 * @s: a rider
 *
 * Returns: whether they may get out here (nobody steps out of a lander in
 *   the air)
 */
gboolean
craft_vehicles_may_leave(
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftVehicle *v = vehicle_in(region, s->vehicle);
	CraftVehicleState st;

	if (v == NULL || craft_vehicle_get_spec(v)->mode != CRAFT_VEHICLE_LANDER)
		return TRUE;
	craft_vehicle_get_state(v, &st);
	return (s->seat == 0) ? s->lander_down : st.on_ground;
}

/* lander_moved: what a move of a lander costs, and how hard it touched down
 *
 * Fix: CWE-602 (the client's word) - the fuel and the impact are worked out from
 * how the server saw it move: the speed over the last few ticks, and the
 * push it must have had to change so.  The client's own impact only counts
 * when it is worse */
static gdouble
lander_moved(
	CraftServer            *self,
	CraftTickRegion        *region,
	CraftSession           *s,
	const CraftVehicleSpec *spec,
	CraftVehicleState      *st,
	const gdouble          *p,
	gdouble                 dy,
	guint64                 elapsed,
	gdouble                 crash
){
	gdouble rate = (gdouble)MAX(self->tick_rate, 1u);
	gdouble g = 24.0 * craft_dimension_gravity(craft_dimension_at(p[0], p[2]));
	gdouble below[3];
	gboolean down;
	gboolean had_fuel = spec->tank == 0 || st->fuel > 0.0;
	gdouble hit = 0.0;

	below[0] = p[0];
	below[1] = p[1] - 0.15;
	below[2] = p[2];
	down = !box_clear(self, region, spec, below, 0.05, 0.05) &&
	       lrg_voxel_world_has_chunk(region->world, (gint)floor(below[0]) >> CRAFT_CHUNK_SHIFT, (gint)floor(below[1]) >> CRAFT_CHUNK_SHIFT,
	                                 (gint)floor(below[2]) >> CRAFT_CHUNK_SHIFT);
	s->lander_dy += dy;
	s->lander_ticks += (guint)elapsed;
	if (down && !s->lander_down)
	{
		/* (three to spare: the last moment's braking is not in the average) */
		hit = MAX(-s->lander_v - 3.0, 0.0);
		if (isfinite(crash))
			hit = MAX(hit, MIN(crash, MAX_CRASH));
	}
	else if (!down && isfinite(crash) && crash > 0.0)
		hit = MIN(crash, MAX_CRASH);     /* into a hillside */
	if ((gdouble)s->lander_ticks * 5.0 >= rate || down)
	{
		gdouble dt = (gdouble)MAX(s->lander_ticks, 1u) / rate;
		gdouble v = s->lander_dy / dt;
		gdouble push = CLAMP(((v - s->lander_v) / dt + g) / spec->lift, 0.0, 1.0);

		if (!down)
		{
			st->fuel = MAX(0.0, st->fuel - spec->burn * push * dt);
			craft_pollution_emit_fuel(self, region, (gint)floor(p[0]), (gint)floor(p[1]), (gint)floor(p[2]), spec->fluid,
			                          spec->burn * push * dt, s->name);
		}
		/* Fix: CWE-602 - no faster upwards than engine and gravity allow from the
		 * speed it had: a client that stops dead over the ground, or climbs in
		 * little hops on an empty tank, is still falling as far as the server
		 * is concerned, and lands that hard.  (Half as much again and a block a
		 * second to spare: moves come in uneven numbers) */
		v = MIN(v, s->lander_v + ((had_fuel ? (spec->lift - g) * 1.5 : -g * 0.75) * dt) + (had_fuel ? 1.0 : 0.25));
		s->lander_v = down ? 0.0 : MAX(v, -MAX_CRASH);
		s->lander_dy = 0.0;
		s->lander_ticks = 0;
	}
	s->lander_down = down;
	st->on_ground = down;
	st->vy = s->lander_v;
	return hit;
}

/* ── driving ─────────────────────────────────────────────────────────── */

/**
 * craft_vehicles_move: (skip)
 * @self: the server
 * @region: the driver's region
 * @s: the driver
 * @body: VEHICLE_MOVE's `(uddddd)`: id, x, y, z, yaw, the impact seen
 *
 * A driver's move, checked (see the top of the file).
 */
void
craft_vehicles_move(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	GVariant        *body
){
	gdouble was[3];
	CraftVehicle *v;
	const CraftVehicleSpec *spec;
	CraftVehicleState st;
	guint id;
	gdouble p[3];
	gdouble yaw;
	gdouble crash;
	gdouble seconds;
	gdouble rate;
	gdouble top;
	gdouble h;
	gdouble dy;
	gdouble climb;
	guint64 elapsed;
	gboolean ok;
	gboolean afloat = FALSE;
	gboolean airborne = FALSE;
	gboolean had_fuel;
	gboolean fell = FALSE;

	g_variant_get(body, "(uddddd)", &id, &p[0], &p[1], &p[2], &yaw, &crash);
	v = vehicle_in(region, id);
	if (v == NULL || s->vehicle != id || s->seat != 0 || craft_vehicle_get_rider(v, 0) != s->id || s->dead)
		return;
	spec = craft_vehicle_get_spec(v);
	craft_vehicle_get_state(v, &st);
	rate = (gdouble)MAX(self->tick_rate, 1u);
	top = craft_vehicle_top_speed(spec);

	/* 1. the credits: what the ticks since the last move earn.  A move in the
	 * same tick as the last earns nothing.
	 *
	 * Fix: CWE-770 / CWE-799 (no limit on the rate of moves; speed hack) — every
	 * move used to get a window of at least one tick plus a fixed slack, however
	 * many came in the same tick: 25 packets a tick (500 a second is allowed)
	 * made a vehicle 25 times faster than its top speed, and the same slack
	 * let it climb 1.2 blocks per packet through the air.  Now the distance
	 * a driver may cover is a credit that grows with time, is spent by the
	 * moves, and is saved up for MAX_WINDOW_TICKS at most */
	elapsed = (region->ticks > s->vehicle_tick) ? region->ticks - s->vehicle_tick : 0;
	elapsed = MIN(elapsed, (guint64)MAX_WINDOW_TICKS);
	seconds = (gdouble)elapsed / rate;
	s->vehicle_tick = region->ticks;
	s->vehicle_credit[0] = MIN(s->vehicle_credit[0] + top * MOVE_SLACK * seconds,
	                           top * MOVE_SLACK * (MAX_WINDOW_TICKS / rate) + MOVE_JITTER);
	s->vehicle_credit[2] = MIN(s->vehicle_credit[2] + FALL_RATE * seconds, FALL_RATE * (MAX_WINDOW_TICKS / rate) + CLIMB_START);

	/* 2. the numbers: finite, and no further than the credit */
	ok = isfinite(p[0]) && isfinite(p[1]) && isfinite(p[2]) && isfinite(yaw);
	h = ok ? sqrt((p[0] - st.pos[0]) * (p[0] - st.pos[0]) + (p[2] - st.pos[2]) * (p[2] - st.pos[2])) : 0.0;
	dy = ok ? p[1] - st.pos[1] : 0.0;
	ok = ok && h <= s->vehicle_credit[0];
	ok = ok && craft_dimension_in_border(self->level->border, p[0], p[2]) &&
	     p[1] >= self->level->min_y && p[1] <= self->level->max_y + 1;

	/* 3. up: a vehicle gets up only by driving up a step, a block of height
	 * for a block driven; a boat rides the water's surface up and down.
	 *
	 * Fix: CWE-840 (flying) — see above: the climb is a credit that only
	 * driving earns */
	if (ok && spec->mode == CRAFT_VEHICLE_WATER)
	{
		CraftVehicleProbeData pd = { self->vehicle_ground, region->world };
		CraftVehicleCell here;
		CraftVehicleCell below;
		gint bx = (gint)floor(p[0]);
		gint by = (gint)floor(p[1] + 0.3);
		gint bz = (gint)floor(p[2]);

		if (lrg_voxel_world_has_chunk(region->world, bx >> CRAFT_CHUNK_SHIFT, by >> CRAFT_CHUNK_SHIFT, bz >> CRAFT_CHUNK_SHIFT))
		{
			craft_vehicle_ground_probe(bx, by, bz, &here, &pd);
			craft_vehicle_ground_probe(bx, by - 1, bz, &below, &pd);
			afloat = here.water || below.water;
		}
	}
	climb = s->vehicle_credit[1] + h;
	/* 0.63: an airship climbs by its lift, not by driving up steps: what the
	 * time since the last move allows, with fuel; it hovers without standing
	 * on anything */
	if (ok && spec->mode == CRAFT_VEHICLE_AIR)
	{
		airborne = (spec->tank == 0 || st.fuel > 0.0);
		climb = airborne ? spec->lift * 1.25 * MAX(seconds, 1.0 / rate) + 0.25 : 0.0;
	}
	/* 0.79: a lander goes up on its engine: the time since the last move earns
	 * the climb, saved up like the way across, so a flood of moves climbs no
	 * faster */
	if (ok && spec->mode == CRAFT_VEHICLE_LANDER)
	{
		airborne = (spec->tank == 0 || st.fuel > 0.0);
		s->vehicle_credit[1] = MIN(s->vehicle_credit[1] + spec->lift * MOVE_SLACK * seconds, spec->lift * 2.0);
		/* (out of fuel it still rises on the speed it has) */
		if (!airborne)
			climb = MIN(s->vehicle_credit[1], MAX(s->lander_v, 0.0) * MAX(seconds, 0.0));
		else
			climb = s->vehicle_credit[1];
		airborne = TRUE;
	}
	ok = ok && (dy <= 0.0 || afloat || dy <= climb);
	ok = ok && dy >= -s->vehicle_credit[2];
	/* and a vehicle that went up stands on what it went up onto: no hovering
	 * (the physics only lifts a vehicle onto the top of a block it met) */
	if (ok && dy > 0.0 && !afloat && !airborne)
	{
		gdouble below[3];

		below[0] = p[0];
		below[1] = p[1] - 0.15;
		below[2] = p[2];
		ok = !box_clear(self, region, spec, below, 0.05, 0.05) || over_water(self, region, spec, p);
	}
	/* Fix: CWE-840 (flying level) - a land vehicle with nothing under it falls:
	 * a client that sends the same height over and over is not believed for
	 * longer than a hop takes */
	if (ok && spec->mode == CRAFT_VEHICLE_LAND)
	{
		gdouble below[3];

		below[0] = p[0];
		below[1] = p[1] - 0.15;
		below[2] = p[2];
		if (!box_clear(self, region, spec, below, 0.05, 0.05) || over_water(self, region, spec, p))
			s->vehicle_air = 0.0;
		else
		{
			gdouble due;

			if (s->vehicle_air <= 0.0)
				s->vehicle_air_from = MAX(st.pos[1], p[1]);
			s->vehicle_air += MAX(seconds, 0.001);
			/* half of what gravity makes of it, and a second and a half for bad lines */
			due = MAX(s->vehicle_air - 1.5, 0.0);
			due = MIN(6.0 * craft_dimension_gravity(craft_dimension_at(p[0], p[2])) * due * due, 15.0 * due);
			/* one that stays up is put down where it should have come to by now;
			 * the way there is looked at below */
			if (s->vehicle_air_from - p[1] < due)
			{
				p[0] = st.pos[0];
				p[2] = st.pos[2];
				/* Fix: CWE-400 - looked for once a tick, however many moves came: the rest stand still */
				p[1] = (s->vehicle_put_tick == region->ticks) ? st.pos[1]
				       : MIN(st.pos[1], standing_level(self, region, spec, st.pos, s->vehicle_air_from - due));
				s->vehicle_put_tick = region->ticks;
				h = 0.0;
				dy = p[1] - st.pos[1];
				/* (its time in the air ends when it stands: the next move finds that) */
				s->vehicle_credit[2] = MAX(s->vehicle_credit[2], -dy);
				fell = TRUE;
			}
		}
	}

	/* 4. an empty tank coasts, but only as far as an engine that cut out at top
	 * speed rolls.
	 *
	 * Fix: CWE-840 (driving with no fuel) — a tankless move used to be allowed up to
	 * 0.6 blocks, per packet: unlimited moves of 0.6 blocks drove an empty
	 * vehicle anywhere.  The coast is one budget, refilled only while there
	 * is fuel */
	had_fuel = (spec->tank == 0 || st.fuel > 0.0);
	ok = ok && (had_fuel || h <= s->vehicle_coast || spec->mode == CRAFT_VEHICLE_LANDER);

	/* 5. the world: a loaded chunk, the box free at the end, and a free way there */
	ok = ok && lrg_voxel_world_has_chunk(region->world, (gint)floor(p[0]) >> CRAFT_CHUNK_SHIFT,
	                                     (gint)floor(p[1]) >> CRAFT_CHUNK_SHIFT, (gint)floor(p[2]) >> CRAFT_CHUNK_SHIFT);
	if (ok)
	{
		gboolean clear = box_clear(self, region, spec, p, 0.05, 0.05) && path_clear(self, region, spec, st.pos, p);

		if (!clear)
		{
			/* a refused way costs the credit it asked for, so a flood of them
			 * (each takes the server a walk through the world) runs dry */
			s->vehicle_credit[0] = MAX(s->vehicle_credit[0] - h, 0.0);
			ok = FALSE;
		}
	}
	if (!ok)
	{
		s->vehicle_rejects++;
		send_mount(s, v);
		return;
	}

	/* 6. accepted: spend the credits, burn the fuel, move the vehicle */
	s->vehicle_rejects = 0;
	s->vehicle_credit[0] -= h;
	if (spec->mode == CRAFT_VEHICLE_LANDER)
		s->vehicle_credit[1] = MAX(s->vehicle_credit[1] - MAX(dy, 0.0), 0.0);
	else
		s->vehicle_credit[1] = MAX(MIN(s->vehicle_credit[1] + h, CLIMB_CAP) - MAX(dy, 0.0), 0.0);
	s->vehicle_credit[2] -= MAX(-dy, 0.0);
	if (spec->mode == CRAFT_VEHICLE_LANDER)
	{
		crash = lander_moved(self, region, s, spec, &st, p, dy, elapsed, crash);
		/* Fix: CWE-602 - an empty lander falls, whatever its pilot's client says: one
		 * that stays up is put where it would have hit the ground */
		if (had_fuel || s->lander_down)
			s->lander_top = p[1];
		else if (p[1] > (s->lander_top += s->lander_v * seconds) + LANDER_LATE)
		{
			p[1] = landing_level(self, region, p);
			crash = MAX(-s->lander_v, 0.0);
			s->lander_v = 0.0;
			s->lander_dy = 0.0;
			s->lander_down = TRUE;
			st.on_ground = TRUE;
			st.vy = 0.0;
			fell = TRUE;
		}
	}
	else if (spec->tank > 0)
	{
		if (had_fuel)
			s->vehicle_coast = craft_vehicle_coast_distance(spec);
		else
			s->vehicle_coast = MAX(s->vehicle_coast - h, 0.0);
		/* what the engine burnt goes into the air (0.47), against the driver */
		craft_pollution_emit_fuel(self, region, (gint)floor(p[0]), (gint)floor(p[1]), (gint)floor(p[2]), spec->fluid,
		                          MIN(st.fuel, spec->burn * h), s->name);
		st.fuel = MAX(0.0, st.fuel - spec->burn * h);
	}
	memcpy(was, st.pos, sizeof(was));
	memcpy(st.pos, p, sizeof(p));
	st.yaw = fmod(yaw, 360.0);
	craft_vehicle_set_state(v, &st);
	seat_riders(region, v);
	pull_trailer(self, region, v);
	/* (0.127) what stood in the way is run over */
	craft_hits_run_over(self, region, s, v, was, h / MAX(seconds, 1.0 / MAX(self->tick_rate, 1u)));
	if (fell)
		send_mount(s, v);
	if (spec->mode == CRAFT_VEHICLE_LANDER)
	{
		CraftEntityTick ctx;

		ctx.server = self;
		ctx.region = region;
		ctx.dt = 1.0 / rate;
		if (crash > 0.0 && (region->ticks < s->vehicle_crash_tick || region->ticks - s->vehicle_crash_tick >= CRASH_COOLDOWN))
		{
			s->vehicle_crash_tick = region->ticks;
			craft_vehicles_hard_landing(&ctx, v, crash);
		}
		/* high enough, it meets its ship */
		else if (s->lander_v > 0.0 && (p[1] > self->level->max_y - CRAFT_LANDER_DOCK ||
		                               p[1] > craft_world_generator_surface_height(self->generator, (gint)floor(p[0]), (gint)floor(p[2])) + CRAFT_LANDER_ORBIT))
			(void)craft_ships_dock(self, region, s, v);
		return;
	}

	/* 7. impacts the driver's physics saw: no faster than anything falls, and
	 * not more often than every CRASH_COOLDOWN ticks.
	 *
	 * Fix: CWE-770 / CWE-863 (a driver hurting its passenger) — an impact is the
	 * client's word: 60 in every packet killed the passenger (and the vehicle)
	 * at once, whatever the vehicle's speed.  It is capped at terminal speed
	 * and counted once per CRASH_COOLDOWN ticks */
	if (isfinite(crash) && crash > 6.0 &&
	    (region->ticks < s->vehicle_crash_tick || region->ticks - s->vehicle_crash_tick >= CRASH_COOLDOWN))
	{
		CraftEntityTick ctx;
		guint seat;

		s->vehicle_crash_tick = region->ticks;
		ctx.server = self;
		ctx.region = region;
		ctx.dt = 1.0 / rate;
		crash = MIN(crash, MAX_CRASH);
		for (seat = 0; seat < 2; seat++)
		{
			CraftSession *r = rider_of(region, v, seat);

			if (r != NULL && crash > RIDER_HURT_FROM)
				craft_player_hurt_by(self, region, r, (crash - RIDER_HURT_FROM) * 0.5, "crash");
			if (r != NULL && spec->mode == CRAFT_VEHICLE_LAND && spec->seats == 1 && spec->half_width < 0.5 &&
			    crash > THROWN_FROM && r->vehicle != 0)
				craft_vehicles_dismount(self, region, r);
		}
		craft_vehicle_set_hit_by_player(v, FALSE);
		craft_entity_hurt(CRAFT_ENTITY(v), &ctx, (crash - 6.0) * 1.5 * spec->mass / 300.0, 0);
	}
}

/* 0.97: who left the game in a vehicle's seat is found in it again, when it
 * still stands there (it comes with its place, a little after them).  A
 * camper's or a ship's only by its owner: others may have been locked out */
static void
sit_again(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	guint i;
	guint seat;

	if (s->joined_ticks == 0 || s->dead || s->train != 0 || s->mode == CRAFT_GAME_MODE_SPECTATOR)
		return;
	/* sent elsewhere since (they may have fallen a little: the seat's height) */
	if (fabs(s->pos[0] - s->joined_at[0]) > 1.5 || fabs(s->pos[2] - s->joined_at[2]) > 1.5 || fabs(s->pos[1] - s->joined_at[1]) > 3.0)
	{
		s->joined_ticks = 0;
		return;
	}
	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		const CraftVehicleSpec *spec;
		CraftVehicleState st;
		CraftCamper *c;

		if (!CRAFT_IS_VEHICLE(e) || craft_entity_is_removed(e))
			continue;
		spec = craft_vehicle_get_spec(CRAFT_VEHICLE(e));
		c = craft_vehicle_get_camper(CRAFT_VEHICLE(e));
		if (spec->trailer || spec->car_room != CRAFT_CAR_ROOM_NONE || (c != NULL && g_strcmp0(c->owner, s->name) != 0))
			continue;
		craft_vehicle_get_state(CRAFT_VEHICLE(e), &st);
		for (seat = 0; seat < MAX(spec->seats, 1u); seat++)
		{
			gdouble at[3];

			craft_vehicle_seat(spec, &st, seat, at);
			if (fabs(at[0] - s->joined_at[0]) + fabs(at[1] - s->joined_at[1]) + fabs(at[2] - s->joined_at[2]) > 0.3 ||
			    craft_vehicle_get_rider(CRAFT_VEHICLE(e), seat) != 0)
				continue;
			s->joined_ticks = 0;
			craft_vehicles_mount(self, region, s, CRAFT_VEHICLE(e), seat);
			return;
		}
	}
}

/**
 * craft_vehicles_session_tick: (skip)
 * @self: the server
 * @region: the rider's region
 * @s: a player
 *
 * Each tick for a rider: out if the vehicle is gone or they died; the
 * fuel and health shown once a second.
 */
void
craft_vehicles_session_tick(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftVehicle *v;

	if (s->vehicle == 0)
		sit_again(self, region, s);
	if (s->joined_ticks > 0)
		s->joined_ticks--;
	if (s->vehicle == 0)
		return;
	v = vehicle_in(region, s->vehicle);
	if (v == NULL || s->dead || craft_vehicle_get_rider(v, s->seat) != s->id)
	{
		if (v != NULL && craft_vehicle_get_rider(v, s->seat) == s->id)
			craft_vehicle_set_rider(v, s->seat, 0);
		s->vehicle = 0;
		s->seat = 0;
		s->moved = TRUE;   /* (the others hear that they no longer sit) */
		send_mount(s, NULL);
		return;
	}
	if (s->mount_again > 0 && --s->mount_again == 0)
	{
		send_mount(s, v);
		send_state(s, v);
	}
	/* a passenger rides along as the driver moves (or the cart rolls) */
	seat_riders(region, v);
	if ((region->ticks + s->id) % MAX(self->tick_rate, 1u) == 0)
		send_state(s, v);
	/* (0.89) coming down on Mars is worth watching; the ground is looked for
	 * now and then, and only on the way there */
	if (craft_vehicle_get_spec(v)->mode == CRAFT_VEHICLE_LANDER && region->ticks % 4 == 0)
	{
		gdouble at[3];

		craft_entity_get_position(CRAFT_ENTITY(v), at);
		craft_cutscenes_lander(self, region, s, v, s->lander_told ? 0 : landing_level(self, region, at));
	}
}

#define LANDER_WAY_DOWN (50.0)  /* mB a lander burns for each block down */

/* landing_level: the height of the first free cell over what lies under a
 * lander at @from: the ground, or a roof on the way to it. Cells that are not
 * loaded are taken as the generator made them. */
static gint
landing_level(
	CraftServer     *self,
	CraftTickRegion *region,
	const gdouble   *from
){
	CraftVehicleProbeData pd = { NULL, NULL };
	gint x = (gint)floor(from[0]);
	gint z = (gint)floor(from[2]);
	gint low = self->level->min_y;
	gint dx;
	gint dz;
	gint y;

	pd.ground = self->vehicle_ground;
	pd.world = region->world;
	for (dx = -1; dx <= 1; dx++)
		for (dz = -1; dz <= 1; dz++)
			low = MAX(low, craft_world_generator_surface_height(self->generator, x + dx, z + dz));
	for (y = (gint)floor(from[1]); y > low; y--)
		for (dx = -1; dx <= 1; dx++)
			for (dz = -1; dz <= 1; dz++)
			{
				CraftVehicleCell cell;

				craft_vehicle_ground_probe(x + dx, y, z + dz, &cell, &pd);
				if (cell.solid && !cell.unknown)
					return y + 1;
			}
	return low + 1;
}

/**
 * craft_vehicles_session_left: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player leaving (disconnecting)
 *
 * Their seat is free again.
 */
void
craft_vehicles_session_left(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftVehicle *v;

	if (s->vehicle == 0)
		return;
	v = vehicle_in(region, s->vehicle);
	if (v != NULL && craft_vehicle_get_rider(v, s->seat) == s->id)
		craft_vehicle_set_rider(v, s->seat, 0);
	/* 0.79: out of a lander in the air: it is set down at once if nobody else
	 * is in it, and the player is found on the ground, not falling. (Left to
	 * fly down alone it would hang where the loaded world ends: with its
	 * pilot gone nothing keeps the chunks round it.) */
	if (v != NULL && craft_vehicle_get_spec(v)->mode == CRAFT_VEHICLE_LANDER)
	{
		gint top = landing_level(self, region, s->pos);

		if (s->pos[1] > top + 3.0)
			s->pos[1] = top;
		s->fall_peak = s->pos[1];
		s->airborne = FALSE;
		if (craft_vehicle_get_rider(v, 0) == 0 && craft_vehicle_get_rider(v, 1) == 0)
		{
			CraftVehicleState st;

			craft_vehicle_get_state(v, &st);
			if (!st.on_ground && st.pos[1] > top)
			{
				/* (what the way down would have burnt, near enough) */
				st.fuel = MAX(0.0, st.fuel - (st.pos[1] - top) * LANDER_WAY_DOWN);
				st.pos[1] = top;
				st.speed = 0.0;
				st.vy = 0.0;
				st.on_ground = TRUE;
				craft_vehicle_set_state(v, &st);
			}
		}
	}
	s->vehicle = 0;
}

/**
 * craft_vehicles_reconcile: (skip)
 * @self: the server
 *
 * Makes every seat and every rider agree after the regions were
 * regrouped (global tick, the regions rest): a seat whose session is gone,
 * rides something else or sits in another region than the vehicle is
 * emptied; a player whose vehicle is gone, in another region or no longer
 * theirs is back on foot (and told).
 *
 * Fix: CWE-664 / CWE-362 (dangling session ids across regions) — a vehicle and
 * its riders can be ticked by different regions after a split or merge, or
 * the vehicle can be parked or wrecked in another region's tick; each side
 * kept the other's id for ever (a seat that is never free, a player dragged
 * back into a vehicle they left, a rider id of a session freed long ago)
 */
void
craft_vehicles_reconcile(
	CraftServer *self
){
	GHashTableIter iter;
	gpointer v;
	guint i;
	guint j;

	/* 1. seats: the rider must be a session of the vehicle's region that says so */
	for (i = 0; i < self->regions->len; i++)
	{
		CraftTickRegion *r = g_ptr_array_index(self->regions, i);

		for (j = 0; j < r->entities->len; j++)
		{
			CraftEntity *e = g_ptr_array_index(r->entities, j);
			guint seat;

			if (!CRAFT_IS_VEHICLE(e) || craft_entity_is_removed(e))
				continue;
			for (seat = 0; seat < 2; seat++)
			{
				guint rider = craft_vehicle_get_rider(CRAFT_VEHICLE(e), seat);
				CraftSession *s = (rider != 0) ? g_hash_table_lookup(self->sessions, GUINT_TO_POINTER(rider)) : NULL;

				if (rider != 0 && (s == NULL || s->region != r || s->vehicle != craft_entity_get_id(e) || s->seat != seat))
					craft_vehicle_set_rider(CRAFT_VEHICLE(e), seat, 0);
			}
		}
	}

	/* 2. players: the vehicle must be in their region and hold them in the seat */
	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftSession *s = v;
		CraftEntity *e = (s->vehicle != 0 && s->region != NULL) ? craft_region_find_entity(s->region, s->vehicle) : NULL;

		if (s->vehicle == 0)
			continue;
		if (e != NULL && CRAFT_IS_VEHICLE(e) && s->seat < 2 && craft_vehicle_get_rider(CRAFT_VEHICLE(e), s->seat) == s->id)
			continue;
		s->vehicle = 0;
		s->seat = 0;
		s->moved = TRUE;
		s->fall_peak = s->pos[1];
		s->airborne = FALSE;
		send_mount(s, NULL);
	}

	/* 3. hitches by lasting id (0.34): a trailer whose tug is back (after a
	 * restart, or both parked and returned) is hitched to it again, moved
	 * into its tug's region when they came back into different ones; a
	 * tug that tows another trailer now (or is far away) lets the link go */
	{
		g_autoptr(GHashTable) by_uid = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);   /* uid → vehicle */
		g_autoptr(GHashTable) region_of = g_hash_table_new(g_direct_hash, g_direct_equal); /* vehicle → region */
		g_autoptr(GPtrArray) pending = g_ptr_array_new();

		for (i = 0; i < self->regions->len; i++)
		{
			CraftTickRegion *r = g_ptr_array_index(self->regions, i);

			for (j = 0; j < r->entities->len; j++)
			{
				CraftEntity *e = g_ptr_array_index(r->entities, j);
				CraftVehicle *ve;

				if (!CRAFT_IS_VEHICLE(e) || craft_entity_is_removed(e))
					continue;
				ve = CRAFT_VEHICLE(e);
				{
					guint64 uid = craft_vehicle_get_uid(ve);

					g_hash_table_insert(by_uid, g_memdup2(&uid, sizeof(uid)), ve);
				}
				g_hash_table_insert(region_of, ve, r);
				if (craft_vehicle_get_tug_uid(ve) != 0 && craft_vehicle_get_towed_by(ve) == 0)
					g_ptr_array_add(pending, ve);
			}
		}
		for (i = 0; i < pending->len; i++)
		{
			CraftVehicle *trailer = g_ptr_array_index(pending, i);
			guint64 want = craft_vehicle_get_tug_uid(trailer);
			CraftVehicle *tug = g_hash_table_lookup(by_uid, &want);
			CraftTickRegion *tr = g_hash_table_lookup(region_of, trailer);
			CraftTickRegion *gr = (tug != NULL) ? g_hash_table_lookup(region_of, tug) : NULL;
			gdouble a[3];
			gdouble b[3];

			if (tug == NULL)
				continue;   /* not back yet: the link waits */
			craft_entity_get_position(CRAFT_ENTITY(trailer), a);
			craft_entity_get_position(CRAFT_ENTITY(tug), b);
			if (craft_vehicle_get_towing(tug) != 0 || craft_vehicle_get_spec(tug)->tow <= 0.0 ||
			    (a[0] - b[0]) * (a[0] - b[0]) + (a[2] - b[2]) * (a[2] - b[2]) > 12.0 * 12.0)
			{
				craft_vehicle_set_tug_uid(trailer, 0);
				continue;
			}
			if (tr != gr && tr != NULL && gr != NULL)
			{
				g_object_ref(trailer);
				g_ptr_array_remove(tr->entities, trailer);
				g_ptr_array_add(gr->entities, trailer);
			}
			craft_vehicle_set_towing(tug, craft_entity_get_id(CRAFT_ENTITY(trailer)));
			craft_vehicle_set_towed_by(trailer, craft_entity_get_id(CRAFT_ENTITY(tug)));
		}
	}
}

/* ── parking and saving (the global tick) ────────────────────────────── */

static Parked *
park_record(
	CraftServer  *self,
	CraftVehicle *v
){
	Parked *p = g_new0(Parked, 1);
	CraftBlockEntity *cargo = craft_vehicle_get_cargo(v);

	p->kind = g_strdup(craft_vehicle_get_spec(v)->name);
	/* 0.60: a camper keeps its interior, battery and water */
	if (craft_vehicle_get_camper(v) != NULL)
		p->camper = craft_camper_copy(craft_vehicle_get_camper(v));
	p->uid = craft_vehicle_get_uid(v);
	p->tug_uid = craft_vehicle_get_tug_uid(v);
	p->lights = craft_vehicle_get_lights(v);
	craft_vehicle_get_state(v, &p->st);
	p->st.speed = 0.0;
	p->st.vy = 0.0;
	p->health = craft_entity_get_health(CRAFT_ENTITY(v));
	p->cargo = g_array_new(FALSE, TRUE, sizeof(CraftItemStack));
	if (cargo != NULL)
	{
		CraftInventory *inv = craft_block_entity_get_inventory(cargo);
		guint i;

		for (i = 0; i < craft_inventory_get_size(inv); i++)
			g_array_append_val(p->cargo, *craft_inventory_get(inv, i));
	}
	(void)self;
	return p;
}

static CraftVehicle *
unpark(
	CraftServer  *self,
	const Parked *p
){
	const CraftVehicleSpec *spec = craft_vehicle_table_lookup(self->vehicle_table, p->kind);
	CraftVehicle *v;
	CraftBlockEntity *cargo;

	if (spec == NULL)
		return NULL;
	v = craft_vehicle_new(spec, self->items);
	/* 0.60: a camper comes back as it was parked (its layout if it was saved
	 * before it had one) */
	if (p->camper != NULL)
		craft_vehicle_set_camper(v, craft_camper_copy(p->camper));
	else
		craft_mobile_grid_attach(self, v, NULL);
	craft_vehicle_set_uid(v, p->uid);
	craft_vehicle_set_tug_uid(v, p->tug_uid);
	craft_vehicle_set_state(v, &p->st);
	craft_vehicle_set_lights(v, p->lights);
	craft_entity_set_health(CRAFT_ENTITY(v), CLAMP(p->health, 1.0, spec->health));
	cargo = craft_vehicle_get_cargo(v);
	if (cargo != NULL && p->cargo != NULL)
	{
		CraftInventory *inv = craft_block_entity_get_inventory(cargo);
		guint i;

		for (i = 0; i < p->cargo->len && i < craft_inventory_get_size(inv); i++)
		{
			const CraftItemStack *st = &g_array_index(p->cargo, CraftItemStack, i);

			if (!craft_item_stack_is_empty(st))
				craft_inventory_set(inv, i, st);
		}
	}
	return v;
}

/**
 * craft_vehicles_park: (skip)
 * @self: the server
 * @vehicle: a vehicle whose area has no region any more
 *
 * Keeps it (in vehicles.yaml at the next save) until its area is loaded
 * again (global tick).
 */
void
craft_vehicles_park(
	CraftServer  *self,
	CraftVehicle *vehicle
){
	/* 0.74: a train car's room stays with its car */
	if (craft_vehicle_get_spec(vehicle)->car_room != CRAFT_CAR_ROOM_NONE)
	{
		((CraftCamper *)craft_vehicle_get_camper(vehicle))->in_region = FALSE;
		return;
	}
	if (self->parked == NULL || self->parked->len >= MAX_PARKED)
	{
		/* the list is full: this one (and its cargo) is lost, not duplicated */
		g_warning("vehicles: %u are parked already, a %s is lost", MAX_PARKED, craft_vehicle_get_spec(vehicle)->name);
		return;
	}
	craft_vehicle_set_rider(vehicle, 0, 0);
	craft_vehicle_set_rider(vehicle, 1, 0);
	/* the record keeps its lasting id, its tug's (a trailer) and its lights;
	 * the entity ids of the hitch do not keep (a parked vehicle comes back
	 * as a new entity: the partner left behind lets go, see pull_trailer
	 * and craft_vehicles_tug_present, and the pair is hitched again by
	 * craft_vehicles_reconcile() when both are back) */
	g_ptr_array_add(self->parked, park_record(self, vehicle));
	craft_vehicle_set_towing(vehicle, 0);
	craft_vehicle_set_towed_by(vehicle, 0);
	craft_vehicle_set_lights(vehicle, FALSE);
}

/**
 * craft_vehicles_unpark: (skip)
 * @self: the server
 *
 * Parked vehicles whose area a region owns again go back into it, once
 * the chunk under them is loaded (global tick).
 */
void
craft_vehicles_unpark(
	CraftServer *self
){
	guint i;

	for (i = 0; self->parked != NULL && i < self->parked->len;)
	{
		Parked *p = g_ptr_array_index(self->parked, i);
		CraftChunkPos c;
		gint64 skey;
		CraftTickRegion *owner;
		CraftVehicle *v;

		craft_chunk_pos_from_block((gint)floor(p->st.pos[0]), (gint)floor(p->st.pos[1] - 0.5), (gint)floor(p->st.pos[2]), &c);
		skey = craft_server_section_of_chunk(self, c.x, c.z);
		owner = g_hash_table_lookup(self->section_owner, &skey);
		/* Fix: CWE-770 — a region already full of vehicles keeps the rest parked, so
		 * the cap of craft_vehicles_use_item() holds for what comes back too */
		if (owner == NULL || !lrg_voxel_world_has_chunk(owner->world, c.x, c.y, c.z) ||
		    count_vehicles(owner) >= MAX_VEHICLES)
		{
			i++;
			continue;
		}
		v = unpark(self, p);
		if (v != NULL)
		{
			craft_region_spawn(self, owner, CRAFT_ENTITY(v));
			g_object_unref(v);
		}
		g_ptr_array_remove_index_fast(self->parked, i);
	}
}

static gboolean
stands_in(
	const gdouble *pos,
	gint           x0,
	gint           z0,
	gint           x1,
	gint           z1
){
	return floor(pos[0]) >= x0 && floor(pos[0]) <= x1 && floor(pos[2]) >= z0 && floor(pos[2]) <= z1;
}

/**
 * craft_vehicles_empty_for: (skip)
 * @self: the server
 * @uid: a vehicle's lasting id
 * @who: (nullable): whose its cargo is; %NULL: only look
 * @x0: the area it must stand in
 * @z0: the area it must stand in
 * @x1: the area it must stand in
 * @z1: the area it must stand in
 *
 * Puts the vehicle's cargo in what the job board keeps for @who, whether
 * its area is loaded or not (the global tick, regions idle).
 *
 * Returns: whether it stands in the area
 */
gboolean
craft_vehicles_empty_for(
	CraftServer *self,
	guint64      uid,
	const gchar *who,
	gint         x0,
	gint         z0,
	gint         x1,
	gint         z1
){
	guint i;
	guint k;

	for (i = 0; i < self->regions->len; i++)
	{
		CraftTickRegion *r = g_ptr_array_index(self->regions, i);

		for (k = 0; k < r->entities->len; k++)
		{
			CraftEntity *e = g_ptr_array_index(r->entities, k);
			CraftBlockEntity *cargo;
			CraftInventory *inv;
			gdouble at[3];
			guint n;

			if (!CRAFT_IS_VEHICLE(e) || craft_entity_is_removed(e) || craft_vehicle_get_uid(CRAFT_VEHICLE(e)) != uid)
				continue;
			craft_entity_get_position(e, at);
			cargo = craft_vehicle_get_cargo(CRAFT_VEHICLE(e));
			if (!stands_in(at, x0, z0, x1, z1))
				return FALSE;
			if (cargo == NULL || who == NULL)
				return TRUE;
			inv = craft_block_entity_get_inventory(cargo);
			for (n = 0; n < craft_inventory_get_size(inv); n++)
			{
				CraftItemStack st = *craft_inventory_get(inv, n);

				if (craft_item_stack_is_empty(&st))
					continue;
				craft_inventory_set(inv, n, NULL);
				craft_storage_add(self, who, &st);
			}
			craft_block_entity_changed(cargo);
			return TRUE;
		}
	}
	for (i = 0; self->parked != NULL && i < self->parked->len; i++)
	{
		Parked *p = g_ptr_array_index(self->parked, i);

		if (p->uid != uid)
			continue;
		if (!stands_in(p->st.pos, x0, z0, x1, z1))
			return FALSE;
		for (k = 0; p->cargo != NULL && who != NULL && k < p->cargo->len; k++)
		{
			CraftItemStack *st = &g_array_index(p->cargo, CraftItemStack, k);

			if (!craft_item_stack_is_empty(st))
				craft_storage_add(self, who, st);
			memset(st, 0, sizeof *st);
		}
		return TRUE;
	}
	return FALSE;
}

/* quoted: @text as a YAML double-quoted scalar.
 *
 * Fix: CWE-74 / CWE-93 (injection into a data file) — names went into
 * vehicles.yaml as they are; one with a newline, a quote or a colon (a mod's
 * item, a hand-edited table) would add keys or break the file */
static void
quoted(
	GString     *out,
	const gchar *text
){
	const gchar *c;

	g_string_append_c(out, '"');
	for (c = text; *c != '\0'; c++)
	{
		if (*c == '"' || *c == '\\')
			g_string_append_printf(out, "\\%c", *c);
		else if ((guchar)*c < 0x20 || *c == 0x7f)
			g_string_append_printf(out, "\\x%02x", (guint)(guchar)*c);
		else
			g_string_append_c(out, *c);
	}
	g_string_append_c(out, '"');
}

static void
append_record(
	CraftServer  *self,
	GString      *text,
	const Parked *p
){
	guint i;

	g_string_append(text, "  - kind: ");
	quoted(text, p->kind);
	g_string_append_printf(text, "\n    pos: [%.4f, %.4f, %.4f]\n    yaw: %.3f\n    fuel: %.1f\n    health: %.2f\n",
	                       p->st.pos[0], p->st.pos[1], p->st.pos[2], p->st.yaw, p->st.fuel, p->health);
	/* 0.34: its lasting id, its tug's (a hitched trailer), its lights */
	g_string_append_printf(text, "    uid: %" G_GUINT64_FORMAT "\n", p->uid);
	if (p->tug_uid != 0)
		g_string_append_printf(text, "    towed-by: %" G_GUINT64_FORMAT "\n", p->tug_uid);
	if (p->lights)
		g_string_append(text, "    lights: true\n");
	/* 0.60 (world format 32): a camper's interior and systems */
	craft_mobile_grid_save(p->camper, text);
	g_string_append(text, "    cargo:\n");
	for (i = 0; p->cargo != NULL && i < p->cargo->len; i++)
	{
		const CraftItemStack *st = &g_array_index(p->cargo, CraftItemStack, i);
		const CraftItemDef *def;

		if (craft_item_stack_is_empty(st))
			continue;
		def = craft_item_registry_get(self->items, st->item);
		if (def != NULL)
		{
			g_string_append_printf(text, "      - [%u, ", i);
			quoted(text, def->name);
			/* a fifth number, the stack's data, only when set (format 17) */
			if (st->data != 0)
				g_string_append_printf(text, ", %u, %u, %u]\n", st->count, st->damage, st->data);
			else
				g_string_append_printf(text, ", %u, %u]\n", st->count, st->damage);
		}
	}
}

typedef struct
{
	CraftServer *self;
	GString     *text;
} Saving;

/* one train car's room that no region has */
static void
save_aside(
	gpointer data,
	gpointer user_data
){
	Saving *w = user_data;
	Parked *p = park_record(w->self, CRAFT_VEHICLE(data));

	append_record(w->self, w->text, p);
	parked_free(p);
}

/**
 * craft_vehicles_save: (skip)
 * @self: the server
 *
 * Writes vehicles.yaml: every vehicle of every region and every parked
 * one, cargo by item name (global tick).
 */
void
craft_vehicles_save(
	CraftServer *self
){
	g_autofree gchar *path = NULL;
	g_autoptr(GString) text = NULL;
	g_autoptr(GError) error = NULL;
	guint i;
	guint j;

	if (self->world_dir == NULL || self->parked == NULL)
		return;
	path = g_build_filename(self->world_dir, "vehicles.yaml", NULL);
	text = g_string_new("# Vehicles: where each one is, its fuel (mB), health and cargo.\n"
	                    "# Written by the server.\nvehicles:\n");
	for (i = 0; i < self->regions->len; i++)
	{
		CraftTickRegion *r = g_ptr_array_index(self->regions, i);

		for (j = 0; j < r->entities->len; j++)
		{
			CraftEntity *e = g_ptr_array_index(r->entities, j);
			Parked *p;

			if (!CRAFT_IS_VEHICLE(e) || craft_entity_is_removed(e))
				continue;
			p = park_record(self, CRAFT_VEHICLE(e));
			append_record(self, text, p);
			parked_free(p);
		}
	}
	for (i = 0; i < self->parked->len; i++)
		append_record(self, text, g_ptr_array_index(self->parked, i));
	{
		Saving w = { self, text };

		craft_car_rooms_foreach_aside(self, save_aside, &w);
	}
	if (!g_file_set_contents(path, text->str, (gssize)text->len, &error))
		g_warning("saving %s: %s", path, error->message);
}

static gdouble
member_num(
	YamlMapping *m,
	const gchar *key,
	gdouble      fallback
){
	YamlNode *n = yaml_mapping_get_member(m, key);
	const gchar *text = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_scalar(n) : NULL;
	gchar *end = NULL;
	gdouble v;

	if (text == NULL)
		return fallback;
	v = g_ascii_strtod(text, &end);
	return (end != text && isfinite(v)) ? v : fallback;
}

/* member_uid: a lasting vehicle id: digits only, 1 .. 2^64-1; anything else 0 */
static guint64
member_uid(
	YamlMapping *m,
	const gchar *key
){
	YamlNode *n = yaml_mapping_get_member(m, key);
	const gchar *text = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_scalar(n) : NULL;
	guint64 v = 0;

	if (text == NULL || !g_ascii_string_to_unsigned(text, 10, 1, G_MAXUINT64, &v, NULL))
		return 0;
	return v;
}

/* member_flag: true only for the word true */
static gboolean
member_flag(
	YamlMapping *m,
	const gchar *key
){
	YamlNode *n = yaml_mapping_get_member(m, key);
	const gchar *text = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_scalar(n) : NULL;

	return g_strcmp0(text, "true") == 0;
}

/**
 * craft_vehicles_load: (skip)
 * @self: the server
 * @error: return location for a #GError
 *
 * Reads vehicles.yaml (none: no vehicles) into the parked list; each comes
 * out when its area is loaded.  Entries of an unknown kind or out of the
 * world are dropped; numbers are clamped; cargo is matched by item name.
 *
 * Returns: whether the file (if any) parsed
 */
gboolean
craft_vehicles_load(
	CraftServer  *self,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(self->world_dir, "vehicles.yaml", NULL);
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlSequence *list;
	guint i;

	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return TRUE;
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: %s", path, local->message);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	list = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING)
	       ? yaml_mapping_get_sequence_member(yaml_node_get_mapping(root), "vehicles") : NULL;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlNode *n = yaml_sequence_get_element(list, i);
		YamlMapping *m = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
		YamlNode *kn = (m != NULL) ? yaml_mapping_get_member(m, "kind") : NULL;
		const gchar *kind = (kn != NULL && yaml_node_get_node_type(kn) == YAML_NODE_SCALAR) ? yaml_node_get_scalar(kn) : NULL;
		const CraftVehicleSpec *spec = craft_vehicle_table_lookup(self->vehicle_table, kind);
		YamlSequence *pos = (m != NULL) ? yaml_mapping_get_sequence_member(m, "pos") : NULL;
		YamlSequence *cargo = (m != NULL) ? yaml_mapping_get_sequence_member(m, "cargo") : NULL;
		Parked *p;
		guint k;

		if (spec == NULL || pos == NULL || yaml_sequence_get_length(pos) != 3)
			continue;
		p = g_new0(Parked, 1);
		p->kind = g_strdup(spec->name);
		for (k = 0; k < 3; k++)
		{
			YamlNode *c = yaml_sequence_get_element(pos, k);
			const gchar *t = (c != NULL && yaml_node_get_node_type(c) == YAML_NODE_SCALAR) ? yaml_node_get_scalar(c) : NULL;

			gchar *end = NULL;

			/* Fix: CWE-1284 / CWE-20 — g_ascii_strtod() reads ".nan", "x" or "" as 0: a
			 * hand-edited position that is no number put the vehicle at the
			 * world's origin (or at a coordinate of the file's other half).
			 * Anything that is not wholly a number is NaN, and refused below */
			p->st.pos[k] = (t != NULL) ? g_ascii_strtod(t, &end) : NAN;
			if (t == NULL || end == t || *end != '\0')
				p->st.pos[k] = NAN;
		}
		/* 0.74: a train car's room is where its car is, whatever is written here */
		if (spec->car_room != CRAFT_CAR_ROOM_NONE)
			memcpy(p->st.pos, self->level->spawn, sizeof(p->st.pos));
		if (!isfinite(p->st.pos[0]) || !isfinite(p->st.pos[1]) || !isfinite(p->st.pos[2]) ||
		    !craft_dimension_in_border(self->level->border, p->st.pos[0], p->st.pos[2]) ||
		    p->st.pos[1] < self->level->min_y || p->st.pos[1] > self->level->max_y + 1)
		{
			parked_free(p);
			continue;
		}
		/* 0.34: the lasting id, a trailer's tug, a light tower's lights (none in
		 * older files: a new id, unhitched, off) */
		p->uid = member_uid(m, "uid");
		p->tug_uid = spec->trailer ? member_uid(m, "towed-by") : 0;
		p->lights = spec->floodlights > 0 && member_flag(m, "lights");
		p->st.yaw = fmod(member_num(m, "yaw", 0.0), 360.0);
		p->st.fuel = CLAMP(member_num(m, "fuel", 0.0), 0.0, (gdouble)spec->tank);
		p->st.on_ground = TRUE;
		p->health = CLAMP(member_num(m, "health", spec->health), 1.0, spec->health);
		/* 0.60: a camper's interior (the layout's when the record has none) */
		if (spec->grid != NULL && self->camper_table != NULL)
		{
			g_autoptr(CraftVehicle) tmp = craft_vehicle_new(spec, NULL);

			craft_mobile_grid_attach(self, tmp, NULL);
			if (craft_vehicle_get_camper(tmp) != NULL)
			{
				p->camper = craft_camper_copy(craft_vehicle_get_camper(tmp));
				craft_mobile_grid_load(self, p->camper, spec, m);
			}
		}
		p->cargo = g_array_new(FALSE, TRUE, sizeof(CraftItemStack));
		g_array_set_size(p->cargo, spec->cargo);
		for (k = 0; cargo != NULL && k < yaml_sequence_get_length(cargo); k++)
		{
			YamlNode *c = yaml_sequence_get_element(cargo, k);
			YamlSequence *e = (c != NULL && yaml_node_get_node_type(c) == YAML_NODE_SEQUENCE) ? yaml_node_get_sequence(c) : NULL;
			CraftItemStack st = { 0, 0, 0, 0 };
			gint64 slot;
			gint64 count;
			gint64 damage;
			gint64 data = 0;

			if (e == NULL || (yaml_sequence_get_length(e) != 4 && yaml_sequence_get_length(e) != 5))
				continue;
			if (yaml_sequence_get_length(e) == 5)
				data = yaml_sequence_get_int_element(e, 4);
			slot = yaml_sequence_get_int_element(e, 0);
			count = yaml_sequence_get_int_element(e, 2);
			damage = yaml_sequence_get_int_element(e, 3);
			st.item = craft_item_registry_lookup(self->items, yaml_sequence_get_string_element(e, 1));
			/* Fix: CWE-1284 / CWE-20 (item duplication by a hand-edited save) — a count
			 * past the item's own stack limit (64 swords) is not a stack the
			 * game makes; such a slot is dropped like a count out of range */
			if (slot < 0 || slot >= (gint64)spec->cargo || st.item == CRAFT_ITEM_NONE || count <= 0 || count > 64 ||
			    damage < 0 || damage > G_MAXUINT16 || data < 0 || data > (gint64)G_MAXUINT32 ||
			    count > (gint64)craft_item_registry_get(self->items, st.item)->max_stack)
				continue;
			st.count = (guint16)count;
			st.damage = (guint16)damage;
			st.data = (guint32)data;
			g_array_index(p->cargo, CraftItemStack, slot) = st;
		}
		/* 0.74: a train car's room waits for its car (craft_railway_load) */
		if (spec->car_room != CRAFT_CAR_ROOM_NONE)
		{
			g_autoptr(CraftVehicle) room = unpark(self, p);

			if (p->uid == 0 || room == NULL || !craft_car_rooms_adopt(self, room))
				g_message("librecraft: vehicles.yaml: a %s with no id of its own; dropped", spec->name);
			parked_free(p);
		}
		else if (self->parked->len < MAX_PARKED)
			g_ptr_array_add(self->parked, p);
		else
			parked_free(p);
	}
	return TRUE;
}
