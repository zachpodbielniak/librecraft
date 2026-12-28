/* craft-rack.c - racks, workstations, and the machines that cool them (0.83)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A rack is a block entity whose inventory has a slot for every height unit
 * (craft-compute.c has the rules of what fits).  Once a second it settles,
 * on its region's thread:
 *   1. which servers run: those switched on, the most important first, as
 *      far as its power strips allow;
 *   2. what it gets: electricity from its network, or its battery units;
 *   3. its heat: every watt warms it, the air and the coolers of the region
 *      take it away.  Over 75 degrees it slows, at 90 its shutoff opens;
 *      with the shutoff bridged it burns at 120;
 *   4. what it computed, told to the compute service (craft-datacenter.c),
 *      which answers how busy it wants each kind of server.
 *
 * Cooling is worked out for a whole region at once (craft_cooling_region_
 * tick()): room coolers serve racks near them, chillers liquid cooled
 * ones; what they take has to leave through towers or radiators, except
 * that a room cooler blows it outside by itself where there is air.
 */
#define G_LOG_DOMAIN "Librecraft"

#include "librecraft.h"
#include "craft-server-private.h"

#include <math.h>
#include <string.h>

/* a server that has nothing to do still draws this much of its watts */
#define IDLE_DRAW         (0.2)
/* ticks between a rack's RACK packets when nothing changed (players arriving) */
#define RESEND_TICKS      (100)
/* cells looked at to tell whether a cooler's room is closed */
#define ROOM_MAX          (1500)
#define ROOM_CHECK_TICKS  (200)
#define COOLER_TANK       (4000)
#define NAME_MAX_LENGTH   (32)

static CraftComputeTable *default_table = NULL;   /* (owned) read only once set */

/**
 * craft_rack_set_table: (skip)
 * @table: (nullable) (transfer none): data/compute.yaml, read
 *
 * What racks made from now on go by.  The server sets it as it starts,
 * before any region ticks.
 */
void
craft_rack_set_table(
	CraftComputeTable *table
){
	g_set_object(&default_table, table);
}

/**
 * craft_rack_get_table: (skip)
 *
 * Returns: (transfer none) (nullable): the table
 */
CraftComputeTable *
craft_rack_get_table(void)
{
	return default_table;
}

/* sends @packet (consumed) to the players of @region who hold the chunk of x, y, z */
static void
send_near(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	CraftPacket     *packet
){
	g_autoptr(CraftPacket) owned = packet;
	CraftChunkPos cp;
	gint64 key;
	guint i;

	craft_chunk_pos_from_block(x, y, z, &cp);
	key = craft_chunk_pos_key(&cp);
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (g_hash_table_contains(s->sent, &key))
			craft_connection_send(s->conn, owned);
	}
}

/* the port of a machine by its spec in data/power.yaml */
static guint
load_port(
	const gchar    *block,
	CraftPowerPort *ports
){
	CraftPowerTable *table = craft_power_table_get_default();
	const CraftPowerSpec *spec = (table != NULL && block != NULL) ? craft_power_table_get_spec(table, block) : NULL;

	if (spec == NULL)
		return 0;
	memset(ports, 0, sizeof(CraftPowerPort) * 2);
	ports[0].role = CRAFT_POWER_ROLE_LOAD;
	ports[0].current = spec->current;
	ports[0].min_voltage = spec->min_voltage;
	ports[0].max_voltage = spec->max_voltage;
	ports[0].faces = CRAFT_POWER_FACES_ALL;
	return 1;
}

/* degrees Celsius of the open air at (x, z), and how well it carries heat off */
static gdouble
outside(
	CraftServer *self,
	gint         x,
	gint         z,
	gdouble     *carries
){
	CraftDimension d = craft_dimension_at((gdouble)x, (gdouble)z);
	CraftWeather w;
	guint64 t;

	g_mutex_lock(&self->level_lock);
	t = self->level->time % 24000;
	g_mutex_unlock(&self->level_lock);
	*carries = 1.0;
	switch (d)
	{
	case CRAFT_DIMENSION_DEEP:
		return 45.0;
	case CRAFT_DIMENSION_MOON:
	case CRAFT_DIMENSION_TRANSIT:
		*carries = 0.05;                     /* nothing but what the floor takes */
		return (t < 12000) ? 40.0 : -80.0;
	case CRAFT_DIMENSION_MARS:
		*carries = 0.3;                      /* thin air */
		return (t < 12000) ? -20.0 : -70.0;
	default:
		craft_server_weather_at(self, x, z, &w);
		return -15.0 + 50.0 * CLAMP(w.temperature, 0.0, 1.0);
	}
}

/* ── racks ───────────────────────────────────────────────────────────── */

typedef struct
{
	gdouble load;      /* 0 to 1 */
	gdouble watts;     /* what it draws now */
	guint8  state;     /* CRAFT_SERVER_STATE_* */
} ServerNow;

/* units of the rack let to somebody for servers of their own (0.93).  Those
 * are in an inventory apart from the rack's: whatever opens, empties or robs
 * the rack finds only the landlord's. */
#define MAX_BAYS (3u)

typedef struct
{
	guint           from;
	guint           units;     /* 0: no such bay */
	gint64          price;     /* coins an hour */
	gchar          *tenant;    /* (owned) (nullable): nobody yet */
	gdouble         left;      /* of the hour paid for, 1 to 0; it passes only while it is served */
	gboolean        off;       /* the landlord switched it off */
	gboolean        locked;    /* somebody broke into the tenant's network: stands still */
	gchar          *owner;     /* (owned) (nullable) who gets the rent: whose rack it was when it was taken */
	CraftInventory *inv;       /* (owned) (nullable) as many slots as the rack has units */
	CraftRackLoads  loads;
} Bay;

struct _CraftRack
{
	CraftBlockEntity     parent_instance;

	gchar               *block;        /* (owned) its lowest block's name */
	const CraftRackSpec *spec;         /* (unowned) */
	gchar               *name;         /* (owned) (nullable) */
	CraftPowerFlow       power;        /* this tick's */
	gdouble              energy;       /* watt-ticks it got since it last settled */
	gdouble              wanted;       /* watts it asks for */
	gdouble              charging;     /* of those, for its batteries */
	guint                ticks;        /* since it last settled */
	guint64              age;
	guint64              sent_at;
	guint                sent_sum;     /* a checksum of what players were last sent */
	gdouble              temperature;
	gdouble              ambient;
	gdouble              cooling;      /* watts the coolers offered it this second */
	gdouble              battery;      /* Wh in its battery units */
	gboolean             bridged;      /* its emergency shutoff is off */
	gboolean             tripped;
	gboolean             let;          /* in a rented cage, last second */
	gboolean             looked;       /* what was held for bays that have nobody went back */
	gboolean             lively;       /* it ran last second */
	guint                thief;        /* seconds one has been at it (0.92) */
	guint                alarms;
	guint                burning;      /* seconds over CRAFT_COMPUTE_FIRE */
	ServerNow            now[CRAFT_RACK_MAX_UNITS];
	CraftRackLoads       loads;        /* what the service last asked */
	gdouble              builtin_load;
	Bay                  bays[MAX_BAYS];
};

static gboolean set_server (CraftRack *self, guint unit, const gchar *what, const gchar *value);
static void vacate (CraftServer *server, CraftRack *self, Bay *b, const gchar *why);

static void craft_rack_power_init (CraftPowerDeviceInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftRack, craft_rack, CRAFT_TYPE_BLOCK_ENTITY,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_POWER_DEVICE, craft_rack_power_init))

static guint
rack_ports(
	CraftPowerDevice *dev,
	CraftPowerPort   *ports
){
	return load_port(CRAFT_RACK(dev)->block, ports);
}

static gdouble
rack_want(
	CraftPowerDevice *dev,
	guint             port,
	gdouble           dt
){
	(void)port;
	(void)dt;
	return CRAFT_RACK(dev)->wanted;
}

static void
rack_settle(
	CraftPowerDevice     *dev,
	guint                 port,
	const CraftPowerFlow *flow,
	gdouble               dt
){
	(void)port;
	(void)dt;
	CRAFT_RACK(dev)->power = *flow;
}

static void
craft_rack_power_init(
	CraftPowerDeviceInterface *iface
){
	iface->get_ports = rack_ports;
	iface->want = rack_want;
	iface->settle = rack_settle;
}

/* its slots as an array of the rack's units */
static void
slots_of(
	CraftRack      *self,
	CraftItemStack *out
){
	CraftInventory *inv = craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self));
	guint i;

	memset(out, 0, sizeof(CraftItemStack) * CRAFT_RACK_MAX_UNITS);
	for (i = 0; inv != NULL && i < self->spec->units && i < craft_inventory_get_size(inv); i++)
		out[i] = *craft_inventory_get(inv, i);
	/* (0.93) and the tenants' */
	for (i = 0; i < MAX_BAYS; i++)
	{
		const Bay *b = &self->bays[i];
		guint k;

		for (k = b->from; b->tenant != NULL && k < b->from + b->units; k++)
			if (craft_inventory_get(b->inv, k)->count > 0)
				out[k] = *craft_inventory_get(b->inv, k);
	}
}

/* the bay that has any of @units units from @from on, or %NULL */
static Bay *
bay_over(
	CraftRack *self,
	guint      from,
	guint      units
){
	guint i;

	for (i = 0; i < MAX_BAYS; i++)
	{
		Bay *b = &self->bays[i];

		if (b->units > 0 && from < b->from + b->units && from + units > b->from)
			return b;
	}
	return NULL;
}

/* where what is in a unit is kept: the rack's own inventory, or a tenant's */
static CraftInventory *
inventory_of(
	CraftRack *self,
	guint      unit
){
	Bay *b = bay_over(self, unit, 1);

	return (b != NULL && b->tenant != NULL) ? b->inv : craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self));
}

/* what may be drawn, what the batteries give and hold, by the gear in it */
static void
limits(
	CraftRack            *self,
	const CraftItemStack *slots,
	gdouble              *max_watts,
	gdouble              *battery_watts,
	gdouble              *battery_size
){
	guint i;

	*max_watts = self->spec->max_watts;
	*battery_watts = 0.0;
	*battery_size = 0.0;
	for (i = 0; i < self->spec->units; i++)
	{
		const CraftGearSpec *g = (slots[i].count > 0) ? craft_compute_table_get_gear(default_table, slots[i].item) : NULL;

		if (g != NULL && g->kind == CRAFT_RACK_KIND_POWER)
			*max_watts += g->watts;
		if (g != NULL && g->kind == CRAFT_RACK_KIND_BATTERY)
		{
			*battery_watts += g->watts;
			*battery_size += g->battery;
		}
	}
}

/*
 * choose:
 *
 * Which servers run this second and what each draws: the ones switched on,
 * the higher priority first (the lower unit among equals), while the rack
 * may draw more.  Returns the watts of all of them.
 */
static gdouble
choose(
	CraftRack            *self,
	const CraftItemStack *slots,
	gdouble               max_watts,
	gdouble               thrift
){
	gdouble sum = 0.0;
	gint priority;
	guint i;

	self->alarms &= ~(CRAFT_RACK_ALARM_LIMIT | CRAFT_RACK_ALARM_WORN);
	for (i = 0; i < CRAFT_RACK_MAX_UNITS; i++)
	{
		self->now[i].watts = 0.0;
		self->now[i].load = 0.0;
		self->now[i].state = CRAFT_SERVER_STATE_OFF;
	}
	for (priority = 3; priority >= 0; priority--)
		for (i = 0; i < self->spec->units; i++)
		{
			const CraftGearSpec *g = (slots[i].count > 0) ? craft_compute_table_get_gear(default_table, slots[i].item) : NULL;
			CraftServerSettings set;
			const CraftRackLoads *loads;
			const Bay *bay;
			gdouble cap;
			gdouble load;
			gdouble watts;

			if (!craft_compute_gear_runs(g))
				continue;
			craft_server_settings_unpack(slots[i].data, &set);
			if ((gint)set.priority != priority || set.off)
				continue;
			bay = bay_over(self, i, 1);
			if (bay != NULL && bay->tenant != NULL && (bay->off || bay->locked))
				continue;
			loads = (bay != NULL && bay->tenant != NULL) ? &bay->loads : &self->loads;
			/* (0.92) worn out: it waits for somebody with a circuit board */
			if (slots[i].damage >= CRAFT_SERVER_WORN)
			{
				self->now[i].state = CRAFT_SERVER_STATE_TROUBLE;
				self->alarms |= CRAFT_RACK_ALARM_WORN;
				continue;
			}
			/* 0, 1, 2, 3: full power down to a quarter */
			cap = 1.0 - 0.25 * set.limit;
			load = (g->kind != CRAFT_RACK_KIND_CPU && g->kind != CRAFT_RACK_KIND_GPU) ? 0.5
			       : MIN((g->kind == CRAFT_RACK_KIND_GPU) ? loads->gpu[set.job] : loads->cpu[set.job], cap);
			watts = g->watts * (IDLE_DRAW + (1.0 - IDLE_DRAW) * load) * thrift;
			if (sum + watts > max_watts)
			{
				self->now[i].state = CRAFT_SERVER_STATE_TROUBLE;
				self->alarms |= CRAFT_RACK_ALARM_LIMIT;
				continue;
			}
			sum += watts;
			self->now[i].watts = watts;
			self->now[i].load = load;
			self->now[i].state = (load > 0.0) ? CRAFT_SERVER_STATE_BUSY : CRAFT_SERVER_STATE_IDLE;
		}
	return sum;
}

/* what got in past the rules (an operator's /put, a pipe that fills any
 * slot, a rack made smaller in data/compute.yaml) falls out again */
static void
throw_out(
	CraftRack       *self,
	CraftEntityTick *ctx
){
	CraftInventory *inv = craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self));
	guint end = 0;
	guint i;

	for (i = 0; inv != NULL && i < craft_inventory_get_size(inv); i++)
	{
		CraftItemStack st = *craft_inventory_get(inv, i);
		const CraftGearSpec *g;

		if (st.count == 0)
			continue;
		g = craft_compute_table_get_gear(default_table, st.item);
		if (g != NULL && st.count == 1 && i >= end && i + g->units <= self->spec->units && (!g->liquid || self->spec->liquid))
			end = i + g->units;
		else
		{
			gint x;
			gint y;
			gint z;
			gdouble pos[3];

			craft_block_entity_get_position(CRAFT_BLOCK_ENTITY(self), &x, &y, &z);
			pos[0] = x + 0.5;
			pos[1] = y + 1.0;
			pos[2] = z + 0.5;
			craft_region_spawn_item(ctx->server, ctx->region, pos, &st, NULL);
			craft_inventory_set(inv, i, NULL);
			craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
		}
	}
}

/* a server's own number, given the first time it is in a rack */
static void
number_servers(
	CraftServer *server,
	CraftRack   *self
){
	guint i;

	for (i = 0; i < self->spec->units; i++)
	{
		CraftInventory *inv = inventory_of(self, i);
		CraftItemStack st;
		CraftServerSettings set;

		if (inv == NULL)
			continue;
		st = *craft_inventory_get(inv, i);
		if (st.count == 0 || !craft_compute_gear_runs(craft_compute_table_get_gear(default_table, st.item)))
			continue;
		craft_server_settings_unpack(st.data, &set);
		if (set.serial != 0)
			continue;
		set.serial = craft_compute_new_serial(server);
		st.data = craft_server_settings_pack(&set);
		craft_inventory_set(inv, i, &st);
	}
}

/* what players near see: a RACK packet */
static CraftPacket *
rack_packet(
	CraftRack            *self,
	gboolean              opened,
	const CraftItemStack *slots,
	guint                *sum
){
	GVariantBuilder b;
	gint x;
	gint y;
	gint z;
	guint i;
	guint flags = (self->tripped ? 1u : 0u) | ((self->alarms & CRAFT_RACK_ALARM_HOT) != 0 ? 2u : 0u) |
	              ((self->alarms & CRAFT_RACK_ALARM_POWER) != 0 ? 4u : 0u) | (self->builtin_load > 0.0 ? 8u : 0u) |
	              (opened ? 16u : 0u);

	craft_block_entity_get_position(CRAFT_BLOCK_ENTITY(self), &x, &y, &z);
	g_variant_builder_init(&b, G_VARIANT_TYPE("a(yqy)"));
	*sum = flags + 1u;
	for (i = 0; i < self->spec->units; i++)
		if (slots[i].count > 0)
		{
			g_variant_builder_add(&b, "(yqy)", (guint8)i, slots[i].item, self->now[i].state);
			*sum = *sum * 31u + i * 7919u + slots[i].item * 13u + self->now[i].state;
		}
	return craft_packet_new(CRAFT_PACKET_RACK, g_variant_new("(iiiya(yqy))", x, y, z, (guint8)flags, &b));
}

/* a rack burns: one server is lost, and what burns around it catches fire */
static void
burn(
	CraftRack       *self,
	CraftEntityTick *ctx
){
	CraftInventory *inv = craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self));
	gint x;
	gint y;
	gint z;
	gint dx;
	gint dz;
	guint i;

	craft_block_entity_get_position(CRAFT_BLOCK_ENTITY(self), &x, &y, &z);
	craft_region_sound(ctx->server, ctx->region, "fizz", x + 0.5, y + 0.5, z + 0.5);
	for (dx = -1; dx <= 1; dx++)
		for (dz = -1; dz <= 1; dz++)
			craft_weather_light(ctx->server, ctx->region, x + dx, y - 1, z + dz);
	for (i = 0; inv != NULL && i < self->spec->units; i++)
		if (self->now[i].state != CRAFT_SERVER_STATE_OFF && craft_inventory_get(inv, i)->count > 0)
		{
			craft_inventory_set(inv, i, NULL);
			break;
		}
}

/* a second's wear of the servers that run (0.92) */
static void
wear(
	CraftRack   *self,
	CraftServer *server,
	gdouble      dt
){
	guint i;

	for (i = 0; i < self->spec->units; i++)
	{
		CraftInventory *inv = inventory_of(self, i);
		CraftItemStack st = (inv != NULL) ? *craft_inventory_get(inv, i) : (CraftItemStack){ 0 };
		const CraftGearSpec *g = (st.count > 0) ? craft_compute_table_get_gear(default_table, st.item) : NULL;
		guint steps;

		if (g == NULL || (g->kind != CRAFT_RACK_KIND_CPU && g->kind != CRAFT_RACK_KIND_GPU && g->kind != CRAFT_RACK_KIND_STORAGE) ||
		    (self->now[i].state != CRAFT_SERVER_STATE_IDLE && self->now[i].state != CRAFT_SERVER_STATE_BUSY))
			continue;
		steps = craft_outages_wear(server, self->now[i].load, self->temperature, dt);
		if (steps == 0)
			continue;
		st.damage = (guint16)MIN(st.damage + steps, CRAFT_SERVER_WORN);
		craft_inventory_set(inv, i, &st);
		craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
	}
}

/**
 * craft_rack_put_out: (skip)
 * @self: a rack (its region's thread)
 *
 * An extinguisher: it cools down, and stays off until it is reset.
 *
 * Returns: whether it was burning
 */
gboolean
craft_rack_put_out(
	CraftRack *self
){
	gboolean burnt = self->temperature >= CRAFT_COMPUTE_FIRE;

	if (self->temperature > 60.0)
	{
		self->temperature = 60.0;
		self->tripped = self->tripped || burnt;
		self->burning = 0;
		craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
	}
	return burnt;
}

/**
 * craft_rack_mend: (skip)
 * @self: a rack (its region's thread)
 * @unit: where a server is
 *
 * Returns: whether there was a worn one, now half its wear younger
 */
gboolean
craft_rack_mend(
	CraftRack *self,
	guint      unit
){
	CraftInventory *inv = (unit < self->spec->units) ? inventory_of(self, unit) : NULL;
	CraftItemStack st;

	if (inv == NULL || unit >= self->spec->units)
		return FALSE;
	st = *craft_inventory_get(inv, unit);
	if (st.count == 0 || st.damage == 0 || !craft_compute_gear_runs(craft_compute_table_get_gear(default_table, st.item)))
		return FALSE;
	st.damage = (st.damage > CRAFT_SERVER_WORN / 2) ? (guint16)(st.damage - CRAFT_SERVER_WORN / 2) : 0;
	craft_inventory_set(inv, unit, &st);
	craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
	return TRUE;
}

/**
 * craft_rack_steal: (skip)
 * @self: a rack (its region's thread)
 * @out: (out): what was taken
 *
 * Takes the best server out.
 *
 * Returns: whether there was one
 */
gboolean
craft_rack_steal(
	CraftRack      *self,
	CraftItemStack *out
){
	CraftInventory *inv = craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self));
	gdouble best = 0.0;
	gint at = -1;
	guint i;

	for (i = 0; inv != NULL && i < self->spec->units; i++)
	{
		const CraftItemStack *st = craft_inventory_get(inv, i);
		const CraftGearSpec *g = (st->count > 0) ? craft_compute_table_get_gear(default_table, st->item) : NULL;

		if (g != NULL && g->gpu + g->cpu > best)
		{
			best = g->gpu + g->cpu;
			at = (gint)i;
		}
	}
	if (at < 0)
		return FALSE;
	*out = *craft_inventory_get(inv, (guint)at);
	craft_inventory_set(inv, (guint)at, NULL);
	craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
	return TRUE;
}

/**
 * craft_rack_give_back: (skip)
 * @self: a rack craft_rack_steal() was just asked for
 * @what: what it gave
 */
void
craft_rack_give_back(
	CraftRack            *self,
	const CraftItemStack *what
){
	CraftInventory *inv = craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self));
	CraftItemStack slots[CRAFT_RACK_MAX_UNITS];
	gint at;

	slots_of(self, slots);
	at = craft_compute_rack_find(default_table, self->spec, slots, 0, what->item);
	if (at >= 0 && bay_over(self, (guint)at, craft_compute_table_get_gear(default_table, what->item)->units) != NULL)
		at = -1;
	if (inv != NULL && at >= 0)
		craft_inventory_set(inv, (guint)at, what);
}

/* who a rack computes for: its owner; in a rented cage its tenant (0.90); and
 * what a tenant left behind, for whose land it is */
static const gchar *
whose(
	CraftServer *server,
	CraftRack   *self,
	gboolean    *let
){
	const gchar *owner = craft_block_entity_get_owner(CRAFT_BLOCK_ENTITY(self));
	const CraftClaim *claim = NULL;
	const gchar *tenant;
	gint x;
	gint y;
	gint z;

	craft_block_entity_get_position(CRAFT_BLOCK_ENTITY(self), &x, &y, &z);
	tenant = craft_rent_tenant_at(server, x, z);
	*let = tenant != NULL;
	if (tenant != NULL)
		return tenant;
	/* (a server claim is nobody's: what stands there stays its builder's) */
	if (!craft_claims_allows(server, owner != NULL ? owner : "@nobody", FALSE, x, z, CRAFT_CLAIM_ACTION_USE, &claim))
		return (claim != NULL && claim->owner != NULL) ? claim->owner : owner;
	return owner;
}

static void
tell(
	CraftServer *server,
	const gchar *who,
	const gchar *format,
	...
) G_GNUC_PRINTF(3, 4);

static void
tell(
	CraftServer *server,
	const gchar *who,
	const gchar *format,
	...
){
	CraftSession *s = (who != NULL) ? craft_server_find_session(server, who) : NULL;
	g_autofree gchar *line = NULL;
	va_list args;

	if (s == NULL)
		return;
	va_start(args, format);
	line = g_strdup_vprintf(format, args);
	va_end(args);
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
}

/* what the service calls a bay: its rack's key, and which one it is in bits
 * no block's key has */
static gint64
bay_key(
	CraftRack *self,
	const Bay *b
){
	gint x;
	gint y;
	gint z;

	craft_block_entity_get_position(CRAFT_BLOCK_ENTITY(self), &x, &y, &z);
	return craft_block_key(x, y, z) | ((gint64)(b - self->bays + 1) << 56);
}

/* seconds an hour of rent lasts */
static gdouble
bay_hour(
	CraftServer *server
){
	return (gdouble)MAX(craft_config_get_int(server->config, "server.compute.lease_hour_seconds"), 1);
}

/* the tenant's time is over: what was not served is paid back, their servers
 * wait at a job board, and the units are free for the next one */
static void
vacate(
	CraftServer *server,
	CraftRack   *self,
	Bay         *b,
	const gchar *why
){
	guint i;

	if (b->tenant == NULL)
		return;
	craft_let_bay_settle(server, bay_key(self, b), b->owner, 1.0 - b->left);
	for (i = b->from; i < b->from + b->units; i++)
	{
		CraftItemStack st = *craft_inventory_get(b->inv, i);

		if (st.count == 0)
			continue;
		craft_inventory_set(b->inv, i, NULL);
		craft_storage_add(server, b->tenant, &st);
		/* the chunk and the board are two files: written soon, and together */
		g_atomic_int_set(&server->save_soon, TRUE);
	}
	craft_compute_forget(server, bay_key(self, b));
	craft_internet_host_gone(server, (guint64)bay_key(self, b));
	tell(server, b->tenant, "Your units in a rack are given up (%s). Servers you had there wait at a job board: /job collect.", why);
	g_clear_pointer(&b->tenant, g_free);
	g_clear_pointer(&b->owner, g_free);
	b->left = 0.0;
	b->off = b->locked = FALSE;
	memset(&b->loads, 0, sizeof(b->loads));
	craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
}

/* whether a bay gets what is paid for while the rack runs: not when all that is
 * in it finds no electricity left by the owner's own.  A server its tenant
 * switched off, or wore out, is the tenant's affair: the units are kept */
static gboolean
served(
	CraftRack *self,
	const Bay *b
){
	gboolean any = FALSE;
	guint i;

	for (i = b->from; i < b->from + b->units; i++)
	{
		if (craft_inventory_get(b->inv, i)->count == 0)
			continue;
		any = TRUE;
		if (self->now[i].state != CRAFT_SERVER_STATE_TROUBLE || craft_inventory_get(b->inv, i)->damage >= CRAFT_SERVER_WORN)
			return TRUE;
	}
	return !any;
}

/* a second of the bays: paid ahead by the hour, and only hours that are served count */
static void
bays_tick(
	CraftServer *server,
	CraftRack   *self,
	gboolean     live,
	gdouble      dt
){
	guint i;

	for (i = 0; i < MAX_BAYS; i++)
	{
		Bay *b = &self->bays[i];
		g_autofree gchar *why = NULL;

		if (b->tenant == NULL || !live || b->off || b->locked || !served(self, b))
			continue;
		b->left -= dt / bay_hour(server);
		if (b->left > 0.0)
			continue;
		b->left = 0.0;
		craft_let_bay_settle(server, bay_key(self, b), b->owner, 1.0);
		if (!craft_let_bay_pay(server, bay_key(self, b), b->tenant, b->price, &why))
			vacate(server, self, b, why != NULL ? why : "it was not paid");
		else
		{
			b->left = 1.0;
			craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
		}
	}
}

/**
 * craft_rack_vacate: (skip)
 * @server: the server
 * @self: a rack about to be broken
 *
 * Its tenants' servers go to their storage, not on the floor.
 */
void
craft_rack_vacate(
	CraftServer *server,
	CraftRack   *self
){
	guint i;

	for (i = 0; i < MAX_BAYS; i++)
		vacate(server, self, &self->bays[i], "the rack is gone");
}

/**
 * craft_rack_is_tenant: (skip)
 * @self: a rack
 * @who: a player
 * @unit: one of its units
 *
 * Returns: whether that unit is let to them
 */
gboolean
craft_rack_is_tenant(
	CraftRack   *self,
	const gchar *who,
	guint        unit
){
	const Bay *b = bay_over(self, unit, 1);

	return b != NULL && b->tenant != NULL && g_ascii_strcasecmp(b->tenant, who) == 0;
}

/**
 * craft_rack_bay_command: (skip)
 * @server: the server
 * @s: who
 * @self: the rack they look at
 * @argc: number of arguments
 * @argv: (array length=argc): "offer", "take", "end", "job", ...
 *
 * /bay, from the global tick: units of a rack to let.
 *
 * Returns: (transfer full): the answer
 */
gchar *
craft_rack_bay_command(
	CraftServer  *server,
	CraftSession *s,
	CraftRack    *self,
	gint          argc,
	gchar       **argv
){
	const gchar *sub = (argc >= 1) ? argv[0] : "list";
	gboolean let;
	const gchar *owner = whose(server, self, &let);
	gboolean mine = owner != NULL && g_ascii_strcasecmp(owner, s->name) == 0;
	Bay *b = NULL;
	gint x;
	gint y;
	gint z;
	guint i;

	/* (a workstation is a rack without units) */
	if (self->spec->units == 0)
		return g_strdup("Nothing of this can be let.");
	craft_block_entity_get_position(CRAFT_BLOCK_ENTITY(self), &x, &y, &z);
	if (g_strcmp0(sub, "list") == 0)
	{
		GString *out = g_string_new(NULL);

		for (i = 0; i < MAX_BAYS; i++)
		{
			b = &self->bays[i];
			if (b->units == 0)
				continue;
			g_string_append_printf(out, "%sunits %u to %u: %" G_GINT64_FORMAT " coins an hour, ", out->len > 0 ? "; " : "", b->from + 1,
			                       b->from + b->units, b->price);
			if (b->tenant == NULL)
				g_string_append(out, "free");
			else
				g_string_append_printf(out, "let to %s%s", b->tenant, b->off ? " (switched off)" : "");
		}
		if (out->len == 0)
			g_string_append(out, "Nothing of this rack is to let. Its owner says /bay offer FROM TO PRICE.");
		return g_string_free(out, FALSE);
	}
	if (g_strcmp0(sub, "offer") == 0)
	{
		CraftItemStack slots[CRAFT_RACK_MAX_UNITS];
		gint64 from = 0;
		gint64 to = 0;
		gint64 price = -1;

		if (!mine)
			return g_strdup("It is not your rack.");
		if (argc != 4 || !g_ascii_string_to_signed(argv[1], 10, 1, self->spec->units, &from, NULL) || !g_ascii_string_to_signed(argv[2], 10, from, self->spec->units, &to, NULL) ||
		    !g_ascii_string_to_signed(argv[3], 10, 0, 1000000, &price, NULL))
			return g_strdup_printf("usage: /bay offer FROM TO PRICE (units 1 to %u from the bottom, coins an hour)", self->spec->units);
		if (bay_over(self, (guint)from - 1, (guint)(to - from) + 1) != NULL)
			return g_strdup("Some of those units are to let already: /bay withdraw UNIT first.");
		slots_of(self, slots);
		for (i = 0; i < self->spec->units; i++)
		{
			const CraftGearSpec *g = (slots[i].count > 0) ? craft_compute_table_get_gear(default_table, slots[i].item) : NULL;

			if (g != NULL && (gint64)i < to && (gint64)(i + g->units) > from - 1)
				return g_strdup("Take out what is in those units first.");
		}
		for (i = 0; i < MAX_BAYS && self->bays[i].units > 0; i++)
			;
		if (i == MAX_BAYS)
			return g_strdup_printf("A rack has room for %u tenants.", MAX_BAYS);
		b = &self->bays[i];
		b->from = (guint)from - 1;
		b->units = (guint)(to - from) + 1;
		b->price = price;
		craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
		return g_strdup("Offered. Whoever looks at the rack and says /bay take has them.");
	}
	/* the rest is about one bay: with a unit, that one; else the first that fits */
	{
		gint64 unit = 0;
		guint fits = 0;
		gboolean owners = g_strcmp0(sub, "withdraw") == 0 || g_strcmp0(sub, "on") == 0 || g_strcmp0(sub, "off") == 0;

		/* a unit that is none is no reason to take the first tenant there is */
		if (argc >= 2 && g_strcmp0(sub, "job") != 0 && !g_ascii_string_to_signed(argv[1], 10, 1, self->spec->units, &unit, NULL))
			return g_strdup_printf("A unit is a number from 1 to %u.", self->spec->units);
		if (unit >= 1)
			b = bay_over(self, (guint)unit - 1, 1);
		else
			for (i = 0; i < MAX_BAYS; i++)
			{
				Bay *it = &self->bays[i];

				if (it->units > 0 && (owners || (g_strcmp0(sub, "take") == 0 ? it->tenant == NULL
				                                 : it->tenant != NULL && g_ascii_strcasecmp(it->tenant, s->name) == 0)))
				{
					b = (b == NULL) ? it : b;
					fits++;
				}
			}
		if (b == NULL)
			return g_strdup("There are no such units here: /bay list.");
		if (owners && !mine)
			return g_strdup("It is not your rack.");
		/* not the wrong tenant's by accident */
		if (owners && fits > 1)
			return g_strdup("Say which: one of its units after the command (/bay list has them).");
	}
	if (g_strcmp0(sub, "take") == 0)
	{
		g_autofree gchar *why = NULL;

		if (b->tenant != NULL)
			return g_strdup("They are let already.");
		if (mine || owner == NULL)
			return g_strdup("It is your own rack, or nobody's.");
		if (!craft_let_bay_pay(server, bay_key(self, b), s->name, b->price, &why))
			return g_strdup(why != NULL ? why : "It could not be paid.");
		if (b->inv == NULL)
			b->inv = craft_inventory_new(CRAFT_RACK_MAX_UNITS, server->items);
		b->tenant = g_strdup(s->name);
		g_free(b->owner);
		b->owner = g_strdup(owner);
		b->off = FALSE;
		b->left = 1.0;
		craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
		tell(server, owner, "%s took units %u to %u of your rack.", s->name, b->from + 1, b->from + b->units);
		return g_strdup_printf("Units %u to %u are yours for %" G_GINT64_FORMAT " coins an hour it runs. Put servers in by hand; /bay job JOB says what for; /bay end gives them up.",
		                       b->from + 1, b->from + b->units, b->price);
	}
	if (g_strcmp0(sub, "off") == 0 || g_strcmp0(sub, "on") == 0)
	{
		if (b->tenant == NULL)
			return g_strdup("Nobody has those units.");
		b->off = g_strcmp0(sub, "off") == 0;
		craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
		tell(server, b->tenant, b->off ? "Your servers in %s's rack were switched off. You pay nothing meanwhile." : "Your servers in %s's rack are on again.", owner);
		return g_strdup(b->off ? "Switched off. No rent runs meanwhile." : "Switched on.");
	}
	if (g_strcmp0(sub, "withdraw") == 0)
	{
		vacate(server, self, b, "the owner ended it");
		b->units = 0;
		craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
		return g_strdup("Withdrawn.");
	}
	/* the tenant's own */
	if (b->tenant == NULL || g_ascii_strcasecmp(b->tenant, s->name) != 0)
		return g_strdup("Those units are not yours.");
	if (g_strcmp0(sub, "end") == 0)
	{
		vacate(server, self, b, "you ended it");
		return g_strdup("Given up.");
	}
	if (g_strcmp0(sub, "job") == 0)
	{
		const gchar *word = (argc >= 2) ? argv[argc - 1] : "";
		CraftRackJob job;

		if (!craft_rack_job_from_string(word, &job))
			return g_strdup("usage: /bay job JOB (any, ai, mine, project, rent, host)");
		for (i = b->from; i < b->from + b->units; i++)
			(void)set_server(self, i, "job", word);
		return g_strdup_printf("Your servers here are for: %s.", craft_rack_job_to_string(job));
	}
	if (g_strcmp0(sub, "mend") == 0)
	{
		guint16 board = craft_item_registry_lookup(server->items, "circuit_board");
		guint mended = 0;

		for (i = b->from; i < b->from + b->units; i++)
		{
			guint k;

			if (craft_inventory_get(b->inv, i)->count == 0 || craft_inventory_get(b->inv, i)->damage < CRAFT_SERVER_WORN / 2)
				continue;
			for (k = 0; k < craft_inventory_get_size(s->inventory); k++)
			{
				CraftItemStack st = *craft_inventory_get(s->inventory, k);

				if (st.item != board || st.count == 0 || board == CRAFT_ITEM_NONE || !craft_rack_mend(self, i))
					continue;
				st.count--;
				craft_inventory_set(s->inventory, k, st.count > 0 ? &st : NULL);
				s->inv_dirty = TRUE;
				mended++;
				break;
			}
		}
		if (mended > 0)
			craft_session_sound(s, "mend");
		return g_strdup_printf("%u of your servers here mended (a circuit board each, from half worn on).", mended);
	}
	return g_strdup("usage: /bay list | take [UNIT] | job JOB | mend | end | offer FROM TO PRICE | off [UNIT] | on [UNIT] | withdraw [UNIT]");
}

/* a line in the chat of one player, wherever they are (from any thread) */
static void
tell_one(
	CraftServer *server,
	const gchar *who,
	const gchar *format,
	gint         x,
	gint         y,
	gint         z
){
	ChatLine *line = g_new0(ChatLine, 1);
	g_autofree gchar *at = g_strdup_printf("%d %d %d", x, y, z);
	g_auto(GStrv) parts = g_strsplit(format, "@", 2);

	line->announce = TRUE;
	line->only = g_strdup(who);
	line->text = g_strjoinv(at, parts);
	g_async_queue_push(server->chat, line);
}

/* one second of a rack: power, heat, work */
static void
settle(
	CraftRack       *self,
	CraftEntityTick *ctx,
	gdouble          dt
){
	CraftServer *server = ctx->server;
	CraftBlockEntity *entity = CRAFT_BLOCK_ENTITY(self);
	const gchar *owner = craft_block_entity_get_owner(entity);
	CraftItemStack slots[CRAFT_RACK_MAX_UNITS];
	CraftRackReport report;
	CraftRackReport theirs[MAX_BAYS];
	CraftNetHostReport net;
	gdouble got = self->energy / MAX(self->ticks, 1u);
	gdouble asked = self->wanted;
	gdouble max_watts;
	gdouble battery_watts;
	gdouble battery_size;
	gdouble draw;
	gdouble carries;
	gdouble speed;
	gdouble thrift = 1.0 - craft_compute_bonus(server, owner, "airflow");
	gboolean on = craft_block_entity_get_enabled(entity);
	gboolean live;
	gint x;
	gint y;
	gint z;
	guint i;

	craft_block_entity_get_position(entity, &x, &y, &z);
	throw_out(self, ctx);
	number_servers(server, self);
	slots_of(self, slots);
	limits(self, slots, &max_watts, &battery_watts, &battery_size);
	self->alarms &= CRAFT_RACK_ALARM_LIMIT;
	{
		gboolean let = FALSE;

		owner = whose(server, self, &let);
		/* Fix: CWE-1188 - a landlord leaves no rack that burns behind */
		if (let && !self->let)
			self->bridged = FALSE;
		/* another has the whole rack now: who had units of it from the last one goes */
		for (i = 0; let != self->let && i < MAX_BAYS; i++)
			vacate(server, self, &self->bays[i], "the rack has changed hands");
		for (i = 0; let != self->let && i < MAX_BAYS; i++)
			self->bays[i].units = 0;
		if (let != self->let)
			slots_of(self, slots);
		self->let = let;
	}
	/* after a crash an hour may be held for units nobody has: the rack and the
	 * ledger are two files */
	for (i = 0; !self->looked && i < MAX_BAYS; i++)
	{
		if (self->bays[i].tenant == NULL)
			craft_let_bay_settle(server, bay_key(self, &self->bays[i]), NULL, 0.0);
		else
			craft_let_bay_wanted(server, bay_key(self, &self->bays[i]));
	}
	self->looked = TRUE;
	for (i = 0; i < MAX_BAYS; i++)
		self->bays[i].locked = self->bays[i].tenant != NULL && craft_outages_locked(server, self->bays[i].tenant);
	/* (0.92) somebody broke into the owner's network */
	if (craft_outages_locked(server, owner))
	{
		self->alarms |= CRAFT_RACK_ALARM_LOCKED;
		on = FALSE;
	}

	/* 1. who runs, and what that takes */
	draw = choose(self, slots, max_watts, thrift);
	if (self->spec->watts > 0.0)
	{
		gdouble busy = MAX(self->loads.gpu[CRAFT_RACK_JOB_ANY], self->loads.cpu[CRAFT_RACK_JOB_ANY]);

		self->builtin_load = busy;
		draw += self->spec->watts * (IDLE_DRAW + (1.0 - IDLE_DRAW) * busy) * thrift;
	}
	if (!on || self->tripped)
		draw = 0.0;

	/* 2. is there the electricity for it: the network's, else the batteries' */
	live = draw > 0.0;
	self->battery = MIN(self->battery, battery_size);
	/* (against what was asked for: a load that has just risen is asked for now
	 * and comes with the next second, it is no failure) */
	if (live && (asked <= 0.0 || got < asked * 0.9))
	{
		if (battery_watts >= draw && self->battery >= draw * dt / 3600.0)
		{
			self->battery -= draw * dt / 3600.0;
			self->alarms |= CRAFT_RACK_ALARM_BATTERY;
		}
		else
		{
			live = FALSE;
			self->alarms |= CRAFT_RACK_ALARM_POWER;
		}
	}
	else if (self->charging > 0.0 && got >= asked * 0.9)
		self->battery = MIN(battery_size, self->battery + self->charging * dt / 3600.0 * 0.95);
	self->charging = (battery_size - self->battery > battery_size * 0.001 && on) ? MIN(battery_watts * 0.1, (battery_size - self->battery) * 3600.0) : 0.0;
	self->wanted = draw + self->charging;
	if (!live)
	{
		for (i = 0; i < self->spec->units; i++)
			if (self->now[i].state != CRAFT_SERVER_STATE_OFF)
				self->now[i].state = (self->tripped || !on) ? CRAFT_SERVER_STATE_OFF : CRAFT_SERVER_STATE_TROUBLE;
		self->builtin_load = 0.0;
	}

	/* 3. heat */
	self->ambient = outside(server, x, z, &carries);
	/* indoors (anywhere under a roof, nearly) it is never freezing */
	if (carries >= 1.0)
		self->ambient = MAX(self->ambient, 5.0);
	speed = craft_compute_throttle(self->temperature);
	{
		CraftRackSpec here = *self->spec;

		here.passive *= carries;
		self->temperature = craft_compute_heat_step(&here, self->temperature, self->ambient, live ? draw : 0.0, self->cooling,
		                                            craft_compute_rack_gaps(default_table, self->spec, slots), dt);
	}
	if (self->temperature > CRAFT_COMPUTE_HOT)
	{
		self->alarms |= CRAFT_RACK_ALARM_HOT;
		if (self->age % 40 == 0)
			craft_region_sound(server, ctx->region, "rack_alarm", x + 0.5, y + 0.5, z + 0.5);
	}
	if (self->temperature >= CRAFT_COMPUTE_TRIP && !self->bridged && !self->tripped)
	{
		self->tripped = TRUE;
		craft_region_sound(server, ctx->region, "rack_trip", x + 0.5, y + 0.5, z + 0.5);
		/* (0.97) its owner hears of it wherever they are: it went dark, and who
		 * was not beside it found out by the compute that was missing.  So do
		 * those who rent units in it, though the button is not theirs */
		if (craft_block_entity_get_owner(entity) != NULL)
			tell_one(server, craft_block_entity_get_owner(entity),
			         "Your rack at @ was too hot: its emergency shutoff has opened. Let it cool, find out why, and press Reset in its window.",
			         x, y, z);
		for (i = 0; i < MAX_BAYS; i++)
		{
			guint k;

			for (k = 0; k < i && g_strcmp0(self->bays[k].tenant, self->bays[i].tenant) != 0; k++)
				;
			if (k == i && self->bays[i].tenant != NULL && g_strcmp0(self->bays[i].tenant, craft_block_entity_get_owner(entity)) != 0)
				tell_one(server, self->bays[i].tenant,
				         "The rack at @, where you rent, was too hot and has shut off. Its owner has been told.", x, y, z);
		}
		craft_block_entity_changed(entity);
	}
	if (self->tripped)
		self->alarms |= CRAFT_RACK_ALARM_TRIPPED;
	if (self->temperature >= CRAFT_COMPUTE_FIRE)
	{
		if (++self->burning % 5 == 0)
		{
			burn(self, ctx);
			craft_block_entity_changed(entity);
		}
	}
	else
		self->burning = 0;

	/* 4. what it did, and what to do next */
	memset(&net, 0, sizeof(net));
	memset(&report, 0, sizeof(report));
	report.key = craft_block_key(x, y, z);
	report.owner = owner;
	report.name = self->name;
	report.watts = live ? draw : 0.0;
	report.temperature = self->temperature;
	report.alarms = self->alarms;
	memset(theirs, 0, sizeof(theirs));
	for (i = 0; i < self->spec->units; i++)
	{
		const Bay *bay = bay_over(self, i, 1);
		CraftRackReport *to = (bay != NULL && bay->tenant != NULL) ? &theirs[bay - self->bays] : &report;
		const CraftGearSpec *g = (slots[i].count > 0) ? craft_compute_table_get_gear(default_table, slots[i].item) : NULL;
		CraftServerSettings set;
		gdouble cap;

		if (!craft_compute_gear_runs(g))
			continue;
		/* what is on the way, not what computes */
		if (g->kind > CRAFT_RACK_KIND_STORAGE)
		{
			gboolean runs = live && self->now[i].state != CRAFT_SERVER_STATE_OFF && self->now[i].state != CRAFT_SERVER_STATE_TROUBLE;

			net.router = net.router || g->kind == CRAFT_RACK_KIND_ROUTER;
			net.powered = net.powered || (g->kind == CRAFT_RACK_KIND_ROUTER && runs);
			net.fast = net.fast || (g->kind == CRAFT_RACK_KIND_SWITCH && runs);
			net.firewall += (g->kind == CRAFT_RACK_KIND_FIREWALL && runs) ? MAX(g->level, 1u) : 0u;
			continue;
		}
		to->servers++;
		if (!live || self->now[i].state == CRAFT_SERVER_STATE_OFF || self->now[i].state == CRAFT_SERVER_STATE_TROUBLE)
			continue;
		craft_server_settings_unpack(slots[i].data, &set);
		cap = (1.0 - 0.25 * set.limit) * speed;
		to->running++;
		to->storage += g->storage;
		to->cpu[set.job] += g->cpu * cap;
		to->gpu[set.job] += g->gpu * cap;
		if (g->kind != CRAFT_RACK_KIND_STORAGE)
		{
			to->cpu_done[set.job] += g->cpu * self->now[i].load * speed * dt;
			to->gpu_done[set.job] += g->gpu * self->now[i].load * speed * dt;
		}
	}
	if (self->spec->watts > 0.0)
	{
		report.servers++;
		if (live)
		{
			report.running++;
			report.cpu[CRAFT_RACK_JOB_ANY] += self->spec->cpu * speed;
			report.gpu[CRAFT_RACK_JOB_ANY] += self->spec->gpu * speed;
			report.cpu_done[CRAFT_RACK_JOB_ANY] += self->spec->cpu * self->builtin_load * speed * dt;
			report.gpu_done[CRAFT_RACK_JOB_ANY] += self->spec->gpu * self->builtin_load * speed * dt;
		}
	}
	craft_compute_report(server, &report, &self->loads);
	/* (0.93) and the tenants' servers, each for its own */
	for (i = 0; i < MAX_BAYS; i++)
	{
		Bay *b = &self->bays[i];
		CraftNetHostReport at;

		if (b->tenant == NULL)
			continue;
		theirs[i].key = bay_key(self, b);
		theirs[i].owner = b->tenant;
		theirs[i].name = "bay";
		theirs[i].temperature = self->temperature;
		theirs[i].alarms = self->alarms;
		craft_compute_report(server, &theirs[i], &b->loads);
		memset(&at, 0, sizeof(at));
		at.kind = CRAFT_NET_HOST_RACK;
		at.id = (guint64)theirs[i].key;
		at.at[0] = x;
		at.at[1] = y;
		at.at[2] = z;
		at.owner = b->tenant;
		at.name = "bay";
		at.guest = TRUE;
		craft_internet_host(server, &at);
	}
	/* (0.93) heard when it starts */
	if (live && !self->lively && self->spec->units > 0)
		craft_region_sound(server, ctx->region, "rack_start", x + 0.5, y + 0.5, z + 0.5);
	self->lively = live;
	bays_tick(server, self, live, dt);
	/* (0.92) what running does to them, and who comes for them */
	if (live)
		wear(self, server, dt);
	{
		gdouble tf = 0.0;

		for (i = 0; i < CRAFT_RACK_N_JOBS; i++)
			tf += report.gpu[i];
		if (self->spec->units > 0)
			craft_outages_rack_tick(server, ctx->region, entity, owner, tf, &self->thief);
	}
	net.kind = CRAFT_NET_HOST_RACK;
	net.id = (guint64)report.key;
	net.at[0] = x;
	net.at[1] = y;
	net.at[2] = z;
	net.owner = owner;
	net.name = (self->name != NULL) ? self->name : (self->spec->units > 0) ? "rack" : "workstation";
	craft_internet_host(server, &net);
	self->energy = 0.0;
	self->ticks = 0;
}

static void
craft_rack_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftRack *self = CRAFT_RACK(entity);
	CraftItemStack slots[CRAFT_RACK_MAX_UNITS];
	gint x;
	gint y;
	gint z;

	self->age++;
	self->ticks++;
	self->energy += self->power.given;
	memset(&self->power, 0, sizeof(self->power));
	craft_block_entity_get_position(entity, &x, &y, &z);
	if ((self->age + (guint64)((x * 7 + z * 13 + y) & 0xff)) % 20 == 0)
	{
		settle(self, ctx, self->ticks * ctx->dt);
		/* an open window shows a live rack; the chunk need not be saved for that */
		{
			guint i;

			for (i = 0; i < ctx->region->sessions->len; i++)
			{
				CraftSession *s = g_ptr_array_index(ctx->region->sessions, i);

				if (s->container_open && s->container_vehicle == 0 && s->container[0] == x && s->container[1] == y && s->container[2] == z)
					s->container_dirty = TRUE;
			}
		}
	}
	/* players near: at once when something changed, now and then for those arriving */
	if (self->age % 4 == 0)
	{
		g_autoptr(CraftPacket) packet = NULL;
		guint sum;

		gboolean opened = FALSE;
		guint i;

		/* (0.93) somebody has its window open: so is its door */
		for (i = 0; i < ctx->region->sessions->len && !opened; i++)
		{
			const CraftSession *s = g_ptr_array_index(ctx->region->sessions, i);

			opened = s->container_open && s->container_vehicle == 0 && s->container[0] == x && s->container[1] == y && s->container[2] == z;
		}
		slots_of(self, slots);
		packet = rack_packet(self, opened, slots, &sum);
		if (sum != self->sent_sum || self->age >= self->sent_at + RESEND_TICKS)
		{
			send_near(ctx->region, x, y, z, g_steal_pointer(&packet));
			self->sent_sum = sum;
			self->sent_at = self->age;
		}
	}
}

static gboolean
craft_rack_accepts(
	CraftBlockEntity *entity,
	guint             slot,
	guint16           item
){
	CraftRack *self = CRAFT_RACK(entity);
	CraftItemStack slots[CRAFT_RACK_MAX_UNITS];

	if (slot >= self->spec->units)
		return FALSE;
	/* (0.93) units that are let, or offered, are not for the rack's own */
	{
		const CraftGearSpec *g = craft_compute_table_get_gear(default_table, item);

		if (g == NULL || bay_over(self, slot, g->units) != NULL)
			return FALSE;
	}
	slots_of(self, slots);
	return craft_compute_rack_fits(default_table, self->spec, slots, slot, item, NULL);
}

static void
craft_rack_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftRack *self = CRAFT_RACK(entity);
	CraftItemStack slots[CRAFT_RACK_MAX_UNITS];
	GVariantBuilder b;
	gdouble max_watts;
	gdouble battery_watts;
	gdouble battery_size;
	guint i;

	slots_of(self, slots);
	limits(self, slots, &max_watts, &battery_watts, &battery_size);
	g_variant_dict_insert(props, "title", "s", self->name != NULL ? self->name : self->spec->label);
	g_variant_dict_insert(props, "rack", "(qdddddddubb)", self->spec->block, self->temperature, self->ambient,
	                      self->wanted, max_watts, self->cooling, self->battery, battery_size, self->alarms, self->bridged,
	                      craft_block_entity_get_enabled(entity));
	g_variant_builder_init(&b, G_VARIANT_TYPE("a(yyuyyybdd)"));
	for (i = 0; i < self->spec->units; i++)
	{
		const CraftGearSpec *g = (slots[i].count > 0) ? craft_compute_table_get_gear(default_table, slots[i].item) : NULL;
		CraftServerSettings set;

		if (!craft_compute_gear_runs(g))
			continue;
		craft_server_settings_unpack(slots[i].data, &set);
		g_variant_builder_add(&b, "(yyuyyybdd)", (guint8)i, self->now[i].state, set.serial, (guint8)set.job, (guint8)set.priority,
		                      (guint8)set.limit, set.off, self->now[i].load, self->now[i].watts);
	}
	g_variant_dict_insert_value(props, "servers", g_variant_builder_end(&b));
	g_variant_builder_init(&b, G_VARIANT_TYPE("a(yyxsb)"));
	for (i = 0; i < MAX_BAYS; i++)
		if (self->bays[i].units > 0)
			g_variant_builder_add(&b, "(yyxsb)", (guint8)self->bays[i].from, (guint8)self->bays[i].units, self->bays[i].price,
			                      self->bays[i].tenant != NULL ? self->bays[i].tenant : "", self->bays[i].off);
	g_variant_dict_insert_value(props, "bays", g_variant_builder_end(&b));
}

/* changes one server's settings; @what is the window's or a computer's word for it */
static gboolean
set_server(
	CraftRack   *self,
	guint        unit,
	const gchar *what,
	const gchar *value
){
	CraftInventory *inv = (unit < self->spec->units) ? inventory_of(self, unit) : NULL;
	CraftItemStack st;
	CraftServerSettings set;

	if (inv == NULL || unit >= self->spec->units)
		return FALSE;
	st = *craft_inventory_get(inv, unit);
	if (st.count == 0 || !craft_compute_gear_runs(craft_compute_table_get_gear(default_table, st.item)))
		return FALSE;
	craft_server_settings_unpack(st.data, &set);
	if (g_strcmp0(what, "power") == 0)
		set.off = (value != NULL) ? g_strcmp0(value, "off") == 0 : !set.off;
	else if (g_strcmp0(what, "job") == 0)
	{
		if (value == NULL)
			set.job = (CraftRackJob)((set.job + 1) % CRAFT_RACK_N_JOBS);
		else if (!craft_rack_job_from_string(value, &set.job))
			return FALSE;
	}
	else if (g_strcmp0(what, "priority") == 0)
		set.priority = (value != NULL) ? (guint)CLAMP(g_ascii_strtoll(value, NULL, 10), 0, 3) : (set.priority + 1) % 4;
	else if (g_strcmp0(what, "limit") == 0)
		set.limit = (value != NULL) ? (guint)CLAMP(g_ascii_strtoll(value, NULL, 10), 0, 3) : (set.limit + 1) % 4;
	else
		return FALSE;
	st.data = craft_server_settings_pack(&set);
	craft_inventory_set(inv, unit, &st);
	craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
	return TRUE;
}

/* a name for a rack or a site: printable, trimmed, not too long */
static gchar *
clean_name(
	const gchar *text
){
	g_autofree gchar *out = g_utf8_make_valid(text != NULL ? text : "", -1);
	gchar *p;

	for (p = out; *p != '\0'; p = g_utf8_next_char(p))
		if (!g_unichar_isprint(g_utf8_get_char(p)))
			return NULL;
	g_strstrip(out);
	if (*out == '\0')
		return NULL;
	return (g_utf8_strlen(out, -1) > NAME_MAX_LENGTH) ? g_utf8_substring(out, 0, NAME_MAX_LENGTH) : g_steal_pointer(&out);
}

static void
craft_rack_action(
	CraftBlockEntity *entity,
	const gchar      *id,
	const gchar      *arg
){
	CraftRack *self = CRAFT_RACK(entity);

	if (g_strcmp0(id, "bay:power") == 0)
	{
		Bay *b = bay_over(self, (guint)MIN(g_ascii_strtoull(arg, NULL, 10), 1000u), 1);

		if (b != NULL && b->tenant != NULL)
			b->off = !b->off;
		craft_block_entity_changed(entity);
	}
	/* Fix: CWE-639 - a tenant's servers are not the landlord's to set */
	else if (g_str_has_prefix(id, "server:") && bay_over(self, (guint)MIN(g_ascii_strtoull(arg, NULL, 10), 1000u), 1) == NULL)
		set_server(self, (guint)g_ascii_strtoull(arg, NULL, 10), id + strlen("server:"), NULL);
	else if (g_strcmp0(id, "shutoff") == 0)
	{
		self->bridged = !self->bridged;
		craft_block_entity_changed(entity);
	}
	else if (g_strcmp0(id, "reset") == 0 && self->temperature < CRAFT_COMPUTE_HOT)
	{
		self->tripped = FALSE;
		craft_block_entity_changed(entity);
	}
	else if (g_strcmp0(id, "power") == 0)
		craft_block_entity_set_enabled(entity, !craft_block_entity_get_enabled(entity));
	else if (g_strcmp0(id, "name") == 0)
	{
		g_free(self->name);
		self->name = clean_name(arg);
		craft_block_entity_changed(entity);
	}
}

/* the n-th argument of a computer's call as text, or %NULL */
static gchar *
arg_text(
	GVariant *args,
	gsize     n
){
	g_autoptr(GVariant) v = NULL;

	if (args == NULL)
		return NULL;
	if (g_variant_is_of_type(args, G_VARIANT_TYPE_TUPLE) || g_variant_is_of_type(args, G_VARIANT_TYPE("av")))
	{
		if (n >= g_variant_n_children(args))
			return NULL;
		v = g_variant_get_child_value(args, n);
	}
	else if (n == 0)
		v = g_variant_ref(args);
	else
		return NULL;
	while (g_variant_is_of_type(v, G_VARIANT_TYPE_VARIANT))
	{
		GVariant *inner = g_variant_get_variant(v);

		g_variant_unref(v);
		v = inner;
	}
	if (g_variant_is_of_type(v, G_VARIANT_TYPE_STRING))
		return g_variant_dup_string(v, NULL);
	if (g_variant_is_of_type(v, G_VARIANT_TYPE_DOUBLE))
		return g_strdup_printf("%.0f", g_variant_get_double(v));
	if (g_variant_is_of_type(v, G_VARIANT_TYPE_BOOLEAN))
		return g_strdup(g_variant_get_boolean(v) ? "on" : "off");
	return g_variant_print(v, FALSE);
}

static GVariant *
craft_rack_call(
	CraftBlockEntity *entity,
	gpointer          computer,
	const gchar      *method,
	GVariant         *args,
	gboolean         *handled,
	GError          **error
){
	CraftRack *self = CRAFT_RACK(entity);

	(void)computer;
	*handled = TRUE;
	if (g_strcmp0(method, "getTemperature") == 0)
		return g_variant_new_double(self->temperature);
	if (g_strcmp0(method, "getPower") == 0)
		return g_variant_new("(dd)", self->wanted, self->spec->max_watts);
	if (g_strcmp0(method, "getAlarms") == 0)
	{
		static const gchar *const names[] = { "power", "hot", "tripped", "limit", "battery" };
		GVariantBuilder b;
		guint i;

		g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
		for (i = 0; i < G_N_ELEMENTS(names); i++)
			if ((self->alarms & (1u << i)) != 0)
				g_variant_builder_add(&b, "s", names[i]);
		return g_variant_builder_end(&b);
	}
	if (g_strcmp0(method, "getServers") == 0)
	{
		CraftItemStack slots[CRAFT_RACK_MAX_UNITS];
		GVariantBuilder b;
		guint i;

		slots_of(self, slots);
		g_variant_builder_init(&b, G_VARIANT_TYPE("aa{sv}"));
		for (i = 0; i < self->spec->units; i++)
		{
			const CraftGearSpec *g = (slots[i].count > 0) ? craft_compute_table_get_gear(default_table, slots[i].item) : NULL;
			CraftServerSettings set;

			if (!craft_compute_gear_runs(g))
				continue;
			craft_server_settings_unpack(slots[i].data, &set);
			g_variant_builder_open(&b, G_VARIANT_TYPE("a{sv}"));
			g_variant_builder_add(&b, "{sv}", "unit", g_variant_new_double(i));
			g_variant_builder_add(&b, "{sv}", "serial", g_variant_new_double(set.serial));
			g_variant_builder_add(&b, "{sv}", "name", g_variant_new_string(g->label));
			g_variant_builder_add(&b, "{sv}", "level", g_variant_new_double(g->level));
			g_variant_builder_add(&b, "{sv}", "cpu", g_variant_new_double(g->cpu));
			g_variant_builder_add(&b, "{sv}", "gpu", g_variant_new_double(g->gpu));
			g_variant_builder_add(&b, "{sv}", "job", g_variant_new_string(craft_rack_job_to_string(set.job)));
			g_variant_builder_add(&b, "{sv}", "on", g_variant_new_boolean(!set.off));
			g_variant_builder_add(&b, "{sv}", "load", g_variant_new_double(self->now[i].load));
			g_variant_builder_add(&b, "{sv}", "watts", g_variant_new_double(self->now[i].watts));
			g_variant_builder_close(&b);
		}
		return g_variant_builder_end(&b);
	}
	if (g_strcmp0(method, "setServer") == 0)
	{
		g_autofree gchar *unit = arg_text(args, 0);
		g_autofree gchar *what = arg_text(args, 1);
		g_autofree gchar *value = arg_text(args, 2);

		/* Fix: CWE-639 - nor a tenant's by the landlord's computer */
		if (unit == NULL || what == NULL || value == NULL || bay_over(self, (guint)MIN(g_ascii_strtoull(unit, NULL, 10), 1000u), 1) != NULL || !set_server(self, (guint)g_ascii_strtoull(unit, NULL, 10), what, value))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT,
			            "setServer(unit, \"power\"|\"job\"|\"priority\"|\"limit\", value): no server there, or no such value");
			return NULL;
		}
		return NULL;
	}
	if (g_strcmp0(method, "reset") == 0)
	{
		craft_rack_action(entity, "reset", "");
		return g_variant_new_boolean(!self->tripped);
	}
	*handled = FALSE;
	return NULL;
}

static void
craft_rack_save(
	CraftBlockEntity *entity,
	GVariantDict     *state
){
	CraftRack *self = CRAFT_RACK(entity);

	CRAFT_BLOCK_ENTITY_CLASS(craft_rack_parent_class)->save(entity, state);
	g_variant_dict_insert(state, "temperature", "d", self->temperature);
	g_variant_dict_insert(state, "battery", "d", self->battery);
	g_variant_dict_insert(state, "tripped", "b", self->tripped);
	g_variant_dict_insert(state, "bridged", "b", self->bridged);
	if (self->let)
		g_variant_dict_insert(state, "let", "b", TRUE);
	{
		GVariantBuilder b;
		guint n = 0;
		guint i;

		g_variant_builder_init(&b, G_VARIANT_TYPE("a(uuxssdbv)"));
		for (i = 0; i < MAX_BAYS; i++)
		{
			Bay *it = &self->bays[i];

			if (it->units == 0)
				continue;
			g_variant_builder_add(&b, "(uuxssdbv)", it->from, it->units, it->price, it->tenant != NULL ? it->tenant : "", it->owner != NULL ? it->owner : "", it->left, it->off,
			                      (it->inv != NULL) ? craft_inventory_to_variant(it->inv) : g_variant_new_boolean(FALSE));
			n++;
		}
		if (n > 0)
			g_variant_dict_insert_value(state, "bays", g_variant_builder_end(&b));
		else
			g_variant_builder_clear(&b);
	}
	if (self->name != NULL)
		g_variant_dict_insert(state, "name", "s", self->name);
}

static void
craft_rack_load(
	CraftBlockEntity *entity,
	GVariant         *state
){
	CraftRack *self = CRAFT_RACK(entity);
	const gchar *name = NULL;

	CRAFT_BLOCK_ENTITY_CLASS(craft_rack_parent_class)->load(entity, state);
	g_variant_lookup(state, "temperature", "d", &self->temperature);
	g_variant_lookup(state, "battery", "d", &self->battery);
	g_variant_lookup(state, "tripped", "b", &self->tripped);
	g_variant_lookup(state, "bridged", "b", &self->bridged);
	g_variant_lookup(state, "let", "b", &self->let);
	if (!isfinite(self->temperature))
		self->temperature = 20.0;
	self->temperature = CLAMP(self->temperature, -150.0, 2000.0);
	if (!isfinite(self->battery) || self->battery < 0.0)
		self->battery = 0.0;
	{
		g_autoptr(GVariant) bays = g_variant_lookup_value(state, "bays", G_VARIANT_TYPE("a(uuxssdbv)"));
		guint n = 0;
		gsize i;

		for (i = 0; bays != NULL && i < g_variant_n_children(bays) && n < MAX_BAYS; i++)
		{
			Bay *b = &self->bays[n];
			g_autoptr(GVariant) items = NULL;
			const gchar *tenant;
			const gchar *landlord;
			guint32 from;
			guint32 units;

			g_variant_get_child(bays, i, "(uux&s&sdbv)", &from, &units, &b->price, &tenant, &landlord, &b->left, &b->off, &items);
			/* (a rack made smaller in data/compute.yaml keeps what a tenant has) */
			if (from >= CRAFT_RACK_MAX_UNITS || units == 0 || units > CRAFT_RACK_MAX_UNITS - from || bay_over(self, from, units) != NULL)
				continue;
			b->from = from;
			b->units = units;
			b->price = CLAMP(b->price, 0, 1000000);
			b->left = isfinite(b->left) ? CLAMP(b->left, 0.0, 1.0) : 0.0;
			if (craft_claim_name_is_valid(tenant))
			{
				b->tenant = g_strdup(tenant);
				b->owner = craft_claim_name_is_valid(landlord) ? g_strdup(landlord) : NULL;
				b->inv = craft_inventory_new(CRAFT_RACK_MAX_UNITS, craft_inventory_get_items(craft_block_entity_get_inventory(entity)));
				if (!g_variant_is_of_type(items, G_VARIANT_TYPE_BOOLEAN))
					craft_inventory_set_from_variant(b->inv, items);
			}
			n++;
		}
	}
	if (g_variant_lookup(state, "name", "&s", &name))
	{
		g_free(self->name);
		self->name = clean_name(name);
	}
}

static void
craft_rack_finalize(
	GObject *object
){
	CraftRack *self = CRAFT_RACK(object);

	guint i;

	for (i = 0; i < MAX_BAYS; i++)
	{
		g_clear_pointer(&self->bays[i].tenant, g_free);
		g_clear_pointer(&self->bays[i].owner, g_free);
		g_clear_object(&self->bays[i].inv);
	}
	g_clear_pointer(&self->block, g_free);
	g_clear_pointer(&self->name, g_free);
	G_OBJECT_CLASS(craft_rack_parent_class)->finalize(object);
}

static void
craft_rack_class_init(
	CraftRackClass *klass
){
	CraftBlockEntityClass *entity = CRAFT_BLOCK_ENTITY_CLASS(klass);

	G_OBJECT_CLASS(klass)->finalize = craft_rack_finalize;
	entity->kind = "rack";
	entity->tick = craft_rack_tick;
	entity->accepts = craft_rack_accepts;
	entity->describe = craft_rack_describe;
	entity->action = craft_rack_action;
	entity->call = craft_rack_call;
	entity->save = craft_rack_save;
	entity->load = craft_rack_load;
}

static void
craft_rack_init(
	CraftRack *self
){
	self->temperature = 20.0;
	self->ambient = 20.0;
}

/**
 * craft_rack_get_temperature: (skip)
 * @self: a rack
 *
 * Returns: degrees Celsius
 */
gdouble
craft_rack_get_temperature(
	CraftRack *self
){
	g_return_val_if_fail(CRAFT_IS_RACK(self), 0.0);
	return self->temperature;
}

/**
 * craft_rack_set_temperature: (skip)
 * @self: a rack
 * @degrees: degrees Celsius
 *
 * An operator's /compute heat, to try alarms and fires.
 */
void
craft_rack_set_temperature(
	CraftRack *self,
	gdouble    degrees
){
	g_return_if_fail(CRAFT_IS_RACK(self));
	self->temperature = CLAMP(degrees, -150.0, 2000.0);
}

/**
 * craft_rack_use: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player
 * @x: block X of a rack's lowest cell
 * @y: block Y
 * @z: block Z
 * @unit: the unit they point at
 * @pull: they want out what is there, not in what they hold
 *
 * Slots the gear in hand into the rack, as near to where they point as it
 * fits, or takes out what is there.  Rights and reach are the caller's to
 * check.
 *
 * Returns: whether something was put in or taken out
 */
gboolean
craft_rack_use(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gint             x,
	gint             y,
	gint             z,
	guint            unit,
	gboolean         pull
){
	CraftBlockEntity *be = craft_region_ensure_block_entity(self, region, x, y, z);
	CraftInventory *inv;
	CraftItemStack slots[CRAFT_RACK_MAX_UNITS];
	CraftItemStack st;
	CraftRack *rack;
	const gchar *why = NULL;
	gint at;

	if (be == NULL || !CRAFT_IS_RACK(be))
		return FALSE;
	rack = CRAFT_RACK(be);
	inv = craft_block_entity_get_inventory(be);
	if (inv == NULL || unit >= rack->spec->units)
		return FALSE;
	slots_of(rack, slots);
	if (pull)
	{
		at = craft_compute_rack_at(default_table, rack->spec, slots, unit);
		if (at < 0)
			return FALSE;
		/* (0.93) a tenant's: theirs alone, and nothing else of the rack is */
		if (bay_over(rack, (guint)at, 1) != NULL && !craft_rack_is_tenant(rack, s->name, (guint)at))
		{
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "That is a tenant's. You can switch it off: /bay off."));
			return FALSE;
		}
		inv = inventory_of(rack, (guint)at);
		st = *craft_inventory_get(inv, (guint)at);
		/* only what fits in the pockets comes out: a server is not dropped on the floor */
		if (craft_inventory_add(s->inventory, &st) > 0)
		{
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "You have no room for it."));
			return FALSE;
		}
		craft_inventory_set(inv, (guint)at, NULL);
	}
	else
	{
		CraftItemStack held = *craft_inventory_get(s->inventory, s->selected);

		if (craft_item_stack_is_empty(&held) || craft_compute_table_get_gear(default_table, held.item) == NULL)
			return FALSE;
		at = craft_compute_rack_find(default_table, rack->spec, slots, unit, held.item);
		if (at < 0)
		{
			craft_compute_rack_fits(default_table, rack->spec, slots, unit, held.item, &why);
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", why != NULL ? why : "There is no room for it in this rack."));
			return FALSE;
		}
		{
			const CraftGearSpec *g = craft_compute_table_get_gear(default_table, held.item);
			const Bay *b = bay_over(rack, (guint)at, g->units);

			if (b != NULL && b->tenant != NULL && craft_rack_is_tenant(rack, s->name, (guint)at) && (guint)at >= b->from &&
			    (guint)at + g->units <= b->from + b->units)
			{
				/* the wiring is the landlord's */
				if (g->kind > CRAFT_RACK_KIND_STORAGE)
				{
					craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "Only servers and disk shelves go into rented units."));
					return FALSE;
				}
				inv = b->inv;
			}
			else if (b != NULL || craft_rack_is_tenant(rack, s->name, unit))
			{
				craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "Those units are to let, or it reaches out of yours: /bay list."));
				return FALSE;
			}
		}
		st = held;
		st.count = 1;
		craft_inventory_set(inv, (guint)at, &st);
		if (s->mode != CRAFT_GAME_MODE_CREATIVE)
		{
			held.count--;
			craft_inventory_set(s->inventory, s->selected, held.count > 0 ? &held : NULL);
		}
		else
		{
			/* creative keeps the one in hand: the copy is a new server */
			CraftServerSettings set;

			craft_server_settings_unpack(st.data, &set);
			set.serial = 0;
			st.data = craft_server_settings_pack(&set);
			craft_inventory_set(inv, (guint)at, &st);
		}
	}
	s->inv_dirty = TRUE;
	craft_block_entity_changed(be);
	craft_region_sound(self, region, pull ? "server_out" : "server_in", x + 0.5, y + 0.5, z + 0.5);
	return TRUE;
}

/* ── coolers ─────────────────────────────────────────────────────────── */

struct _CraftCooler
{
	CraftBlockEntity       parent_instance;

	gchar                 *block;       /* (owned) */
	const CraftCoolerSpec *spec;        /* (unowned) */
	CraftPowerFlow         power;       /* this tick's */
	gdouble                energy;      /* watt-ticks since it last settled */
	guint                  ticks;
	guint                  age;
	gdouble                wanted;
	gdouble                share;       /* of its full work, 0 to 1, last second */
	gdouble                moved;       /* watts of heat, last second */
	gdouble                ready;       /* watts it could move, last second */
	guint                  water;       /* mB */
	gboolean               closed;      /* its room is closed */
	guint                  volume;
	const gchar           *problem;     /* (static) (nullable) */
};

static void craft_cooler_power_init (CraftPowerDeviceInterface *iface);
static void craft_cooler_fluid_init (CraftFluidHandlerInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftCooler, craft_cooler, CRAFT_TYPE_BLOCK_ENTITY,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_POWER_DEVICE, craft_cooler_power_init)
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_FLUID_HANDLER, craft_cooler_fluid_init))

static guint
cooler_ports(
	CraftPowerDevice *dev,
	CraftPowerPort   *ports
){
	return load_port(CRAFT_COOLER(dev)->block, ports);
}

static gdouble
cooler_want(
	CraftPowerDevice *dev,
	guint             port,
	gdouble           dt
){
	(void)port;
	(void)dt;
	return craft_block_entity_get_enabled(CRAFT_BLOCK_ENTITY(dev)) ? CRAFT_COOLER(dev)->wanted : 0.0;
}

static void
cooler_settle(
	CraftPowerDevice     *dev,
	guint                 port,
	const CraftPowerFlow *flow,
	gdouble               dt
){
	(void)port;
	(void)dt;
	CRAFT_COOLER(dev)->power = *flow;
}

static void
craft_cooler_power_init(
	CraftPowerDeviceInterface *iface
){
	iface->get_ports = cooler_ports;
	iface->want = cooler_want;
	iface->settle = cooler_settle;
}

static guint
cooler_fill(
	CraftFluidHandler *h,
	const gchar       *fluid,
	guint              amount,
	gboolean           simulate
){
	CraftCooler *self = CRAFT_COOLER(h);
	guint took;

	if (self->spec->water <= 0.0 || g_strcmp0(fluid, "water") != 0)
		return 0;
	took = MIN(amount, COOLER_TANK - MIN(self->water, (guint)COOLER_TANK));
	if (!simulate)
		self->water += took;
	return took;
}

static gboolean
cooler_is_storage(
	CraftFluidHandler *h
){
	(void)h;
	return FALSE;
}

static void
craft_cooler_fluid_init(
	CraftFluidHandlerInterface *iface
){
	iface->fill = cooler_fill;
	iface->is_storage = cooler_is_storage;
}

/**
 * craft_cooling_room_closed: (skip)
 * @region: the region
 * @x: block X of a machine in the room
 * @y: block Y
 * @z: block Z
 * @volume: (out) (optional): the room's cells
 *
 * Whether the space around a machine is a room: walls, a floor, a roof and
 * doors (open or shut), no larger than 1500 cells.  Not the airtight
 * rooms of the Moon: a window pane or a wooden door is good enough here.
 *
 * Returns: whether it is
 */
gboolean
craft_cooling_room_closed(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint           *volume
){
	static const gint step[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 0, 1 }, { 0, 0, -1 }, { 0, 1, 0 }, { 0, -1, 0 } };
	LrgVoxelBlockRegistry *blocks = region->server->registry;
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	g_autoptr(GArray) todo = g_array_new(FALSE, FALSE, sizeof(gint) * 3);
	gint at[3] = { x, y, z };
	guint cells = 0;
	guint i;

	if (volume != NULL)
		*volume = 0;
	{
		gint64 key = craft_block_key(x, y, z);

		g_hash_table_add(seen, g_memdup2(&key, sizeof(key)));
	}
	g_array_append_val(todo, at);
	for (i = 0; i < todo->len; i++)
	{
		gint cur[3];
		guint k;

		memcpy(cur, &g_array_index(todo, gint, i * 3), sizeof(cur));
		for (k = 0; k < 6; k++)
		{
			gint n[3] = { cur[0] + step[k][0], cur[1] + step[k][1], cur[2] + step[k][2] };
			gint64 key = craft_block_key(n[0], n[1], n[2]);
			CraftChunkPos c;
			guint16 id;
			const gchar *name;

			if (g_hash_table_contains(seen, &key))
				continue;
			craft_chunk_pos_from_block(n[0], n[1], n[2], &c);
			if (!lrg_voxel_world_has_chunk(region->world, c.x, c.y, c.z))
				return FALSE;
			g_hash_table_add(seen, g_memdup2(&key, sizeof(key)));
			id = lrg_voxel_world_get_voxel(region->world, n[0], n[1], n[2]);
			name = (id != LRG_VOXEL_AIR) ? lrg_voxel_block_registry_get_name(blocks, id) : NULL;
			/* a wire or a pipe through the wall is no hole in it (0.97: since they
			 * are drawn as what they are, the room went on along them, and none that
			 * had power was closed: no chip was ever etched) */
			if (id != LRG_VOXEL_AIR && craft_space_fills(region->server, id))
				continue;
			/* walls, windows and doors end the room; furniture in it does not */
			if (name != NULL && (strstr(name, "door") != NULL || strstr(name, "glass") != NULL || strstr(name, "pane") != NULL))
				continue;
			if (id != LRG_VOXEL_AIR && lrg_voxel_block_registry_is_collidable(blocks, id) &&
			    lrg_voxel_block_registry_get_shape(blocks, id) == LRG_VOXEL_SHAPE_CUBE)
				continue;
			if (++cells > ROOM_MAX)
				return FALSE;
			g_array_append_val(todo, n);
		}
	}
	if (volume != NULL)
		*volume = cells;
	return TRUE;
}

static void
craft_cooler_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftCooler *self = CRAFT_COOLER(entity);

	self->ticks++;
	self->energy += self->power.given;
	memset(&self->power, 0, sizeof(self->power));
	if (!self->spec->chills && !self->spec->rejects && self->age++ % ROOM_CHECK_TICKS == 0)
	{
		gint x;
		gint y;
		gint z;

		craft_block_entity_get_position(entity, &x, &y, &z);
		self->closed = craft_cooling_room_closed(ctx->region, x, y, z, &self->volume);
	}
}

static void
craft_cooler_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftCooler *self = CRAFT_COOLER(entity);
	g_autofree gchar *moved = g_strdup_printf("text:%s %.1f kW of %.0f kW", self->spec->rejects ? "lets out" : "takes away",
	                                          self->moved / 1000.0, self->ready / 1000.0);

	g_variant_dict_insert(props, "title", "s", self->spec->label);
	g_variant_dict_insert(props, moved, "s", "");
	if (!self->spec->chills && !self->spec->rejects)
	{
		g_autofree gchar *room = self->closed ? g_strdup_printf("text:a closed room of %u blocks", self->volume)
		                                      : g_strdup("text:no closed room: half its cold is lost");

		g_variant_dict_insert(props, room, "s", "");
	}
	if (self->spec->water > 0.0)
	{
		g_autofree gchar *water = g_strdup_printf("text:water: %u of %u mB", self->water, (guint)COOLER_TANK);

		g_variant_dict_insert(props, water, "s", "");
	}
	if (self->problem != NULL)
	{
		g_autofree gchar *line = g_strdup_printf("text:%s", self->problem);

		g_variant_dict_insert(props, line, "s", "");
	}
}

static GVariant *
craft_cooler_call(
	CraftBlockEntity *entity,
	gpointer          computer,
	const gchar      *method,
	GVariant         *args,
	gboolean         *handled,
	GError          **error
){
	CraftCooler *self = CRAFT_COOLER(entity);

	(void)computer;
	(void)args;
	(void)error;
	*handled = TRUE;
	if (g_strcmp0(method, "getCooling") == 0)
		return g_variant_new("(dd)", self->moved, self->ready);
	if (g_strcmp0(method, "getProblem") == 0)
		return g_variant_new_string(self->problem != NULL ? self->problem : "");
	*handled = FALSE;
	return NULL;
}

static void
craft_cooler_save(
	CraftBlockEntity *entity,
	GVariantDict     *state
){
	CRAFT_BLOCK_ENTITY_CLASS(craft_cooler_parent_class)->save(entity, state);
	g_variant_dict_insert(state, "water", "u", CRAFT_COOLER(entity)->water);
}

static void
craft_cooler_load(
	CraftBlockEntity *entity,
	GVariant         *state
){
	CraftCooler *self = CRAFT_COOLER(entity);

	CRAFT_BLOCK_ENTITY_CLASS(craft_cooler_parent_class)->load(entity, state);
	g_variant_lookup(state, "water", "u", &self->water);
	self->water = MIN(self->water, (guint)COOLER_TANK);
}

static void
craft_cooler_finalize(
	GObject *object
){
	g_clear_pointer(&CRAFT_COOLER(object)->block, g_free);
	G_OBJECT_CLASS(craft_cooler_parent_class)->finalize(object);
}

static void
craft_cooler_class_init(
	CraftCoolerClass *klass
){
	CraftBlockEntityClass *entity = CRAFT_BLOCK_ENTITY_CLASS(klass);

	G_OBJECT_CLASS(klass)->finalize = craft_cooler_finalize;
	entity->kind = "cooler";
	entity->tick = craft_cooler_tick;
	entity->describe = craft_cooler_describe;
	entity->call = craft_cooler_call;
	entity->save = craft_cooler_save;
	entity->load = craft_cooler_load;
}

static void
craft_cooler_init(
	CraftCooler *self
){
	self->closed = TRUE;
	/* coolers loaded together do not all look at their rooms in one tick */
	self->age = g_random_int_range(0, 20) * 7;
}

/* what a cooler can move this second, by its electricity and water; settles its meters */
static gdouble
cooler_ready(
	CraftServer *self,
	CraftCooler *c,
	gdouble      dt
){
	const CraftCoolerSpec *spec = c->spec;
	gdouble got = c->energy / MAX(c->ticks, 1u);
	gdouble power = (c->wanted > 0.0) ? CLAMP(got / c->wanted, 0.0, 1.0) : 0.0;
	gdouble ready = spec->watts;
	gint x;
	gint y;
	gint z;
	CraftDimension d;

	craft_block_entity_get_position(CRAFT_BLOCK_ENTITY(c), &x, &y, &z);
	d = craft_dimension_at((gdouble)x, (gdouble)z);
	c->energy = 0.0;
	c->ticks = 0;
	c->problem = NULL;
	if (!craft_block_entity_get_enabled(CRAFT_BLOCK_ENTITY(c)))
	{
		c->problem = "switched off";
		ready = 0.0;
	}
	else if (power < 0.5)
	{
		c->problem = "not enough electricity";
		ready = 0.0;
	}
	else
		ready *= power;
	if (!spec->airless && craft_dimension_airless(d))
	{
		c->problem = "there is no air here to carry the heat off: use radiators";
		ready = 0.0;
	}
	if (spec->water > 0.0 && c->water < spec->water * dt)
	{
		c->problem = "no water: pipe some in";
		ready = 0.0;
	}
	/* a radiator shines its heat away: best in the dark */
	if (spec->rejects && spec->airless)
	{
		guint64 t;

		g_mutex_lock(&self->level_lock);
		t = self->level->time % 24000;
		g_mutex_unlock(&self->level_lock);
		ready *= (t < 12000) ? 0.6 : 1.0;
	}
	if (!spec->chills && !spec->rejects && !c->closed)
	{
		ready *= 0.5;
		if (c->problem == NULL)
			c->problem = "no closed room: half its cold is lost";
	}
	c->ready = ready;
	c->moved = 0.0;
	return ready;
}

static gdouble
apart(
	CraftBlockEntity *a,
	CraftBlockEntity *b
){
	gint pa[3];
	gint pb[3];

	craft_block_entity_get_position(a, &pa[0], &pa[1], &pa[2]);
	craft_block_entity_get_position(b, &pb[0], &pb[1], &pb[2]);
	return sqrt((gdouble)((pa[0] - pb[0]) * (pa[0] - pb[0]) + (pa[1] - pb[1]) * (pa[1] - pb[1]) + (pa[2] - pb[2]) * (pa[2] - pb[2])));
}

/**
 * craft_cooling_region_tick: (skip)
 * @self: the server
 * @region: the region (its thread)
 *
 * Once a second: shares what the region's coolers can move among the racks
 * in their reach, by how much each needs, and what those take among the
 * towers and radiators that let it out.
 */
void
craft_cooling_region_tick(
	CraftServer     *self,
	CraftTickRegion *region
){
	g_autoptr(GPtrArray) racks = NULL;
	g_autoptr(GPtrArray) coolers = NULL;
	g_autoptr(GPtrArray) outlets = NULL;
	g_autofree gdouble *need = NULL;
	g_autofree gdouble *left = NULL;
	const gdouble dt = 20.0 / self->tick_rate;
	GHashTableIter iter;
	gpointer k;
	guint i;
	guint r;

	if (region->ticks % 20 != 0 || g_hash_table_size(region->ticking) == 0)
		return;
	g_hash_table_iter_init(&iter, region->ticking);
	while (g_hash_table_iter_next(&iter, &k, NULL))
	{
		CraftBlockEntity *e = g_hash_table_lookup(region->block_entities, k);

		if (e != NULL && CRAFT_IS_RACK(e))
		{
			if (racks == NULL)
				racks = g_ptr_array_new();
			g_ptr_array_add(racks, e);
		}
		else if (e != NULL && CRAFT_IS_COOLER(e))
		{
			GPtrArray **list = CRAFT_COOLER(e)->spec->rejects ? &outlets : &coolers;

			if (*list == NULL)
				*list = g_ptr_array_new();
			g_ptr_array_add(*list, e);
		}
	}
	if (racks == NULL && coolers == NULL && outlets == NULL)
		return;

	/* 1. what each rack would like taken away: what it makes, and to come
	 * down to 22 degrees within half a minute */
	if (racks != NULL)
		need = g_new0(gdouble, racks->len);
	for (r = 0; racks != NULL && r < racks->len; r++)
	{
		CraftRack *rack = g_ptr_array_index(racks, r);

		rack->cooling = 0.0;
		need[r] = MAX(0.0, rack->wanted - rack->charging + (rack->temperature - 22.0) * rack->spec->mass / 30.0) * 1.35;
	}

	/* 2. what can leave */
	if (outlets != NULL)
		left = g_new0(gdouble, outlets->len);
	for (i = 0; outlets != NULL && i < outlets->len; i++)
		left[i] = cooler_ready(self, g_ptr_array_index(outlets, i), dt);

	/* 3. cooler by cooler */
	for (i = 0; coolers != NULL && i < coolers->len; i++)
	{
		CraftCooler *c = g_ptr_array_index(coolers, i);
		gdouble ready = cooler_ready(self, c, dt);
		gdouble asked = 0.0;
		gdouble give;
		gint x;
		gint z;
		gboolean outside_does;

		craft_block_entity_get_position(CRAFT_BLOCK_ENTITY(c), &x, NULL, &z);
		/* a room cooler blows its heat outside, where there is an outside to blow it to */
		outside_does = !c->spec->chills && !craft_dimension_airless(craft_dimension_at((gdouble)x, (gdouble)z));
		for (r = 0; racks != NULL && r < racks->len; r++)
		{
			CraftRack *rack = g_ptr_array_index(racks, r);

			if (rack->spec->liquid == c->spec->chills && apart(CRAFT_BLOCK_ENTITY(rack), CRAFT_BLOCK_ENTITY(c)) <= c->spec->reach)
				asked += need[r];
		}
		give = MIN(ready, asked);
		if (!outside_does && give > 0.0)
		{
			gdouble out = 0.0;
			guint o;

			for (o = 0; outlets != NULL && o < outlets->len; o++)
			{
				CraftCooler *outlet = g_ptr_array_index(outlets, o);
				gdouble part;

				if (left[o] <= 0.0 || out >= give || apart(CRAFT_BLOCK_ENTITY(outlet), CRAFT_BLOCK_ENTITY(c)) > outlet->spec->reach)
					continue;
				part = MIN(left[o], give - out);
				left[o] -= part;
				outlet->moved += part;
				out += part;
			}
			if (out < give && c->problem == NULL)
				c->problem = "its heat has nowhere to go: build cooling towers or radiators near";
			give = out;
		}
		c->moved = give;
		for (r = 0; racks != NULL && give > 0.0 && asked > 0.0 && r < racks->len; r++)
		{
			CraftRack *rack = g_ptr_array_index(racks, r);
			gdouble part;

			if (rack->spec->liquid != c->spec->chills || apart(CRAFT_BLOCK_ENTITY(rack), CRAFT_BLOCK_ENTITY(c)) > c->spec->reach)
				continue;
			part = need[r] * give / asked;
			rack->cooling += part;
			need[r] = MAX(0.0, need[r] - part);
		}
		c->wanted = c->spec->draws * MAX(0.05, c->moved / c->spec->watts);
		/* ready to do more at once when racks warm up */
		if (asked > c->moved * 1.05)
			c->wanted = c->spec->draws;
	}
	for (i = 0; outlets != NULL && i < outlets->len; i++)
	{
		CraftCooler *o = g_ptr_array_index(outlets, i);
		guint used = (guint)(o->spec->water * dt * o->moved / o->spec->watts);

		o->water -= MIN(o->water, used);
		o->wanted = o->spec->draws * MAX(0.25, o->moved / o->spec->watts);
	}
}

/* ── the site controller ─────────────────────────────────────────────── */

struct _CraftSiteController
{
	CraftBlockEntity  parent_instance;

	gchar            *name;     /* (owned) (nullable) */
	CraftPowerFlow    power;
	gboolean          running;
	guint             age;
	gboolean          seen;     /* its first start was told (0.89; not saved: the clients remember) */
};

static void craft_site_controller_power_init (CraftPowerDeviceInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftSiteController, craft_site_controller, CRAFT_TYPE_BLOCK_ENTITY,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_POWER_DEVICE, craft_site_controller_power_init))

static guint
controller_ports(
	CraftPowerDevice *dev,
	CraftPowerPort   *ports
){
	(void)dev;
	return load_port("site_controller", ports);
}

static gdouble
controller_want(
	CraftPowerDevice *dev,
	guint             port,
	gdouble           dt
){
	(void)port;
	(void)dt;
	return craft_block_entity_get_enabled(CRAFT_BLOCK_ENTITY(dev)) ? 1000.0 : 0.0;
}

static void
controller_settle(
	CraftPowerDevice     *dev,
	guint                 port,
	const CraftPowerFlow *flow,
	gdouble               dt
){
	(void)port;
	(void)dt;
	CRAFT_SITE_CONTROLLER(dev)->power = *flow;
}

static void
craft_site_controller_power_init(
	CraftPowerDeviceInterface *iface
){
	iface->get_ports = controller_ports;
	iface->want = controller_want;
	iface->settle = controller_settle;
}

/* the racks a site's first start is about, and how many servers have to run */
#define SITE_VIEW    (24.0)
#define SITE_SERVERS (3)

/**
 * craft_site_controller_view: (skip)
 * @region: the controller's region
 * @controller: a site controller
 * @at: (out) (array fixed-size=3): the foot of the racks' fronts, in their middle
 * @yaw: (out): the way they face
 *
 * What there is to see of a datacenter (0.89): of the racks of its owner near
 * the controller with something running, those that face as the most do.
 *
 * Returns: how many servers run in all of them; with none, @at and @yaw are
 *   the controller's
 */
guint
craft_site_controller_view(
	CraftTickRegion  *region,
	CraftBlockEntity *controller,
	gdouble          *at,
	gdouble          *yaw
){
	static const gint front[4][2] = { { 0, -1 }, { 1, 0 }, { 0, 1 }, { -1, 0 } };
	gdouble sum[4][3] = { { 0.0 } };
	gint n[4] = { 0, 0, 0, 0 };
	guint running = 0;
	guint most = 0;
	gint base[3];
	GHashTableIter iter;
	gpointer k;
	guint i;

	craft_block_entity_get_position(controller, &base[0], &base[1], &base[2]);
	g_hash_table_iter_init(&iter, region->ticking);
	while (g_hash_table_iter_next(&iter, &k, NULL))
	{
		CraftBlockEntity *e = g_hash_table_lookup(region->block_entities, k);
		guint here = 0;
		gint p[3];
		guint f;

		if (e == NULL || !CRAFT_IS_RACK(e) || apart(e, controller) > SITE_VIEW ||
		    g_strcmp0(craft_block_entity_get_owner(e), craft_block_entity_get_owner(controller)) != 0)
			continue;
		for (i = 0; i < CRAFT_RACK_MAX_UNITS; i++)
			here += CRAFT_RACK(e)->now[i].state == CRAFT_SERVER_STATE_IDLE || CRAFT_RACK(e)->now[i].state == CRAFT_SERVER_STATE_BUSY;
		if (here == 0)
			continue;
		craft_block_entity_get_position(e, &p[0], &p[1], &p[2]);
		f = (guint)lrg_voxel_block_registry_facing_of(region->server->registry, lrg_voxel_world_get_voxel(region->world, p[0], p[1], p[2]),
		                                              lrg_voxel_world_get_state(region->world, p[0], p[1], p[2])) & 3u;
		running += here;
		n[f]++;
		for (i = 0; i < 3; i++)
			sum[f][i] += p[i];
	}
	for (i = 1; i < 4; i++)
		if (n[i] > n[most])
			most = i;
	if (n[most] == 0)
	{
		most = (guint)lrg_voxel_block_registry_facing_of(region->server->registry, lrg_voxel_world_get_voxel(region->world, base[0], base[1], base[2]),
		                                                 lrg_voxel_world_get_state(region->world, base[0], base[1], base[2])) & 3u;
		n[most] = 1;
		for (i = 0; i < 3; i++)
			sum[most][i] = base[i];
	}
	/* Fix: CWE-200 - the rack nearest to the middle of them, not the middle,
	 * which may be in somebody else's house */
	{
		const gdouble mid[3] = { sum[most][0] / n[most], sum[most][1] / n[most], sum[most][2] / n[most] };
		gdouble best = G_MAXDOUBLE;
		gint p[3];

		g_hash_table_iter_init(&iter, region->ticking);
		while (g_hash_table_iter_next(&iter, &k, NULL))
		{
			CraftBlockEntity *e = g_hash_table_lookup(region->block_entities, k);
			gdouble d;

			if (e == NULL || !CRAFT_IS_RACK(e) || apart(e, controller) > SITE_VIEW ||
			    g_strcmp0(craft_block_entity_get_owner(e), craft_block_entity_get_owner(controller)) != 0)
				continue;
			craft_block_entity_get_position(e, &p[0], &p[1], &p[2]);
			if (((guint)lrg_voxel_block_registry_facing_of(region->server->registry, lrg_voxel_world_get_voxel(region->world, p[0], p[1], p[2]),
			                                               lrg_voxel_world_get_state(region->world, p[0], p[1], p[2])) & 3u) != most)
				continue;
			d = (p[0] - mid[0]) * (p[0] - mid[0]) + (p[1] - mid[1]) * (p[1] - mid[1]) + (p[2] - mid[2]) * (p[2] - mid[2]);
			if (d < best)
			{
				best = d;
				memcpy(base, p, sizeof(base));
			}
		}
	}
	at[0] = base[0] + 0.5 + front[most][0] * 0.55;
	at[1] = base[1];
	at[2] = base[2] + 0.5 + front[most][1] * 0.55;
	*yaw = atan2(-front[most][0], -front[most][1]) * 180.0 / G_PI;
	return running;
}

/* the first time a site runs, somebody of it may watch.  Asked again each
 * second until one has: they may be busy, or not there */
static void
tell_start(
	CraftSiteController *self,
	CraftEntityTick     *ctx
){
	gdouble at[3];
	gdouble yaw;

	guint i;
	gboolean anybody = FALSE;

	/* (nobody here to watch: nothing is counted) */
	for (i = 0; i < ctx->region->sessions->len && !anybody && !self->seen; i++)
		anybody = ((const CraftSession *)g_ptr_array_index(ctx->region->sessions, i))->watches;
	if (self->seen || !anybody || craft_block_entity_get_owner(CRAFT_BLOCK_ENTITY(self)) == NULL ||
	    craft_site_controller_view(ctx->region, CRAFT_BLOCK_ENTITY(self), at, &yaw) < SITE_SERVERS)
		return;
	self->seen = craft_cutscenes_tell(ctx->server, ctx->region, "datacenter", 0, at, yaw,
	                                  craft_block_entity_get_owner(CRAFT_BLOCK_ENTITY(self)), NULL) > 0;
}

static void
craft_site_controller_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftSiteController *self = CRAFT_SITE_CONTROLLER(entity);
	gboolean on = self->power.given >= 900.0;
	gint x;
	gint y;
	gint z;

	memset(&self->power, 0, sizeof(self->power));
	if (on != self->running || self->age++ % 20 == 0)
	{
		craft_block_entity_get_position(entity, &x, &y, &z);
		self->running = on;
		/* (0.89) */
		if (on)
			tell_start(self, ctx);
		craft_compute_controller(ctx->server, craft_block_key(x, y, z), craft_block_entity_get_owner(entity), self->name, on);
		{
			CraftNetHostReport net;

			memset(&net, 0, sizeof(net));
			net.kind = CRAFT_NET_HOST_CONTROLLER;
			net.id = (guint64)craft_block_key(x, y, z);
			net.at[0] = x;
			net.at[1] = y;
			net.at[2] = z;
			net.owner = craft_block_entity_get_owner(entity);
			net.name = (self->name != NULL) ? self->name : "site";
			craft_internet_host(ctx->server, &net);
		}
		if (self->age % 20 == 1)
		{
			guint i;

			for (i = 0; i < ctx->region->sessions->len; i++)
			{
				CraftSession *s = g_ptr_array_index(ctx->region->sessions, i);

				if (s->container_open && s->container_vehicle == 0 && s->container[0] == x && s->container[1] == y && s->container[2] == z)
					s->container_dirty = TRUE;
			}
		}
	}
}

static void
craft_site_controller_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftSiteController *self = CRAFT_SITE_CONTROLLER(entity);
	CraftServer *server = craft_server_get_default();
	g_autofree gchar *title = g_strdup_printf("Datacenter %s", self->name != NULL ? self->name : "");

	g_variant_dict_insert(props, "title", "s", title);
	g_variant_dict_insert(props, self->running ? "text:the site stays awake while nobody is near" : "text:no power: the site sleeps when nobody is near",
	                      "s", "");
	if (server != NULL)
		craft_compute_describe(server, craft_block_entity_get_owner(entity), props);
}

static void
craft_site_controller_action(
	CraftBlockEntity *entity,
	const gchar      *id,
	const gchar      *arg
){
	CraftSiteController *self = CRAFT_SITE_CONTROLLER(entity);
	CraftServer *server = craft_server_get_default();

	if (g_str_has_prefix(id, "project:") && server != NULL)
		craft_compute_start_project(server, craft_block_entity_get_owner(entity), id + strlen("project:"), NULL);
	else if (g_strcmp0(id, "name") == 0)
	{
		g_free(self->name);
		self->name = clean_name(arg);
	}
	else
		return;
	craft_block_entity_changed(entity);
}

static GVariant *
craft_site_controller_call(
	CraftBlockEntity *entity,
	gpointer          computer,
	const gchar      *method,
	GVariant         *args,
	gboolean         *handled,
	GError          **error
){
	CraftServer *server = craft_server_get_default();
	const gchar *owner = craft_block_entity_get_owner(entity);

	*handled = TRUE;
	if (server == NULL)
		return NULL;
	if (g_strcmp0(method, "getTotals") == 0)
	{
		CraftComputeTotals t;
		GVariantDict d;

		craft_compute_totals(server, owner, &t);
		g_variant_dict_init(&d, NULL);
		g_variant_dict_insert(&d, "racks", "d", (gdouble)t.racks);
		g_variant_dict_insert(&d, "servers", "d", (gdouble)t.servers);
		g_variant_dict_insert(&d, "running", "d", (gdouble)t.running);
		g_variant_dict_insert(&d, "cpu", "d", t.cpu);
		g_variant_dict_insert(&d, "gpu", "d", t.gpu);
		g_variant_dict_insert(&d, "storage", "d", t.storage);
		g_variant_dict_insert(&d, "watts", "d", t.watts);
		g_variant_dict_insert(&d, "hottest", "d", t.hottest);
		return g_variant_dict_end(&d);
	}
	if (g_strcmp0(method, "startProject") == 0)
	{
		g_autofree gchar *id = arg_text(args, 0);
		const gchar *why = NULL;
		const gchar *asks = CRAFT_IS_BLOCK_ENTITY(computer) ? craft_block_entity_get_owner(CRAFT_BLOCK_ENTITY(computer)) : NULL;

		/* Fix: CWE-862 - a stranger's computer beside it does not choose */
		if (owner == NULL || asks == NULL || g_ascii_strcasecmp(owner, asks) != 0)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_DENIED, "only a computer of its owner's may start a project");
			return NULL;
		}
		if (!craft_compute_start_project(server, owner, id, &why))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "%s", why != NULL ? why : "no such project");
			return NULL;
		}
		return g_variant_new_boolean(TRUE);
	}
	*handled = FALSE;
	return NULL;
}

static void
craft_site_controller_save(
	CraftBlockEntity *entity,
	GVariantDict     *state
){
	CraftSiteController *self = CRAFT_SITE_CONTROLLER(entity);

	CRAFT_BLOCK_ENTITY_CLASS(craft_site_controller_parent_class)->save(entity, state);
	if (self->name != NULL)
		g_variant_dict_insert(state, "name", "s", self->name);
}

static void
craft_site_controller_load(
	CraftBlockEntity *entity,
	GVariant         *state
){
	CraftSiteController *self = CRAFT_SITE_CONTROLLER(entity);
	const gchar *name = NULL;

	CRAFT_BLOCK_ENTITY_CLASS(craft_site_controller_parent_class)->load(entity, state);
	if (g_variant_lookup(state, "name", "&s", &name))
	{
		g_free(self->name);
		self->name = clean_name(name);
	}
}

static void
craft_site_controller_finalize(
	GObject *object
){
	g_clear_pointer(&CRAFT_SITE_CONTROLLER(object)->name, g_free);
	G_OBJECT_CLASS(craft_site_controller_parent_class)->finalize(object);
}

static void
craft_site_controller_class_init(
	CraftSiteControllerClass *klass
){
	CraftBlockEntityClass *entity = CRAFT_BLOCK_ENTITY_CLASS(klass);

	G_OBJECT_CLASS(klass)->finalize = craft_site_controller_finalize;
	entity->kind = "site_controller";
	entity->tick = craft_site_controller_tick;
	entity->describe = craft_site_controller_describe;
	entity->action = craft_site_controller_action;
	entity->call = craft_site_controller_call;
	entity->save = craft_site_controller_save;
	entity->load = craft_site_controller_load;
}

static void
craft_site_controller_init(
	CraftSiteController *self
){
	(void)self;
}

/**
 * craft_rack_new_for_block: (skip)
 * @block: a block's name
 * @items: the item registry
 *
 * Returns: (transfer full) (nullable): a rack, cooler or site controller,
 *   or %NULL when @block is none of them
 */
CraftBlockEntity *
craft_rack_new_for_block(
	const gchar       *block,
	CraftItemRegistry *items
){
	const CraftRackSpec *spec;
	const CraftCoolerSpec *cooler;
	guint16 item;
	guint16 id;

	if (g_strcmp0(block, "site_controller") == 0)
		return g_object_new(CRAFT_TYPE_SITE_CONTROLLER, NULL);
	if (default_table == NULL)
		return NULL;
	/* the item a block is has its block's id */
	item = craft_item_registry_lookup(items, block);
	id = (item != CRAFT_ITEM_NONE) ? craft_item_registry_get(items, item)->block : LRG_VOXEL_AIR;
	if (id == LRG_VOXEL_AIR)
		return NULL;
	spec = craft_compute_table_get_rack(default_table, id);
	if (spec != NULL)
	{
		CraftRack *rack = g_object_new(CRAFT_TYPE_RACK, NULL);

		rack->spec = spec;
		rack->block = g_strdup(block);
		rack->wanted = spec->watts * IDLE_DRAW;
		if (spec->units > 0)
			craft_block_entity_set_inventory(CRAFT_BLOCK_ENTITY(rack), craft_inventory_new(spec->units, items));
		return CRAFT_BLOCK_ENTITY(rack);
	}
	cooler = craft_compute_table_get_cooler(default_table, id);
	if (cooler != NULL)
	{
		CraftCooler *c = g_object_new(CRAFT_TYPE_COOLER, NULL);

		c->spec = cooler;
		c->block = g_strdup(block);
		c->wanted = cooler->draws * 0.05;
		return CRAFT_BLOCK_ENTITY(c);
	}
	return NULL;
}
