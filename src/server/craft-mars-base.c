/* craft-mars-base.c - the lost base on Mars: its guards and its log (0.80)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The base itself is terrain (src/common/world/craft-mars-site.c).  Its
 * guards, the sentinels, take their orders from the security core in its
 * laboratory: while that block stands and a player is within 48 blocks of it,
 * there are up to three of them (five on hard): all of them when somebody comes,
 * and from then on a lost one is replaced every 15 seconds.  With the core gone none comes any more: the world itself is what
 * remembers it, nothing is saved.  Peaceful worlds have none.
 *
 * A recorder (base_log) tells the page its low state byte names, out of
 * data/mars.yaml; one that a player set down is blank.
 *
 * Threads: the region tick and the use of a block both run on the region's
 * thread; when guards last came to which base is behind a lock of its own; the pages are only read after the server has started.
 */

#define G_LOG_DOMAIN "Librecraft"

#include "librecraft.h"
#include "craft-server-private.h"

#include <math.h>
#include <yaml-glib.h>

#define NOTICE        (48.0)
#define EVERY_TICKS   (100)       /* looks around */
#define REPLACE_TICKS (300)
#define REST_TICKS    (6000)      /* nobody near for this long: a full guard again */
#define GUARDS        (3)
#define GUARDS_HARD   (5)
#define PAGES         (32)
#define SPACE         (4.0)       /* never this near to a player */

/**
 * craft_mars_base_load: (skip)
 * @self: the server
 * @error: return location for a #GError
 *
 * Reads data/mars.yaml.  Without the file every recorder is blank.
 *
 * Returns: %FALSE when the file is there and cannot be read
 */
gboolean
craft_mars_base_load(
	CraftServer  *self,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "mars.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlSequence *list = NULL;
	guint i;

	g_clear_pointer(&self->mars_logs, g_ptr_array_unref);
	self->mars_logs = g_ptr_array_new_with_free_func(g_free);
	g_ptr_array_set_size(self->mars_logs, PAGES);
	if (self->mars_guards == NULL)
		self->mars_guards = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return TRUE;
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	if (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING)
		list = yaml_mapping_get_sequence_member(yaml_node_get_mapping(root), "logs");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		gint64 page;

		if (m == NULL || !yaml_mapping_has_member(m, "page") || !yaml_mapping_has_member(m, "title") ||
		    !yaml_mapping_has_member(m, "text"))
			continue;
		page = yaml_mapping_get_int_member(m, "page");
		if (page < 1 || page >= PAGES)
			continue;
		g_free(g_ptr_array_index(self->mars_logs, (guint)page));
		g_ptr_array_index(self->mars_logs, (guint)page) =
			g_strdup_printf("%s: %s", yaml_mapping_get_string_member(m, "title"), yaml_mapping_get_string_member(m, "text"));
	}
	return TRUE;
}

/* how many sentinels are about the core, and whether anybody is near it */
static guint
guards_about(
	CraftTickRegion *region,
	const gint      *core
){
	guint n = 0;
	guint i;

	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		gdouble p[3];

		if (!CRAFT_IS_SENTINEL(e) || craft_entity_is_removed(e))
			continue;
		craft_entity_get_position(e, p);
		if (hypot(p[0] - core[0], p[2] - core[2]) < NOTICE * 1.5)
			n++;
	}
	return n;
}

/* how many may come now: a full guard to a base nobody has been near for five
 * minutes, after that one at a time */
static guint
allowed(
	CraftServer *self,
	const gint  *core,
	guint64      now,
	guint        missing
){
	gint64 key = craft_block_key(core[0], core[1], core[2]);
	guint64 *when;
	guint n = 0;

	if (missing == 0)
		return 0;
	g_mutex_lock(&self->mars_lock);
	when = g_hash_table_lookup(self->mars_guards, &key);
	if (when == NULL || now < *when || now - *when > REST_TICKS)
		n = missing;
	else if (now - *when >= REPLACE_TICKS)
		n = 1;
	if (n > 0)
	{
		if (when == NULL)
		{
			when = g_new0(guint64, 1);
			g_hash_table_insert(self->mars_guards, g_memdup2(&key, sizeof(key)), when);
		}
		*when = now;
	}
	g_mutex_unlock(&self->mars_lock);
	return n;
}

/* a free place on the base's floor, away from every player */
static gboolean
find_place(
	CraftTickRegion     *region,
	const CraftMarsSite *site,
	gdouble             *out
){
	guint tries;

	for (tries = 0; tries < 24; tries++)
	{
		gint x = site->x + g_random_int_range(-10, 11);
		gint z = site->z + g_random_int_range(-4, 5);
		gboolean near = FALSE;
		guint i;

		if (!lrg_voxel_world_has_chunk(region->world, x >> CRAFT_CHUNK_SHIFT, site->y >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT) ||
		    lrg_voxel_world_get_voxel(region->world, x, site->y - 1, z) == LRG_VOXEL_AIR ||
		    lrg_voxel_world_get_voxel(region->world, x, site->y, z) != LRG_VOXEL_AIR ||
		    lrg_voxel_world_get_voxel(region->world, x, site->y + 1, z) != LRG_VOXEL_AIR)
			continue;
		for (i = 0; i < region->sessions->len && !near; i++)
		{
			CraftSession *s = g_ptr_array_index(region->sessions, i);

			near = hypot(s->pos[0] - x, s->pos[2] - z) < SPACE;
		}
		if (near)
			continue;
		out[0] = x + 0.5;
		out[1] = site->y;
		out[2] = z + 0.5;
		return TRUE;
	}
	return FALSE;
}

/**
 * craft_mars_base_region_tick: (skip)
 * @self: the server
 * @region: a region (its thread)
 *
 * Keeps a lost base guarded while its core stands and somebody is near.
 */
void
craft_mars_base_region_tick(
	CraftServer     *self,
	CraftTickRegion *region
){
	guint16 core_id;
	guint i;

	if (region->ticks % EVERY_TICKS != 0 || self->generator == NULL || !self->spawn_monsters ||
	    self->level->difficulty == CRAFT_DIFFICULTY_PEACEFUL)
		return;
	core_id = lrg_voxel_block_registry_lookup(self->registry, "security_core");
	if (core_id == LRG_VOXEL_AIR)
		return;
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);
		CraftMarsSite site;
		gint core[3];
		gdouble at[3];
		guint most = (self->level->difficulty == CRAFT_DIFFICULTY_HARD) ? GUARDS_HARD : GUARDS;
		guint have;
		guint n;

		if (s->dead || !craft_world_generator_mars_site_at(self->generator, CRAFT_MARS_SITE_BASE, (gint)floor(s->pos[0]),
		                                                   (gint)floor(s->pos[2]), &site))
			continue;
		craft_mars_site_core(&site, core);
		if (hypot(s->pos[0] - core[0], s->pos[2] - core[2]) > NOTICE ||
		    lrg_voxel_world_get_voxel(region->world, core[0], core[1], core[2]) != core_id)
			continue;
		have = guards_about(region, core);
		for (n = allowed(self, core, region->ticks, (have < most) ? most - have : 0); n > 0; n--)
		{
			g_autoptr(CraftEntity) mob = NULL;

			if (!find_place(region, &site, at))
				return;
			mob = craft_mob_new(CRAFT_TYPE_SENTINEL);
			craft_entity_set_position(mob, at[0], at[1], at[2]);
			craft_region_spawn(self, region, mob);
		}
		/* one base a look: two of them are 1400 blocks apart */
		return;
	}
}

/**
 * craft_mars_base_use_block: (skip)
 * @self: the server
 * @region: the player's region (its thread)
 * @s: a player using a block
 * @name: the block's name
 * @x: its X
 * @y: its Y
 * @z: its Z
 *
 * Returns: whether it was a recorder or a security core
 */
gboolean
craft_mars_base_use_block(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	const gchar     *name,
	gint             x,
	gint             y,
	gint             z
){
	const gchar *text = NULL;
	guint page;

	if (g_strcmp0(name, "security_core") == 0)
		text = "It hums. A cable as thick as an arm holds it in its socket: a pickaxe would do.";
	else if (g_strcmp0(name, "base_log") == 0)
	{
		page = lrg_voxel_world_get_state(region->world, x, y, z) & 0xffu;
		if (page > 0 && self->mars_logs != NULL && page < self->mars_logs->len)
			text = g_ptr_array_index(self->mars_logs, page);
		if (text == NULL)
			text = "The recorder is blank.";
	}
	else
		return FALSE;
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", text));
	return TRUE;
}
