/* craft-nuclear.c - nuclear power (0.49): the reactor, its steam, its
 * control rods and SCRAM, meltdowns and corium; radiation, dose, shielding
 * and sickness
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A reactor is one block (drawn as its pressure vessel) holding up to nine
 * fuel rods.  Its control rods, 0 (pulled out) to 100 % (all in), set the
 * fission power: half a megawatt of heat a rod, times (1 - in)^1.5.  The
 * power follows that over a few seconds.  Heat goes into the core (it
 * warms 10 °C a second for every megawatt nobody takes away) and out as
 * steam: above 100 °C the water piped in boils, as fast as the core's
 * heat over 100 °C drives it, and the steam goes by pipe to whatever burns
 * it (a steam turbine is a generator whose fuel is steam: 20 kJ a mB).
 * No water, or nowhere for the steam to go, and the core heats.
 *
 *   900 °C   the automatic SCRAM (unless switched off) drops every rod in
 *  1800 °C   meltdown (server.nuclear.meltdowns): a steam explosion and
 *            the core turned to corium ("on"), or only the corium
 *            ("contained"); "off" holds the core at 1799 °C, rods in.
 *
 * A fuel rod is worn down by the heat it makes (an hour at full power)
 * and becomes a spent fuel rod.
 *
 * Radiation comes from working reactors (by their power) and corium, each
 * registered while its chunk is loaded.  Every second a player's dose
 * rate is the sum over sources within 48 blocks of strength over distance
 * squared, times what stands between: lead lets through 5 %, concrete and
 * stone bricks 30 %, water half, other solid blocks 70 %; a hazmat suit
 * a tenth.  Dose (mSv) builds up and fades slowly; above 100 a player is
 * sick (hurt now and then), above 300 badly.  A Geiger counter in hand
 * clicks and shows the rate.
 */

#include "craft-server-private.h"
#include "craft-nuclear.h"

#include <math.h>
#include <string.h>

#define FUEL_SLOTS       (9)
#define ROD_MW           (0.5)      /* heat a fuel rod makes, rods out */
#define CORE_J_PER_C     (1.0e5)    /* the core's heat capacity */
#define BOIL_W_PER_C     (2.0e4)    /* steam taken per degree over 100 °C */
#define LOSS_W_PER_C     (500.0)    /* lost to the room */
#define STEAM_J          (20000.0)  /* a mB of steam (craft-power-unit.c burns it) */
#define WATER_TANK       (16000.0)
#define STEAM_TANK       (8000.0)
#define AMBIENT          (25.0)
#define SCRAM_C          (900.0)
#define MELT_C           (1800.0)
#define ROD_LIFE         (3600.0)   /* full-power seconds a fuel rod lasts */
#define RAD_RANGE        (48.0)
#define RAD_PER_MW       (200.0)    /* mSv a minute at a block, per MW */
#define CORIUM_RAD       (800.0)
#define SOURCE_TTL       (60)       /* ticks a source lasts without being renewed */

/* ── radiation sources ───────────────────────────────────────────────── */

typedef struct
{
	gdouble pos[3];
	gdouble strength;   /* mSv a minute at one block */
	guint64 seen;
} Source;

struct _CraftNuclear
{
	GMutex      lock;
	GHashTable *sources;    /* block key → Source (owned) */
	GArray     *meltdowns;  /* (element-type gint64) cores melting, for the global tick */
	guint64     ticks;
};

/**
 * craft_nuclear_init: (skip)
 * @self: the server
 */
void
craft_nuclear_init(
	CraftServer *self
){
	CraftNuclear *n = g_new0(CraftNuclear, 1);

	g_mutex_init(&n->lock);
	n->sources = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	n->meltdowns = g_array_new(FALSE, FALSE, sizeof(gint64));
	self->nuclear = n;
}

/**
 * craft_nuclear_free: (skip)
 * @self: the server
 */
void
craft_nuclear_free(
	CraftServer *self
){
	CraftNuclear *n = self->nuclear;

	if (n == NULL)
		return;
	g_hash_table_unref(n->sources);
	g_array_unref(n->meltdowns);
	g_mutex_clear(&n->lock);
	g_free(n);
	self->nuclear = NULL;
}

/* a source's strength renewed (0: gone) */
static void
source_set(
	CraftServer *server,
	gint         x,
	gint         y,
	gint         z,
	gdouble      strength
){
	CraftNuclear *n = server->nuclear;
	gint64 key = craft_block_key(x, y, z);

	if (n == NULL)
		return;
	g_mutex_lock(&n->lock);
	if (strength <= 0.0)
		g_hash_table_remove(n->sources, &key);
	else
	{
		Source *s = g_hash_table_lookup(n->sources, &key);

		if (s == NULL)
		{
			s = g_new0(Source, 1);
			g_hash_table_insert(n->sources, g_memdup2(&key, sizeof(key)), s);
		}
		s->pos[0] = x + 0.5;
		s->pos[1] = y + 0.5;
		s->pos[2] = z + 0.5;
		s->strength = strength * craft_config_get_double(server->config, "server.nuclear.radiation_scale");
		s->seen = n->ticks;
	}
	g_mutex_unlock(&n->lock);
}

/* what lets radiation through a block */
static gdouble
transmits(
	CraftServer *self,
	guint16      id
){
	const gchar *name;

	if (id == LRG_VOXEL_AIR)
		return 1.0;
	name = lrg_voxel_block_registry_get_name(self->registry, id);
	if (g_strcmp0(name, "lead_block") == 0)
		return 0.05;
	if (g_strcmp0(name, "concrete") == 0 || g_strcmp0(name, "concrete_slab") == 0 || g_strcmp0(name, "stone_bricks") == 0 ||
	    g_strcmp0(name, "reinforced_concrete") == 0)
		return 0.3;
	if (g_strcmp0(name, "water") == 0 || g_str_has_prefix(name, "water_flow"))
		return 0.5;
	if (lrg_voxel_block_registry_is_collidable(self->registry, id))
		return 0.7;
	return 1.0;
}

/* the share of a source's radiation that reaches @to through the blocks between */
static gdouble
shielding(
	CraftServer     *self,
	CraftTickRegion *region,
	const gdouble   *from,
	const gdouble   *to,
	gint64           own
){
	gdouble d[3] = { to[0] - from[0], to[1] - from[1], to[2] - from[2] };
	gdouble len = sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
	gdouble share = 1.0;
	gint64 last = own;
	gdouble t;

	for (t = 0.5; t < len && share > 1e-4; t += 0.5)
	{
		gint b[3] = { (gint)floor(from[0] + d[0] * t / len), (gint)floor(from[1] + d[1] * t / len), (gint)floor(from[2] + d[2] * t / len) };
		gint64 key = craft_block_key(b[0], b[1], b[2]);

		if (key == last)
			continue;
		last = key;
		if (!lrg_voxel_world_has_chunk(region->world, b[0] >> CRAFT_CHUNK_SHIFT, b[1] >> CRAFT_CHUNK_SHIFT, b[2] >> CRAFT_CHUNK_SHIFT))
			continue;
		share *= transmits(self, lrg_voxel_world_get_voxel(region->world, b[0], b[1], b[2]));
	}
	return share;
}

/**
 * craft_nuclear_dose_rate: (skip)
 * @self: the server
 * @region: the region reading its blocks
 * @at: (array fixed-size=3): a point (a player's middle)
 *
 * Returns: the radiation there, mSv a minute
 */
gdouble
craft_nuclear_dose_rate(
	CraftServer     *self,
	CraftTickRegion *region,
	const gdouble   *at
){
	CraftNuclear *n = self->nuclear;
	g_autoptr(GArray) near = g_array_new(FALSE, FALSE, sizeof(Source));
	g_autoptr(GArray) keys = g_array_new(FALSE, FALSE, sizeof(gint64));
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	gdouble rate = 0.0;
	guint i;

	if (n == NULL)
		return 0.0;
	g_mutex_lock(&n->lock);
	g_hash_table_iter_init(&iter, n->sources);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		Source *s = v;

		if (fabs(s->pos[0] - at[0]) > RAD_RANGE || fabs(s->pos[1] - at[1]) > RAD_RANGE || fabs(s->pos[2] - at[2]) > RAD_RANGE)
			continue;
		g_array_append_val(near, *s);
		g_array_append_val(keys, *(gint64 *)k);
	}
	g_mutex_unlock(&n->lock);
	/* the blocks between are read outside the lock: the region's own */
	for (i = 0; i < near->len; i++)
	{
		Source *s = &g_array_index(near, Source, i);
		gdouble dx = s->pos[0] - at[0];
		gdouble dy = s->pos[1] - at[1];
		gdouble dz = s->pos[2] - at[2];
		gdouble d2 = MAX(dx * dx + dy * dy + dz * dz, 1.0);

		rate += s->strength / d2 * shielding(self, region, s->pos, at, g_array_index(keys, gint64, i));
	}
	return rate;
}

/**
 * craft_nuclear_global_tick: (skip)
 * @self: the server
 *
 * The global tick (the regions resting): sources not renewed go; cores
 * that melted down are blown apart and left as corium.
 */
void
craft_nuclear_global_tick(
	CraftServer *self
){
	CraftNuclear *n = self->nuclear;
	g_autoptr(GArray) melting = NULL;
	GHashTableIter iter;
	gpointer v;
	guint i;

	if (n == NULL)
		return;
	g_mutex_lock(&n->lock);
	n->ticks++;
	g_hash_table_iter_init(&iter, n->sources);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (n->ticks > ((Source *)v)->seen + SOURCE_TTL)
			g_hash_table_iter_remove(&iter);
	melting = n->meltdowns;
	n->meltdowns = g_array_new(FALSE, FALSE, sizeof(gint64));
	g_mutex_unlock(&n->lock);

	for (i = 0; i < melting->len; i++)
	{
		gint p[3];
		CraftChunkPos c;
		gint64 skey;
		CraftTickRegion *r;
		g_autofree gchar *mode = craft_config_get_string(self->config, "server.nuclear.meltdowns");
		guint16 corium = lrg_voxel_block_registry_lookup(self->registry, "corium");
		gint dx;
		gint dz;

		craft_block_key_to_pos(g_array_index(melting, gint64, i), &p[0], &p[1], &p[2]);
		craft_chunk_pos_from_block(p[0], p[1], p[2], &c);
		skey = craft_server_section_of_chunk(self, c.x, c.z);
		r = g_hash_table_lookup(self->section_owner, &skey);
		if (r == NULL || !lrg_voxel_world_has_chunk(r->world, c.x, c.y, c.z) || corium == LRG_VOXEL_AIR)
			continue;
		g_message("librecraft: a reactor melted down at %d %d %d", p[0], p[1], p[2]);
		/* 1. the steam explosion ("on") */
		if (g_strcmp0(mode, "contained") != 0)
		{
			gdouble at[3] = { p[0] + 0.5, p[1] + 0.5, p[2] + 0.5 };

			craft_region_explode(self, r, at, 6.0, 0, 0);
		}
		/* 2. the core, and what it melts through under it, is corium */
		for (dx = -1; dx <= 1; dx++)
			for (dz = -1; dz <= 1; dz++)
			{
				gint y = p[1] - ((dx == 0 && dz == 0) ? 1 : 0);
				gint yy;

				for (yy = p[1]; yy >= y; yy--)
				{
					g_autoptr(GArray) edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
					CraftBlockEdit e;

					if ((dx != 0 || dz != 0) && yy != p[1] - 1)
						continue;
					if (!lrg_voxel_world_has_chunk(r->world, (p[0] + dx) >> CRAFT_CHUNK_SHIFT, yy >> CRAFT_CHUNK_SHIFT, (p[2] + dz) >> CRAFT_CHUNK_SHIFT))
						continue;
					e.x = p[0] + dx;
					e.y = yy;
					e.z = p[2] + dz;
					e.old_id = lrg_voxel_world_get_voxel(r->world, e.x, e.y, e.z);
					e.new_id = corium;
					if (e.old_id == corium || g_strcmp0(lrg_voxel_block_registry_get_name(self->registry, e.old_id), "bedrock") == 0)
						continue;
					lrg_voxel_world_set_voxel(r->world, e.x, e.y, e.z, corium);
					lrg_voxel_world_set_state(r->world, e.x, e.y, e.z, 0);
					g_array_append_val(edits, e);
					craft_region_apply_edits(self, r, edits, 0.0);
				}
			}
	}
}

/* ── players ─────────────────────────────────────────────────────────── */

static gboolean
holding(
	CraftServer  *self,
	CraftSession *s,
	const gchar  *name
){
	const CraftItemStack *st = craft_inventory_get(s->inventory, s->selected);
	const CraftItemDef *def = (st != NULL && !craft_item_stack_is_empty(st)) ? craft_item_registry_get(self->items, st->item) : NULL;

	return def != NULL && g_strcmp0(def->name, name) == 0;
}

/**
 * craft_session_sound: (skip)
 * @s: (nullable): a player
 * @name: a sound (data/sounds/)
 *
 * Something only they hear, where they are (0.93).
 */
void
craft_session_sound(
	CraftSession *s,
	const gchar  *name
){
	if (s != NULL)
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_SOUND, "(sdddd)", name, s->pos[0], s->pos[1] + 1.0, s->pos[2], 1.0));
}

/**
 * craft_session_wears: (skip)
 * @self: the server
 * @s: a player
 * @name: an item
 *
 * Returns: whether they have it on
 */
gboolean
craft_session_wears(
	CraftServer  *self,
	CraftSession *s,
	const gchar  *name
){
	guint i;

	for (i = 0; s->armour != NULL && i < craft_inventory_get_size(s->armour); i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->armour, i);
		const CraftItemDef *def = (!craft_item_stack_is_empty(st)) ? craft_item_registry_get(self->items, st->item) : NULL;

		if (def != NULL && g_strcmp0(def->name, name) == 0)
			return TRUE;
	}
	return FALSE;
}

/**
 * craft_nuclear_session_tick: (skip)
 * @self: the server
 * @region: the player's region (its thread)
 * @s: a player
 *
 * Once a second: the radiation where the player is (a hazmat suit lets a
 * tenth through), the dose it adds, the dose fading, sickness; the client
 * is told while there is any, or a Geiger counter is in hand.
 */
void
craft_nuclear_session_tick(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	gdouble at[3];
	gdouble rate;
	gboolean geiger;

	if (self->nuclear == NULL || (region->ticks + s->id) % MAX(self->tick_rate, 1u) != 0)
		return;
	at[0] = s->pos[0];
	at[1] = s->pos[1] + 1.0;
	at[2] = s->pos[2];
	rate = (s->dead || s->mode != CRAFT_GAME_MODE_SURVIVAL) ? 0.0 : craft_nuclear_dose_rate(self, region, at);
	if (rate > 0.0 && craft_session_wears(self, s, "hazmat_suit"))
		rate *= 0.1;
	else if (rate > 0.0 && craft_session_wears(self, s, "powered_armour"))
		rate *= 0.25;
	s->rad_rate = rate;
	/* a second's dose; a minute's fading (half a mSv) */
	s->rad_dose = MAX(0.0, s->rad_dose + rate / 60.0 - 0.5 / 60.0);
	s->rad_ticks++;
	if (s->rad_dose >= 100.0 && s->rad_ticks % 5 == 0)
		craft_player_hurt_by(self, region, s, s->rad_dose >= 300.0 ? 2.0 : 1.0, "radiation");
	geiger = holding(self, s, "geiger_counter");
	if (rate > 0.01 || geiger || s->rad_dose > 0.0 || s->rad_told)
	{
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_RADIATION, "(ddb)", rate, s->rad_dose, geiger));
		s->rad_told = (rate > 0.01 || geiger || s->rad_dose > 0.0);
	}
}

/* ── the reactor ─────────────────────────────────────────────────────── */

struct _CraftReactor
{
	CraftBlockEntity  parent_instance;
	gdouble           temp;       /* °C */
	gdouble           power;      /* MW of heat */
	gdouble           rods;       /* control rods in, 0..100 */
	gboolean          auto_scram;
	gboolean          scrammed;
	gdouble           water;      /* mB */
	gdouble           steam;      /* mB waiting to go */
	gdouble           boiling;    /* mB a second, last tick */
	gboolean          melted;
	guint             ticks;
};

static void craft_reactor_fluid_init (CraftFluidHandlerInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftReactor, craft_reactor, CRAFT_TYPE_BLOCK_ENTITY,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_FLUID_HANDLER, craft_reactor_fluid_init))

/* water in by pipe */
static guint
reactor_fill(
	CraftFluidHandler *h,
	const gchar       *fluid,
	guint              amount,
	gboolean           simulate
){
	CraftReactor *self = CRAFT_REACTOR(h);
	guint took;

	if (g_strcmp0(fluid, "water") != 0 || self->melted)
		return 0;
	took = (guint)MIN((gdouble)amount, MAX(0.0, WATER_TANK - self->water));
	if (!simulate)
		self->water += took;
	return took;
}

static gboolean
reactor_is_storage(
	CraftFluidHandler *h
){
	(void)h;
	return FALSE;
}

static void
craft_reactor_fluid_init(
	CraftFluidHandlerInterface *iface
){
	iface->fill = reactor_fill;
	iface->is_storage = reactor_is_storage;
}

/* the rods' wear: fuel rods (worn by the heat they made) and spent ones */
static guint
fuel_rods(
	CraftReactor *self,
	guint16       rod
){
	CraftInventory *inv = craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self));
	guint n = 0;
	guint i;

	for (i = 0; inv != NULL && i < craft_inventory_get_size(inv); i++)
	{
		const CraftItemStack *st = craft_inventory_get(inv, i);

		if (!craft_item_stack_is_empty(st) && st->item == rod)
			n++;
	}
	return n;
}

static void
wear_rods(
	CraftReactor *self,
	guint16       rod,
	guint16       spent,
	gdouble       seconds
){
	CraftInventory *inv = craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self));
	guint i;

	for (i = 0; inv != NULL && i < craft_inventory_get_size(inv); i++)
	{
		CraftItemStack st = *craft_inventory_get(inv, i);
		gdouble worn;

		if (craft_item_stack_is_empty(&st) || st.item != rod)
			continue;
		/* the wear in tenths of a second, carried in the stack's data word */
		worn = st.data + seconds * 10.0;
		if (worn >= ROD_LIFE * 10.0)
		{
			CraftItemStack s2 = { spent, 1, 0, 0 };

			craft_inventory_set(inv, i, &s2);
		}
		else
		{
			st.data = (guint16)MIN(worn, 65535.0);
			craft_inventory_set(inv, i, &st);
		}
	}
}

static void
craft_reactor_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftReactor *self = CRAFT_REACTOR(entity);
	CraftServer *server = ctx->server;
	gdouble dt = 1.0 / MAX(server->tick_rate, 1u);
	guint16 rod = craft_item_registry_lookup(server->items, "fuel_rod");
	guint16 spent = craft_item_registry_lookup(server->items, "spent_fuel_rod");
	guint n = fuel_rods(self, rod);
	gdouble target = n * ROD_MW * pow(1.0 - CLAMP(self->rods, 0.0, 100.0) / 100.0, 1.5);
	gdouble boil_w = 0.0;
	gdouble heat_in;
	gint x;
	gint y;
	gint z;
	g_autofree gchar *mode = NULL;

	if (self->melted)
		return;
	craft_block_entity_get_position(entity, &x, &y, &z);

	/* 1. the fission power follows the rods (a few seconds) */
	self->power += (target - self->power) * MIN(1.0, dt / 4.0);
	if (self->power < 1e-6)
		self->power = 0.0;
	heat_in = self->power * 1.0e6;

	/* 2. heat out: boiling water above 100 °C, and a little to the room */
	if (self->temp > 100.0 && self->water > 0.0 && self->steam < STEAM_TANK)
	{
		gdouble mb = MIN(MIN(self->water, STEAM_TANK - self->steam), (self->temp - 100.0) * BOIL_W_PER_C * dt / STEAM_J);

		self->water -= mb;
		self->steam += mb;
		boil_w = mb * STEAM_J / dt;
		self->boiling = mb / dt;
	}
	else
		self->boiling = 0.0;
	self->temp += (heat_in - boil_w - (self->temp - AMBIENT) * LOSS_W_PER_C) / CORE_J_PER_C * dt;
	self->temp = MAX(AMBIENT, self->temp);

	/* 3. the steam goes by pipe to the turbines */
	if (self->steam >= 1.0)
	{
		guint given = craft_entity_tick_push_fluid(ctx, entity, g_intern_static_string("steam"), (guint)floor(self->steam));

		self->steam -= given;
	}

	/* 4. the fuel wears */
	if (self->power > 0.0 && n > 0)
		wear_rods(self, rod, spent, dt * self->power / (n * ROD_MW));

	/* 5. too hot: the automatic SCRAM, then meltdown */
	if (self->temp >= SCRAM_C && self->auto_scram && self->rods < 100.0)
	{
		self->rods = 100.0;
		self->scrammed = TRUE;
	}
	if (self->temp >= MELT_C)
	{
		mode = craft_config_get_string(server->config, "server.nuclear.meltdowns");
		if (g_strcmp0(mode, "off") == 0)
		{
			self->temp = MELT_C - 1.0;
			self->rods = 100.0;
			self->scrammed = TRUE;
		}
		else if (server->nuclear != NULL)
		{
			gint64 key = craft_block_key(x, y, z);

			self->melted = TRUE;
			g_mutex_lock(&server->nuclear->lock);
			g_array_append_val(server->nuclear->meltdowns, key);
			g_mutex_unlock(&server->nuclear->lock);
		}
	}

	/* 6. radiation from the working core; the window and the block's state;
	 * the alarm while it runs hot (every two seconds) */
	++self->ticks;
	if (self->temp >= 700.0 && !self->melted && self->ticks % (2 * MAX(server->tick_rate, 1u)) == 0)
		craft_region_sound(server, ctx->region, "reactor_alarm", x + 0.5, y + 0.5, z + 0.5);
	if (self->ticks % 10 == 0)
	{
		source_set(server, x, y, z, self->power * RAD_PER_MW + (self->melted ? CORIUM_RAD : 0.0));
		craft_block_entity_changed(entity);
	}
}

static void
craft_reactor_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftReactor *self = CRAFT_REACTOR(entity);
	g_autofree gchar *core = g_strdup_printf("text:core: %.0f °C, %.2f MW of heat%s", self->temp, self->power,
	                                         self->temp >= SCRAM_C ? " (TOO HOT)" : self->temp >= 600.0 ? " (hot)" : "");
	g_autofree gchar *rods = g_strdup_printf("text:control rods: %.0f %% in%s", self->rods, self->scrammed ? " (SCRAM)" : "");
	g_autofree gchar *water = g_strdup_printf("text:water: %.0f mB, boiling %.0f mB/s", self->water, self->boiling);
	g_autofree gchar *safety = g_strdup_printf("button:3:auto:Automatic SCRAM: %s", self->auto_scram ? "on" : "off");

	g_variant_dict_insert(props, "title", "s", "Nuclear reactor");
	g_variant_dict_insert(props, core, "s", "");
	g_variant_dict_insert(props, rods, "s", "");
	g_variant_dict_insert(props, water, "s", "");
	g_variant_dict_insert(props, "button:0:out:Rods out 10 %", "s", "");
	g_variant_dict_insert(props, "button:1:in:Rods in 10 %", "s", "");
	g_variant_dict_insert(props, "button:2:scram:SCRAM", "s", "");
	g_variant_dict_insert(props, safety, "s", "");
}

static void
craft_reactor_action(
	CraftBlockEntity *entity,
	const gchar      *id,
	const gchar      *arg
){
	CraftReactor *self = CRAFT_REACTOR(entity);

	(void)arg;
	if (g_strcmp0(id, "out") == 0)
	{
		self->rods = MAX(0.0, self->rods - 10.0);
		self->scrammed = FALSE;
	}
	else if (g_strcmp0(id, "in") == 0)
		self->rods = MIN(100.0, self->rods + 10.0);
	else if (g_strcmp0(id, "scram") == 0)
	{
		self->rods = 100.0;
		self->scrammed = TRUE;
	}
	else if (g_strcmp0(id, "auto") == 0)
		self->auto_scram = !self->auto_scram;
	craft_block_entity_changed(entity);
}

static gboolean
craft_reactor_accepts(
	CraftBlockEntity *entity,
	guint             slot,
	guint16           item
){
	CraftServer *server = craft_server_get_default();
	const CraftItemDef *def = (server != NULL) ? craft_item_registry_get(server->items, item) : NULL;

	(void)entity;
	(void)slot;
	return def != NULL && (g_strcmp0(def->name, "fuel_rod") == 0 || g_strcmp0(def->name, "spent_fuel_rod") == 0);
}

static GVariant *
craft_reactor_call(
	CraftBlockEntity *entity,
	gpointer          computer,
	const gchar      *method,
	GVariant         *args,
	gboolean         *handled,
	GError          **error
){
	CraftReactor *self = CRAFT_REACTOR(entity);

	(void)computer;
	*handled = TRUE;
	if (g_strcmp0(method, "getTemp") == 0)
		return g_variant_ref_sink(g_variant_new_double(self->temp));
	if (g_strcmp0(method, "getPower") == 0)
		return g_variant_ref_sink(g_variant_new_double(self->power));
	if (g_strcmp0(method, "getRods") == 0)
		return g_variant_ref_sink(g_variant_new_double(self->rods));
	if (g_strcmp0(method, "getWater") == 0)
		return g_variant_ref_sink(g_variant_new_double(self->water));
	if (g_strcmp0(method, "getSteam") == 0)
		return g_variant_ref_sink(g_variant_new_double(self->boiling));
	if (g_strcmp0(method, "scram") == 0)
	{
		self->rods = 100.0;
		self->scrammed = TRUE;
		return g_variant_ref_sink(g_variant_new_boolean(TRUE));
	}
	if (g_strcmp0(method, "setRods") == 0)
	{
		g_autoptr(GVariant) a = (args != NULL && g_variant_n_children(args) > 0) ? g_variant_get_child_value(args, 0) : NULL;

		if (a == NULL || !g_variant_is_of_type(a, G_VARIANT_TYPE_DOUBLE) || !isfinite(g_variant_get_double(a)))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "setRods takes a number, 0 (out) to 100 (in)");
			return NULL;
		}
		self->rods = CLAMP(g_variant_get_double(a), 0.0, 100.0);
		if (self->rods < 100.0)
			self->scrammed = FALSE;
		return g_variant_ref_sink(g_variant_new_double(self->rods));
	}
	*handled = FALSE;
	return NULL;
}

static guint16
craft_reactor_block_state(
	CraftBlockEntity *entity
){
	return CRAFT_REACTOR(entity)->power > 0.01 ? CRAFT_MACHINE_STATE_RUNNING : 0;
}

static void
craft_reactor_save(
	CraftBlockEntity *entity,
	GVariantDict     *state
){
	CraftReactor *self = CRAFT_REACTOR(entity);

	CRAFT_BLOCK_ENTITY_CLASS(craft_reactor_parent_class)->save(entity, state);
	g_variant_dict_insert(state, "temp", "d", self->temp);
	g_variant_dict_insert(state, "power", "d", self->power);
	g_variant_dict_insert(state, "rods", "d", self->rods);
	g_variant_dict_insert(state, "auto-scram", "b", self->auto_scram);
	g_variant_dict_insert(state, "water", "d", self->water);
	g_variant_dict_insert(state, "steam", "d", self->steam);
}

static void
craft_reactor_load(
	CraftBlockEntity *entity,
	GVariant         *state
){
	CraftReactor *self = CRAFT_REACTOR(entity);
	gdouble v;

	CRAFT_BLOCK_ENTITY_CLASS(craft_reactor_parent_class)->load(entity, state);
	if (g_variant_lookup(state, "temp", "d", &v) && isfinite(v))
		self->temp = CLAMP(v, AMBIENT, MELT_C - 1.0);
	if (g_variant_lookup(state, "power", "d", &v) && isfinite(v))
		self->power = CLAMP(v, 0.0, FUEL_SLOTS * ROD_MW);
	if (g_variant_lookup(state, "rods", "d", &v) && isfinite(v))
		self->rods = CLAMP(v, 0.0, 100.0);
	g_variant_lookup(state, "auto-scram", "b", &self->auto_scram);
	if (g_variant_lookup(state, "water", "d", &v) && isfinite(v))
		self->water = CLAMP(v, 0.0, WATER_TANK);
	if (g_variant_lookup(state, "steam", "d", &v) && isfinite(v))
		self->steam = CLAMP(v, 0.0, STEAM_TANK);
}

static void
craft_reactor_class_init(
	CraftReactorClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	be->kind = "reactor";
	be->tick = craft_reactor_tick;
	be->describe = craft_reactor_describe;
	be->action = craft_reactor_action;
	be->accepts = craft_reactor_accepts;
	be->call = craft_reactor_call;
	be->block_state = craft_reactor_block_state;
	be->save = craft_reactor_save;
	be->load = craft_reactor_load;
}

static void
craft_reactor_init(
	CraftReactor *self
){
	self->temp = AMBIENT;
	self->rods = 100.0;
	self->auto_scram = TRUE;
}

/**
 * craft_reactor_new: (skip)
 * @items: the item registry
 *
 * Returns: (transfer full): a reactor, its rods all in
 */
CraftBlockEntity *
craft_reactor_new(
	CraftItemRegistry *items
){
	CraftReactor *self = g_object_new(CRAFT_TYPE_REACTOR, NULL);

	craft_block_entity_set_inventory(CRAFT_BLOCK_ENTITY(self), craft_inventory_new(FUEL_SLOTS, items));
	return CRAFT_BLOCK_ENTITY(self);
}

/**
 * craft_reactor_get_temperature:
 * @self: a reactor
 *
 * Returns: its core's temperature, °C
 */
gdouble
craft_reactor_get_temperature(
	CraftReactor *self
){
	g_return_val_if_fail(CRAFT_IS_REACTOR(self), 0.0);
	return self->temp;
}

/**
 * craft_reactor_get_power:
 * @self: a reactor
 *
 * Returns: the heat it makes, MW
 */
gdouble
craft_reactor_get_power(
	CraftReactor *self
){
	g_return_val_if_fail(CRAFT_IS_REACTOR(self), 0.0);
	return self->power;
}

/**
 * craft_reactor_set_rods:
 * @self: a reactor
 * @inserted: 0 (out) to 100 (all in)
 */
void
craft_reactor_set_rods(
	CraftReactor *self,
	gdouble       inserted
){
	g_return_if_fail(CRAFT_IS_REACTOR(self));
	if (isfinite(inserted))
		self->rods = CLAMP(inserted, 0.0, 100.0);
}

/* ── corium ──────────────────────────────────────────────────────────── */

struct _CraftCorium
{
	CraftBlockEntity parent_instance;
	guint            ticks;
};

G_DEFINE_FINAL_TYPE(CraftCorium, craft_corium, CRAFT_TYPE_BLOCK_ENTITY)

static void
craft_corium_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftCorium *self = CRAFT_CORIUM(entity);
	gint x;
	gint y;
	gint z;

	if (++self->ticks % 20 != 1)
		return;
	craft_block_entity_get_position(entity, &x, &y, &z);
	source_set(ctx->server, x, y, z, CORIUM_RAD);
}

static void
craft_corium_class_init(
	CraftCoriumClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	be->kind = "corium";
	be->tick = craft_corium_tick;
}

static void
craft_corium_init(
	CraftCorium *self
){
	(void)self;
}

/**
 * craft_corium_new: (skip)
 *
 * Returns: (transfer full): corium: radiation while it is loaded
 */
CraftBlockEntity *
craft_corium_new(void)
{
	return g_object_new(CRAFT_TYPE_CORIUM, NULL);
}

/**
 * craft_nuclear_block_changed: (skip)
 * @self: the server
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @old_id: what was there
 *
 * A reactor or corium dug out stops being a source at once.
 */
void
craft_nuclear_block_changed(
	CraftServer *self,
	gint         x,
	gint         y,
	gint         z,
	guint16      old_id
){
	const gchar *name = lrg_voxel_block_registry_get_name(self->registry, old_id);

	if (g_strcmp0(name, "reactor_core") == 0 || g_strcmp0(name, "corium") == 0)
		source_set(self, x, y, z, 0.0);
}

/* ── /reactor ────────────────────────────────────────────────────────── */

/**
 * craft_nuclear_command: (skip)
 * @self: the server
 * @from: (nullable): the player (NULL: the console)
 * @op: whether they are an operator
 * @argc: the arguments after /reactor
 * @argv: (array length=argc): them
 *
 * /reactor X Y Z: a reactor's state; operators also: rods N, water N
 * (adds water), auto on|off.  The global tick: the regions rest, so the
 * reactor's block entity is safe to read and change here.
 */
void
craft_nuclear_command(
	CraftServer   *self,
	CraftSession  *from,
	gboolean       op,
	gint           argc,
	gchar        **argv
){
	gint p[3];
	gint i;
	CraftChunkPos c;
	gint64 skey;
	CraftTickRegion *r;
	CraftBlockEntity *be;
	CraftReactor *re;
	g_autofree gchar *line = NULL;

	if (argc < 3)
	{
		craft_server_reply(self, from, "reactor: X Y Z [rods N | water N | auto on|off]");
		return;
	}
	for (i = 0; i < 3; i++)
		p[i] = (gint)g_ascii_strtoll(argv[i], NULL, 10);
	craft_chunk_pos_from_block(p[0], p[1], p[2], &c);
	skey = craft_server_section_of_chunk(self, c.x, c.z);
	r = g_hash_table_lookup(self->section_owner, &skey);
	be = (r != NULL) ? craft_region_block_entity_at(r, p[0], p[1], p[2]) : NULL;
	if (be == NULL || !CRAFT_IS_REACTOR(be))
	{
		craft_server_reply(self, from, "reactor: there is no reactor there (or it is not loaded)");
		return;
	}
	re = CRAFT_REACTOR(be);
	if (argc >= 5 && !op)
	{
		craft_server_reply(self, from, "reactor: only operators change a reactor by command");
		return;
	}
	if (argc >= 5 && g_strcmp0(argv[3], "rods") == 0)
	{
		re->rods = CLAMP(g_ascii_strtod(argv[4], NULL), 0.0, 100.0);
		if (!isfinite(re->rods))
			re->rods = 100.0;
		re->scrammed = FALSE;
	}
	else if (argc >= 5 && g_strcmp0(argv[3], "water") == 0)
	{
		gdouble add = g_ascii_strtod(argv[4], NULL);

		if (isfinite(add))
			re->water = CLAMP(re->water + add, 0.0, WATER_TANK);
	}
	else if (argc >= 5 && g_strcmp0(argv[3], "auto") == 0)
		re->auto_scram = (g_strcmp0(argv[4], "on") == 0);
	line = g_strdup_printf("reactor: %.0f C, %.2f MW, rods %.0f %%%s, water %.0f mB, boiling %.0f mB/s, automatic SCRAM %s%s",
	                       re->temp, re->power, re->rods, re->scrammed ? " (SCRAM)" : "", re->water, re->boiling,
	                       re->auto_scram ? "on" : "off", re->melted ? ", MELTED DOWN" : "");
	craft_server_reply(self, from, line);
}
