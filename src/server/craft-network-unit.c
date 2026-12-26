/* craft-network-unit.c - the devices at the ends of global networks, and
 * how power and fluid move along one
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A device of a global network lives in a region like any block entity,
 * but shares a CraftNetEndpoint with the global tick (craft-network.c):
 *
 *   substation     480 V AC on its region's wire, 10 kV on the line.
 *                  Sending: a load on its region's network asking for what
 *                  the line's receivers want, its energy waiting in the
 *                  endpoint.  Receiving: a source giving what the line
 *                  delivered, and telling the line what its network needs.
 *   terminal       injecting: takes fluid from its region's pipes into the
 *                  endpoint; delivering: pushes the endpoint's fluid into
 *                  its pipes.
 *   pump station   a pipeline block: while it gets its watts the line runs
 *                  faster (craft_net_pipeline_capacity()).
 *   valve          a pipeline block that passes only while open (an empty
 *                  hand or a computer switches it).
 *   flow meter     a pipeline block that shows the line's flow.
 *   chunk loader   while it gets its watts its 3 x 3 chunks keep ticking.
 *
 * A wrench switches a substation or a terminal between sending and
 * receiving.  The flow functions at the end are pure and run on the
 * global tick.
 */

#include "craft-server-private.h"

#include <math.h>
#include <string.h>
#include <yaml-glib.h>

#define ENDPOINT_MB        (4000)
#define SUBSTATION_WATTS   (1.0e6)
#define LET_DOWN (30 * G_USEC_PER_SEC)
#define LINE_OHMS_PER_BLOCK (0.01)

/* ── the endpoint ────────────────────────────────────────────────────── */

struct _CraftNetEndpoint
{
	gint         ref;
	GMutex       lock;
	gboolean     sending;
	gdouble      joules;    /* energy waiting: a sender's to go, a receiver's to give */
	gdouble      demand;    /* watts: a receiver's network's need; a sender's share of the line's */
	gdouble      cap_j;     /* most energy it holds */
	const gchar *fluid;     /* interned */
	guint        mb;
	gboolean     running;   /* a pump station powered, a valve open, a loader powered */
	gdouble      flow;      /* the line's flow last tick: W or mB a tick */
};

G_DEFINE_BOXED_TYPE(CraftNetEndpoint, craft_net_endpoint, craft_net_endpoint_ref, craft_net_endpoint_unref)

/**
 * craft_net_endpoint_new:
 *
 * Returns: (transfer full): an empty endpoint (receiving, not running)
 */
CraftNetEndpoint *
craft_net_endpoint_new(void)
{
	CraftNetEndpoint *self = g_new0(CraftNetEndpoint, 1);

	self->ref = 1;
	g_mutex_init(&self->lock);
	self->cap_j = SUBSTATION_WATTS * 0.1;
	return self;
}

/**
 * craft_net_endpoint_ref:
 * @self: an endpoint
 *
 * Returns: (transfer full): @self
 */
CraftNetEndpoint *
craft_net_endpoint_ref(
	CraftNetEndpoint *self
){
	g_return_val_if_fail(self != NULL, NULL);
	g_atomic_int_inc(&self->ref);
	return self;
}

/**
 * craft_net_endpoint_unref:
 * @self: (transfer full): an endpoint
 */
void
craft_net_endpoint_unref(
	CraftNetEndpoint *self
){
	if (self == NULL || !g_atomic_int_dec_and_test(&self->ref))
		return;
	g_mutex_clear(&self->lock);
	g_free(self);
}

#define LOCKED(e) g_autoptr(GMutexLocker) _locker = g_mutex_locker_new(&(e)->lock)

/**
 * craft_net_endpoint_get_joules:
 * @self: an endpoint
 *
 * Returns: the energy waiting in it
 */
gdouble
craft_net_endpoint_get_joules(
	CraftNetEndpoint *self
){
	g_return_val_if_fail(self != NULL, 0.0);
	{
		LOCKED(self);

		return self->joules;
	}
}

/**
 * craft_net_endpoint_get_demand:
 * @self: an endpoint
 *
 * Returns: watts: what a receiver's network needs, or a sender's share of
 *   what the line wants
 */
gdouble
craft_net_endpoint_get_demand(
	CraftNetEndpoint *self
){
	g_return_val_if_fail(self != NULL, 0.0);
	{
		LOCKED(self);

		return self->demand;
	}
}

/**
 * craft_net_endpoint_get_fluid:
 * @self: an endpoint
 *
 * Returns: (nullable): the fluid waiting in it
 */
const gchar *
craft_net_endpoint_get_fluid(
	CraftNetEndpoint *self
){
	g_return_val_if_fail(self != NULL, NULL);
	{
		LOCKED(self);

		return self->fluid;
	}
}

/**
 * craft_net_endpoint_get_millibuckets:
 * @self: an endpoint
 *
 * Returns: how much fluid waits in it
 */
guint
craft_net_endpoint_get_millibuckets(
	CraftNetEndpoint *self
){
	g_return_val_if_fail(self != NULL, 0);
	{
		LOCKED(self);

		return self->mb;
	}
}

/**
 * craft_net_endpoint_get_running:
 * @self: an endpoint
 *
 * Returns: a pump station or chunk loader powered, a valve open
 */
gboolean
craft_net_endpoint_get_running(
	CraftNetEndpoint *self
){
	g_return_val_if_fail(self != NULL, FALSE);
	{
		LOCKED(self);

		return self->running;
	}
}

/**
 * craft_net_endpoint_get_flow:
 * @self: an endpoint
 *
 * Returns: its line's flow last tick: watts on a transmission line,
 *   millibuckets a tick on a pipeline
 */
gdouble
craft_net_endpoint_get_flow(
	CraftNetEndpoint *self
){
	g_return_val_if_fail(self != NULL, 0.0);
	{
		LOCKED(self);

		return self->flow;
	}
}

/**
 * craft_net_endpoint_get_sending:
 * @self: an endpoint
 *
 * Returns: whether its device sends (a substation onto the line, a
 *   terminal into the pipeline)
 */
gboolean
craft_net_endpoint_get_sending(
	CraftNetEndpoint *self
){
	g_return_val_if_fail(self != NULL, FALSE);
	{
		LOCKED(self);

		return self->sending;
	}
}

/**
 * craft_net_endpoint_set_flow:
 * @self: an endpoint
 * @flow: its line's flow (watts or millibuckets a tick)
 *
 * What a flow meter, valve or pump station shows.
 */
void
craft_net_endpoint_set_flow(
	CraftNetEndpoint *self,
	gdouble           flow
){
	g_return_if_fail(self != NULL);
	{
		LOCKED(self);

		self->flow = isfinite(flow) ? flow : 0.0;
	}
}

/**
 * craft_net_endpoint_append_state: (skip)
 * @self: an endpoint
 * @text: networks.yaml being written
 *
 * Its state as YAML flow mapping members.
 */
void
craft_net_endpoint_append_state(
	CraftNetEndpoint *self,
	GString          *text
){
	LOCKED(self);

	/* Fix: CWE-116 the fluid's name is quoted and escaped like any untrusted string */
	g_autofree gchar *fluid = craft_net_yaml_quote(self->fluid);

	g_string_append_printf(text, "sending: %s, joules: %.3f, fluid: %s, mb: %u, running: %s",
	                       self->sending ? "true" : "false", isfinite(self->joules) ? self->joules : 0.0, fluid,
	                       self->mb, self->running ? "true" : "false");
}

/**
 * craft_net_endpoint_load_state: (skip)
 * @self: a fresh endpoint
 * @m: its mapping in networks.yaml
 *
 * Reads what craft_net_endpoint_append_state() wrote, clamped.
 */
void
craft_net_endpoint_load_state(
	CraftNetEndpoint *self,
	YamlMapping      *m
){
	LOCKED(self);

	if (yaml_mapping_has_member(m, "sending"))
		self->sending = yaml_mapping_get_boolean_member(m, "sending");
	if (yaml_mapping_has_member(m, "running"))
		self->running = yaml_mapping_get_boolean_member(m, "running");
	if (yaml_mapping_has_member(m, "joules"))
	{
		gdouble j = yaml_mapping_get_double_member(m, "joules");

		self->joules = isfinite(j) ? CLAMP(j, 0.0, self->cap_j) : 0.0;
	}
	if (yaml_mapping_has_member(m, "fluid") && yaml_mapping_has_member(m, "mb"))
	{
		const gchar *fluid = yaml_mapping_get_string_member(m, "fluid");
		gint64 mb = yaml_mapping_get_int_member(m, "mb");

		/* Fix: CWE-770 interned strings live forever: only a short, valid name is interned */
		if (fluid != NULL && fluid[0] != '\0' && strlen(fluid) <= 64 && g_utf8_validate(fluid, -1, NULL) && mb > 0)
		{
			self->fluid = g_intern_string(fluid);
			self->mb = (guint)MIN(mb, (gint64)ENDPOINT_MB);
		}
	}
}

/* ── the flows (global tick) ─────────────────────────────────────────── */

/**
 * craft_net_flow_power:
 * @flow: one transmission line's endpoints
 *
 * Moves energy for one tick: the receivers ask for what their networks
 * need (in joules for the tick), the line loses I^2 R over half its
 * length at 10 kV, and the senders give in proportion to what they hold.
 * Each sender learns its share of what the line wants (its next tick's
 * demand on its own network).
 *
 * Returns: watts delivered
 */
gdouble
craft_net_flow_power(
	const CraftNetFlow *flow
){
	gdouble sent = 0.0;
	gdouble wanted = 0.0;
	gdouble loss;
	gdouble moved;
	gdouble deliver;
	gdouble need_w;
	gdouble dt;
	guint i;

	g_return_val_if_fail(flow != NULL, 0.0);
	dt = (isfinite(flow->dt) && flow->dt > 0.0) ? flow->dt : 0.05;
	for (i = 0; i < flow->n_senders; i++)
	{
		LOCKED(flow->senders[i]);

		/* Fix: CWE-1339 / CWE-369 a NaN or infinite energy would poison every share: it counts as empty */
		if (isfinite(flow->senders[i]->joules))
			sent += CLAMP(flow->senders[i]->joules, 0.0, flow->senders[i]->cap_j);
		else
			flow->senders[i]->joules = 0.0;
	}
	for (i = 0; i < flow->n_receivers; i++)
	{
		LOCKED(flow->receivers[i]);

		wanted += MIN(flow->receivers[i]->demand * dt, flow->receivers[i]->cap_j - flow->receivers[i]->joules);
	}
	wanted = MAX(wanted, 0.0);
	/* the loss of carrying it: current at 10 kV, half the line's resistance */
	{
		gdouble amps = (MIN(sent, wanted) / dt) / CRAFT_TRANSMISSION_VOLTS;

		loss = MIN(amps * amps * LINE_OHMS_PER_BLOCK * flow->length * 0.5 * dt, MIN(sent, wanted) * 0.5);
	}
	moved = MIN(sent, wanted + loss);
	deliver = MAX(0.0, moved - loss);
	for (i = 0; i < flow->n_senders; i++)
	{
		LOCKED(flow->senders[i]);

		flow->senders[i]->joules -= (sent > 0.0 && isfinite(flow->senders[i]->joules)) ? flow->senders[i]->joules * (moved / sent) : 0.0;
		flow->senders[i]->joules = MAX(0.0, flow->senders[i]->joules);
	}
	for (i = 0; i < flow->n_receivers; i++)
	{
		CraftNetEndpoint *r = flow->receivers[i];
		LOCKED(r);
		gdouble share = MIN(r->demand * dt, r->cap_j - r->joules);

		if (wanted > 0.0 && share > 0.0)
			r->joules += deliver * (share / wanted);
		r->flow = deliver / dt;
	}
	/* what the senders should take next tick: the line's need, shared */
	need_w = (wanted + loss) / dt;
	for (i = 0; i < flow->n_senders; i++)
	{
		LOCKED(flow->senders[i]);

		flow->senders[i]->demand = need_w / flow->n_senders;
		flow->senders[i]->flow = deliver / dt;
	}
	return deliver / dt;
}

/**
 * craft_net_pipeline_capacity:
 * @length: the pipeline's blocks
 * @pumps: running pump stations on it
 *
 * What a pipeline carries a tick: 25 mB by itself, 100 more per running
 * pump, and a pump station drives 512 blocks of pipe (a longer line with
 * too few runs slower), at most 1000 mB.
 *
 * Returns: millibuckets a tick
 */
guint
craft_net_pipeline_capacity(
	guint length,
	guint pumps
){
	gdouble base = 25.0 + 100.0 * pumps;
	gdouble reach = ((gdouble)pumps + 1.0) * 512.0;
	gdouble f = (length > 0) ? MIN(1.0, reach / (gdouble)length) : 1.0;

	return (guint)MIN(1000.0, base * f);
}

/**
 * craft_net_flow_fluid:
 * @flow: one pipeline's endpoints
 * @transmix: what a change of fluid loses at the interface, 0..1
 *
 * Moves one fluid for one tick: the first sender's (others with another
 * fluid wait their turn: batches), as much as the line's capacity, the
 * senders hold and the receivers have room for (a receiver holds one
 * fluid at a time).  When the fluid differs from last tick's, that tick's
 * flow loses @transmix to mixing.
 *
 * Returns: millibuckets delivered
 */
guint
craft_net_flow_fluid(
	const CraftNetFlow *flow,
	gdouble             transmix
){
	const gchar *fluid = NULL;
	guint cap;
	guint64 have = 0;
	guint64 room = 0;
	guint move;
	guint deliver;
	guint left;
	guint i;

	g_return_val_if_fail(flow != NULL, 0);
	cap = craft_net_pipeline_capacity(flow->length, flow->pumps);

	/* 1. the batch: the first sender holding something any receiver takes */
	for (i = 0; i < flow->n_senders && fluid == NULL; i++)
	{
		LOCKED(flow->senders[i]);

		if (flow->senders[i]->mb > 0)
		{
			guint j;

			for (j = 0; j < flow->n_receivers && fluid == NULL; j++)
			{
				CraftNetEndpoint *r = flow->receivers[j];

				if (r == flow->senders[i])
					continue;
				g_mutex_lock(&r->lock);
				if ((r->fluid == NULL || r->mb == 0 || r->fluid == flow->senders[i]->fluid) && r->mb < ENDPOINT_MB)
					fluid = flow->senders[i]->fluid;
				g_mutex_unlock(&r->lock);
			}
		}
	}
	if (fluid == NULL)
	{
		for (i = 0; i < flow->n_receivers; i++)
		{
			LOCKED(flow->receivers[i]);

			flow->receivers[i]->flow = 0.0;
		}
		return 0;
	}

	/* 2. how much: what senders of it hold, receivers' room, the line */
	for (i = 0; i < flow->n_senders; i++)
	{
		LOCKED(flow->senders[i]);

		if (flow->senders[i]->fluid == fluid)
			have += flow->senders[i]->mb;
	}
	for (i = 0; i < flow->n_receivers; i++)
	{
		LOCKED(flow->receivers[i]);

		if (flow->receivers[i]->fluid == NULL || flow->receivers[i]->mb == 0 || flow->receivers[i]->fluid == fluid)
			room += ENDPOINT_MB - MIN(flow->receivers[i]->mb, (guint)ENDPOINT_MB);
	}
	/* Fix: CWE-190 integer overflow: the sums are 64 bit (a guint of 4000 mB a sender wraps at ~1M ends) */
	move = (guint)MIN((guint64)cap, MIN(have, room));
	deliver = move;
	if (flow->batch != NULL && *flow->batch != NULL && *flow->batch != fluid)
		deliver = (guint)(move * (1.0 - CLAMP(transmix, 0.0, 1.0)));
	if (flow->batch != NULL)
		*flow->batch = fluid;

	/* 3. take it from the senders, in order */
	left = move;
	for (i = 0; i < flow->n_senders && left > 0; i++)
	{
		CraftNetEndpoint *s = flow->senders[i];
		LOCKED(s);
		guint take;

		if (s->fluid != fluid)
			continue;
		take = MIN(left, s->mb);
		s->mb -= take;
		left -= take;
		if (s->mb == 0)
			s->fluid = NULL;
	}

	/* 4. share it among the receivers with room */
	left = deliver;
	for (i = 0; i < flow->n_receivers; i++)
	{
		CraftNetEndpoint *r = flow->receivers[i];
		LOCKED(r);
		guint give;

		r->flow = deliver;
		if (left == 0 || (r->fluid != NULL && r->mb > 0 && r->fluid != fluid))
			continue;
		give = MIN(left, ENDPOINT_MB - MIN(r->mb, (guint)ENDPOINT_MB));
		if (give == 0)
			continue;
		r->fluid = fluid;
		r->mb += give;
		left -= give;
	}
	return deliver;
}

/* ── the device ──────────────────────────────────────────────────────── */

struct _CraftNetUnit
{
	CraftBlockEntity  parent_instance;

	CraftNetUnitKind  kind;
	CraftNetEndpoint *endpoint;   /* (owned) (nullable) given by the global network */
	gboolean          sending;
	gboolean          open;       /* a valve */
	CraftPowerFlow    flow;
	gdouble           wanted;
	gint64            short_since;     /* since when its line has not brought what was asked, 0: it does (0.97) */
	gint64            let_down_until;  /* until when it counts as empty for that */
};

static void craft_net_unit_power_init (CraftPowerDeviceInterface *iface);
static void craft_net_unit_fluid_init (CraftFluidHandlerInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftNetUnit, craft_net_unit, CRAFT_TYPE_BLOCK_ENTITY,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_POWER_DEVICE, craft_net_unit_power_init)
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_FLUID_HANDLER, craft_net_unit_fluid_init))

static const gchar *const unit_blocks[] = {
	"substation", "pipeline_terminal", "pump_station", "pipeline_valve", "flow_meter", "chunk_loader"
};

static const CraftPowerSpec *
unit_spec(
	CraftNetUnit *self
){
	CraftPowerTable *table = craft_power_table_get_default();

	return (table != NULL) ? craft_power_table_get_spec(table, unit_blocks[self->kind]) : NULL;
}

static gboolean
is_powered_kind(
	CraftNetUnit *self
){
	return self->kind == CRAFT_NET_UNIT_SUBSTATION || self->kind == CRAFT_NET_UNIT_PUMP_STATION ||
	       self->kind == CRAFT_NET_UNIT_CHUNK_LOADER;
}

/* ── CraftPowerDevice ────────────────────────────────────────────────── */

static guint
unit_ports(
	CraftPowerDevice *dev,
	CraftPowerPort   *ports
){
	CraftNetUnit *self = CRAFT_NET_UNIT(dev);
	const CraftPowerSpec *spec = unit_spec(self);

	if (spec == NULL || !is_powered_kind(self))
		return 0;
	memset(ports, 0, sizeof(CraftPowerPort) * 2);
	ports[0].current = CRAFT_POWER_AC;
	ports[0].faces = CRAFT_POWER_FACES_ALL;
	ports[0].min_voltage = spec->min_voltage;
	ports[0].max_voltage = spec->max_voltage;
	if (self->kind == CRAFT_NET_UNIT_SUBSTATION && !self->sending)
	{
		/* receiving: a 480 V source of what the line delivered */
		ports[0].role = CRAFT_POWER_ROLE_SOURCE;
		ports[0].voltage = 480.0;
	}
	else
		ports[0].role = CRAFT_POWER_ROLE_LOAD;
	return 1;
}

static gdouble
unit_offer(
	CraftPowerDevice *dev,
	guint             port,
	gdouble           dt
){
	CraftNetUnit *self = CRAFT_NET_UNIT(dev);

	(void)port;
	if (self->kind != CRAFT_NET_UNIT_SUBSTATION || self->sending || self->endpoint == NULL)
		return 0.0;
	{
		LOCKED(self->endpoint);

		/* a token watt when empty, so the solver tells it what its network needs */
		return MIN(SUBSTATION_WATTS, MAX(self->endpoint->joules / dt, 0.001));
	}
}

/*
 * unit_could:
 *
 * An idle substation holds nothing, though its line may bring plenty: it is
 * given the chance.  One that was asked and did not get it has let its
 * network down, and is not asked again for a while.
 */
static gdouble
unit_could(
	CraftPowerDevice *dev,
	guint             port,
	gdouble           dt
){
	CraftNetUnit *self = CRAFT_NET_UNIT(dev);
	gdouble here = unit_offer(dev, port, dt);
	gdouble demand;
	gint64 now = g_get_monotonic_time();

	if (here <= 0.0)
		return 0.0;
	{
		LOCKED(self->endpoint);

		demand = self->endpoint->demand;
	}
	if (demand > 10.0)
	{
		/* (the line takes a moment to bring the first of it) */
		if (here >= demand * 0.5)
			self->short_since = self->let_down_until = 0;
		else if (self->short_since == 0)
			self->short_since = now;
		else if (now - self->short_since > 3 * G_USEC_PER_SEC / 2)
			self->let_down_until = now + LET_DOWN;
		return here;
	}
	self->short_since = 0;
	if (now < self->let_down_until)
		return here;
	return SUBSTATION_WATTS;
}

static gdouble
unit_want(
	CraftPowerDevice *dev,
	guint             port,
	gdouble           dt
){
	CraftNetUnit *self = CRAFT_NET_UNIT(dev);
	const CraftPowerSpec *spec = unit_spec(self);
	gdouble w = 0.0;

	(void)port;
	if (spec != NULL && craft_block_entity_get_enabled(CRAFT_BLOCK_ENTITY(dev)))
	{
		switch (self->kind)
		{
		case CRAFT_NET_UNIT_SUBSTATION:
			if (self->sending && self->endpoint != NULL)
			{
				LOCKED(self->endpoint);

				w = MIN(self->endpoint->demand, (self->endpoint->cap_j - self->endpoint->joules) / dt);
				w = CLAMP(w, 0.0, SUBSTATION_WATTS);
			}
			break;
		case CRAFT_NET_UNIT_PUMP_STATION:
		case CRAFT_NET_UNIT_CHUNK_LOADER:
			w = spec->watts;
			break;
		default:
			break;
		}
	}
	self->wanted = w;
	return w;
}

static void
unit_settle(
	CraftPowerDevice     *dev,
	guint                 port,
	const CraftPowerFlow *flow,
	gdouble               dt
){
	CraftNetUnit *self = CRAFT_NET_UNIT(dev);

	(void)port;
	self->flow = *flow;
	if (self->endpoint == NULL)
		return;
	{
		LOCKED(self->endpoint);

		switch (self->kind)
		{
		case CRAFT_NET_UNIT_SUBSTATION:
			/* Fix: CWE-1339 a non-finite flow from the solver must not enter the endpoint's energy */
			if (self->sending)
				self->endpoint->joules = isfinite(flow->given) && isfinite(dt)
				                         ? CLAMP(self->endpoint->joules + flow->given * dt, 0.0, self->endpoint->cap_j)
				                         : self->endpoint->joules;
			else
			{
				self->endpoint->joules = isfinite(flow->taken) && isfinite(dt)
				                         ? MAX(0.0, self->endpoint->joules - flow->taken * dt) : self->endpoint->joules;
				/* what its network wanted of it: the line's job next tick */
				self->endpoint->demand = isfinite(flow->asked) ? CLAMP(flow->asked, 0.0, SUBSTATION_WATTS) : 0.0;
			}
			break;
		case CRAFT_NET_UNIT_PUMP_STATION:
		case CRAFT_NET_UNIT_CHUNK_LOADER:
			self->endpoint->running = self->wanted > 0.0 && flow->given >= self->wanted * 0.9;
			break;
		default:
			break;
		}
	}
}

static gchar *
unit_configure(
	CraftPowerDevice *dev
){
	CraftNetUnit *self = CRAFT_NET_UNIT(dev);

	if (self->kind != CRAFT_NET_UNIT_SUBSTATION && self->kind != CRAFT_NET_UNIT_TERMINAL)
		return NULL;
	self->sending = !self->sending;
	if (self->endpoint != NULL)
	{
		LOCKED(self->endpoint);

		self->endpoint->sending = self->sending;
		self->endpoint->demand = 0.0;
	}
	craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
	if (self->kind == CRAFT_NET_UNIT_SUBSTATION)
		return g_strdup_printf("Substation: %s", self->sending ? "sending onto the line" : "receiving from the line");
	return g_strdup_printf("Pipeline terminal: %s", self->sending ? "injecting into the pipeline" : "delivering from the pipeline");
}

static gchar *
unit_toggle(
	CraftPowerDevice *dev
){
	CraftNetUnit *self = CRAFT_NET_UNIT(dev);

	if (self->kind != CRAFT_NET_UNIT_VALVE)
		return NULL;
	self->open = !self->open;
	if (self->endpoint != NULL)
	{
		LOCKED(self->endpoint);

		self->endpoint->running = self->open;
	}
	craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
	return g_strdup_printf("Valve: %s", self->open ? "open" : "closed");
}

static void
craft_net_unit_power_init(
	CraftPowerDeviceInterface *iface
){
	iface->get_ports = unit_ports;
	iface->offer = unit_offer;
	iface->could = unit_could;
	iface->want = unit_want;
	iface->settle = unit_settle;
	iface->configure = unit_configure;
	iface->toggle = unit_toggle;
}

/* ── CraftFluidHandler: an injecting terminal ────────────────────────── */

static guint
unit_fill(
	CraftFluidHandler *h,
	const gchar       *fluid,
	guint              amount,
	gboolean           simulate
){
	CraftNetUnit *self = CRAFT_NET_UNIT(h);
	guint took;

	if (self->kind != CRAFT_NET_UNIT_TERMINAL || !self->sending || self->endpoint == NULL || fluid == NULL)
		return 0;
	fluid = g_intern_string(fluid);
	{
		LOCKED(self->endpoint);

		if (self->endpoint->fluid != NULL && self->endpoint->mb > 0 && self->endpoint->fluid != fluid)
			return 0;
		took = MIN(amount, ENDPOINT_MB - MIN(self->endpoint->mb, (guint)ENDPOINT_MB));
		if (took > 0 && !simulate)
		{
			self->endpoint->fluid = fluid;
			self->endpoint->mb += took;
		}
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
craft_net_unit_fluid_init(
	CraftFluidHandlerInterface *iface
){
	iface->fill = unit_fill;
	iface->is_storage = unit_is_storage;
}

/* ── CraftBlockEntity ────────────────────────────────────────────────── */

static void
craft_net_unit_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftNetUnit *self = CRAFT_NET_UNIT(entity);
	gint x;
	gint y;
	gint z;

	craft_block_entity_get_position(entity, &x, &y, &z);
	/* the global network hands out (or takes back) this block's endpoint */
	if (ctx != NULL)
	{
		g_autoptr(CraftNetEndpoint) e = craft_entity_tick_net_endpoint(ctx, x, y, z);

		if (e != self->endpoint)
			craft_net_unit_set_endpoint(self, e);
	}
	if (self->endpoint == NULL)
		return;
	/* a valve's state follows a computer's setEnabled too */
	if (self->kind == CRAFT_NET_UNIT_VALVE)
	{
		gboolean open = self->open && craft_block_entity_get_enabled(entity);
		LOCKED(self->endpoint);

		self->endpoint->running = open;
	}
	/* a delivering terminal empties into its pipes */
	if (self->kind == CRAFT_NET_UNIT_TERMINAL && !self->sending && ctx != NULL)
	{
		const gchar *fluid;
		guint mb;
		guint given;

		{
			LOCKED(self->endpoint);

			fluid = self->endpoint->fluid;
			mb = self->endpoint->mb;
		}
		if (fluid != NULL && mb > 0)
		{
			given = craft_entity_tick_push_fluid(ctx, entity, fluid, MIN(mb, 500u));
			if (given > 0)
			{
				LOCKED(self->endpoint);

				self->endpoint->mb -= MIN(given, self->endpoint->mb);
				if (self->endpoint->mb == 0)
					self->endpoint->fluid = NULL;
			}
		}
	}
}

static void
craft_net_unit_save(
	CraftBlockEntity *entity,
	GVariantDict     *state
){
	CraftNetUnit *self = CRAFT_NET_UNIT(entity);

	CRAFT_BLOCK_ENTITY_CLASS(craft_net_unit_parent_class)->save(entity, state);
	g_variant_dict_insert(state, "sending", "b", self->sending);
	g_variant_dict_insert(state, "open", "b", self->open);
}

static void
craft_net_unit_load(
	CraftBlockEntity *entity,
	GVariant         *state
){
	CraftNetUnit *self = CRAFT_NET_UNIT(entity);

	CRAFT_BLOCK_ENTITY_CLASS(craft_net_unit_parent_class)->load(entity, state);
	g_variant_lookup(state, "sending", "b", &self->sending);
	g_variant_lookup(state, "open", "b", &self->open);
}

static void
bar(
	GVariantDict *props,
	const gchar  *label,
	gdouble       fraction
){
	g_autofree gchar *key = g_strdup_printf("bar:%s", label);

	g_variant_dict_insert(props, key, "d", isfinite(fraction) ? CLAMP(fraction, 0.0, 1.0) : 0.0);
}

static void
craft_net_unit_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftNetUnit *self = CRAFT_NET_UNIT(entity);
	const CraftPowerSpec *spec = unit_spec(self);
	gdouble joules = 0.0;
	gdouble demand = 0.0;
	gdouble line = 0.0;
	const gchar *fluid = NULL;
	guint mb = 0;
	gboolean running = FALSE;

	if (self->endpoint != NULL)
	{
		LOCKED(self->endpoint);

		joules = self->endpoint->joules;
		demand = self->endpoint->demand;
		line = self->endpoint->flow;
		fluid = self->endpoint->fluid;
		mb = self->endpoint->mb;
		running = self->endpoint->running;
	}
	else
		bar(props, "Not on a network yet", 0.0);
	switch (self->kind)
	{
	case CRAFT_NET_UNIT_SUBSTATION:
	{
		g_autofree gchar *mode = g_strdup_printf("%s: the line carries %.1f kW", self->sending ? "Sending" : "Receiving",
		                                         line / 1000.0);
		g_autofree gchar *local = g_strdup_printf("Here: %.1f kW %s, %.1f kW wanted",
		                                          (self->sending ? self->flow.given : self->flow.taken) / 1000.0,
		                                          self->sending ? "taken" : "given", demand / 1000.0);

		bar(props, mode, line / SUBSTATION_WATTS);
		bar(props, local, joules / (SUBSTATION_WATTS * 0.1));
		break;
	}
	case CRAFT_NET_UNIT_TERMINAL:
	{
		g_autofree gchar *mode = g_strdup_printf("%s, %s %u mB", self->sending ? "Injecting" : "Delivering",
		                                         fluid != NULL ? fluid : "empty", mb);
		g_autofree gchar *rate = g_strdup_printf("The line: %.0f mB a tick", line);

		bar(props, mode, (gdouble)mb / ENDPOINT_MB);
		bar(props, rate, line / 1000.0);
		break;
	}
	case CRAFT_NET_UNIT_FLOW_METER:
	case CRAFT_NET_UNIT_VALVE:
	{
		g_autofree gchar *rate = g_strdup_printf("%s%.0f mB a tick", self->kind == CRAFT_NET_UNIT_VALVE
		                                         ? (running ? "Open: " : "Closed: ") : "Flow: ", line);

		bar(props, rate, line / 1000.0);
		break;
	}
	default:
	{
		g_autofree gchar *power = g_strdup_printf("%s: %.1f of %.1f kW", running ? "Running" : "Off (needs power)",
		                                          self->flow.given / 1000.0, spec != NULL ? spec->watts / 1000.0 : 0.0);

		bar(props, power, running ? 1.0 : 0.0);
		break;
	}
	}
}

static guint16
craft_net_unit_block_state(
	CraftBlockEntity *entity
){
	CraftNetUnit *self = CRAFT_NET_UNIT(entity);
	gboolean on = FALSE;

	if (self->kind == CRAFT_NET_UNIT_VALVE)
		on = self->open;
	else if (self->endpoint != NULL)
	{
		LOCKED(self->endpoint);

		on = self->endpoint->running || self->endpoint->flow > 0.0;
	}
	return on ? CRAFT_MACHINE_STATE_RUNNING : 0;
}

static void
craft_net_unit_dispose(
	GObject *object
){
	g_clear_pointer(&CRAFT_NET_UNIT(object)->endpoint, craft_net_endpoint_unref);
	G_OBJECT_CLASS(craft_net_unit_parent_class)->dispose(object);
}

static void
craft_net_unit_class_init(
	CraftNetUnitClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	G_OBJECT_CLASS(klass)->dispose = craft_net_unit_dispose;
	be->kind = "net_unit";
	be->tick = craft_net_unit_tick;
	be->save = craft_net_unit_save;
	be->load = craft_net_unit_load;
	be->describe = craft_net_unit_describe;
	be->block_state = craft_net_unit_block_state;
}

static void
craft_net_unit_init(
	CraftNetUnit *self
){
	self->open = TRUE;
}

/**
 * craft_net_unit_new_for_block:
 * @block: a block name
 *
 * Returns: (transfer full) (nullable): the device @block is, or %NULL
 */
CraftBlockEntity *
craft_net_unit_new_for_block(
	const gchar *block
){
	guint i;

	for (i = 0; i < G_N_ELEMENTS(unit_blocks); i++)
	{
		if (g_strcmp0(block, unit_blocks[i]) == 0)
		{
			CraftNetUnit *self = g_object_new(CRAFT_TYPE_NET_UNIT, NULL);

			self->kind = (CraftNetUnitKind)i;
			return CRAFT_BLOCK_ENTITY(self);
		}
	}
	return NULL;
}

/**
 * craft_net_unit_get_kind:
 * @self: a device
 *
 * Returns: what it is
 */
CraftNetUnitKind
craft_net_unit_get_kind(
	CraftNetUnit *self
){
	g_return_val_if_fail(CRAFT_IS_NET_UNIT(self), CRAFT_NET_UNIT_SUBSTATION);
	return self->kind;
}

/**
 * craft_net_unit_get_sending:
 * @self: a substation or terminal
 *
 * Returns: whether it sends (injects) rather than receives (delivers)
 */
gboolean
craft_net_unit_get_sending(
	CraftNetUnit *self
){
	g_return_val_if_fail(CRAFT_IS_NET_UNIT(self), FALSE);
	return self->sending;
}

/**
 * craft_net_unit_set_endpoint:
 * @self: a device
 * @endpoint: (nullable) (transfer none): the global network's endpoint for
 *   its block, or %NULL
 *
 * Joins (or leaves) its network; the device's mode and a valve's state
 * pass to the endpoint.
 */
void
craft_net_unit_set_endpoint(
	CraftNetUnit     *self,
	CraftNetEndpoint *endpoint
){
	g_return_if_fail(CRAFT_IS_NET_UNIT(self));

	if (endpoint == self->endpoint)
		return;
	g_clear_pointer(&self->endpoint, craft_net_endpoint_unref);
	if (endpoint == NULL)
		return;
	self->endpoint = craft_net_endpoint_ref(endpoint);
	{
		LOCKED(endpoint);

		endpoint->sending = self->sending;
		if (self->kind == CRAFT_NET_UNIT_VALVE)
			endpoint->running = self->open;
	}
}

/**
 * craft_net_unit_get_endpoint:
 * @self: a device
 *
 * Returns: (transfer none) (nullable): its endpoint
 */
CraftNetEndpoint *
craft_net_unit_get_endpoint(
	CraftNetUnit *self
){
	g_return_val_if_fail(CRAFT_IS_NET_UNIT(self), NULL);
	return self->endpoint;
}
