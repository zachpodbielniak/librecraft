/* craft-train-sites.c - engines and cars left along the endless line (0.76)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The hidden stops of a `mainline` world each keep an engine or a car; which
 * one is the seed's choice (data/worldgen/mainline.yaml, `stock`).  It is set
 * on its siding when somebody first comes near, as nobody's and broken:
 * wheels, brakes, coupling and, on an engine, the motor.  A broken car does
 * not move, couple or carry anyone.  Whoever puts the last of it right, with
 * a wrench and the parts, owns it.
 *
 * A stop gives its car once: which stops have is saved in railways.yaml
 * (`found`, world format 41).  One nobody has touched and everybody has left
 * is put away again, so that a long journey does not fill the railway with
 * them.
 *
 * What keeps the stock in is the stop's `lock` in the same recipe, worked by
 * blocks one uses: a key cabinet and a padlock, a pump panel, a turntable, or
 * at a bunker a generator, four breakers and one of a card reader, dials,
 * levers or a vent.  Codes and orders are the seed's, notes at the stop tell
 * them.  How far each stop is (SiteState) is saved with the railway
 * (`sites`); its blocks are the world's.  Once solved, the global tick takes
 * the door away a layer at a time; craft-railway-line.c then finds the track
 * clear.  Until then a guarded stop can't be dug (craft_train_sites_guards()).
 *
 * On the global tick, under the railway's lock; craft_train_repair() on the
 * player's region's thread, also under it.
 */

#include "librecraft.h"
#include "craft-server-private.h"
#include "craft-railway-private.h"

#include <math.h>
#include <string.h>

#define SITE_TICKS   (20)
#define SITE_REACH   (320.0)   /* set down when a player is this near */
#define SITE_LEAVE   (1024.0)  /* put away, untouched, when all are this far */

#define DOOR_TICKS   (10)      /* a layer of a door, or of water, goes this often */
#define LEVER_US     (6 * G_USEC_PER_SEC)
#define BLASTS       (3)       /* explosions a blast door stands */
#define BLAST_REACH  (6.0)

/* what each fault takes to put right, in the order they are mended */
static const struct
{
	guint        bit;
	const gchar *what;
	const gchar *item[2];
	guint        count[2];
} faults[] = {
	{ RAIL_BROKEN_WHEELS,   "wheels",   { "steel_ingot", NULL },        { 2, 0 } },
	{ RAIL_BROKEN_BRAKES,   "brakes",   { "duct_tape", NULL },          { 1, 0 } },
	{ RAIL_BROKEN_COUPLING, "coupling", { "iron_ingot", NULL },         { 2, 0 } },
	{ RAIL_BROKEN_MOTOR,    "motor",    { "spark_plug", "car_battery" }, { 2, 1 } }
};

/* how far from its car a toolbox stands, and how long until it is full again */
#define RESTOCK_REACH (30.0)
#define RESTOCK_TICKS (12000u)
#define RESTOCK_TIMES (6u)

typedef struct
{
	guint64 at;
	guint   times;
} Restock;

/* how far a stop with a lock is */
typedef struct
{
	gint64   key;         /* its origin */
	gboolean generator;   /* it runs */
	guint    breakers;    /* how many are in, in order */
	guint    dials[4];
	guint    turn;        /* the turntable's quarter: 2 lines up */
	guint    blasts;
	gboolean solved;
	gint     layer;       /* the door's layers already gone */
	gboolean gone;        /* all of them */
	gint64   lever[2];    /* not saved: when each was pulled; G_MAXINT64: held down */
} SiteState;

static gint64 *
key_dup(
	gint64 key
){
	return g_memdup2(&key, sizeof(key));
}

/**
 * craft_train_sites_clear: (skip)
 * @rail: the railway
 */
void
craft_train_sites_clear(
	CraftRailway *rail
){
	g_clear_pointer(&rail->found, g_hash_table_unref);
	g_clear_pointer(&rail->sites, g_hash_table_unref);
}

static gboolean
anyone_near(
	CraftServer *self,
	gdouble      x,
	gdouble      z,
	gdouble      reach
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (fabs(((CraftSession *)v)->pos[0] - x) < reach && fabs(((CraftSession *)v)->pos[2] - z) < reach)
			return TRUE;
	return FALSE;
}

static void move_doors (CraftServer *self, CraftRailway *rail);

/* sets @st on its track; FALSE when its track is not laid yet */
static gboolean
set_down(
	CraftServer          *self,
	CraftRailway         *rail,
	const CraftLineStock *st,
	gint64                key
){
	gint kind = craft_rolling_stock_table_find(rail->stock, st->kind);
	const CraftRollingStock *rs = (kind >= 0) ? craft_rolling_stock_table_get(rail->stock, (guint)kind) : NULL;
	gdouble at[3] = { st->x + 0.5, st->y, st->z + 0.5 };
	guint seg = 0;
	gdouble s = 0.0;
	gdouble d = 0.0;
	Train *t;
	TrainCar *car;

	if (rs == NULL)
	{
		g_message("librecraft: mainline.yaml: no rolling stock called %s", st->kind);
		return TRUE;
	}
	if (!craft_rail_nearest(rail, at, 2.0, &seg, &s, &d))
		return FALSE;
	/* (placing couples it to a train already there: only onto free track) */
	t = craft_train_place(self, rail, (guint16)kind, seg, s, 1, NULL, FALSE, NULL);
	if (t == NULL)
		return FALSE;
	if (t->cars->len != 1)
		return TRUE;
	car = &g_array_index(t->cars, TrainCar, 0);
	car->broken = RAIL_BROKEN_WHEELS | RAIL_BROKEN_BRAKES | RAIL_BROKEN_COUPLING |
	              (rs->traction != CRAFT_TRACTION_NONE ? RAIL_BROKEN_MOTOR : 0);
	t->site = key;
	g_free(t->status);
	t->status = g_strdup("broken down");
	return TRUE;
}

/**
 * craft_train_sites_tick: (skip)
 * @self: the server
 * @rail: the railway (locked)
 *
 * Once a second, on worlds where stock is found (`train.craft_stock: false`).
 */
void
craft_train_sites_tick(
	CraftServer  *self,
	CraftRailway *rail
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);
	g_autoptr(GArray) away = NULL;
	GHashTableIter iter;
	gpointer v;
	guint i;

	if (ms == NULL || ms->craft_stock || !craft_rail_line_active(self))
		return;
	if (rail->ticks % DOOR_TICKS == 5)
		move_doors(self, rail);
	if (rail->ticks % SITE_TICKS != 3)
		return;
	if (rail->found == NULL)
		rail->found = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);

	/* 1. what stands at the stops near players */
	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftSession *s = v;
		gint o;

		for (o = -1; o <= 1; o++)
		{
			CraftLineStock st;
			guint n;

			for (n = 0; craft_world_generator_line_stock(self->generator, (gint)floor(s->pos[0]), (gint)floor(s->pos[2]), o, n, &st); n++)
			{
				gint64 key = craft_block_key(st.x, st.y, st.z);

				if (fabs(s->pos[0] - st.x) > SITE_REACH || fabs(s->pos[2] - st.z) > SITE_REACH || g_hash_table_contains(rail->found, &key))
					continue;
				if (set_down(self, rail, &st, key))
					g_hash_table_add(rail->found, key_dup(key));
			}
		}
	}

	/* 2. what nobody touched and everybody left */
	away = g_array_new(FALSE, FALSE, sizeof(guint));
	g_hash_table_iter_init(&iter, rail->trains);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Train *t = v;
		gdouble pos[3];
		gdouble yaw;

		if (t->site == 0 || t->owner != NULL || t->cars->len != 1)
			continue;
		craft_train_car_pose(rail, t, 0, pos, &yaw);
		if (anyone_near(self, pos[0], pos[2], RAIL_SITE_TOUCH))
			t->touched = TRUE;
		if (!t->touched && !anyone_near(self, pos[0], pos[2], SITE_LEAVE))
			g_array_append_val(away, t->id);
	}
	for (i = 0; i < away->len; i++)
	{
		Train *t = g_hash_table_lookup(rail->trains, GUINT_TO_POINTER(g_array_index(away, guint, i)));

		g_hash_table_remove(rail->found, &t->site);
		g_hash_table_remove(rail->trains, GUINT_TO_POINTER(t->id));
	}
}

/* how many of @name @s carries */
static guint
carries(
	CraftServer  *self,
	CraftSession *s,
	const gchar  *name
){
	guint16 id = craft_item_registry_lookup(self->items, name);
	guint n = 0;
	guint i;

	for (i = 0; id != CRAFT_ITEM_NONE && i < craft_inventory_get_size(s->inventory); i++)
		if (craft_inventory_get(s->inventory, i)->item == id)
			n += craft_inventory_get(s->inventory, i)->count;
	return n;
}

static void
take(
	CraftServer  *self,
	CraftSession *s,
	const gchar  *name,
	guint         count
){
	guint16 id = craft_item_registry_lookup(self->items, name);
	guint i;

	for (i = 0; count > 0 && i < craft_inventory_get_size(s->inventory); i++)
	{
		CraftItemStack st = *craft_inventory_get(s->inventory, i);
		guint n;

		if (st.item != id || st.count == 0)
			continue;
		n = MIN(count, st.count);
		st.count = (guint16)(st.count - n);
		count -= n;
		craft_inventory_set(s->inventory, i, st.count > 0 ? &st : NULL);
	}
	s->inv_dirty = TRUE;
}

/* ── locks ───────────────────────────────────────────────────────────── */

static SiteState *
site_of(
	CraftRailway        *rail,
	const CraftLineLock *lock,
	gboolean             make
){
	gint64 key = craft_block_key(lock->origin[0], lock->origin[1], lock->origin[2]);
	SiteState *st = (rail->sites != NULL) ? g_hash_table_lookup(rail->sites, &key) : NULL;

	if (st != NULL || !make)
		return st;
	if (rail->sites == NULL)
		rail->sites = g_hash_table_new_full(g_int64_hash, g_int64_equal, NULL, g_free);
	st = g_new0(SiteState, 1);
	st->key = key;
	g_hash_table_insert(rail->sites, &st->key, st);
	return st;
}

static gboolean
in_box(
	const gint *box,
	gint        x,
	gint        y,
	gint        z
){
	return x >= box[0] && x <= box[3] && y >= box[1] && y <= box[4] && z >= box[2] && z <= box[5];
}

/**
 * craft_train_sites_guards: (skip)
 * @self: the server
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * Any thread.
 *
 * Returns: whether a hidden stop that is still shut keeps this block as it is
 */
gboolean
craft_train_sites_guards(
	CraftServer *self,
	gint         x,
	gint         y,
	gint         z
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);
	CraftLineLock lock;
	SiteState *st;
	gboolean shut;

	if (ms == NULL || ms->craft_stock || self->railway == NULL ||
	    !craft_world_generator_line_lock(self->generator, x, z, &lock) || !lock.guarded || !in_box(lock.guard, x, y, z))
		return FALSE;
	g_rec_mutex_lock(&self->railway->lock);
	st = site_of(self->railway, &lock, FALSE);
	shut = st == NULL || !st->solved;
	g_rec_mutex_unlock(&self->railway->lock);
	return shut;
}

/* the order the breakers go in: a permutation of 0-3 */
static void
breaker_order(
	guint32  secret,
	guint   *order
){
	guint left[4] = { 0, 1, 2, 3 };
	guint i;

	for (i = 0; i < 4; i++)
	{
		guint n = secret % (4 - i);
		guint k;

		secret /= 4 - i;
		order[i] = left[n];
		for (k = n; k + 1 < 4 - i; k++)
			left[k] = left[k + 1];
	}
}

/* the code's figure @i */
static guint
code_digit(
	guint32 secret,
	guint   i
){
	static const guint32 tens[4] = { 1, 10, 100, 1000 };

	return (secret >> 8) / tens[i & 3] % 10;
}

/* whether the stop has the power its lock works on; says so if not */
static gboolean
has_power(
	CraftSession        *s,
	const CraftLineLock *lock,
	const SiteState     *st
){
	if (lock->power > 0 && !st->generator)
	{
		craft_rail_tell(s, "It is dead. There must be a generator somewhere.");
		return FALSE;
	}
	if (lock->power > 1 && st->breakers < 4)
	{
		craft_rail_tell(s, "It is dead. The breakers are out.");
		return FALSE;
	}
	return TRUE;
}

/* it opens: everybody near is told, and a bunker's alarm goes off.  @who opened
 * it, or NULL: an explosion did */
static void
solve(
	CraftServer         *self,
	CraftTickRegion     *region,
	const CraftLineLock *lock,
	SiteState           *st,
	const gchar         *who,
	const gchar         *line
){
	guint i;

	if (st->solved)
		return;
	st->solved = TRUE;
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (fabs(s->pos[0] - lock->door[0]) < 128.0 && fabs(s->pos[2] - lock->door[2]) < 128.0)
			craft_rail_tell(s, "%s", line);
	}
	/* a bunker's alarm is worth a quarter of the horde's way */
	if (lock->guarded)
	{
		gdouble at[3] = { lock->door[0], lock->door[1], lock->door[2] };

		craft_train_horde_noise(self, at, 2000.0);
		/* (0.89) and its door is worth seeing go */
		{
			gdouble yaw = craft_cutscenes_door_place(lock->door, lock->guard, at);

			(void)craft_cutscenes_tell(self, region, "blast_door", 0, at, yaw, who, NULL);
		}
	}
	craft_region_sound(self, region, lock->guarded ? "alarm" : "door_open", lock->door[0], lock->door[1] + 1.0, lock->door[2]);
}

/**
 * craft_train_sites_open: (skip)
 * @self: the server
 * @s: an operator at a closed stop
 *
 * /track open: as if they had solved it.  On the global tick, under the
 * railway's lock.
 *
 * Returns: %FALSE when there is nothing closed here
 */
gboolean
craft_train_sites_open(
	CraftServer  *self,
	CraftSession *s
){
	CraftLineLock lock;
	CraftTickRegion *region;

	if (!craft_world_generator_line_lock(self->generator, (gint)floor(s->pos[0]), (gint)floor(s->pos[2]), &lock))
		return FALSE;
	region = craft_rail_cell_region(self, NULL, lock.door[0], lock.door[1], lock.door[2]);
	if (region == NULL)
		return FALSE;
	solve(self, region, &lock, site_of(self->railway, &lock, TRUE), s->name, "An operator opened it.");
	return TRUE;
}

/* what keeps a generator going: any canister of fuel, or what burns in a furnace */
static gboolean
burns(
	CraftServer        *self,
	const CraftItemDef *def
){
	static const gchar *const canisters[] = { "gasoline_canister", "diesel_canister", "kerosene_canister", "heavy_oil_canister", "natural_gas_canister", NULL };

	return def != NULL && (g_strv_contains(canisters, def->name) ||
	                       craft_smelting_table_get_fuel(self->smelting, craft_item_registry_lookup(self->items, def->name)) > 0.0);
}

static void
give(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	const gchar     *item
){
	CraftItemStack st = { craft_item_registry_lookup(self->items, item), 1, 0, 0 };

	if (st.item != CRAFT_ITEM_NONE)
		craft_session_give_item(self, region, s, &st);
}

/**
 * craft_train_sites_rolling: (skip)
 * @self: the server
 * @rail: the railway, its lock held
 * @x: block X
 * @z: block Z
 *
 * Returns: whether the door of the hidden stop there has been unlocked and is
 *   still on its way open (0.97)
 */
gboolean
craft_train_sites_rolling(
	CraftServer  *self,
	CraftRailway *rail,
	gint          x,
	gint          z
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);
	CraftLineLock lock;
	SiteState *st;

	/* (where cars are built nothing moves the door: then it is in the way) */
	if (ms == NULL || ms->craft_stock || !craft_world_generator_line_lock(self->generator, x, z, &lock))
		return FALSE;
	st = site_of(rail, &lock, FALSE);
	return st != NULL && st->solved && !st->gone;
}

/**
 * craft_train_sites_use: (skip)
 * @self: the server
 * @region: the player's region (its thread)
 * @s: a player using a block
 * @name: the block's name
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * The devices of a hidden stop.
 *
 * Returns: whether the block is one of them
 */
gboolean
craft_train_sites_use(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	const gchar     *name,
	gint             x,
	gint             y,
	gint             z
){
	static const gchar *const breakers[4] = { "breaker_red", "breaker_yellow", "breaker_green", "breaker_blue" };
	static const gchar *const colours[4] = { "red", "yellow", "green", "blue" };
	static const gchar *const places[4] = { "first", "second", "third", "last" };
	static const gchar *const devices[] = {
		"breaker_red", "breaker_yellow", "breaker_green", "breaker_blue", "card_reader", "code_dial", "blast_lever", "vent_cover",
		"door_crank", "key_cabinet", "shed_lock", "pump_panel", "turntable_control", "wall_note", "code_note", "emergency_generator", NULL
	};
	CraftRailway *rail = self->railway;
	const CraftItemStack *held = craft_inventory_get(s->inventory, s->selected);
	const CraftItemDef *def = (held != NULL && !craft_item_stack_is_empty(held)) ? craft_item_registry_get(self->items, held->item) : NULL;
	CraftLineLock lock;
	SiteState *st;
	guint order[4];
	gint local;
	guint i;

	if (rail == NULL || name == NULL || !g_strv_contains(devices, name))
		return FALSE;
	/* one somebody set down elsewhere does nothing */
	if (!craft_world_generator_line_lock(self->generator, x, z, &lock))
		return TRUE;
	breaker_order(lock.secret, order);
	local = x - lock.origin[0];
	g_rec_mutex_lock(&rail->lock);
	st = site_of(rail, &lock, TRUE);

	/* 1. what one reads or takes */
	if (g_strcmp0(name, "wall_note") == 0)
		craft_rail_tell(s, "The note reads: \"Start-up: %s, %s, %s, then %s. Any other order trips the lot.\"",
		                colours[order[0]], colours[order[1]], colours[order[2]], colours[order[3]]);
	else if (g_strcmp0(name, "code_note") == 0)
	{
		guint n = (guint)(((local % 4) + 4) % 4);

		craft_rail_tell(s, "A torn note: \"...the %s figure is %u...\"", places[n], code_digit(lock.secret, n));
	}
	else if (g_strcmp0(name, "key_cabinet") == 0)
	{
		const gchar *item = (g_strcmp0(lock.kind, "keycard") == 0) ? "keycard" : "yard_key";

		/* another only for who has none: one can't be lost for good */
		if (carries(self, s, item) > 0)
			craft_rail_tell(s, "Nothing else in it.");
		else
		{
			give(self, region, s, item);
			craft_rail_tell(s, "%s", item[0] == 'k' ? "A keycard on a lanyard. You take it." : "A heavy key, tagged SHED. You take it.");
		}
	}
	else if (st->solved)
		craft_rail_tell(s, "It has done its work.");

	/* 2. power */
	else if (g_strcmp0(name, "emergency_generator") == 0)
	{
		if (st->generator)
			craft_rail_tell(s, "It is running.");
		else if (s->mode != CRAFT_GAME_MODE_CREATIVE && !burns(self, def))
			craft_rail_tell(s, "The tank is dry. It takes a canister of fuel, or anything that burns.");
		else
		{
			if (s->mode != CRAFT_GAME_MODE_CREATIVE)
			{
				take(self, s, def->name, 1);
				if (g_str_has_suffix(def->name, "_canister"))
					give(self, region, s, "canister");
			}
			st->generator = TRUE;
			craft_region_sound(self, region, "breaker", x + 0.5, y + 0.5, z + 0.5);
			craft_rail_tell(s, "It coughs, and runs.");
		}
	}
	else if (g_str_has_prefix(name, "breaker_"))
	{
		for (i = 0; i < 3 && g_strcmp0(name, breakers[i]) != 0; i++)
			;
		if (!st->generator)
			craft_rail_tell(s, "Nothing. There is no power to switch.");
		else if (st->breakers >= 4)
			craft_rail_tell(s, "All four are in.");
		else if (order[st->breakers] == i)
		{
			st->breakers++;
			craft_region_sound(self, region, "breaker", x + 0.5, y + 0.5, z + 0.5);
			craft_rail_tell(s, "%s", st->breakers == 4 ? "It holds. The lights by the door come on." : "It holds.");
		}
		else
		{
			st->breakers = 0;
			craft_region_sound(self, region, "arc", x + 0.5, y + 0.5, z + 0.5);
			craft_rail_tell(s, "It trips, and takes the others with it.");
		}
	}

	/* 3. the locks */
	else if (g_strcmp0(name, "shed_lock") == 0)
	{
		if (carries(self, s, "yard_key") > 0)
			solve(self, region, &lock, st, s->name, "The padlock opens and the shed's door rolls up.");
		/* (0.97) a pick does it too, one time in three; the others it snaps */
		else if (carries(self, s, "lockpick") > 0)
		{
			if (g_random_int_range(0, 3) == 0)
				solve(self, region, &lock, st, s->name, "The pick catches, the padlock drops, and the shed's door rolls up.");
			else
			{
				take(self, s, "lockpick", 1);
				craft_region_sound(self, region, "gun_click", x + 0.5, y + 0.5, z + 0.5);
				craft_rail_tell(s, "The pick snaps in the lock.");
			}
		}
		else
			craft_rail_tell(s, "Locked. The yard master will have had a key, and a lockpick may do. The door itself is only tin, but breaking it is loud.");
	}
	else if (g_strcmp0(name, "pump_panel") == 0)
	{
		if (s->mode != CRAFT_GAME_MODE_CREATIVE && !burns(self, def))
			craft_rail_tell(s, "The pumps are dry of fuel. They take a canister, or anything that burns.");
		else
		{
			if (s->mode != CRAFT_GAME_MODE_CREATIVE)
			{
				take(self, s, def->name, 1);
				if (g_str_has_suffix(def->name, "_canister"))
					give(self, region, s, "canister");
			}
			solve(self, region, &lock, st, s->name, "The pumps catch. The water in the cutting starts to fall.");
		}
	}
	else if (g_strcmp0(name, "turntable_control") == 0)
	{
		if (has_power(s, &lock, st))
		{
			st->turn = (st->turn + 1) % 4;
			st->layer = 0;
			craft_region_sound(self, region, "turret_servo", x + 0.5, y + 0.5, z + 0.5);
			if (st->turn == 2)
				solve(self, region, &lock, st, s->name, "The bridge swings round and its bolts drop in: the track is joined.");
			else
				craft_rail_tell(s, "The bridge grinds round an eighth of a turn.");
		}
	}
	else if (g_strcmp0(name, "card_reader") == 0)
	{
		if (has_power(s, &lock, st))
		{
			if (carries(self, s, "keycard") > 0)
				solve(self, region, &lock, st, s->name, "The reader turns green. The blast door moves, and an alarm starts.");
			else
				craft_rail_tell(s, "It wants a keycard. Somebody on duty here had one.");
		}
	}
	else if (g_strcmp0(name, "code_dial") == 0)
	{
		if (has_power(s, &lock, st))
		{
			gint n = CLAMP(local - 67, 0, 3);

			st->dials[n] = (st->dials[n] + 1) % 10;
			craft_region_sound(self, region, "click", x + 0.5, y + 0.5, z + 0.5);
			for (i = 0; i < 4 && st->dials[i] == code_digit(lock.secret, i); i++)
				;
			if (i == 4)
				solve(self, region, &lock, st, s->name, "The last dial clicks home. The blast door moves, and an alarm starts.");
			else
				craft_rail_tell(s, "The dials read %u %u %u %u.", st->dials[0], st->dials[1], st->dials[2], st->dials[3]);
		}
	}
	else if (g_strcmp0(name, "blast_lever") == 0)
	{
		if (has_power(s, &lock, st))
		{
			gint64 now = g_get_monotonic_time();
			guint n = (z > lock.origin[2] + 32) ? 1 : 0;

			/* something heavy tied on holds it: one can do it alone */
			if (def != NULL && (g_strcmp0(def->name, "sandbags") == 0 || g_strcmp0(def->name, "iron_block") == 0 ||
			                    g_strcmp0(def->name, "cobblestone") == 0 || g_strcmp0(def->name, "gravel") == 0))
			{
				if (s->mode != CRAFT_GAME_MODE_CREATIVE)
					take(self, s, def->name, 1);
				st->lever[n] = G_MAXINT64;
				craft_rail_tell(s, "The weight holds the lever down.");
			}
			else
			{
				if (st->lever[n] != G_MAXINT64)
					st->lever[n] = now;
				craft_rail_tell(s, "The lever comes down, and creeps up again. There is another across the way: run, or weigh this one down with cobblestone or sandbags.");
			}
			craft_region_sound(self, region, "breaker", x + 0.5, y + 0.5, z + 0.5);
			if (st->lever[0] != 0 && st->lever[1] != 0 && (st->lever[0] == G_MAXINT64 || now - st->lever[0] < LEVER_US) &&
			    (st->lever[1] == G_MAXINT64 || now - st->lever[1] < LEVER_US))
				solve(self, region, &lock, st, s->name, "Both levers are down. The blast door moves, and an alarm starts.");
		}
	}
	else if (g_strcmp0(name, "vent_cover") == 0)
	{
		gint k;

		for (k = -1; k <= 1; k++)
			if (g_strcmp0(lrg_voxel_block_registry_get_name(self->registry, lrg_voxel_world_get_voxel(region->world, x, y + k, z)), "vent_cover") == 0)
			{
				guint16 old = lrg_voxel_world_get_voxel(region->world, x, y + k, z);

				lrg_voxel_world_set_voxel(region->world, x, y + k, z, LRG_VOXEL_AIR);
				craft_region_broadcast_block(region, x, y + k, z, LRG_VOXEL_AIR);
				craft_region_block_changed(self, region, x, y + k, z, old, LRG_VOXEL_AIR);
			}
		craft_region_sound(self, region, "door_open", x + 0.5, y + 0.5, z + 0.5);
		craft_rail_tell(s, "The grille comes away. It is dark in there.");
	}
	else if (g_strcmp0(name, "door_crank") == 0)
		solve(self, region, &lock, st, s->name, "The crank turns. The blast door moves, and an alarm starts.");
	g_rec_mutex_unlock(&rail->lock);
	return TRUE;
}

/**
 * craft_train_sites_exploded: (skip)
 * @self: the server
 * @region: the region (its thread)
 * @pos: where
 * @power: how much
 *
 * Something went off: at a blast door, the third time, the door gives.
 */
void
craft_train_sites_exploded(
	CraftServer     *self,
	CraftTickRegion *region,
	const gdouble   *pos,
	gdouble          power
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);
	CraftLineLock lock;
	SiteState *st;
	guint i;

	if (ms == NULL || ms->craft_stock || self->railway == NULL || power < 3.0 ||
	    !craft_world_generator_line_lock(self->generator, (gint)floor(pos[0]), (gint)floor(pos[2]), &lock) || !lock.guarded)
		return;
	for (i = 0; i < 3; i++)
		if (pos[i] < lock.door[i] - BLAST_REACH || pos[i] > lock.door[i + 3] + 1.0 + BLAST_REACH)
			return;
	g_rec_mutex_lock(&self->railway->lock);
	st = site_of(self->railway, &lock, TRUE);
	if (++st->blasts >= BLASTS)
		solve(self, region, &lock, st, NULL, "The blast door buckles and falls in. Everything for miles has heard it.");
	g_rec_mutex_unlock(&self->railway->lock);
}

/* sets a block from the global tick; FALSE when it is not loaded */
static gboolean
put(
	CraftServer *self,
	gint         x,
	gint         y,
	gint         z,
	guint16      id
){
	CraftTickRegion *r = craft_rail_cell_region(self, NULL, x, y, z);
	guint16 old;

	if (r == NULL)
		return FALSE;
	old = lrg_voxel_world_get_voxel(r->world, x, y, z);
	if (old == id)
		return TRUE;
	lrg_voxel_world_set_voxel(r->world, x, y, z, id);
	craft_region_broadcast_block(r, x, y, z, id);
	craft_region_block_changed(self, r, x, y, z, old, id);
	return TRUE;
}

/* whether all of a box is loaded: a door goes with somebody there to see it */
static gboolean
loaded(
	CraftServer *self,
	const gint  *box
){
	gint x;
	gint y;
	gint z;

	for (x = box[0]; ; x = MIN(x + CRAFT_CHUNK_SIZE, box[3]))
	{
		for (y = box[1]; ; y = MIN(y + CRAFT_CHUNK_SIZE, box[4]))
		{
			for (z = box[2]; ; z = MIN(z + CRAFT_CHUNK_SIZE, box[5]))
			{
				if (craft_rail_cell_region(self, NULL, x, y, z) == NULL)
					return FALSE;
				if (z == box[5])
					break;
			}
			if (y == box[4])
				break;
		}
		if (x == box[3])
			break;
	}
	return TRUE;
}

/* the turntable's bridge as it lies now, over its pit */
static void
draw_bridge(
	CraftServer         *self,
	const CraftLineLock *lock,
	guint                turn
){
	guint16 steel = lrg_voxel_block_registry_lookup(self->registry, "steel_block");
	gint cx = (lock->door[0] + lock->door[3]) / 2;
	gint cz = (lock->door[2] + lock->door[5]) / 2;
	gint x;
	gint z;

	for (x = lock->door[0]; x <= lock->door[3]; x++)
		for (z = lock->door[2]; z <= lock->door[5]; z++)
		{
			gint dx = x - cx;
			gint dz = z - cz;
			gboolean on = (turn == 0) ? ABS(dx) <= 1 : (turn == 1) ? ABS(dx - dz) <= 1 : (turn == 2) ? ABS(dz) <= 1 : ABS(dx + dz) <= 1;

			put(self, x, lock->door[1], z, on ? steel : LRG_VOXEL_AIR);
		}
}

/* a solved stop's door goes, a layer at a time from the top; a turntable turns */
static void
move_doors(
	CraftServer  *self,
	CraftRailway *rail
){
	GHashTableIter iter;
	gpointer v;

	if (rail->sites == NULL)
		return;
	g_hash_table_iter_init(&iter, rail->sites);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		SiteState *st = v;
		CraftLineLock lock;
		gint at[3];
		gint x;
		gint y;
		gint z;

		if (st->gone)
			continue;
		craft_block_key_to_pos(st->key, &at[0], &at[1], &at[2]);
		if (!craft_world_generator_line_lock(self->generator, at[0], at[2], &lock) || !loaded(self, lock.door))
			continue;
		if (g_strcmp0(lock.kind, "turntable") == 0)
		{
			if (st->layer == 0 && st->turn > 0)
				draw_bridge(self, &lock, st->turn);
			st->layer = 1;
			st->gone = st->solved;
			continue;
		}
		if (!st->solved)
			continue;
		y = lock.door[4] - st->layer++;
		for (x = lock.door[0]; x <= lock.door[3]; x++)
			for (z = lock.door[2]; z <= lock.door[5]; z++)
				put(self, x, y, z, LRG_VOXEL_AIR);
		st->gone = y <= lock.door[1];
	}
}

/**
 * craft_train_repair: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player using a broken car
 * @t: its train (the railway locked)
 * @car: the car
 * @rs: its kind
 * @wrench: whether they hold a wrench
 *
 * Mends the next fault with parts they carry, or says what it takes.  The
 * last one makes the car theirs.
 */
void
craft_train_repair(
	CraftServer             *self,
	CraftTickRegion         *region,
	CraftSession            *s,
	Train                   *t,
	TrainCar                *car,
	const CraftRollingStock *rs,
	gboolean                 wrench
){
	g_autoptr(GString) need = g_string_new(NULL);
	gboolean free_of_charge = s->mode == CRAFT_GAME_MODE_CREATIVE;
	gboolean have = TRUE;
	guint i;
	guint k;

	for (i = 0; i < G_N_ELEMENTS(faults) && (car->broken & faults[i].bit) == 0; i++)
		;
	if (i == G_N_ELEMENTS(faults))
	{
		car->broken = 0;
		return;
	}
	t->touched = TRUE;
	for (k = 0; k < 2 && faults[i].item[k] != NULL; k++)
	{
		const gchar *c;

		if (carries(self, s, faults[i].item[k]) < faults[i].count[k])
			have = FALSE;
		g_string_append_printf(need, "%s%u ", k > 0 ? " and " : "", faults[i].count[k]);
		for (c = faults[i].item[k]; *c != '\0'; c++)
			g_string_append_c(need, *c == '_' ? ' ' : *c);
	}
	if (!free_of_charge && (!wrench || !have))
	{
		craft_rail_tell(s, "%s: its %s %s broken. Hold a wrench and carry %s.", rs->label, faults[i].what,
		                g_str_has_suffix(faults[i].what, "s") ? "are" : "is", need->str);
		return;
	}
	for (k = 0; !free_of_charge && k < 2 && faults[i].item[k] != NULL; k++)
		take(self, s, faults[i].item[k], faults[i].count[k]);
	car->broken &= ~faults[i].bit;
	craft_region_sound(self, region, "breaker", s->pos[0], s->pos[1] + 1.0, s->pos[2]);
	if (car->broken != 0)
	{
		craft_rail_tell(s, "%s: the %s %s mended.", rs->label, faults[i].what, g_str_has_suffix(faults[i].what, "s") ? "are" : "is");
		return;
	}
	g_free(t->owner);
	t->owner = g_strdup(s->name);
	t->site = 0;
	g_free(t->status);
	t->status = g_strdup("standing");
	craft_rail_tell(s, "The %s is yours. Drive your train up to it slowly, under 3 blocks a second, to couple it on.", rs->label);
}

/* a car still broken and nobody's, near @pos */
static Train *
broken_near(
	CraftRailway  *rail,
	const gdouble *pos,
	TrainCar     **out
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, rail->trains);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Train *t = v;
		gdouble at[3];
		gdouble yaw;
		guint i;

		for (i = 0; t->site != 0 && i < t->cars->len; i++)
		{
			TrainCar *car = &g_array_index(t->cars, TrainCar, i);

			if (car->broken == 0)
				continue;
			craft_train_car_pose(rail, t, i, at, &yaw);
			if (hypot(at[0] - pos[0], at[2] - pos[2]) > RESTOCK_REACH || fabs(at[1] - pos[1]) > 12.0)
				continue;
			*out = car;
			return t;
		}
	}
	return NULL;
}

/**
 * craft_train_sites_wants: (skip)
 * @rail: the railway (locked)
 * @pos: (array fixed-size=3): a place
 * @item: an item
 *
 * Returns: whether a broken car by @pos is to be mended with @item
 */
gboolean
craft_train_sites_wants(
	CraftRailway  *rail,
	const gdouble *pos,
	const gchar   *item
){
	TrainCar *car = NULL;
	guint i;

	if (broken_near(rail, pos, &car) == NULL)
		return FALSE;
	for (i = 0; i < G_N_ELEMENTS(faults); i++)
		if ((car->broken & faults[i].bit) != 0 && (g_strcmp0(faults[i].item[0], item) == 0 || g_strcmp0(faults[i].item[1], item) == 0))
			return TRUE;
	return FALSE;
}

/**
 * craft_train_sites_restock: (skip)
 * @self: the server
 * @region: the region of who opens it
 * @s: who opens it
 * @x: block X of a toolbox
 * @y: block Y
 * @z: block Z
 *
 * What mends a hidden car lay once in the toolbox beside it: who died with
 * it, or used it up, had a car there that could never be had (0.124).  An
 * empty one holds again what its car still lacks, ten minutes after it was
 * last looked into.
 *
 * Only a box that stood there before anybody came, only what they do not
 * carry, and only %RESTOCK_TIMES times: it is no mine of steel
 * (Fix: CWE-799).
 */
void
craft_train_sites_restock(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gint             x,
	gint             y,
	gint             z
){
	CraftRailway *rail = self->railway;
	CraftBlockEntity *box = craft_region_block_entity_at(region, x, y, z);
	CraftInventory *inv = (box != NULL) ? craft_block_entity_get_inventory(box) : NULL;
	const gdouble pos[3] = { x + 0.5, y, z + 0.5 };
	const guint64 now = craft_server_get_level_time(self);
	Restock *last;
	TrainCar *car = NULL;
	Train *t;
	guint slot = 0;
	guint i;
	guint k;

	if (rail == NULL || inv == NULL || craft_block_entity_get_owner(box) != NULL)
		return;
	g_rec_mutex_lock(&rail->lock);
	t = broken_near(rail, pos, &car);
	if (t != NULL)
	{
		if (rail->restocked == NULL)
			rail->restocked = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
		last = g_hash_table_lookup(rail->restocked, GUINT_TO_POINTER(t->id));
		for (i = 0; i < craft_inventory_get_size(inv) && craft_item_stack_is_empty(craft_inventory_get(inv, i)); i++)
			;
		if (last == NULL || i < craft_inventory_get_size(inv))
		{
			guint times = (last != NULL) ? last->times : 0;

			last = g_new(Restock, 1);
			last->at = now;
			last->times = times;
			g_hash_table_replace(rail->restocked, GUINT_TO_POINTER(t->id), last);
		}
		else if (now >= last->at + RESTOCK_TICKS && last->times < RESTOCK_TIMES)
		{
			CraftItemStack st = { craft_item_registry_lookup(self->items, "wrench"), 1, 0, 0 };

			if (carries(self, s, "wrench") == 0)
				craft_inventory_set(inv, slot++, &st);
			for (i = 0; i < G_N_ELEMENTS(faults); i++)
				for (k = 0; (car->broken & faults[i].bit) != 0 && k < 2 && faults[i].item[k] != NULL && slot < craft_inventory_get_size(inv); k++)
				{
					guint have = carries(self, s, faults[i].item[k]);

					if (have >= faults[i].count[k])
						continue;
					st.item = craft_item_registry_lookup(self->items, faults[i].item[k]);
					st.count = (guint16)(faults[i].count[k] - have);
					craft_inventory_set(inv, slot++, &st);
				}
			if (slot > 0)
			{
				last->at = now;
				last->times++;
				craft_block_entity_changed(box);
			}
		}
	}
	g_rec_mutex_unlock(&rail->lock);
}

/**
 * craft_train_sites_save: (skip)
 * @rail: the railway (locked)
 * @out: railways.yaml
 */
void
craft_train_sites_save(
	CraftRailway *rail,
	GString      *out
){
	GHashTableIter iter;
	gpointer k;

	g_string_append(out, "sites:\n");
	if (rail->sites != NULL)
	{
		gpointer v;

		g_hash_table_iter_init(&iter, rail->sites);
		while (g_hash_table_iter_next(&iter, NULL, &v))
		{
			const SiteState *st = v;

			g_string_append_printf(out, "  - { key: %" G_GINT64_FORMAT ", generator: %d, breakers: %u, dials: %u, turn: %u, blasts: %u, solved: %d, layer: %d, gone: %d }\n",
			                       st->key, st->generator ? 1 : 0, st->breakers,
			                       st->dials[0] + 10 * st->dials[1] + 100 * st->dials[2] + 1000 * st->dials[3],
			                       st->turn, st->blasts, st->solved ? 1 : 0, st->layer, st->gone ? 1 : 0);
		}
	}
	g_string_append(out, "found:\n");
	if (rail->found == NULL)
		return;
	g_hash_table_iter_init(&iter, rail->found);
	while (g_hash_table_iter_next(&iter, &k, NULL))
		g_string_append_printf(out, "  - %" G_GINT64_FORMAT "\n", *(gint64 *)k);
}

/**
 * craft_train_sites_load: (skip)
 * @rail: the railway (locked)
 * @list: (nullable): railways.yaml's `found`
 */
void
craft_train_sites_load(
	CraftRailway *rail,
	YamlSequence *list
){
	guint i;

	g_clear_pointer(&rail->found, g_hash_table_unref);
	rail->found = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && i < 1000000; i++)
	{
		const gchar *t = yaml_sequence_get_string_element(list, i);
		gint64 key;

		if (t != NULL && g_ascii_string_to_signed(t, 10, G_MININT64, G_MAXINT64, &key, NULL))
			g_hash_table_add(rail->found, key_dup(key));
	}
}

static guint
small(
	YamlMapping *m,
	const gchar *key,
	guint        max
){
	gint64 v = yaml_mapping_has_member(m, key) ? yaml_mapping_get_int_member(m, key) : 0;

	return (guint)CLAMP(v, 0, (gint64)max);
}

/**
 * craft_train_sites_load_locks: (skip)
 * @rail: the railway (locked)
 * @list: (nullable): railways.yaml's `sites`
 */
void
craft_train_sites_load_locks(
	CraftRailway *rail,
	YamlSequence *list
){
	guint i;

	g_clear_pointer(&rail->sites, g_hash_table_unref);
	rail->sites = g_hash_table_new_full(g_int64_hash, g_int64_equal, NULL, g_free);
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && i < 1000000; i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		const gchar *t = (m != NULL) ? yaml_mapping_get_string_member(m, "key") : NULL;
		SiteState *st;
		gint64 key;
		guint dials;

		if (t == NULL || !g_ascii_string_to_signed(t, 10, G_MININT64, G_MAXINT64, &key, NULL) || g_hash_table_contains(rail->sites, &key))
			continue;
		st = g_new0(SiteState, 1);
		st->key = key;
		st->generator = small(m, "generator", 1) != 0;
		st->breakers = small(m, "breakers", 4);
		dials = small(m, "dials", 9999);
		st->dials[0] = dials % 10;
		st->dials[1] = dials / 10 % 10;
		st->dials[2] = dials / 100 % 10;
		st->dials[3] = dials / 1000;
		st->turn = small(m, "turn", 3);
		st->blasts = small(m, "blasts", BLASTS);
		st->solved = small(m, "solved", 1) != 0;
		st->layer = (gint)small(m, "layer", 128);
		st->gone = small(m, "gone", 1) != 0;
		g_hash_table_insert(rail->sites, &st->key, st);
	}
}

/**
 * craft_train_room_broken: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player using a car from the ground beside it
 * @room: the car's room, by its lasting id
 *
 * A car as it was found says what it takes also to somebody who walks up to
 * it, and is mended from there (0.97): only one who stood on it was told,
 * and from the ground a use climbed aboard without a word.
 *
 * Returns: whether the use was for the repair (a wrench in hand, or in
 *   creative), so that they do not climb aboard as well
 */
gboolean
craft_train_room_broken(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	guint64          room
){
	CraftRailway *rail = self->railway;
	const CraftItemStack *held = craft_inventory_get(s->inventory, s->selected);
	const CraftItemDef *def = (held != NULL && !craft_item_stack_is_empty(held)) ? craft_item_registry_get(self->items, held->item) : NULL;
	gboolean wrench = def != NULL && g_strcmp0(def->name, "wrench") == 0;
	gboolean broken = FALSE;
	GHashTableIter iter;
	gpointer v;
	guint i;

	if (rail == NULL || room == 0 || s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR)
		return FALSE;
	g_rec_mutex_lock(&rail->lock);
	g_hash_table_iter_init(&iter, rail->trains);
	while (!broken && g_hash_table_iter_next(&iter, NULL, &v))
	{
		Train *t = v;

		for (i = 0; !broken && i < t->cars->len; i++)
		{
			TrainCar *car = &g_array_index(t->cars, TrainCar, i);
			const CraftRollingStock *rs = craft_rolling_stock_table_get(rail->stock, car->kind);

			if (car->room != room || car->broken == 0 || rs == NULL)
				continue;
			broken = TRUE;
			craft_train_repair(self, region, s, t, car, rs, wrench);
		}
	}
	g_rec_mutex_unlock(&rail->lock);
	return broken && (wrench || s->mode == CRAFT_GAME_MODE_CREATIVE);
}
