/* craft-power.h - electricity: devices, networks and the solver
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_POWER_H
#define CRAFT_POWER_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>
#include "craft-block-entity.h"

G_BEGIN_DECLS

/**
 * CraftPowerCurrent:
 * @CRAFT_POWER_DC: direct current
 * @CRAFT_POWER_AC: alternating current
 * @CRAFT_POWER_ANY: either (a load with a universal supply)
 *
 * What a wire carries or a port takes or gives.
 */
typedef enum
{
	CRAFT_POWER_DC = 1,
	CRAFT_POWER_AC = 2,
	CRAFT_POWER_ANY = 3
} CraftPowerCurrent;

/**
 * CraftPowerRole:
 * @CRAFT_POWER_ROLE_SOURCE: gives power and sets its network's voltage
 *   (generators, panels, a converter's output)
 * @CRAFT_POWER_ROLE_STORAGE: gives and takes, and sets the voltage
 *   (batteries)
 * @CRAFT_POWER_ROLE_LOAD: takes power within a voltage range (lamps,
 *   machines, a converter's input)
 *
 * What a port does on its network.
 */
typedef enum
{
	CRAFT_POWER_ROLE_SOURCE,
	CRAFT_POWER_ROLE_STORAGE,
	CRAFT_POWER_ROLE_LOAD
} CraftPowerRole;

/**
 * CraftPowerFault:
 * @CRAFT_POWER_FAULT_NONE: working
 * @CRAFT_POWER_FAULT_UNCONNECTED: the port touches no wire
 * @CRAFT_POWER_FAULT_NO_VOLTAGE: its network has no source
 * @CRAFT_POWER_FAULT_WRONG_CURRENT: AC on a DC port or the other way
 * @CRAFT_POWER_FAULT_UNDERVOLTAGE: the network's voltage is below the
 *   port's range
 * @CRAFT_POWER_FAULT_OVERVOLTAGE: above it
 * @CRAFT_POWER_FAULT_CONFLICT: the network's sources set different
 *   voltages
 * @CRAFT_POWER_FAULT_OVERLOAD: the wire carries more than its ampacity
 * @CRAFT_POWER_FAULT_INSULATION: the voltage is more than the wire's
 *   insulation takes
 * @CRAFT_POWER_FAULT_TRIPPED: a breaker or fuse opened
 * @CRAFT_POWER_FAULT_BURNT: the device burnt out
 *
 * Why a port does not work.
 */
typedef enum
{
	CRAFT_POWER_FAULT_NONE,
	CRAFT_POWER_FAULT_UNCONNECTED,
	CRAFT_POWER_FAULT_NO_VOLTAGE,
	CRAFT_POWER_FAULT_WRONG_CURRENT,
	CRAFT_POWER_FAULT_UNDERVOLTAGE,
	CRAFT_POWER_FAULT_OVERVOLTAGE,
	CRAFT_POWER_FAULT_CONFLICT,
	CRAFT_POWER_FAULT_OVERLOAD,
	CRAFT_POWER_FAULT_INSULATION,
	CRAFT_POWER_FAULT_TRIPPED,
	CRAFT_POWER_FAULT_BURNT
} CraftPowerFault;

/**
 * CraftPowerFailures:
 * @CRAFT_POWER_FAILURES_FORGIVING: nothing breaks: overloads brown out,
 *   wrong voltages and currents simply do not work
 * @CRAFT_POWER_FAILURES_DAMAGE: overloaded wire without a breaker melts
 *   (and may start a fire); overvoltage burns devices out
 * @CRAFT_POWER_FAILURES_HARSH: as damage, and burning devices and
 *   overloaded high-voltage lines explode
 *
 * What miswiring does (server.power.failures_survival and
 * failures_creative, by the world's game mode).
 */
typedef enum
{
	CRAFT_POWER_FAILURES_FORGIVING,
	CRAFT_POWER_FAILURES_DAMAGE,
	CRAFT_POWER_FAILURES_HARSH
} CraftPowerFailures;

/**
 * CRAFT_POWER_FACES_ALL:
 *
 * A port that connects on every face.
 */
#define CRAFT_POWER_FACES_ALL (0x3f)

/**
 * CRAFT_POWER_FACES_BACK:
 *
 * A port on the face opposite the one a facing block looks out of (a
 * converter's input).  The solver turns it into a direction by the
 * block's facing.
 */
#define CRAFT_POWER_FACES_BACK (0x40)

/**
 * CRAFT_POWER_FACES_FRONT:
 *
 * A port on the face a facing block looks out of (a converter's output).
 */
#define CRAFT_POWER_FACES_FRONT (0x80)

/**
 * CRAFT_POWER_FACE_DOWN:
 *
 * The -Y face alone (a wind turbine on its tower).
 */
#define CRAFT_POWER_FACE_DOWN (0x08)

/**
 * CraftPowerPort:
 * @role: what the port does
 * @current: what it gives or takes
 * @voltage: the voltage a port sets: a source's or a battery's, or a load
 *   that regulates its network (an MPPT input); 0 for a source that
 *   follows its network within @min_voltage..@max_voltage (solar, wind)
 * @min_voltage: the lowest voltage a load port works on
 * @max_voltage: the highest (above 110 % of it the device burns, by the
 *   failure mode)
 * @faces: which neighbours it connects to, a bit per direction in the
 *   order +X, -X, +Y, -Y, +Z, -Z (%CRAFT_POWER_FACES_ALL)
 *
 * One side of a device.  A device has one port, or two (a converter:
 * input and output).
 */
typedef struct
{
	CraftPowerRole    role;
	CraftPowerCurrent current;
	gdouble           voltage;
	gdouble           min_voltage;
	gdouble           max_voltage;
	guint8            faces;
} CraftPowerPort;

/**
 * CraftPowerFlow:
 * @given: watts delivered to the port this tick (a load or a charging
 *   battery)
 * @taken: watts drawn from it (a source or a discharging battery)
 * @voltage: its network's voltage (0 without one)
 * @fault: why it does not work, if it does not
 * @network: an id for its network this tick (0: none)
 * @asked: for a source port, its share of what its network wanted (its
 *   loads, charging and line loss), which may be more than it could give
 *   (a breaker trips on it)
 * @current: what the wire carries, %CRAFT_POWER_AC or %CRAFT_POWER_DC
 *
 * What the solver settled for one port in one tick.
 */
typedef struct
{
	gdouble           given;
	gdouble           taken;
	gdouble           voltage;
	CraftPowerFault   fault;
	guint             network;
	gdouble           asked;
	CraftPowerCurrent current;
} CraftPowerFlow;

#define CRAFT_TYPE_POWER_DEVICE (craft_power_device_get_type())
G_DECLARE_INTERFACE(CraftPowerDevice, craft_power_device, CRAFT, POWER_DEVICE, GObject)

/**
 * CraftPowerDeviceInterface:
 * @parent_iface: the parent interface
 * @get_ports: fills @ports (room for two) and returns how many there are
 * @offer: watts a source or storage port can give this tick
 * @want: watts a load or storage port would take this tick
 * @settle: what it got and gave; a device updates itself here
 * @configure: (nullable): a wrench's use: cycles a setting and returns a
 *   line for the player (or %NULL when there is nothing to set)
 * @toggle: (nullable): an empty hand's use: switches, resets a breaker;
 *   returns a line for the player or %NULL
 *
 * A block entity that makes, stores, converts or uses electricity.  The
 * region's solver calls these on the region's thread, once a tick, before
 * the block entities tick.
 */
struct _CraftPowerDeviceInterface
{
	GTypeInterface parent_iface;

	guint    (*get_ports) (CraftPowerDevice     *self,
	                       CraftPowerPort       *ports);
	gdouble  (*offer)     (CraftPowerDevice     *self,
	                       guint                 port,
	                       gdouble               dt);
	gdouble  (*want)      (CraftPowerDevice     *self,
	                       guint                 port,
	                       gdouble               dt);
	void     (*settle)    (CraftPowerDevice     *self,
	                       guint                 port,
	                       const CraftPowerFlow *flow,
	                       gdouble               dt);
	gchar   *(*configure) (CraftPowerDevice     *self);
	gchar   *(*toggle)    (CraftPowerDevice     *self);
	gdouble (*could)        (CraftPowerDevice *self, guint port, gdouble dt);
};

guint
craft_power_device_get_ports(
	CraftPowerDevice *self,
	CraftPowerPort   *ports
);

gdouble
craft_power_device_could(
	CraftPowerDevice *self,
	guint             port,
	gdouble           dt
);

gdouble
craft_power_device_offer(
	CraftPowerDevice *self,
	guint             port,
	gdouble           dt
);

gdouble
craft_power_device_want(
	CraftPowerDevice *self,
	guint             port,
	gdouble           dt
);

void
craft_power_device_settle(
	CraftPowerDevice     *self,
	guint                 port,
	const CraftPowerFlow *flow,
	gdouble               dt
);

gchar *
craft_power_device_configure(
	CraftPowerDevice *self
);

gchar *
craft_power_device_toggle(
	CraftPowerDevice *self
);

const gchar *
craft_power_fault_to_string(
	CraftPowerFault fault
);

gboolean
craft_power_failures_from_string(
	const gchar        *text,
	CraftPowerFailures *out
);

/* ── the table (data/power.yaml) ─────────────────────────────────────── */

/**
 * CraftPowerWire:
 * @block: the conductor block's name (interned)
 * @label: what players read
 * @current: what it carries
 * @max_voltage: its insulation's limit
 * @ampacity: amperes it carries without overheating
 * @resistance: ohms per block
 *
 * One kind of conductor.
 */
typedef struct
{
	const gchar       *block;
	gchar             *label;
	CraftPowerCurrent  current;
	gdouble            max_voltage;
	gdouble            ampacity;
	gdouble            resistance;
} CraftPowerWire;

/**
 * CraftPowerKind:
 * @CRAFT_POWER_KIND_GENERATOR: burns fuel
 * @CRAFT_POWER_KIND_SOLAR: a solar panel
 * @CRAFT_POWER_KIND_WIND: a wind turbine's nacelle
 * @CRAFT_POWER_KIND_BATTERY: stores energy
 * @CRAFT_POWER_KIND_CONVERTER: inverter, rectifier, transformer, DC-DC,
 *   charge controller
 * @CRAFT_POWER_KIND_BREAKER: trips on overload, resettable
 * @CRAFT_POWER_KIND_FUSE: blows on overload, for good
 * @CRAFT_POWER_KIND_SWITCH: switched by hand or computer
 * @CRAFT_POWER_KIND_DAYLIGHT: a switch that is on at night
 * @CRAFT_POWER_KIND_METER: counts what passes
 * @CRAFT_POWER_KIND_LAMP: light while powered
 * @CRAFT_POWER_KIND_FURNACE: an electric furnace
 * @CRAFT_POWER_KIND_PUMP: a water pump
 * @CRAFT_POWER_KIND_MACHINE: a device with its own class (pumpjack,
 *   refinery, computer) that only takes its spec from the table
 * @CRAFT_POWER_KIND_WORK_LIGHT: a portable light with its own battery
 *   (0.33): runs from a powered cord touching it (and charges), else
 *   from the battery; switched by hand; its charge goes with it when it
 *   is picked up
 * @CRAFT_POWER_KIND_CRAFTER: an auto-crafter (0.35): crafts its grid's
 *   recipe once a second while powered
 * @CRAFT_POWER_KIND_GEOTHERMAL: a generator that runs, with no fuel,
 *   while it stands on a geothermal vent (the Deep, 0.31)
 *
 * What a device in data/power.yaml is.
 */
typedef enum
{
	CRAFT_POWER_KIND_GENERATOR,
	CRAFT_POWER_KIND_SOLAR,
	CRAFT_POWER_KIND_WIND,
	CRAFT_POWER_KIND_BATTERY,
	CRAFT_POWER_KIND_CONVERTER,
	CRAFT_POWER_KIND_BREAKER,
	CRAFT_POWER_KIND_FUSE,
	CRAFT_POWER_KIND_SWITCH,
	CRAFT_POWER_KIND_DAYLIGHT,
	CRAFT_POWER_KIND_METER,
	CRAFT_POWER_KIND_LAMP,
	CRAFT_POWER_KIND_FURNACE,
	CRAFT_POWER_KIND_PUMP,
	CRAFT_POWER_KIND_MACHINE,
	CRAFT_POWER_KIND_GEOTHERMAL,
	CRAFT_POWER_KIND_WORK_LIGHT,
	CRAFT_POWER_KIND_CRAFTER
} CraftPowerKind;

/**
 * CraftPowerSpec:
 * @block: the device's block (interned)
 * @label: what players read
 * @kind: what it is
 * @current: what it makes or takes (for a converter: its output)
 * @in_current: a converter's input
 * @voltage: a source's voltage
 * @min_voltage: a load's (or a converter input's) range
 * @max_voltage: its top
 * @watts: rated power
 * @efficiency: fuel to electricity, round trip, or conversion
 * @capacity: a battery's watt-hours
 * @settings: (element-type gdouble): what a wrench cycles through:
 *   voltages (batteries, converter outputs) or amperes (breakers, fuses);
 *   for a converter whose input follows its output setting,
 *   @in_settings has the matching input voltages
 * @in_settings: (element-type gdouble) (nullable): see @settings
 * @fuels: (element-type utf8): interned fluid names a generator burns
 * @solid_fuel: a generator burns furnace fuels too
 * @rated_wind: wind (m/s) a turbine gives @watts at
 * @cut_in: wind (m/s) below which it gives nothing
 * @tower: the block a turbine's tower is made of (interned)
 * @min_tower: tower sections it needs under it
 * @blades: the blade item (interned)
 * @rate: a pump's millibuckets a tick
 * @in_regulate: the voltage a converter's input holds its network at (an
 *   MPPT charge controller; 0 for none)
 *
 * One device of data/power.yaml.
 */
typedef struct
{
	const gchar       *block;
	gchar             *label;
	CraftPowerKind     kind;
	CraftPowerCurrent  current;
	CraftPowerCurrent  in_current;
	gdouble            voltage;
	gdouble            min_voltage;
	gdouble            max_voltage;
	gdouble            watts;
	gdouble            efficiency;
	gdouble            capacity;
	GArray            *settings;
	GArray            *in_settings;
	GPtrArray         *fuels;
	gboolean           solid_fuel;
	gchar             *fuel_item;    /* (owned) (nullable) (0.91) the only solid it burns */
	gdouble            fuel_heat;    /* joules in one of those */
	gdouble            rated_wind;
	gdouble            cut_in;
	const gchar       *tower;
	guint              min_tower;
	const gchar       *blades;
	guint              rate;
	gdouble            in_regulate;
} CraftPowerSpec;

#define CRAFT_TYPE_POWER_TABLE (craft_power_table_get_type())
G_DECLARE_FINAL_TYPE(CraftPowerTable, craft_power_table, CRAFT, POWER_TABLE, GObject)

CraftPowerTable *
craft_power_table_load(
	const gchar  *path,
	GError      **error
);

const CraftPowerWire *
craft_power_table_get_wire(
	CraftPowerTable *self,
	const gchar     *block
);

const CraftPowerSpec *
craft_power_table_get_spec(
	CraftPowerTable *self,
	const gchar     *block
);

guint
craft_power_table_get_n_wires(
	CraftPowerTable *self
);

const CraftPowerWire *
craft_power_table_get_wire_at(
	CraftPowerTable *self,
	guint            index
);

/* ── the devices of data/power.yaml ──────────────────────────────────── */

/**
 * CraftPowerEnvironment:
 * @daylight: 0 (night) .. 1 (noon sun overhead)
 * @wind: wind at 10 m above the ground, m/s
 * @night: the sun is down (a daylight switch closes)
 * @vent: a geothermal vent is under the device (only its own copy says)
 *
 * What the region's solver tells the devices about the world each tick
 * (each device then sees them through its own weather: clouds dim the
 * sun, storms and winter blow harder).
 */
typedef struct
{
	gdouble  daylight;
	gdouble  wind;
	gboolean night;
	gboolean vent;
} CraftPowerEnvironment;

#define CRAFT_TYPE_POWER_UNIT (craft_power_unit_get_type())
G_DECLARE_FINAL_TYPE(CraftPowerUnit, craft_power_unit, CRAFT, POWER_UNIT, CraftBlockEntity)

CraftBlockEntity *
craft_power_unit_new(
	const CraftPowerSpec *spec,
	CraftItemRegistry    *items,
	CraftSmeltingTable   *smelting
);

const CraftPowerSpec *
craft_power_unit_get_spec(
	CraftPowerUnit *self
);

guint16
craft_power_unit_get_pattern(
	CraftPowerUnit *self,
	guint           slot
);

guint16
craft_power_unit_get_crafting(
	CraftPowerUnit *self,
	guint          *made_out
);

void
craft_power_unit_set_charge(
	CraftPowerUnit *self,
	gdouble         fraction
);

gdouble
craft_power_unit_get_charge(
	CraftPowerUnit *self
);

gdouble
craft_power_unit_get_setting(
	CraftPowerUnit *self
);

gboolean
craft_power_unit_is_on(
	CraftPowerUnit *self
);

void
craft_power_unit_set_on(
	CraftPowerUnit *self,
	gboolean        on
);

gdouble
craft_power_unit_get_metered(
	CraftPowerUnit *self
);

void
craft_power_unit_get_flow(
	CraftPowerUnit *self,
	guint           port,
	CraftPowerFlow *flow
);

void
craft_power_unit_set_environment(
	CraftPowerUnit              *self,
	const CraftPowerEnvironment *env,
	guint                        tower,
	gboolean                     sky
);

/* ── networks, for tests and tools (the server's solver is private) ──── */

/**
 * CraftPowerNode:
 * @device: (nullable): a device on the network (a port of it), or %NULL
 *   for a stretch of wire
 * @port: which of the device's ports
 * @shared: it is on several networks: the solver leaves settling it to the
 *   caller, who does it once with the sum
 * @used: watts it has given the others of them this tick
 * @got: watts it has been given by the others of them (a battery)
 *
 * One member of a network handed to craft_power_solve().
 */
typedef struct
{
	CraftPowerDevice *device;
	guint             port;
	gboolean          shared;
	gdouble           used;
	gdouble           got;
} CraftPowerNode;

/**
 * CraftPowerReport:
 * @voltage: the network's voltage (0: none)
 * @supply: watts its sources and batteries gave
 * @demand: watts its loads asked for
 * @delivered: watts its loads and charging batteries got
 * @loss: watts lost in the wire
 * @current: amperes in the wire
 * @fault: what is wrong with the whole network
 * @overloaded: the current is over the wire's ampacity
 *
 * What craft_power_solve() worked out for one network.
 */
typedef struct
{
	gdouble          voltage;
	gdouble          supply;
	gdouble          demand;
	gdouble          delivered;
	gdouble          loss;
	gdouble          current;
	CraftPowerFault  fault;
	gboolean         overloaded;
} CraftPowerReport;

void
craft_power_solve(
	const CraftPowerWire *wire,
	guint                 length,
	const CraftPowerNode *nodes,
	guint                 n_nodes,
	gdouble               dt,
	CraftPowerFailures    failures,
	guint                 network,
	CraftPowerFlow       *flows,
	CraftPowerReport     *report
);

CraftPowerTable *
craft_power_table_get_default(void);

gchar *
craft_power_trouble(
	const CraftPowerSpec *spec,
	CraftPowerFault       fault,
	gdouble               volts
);

G_END_DECLS

#endif /* CRAFT_POWER_H */
