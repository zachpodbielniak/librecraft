/* craft-client-vehicle.c - vehicles on the client: getting in, driving
 * with the shared physics, riding along, drawing them, the dashboard and
 * the engine
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Using a vehicle (the use key on it) sends INTERACT; the server answers
 * MOUNT when the player is in.  The driver steps the shared physics
 * (craft_vehicle_step(), the same code the server checks against) every
 * frame over the client's copy of the world, with the keys: forward and
 * back for the throttle, left and right to steer, jump to brake, sneak to
 * get out; and sends where it got to twenty times a second
 * (VEHICLE_MOVE).  A refused move comes back as MOUNT with where the
 * server keeps the vehicle: the client snaps there.  A passenger sits in
 * the second seat of the vehicle as the server moves it.  The player's
 * own feet follow the seat; the mouse still looks around.
 *
 * Vehicles draw with their models (data/models/<name>.glb, fitted to
 * their length, standing on their base, turned to their heading) or as a
 * box their size; the one being driven draws where the local physics has
 * it, ahead of the server, and a closed cab (the truck's) is not drawn
 * around its own rider.  The dashboard shows speed, fuel and health;
 * the engine loop's pitch follows the speed.
 *
 * Trailers (0.33) are towed: the server pulls a hitched one along its
 * tug's moves, and the tug's driver draws it where craft_vehicle_tow()
 * (the server's own step) puts it behind the locally driven tug, so it
 * keeps up without lag.  A trailer weighs on its tug: acceleration and top
 * speed drop by the share of the pair's mass it is.
 */

#include "craft-client-private.h"

#include <rlgl.h>
#include <math.h>
#include <string.h>

#define SEND_EVERY (G_USEC_PER_SEC / 20)

/* each vehicle's model: its file, its length in blocks, and the turn that
 * makes it face -Z (the heading 0 of the physics) */
static const struct
{
	const gchar *name;
	const gchar *file;
	gfloat       length;
	gfloat       yaw_offset;
	const gchar *engine;
} vehicle_art[CRAFT_CLIENT_N_VEHICLES] = {
	{ "motorcycle", "motorcycle.glb", 2.0f, 270.0f, "motorcycle_loop" },
	{ "atv",        "atv.glb",        2.0f, 270.0f, "atv_loop" },
	{ "truck",      "truck.glb",      4.6f, 270.0f, "truck_loop" },
	{ "boat",       "boat.glb",       3.0f, 270.0f, NULL },
	{ "minecart",   "minecart.glb",   1.3f, 270.0f, NULL },
	/* trailers (0.33): the length is the bed and tongue together */
	{ "utility_trailer", "utility_trailer.glb", 4.4f, 270.0f, NULL },
	{ "light_tower",     "light_tower.glb",     4.2f, 270.0f, NULL },
	/* the Moon (0.52): quiet, no engine (and no air to carry a sound) */
	{ "lunar_rover",     "lunar_rover.glb",     3.0f, 270.0f, NULL },
	/* the airship (0.63): its gas envelope over the gondola (the gondola is a grid) */
	{ "airship",         "airship_envelope.glb", 16.0f, 270.0f, "airship_loop" },
	/* the lander (0.79) */
	{ "mars_lander",     "mars_lander.glb",     5.0f, 180.0f, "lander_loop" },
	/* (0.91) hovers: a turbine's whine */
	{ "hover_bike",      "hover_bike.glb",      2.4f, 0.0f, "hover_loop" },
};

/* engines of the vehicles drawn only as grids (0.66): no model, a sound */
static const struct
{
	const gchar *name;
	const gchar *engine;
} grid_engines[] = {
	{ "motorhome", "truck_loop" },
	{ "sailboat",  "sail_loop" },
	{ "barge",     "boat_engine_loop" },
};

/* engine_of: the loop a vehicle plays while driven, or %NULL */
static const gchar *
engine_of(
	const gchar *name,
	guint        art
){
	guint i;

	if (art < CRAFT_CLIENT_N_VEHICLES)
		return vehicle_art[art].engine;
	for (i = 0; i < G_N_ELEMENTS(grid_engines); i++)
		if (g_strcmp0(name, grid_engines[i].name) == 0)
			return grid_engines[i].engine;
	return NULL;
}

/* ── setup ───────────────────────────────────────────────────────────── */

/**
 * craft_client_vehicles_init:
 * @self: a client whose window is open
 *
 * Reads data/vehicles.yaml, works out the ground table for the client's
 * registry and loads the models (a missing one draws as a box).
 */
void
craft_client_vehicles_init(
	CraftClient *self
){
	g_autoptr(GError) error = NULL;
	guint i;

	self->vehicle_table = craft_vehicle_table_load(NULL, &error);
	if (self->vehicle_table == NULL)
		g_message("librecraft: no vehicles: %s", error->message);
	self->vehicle_ground = craft_vehicle_ground_new(self->registry);
	for (i = 0; i < CRAFT_CLIENT_N_VEHICLES; i++)
	{
		CraftClientMachineModel *mm = &self->vehicle_models[i];
		g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "models", vehicle_art[i].file, NULL);
		BoundingBox box;
		gfloat w;
		gfloat d;

		if (!IsWindowReady() || !g_file_test(path, G_FILE_TEST_IS_REGULAR))
			continue;
		mm->model = LoadModel(path);
		if (!IsModelValid(mm->model))
		{
			g_message("librecraft: %s does not load; drawing a box instead", path);
			continue;
		}
		mm->loaded = TRUE;
		box = GetModelBoundingBox(mm->model);
		w = box.max.x - box.min.x;
		d = box.max.z - box.min.z;
		mm->scale = vehicle_art[i].length / MAX(MAX(w, d), 1e-3f);
		mm->lift = -box.min.y * mm->scale;
		mm->centre[0] = (box.min.x + box.max.x) * 0.5f * mm->scale;
		mm->centre[1] = (box.min.z + box.max.z) * 0.5f * mm->scale;
	}
}

/**
 * craft_client_vehicles_shutdown:
 * @self: a client whose window is still open
 */
void
craft_client_vehicles_shutdown(
	CraftClient *self
){
	guint i;

	for (i = 0; i < CRAFT_CLIENT_N_VEHICLES; i++)
	{
		if (self->vehicle_models[i].loaded)
			UnloadModel(self->vehicle_models[i].model);
		memset(&self->vehicle_models[i], 0, sizeof self->vehicle_models[i]);
	}
	g_clear_pointer(&self->vehicle_ground, craft_vehicle_ground_free);
	g_clear_pointer(&self->vehicle_table, craft_vehicle_table_free);
}

/**
 * craft_client_vehicles_reset:
 * @self: a client leaving a world
 */
void
craft_client_vehicles_reset(
	CraftClient *self
){
	self->vehicle = 0;
	self->driving = FALSE;
	self->vspec = NULL;
	self->vdismount_sent = FALSE;
	self->ttrailer = 0;
	self->vfuel = self->vtank = self->vhealth = self->vhealth_max = 0.0;
	craft_client_audio_set_engine(self, NULL, 0.0f, 1.0f);
}

/* ── looking things up ───────────────────────────────────────────────── */

/**
 * craft_client_vehicle_spec:
 * @self: a client
 * @e: (nullable): an entity
 *
 * Returns: (transfer none) (nullable): its vehicle spec, or %NULL when it
 *   is no vehicle
 */
const CraftVehicleSpec *
craft_client_vehicle_spec(
	CraftClient       *self,
	CraftClientEntity *e
){
	if (e == NULL || e->vehicle == NULL || self->vehicle_table == NULL)
		return NULL;
	return craft_vehicle_table_lookup(self->vehicle_table, e->vehicle);
}

static guint
art_of(
	const gchar *name
){
	guint i;

	for (i = 0; i < CRAFT_CLIENT_N_VEHICLES; i++)
		if (g_strcmp0(vehicle_art[i].name, name) == 0)
			return i;
	return G_MAXUINT;
}

/* where an entity is this frame, between its last two positions */
static void
lerp(
	CraftClientEntity *e,
	gdouble           *out
){
	gdouble f = MIN(1.0, (g_get_monotonic_time() - e->moved_at) / 50000.0);
	guint k;

	for (k = 0; k < 3; k++)
		out[k] = e->prev[k] + (e->pos[k] - e->prev[k]) * f;
}

/* ── packets ─────────────────────────────────────────────────────────── */

/**
 * craft_client_vehicles_packet:
 * @self: a client
 * @type: %CRAFT_PACKET_MOUNT or %CRAFT_PACKET_VEHICLE_STATE
 * @body: its body
 *
 * Getting in, getting out, a refused move (snap to the server's place),
 * or the dashboard's numbers.
 */
void
craft_client_vehicles_packet(
	CraftClient     *self,
	CraftPacketType  type,
	GVariant        *body
){
	if (type == CRAFT_PACKET_MOUNT)
	{
		guint id;
		gboolean driver;
		gdouble p[3];
		gdouble yaw;
		CraftClientEntity *e;

		g_variant_get(body, "(ubdddd)", &id, &driver, &p[0], &p[1], &p[2], &yaw);
		self->vdismount_sent = FALSE;
		e = (id != 0) ? g_hash_table_lookup(self->entities, GUINT_TO_POINTER(id)) : NULL;
		/* Fix: CWE-20 / CWE-1284 (untrusted input from a server) — a position that is finite but
		 * absurd (1e300) is cast to gint by every probe of the physics and the
		 * drawing (undefined behaviour); the world is nowhere near 3e7 blocks wide */
		if (id == 0 || craft_client_vehicle_spec(self, e) == NULL || !isfinite(p[0]) || !isfinite(p[1]) ||
		    !isfinite(p[2]) || !isfinite(yaw) || fabs(p[0]) > 3.0e7 || fabs(p[1]) > 1.0e6 || fabs(p[2]) > 3.0e7)
		{
			self->vehicle = 0;
			self->driving = FALSE;
			self->vspec = NULL;
			craft_client_audio_set_engine(self, NULL, 0.0f, 1.0f);
			return;
		}
		self->vehicle = id;
		self->driving = driver;
		self->vspec = craft_client_vehicle_spec(self, e);
		memset(&self->vstate, 0, sizeof(self->vstate));
		memcpy(self->vstate.pos, p, sizeof(p));
		self->vstate.yaw = fmod(yaw, 360.0);
		/* (0.97) one gets in looking where it goes */
		self->yaw = fmod(yaw + 360.0, 360.0);
		self->pitch = -4.0;
		self->vstate.on_ground = TRUE;
		self->vstate.fuel = self->vfuel;
		self->vcrash = 0.0;
	}
	else if (type == CRAFT_PACKET_VEHICLE_STATE)
	{
		guint id;
		gdouble fuel;
		gdouble tank;
		gdouble health;
		gdouble full;

		g_variant_get(body, "(udddd)", &id, &fuel, &tank, &health, &full);
		if (id != self->vehicle || !isfinite(fuel) || !isfinite(tank) || !isfinite(health) || !isfinite(full))
			return;
		/* Fix: CWE-20 — a server's numbers only decorate the dashboard: bounded, so the
		 * percentages and the engine pitch stay sane whatever it sends */
		self->vtank = CLAMP(tank, 0.0, 1.0e7);
		self->vfuel = CLAMP(fuel, 0.0, self->vtank);
		self->vhealth = CLAMP(health, 0.0, 1.0e7);
		self->vhealth_max = CLAMP(full, 1.0, 1.0e7);
		self->vstate.fuel = self->vfuel;
	}
}

/**
 * craft_client_vehicles_interact:
 * @self: a client
 * @id: the vehicle aimed at
 *
 * The use key on a vehicle: get in, fuel it, repair it, or (sneaking)
 * open its cargo box.
 */
void
craft_client_vehicles_interact(
	CraftClient *self,
	guint        id
){
	craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", id,
	                                                craft_client_key_down(self, CRAFT_KEY_SNEAK)));
}

/* ── towing (0.33) ───────────────────────────────────────────────────── */

/**
 * craft_client_entity_apply_data:
 * @e: an entity
 * @extra: its kind-specific data (ENTITY_ADD or ENTITY_DATA)
 *
 * Takes what the client keeps of a vehicle's data: what it tows, what
 * tows it, its lights.
 */
void
craft_client_entity_apply_data(
	CraftClientEntity *e,
	GVariant          *extra
){
	if (e == NULL || extra == NULL)
		return;
	g_variant_lookup(extra, "towing", "u", &e->towing);
	g_variant_lookup(extra, "towed-by", "u", &e->towed_by);
	g_variant_lookup(extra, "lights", "b", &e->lights);
	/* (0.127) what it lies in, and where */
	g_variant_lookup(extra, "aboard", "(uddd)", &e->aboard, &e->at[0], &e->at[1], &e->at[2]);
	if (!isfinite(e->at[0]) || !isfinite(e->at[1]) || !isfinite(e->at[2]))
		e->aboard = 0;
}

/* the trailer on @tug's hitch, as the server last said, or NULL */
static CraftClientEntity *
trailer_of(
	CraftClient *self,
	guint        tug
){
	CraftClientEntity *t;
	CraftClientEntity *e = g_hash_table_lookup(self->entities, GUINT_TO_POINTER(tug));

	if (e == NULL || e->towing == 0)
		return NULL;
	t = g_hash_table_lookup(self->entities, GUINT_TO_POINTER(e->towing));
	return (t != NULL && t->towed_by == tug && craft_client_vehicle_spec(self, t) != NULL) ? t : NULL;
}

/*
 * pull_trailer:
 * The driver's trailer follows the locally driven tug: started from where
 * the server last put it, then stepped with the server's own towing step.
 */
static void
pull_trailer(
	CraftClient *self
){
	CraftClientEntity *t = trailer_of(self, self->vehicle);
	CraftVehicleProbeData pd = { self->vehicle_ground, self->world };

	if (t == NULL)
	{
		self->ttrailer = 0;
		return;
	}
	if (self->ttrailer != t->id)
	{
		memset(&self->tstate, 0, sizeof(self->tstate));
		memcpy(self->tstate.pos, t->pos, sizeof(t->pos));
		self->tstate.yaw = t->yaw;
		self->ttrailer = t->id;
	}
	craft_vehicle_tow(self->vspec, &self->vstate, craft_client_vehicle_spec(self, t), &self->tstate,
	                  craft_vehicle_ground_probe, &pd);
}

/* ── riding ──────────────────────────────────────────────────────────── */

/**
 * craft_client_vehicles_update:
 * @self: a client
 * @dt: seconds since the last frame (0 while a world is paused)
 *
 * Drives (or rides along) for a frame; the player's feet go to the seat.
 *
 * Returns: whether the player is in a vehicle (their own movement does
 *   not run)
 */
gboolean
craft_client_vehicles_update(
	CraftClient *self,
	gdouble      dt
){
	gint64 now = g_get_monotonic_time();
	CraftClientEntity *e;

	if (self->vehicle == 0 || self->vspec == NULL)
		return FALSE;
	e = g_hash_table_lookup(self->entities, GUINT_TO_POINTER(self->vehicle));
	/* sneak: out */
	if (craft_client_key_pressed(self, CRAFT_KEY_SNEAK) && !self->vdismount_sent && !self->chat_open && !self->inventory_open &&
	    /* (not out of a lander in the air, 0.79) */
	    !(self->driving && self->vspec->mode == CRAFT_VEHICLE_LANDER && !self->vstate.on_ground))
	{
		craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 0));
		self->vdismount_sent = TRUE;
	}
	/* from outside or from the seat (0.121) */
	craft_client_chase_frame(self, dt, !self->chat_open && !self->inventory_open && !self->paused);
	if (self->driving)
	{
		CraftVehicleInput in;
		CraftVehicleProbeData pd = { self->vehicle_ground, self->world };
		gboolean keys = !self->chat_open && !self->inventory_open && !self->paused;

		memset(&in, 0, sizeof(in));
		if (keys)
		{
			in.throttle = (craft_client_key_down(self, CRAFT_KEY_FORWARD) ? 1.0 : 0.0) -
			              (craft_client_key_down(self, CRAFT_KEY_BACK) ? 1.0 : 0.0);
			in.steer = (craft_client_key_down(self, CRAFT_KEY_RIGHT) ? 1.0 : 0.0) -
			           (craft_client_key_down(self, CRAFT_KEY_LEFT) ? 1.0 : 0.0);
			in.brake = craft_client_key_down(self, CRAFT_KEY_JUMP);
			/* 0.63: an airship climbs with jump and sinks with sprint (no brake) */
			if (self->vspec->mode == CRAFT_VEHICLE_AIR)
			{
				in.lift = (craft_client_key_down(self, CRAFT_KEY_JUMP) ? 1.0 : 0.0) -
				          (craft_client_key_down(self, CRAFT_KEY_SPRINT) ? 1.0 : 0.0);
				in.brake = FALSE;
			}
			/* 0.79: a lander's engine is the jump key */
			if (self->vspec->mode == CRAFT_VEHICLE_LANDER)
			{
				in.lift = craft_client_key_down(self, CRAFT_KEY_JUMP) ? 1.0 : 0.0;
				in.brake = FALSE;
			}
		}
		/* --drive (0.60, screenshots): held throttle and steering */
		if (self->drive_forced)
		{
			in.throttle = self->drive_throttle;
			in.steer = self->drive_steer;
			in.lift = self->drive_lift;
			in.brake = FALSE;
		}
		self->vlift = (self->vstate.fuel > 0.0) ? (gfloat)CLAMP(in.lift, 0.0, 1.0) : 0.0f;
		if (dt > 0.0)
		{
			/* a trailer weighs on its tug (0.33): its share of the pair's
			 * mass comes off the acceleration, and less off the top speed */
			CraftVehicleSpec eff = *self->vspec;
			CraftClientEntity *t = trailer_of(self, self->vehicle);
			const CraftVehicleSpec *ts = (t != NULL) ? craft_client_vehicle_spec(self, t) : NULL;

			if (ts != NULL)
			{
				gdouble share = self->vspec->mass / (self->vspec->mass + ts->mass);

				eff.accel *= share;
				eff.max_speed *= MIN(1.0, share + 0.35);
			}
			{
				gdouble was = self->vstate.yaw;
				gdouble turned;

				craft_vehicle_step(&eff, &self->vstate, &in, craft_vehicle_ground_probe, &pd, dt);
				/* (0.97) the head goes round with what one sits in */
				turned = fmod(self->vstate.yaw - was + 540.0, 360.0) - 180.0;
				self->yaw = fmod(self->yaw + turned + 360.0, 360.0);
			}
			self->vcrash = MAX(self->vcrash, self->vstate.crash);
			/* 0.79: how high a lander is over the ground, as far down as blocks are known */
			self->vheight = -1.0;
			if (self->vspec->mode == CRAFT_VEHICLE_LANDER)
			{
				gdouble half = self->vspec->half_width;
				gdouble part = self->vstate.pos[1] - floor(self->vstate.pos[1]);
				guint k;

				/* under its middle and its corners (0.97): it comes down on the
				 * highest of them */
				for (k = 0; k < 5; k++)
				{
					gint x = (gint)floor(self->vstate.pos[0] + ((k == 1 || k == 2) ? half : (k > 2) ? -half : 0.0));
					gint z = (gint)floor(self->vstate.pos[2] + ((k == 1 || k == 3) ? half : (k > 0) ? -half : 0.0));
					gint d;

					for (d = 1; d < 200 && (self->vheight < 0.0 || d - 1 + part < self->vheight); d++)
					{
						CraftVehicleCell c;

						craft_vehicle_ground_probe(x, (gint)floor(self->vstate.pos[1] + 0.001) - d, z, &c, &pd);
						if (c.unknown)
							break;
						if (c.solid)
						{
							self->vheight = d - 1 + part;
							break;
						}
					}
				}
			}
			pull_trailer(self);
		}
		if (now - self->vsent >= SEND_EVERY)
		{
			self->vsent = now;
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_VEHICLE_MOVE, "(uddddd)", self->vehicle,
			                                                self->vstate.pos[0], self->vstate.pos[1], self->vstate.pos[2],
			                                                self->vstate.yaw, self->vcrash));
			self->vcrash = 0.0;
		}
		craft_vehicle_seat(self->vspec, &self->vstate, 0, self->pos);
		{
			/* the engine: on while there is fuel, higher with speed */
			guint art = art_of(self->vspec->name);
			const gchar *engine = engine_of(self->vspec->name, art);

			craft_client_audio_set_engine(self, engine, (self->vspec->mode == CRAFT_VEHICLE_LANDER) ? self->vlift
			                              : (self->vspec->tank == 0 || self->vstate.fuel > 0.0) ? 1.0f : 0.0f,
			                              (gfloat)(0.8 + 0.9 * MIN(fabs(self->vstate.speed) / MAX(self->vspec->max_speed, 1.0), 1.25)));
		}
	}
	else if (e != NULL)
	{
		CraftVehicleState st;

		/* a passenger: the second seat of the vehicle as the server moves it */
		memset(&st, 0, sizeof(st));
		lerp(e, st.pos);
		st.yaw = e->yaw;
		craft_vehicle_seat(self->vspec, &st, 1, self->pos);
	}
	self->on_ground = TRUE;
	memset(self->vel, 0, sizeof(self->vel));
	return TRUE;
}

/* ── drawing ─────────────────────────────────────────────────────────── */

/*
 * draw_cab:
 *
 * A closed cab from its driver's seat (0.97), out of plain boxes: the
 * dashboard and the wheel, which turns, the doors' sills, the pillars and
 * the roof's edge about the windscreen, and the bonnet in the vehicle's own
 * colour.  It turns with the vehicle, not with the head.
 */
static void
draw_cab(
	CraftClient            *self,
	const CraftVehicleSpec *spec,
	const gdouble          *at,
	gdouble                 yaw
){
	guint16 item = craft_item_registry_lookup(self->items, spec->name);
	const CraftItemDef *def = (item != CRAFT_ITEM_NONE) ? craft_item_registry_get(self->items, item) : NULL;
	gfloat light = CLAMP(craft_client_light_at(self, at[0], at[1] + 1.0, at[2], TRUE), 0.12f, 1.0f);
	gfloat w = (gfloat)spec->half_width;
	gfloat want = craft_client_key_down(self, CRAFT_KEY_LEFT) ? 95.0f : craft_client_key_down(self, CRAFT_KEY_RIGHT) ? -95.0f : 0.0f;
	Color paint = (def != NULL) ? (Color){ def->color[0], def->color[1], def->color[2], 255 } : (Color){ 110, 116, 126, 255 };
	Color trim = craft_client_shade((Color){ 44, 46, 52, 255 }, light);
	Color dark = craft_client_shade((Color){ 26, 27, 31, 255 }, light);
	Color lit = craft_client_shade((Color){ 66, 70, 78, 255 }, light);
	Color body = craft_client_shade(paint, light);
	Color edge = craft_client_shade(paint, light * 0.72f);
	gfloat f;
	guint i;

	/* the wheel follows the hands, and comes back */
	self->cab_wheel += (want - self->cab_wheel) * MIN(1.0f, GetFrameTime() * 7.0f);

	rlPushMatrix();
	rlTranslatef((gfloat)(at[0] - self->origin[0]), (gfloat)(at[1] - self->origin[1] + spec->seat_height + CRAFT_CLIENT_SEATED_EYE),
	             (gfloat)(at[2] - self->origin[2]));
	rlRotatef((gfloat)yaw, 0.0f, 1.0f, 0.0f);
	/* 1. outside: the bonnet, its middle raised a little */
	DrawCube((Vector3){ 0.0f, -0.62f, -1.75f }, w * 1.9f, 0.3f, 1.5f, body);
	DrawCube((Vector3){ 0.0f, -0.46f, -1.75f }, w * 0.9f, 0.06f, 1.4f, edge);
	/* 2. inside: the dashboard with its cowl, dials and a line of light */
	DrawCube((Vector3){ 0.0f, -0.5f, -0.86f }, w * 2.0f, 0.24f, 0.34f, trim);
	DrawCube((Vector3){ 0.0f, -0.37f, -0.95f }, w * 2.0f, 0.03f, 0.3f, dark);
	DrawCube((Vector3){ 0.0f, -0.36f, -0.78f }, 0.46f, 0.08f, 0.14f, lit);
	DrawCube((Vector3){ -0.1f, -0.36f, -0.705f }, 0.1f, 0.05f, 0.01f, (Color){ 120, 200, 255, 255 });
	DrawCube((Vector3){ 0.1f, -0.36f, -0.705f }, 0.1f, 0.05f, 0.01f, (Color){ 255, 190, 90, 255 });
	/* the foot well and the floor */
	DrawCube((Vector3){ 0.0f, -0.95f, -0.98f }, w * 2.0f, 0.75f, 0.06f, dark);
	DrawCube((Vector3){ 0.0f, -1.22f, 0.1f }, w * 2.0f, 0.06f, 2.3f, trim);
	/* 3. the doors' sills, the pillars, the roof's edge */
	for (i = 0; i < 2; i++)
	{
		f = (i == 0) ? -1.0f : 1.0f;
		DrawCube((Vector3){ f * w, -0.8f, 0.05f }, 0.07f, 0.8f, 2.2f, trim);
		DrawCube((Vector3){ f * (w - 0.05f), -0.5f, 0.05f }, 0.1f, 0.05f, 1.6f, lit);
		DrawCube((Vector3){ f * w, 0.06f, -1.0f }, 0.07f, 1.0f, 0.07f, dark);
	}
	DrawCube((Vector3){ 0.0f, 0.56f, -1.0f }, w * 2.0f, 0.08f, 0.12f, dark);
	/* 4. the wheel: a ring of short pieces about a tilted hub, and two spokes */
	rlTranslatef(0.0f, -0.42f, -0.62f);
	rlRotatef(-28.0f, 1.0f, 0.0f, 0.0f);
	rlRotatef(self->cab_wheel, 0.0f, 0.0f, 1.0f);
	for (i = 0; i < 16; i++)
	{
		rlPushMatrix();
		rlRotatef((gfloat)i * 22.5f, 0.0f, 0.0f, 1.0f);
		DrawCube((Vector3){ 0.0f, 0.19f, 0.0f }, 0.08f, 0.03f, 0.03f, dark);
		rlPopMatrix();
	}
	DrawCube((Vector3){ 0.0f, 0.0f, -0.01f }, 0.36f, 0.035f, 0.02f, lit);
	DrawCube((Vector3){ 0.0f, 0.0f, 0.0f }, 0.09f, 0.09f, 0.03f, trim);
	rlPopMatrix();
}

/**
 * craft_client_draw_vehicle:
 * @self: a client
 * @e: an entity
 * @p: where to draw it, render space
 *
 * Returns: whether @e was a vehicle (and is drawn)
 */
gboolean
craft_client_draw_vehicle(
	CraftClient       *self,
	CraftClientEntity *e,
	Vector3            p
){
	const CraftVehicleSpec *spec = craft_client_vehicle_spec(self, e);
	guint art;
	gdouble yaw;
	gdouble at[3];

	if (spec == NULL)
		return FALSE;
	/* a camper (0.60) is its interior's grid, outside and in (craft-client-rv.c);
	 * (0.63) the airship's envelope is a model over its gondola's grid */
	if (spec->grid != NULL && !spec->model_over)
		return TRUE;
	at[0] = p.x + self->origin[0];
	at[1] = p.y + self->origin[1];
	at[2] = p.z + self->origin[2];
	yaw = e->yaw;
	/* the vehicle being driven draws where the local physics has it, and
	 * so does the trailer it pulls */
	if (e->id == self->vehicle && self->driving)
	{
		memcpy(at, self->vstate.pos, sizeof(at));
		yaw = self->vstate.yaw;
	}
	else if (self->driving && e->id == self->ttrailer && e->towed_by == self->vehicle)
	{
		memcpy(at, self->tstate.pos, sizeof(at));
		yaw = self->tstate.yaw;
	}
	/* a closed cab (the eye inside its box) is not drawn around its own
	 * rider: its windows are painted, and the road matters more.  (0.97) What
	 * one sees of it from the seat is: its dashboard, wheel and bonnet */
	if (!craft_client_photo_outside(self) && e->id == self->vehicle && spec->seat_height + CRAFT_CLIENT_SEATED_EYE < spec->height)
	{
		if (spec->mode == CRAFT_VEHICLE_LAND)
			draw_cab(self, spec, at, yaw);
		return TRUE;
	}
	art = art_of(spec->name);
	{
		guint8 l = (guint8)(255.0f * craft_client_light_at(self, at[0], at[1] + 0.5, at[2], self->model_shader == NULL));

		if (art < CRAFT_CLIENT_N_VEHICLES && self->vehicle_models[art].loaded)
		{
			CraftClientMachineModel *mm = &self->vehicle_models[art];
			gfloat ry = (gfloat)yaw + vehicle_art[art].yaw_offset;
			gfloat rad = ry * (gfloat)G_PI / 180.0f;
			gfloat cx = mm->centre[0] * cosf(rad) + mm->centre[1] * sinf(rad);
			gfloat cz = -mm->centre[0] * sinf(rad) + mm->centre[1] * cosf(rad);

			craft_client_model_shader(self, &mm->model);
			craft_client_draw_model(self, &mm->model,
			            (Vector3){ (gfloat)(at[0] - self->origin[0]) - cx, (gfloat)(at[1] - self->origin[1]) + mm->lift + (gfloat)spec->model_y,
			                       (gfloat)(at[2] - self->origin[2]) - cz },
			            ry, (Vector3){ mm->scale, mm->scale, mm->scale }, WHITE, (gfloat)l / 255.0f);
		}
		else
		{
			/* no model: a box its size, longer than wide */
			gfloat r = (gfloat)(yaw * G_PI / 180.0);
			gboolean along_x = fabsf(sinf(r)) > 0.7f;
			gfloat len = (gfloat)spec->half_width * 4.0f;
			Vector3 c = { (gfloat)(at[0] - self->origin[0]), (gfloat)(at[1] - self->origin[1] + spec->height * 0.5),
			              (gfloat)(at[2] - self->origin[2]) };

			craft_client_draw_cube(self, c, along_x ? len : (gfloat)spec->half_width * 2.0f, (gfloat)spec->height,
			         along_x ? (gfloat)spec->half_width * 2.0f : len, (Color){ 120, 120, 130, 255 }, l / 255.0f);
			DrawCubeWires(c, along_x ? len : (gfloat)spec->half_width * 2.0f, (gfloat)spec->height,
			              along_x ? (gfloat)spec->half_width * 2.0f : len, (Color){ 20, 20, 20, 200 });
		}
	}
	return TRUE;
}

/**
 * craft_client_vehicles_hud:
 * @self: a client
 *
 * Returns: (transfer full) (nullable): the dashboard line, or %NULL on
 *   foot
 */
gchar *
craft_client_vehicles_hud(
	CraftClient *self
){
	gdouble health;

	if (self->vehicle == 0 || self->vspec == NULL)
		return NULL;
	health = (self->vhealth_max > 0.0) ? self->vhealth / self->vhealth_max * 100.0 : 100.0;
	if (!self->driving)
		return g_strdup_printf("%s (passenger)   sneak: get out", self->vspec->label);
	{
		/* towing (0.33): what is on the hitch */
		CraftClientEntity *t = trailer_of(self, self->vehicle);
		const CraftVehicleSpec *ts = (t != NULL) ? craft_client_vehicle_spec(self, t) : NULL;
		g_autofree gchar *key = craft_config_get_string(self->config, "client.controls.keys.drive_view");
		const gchar *glyph = craft_pad_connected(self->pad) ? craft_pad_glyph(self->pad, CRAFT_KEY_DRIVE_VIEW) : NULL;
		const gchar *view = (glyph != NULL) ? glyph : key;
		g_autofree gchar *towing = (ts != NULL) ? g_strdup_printf("   towing a %s", ts->label) : g_strdup("");

		if (self->vspec->mode == CRAFT_VEHICLE_LANDER)
		{
			/* the two numbers a landing is about */
			gdouble down = -self->vstate.vy;

			if (self->vstate.on_ground)
				return g_strdup_printf("%s   landed   fuel %.0f %%   health %.0f %%   jump: engine   sneak: get out", self->vspec->label,
				                       self->vstate.fuel / MAX(self->vtank, 1.0) * 100.0, health);
			return g_strdup_printf("%s   %s %.0f   %s %.1f%s   along %.1f   fuel %.0f %%%s", self->vspec->label,
			                       self->vheight >= 0.0 ? "height" : "altitude", self->vheight >= 0.0 ? self->vheight : self->vstate.pos[1],
			                       down >= 0.0 ? "sinking" : "climbing", fabs(down),
			                       (self->vheight >= 0.0 && craft_vehicle_lander_too_fast(self->vspec, &self->vstate, self->vheight)) ? " TOO FAST: fire!" : "",
			                       self->vstate.speed, self->vstate.fuel / MAX(self->vtank, 1.0) * 100.0, self->vstate.fuel <= 0.0 ? " EMPTY" : "");
		}
		if (self->vspec->tank == 0)
			return g_strdup_printf("%s   %.0f km/h   health %.0f %%%s   %s: view   sneak: get out", self->vspec->label,
			                       fabs(self->vstate.speed) * 3.6, health, towing, view);
		return g_strdup_printf("%s   %.0f km/h   fuel %.0f %%%s   health %.0f %%%s   %s: view   sneak: get out", self->vspec->label,
		                       fabs(self->vstate.speed) * 3.6, self->vstate.fuel / MAX(self->vtank, 1.0) * 100.0,
		                       (self->vstate.fuel <= 0.0) ? " (EMPTY)" : "", health, towing, view);
	}
}
