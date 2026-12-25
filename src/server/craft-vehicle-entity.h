/* craft-vehicle-entity.h - a vehicle in the world: motorcycle, ATV,
 * truck, boat, minecart
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_VEHICLE_ENTITY_H
#define CRAFT_VEHICLE_ENTITY_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include "craft-entity.h"
#include "craft-block-entity.h"
#include "../common/game/craft-vehicle.h"

G_BEGIN_DECLS

/**
 * CraftVehicleGround:
 *
 * What wheels, hulls and minecarts make of every block of a registry
 * (grip, speed, rails, water), worked out once.
 */
typedef struct _CraftVehicleGround CraftVehicleGround;

/* its flight as the server judges it (craft-vehicles.c): the vehicle's and not
 * its driver's, who may get out and in again (0.93) */
typedef struct
{
	gboolean known;
	gdouble  air;       /* seconds without ground under it */
	gdouble  from;      /* where that began */
	gint64   left_at;   /* when its driver got out (monotonic) */
	gdouble  credit[3]; /* what the driver might still have moved then */
} CraftVehicleFlight;

CraftVehicleGround *
craft_vehicle_ground_new(
	LrgVoxelBlockRegistry *registry
);

void
craft_vehicle_ground_free(
	CraftVehicleGround *self
);

void
craft_vehicle_ground_cell(
	CraftVehicleGround *self,
	guint16             id,
	guint16             state,
	CraftVehicleCell   *out
);

void
craft_vehicle_ground_probe(
	gint              x,
	gint              y,
	gint              z,
	CraftVehicleCell *out,
	gpointer          data
);

/**
 * CraftVehicleProbeData:
 * @ground: the registry's ground table
 * @world: the world to read
 *
 * What craft_vehicle_ground_probe() reads (unloaded blocks are solid).
 */
typedef struct
{
	CraftVehicleGround *ground;
	LrgVoxelWorld      *world;
} CraftVehicleProbeData;

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftVehicleGround, craft_vehicle_ground_free)

#define CRAFT_TYPE_VEHICLE (craft_vehicle_get_type())
G_DECLARE_FINAL_TYPE(CraftVehicle, craft_vehicle, CRAFT, VEHICLE, CraftEntity)

CraftVehicle *
craft_vehicle_new(
	const CraftVehicleSpec *spec,
	CraftItemRegistry      *items
);

const CraftVehicleSpec *
craft_vehicle_get_spec(
	CraftVehicle *self
);

void
craft_vehicle_get_state(
	CraftVehicle      *self,
	CraftVehicleState *out
);

void
craft_vehicle_set_state(
	CraftVehicle            *self,
	const CraftVehicleState *state
);

gdouble
craft_vehicle_get_fuel(
	CraftVehicle *self
);

gdouble
craft_vehicle_add_fuel(
	CraftVehicle *self,
	gdouble       mb
);

guint
craft_vehicle_get_rider(
	CraftVehicle *self,
	guint         seat
);

void
craft_vehicle_set_rider(
	CraftVehicle *self,
	guint         seat,
	guint         session
);

CraftBlockEntity *
craft_vehicle_get_cargo(
	CraftVehicle *self
);

void
craft_vehicle_set_hit_by_player(
	CraftVehicle *self,
	gboolean      by_player
);

gboolean
craft_vehicle_was_hit_by_player(
	CraftVehicle *self
);

guint
craft_vehicle_get_towing(
	CraftVehicle *self
);

void
craft_vehicle_set_towing(
	CraftVehicle *self,
	guint         trailer
);

guint
craft_vehicle_get_towed_by(
	CraftVehicle *self
);

void
craft_vehicle_set_towed_by(
	CraftVehicle *self,
	guint         tug
);

gboolean
craft_vehicle_get_lights(
	CraftVehicle *self
);

void
craft_vehicle_set_lights(
	CraftVehicle *self,
	gboolean      on
);

CraftVehicleFlight *
craft_vehicle_flight(
	CraftVehicle *self
);

guint64
craft_vehicle_get_uid(
	CraftVehicle *self
);

void
craft_vehicle_set_uid(
	CraftVehicle *self,
	guint64       uid
);

guint64
craft_vehicle_get_tug_uid(
	CraftVehicle *self
);

void
craft_vehicle_set_tug_uid(
	CraftVehicle *self,
	guint64       tug_uid
);

gpointer
craft_vehicle_get_camper(
	CraftVehicle *self
);

void
craft_vehicle_set_camper(
	CraftVehicle *self,
	gpointer      camper
);

void
craft_vehicle_set_autopilot(
	CraftVehicle *self,
	gboolean      on,
	gdouble       throttle,
	gdouble       steer,
	gdouble       lift
);

/* (the server's side, src/server/craft-vehicles.c) */
CraftVehicleGround *
craft_entity_tick_vehicle_ground(
	CraftEntityTick *ctx
);

void
craft_vehicles_destroyed(
	CraftEntityTick *ctx,
	CraftVehicle    *vehicle
);

gboolean
craft_vehicles_tug_present(
	CraftEntityTick *ctx,
	guint            tug,
	guint            trailer
);

G_END_DECLS

#endif /* CRAFT_VEHICLE_ENTITY_H */
