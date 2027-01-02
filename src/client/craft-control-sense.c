/* craft-control-sense.c - what a controller can see: the player, what is around, the screen's words
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Read-only answers for librecraftctl, agents and the brain
 * (craft-control.c).  Nothing here is hidden from the player: it is what the
 * client was told, the blocks it has loaded and what it drew.
 */

#include "craft-control-private.h"

#include <math.h>
#include <string.h>

/* one figure behind the point is plenty to read */
static gdouble
tenth(
	gdouble v
){
	return floor(v * 10.0 + 0.5) / 10.0;
}

static JsonArray *
place(
	const gdouble *p
){
	JsonArray *a = json_array_new();
	guint i;

	for (i = 0; i < 3; i++)
		json_array_add_double_element(a, tenth(p[i]));
	return a;
}

static const gchar *
item_name(
	CraftClient *c,
	guint16      item
){
	const CraftItemDef *def = (item != CRAFT_ITEM_NONE && c->items != NULL) ? craft_item_registry_get(c->items, item) : NULL;

	return (def != NULL) ? def->name : NULL;
}

/* {"item", "count", "slot", "wear", "rounds", "jammed"}, or nothing for an empty stack */
static void
add_stack(
	CraftClient          *c,
	JsonArray            *a,
	const CraftItemStack *st,
	gint                  slot
){
	JsonObject *o;

	if (craft_item_stack_is_empty(st))
		return;
	o = json_object_new();
	json_object_set_int_member(o, "slot", slot);
	json_object_set_string_member(o, "item", item_name(c, st->item) != NULL ? item_name(c, st->item) : "?");
	json_object_set_int_member(o, "count", st->count);
	if (st->damage > 0)
		json_object_set_int_member(o, "wear", st->damage);
	/* (0.123) what is in a gun, and whether it fires at all */
	if (c->combat != NULL && craft_combat_table_gun(c->combat, st->item) != NULL && craft_combat_table_gun(c->combat, st->item)->magazine > 0)
	{
		json_object_set_int_member(o, "rounds", craft_gun_data_count(st->data));
		if (slot >= 0 && slot < (gint)G_N_ELEMENTS(c->jammed) && c->jammed[slot] == st->item)
			json_object_set_boolean_member(o, "jammed", TRUE);
	}
	json_array_add_object_element(a, o);
}

/**
 * craft_control_count: (skip)
 * @self: the control surface
 * @item: an item's name; * stands for anything
 *
 * Returns: how many the player carries
 */
gint
craft_control_count(
	CraftControl *self,
	const gchar  *item
){
	CraftClient *c = self->client;
	gint n = 0;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(c->inv); i++)
	{
		const gchar *name = craft_item_stack_is_empty(&c->inv[i]) ? NULL : item_name(c, c->inv[i].item);

		if (name != NULL && g_pattern_match_simple(item, name))
			n += c->inv[i].count;
	}
	return n;
}

/**
 * craft_control_window_kind: (skip)
 * @c: a client
 *
 * What is open over the world, whatever draws it: a menu of choices and the
 * job board are no containers, and looked like nothing (0.97).
 *
 * Returns: (transfer none) (nullable): its kind, %NULL when nothing but the
 *   player's own inventory may be
 */
const gchar *
craft_control_window_kind(
	CraftClient *c
){
	if (c->container_kind != NULL)
		return c->container_kind;
	if (c->board_open)
		return (c->choices != NULL) ? "menu" : "job_board";
	return c->research_open ? "research" : c->book_open ? "recipe_book" : NULL;
}

/* what a menu offers: its title, its words and its rows (click or press a row's number) */
static JsonObject *
menu(
	CraftClient *c
){
	JsonObject *o = json_object_new();

	json_object_set_string_member(o, "kind", craft_control_window_kind(c));
	if (c->board_open && c->choices != NULL)
	{
		const gchar *title;
		const gchar *words;
		const gchar *row;
		const gchar *command;
		gboolean may;
		GVariantIter *rows = NULL;
		JsonArray *a = json_array_new();

		g_variant_get(c->choices, "(&s&sa(ssb))", &title, &words, &rows);
		json_object_set_string_member(o, "title", title);
		json_object_set_string_member(o, "words", words);
		while (g_variant_iter_next(rows, "(&s&sb)", &row, &command, &may))
		{
			JsonObject *r = json_object_new();

			json_object_set_string_member(r, "row", row);
			json_object_set_string_member(r, "command", command);
			json_object_set_boolean_member(r, "may", may);
			json_array_add_object_element(a, r);
		}
		g_variant_iter_free(rows);
		json_object_set_array_member(o, "rows", a);
	}
	return o;
}

/* what the open window shows: its kind, its title, its stacks and its words */
static JsonObject *
window(
	CraftClient *c
){
	JsonObject *o = json_object_new();
	JsonArray *slots = json_array_new();
	JsonObject *says = json_object_new();
	guint i;

	json_object_set_string_member(o, "kind", c->container_kind != NULL ? c->container_kind : (c->grid_size == 3) ? "crafting_table" : "inventory");
	for (i = 0; i < c->container_size; i++)
		add_stack(c, slots, &c->container[i], (gint)i);
	json_object_set_int_member(o, "size", c->container_size);
	json_object_set_array_member(o, "slots", slots);
	if (c->container_props != NULL)
	{
		GVariantIter iter;
		const gchar *k;
		GVariant *v;

		g_variant_iter_init(&iter, c->container_props);
		while (g_variant_iter_next(&iter, "{&sv}", &k, &v))
		{
			g_autofree gchar *text = g_variant_is_of_type(v, G_VARIANT_TYPE_STRING) ? g_variant_dup_string(v, NULL)
			                         : (!g_variant_is_container(v) || g_variant_n_children(v) < 40) ? g_variant_print(v, FALSE) : NULL;

			if (text != NULL)
				json_object_set_string_member(says, k, text);
			g_variant_unref(v);
		}
	}
	json_object_set_object_member(o, "says", says);
	if (!craft_item_stack_is_empty(&c->output))
		json_object_set_string_member(o, "crafts", item_name(c, c->output.item));
	return o;
}

/* what ails the player, in words */
static JsonArray *
ailments(
	CraftClient *c
){
	JsonArray *a = json_array_new();

	if (c->ringing > 0.0)
		json_array_add_string_element(a, "ears ring");
	if ((c->needs_flags & 4u) != 0)
		json_array_add_string_element(a, "sick");
	if (c->rad_dose > 1.0)
		json_array_add_string_element(a, "radiation");
	if (c->room_bad > 0.0)
		json_array_add_string_element(a, "bad air");
	if (c->air < 1.0)
		json_array_add_string_element(a, "out of breath");
	if ((c->needs_flags & 1u) != 0 && c->thirst < 6.0)
		json_array_add_string_element(a, "thirsty");
	if (c->food < 6.0)
		json_array_add_string_element(a, "hungry");
	if ((c->needs_flags & 2u) != 0 && c->body_temp < 35.5)
		json_array_add_string_element(a, "cold");
	if ((c->needs_flags & 2u) != 0 && c->body_temp > 38.5)
		json_array_add_string_element(a, "hot");
	return a;
}

/* a creature, a vehicle or a thing lying about */
static JsonObject *
entity(
	CraftClient             *c,
	const CraftClientEntity *e,
	gdouble                  d
){
	JsonObject *o = json_object_new();

	json_object_set_int_member(o, "id", e->id);
	json_object_set_string_member(o, "kind", e->kind);
	if (g_strcmp0(e->kind, "item") == 0)
	{
		json_object_set_string_member(o, "item", item_name(c, e->item) != NULL ? item_name(c, e->item) : "?");
		json_object_set_int_member(o, "count", e->count);
	}
	if (e->vehicle != NULL)
		json_object_set_string_member(o, "vehicle", e->vehicle);
	json_object_set_array_member(o, "at", place(e->pos));
	json_object_set_double_member(o, "away", tenth(d));
	if (e->extra != NULL)
	{
		GVariantIter iter;
		const gchar *k;
		GVariant *v;

		g_variant_iter_init(&iter, e->extra);
		while (g_variant_iter_next(&iter, "{&sv}", &k, &v))
		{
			if (g_variant_is_of_type(v, G_VARIANT_TYPE_STRING))
				json_object_set_string_member(o, k, g_variant_get_string(v, NULL));
			else if (g_variant_is_of_type(v, G_VARIANT_TYPE_DOUBLE))
				json_object_set_double_member(o, k, tenth(g_variant_get_double(v)));
			else if (g_variant_is_of_type(v, G_VARIANT_TYPE_BOOLEAN))
				json_object_set_boolean_member(o, k, g_variant_get_boolean(v));
			g_variant_unref(v);
		}
	}
	return o;
}

static gint
nearer_first(
	gconstpointer a,
	gconstpointer b,
	gpointer      data
){
	const CraftClientEntity *x = *(CraftClientEntity * const *)a;
	const CraftClientEntity *y = *(CraftClientEntity * const *)b;
	const gdouble *p = data;
	gdouble dx = hypot(hypot(x->pos[0] - p[0], x->pos[1] - p[1]), x->pos[2] - p[2]);
	gdouble dy = hypot(hypot(y->pos[0] - p[0], y->pos[1] - p[1]), y->pos[2] - p[2]);

	return (dx < dy) ? -1 : (dx > dy) ? 1 : 0;
}

/* the guide's step, with the keys' names in it */
static JsonObject *
guide(
	CraftClient *c
){
	JsonObject *o = json_object_new();
	const gchar *chapter;
	const gchar *title;
	const gchar *text;
	const gchar *progress;
	guint32 n;
	guint32 of;
	guint32 state;
	gboolean cheer;
	gdouble x;
	gdouble z;
	gboolean there;
	const gchar *own;
	g_autofree gchar *plain = NULL;

	g_variant_get(c->guide, "(&s&s&s&suuubddb&s)", &chapter, &title, &text, &progress, &n, &of, &state, &cheer, &x, &z, &there, &own);
	plain = craft_client_guide_text(c, text);
	json_object_set_string_member(o, "chapter", chapter);
	json_object_set_string_member(o, "step", title);
	json_object_set_string_member(o, "how", plain);
	json_object_set_string_member(o, "progress", progress);
	json_object_set_int_member(o, "number", n);
	json_object_set_int_member(o, "of", of);
	json_object_set_boolean_member(o, "finished", state == 2);
	if (there)
	{
		json_object_set_double_member(o, "x", tenth(x));
		json_object_set_double_member(o, "z", tenth(z));
		if (*own != '\0')
			json_object_set_string_member(o, "own", own);
	}
	return o;
}

typedef struct
{
	CraftClient *c;
	JsonArray   *a;
	gdouble      radius;
} Cars;

/* a railway car near by, for the state */
static void
add_car(
	guint                    train,
	guint                    car,
	const CraftRollingStock *kind,
	const gdouble           *pos,
	gdouble                  yaw,
	gdouble                  speed,
	gpointer                 user_data
){
	Cars *cars = user_data;
	JsonObject *o;
	gdouble d = hypot(pos[0] - cars->c->pos[0], pos[2] - cars->c->pos[2]);

	if (d > cars->radius)
		return;
	o = json_object_new();
	json_object_set_int_member(o, "train", train);
	json_object_set_int_member(o, "car", car);
	json_object_set_string_member(o, "kind", kind != NULL ? kind->name : "?");
	json_object_set_array_member(o, "at", place(pos));
	json_object_set_double_member(o, "away", tenth(d));
	json_object_set_double_member(o, "yaw", tenth(yaw));
	json_object_set_double_member(o, "speed", tenth(speed));
	json_array_add_object_element(cars->a, o);
}

/**
 * craft_control_state: (skip)
 * @self: the control surface
 * @radius: how far creatures are listed
 *
 * Returns: (transfer full): what there is now
 */
JsonObject *
craft_control_state(
	CraftControl *self,
	gdouble       radius
){
	static const gchar *const armour_names[CRAFT_ARMOUR_N_SLOTS] = { "head", "chest", "legs", "feet", "off_hand", "ears", "face", "back" };
	CraftClient *c = self->client;
	JsonObject *o = json_object_new();
	JsonObject *p;
	JsonArray *a;
	guint i;

	json_object_set_string_member(o, "screen", c->state == CRAFT_CLIENT_PLAYING ? (c->dead ? "dead" : c->paused ? "paused" : "playing")
	                              : c->state == CRAFT_CLIENT_MENU ? "menu" : c->state == CRAFT_CLIENT_DISCONNECTED ? "disconnected" : "loading");
	if (c->status != NULL && c->state != CRAFT_CLIENT_PLAYING)
		json_object_set_string_member(o, "status", c->status);
	json_object_set_string_member(o, "doing", self->job != NULL ? self->job->name : "");
	json_object_set_int_member(o, "fps", GetFPS());
	if (c->state != CRAFT_CLIENT_PLAYING)
		return o;
	json_object_set_string_member(o, "mode", c->world_mode != NULL ? c->world_mode : "");
	json_object_set_string_member(o, "game_mode", craft_game_mode_to_string(c->mode));
	{
		guint t = (guint)(c->world_time % 24000);
		g_autofree gchar *clock = g_strdup_printf("%02u:%02u", (t / 1000 + 6) % 24, t % 1000 * 60 / 1000);

		json_object_set_int_member(o, "day", (gint64)(c->world_time / 24000));
		json_object_set_string_member(o, "clock", clock);
		json_object_set_boolean_member(o, "dark", t > 13000 && t < 23000);
	}
	/* the player */
	p = json_object_new();
	json_object_set_array_member(p, "at", place(c->pos));
	json_object_set_double_member(p, "yaw", tenth(c->yaw));
	json_object_set_double_member(p, "pitch", tenth(c->pitch));
	json_object_set_double_member(p, "health", tenth(c->health));
	json_object_set_double_member(p, "food", tenth(c->food));
	if ((c->needs_flags & 1u) != 0)
		json_object_set_double_member(p, "water", tenth(c->thirst));
	if ((c->needs_flags & 2u) != 0)
		json_object_set_double_member(p, "body_temperature", tenth(c->body_temp));
	json_object_set_array_member(p, "ails", ailments(c));
	json_object_set_boolean_member(p, "on_ground", c->on_ground);
	if (c->swim_fluid != 0)
		json_object_set_string_member(p, "swims_in", lrg_voxel_block_registry_get_name(c->registry, c->swim_fluid));
	json_object_set_int_member(p, "selected", c->selected);
	json_object_set_string_member(p, "holds", craft_client_held(c) != NULL ? craft_client_held(c)->name : "");
	json_object_set_string_member(p, "off_hand", craft_client_offhand(c) != NULL ? craft_client_offhand(c)->name : "");
	if (c->vehicle != 0)
		json_object_set_string_member(p, "rides", c->vspec != NULL ? c->vspec->name : "?");
	if (c->train != 0)
		json_object_set_string_member(p, "rides", c->train_driving ? "a train, driving" : "a train");
	json_object_set_object_member(o, "player", p);
	a = json_array_new();
	for (i = 0; i < G_N_ELEMENTS(c->inv); i++)
		add_stack(c, a, &c->inv[i], (gint)i);
	json_object_set_array_member(o, "carries", a);
	p = json_object_new();
	for (i = 0; i < CRAFT_ARMOUR_N_SLOTS; i++)
		if (!craft_item_stack_is_empty(&c->armour[i]))
			json_object_set_string_member(p, armour_names[i], item_name(c, c->armour[i].item));
	for (i = 0; c->grid_on && i < G_N_ELEMENTS(c->grid_gear); i++)
		if (!craft_item_stack_is_empty(&c->grid_gear[i]))
			json_object_set_string_member(p, i == 0 ? "rig" : i == 1 ? "backpack" : "secure", item_name(c, c->grid_gear[i].item));
	json_object_set_object_member(o, "wears", p);
	/* the crosshair */
	p = json_object_new();
	if (c->looking_at != 0)
		json_object_set_int_member(p, "creature", c->looking_at);
	if (c->has_target)
	{
		gdouble at[3] = { c->target.x, c->target.y, c->target.z };

		json_object_set_string_member(p, "block", lrg_voxel_block_registry_get_name(c->registry, c->target.id));
		json_object_set_array_member(p, "cell", place(at));
		json_object_set_double_member(p, "away", tenth(c->target.distance));
	}
	json_object_set_object_member(o, "crosshair", p);
	/* around */
	{
		g_autoptr(GPtrArray) near = g_ptr_array_new();
		GHashTableIter iter;
		gpointer v;
		gint alive = 0;
		gint things;

		a = json_array_new();
		g_hash_table_iter_init(&iter, c->entities);
		while (g_hash_table_iter_next(&iter, NULL, &v))
		{
			const CraftClientEntity *e = v;

			if (hypot(hypot(e->pos[0] - c->pos[0], e->pos[1] - c->pos[1]), e->pos[2] - c->pos[2]) <= radius)
				g_ptr_array_add(near, v);
		}
		g_ptr_array_sort_with_data(near, nearer_first, c->pos);
		/* (0.97) forty at most, but what lies about never crowds out what lives:
		 * a boss was not seen for the things somebody had dropped */
		for (i = 0; i < near->len; i++)
			alive += (g_strcmp0(((const CraftClientEntity *)g_ptr_array_index(near, i))->kind, "item") != 0) ? 1 : 0;
		things = (alive < 30) ? 40 - alive : 10;
		for (i = 0; i < near->len && json_array_get_length(a) < 50; i++)
		{
			const CraftClientEntity *e = g_ptr_array_index(near, i);

			if (g_strcmp0(e->kind, "item") == 0 && things-- <= 0)
				continue;
			json_array_add_object_element(a, entity(c, e, hypot(hypot(e->pos[0] - c->pos[0], e->pos[1] - c->pos[1]), e->pos[2] - c->pos[2])));
		}
		json_object_set_array_member(o, "around", a);
		a = json_array_new();
		g_hash_table_iter_init(&iter, c->players);
		while (g_hash_table_iter_next(&iter, NULL, &v))
		{
			const CraftRemotePlayer *r = v;
			JsonObject *q = json_object_new();

			json_object_set_int_member(q, "id", r->id);
			json_object_set_string_member(q, "name", r->name);
			json_object_set_array_member(q, "at", place(r->pos));
			json_array_add_object_element(a, q);
		}
		json_object_set_array_member(o, "players", a);
	}
	{
		Cars cars = { c, json_array_new(), radius };

		craft_client_trains_foreach(c, add_car, &cars);
		if (json_array_get_length(cars.a) > 0)
			json_object_set_array_member(o, "train_cars", cars.a);
		else
			json_array_unref(cars.a);
	}
	if (c->train != 0 && c->train_driving)
	{
		p = json_object_new();
		json_object_set_int_member(p, "train", c->train);
		json_object_set_double_member(p, "speed", tenth(c->train_dash[0]));
		json_object_set_double_member(p, "throttle", tenth(c->train_dash[1]));
		json_object_set_double_member(p, "fuel", tenth(c->train_dash[3]));
		json_object_set_boolean_member(p, "backwards", c->train_backwards);
		json_object_set_object_member(o, "drives", p);
	}
	else if (c->vehicle != 0 && c->driving)
	{
		p = json_object_new();
		json_object_set_double_member(p, "speed", tenth(c->vstate.speed));
		json_object_set_double_member(p, "yaw", tenth(c->vstate.yaw));
		json_object_set_double_member(p, "fuel", tenth(c->vfuel));
		json_object_set_double_member(p, "tank", tenth(c->vtank));
		json_object_set_double_member(p, "health", tenth(c->vhealth));
		json_object_set_object_member(o, "drives", p);
	}
	if (c->inventory_open)
		json_object_set_object_member(o, "window", window(c));
	else if (craft_control_window_kind(c) != NULL)
		json_object_set_object_member(o, "window", menu(c));
	if (c->guide != NULL)
		json_object_set_object_member(o, "guide", guide(c));
	if (c->body_marks != NULL && c->body_marks->len >= 3)
	{
		a = json_array_new();
		for (i = 0; i + 2 < c->body_marks->len; i += 3)
			json_array_add_array_element(a, place(&g_array_index(c->body_marks, gdouble, i)));
		json_object_set_array_member(o, "own_bodies", a);
	}
	if (c->horde_at != 0)
	{
		p = json_object_new();
		json_object_set_int_member(p, "close", c->horde_close);
		json_object_set_boolean_member(p, "here", c->horde_here);
		json_object_set_int_member(p, "seconds", c->horde_left);
		json_object_set_object_member(o, "horde", p);
	}
	return o;
}

/* ── blocks ──────────────────────────────────────────────────────────── */

typedef struct
{
	gint    at[3];
	gdouble d;
} Hit;

static gint
hit_nearer(
	gconstpointer a,
	gconstpointer b
){
	const Hit *x = a;
	const Hit *y = b;

	return (x->d < y->d) ? -1 : (x->d > y->d) ? 1 : 0;
}

/* whether a cell has a side one could get at; @dry: one that is not under water,
 * lava or oil */
static gboolean
open_side(
	CraftClient *c,
	const gint  *at,
	gboolean     dry
){
	static const gint sides[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
	guint i;

	for (i = 0; i < 6; i++)
	{
		guint16 id = lrg_voxel_world_get_voxel(c->world, at[0] + sides[i][0], at[1] + sides[i][1], at[2] + sides[i][2]);

		if (!lrg_voxel_block_registry_is_collidable(c->registry, id) &&
		    !(dry && id != LRG_VOXEL_AIR && lrg_voxel_block_registry_is_fluid(c->registry, id)))
			return TRUE;
	}
	return FALSE;
}

/* every block whose name fits @what within @radius, nearest first */
static GArray *
look_for(
	CraftControl *self,
	const gchar  *what,
	gint          radius,
	gboolean      open
){
	CraftClient *c = self->client;
	GArray *hits = g_array_new(FALSE, FALSE, sizeof(Hit));
	guint n = lrg_voxel_block_registry_get_count(c->registry);
	g_autofree gboolean *fits = g_new0(gboolean, n);
	gboolean any = FALSE;
	/* (rock on the bed of a lake lies open to the water only: one who digs went
	 * for it thirteen times, and each stair ended in the lake, 0.101.  Sand and
	 * the like as well: at the shore it asked for that of the lake bed, and went
	 * eighty blocks for another beach, 0.107) */
	gboolean dry = what != NULL && (strstr(what, "_ore") != NULL || strcmp(what, "stone") == 0 || strcmp(what, "sand") == 0 ||
	                                strcmp(what, "gravel") == 0 || strcmp(what, "dirt") == 0);
	gint base[3];
	gint x;
	gint y;
	gint z;
	guint i;

	radius = CLAMP(radius, 1, 64);
	for (i = 1; i < n; i++)
	{
		const gchar *name = lrg_voxel_block_registry_get_name(c->registry, (guint16)i);

		fits[i] = name != NULL && g_pattern_match_simple(what, name);
		any = any || fits[i];
	}
	for (i = 0; i < 3; i++)
		base[i] = (gint)floor(c->pos[i]);
	for (z = base[2] - radius; any && z <= base[2] + radius; z++)
		for (y = MAX(base[1] - radius, c->min_y); y <= MIN(base[1] + radius, c->max_y); y++)
			for (x = base[0] - radius; x <= base[0] + radius; x++)
			{
				guint16 id = lrg_voxel_world_get_voxel(c->world, x, y, z);
				Hit h = { { x, y, z }, 0.0 };

				if (id >= n || !fits[id])
					continue;
				h.d = hypot(hypot(x + 0.5 - c->pos[0], y + 0.5 - c->pos[1] - 1.0), z + 0.5 - c->pos[2]);
				if (h.d <= radius && (!open || open_side(c, h.at, dry)))
					g_array_append_val(hits, h);
			}
	g_array_sort(hits, hit_nearer);
	return hits;
}

/**
 * craft_control_find: (skip)
 * @self: the control surface
 * @what: a block's name, * for anything
 * @radius: how far
 * @most: how many
 *
 * Returns: (transfer full): the nearest ones
 */
JsonArray *
craft_control_find(
	CraftControl *self,
	const gchar  *what,
	gint          radius,
	guint         most
){
	CraftClient *c = self->client;
	g_autoptr(GArray) hits = look_for(self, what, radius, FALSE);
	JsonArray *a = json_array_new();
	guint i;

	for (i = 0; i < hits->len && i < most; i++)
	{
		const Hit *h = &g_array_index(hits, Hit, i);
		JsonObject *o = json_object_new();
		gdouble at[3] = { h->at[0], h->at[1], h->at[2] };

		json_object_set_string_member(o, "block", lrg_voxel_block_registry_get_name(c->registry, lrg_voxel_world_get_voxel(c->world, h->at[0], h->at[1], h->at[2])));
		json_object_set_array_member(o, "cell", place(at));
		json_object_set_double_member(o, "away", tenth(h->d));
		json_object_set_boolean_member(o, "open", open_side(c, h->at, FALSE));
		json_array_add_object_element(a, o);
	}
	/* and the nearest in a camper or a train car */
	if (what != NULL && json_array_get_length(a) < most)
	{
		guint id = 0;
		gint cell[3];
		gdouble at[3];

		if (craft_client_rv_find(c, what, radius, &id, cell) && craft_client_rv_middle(c, id, cell, at))
		{
			const CraftClientEntity *e = g_hash_table_lookup(c->entities, GUINT_TO_POINTER(id));
			JsonObject *o = json_object_new();

			json_object_set_string_member(o, "block", what);
			json_object_set_string_member(o, "in", (e != NULL && e->vehicle != NULL) ? e->vehicle : "a train car");
			json_object_set_array_member(o, "at", place(at));
			json_array_add_object_element(a, o);
		}
	}
	return a;
}

/**
 * craft_control_nearest: (skip)
 * @self: the control surface
 * @what: a block's name, * for anything
 * @radius: how far
 * @open: only one with a side that can be got at
 * @cell: (out) (array fixed-size=3): it
 *
 * Returns: whether there is one
 */
gboolean
craft_control_nearest(
	CraftControl *self,
	const gchar  *what,
	gint          radius,
	gboolean      open,
	gint         *cell
){
	g_autoptr(GArray) hits = look_for(self, what, radius, open);

	if (hits->len == 0)
		return FALSE;
	memcpy(cell, g_array_index(hits, Hit, 0).at, 3 * sizeof(gint));
	return TRUE;
}

/* ── recipes ─────────────────────────────────────────────────────────── */

/**
 * craft_control_recipes: (skip)
 * @self: the control surface
 * @item: an item
 *
 * Returns: (transfer full): the ways to make it, as the recipe book has them
 */
JsonObject *
craft_control_recipes(
	CraftControl *self,
	const gchar  *item
){
	static const gchar *const kinds[] = { "shaped", "shapeless", "smelt", "machine", "refine", "chemistry", "fill", "trade", "drop", "grow", "found" };
	CraftClient *c = self->client;
	JsonObject *o = json_object_new();
	JsonArray *a = json_array_new();
	const GPtrArray *ways = (c->recipe_index != NULL) ? craft_recipe_index_making(c->recipe_index, item) : NULL;
	guint i;
	guint k;

	json_object_set_string_member(o, "item", item);
	json_object_set_boolean_member(o, "known", craft_item_registry_lookup(c->items, item) != CRAFT_ITEM_NONE);
	for (i = 0; ways != NULL && i < ways->len && i < 12; i++)
	{
		const CraftRecipeEntry *e = g_ptr_array_index((GPtrArray *)ways, i);
		JsonObject *w = json_object_new();
		JsonObject *needs = json_object_new();
		JsonObject *lacks = json_object_new();

		json_object_set_string_member(w, "how", kinds[MIN((guint)e->kind, G_N_ELEMENTS(kinds) - 1)]);
		json_object_set_string_member(w, "at", e->station);
		for (k = 0; k < e->inputs->len; k++)
		{
			const CraftRecipePart *part = g_ptr_array_index(e->inputs, k);
			gint have = 0;

			if (part->name[0] == '#')
			{
				const GPtrArray *members = craft_recipe_index_tag_members(c->recipe_index, part->name + 1);
				guint m;

				for (m = 0; members != NULL && m < members->len; m++)
					have += craft_control_count(self, g_ptr_array_index((GPtrArray *)members, m));
			}
			else
				have = craft_control_count(self, part->name);
			json_object_set_int_member(needs, part->name, part->count);
			if (have < (gint)part->count)
				json_object_set_int_member(lacks, part->name, (gint64)part->count - have);
		}
		json_object_set_object_member(w, "needs", needs);
		json_object_set_object_member(w, "lacks", lacks);
		if (e->note != NULL && *e->note != '\0')
			json_object_set_string_member(w, "note", e->note);
		json_array_add_object_element(a, w);
	}
	json_object_set_array_member(o, "ways", a);
	return o;
}

/* ── the screen ──────────────────────────────────────────────────────── */

/**
 * craft_control_screen: (skip)
 * @self: the control surface
 *
 * What the last frame drew, and what is wrong with it: words that run into
 * other words, or off the screen.
 *
 * Returns: (transfer full): the screen
 */
JsonObject *
craft_control_screen(
	CraftControl *self
){
	CraftClient *c = self->client;
	const GArray *texts = craft_input_texts();
	const GArray *slots = craft_input_slots();
	JsonObject *o = json_object_new();
	JsonArray *a = json_array_new();
	JsonArray *wrong = json_array_new();
	guint i;
	guint k;

	json_object_set_int_member(o, "width", c->width);
	json_object_set_int_member(o, "height", c->height);
	for (i = 0; texts != NULL && i < texts->len; i++)
	{
		const CraftScreenText *t = &g_array_index(texts, CraftScreenText, i);
		JsonObject *l = json_object_new();

		json_object_set_string_member(l, "text", t->text);
		json_object_set_int_member(l, "x", t->x);
		json_object_set_int_member(l, "y", t->y);
		json_object_set_int_member(l, "w", t->w);
		json_object_set_int_member(l, "h", t->size);
		json_array_add_object_element(a, l);
		if (t->x < 0 || t->y < 0 || t->x + t->w > c->width || t->y + t->size > c->height)
		{
			g_autofree gchar *say = g_strdup_printf("off the screen: \"%s\"", t->text);

			json_array_add_string_element(wrong, say);
		}
		for (k = 0; k < i; k++)
		{
			const CraftScreenText *q = &g_array_index(texts, CraftScreenText, k);
			gint ox = MIN(t->x + t->w, q->x + q->w) - MAX(t->x, q->x);
			gint oy = MIN(t->y + t->size, q->y + q->size) - MAX(t->y, q->y);

			/* (the same line drawn a hair further is its outline) */
			if (ox > 4 && oy > MIN(t->size, q->size) / 3 && !(g_strcmp0(t->text, q->text) == 0 && ABS(t->x - q->x) <= 4 && ABS(t->y - q->y) <= 4))
			{
				g_autofree gchar *say = g_strdup_printf("\"%s\" runs into \"%s\"", t->text, q->text);

				json_array_add_string_element(wrong, say);
			}
		}
	}
	json_object_set_array_member(o, "text", a);
	/* a line that begins where the slots do and ends well past the last of them
	 * runs out of its window */
	{
		gint left = G_MAXINT;
		gint right = G_MININT;

		for (i = 0; slots != NULL && i < slots->len; i++)
		{
			const CraftScreenSlot *s = &g_array_index(slots, CraftScreenSlot, i);

			right = MAX(right, s->x + s->size);
		}
		for (i = 0; slots != NULL && i < slots->len; i++)
		{
			const CraftScreenSlot *s = &g_array_index(slots, CraftScreenSlot, i);

			/* (nine to a row: the first of the window's own, not what one wears) */
			if (s->x > right - 10 * s->size - 40)
				left = MIN(left, s->x);
		}
		for (i = 0; texts != NULL && slots != NULL && slots->len > 0 && i < texts->len; i++)
		{
			const CraftScreenText *t = &g_array_index(texts, CraftScreenText, i);

			if (ABS(t->x - left) <= 6 && t->x + t->w > right + 6)
			{
				g_autofree gchar *say = g_strdup_printf("\"%s\" runs out of the window", t->text);

				json_array_add_string_element(wrong, say);
			}
		}
	}
	a = json_array_new();
	for (i = 0; slots != NULL && i < slots->len; i++)
	{
		const CraftScreenSlot *s = &g_array_index(slots, CraftScreenSlot, i);
		JsonObject *l;

		if (s->item == CRAFT_ITEM_NONE)
			continue;
		l = json_object_new();
		json_object_set_string_member(l, "item", item_name(c, s->item) != NULL ? item_name(c, s->item) : "?");
		json_object_set_int_member(l, "count", s->count);
		json_object_set_int_member(l, "x", s->x + s->size / 2);
		json_object_set_int_member(l, "y", s->y + s->size / 2);
		if (s->box >= 0)
			json_object_set_int_member(l, "box", s->box);
		json_array_add_object_element(a, l);
	}
	json_object_set_array_member(o, "slots", a);
	json_object_set_array_member(o, "wrong", wrong);
	return o;
}
