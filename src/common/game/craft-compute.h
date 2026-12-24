/* craft-compute.h - racks, what slots into them, and their heat
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_COMPUTE_H
#define CRAFT_COMPUTE_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <libregnum.h>
#include "craft-item.h"

G_BEGIN_DECLS

/**
 * CRAFT_RACK_MAX_UNITS:
 *
 * The most height units (U) a rack may have, and so the most slots.
 */
#define CRAFT_RACK_MAX_UNITS (64)

/**
 * CRAFT_COMPUTE_MAX_LEVEL:
 *
 * The highest level of server.
 */
#define CRAFT_COMPUTE_MAX_LEVEL (5)

/**
 * CraftRackKind:
 * @CRAFT_RACK_KIND_CPU: a server for programs, services and projects
 * @CRAFT_RACK_KIND_GPU: a server for AI and mining
 * @CRAFT_RACK_KIND_STORAGE: a server that keeps files
 * @CRAFT_RACK_KIND_POWER: a power strip: the rack may draw more
 * @CRAFT_RACK_KIND_BATTERY: carries the rack through a short outage
 * @CRAFT_RACK_KIND_BLANK: a panel over a gap, so the rack cools better
 * @CRAFT_RACK_KIND_SWITCH: makes its network ten times as fast
 * @CRAFT_RACK_KIND_ROUTER: a gateway in a rack
 * @CRAFT_RACK_KIND_FIREWALL: keeps intruders out (0.89)
 *
 * What a piece of rack gear is.
 */
typedef enum
{
	CRAFT_RACK_KIND_CPU,
	CRAFT_RACK_KIND_GPU,
	CRAFT_RACK_KIND_STORAGE,
	CRAFT_RACK_KIND_POWER,
	CRAFT_RACK_KIND_BATTERY,
	CRAFT_RACK_KIND_BLANK,
	CRAFT_RACK_KIND_SWITCH,
	CRAFT_RACK_KIND_ROUTER,
	CRAFT_RACK_KIND_FIREWALL
} CraftRackKind;

/**
 * CraftRackJob:
 * @CRAFT_RACK_JOB_ANY: whatever needs it most
 * @CRAFT_RACK_JOB_AI: only AI
 * @CRAFT_RACK_JOB_PROJECT: only compute projects
 * @CRAFT_RACK_JOB_RENT: only renters
 * @CRAFT_RACK_JOB_HOST: only programs and services
 * @CRAFT_RACK_JOB_MINE: only mining
 *
 * What a server is kept for (set in its rack's window).
 */
typedef enum
{
	CRAFT_RACK_JOB_ANY,
	CRAFT_RACK_JOB_AI,
	CRAFT_RACK_JOB_PROJECT,
	CRAFT_RACK_JOB_RENT,
	CRAFT_RACK_JOB_HOST,
	CRAFT_RACK_JOB_MINE,
	CRAFT_RACK_N_JOBS
} CraftRackJob;

/**
 * CraftServerState:
 * @CRAFT_SERVER_STATE_OFF: switched off, or its rack is
 * @CRAFT_SERVER_STATE_IDLE: running, nothing to do
 * @CRAFT_SERVER_STATE_BUSY: computing
 * @CRAFT_SERVER_STATE_TROUBLE: it should run and cannot
 *
 * What a server's lights show.
 */
typedef enum
{
	CRAFT_SERVER_STATE_OFF,
	CRAFT_SERVER_STATE_IDLE,
	CRAFT_SERVER_STATE_BUSY,
	CRAFT_SERVER_STATE_TROUBLE
} CraftServerState;

/**
 * CraftRackSpec:
 * @block: the block of its lowest cell
 * @label: what players read
 * @units: its height in units
 * @max_watts: the most it draws without power strips
 * @passive: watts it loses by itself for every degree above the air
 * @mass: joules that warm it by a degree
 * @liquid: it has pipe connections, and cools only by them
 * @open: a frame without doors
 * @base: blocks from its bottom to its lowest unit
 * @front: blocks its front is set back from the block's front face
 * @cpu: TF of CPU compute built in (a workstation)
 * @gpu: TF of GPU compute built in
 * @watts: what the built-in machine draws
 *
 * One kind of rack.  A workstation is a rack of no units with a machine
 * built in.
 */
typedef struct
{
	guint16   block;
	gchar    *label;
	guint     units;
	gdouble   max_watts;
	gdouble   passive;
	gdouble   mass;
	gboolean  liquid;
	gboolean  open;
	gdouble   base;
	gdouble   front;
	gdouble   cpu;
	gdouble   gpu;
	gdouble   watts;
} CraftRackSpec;

/**
 * CRAFT_RACK_UNIT_HEIGHT:
 *
 * A height unit in blocks: 42 of them, a foot and a roof are two blocks.
 */
#define CRAFT_RACK_UNIT_HEIGHT (0.0438)

/**
 * CraftComputeProject:
 * @id: its name in commands and saves
 * @label: what players read
 * @what: what finishing it does
 * @gpu: whether it needs GPU compute (else CPU)
 * @cost: TF-hours of the first level; each further one costs four times that
 * @bonus: what each level adds to what it betters
 *
 * Something to compute with a lasting reward.
 */
typedef struct
{
	gchar    *id;
	gchar    *label;
	gchar    *what;
	gboolean  gpu;
	gdouble   cost;
	gdouble   bonus;
} CraftComputeProject;

/**
 * CRAFT_COMPUTE_PROJECT_LEVELS:
 *
 * How often a project can be done.
 */
#define CRAFT_COMPUTE_PROJECT_LEVELS (5)

/**
 * CraftGearSpec:
 * @item: the item
 * @label: what players read
 * @kind: a #CraftRackKind
 * @level: 1 to %CRAFT_COMPUTE_MAX_LEVEL (servers), else 0
 * @units: its height in units
 * @cpu: TF of CPU compute
 * @gpu: TF of GPU compute
 * @storage: GB
 * @watts: what it draws at full load; a power strip: what it adds
 * @battery: Wh a battery unit holds
 * @liquid: it needs a liquid rack
 *
 * One kind of thing that slots into a rack.
 */
typedef struct
{
	guint16        item;
	gchar         *label;
	CraftRackKind  kind;
	guint          level;
	guint          units;
	gdouble        cpu;
	gdouble        gpu;
	gdouble        storage;
	gdouble        watts;
	gdouble        battery;
	gboolean       liquid;
} CraftGearSpec;

/**
 * CraftCoolerSpec:
 * @block: its block
 * @label: what players read
 * @watts: heat it takes away (a tower or radiator: heat it lets out)
 * @draws: electricity it needs at full work
 * @water: mB of water a second at full work
 * @reach: blocks
 * @chills: it cools liquid racks, not the air
 * @rejects: it only lets out the heat others bring
 * @airless: it works without an atmosphere
 *
 * One kind of cooling machine.
 */
typedef struct
{
	guint16   block;
	gchar    *label;
	gdouble   watts;
	gdouble   draws;
	gdouble   water;
	gdouble   reach;
	gboolean  chills;
	gboolean  rejects;
	gboolean  airless;
} CraftCoolerSpec;

/**
 * CraftServerSettings:
 * @serial: the server's own number, 0 before it was ever slotted
 * @job: what it is kept for
 * @priority: 0 (first to be switched off) to 3
 * @limit: 0 full power, 1 three quarters, 2 half, 3 a quarter
 * @off: switched off by hand
 *
 * What a server remembers wherever it goes: the data word of its stack.
 */
typedef struct
{
	guint32       serial;
	CraftRackJob  job;
	guint         priority;
	guint         limit;
	gboolean      off;
} CraftServerSettings;

/**
 * CRAFT_SERVER_MAX_SERIAL:
 *
 * The highest serial number a server can have.
 */
#define CRAFT_SERVER_MAX_SERIAL (0x3fffff)

#define CRAFT_TYPE_COMPUTE_TABLE (craft_compute_table_get_type())
G_DECLARE_FINAL_TYPE(CraftComputeTable, craft_compute_table, CRAFT, COMPUTE_TABLE, GObject)

CraftComputeTable *
craft_compute_table_load(
	const gchar            *data_dir,
	CraftItemRegistry      *items,
	LrgVoxelBlockRegistry  *blocks,
	GError                **error
);

const CraftRackSpec *
craft_compute_table_get_rack(
	CraftComputeTable *self,
	guint16            block
);

const CraftGearSpec *
craft_compute_table_get_gear(
	CraftComputeTable *self,
	guint16            item
);

const CraftCoolerSpec *
craft_compute_table_get_cooler(
	CraftComputeTable *self,
	guint16            block
);

guint
craft_compute_table_get_n_gear(
	CraftComputeTable *self
);

const CraftGearSpec *
craft_compute_table_get_gear_at(
	CraftComputeTable *self,
	guint              index
);

guint
craft_compute_table_get_n_projects(
	CraftComputeTable *self
);

const CraftComputeProject *
craft_compute_table_get_project(
	CraftComputeTable *self,
	guint              index
);

gint
craft_compute_table_find_project(
	CraftComputeTable *self,
	const gchar       *id
);

gdouble
craft_compute_project_cost(
	const CraftComputeProject *project,
	guint                      level
);

gint
craft_compute_rack_aim(
	const CraftRackSpec *rack,
	gint                 facing,
	const gdouble       *eye,
	const gdouble       *dir
);

gboolean
craft_compute_rack_fits(
	CraftComputeTable    *self,
	const CraftRackSpec  *rack,
	const CraftItemStack *slots,
	guint                 unit,
	guint16               item,
	const gchar         **why
);

gboolean
craft_compute_gear_runs(
	const CraftGearSpec *gear
);

gint
craft_compute_rack_find(
	CraftComputeTable    *self,
	const CraftRackSpec  *rack,
	const CraftItemStack *slots,
	guint                 near_unit,
	guint16               item
);

gint
craft_compute_rack_at(
	CraftComputeTable    *self,
	const CraftRackSpec  *rack,
	const CraftItemStack *slots,
	guint                 unit
);

gdouble
craft_compute_rack_gaps(
	CraftComputeTable    *self,
	const CraftRackSpec  *rack,
	const CraftItemStack *slots
);

guint32
craft_server_settings_pack(
	const CraftServerSettings *settings
);

void
craft_server_settings_unpack(
	guint32              data,
	CraftServerSettings *settings
);

const gchar *
craft_rack_job_to_string(
	CraftRackJob job
);

gboolean
craft_rack_job_from_string(
	const gchar  *text,
	CraftRackJob *job
);

/**
 * CRAFT_COMPUTE_HOT:
 *
 * Degrees Celsius above which a rack slows down.
 */
#define CRAFT_COMPUTE_HOT (75.0)

/**
 * CRAFT_COMPUTE_TRIP:
 *
 * Degrees Celsius at which its emergency shutoff opens.
 */
#define CRAFT_COMPUTE_TRIP (90.0)

/**
 * CRAFT_COMPUTE_FIRE:
 *
 * Degrees Celsius at which a rack without that shutoff catches fire.
 */
#define CRAFT_COMPUTE_FIRE (120.0)

gdouble
craft_compute_heat_step(
	const CraftRackSpec *rack,
	gdouble              temperature,
	gdouble              ambient,
	gdouble              watts,
	gdouble              cooling,
	gdouble              gaps,
	gdouble              dt
);

gdouble
craft_compute_throttle(
	gdouble temperature
);

G_END_DECLS

#endif /* CRAFT_COMPUTE_H */
