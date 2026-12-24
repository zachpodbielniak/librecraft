/* craft-client-wet.c - wet streets: what the rain does to the ground
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Rain darkens stone, asphalt, concrete and roofs under the open sky, and
 * puddles gather on level ground; after it everything dries over some
 * minutes.  libregnum's LrgVoxelWetness keeps the map of open columns and
 * the shader does the rest; here is what librecraft knows: which blocks take
 * water (data/wetness.yaml, and a mod's), how hard it rains (the WEATHER
 * packets) and the sky a puddle mirrors.
 *
 * It is the client's alone.  Two players may see puddles of another size
 * for a minute after one of them joined; nobody can tell.  The server only
 * says what falls: snow, dust and a world without air wet nothing, because
 * no rain falls there.
 *
 * Everything here is the main thread's.
 */

#include "craft-client-private.h"

#include <math.h>
#include <yaml-glib.h>

/* the most entries of a file (a bound against a runaway one) */
#define MAX_ENTRIES (1024)

/*
 * number:
 *
 * The number at @key of @m, 0 .. 1; 0 without the key.  NAN when it is no
 * such number.
 */
static gfloat
number(
	YamlMapping *m,
	const gchar *key
){
	const gchar *text = yaml_mapping_get_string_member(m, key);
	gchar *end = NULL;
	gdouble v;

	if (text == NULL)
		return 0.0f;
	v = g_ascii_strtod(text, &end);
	return (end != text && *end == '\0' && v >= 0.0 && v <= 1.0) ? (gfloat)v : NAN;
}

/* read_file: the entries of @path into the wetness; a mistake is logged and
 * leaves its entry out.  No file, no entries */
static void
read_file(
	CraftClient *self,
	const gchar *path
){
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) error = NULL;
	YamlNode *root;
	YamlMapping *top;
	YamlSequence *list;
	guint i;

	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return;
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_file(parser, path, &error))
	{
		g_warning("%s: %s", path, error->message);
		return;
	}
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	list = (top != NULL) ? yaml_mapping_get_sequence_member(top, "wetness") : NULL;
	if (list == NULL || yaml_sequence_get_length(list) > MAX_ENTRIES)
	{
		g_warning("%s: needs a list wetness: of at most %d", path, MAX_ENTRIES);
		return;
	}
	for (i = 0; i < yaml_sequence_get_length(list); i++)
	{
		YamlNode *node = yaml_sequence_get_element(list, i);
		YamlMapping *m = (yaml_node_get_node_type(node) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(node) : NULL;
		YamlSequence *names = (m != NULL) ? yaml_mapping_get_sequence_member(m, "blocks") : NULL;
		gfloat porosity = (m != NULL) ? number(m, "porosity") : NAN;
		gfloat puddles = (m != NULL) ? number(m, "puddles") : NAN;
		guint n;

		if (names == NULL || isnan(porosity) || isnan(puddles))
		{
			g_warning("%s: entry %u needs a list blocks: and porosity: and puddles: from 0 to 1", path, i + 1);
			continue;
		}
		for (n = 0; n < yaml_sequence_get_length(names); n++)
		{
			const gchar *pattern = yaml_sequence_get_string_element(names, n);
			gboolean any = FALSE;
			guint id;

			for (id = 1; pattern != NULL && id < lrg_voxel_block_registry_get_count(self->registry); id++)
			{
				if (!g_pattern_match_simple(pattern, lrg_voxel_block_registry_get_name(self->registry, (guint16)id)))
					continue;
				lrg_voxel_wetness_set_block(self->wet, (guint16)id, porosity, puddles);
				any = TRUE;
			}
			if (!any)
				g_warning("%s: entry %u: there is no block %s", path, i + 1, pattern != NULL ? pattern : "(no name)");
		}
	}
}

/**
 * craft_client_wet_configure: (skip)
 * @self: a client with its renderer made
 * @on: whether rain wets the ground
 * @ripples: whether it makes rings on puddles
 * @mirror: whether puddles mirror the blocks around them
 *
 * Applies what the picture's level says about rain.  Turned on again in the
 * middle of a shower, the ground starts dry.
 */
void
craft_client_wet_configure(
	CraftClient *self,
	gboolean     on,
	gboolean     ripples,
	gboolean     mirror
){
	if (!on)
	{
		lrg_voxel_renderer_set_wetness(self->renderer, NULL);
		g_clear_object(&self->wet);
		return;
	}
	if (self->wet == NULL)
	{
		GPtrArray *mods = (self->mods != NULL) ? craft_mod_host_get_mods(self->mods) : NULL;
		g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "wetness.yaml", NULL);
		guint i;

		self->wet = lrg_voxel_wetness_new(self->world);
		read_file(self, path);
		for (i = 0; mods != NULL && i < mods->len; i++)
		{
			g_autofree gchar *theirs = g_build_filename(craft_mod_get_directory(g_ptr_array_index(mods, i)), "wetness.yaml", NULL);

			read_file(self, theirs);
		}
	}
	lrg_voxel_wetness_set_ripples(self->wet, ripples);
	lrg_voxel_wetness_set_reflections(self->wet, mirror);
	lrg_voxel_renderer_set_wetness(self->renderer, self->wet);
}

/**
 * craft_client_wet_frame: (skip)
 * @self: a client
 * @eye: (array fixed-size=3): the eye, world coordinates
 * @rain: how hard it rains here, 0 .. 1
 * @dt: seconds since the last frame, 0 while the world is paused
 *
 * One frame of soaking, filling and drying.
 */
void
craft_client_wet_frame(
	CraftClient   *self,
	const gdouble *eye,
	gfloat         rain,
	gfloat         dt
){
	CraftDimension where = craft_dimension_at(eye[0], eye[2]);
	GrlColor zenith;
	GrlColor horizon;

	if (self->wet == NULL)
		return;
	/* another world: its ground knows nothing of this one's rain.  Without
	 * air, or under the rock, it does not rain, whatever was said last */
	if (where != self->wet_where || craft_dimension_airless(where) || where == CRAFT_DIMENSION_DEEP)
	{
		self->wet_where = where;
		lrg_voxel_wetness_set_state(self->wet, 0.0f, 0.0f, 0.0f);
		if (craft_dimension_airless(where) || where == CRAFT_DIMENSION_DEEP)
			return;
	}
	if (self->wet_is_forced)
		lrg_voxel_wetness_set_state(self->wet, self->wet_forced[0], self->wet_forced[1], rain);
	/* a long frame (a world loading) is no flood */
	lrg_voxel_wetness_advance(self->wet, rain, MIN(dt, 0.25f));
	lrg_sky_dome_get_zenith_color(self->sky, &zenith);
	lrg_sky_dome_get_horizon_color(self->sky, &horizon);
	lrg_voxel_wetness_set_sky(self->wet, &zenith, &horizon);
	lrg_voxel_wetness_update(self->wet, eye[0], eye[1], eye[2]);
}

/**
 * craft_client_wet_reset: (skip)
 * @self: a client
 *
 * Leaving a world: the next one starts dry.
 */
void
craft_client_wet_reset(
	CraftClient *self
){
	if (self->wet != NULL)
		lrg_voxel_wetness_set_state(self->wet, 0.0f, 0.0f, 0.0f);
}

/**
 * craft_client_wet_describe: (skip)
 * @self: a client
 *
 * Returns: (transfer full): how wet the ground is, for the F3 overlay
 */
gchar *
craft_client_wet_describe(
	CraftClient *self
){
	gfloat wetness = 0.0f;
	gfloat puddles = 0.0f;

	if (self->wet != NULL)
		lrg_voxel_wetness_get_state(self->wet, &wetness, &puddles, NULL);
	return g_strdup_printf("ground %.0f %% wet, puddles %.0f %%", (gdouble)wetness * 100.0, (gdouble)puddles * 100.0);
}
