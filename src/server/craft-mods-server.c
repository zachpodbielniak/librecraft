/* craft-mods-server.c - the server's mods: starting, /mods, reloading (0.81)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A mod's data comes in three sorts:
 *
 *   - Built again whole whenever a mod is switched on or off or reloaded:
 *     recipes, smelting, the recipe book, loot, contracts, the towns'
 *     goods, world modes and guides.  All of it is read and checked first
 *     (ModData), next to what is running; only then does the mod's code
 *     change, and only when that worked is the new data put in.  So a
 *     mistake in a mod changes nothing.
 *   - Read once when the server starts: train cars and their rooms,
 *     factions and loadouts.  Trains, people and packets hold these by
 *     number.  A change to them is refused until a restart.
 *   - Buildings and places along the line: copied into a world when it is
 *     made (craft_world_generator_collect_extras()); no change reaches a
 *     world that is there.
 *
 * Threads: everything here runs on the global tick, between region ticks,
 * except the compiler: gcc takes a second or two, so a reload compiles on
 * a thread of its own first and is finished by craft_server_mods_tick().
 * The portal's thread reads the recipe index and the mode's settings when
 * it likes: ones that are replaced are kept until the server goes.
 */

#include "librecraft.h"
#include "craft-server-private.h"

#include <string.h>
#include <yaml-glib.h>

typedef struct
{
	gchar     *id;
	gchar     *who;        /* (nullable) the player to answer; %NULL: the console */
	CraftMod  *mod;        /* (owned) */
	gboolean   enable;     /* switch it on, not reload it */
	GError    *error;      /* (nullable) what the compiler said */
	gint       done;       /* atomic */
	GThread   *thread;
	CraftModHost *host;    /* (unowned) */
} Job;

struct _CraftServerMods
{
	CraftWorldMods *choices;     /* the world's mods.yaml */
	GHashTable     *fixed;       /* id → fingerprint of what was read at the start */
	GPtrArray      *stock;       /* ids whose train cars are in the tables, in order */
	GPtrArray      *retired;     /* (element-type GObject) what other threads may still read */
	Job            *job;         /* (nullable) one at a time */
};

/* everything that is built again when a mod changes */
typedef struct
{
	CraftRecipeBook     *recipes;
	CraftSmeltingTable  *smelting;
	CraftRecipeIndex    *index;
	GHashTable          *loot;
	GPtrArray           *contracts;
	GArray              *goods;
	CraftWorldModeTable *modes;
} ModData;

static void
mod_data_free(
	ModData *d
){
	if (d == NULL)
		return;
	g_clear_object(&d->recipes);
	g_clear_object(&d->smelting);
	g_clear_object(&d->index);
	g_clear_pointer(&d->loot, g_hash_table_unref);
	g_clear_pointer(&d->contracts, g_ptr_array_unref);
	g_clear_pointer(&d->goods, g_array_unref);
	g_clear_object(&d->modes);
	g_free(d);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ModData, mod_data_free)

static void
job_free(
	Job *job
){
	g_free(job->id);
	g_free(job->who);
	g_clear_object(&job->mod);
	g_clear_error(&job->error);
	g_free(job);
}

static void say(CraftServer *self, CraftSession *to, const gchar *format, ...) G_GNUC_PRINTF(3, 4);

static void
say(
	CraftServer   *self,
	CraftSession  *to,
	const gchar   *format,
	...
){
	g_autofree gchar *text = NULL;
	va_list args;

	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);
	if (to != NULL)
		craft_session_send(to, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", text));
	else if (self->capture != NULL)
		g_string_append_printf(self->capture, "%s\n", text);
	else
		g_message("%s", text);
}

/* ── the data ────────────────────────────────────────────────────────── */

/* one mod's part of @d; with an error some of it may be in already */
static gboolean
add_mod(
	CraftServer  *self,
	ModData      *d,
	CraftMod     *mod,
	GError      **error
){
	const gchar *dir = craft_mod_get_directory(mod);
	g_autofree gchar *smelting = g_build_filename(dir, "smelting.yaml", NULL);
	g_autofree gchar *loot = g_build_filename(dir, "loot.yaml", NULL);
	g_autofree gchar *quests = g_build_filename(dir, "quests.yaml", NULL);
	g_autofree gchar *jobs = g_build_filename(dir, "jobs.yaml", NULL);
	g_autofree gchar *modes = g_build_filename(dir, "modes", NULL);
	g_autoptr(CraftRecipeBook) book = craft_recipe_book_load(self->items, dir, error);

	if (book == NULL)
		return FALSE;
	craft_recipe_book_merge(d->recipes, book);
	if (g_file_test(smelting, G_FILE_TEST_EXISTS))
	{
		g_autoptr(CraftSmeltingTable) table = craft_smelting_table_load(self->items, smelting, error);

		if (table == NULL)
			return FALSE;
		craft_smelting_table_merge(d->smelting, table);
	}
	return craft_recipe_index_load_dir(d->index, dir, FALSE, error) &&
	       (!g_file_test(loot, G_FILE_TEST_EXISTS) || craft_nature_loot_add(self, d->loot, loot, error)) &&
	       (!g_file_test(quests, G_FILE_TEST_EXISTS) || craft_quests_templates_add(self, d->contracts, quests, TRUE, error)) &&
	       (!g_file_test(jobs, G_FILE_TEST_EXISTS) || craft_jobs_goods_add(self, d->goods, jobs, TRUE, error)) &&
	       (!g_file_test(modes, G_FILE_TEST_IS_DIR) || craft_world_mode_table_load_dir(d->modes, modes, error));
}

/* every mode a mod brings must resolve, with what it extends */
static gboolean
check_modes(
	ModData      *d,
	CraftMod     *mod,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(craft_mod_get_directory(mod), "modes", NULL);
	g_autoptr(GDir) dir = g_dir_open(path, 0, NULL);
	const gchar *name;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *mode = NULL;
		g_autoptr(CraftWorldModeSettings) s = NULL;

		if (*name == '.' || !g_str_has_suffix(name, ".yaml"))
			continue;
		mode = g_strndup(name, strlen(name) - 5);
		s = craft_world_mode_table_resolve(d->modes, mode, error);
		if (s == NULL)
			return FALSE;
	}
	return TRUE;
}

static ModData *
base_data(
	CraftServer  *self,
	GError      **error
){
	g_autoptr(ModData) d = g_new0(ModData, 1);
	g_autofree gchar *loot = g_build_filename(craft_get_data_dir(), "loot.yaml", NULL);
	g_autofree gchar *quests = g_build_filename(craft_get_data_dir(), "quests.yaml", NULL);
	g_autofree gchar *jobs = g_build_filename(craft_get_data_dir(), "jobs.yaml", NULL);
	g_autofree gchar *modes = g_build_filename(craft_get_data_dir(), "modes", NULL);
	g_autoptr(GError) local = NULL;

	d->recipes = craft_recipe_book_load(self->items, NULL, error);
	if (d->recipes == NULL)
		return NULL;
	d->smelting = craft_smelting_table_load(self->items, NULL, error);
	if (d->smelting == NULL)
		return NULL;
	d->index = craft_recipe_index_new();
	d->loot = craft_nature_loot_new();
	d->contracts = craft_quests_templates_new();
	d->goods = craft_jobs_goods_new();
	if (!craft_recipe_index_load_dir(d->index, NULL, TRUE, error) ||
	    (g_file_test(loot, G_FILE_TEST_EXISTS) && !craft_nature_loot_add(self, d->loot, loot, error)))
		return NULL;
	if (g_file_test(quests, G_FILE_TEST_EXISTS) && !craft_quests_templates_add(self, d->contracts, quests, FALSE, &local))
		g_warning("%s", local->message);
	g_clear_error(&local);
	if (!craft_jobs_goods_add(self, d->goods, jobs, FALSE, &local))
		g_message("librecraft: %s", local->message);
	g_clear_error(&local);
	d->modes = craft_world_mode_table_new();
	if (!craft_world_mode_table_load_dir(d->modes, modes, &local))
		g_warning("world modes: %s", local->message);
	/* survival always exists: a data directory without modes/ still runs the game */
	if (!craft_world_mode_table_has(d->modes, "survival"))
		craft_world_mode_table_add_data(d->modes, "survival",
		                                "label: Survival\ndescription: Gather, craft and survive the night.\n", NULL);
	return g_steal_pointer(&d);
}

/*
 * build_data:
 * @mods: (element-type CraftMod): whose data to add to the game's
 * @strict: (nullable): the mod that is being changed
 *
 * A mistake in @strict is an error.  One in another mod leaves that mod's
 * data out with a message: it was wrong before, too.
 */
static ModData *
build_data(
	CraftServer  *self,
	GPtrArray    *mods,
	CraftMod     *strict,
	GError      **error
){
	g_autoptr(GHashTable) broken = g_hash_table_new(g_direct_hash, g_direct_equal);
	guint i;

	for (;;)
	{
		g_autoptr(ModData) d = base_data(self, error);
		CraftMod *bad = NULL;

		if (d == NULL)
			return NULL;
		for (i = 0; bad == NULL && mods != NULL && i < mods->len; i++)
		{
			CraftMod *m = g_ptr_array_index(mods, i);
			g_autoptr(GError) local = NULL;

			if (g_hash_table_contains(broken, m) || (add_mod(self, d, m, &local) && check_modes(d, m, &local)))
				continue;
			if (m == strict)
			{
				g_propagate_error(error, g_steal_pointer(&local));
				return NULL;
			}
			g_warning("mod %s: its data is left out: %s", craft_mod_get_id(m), local->message);
			bad = m;
		}
		if (bad == NULL)
		{
			craft_recipe_index_finish(d->index);
			return g_steal_pointer(&d);
		}
		/* from the start without it, so that nothing half-read stays in */
		g_hash_table_add(broken, bad);
	}
}

/* puts @d in the place of what is there; the regions are idle */
static void
install_data(
	CraftServer *self,
	ModData     *d
){
	g_clear_object(&self->recipes);
	self->recipes = g_steal_pointer(&d->recipes);
	if (self->smelting == NULL)
		self->smelting = g_steal_pointer(&d->smelting);
	else
		craft_smelting_table_take(self->smelting, d->smelting);   /* furnaces hold it */
	if (self->recipe_index != NULL)
		g_ptr_array_add(self->mod_state->retired, self->recipe_index);
	g_atomic_pointer_set(&self->recipe_index, g_steal_pointer(&d->index));
	g_clear_pointer(&self->recipes_wire, g_variant_unref);
	self->recipes_wire = g_variant_ref_sink(craft_recipe_index_serialize(self->recipe_index));
	if (self->loot != NULL)
		g_hash_table_unref(self->loot);
	self->loot = g_steal_pointer(&d->loot);
	if (self->quests != NULL)
		craft_quests_set_templates(self, g_steal_pointer(&d->contracts));
	if (self->jobs != NULL)
		craft_jobs_set_goods(self, g_steal_pointer(&d->goods));
	g_clear_object(&self->mode_table);
	self->mode_table = g_steal_pointer(&d->modes);
}

/* ── the start ───────────────────────────────────────────────────────── */

/* a mod's command table entries go with it */
static void
on_mod_stopped(
	CraftModHost *host,
	CraftMod     *mod,
	gpointer      user_data
){
	(void)host;
	craft_server_drop_mod_commands(CRAFT_SERVER(user_data), craft_mod_get_id(mod));
}

static gboolean
has_file(
	CraftMod    *mod,
	const gchar *file
){
	g_autofree gchar *path = g_build_filename(craft_mod_get_directory(mod), file, NULL);

	return g_file_test(path, G_FILE_TEST_IS_REGULAR);
}

/*
 * try_cars:
 *
 * Whether a mod's train cars and rooms go onto the tables: both the
 * server and each client read them, so the mod must be on both sides.
 */
static gboolean
try_cars(
	CraftMod                *mod,
	CraftRollingStockTable  *stock,
	CraftCamperTable        *rooms,
	GError                 **error
){
	guint n = craft_rolling_stock_table_get_count(stock);
	CraftVehicleTable *vehicles;
	gboolean ok;
	guint i;

	if (craft_mod_get_side(mod) != CRAFT_MOD_SIDE_BOTH)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "it has train cars, which clients draw: its side must be `both`");
		return FALSE;
	}
	if (!craft_rolling_stock_table_add_dir(stock, craft_mod_get_directory(mod), FALSE, error) ||
	    !craft_camper_table_add_dir(rooms, craft_mod_get_directory(mod), error))
		return FALSE;
	/* what runs in them; two mods' rooms of one name were told apart above */
	vehicles = craft_vehicle_table_load(NULL, error);
	ok = vehicles != NULL && craft_vehicle_table_add_rooms(vehicles, craft_mod_get_directory(mod), error);
	craft_vehicle_table_free(vehicles);
	if (!ok)
		return FALSE;
	for (i = n; i < craft_rolling_stock_table_get_count(stock); i++)
	{
		const CraftRollingStock *rs = craft_rolling_stock_table_get(stock, i);

		if (rs->room && !craft_camper_table_has(rooms, rs->name))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "the car %s has `room: true` and no room in car-rooms.yaml", rs->name);
			return FALSE;
		}
	}
	return TRUE;
}

/**
 * craft_server_mods_discover: (skip)
 * @self: the server, its blocks and items loaded
 * @error: return location for a #GError
 *
 * Finds the world's mods and settles whose train cars there are.  Before
 * anything reads data that mods add to.
 *
 * Returns: %FALSE only when the game's own data is broken
 */
gboolean
craft_server_mods_discover(
	CraftServer  *self,
	GError      **error
){
	CraftServerMods *st = g_new0(CraftServerMods, 1);
	g_auto(GStrv) configured = NULL;
	g_auto(GStrv) paths = NULL;
	g_auto(GStrv) off = NULL;
	g_auto(GStrv) disabled = NULL;
	g_autofree gchar *cache = g_build_filename(g_get_user_cache_dir(), "librecraft", "mods", NULL);
	GPtrArray *found;
	guint i;

	st->choices = craft_world_mods_load(self->world_dir);
	st->fixed = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	st->stock = g_ptr_array_new_with_free_func(g_free);
	st->retired = g_ptr_array_new_with_free_func(g_object_unref);
	self->mod_state = st;
	if (!craft_config_get_boolean(self->config, "server.mods.enabled"))
		return TRUE;
	configured = craft_config_get_string_list(self->config, "server.mods.paths");
	off = craft_config_get_string_list(self->config, "server.mods.disabled");
	paths = craft_mod_dup_search_paths((const gchar * const *)configured);
	disabled = craft_world_mods_dup_disabled(st->choices, (const gchar * const *)off);
	self->mods = craft_mod_host_new(CRAFT_MOD_SIDE_SERVER, G_OBJECT(self), cache);
	craft_mod_host_set_stopped_func(self->mods, on_mod_stopped, self);
	craft_mod_host_discover(self->mods, (const gchar * const *)paths, (const gchar * const *)disabled);

	found = craft_mod_host_get_found(self->mods);
	for (i = 0; i < found->len; i++)
	{
		CraftMod *m = g_ptr_array_index(found, i);

		g_hash_table_replace(st->fixed, g_strdup(craft_mod_get_id(m)), craft_mod_dup_fixed_fingerprint(m));
	}
	/* whose cars fit: each tried after the ones that did */
	for (i = 0; i < found->len; i++)
	{
		CraftMod *m = g_ptr_array_index(found, i);
		CraftRollingStockTable *stock;
		CraftCamperTable *rooms;
		g_autoptr(GError) local = NULL;
		gboolean ok;
		guint k;

		if (craft_mod_get_status(m) != CRAFT_MOD_STATUS_FOUND || (!has_file(m, "rolling-stock.yaml") && !has_file(m, "car-rooms.yaml")))
			continue;
		stock = craft_rolling_stock_table_load(NULL, error);
		rooms = (stock != NULL) ? craft_camper_table_load(NULL, self->registry, error) : NULL;
		if (rooms == NULL)
		{
			craft_rolling_stock_table_free(stock);
			return FALSE;
		}
		for (k = 0, ok = TRUE; ok && k < st->stock->len; k++)
			ok = try_cars(craft_mod_host_find(self->mods, g_ptr_array_index(st->stock, k)), stock, rooms, &local);
		if (ok && try_cars(m, stock, rooms, &local))
			g_ptr_array_add(st->stock, g_strdup(craft_mod_get_id(m)));
		else
		{
			g_warning("mod %s not loaded: %s", craft_mod_get_id(m), local->message);
			craft_mod_host_set_failed(self->mods, m, local);
		}
		craft_rolling_stock_table_free(stock);
		craft_camper_table_free(rooms);
	}
	return TRUE;
}

/**
 * craft_server_mod_data_dirs: (skip)
 * @self: the server
 * @file: (nullable): only mods that have this file, one both sides read
 *
 * Returns: (transfer full) (element-type filename): the directories of the
 *   mods in this world, in the order everything merges them
 */
GPtrArray *
craft_server_mod_data_dirs(
	CraftServer *self,
	const gchar *file
){
	GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
	GPtrArray *found = (self->mods != NULL) ? craft_mod_host_get_found(self->mods) : NULL;
	guint i;

	for (i = 0; found != NULL && i < found->len; i++)
	{
		CraftMod *m = g_ptr_array_index(found, i);

		if ((craft_mod_get_status(m) == CRAFT_MOD_STATUS_FOUND || craft_mod_get_status(m) == CRAFT_MOD_STATUS_RUNNING) &&
		    (file == NULL || has_file(m, file)))
			g_ptr_array_add(out, g_strdup(craft_mod_get_directory(m)));
	}
	return out;
}

/**
 * craft_server_mods_start: (skip)
 * @self: the server, everything of the game's loaded
 * @error: return location for a #GError
 *
 * Runs the mods' code and joins their data to the game's.
 *
 * Returns: %FALSE only when the game's own data is broken
 */
gboolean
craft_server_mods_start(
	CraftServer  *self,
	GError      **error
){
	g_autoptr(ModData) d = NULL;

	if (self->mods != NULL)
		craft_mod_host_start_found(self->mods);
	d = build_data(self, craft_server_get_mods(self), NULL, error);
	if (d == NULL)
		return FALSE;
	install_data(self, d);
	return TRUE;
}

/**
 * craft_server_mods_make_world: (skip)
 * @self: the server, a new world's level settled
 * @error: return location for a #GError
 *
 * Gives a new world its copy of the mods' buildings and places.
 *
 * Returns: whether it could be written
 */
gboolean
craft_server_mods_make_world(
	CraftServer  *self,
	GError      **error
){
	gint n = craft_world_generator_collect_extras(self->registry, self->level->generator, craft_server_get_mods(self), self->world_dir, error);

	if (n > 0)
		g_message("the new world has %d buildings and places of its mods", n);
	return n >= 0;
}

/**
 * craft_server_mods_describe_stock: (skip)
 * @self: the server
 *
 * Returns: (transfer floating): `a(ss)`: each mod whose train cars are in
 *   the tables, in order, with the fingerprint a client's must have
 */
GVariant *
craft_server_mods_describe_stock(
	CraftServer *self
){
	GVariantBuilder b;
	guint i;

	g_variant_builder_init(&b, G_VARIANT_TYPE("a(ss)"));
	for (i = 0; self->mod_state != NULL && i < self->mod_state->stock->len; i++)
	{
		const gchar *id = g_ptr_array_index(self->mod_state->stock, i);

		g_variant_builder_add(&b, "(ss)", id, g_hash_table_lookup(self->mod_state->fixed, id));
	}
	return g_variant_builder_end(&b);
}

/**
 * craft_server_mods_free: (skip)
 * @self: the server, stopped
 */
void
craft_server_mods_free(
	CraftServer *self
){
	CraftServerMods *st = self->mod_state;

	if (st == NULL)
		return;
	if (st->job != NULL)
	{
		g_thread_join(st->job->thread);
		job_free(st->job);
	}
	craft_world_mods_free(st->choices);
	g_hash_table_unref(st->fixed);
	g_ptr_array_unref(st->stock);
	g_ptr_array_unref(st->retired);
	g_clear_pointer(&self->mod_state, g_free);
}

/**
 * craft_server_check_mod:
 * @config: a configuration (the defaults will do)
 * @dir: (type filename): a mod's directory
 * @problems: (element-type utf8): what is wrong is added here, a line each
 *
 * Checks a mod without running it: the manifest, that its code compiles,
 * and all its data against the game's, as the server would read it.
 *
 * Returns: (transfer full) (nullable): the mod, or %NULL when its
 *   manifest does not read
 */
CraftMod *
craft_server_check_mod(
	CraftConfig *config,
	const gchar *dir,
	GPtrArray   *problems
){
	g_autoptr(CraftServer) self = NULL;
	g_autoptr(CraftMod) mod = NULL;
	g_autoptr(CraftModHost) host = NULL;
	g_autoptr(GPtrArray) mods = g_ptr_array_new();
	g_autoptr(GPtrArray) buildings = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) sites = g_ptr_array_new_with_free_func(g_free);
	g_autofree gchar *cache = g_build_filename(g_get_user_cache_dir(), "librecraft", "mods", NULL);
	g_autoptr(GError) error = NULL;
	ModData *d;
	guint i;

	g_return_val_if_fail(CRAFT_IS_CONFIG(config) && dir != NULL && problems != NULL, NULL);
	mod = craft_mod_new_from_directory(dir, &error);
	if (mod == NULL)
	{
		g_ptr_array_add(problems, g_strdup(error->message));
		return NULL;
	}
	/* a server that never starts: only its registries are used */
	self = craft_server_new(config, dir);
	self->registry = craft_blocks_load(NULL, &error);
	self->items = (self->registry != NULL) ? craft_item_registry_load(self->registry, NULL, &error) : NULL;
	if (self->items == NULL)
	{
		g_ptr_array_add(problems, g_strdup(error->message));
		return g_steal_pointer(&mod);
	}
	/* 1. the code */
	host = craft_mod_host_new(craft_mod_get_side(mod), NULL, cache);
	if (!craft_mod_host_prepare(host, mod, &error))
		g_ptr_array_add(problems, g_strdup_printf("code: %s", error->message));
	g_clear_error(&error);
	/* 2. recipes, loot, contracts, modes, ... */
	g_ptr_array_add(mods, mod);
	d = build_data(self, mods, mod, &error);
	if (d == NULL)
		g_ptr_array_add(problems, g_strdup(error->message));
	mod_data_free(d);
	g_clear_error(&error);
	/* 3. train cars */
	if (has_file(mod, "rolling-stock.yaml") || has_file(mod, "car-rooms.yaml"))
	{
		CraftRollingStockTable *stock = craft_rolling_stock_table_load(NULL, &error);
		CraftCamperTable *rooms = (stock != NULL) ? craft_camper_table_load(NULL, self->registry, &error) : NULL;

		if (rooms == NULL || !try_cars(mod, stock, rooms, &error))
			g_ptr_array_add(problems, g_strdup(error->message));
		g_clear_error(&error);
		craft_camper_table_free(rooms);
		craft_rolling_stock_table_free(stock);
	}
	/* 4. people */
	craft_people_check_files(self, dir, problems);
	/* 5. models, over the game's (only clients read them) */
	{
		g_autoptr(CraftModelTable) models = craft_model_table_load(NULL, self->registry, &error);

		if (models == NULL || !craft_model_table_add_dir(models, dir, &error))
			g_ptr_array_add(problems, g_strdup(error->message));
		g_clear_error(&error);
	}
	/* 6. guides, beside the game's (one may build on another) */
	{
		g_autofree gchar *own = g_build_filename(dir, "guides", NULL);
		g_autofree gchar *game = g_build_filename(craft_get_data_dir(), "guides", NULL);
		const gchar *dirs[3];
		g_autoptr(GHashTable) tags = craft_item_tags_load(self->items, NULL, NULL);
		g_autoptr(GDir) list = g_dir_open(own, 0, NULL);
		const gchar *name;

		dirs[0] = game;
		dirs[1] = own;
		dirs[2] = NULL;
		while (list != NULL && (name = g_dir_read_name(list)) != NULL)
		{
			g_autofree gchar *plain = NULL;
			CraftGuide *guide;

			if (*name == '.' || !g_str_has_suffix(name, ".yaml"))
				continue;
			plain = g_strndup(name, strlen(name) - 5);
			guide = craft_guide_load(dirs, plain, tags, &error);
			if (guide == NULL)
				g_ptr_array_add(problems, g_strdup(error->message));
			else
				craft_guide_unref(guide);
			g_clear_error(&error);
		}
	}
	/* 7. cutscenes, which only clients play (0.89) */
	{
		g_autofree gchar *own = g_build_filename(dir, "cutscenes", NULL);
		g_autoptr(GHashTable) scenes = craft_cutscene_table_new();

		(void)craft_cutscene_load_dir(scenes, own, problems);
	}
	/* 8. buildings and places along the line */
	for (i = 0; i < 2; i++)
	{
		g_autofree gchar *path = g_build_filename(dir, i == 0 ? "buildings" : "sites", NULL);
		g_autoptr(GDir) list = g_dir_open(path, 0, NULL);
		GPtrArray *out = (i == 0) ? buildings : sites;
		const gchar *name;

		while (list != NULL && (name = g_dir_read_name(list)) != NULL)
			if (*name != '.' && g_str_has_suffix(name, ".yaml"))
				g_ptr_array_add(out, g_build_filename(path, name, NULL));
		g_ptr_array_sort_values(out, (GCompareFunc)g_strcmp0);
	}
	if (buildings->len + sites->len > 0 && !craft_world_generator_check_extra(self->registry, buildings, sites, &error))
		g_ptr_array_add(problems, g_strdup(error->message));
	return g_steal_pointer(&mod);
}

/* ── /mods ───────────────────────────────────────────────────────────── */

/* what running mods there would be with @mod in (or, with @without, out) */
static GPtrArray *
running_with(
	CraftServer *self,
	CraftMod    *mod,
	gboolean     without
){
	GPtrArray *found = craft_mod_host_get_found(self->mods);
	GPtrArray *out = g_ptr_array_new();
	guint i;

	for (i = 0; i < found->len; i++)
	{
		CraftMod *m = g_ptr_array_index(found, i);

		if (m == mod ? !without : craft_mod_get_status(m) == CRAFT_MOD_STATUS_RUNNING)
			g_ptr_array_add(out, m);
	}
	return out;
}

/* the new data, checked: and the world's own mode is still in it */
static ModData *
checked_data(
	CraftServer  *self,
	GPtrArray    *mods,
	CraftMod     *strict,
	GError      **error
){
	g_autoptr(ModData) d = build_data(self, mods, strict, error);
	g_autoptr(CraftWorldModeSettings) s = NULL;

	if (d == NULL)
		return NULL;
	s = craft_world_mode_table_resolve(d->modes, self->level->mode, error);
	if (s == NULL)
	{
		g_prefix_error(error, "this world runs in the mode %s: ", self->level->mode);
		return NULL;
	}
	if (s->class_name != NULL && craft_world_mode_lookup_class(s->class_name) == G_TYPE_INVALID)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_MOD, "this world runs in the mode %s: no mod here registers its class \"%s\"",
		            self->level->mode, s->class_name);
		return NULL;
	}
	return g_steal_pointer(&d);
}

/* puts new data in and tells everyone */
static void
use_data(
	CraftServer *self,
	ModData     *d
){
	g_autoptr(GError) error = NULL;
	GHashTableIter iter;
	gpointer v;

	install_data(self, d);
	/* the mode and its guide, as they are now */
	if (self->world_mode != NULL)
		g_ptr_array_add(self->mod_state->retired, g_object_ref(self->world_mode));
	if (!craft_server_mode_start(self, FALSE, &error))
		g_warning("%s", error->message);
	/* everyone's recipe book */
	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		craft_session_send(v, craft_packet_new(CRAFT_PACKET_RECIPES, g_variant_new("(@" CRAFT_RECIPE_INDEX_VARIANT_TYPE ")",
		                                                                             self->recipes_wire)));
}

/* what was read at the start: is it still so on the disk? */
static gboolean
same_fixed(
	CraftServer  *self,
	CraftMod     *mod,
	GError      **error
){
	g_autofree gchar *now = craft_mod_dup_fixed_fingerprint(mod);

	if (g_strcmp0(now, g_hash_table_lookup(self->mod_state->fixed, craft_mod_get_id(mod))) == 0)
		return TRUE;
	g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT,
	            "its train cars, rooms, factions or loadouts changed: those are read when the server starts, so restart it");
	return FALSE;
}

static gboolean
has_fixed(
	CraftMod *mod
){
	return has_file(mod, "rolling-stock.yaml") || has_file(mod, "car-rooms.yaml") || has_file(mod, "factions.yaml") || has_file(mod, "loadouts.yaml");
}

/* the change itself, everything compiled already */
static gboolean
change(
	CraftServer  *self,
	const gchar  *id,
	gboolean      enable,
	GError      **error
){
	CraftMod *mod = craft_mod_host_find(self->mods, id);
	g_autoptr(GPtrArray) mods = NULL;
	g_autoptr(ModData) d = NULL;

	if (mod == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "there is no mod called %s", id);
		return FALSE;
	}
	if (!same_fixed(self, mod, error))
		return FALSE;
	mods = running_with(self, mod, FALSE);
	d = checked_data(self, mods, mod, error);
	if (d == NULL)
		return FALSE;
	if (enable ? !craft_mod_host_set_enabled(self->mods, id, TRUE, error) : !craft_mod_host_reload(self->mods, id, error))
	{
		/* neither the new nor the old one: what it had brought goes too */
		mod = craft_mod_host_find(self->mods, id);
		if (!enable && craft_mod_get_status(mod) != CRAFT_MOD_STATUS_RUNNING)
		{
			g_autoptr(GPtrArray) rest = running_with(self, mod, TRUE);
			g_autoptr(GError) local = NULL;
			g_autoptr(ModData) less = checked_data(self, rest, NULL, &local);

			if (less != NULL)
				use_data(self, less);
			else
				g_message("librecraft: mod %s stopped, and its data stays until the server does: %s", id, local->message);
		}
		return FALSE;
	}
	use_data(self, d);
	return TRUE;
}

static gpointer
compile_thread(
	gpointer data
){
	Job *job = data;

	craft_mod_host_prepare(job->host, job->mod, &job->error);
	g_atomic_int_set(&job->done, 1);
	return NULL;
}

/* how it went, to who asked and to the log */
static void
report(
	CraftServer   *self,
	CraftSession  *to,
	const gchar   *id,
	gboolean       enable,
	const GError  *error
){
	CraftMod *mod = craft_mod_host_find(self->mods, id);

	if (error != NULL)
		say(self, to, "mod %s: %s%s", id, error->message,
		    enable ? "" : (mod != NULL && craft_mod_get_status(mod) == CRAFT_MOD_STATUS_RUNNING)
		    ? " (the one that ran goes on running)" : " (it has stopped)");
	else
		say(self, to, "mod %s %s: %s", id, mod != NULL ? craft_mod_get_version(mod) : "", enable ? "on" : "reloaded");
	if (to != NULL)
		g_message("mods: %s: %s", id, error != NULL ? error->message : enable ? "on" : "reloaded");
}

static CraftSession *
session_named(
	CraftServer *self,
	const gchar *name
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, self->sessions);
	while (name != NULL && g_hash_table_iter_next(&iter, NULL, &v))
		if (g_strcmp0(((CraftSession *)v)->name, name) == 0)
			return v;
	return NULL;
}

/**
 * craft_server_mods_tick: (skip)
 * @self: the server
 *
 * The global tick: finishes a reload whose code has been compiled.
 */
void
craft_server_mods_tick(
	CraftServer *self
){
	Job *job = (self->mod_state != NULL) ? self->mod_state->job : NULL;

	if (job == NULL || !g_atomic_int_get(&job->done))
		return;
	self->mod_state->job = NULL;
	g_thread_join(job->thread);
	if (job->error == NULL)
		change(self, job->id, job->enable, &job->error);
	report(self, session_named(self, job->who), job->id, job->enable, job->error);
	job_free(job);
}

/* starts a change: compiled on a thread first when there is code */
static void
begin(
	CraftServer   *self,
	CraftSession  *from,
	const gchar   *id,
	gboolean       enable
){
	CraftMod *mod = craft_mod_host_find(self->mods, id);
	Job *job;

	if (mod == NULL)
	{
		say(self, from, "there is no mod called %s (a newly installed one is found when the server starts)", id);
		return;
	}
	if (self->mod_state->job != NULL)
	{
		say(self, from, "mod %s is still being compiled", self->mod_state->job->id);
		return;
	}
	if (!craft_mod_has_code(mod) && !has_file(mod, "mod.c"))
	{
		g_autoptr(GError) error = NULL;

		change(self, id, enable, &error);
		report(self, from, id, enable, error);
		return;
	}
	job = g_new0(Job, 1);
	job->id = g_strdup(id);
	job->who = (from != NULL) ? g_strdup(from->name) : NULL;
	job->mod = g_object_ref(mod);
	job->enable = enable;
	job->host = self->mods;
	self->mod_state->job = job;
	say(self, from, "compiling %s...", id);
	job->thread = g_thread_new("craft-mod-gcc", compile_thread, job);
}

/* remembers what an operator chose for this world */
static void
choose(
	CraftServer         *self,
	CraftSession        *from,
	const gchar         *id,
	CraftWorldModChoice  choice
){
	g_autoptr(GError) error = NULL;

	craft_world_mods_set(self->mod_state->choices, id, choice);
	if (!craft_world_mods_save(self->mod_state->choices, self->world_dir, &error))
		say(self, from, "mods.yaml: %s", error->message);
}

/**
 * craft_server_mods_forget_drop: (skip)
 * @self: the server
 *
 * `drop_missing_cars` was used up: the next change of mods.yaml must not
 * write it again.
 */
void
craft_server_mods_forget_drop(
	CraftServer *self
){
	self->mod_state->choices->drop_missing_cars = FALSE;
}

static void
list(
	CraftServer   *self,
	CraftSession  *from,
	gboolean       op
){
	GPtrArray *found = craft_mod_host_get_found(self->mods);
	guint shown = 0;
	guint i;

	for (i = 0; i < found->len; i++)
	{
		CraftMod *m = g_ptr_array_index(found, i);
		CraftModStatus st = craft_mod_get_status(m);
		g_autofree gchar *adds = NULL;

		/* players see what runs; an operator also what does not, and why */
		if (st != CRAFT_MOD_STATUS_RUNNING && !op)
			continue;
		adds = craft_mod_dup_contents(m);
		if (shown++ == 0)
			say(self, from, "mods:");
		say(self, from, "  %s %s (%s): %s%s%s", craft_mod_get_id(m), craft_mod_get_version(m), craft_mod_status_to_string(st), adds,
		    craft_mod_get_author(m) != NULL ? ", by " : "", craft_mod_get_author(m) != NULL ? craft_mod_get_author(m) : "");
		if (op && craft_mod_get_error(m) != NULL)
			say(self, from, "    %s", craft_mod_get_error(m));
	}
	if (shown == 0)
		say(self, from, "This server runs no mods.");
}

/**
 * craft_server_mods_command: (skip)
 * @self: the server
 * @from: (nullable): who typed it; %NULL for the console
 * @op: whether they are an operator
 * @argc: how many words
 * @argv: `[list]`, `on ID`, `off ID` or `reload ID`
 *
 * /mods.  Anyone may see what runs.  Nothing is installed from here: that
 * takes the server's own keyboard (`librecraft-server --install-mod`).
 */
void
craft_server_mods_command(
	CraftServer   *self,
	CraftSession  *from,
	gboolean       op,
	gint           argc,
	gchar        **argv
){
	CraftMod *mod;
	g_autoptr(GError) error = NULL;

	if (self->mods == NULL)
	{
		say(self, from, "This server runs no mods (server.mods.enabled is false).");
		return;
	}
	if (argc == 0 || (argc == 1 && g_strcmp0(argv[0], "list") == 0))
	{
		list(self, from, op);
		return;
	}
	if (!op)
	{
		say(self, from, "you need to be an operator to change mods");
		return;
	}
	if (argc != 2 || (g_strcmp0(argv[0], "on") != 0 && g_strcmp0(argv[0], "off") != 0 && g_strcmp0(argv[0], "reload") != 0))
	{
		say(self, from, "usage: /mods, /mods on ID, /mods off ID, /mods reload ID");
		return;
	}
	mod = craft_mod_host_find(self->mods, argv[1]);
	if (mod == NULL)
	{
		say(self, from, "there is no mod called %s", argv[1]);
		return;
	}
	if (g_strcmp0(argv[0], "reload") == 0)
	{
		if (craft_mod_get_status(mod) != CRAFT_MOD_STATUS_RUNNING)
			say(self, from, "mod %s does not run: /mods on %s", argv[1], argv[1]);
		else
			begin(self, from, argv[1], FALSE);
		return;
	}
	if (craft_mod_get_status(mod) == CRAFT_MOD_STATUS_OTHER_SIDE)
	{
		say(self, from, "mod %s is a client's", argv[1]);
		return;
	}
	if (self->mod_state->job != NULL)
	{
		say(self, from, "mod %s is still being compiled", self->mod_state->job->id);
		return;
	}
	/* what is read at the start: only from the next one on */
	if (has_fixed(mod))
	{
		gboolean on = g_strcmp0(argv[0], "on") == 0;

		/* off: would the world open without it? */
		if (!on)
		{
			g_autoptr(GPtrArray) rest = running_with(self, mod, TRUE);
			g_autoptr(ModData) d = checked_data(self, rest, NULL, &error);
			g_autoptr(GHashTable) cars = craft_world_mods_dup_cars(mod);
			g_autofree gchar *car = craft_railway_dup_car_of(self, cars);

			if (d == NULL || car != NULL)
			{
				if (car != NULL)
					say(self, from, "mod %s stays on: a train in this world has its car %s", argv[1], car);
				else
					say(self, from, "mod %s stays on: %s", argv[1], error->message);
				return;
			}
		}
		choose(self, from, argv[1], on ? CRAFT_WORLD_MOD_ON : CRAFT_WORLD_MOD_OFF);
		say(self, from, "mod %s has train cars or factions: it is %s in this world when the server starts again", argv[1], on ? "on" : "off");
		return;
	}
	if (g_strcmp0(argv[0], "on") == 0)
	{
		choose(self, from, argv[1], CRAFT_WORLD_MOD_ON);
		begin(self, from, argv[1], TRUE);
		return;
	}
	/* off: what is left must still run this world */
	{
		g_autoptr(GPtrArray) mods = running_with(self, mod, TRUE);
		g_autoptr(ModData) d = checked_data(self, mods, NULL, &error);

		if (d == NULL || !craft_mod_host_set_enabled(self->mods, argv[1], FALSE, &error))
		{
			say(self, from, "mod %s stays on: %s", argv[1], error->message);
			return;
		}
		choose(self, from, argv[1], CRAFT_WORLD_MOD_OFF);
		use_data(self, d);
		say(self, from, "mod %s: off", argv[1]);
	}
}
