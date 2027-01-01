/* craft-world-mode.c - world modes (0.54): the running mode, its default
 * hooks, the context they get, and the registries mods extend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A CraftWorldMode runs a world's mode (craft-world-mode-table.c resolves
 * its settings).  The server calls its hooks where the game makes a
 * decision a mode may want to change: a player joining, dying and coming
 * back, monsters spawning, a block placed or broken.  The base class's
 * hooks do what the settings say, so most modes are data only.  A mode
 * file's `class:` names a subclass a mod registered
 * (craft_world_mode_register_class()) for what data cannot say; it
 * overrides only the hooks it cares about, and can chain up.
 *
 * Hooks get a CraftModeContext: the server and, for player hooks, the
 * player, with functions to read and change what is safe from the thread
 * the hook runs on (the player's region's).  Mods never see sessions or
 * regions themselves.
 *
 * Mob kinds are named for spawn tables and /summon through a registry a
 * mod can add to (craft_mob_kind_register()): the game's kinds are there
 * from the start.
 */

#include "craft-server-private.h"

#include <math.h>
#include <string.h>

/* ── the class registry ─────────────────────────────────────────────── */

static GMutex      registry_lock;
static GHashTable *mode_classes;   /* name → GType */
static GHashTable *mob_kinds;      /* kind → MobKind */

typedef struct
{
	CraftMobFactory factory;
	gpointer        user_data;
} MobKind;

/**
 * craft_world_mode_register_class:
 * @name: the name mode files use in `class:`
 * @type: a #CraftWorldMode subclass
 *
 * Makes a subclass available to mode files.  A later registration of the
 * same name replaces the earlier one.  Thread-safe.
 */
void
craft_world_mode_register_class(
	const gchar *name,
	GType        type
){
	g_return_if_fail(name != NULL && *name != '\0');
	g_return_if_fail(g_type_is_a(type, CRAFT_TYPE_WORLD_MODE));
	g_mutex_lock(&registry_lock);
	if (mode_classes == NULL)
		mode_classes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_hash_table_replace(mode_classes, g_strdup(name), GSIZE_TO_POINTER(type));
	g_mutex_unlock(&registry_lock);
}

/**
 * craft_world_mode_lookup_class:
 * @name: a `class:` name
 *
 * Returns: the registered subclass, or %G_TYPE_INVALID
 */
GType
craft_world_mode_lookup_class(
	const gchar *name
){
	GType t = G_TYPE_INVALID;

	g_mutex_lock(&registry_lock);
	if (mode_classes != NULL && name != NULL)
		t = (GType)GPOINTER_TO_SIZE(g_hash_table_lookup(mode_classes, name));
	g_mutex_unlock(&registry_lock);
	return t;
}

/* ── the mode ────────────────────────────────────────────────────────── */

typedef struct
{
	CraftWorldModeSettings *settings;   /* (owned) */
} CraftWorldModePrivate;

G_DEFINE_TYPE_WITH_PRIVATE(CraftWorldMode, craft_world_mode, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_SETTINGS,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

/* gives a kit through the context */
static void
give_kit(
	const GPtrArray  *kit,
	CraftModeContext *ctx
){
	guint i;

	for (i = 0; kit != NULL && i < kit->len; i++)
	{
		const CraftWorldModeKitItem *k = g_ptr_array_index(kit, i);

		craft_mode_context_give(ctx, k->item, k->count);
	}
}

static void
default_player_joined(
	CraftWorldMode   *self,
	CraftModeContext *ctx,
	gboolean          first_time
){
	const CraftWorldModeSettings *s = craft_world_mode_get_settings(self);

	if (s->intro != NULL && *s->intro != '\0')
		craft_mode_context_tell(ctx, s->intro);
	/* (the weapons of the first kit before the knife of the other: the better one
	 * is what one has in hand, 0.119) */
	if (first_time)
	{
		give_kit(s->start_kit, ctx);
		give_kit(s->respawn_kit, ctx);
	}
}

static CraftDeathRule
default_player_died(
	CraftWorldMode   *self,
	CraftModeContext *ctx
){
	(void)ctx;
	return craft_world_mode_get_settings(self)->death;
}

static void
default_player_respawn(
	CraftWorldMode   *self,
	CraftModeContext *ctx
){
	give_kit(craft_world_mode_get_settings(self)->respawn_kit, ctx);
}

/* what the city generator calls a spot: below ground first (0.69: "sewer",
 * "subway", "station", "basement:…"), else what stands there */
static gchar *
place_of(
	CraftServer   *server,
	const gdouble *at
){
	gint x = (gint)floor(at[0]);
	gint z = (gint)floor(at[2]);
	gchar *what;

	if (server->generator == NULL)
		return NULL;
	what = craft_world_generator_city_under(server->generator, x, (gint)floor(at[1]), z);
	return (what != NULL) ? what : craft_world_generator_city_at(server->generator, x, z);
}

/*
 * The default spawn tick: with no spawn table, nothing (the game's own
 * spawning goes on).  With one, it replaces the game's monsters: a weighted
 * pick of the lines that fit the hour, a group of them 24 to 48 blocks
 * from a player, up to eight hostile mobs a player in the region.  A line
 * with a zone spawns only where the city generator's description of the
 * spot has it (0.57).
 */
static gboolean
default_spawn_tick(
	CraftWorldMode   *self,
	CraftModeContext *ctx
){
	const CraftWorldModeSettings *s = craft_world_mode_get_settings(self);
	gboolean night = craft_mode_context_is_night(ctx);
	guint total = 0;
	guint i;
	guint roll;
	gdouble danger = 1.0;
	gdouble at[3];

	if (s->spawns == NULL || s->spawns->len == 0)
		return FALSE;
	/* an endless line's zones are more or less dangerous (0.75) */
	if (ctx->server->generator != NULL && ctx->region->sessions->len > 0)
	{
		const CraftSession *one = g_ptr_array_index(ctx->region->sessions, 0);

		craft_world_generator_zone_at(ctx->server->generator, (gint)floor(one->pos[0]), (gint)floor(one->pos[2]), NULL, &danger);
	}
	/* (the server may keep monsters off whatever the mode says: ignored here until 0.78) */
	if (!s->monsters || !ctx->server->spawn_monsters || craft_mode_context_count_mobs(ctx, TRUE) >= (night ? s->crowd_night : s->crowd) * danger * MAX(1u, ctx->region->sessions->len))
		return TRUE;
	for (i = 0; i < s->spawns->len; i++)
	{
		const CraftWorldModeSpawn *sp = g_ptr_array_index(s->spawns, i);

		if (g_strcmp0(sp->time, "any") == 0 || g_strcmp0(sp->time, night ? "night" : "day") == 0)
			total += sp->weight;
	}
	if (total == 0)
		return TRUE;
	roll = craft_mode_context_random(ctx) % total;
	for (i = 0; i < s->spawns->len; i++)
	{
		const CraftWorldModeSpawn *sp = g_ptr_array_index(s->spawns, i);
		guint n;

		if (g_strcmp0(sp->time, "any") != 0 && g_strcmp0(sp->time, night ? "night" : "day") != 0)
			continue;
		if (roll >= sp->weight)
		{
			roll -= sp->weight;
			continue;
		}
		/* (0.96) further than they see: at 24 blocks a rifleman shot as he appeared */
		if (!craft_mode_context_find_spawn(ctx, 32.0, 64.0, &at[0], &at[1], &at[2]))
			return TRUE;
		/* a line with a zone (0.57) spawns only where the city generator says
		 * so: "street", "lot:downtown", "village", "wilderness" (any part of
		 * craft_world_generator_city_at()'s description); worlds of other
		 * kinds have no zones, so such a line never spawns there */
		if (sp->zone != NULL && g_strcmp0(sp->zone, "any") != 0)
		{
			g_autofree gchar *what = place_of(ctx->server, at);

			if (what == NULL || strstr(what, sp->zone) == NULL)
				return TRUE;
		}
		for (n = 0; n < sp->group; n++)
			craft_mode_context_spawn(ctx, sp->mob, at[0] + (gdouble)(n % 3) - 1.0, at[1], at[2] + (gdouble)(n / 3) - 1.0);
		return TRUE;
	}
	return TRUE;
}

static gboolean
default_can_build(
	CraftWorldMode   *self,
	CraftModeContext *ctx,
	gint              x,
	gint              y,
	gint              z,
	const gchar      *block,
	gboolean          placing
){
	(void)self;
	(void)ctx;
	(void)x;
	(void)y;
	(void)z;
	(void)block;
	(void)placing;
	return TRUE;
}

static void
default_block_broken(
	CraftWorldMode   *self,
	CraftModeContext *ctx,
	gint              x,
	gint              y,
	gint              z,
	const gchar      *block
){
	(void)self;
	(void)ctx;
	(void)x;
	(void)y;
	(void)z;
	(void)block;
}

static gchar *
default_describe(
	CraftWorldMode *self
){
	const CraftWorldModeSettings *s = craft_world_mode_get_settings(self);

	return g_strdup_printf("%s (%s)%s%s%s%s", s->label, s->name, s->extends != NULL ? ", built on " : "",
	                       s->extends != NULL ? s->extends : "", *s->description != '\0' ? ": " : "", s->description);
}

static void
craft_world_mode_set_property(
	GObject      *object,
	guint         prop_id,
	const GValue *value,
	GParamSpec   *pspec
){
	CraftWorldModePrivate *priv = craft_world_mode_get_instance_private(CRAFT_WORLD_MODE(object));

	switch (prop_id)
	{
	case PROP_SETTINGS:
		g_clear_pointer(&priv->settings, craft_world_mode_settings_unref);
		priv->settings = g_value_dup_boxed(value);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
craft_world_mode_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	CraftWorldModePrivate *priv = craft_world_mode_get_instance_private(CRAFT_WORLD_MODE(object));

	switch (prop_id)
	{
	case PROP_SETTINGS:
		g_value_set_boxed(value, priv->settings);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
craft_world_mode_finalize(
	GObject *object
){
	CraftWorldModePrivate *priv = craft_world_mode_get_instance_private(CRAFT_WORLD_MODE(object));

	g_clear_pointer(&priv->settings, craft_world_mode_settings_unref);
	G_OBJECT_CLASS(craft_world_mode_parent_class)->finalize(object);
}

static void
craft_world_mode_class_init(
	CraftWorldModeClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->set_property = craft_world_mode_set_property;
	object_class->get_property = craft_world_mode_get_property;
	object_class->finalize = craft_world_mode_finalize;
	klass->player_joined = default_player_joined;
	klass->player_died = default_player_died;
	klass->player_respawn = default_player_respawn;
	klass->spawn_tick = default_spawn_tick;
	klass->can_build = default_can_build;
	klass->block_broken = default_block_broken;
	klass->describe = default_describe;

	/**
	 * CraftWorldMode:settings:
	 *
	 * The mode's resolved settings (construct-only).
	 */
	props[PROP_SETTINGS] = g_param_spec_boxed("settings", "Settings", "The mode's resolved settings",
	                                          CRAFT_TYPE_WORLD_MODE_SETTINGS,
	                                          G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, props);
}

static void
craft_world_mode_init(
	CraftWorldMode *self
){
	(void)self;
}

/**
 * craft_world_mode_new:
 * @settings: a mode's resolved settings
 * @error: return location for a #GError
 *
 * Makes the mode: of the class its settings name (which a mod must have
 * registered), or the base class.
 *
 * Returns: (transfer full) (nullable): the mode, %NULL with @error set when
 *   its class is not registered
 */
CraftWorldMode *
craft_world_mode_new(
	CraftWorldModeSettings  *settings,
	GError                 **error
){
	GType type = CRAFT_TYPE_WORLD_MODE;

	g_return_val_if_fail(settings != NULL, NULL);
	if (settings->class_name != NULL)
	{
		type = craft_world_mode_lookup_class(settings->class_name);
		if (type == G_TYPE_INVALID)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_MOD,
			            "world mode %s: class \"%s\" is not registered (is its mod loaded?)", settings->name,
			            settings->class_name);
			return NULL;
		}
	}
	return g_object_new(type, "settings", settings, NULL);
}

/**
 * craft_world_mode_get_settings:
 * @self: a mode
 *
 * Returns: (transfer none): its settings (immutable)
 */
const CraftWorldModeSettings *
craft_world_mode_get_settings(
	CraftWorldMode *self
){
	CraftWorldModePrivate *priv;

	g_return_val_if_fail(CRAFT_IS_WORLD_MODE(self), NULL);
	priv = craft_world_mode_get_instance_private(self);
	return priv->settings;
}

/**
 * craft_world_mode_get_name:
 * @self: a mode
 *
 * Returns: (transfer none): its name
 */
const gchar *
craft_world_mode_get_name(
	CraftWorldMode *self
){
	g_return_val_if_fail(CRAFT_IS_WORLD_MODE(self), NULL);
	return craft_world_mode_get_settings(self)->name;
}

/* ── the context ─────────────────────────────────────────────────────── */

/**
 * craft_mode_context_get_server:
 * @ctx: a hook's context
 *
 * Returns: (transfer none): the server
 */
CraftServer *
craft_mode_context_get_server(
	CraftModeContext *ctx
){
	g_return_val_if_fail(ctx != NULL, NULL);
	return ctx->server;
}

/**
 * craft_mode_context_get_player:
 * @ctx: a hook's context
 *
 * Returns: (transfer none) (nullable): the player the hook is about, or
 *   %NULL (a spawn tick)
 */
const gchar *
craft_mode_context_get_player(
	CraftModeContext *ctx
){
	g_return_val_if_fail(ctx != NULL, NULL);
	return ctx->session != NULL ? ctx->session->name : NULL;
}

/**
 * craft_mode_context_get_position:
 * @ctx: a hook's context
 * @x: (out) (optional): the player's X (feet)
 * @y: (out) (optional): Y
 * @z: (out) (optional): Z
 *
 * Returns: whether there is a player to have a position
 */
gboolean
craft_mode_context_get_position(
	CraftModeContext *ctx,
	gdouble          *x,
	gdouble          *y,
	gdouble          *z
){
	g_return_val_if_fail(ctx != NULL, FALSE);
	if (ctx->session == NULL)
		return FALSE;
	if (x != NULL)
		*x = ctx->session->pos[0];
	if (y != NULL)
		*y = ctx->session->pos[1];
	if (z != NULL)
		*z = ctx->session->pos[2];
	return TRUE;
}

/**
 * craft_mode_context_get_cause:
 * @ctx: a hook's context
 *
 * Returns: (transfer none) (nullable): for player_died, what killed them
 *   ("fall", "zombie", "player:Name", ...), else %NULL
 */
const gchar *
craft_mode_context_get_cause(
	CraftModeContext *ctx
){
	g_return_val_if_fail(ctx != NULL, NULL);
	return ctx->cause;
}

/**
 * craft_mode_context_is_night:
 * @ctx: a hook's context
 *
 * Returns: whether it is night in the world
 */
gboolean
craft_mode_context_is_night(
	CraftModeContext *ctx
){
	guint64 day_tick;

	g_return_val_if_fail(ctx != NULL, FALSE);
	day_tick = craft_server_get_level_time(ctx->server) % 24000;
	return day_tick >= 13000 && day_tick < 23000;
}

/**
 * craft_mode_context_random:
 * @ctx: a hook's context
 *
 * Returns: a random number from the region's own generator (no locks)
 */
guint32
craft_mode_context_random(
	CraftModeContext *ctx
){
	g_return_val_if_fail(ctx != NULL, 0);
	if (ctx->region == NULL)
		return g_random_int();
	/* xorshift32, the region's spawning generator */
	ctx->region->rng ^= ctx->region->rng << 13;
	ctx->region->rng ^= ctx->region->rng >> 17;
	ctx->region->rng ^= ctx->region->rng << 5;
	return ctx->region->rng;
}

/**
 * craft_mode_context_give:
 * @ctx: a player hook's context
 * @item: an item's name
 * @count: how many
 *
 * Puts items into the player's inventory; what does not fit falls at
 * their feet (when they are in a region).  An unknown item gives nothing.
 *
 * Returns: how many went into the inventory
 */
guint
craft_mode_context_give(
	CraftModeContext *ctx,
	const gchar      *item,
	guint             count
){
	guint16 id;
	guint given = 0;

	g_return_val_if_fail(ctx != NULL, 0);
	if (ctx->session == NULL || item == NULL || count == 0)
		return 0;
	id = craft_item_registry_lookup(ctx->server->items, item);
	if (id == CRAFT_ITEM_NONE)
	{
		g_warning("world mode: no item called \"%s\" to give", item);
		return 0;
	}
	/* 0.68: a rig or a pack is put on when nothing is worn there, so what
	 * comes after it has somewhere to go */
	if (count == 1 && craft_grid_inv_put_on(ctx->server, ctx->session, id))
		return 1;
	while (count > 0)
	{
		CraftItemStack st = { 0, 0, 0, 0 };
		guint left;

		st.item = id;
		st.count = (guint16)MIN(count, 64u);
		count -= st.count;
		left = craft_session_give_item(ctx->server, ctx->region, ctx->session, &st);
		given += st.count - left;
	}
	ctx->session->inv_dirty = TRUE;
	return given;
}

/**
 * craft_mode_context_tell:
 * @ctx: a player hook's context
 * @text: a line for the player's chat
 */
void
craft_mode_context_tell(
	CraftModeContext *ctx,
	const gchar      *text
){
	g_return_if_fail(ctx != NULL);
	if (ctx->session != NULL && text != NULL)
		craft_session_send(ctx->session, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", text));
}

/**
 * craft_mode_context_count_mobs:
 * @ctx: a spawn or player hook's context
 * @hostile: count hostile mobs, else animals and other mobs
 *
 * Those who hold or fight over a town's district (0.77) are not counted.
 *
 * Returns: how many living mobs of that sort the region holds
 */
guint
craft_mode_context_count_mobs(
	CraftModeContext *ctx,
	gboolean          hostile
){
	guint n = 0;
	guint i;

	g_return_val_if_fail(ctx != NULL, 0);
	for (i = 0; ctx->region != NULL && i < ctx->region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(ctx->region->entities, i);

		/* (0.77) who patrols or fights over a district is counted there; were
		 * they counted here, a held town would have no monsters */
		if (CRAFT_IS_HUMAN(e) && craft_human_get_district(CRAFT_HUMAN(e)) != 0)
			continue;
		if (CRAFT_IS_MOB(e) && !craft_entity_is_removed(e) && craft_mob_is_hostile(CRAFT_MOB(e)) == (hostile ? TRUE : FALSE))
			n++;
	}
	return n;
}

/* a cell a mob can stand in: solid under it, two clear (air) above */
static gboolean
standable(
	CraftServer     *server,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	LrgVoxelWorld *w = region->world;

	if (!lrg_voxel_world_has_chunk(w, x >> CRAFT_CHUNK_SHIFT, (y - 1) >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT) ||
	    !lrg_voxel_world_has_chunk(w, x >> CRAFT_CHUNK_SHIFT, (y + 1) >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT))
		return FALSE;
	return lrg_voxel_block_registry_is_collidable(server->registry, lrg_voxel_world_get_voxel(w, x, y - 1, z)) &&
	       lrg_voxel_world_get_voxel(w, x, y, z) == LRG_VOXEL_AIR && lrg_voxel_world_get_voxel(w, x, y + 1, z) == LRG_VOXEL_AIR;
}

#define SEEN_WITHIN (48.0)   /* what appears nearer than this must be out of sight */

/* whether a player near enough would see something appear at a place */
static gboolean
in_view(
	CraftModeContext *ctx,
	gdouble           x,
	gdouble           y,
	gdouble           z
){
	guint i;

	for (i = 0; i < ctx->region->sessions->len; i++)
	{
		const CraftSession *s = g_ptr_array_index(ctx->region->sessions, i);
		gdouble from[3] = { s->pos[0], s->pos[1] + 1.6, s->pos[2] };
		gdouble to[3] = { x, y + 1.5, z };
		gdouble d = sqrt((to[0] - from[0]) * (to[0] - from[0]) + (to[1] - from[1]) * (to[1] - from[1]) + (to[2] - from[2]) * (to[2] - from[2]));
		gint steps = MAX(1, (gint)ceil(d));
		gint k;

		if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR || d > SEEN_WITHIN)
			continue;
		for (k = 1; k < steps; k++)
		{
			gdouble f = (gdouble)k / steps;
			guint16 id = lrg_voxel_world_get_voxel(ctx->region->world, (gint)floor(from[0] + (to[0] - from[0]) * f),
			                                       (gint)floor(from[1] + (to[1] - from[1]) * f), (gint)floor(from[2] + (to[2] - from[2]) * f));

			if (id != LRG_VOXEL_AIR && lrg_voxel_block_registry_is_opaque(ctx->server->registry, id))
				break;
		}
		if (k >= steps)
			return TRUE;
	}
	return FALSE;
}

/**
 * craft_mode_context_find_spawn:
 * @ctx: a spawn or player hook's context
 * @near_min: the least distance from a player
 * @near_max: the most
 * @x: (out): a place to spawn (the cell's centre)
 * @y: (out): its feet
 * @z: (out): its Z
 *
 * Looks for ground a mob could stand on, between @near_min and @near_max
 * blocks from the context's player (or a random player of the region), in
 * a loaded chunk of the region.
 *
 * Returns: whether one was found (a few tries)
 */
gboolean
craft_mode_context_find_spawn(
	CraftModeContext *ctx,
	gdouble           near_min,
	gdouble           near_max,
	gdouble          *x,
	gdouble          *y,
	gdouble          *z
){
	CraftSession *s;
	guint attempt;
	guint tries = 12;
	gint above = 16;
	gint below = 24;

	g_return_val_if_fail(ctx != NULL && x != NULL && y != NULL && z != NULL, FALSE);
	if (ctx->region == NULL || ctx->region->sessions->len == 0)
		return FALSE;
	s = ctx->session != NULL ? ctx->session
	    : g_ptr_array_index(ctx->region->sessions, craft_mode_context_random(ctx) % ctx->region->sessions->len);
	near_max = MAX(near_max, near_min + 1.0);
	/* 0.69: for a player in a sewer or the subway, look along their own level
	 * (the street above would always win), and longer: tunnels are narrow */
	if (ctx->server->generator != NULL)
	{
		g_autofree gchar *under = craft_world_generator_city_under(ctx->server->generator, (gint)floor(s->pos[0]),
		                                                          (gint)floor(s->pos[1] + 0.5), (gint)floor(s->pos[2]));

		if (under != NULL && strstr(under, "basement") == NULL)
		{
			above = 3;
			below = 4;
			tries = 32;
		}
	}
	for (attempt = 0; attempt < tries; attempt++)
	{
		gdouble a = (craft_mode_context_random(ctx) % 6283) / 1000.0;
		gdouble r = near_min + (craft_mode_context_random(ctx) % (guint)((near_max - near_min) * 100.0)) / 100.0;
		gint cx = (gint)floor(s->pos[0] + cos(a) * r);
		gint cz = (gint)floor(s->pos[2] + sin(a) * r);
		gint cy;

		if (craft_dimension_at(cx, cz) != craft_dimension_at(s->pos[0], s->pos[2]))
			continue;
		for (cy = (gint)floor(s->pos[1]) + above; cy > (gint)floor(s->pos[1]) - below; cy--)
			if (standable(ctx->server, ctx->region, cx, cy, cz))
			{
				/* (0.96) not before anybody's eyes, unless it is far off */
				if (in_view(ctx, cx + 0.5, cy, cz + 0.5))
					break;
				*x = cx + 0.5;
				*y = cy;
				*z = cz + 0.5;
				return TRUE;
			}
	}
	return FALSE;
}

/**
 * craft_mode_context_spawn:
 * @ctx: a spawn or player hook's context
 * @kind: a registered mob kind (craft_mob_kind_list())
 * @x: where (feet)
 * @y: Y
 * @z: Z
 *
 * Spawns a mob into the context's region.  The place must be in that
 * region's loaded chunks.
 *
 * Returns: whether it spawned (an unknown kind or a place outside the
 *   region does not)
 */
gboolean
craft_mode_context_spawn(
	CraftModeContext *ctx,
	const gchar      *kind,
	gdouble           x,
	gdouble           y,
	gdouble           z
){
	g_autoptr(CraftEntity) e = NULL;

	g_return_val_if_fail(ctx != NULL, FALSE);
	if (ctx->region == NULL || !isfinite(x) || !isfinite(y) || !isfinite(z) ||
	    !lrg_voxel_world_has_chunk(ctx->region->world, (gint)floor(x) >> CRAFT_CHUNK_SHIFT, (gint)floor(y) >> CRAFT_CHUNK_SHIFT,
	                               (gint)floor(z) >> CRAFT_CHUNK_SHIFT))
		return FALSE;
	/* nothing spawns in a hideout (0.59), and nothing hostile near one just back in the world (0.96) */
	{
		gdouble at[3] = { x, y, z };

		if (craft_hideout_safe(ctx->server, at))
			return FALSE;
	}
	e = craft_mob_kind_new(kind);
	if (e == NULL)
		return FALSE;
	{
		gdouble at[3] = { x, y, z };

		/* (0.97) nobody armed by the door everyone comes in by, however long one stands there */
		if (CRAFT_IS_MOB(e) && craft_mob_is_hostile(CRAFT_MOB(e)) &&
		    (craft_player_quiet_near(ctx->region, at) || (CRAFT_IS_HUMAN(e) && craft_territory_by_the_door(ctx->server, at[0], at[2]))))
			return FALSE;
	}
	craft_entity_set_position(e, x, y, z);
	craft_region_spawn(ctx->server, ctx->region, e);
	return TRUE;
}

/* ── mob kinds ───────────────────────────────────────────────────────── */

static CraftEntity *
builtin_mob(
	const gchar *kind,
	gpointer     user_data
){
	(void)user_data;
	if (g_str_has_prefix(kind, "zombie"))
		return craft_zombies_new(kind);
	if (g_strcmp0(kind, "spider") == 0)
		return craft_mob_new(CRAFT_TYPE_SPIDER);
	if (g_strcmp0(kind, "ash_wraith") == 0)
		return craft_mob_new(CRAFT_TYPE_ASH_WRAITH);
	if (g_strcmp0(kind, "magma_brute") == 0)
		return craft_mob_new(CRAFT_TYPE_MAGMA_BRUTE);
	if (g_strcmp0(kind, "scrap_golem") == 0)
		return craft_mob_new(CRAFT_TYPE_SCRAP_GOLEM);
	if (g_strcmp0(kind, "sentinel") == 0)
		return craft_mob_new(CRAFT_TYPE_SENTINEL);
	if (g_strcmp0(kind, "cinder_crawler") == 0)
		return craft_mob_new(CRAFT_TYPE_CINDER_CRAWLER);
	if (g_strcmp0(kind, "cinder_colossus") == 0)
		return craft_mob_new(CRAFT_TYPE_CINDER_COLOSSUS);
	if (g_strcmp0(kind, "cow") == 0 || g_strcmp0(kind, "pig") == 0 || g_strcmp0(kind, "sheep") == 0 ||
	    g_strcmp0(kind, "chicken") == 0)
		return craft_animals_new(kind);
	return NULL;
}

/* the game's own kinds, registered once */
static void
ensure_builtin_kinds(void)
{
	static const gchar *const kinds[] = {
		"zombie", "zombie_runner", "zombie_brute", "zombie_screamer", "zombie_crawler", "spider", "ash_wraith", "magma_brute", "scrap_golem", "sentinel", "cinder_crawler", "cinder_colossus",
		"cow", "pig", "sheep", "chicken"
	};
	guint i;

	/* the caller holds registry_lock */
	if (mob_kinds != NULL)
		return;
	mob_kinds = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	for (i = 0; i < G_N_ELEMENTS(kinds); i++)
	{
		MobKind *k = g_new0(MobKind, 1);

		k->factory = builtin_mob;
		g_hash_table_replace(mob_kinds, g_strdup(kinds[i]), k);
	}
}

/**
 * craft_mob_kind_register:
 * @kind: the kind's name (what spawn tables and /summon say)
 * @factory: (scope forever): makes one
 * @user_data: (closure factory): passed to @factory
 *
 * Adds (or replaces) a mob kind.  Thread-safe; @factory may run on any
 * region thread.
 */
void
craft_mob_kind_register(
	const gchar     *kind,
	CraftMobFactory  factory,
	gpointer         user_data
){
	MobKind *k;

	g_return_if_fail(kind != NULL && *kind != '\0' && factory != NULL);
	k = g_new0(MobKind, 1);
	k->factory = factory;
	k->user_data = user_data;
	g_mutex_lock(&registry_lock);
	ensure_builtin_kinds();
	g_hash_table_replace(mob_kinds, g_strdup(kind), k);
	g_mutex_unlock(&registry_lock);
}

/**
 * craft_mob_kind_is_taken: (skip)
 * @kind: a name
 * @factory: whose it would be
 *
 * Returns: whether @kind is registered with another factory
 */
gboolean
craft_mob_kind_is_taken(
	const gchar     *kind,
	CraftMobFactory  factory
){
	MobKind *k;
	gboolean taken;

	g_mutex_lock(&registry_lock);
	ensure_builtin_kinds();
	k = g_hash_table_lookup(mob_kinds, kind);
	taken = k != NULL && k->factory != factory;
	g_mutex_unlock(&registry_lock);
	return taken;
}

/**
 * craft_mob_kind_new:
 * @kind: a mob kind's name
 *
 * Returns: (transfer full) (nullable): a new mob of that kind, at full
 *   health and not yet placed, or %NULL for a kind nobody registered
 */
CraftEntity *
craft_mob_kind_new(
	const gchar *kind
){
	MobKind copy;
	MobKind *k;

	if (kind == NULL)
		return NULL;
	g_mutex_lock(&registry_lock);
	ensure_builtin_kinds();
	k = g_hash_table_lookup(mob_kinds, kind);
	if (k != NULL)
		copy = *k;
	g_mutex_unlock(&registry_lock);
	/* made outside the lock: a factory may itself look kinds up */
	return (k != NULL) ? copy.factory(kind, copy.user_data) : NULL;
}

/**
 * craft_mob_kind_list:
 *
 * Returns: (transfer full) (array zero-terminated=1): every registered
 *   mob kind, sorted
 */
gchar **
craft_mob_kind_list(void)
{
	GPtrArray *out = g_ptr_array_new();
	GHashTableIter iter;
	gpointer key;

	g_mutex_lock(&registry_lock);
	ensure_builtin_kinds();
	g_hash_table_iter_init(&iter, mob_kinds);
	while (g_hash_table_iter_next(&iter, &key, NULL))
		g_ptr_array_add(out, g_strdup(key));
	g_mutex_unlock(&registry_lock);
	g_ptr_array_sort_values(out, (GCompareFunc)g_strcmp0);
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

/* ── the server's side (private) ─────────────────────────────────────── */

typedef struct
{
	gint   kind;      /* 0 died, 1 respawned */
	gchar *player;
	gchar *cause;
} ModeEvent;

static void
mode_event_free(
	gpointer data
){
	ModeEvent *e = data;

	g_free(e->player);
	g_free(e->cause);
	g_free(e);
}

static void
queue_event(
	CraftServer *self,
	gint         kind,
	const gchar *player,
	const gchar *cause
){
	ModeEvent *e;

	if (self->mode_events == NULL)
		return;
	e = g_new0(ModeEvent, 1);
	e->kind = kind;
	e->player = g_strdup(player);
	e->cause = g_strdup(cause);
	g_async_queue_push(self->mode_events, e);
}

/**
 * craft_server_mode_start: (skip)
 * @self: the server
 * @fresh: the world is being made now
 * @error: return location for a #GError
 *
 * Resolves the world's mode and makes it run.  A new world whose
 * generator is "mode" takes the mode's (survival's is overworld4), and its
 * players' game mode is the mode's when it names one.  An unknown mode
 * (a mod's, removed) refuses to start the world rather than run it by
 * other rules.
 *
 * Returns: whether the mode runs
 */
gboolean
craft_server_mode_start(
	CraftServer  *self,
	gboolean      fresh,
	GError      **error
){
	g_autoptr(CraftWorldModeSettings) settings = NULL;
	CraftWorldMode *mode;
	CraftWorldMode *old;

	g_return_val_if_fail(self->mode_table != NULL, FALSE);
	if (self->level->mode == NULL || *self->level->mode == '\0')
	{
		g_free(self->level->mode);
		self->level->mode = g_strdup("survival");
	}
	settings = craft_world_mode_table_resolve(self->mode_table, self->level->mode, error);
	if (settings == NULL)
	{
		g_prefix_error(error, "this world's mode: ");
		return FALSE;
	}
	mode = craft_world_mode_new(settings, error);
	if (mode == NULL)
		return FALSE;            /* one that ran goes on */
	/* the portal's thread may look at any moment: there is always one */
	old = self->world_mode;
	g_atomic_pointer_set(&self->world_mode, mode);
	g_clear_object(&old);
	if (self->mode_events == NULL)
		self->mode_events = g_async_queue_new_full(mode_event_free);
	if (g_strcmp0(self->level->generator, "mode") == 0 || self->level->generator == NULL)
	{
		g_free(self->level->generator);
		self->level->generator = g_strdup(settings->generator != NULL ? settings->generator : "overworld4");
	}
	if (fresh && self->new_level == NULL && settings->default_gamemode != NULL)
		craft_game_mode_from_string(settings->default_gamemode, &self->level->game_mode);
	/* the systems a mode switches off (and, read again, back on) */
	self->spawn_monsters = settings->monsters && craft_config_get_boolean(self->config, "server.gameplay.spawn_monsters");
	self->spawn_animals = settings->animals && craft_config_get_boolean(self->config, "server.gameplay.spawn_animals");
	g_message("world mode: %s (%s)", settings->label, settings->name);
	craft_guide_start(self);
	return TRUE;
}

/**
 * craft_server_mode_free: (skip)
 * @self: the server
 */
void
craft_server_mode_free(
	CraftServer *self
){
	g_clear_object(&self->world_mode);
	g_clear_object(&self->mode_table);
	g_clear_pointer(&self->mode_events, g_async_queue_unref);
}

/**
 * craft_server_mode_settings: (skip)
 * @self: the server
 *
 * Returns: (transfer none) (nullable): the running mode's settings
 */
const CraftWorldModeSettings *
craft_server_mode_settings(
	CraftServer *self
){
	CraftWorldMode *mode = g_atomic_pointer_get(&self->world_mode);

	return (mode != NULL) ? craft_world_mode_get_settings(mode) : NULL;
}

/**
 * craft_server_mode_player_joined: (skip)
 * @self: the server
 * @s: the player, not yet in a region (the global tick)
 * @first_time: they have never been in the world
 */
void
craft_server_mode_player_joined(
	CraftServer  *self,
	CraftSession *s,
	gboolean      first_time
){
	CraftModeContext ctx = { self, NULL, s, NULL };

	if (self->world_mode == NULL)
		return;
	CRAFT_WORLD_MODE_GET_CLASS(self->world_mode)->player_joined(self->world_mode, &ctx, first_time);
}

/**
 * craft_server_mode_player_died: (skip)
 * @self: the server
 * @region: the player's region (its thread)
 * @s: the player, just dead
 *
 * Returns: what happens to what they carried
 */
CraftDeathRule
craft_server_mode_player_died(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftModeContext ctx = { self, region, s, s->last_hurt_by };
	CraftDeathRule rule = CRAFT_DEATH_RULE_DROP;

	if (self->world_mode != NULL)
		rule = CRAFT_WORLD_MODE_GET_CLASS(self->world_mode)->player_died(self->world_mode, &ctx);
	queue_event(self, 0, s->name, s->last_hurt_by);
	return (rule >= CRAFT_DEATH_RULE_DROP && rule <= CRAFT_DEATH_RULE_KEEP) ? rule : CRAFT_DEATH_RULE_DROP;
}

/**
 * craft_server_mode_player_respawned: (skip)
 * @self: the server
 * @region: (nullable): the player's region
 * @s: the player, alive again
 */
void
craft_server_mode_player_respawned(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftModeContext ctx = { self, region, s, NULL };

	if (self->world_mode != NULL)
		CRAFT_WORLD_MODE_GET_CLASS(self->world_mode)->player_respawn(self->world_mode, &ctx);
	queue_event(self, 1, s->name, NULL);
}

/**
 * craft_server_mode_spawn_tick: (skip)
 * @self: the server
 * @region: a region with players (its thread), once a second
 *
 * Returns: whether the mode spawned for the region this second (the
 *   game's own monsters then stay away)
 */
gboolean
craft_server_mode_spawn_tick(
	CraftServer     *self,
	CraftTickRegion *region
){
	CraftModeContext ctx = { self, region, NULL, NULL };

	if (self->world_mode == NULL)
		return FALSE;
	return CRAFT_WORLD_MODE_GET_CLASS(self->world_mode)->spawn_tick(self->world_mode, &ctx);
}

/**
 * craft_server_mode_can_build: (skip)
 * @self: the server
 * @region: the player's region
 * @s: the player
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @block: the block placed or broken
 * @placing: placing rather than breaking
 *
 * Returns: whether the mode allows it (a refusal tells the player)
 */
gboolean
craft_server_mode_can_build(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gint             x,
	gint             y,
	gint             z,
	guint16          block,
	gboolean         placing
){
	CraftModeContext ctx = { self, region, s, NULL };

	/* a bunker along the endless line that is still shut (0.76).  The bricks
	 * its tunnel is lined with may go: on the first lines they stand before
	 * the reader, the dials and the levers, and lead nowhere else (0.97) */
	if (s->mode != CRAFT_GAME_MODE_CREATIVE &&
	    (placing || g_strcmp0(self->level->generator, "mainline") != 0 ||
	     g_strcmp0(lrg_voxel_block_registry_get_name(self->registry, block), "stone_bricks") != 0) &&
	    craft_train_sites_guards(self, x, y, z))
	{
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "Too thick for that. There has to be a way to open the door."));
		return FALSE;
	}
	if (self->world_mode == NULL)
		return TRUE;
	if (CRAFT_WORLD_MODE_GET_CLASS(self->world_mode)->can_build(self->world_mode, &ctx, x, y, z,
	                                                             lrg_voxel_block_registry_get_name(self->registry, block),
	                                                             placing))
		return TRUE;
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)",
	                                              placing ? "You can't build that here." : "You can't break that here."));
	return FALSE;
}

/**
 * craft_server_mode_block_broken: (skip)
 * @self: the server
 * @region: the player's region
 * @s: the player
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @block: what was there
 */
void
craft_server_mode_block_broken(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gint             x,
	gint             y,
	gint             z,
	guint16          block
){
	CraftModeContext ctx = { self, region, s, NULL };

	if (self->world_mode != NULL)
		CRAFT_WORLD_MODE_GET_CLASS(self->world_mode)->block_broken(self->world_mode, &ctx, x, y, z,
		                                                           lrg_voxel_block_registry_get_name(self->registry, block));
}

/**
 * craft_server_mode_global_tick: (skip)
 * @self: the server
 *
 * The global tick: the queued died and respawned events become signals,
 * and once a second mode-tick.
 */
void
craft_server_mode_global_tick(
	CraftServer *self
){
	ModeEvent *e;

	if (self->mode_events == NULL)
		return;
	while ((e = g_async_queue_try_pop(self->mode_events)) != NULL)
	{
		craft_server_emit_mode_event(self, e->kind, e->player, e->cause);
		mode_event_free(e);
	}
	if (++self->mode_ticks % MAX(self->tick_rate, 1u) == 0)
		craft_server_emit_mode_event(self, 2, NULL, NULL);
}

/**
 * craft_server_mode_command: (skip)
 * @self: the server
 * @from: (nullable): who typed it (NULL: the console)
 * @op: an operator
 * @argc: words
 * @argv: the words after /mode
 *
 * /mode: the world's mode; /mode list: every mode; /mode info NAME: one.
 */
void
craft_server_mode_command(
	CraftServer   *self,
	CraftSession  *from,
	gboolean       op,
	gint           argc,
	gchar        **argv
){
	GString *out = g_string_new(NULL);

	(void)op;
	if (argc == 0 && self->world_mode != NULL)
	{
		g_autofree gchar *line = CRAFT_WORLD_MODE_GET_CLASS(self->world_mode)->describe(self->world_mode);

		g_string_append_printf(out, "This world's mode: %s", line);
	}
	else if (argc >= 1 && g_strcmp0(argv[0], "list") == 0 && self->mode_table != NULL)
	{
		g_auto(GStrv) names = craft_world_mode_table_list(self->mode_table);
		guint i;

		g_string_append(out, "World modes:");
		for (i = 0; names[i] != NULL; i++)
			g_string_append_printf(out, "%s %s", i > 0 ? "," : "", names[i]);
	}
	else if (argc >= 2 && g_strcmp0(argv[0], "info") == 0 && self->mode_table != NULL)
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(CraftWorldModeSettings) s = craft_world_mode_table_resolve(self->mode_table, argv[1], &error);

		if (s == NULL)
			g_string_append_printf(out, "mode: %s", error->message);
		else
			g_string_append_printf(out, "%s (%s)%s%s: %s generator %s, %s inventory, death %s, water %s, warmth %s, bases %s",
			                       s->label, s->name, s->extends != NULL ? ", built on " : "", s->extends != NULL ? s->extends : "",
			                       s->description, s->generator != NULL ? s->generator : "overworld4",
			                       s->inventory == CRAFT_INVENTORY_SYSTEM_GRID ? "grid" : "classic",
			                       s->death == CRAFT_DEATH_RULE_BODY ? "body" : s->death == CRAFT_DEATH_RULE_KEEP ? "keep" : "drop",
			                       s->need_water ? "on" : "off", s->need_warmth ? "on" : "off",
			                       s->bases == CRAFT_BASE_RULE_HIDEOUT ? "hideout" : s->bases == CRAFT_BASE_RULE_NONE ? "none" : "claims");
	}
	else
		g_string_append(out, "usage: /mode, /mode list, /mode info NAME (a world keeps the mode it was made with)");
	if (from != NULL)
		craft_session_send(from, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", out->str));
	else
		g_message("%s", out->str);
	g_string_free(out, TRUE);
}
