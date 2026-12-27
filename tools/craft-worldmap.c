/* craft-worldmap.c - render a biome map of a librecraft world seed
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A developer tool for tuning data/worldgen/overworld.yaml: samples the
 * overworld generator on a grid and writes a binary PPM (P6) image, one
 * pixel per sample, coloured by biome and shaded by height.  Convert it
 * with `magick map.ppm map.png` to view.  It uses only the public
 * generator API (biome and surface height per column), so it shows what
 * the game makes.
 */

#include "librecraft.h"

#include <glib/gstdio.h>
#include <stdio.h>
#include <string.h>

static gchar   *opt_seed = NULL;
static gchar   *opt_kind = NULL;
static gboolean opt_pools = FALSE;
static gboolean opt_find = FALSE;
static gboolean opt_stops = FALSE;
static gboolean opt_mars = FALSE;
static gchar  **opt_mods = NULL;
static gchar   *opt_world = NULL;
static gint     opt_size = 384;
static gint     opt_scale = 16;
static gint     opt_x = 0;
static gint     opt_z = 0;
static gchar   *opt_output = NULL;
static gboolean opt_license = FALSE;

static const GOptionEntry entries[] = {
	{ "seed", 's', 0, G_OPTION_ARG_STRING, &opt_seed, "World seed (a number or any text; default librecraft)", "SEED" },
	{ "kind", 'g', 0, G_OPTION_ARG_STRING, &opt_kind, "Generator: overworld4 (default), city4, mainline3, or an older kind (overworld2, city, overworld)", "KIND" },
	{ "find", 'f', 0, G_OPTION_ARG_NONE, &opt_find, "(city2, mainline, city) List the first place of every kind of building and street in the mapped area and exit", NULL },
	{ "mars", 0, 0, G_OPTION_ARG_NONE, &opt_mars, "Map Mars instead, about its own origin", NULL },
	{ "stops", 0, 0, G_OPTION_ARG_NONE, &opt_stops, "(mainline) List the endless line's stops across the mapped area and exit", NULL },
	{ "pools", 0, 0, G_OPTION_ARG_NONE, &opt_pools, "List the open oil pools in the mapped area and exit", NULL },
	{ "mod", 'm', 0, G_OPTION_ARG_FILENAME_ARRAY, &opt_mods, "Map a new world made with this mod (its directory; repeatable), with its buildings and places", "DIR" },
	{ "world", 'w', 0, G_OPTION_ARG_FILENAME, &opt_world, "Map this saved world: its seed, its kind and its own buildings", "DIR" },
	{ "size", 'n', 0, G_OPTION_ARG_INT, &opt_size, "Image width and height in pixels (default 384)", "PX" },
	{ "scale", 'k', 0, G_OPTION_ARG_INT, &opt_scale, "Blocks per pixel (default 16)", "BLOCKS" },
	{ "x", 'x', 0, G_OPTION_ARG_INT, &opt_x, "Block X at the centre (default 0)", "X" },
	{ "z", 'z', 0, G_OPTION_ARG_INT, &opt_z, "Block Z at the centre (default 0)", "Z" },
	{ "output", 'o', 0, G_OPTION_ARG_FILENAME, &opt_output, "Write the PPM here (default map.ppm)", "FILE" },
	{ "license", 0, 0, G_OPTION_ARG_NONE, &opt_license, "Print the license and exit", NULL },
	{ NULL }
};

typedef struct
{
	const gchar *name;
	guint8       rgb[3];
} BiomeColor;

static const BiomeColor colors[] = {
	{ "snowy_tundra", { 236, 242, 250 } }, { "taiga", { 46, 99, 76 } },        { "plains", { 140, 190, 90 } },
	{ "forest", { 52, 128, 48 } },         { "desert", { 230, 210, 140 } },    { "savanna", { 190, 180, 90 } },
	{ "jungle", { 24, 150, 30 } },         { "birch_forest", { 110, 170, 90 } }, { "deep_forest", { 24, 80, 30 } },
	{ "swamp", { 76, 100, 60 } },          { "snowy_taiga", { 180, 210, 200 } }, { "badlands", { 200, 100, 50 } },
	{ "flower_field", { 230, 120, 170 } }, { "oasis", { 60, 200, 160 } },      { "mushroom_glade", { 160, 90, 160 } },
	{ "volcanic_field", { 60, 50, 50 } },  { "ice_spikes", { 170, 210, 250 } }, { "frozen_ocean", { 140, 170, 220 } },
	{ "ocean", { 40, 80, 190 } },          { "deep_ocean", { 20, 40, 120 } },  { "snowy_beach", { 240, 240, 220 } },
	{ "beach", { 240, 225, 160 } },        { "frozen_river", { 160, 200, 240 } }, { "river", { 60, 120, 230 } },
	{ "peaks", { 150, 150, 155 } },
};

/* a filled square of @r pixels around (@px, @pz), as far as it is on the picture */
static void
dot(
	guint8 *pixels,
	gint    px,
	gint    pz,
	gint    r,
	guint8  red,
	guint8  green,
	guint8  blue
){
	gint x;
	gint z;

	for (z = MAX(0, pz - r); z <= MIN(opt_size - 1, pz + r); z++)
		for (x = MAX(0, px - r); x <= MIN(opt_size - 1, px + r); x++)
		{
			guint8 *p = &pixels[((gsize)z * (gsize)opt_size + (gsize)x) * 3];

			p[0] = red;
			p[1] = green;
			p[2] = blue;
		}
}

/* the picture, as a PPM file */
static gboolean
write_ppm(
	const gchar  *path,
	const guint8 *pixels,
	gint          size
){
	FILE *out = fopen(path != NULL ? path : "map.ppm", "wb");

	if (out == NULL)
	{
		g_printerr("craft-worldmap: cannot write %s\n", path != NULL ? path : "map.ppm");
		return FALSE;
	}
	fprintf(out, "P6\n%d %d\n255\n", size, size);
	fwrite(pixels, 3, (gsize)size * (gsize)size, out);
	fclose(out);
	return TRUE;
}

/* --find (0.69, city2): what is dug under (@x, @z), the first of each kind;
 * the height given is where one stands */
static void
find_under(
	CraftWorldGenerator *gen,
	GHashTable          *seen,
	gint                 x,
	gint                 z
){
	static const gint down[] = { 1, 4, 8, 16, 24 };
	gint ground = 0;
	guint i;

	if (craft_world_generator_settlement(gen, x, z, NULL, NULL, NULL, &ground, NULL) == NULL)
		return;
	for (i = 0; i < G_N_ELEMENTS(down); i++)
	{
		gint y = ground - down[i];
		g_autofree gchar *what = craft_world_generator_city_under(gen, x, y, z);

		if (what == NULL || (i == 0 && strstr(what, "basement") != NULL))
			continue;
		/* open right under the pavement: the top of the stairs down */
		if (i == 0)
		{
			gchar *way = g_strdup_printf("%s stairs", what);

			g_free(what);
			what = way;
		}
		if (g_hash_table_contains(seen, what))
			continue;
		/* a lot is named whether or not it has a basement */
		if (strstr(what, "basement") != NULL)
		{
			g_autoptr(LrgVoxelChunk) c = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(gen), x >> CRAFT_CHUNK_SHIFT,
			                                                         y >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT);

			if (lrg_voxel_chunk_get(c, (guint)(x & (CRAFT_CHUNK_SIZE - 1)), (guint)(y & (CRAFT_CHUNK_SIZE - 1)), (guint)(z & (CRAFT_CHUNK_SIZE - 1))) != LRG_VOXEL_AIR)
				continue;
		}
		g_print("%-44s %d %d %d (below)\n", what, x, y, z);
		g_hash_table_add(seen, g_steal_pointer(&what));
	}
}

static void
color_of(
	const gchar *name,
	guint8      *rgb
){
	guint i;
	guint h;

	for (i = 0; i < G_N_ELEMENTS(colors); i++)
		if (g_strcmp0(colors[i].name, name) == 0)
		{
			memcpy(rgb, colors[i].rgb, 3);
			return;
		}
	/* a biome a mod added: a colour from its name */
	h = g_str_hash(name != NULL ? name : "");
	rgb[0] = (guint8)(h & 0xff);
	rgb[1] = (guint8)((h >> 8) & 0xff);
	rgb[2] = (guint8)((h >> 16) & 0xff);
}

/* removes what collect_extras() wrote below @dir, and @dir */
static void
drop_extras(
	const gchar *dir
){
	static const gchar *const subs[] = { "worldgen/buildings", "worldgen/sites", "worldgen", "." };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(subs); i++)
	{
		g_autofree gchar *path = g_build_filename(dir, subs[i], NULL);
		g_autoptr(GDir) d = (i < 2) ? g_dir_open(path, 0, NULL) : NULL;
		const gchar *name;

		while (d != NULL && (name = g_dir_read_name(d)) != NULL)
		{
			g_autofree gchar *file = g_build_filename(path, name, NULL);

			(void)g_unlink(file);
		}
		(void)g_rmdir(i == 3 ? dir : path);
	}
}

/* --mod, --world: the generator with what mods add to it.  A new world's
 * is collected as the server does it, in a directory that goes again */
static CraftWorldGenerator *
make_generator(
	LrgVoxelBlockRegistry  *reg,
	GError                **error
){
	const gchar *kind = opt_kind != NULL ? opt_kind : "overworld4";
	guint32 seed = craft_world_seed_from_string(opt_seed != NULL ? opt_seed : "librecraft");
	g_autoptr(GPtrArray) mods = g_ptr_array_new_with_free_func(g_object_unref);
	g_autofree gchar *dir = NULL;
	CraftWorldGenerator *gen = NULL;
	guint i;

	if (opt_world != NULL)
	{
		g_autofree gchar *path = g_build_filename(opt_world, "level.yaml", NULL);
		g_autoptr(CraftLevelInfo) info = craft_level_info_load(path, error);

		if (info == NULL)
			return NULL;
		return craft_world_generator_new_for_world(reg, info->generator, info->seed, info->min_y, info->max_y, opt_world, error);
	}
	if (opt_mods == NULL)
		return craft_world_generator_new(reg, kind, seed, -256, 511, error);
	for (i = 0; opt_mods[i] != NULL; i++)
	{
		CraftMod *mod = craft_mod_new_from_directory(opt_mods[i], error);

		if (mod == NULL)
			return NULL;
		g_ptr_array_add(mods, mod);
	}
	dir = g_dir_make_tmp("craft-worldmap-XXXXXX", error);
	if (dir == NULL)
		return NULL;
	if (craft_world_generator_collect_extras(reg, kind, mods, dir, error) >= 0)
		gen = craft_world_generator_new_for_world(reg, kind, seed, -256, 511, dir, error);
	drop_extras(dir);
	return gen;
}

int
main(
	int    argc,
	char **argv
){
	g_autoptr(GOptionContext) ctx = g_option_context_new("- render a biome map of a world seed");
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgVoxelBlockRegistry) reg = NULL;
	g_autoptr(CraftWorldGenerator) gen = NULL;
	g_autofree guint8 *pixels = NULL;
	gint px;
	gint pz;

	g_option_context_add_main_entries(ctx, entries, NULL);
	g_option_context_set_description(ctx,
	                                 "Examples:\n"
	                                 "  craft-worldmap --seed librecraft -o map.ppm && magick map.ppm map.png\n"
	                                 "  craft-worldmap --seed 42 --size 512 --scale 32 -x 4000 -z -2000\n"
	                                 "  craft-worldmap --seed librecraft --pools     # where the oil pools are\n"
	                                 "  craft-worldmap --kind city2 --scale 2 -o town.ppm   # a town's streets and lots\n"
	                                 "  craft-worldmap --kind city2 --find --scale 4         # where each building is\n"
	                                 "  craft-worldmap --kind mainline --size 1024 --scale 16    # the endless line and its stops\n"
	                                 "  craft-worldmap --kind mainline --stops --size 1024 --scale 64\n"
	                                 "  craft-worldmap --kind city2 --find --scale 4 --mod mods/example_buildings   # where a mod's are\n"
	                                 "  craft-worldmap --mars --scale 8 -o mars.ppm    # Mars: plains, dunes, canyons, volcanoes\n\n"
	                                 "License: AGPL-3.0-or-later (see --license)");
	if (!g_option_context_parse(ctx, &argc, &argv, &error))
	{
		g_printerr("craft-worldmap: %s\n", error->message);
		return 2;
	}
	if (opt_license)
	{
		g_print("craft-worldmap is part of librecraft.\n"
		        "License: AGPL-3.0-or-later <https://www.gnu.org/licenses/agpl-3.0.html>\n");
		return 0;
	}
	opt_size = CLAMP(opt_size, 16, 4096);
	opt_scale = CLAMP(opt_scale, 1, 1024);

	reg = craft_blocks_load(NULL, &error);
	if (reg == NULL)
	{
		g_printerr("craft-worldmap: %s\n", error->message);
		return 1;
	}
	if (opt_world != NULL && (opt_mods != NULL || opt_kind != NULL || opt_seed != NULL))
	{
		g_printerr("craft-worldmap: --world knows its own seed, kind and mods\n");
		return 2;
	}
	gen = make_generator(reg, &error);
	if (gen == NULL)
	{
		g_printerr("craft-worldmap: %s\n", error->message);
		return 1;
	}

	/* --pools (0.46): the open oil pools in the area, then exit */
	if (opt_pools)
	{
		guint32 seed = craft_world_seed_from_string(opt_seed != NULL ? opt_seed : "librecraft");
		gint half = opt_size * opt_scale / 2;
		gint cx;
		gint cz;

		for (cz = (opt_z - half) / CRAFT_OIL_CELL - 1; cz <= (opt_z + half) / CRAFT_OIL_CELL + 1; cz++)
			for (cx = (opt_x - half) / CRAFT_OIL_CELL - 1; cx <= (opt_x + half) / CRAFT_OIL_CELL + 1; cx++)
			{
				CraftOilReservoir r;
				gint radius = 0;
				gint top;

				if (!craft_oil_reservoir_in_cell(seed, cx, cz, -256, &r) || !craft_world_generator_pool(gen, &r, &radius))
					continue;
				top = craft_world_generator_surface_height(gen, r.center[0], r.center[2]);
				/* what the centre really holds once everything is generated
				 * (a structure may sit on it) */
				{
					g_autoptr(LrgVoxelChunk) c = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(gen), r.center[0] >> 5, top >> 5,
					                                                          r.center[2] >> 5);
					guint16 id = lrg_voxel_chunk_get(c, (guint)(r.center[0] & 31), (guint)(top & 31), (guint)(r.center[2] & 31));

					g_print("pool at %d %d %d, radius %d, in %s: %s\n", r.center[0], top, r.center[2], radius,
					        craft_world_generator_biome_at(gen, r.center[0], r.center[2]), lrg_voxel_block_registry_get_name(reg, id));
				}
			}
		return 0;
	}

	/* --stops (0.75, mainline): the line's stops in the area's middle row, west to east */
	if (opt_stops)
	{
		gint half = opt_size * opt_scale / 2;
		gint i;
		CraftLineStop stop;

		if (!craft_world_generator_has_mainline(gen))
		{
			g_printerr("craft-worldmap: --stops needs --kind mainline\n");
			return 2;
		}
		for (i = -half / 1024; i <= half / 1024; i++)
			if (craft_world_generator_line_stop(gen, opt_x, opt_z, i, &stop))
				g_print("%-18s %8d %4d %6d  zone %u%s  %s\n", stop.site, stop.x, stop.y, stop.z, stop.zone, stop.hidden ? " hidden" : "", stop.name);
		return 0;
	}

	/* --find (0.56, city): the first place of every kind, for screenshots and testing */
	if (opt_find)
	{
		g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

		for (pz = 0; pz < opt_size; pz++)
			for (px = 0; px < opt_size; px++)
			{
				gint x = opt_x + (px - opt_size / 2) * opt_scale;
				gint z = opt_z + (pz - opt_size / 2) * opt_scale;
				g_autofree gchar *what = craft_world_generator_city_at(gen, x, z);

				if (what == NULL)
				{
					g_printerr("craft-worldmap: --find needs --kind city2, mainline or city\n");
					return 2;
				}
				find_under(gen, seen, x, z);
				if (g_hash_table_contains(seen, what))
					continue;
				{
					gint line = 0;
					gint bed = 0;

					/* a railway: where its bed is (the track lies on it) */
					if (strstr(what, "railway") != NULL && craft_world_generator_rail_row(gen, z, &line, &bed))
						g_print("%-44s %d %d %d (bed y %d)\n", what, x, craft_world_generator_surface_height(gen, x, z), z, bed);
					else
						g_print("%-44s %d %d %d\n", what, x, craft_world_generator_surface_height(gen, x, z), z);
				}
				g_hash_table_add(seen, g_steal_pointer(&what));
			}
		return 0;
	}

	/* --mars (0.79): Mars about its origin, by its land */
	if (opt_mars)
	{
		static const guint8 lands[][3] = { { 188, 92, 54 }, { 220, 156, 100 }, { 150, 62, 40 }, { 205, 172, 120 }, { 84, 72, 72 }, { 236, 228, 226 } };
		g_autoptr(CraftMars) mars = craft_mars_new(reg, craft_world_seed_from_string(opt_seed != NULL ? opt_seed : "librecraft"));

		pixels = g_new0(guint8, (gsize)opt_size * (gsize)opt_size * 3);
		for (pz = 0; pz < opt_size; pz++)
			for (px = 0; px < opt_size; px++)
			{
				gint x = opt_x + (px - opt_size / 2) * opt_scale;
				gint z = opt_z + (pz - opt_size / 2) * opt_scale;
				CraftMarsLand land;
				gint h = craft_mars_surface_height(mars, x, z, &land);
				gint west = craft_mars_surface_height(mars, x - opt_scale, z, NULL);
				/* lit from the west, so that the shape of the ground shows */
				gfloat shade = CLAMP(0.8f + (gfloat)(h - 60) / 260.0f + (gfloat)(h - west) / (8.0f + 4.0f * (gfloat)opt_scale), 0.35f, 1.3f);
				guint8 *p = &pixels[((gsize)pz * (gsize)opt_size + (gsize)px) * 3];
				gint k;

				for (k = 0; k < 3; k++)
					p[k] = (guint8)CLAMP((gint)((gfloat)lands[land][k] * shade), 0, 255);
			}
		return write_ppm(opt_output, pixels, opt_size) ? 0 : 1;
	}

	/* sample, colour by biome, darken low ground and brighten high */
	pixels = g_new0(guint8, (gsize)opt_size * (gsize)opt_size * 3);
	for (pz = 0; pz < opt_size; pz++)
		for (px = 0; px < opt_size; px++)
		{
			gint x = opt_x + (px - opt_size / 2) * opt_scale;
			gint z = opt_z + (pz - opt_size / 2) * opt_scale;
			gint h = craft_world_generator_surface_height(gen, x, z);
			gfloat shade = CLAMP(0.75f + (gfloat)(h - 64) / 300.0f, 0.45f, 1.25f);
			guint8 *p = &pixels[((gsize)pz * (gsize)opt_size + (gsize)px) * 3];
			guint8 rgb[3];
			gint k;

			color_of(craft_world_generator_biome_at(gen, x, z), rgb);
			/* a city world (0.56): people's works over the land */
			{
				g_autofree gchar *what = craft_world_generator_city_at(gen, x, z);

				if (what != NULL && strstr(what, " street") != NULL)
					rgb[0] = 70, rgb[1] = 70, rgb[2] = 75;
				else if (what != NULL && strstr(what, " highway") != NULL)
					rgb[0] = 40, rgb[1] = 40, rgb[2] = 40;
				else if (what != NULL && strstr(what, " railway") != NULL)
					rgb[0] = 120, rgb[1] = 70, rgb[2] = 40;
				else if (what != NULL && strstr(what, "lot:") != NULL && strstr(what, ":empty") == NULL)
				{
					/* lots by zone */
					if (strstr(what, ":downtown:") != NULL)
						rgb[0] = 90, rgb[1] = 110, rgb[2] = 160;
					else if (strstr(what, ":commercial:") != NULL || strstr(what, ":crossroads:") != NULL)
						rgb[0] = 220, rgb[1] = 150, rgb[2] = 60;
					else if (strstr(what, ":industrial:") != NULL)
						rgb[0] = 150, rgb[1] = 120, rgb[2] = 150;
					else if (strstr(what, ":farm:") != NULL)
						rgb[0] = 220, rgb[1] = 200, rgb[2] = 80;
					else
						rgb[0] = 230, rgb[1] = 200, rgb[2] = 170;
				}
			}
			for (k = 0; k < 3; k++)
				p[k] = (guint8)CLAMP((gint)((gfloat)rgb[k] * shade), 0, 255);
			/* mark the origin */
			if (x == 0 && z == 0)
				p[0] = 255, p[1] = 0, p[2] = 0;
		}

	/* the endless line and its stops over it, wide enough to see at any scale (0.75) */
	if (craft_world_generator_has_mainline(gen))
	{
		gint half = opt_size * opt_scale / 2;
		gint cx;
		gint cz;

		for (cz = opt_z - half; cz <= opt_z + half + 1024; cz += 1024)
			for (cx = opt_x - half; cx <= opt_x + half + 1024; cx += 1024)
			{
				g_autoptr(GArray) line = craft_world_generator_line_pieces(gen, cx, cz, 640);
				CraftLineStop stop;
				guint i;

				for (i = 0; i < line->len; i++)
				{
					const CraftLinePiece *piece = &g_array_index(line, CraftLinePiece, i);
					gdouble run;

					for (run = 0.0; run < piece->geom.length; run += opt_scale * 0.5)
					{
						gdouble pos[3];
						gdouble head[2];

						craft_rail_geom_at(&piece->geom, run, pos, head);
						dot(pixels, (gint)floor((pos[0] - opt_x) / opt_scale) + opt_size / 2, (gint)floor((pos[2] - opt_z) / opt_scale) + opt_size / 2,
						    0, 200, (guint8)(piece->side ? 150 : 30), 20);
					}
				}
				if (craft_world_generator_line_stop(gen, cx, cz, 0, &stop))
					dot(pixels, (stop.x - opt_x) / opt_scale + opt_size / 2, (stop.z - opt_z) / opt_scale + opt_size / 2, MAX(2, 24 / opt_scale),
					    (guint8)(stop.hidden ? 255 : 250), (guint8)(stop.hidden ? 40 : 250), (guint8)(stop.hidden ? 220 : 250));
			}
	}

	return write_ppm(opt_output, pixels, opt_size) ? 0 : 1;
}
