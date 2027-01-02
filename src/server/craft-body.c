/* craft-body.c - bodies (0.55): what a player leaves where they died, in
 * world modes with `death: { rule: body }`
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A body is an entity holding what its player lost (with the grid
 * inventory: everything but the secure container's and the melee weapon;
 * else everything carried and worn), in a cargo box anyone may open (use
 * it) to loot.  It lasts the mode's `body_days` game days, then is gone
 * with whatever is left; an emptied body goes at once.  Its owner sees
 * where their bodies are (BODIES, protocol 25: the HUD points the way).
 *
 * Bodies outlive their area being unloaded: parked like vehicles and
 * animals (by a lasting id), and saved in bodies.yaml with their items
 * (containers keep their store ids: what is in a backpack on a body is in
 * the container store).
 */

#include "craft-server-private.h"

#include <math.h>
#include <string.h>

#define BODY_SLOTS   (128)
#define MAX_PARKED   (4096)
#define LEFT_ALONE   (2400)     /* ticks before anybody but a player touches a player's body: two minutes */
#define PICK_EVERY   (400)      /* and then a stack in so many, however many stand round it */
#define LOOK_EVERY   (20)       /* global ticks between looks whether anything is left of what fell */
#define TELL_EVERY   (100)      /* global ticks between BODIES updates */

struct _CraftBody
{
	CraftEntity       parent_instance;

	guint64           uid;
	gchar            *owner;
	const gchar      *model;      /* (nullable) (interned): who it was drawn as, while the server runs (0.97) */
	guint64           expires;    /* world time (ticks) it is gone at */
	gdouble           yaw;
	guint64           aboard;     /* (0.96) the camper or car it lies in, 0: none */
	guint             car_id;     /* (0.127) that one's entity, for the clients */
	gdouble           at[3];      /* where in it, in its grid */
	gboolean          players;    /* (0.97) a player's: people pick at it slowly */
	guint64           pick_after; /* and not before then (world time) */
	CraftBlockEntity *cargo;      /* (owned) a chest of BODY_SLOTS */
};

G_DEFINE_FINAL_TYPE(CraftBody, craft_body, CRAFT_TYPE_ENTITY)

typedef struct
{
	guint64         uid;
	gchar          *owner;
	gdouble         pos[3];
	gdouble         yaw;
	guint64         aboard;
	gdouble         at[3];
	guint64         expires;
	gboolean        players;
	GArray         *items;   /* CraftItemStack */
} Parked;

static void
parked_free(
	gpointer data
){
	Parked *p = data;

	g_free(p->owner);
	g_clear_pointer(&p->items, g_array_unref);
	g_free(p);
}

static gboolean
cargo_empty(
	CraftBody *self
){
	CraftInventory *inv = craft_block_entity_get_inventory(self->cargo);
	guint i;

	for (i = 0; inv != NULL && i < craft_inventory_get_size(inv); i++)
		if (!craft_item_stack_is_empty(craft_inventory_get(inv, i)))
			return FALSE;
	return TRUE;
}

static void
craft_body_tick(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	CraftBody *self = CRAFT_BODY(entity);

	/* emptied, or rotted away */
	if (cargo_empty(self) || craft_server_get_level_time(ctx->server) >= self->expires)
	{
		craft_entity_remove(entity);
		return;
	}
	/* (0.96) it goes where the car or camper goes that it lies in */
	if (self->aboard != 0)
	{
		CraftVehicle *v = craft_car_room_find(ctx->region, self->aboard);

		if (v != NULL)
		{
			gdouble pos[3];

			if (self->car_id != craft_entity_get_id(CRAFT_ENTITY(v)))
			{
				self->car_id = craft_entity_get_id(CRAFT_ENTITY(v));
				craft_entity_mark_data_changed(entity);
			}
			lrg_voxel_grid_to_world(((CraftCamper *)craft_vehicle_get_camper(v))->grid, self->at, pos);
			if (isfinite(pos[0]) && isfinite(pos[1]) && isfinite(pos[2]))
				craft_entity_set_position(entity, pos[0], pos[1], pos[2]);
		}
	}
	/* bodies lie still: no gravity, no pushing */
	craft_entity_set_velocity(entity, 0.0, 0.0, 0.0);
}

static void
craft_body_hurt(
	CraftEntity     *entity,
	CraftEntityTick *ctx,
	gdouble          amount,
	guint            attacker
){
	/* nothing hurts the dead */
	(void)entity;
	(void)ctx;
	(void)amount;
	(void)attacker;
}

static void
craft_body_describe(
	CraftEntity     *entity,
	GVariantBuilder *extra
){
	CraftBody *self = CRAFT_BODY(entity);

	g_variant_builder_add(extra, "{sv}", "owner", g_variant_new_string(self->owner != NULL ? self->owner : ""));
	g_variant_builder_add(extra, "{sv}", "yaw", g_variant_new_double(self->yaw));
	if (self->model != NULL)
		g_variant_builder_add(extra, "{sv}", "model", g_variant_new_string(self->model));
	g_variant_builder_add(extra, "{sv}", "aboard", g_variant_new("(uddd)", self->car_id, self->at[0], self->at[1], self->at[2]));
}

static void
craft_body_finalize(
	GObject *object
){
	CraftBody *self = CRAFT_BODY(object);

	g_free(self->owner);
	g_clear_object(&self->cargo);
	G_OBJECT_CLASS(craft_body_parent_class)->finalize(object);
}

static void
craft_body_class_init(
	CraftBodyClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_body_finalize;
	CRAFT_ENTITY_CLASS(klass)->kind = "body";
	CRAFT_ENTITY_CLASS(klass)->tick = craft_body_tick;
	CRAFT_ENTITY_CLASS(klass)->hurt = craft_body_hurt;
	CRAFT_ENTITY_CLASS(klass)->describe = craft_body_describe;
}

static void
craft_body_init(
	CraftBody *self
){
	(void)self;
}

/* a body holding @items (stacks; what does not fit is lost: 128 slots is more than anyone carries) */
static CraftBody *
body_new(
	CraftServer  *self,
	guint64       uid,
	const gchar  *owner,
	gdouble       yaw,
	guint64       expires,
	const GArray *items
){
	CraftBody *b = g_object_new(CRAFT_TYPE_BODY, NULL);
	CraftInventory *inv = craft_inventory_new(BODY_SLOTS, self->items);
	guint i;

	while (uid == 0)
		uid = ((guint64)g_random_int() << 32) | (guint64)g_random_int();
	b->uid = uid;
	b->owner = g_strdup(owner);
	b->yaw = yaw;
	b->expires = expires;
	b->cargo = g_object_new(CRAFT_TYPE_CHEST, NULL);
	for (i = 0; items != NULL && i < items->len && i < BODY_SLOTS; i++)
		craft_inventory_set(inv, i, &g_array_index(items, CraftItemStack, i));
	craft_block_entity_set_inventory(b->cargo, inv);
	craft_entity_set_size(CRAFT_ENTITY(b), 0.5, 0.4);
	craft_entity_set_health(CRAFT_ENTITY(b), 1.0);
	return b;
}

/**
 * craft_bodies_init: (skip)
 * @self: the server
 */
void
craft_bodies_init(
	CraftServer *self
){
	self->parked_bodies = g_ptr_array_new_with_free_func(parked_free);
}

/**
 * craft_bodies_free: (skip)
 * @self: the server
 */
void
craft_bodies_free(
	CraftServer *self
){
	g_clear_pointer(&self->parked_bodies, g_ptr_array_unref);
	g_clear_pointer(&self->lying, g_array_unref);
}

/**
 * craft_bodies_ground_under: (skip)
 *
 * Where a body comes to rest (0.96): on what is under the place, for who
 * dies in the air.  Without any ground within
 * 64 blocks it stays where it is.
 */
gdouble
craft_bodies_ground_under(
	CraftServer     *self,
	CraftTickRegion *region,
	const gdouble   *pos
){
	gint x = (gint)floor(pos[0]);
	gint y = (gint)floor(pos[1] + 0.1);
	gint z = (gint)floor(pos[2]);
	gint k;

	for (k = 0; k < 64; k++)
	{
		guint16 id = lrg_voxel_world_get_voxel(region->world, x, y - 1 - k, z);

		if (id != LRG_VOXEL_AIR && lrg_voxel_block_registry_is_collidable(self->registry, id))
			return (k == 0) ? pos[1] : (gdouble)(y - k);
	}
	return pos[1];
}

/**
 * craft_bodies_create: (skip)
 * @self: the server
 * @region: the player's region (its thread)
 * @s: the player, just dead
 * @items: (element-type CraftItemStack): what they lost
 *
 * Lays a body where the player died (nothing when they lost nothing).
 */
void
craft_bodies_create(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	GArray          *items
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);
	gdouble days = (ms != NULL) ? ms->body_days : 3.0;
	g_autoptr(CraftBody) b = NULL;

	if (items == NULL || items->len == 0)
		return;
	b = body_new(self, 0, s->name, s->yaw, craft_server_get_level_time(self) + (guint64)(MAX(days, 0.0) * 24000.0), items);
	b->players = TRUE;
	b->pick_after = craft_server_get_level_time(self) + LEFT_ALONE;
	{
		CraftVehicle *v = craft_mobile_grid_aboard_at(region, s->pos, b->at);

		/* in a car or a camper: on its floor, and along with it */
		if (v != NULL)
		{
			b->aboard = craft_vehicle_get_uid(v);
			craft_entity_set_position(CRAFT_ENTITY(b), s->pos[0], s->pos[1], s->pos[2]);
		}
		else
			craft_entity_set_position(CRAFT_ENTITY(b), s->pos[0], craft_bodies_ground_under(self, region, s->pos), s->pos[2]);
	}
	craft_region_spawn(self, region, CRAFT_ENTITY(b));
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)",
	                                              "Your body lies where you fell, with what you carried. Get back to it before someone else does."));
	g_message("%s left a body at %.0f %.0f %.0f with %u stacks", s->name, s->pos[0], s->pos[1], s->pos[2], items->len);
}

/**
 * craft_bodies_create_at: (skip)
 * @self: the server
 * @region: the region
 * @owner: whose body ("Scav", a faction's label)
 * @model: (nullable): what they were drawn as
 * @pos: (array fixed-size=3): where
 * @yaw: which way it lies
 * @items: (element-type CraftItemStack): what it carries
 *
 * A body that is not a player's (0.57): a person's, with their gear,
 * lasting the mode's body_days like any other.
 */
void
craft_bodies_create_at(
	CraftServer     *self,
	CraftTickRegion *region,
	const gchar     *owner,
	const gchar     *model,
	const gdouble   *pos,
	gdouble          yaw,
	GArray          *items
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);
	gdouble days = (ms != NULL) ? ms->body_days : 3.0;
	g_autoptr(CraftBody) body = NULL;

	if (items == NULL || items->len == 0)
		return;
	body = body_new(self, 0, owner, yaw, craft_server_get_level_time(self) + (guint64)(MAX(days, 0.0) * 24000.0), items);
	body->model = g_intern_string(model);
	craft_entity_set_position(CRAFT_ENTITY(body), pos[0], craft_bodies_ground_under(self, region, pos), pos[2]);
	craft_region_spawn(self, region, CRAFT_ENTITY(body));
}

/**
 * craft_bodies_nearest: (skip)
 * @region: a region
 * @pos: (array fixed-size=3): from where
 * @radius: how far
 *
 * For people: a player's that is to be left alone yet does not count, and
 * does not hide another (0.97).
 *
 * Returns: (transfer none) (nullable): the nearest body with something
 *   left on it, within @radius
 */
CraftEntity *
craft_bodies_nearest(
	CraftTickRegion *region,
	const gdouble   *pos,
	gdouble          radius
){
	guint64 now = craft_server_get_level_time(region->server);
	CraftEntity *best = NULL;
	gdouble best_d = radius * radius;
	guint i;

	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		gdouble at[3];
		gdouble d;

		if (!CRAFT_IS_BODY(e) || craft_entity_is_removed(e) || cargo_empty(CRAFT_BODY(e)) || !craft_body_may_pick(CRAFT_BODY(e), now))
			continue;
		craft_entity_get_position(e, at);
		d = (at[0] - pos[0]) * (at[0] - pos[0]) + (at[1] - pos[1]) * (at[1] - pos[1]) + (at[2] - pos[2]) * (at[2] - pos[2]);
		if (d < best_d)
		{
			best = e;
			best_d = d;
		}
	}
	return best;
}

/**
 * craft_bodies_interact: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player using an entity
 * @id: the entity
 *
 * Opens a body's box (anyone may loot a body).
 *
 * Returns: whether @id was a body
 */
gboolean
craft_bodies_interact(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	guint            id
){
	CraftEntity *e = craft_region_find_entity(region, id);
	gdouble pos[3];

	if (e == NULL || !CRAFT_IS_BODY(e) || s->dead)
		return FALSE;
	craft_entity_get_position(e, pos);
	if (fabs(pos[0] - s->pos[0]) > 6.0 || fabs(pos[1] - s->pos[1]) > 6.0 || fabs(pos[2] - s->pos[2]) > 6.0)
		return TRUE;
	/* what is in a bag they cannot put on is laid out for them (0.97) */
	{
		CraftInventory *inv = craft_block_entity_get_inventory(craft_body_get_cargo(CRAFT_BODY(e)));

		gboolean changed = inv != NULL && craft_grid_inv_lay_out(self, s, inv);

		/* (their own, and nothing of use on it any more: no window, it goes) */
		if (inv != NULL && g_strcmp0(craft_body_get_owner(CRAFT_BODY(e)), s->name) == 0)
			changed |= craft_grid_inv_spare_rig(self, s, inv);
		if (cargo_empty(CRAFT_BODY(e)))
			return TRUE;
		if (changed)
		{
			guint i;

			/* (who has it open too sees it) */
			for (i = 0; i < region->sessions->len; i++)
			{
				CraftSession *o = g_ptr_array_index(region->sessions, i);

				if (o->container_open && o->container_vehicle == id)
					o->container_dirty = TRUE;
			}
		}
	}
	s->container_open = TRUE;
	s->container_vehicle = id;
	s->container[0] = (gint)floor(pos[0]);
	s->container[1] = (gint)floor(pos[1]);
	s->container[2] = (gint)floor(pos[2]);
	craft_player_send_container(self, region, s);
	return TRUE;
}

/**
 * craft_bodies_container: (skip)
 * @region: a region
 * @id: an entity id
 *
 * Returns: (transfer none) (nullable): the body's box, when @id is a body
 */
CraftBlockEntity *
craft_bodies_container(
	CraftTickRegion *region,
	guint            id
){
	CraftEntity *e = craft_region_find_entity(region, id);

	return (e != NULL && CRAFT_IS_BODY(e)) ? CRAFT_BODY(e)->cargo : NULL;
}

/**
 * craft_body_get_owner: (skip)
 * @self: a body
 *
 * Returns: (transfer none): whose it was
 */
const gchar *
craft_body_get_owner(
	CraftBody *self
){
	return self->owner;
}

/**
 * craft_body_may_pick: (skip)
 * @self: a body
 * @now: the world's time
 *
 * Whether somebody who is no player may take a stack off it now (0.97).  A
 * gang emptied a player's body in five seconds, a stack every second and a
 * half each: now it is left alone for two minutes, enough to run back, and
 * then loses a stack every twenty seconds in all.  The dead of the city are
 * anybody's.
 *
 * Returns: whether they may
 */
gboolean
craft_body_may_pick(
	CraftBody *self,
	guint64    now
){
	return !self->players || now >= self->pick_after;
}

/**
 * craft_body_picked: (skip)
 * @self: a body
 * @now: the world's time
 *
 * Somebody who is no player took a stack off it.
 */
void
craft_body_picked(
	CraftBody *self,
	guint64    now
){
	self->pick_after = now + PICK_EVERY;
}

/**
 * craft_body_get_cargo: (skip)
 * @self: a body
 *
 * Returns: (transfer none): its box (scavengers take from it, 0.57)
 */
CraftBlockEntity *
craft_body_get_cargo(
	CraftBody *self
){
	return self->cargo;
}

/* the record of a live body */
static Parked *
park_record(
	CraftBody *b
){
	Parked *p = g_new0(Parked, 1);
	CraftInventory *inv = craft_block_entity_get_inventory(b->cargo);
	guint i;

	p->uid = b->uid;
	p->owner = g_strdup(b->owner);
	craft_entity_get_position(CRAFT_ENTITY(b), p->pos);
	p->yaw = b->yaw;
	p->aboard = b->aboard;
	memcpy(p->at, b->at, sizeof(p->at));
	p->expires = b->expires;
	p->players = b->players;
	p->items = g_array_new(FALSE, TRUE, sizeof(CraftItemStack));
	for (i = 0; inv != NULL && i < craft_inventory_get_size(inv); i++)
		if (!craft_item_stack_is_empty(craft_inventory_get(inv, i)))
			g_array_append_val(p->items, *craft_inventory_get(inv, i));
	return p;
}

/**
 * craft_bodies_park: (skip)
 * @self: the server
 * @body: a body whose area is unloading (the global tick)
 */
void
craft_bodies_park(
	CraftServer *self,
	CraftBody   *body
){
	if (self->parked_bodies == NULL || self->parked_bodies->len >= MAX_PARKED || cargo_empty(body))
		return;
	g_ptr_array_add(self->parked_bodies, park_record(body));
}

/**
 * craft_bodies_unpark: (skip)
 * @self: the server
 *
 * Parked bodies whose area a region owns again go back into it (the
 * global tick).
 */
void
craft_bodies_unpark(
	CraftServer *self
){
	guint i;

	for (i = 0; self->parked_bodies != NULL && i < self->parked_bodies->len;)
	{
		Parked *p = g_ptr_array_index(self->parked_bodies, i);
		CraftChunkPos c;
		gint64 skey;
		CraftTickRegion *owner;
		CraftBody *b;

		craft_chunk_pos_from_block((gint)floor(p->pos[0]), (gint)floor(p->pos[1]), (gint)floor(p->pos[2]), &c);
		skey = craft_server_section_of_chunk(self, c.x, c.z);
		owner = g_hash_table_lookup(self->section_owner, &skey);
		if (owner == NULL || !lrg_voxel_world_has_chunk(owner->world, c.x, c.y, c.z))
		{
			i++;
			continue;
		}
		b = body_new(self, p->uid, p->owner, p->yaw, p->expires, p->items);
		b->players = p->players;
		/* (its owner is on their way to it, more likely than not) */
		b->pick_after = craft_server_get_level_time(self) + LEFT_ALONE;
		craft_entity_set_position(CRAFT_ENTITY(b), p->pos[0], p->pos[1], p->pos[2]);
		craft_entity_set_id(CRAFT_ENTITY(b), craft_server_next_id(self));
		b->aboard = p->aboard;
		memcpy(b->at, p->at, sizeof(b->at));
		g_ptr_array_add(owner->entities, b);
		g_ptr_array_remove_index_fast(self->parked_bodies, i);
	}
}

/* every body's record, live and parked (the global tick, regions idle) */
static GPtrArray *
all_records(
	CraftServer *self
){
	GPtrArray *out = g_ptr_array_new_with_free_func(parked_free);
	guint i;
	guint j;

	for (i = 0; i < self->regions->len; i++)
	{
		CraftTickRegion *r = g_ptr_array_index(self->regions, i);

		for (j = 0; j < r->entities->len; j++)
		{
			CraftEntity *e = g_ptr_array_index(r->entities, j);

			if (CRAFT_IS_BODY(e) && !craft_entity_is_removed(e) && !cargo_empty(CRAFT_BODY(e)))
				g_ptr_array_add(out, park_record(CRAFT_BODY(e)));
		}
	}
	for (i = 0; self->parked_bodies != NULL && i < self->parked_bodies->len; i++)
	{
		Parked *p = g_ptr_array_index(self->parked_bodies, i);
		Parked *q = g_new0(Parked, 1);

		*q = *p;
		q->owner = g_strdup(p->owner);
		q->items = g_array_copy(p->items);
		g_ptr_array_add(out, q);
	}
	return out;
}

/**
 * craft_bodies_global_tick: (skip)
 * @self: the server
 *
 * Parked bodies past their days go; every so often each player online is
 * told where their bodies are (BODIES).
 */
void
craft_bodies_global_tick(
	CraftServer *self
){
	guint64 now = craft_server_get_level_time(self);
	g_autoptr(GPtrArray) all = NULL;
	g_autoptr(GArray) of_dead = NULL;   /* gathered once, when somebody needs it */
	gboolean told = TRUE;       /* nobody's way has just ended */
	GHashTableIter iter;
	gpointer v;
	guint i;

	for (i = 0; self->parked_bodies != NULL && i < self->parked_bodies->len;)
	{
		Parked *p = g_ptr_array_index(self->parked_bodies, i);

		if (now >= p->expires)
			g_ptr_array_remove_index_fast(self->parked_bodies, i);
		else
			i++;
	}
	if (self->sessions == NULL)
		return;
	/* (0.97) the way to what they dropped when they died ends when nothing of
	 * it is left: all of it taken up, burnt, or past its time */
	self->bodies_ticks++;
	g_hash_table_iter_init(&iter, self->sessions);
	while (self->bodies_ticks % LOOK_EVERY == 0 && g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftSession *s = v;
		gdouble at[3];

		if (s->fell_until == 0 || s->dead)
			continue;
		if (of_dead == NULL)
			of_dead = craft_lying_of_dead(self);
		if (now >= s->fell_until || !craft_lying_find(of_dead, craft_lying_owner(s->name), s->fell_at, s->pos, at))
		{
			s->fell_until = 0;
			told = FALSE;
		}
	}
	if (told && self->bodies_ticks % TELL_EVERY != 0)
		return;
	all = all_records(self);
	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftSession *s = v;
		GVariantBuilder b;

		g_variant_builder_init(&b, G_VARIANT_TYPE("a(ddd)"));
		for (i = 0; i < all->len; i++)
		{
			Parked *p = g_ptr_array_index(all, i);

			if (g_strcmp0(p->owner, s->name) == 0)
				g_variant_builder_add(&b, "(ddd)", p->pos[0], p->pos[1], p->pos[2]);
		}
		if (s->fell_until != 0)
		{
			gdouble at[3] = { s->fell_at[0], s->fell_at[1], s->fell_at[2] };

			if (of_dead == NULL)
				of_dead = craft_lying_of_dead(self);
			(void)craft_lying_find(of_dead, craft_lying_owner(s->name), s->fell_at, s->pos, at);
			g_variant_builder_add(&b, "(ddd)", at[0], at[1], at[2]);
		}
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_BODIES, "(@a(ddd))", g_variant_builder_end(&b)));
	}
}

/**
 * craft_bodies_save: (skip)
 * @self: the server
 *
 * Writes bodies.yaml: every body, live or parked, with its items by name.
 */
void
craft_bodies_save(
	CraftServer *self
){
	g_autofree gchar *path = NULL;
	g_autoptr(GString) out = NULL;
	g_autoptr(GPtrArray) all = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	if (self->world_dir == NULL || self->parked_bodies == NULL)
		return;
	path = g_build_filename(self->world_dir, "bodies.yaml", NULL);
	out = g_string_new("# Bodies (0.55): what players left where they died, by uid; written by the server.\nbodies:\n");
	all = all_records(self);
	for (i = 0; i < all->len; i++)
	{
		Parked *p = g_ptr_array_index(all, i);
		g_autofree gchar *owner = g_strescape(p->owner != NULL ? p->owner : "", NULL);
		guint j;

		g_string_append_printf(out, "  - uid: %" G_GUINT64_FORMAT "\n    owner: \"%s\"\n    pos: [%.3f, %.3f, %.3f]\n    yaw: %.2f\n"
		                       "    expires: %" G_GUINT64_FORMAT "\n", p->uid, owner, p->pos[0], p->pos[1], p->pos[2],
		                       p->yaw, p->expires);
		if (p->players)
			g_string_append(out, "    player: true\n");
		if (p->aboard != 0)
			g_string_append_printf(out, "    aboard: \"%" G_GUINT64_FORMAT "\"\n    at: [%.3f, %.3f, %.3f]\n", p->aboard, p->at[0], p->at[1], p->at[2]);
		g_string_append(out, "    items:\n");
		for (j = 0; j < p->items->len; j++)
		{
			CraftItemStack *st = &g_array_index(p->items, CraftItemStack, j);
			const CraftItemDef *def = craft_item_registry_get(self->items, st->item);

			if (def != NULL)
				g_string_append_printf(out, "      - [%s, %u, %u, %u]\n", def->name, st->count, st->damage, st->data);
		}
		if (p->items->len == 0)
			g_string_append(out, "      []\n");
	}
	if (all->len == 0)
		g_string_append(out, "  []\n");
	if (!g_file_set_contents_full(path, out->str, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0644, &error))
		g_warning("could not save bodies.yaml: %s", error->message);
}

/**
 * craft_bodies_load: (skip)
 * @self: the server
 * @error: return location for a #GError
 *
 * Reads bodies.yaml into the parked bodies (they come back as their
 * areas load).  A damaged entry or an unknown item is skipped.
 *
 * Returns: whether the file (if any) could be read
 */
gboolean
craft_bodies_load(
	CraftServer  *self,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(self->world_dir, "bodies.yaml", NULL);
	g_autoptr(YamlParser) parser = NULL;
	YamlNode *root;
	YamlMapping *top;
	YamlSequence *list;
	guint i;

	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return TRUE;
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_file(parser, path, error))
		return FALSE;
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	list = (top != NULL) ? yaml_mapping_get_sequence_member(top, "bodies") : NULL;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && self->parked_bodies->len < MAX_PARKED; i++)
	{
		YamlMapping *e = yaml_sequence_get_mapping_element(list, i);
		YamlSequence *pos = (e != NULL) ? yaml_mapping_get_sequence_member(e, "pos") : NULL;
		YamlSequence *rows = (e != NULL) ? yaml_mapping_get_sequence_member(e, "items") : NULL;
		Parked *p;
		guint r;

		if (pos == NULL || yaml_sequence_get_length(pos) != 3)
			continue;
		p = g_new0(Parked, 1);
		p->uid = (guint64)yaml_mapping_get_int_member(e, "uid");
		p->owner = g_strdup(yaml_mapping_has_member(e, "owner") ? yaml_mapping_get_string_member(e, "owner") : "");
		for (r = 0; r < 3; r++)
			p->pos[r] = yaml_sequence_get_double_element(pos, r);
		p->yaw = yaml_mapping_get_double_member(e, "yaw");
		p->expires = (guint64)yaml_mapping_get_int_member(e, "expires");
		p->players = yaml_mapping_has_member(e, "player") && yaml_mapping_get_boolean_member(e, "player");
		if (yaml_mapping_has_member(e, "aboard") && yaml_mapping_has_member(e, "at"))
		{
			YamlSequence *at = yaml_mapping_get_sequence_member(e, "at");
			const gchar *uid = yaml_mapping_get_string_member(e, "aboard");

			if (at != NULL && uid != NULL && yaml_sequence_get_length(at) == 3)
			{
				gboolean fine = TRUE;

				/* Fix: CWE-1284 - no car is longer than this */
				for (r = 0; r < 3; r++)
				{
					p->at[r] = yaml_sequence_get_double_element(at, r);
					fine = fine && isfinite(p->at[r]) && fabs(p->at[r]) < 64.0;
				}
				p->aboard = fine ? g_ascii_strtoull(uid, NULL, 10) : 0;
			}
		}
		p->items = g_array_new(FALSE, TRUE, sizeof(CraftItemStack));
		/* Fix: CWE-1284 — a position that is not a number, or out of the world, parks nothing */
		if (!isfinite(p->pos[0]) || !isfinite(p->pos[1]) || !isfinite(p->pos[2]) ||
		    !craft_dimension_in_border(self->level->border, p->pos[0], p->pos[2]) ||
		    p->pos[1] < self->level->min_y || p->pos[1] > self->level->max_y + 1)
		{
			parked_free(p);
			continue;
		}
		for (r = 0; rows != NULL && r < yaml_sequence_get_length(rows) && r < BODY_SLOTS; r++)
		{
			YamlSequence *row = yaml_sequence_get_sequence_element(rows, r);
			CraftItemStack st = { 0, 0, 0, 0 };

			if (row == NULL || yaml_sequence_get_length(row) != 4)
				continue;
			st.item = craft_item_registry_lookup(self->items, yaml_sequence_get_string_element(row, 0));
			if (st.item == CRAFT_ITEM_NONE)
				continue;
			/* Fix: CWE-1284 — a hand-edited count above max_stack would be a bigger stack than any merge allows */
			st.count = (guint16)CLAMP(yaml_sequence_get_int_element(row, 1), 1,
			                          MAX(1, (gint)craft_item_registry_get(self->items, st.item)->max_stack));
			st.damage = (guint16)CLAMP(yaml_sequence_get_int_element(row, 2), 0, G_MAXUINT16);
			st.data = (guint32)CLAMP(yaml_sequence_get_int_element(row, 3), 0, G_MAXUINT32);
			g_array_append_val(p->items, st);
		}
		if (p->items->len == 0)
			parked_free(p);
		else
			g_ptr_array_add(self->parked_bodies, p);
	}
	return TRUE;
}
