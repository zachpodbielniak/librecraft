/* craft-endgame.c - research desks, the launch pad and the rocket (0.44)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The research desk analyses samples to research a node of the tech tree
 * for its owner (the player who put it down) and their team.  It is a
 * power load (500 W) and a peripheral: list(), start(node), progress(),
 * researched().
 *
 * The launch pad is the centre of a 3 x 3 square of launch pad blocks.
 * Into it go a rocket engine, three hull sections, a guidance unit and a
 * payload (a satellite), and 16000 mB each of kerosene and liquid oxygen
 * (canisters in its fuel slot, or pipes).  Its panel's Launch button or a
 * computer's launch() starts a ten second countdown; then the parts and
 * the fuel become a CraftRocket, which climbs out of the world and puts
 * the satellite in orbit (craft_progression_orbit).
 */

#define G_LOG_DOMAIN "Librecraft"

#include "librecraft.h"
#include "craft-server-private.h"

#include <math.h>
#include <string.h>

#define DESK_SLOTS        (4)
#define DESK_BUTTONS_MAX  (16)

#define PAD_ENGINE        (0)
#define PAD_HULL          (1)
#define PAD_GUIDANCE      (2)
#define PAD_PAYLOAD       (3)
#define PAD_FUEL_IN       (4)
#define PAD_FUEL_OUT      (5)
#define PAD_SLOTS         (6)
#define PAD_HULLS         (3)
#define PAD_TANK          (16000)    /* mB of each */
#define CANISTER_MB       (1000)
#define COUNTDOWN_TICKS   (200)
#define ROCKET_LIFE       (500)      /* ticks to orbit */
#define CREW_WAIT_SECONDS (12)       /* the longest a crew watches its own launch (0.89) */
#define COLOSSUS_WAKES    (4.5)      /* seconds it takes to rise from the ground (0.89) */

/* ── power, shared by both ───────────────────────────────────────────── */

static const CraftPowerSpec *
spec_for(
	const gchar *block
){
	CraftPowerTable *table = craft_power_table_get_default();

	return (table != NULL) ? craft_power_table_get_spec(table, block) : NULL;
}

static guint
load_ports(
	const gchar    *block,
	CraftPowerPort *ports
){
	const CraftPowerSpec *spec = spec_for(block);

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

/* a desk or pad has had its power this tick */
static gboolean
powered(
	const gchar          *block,
	const CraftPowerFlow *flow
){
	const CraftPowerSpec *spec = spec_for(block);

	return spec == NULL || flow->given >= spec->watts * 0.9;
}

/* ── the research desk ───────────────────────────────────────────────── */

struct _CraftResearchDesk
{
	CraftBlockEntity  parent_instance;

	gint              node;       /* the node it researches, -1: none */
	gboolean          consumed;   /* its samples were taken when it began (a desk of before 0.105) */
	gdouble           progress;   /* seconds done */
	CraftPowerFlow    power;
	gboolean          working;
	gboolean          power_seen; /* it had power, last tick */
};

static void craft_research_desk_power_init (CraftPowerDeviceInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftResearchDesk, craft_research_desk, CRAFT_TYPE_BLOCK_ENTITY,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_POWER_DEVICE, craft_research_desk_power_init))

static guint
desk_ports(
	CraftPowerDevice *dev,
	CraftPowerPort   *ports
){
	(void)dev;
	return load_ports("research_desk", ports);
}

static gdouble
desk_want(
	CraftPowerDevice *dev,
	guint             port,
	gdouble           dt
){
	const CraftPowerSpec *spec = spec_for("research_desk");

	(void)port;
	(void)dt;
	return (spec != NULL && CRAFT_RESEARCH_DESK(dev)->node >= 0 && craft_block_entity_get_enabled(CRAFT_BLOCK_ENTITY(dev)))
	       ? spec->watts : 0.0;
}

static void
desk_settle(
	CraftPowerDevice     *dev,
	guint                 port,
	const CraftPowerFlow *flow,
	gdouble               dt
){
	(void)port;
	(void)dt;
	CRAFT_RESEARCH_DESK(dev)->power = *flow;
}

static void
craft_research_desk_power_init(
	CraftPowerDeviceInterface *iface
){
	iface->get_ports = desk_ports;
	iface->want = desk_want;
	iface->settle = desk_settle;
}

/* the samples are all in its slots */
static gboolean
has_samples(
	CraftInventory          *inv,
	const CraftResearchNode *n
){
	guint i;
	guint k;

	for (i = 0; i < n->n_samples; i++)
	{
		guint have = 0;

		for (k = 0; k < DESK_SLOTS; k++)
			if (craft_research_sample_takes(&n->samples[i], craft_inventory_get(inv, k)->item))
				have += craft_inventory_get(inv, k)->count;
		if (have < n->samples[i].count)
			return FALSE;
	}
	return TRUE;
}

static void
take_samples(
	CraftInventory          *inv,
	const CraftResearchNode *n
){
	guint i;
	guint k;

	for (i = 0; i < n->n_samples; i++)
	{
		guint need = n->samples[i].count;

		for (k = 0; k < DESK_SLOTS && need > 0; k++)
		{
			CraftItemStack st = *craft_inventory_get(inv, k);
			guint take;

			if (craft_item_stack_is_empty(&st) || !craft_research_sample_takes(&n->samples[i], st.item))
				continue;
			take = MIN(need, (guint)st.count);
			st.count = (guint16)(st.count - take);
			need -= take;
			craft_inventory_set(inv, k, st.count > 0 ? &st : NULL);
		}
	}
}

/* a node may be started: the owner has not got it, and has what it needs */
static gboolean
startable(
	CraftServer             *server,
	const gchar             *owner,
	const CraftResearchNode *n
){
	g_autofree guint8 *done = NULL;

	if (owner == NULL || n == NULL)
		return FALSE;
	done = craft_progression_done(server, owner);
	return craft_research_node_available(n, done);
}

static void
craft_research_desk_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftResearchDesk *self = CRAFT_RESEARCH_DESK(entity);
	CraftServer *server = ctx->server;
	const CraftResearchNode *n = (self->node >= 0 && server->research != NULL)
	                             ? craft_research_table_get(server->research, (guint)self->node) : NULL;
	CraftInventory *inv = craft_block_entity_get_inventory(entity);
	gboolean was = self->working;
	gboolean on = powered("research_desk", &self->power) && craft_block_entity_get_enabled(entity);

	memset(&self->power, 0, sizeof(self->power));
	self->working = FALSE;
	self->power_seen = on;
	if (n == NULL)
		goto done;
	/* researched meanwhile (by a teammate): stop, samples back where unspent */
	if (craft_progression_has(server, craft_block_entity_get_owner(entity), n->index))
	{
		self->node = -1;
		self->consumed = FALSE;
		self->progress = 0.0;
		craft_block_entity_changed(entity);
		goto done;
	}
	/* (0.97) early things are worked out by hand; it takes longer */
	if (!on && !(n->by_hand && craft_block_entity_get_enabled(entity)))
		goto done;
	/* 1. the samples lie in it as long as it works, and are used up at the end
	 * (0.105): whoever broke the desk or pressed Stop lost sixteen ingots.  Out
	 * of it meanwhile, it waits for them where it was */
	if (!self->consumed && !has_samples(inv, n))
		goto done;
	/* 2. the analysis */
	self->working = TRUE;
	self->progress += ctx->dt * (on ? 1.0 : CRAFT_RESEARCH_BY_HAND) * craft_config_get_double(server->config, "server.progression.research_speed") *
	                  (1.0 + craft_compute_bonus(server, craft_block_entity_get_owner(entity), "research"));
	if (self->progress >= n->seconds)
	{
		gint x;
		gint y;
		gint z;

		if (!self->consumed)
			take_samples(inv, n);
		craft_block_entity_get_position(entity, &x, &y, &z);
		craft_progression_complete(server, craft_block_entity_get_owner(entity), n->index);
		craft_region_sound(server, ctx->region, "research_done", x + 0.5, y + 1.0, z + 0.5);
		self->node = -1;
		self->consumed = FALSE;
		self->progress = 0.0;
		self->working = FALSE;
		craft_block_entity_changed(entity);
	}
	else if ((guint64)(self->progress * 20.0) % 20 == 0)
		craft_block_entity_changed(entity);
done:
	if (was != self->working)
		craft_block_entity_changed(entity);
}

static gboolean
craft_research_desk_accepts(
	CraftBlockEntity *entity,
	guint             slot,
	guint16           item
){
	(void)entity;
	(void)item;
	return slot < DESK_SLOTS;
}

static void
craft_research_desk_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftResearchDesk *self = CRAFT_RESEARCH_DESK(entity);
	CraftServer *server = craft_server_get_default();
	const gchar *owner = craft_block_entity_get_owner(entity);
	g_autofree guint8 *done = NULL;
	guint i;
	guint buttons = 0;

	g_variant_dict_insert(props, "title", "s", "Research desk");
	if (server == NULL || server->research == NULL || owner == NULL)
	{
		g_variant_dict_insert(props, "text:a desk with no owner researches nothing", "s", "");
		return;
	}
	{
		g_autofree gchar *who = g_strdup_printf("text:research for %s", owner);

		g_variant_dict_insert(props, who, "s", "");
	}
	if (craft_progression_get_mode(server) == CRAFT_PROGRESSION_OFF)
		g_variant_dict_insert(props, "text:progression is off: everything can be made already", "s", "");
	if (self->node >= 0)
	{
		const CraftResearchNode *n = craft_research_table_get(server->research, (guint)self->node);
		g_autofree gchar *line = NULL;

		if (n != NULL)
		{
			gboolean have = self->consumed || has_samples(craft_block_entity_get_inventory(entity), n);

			/* what it waits for, and only that: it asked for samples that lay in it (0.97) */
			line = (have && self->progress > 0.0) ? g_strdup_printf("text:%s: %.0f %%", n->name, 100.0 * self->progress / n->seconds)
			                                      : g_strdup_printf("text:%s: %s", n->name, have ? "its samples are in" : "put in its samples");
			g_variant_dict_insert(props, line, "s", "");
			if (have && !n->by_hand && !self->working)
				g_variant_dict_insert(props, "text:no power: it takes 500 W of AC, 100 to 250 V, by wire from a generator", "s", "");
			else if (n->by_hand && !self->power_seen)
				g_variant_dict_insert(props, "text:by hand; with 500 W of AC twice as fast", "s", "");
			for (i = 0; !have && i < n->n_samples; i++)
			{
				const CraftItemDef *d = craft_item_registry_get(server->items, n->samples[i].item);
				g_autofree gchar *need = g_strdup_printf("text:  %u %s", n->samples[i].count,
				                                         n->samples[i].label != NULL ? n->samples[i].label : d != NULL ? d->name : "?");

				g_variant_dict_insert(props, need, "s", "");
			}
		}
		g_variant_dict_insert(props, "button:90:stop", "s", "Stop");
		return;
	}
	g_variant_dict_insert(props, "text:choose what to research:", "s", "");
	done = craft_progression_done(server, owner);
	for (i = 0; i < craft_research_table_get_count(server->research) && buttons < DESK_BUTTONS_MAX; i++)
	{
		const CraftResearchNode *n = craft_research_table_get(server->research, i);
		g_autofree gchar *key = NULL;

		if (!craft_research_node_available(n, done))
			continue;
		key = g_strdup_printf("button:%02u:node:%s", buttons, n->id);
		g_variant_dict_insert(props, key, "s", n->name);
		buttons++;
	}
	if (buttons == 0)
		g_variant_dict_insert(props, "text:  nothing left to research here", "s", "");
}

static void
start_node(
	CraftResearchDesk *self,
	const gchar       *id
){
	CraftServer *server = craft_server_get_default();
	const CraftResearchNode *n = (server != NULL && server->research != NULL)
	                             ? craft_research_table_lookup(server->research, id) : NULL;

	if (self->node >= 0 || !startable(server, craft_block_entity_get_owner(CRAFT_BLOCK_ENTITY(self)), n))
		return;
	self->node = (gint)n->index;
	self->consumed = FALSE;
	self->progress = 0.0;
	craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
}

static void
craft_research_desk_action(
	CraftBlockEntity *entity,
	const gchar      *id,
	const gchar      *arg
){
	CraftResearchDesk *self = CRAFT_RESEARCH_DESK(entity);

	(void)arg;
	if (g_str_has_prefix(id, "node:"))
		start_node(self, id + 5);
	else if (g_strcmp0(id, "stop") == 0)
	{
		/* (the samples still lie in it) */
		self->node = -1;
		self->consumed = FALSE;
		self->progress = 0.0;
		craft_block_entity_changed(entity);
	}
}

static GVariant *
craft_research_desk_call(
	CraftBlockEntity *entity,
	gpointer          computer,
	const gchar      *method,
	GVariant         *args,
	gboolean         *handled,
	GError          **error
){
	CraftResearchDesk *self = CRAFT_RESEARCH_DESK(entity);
	CraftServer *server = craft_server_get_default();
	const gchar *owner = craft_block_entity_get_owner(entity);
	GVariantBuilder b;
	guint i;

	(void)computer;
	(void)error;
	*handled = TRUE;
	if (server == NULL || server->research == NULL)
		return NULL;
	if (g_strcmp0(method, "list") == 0 || g_strcmp0(method, "researched") == 0)
	{
		g_autofree guint8 *done = craft_progression_done(server, owner);
		gboolean list = g_strcmp0(method, "list") == 0;

		g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
		for (i = 0; owner != NULL && i < craft_research_table_get_count(server->research); i++)
		{
			const CraftResearchNode *n = craft_research_table_get(server->research, i);

			if (list ? craft_research_node_available(n, done) : done[i] != 0)
				g_variant_builder_add(&b, "s", n->id);
		}
		return g_variant_ref_sink(g_variant_builder_end(&b));
	}
	if (g_strcmp0(method, "start") == 0)
	{
		gint was = self->node;

		if (args != NULL && g_variant_is_of_type(args, G_VARIANT_TYPE_STRING))
			start_node(self, g_variant_get_string(args, NULL));
		return g_variant_ref_sink(g_variant_new_boolean(self->node >= 0 && self->node != was));
	}
	if (g_strcmp0(method, "stop") == 0)
	{
		craft_research_desk_action(entity, "stop", NULL);
		return NULL;
	}
	if (g_strcmp0(method, "progress") == 0)
	{
		const CraftResearchNode *n = (self->node >= 0) ? craft_research_table_get(server->research, (guint)self->node) : NULL;

		return g_variant_ref_sink(g_variant_new("(sd)", n != NULL ? n->id : "",
		                                        n != NULL ? CLAMP(self->progress / n->seconds, 0.0, 1.0) : 0.0));
	}
	*handled = FALSE;
	return NULL;
}

static guint16
craft_research_desk_block_state(
	CraftBlockEntity *entity
){
	return CRAFT_RESEARCH_DESK(entity)->working ? CRAFT_MACHINE_STATE_RUNNING : 0;
}

static void
craft_research_desk_save(
	CraftBlockEntity *entity,
	GVariantDict     *state
){
	CraftResearchDesk *self = CRAFT_RESEARCH_DESK(entity);
	CraftServer *server = craft_server_get_default();
	const CraftResearchNode *n = (self->node >= 0 && server != NULL && server->research != NULL)
	                             ? craft_research_table_get(server->research, (guint)self->node) : NULL;

	CRAFT_BLOCK_ENTITY_CLASS(craft_research_desk_parent_class)->save(entity, state);
	if (n != NULL)
	{
		g_variant_dict_insert(state, "node", "s", n->id);
		g_variant_dict_insert(state, "consumed", "b", self->consumed);
		g_variant_dict_insert(state, "progress", "d", self->progress);
	}
}

static void
craft_research_desk_load(
	CraftBlockEntity *entity,
	GVariant         *state
){
	CraftResearchDesk *self = CRAFT_RESEARCH_DESK(entity);
	CraftServer *server = craft_server_get_default();
	const gchar *id = NULL;

	CRAFT_BLOCK_ENTITY_CLASS(craft_research_desk_parent_class)->load(entity, state);
	if (server != NULL && server->research != NULL && g_variant_lookup(state, "node", "&s", &id))
	{
		const CraftResearchNode *n = craft_research_table_lookup(server->research, id);
		gdouble progress = 0.0;

		if (n != NULL)
		{
			self->node = (gint)n->index;
			g_variant_lookup(state, "consumed", "b", &self->consumed);
			g_variant_lookup(state, "progress", "d", &progress);
			self->progress = isfinite(progress) ? CLAMP(progress, 0.0, n->seconds) : 0.0;
		}
	}
}

static void
craft_research_desk_class_init(
	CraftResearchDeskClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	be->kind = "research_desk";
	be->tick = craft_research_desk_tick;
	be->accepts = craft_research_desk_accepts;
	be->describe = craft_research_desk_describe;
	be->action = craft_research_desk_action;
	be->call = craft_research_desk_call;
	be->block_state = craft_research_desk_block_state;
	be->save = craft_research_desk_save;
	be->load = craft_research_desk_load;
}

static void
craft_research_desk_init(
	CraftResearchDesk *self
){
	self->node = -1;
}

/**
 * craft_research_desk_new:
 * @items: the item registry
 *
 * Returns: (transfer full): a research desk's block entity
 */
CraftBlockEntity *
craft_research_desk_new(
	CraftItemRegistry *items
){
	CraftResearchDesk *self = g_object_new(CRAFT_TYPE_RESEARCH_DESK, NULL);

	craft_block_entity_set_inventory(CRAFT_BLOCK_ENTITY(self), craft_inventory_new(DESK_SLOTS, items));
	return CRAFT_BLOCK_ENTITY(self);
}

/* ── the launch pad ──────────────────────────────────────────────────── */

struct _CraftLaunchPad
{
	CraftBlockEntity  parent_instance;

	guint             kerosene;   /* mB */
	guint             oxygen;     /* mB */
	guint             countdown;  /* ticks left, 0: not counting */
	CraftPowerFlow    power;
	gchar            *problem;    /* (owned) (nullable) why it cannot go now */
	gboolean          lone;       /* it is no middle of nine (0.97) */
	gchar            *by;         /* (owned) (nullable) who pressed its button last (0.89) */
};

static void craft_launch_pad_power_init (CraftPowerDeviceInterface *iface);
static void craft_launch_pad_fluid_init (CraftFluidHandlerInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftLaunchPad, craft_launch_pad, CRAFT_TYPE_BLOCK_ENTITY,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_POWER_DEVICE, craft_launch_pad_power_init)
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_FLUID_HANDLER, craft_launch_pad_fluid_init))

static guint
pad_ports(
	CraftPowerDevice *dev,
	CraftPowerPort   *ports
){
	(void)dev;
	return load_ports("launch_pad", ports);
}

static gdouble
pad_want(
	CraftPowerDevice *dev,
	guint             port,
	gdouble           dt
){
	const CraftPowerSpec *spec = spec_for("launch_pad");

	(void)port;
	(void)dt;
	/* only a pad counting down draws: the eight around it (pad blocks
	 * too, and joined to it) idle at nothing */
	return (spec != NULL && CRAFT_LAUNCH_PAD(dev)->countdown > 0 && craft_block_entity_get_enabled(CRAFT_BLOCK_ENTITY(dev)))
	       ? spec->watts : 0.0;
}

static void
pad_settle(
	CraftPowerDevice     *dev,
	guint                 port,
	const CraftPowerFlow *flow,
	gdouble               dt
){
	(void)port;
	(void)dt;
	CRAFT_LAUNCH_PAD(dev)->power = *flow;
}

static void
craft_launch_pad_power_init(
	CraftPowerDeviceInterface *iface
){
	iface->get_ports = pad_ports;
	iface->want = pad_want;
	iface->settle = pad_settle;
}

static guint
pad_fill(
	CraftFluidHandler *h,
	const gchar       *fluid,
	guint              amount,
	gboolean           simulate
){
	CraftLaunchPad *self = CRAFT_LAUNCH_PAD(h);
	guint *tank = (g_strcmp0(fluid, "kerosene") == 0) ? &self->kerosene
	              : (g_strcmp0(fluid, "liquid_oxygen") == 0) ? &self->oxygen : NULL;
	guint took;

	if (tank == NULL || self->countdown > 0)
		return 0;
	took = MIN(amount, PAD_TANK - MIN(*tank, (guint)PAD_TANK));
	if (!simulate)
		*tank += took;
	return took;
}

static gboolean
pad_is_storage(
	CraftFluidHandler *h
){
	(void)h;
	return FALSE;
}

static void
craft_launch_pad_fluid_init(
	CraftFluidHandlerInterface *iface
){
	iface->fill = pad_fill;
	iface->is_storage = pad_is_storage;
}

static const gchar *
slot_item(
	CraftLaunchPad *self,
	guint           slot,
	guint          *count
){
	CraftServer *server = craft_server_get_default();
	const CraftItemStack *st = craft_inventory_get(craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self)), slot);
	const CraftItemDef *d = (server != NULL && !craft_item_stack_is_empty(st)) ? craft_item_registry_get(server->items, st->item) : NULL;

	if (count != NULL)
		*count = (d != NULL) ? st->count : 0;
	return (d != NULL) ? d->name : NULL;
}

/* whether a cell is the middle of 3 x 3 pad blocks */
static gboolean
middle_at(
	CraftServer     *server,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint16 pad = lrg_voxel_block_registry_lookup(server->registry, "launch_pad");
	gint i;
	gint k;

	for (i = -1; i <= 1; i++)
		for (k = -1; k <= 1; k++)
			if (!lrg_voxel_world_has_chunk(region->world, (x + i) >> CRAFT_CHUNK_SHIFT, y >> CRAFT_CHUNK_SHIFT,
			                               (z + k) >> CRAFT_CHUNK_SHIFT) ||
			    lrg_voxel_world_get_voxel(region->world, x + i, y, z + k) != pad)
				return FALSE;
	return TRUE;
}

/* the 3 x 3 of pad blocks round it */
static gboolean
pad_whole(
	CraftLaunchPad  *self,
	CraftEntityTick *ctx
){
	gint x;
	gint y;
	gint z;

	craft_block_entity_get_position(CRAFT_BLOCK_ENTITY(self), &x, &y, &z);
	return middle_at(ctx->server, ctx->region, x, y, z);
}

/**
 * craft_launch_pad_middle: (skip)
 * @self: the server
 * @region: the region
 * @x: (inout): block X of what is used
 * @y: block Y
 * @z: (inout): block Z
 *
 * Any of a pad's nine blocks is the pad (0.97): it is the middle one that is
 * opened.  One at the side took a whole rocket and its fuel, said nothing,
 * and could not launch it.
 */
void
craft_launch_pad_middle(
	CraftServer     *self,
	CraftTickRegion *region,
	gint            *x,
	gint             y,
	gint            *z
){
	gint far;
	gint i;
	gint k;

	if (lrg_voxel_world_get_voxel(region->world, *x, y, *z) != lrg_voxel_block_registry_lookup(self->registry, "launch_pad") ||
	    middle_at(self, region, *x, y, *z))
		return;
	/* (straight beside it before across the corner: between two pads the nearer) */
	for (far = 1; far <= 2; far++)
		for (i = -1; i <= 1; i++)
			for (k = -1; k <= 1; k++)
				if (ABS(i) + ABS(k) == far && middle_at(self, region, *x + i, y, *z + k))
				{
					*x += i;
					*z += k;
					return;
				}
}

/* what a rocket can take up */
static gboolean
is_payload(
	const gchar *item
){
	return g_strcmp0(item, "satellite") == 0 || g_strcmp0(item, "relay_satellite") == 0 || g_strcmp0(item, "crew_capsule") == 0;
}

/* what is missing, or NULL: ready (the pad's shape is checked at launch) */
static const gchar *
missing(
	CraftLaunchPad *self
){
	guint n = 0;

	if (g_strcmp0(slot_item(self, PAD_ENGINE, NULL), "rocket_engine") != 0)
		return "a rocket engine";
	if (g_strcmp0(slot_item(self, PAD_HULL, &n), "rocket_hull") != 0 || n < PAD_HULLS)
		return "three rocket hull sections";
	if (g_strcmp0(slot_item(self, PAD_GUIDANCE, NULL), "guidance_unit") != 0)
		return "a guidance unit";
	if (!is_payload(slot_item(self, PAD_PAYLOAD, NULL)))
		return "a payload: a satellite, a relay satellite or a crew capsule";
	if (self->kerosene < PAD_TANK)
		return "kerosene (16000 mB)";
	if (self->oxygen < PAD_TANK)
		return "liquid oxygen (16000 mB)";
	return NULL;
}

/* empties a fuel canister from its fuel slot into a tank */
static void
take_canister(
	CraftLaunchPad *self,
	CraftServer    *server
){
	CraftInventory *inv = craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self));
	const gchar *name = slot_item(self, PAD_FUEL_IN, NULL);
	guint *tank = (g_strcmp0(name, "kerosene_canister") == 0) ? &self->kerosene
	              : (g_strcmp0(name, "liquid_oxygen_canister") == 0) ? &self->oxygen : NULL;
	const CraftItemStack *out = craft_inventory_get(inv, PAD_FUEL_OUT);
	guint16 empty = craft_item_registry_lookup(server->items, "canister");
	CraftItemStack in;

	if (tank == NULL || *tank + CANISTER_MB > PAD_TANK || empty == CRAFT_ITEM_NONE ||
	    (!craft_item_stack_is_empty(out) && (out->item != empty || out->count >= 16)))
		return;
	in = *craft_inventory_get(inv, PAD_FUEL_IN);
	in.count--;
	craft_inventory_set(inv, PAD_FUEL_IN, in.count > 0 ? &in : NULL);
	{
		CraftItemStack back = { 0, 1, 0, 0 };

		back.item = empty;
		back.count = (guint16)(craft_item_stack_is_empty(out) ? 1 : out->count + 1);
		craft_inventory_set(inv, PAD_FUEL_OUT, &back);
	}
	*tank += CANISTER_MB;
	craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
}

static void
set_problem(
	CraftLaunchPad *self,
	const gchar    *why
){
	if (g_strcmp0(self->problem, why) == 0)
		return;
	g_free(self->problem);
	self->problem = g_strdup(why);
	craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
}

/* starts the countdown, or says why not */
static gboolean
pad_start(
	CraftLaunchPad *self,
	const gchar   **why
){
	const gchar *m = missing(self);

	if (self->countdown > 0)
	{
		*why = "already counting down";
		return FALSE;
	}
	if (m != NULL)
	{
		*why = m;
		return FALSE;
	}
	self->countdown = COUNTDOWN_TICKS;
	craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
	return TRUE;
}

/*
 * tell_launch:
 *
 * What there is to watch at a lift-off (0.89): for the crew their own rocket
 * from outside, while it carries them; for whoever launched it, and their
 * party, the launch.  The pad's window is closed for them: there is nothing in
 * it any more, and it would hide the rocket.
 */
static void
tell_launch(
	CraftLaunchPad  *self,
	CraftEntityTick *ctx,
	guint            rocket
){
	CraftServer *server = ctx->server;
	gint p[3];
	gdouble at[3];
	guint i;

	craft_block_entity_get_position(CRAFT_BLOCK_ENTITY(self), &p[0], &p[1], &p[2]);
	at[0] = p[0] + 0.5;
	at[1] = p[1];
	at[2] = p[2] + 0.5;
	for (i = 0; i < ctx->region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(ctx->region->sessions, i);

		if (!s->container_open || s->container_vehicle != 0 || memcmp(s->container, p, sizeof(p)) != 0 || !s->watches)
			continue;
		/* what is on the cursor goes back into the pockets first */
		craft_player_return_grid(server, ctx->region, s);
		s->container_open = FALSE;
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CONTAINER, "(sa(qqqu)@a{sv})", "", NULL,
		                                              g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0)));
	}
	for (i = 0; i < ctx->region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(ctx->region->sessions, i);

		if (s->crew_wait > 0)
			(void)craft_cutscenes_send(server, ctx->region, s, "crew_launch", rocket, at, NAN, CREW_WAIT_SECONDS);
	}
	(void)craft_cutscenes_tell(server, ctx->region, "rocket_launch", rocket, at, NAN, craft_block_entity_get_owner(CRAFT_BLOCK_ENTITY(self)),
	                           self->by);
}

static void
craft_launch_pad_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftLaunchPad *self = CRAFT_LAUNCH_PAD(entity);
	gboolean on = powered("launch_pad", &self->power);
	gint x;
	gint y;
	gint z;

	memset(&self->power, 0, sizeof(self->power));
	take_canister(self, ctx->server);
	if (ctx->region->ticks % 20 == 0)
	{
		gboolean lone = !pad_whole(self, ctx);

		if (lone != self->lone)
			craft_block_entity_changed(entity);
		self->lone = lone;
	}
	if (self->countdown == 0)
		return;
	craft_block_entity_get_position(entity, &x, &y, &z);
	/* the countdown holds without power, or with the pad broken */
	if (!on || !pad_whole(self, ctx))
	{
		set_problem(self, !on ? "hold: no power" : "hold: the pad must be a 3 x 3 square of launch pad blocks");
		return;
	}
	set_problem(self, NULL);
	if (self->countdown == COUNTDOWN_TICKS)
		craft_region_sound(ctx->server, ctx->region, "countdown", x + 0.5, y + 1.0, z + 0.5);
	if (--self->countdown > 0)
	{
		if (self->countdown % 20 == 0)
			craft_block_entity_changed(entity);
		return;
	}
	/* lift-off: the parts and the fuel become the rocket */
	{
		CraftInventory *inv = craft_block_entity_get_inventory(entity);
		gboolean crewed = (g_strcmp0(slot_item(self, PAD_PAYLOAD, NULL), "crew_capsule") == 0);
		g_autoptr(CraftEntity) rocket = craft_rocket_new(craft_block_entity_get_owner(entity), crewed ? CRAFT_ROCKET_EMPTY
		                                                 : g_strcmp0(slot_item(self, PAD_PAYLOAD, NULL), "relay_satellite") == 0 ? CRAFT_ROCKET_RELAY : CRAFT_ROCKET_SATELLITE);
		CraftItemStack hull = *craft_inventory_get(inv, PAD_HULL);

		if (missing(self) != NULL)
		{
			set_problem(self, "scrubbed: something was taken out");
			return;
		}
		/* (0.52) a crew capsule: the suited players by the pad fly to the Moon */
		if (crewed && craft_space_launch_crew(ctx->server, ctx->region, x, y, z) == 0)
		{
			set_problem(self, "scrubbed: no crew (players in space suits within five blocks of the pad)");
			return;
		}
		craft_inventory_set(inv, PAD_ENGINE, NULL);
		craft_inventory_set(inv, PAD_GUIDANCE, NULL);
		craft_inventory_set(inv, PAD_PAYLOAD, NULL);
		hull.count = (guint16)(hull.count - PAD_HULLS);
		craft_inventory_set(inv, PAD_HULL, hull.count > 0 ? &hull : NULL);
		self->kerosene -= PAD_TANK;
		self->oxygen -= PAD_TANK;
		/* standing on the pad (a quarter block high) */
		craft_entity_set_position(rocket, x + 0.5, y + 0.25, z + 0.5);
		craft_region_spawn(ctx->server, ctx->region, rocket);
		craft_region_sound(ctx->server, ctx->region, "rocket_launch", x + 0.5, y + 2.0, z + 0.5);
		craft_block_entity_changed(entity);
		tell_launch(self, ctx, craft_entity_get_id(rocket));
	}
}

/**
 * craft_launch_pad_set_by: (skip)
 * @self: a launch pad
 * @name: a player at its window
 *
 * Who presses its button takes part in the launch as its owner does (0.89).
 */
void
craft_launch_pad_set_by(
	CraftLaunchPad *self,
	const gchar    *name
){
	g_free(self->by);
	self->by = g_strdup(name);
}

static gboolean
craft_launch_pad_accepts(
	CraftBlockEntity *entity,
	guint             slot,
	guint16           item
){
	CraftServer *server = craft_server_get_default();
	const CraftItemDef *d = (server != NULL) ? craft_item_registry_get(server->items, item) : NULL;
	const gchar *name = (d != NULL) ? d->name : NULL;

	(void)entity;
	switch (slot)
	{
	case PAD_ENGINE:
		return g_strcmp0(name, "rocket_engine") == 0;
	case PAD_HULL:
		return g_strcmp0(name, "rocket_hull") == 0;
	case PAD_GUIDANCE:
		return g_strcmp0(name, "guidance_unit") == 0;
	case PAD_PAYLOAD:
		return is_payload(name);
	case PAD_FUEL_IN:
		return g_strcmp0(name, "kerosene_canister") == 0 || g_strcmp0(name, "liquid_oxygen_canister") == 0;
	default:
		return FALSE;
	}
}

static void
craft_launch_pad_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftLaunchPad *self = CRAFT_LAUNCH_PAD(entity);
	const gchar *m = missing(self);
	g_autofree gchar *fuel = g_strdup_printf("text:kerosene %u / %u mB, liquid oxygen %u / %u mB", self->kerosene, PAD_TANK,
	                                         self->oxygen, PAD_TANK);

	g_variant_dict_insert(props, "title", "s", "Launch pad");
	g_variant_dict_insert(props, "text:engine, 3 hulls, guidance, payload; fuel canisters in, empties out", "s", "");
	g_variant_dict_insert(props, fuel, "s", "");
	if (self->lone)
		g_variant_dict_insert(props, "text:a pad is nine of these, three by three: it does not launch without them", "s", "");
	if (self->countdown > 0)
	{
		g_autofree gchar *t = g_strdup_printf("text:T minus %u", (self->countdown + 19) / 20);

		g_variant_dict_insert(props, t, "s", "");
	}
	else if (m != NULL)
	{
		g_autofree gchar *t = g_strdup_printf("text:needs %s", m);
		CraftInventory *inv = craft_block_entity_get_inventory(entity);
		const gchar *fuel_in = slot_item(self, PAD_FUEL_IN, NULL);
		const CraftItemStack *empty = craft_inventory_get(inv, PAD_FUEL_OUT);
		gboolean kerosene = g_strcmp0(fuel_in, "kerosene_canister") == 0;
		gboolean oxygen = g_strcmp0(fuel_in, "liquid_oxygen_canister") == 0;

		g_variant_dict_insert(props, t, "s", "");
		/* (0.97) sixteen empties fill their slot, and the second fuel waited for nothing one could see */
		if ((kerosene && self->kerosene + CANISTER_MB > PAD_TANK) || (oxygen && self->oxygen + CANISTER_MB > PAD_TANK))
			g_variant_dict_insert(props, kerosene ? "text:the kerosene tank is full: take its canisters out" : "text:the oxygen tank is full: take its canisters out", "s", "");
		else if ((kerosene || oxygen) && !craft_item_stack_is_empty(empty) && empty->count >= 16)
			g_variant_dict_insert(props, "text:the empty canisters are in the way: take them out", "s", "");
	}
	else
		g_variant_dict_insert(props, "button:00:launch", "s", "Launch");
	if (self->problem != NULL)
	{
		g_autofree gchar *t = g_strdup_printf("text:%s", self->problem);

		g_variant_dict_insert(props, t, "s", "");
	}
}

static void
craft_launch_pad_action(
	CraftBlockEntity *entity,
	const gchar      *id,
	const gchar      *arg
){
	const gchar *why = NULL;

	(void)arg;
	if (g_strcmp0(id, "launch") == 0 && !pad_start(CRAFT_LAUNCH_PAD(entity), &why))
		set_problem(CRAFT_LAUNCH_PAD(entity), why);
}

static GVariant *
craft_launch_pad_call(
	CraftBlockEntity *entity,
	gpointer          computer,
	const gchar      *method,
	GVariant         *args,
	gboolean         *handled,
	GError          **error
){
	CraftLaunchPad *self = CRAFT_LAUNCH_PAD(entity);

	(void)computer;
	(void)args;
	(void)error;
	*handled = TRUE;
	if (g_strcmp0(method, "launch") == 0)
	{
		const gchar *why = NULL;

		if (pad_start(self, &why))
			return g_variant_ref_sink(g_variant_new_boolean(TRUE));
		return g_variant_ref_sink(g_variant_new("(bs)", FALSE, why));
	}
	if (g_strcmp0(method, "countdown") == 0)
		return g_variant_ref_sink(g_variant_new_int64((self->countdown + 19) / 20));
	if (g_strcmp0(method, "status") == 0)
	{
		const gchar *m = missing(self);

		return g_variant_ref_sink(g_variant_new("(sxx)", m != NULL ? m : "ready", (gint64)self->kerosene, (gint64)self->oxygen));
	}
	if (g_strcmp0(method, "abort") == 0)
	{
		self->countdown = 0;
		craft_block_entity_changed(entity);
		return NULL;
	}
	*handled = FALSE;
	return NULL;
}

static guint16
craft_launch_pad_block_state(
	CraftBlockEntity *entity
){
	return CRAFT_LAUNCH_PAD(entity)->countdown > 0 ? CRAFT_MACHINE_STATE_RUNNING : 0;
}

static void
craft_launch_pad_save(
	CraftBlockEntity *entity,
	GVariantDict     *state
){
	CraftLaunchPad *self = CRAFT_LAUNCH_PAD(entity);

	CRAFT_BLOCK_ENTITY_CLASS(craft_launch_pad_parent_class)->save(entity, state);
	g_variant_dict_insert(state, "kerosene", "u", self->kerosene);
	g_variant_dict_insert(state, "oxygen", "u", self->oxygen);
}

static void
craft_launch_pad_load(
	CraftBlockEntity *entity,
	GVariant         *state
){
	CraftLaunchPad *self = CRAFT_LAUNCH_PAD(entity);

	CRAFT_BLOCK_ENTITY_CLASS(craft_launch_pad_parent_class)->load(entity, state);
	g_variant_lookup(state, "kerosene", "u", &self->kerosene);
	g_variant_lookup(state, "oxygen", "u", &self->oxygen);
	self->kerosene = MIN(self->kerosene, (guint)PAD_TANK);
	self->oxygen = MIN(self->oxygen, (guint)PAD_TANK);
}

static void
craft_launch_pad_finalize(
	GObject *object
){
	g_free(CRAFT_LAUNCH_PAD(object)->problem);
	g_free(CRAFT_LAUNCH_PAD(object)->by);
	G_OBJECT_CLASS(craft_launch_pad_parent_class)->finalize(object);
}

static void
craft_launch_pad_class_init(
	CraftLaunchPadClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	G_OBJECT_CLASS(klass)->finalize = craft_launch_pad_finalize;
	be->kind = "launch_pad";
	be->tick = craft_launch_pad_tick;
	be->accepts = craft_launch_pad_accepts;
	be->describe = craft_launch_pad_describe;
	be->action = craft_launch_pad_action;
	be->call = craft_launch_pad_call;
	be->block_state = craft_launch_pad_block_state;
	be->save = craft_launch_pad_save;
	be->load = craft_launch_pad_load;
}

static void
craft_launch_pad_init(
	CraftLaunchPad *self
){
	(void)self;
}

/**
 * craft_launch_pad_new:
 * @items: the item registry
 *
 * Returns: (transfer full): a launch pad's block entity
 */
CraftBlockEntity *
craft_launch_pad_new(
	CraftItemRegistry *items
){
	CraftLaunchPad *self = g_object_new(CRAFT_TYPE_LAUNCH_PAD, NULL);

	craft_block_entity_set_inventory(CRAFT_BLOCK_ENTITY(self), craft_inventory_new(PAD_SLOTS, items));
	return CRAFT_BLOCK_ENTITY(self);
}

/* ── the rocket ──────────────────────────────────────────────────────── */

/*
 * A rocket climbs straight up, faster and faster, through anything (it is
 * past every block within a second or two), and reaches orbit after
 * ROCKET_LIFE ticks or once it is far above the world's top.
 */
struct _CraftRocket
{
	CraftEntity parent_instance;

	gchar      *owner;   /* (owned) (nullable) */
	CraftRocketPayload payload; /* what a pad's carries; a summoned one is empty */
	guint       ticks;
	gdouble     speed;
};

G_DEFINE_FINAL_TYPE(CraftRocket, craft_rocket, CRAFT_TYPE_ENTITY)

static void
craft_rocket_tick(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	CraftRocket *self = CRAFT_ROCKET(entity);
	gdouble pos[3];

	craft_entity_get_position(entity, pos);
	self->ticks++;
	/* a slow, heavy lift-off for the first seconds, then faster and faster */
	self->speed = MIN(self->speed + 1.5 * ctx->dt * (1.0 + self->ticks / 40.0), 120.0);
	pos[1] += self->speed * ctx->dt;
	craft_entity_set_position(entity, pos[0], pos[1], pos[2]);
	craft_entity_set_velocity(entity, 0.0, self->speed, 0.0);
	if (self->ticks >= ROCKET_LIFE || pos[1] > ctx->server->level->max_y + 400)
	{
		/* an empty rocket (summoned) only burns out up there */
		if (self->payload == CRAFT_ROCKET_SATELLITE)
			craft_progression_orbit(ctx->server, self->owner);
		else if (self->payload == CRAFT_ROCKET_RELAY)
			craft_progression_relay(ctx->server, self->owner);
		craft_entity_remove(entity);
	}
}

static void
craft_rocket_hurt(
	CraftEntity     *entity,
	CraftEntityTick *ctx,
	gdouble          amount,
	guint            attacker
){
	/* nothing stops it */
	(void)entity;
	(void)ctx;
	(void)amount;
	(void)attacker;
}

static void
craft_rocket_finalize(
	GObject *object
){
	g_free(CRAFT_ROCKET(object)->owner);
	G_OBJECT_CLASS(craft_rocket_parent_class)->finalize(object);
}

static void
craft_rocket_class_init(
	CraftRocketClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_rocket_finalize;
	CRAFT_ENTITY_CLASS(klass)->kind = "rocket";
	CRAFT_ENTITY_CLASS(klass)->tick = craft_rocket_tick;
	CRAFT_ENTITY_CLASS(klass)->hurt = craft_rocket_hurt;
}

static void
craft_rocket_init(
	CraftRocket *self
){
	craft_entity_set_size(CRAFT_ENTITY(self), 0.8, 8.0);
	craft_entity_set_health(CRAFT_ENTITY(self), 1000.0);
}

/**
 * craft_rocket_new:
 * @owner: (nullable): whose launch it is
 * @payload: what it carries into orbit (a launch pad's rocket);
 *   %CRAFT_ROCKET_EMPTY for one (`/summon rocket`) that counts for nothing
 *
 * Returns: (transfer full): a rocket on its way up
 */
CraftEntity *
craft_rocket_new(
	const gchar        *owner,
	CraftRocketPayload  payload
){
	CraftRocket *self = g_object_new(CRAFT_TYPE_ROCKET, NULL);

	self->owner = g_strdup(owner);
	self->payload = payload;
	return CRAFT_ENTITY(self);
}

/* ── the embers it calls down (0.97) ─────────────────────────────────── */

/*
 * An ember falls on a place that was chosen when it was called.  Clients draw
 * it as a glowing streak and, from its data's `lands`, a ring on the ground
 * there, so one can step out of the way.  Who is within EMBER_WIDE when it
 * lands is burned.  A surge of lava announces itself in the same way.
 */
#define EMBER_SECONDS (1.5)
#define EMBER_FROM    (16.0)   /* blocks above the ground */
#define EMBER_WIDE    (2.2)
#define SURGE_WIDE    (3.6)    /* as far as a block of lava spreads on level ground */
#define EMBER_HURTS   (6.0)

#define CRAFT_TYPE_EMBER (craft_ember_get_type())
G_DECLARE_FINAL_TYPE(CraftEmber, craft_ember, CRAFT, EMBER, CraftEntity)

struct _CraftEmber
{
	CraftEntity parent_instance;

	gdouble  lands[3];
	gdouble  left;      /* seconds */
	guint    by;        /* the Colossus */
	gboolean surge;     /* no ember: lava that comes up there */
};

G_DEFINE_FINAL_TYPE(CraftEmber, craft_ember, CRAFT_TYPE_ENTITY)

static void
craft_ember_tick(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	CraftEmber *self = CRAFT_EMBER(entity);
	guint i;

	self->left -= ctx->dt;
	if (self->left > 0.0)
	{
		craft_entity_set_position(entity, self->lands[0], self->lands[1] + (self->surge ? 0.0 : EMBER_FROM * self->left / EMBER_SECONDS),
		                          self->lands[2]);
		return;
	}
	if (self->surge)
	{
		gint at[3] = { (gint)floor(self->lands[0]), (gint)floor(self->lands[1]), (gint)floor(self->lands[2]) };

		if (ctx->server->fluid.lava != LRG_VOXEL_AIR &&
		    lrg_voxel_world_has_chunk(ctx->region->world, at[0] >> CRAFT_CHUNK_SHIFT, at[1] >> CRAFT_CHUNK_SHIFT, at[2] >> CRAFT_CHUNK_SHIFT) &&
		    lrg_voxel_world_get_voxel(ctx->region->world, at[0], at[1], at[2]) == LRG_VOXEL_AIR)
			craft_fluids_pour(ctx->server, ctx->region, at[0], at[1], at[2], ctx->server->fluid.lava, LRG_VOXEL_FLUID_FULL);
		craft_entity_remove(entity);
		return;
	}
	for (i = 0; i < ctx->region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(ctx->region->sessions, i);

		if (!s->dead && s->mode == CRAFT_GAME_MODE_SURVIVAL && hypot(s->pos[0] - self->lands[0], s->pos[2] - self->lands[2]) < EMBER_WIDE &&
		    fabs(s->pos[1] - self->lands[1]) < 3.0)
			craft_entity_tick_hurt_player_typed(ctx, s->id, EMBER_HURTS, CRAFT_DAMAGE_FIRE, self->by, self->lands);
	}
	craft_region_sound(ctx->server, ctx->region, "arc", self->lands[0], self->lands[1], self->lands[2]);
	craft_entity_remove(entity);
}

/* nothing stops it */
static void
craft_ember_hurt(
	CraftEntity     *entity,
	CraftEntityTick *ctx,
	gdouble          amount,
	guint            attacker
){
	(void)entity;
	(void)ctx;
	(void)amount;
	(void)attacker;
}

static void
craft_ember_describe(
	CraftEntity     *entity,
	GVariantBuilder *extra
){
	CraftEmber *self = CRAFT_EMBER(entity);

	if (self->surge)
		g_variant_builder_add(extra, "{sv}", "surge", g_variant_new_boolean(TRUE));
	g_variant_builder_add(extra, "{sv}", "tracer", g_variant_new_boolean(TRUE));
	g_variant_builder_add(extra, "{sv}", "velocity", g_variant_new("(ddd)", 0.0, self->surge ? 0.0 : -EMBER_FROM / EMBER_SECONDS, 0.0));
	g_variant_builder_add(extra, "{sv}", "lands", g_variant_new("(dddd)", self->lands[0], self->lands[1], self->lands[2],
	                                                             self->surge ? SURGE_WIDE : EMBER_WIDE));
}

static void
craft_ember_class_init(
	CraftEmberClass *klass
){
	CRAFT_ENTITY_CLASS(klass)->kind = "projectile";
	CRAFT_ENTITY_CLASS(klass)->tick = craft_ember_tick;
	CRAFT_ENTITY_CLASS(klass)->hurt = craft_ember_hurt;
	CRAFT_ENTITY_CLASS(klass)->describe = craft_ember_describe;
}

static void
craft_ember_init(
	CraftEmber *self
){
	self->left = EMBER_SECONDS;
	craft_entity_set_size(CRAFT_ENTITY(self), 0.2, 0.2);
}

/**
 * craft_endgame_is_ember: (skip)
 * @entity: an entity
 *
 * Returns: whether it is one of the Colossus's embers, which shots pass
 */
gboolean
craft_endgame_is_ember(
	CraftEntity *entity
){
	return CRAFT_IS_EMBER(entity);
}

/* the height of the ground at a column, looked for a few blocks up and down
 * from @y; %FALSE where there is none (over a pit, inside a hill) */
static gboolean
ground_near(
	CraftServer     *self,
	CraftTickRegion *region,
	gdouble          x,
	gdouble          y,
	gdouble          z,
	gdouble         *out
){
	gint bx = (gint)floor(x);
	gint bz = (gint)floor(z);
	gint top = (gint)floor(y) + 3;
	gint k;

	for (k = 0; k < 8; k++)
	{
		guint16 here = lrg_voxel_world_get_voxel(region->world, bx, top - k, bz);
		guint16 under = lrg_voxel_world_get_voxel(region->world, bx, top - k - 1, bz);

		if (!lrg_voxel_block_registry_is_collidable(self->registry, here) && lrg_voxel_block_registry_is_collidable(self->registry, under))
		{
			*out = top - k;
			return TRUE;
		}
	}
	return FALSE;
}

/* one ember on the ground at (@x, @z); none where there is no ground.  Who
 * stands with their middle over an edge stands on what is beside it */
static void
call_ember(
	CraftServer     *self,
	CraftTickRegion *region,
	guint            by,
	gdouble          x,
	gdouble          y,
	gdouble          z,
	gboolean         surge
){
	static const gdouble feet[5][2] = { { 0.0, 0.0 }, { 0.3, 0.3 }, { -0.3, 0.3 }, { 0.3, -0.3 }, { -0.3, -0.3 } };
	g_autoptr(CraftEntity) ember = NULL;
	guint k;

	for (k = 0; k < 5 && !ground_near(self, region, x + feet[k][0], y, z + feet[k][1], &y); k++)
		;
	if (k == 5)
		return;
	ember = g_object_new(CRAFT_TYPE_EMBER, NULL);
	CRAFT_EMBER(ember)->by = by;
	CRAFT_EMBER(ember)->surge = surge;
	CRAFT_EMBER(ember)->lands[0] = x;
	CRAFT_EMBER(ember)->lands[1] = y;
	CRAFT_EMBER(ember)->lands[2] = z;
	craft_entity_set_position(ember, x, y + (surge ? 0.0 : EMBER_FROM), z);
	craft_region_spawn(self, region, ember);
}

/* ── the Cinder Colossus ─────────────────────────────────────────────── */

/*
 * The boss of the Deep, called at a colossus altar with a cinder effigy.
 * It walks at the nearest player and pounds them (blunt, 14), with a hide
 * cast lead barely scratches (data/combat.yaml), and fights in three
 * phases by its health:
 *
 *   above 2/3  ember rain: every five seconds three embers fall for each
 *              player within 32 blocks, one where they stand and two beside
 *              (CraftEmber): a ring on the ground shows where, a second and a
 *              half before (0.97; they were scorched wherever they went);
 *   above 1/3  lava surges: every eight seconds lava wells up where a player
 *              within 32 blocks stood a second and a half before (a ring too);
 *   below      it calls cinder crawlers, two every ten seconds, at most
 *              six near it.
 *
 * Called at an altar it rises from the ground first (0.89, COLOSSUS_WAKES):
 * until it stands it neither moves nor strikes, and nothing hurts it.
 *
 * Its data carries `boss` (its name) and `hp` (0..1): the clients' boss
 * bar, and `wakes`, the seconds of its rising that are left.  It drops an ember heart (the rocket's turbopump needs one).
 */

#define COLOSSUS_HEALTH  (800.0)
#define COLOSSUS_REACH   (32.0)

struct _CraftCinderColossus
{
	CraftMob parent_instance;

	guint    ticks;
	gdouble  shown;   /* the health last sent */
	gdouble  waking;  /* seconds until it has risen; 0: awake (0.89, not saved) */
	guint    crawlers[16]; /* (0.97) the last it called: they fall with it */
	guint    n_crawlers;
	gboolean called;  /* at an altar (0.97), and which */
	gint     altar[3];
};

G_DEFINE_FINAL_TYPE(CraftCinderColossus, craft_cinder_colossus, CRAFT_TYPE_MOB)

/*
 * the altar's embers (0.97): the altar that woke a Colossus glows (its block's
 * state) until that one has fallen.  Creatures are not kept where nobody is:
 * whoever died and came back found it gone, and the effigy with it.  A glowing
 * altar wakes it again for nothing.
 *
 * It cannot be milked: a Colossus whose altar is not loaded goes back into the
 * rock, so where one falls its altar is there to be put out.
 */
static void
set_embers(
	CraftServer     *self,
	CraftTickRegion *region,
	const gint      *at,
	gboolean         glow
){
	guint16 altar = lrg_voxel_block_registry_lookup(self->registry, "colossus_altar");

	if (lrg_voxel_world_get_voxel(region->world, at[0], at[1], at[2]) != altar)
		return;
	lrg_voxel_world_set_state(region->world, at[0], at[1], at[2], glow ? 1 : 0);
	craft_region_broadcast_block_state(region, at[0], at[1], at[2], altar, glow ? 1 : 0);
}

/* whether its altar is loaded in its region; one called by a command has none */
static gboolean
altar_here(
	CraftCinderColossus *self,
	CraftTickRegion     *region
){
	return !self->called || lrg_voxel_world_get_chunk(region->world, self->altar[0] >> CRAFT_CHUNK_SHIFT, self->altar[1] >> CRAFT_CHUNK_SHIFT,
	                                                  self->altar[2] >> CRAFT_CHUNK_SHIFT) != NULL;
}

static guint
colossus_phase(
	CraftEntity *entity
){
	gdouble f = craft_entity_get_health(entity) / COLOSSUS_HEALTH;

	return (f > 2.0 / 3.0) ? 1 : (f > 1.0 / 3.0) ? 2 : 3;
}

static void
craft_cinder_colossus_tick(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	CraftCinderColossus *self = CRAFT_CINDER_COLOSSUS(entity);
	CraftServer *server = ctx->server;
	guint phase = colossus_phase(entity);
	gdouble pos[3];
	guint i;

	if (!altar_here(self, ctx->region) && !craft_entity_is_removed(entity))
	{
		craft_entity_remove(entity);
		return;
	}
	if (self->waking > 0.0)
	{
		craft_entity_get_position(entity, pos);
		self->waking = MAX(0.0, self->waking - ctx->dt);
		craft_entity_set_velocity(entity, 0.0, 0.0, 0.0);
		craft_entity_physics(entity, ctx, 32.0, 1.0);
		if (self->waking <= 0.0)
			craft_region_sound(server, ctx->region, "colossus", pos[0], pos[1] + 3.0, pos[2]);
		return;
	}
	/* it walks and strikes as any monster */
	CRAFT_ENTITY_CLASS(craft_cinder_colossus_parent_class)->tick(entity, ctx);
	if (craft_entity_is_removed(entity))
		return;
	craft_entity_get_position(entity, pos);
	self->ticks++;
	if (fabs(craft_entity_get_health(entity) - self->shown) >= 1.0)
	{
		self->shown = craft_entity_get_health(entity);
		craft_entity_mark_data_changed(entity);
	}

	/* phase 1: ember rain */
	if (phase == 1 && self->ticks % 100 == 0)
	{
		for (i = 0; i < ctx->region->sessions->len; i++)
		{
			CraftSession *s = g_ptr_array_index(ctx->region->sessions, i);
			gdouble d2 = (s->pos[0] - pos[0]) * (s->pos[0] - pos[0]) + (s->pos[2] - pos[2]) * (s->pos[2] - pos[2]);

			if (s->dead || s->mode != CRAFT_GAME_MODE_SURVIVAL || d2 > COLOSSUS_REACH * COLOSSUS_REACH)
				continue;
			{
				/* one on them, two to either side of where they stand */
				gdouble turn = self->ticks * 0.0247;
				gint k;

				call_ember(server, ctx->region, craft_entity_get_id(entity), s->pos[0], s->pos[1], s->pos[2], FALSE);
				for (k = -1; k <= 1; k += 2)
					call_ember(server, ctx->region, craft_entity_get_id(entity), s->pos[0] + k * 5.0 * cos(turn), s->pos[1],
					           s->pos[2] + k * 5.0 * sin(turn), FALSE);
			}
		}
		craft_region_sound(server, ctx->region, "colossus", pos[0], pos[1] + 3.0, pos[2]);
	}
	/* phase 2: lava wells up beside a player */
	if (phase == 2 && self->ticks % 160 == 0 && server->fluid.lava != LRG_VOXEL_AIR && ctx->region->sessions->len > 0)
	{
		CraftSession *s = g_ptr_array_index(ctx->region->sessions, self->ticks / 160 % ctx->region->sessions->len);
		gdouble d2 = (s->pos[0] - pos[0]) * (s->pos[0] - pos[0]) + (s->pos[2] - pos[2]) * (s->pos[2] - pos[2]);

		if (!s->dead && d2 <= COLOSSUS_REACH * COLOSSUS_REACH)
		{
			call_ember(server, ctx->region, craft_entity_get_id(entity), s->pos[0], s->pos[1], s->pos[2], TRUE);
			craft_region_sound(server, ctx->region, "colossus", pos[0], pos[1] + 3.0, pos[2]);
		}
	}
	/* phase 3: its crawlers */
	if (phase == 3 && self->ticks % 200 == 0)
	{
		guint near = 0;

		for (i = 0; i < ctx->region->entities->len; i++)
		{
			CraftEntity *e = g_ptr_array_index(ctx->region->entities, i);
			gdouble at[3];

			if (!CRAFT_IS_CINDER_CRAWLER(e) || craft_entity_is_removed(e))
				continue;
			craft_entity_get_position(e, at);
			if (fabs(at[0] - pos[0]) < COLOSSUS_REACH && fabs(at[2] - pos[2]) < COLOSSUS_REACH)
				near++;
		}
		for (i = 0; i < 2 && near < 6; i++, near++)
		{
			g_autoptr(CraftEntity) crawler = craft_mob_new(CRAFT_TYPE_CINDER_CRAWLER);

			craft_entity_set_position(crawler, pos[0] + (i == 0 ? 2.0 : -2.0), pos[1], pos[2] + 1.0);
			craft_region_spawn(server, ctx->region, crawler);
			self->crawlers[self->n_crawlers++ % G_N_ELEMENTS(self->crawlers)] = craft_entity_get_id(crawler);
		}
		craft_region_sound(server, ctx->region, "colossus", pos[0], pos[1] + 3.0, pos[2]);
	}
}

/* nothing hurts it while it rises */
static void
craft_cinder_colossus_hurt(
	CraftEntity     *entity,
	CraftEntityTick *ctx,
	gdouble          amount,
	guint            attacker
){
	/* (nor in the moment between its altar's going and its own: it could not
	 * put the altar out) */
	if (CRAFT_CINDER_COLOSSUS(entity)->waking <= 0.0 && altar_here(CRAFT_CINDER_COLOSSUS(entity), ctx->region))
		CRAFT_ENTITY_CLASS(craft_cinder_colossus_parent_class)->hurt(entity, ctx, amount, attacker);
}

static void
craft_cinder_colossus_describe(
	CraftEntity     *entity,
	GVariantBuilder *extra
){
	g_variant_builder_add(extra, "{sv}", "boss", g_variant_new_string("The Cinder Colossus"));
	g_variant_builder_add(extra, "{sv}", "hp", g_variant_new_double(CLAMP(craft_entity_get_health(entity) / COLOSSUS_HEALTH, 0.0, 1.0)));
	if (CRAFT_CINDER_COLOSSUS(entity)->waking > 0.0)
		g_variant_builder_add(extra, "{sv}", "wakes", g_variant_new_double(CRAFT_CINDER_COLOSSUS(entity)->waking));
}

static void
colossus_drop(
	CraftEntity     *entity,
	CraftEntityTick *ctx,
	const gchar     *item,
	guint            count
){
	CraftItemStack st = { 0, 0, 0, 0 };
	gdouble pos[3];

	st.item = craft_item_registry_lookup(craft_entity_tick_get_items(ctx), item);
	st.count = (guint16)count;
	craft_entity_get_position(entity, pos);
	pos[1] += 1.0;
	if (st.item != CRAFT_ITEM_NONE)
		craft_entity_tick_spawn_item(ctx, pos, &st);
}

static void
craft_cinder_colossus_die(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	guint i;

	if (CRAFT_CINDER_COLOSSUS(entity)->called)
		set_embers(ctx->server, ctx->region, CRAFT_CINDER_COLOSSUS(entity)->altar, FALSE);
	/* what it called crumbles with it: who has won is not eaten by what is left */
	for (i = 0; i < ctx->region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(ctx->region->entities, i);
		guint k;

		if (!CRAFT_IS_CINDER_CRAWLER(e) || craft_entity_is_removed(e))
			continue;
		for (k = 0; k < G_N_ELEMENTS(CRAFT_CINDER_COLOSSUS(entity)->crawlers); k++)
			if (CRAFT_CINDER_COLOSSUS(entity)->crawlers[k] == craft_entity_get_id(e))
			{
				craft_entity_remove(e);
				break;
			}
	}
	colossus_drop(entity, ctx, "ember_heart", 1);
	colossus_drop(entity, ctx, "ember_crystal", 8);
	colossus_drop(entity, ctx, "obsidian", 4);
	{
		ChatLine *line = g_new0(ChatLine, 1);

		line->text = g_strdup("The Cinder Colossus has fallen.");
		line->announce = TRUE;
		g_async_queue_push(ctx->server->chat, line);
	}
}

static void
craft_cinder_colossus_class_init(
	CraftCinderColossusClass *klass
){
	CraftMobClass *m = CRAFT_MOB_CLASS(klass);

	CRAFT_ENTITY_CLASS(klass)->kind = "cinder_colossus";
	CRAFT_ENTITY_CLASS(klass)->tick = craft_cinder_colossus_tick;
	CRAFT_ENTITY_CLASS(klass)->hurt = craft_cinder_colossus_hurt;
	CRAFT_ENTITY_CLASS(klass)->describe = craft_cinder_colossus_describe;
	CRAFT_ENTITY_CLASS(klass)->die = craft_cinder_colossus_die;
	m->hostile = TRUE;
	m->speed = 1.4;
	m->attack_damage = 14.0;
	m->attack_type = CRAFT_DAMAGE_BLUNT;
	m->sight = 40.0;
	m->max_health = COLOSSUS_HEALTH;
	/* three blocks wide: it swings from where it stands */
	m->reach = 3.5;
}

static void
craft_cinder_colossus_init(
	CraftCinderColossus *self
){
	craft_entity_set_size(CRAFT_ENTITY(self), 1.2, 5.0);
	craft_entity_set_density(CRAFT_ENTITY(self), 3000.0);
	self->shown = COLOSSUS_HEALTH;
}

#define COLOSSUS_QUIET (64.0)

/**
 * craft_endgame_colossus_near: (skip)
 * @region: a region
 * @pos: (array fixed-size=3): where another creature would appear
 *
 * Returns: whether a Cinder Colossus is awake within 64 blocks: nothing else
 *   comes up there then (0.97)
 */
gboolean
craft_endgame_colossus_near(
	CraftTickRegion *region,
	const gdouble   *pos
){
	guint i;

	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		gdouble at[3];

		if (!CRAFT_IS_CINDER_COLOSSUS(e) || craft_entity_is_removed(e))
			continue;
		craft_entity_get_position(e, at);
		if (hypot(at[0] - pos[0], at[2] - pos[2]) < COLOSSUS_QUIET)
			return TRUE;
	}
	return FALSE;
}

/**
 * craft_endgame_use_altar: (skip)
 * @self: the server
 * @region: the player's region
 * @s: the player
 * @x: block X of the altar
 * @y: block Y
 * @z: block Z
 *
 * A cinder effigy used on a colossus altar in the Deep calls the Cinder
 * Colossus (one at a time near it).  One that has woken it already does so
 * again without, until it has fallen (0.97).
 *
 * Returns: whether the use was the altar's
 */
gboolean
craft_endgame_use_altar(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gint             x,
	gint             y,
	gint             z
){
	const CraftItemStack *held = craft_inventory_get(s->inventory, s->selected);
	const CraftItemDef *def = craft_item_stack_is_empty(held) ? NULL : craft_item_registry_get(self->items, held->item);
	gboolean glows;
	guint i;

	if (lrg_voxel_world_get_voxel(region->world, x, y, z) != lrg_voxel_block_registry_lookup(self->registry, "colossus_altar"))
		return FALSE;
	glows = lrg_voxel_world_get_state(region->world, x, y, z) != 0 && craft_dimension_at(x, z) == CRAFT_DIMENSION_DEEP;
	if (!glows && (def == NULL || g_strcmp0(def->name, "cinder_effigy") != 0))
	{
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "The altar wants a cinder effigy."));
		return TRUE;
	}
	if (craft_dimension_at(x, z) != CRAFT_DIMENSION_DEEP)
	{
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "The altar is cold up here: it wakes only in the Deep."));
		return TRUE;
	}
	for (i = 0; i < region->entities->len; i++)
		if (CRAFT_IS_CINDER_COLOSSUS(g_ptr_array_index(region->entities, i)) &&
		    !craft_entity_is_removed(g_ptr_array_index(region->entities, i)))
		{
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "The Colossus is already awake."));
			return TRUE;
		}
	{
		g_autoptr(CraftEntity) boss = craft_mob_new(CRAFT_TYPE_CINDER_COLOSSUS);
		gdouble at[3] = { x + 0.5, y + 1.0, z + 3.5 };
		gint here[3] = { x, y, z };

		craft_entity_set_position(boss, at[0], at[1], at[2]);
		/* (0.89) it rises, looking at who called it */
		craft_entity_set_yaw(boss, atan2(-(s->pos[0] - at[0]), -(s->pos[2] - at[2])) * 180.0 / G_PI);
		CRAFT_CINDER_COLOSSUS(boss)->waking = COLOSSUS_WAKES;
		CRAFT_CINDER_COLOSSUS(boss)->called = TRUE;
		memcpy(CRAFT_CINDER_COLOSSUS(boss)->altar, here, sizeof(here));
		craft_region_spawn(self, region, boss);
		if (glows)
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "The embers in the altar still glow: it rises again."));
		else
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)",
			                                              "If it kills you: this altar wakes it again without an effigy, until it has fallen."));
		set_embers(self, region, here, TRUE);
		if (!glows && s->mode == CRAFT_GAME_MODE_SURVIVAL)
		{
			CraftItemStack less = *held;

			less.count--;
			craft_inventory_set(s->inventory, s->selected, less.count > 0 ? &less : NULL);
			s->inv_dirty = TRUE;
		}
		craft_region_sound(self, region, "colossus", x + 0.5, y + 2.0, z + 0.5);
		{
			ChatLine *line = g_new0(ChatLine, 1);

			line->text = g_strdup_printf("%s woke the Cinder Colossus!", s->name);
			line->announce = TRUE;
			g_async_queue_push(self->chat, line);
		}
		(void)craft_cutscenes_tell(self, region, "colossus", craft_entity_get_id(boss), at, craft_entity_get_yaw(boss), s->name, NULL);
	}
	return TRUE;
}
