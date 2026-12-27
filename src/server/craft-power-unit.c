/* craft-power-unit.c - the devices of data/power.yaml as block entities
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * One final type, CraftPowerUnit, plays every device data/power.yaml lists
 * by its kind (CraftPowerSpec); machines with code of their own (pumpjack,
 * refinery, computer) implement CraftPowerDevice themselves.
 *
 *   generator   burns fuel as its network takes power: fluid fuel (from
 *               pipes or a canister in slot 0) and, for some, furnace
 *               fuel in slot 0; empty canisters go to slot 1.  Energy per
 *               millibucket is the fuel's real heat of combustion (about
 *               34-40 kJ per mL) times the generator's efficiency.
 *   solar       the spec's watts times the daylight, when the sky above is
 *               open.
 *   wind        a nacelle on top of at least min-tower tower blocks with
 *               three blades in its slots; the wind grows with height
 *               (the 1/7 power law) and power with its cube between the
 *               cut-in and rated wind, nothing above 25 m/s (storm stop).
 *   battery     stores watt-hours at a voltage a wrench sets; the round
 *               trip loses (1 - efficiency), half each way.
 *   converter   input on the back face, output on the front; a one-tick
 *               store between them, so its output gives what its input
 *               took (times the efficiency) a tick earlier.
 *   breaker...  a converter at 100 % that passes the input's current and
 *               voltage on: a breaker trips when its output is asked for
 *               more than its rating for a second (use it to reset); a
 *               fuse blows at once and for good; a switch passes while on;
 *               a daylight switch while the sun is down; a meter counts.
 *   lamp        lit (state bit 0, which libregnum makes emit) while it
 *               gets at least half its watts.
 *   furnace     smelts slot 0 into slot 1 in half a furnace's time while
 *               fully powered.
 *   pump        takes water from the fluid under it into pipes.
 *   crafter     (0.35) an auto-crafter: nine grid slots and an output.
 *               A grid slot keeps the first item put in it as its
 *               pattern (a wrench clears the patterns of empty slots);
 *               inserters and pipes fill only patterned slots, the
 *               emptiest first.  While it gets 90 % of its watts it
 *               crafts the grid's recipe once a second into the output
 *               (a stack of 64 at most), taking one from each slot.
 *   work light  (0.33) a lamp with a battery: switched by hand; while on
 *               it lights from a powered cord touching it, and from its
 *               battery when there is none (or too little); any power it
 *               gets beyond the lamp charges the battery (up to its watts
 *               again).  Lit while on with power from either.
 */

#include "librecraft.h"

#include <math.h>
#include <string.h>

/* furnace fuel: joules of heat per tick a fuel burns in a furnace (coal,
 * 1600 ticks, is then 24 MJ: about a kilogram of it) */
#define SOLID_FUEL_J_PER_TICK (15000.0)
#define FUEL_TANK_MB          (4000)
#define CANISTER_MB           (1000)
/* a breaker trips after this long asked for more than its rating */
#define TRIP_SECONDS          (1.0)
/* a converter's store: this many ticks of its rating */
#define STORE_TICKS           (1.5)
#define WIND_CUT_OUT          (25.0)
#define RUN_HOLD              (40)
/* an auto-crafter (0.35): nine grid slots, then its output */
#define CRAFTER_GRID          (9)
#define CRAFTER_OUT           (9)
#define CRAFTER_SLOTS         (10)

struct _CraftPowerUnit
{
	CraftBlockEntity       parent_instance;

	const CraftPowerSpec  *spec;          /* owned by the default table, which lives forever */
	CraftItemRegistry     *items;         /* (owned) (nullable) */
	CraftSmeltingTable    *smelting;      /* (owned) (nullable) */

	guint                  setting;       /* index into spec->settings */
	gboolean               on;            /* a switch, breaker or fuse closed */
	gboolean               blown;         /* a fuse that blew */
	gdouble                over;          /* seconds a breaker has been asked for too much */

	/* generators */
	const gchar           *fuel;          /* interned fluid in the tank */
	guint                  fuel_mb;
	gdouble                heat_j;        /* fuel heat burnt but not yet turned into power */
	/* what it burnt since its last tick, for the air (0.47): the solver
	 * settles it where no region is known, its tick tells the air */
	const gchar           *smoke_fuel;
	guint                  smoke_mb;
	guint16                smoke_item;
	guint                  smoke_items;

	/* batteries, converters and pass-throughs */
	gdouble                charge_j;      /* a battery's stored energy */
	gdouble                store_j;       /* a converter's one-tick store */
	gdouble                in_voltage;    /* what the input network had last tick */
	CraftPowerCurrent      in_current;
	gdouble                metered_wh;

	/* what the region told it */
	CraftPowerEnvironment  env;
	guint                  tower;
	gboolean               sky;

	/* the last tick, per port */
	CraftPowerFlow         flow[2];
	gdouble                wanted[2];

	/* loads */
	gdouble                progress;      /* a furnace's smelting, 0..1 */
	guint                  running;       /* ticks left showing "running" */
	gboolean               lit;           /* a work light shone this tick (0.33) */
	guint16                pattern[9];    /* a crafter's grid: the item each slot takes, 0: any (0.35) */
	guint16                crafting;      /* the item the grid makes now, 0: none */
	guint                  made;          /* items a crafter has made since it was set down */
};

static void craft_power_unit_device_init (CraftPowerDeviceInterface *iface);
static void craft_power_unit_fluid_init (CraftFluidHandlerInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftPowerUnit, craft_power_unit, CRAFT_TYPE_BLOCK_ENTITY,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_POWER_DEVICE, craft_power_unit_device_init)
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_FLUID_HANDLER, craft_power_unit_fluid_init))

/* ── helpers ─────────────────────────────────────────────────────────── */

/* heat of combustion, joules per millibucket (a millilitre) */
static gdouble
fuel_energy(
	const gchar *fuel
){
	if (g_strcmp0(fuel, "gasoline") == 0)
		return 34200.0;
	if (g_strcmp0(fuel, "diesel") == 0)
		return 38600.0;
	if (g_strcmp0(fuel, "kerosene") == 0)
		return 37400.0;
	if (g_strcmp0(fuel, "heavy_oil") == 0)
		return 39800.0;
	/* biofuels (0.42): ethanol burns two-thirds as hot as gasoline, biodiesel
	 * a little cooler than diesel */
	if (g_strcmp0(fuel, "ethanol") == 0)
		return 23400.0;
	if (g_strcmp0(fuel, "biodiesel") == 0)
		return 35700.0;
	/* compressed in the pipes: a millibucket of it burns like 0.9 mL of diesel */
	if (g_strcmp0(fuel, "natural_gas") == 0)
		return 36000.0;
	/* (0.49) a reactor's steam: what boiling a mB of water took (craft-nuclear.c) */
	if (g_strcmp0(fuel, "steam") == 0)
		return 20000.0;
	return 35000.0;
}

static gboolean
burns_fluid(
	CraftPowerUnit *self,
	const gchar    *fluid
){
	guint i;

	for (i = 0; self->spec->fuels != NULL && i < self->spec->fuels->len; i++)
		if (g_ptr_array_index(self->spec->fuels, i) == (gpointer)fluid)
			return TRUE;
	return FALSE;
}

static gdouble
setting_value(
	CraftPowerUnit *self
){
	if (self->spec->settings == NULL || self->spec->settings->len == 0)
		return 0.0;
	return g_array_index(self->spec->settings, gdouble, self->setting % self->spec->settings->len);
}

static gboolean
is_passthrough(
	CraftPowerUnit *self
){
	switch (self->spec->kind)
	{
	case CRAFT_POWER_KIND_BREAKER:
	case CRAFT_POWER_KIND_FUSE:
	case CRAFT_POWER_KIND_SWITCH:
	case CRAFT_POWER_KIND_DAYLIGHT:
	case CRAFT_POWER_KIND_METER:
		return TRUE;
	default:
		return FALSE;
	}
}

static gboolean
is_two_port(
	CraftPowerUnit *self
){
	return self->spec->kind == CRAFT_POWER_KIND_CONVERTER || is_passthrough(self);
}

/* a pass-through is closed: a meter always, a switch when on, a daylight switch at night */
static gboolean
closed(
	CraftPowerUnit *self
){
	/* a computer (setEnabled false) opens anything */
	if (!craft_block_entity_get_enabled(CRAFT_BLOCK_ENTITY(self)))
		return FALSE;
	switch (self->spec->kind)
	{
	case CRAFT_POWER_KIND_METER:
		return TRUE;
	case CRAFT_POWER_KIND_DAYLIGHT:
		return self->env.night;
	case CRAFT_POWER_KIND_FUSE:
		return !self->blown;
	default:
		return self->on;
	}
}

/* watts a pass-through may carry: its rating at the input's voltage (no limit without one) */
static gdouble
pass_rating(
	CraftPowerUnit *self
){
	gdouble amps = setting_value(self);

	if ((self->spec->kind == CRAFT_POWER_KIND_BREAKER || self->spec->kind == CRAFT_POWER_KIND_FUSE) && amps > 0.0 &&
	    self->in_voltage > 0.0)
		return amps * self->in_voltage * 1.5;
	return 1e9;
}

static guint
count_items(
	CraftPowerUnit *self,
	const gchar    *name
){
	CraftInventory *inv = craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self));
	guint16 id;
	guint n = 0;
	guint i;

	if (inv == NULL || self->items == NULL || name == NULL)
		return 0;
	id = craft_item_registry_lookup(self->items, name);
	if (id == 0)
		return 0;
	for (i = 0; i < craft_inventory_get_size(inv); i++)
	{
		const CraftItemStack *st = craft_inventory_get(inv, i);

		if (!craft_item_stack_is_empty(st) && st->item == id)
			n += st->count;
	}
	return n;
}

/* the hub's wind: the 1/7 power law from 10 m, the tower's height above the ground */
static gdouble
hub_wind(
	CraftPowerUnit *self
){
	gdouble h = MAX(1.0, (gdouble)self->tower + 1.0);

	return self->env.wind * pow(h / 10.0, 1.0 / 7.0);
}

static gdouble
wind_watts(
	CraftPowerUnit *self
){
	const CraftPowerSpec *s = self->spec;
	gdouble v;
	gdouble f;

	if (self->tower < s->min_tower || count_items(self, s->blades) < 3)
		return 0.0;
	v = hub_wind(self);
	if (v < s->cut_in || v > WIND_CUT_OUT)
		return 0.0;
	if (v >= s->rated_wind)
		return s->watts;
	f = (pow(v, 3.0) - pow(s->cut_in, 3.0)) / (pow(s->rated_wind, 3.0) - pow(s->cut_in, 3.0));
	return s->watts * CLAMP(f, 0.0, 1.0);
}

/* joules in one @item burnt here, 0 when it does not burn (0.91: some burn only one thing) */
static gdouble
solid_heat(
	CraftPowerUnit *self,
	guint16         item
){
	if (self->spec->fuel_item != NULL)
	{
		const CraftItemDef *def = (self->items != NULL) ? craft_item_registry_get(self->items, item) : NULL;

		return (def != NULL && g_strcmp0(def->name, self->spec->fuel_item) == 0) ? self->spec->fuel_heat : 0.0;
	}
	if (!self->spec->solid_fuel || self->smelting == NULL)
		return 0.0;
	/* a liquid is no log (0.97): canisters of what it runs on are poured into its
	 * tank; any other was burned whole here, gasoline in a diesel, can and all */
	{
		const CraftItemDef *def = (self->items != NULL) ? craft_item_registry_get(self->items, item) : NULL;

		if (def != NULL && (g_str_has_suffix(def->name, "_canister") || g_strcmp0(def->name, "helium3_cell") == 0))
			return 0.0;
	}
	return craft_smelting_table_get_fuel(self->smelting, item) * SOLID_FUEL_J_PER_TICK;
}

/* fuel heat in joules on hand right now (tank, the heat already burnt, a solid fuel in slot 0) */
static gboolean
has_fuel(
	CraftPowerUnit *self
){
	CraftInventory *inv = craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self));

	if (self->heat_j > 0.0 || self->fuel_mb > 0)
		return TRUE;
	if (inv != NULL)
	{
		const CraftItemStack *st = craft_inventory_get(inv, 0);

		if (!craft_item_stack_is_empty(st) && solid_heat(self, st->item) > 0.0)
			return TRUE;
	}
	return FALSE;
}

/* burns heat for @electric joules out (fluid first, then furnace fuel) */
static void
burn_for(
	CraftPowerUnit *self,
	gdouble         electric
){
	CraftInventory *inv = craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self));
	gdouble heat = electric / self->spec->efficiency;

	while (self->heat_j < heat)
	{
		if (self->fuel_mb > 0 && self->fuel != NULL)
		{
			gdouble per = fuel_energy(self->fuel);
			guint mb = (guint)MIN((gdouble)self->fuel_mb, ceil((heat - self->heat_j) / per));

			mb = MAX(mb, 1u);
			self->fuel_mb -= mb;
			self->heat_j += per * mb;
			if (self->smoke_fuel != self->fuel)
				self->smoke_mb = 0;
			self->smoke_fuel = self->fuel;
			self->smoke_mb += mb;
			if (self->fuel_mb == 0)
				self->fuel = NULL;
			continue;
		}
		if (inv != NULL)
		{
			CraftItemStack st = *craft_inventory_get(inv, 0);
			gdouble heat_in = craft_item_stack_is_empty(&st) ? 0.0 : solid_heat(self, st.item);

			if (heat_in > 0.0)
			{
				/* (what splits does not smoke) */
				if (self->spec->fuel_item == NULL)
				{
					if (self->smoke_item != st.item)
						self->smoke_items = 0;
					self->smoke_item = st.item;
					self->smoke_items++;
				}
				st.count--;
				craft_inventory_set(inv, 0, st.count > 0 ? &st : NULL);
				self->heat_j += heat_in;
				continue;
			}
		}
		break;
	}
	self->heat_j = MAX(0.0, self->heat_j - heat);
}

/* ── the auto-crafter (0.35) ─────────────────────────────────────────── */

/*
 * crafter_tick:
 * Patterns the slots that got their first item; works out what the grid
 * makes; and, with power, crafts it once a second into the output.
 *
 * Returns: whether anything changed (the block entity is saved)
 */
static gboolean
crafter_tick(
	CraftPowerUnit  *self,
	CraftEntityTick *ctx
){
	CraftInventory *inv = craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self));
	CraftRecipeBook *book = craft_entity_tick_get_recipes(ctx);
	CraftItemStack grid[CRAFTER_GRID];
	CraftRecipe *recipe = NULL;
	CraftItemStack made = { 0, 0, 0, 0 };
	const CraftItemStack *out;
	gboolean changed = FALSE;
	guint16 was = self->crafting;
	guint i;

	if (inv == NULL || craft_inventory_get_size(inv) < CRAFTER_SLOTS)
		return FALSE;

	/* 1. a slot's first item is its pattern */
	for (i = 0; i < CRAFTER_GRID; i++)
	{
		const CraftItemStack *st = craft_inventory_get(inv, i);

		grid[i] = *st;
		if (!craft_item_stack_is_empty(st))
		{
			grid[i].count = 1;
			if (self->pattern[i] == 0)
			{
				self->pattern[i] = st->item;
				changed = TRUE;
			}
		}
	}

	/* 2. what it makes: the grid as it stands, once every patterned slot
	 * holds its item (a slot waiting for a refill makes nothing yet) */
	for (i = 0; i < CRAFTER_GRID; i++)
		if (self->pattern[i] != 0 && craft_item_stack_is_empty(&grid[i]))
			break;
	if (i == CRAFTER_GRID && book != NULL)
		recipe = craft_recipe_book_find(book, grid, 3);
	memset(&made, 0, sizeof(made));
	if (recipe != NULL)
		craft_recipe_get_result(recipe, &made);
	/* only what its owner has researched (0.44) */
	if (made.item != 0 && !craft_entity_tick_may_make(ctx, craft_block_entity_get_owner(CRAFT_BLOCK_ENTITY(self)), made.item))
		made.item = 0;
	out = craft_inventory_get(inv, CRAFTER_OUT);
	if (made.item != 0 && !craft_item_stack_is_empty(out) &&
	    (out->item != made.item || out->count + made.count > 64))
		made.item = 0;   /* the output is full or holds something else */
	self->crafting = made.item;
	if (self->crafting != was)
		changed = TRUE;

	/* 3. with power (90 % of its watts), a craft a second */
	if (self->crafting == 0 || self->spec->watts <= 0.0 || self->flow[0].given < self->spec->watts * 0.9)
		return changed;
	self->running = RUN_HOLD;
	self->progress += craft_entity_tick_get_dt(ctx);
	if (self->progress < 1.0)
		return changed;
	self->progress = 0.0;
	for (i = 0; i < CRAFTER_GRID; i++)
	{
		CraftItemStack st = *craft_inventory_get(inv, i);

		if (craft_item_stack_is_empty(&st))
			continue;
		st.count--;
		craft_inventory_set(inv, i, st.count > 0 ? &st : NULL);
	}
	if (!craft_item_stack_is_empty(out))
		made.count = (guint16)(made.count + out->count);
	craft_inventory_set(inv, CRAFTER_OUT, &made);
	self->made++;
	return TRUE;
}

/* ── CraftPowerDevice ────────────────────────────────────────────────── */

static guint
unit_get_ports(
	CraftPowerDevice *dev,
	CraftPowerPort   *ports
){
	CraftPowerUnit *self = CRAFT_POWER_UNIT(dev);
	const CraftPowerSpec *s = self->spec;

	memset(ports, 0, sizeof(CraftPowerPort) * 2);
	ports[0].faces = CRAFT_POWER_FACES_ALL;
	ports[0].current = s->current;
	switch (s->kind)
	{
	case CRAFT_POWER_KIND_GENERATOR:
	case CRAFT_POWER_KIND_GEOTHERMAL:
		ports[0].role = CRAFT_POWER_ROLE_SOURCE;
		ports[0].voltage = s->voltage;
		return 1;
	case CRAFT_POWER_KIND_SOLAR:
	case CRAFT_POWER_KIND_WIND:
		/* they follow their network's voltage (an MPPT input holds it) */
		ports[0].role = CRAFT_POWER_ROLE_SOURCE;
		ports[0].voltage = 0.0;
		ports[0].min_voltage = s->min_voltage;
		ports[0].max_voltage = s->max_voltage;
		if (s->kind == CRAFT_POWER_KIND_WIND)
			ports[0].faces = CRAFT_POWER_FACE_DOWN;
		return 1;
	case CRAFT_POWER_KIND_BATTERY:
		ports[0].role = CRAFT_POWER_ROLE_STORAGE;
		ports[0].current = CRAFT_POWER_DC;
		ports[0].voltage = setting_value(self);
		return 1;
	case CRAFT_POWER_KIND_CONVERTER:
		ports[0].role = CRAFT_POWER_ROLE_LOAD;
		ports[0].current = s->in_current;
		ports[0].faces = CRAFT_POWER_FACES_BACK;
		if (s->in_settings != NULL)
		{
			gdouble in = g_array_index(s->in_settings, gdouble, self->setting % s->in_settings->len);

			ports[0].min_voltage = in * 0.85;
			ports[0].max_voltage = in * 1.15;
		}
		else
		{
			ports[0].min_voltage = s->min_voltage;
			ports[0].max_voltage = s->max_voltage;
		}
		ports[0].voltage = s->in_regulate;
		ports[1].role = CRAFT_POWER_ROLE_SOURCE;
		ports[1].current = s->current;
		ports[1].voltage = setting_value(self);
		ports[1].faces = CRAFT_POWER_FACES_FRONT;
		return 2;
	case CRAFT_POWER_KIND_BREAKER:
	case CRAFT_POWER_KIND_FUSE:
	case CRAFT_POWER_KIND_SWITCH:
	case CRAFT_POWER_KIND_DAYLIGHT:
	case CRAFT_POWER_KIND_METER:
		/* the input takes anything; the output passes on what the input had */
		ports[0].role = CRAFT_POWER_ROLE_LOAD;
		ports[0].current = CRAFT_POWER_ANY;
		ports[0].min_voltage = 0.0;
		ports[0].max_voltage = 1e9;
		ports[0].faces = CRAFT_POWER_FACES_BACK;
		ports[1].role = CRAFT_POWER_ROLE_SOURCE;
		ports[1].current = (self->in_voltage > 0.0) ? self->in_current : CRAFT_POWER_ANY;
		ports[1].voltage = closed(self) ? self->in_voltage : 0.0;
		ports[1].faces = CRAFT_POWER_FACES_FRONT;
		return 2;
	case CRAFT_POWER_KIND_LAMP:
	case CRAFT_POWER_KIND_FURNACE:
	case CRAFT_POWER_KIND_PUMP:
	case CRAFT_POWER_KIND_MACHINE:
	default:
		ports[0].role = CRAFT_POWER_ROLE_LOAD;
		ports[0].min_voltage = s->min_voltage;
		ports[0].max_voltage = s->max_voltage;
		return 1;
	}
}

static gdouble
unit_offer(
	CraftPowerDevice *dev,
	guint             port,
	gdouble           dt
){
	CraftPowerUnit *self = CRAFT_POWER_UNIT(dev);
	const CraftPowerSpec *s = self->spec;

	/* switched off by a computer: gives nothing */
	if (!craft_block_entity_get_enabled(CRAFT_BLOCK_ENTITY(dev)))
		return 0.0;
	switch (s->kind)
	{
	case CRAFT_POWER_KIND_GENERATOR:
		return has_fuel(self) ? s->watts : 0.0;
	case CRAFT_POWER_KIND_SOLAR:
		return self->sky ? s->watts * CLAMP(self->env.daylight, 0.0, 1.0) : 0.0;
	case CRAFT_POWER_KIND_GEOTHERMAL:
		/* the vent's heat, day and night, with no fuel */
		return self->env.vent ? s->watts : 0.0;
	case CRAFT_POWER_KIND_WIND:
		return wind_watts(self);
	case CRAFT_POWER_KIND_BATTERY:
		return MIN(s->watts, self->charge_j * sqrt(s->efficiency) / dt);
	default:
		if (port == 1 && is_two_port(self))
		{
			if (is_passthrough(self) && !closed(self))
				return 0.0;
			return MIN(is_passthrough(self) ? pass_rating(self) : s->watts, self->store_j / dt);
		}
		return 0.0;
	}
}

/* through a closed breaker or a converter goes what its rating lets; the grid
 * knows what stands before it */
static gdouble
unit_could(
	CraftPowerDevice *dev,
	guint             port,
	gdouble           dt
){
	CraftPowerUnit *self = CRAFT_POWER_UNIT(dev);

	if (port != 1 || !is_two_port(self))
		return unit_offer(dev, port, dt);
	if (!craft_block_entity_get_enabled(CRAFT_BLOCK_ENTITY(dev)) || (is_passthrough(self) && !closed(self)))
		return 0.0;
	return is_passthrough(self) ? pass_rating(self) : self->spec->watts;
}

static gdouble
unit_want(
	CraftPowerDevice *dev,
	guint             port,
	gdouble           dt
){
	CraftPowerUnit *self = CRAFT_POWER_UNIT(dev);
	const CraftPowerSpec *s = self->spec;
	CraftInventory *inv = craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(dev));
	gdouble w = 0.0;

	/* switched off by a computer: takes nothing */
	if (!craft_block_entity_get_enabled(CRAFT_BLOCK_ENTITY(dev)))
	{
		self->wanted[MIN(port, 1u)] = 0.0;
		return 0.0;
	}
	switch (s->kind)
	{
	case CRAFT_POWER_KIND_BATTERY:
		w = (self->charge_j < s->capacity) ? MIN(s->watts, (s->capacity - self->charge_j) / (dt * sqrt(s->efficiency))) : 0.0;
		break;
	case CRAFT_POWER_KIND_LAMP:
		w = s->watts;
		break;
	case CRAFT_POWER_KIND_WORK_LIGHT:
		/* the lamp while on, and as much again to charge while not full */
		w = (self->on ? s->watts : 0.0) +
		    ((self->charge_j < s->capacity) ? MIN(s->watts, (s->capacity - self->charge_j) / dt) : 0.0);
		break;
	case CRAFT_POWER_KIND_FURNACE:
		if (inv != NULL && self->smelting != NULL)
		{
			const CraftItemStack *in = craft_inventory_get(inv, 0);
			const CraftItemStack *out = craft_inventory_get(inv, 1);
			const CraftSmeltingRecipe *r = craft_item_stack_is_empty(in) ? NULL
			                               : craft_smelting_table_lookup(self->smelting, in->item);

			if (r != NULL && (craft_item_stack_is_empty(out) || (out->item == r->result && out->count + r->count <= 64)))
				w = s->watts;
		}
		break;
	case CRAFT_POWER_KIND_PUMP:
	case CRAFT_POWER_KIND_MACHINE:
		w = s->watts;
		break;
	case CRAFT_POWER_KIND_CRAFTER:
		/* only while its grid makes something */
		w = (self->crafting != 0) ? s->watts : 0.0;
		break;
	default:
		if (port == 0 && is_two_port(self))
		{
			gdouble rating = is_passthrough(self) ? pass_rating(self) : s->watts;
			gdouble eff = is_passthrough(self) ? 1.0 : s->efficiency;
			/* the store holds what its output was asked for last tick (at least 1 %
			 * of its rating, to start), not its whole rating: a big converter
			 * on a small load must not keep it lit long after its input goes */
			gdouble draw = MIN(rating, MAX(self->flow[1].asked * 1.2, rating * 0.001));
			gdouble room = MAX(0.0, draw * dt * STORE_TICKS - self->store_j);

			if (is_passthrough(self) && !closed(self))
				return 0.0;
			w = MIN(rating, room / (eff * dt));
		}
		break;
	}
	self->wanted[MIN(port, 1u)] = w;
	return w;
}

static void
unit_settle(
	CraftPowerDevice     *dev,
	guint                 port,
	const CraftPowerFlow *flow,
	gdouble               dt
){
	CraftPowerUnit *self = CRAFT_POWER_UNIT(dev);
	const CraftPowerSpec *s = self->spec;

	port = MIN(port, 1u);
	self->flow[port] = *flow;
	switch (s->kind)
	{
	case CRAFT_POWER_KIND_GENERATOR:
		if (flow->taken > 0.0)
		{
			burn_for(self, flow->taken * dt);
			self->running = RUN_HOLD;
		}
		break;
	case CRAFT_POWER_KIND_BATTERY:
		self->charge_j += flow->given * dt * sqrt(s->efficiency);
		self->charge_j -= flow->taken * dt / sqrt(s->efficiency);
		self->charge_j = CLAMP(self->charge_j, 0.0, s->capacity);
		break;
	case CRAFT_POWER_KIND_WORK_LIGHT:
		{
			/* the cord's power goes to the lamp first, the rest to the
			 * battery; what the lamp still needs comes from the battery
			 * (settled with nothing when no cord touches it) */
			gdouble need = self->on ? s->watts : 0.0;
			gdouble given = (flow->fault == CRAFT_POWER_FAULT_NONE || flow->fault == CRAFT_POWER_FAULT_OVERLOAD)
			                ? MAX(flow->given, 0.0) : 0.0;
			gdouble lamp = MIN(given, need);
			gdouble short_j = (need - lamp) * dt;
			gboolean was = self->lit;

			self->charge_j = MIN(s->capacity, self->charge_j + (given - lamp) * dt);
			if (short_j <= self->charge_j)
			{
				self->charge_j -= short_j;
				self->lit = self->on;
			}
			else
			{
				/* flat: the battery cannot cover it */
				self->lit = self->on && lamp >= need * 0.5;
			}
			if (self->lit != was)
				craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
		}
		break;
	default:
		if (!is_two_port(self))
			break;
		if (port == 0)
		{
			gdouble eff = is_passthrough(self) ? 1.0 : s->efficiency;

			if (flow->fault == CRAFT_POWER_FAULT_NONE || flow->fault == CRAFT_POWER_FAULT_OVERLOAD)
			{
				self->in_voltage = flow->voltage;
				self->in_current = flow->current;
			}
			else
				self->in_voltage = 0.0;
			self->store_j += flow->given * dt * eff;
		}
		else
		{
			self->store_j = MAX(0.0, self->store_j - flow->taken * dt);
			if (s->kind == CRAFT_POWER_KIND_METER)
				self->metered_wh += flow->taken * dt / 3600.0;
			/* a breaker or fuse: asked for more than its rating */
			if ((s->kind == CRAFT_POWER_KIND_BREAKER || s->kind == CRAFT_POWER_KIND_FUSE) && flow->voltage > 0.0 &&
			    flow->asked / flow->voltage > setting_value(self))
			{
				self->over += dt;
				if (s->kind == CRAFT_POWER_KIND_FUSE)
					self->blown = TRUE;
				else if (self->over >= TRIP_SECONDS)
					self->on = FALSE;
				if (!closed(self))
				{
					self->store_j = 0.0;
					craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
				}
			}
			else
				self->over = 0.0;
			if (flow->taken > 0.0)
				self->running = RUN_HOLD;
		}
		break;
	}
}

static gchar *
unit_configure(
	CraftPowerDevice *dev
){
	CraftPowerUnit *self = CRAFT_POWER_UNIT(dev);
	const CraftPowerSpec *s = self->spec;

	/* a wrench on an auto-crafter (0.35): the patterns of its empty slots go */
	if (s->kind == CRAFT_POWER_KIND_CRAFTER)
	{
		CraftInventory *inv = craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self));
		guint i;
		guint left = 0;

		for (i = 0; i < CRAFTER_GRID; i++)
		{
			if (inv != NULL && craft_item_stack_is_empty(craft_inventory_get(inv, i)))
				self->pattern[i] = 0;
			left += (self->pattern[i] != 0);
		}
		craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
		return g_strdup_printf("%s: the empty slots' patterns cleared (%u kept)", s->label, left);
	}
	if (s->settings == NULL || s->settings->len < 2)
		return NULL;
	self->setting = (self->setting + 1) % s->settings->len;
	craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
	if (s->kind == CRAFT_POWER_KIND_BREAKER || s->kind == CRAFT_POWER_KIND_FUSE)
		return g_strdup_printf("%s: rated %.0f A", s->label, setting_value(self));
	if (s->in_settings != NULL)
		return g_strdup_printf("%s: %.0f V in, %.0f V out", s->label,
		                       g_array_index(s->in_settings, gdouble, self->setting % s->in_settings->len),
		                       setting_value(self));
	return g_strdup_printf("%s: %.0f V", s->label, setting_value(self));
}

static gchar *
unit_toggle(
	CraftPowerDevice *dev
){
	CraftPowerUnit *self = CRAFT_POWER_UNIT(dev);

	switch (self->spec->kind)
	{
	case CRAFT_POWER_KIND_SWITCH:
	case CRAFT_POWER_KIND_BREAKER:
		self->on = !self->on;
		self->over = 0.0;
		if (!self->on)
			self->store_j = 0.0;
		craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
		return g_strdup_printf("%s: %s", self->spec->label, self->on ? "on" : "off");
	case CRAFT_POWER_KIND_FUSE:
		return g_strdup_printf("%s: %s", self->spec->label,
		                       self->blown ? "blown (break it and place a new one)" : "intact");
	case CRAFT_POWER_KIND_WORK_LIGHT:
		self->on = !self->on;
		craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
		return g_strdup_printf("%s: %s (battery %.0f %%%s)", self->spec->label, self->on ? "on" : "off",
		                       self->spec->capacity > 0.0 ? self->charge_j / self->spec->capacity * 100.0 : 0.0,
		                       (self->on && self->charge_j <= 0.0) ? ": flat, give it a powered cord" : "");
	default:
		return NULL;
	}
}

static void
craft_power_unit_device_init(
	CraftPowerDeviceInterface *iface
){
	iface->get_ports = unit_get_ports;
	iface->offer = unit_offer;
	iface->could = unit_could;
	iface->want = unit_want;
	iface->settle = unit_settle;
	iface->configure = unit_configure;
	iface->toggle = unit_toggle;
}

/* ── CraftFluidHandler: a generator's fuel by pipe ───────────────────── */

static guint
unit_fill(
	CraftFluidHandler *h,
	const gchar       *fluid,
	guint              amount,
	gboolean           simulate
){
	CraftPowerUnit *self = CRAFT_POWER_UNIT(h);
	guint took;

	if (self->spec->kind != CRAFT_POWER_KIND_GENERATOR || !burns_fluid(self, fluid) ||
	    (self->fuel != NULL && self->fuel != fluid))
		return 0;
	took = MIN(amount, (guint)FUEL_TANK_MB - self->fuel_mb);
	if (took > 0 && !simulate)
	{
		self->fuel = fluid;
		self->fuel_mb += took;
		craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
	}
	return took;
}

static gboolean
unit_is_storage(
	CraftFluidHandler *h
){
	(void)h;
	return FALSE;
}

static void
craft_power_unit_fluid_init(
	CraftFluidHandlerInterface *iface
){
	iface->fill = unit_fill;
	iface->is_storage = unit_is_storage;
}

/* ── CraftBlockEntity ────────────────────────────────────────────────── */

/* a generator empties a fuel canister in slot 0 into its tank, the empty one to slot 1 */
static gboolean
take_canister(
	CraftPowerUnit *self
){
	CraftInventory *inv = craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self));
	const CraftItemStack *in;
	const CraftItemStack *out;
	const CraftItemDef *def;
	guint16 empty;
	guint i;

	if (inv == NULL || self->items == NULL || craft_inventory_get_size(inv) < 2)
		return FALSE;
	in = craft_inventory_get(inv, 0);
	out = craft_inventory_get(inv, 1);
	if (craft_item_stack_is_empty(in) || self->fuel_mb + CANISTER_MB > FUEL_TANK_MB)
		return FALSE;
	def = craft_item_registry_get(self->items, in->item);
	empty = craft_item_registry_lookup(self->items, "canister");
	if (def == NULL || empty == 0 || !g_str_has_suffix(def->name, "_canister"))
		return FALSE;
	if (!craft_item_stack_is_empty(out) && (out->item != empty || out->count >= 16))
		return FALSE;
	for (i = 0; i < self->spec->fuels->len; i++)
	{
		const gchar *fuel = g_ptr_array_index(self->spec->fuels, i);
		g_autofree gchar *name = g_strconcat(fuel, "_canister", NULL);

		if (g_strcmp0(name, def->name) == 0 && (self->fuel == NULL || self->fuel == fuel))
		{
			CraftItemStack rest = *in;
			CraftItemStack back = { empty, (guint16)(craft_item_stack_is_empty(out) ? 1 : out->count + 1), 0, 0 };

			rest.count--;
			craft_inventory_set(inv, 0, rest.count > 0 ? &rest : NULL);
			craft_inventory_set(inv, 1, &back);
			self->fuel = fuel;
			self->fuel_mb += CANISTER_MB;
			return TRUE;
		}
	}
	return FALSE;
}

static void
craft_power_unit_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftPowerUnit *self = CRAFT_POWER_UNIT(entity);
	const CraftPowerSpec *s = self->spec;
	gboolean changed = FALSE;

	/* what it burnt goes into the air (0.47) */
	if (self->smoke_mb > 0)
	{
		craft_pollution_from_fuel(entity, ctx, self->smoke_fuel, self->smoke_mb);
		self->smoke_mb = 0;
	}
	if (self->smoke_items > 0 && self->items != NULL)
	{
		const CraftItemDef *d = craft_item_registry_get(self->items, self->smoke_item);

		if (d != NULL)
			craft_pollution_from_item(entity, ctx, d->name, self->smoke_items);
		self->smoke_items = 0;
	}
	switch (s->kind)
	{
	case CRAFT_POWER_KIND_GENERATOR:
		changed = take_canister(self);
		break;
	case CRAFT_POWER_KIND_FURNACE:
		/* half a furnace's time at full power, slower in a brownout */
		if (self->wanted[0] > 0.0 && self->smelting != NULL)
		{
			CraftInventory *inv = craft_block_entity_get_inventory(entity);
			const CraftItemStack *in = craft_inventory_get(inv, 0);
			const CraftSmeltingRecipe *r = craft_item_stack_is_empty(in) ? NULL
			                               : craft_smelting_table_lookup(self->smelting, in->item);

			const CraftItemStack *out0 = craft_inventory_get(inv, 1);

			/*
			 * Fix: CWE-682 / CWE-190 / CWE-345 - unit_want() checked that the
			 * output slot could take this recipe's result when the power was
			 * solved, but the input (or a loaded save's output slot) can differ
			 * by now.  Finishing then overwrote whatever stood in the output
			 * (item loss) and the guint16 count could wrap past 65535.  The
			 * output is checked again here, the way unit_want() does, and a
			 * stack never goes over 64.
			 */
			if (r != NULL && !craft_item_stack_is_empty(out0) &&
			    (out0->item != r->result || out0->count + r->count > 64))
				r = NULL;
			if (r != NULL && self->flow[0].given > 0.0 && s->watts > 0.0)
			{
				self->progress += (self->flow[0].given / s->watts) / MAX(1.0, r->ticks * 0.5);
				self->running = RUN_HOLD;
				if (self->progress >= 1.0)
				{
					const CraftItemStack *out = craft_inventory_get(inv, 1);
					CraftItemStack rest = *in;
					CraftItemStack made = { r->result, (guint16)((craft_item_stack_is_empty(out) ? 0 : out->count) + r->count), 0, 0 };

					rest.count--;
					craft_inventory_set(inv, 0, rest.count > 0 ? &rest : NULL);
					craft_inventory_set(inv, 1, &made);
					self->progress = 0.0;
				}
				changed = TRUE;
			}
		}
		else if (self->progress > 0.0)
		{
			self->progress = 0.0;
			changed = TRUE;
		}
		break;
	case CRAFT_POWER_KIND_CRAFTER:
		changed = crafter_tick(self, ctx);
		break;
	case CRAFT_POWER_KIND_PUMP:
		/* water from the fluid under it, into the pipes, while fully powered */
		/* Fix: CWE-1284 - a pump with no watts in power.yaml ran without any power: "given >= 0" is always true */
		if (ctx != NULL && s->watts > 0.0 && self->flow[0].given >= s->watts * 0.9)
		{
			gint x;
			gint y;
			gint z;
			guint got;

			craft_block_entity_get_position(entity, &x, &y, &z);
			got = craft_entity_tick_take_fluid(ctx, x, y - 1, z, "water", s->rate);
			if (got > 0)
			{
				guint given = craft_entity_tick_push_fluid(ctx, entity, g_intern_static_string("water"), got);

				/* what the pipes would not take goes back where it came from */
				if (given < got)
					craft_entity_tick_pour_fluid(ctx, x, y - 1, z, "water", got - given);
				if (given > 0)
					self->running = RUN_HOLD;
			}
		}
		break;
	default:
		break;
	}
	if (self->running > 0)
		self->running--;
	if (changed)
		craft_block_entity_changed(entity);
}

static void
craft_power_unit_save(
	CraftBlockEntity *entity,
	GVariantDict     *state
){
	CraftPowerUnit *self = CRAFT_POWER_UNIT(entity);

	CRAFT_BLOCK_ENTITY_CLASS(craft_power_unit_parent_class)->save(entity, state);
	g_variant_dict_insert(state, "setting", "u", self->setting);
	g_variant_dict_insert(state, "on", "b", self->on);
	g_variant_dict_insert(state, "blown", "b", self->blown);
	g_variant_dict_insert(state, "fuel", "s", self->fuel != NULL ? self->fuel : "");
	g_variant_dict_insert(state, "fuel-mb", "u", self->fuel_mb);
	g_variant_dict_insert(state, "heat-j", "d", self->heat_j);
	if (self->spec->kind == CRAFT_POWER_KIND_CRAFTER)
		g_variant_dict_insert(state, "made", "u", self->made);
	if (self->spec->kind == CRAFT_POWER_KIND_CRAFTER)
		g_variant_dict_insert_value(state, "pattern",
		                            g_variant_new_fixed_array(G_VARIANT_TYPE_UINT16, self->pattern, CRAFTER_GRID, sizeof(guint16)));
	g_variant_dict_insert(state, "charge-j", "d", self->charge_j);
	g_variant_dict_insert(state, "metered-wh", "d", self->metered_wh);
	g_variant_dict_insert(state, "progress", "d", self->progress);
}

static void
craft_power_unit_load(
	CraftBlockEntity *entity,
	GVariant         *state
){
	CraftPowerUnit *self = CRAFT_POWER_UNIT(entity);
	const gchar *fuel = NULL;
	guint burn = 0;

	CRAFT_BLOCK_ENTITY_CLASS(craft_power_unit_parent_class)->load(entity, state);
	g_variant_lookup(state, "setting", "u", &self->setting);
	g_variant_lookup(state, "on", "b", &self->on);
	/* a crafter's patterns (0.35): items the registry knows, nine at most */
	g_variant_lookup(state, "made", "u", &self->made);
	{
		g_autoptr(GVariant) pattern = g_variant_lookup_value(state, "pattern", G_VARIANT_TYPE("aq"));

		if (pattern != NULL && self->spec->kind == CRAFT_POWER_KIND_CRAFTER)
		{
			gsize n = 0;
			const guint16 *p = g_variant_get_fixed_array(pattern, &n, sizeof(guint16));
			gsize i;

			for (i = 0; i < n && i < CRAFTER_GRID; i++)
				self->pattern[i] = (self->items != NULL && craft_item_registry_get(self->items, p[i]) != NULL) ? p[i] : 0;
		}
	}
	g_variant_lookup(state, "blown", "b", &self->blown);
	if (g_variant_lookup(state, "fuel", "&s", &fuel) && fuel != NULL && fuel[0] != '\0' &&
	    burns_fluid(self, g_intern_string(fuel)))
		self->fuel = g_intern_string(fuel);
	g_variant_lookup(state, "fuel-mb", "u", &self->fuel_mb);
	g_variant_lookup(state, "heat-j", "d", &self->heat_j);
	g_variant_lookup(state, "charge-j", "d", &self->charge_j);
	g_variant_lookup(state, "metered-wh", "d", &self->metered_wh);
	g_variant_lookup(state, "progress", "d", &self->progress);
	/* a combustion generator from before 0.25: the fuel it was burning */
	if (g_variant_lookup(state, "burn", "u", &burn))
		self->heat_j += burn * SOLID_FUEL_J_PER_TICK;

	/* never trust numbers from disk */
	if (self->spec->settings != NULL)
		self->setting %= self->spec->settings->len;
	else
		self->setting = 0;
	if (self->fuel == NULL)
		self->fuel_mb = 0;
	self->fuel_mb = MIN(self->fuel_mb, (guint)FUEL_TANK_MB);
	if (!isfinite(self->heat_j) || self->heat_j < 0.0)
		self->heat_j = 0.0;
	/* (0.97: a helium-3 cell is twelve times that, and lost the rest of it
	 * whenever its reactor was unloaded) */
	self->heat_j = MIN(self->heat_j, MAX(1e9, self->spec->fuel_heat));
	if (!isfinite(self->charge_j))
		self->charge_j = 0.0;
	self->charge_j = CLAMP(self->charge_j, 0.0, self->spec->capacity);
	if (!isfinite(self->metered_wh) || self->metered_wh < 0.0)
		self->metered_wh = 0.0;
	if (!isfinite(self->progress))
		self->progress = 0.0;
	self->progress = CLAMP(self->progress, 0.0, 1.0);
}

static gboolean
craft_power_unit_accepts(
	CraftBlockEntity *entity,
	guint             slot,
	guint16           item
){
	CraftPowerUnit *self = CRAFT_POWER_UNIT(entity);
	const CraftItemDef *def = (self->items != NULL) ? craft_item_registry_get(self->items, item) : NULL;

	switch (self->spec->kind)
	{
	case CRAFT_POWER_KIND_CRAFTER:
		/* a grid slot takes its pattern's item (or anything, unpatterned:
		 * a player setting the pattern); the output takes nothing */
		return slot < CRAFTER_GRID && def != NULL && (self->pattern[slot] == 0 || self->pattern[slot] == item);
	case CRAFT_POWER_KIND_GENERATOR:
		if (slot != 0 || def == NULL)
			return FALSE;
		if (solid_heat(self, item) > 0.0)
			return TRUE;
		{
			guint i;

			for (i = 0; i < self->spec->fuels->len; i++)
			{
				g_autofree gchar *name = g_strconcat(g_ptr_array_index(self->spec->fuels, i), "_canister", NULL);

				if (g_strcmp0(name, def->name) == 0)
					return TRUE;
			}
		}
		return FALSE;
	case CRAFT_POWER_KIND_WIND:
		return def != NULL && g_strcmp0(def->name, self->spec->blades) == 0;
	case CRAFT_POWER_KIND_FURNACE:
		return slot == 0 && self->smelting != NULL && craft_smelting_table_lookup(self->smelting, item) != NULL;
	default:
		return FALSE;
	}
}

static void
add_bar(
	GVariantDict *props,
	const gchar  *label,
	gdouble       fraction
){
	g_autofree gchar *key = g_strdup_printf("bar:%s", label);

	g_variant_dict_insert(props, key, "d", CLAMP(fraction, 0.0, 1.0));
}

/* "1.2 kW" */
static gchar *
watts_text(
	gdouble w
){
	if (w >= 1e6)
		return g_strdup_printf("%.2f MW", w / 1e6);
	if (w >= 1000.0)
		return g_strdup_printf("%.1f kW", w / 1000.0);
	return g_strdup_printf("%.0f W", w);
}

static void
craft_power_unit_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftPowerUnit *self = CRAFT_POWER_UNIT(entity);
	const CraftPowerSpec *s = self->spec;
	const CraftPowerFlow *f0 = &self->flow[0];
	g_autofree gchar *rated = watts_text(s->watts);

	/* the window names the device (0.35) */
	g_variant_dict_insert(props, "title", "s", self->spec->label);

	switch (s->kind)
	{
	case CRAFT_POWER_KIND_GENERATOR:
	case CRAFT_POWER_KIND_SOLAR:
	case CRAFT_POWER_KIND_WIND:
	case CRAFT_POWER_KIND_GEOTHERMAL:
	{
		g_autofree gchar *now = watts_text(f0->taken);
		g_autofree gchar *line = g_strdup_printf("Output %s of %s, %.0f V %s", now, rated, f0->voltage,
		                                         s->current == CRAFT_POWER_DC ? "DC" : "AC");

		add_bar(props, line, s->watts > 0.0 ? f0->taken / s->watts : 0.0);
		if (s->kind == CRAFT_POWER_KIND_GENERATOR && s->fuel_item != NULL)
		{
			/* one thing only, and no tank (0.97) */
			g_autofree gchar *what = craft_recipe_humanize(s->fuel_item);
			g_autofree gchar *left = g_strdup_printf("%.0f %% of the last one left", CLAMP(self->heat_j / s->fuel_heat, 0.0, 1.0) * 100.0);
			g_autofree gchar *burns = g_strdup_printf("text:Burns only: %s", what);

			add_bar(props, left, CLAMP(self->heat_j / s->fuel_heat, 0.0, 1.0));
			g_variant_dict_insert(props, burns, "s", "");
		}
		else if (s->kind == CRAFT_POWER_KIND_GENERATOR)
		{
			g_autofree gchar *fuel = g_strdup_printf("Fuel %u / %u mB %s", self->fuel_mb, FUEL_TANK_MB,
			                                         self->fuel != NULL ? self->fuel : "");

			add_bar(props, fuel, (gdouble)self->fuel_mb / FUEL_TANK_MB);
			/* (0.97) which it takes: a small one refused diesel without a word */
			{
				g_autoptr(GString) burns = g_string_new("text:Burns ");
				guint i;

				for (i = 0; s->fuels != NULL && i < s->fuels->len; i++)
				{
					g_string_append(burns, i > 0 ? ", " : "");
					g_string_append(burns, (const gchar *)g_ptr_array_index(s->fuels, i));
				}
				/* ("heavy_oil") */
				g_strdelimit(burns->str, "_", ' ');
				if (s->solid_fuel)
					g_string_append(burns, ", coal and wood");
				g_variant_dict_insert(props, burns->str, "s", "");
			}
		}
		else if (s->kind == CRAFT_POWER_KIND_GEOTHERMAL)
			add_bar(props, self->env.vent ? "On a geothermal vent" : "NO VENT: put it on a geothermal vent (the Deep)",
			        self->env.vent ? 1.0 : 0.0);
		else if (s->kind == CRAFT_POWER_KIND_SOLAR)
		{
			g_autofree gchar *sun = g_strdup_printf("Sun %.0f %%%s", self->env.daylight * 100.0,
			                                        self->sky ? "" : " (shaded)");

			add_bar(props, sun, self->sky ? self->env.daylight : 0.0);
		}
		else
		{
			g_autofree gchar *wind = g_strdup_printf("Wind %.1f m/s at the hub, tower %u/%u, blades %u/3", hub_wind(self),
			                                         self->tower, s->min_tower, MIN(count_items(self, s->blades), 3u));

			add_bar(props, wind, hub_wind(self) / s->rated_wind);
		}
		break;
	}
	case CRAFT_POWER_KIND_BATTERY:
	{
		g_autofree gchar *line = g_strdup_printf("Charge %.0f of %.0f Wh at %.0f V (%s)", self->charge_j / 3600.0,
		                                         s->capacity / 3600.0, setting_value(self),
		                                         f0->given > 0.0 ? "charging" : (f0->taken > 0.0 ? "discharging" : "idle"));

		add_bar(props, line, s->capacity > 0.0 ? self->charge_j / s->capacity : 0.0);
		break;
	}
	case CRAFT_POWER_KIND_CRAFTER:
	{
		/* 0.35: what the grid makes, and how many it made; the client
		 * draws the window as a grid and an output */
		const CraftItemDef *def = (self->crafting != 0 && self->items != NULL) ? craft_item_registry_get(self->items, self->crafting) : NULL;
		g_autofree gchar *what = (def != NULL) ? g_strdup_printf("Makes: %s", def->name)
		                                       : g_strdup("Makes nothing: fill the grid with a recipe");
		g_autofree gchar *count = g_strdup_printf("Made %u", self->made);

		g_variant_dict_insert(props, "layout", "s", "crafter");
		add_bar(props, what, self->progress);
		add_bar(props, count, 0.0);
		break;
	}
	case CRAFT_POWER_KIND_WORK_LIGHT:
	{
		/* 0.33: on or off, lit or not, and the battery */
		gboolean cord = f0->fault == CRAFT_POWER_FAULT_NONE && f0->given > 0.0;
		g_autofree gchar *state = g_strdup_printf("%s%s", self->on ? (self->lit ? "On" : "On, but flat") : "Off",
		                                          cord ? ", on a powered cord" : ", on its battery");
		g_autofree gchar *line = g_strdup_printf("Battery %.0f of %.0f Wh (%.0f minutes lit)", self->charge_j / 3600.0,
		                                         s->capacity / 3600.0, s->watts > 0.0 ? self->charge_j / s->watts / 60.0 : 0.0);

		add_bar(props, state, self->lit ? 1.0 : 0.0);
		add_bar(props, line, s->capacity > 0.0 ? self->charge_j / s->capacity : 0.0);
		break;
	}
	default:
		if (is_two_port(self))
		{
			const CraftPowerFlow *f1 = &self->flow[1];
			g_autofree gchar *through = watts_text(f1->taken);
			g_autofree gchar *line = NULL;

			if (is_passthrough(self))
			{
				gdouble amps = setting_value(self);

				if (s->kind == CRAFT_POWER_KIND_METER)
					line = g_strdup_printf("%s at %.0f V, %.2f kWh in all", through, f1->voltage, self->metered_wh / 1000.0);
				else if (amps > 0.0)
					line = g_strdup_printf("%s: %s, rated %.0f A", closed(self) ? "Closed" : (self->blown ? "BLOWN" : "TRIPPED"),
					                       through, amps);
				else
					line = g_strdup_printf("%s: %s", closed(self) ? "On" : "Off", through);
				add_bar(props, line, closed(self) ? 1.0 : 0.0);
			}
			else
			{
				line = g_strdup_printf("%s of %s: %.0f V in, %.0f V out", through, rated, f0->voltage, setting_value(self));
				add_bar(props, line, s->watts > 0.0 ? f1->taken / s->watts : 0.0);
				/* (0.97) it gave 480 V to a 240 V wire, and nothing said how to change it */
				if (s->settings != NULL && s->settings->len > 1)
					g_variant_dict_insert(props, "text:Another voltage: use a wrench on it", "s", "");
			}
		}
		else
		{
			g_autofree gchar *got = watts_text(f0->given);
			g_autofree gchar *line = g_strdup_printf("Power %s of %s at %.0f V", got, rated, f0->voltage);

			add_bar(props, line, s->watts > 0.0 ? f0->given / s->watts : 0.0);
			if (s->kind == CRAFT_POWER_KIND_FURNACE)
				add_bar(props, "Smelting", self->progress);
			/* (0.97) a pump beside a lake, or on a dry one, had power and did nothing */
			if (s->kind == CRAFT_POWER_KIND_PUMP && f0->given >= s->watts * 0.9)
				g_variant_dict_insert(props, self->running > 0 ? "text:It pumps the water under it" :
				                      "text:No water under it, or no room in the pipes", "s", "");
		}
		break;
	}
	/* what is wrong, if anything */
	{
		CraftPowerFault fault = f0->fault != CRAFT_POWER_FAULT_NONE ? f0->fault : self->flow[1].fault;

		/* a work light on its battery is not "not connected": it needs no cord */
		if (s->kind == CRAFT_POWER_KIND_WORK_LIGHT && fault == CRAFT_POWER_FAULT_UNCONNECTED)
			fault = CRAFT_POWER_FAULT_NONE;

		if (fault != CRAFT_POWER_FAULT_NONE && !(is_two_port(self) && self->flow[1].fault == CRAFT_POWER_FAULT_NO_VOLTAGE &&
		                                         f0->fault == CRAFT_POWER_FAULT_NONE))
		{
			g_autofree gchar *line = g_strdup_printf("Fault: %s", craft_power_fault_to_string(fault));

			add_bar(props, line, 0.0);
			/* (0.97) standing side by side is not enough, and nothing said so */
			if (fault == CRAFT_POWER_FAULT_UNCONNECTED)
			{
				const gchar *how = "text:Lay wire to it from a generator or a battery";

				if (is_two_port(self))
					how = "text:It takes a wire at its back and one at its front";
				else if (s->kind == CRAFT_POWER_KIND_WIND)
					how = "text:Stand it on its tower, and lay wire from the foot of that";
				else if (s->kind == CRAFT_POWER_KIND_GENERATOR || s->kind == CRAFT_POWER_KIND_SOLAR || s->kind == CRAFT_POWER_KIND_BATTERY ||
				         s->kind == CRAFT_POWER_KIND_GEOTHERMAL)
					how = "text:Lay wire from it to what it is to feed";
				g_variant_dict_insert(props, how, "s", "");
			}
		}
	}
}

static guint16
craft_power_unit_block_state(
	CraftBlockEntity *entity
){
	CraftPowerUnit *self = CRAFT_POWER_UNIT(entity);

	switch (self->spec->kind)
	{
	case CRAFT_POWER_KIND_LAMP:
		return (self->flow[0].given >= self->spec->watts * 0.5) ? CRAFT_MACHINE_STATE_RUNNING : 0;
	case CRAFT_POWER_KIND_WORK_LIGHT:
		return self->lit ? CRAFT_MACHINE_STATE_RUNNING : 0;
	case CRAFT_POWER_KIND_SWITCH:
	case CRAFT_POWER_KIND_BREAKER:
	case CRAFT_POWER_KIND_FUSE:
	case CRAFT_POWER_KIND_DAYLIGHT:
		return closed(self) ? CRAFT_MACHINE_STATE_RUNNING : 0;
	default:
		return self->running > 0 ? CRAFT_MACHINE_STATE_RUNNING : 0;
	}
}

static void
craft_power_unit_dispose(
	GObject *object
){
	CraftPowerUnit *self = CRAFT_POWER_UNIT(object);

	g_clear_object(&self->items);
	g_clear_object(&self->smelting);
	G_OBJECT_CLASS(craft_power_unit_parent_class)->dispose(object);
}

static void
craft_power_unit_class_init(
	CraftPowerUnitClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	G_OBJECT_CLASS(klass)->dispose = craft_power_unit_dispose;
	be->kind = "power_unit";
	be->tick = craft_power_unit_tick;
	be->save = craft_power_unit_save;
	be->load = craft_power_unit_load;
	be->accepts = craft_power_unit_accepts;
	be->describe = craft_power_unit_describe;
	be->block_state = craft_power_unit_block_state;
}

static void
craft_power_unit_init(
	CraftPowerUnit *self
){
	self->on = TRUE;
	self->sky = TRUE;
}

/**
 * craft_power_unit_new:
 * @spec: (transfer none): the device, from a table that outlives it
 * @items: the item registry
 * @smelting: (nullable): furnace fuels and recipes (generators, furnaces)
 *
 * Returns: (transfer full): a new device of @spec's kind
 */
CraftBlockEntity *
craft_power_unit_new(
	const CraftPowerSpec *spec,
	CraftItemRegistry    *items,
	CraftSmeltingTable   *smelting
){
	CraftPowerUnit *self;
	guint slots = 0;

	g_return_val_if_fail(spec != NULL, NULL);
	g_return_val_if_fail(CRAFT_IS_ITEM_REGISTRY(items), NULL);
	self = g_object_new(CRAFT_TYPE_POWER_UNIT, NULL);
	self->spec = spec;
	self->items = g_object_ref(items);
	if (smelting != NULL)
		self->smelting = g_object_ref(smelting);
	switch (spec->kind)
	{
	case CRAFT_POWER_KIND_GENERATOR:
	case CRAFT_POWER_KIND_FURNACE:
		slots = 2;
		break;
	case CRAFT_POWER_KIND_WIND:
		slots = 3;
		break;
	case CRAFT_POWER_KIND_CRAFTER:
		slots = CRAFTER_SLOTS;
		break;
	default:
		break;
	}
	if (slots > 0)
		craft_block_entity_set_inventory(CRAFT_BLOCK_ENTITY(self), craft_inventory_new(slots, items));
	/* a new work light comes charged (0.33): one set down from the hand
	 * then takes its item's charge, one loaded its saved charge */
	if (spec->kind == CRAFT_POWER_KIND_WORK_LIGHT)
		self->charge_j = spec->capacity;
	return CRAFT_BLOCK_ENTITY(self);
}

/**
 * craft_power_unit_get_spec:
 * @self: a device
 *
 * Returns: (transfer none): what it is
 */
const CraftPowerSpec *
craft_power_unit_get_spec(
	CraftPowerUnit *self
){
	g_return_val_if_fail(CRAFT_IS_POWER_UNIT(self), NULL);
	return self->spec;
}

/**
 * craft_power_unit_get_charge:
 * @self: a battery
 *
 * Returns: its charge, 0..1
 */
gdouble
craft_power_unit_get_charge(
	CraftPowerUnit *self
){
	g_return_val_if_fail(CRAFT_IS_POWER_UNIT(self), 0.0);
	return (self->spec->capacity > 0.0) ? self->charge_j / self->spec->capacity : 0.0;
}

/**
 * craft_power_unit_get_pattern:
 * @self: an auto-crafter
 * @slot: a grid slot, 0..8
 *
 * Returns: the item that slot takes (its pattern), 0 when it has none or
 *   @self is not an auto-crafter
 */
guint16
craft_power_unit_get_pattern(
	CraftPowerUnit *self,
	guint           slot
){
	g_return_val_if_fail(CRAFT_IS_POWER_UNIT(self), 0);
	if (self->spec->kind != CRAFT_POWER_KIND_CRAFTER || slot >= CRAFTER_GRID)
		return 0;
	return self->pattern[slot];
}

/**
 * craft_power_unit_get_crafting:
 * @self: an auto-crafter
 *
 * Returns: the item its grid makes now (0: none), and @made_out the items
 *   it has made since it was set down
 */
guint16
craft_power_unit_get_crafting(
	CraftPowerUnit *self,
	guint          *made_out
){
	g_return_val_if_fail(CRAFT_IS_POWER_UNIT(self), 0);
	if (made_out != NULL)
		*made_out = self->made;
	return self->crafting;
}

/**
 * craft_power_unit_set_charge:
 * @self: a battery or a work light
 * @fraction: its charge, 0..1
 *
 * Sets what it holds (a work light set down keeps the charge it had when
 * it was picked up).
 */
void
craft_power_unit_set_charge(
	CraftPowerUnit *self,
	gdouble         fraction
){
	g_return_if_fail(CRAFT_IS_POWER_UNIT(self));
	if (!isfinite(fraction))
		return;
	self->charge_j = CLAMP(fraction, 0.0, 1.0) * self->spec->capacity;
	craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
}

/**
 * craft_power_unit_get_setting:
 * @self: a device
 *
 * Returns: its setting: a voltage, a rating in amperes, or 0
 */
gdouble
craft_power_unit_get_setting(
	CraftPowerUnit *self
){
	g_return_val_if_fail(CRAFT_IS_POWER_UNIT(self), 0.0);
	return setting_value(self);
}

/**
 * craft_power_unit_is_on:
 * @self: a switch, breaker, fuse, daylight switch or meter
 *
 * Returns: whether it passes power
 */
gboolean
craft_power_unit_is_on(
	CraftPowerUnit *self
){
	g_return_val_if_fail(CRAFT_IS_POWER_UNIT(self), FALSE);
	return closed(self);
}

/**
 * craft_power_unit_set_on:
 * @self: a switch or breaker
 * @on: closed (a breaker: reset) or open
 *
 * Switches it (a computer's power.setSwitch).
 */
void
craft_power_unit_set_on(
	CraftPowerUnit *self,
	gboolean        on
){
	g_return_if_fail(CRAFT_IS_POWER_UNIT(self));

	if (self->on == on)
		return;
	self->on = on;
	self->over = 0.0;
	if (!on)
		self->store_j = 0.0;
	craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
}

/**
 * craft_power_unit_get_metered:
 * @self: a power meter
 *
 * Returns: watt-hours it has passed
 */
gdouble
craft_power_unit_get_metered(
	CraftPowerUnit *self
){
	g_return_val_if_fail(CRAFT_IS_POWER_UNIT(self), 0.0);
	return self->metered_wh;
}

/**
 * craft_power_unit_set_environment:
 * @self: a device
 * @env: the daylight and wind
 * @tower: tower blocks under it (a wind turbine)
 * @sky: the sky above it is open (a solar panel)
 *
 * Set by the region before it solves its networks.
 */
void
craft_power_unit_set_environment(
	CraftPowerUnit              *self,
	const CraftPowerEnvironment *env,
	guint                        tower,
	gboolean                     sky
){
	g_return_if_fail(CRAFT_IS_POWER_UNIT(self));
	g_return_if_fail(env != NULL);

	self->env = *env;
	self->tower = tower;
	self->sky = sky;
}

/**
 * craft_power_unit_get_flow:
 * @self: a device
 * @port: 0, or 1 for a converter's output
 * @flow: (out caller-allocates): what it settled last tick
 *
 * What a port got and gave last tick (a computer's getPower).
 */
void
craft_power_unit_get_flow(
	CraftPowerUnit *self,
	guint           port,
	CraftPowerFlow *flow
){
	g_return_if_fail(CRAFT_IS_POWER_UNIT(self));
	g_return_if_fail(flow != NULL);

	*flow = self->flow[MIN(port, 1u)];
}
