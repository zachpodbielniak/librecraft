/* craft-turret.c - the sentry turret: a gun on a powered mount, by itself or by a computer (0.41)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A sentry turret holds a gun (slot 0) and its rounds (slots 1-4; inserters
 * and pipes can feed them).  It is a power load (data/power.yaml): without
 * power it does nothing.  Powered, it watches 24 blocks around it and fires
 * at the nearest target it can see, at the gun's own rate, with the gun's
 * spread and the rounds' own power; each shot is as loud as the gun.
 *
 * What it shoots at is its mode: "hostile" (monsters: the default), "all"
 * (every mob, not players) or "none" (only when a computer says).  As a
 * peripheral: setTargets(mode), getTargets(), aim(yaw, pitch) and fire()
 * (one shot that way, in any mode), getAmmo() (rounds of the gun's
 * calibre in it).
 */

#define G_LOG_DOMAIN "Librecraft"

#include "librecraft.h"
#include "craft-server-private.h"

#include <math.h>
#include <string.h>

#define TURRET_RANGE  (24.0)
#define TURRET_AMMO   (4)

struct _CraftTurret
{
	CraftBlockEntity  parent_instance;

	CraftItemRegistry *items;    /* (owned) */
	gchar            *mode;      /* (owned) hostile, all or none */
	guint64           ready;     /* region tick it may fire again */
	guint64           last_shot; /* region tick of its last shot (its servo whirs on a new target) */
	gdouble           aim[2];    /* a computer's aim: yaw, pitch (degrees) */
	gboolean          fire_now;  /* a computer asked for one shot */
	CraftPowerFlow    power;
	/* why it does nothing, for its window (0.97): it was silent about it */
	CraftPowerFault   fault;
	gdouble           volts;
	gboolean          starved;   /* less power than it takes */
	gboolean          forbidden; /* a gun is in it, and this server has none */
	gboolean          armed;     /* a gun is in it that fires here */
	gboolean          loaded;    /* and rounds for it */
	gboolean          firing;
};

static void craft_turret_power_init (CraftPowerDeviceInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftTurret, craft_turret, CRAFT_TYPE_BLOCK_ENTITY,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_POWER_DEVICE, craft_turret_power_init))

static const CraftPowerSpec *
turret_spec(void)
{
	CraftPowerTable *table = craft_power_table_get_default();

	return (table != NULL) ? craft_power_table_get_spec(table, "sentry_turret") : NULL;
}

static guint
turret_ports(
	CraftPowerDevice *dev,
	CraftPowerPort   *ports
){
	const CraftPowerSpec *spec = turret_spec();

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

static gdouble
turret_want(
	CraftPowerDevice *dev,
	guint             port,
	gdouble           dt
){
	const CraftPowerSpec *spec = turret_spec();

	(void)port;
	(void)dt;
	return (spec != NULL && craft_block_entity_get_enabled(CRAFT_BLOCK_ENTITY(dev))) ? spec->watts : 0.0;
}

static void
turret_settle(
	CraftPowerDevice     *dev,
	guint                 port,
	const CraftPowerFlow *flow,
	gdouble               dt
){
	(void)port;
	(void)dt;
	CRAFT_TURRET(dev)->power = *flow;
}

static void
craft_turret_power_init(
	CraftPowerDeviceInterface *iface
){
	iface->get_ports = turret_ports;
	iface->want = turret_want;
	iface->settle = turret_settle;
}

/* nothing solid between a and b */
static gboolean
clear_line(
	CraftEntityTick *ctx,
	const gdouble   *a,
	const gdouble   *b
){
	gdouble d = sqrt((b[0] - a[0]) * (b[0] - a[0]) + (b[1] - a[1]) * (b[1] - a[1]) + (b[2] - a[2]) * (b[2] - a[2]));
	gint steps = MAX(1, (gint)ceil(d / 0.4));
	gint i;

	for (i = 1; i < steps; i++)
	{
		gdouble f = (gdouble)i / steps;
		gint c[3] = { (gint)floor(a[0] + (b[0] - a[0]) * f), (gint)floor(a[1] + (b[1] - a[1]) * f),
		              (gint)floor(a[2] + (b[2] - a[2]) * f) };
		guint16 id;

		/* the turret's own block is not in its way */
		if (c[0] == (gint)floor(a[0]) && c[1] == (gint)floor(a[1]) && c[2] == (gint)floor(a[2]))
			continue;
		id = lrg_voxel_world_get_voxel(ctx->region->world, c[0], c[1], c[2]);
		if (id != LRG_VOXEL_AIR && lrg_voxel_block_registry_is_collidable(ctx->server->registry, id))
			return FALSE;
	}
	return TRUE;
}

/* the slot holding a round of @calibre, or -1 */
static gint
round_slot(
	CraftTurret     *self,
	CraftEntityTick *ctx,
	const gchar     *calibre
){
	CraftInventory *inv = craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self));
	guint i;

	for (i = 1; i <= TURRET_AMMO; i++)
	{
		const CraftItemStack *st = craft_inventory_get(inv, i);
		const CraftAmmoSpec *a = craft_item_stack_is_empty(st) ? NULL : craft_combat_table_ammo(ctx->server->combat, st->item);

		if (a != NULL && g_strcmp0(a->calibre, calibre) == 0)
			return (gint)i;
	}
	return -1;
}

static void
craft_turret_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftTurret *self = CRAFT_TURRET(entity);
	CraftInventory *inv = craft_block_entity_get_inventory(entity);
	const CraftItemStack *gun = craft_inventory_get(inv, 0);
	const CraftGunSpec *spec = (ctx->server->combat != NULL && !craft_item_stack_is_empty(gun))
	                           ? craft_combat_table_gun(ctx->server->combat, gun->item) : NULL;
	const CraftPowerSpec *ps = turret_spec();
	gdouble muzzle[3];
	gdouble dir[3] = { 0.0, 0.0, 0.0 };
	gboolean shoot = FALSE;
	gint x;
	gint y;
	gint z;
	gint slot;

	self->firing = FALSE;
	{
		gboolean starved = ps != NULL && self->power.given < ps->watts * 0.9;
		gboolean armed = spec != NULL && spec->magazine > 0 && (ctx->server->firearms || g_strcmp0(spec->calibre, "bolt") == 0);
		gboolean loaded = armed && round_slot(self, ctx, spec->calibre) >= 0;

		if (starved != self->starved || armed != self->armed || loaded != self->loaded || self->fault != self->power.fault)
			craft_block_entity_changed(entity);
		self->forbidden = spec != NULL && spec->magazine > 0 && !armed;
		self->starved = starved;
		self->armed = armed;
		self->loaded = loaded;
		self->fault = self->power.fault;
		self->volts = self->power.voltage;
	}
	/* without power, a gun, or its rounds, or before its rate allows: nothing */
	if ((ps != NULL && self->power.given < ps->watts * 0.9) || spec == NULL || spec->magazine == 0 ||
	    ctx->region->ticks < self->ready || (slot = round_slot(self, ctx, spec->calibre)) < 0 ||
	    (!ctx->server->firearms && g_strcmp0(spec->calibre, "bolt") != 0))
	{
		memset(&self->power, 0, sizeof(self->power));
		return;
	}
	memset(&self->power, 0, sizeof(self->power));
	craft_block_entity_get_position(entity, &x, &y, &z);
	muzzle[0] = x + 0.5;
	muzzle[1] = y + 0.75;
	muzzle[2] = z + 0.5;

	/* 1. a computer's shot, else the nearest target it sees */
	if (self->fire_now)
	{
		gdouble yaw = self->aim[0] * G_PI / 180.0;
		gdouble pitch = self->aim[1] * G_PI / 180.0;

		dir[0] = -sin(yaw) * cos(pitch);
		dir[1] = sin(pitch);
		dir[2] = -cos(yaw) * cos(pitch);
		self->fire_now = FALSE;
		shoot = TRUE;
	}
	else if (g_strcmp0(self->mode, "none") != 0)
	{
		gdouble best = TURRET_RANGE * TURRET_RANGE;
		guint i;

		for (i = 0; i < ctx->region->entities->len; i++)
		{
			CraftEntity *e = g_ptr_array_index(ctx->region->entities, i);
			gdouble at[3];
			gdouble hw;
			gdouble h;
			gdouble d2;

			if (!CRAFT_IS_MOB(e) || craft_entity_is_removed(e) ||
			    (g_strcmp0(self->mode, "all") != 0 && !craft_mob_is_hostile(CRAFT_MOB(e))))
				continue;
			craft_entity_get_position(e, at);
			craft_entity_get_size(e, &hw, &h);
			at[1] += h * 0.6;
			d2 = (at[0] - muzzle[0]) * (at[0] - muzzle[0]) + (at[1] - muzzle[1]) * (at[1] - muzzle[1]) +
			     (at[2] - muzzle[2]) * (at[2] - muzzle[2]);
			if (d2 >= best || !clear_line(ctx, muzzle, at))
				continue;
			best = d2;
			dir[0] = at[0] - muzzle[0];
			dir[1] = at[1] - muzzle[1];
			dir[2] = at[2] - muzzle[2];
			shoot = TRUE;
		}
		if (shoot)
		{
			gdouble n = sqrt(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);

			dir[0] /= n;
			dir[1] /= n;
			dir[2] /= n;
		}
	}
	if (!shoot)
		return;

	/* 2. one round off the stack, fired; the gun's rate; heard */
	{
		CraftItemStack st = *craft_inventory_get(inv, (guint)slot);
		const CraftAmmoSpec *ammo = craft_combat_table_ammo(ctx->server->combat, st.item);
		g_autofree gchar *sound = NULL;
		const CraftItemDef *gdef = craft_item_registry_get(self->items, gun->item);
		guint i;

		gdouble out[3] = { muzzle[0] + dir[0] * 0.75, muzzle[1] + dir[1] * 0.75, muzzle[2] + dir[2] * 0.75 };

		st.count--;
		craft_inventory_set(inv, (guint)slot, st.count > 0 ? &st : NULL);
		/* from the end of its barrel, out of its own block */
		craft_combat_fire(ctx, 0, FALSE, out, dir, ammo, spec->spread, spec->damage_scale);
		self->ready = ctx->region->ticks + spec->fire_ticks;
		self->firing = TRUE;
		sound = g_strdup_printf("shot_%s", gdef != NULL ? gdef->name : "gun");
		for (i = 0; i < ctx->region->sessions->len; i++)
		{
			CraftSession *s = g_ptr_array_index(ctx->region->sessions, i);

			/* after a quiet while, it swings round first */
			if (ctx->region->ticks > self->last_shot + 40)
				craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_SOUND, "(sdddd)", "turret_servo",
				                                              muzzle[0], muzzle[1], muzzle[2], 1.0));
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_SOUND, "(sdddd)", sound, muzzle[0], muzzle[1], muzzle[2], 1.0));
		}
		self->last_shot = ctx->region->ticks;
		craft_ears_shot(ctx->server, ctx->region, gun->item, muzzle, dir, FALSE, FALSE);
		craft_combat_noise(ctx, muzzle, spec->noise);
		craft_train_horde_noise(ctx->server, muzzle, spec->noise);
		craft_block_entity_changed(entity);
	}
}

static gboolean
craft_turret_accepts(
	CraftBlockEntity *entity,
	guint             slot,
	guint16           item
){
	CraftCombatTable *combat = craft_combat_table_get_default();

	(void)entity;
	if (combat == NULL)
		return FALSE;
	if (slot == 0)
		return craft_combat_table_gun(combat, item) != NULL;
	return slot <= TURRET_AMMO && craft_combat_table_ammo(combat, item) != NULL;
}

static void
craft_turret_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftTurret *self = CRAFT_TURRET(entity);
	g_autofree gchar *mode = g_strdup_printf("text:targets: %s", self->mode);

	g_variant_dict_insert(props, "title", "s", "Sentry turret");
	g_variant_dict_insert(props, mode, "s", "");
	if (!craft_block_entity_get_enabled(entity))
		g_variant_dict_insert(props, "text:switched off by a computer", "s", "");
	else if (self->starved && turret_spec() != NULL)
	{
		g_autofree gchar *what = craft_power_trouble(turret_spec(), (self->fault == CRAFT_POWER_FAULT_NONE) ? CRAFT_POWER_FAULT_NO_VOLTAGE : self->fault, self->volts);
		g_autofree gchar *line = g_strdup_printf("text:%s", what);

		g_variant_dict_insert(props, line, "s", "");
	}
	if (self->forbidden)
		g_variant_dict_insert(props, "text:firearms are off on this server: a crossbow works", "s", "");
	else if (!self->armed)
		g_variant_dict_insert(props, "text:it has no gun: one goes in the first slot, its rounds in the others (a bow is none)", "s", "");
	else if (!self->loaded)
		g_variant_dict_insert(props, "text:it has no rounds for its gun", "s", "");
	g_variant_dict_insert(props, "button:0:hostile", "s", g_strcmp0(self->mode, "hostile") == 0 ? "*Hostile" : "Hostile");
	g_variant_dict_insert(props, "button:1:all", "s", g_strcmp0(self->mode, "all") == 0 ? "*All mobs" : "All mobs");
	g_variant_dict_insert(props, "button:2:none", "s", g_strcmp0(self->mode, "none") == 0 ? "*Hold fire" : "Hold fire");
}

static void
set_mode(
	CraftTurret *self,
	const gchar *mode
){
	if (g_strcmp0(mode, "hostile") != 0 && g_strcmp0(mode, "all") != 0 && g_strcmp0(mode, "none") != 0)
		return;
	g_free(self->mode);
	self->mode = g_strdup(mode);
	craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
}

static void
craft_turret_action(
	CraftBlockEntity *entity,
	const gchar      *id,
	const gchar      *arg
){
	(void)arg;
	set_mode(CRAFT_TURRET(entity), id);
}

/* a number argument (the first or second of a tuple or `av`) */
static gdouble
arg_num(
	GVariant *args,
	gsize     n
){
	g_autoptr(GVariant) v = NULL;
	gdouble d = 0.0;

	if (args == NULL)
		return 0.0;
	if (g_variant_is_of_type(args, G_VARIANT_TYPE_TUPLE) || g_variant_is_of_type(args, G_VARIANT_TYPE("av")))
	{
		if (n >= g_variant_n_children(args))
			return 0.0;
		v = g_variant_get_child_value(args, n);
		if (g_variant_is_of_type(v, G_VARIANT_TYPE_VARIANT))
		{
			GVariant *inner = g_variant_get_variant(v);

			g_variant_unref(v);
			v = inner;
		}
	}
	else if (n == 0)
		v = g_variant_ref(args);
	if (v != NULL && g_variant_is_of_type(v, G_VARIANT_TYPE_DOUBLE))
		d = g_variant_get_double(v);
	else if (v != NULL && g_variant_is_of_type(v, G_VARIANT_TYPE_INT64))
		d = (gdouble)g_variant_get_int64(v);
	return isfinite(d) ? d : 0.0;
}

static GVariant *
craft_turret_call(
	CraftBlockEntity *entity,
	gpointer          computer,
	const gchar      *method,
	GVariant         *args,
	gboolean         *handled,
	GError          **error
){
	CraftTurret *self = CRAFT_TURRET(entity);

	(void)computer;
	(void)error;
	*handled = TRUE;
	if (g_strcmp0(method, "setTargets") == 0)
	{
		if (args != NULL && g_variant_is_of_type(args, G_VARIANT_TYPE_STRING))
			set_mode(self, g_variant_get_string(args, NULL));
		return g_variant_ref_sink(g_variant_new_string(self->mode));
	}
	if (g_strcmp0(method, "getTargets") == 0)
		return g_variant_ref_sink(g_variant_new_string(self->mode));
	if (g_strcmp0(method, "aim") == 0)
	{
		self->aim[0] = fmod(arg_num(args, 0), 360.0);
		self->aim[1] = CLAMP(arg_num(args, 1), -89.0, 89.0);
		return NULL;
	}
	if (g_strcmp0(method, "fire") == 0)
	{
		self->fire_now = TRUE;
		return NULL;
	}
	if (g_strcmp0(method, "getAmmo") == 0)
	{
		CraftInventory *inv = craft_block_entity_get_inventory(entity);
		guint n = 0;
		guint i;

		for (i = 1; i <= TURRET_AMMO; i++)
			n += craft_inventory_get(inv, i)->count;
		return g_variant_ref_sink(g_variant_new_int64(n));
	}
	*handled = FALSE;
	return NULL;
}

static guint16
craft_turret_block_state(
	CraftBlockEntity *entity
){
	return CRAFT_TURRET(entity)->firing ? 1 : 0;
}

static void
craft_turret_save(
	CraftBlockEntity *entity,
	GVariantDict     *state
){
	CRAFT_BLOCK_ENTITY_CLASS(craft_turret_parent_class)->save(entity, state);
	g_variant_dict_insert(state, "mode", "s", CRAFT_TURRET(entity)->mode);
}

static void
craft_turret_load(
	CraftBlockEntity *entity,
	GVariant         *state
){
	const gchar *mode = NULL;

	CRAFT_BLOCK_ENTITY_CLASS(craft_turret_parent_class)->load(entity, state);
	if (g_variant_lookup(state, "mode", "&s", &mode))
		set_mode(CRAFT_TURRET(entity), mode);
}

static void
craft_turret_finalize(
	GObject *object
){
	CraftTurret *self = CRAFT_TURRET(object);

	g_free(self->mode);
	g_clear_object(&self->items);
	G_OBJECT_CLASS(craft_turret_parent_class)->finalize(object);
}

static void
craft_turret_class_init(
	CraftTurretClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	G_OBJECT_CLASS(klass)->finalize = craft_turret_finalize;
	be->kind = "sentry_turret";
	be->tick = craft_turret_tick;
	be->accepts = craft_turret_accepts;
	be->describe = craft_turret_describe;
	be->action = craft_turret_action;
	be->call = craft_turret_call;
	be->block_state = craft_turret_block_state;
	be->save = craft_turret_save;
	be->load = craft_turret_load;
}

static void
craft_turret_init(
	CraftTurret *self
){
	self->mode = g_strdup("hostile");
}

/**
 * craft_turret_new:
 * @items: the item registry
 *
 * Returns: (transfer full): a sentry turret's block entity
 */
CraftBlockEntity *
craft_turret_new(
	CraftItemRegistry *items
){
	CraftTurret *self = g_object_new(CRAFT_TYPE_TURRET, NULL);

	self->items = g_object_ref(items);
	craft_block_entity_set_inventory(CRAFT_BLOCK_ENTITY(self), craft_inventory_new(1 + TURRET_AMMO, items));
	return CRAFT_BLOCK_ENTITY(self);
}
