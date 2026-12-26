/* craft-robots.c - robots on the server: putting them down, their panels, docks, remote commands, robots.yaml (0.40)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The robot itself (moving, digging, its API) is craft-robot.c; this is
 * how the server handles robots as things in the world:
 *
 *   put down   using a robot item puts the robot on the block looked at,
 *              facing the way the player looks, owned by the player.  An
 *              item picked up from a robot carries its computer's id (the
 *              stack's data) and its battery (its wear), so it comes back
 *              with its files, mode labels and bindings.
 *   using      the owner (or an operator) using a robot opens its panel:
 *              its computer's window (screen, inventory) with its mode
 *              buttons, start, stop and reboot.  Sneaking, the owner
 *              picks it up: its cargo falls out, the robot goes into the
 *              owner's inventory.
 *   docks      a robot dock is a power load (data/power.yaml) that charges
 *              the robot on its pad, and a peripheral for the
 *              computers next to it: upload a program into the robot,
 *              bind it to a mode, switch modes, start, stop, read its
 *              screen.
 *   remote     any computer (and so a pocket computer) can command a robot
 *              by its id and six-digit pairing code over the radio
 *              (robots.send): deploy a program, change mode, start, stop,
 *              read its screen.  Commands go through the modem queue
 *              (craft-computer-net.c) and reach a robot within the
 *              sender's radio range or its own (128 blocks).
 *   saving     every robot (loaded and parked) goes to robots.yaml; one
 *              whose area unloads is parked and comes back with its area.
 *
 * Threads: put down, used, docks: the region's thread.  Parking, saving,
 * loading and remote commands: the global tick, while regions rest.
 */

#define G_LOG_DOMAIN "Librecraft"

#include "librecraft.h"
#include "craft-server-private.h"

#include <math.h>
#include <string.h>

#define USE_REACH       (5.0)
#define MAX_PARKED      (4096)
#define ROBOT_RADIO     (128)

/* what a robot's computer id is claimed under: never a block's key, nor a pocket computer's */
static gint64
robot_key(
	guint32 id
){
	return G_GINT64_CONSTANT(-1099511627776) - (gint64)id;
}

static void
say(
	CraftSession *s,
	const gchar  *text
){
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", text));
}

/* ── a parked robot ──────────────────────────────────────────────────── */

typedef struct
{
	gchar          *kind;
	guint64         uid;
	gchar          *owner;
	gint            block[3];
	gint            facing;
	gdouble         battery;
	guint           mode;
	guint32         computer;   /* its computer's id */
	gboolean        on;
	gchar           pairing[16];
	GArray         *slots;      /* (element-type CraftItemStack) its whole inventory */
} Parked;

static void
parked_free(
	gpointer data
){
	Parked *p = data;

	g_free(p->kind);
	g_free(p->owner);
	if (p->slots != NULL)
		g_array_unref(p->slots);
	g_free(p);
}

static Parked *
park_record(
	CraftRobot *r
){
	Parked *p = g_new0(Parked, 1);
	CraftInventory *inv = craft_robot_get_inventory(r);
	guint i;

	p->kind = g_strdup(craft_robot_get_spec(r)->name);
	p->uid = craft_robot_get_uid(r);
	p->owner = g_strdup(craft_robot_get_owner(r));
	craft_robot_get_block(r, p->block);
	p->facing = craft_robot_get_facing(r);
	p->battery = craft_robot_get_battery(r);
	p->mode = craft_robot_get_mode(r);
	p->computer = craft_computer_get_id(craft_robot_get_computer(r));
	p->on = craft_computer_is_on(craft_robot_get_computer(r));
	g_strlcpy(p->pairing, craft_robot_get_pairing(r), sizeof(p->pairing));
	p->slots = g_array_new(FALSE, TRUE, sizeof(CraftItemStack));
	for (i = 0; i < craft_inventory_get_size(inv); i++)
		g_array_append_val(p->slots, *craft_inventory_get(inv, i));
	return p;
}

/* sets a robot up in the world: its computer's files and limits, its id claimed */
static void
attach(
	CraftServer *self,
	CraftRobot  *r
){
	g_autofree gchar *rom = g_build_filename(craft_get_data_dir(), "computers", "rom", NULL);
	CraftComputer *c = craft_robot_get_computer(r);

	craft_server_claim_computer_id(self, c, robot_key(craft_computer_get_id(c)));
	craft_robot_attach(r, self->world_dir, rom, &self->computer_limits);
}

static CraftRobot *
unpark(
	CraftServer  *self,
	const Parked *p
){
	const CraftRobotSpec *spec = craft_robot_table_lookup(self->robot_table, p->kind);
	CraftRobot *r;
	CraftInventory *inv;
	guint i;

	if (spec == NULL)
		return NULL;
	r = craft_robot_new(spec, self->items);
	craft_robot_set_uid(r, p->uid);
	craft_robot_set_owner(r, p->owner);
	craft_robot_place(r, p->block, p->facing);
	craft_robot_set_battery(r, p->battery);
	craft_robot_set_pairing(r, p->pairing);
	if (p->computer != 0)
		craft_computer_set_id(craft_robot_get_computer(r), p->computer);
	inv = craft_robot_get_inventory(r);
	for (i = 0; p->slots != NULL && i < p->slots->len && i < craft_inventory_get_size(inv); i++)
	{
		const CraftItemStack *st = &g_array_index(p->slots, CraftItemStack, i);

		if (!craft_item_stack_is_empty(st))
			craft_inventory_set(inv, i, st);
	}
	attach(self, r);
	if (p->mode >= 1 && p->mode <= spec->modes)
		craft_robot_select_mode(r, craft_robot_keeps_modes(r) ? p->mode : 1u);
	if (!p->on)
		craft_robot_stop(r);
	return r;
}

/**
 * craft_robots_init: (skip)
 * @self: the server
 * @error: return location for a #GError
 *
 * Loads data/robots.yaml.
 *
 * Returns: %FALSE when it does not parse
 */
gboolean
craft_robots_init(
	CraftServer  *self,
	GError      **error
){
	self->robot_table = craft_robot_table_load(NULL, error);
	if (self->robot_table == NULL)
		return FALSE;
	self->parked_robots = g_ptr_array_new_with_free_func(parked_free);
	self->robots_per_player = (guint)craft_config_get_int(self->config, "server.robots.max_per_player");
	g_mutex_init(&self->robot_counts_lock);
	self->robot_counts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	return TRUE;
}

/**
 * craft_robots_clear: (skip)
 * @self: the server
 */
void
craft_robots_clear(
	CraftServer *self
){
	g_clear_pointer(&self->parked_robots, g_ptr_array_unref);
	g_clear_object(&self->robot_table);
	if (self->robot_counts != NULL)
	{
		g_clear_pointer(&self->robot_counts, g_hash_table_unref);
		g_mutex_clear(&self->robot_counts_lock);
	}
}

/*
 * Fix: CWE-362 / CWE-416 - counting a player's robots walked every
 * region's entities from a region thread while the others ran.  The global
 * tick counts them (craft_robots_count(), while regions rest) into
 * robot_counts; a put-down reads and bumps that count under its lock.
 */
static gboolean
take_robot_slot(
	CraftServer *self,
	const gchar *owner
){
	guint n;
	gboolean ok;

	g_mutex_lock(&self->robot_counts_lock);
	n = GPOINTER_TO_UINT(g_hash_table_lookup(self->robot_counts, owner));
	ok = (n < self->robots_per_player);
	if (ok)
		g_hash_table_replace(self->robot_counts, g_strdup(owner), GUINT_TO_POINTER(n + 1));
	g_mutex_unlock(&self->robot_counts_lock);
	return ok;
}

/**
 * craft_robots_count: (skip)
 * @self: the server
 *
 * Counts every player's robots, loaded and parked (global tick, regions
 * resting), for the per-player limit.
 */
void
craft_robots_count(
	CraftServer *self
){
	g_autoptr(GHashTable) counts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	guint i;
	guint j;

	for (i = 0; i < self->regions->len; i++)
	{
		CraftTickRegion *r = g_ptr_array_index(self->regions, i);

		for (j = 0; j < r->entities->len; j++)
		{
			CraftEntity *e = g_ptr_array_index(r->entities, j);
			const gchar *owner;

			if (!CRAFT_IS_ROBOT(e) || craft_entity_is_removed(e) || (owner = craft_robot_get_owner(CRAFT_ROBOT(e))) == NULL)
				continue;
			g_hash_table_replace(counts, g_strdup(owner),
			                     GUINT_TO_POINTER(GPOINTER_TO_UINT(g_hash_table_lookup(counts, owner)) + 1));
		}
	}
	for (i = 0; self->parked_robots != NULL && i < self->parked_robots->len; i++)
	{
		const gchar *owner = ((Parked *)g_ptr_array_index(self->parked_robots, i))->owner;

		if (owner != NULL)
			g_hash_table_replace(counts, g_strdup(owner),
			                     GUINT_TO_POINTER(GPOINTER_TO_UINT(g_hash_table_lookup(counts, owner)) + 1));
	}
	g_mutex_lock(&self->robot_counts_lock);
	g_hash_table_unref(self->robot_counts);
	self->robot_counts = g_steal_pointer(&counts);
	g_mutex_unlock(&self->robot_counts_lock);
}

/* ── putting one down ────────────────────────────────────────────────── */

/**
 * craft_robots_use_item: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player using what they hold
 *
 * A robot item puts its robot on the block looked at (see the top).
 *
 * Returns: whether the held item was a robot (used, or refused)
 */
gboolean
craft_robots_use_item(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	const CraftItemStack *held = craft_inventory_get(s->inventory, s->selected);
	const CraftItemDef *def = craft_item_stack_is_empty(held) ? NULL : craft_item_registry_get(self->items, held->item);
	const CraftRobotSpec *spec = (def != NULL) ? craft_robot_table_lookup(self->robot_table, def->name) : NULL;
	gdouble yaw;
	gdouble pitch;
	gdouble eye[3];
	gdouble dir[3];
	gint prev[3] = { G_MININT, 0, 0 };
	gdouble t;

	if (spec == NULL)
		return FALSE;
	if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR)
		return TRUE;
	if (self->robots_per_player > 0 && !s->op && !take_robot_slot(self, s->name))
	{
		say(s, "You have as many robots as this server allows.");
		return TRUE;
	}
	yaw = s->yaw * G_PI / 180.0;
	pitch = s->pitch * G_PI / 180.0;
	eye[0] = s->pos[0];
	eye[1] = s->pos[1] + 1.62;
	eye[2] = s->pos[2];
	dir[0] = -sin(yaw) * cos(pitch);
	dir[1] = sin(pitch);
	dir[2] = -cos(yaw) * cos(pitch);

	/* the cell in front of the first solid block looked at */
	for (t = 0.0; t <= USE_REACH; t += 0.05)
	{
		gint c[3] = { (gint)floor(eye[0] + dir[0] * t), (gint)floor(eye[1] + dir[1] * t), (gint)floor(eye[2] + dir[2] * t) };
		guint16 id;

		if (!lrg_voxel_world_has_chunk(region->world, c[0] >> CRAFT_CHUNK_SHIFT, c[1] >> CRAFT_CHUNK_SHIFT,
		                               c[2] >> CRAFT_CHUNK_SHIFT))
			return TRUE;
		id = lrg_voxel_world_get_voxel(region->world, c[0], c[1], c[2]);
		if (id == LRG_VOXEL_AIR || craft_fluid_is_fluid(self, id) || craft_blocks_is_replaceable(self->registry, id))
		{
			memcpy(prev, c, sizeof(c));
			continue;
		}
		if (prev[0] == G_MININT)
			return TRUE;
		/* Fix: CWE-863 - no robot is set down in a claim its player may not build in */
		if (!craft_claims_check(self, s, prev[0], prev[1], prev[2], CRAFT_CLAIM_ACTION_BUILD))
			return TRUE;
		{
			g_autoptr(CraftRobot) r = craft_robot_new(spec, self->items);
			/* the quarter turn the player looks (yaw 0 north, -90 east, 90 west) */
			gint facing = (4 - (gint)(((lrint(s->yaw / 90.0) % 4) + 4) % 4)) % 4;
			guint i;

			for (i = 0; i < region->entities->len; i++)
			{
				CraftEntity *e = g_ptr_array_index(region->entities, i);
				gint b[3];

				if (!CRAFT_IS_ROBOT(e))
					continue;
				craft_robot_get_block(CRAFT_ROBOT(e), b);
				if ((b[0] == prev[0] && b[1] == prev[1] && b[2] == prev[2]) || craft_robot_moving_to(CRAFT_ROBOT(e), prev))
				{
					say(s, "Another robot is there.");
					return TRUE;
				}
			}
			craft_robot_place(r, prev, facing);
			craft_robot_set_owner(r, s->name);
			/* a robot picked up before: its computer's id and its charge */
			if (held->data != 0)
				craft_computer_set_id(craft_robot_get_computer(r), held->data);
			if (def->durability > 0)
				craft_robot_set_battery(r, spec->battery_wh * (1.0 - (gdouble)MIN(held->damage, def->durability) /
				                                                     (gdouble)def->durability));
			attach(self, r);
			craft_region_spawn(self, region, CRAFT_ENTITY(r));
			if (s->mode == CRAFT_GAME_MODE_SURVIVAL)
			{
				CraftItemStack left = *held;

				left.count--;
				craft_inventory_set(s->inventory, s->selected, left.count > 0 ? &left : NULL);
				s->inv_dirty = TRUE;
			}
		}
		return TRUE;
	}
	return TRUE;
}

/**
 * craft_robots_summon: (skip)
 * @self: the server
 * @region: the region of @block
 * @kind: a robot kind's name
 * @block: (array fixed-size=3): where it stands
 * @facing: 0 north, 1 east, 2 south, 3 west
 * @owner: (nullable): who owns it
 *
 * Puts a new robot down without an item (/summon, tests).
 *
 * Returns: %FALSE for an unknown kind
 */
gboolean
craft_robots_summon(
	CraftServer     *self,
	CraftTickRegion *region,
	const gchar     *kind,
	const gint      *block,
	gint             facing,
	const gchar     *owner
){
	const CraftRobotSpec *spec = craft_robot_table_lookup(self->robot_table, kind);
	g_autoptr(CraftRobot) r = NULL;

	if (spec == NULL)
		return FALSE;
	r = craft_robot_new(spec, self->items);
	craft_robot_place(r, block, facing);
	craft_robot_set_owner(r, owner);
	attach(self, r);
	craft_region_spawn(self, region, CRAFT_ENTITY(r));
	return TRUE;
}

/* ── using one ───────────────────────────────────────────────────────── */

/* the robot with entity id @id in @region, or %NULL */
static CraftRobot *
robot_in(
	CraftTickRegion *region,
	guint            id
){
	CraftEntity *e = craft_region_find_entity(region, id);

	return (e != NULL && CRAFT_IS_ROBOT(e) && !craft_entity_is_removed(e)) ? CRAFT_ROBOT(e) : NULL;
}

/* its owner, an operator, or anyone when it has no owner */
static gboolean
may_use(
	CraftRobot   *r,
	CraftSession *s
){
	const gchar *owner = craft_robot_get_owner(r);

	return s->op || owner == NULL || g_strcmp0(owner, s->name) == 0;
}

/**
 * craft_robots_interact: (skip)
 * @self: the server
 * @region: the player's region
 * @s: the player
 * @id: an entity id
 * @sneak: the player sneaks (picks the robot up)
 *
 * Returns: whether @id is a robot (used, or refused)
 */
gboolean
craft_robots_interact(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	guint            id,
	gboolean         sneak
){
	CraftRobot *r = robot_in(region, id);
	gdouble pos[3];

	if (r == NULL)
		return FALSE;
	if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR)
		return TRUE;
	craft_entity_get_position(CRAFT_ENTITY(r), pos);
	if (fabs(pos[0] - s->pos[0]) > USE_REACH + 1 || fabs(pos[1] - s->pos[1]) > USE_REACH + 1 ||
	    fabs(pos[2] - s->pos[2]) > USE_REACH + 1)
		return TRUE;
	if (!may_use(r, s))
	{
		say(s, "This robot is not yours.");
		return TRUE;
	}

	/* 1. sneaking: picked up, its cargo spilled, its id and charge in the item */
	if (sneak)
	{
		const CraftRobotSpec *spec = craft_robot_get_spec(r);
		CraftInventory *inv = craft_robot_get_inventory(r);
		CraftComputer *c = craft_robot_get_computer(r);
		CraftItemStack item = { 0, 0, 0, 0 };
		const CraftItemDef *def;
		guint i;

		item.item = craft_item_registry_lookup(self->items, spec->name);
		item.count = 1;
		item.data = craft_computer_get_id(c);
		def = craft_item_registry_get(self->items, item.item);
		if (def != NULL && def->durability > 0)
			item.damage = (guint16)lrint((1.0 - craft_robot_get_battery(r) / spec->battery_wh) * def->durability);
		for (i = 0; i < craft_inventory_get_size(inv); i++)
		{
			const CraftItemStack *st = craft_inventory_get(inv, i);

			if (!craft_item_stack_is_empty(st))
				craft_region_spawn_item(self, region, pos, st, NULL);
		}
		craft_inventory_clear(inv);
		craft_robot_stop(r);
		craft_server_release_computer_id(self, c, robot_key(craft_computer_get_id(c)));
		craft_entity_remove(CRAFT_ENTITY(r));
		if (item.item != CRAFT_ITEM_NONE && craft_inventory_add(s->inventory, &item) > 0)
			craft_region_spawn_item(self, region, pos, &item, NULL);
		s->inv_dirty = TRUE;
		return TRUE;
	}

	/* 2. its panel: its computer's window, with the robot's buttons */
	craft_player_return_grid(self, region, s);
	s->container_open = TRUE;
	s->container_vehicle = id;
	s->container[0] = (gint)floor(pos[0]);
	s->container[1] = (gint)floor(pos[1]);
	s->container[2] = (gint)floor(pos[2]);
	craft_player_send_container(self, region, s);
	return TRUE;
}

/**
 * craft_robots_container: (skip)
 * @region: a region
 * @id: an entity id
 *
 * Returns: (transfer none) (nullable): the computer of the robot @id (the
 *   block entity its panel's window is), or %NULL when it is no robot
 */
CraftBlockEntity *
craft_robots_container(
	CraftTickRegion *region,
	guint            id
){
	CraftRobot *r = robot_in(region, id);

	return (r != NULL) ? CRAFT_BLOCK_ENTITY(craft_robot_get_computer(r)) : NULL;
}

/* ── docks ───────────────────────────────────────────────────────────── */

struct _CraftRobotDock
{
	CraftBlockEntity parent_instance;

	gchar           *owner;       /* (owned) (nullable) who set it down: it serves only their robots */
	guint            robot;       /* the entity id of the robot on it (0: none), as of its last tick */
	gboolean         wants;       /* the robot on it is not full */
	CraftPowerFlow   power;       /* what it got last tick */
};

static void craft_robot_dock_power_init (CraftPowerDeviceInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftRobotDock, craft_robot_dock, CRAFT_TYPE_BLOCK_ENTITY,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_POWER_DEVICE, craft_robot_dock_power_init))

static const CraftPowerSpec *
dock_spec(void)
{
	CraftPowerTable *table = craft_power_table_get_default();

	return (table != NULL) ? craft_power_table_get_spec(table, "robot_dock") : NULL;
}

static guint
dock_ports(
	CraftPowerDevice *dev,
	CraftPowerPort   *ports
){
	const CraftPowerSpec *spec = dock_spec();

	(void)dev;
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

/* its watts while a robot on it is not full */
static gdouble
dock_want(
	CraftPowerDevice *dev,
	guint             port,
	gdouble           dt
){
	const CraftPowerSpec *spec = dock_spec();

	(void)port;
	(void)dt;
	return (spec != NULL && CRAFT_ROBOT_DOCK(dev)->wants) ? spec->watts : 0.0;
}

static void
dock_settle(
	CraftPowerDevice     *dev,
	guint                 port,
	const CraftPowerFlow *flow,
	gdouble               dt
){
	(void)port;
	(void)dt;
	CRAFT_ROBOT_DOCK(dev)->power = *flow;
}

static void
craft_robot_dock_power_init(
	CraftPowerDeviceInterface *iface
){
	iface->get_ports = dock_ports;
	iface->want = dock_want;
	iface->settle = dock_settle;
}

/* the robot on the dock's pad, or %NULL */
static CraftRobot *
robot_on(
	CraftRobotDock  *self,
	CraftTickRegion *region
){
	gint at[3];
	guint i;

	/* the robot shares the dock's block: it drove onto the pad */
	craft_block_entity_get_position(CRAFT_BLOCK_ENTITY(self), &at[0], &at[1], &at[2]);
	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		gint b[3];

		if (!CRAFT_IS_ROBOT(e) || craft_entity_is_removed(e))
			continue;
		craft_robot_get_block(CRAFT_ROBOT(e), b);
		if (b[0] == at[0] && b[1] == at[1] && b[2] == at[2])
			return CRAFT_ROBOT(e);
	}
	return NULL;
}

static void
craft_robot_dock_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftRobotDock *self = CRAFT_ROBOT_DOCK(entity);
	CraftRobot *r = robot_on(self, ctx->region);
	gdouble got = self->power.given;

	/* what the network gave last tick goes into the battery (90 % of it) */
	if (r != NULL && got > 0.0)
		craft_robot_charge(r, got * ctx->dt / 3600.0 * 0.9);
	self->robot = (r != NULL) ? craft_entity_get_id(CRAFT_ENTITY(r)) : 0;
	self->wants = (r != NULL && craft_robot_get_battery(r) < craft_robot_get_spec(r)->battery_wh);
	memset(&self->power, 0, sizeof(self->power));
}

static void
craft_robot_dock_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftRobotDock *self = CRAFT_ROBOT_DOCK(entity);

	g_variant_dict_insert(props, self->robot != 0 ? (self->wants ? "text:charging a robot" : "text:a robot, charged")
	                                              : "text:no robot on it", "s", "");
}

static GVariant *
craft_robot_dock_call(
	CraftBlockEntity *entity,
	gpointer          computer,
	const gchar      *method,
	GVariant         *args,
	gboolean         *handled,
	GError          **error
){
	CraftRobotDock *self = CRAFT_ROBOT_DOCK(entity);
	CraftEntityTick *ctx = CRAFT_IS_COMPUTER(computer) ? craft_computer_get_tick(CRAFT_COMPUTER(computer)) : NULL;
	CraftRobot *r = (ctx != NULL) ? robot_on(self, ctx->region) : NULL;

	*handled = TRUE;
	/* Fix: CWE-284 - a dock serves its own owner's robots (or ownerless
	 * ones); someone else's robot on it is as good as absent */
	if (r != NULL && craft_robot_get_owner(r) != NULL && g_strcmp0(craft_robot_get_owner(r), self->owner) != 0)
		r = NULL;
	if (g_strcmp0(method, "getRobot") == 0)
	{
		g_autofree gchar *hex = NULL;

		if (r == NULL)
			return NULL;
		hex = g_strdup_printf("%016" G_GINT64_MODIFIER "x", craft_robot_get_uid(r));
		return g_variant_ref_sink(g_variant_new_string(hex));
	}
	if (g_strcmp0(method, "upload") != 0 && g_strcmp0(method, "bindMode") != 0 && g_strcmp0(method, "setMode") != 0 &&
	    g_strcmp0(method, "start") != 0 && g_strcmp0(method, "stop") != 0 && g_strcmp0(method, "getTerminal") != 0)
	{
		*handled = FALSE;
		return NULL;
	}
	if (r == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no robot on the dock");
		return NULL;
	}
	{
		GVariant *answer = craft_robots_command(r, CRAFT_COMPUTER(computer), method, args, error);

		/* Fix: CWE-441 - a program from a computer that may hold somebody
		 * else's may be one of those (0.87) */
		if (answer != NULL && g_strcmp0(method, "upload") == 0 && craft_server_get_default() != NULL)
			craft_internet_touched(craft_server_get_default(), CRAFT_NET_COMPUTER_ID(craft_computer_get_id(CRAFT_COMPUTER(computer))),
			                       CRAFT_NET_COMPUTER_ID(craft_computer_get_id(craft_robot_get_computer(r))));
		return answer;
	}
}

static void
craft_robot_dock_save(
	CraftBlockEntity *entity,
	GVariantDict     *state
){
	CraftRobotDock *self = CRAFT_ROBOT_DOCK(entity);

	if (self->owner != NULL)
		g_variant_dict_insert(state, "owner", "s", self->owner);
}

static void
craft_robot_dock_load(
	CraftBlockEntity *entity,
	GVariant         *state
){
	CraftRobotDock *self = CRAFT_ROBOT_DOCK(entity);
	const gchar *owner = NULL;

	if (g_variant_lookup(state, "owner", "&s", &owner) && strlen(owner) <= 32 && g_utf8_validate(owner, -1, NULL))
	{
		g_free(self->owner);
		self->owner = g_strdup(owner);
	}
}

static void
craft_robot_dock_finalize(
	GObject *object
){
	g_free(CRAFT_ROBOT_DOCK(object)->owner);
	G_OBJECT_CLASS(craft_robot_dock_parent_class)->finalize(object);
}

/**
 * craft_robot_dock_set_owner:
 * @self: a dock
 * @owner: (nullable): who set it down
 */
void
craft_robot_dock_set_owner(
	CraftRobotDock *self,
	const gchar    *owner
){
	g_return_if_fail(CRAFT_IS_ROBOT_DOCK(self));
	g_free(self->owner);
	self->owner = g_strdup(owner);
}

static void
craft_robot_dock_class_init(
	CraftRobotDockClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	G_OBJECT_CLASS(klass)->finalize = craft_robot_dock_finalize;
	be->save = craft_robot_dock_save;
	be->load = craft_robot_dock_load;
	be->kind = "robot_dock";
	be->tick = craft_robot_dock_tick;
	be->describe = craft_robot_dock_describe;
	be->call = craft_robot_dock_call;
}

static void
craft_robot_dock_init(
	CraftRobotDock *self
){
	(void)self;
}

/**
 * craft_robot_dock_new:
 *
 * Returns: (transfer full): a robot dock's block entity
 */
CraftBlockEntity *
craft_robot_dock_new(void)
{
	return g_object_new(CRAFT_TYPE_ROBOT_DOCK, NULL);
}

/* ── commands: from a dock, or over the radio ────────────────────────── */

/* an argument of a command: the n-th of a tuple or `av`, or the value itself */
static GVariant *
cmd_arg(
	GVariant *args,
	gsize     n
){
	GVariant *v;

	if (args == NULL)
		return NULL;
	if (!g_variant_is_of_type(args, G_VARIANT_TYPE_TUPLE) && !g_variant_is_of_type(args, G_VARIANT_TYPE("av")))
		return (n == 0) ? g_variant_ref(args) : NULL;
	if (n >= g_variant_n_children(args))
		return NULL;
	v = g_variant_get_child_value(args, n);
	if (g_variant_is_of_type(v, G_VARIANT_TYPE_VARIANT))
	{
		GVariant *inner = g_variant_get_variant(v);

		g_variant_unref(v);
		return inner;
	}
	return v;
}

static gchar *
cmd_string(
	GVariant *args,
	gsize     n
){
	g_autoptr(GVariant) v = cmd_arg(args, n);

	return (v != NULL && g_variant_is_of_type(v, G_VARIANT_TYPE_STRING)) ? g_variant_dup_string(v, NULL) : NULL;
}

static gdouble
cmd_number(
	GVariant *args,
	gsize     n
){
	g_autoptr(GVariant) v = cmd_arg(args, n);
	gdouble d = 0.0;

	if (v != NULL && g_variant_is_of_type(v, G_VARIANT_TYPE_DOUBLE))
		d = g_variant_get_double(v);
	else if (v != NULL && g_variant_is_of_type(v, G_VARIANT_TYPE_INT64))
		d = (gdouble)g_variant_get_int64(v);
	/* Fix: CWE-681 - a mode number is small: never a huge double cast to guint */
	return isfinite(d) ? CLAMP(d, 0.0, (gdouble)CRAFT_ROBOT_MAX_MODES + 1.0) : 0.0;
}

/**
 * craft_robots_command: (skip)
 * @r: a robot
 * @from: (nullable): the computer commanding it (its files, for upload);
 *   %NULL for a command that came with its content (a radio deploy)
 * @method: upload (from, to [, mode [, label]]), deploy (content, to [,
 *   mode [, label]]: radio only), bindMode (mode, path [, label]),
 *   setMode (mode), start, stop, getTerminal
 * @args: (nullable): the arguments
 * @error: return location for a #GError
 *
 * What a dock (or a radio command) does to the robot.  The robot's
 * computer's files are written while its region (dock) or every region
 * (radio, on the global tick) is not running it.
 *
 * Returns: (transfer full) (nullable): the answer
 */
GVariant *
craft_robots_command(
	CraftRobot     *r,
	CraftComputer  *from,
	const gchar    *method,
	GVariant       *args,
	GError        **error
){
	CraftComputer *brain = craft_robot_get_computer(r);

	if (g_strcmp0(method, "upload") == 0 || g_strcmp0(method, "deploy") == 0)
	{
		g_autofree gchar *src = cmd_string(args, 0);
		g_autofree gchar *dst = cmd_string(args, 1);
		g_autofree gchar *label = cmd_string(args, 3);
		gdouble mode = cmd_number(args, 2);
		g_autoptr(GBytes) data = NULL;

		if (src == NULL || dst == NULL)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "upload(from, to [, mode [, label]])");
			return NULL;
		}
		/* upload reads the commanding computer's file; deploy brings the content itself */
		if (g_strcmp0(method, "upload") == 0)
		{
			if (from == NULL)
			{
				g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no computer to upload from");
				return NULL;
			}
			data = craft_computer_fs_read(from, src, error);
			if (data == NULL)
				return NULL;
		}
		else
		{
			data = g_bytes_new(src, strlen(src));
		}
		if (!craft_computer_fs_write(brain, dst, g_bytes_get_data(data, NULL), g_bytes_get_size(data), FALSE, error))
			return NULL;
		if (mode >= 1.0)
		{
			craft_robot_set_mode_program(r, (guint)mode, dst);
			if (label != NULL)
				craft_robot_set_mode_label(r, (guint)mode, label);
		}
		return g_variant_ref_sink(g_variant_new_boolean(TRUE));
	}
	if (g_strcmp0(method, "bindMode") == 0)
	{
		gdouble mode = cmd_number(args, 0);
		g_autofree gchar *path = cmd_string(args, 1);
		g_autofree gchar *label = cmd_string(args, 2);

		if (mode < 1.0 || mode > craft_robot_get_spec(r)->modes)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "a mode is 1 to %u", craft_robot_get_spec(r)->modes);
			return NULL;
		}
		craft_robot_set_mode_program(r, (guint)mode, path);
		if (label != NULL)
			craft_robot_set_mode_label(r, (guint)mode, label);
		return g_variant_ref_sink(g_variant_new_boolean(TRUE));
	}
	if (g_strcmp0(method, "setMode") == 0)
		return g_variant_ref_sink(g_variant_new_boolean(craft_robot_select_mode(r, (guint)MAX(0.0, cmd_number(args, 0)))));
	if (g_strcmp0(method, "start") == 0)
	{
		craft_robot_start(r);
		return g_variant_ref_sink(g_variant_new_boolean(TRUE));
	}
	if (g_strcmp0(method, "stop") == 0)
	{
		craft_robot_stop(r);
		return g_variant_ref_sink(g_variant_new_boolean(TRUE));
	}
	if (g_strcmp0(method, "getTerminal") == 0)
	{
		g_autoptr(GVariant) props = g_variant_ref_sink(craft_block_entity_describe(CRAFT_BLOCK_ENTITY(brain)));
		GVariant *term = g_variant_lookup_value(props, "term", G_VARIANT_TYPE("as"));

		return term;
	}
	g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no such command");
	return NULL;
}

/**
 * craft_robots_find: (skip)
 * @self: the server
 * @uid: a robot's lasting id
 *
 * Global tick only (regions rest).
 *
 * Returns: (transfer none) (nullable): the loaded robot with @uid
 */
CraftRobot *
craft_robots_find(
	CraftServer *self,
	guint64      uid
){
	guint i;
	guint j;

	for (i = 0; i < self->regions->len; i++)
	{
		CraftTickRegion *r = g_ptr_array_index(self->regions, i);

		for (j = 0; j < r->entities->len; j++)
		{
			CraftEntity *e = g_ptr_array_index(r->entities, j);

			if (CRAFT_IS_ROBOT(e) && !craft_entity_is_removed(e) && craft_robot_get_uid(CRAFT_ROBOT(e)) == uid)
				return CRAFT_ROBOT(e);
		}
	}
	return NULL;
}

/* ── parking and saving (the global tick) ────────────────────────────── */

/**
 * craft_robots_park: (skip)
 * @self: the server
 * @robot: a robot whose area has no region any more
 *
 * Keeps it (in robots.yaml) until its area is loaded again; its
 * computer's id is let go meanwhile.
 */
void
craft_robots_park(
	CraftServer *self,
	CraftRobot  *robot
){
	CraftComputer *c = craft_robot_get_computer(robot);

	if (self->parked_robots == NULL || self->parked_robots->len >= MAX_PARKED)
	{
		g_warning("robots: %u are parked already, one is lost (its files stay in computers/%08x)", MAX_PARKED,
		          craft_computer_get_id(c));
		craft_server_release_computer_id(self, c, robot_key(craft_computer_get_id(c)));
		return;
	}
	g_ptr_array_add(self->parked_robots, park_record(robot));
	craft_server_release_computer_id(self, c, robot_key(craft_computer_get_id(c)));
	craft_robot_stop(robot);
}

/**
 * craft_robots_unpark: (skip)
 * @self: the server
 *
 * Parked robots whose area a region owns again go back into it.
 */
void
craft_robots_unpark(
	CraftServer *self
){
	guint i;

	for (i = 0; self->parked_robots != NULL && i < self->parked_robots->len;)
	{
		Parked *p = g_ptr_array_index(self->parked_robots, i);
		CraftChunkPos c;
		gint64 skey;
		CraftTickRegion *owner;
		CraftRobot *r;

		craft_chunk_pos_from_block(p->block[0], p->block[1], p->block[2], &c);
		skey = craft_server_section_of_chunk(self, c.x, c.z);
		owner = g_hash_table_lookup(self->section_owner, &skey);
		if (owner == NULL || !lrg_voxel_world_has_chunk(owner->world, c.x, c.y, c.z))
		{
			i++;
			continue;
		}
		r = unpark(self, p);
		if (r != NULL)
		{
			craft_entity_set_id(CRAFT_ENTITY(r), craft_server_next_id(self));
			g_ptr_array_add(owner->entities, r);
		}
		g_ptr_array_remove_index_fast(self->parked_robots, i);
	}
}

static void
append_record(
	CraftServer  *self,
	GString      *text,
	const Parked *p
){
	guint i;

	g_string_append_printf(text, "  - kind: %s\n    uid: %" G_GUINT64_FORMAT "\n", p->kind, p->uid);
	/* a player's name is letters, digits and _ (anything else is not written) */
	if (p->owner != NULL && strspn(p->owner, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.") ==
	    strlen(p->owner))
		g_string_append_printf(text, "    owner: \"%s\"\n", p->owner);
	g_string_append_printf(text, "    block: [%d, %d, %d]\n    facing: %d\n    battery: %.3f\n    mode: %u\n"
	                       "    computer: %u\n    on: %s\n    pairing: \"%s\"\n    slots:\n",
	                       p->block[0], p->block[1], p->block[2], p->facing, p->battery, p->mode, p->computer,
	                       p->on ? "true" : "false", p->pairing);
	for (i = 0; p->slots != NULL && i < p->slots->len; i++)
	{
		const CraftItemStack *st = &g_array_index(p->slots, CraftItemStack, i);
		const CraftItemDef *def = craft_item_stack_is_empty(st) ? NULL : craft_item_registry_get(self->items, st->item);

		if (def != NULL)
			g_string_append_printf(text, "      - [%u, %s, %u, %u, %u]\n", i, def->name, st->count, st->damage, st->data);
	}
}

/**
 * craft_robots_save: (skip)
 * @self: the server
 *
 * Writes robots.yaml: every robot of every region and every parked one,
 * its inventory by item name (global tick).
 */
void
craft_robots_save(
	CraftServer *self
){
	g_autofree gchar *path = NULL;
	g_autoptr(GString) text = NULL;
	g_autoptr(GError) error = NULL;
	guint i;
	guint j;

	if (self->world_dir == NULL || self->parked_robots == NULL)
		return;
	path = g_build_filename(self->world_dir, "robots.yaml", NULL);
	text = g_string_new("# Robots: where each one is, its battery (Wh), mode, computer and inventory.\n"
	                    "# Written by the server.\nrobots:\n");
	for (i = 0; i < self->regions->len; i++)
	{
		CraftTickRegion *r = g_ptr_array_index(self->regions, i);

		for (j = 0; j < r->entities->len; j++)
		{
			CraftEntity *e = g_ptr_array_index(r->entities, j);
			Parked *p;

			if (!CRAFT_IS_ROBOT(e) || craft_entity_is_removed(e))
				continue;
			p = park_record(CRAFT_ROBOT(e));
			append_record(self, text, p);
			parked_free(p);
		}
	}
	for (i = 0; i < self->parked_robots->len; i++)
		append_record(self, text, g_ptr_array_index(self->parked_robots, i));
	if (!g_file_set_contents(path, text->str, (gssize)text->len, &error))
		g_warning("saving %s: %s", path, error->message);
}

static const gchar *
scalar(
	YamlMapping *m,
	const gchar *key
){
	YamlNode *n = yaml_mapping_get_member(m, key);

	return (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_scalar(n) : NULL;
}

static gdouble
number(
	YamlMapping *m,
	const gchar *key,
	gdouble      fallback
){
	const gchar *t = scalar(m, key);
	gchar *end = NULL;
	gdouble v;

	if (t == NULL)
		return fallback;
	v = g_ascii_strtod(t, &end);
	return (end != t && *end == '\0' && isfinite(v)) ? v : fallback;
}

/**
 * craft_robots_load: (skip)
 * @self: the server
 * @error: return location for a #GError
 *
 * Reads robots.yaml into the parked list; each comes out when its area is
 * loaded.  Unknown kinds, positions outside the world and bad slots are
 * dropped; numbers are clamped; items are matched by name.
 *
 * Returns: whether the file (if any) parsed
 */
gboolean
craft_robots_load(
	CraftServer  *self,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(self->world_dir, "robots.yaml", NULL);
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
	       ? yaml_mapping_get_sequence_member(yaml_node_get_mapping(root), "robots") : NULL;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && self->parked_robots->len < MAX_PARKED; i++)
	{
		YamlNode *n = yaml_sequence_get_element(list, i);
		YamlMapping *m = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
		const CraftRobotSpec *spec = (m != NULL) ? craft_robot_table_lookup(self->robot_table, scalar(m, "kind")) : NULL;
		YamlSequence *block = (m != NULL) ? yaml_mapping_get_sequence_member(m, "block") : NULL;
		YamlSequence *slots = (m != NULL) ? yaml_mapping_get_sequence_member(m, "slots") : NULL;
		guint size;
		Parked *p;
		guint k;
		guint64 u;
		const gchar *owner;
		const gchar *pairing;

		if (spec == NULL || block == NULL || yaml_sequence_get_length(block) != 3)
			continue;
		p = g_new0(Parked, 1);
		p->kind = g_strdup(spec->name);
		for (k = 0; k < 3; k++)
			p->block[k] = (gint)CLAMP(yaml_sequence_get_int_element(block, k), -30000000, 30000000);
		if (p->block[1] < self->level->min_y || p->block[1] > self->level->max_y ||
		    !craft_dimension_in_border(self->level->border, p->block[0] + 0.5, p->block[2] + 0.5))
		{
			parked_free(p);
			continue;
		}
		p->uid = (scalar(m, "uid") != NULL && g_ascii_string_to_unsigned(scalar(m, "uid"), 10, 1, G_MAXUINT64, &u, NULL)) ? u : 0;
		owner = scalar(m, "owner");
		/* Fix: CWE-20 - a name is what a player's name may be: short, printable */
		p->owner = (owner != NULL && strlen(owner) <= 32 && g_utf8_validate(owner, -1, NULL)) ? g_strdup(owner) : NULL;
		p->facing = (gint)CLAMP(number(m, "facing", 0), 0, 3);
		p->battery = CLAMP(number(m, "battery", spec->battery_wh), 0.0, spec->battery_wh);
		p->mode = (guint)CLAMP(number(m, "mode", 0), 0, spec->modes);
		p->computer = (guint32)CLAMP(number(m, "computer", 0), 0, G_MAXUINT32);
		p->on = g_strcmp0(scalar(m, "on"), "true") == 0;
		pairing = scalar(m, "pairing");
		g_strlcpy(p->pairing, pairing != NULL ? pairing : "", sizeof(p->pairing));
		size = spec->cargo + 1 + spec->upgrades + 1;
		p->slots = g_array_new(FALSE, TRUE, sizeof(CraftItemStack));
		g_array_set_size(p->slots, size);
		for (k = 0; slots != NULL && k < yaml_sequence_get_length(slots); k++)
		{
			YamlNode *c = yaml_sequence_get_element(slots, k);
			YamlSequence *e = (c != NULL && yaml_node_get_node_type(c) == YAML_NODE_SEQUENCE) ? yaml_node_get_sequence(c) : NULL;
			CraftItemStack st = { 0, 0, 0, 0 };
			gint64 slot;
			gint64 count;
			gint64 damage;
			gint64 data;
			const CraftItemDef *def;

			if (e == NULL || yaml_sequence_get_length(e) != 5)
				continue;
			slot = yaml_sequence_get_int_element(e, 0);
			st.item = craft_item_registry_lookup(self->items, yaml_sequence_get_string_element(e, 1));
			count = yaml_sequence_get_int_element(e, 2);
			damage = yaml_sequence_get_int_element(e, 3);
			data = yaml_sequence_get_int_element(e, 4);
			def = craft_item_registry_get(self->items, st.item);
			/* Fix: CWE-20 - only stacks the game makes: a known item, a count it stacks to */
			if (slot < 0 || slot >= (gint64)size || def == NULL || count <= 0 || count > (gint64)def->max_stack ||
			    damage < 0 || damage > G_MAXUINT16 || data < 0 || data > (gint64)G_MAXUINT32)
				continue;
			st.count = (guint16)count;
			st.damage = (guint16)damage;
			st.data = (guint32)data;
			g_array_index(p->slots, CraftItemStack, slot) = st;
		}
		g_ptr_array_add(self->parked_robots, p);
	}
	return TRUE;
}
