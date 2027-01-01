/* test-models.c - models: the table, the baker, drawing many at once
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 *   /models/table        every entry of data/models.yaml has its files, a
 *                        sane size and a real block
 *   /models/fits         what is drawn stands where one bumps into it, and
 *                        its far form is the same thing
 *   /models/refused      mistakes in a models.yaml are refused with a word
 *                        about them
 *   /models/mod          a mod's entry takes the place of the game's
 *   /models/bake         baking twice gives the same bytes, and what is
 *                        committed is what the text files make
 *   /models/bake-refused mistakes in a .mesh.yaml
 *   /models/instances    copies are counted, left out by range and view, and
 *                        drawn with a call per mesh; a glowing part shines in
 *                        the dark
 *   /models/in-world     which blocks are drawn as a model and when they shine;
 *                        a shelf on a shelf is one model, not two
 *   /models/many         a message with the time of a dense scene, all at
 *                        once and one by one
 *
 * The last two need a window: the private X server of build-aux/xrun.sh.
 */

#include <librecraft.h>
#include <librecraft-client.h>

#include "client/craft-client-private.h"

#define CRAFT_BAKE_NO_MAIN
#include "../../tools/craft-bake-models.c"

#include <glib/gstdio.h>
#include <rlgl.h>

/* a directory of this test's own, with a models.yaml of @text */
static gchar *
dir_with(
	const gchar *text
){
	g_autoptr(GError) error = NULL;
	gchar *dir = g_dir_make_tmp("craft-models-XXXXXX", &error);
	g_autofree gchar *path = NULL;

	g_assert_no_error(error);
	path = g_build_filename(dir, "models.yaml", NULL);
	g_assert_true(g_file_set_contents(path, text, -1, &error));
	return dir;
}

static void
remove_dir(
	const gchar *dir
){
	g_autoptr(GDir) d = g_dir_open(dir, 0, NULL);
	const gchar *name;

	while (d != NULL && (name = g_dir_read_name(d)) != NULL)
	{
		g_autofree gchar *path = g_build_filename(dir, name, NULL);

		if (g_file_test(path, G_FILE_TEST_IS_DIR))
			remove_dir(path);
		else
			g_remove(path);
	}
	g_rmdir(dir);
}

/* measure: the box and the triangles of a GLB */
static void
measure(
	LrgGltfGeometry *geometry,
	gfloat          *lo,
	gfloat          *hi,
	guint           *triangles
){
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgMeshData) mesh = lrg_mesh_data_new_from_gltf_geometry(geometry, &error);

	g_assert_no_error(error);
	g_assert_true(lrg_mesh_data_get_bounds(mesh, lo, hi));
	*triangles = lrg_mesh_data_get_n_triangles(mesh);
}

static void
measure_file(
	const gchar *path,
	gfloat      *lo,
	gfloat      *hi,
	guint       *triangles
){
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgGltfGeometry) geometry = lrg_gltf_geometry_new_from_file(path, &error);

	g_assert_no_error(error);
	measure(geometry, lo, hi, triangles);
}

/* ── the table ───────────────────────────────────────────────────────── */

static void
test_table(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgVoxelBlockRegistry) registry = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftModelTable) table = craft_model_table_load(NULL, registry, &error);
	guint i;
	guint k;

	g_assert_no_error(error);
	g_assert_cmpuint(craft_model_table_get_count(table), >=, 109);
	for (i = 0; i < craft_model_table_get_count(table); i++)
	{
		const CraftModelDef *def = craft_model_table_get(table, i);
		gfloat lo[3];
		gfloat hi[3];
		guint triangles;

		g_test_message("%s", def->name);
		g_assert_cmpint(craft_model_table_find(table, def->name), ==, (gint)i);
		g_assert_true(g_file_test(def->file, G_FILE_TEST_IS_REGULAR));
		g_assert_true(def->far == NULL || g_file_test(def->far, G_FILE_TEST_IS_REGULAR));
		g_assert_true(def->icon == NULL || g_file_test(def->icon, G_FILE_TEST_IS_REGULAR));
		if (def->block != NULL)
			g_assert_cmpstr(lrg_voxel_block_registry_get_name(registry, def->id), ==, def->block);
		measure_file(def->file, lo, hi, &triangles);
		g_assert_cmpuint(triangles, >, 0);
		if (def->fill > 0.0f)
		{
			/* fitted: only a flat or empty file could go wrong */
			for (k = 0; k < 3; k++)
				g_assert_cmpfloat(hi[k] - lo[k], >, 0.0f);
			continue;
		}
		/* (0.120) a thing of several cells lies in those, and fills them: the
		 * model of a car has to lie the way the server lays its parts */
		if (def->shell != NULL)
		{
			CraftWreckBlocks wreck;
			CraftWreckCell cells[CRAFT_WRECK_CELLS];
			gint from[3] = { 0, 0, 0 };
			gint to[3] = { 0, 0, 0 };
			guint j;

			g_assert_true(craft_wreck_blocks_init(&wreck, registry));
			g_assert_true(craft_wreck_is_look(&wreck, def->id));
			craft_wreck_lay(&wreck, def->id, 0, 0, cells);
			for (j = 0; j < CRAFT_WRECK_CELLS; j++)
			{
				from[0] = MIN(from[0], cells[j].dx);
				from[2] = MIN(from[2], cells[j].dz);
				to[0] = MAX(to[0], cells[j].dx);
				to[1] = MAX(to[1], cells[j].dy);
				to[2] = MAX(to[2], cells[j].dz);
			}
			for (k = 0; k < 3; k++)
			{
				/* (the floor is 0 upwards, the middle of the block 0 sideways) */
				gfloat off = (k == 1) ? 0.0f : 0.5f;

				g_assert_cmpfloat(lo[k], >=, (gfloat)from[k] - off - 0.06f);
				g_assert_cmpfloat(hi[k], <=, (gfloat)to[k] + 1.0f - off + 0.06f);
				g_assert_cmpfloat(hi[k] - lo[k], >, (gfloat)(to[k] - from[k] + 1) * 0.7f);
			}
		}
		/* its own size: within its block, a good part of its height (what
		 * hangs on a wall begins higher than the floor, see test_fits) */
		else if (def->block != NULL)
		{
			g_assert_cmpfloat(lo[1], >=, -0.01f);
			g_assert_cmpfloat(hi[1], <=, (gfloat)def->height + 0.001f);
			g_assert_cmpfloat(hi[1], >, (gfloat)def->height - 0.75f);
			for (k = 0; k < 3; k += 2)
			{
				g_assert_cmpfloat(lo[k], >=, -0.501f);
				g_assert_cmpfloat(hi[k], <=, 0.501f);
			}
		}
		if (def->far != NULL)
		{
			guint simple;

			measure_file(def->far, lo, hi, &simple);
			g_assert_cmpuint(simple, <, triangles);
		}
	}
	/* the pumpjack is the one that nods, the fridge covers its upper half */
	g_assert_cmpint(craft_model_table_get(table, (guint)craft_model_table_find(table, "pumpjack"))->moving, ==, CRAFT_MODEL_MOVING_ROCK);
	i = (guint)craft_model_table_find(table, "fridge");
	g_assert_cmpuint(craft_model_table_get(table, i)->top, ==, lrg_voxel_block_registry_lookup(registry, "fridge_top"));
	g_assert_cmpint(craft_model_table_find(table, "no_such_model"), ==, -1);
	g_assert_null(craft_model_table_get(table, 100000));
}

/* hull: the box round a block's boxes, @up blocks higher, added to @lo and
 * @hi in the model's space (the middle of the floor is 0 0 0) */
static void
hull(
	LrgVoxelBlockRegistry *registry,
	guint16                id,
	gfloat                 up,
	gfloat                *lo,
	gfloat                *hi
){
	static const gfloat origin[3] = { 0.5f, 0.0f, 0.5f };
	guint n = 0;
	const LrgVoxelBox *boxes = lrg_voxel_block_registry_get_boxes(registry, id, &n);
	guint i;
	guint k;

	for (i = 0; i < MAX(n, 1u); i++)
		for (k = 0; k < 3; k++)
		{
			gfloat a = (n > 0) ? boxes[i].min[k] : 0.0f;
			gfloat b = (n > 0) ? boxes[i].max[k] : 1.0f;

			lo[k] = MIN(lo[k], a - origin[k] + (k == 1 ? up : 0.0f));
			hi[k] = MAX(hi[k], b - origin[k] + (k == 1 ? up : 0.0f));
		}
}

/* One walks into the boxes and sees the model: baked from a text file, it may
 * stand out of them by a hose or a handle and must fill most of them, or one
 * would aim at air. */
static void
test_fits(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgVoxelBlockRegistry) registry = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftModelTable) table = craft_model_table_load(NULL, registry, &error);
	const gfloat out = 3.0f / 16.0f;
	guint baked = 0;
	guint i;
	guint k;

	g_assert_no_error(error);
	for (i = 0; i < craft_model_table_get_count(table); i++)
	{
		const CraftModelDef *def = craft_model_table_get(table, i);
		gfloat box[2][3] = { { G_MAXFLOAT, G_MAXFLOAT, G_MAXFLOAT }, { -G_MAXFLOAT, -G_MAXFLOAT, -G_MAXFLOAT } };
		gfloat near_[2][3];
		gfloat far_[2][3];
		guint triangles;
		guint simple;

		/* the nine from elsewhere are fitted by fill: */
		if (def->id == 0 || def->fill > 0.0f)
			continue;
		/* (and what has several cells is measured against those in test_table) */
		if (def->shell != NULL)
			continue;
		baked++;
		g_test_message("%s", def->name);
		g_assert_nonnull(def->far);
		g_assert_nonnull(def->icon);
		hull(registry, def->id, 0.0f, box[0], box[1]);
		if (def->top != 0)
			hull(registry, def->top, 1.0f, box[0], box[1]);
		measure_file(def->file, near_[0], near_[1], &triangles);
		measure_file(def->far, far_[0], far_[1], &simple);
		/* neither floating over the floor nor sunk into it */
		g_assert_cmpfloat(fabsf(near_[0][1] - box[0][1]), <, 0.01f);
		for (k = 0; k < 3; k++)
		{
			g_assert_cmpfloat(near_[0][k], >=, box[0][k] - out);
			g_assert_cmpfloat(near_[1][k], <=, box[1][k] + out);
			g_assert_cmpfloat(near_[1][k] - near_[0][k], >, (box[1][k] - box[0][k]) * 0.6f);
			/* the simpler form is the same thing: no jump at 16 blocks */
			g_assert_cmpfloat(fabsf(near_[0][k] - far_[0][k]), <, 3.2f / 16.0f);
			g_assert_cmpfloat(fabsf(near_[1][k] - far_[1][k]), <, 3.2f / 16.0f);
		}
		/* a street of them has to be drawn too */
		g_assert_cmpuint(triangles, <=, 700);
		g_assert_cmpuint(simple, <=, 380);
	}
	g_assert_cmpuint(baked, >=, 100);
}

static void
test_refused(void)
{
	/* the text, and what the message has to speak of */
	static const struct
	{
		const gchar *text;
		const gchar *says;
	} cases[] = {
		{ "models: 3\n", "list" },
		{ "models:\n  - 5\n", "mapping" },
		{ "models: [\n", "models.yaml" },
		{ "models:\n  - {file: tank.glb}\n", "block" },
		{ "models:\n  - {block: tank}\n", "file" },
		{ "models:\n  - {block: no_such_block, file: tank.glb}\n", "no_such_block" },
		{ "models:\n  - {block: tank, file: ../tank.glb}\n", "file" },
		{ "models:\n  - {block: tank, file: tank.png}\n", "glb" },
		{ "models:\n  - {block: tank, file: tank.glb, icon: /etc/passwd.png}\n", "icon" },
		{ "models:\n  - {block: tank, file: tank.glb, size: 3}\n", "size" },
		{ "models:\n  - {block: tank, file: tank.glb, fill: wide}\n", "fill" },
		{ "models:\n  - {block: tank, file: tank.glb, fill: 99}\n", "fill" },
		{ "models:\n  - {block: tank, file: tank.glb, range: nan}\n", "range" },
		{ "models:\n  - {block: tank, file: tank.glb, height: 1.5}\n", "height" },
		{ "models:\n  - {block: tank, file: tank.glb, height: 2}\n", "_top" },
		{ "models:\n  - {block: fridge, file: tank.glb}\n", "_top" },
		{ "models:\n  - {block: tank, file: tank.glb, moving: dance}\n", "moving" },
		{ "models:\n  - {block: tank, file: tank.glb, glow: sometimes}\n", "glow" },
		{ "models:\n  - {block: tank, file: tank.glb, shell: wreck_body}\n", "shell" },
		{ "models:\n  - {block: tank, file: tank.glb, shell: [wreck_body, no_such_part]}\n", "no_such_part" },
		{ "models:\n  - {name: loose, file: tank.glb, shell: [wreck_body]}\n", "shell" },
		{ "models:\n  - {block: tank, file: a.glb}\n  - {block: tank, file: b.glb}\n", "twice" },
		{ "models:\n  - {block: tank, file: a.glb}\n  - {name: other, block: tank, file: b.glb}\n", "twice" }
	};
	g_autoptr(LrgVoxelBlockRegistry) registry = craft_blocks_load(NULL, NULL);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *dir = dir_with(cases[i].text);
		g_autoptr(GError) error = NULL;
		CraftModelTable *table = craft_model_table_load(dir, registry, &error);

		g_test_message("%s", error != NULL ? error->message : cases[i].text);
		g_assert_null(table);
		g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY);
		g_assert_nonnull(strstr(error->message, cases[i].says));
		remove_dir(dir);
	}
	/* a data directory without the file draws boxes, which is no mistake */
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(CraftModelTable) table = craft_model_table_load("/nonexistent", registry, &error);

		g_assert_no_error(error);
		g_assert_cmpuint(craft_model_table_get_count(table), ==, 0);
	}
}

static void
test_mod(void)
{
	g_autoptr(LrgVoxelBlockRegistry) registry = craft_blocks_load(NULL, NULL);
	g_autoptr(CraftModelTable) table = craft_model_table_load(NULL, registry, NULL);
	g_autofree gchar *dir = dir_with("models:\n  - {block: tank, file: my_tank.glb}\n  - {name: lamp, file: my_tank.glb}\n");
	g_autofree gchar *models = g_build_filename(dir, "models", NULL);
	g_autofree gchar *glb = g_build_filename(models, "my_tank.glb", NULL);
	g_autoptr(GError) error = NULL;
	guint before = craft_model_table_get_count(table);
	gint tank = craft_model_table_find(table, "tank");

	/* 1. a file it names is missing: nothing changes */
	g_assert_false(craft_model_table_add_dir(table, dir, &error));
	g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY);
	g_assert_nonnull(strstr(error->message, "my_tank.glb"));
	g_clear_error(&error);
	g_assert_cmpuint(craft_model_table_get_count(table), ==, before);

	/* 2. there: its tank stands where the game's was, the lamp is new */
	g_assert_cmpint(g_mkdir(models, 0700), ==, 0);
	g_assert_true(g_file_set_contents(glb, "x", 1, NULL));
	g_assert_true(craft_model_table_add_dir(table, dir, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(craft_model_table_get_count(table), ==, before + 1);
	g_assert_cmpint(craft_model_table_find(table, "tank"), ==, tank);
	g_assert_cmpstr(craft_model_table_get(table, (guint)tank)->file, ==, glb);
	g_assert_cmpuint(craft_model_table_get(table, (guint)craft_model_table_find(table, "lamp"))->id, ==, 0);

	/* 3. a mod without models */
	g_assert_true(craft_model_table_add_dir(table, "/nonexistent", &error));
	g_assert_no_error(error);
	remove_dir(dir);
}

/* ── the baker ───────────────────────────────────────────────────────── */

static void
test_bake(void)
{
	g_autofree gchar *src = g_build_filename(craft_get_data_dir(), "models", "src", NULL);
	g_autofree gchar *atlas = g_build_filename(craft_get_data_dir(), "textures", "blocks.png", NULL);
	g_autoptr(GDir) dir = g_dir_open(src, 0, NULL);
	const gchar *file;
	guint n = 0;

	SetTraceLogLevel(LOG_WARNING);
	g_assert_nonnull(dir);
	while ((file = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *path = g_build_filename(src, file, NULL);
		g_autofree gchar *name = g_strndup(file, strcspn(file, "."));
		guint simple;

		if (!g_str_has_suffix(file, ".mesh.yaml") || g_str_has_prefix(file, "part-"))
			continue;
		n++;
		for (simple = 0; simple < 2; simple++)
		{
			g_autofree gchar *glb_name = g_strconcat(name, simple ? ".far.glb" : ".glb", NULL);
			g_autofree gchar *committed = g_build_filename(craft_get_data_dir(), "models", glb_name, NULL);
			g_autoptr(GError) error = NULL;
			g_autoptr(GBytes) one = bake_model(path, atlas, simple == 1, NULL, NULL, &error);
			g_autoptr(GBytes) two = bake_model(path, atlas, simple == 1, NULL, NULL, NULL);
			g_autoptr(LrgGltfGeometry) geometry = NULL;
			gfloat a[2][3];
			gfloat b[2][3];
			guint ta;
			guint tb;
			guint k;

			g_assert_no_error(error);
			g_assert_true(g_bytes_equal(one, two));
			/* the committed file: "run `make models`" if this fails.  Its shape
			 * is compared, not its bytes: another release of libregnum writes
			 * its version into them */
			geometry = lrg_gltf_geometry_new_from_bytes(one, NULL, &error);
			g_assert_no_error(error);
			measure(geometry, a[0], a[1], &ta);
			if (simple && !g_file_test(committed, G_FILE_TEST_EXISTS))
				continue;   /* no small parts: no simpler form */
			measure_file(committed, b[0], b[1], &tb);
			g_test_message("%s: %u triangles", glb_name, ta);
			g_assert_cmpuint(ta, ==, tb);
			for (k = 0; k < 6; k++)
				g_assert_cmpfloat(fabsf(a[k / 3][k % 3] - b[k / 3][k % 3]), <, 0.001f);
		}
	}
	g_assert_cmpuint(n, >=, 100);

	/* an icon is the same every time too, 32 pixels square and not empty */
	{
		g_autofree gchar *out = dir_with("");
		g_autofree gchar *glb = g_build_filename(craft_get_data_dir(), "models", "fridge.glb", NULL);
		Icon icon = { TRUE, 35.0, 25.0, 24.0, 0.0 };
		GBytes *pictures[2] = { NULL, NULL };
		guint i;

		for (i = 0; i < 2; i++)
		{
			g_autofree gchar *png = g_build_filename(out, "icon.png", NULL);
			g_autoptr(GError) error = NULL;
			gchar *data = NULL;
			gsize size = 0;
			Image image;

			g_assert_true(bake_icon(glb, &icon, png, &error));
			g_assert_no_error(error);
			g_assert_true(g_file_get_contents(png, &data, &size, NULL));
			pictures[i] = g_bytes_new_take(data, size);
			image = LoadImage(png);
			g_assert_cmpint(image.width, ==, 32);
			g_assert_cmpint(image.height, ==, 32);
			UnloadImage(image);
		}
		g_assert_true(g_bytes_equal(pictures[0], pictures[1]));
		g_bytes_unref(pictures[0]);
		g_bytes_unref(pictures[1]);
		remove_dir(out);
	}
}

static void
test_bake_refused(void)
{
	static const struct
	{
		const gchar *text;
		const gchar *says;
	} cases[] = {
		{ "parts: []\n", "parts" },
		{ "parts:\n  - {color: \"#ffffff\"}\n", "needs a box" },
		{ "parts:\n  - {box: [0, 0, 0, 1, 1]}\n", "6 numbers" },
		{ "parts:\n  - {box: [4, 0, 0, 1, 1, 1]}\n", "second corner" },
		{ "parts:\n  - {box: [0, 0, 0, 1, 1, 1], colour: red}\n", "colour" },
		{ "parts:\n  - {box: [0, 0, 0, 1, 1, 1], color: red}\n", "red" },
		{ "parts:\n  - {box: [0, 0, 0, 1, 1, 1], tile: 99999}\n", "tile" },
		{ "parts:\n  - {box: [0, 0, 0, 1, 1, 1], tile: 1, area: [30, 0, 8, 8]}\n", "area" },
		{ "parts:\n  - {box: [0, 0, 0, 1, 1, 1], faces: {inside: none}}\n", "no such face" },
		{ "parts:\n  - {box: [0, 0, 0, 1, 1, 1], cylinder: [0, 0, 0, 0, 1, 0]}\n", "not two" },
		{ "parts:\n  - {cylinder: [1, 1, 1, 1, 1, 1]}\n", "ends" },
		{ "parts:\n  - {cylinder: [1, 1, 1, 1, 2, 1], sides: 2}\n", "sides" },
		{ "parts:\n  - {tube: [[0, 0, 0]]}\n", "points" },
		{ "parts:\n  - {recipe: nothing.mesh.yaml}\n", "nothing.mesh.yaml" }
	};
	g_autofree gchar *atlas = g_build_filename(craft_get_data_dir(), "textures", "blocks.png", NULL);
	g_autofree gchar *dir = dir_with("");
	g_autofree gchar *path = g_build_filename(dir, "bad.mesh.yaml", NULL);
	guint i;

	SetTraceLogLevel(LOG_WARNING);
	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(GBytes) glb = NULL;

		g_assert_true(g_file_set_contents(path, cases[i].text, -1, NULL));
		glb = bake_model(path, atlas, FALSE, NULL, NULL, &error);
		g_test_message("%s", error != NULL ? error->message : cases[i].text);
		g_assert_null(glb);
		g_assert_nonnull(error);
		g_assert_nonnull(strstr(error->message, cases[i].says));
	}
	/* a part made by libregnum's recipes, on its own and among others */
	{
		g_autofree gchar *shape = g_build_filename(dir, "ball.shape.yaml", NULL);
		g_autofree gchar *recipe = g_build_filename(dir, "ball.mesh.yaml", NULL);
		g_autoptr(GError) error = NULL;
		g_autoptr(GBytes) alone = NULL;
		g_autoptr(GBytes) among = NULL;

		g_assert_true(g_file_set_contents(shape, "version: 1\nshape: {type: sphere, radius: 0.25}\n", -1, NULL));
		g_assert_true(g_file_set_contents(recipe, "shape: ball.shape.yaml\ncell-size: 0.1\n", -1, NULL));
		alone = bake_model(recipe, atlas, FALSE, NULL, NULL, &error);
		g_assert_no_error(error);
		g_assert_true(g_file_set_contents(path, "parts:\n  - {recipe: ball.mesh.yaml, at: [8, 4, 8], color: \"#ff0000\"}\n", -1, NULL));
		among = bake_model(path, atlas, FALSE, NULL, NULL, &error);
		g_assert_no_error(error);
		{
			g_autoptr(LrgGltfGeometry) geometry = lrg_gltf_geometry_new_from_bytes(among, NULL, &error);
			gfloat lo[3];
			gfloat hi[3];
			guint triangles;

			measure(geometry, lo, hi, &triangles);
			g_assert_cmpfloat(fabsf(lo[1]), <, 0.03f);
			g_assert_cmpfloat(fabsf(hi[1] - 0.5f), <, 0.03f);
		}
	}
	remove_dir(dir);
}

/* ── drawing ─────────────────────────────────────────────────────────── */

typedef struct
{
	CraftClient *client;
	GrlWindow   *window;
} Stage;

/* a client with a window and its art, in no world: the models alone */
static gboolean
stage_open(
	Stage *stage
){
	g_autoptr(CraftConfig) config = craft_config_new();
	GrlColor white = { 255, 255, 255, 255 };
	GrlColor grey = { 90, 90, 90, 255 };
	GrlVector3 down = { 0.3f, -1.0f, -0.6f };
	CraftClient *self;

	self = craft_client_new(config);
	self->width = 640;
	self->height = 360;
	SetTraceLogLevel(LOG_WARNING);
	stage->client = self;
	stage->window = grl_window_new(640, 360, "test-models");
	if (!IsWindowReady())
	{
		g_test_skip("no window");
		return FALSE;
	}
	craft_client_models_load(self);
	self->lights = lrg_light_set_new();
	lrg_light_set_set_ambient(self->lights, &grey);
	lrg_light_set_set_directional(self->lights, &down, &white);
	self->zoom = 1.0;
	memset(self->pos, 0, sizeof self->pos);
	memset(self->origin, 0, sizeof self->origin);
	return TRUE;
}

static void
stage_close(
	Stage *stage
){
	craft_client_models_unload(stage->client);
	g_clear_object(&stage->client->lights);
	g_clear_object(&stage->client);
	g_clear_object(&stage->window);
}

/* draw: a frame with what was added, seen from the eye toward -Z; the
 * mean brightness of the middle of the picture */
static gdouble
draw(
	CraftClient *self
){
	Camera3D camera = { { 0.0f, 1.6f, 0.0f }, { 0.0f, 1.6f, -10.0f }, { 0.0f, 1.0f, 0.0f }, 70.0f, CAMERA_PERSPECTIVE };
	Image image;
	Color *px;
	gdouble sum = 0.0;
	gint x;
	gint y;

	BeginDrawing();
	ClearBackground(BLACK);
	lrg_light_set_apply(self->lights, 0.0, 1.6, 0.0);
	BeginMode3D(camera);
	self->model_shader = (Shader *)grl_shader_get_handle(lrg_light_set_get_shader(self->lights));
	craft_client_models_draw(self);
	self->model_shader = NULL;
	EndMode3D();
	rlDrawRenderBatchActive();
	image = LoadImageFromScreen();
	EndDrawing();
	px = LoadImageColors(image);
	for (y = image.height / 4; y < image.height * 3 / 4; y++)
		for (x = image.width / 4; x < image.width * 3 / 4; x++)
			sum += px[y * image.width + x].r + px[y * image.width + x].g + px[y * image.width + x].b;
	sum /= 3.0 * (image.width / 2) * (image.height / 2);
	UnloadImageColors(px);
	UnloadImage(image);
	return sum;
}

static void
test_instances(void)
{
	Stage stage;
	CraftClientModelInstance copy;
	CraftClientModelStats stats;
	gfloat size[3];
	gdouble dark;
	gdouble lit;
	guint fridge;
	guint lathe;
	guint i;

	if (!stage_open(&stage))
		return;
	fridge = craft_client_models_lookup(stage.client, "fridge");
	lathe = craft_client_models_lookup(stage.client, "machining_bench");
	g_assert_cmpuint(fridge, !=, 0);
	g_assert_cmpuint(craft_client_models_lookup(stage.client, "no_such_model"), ==, 0);
	g_assert_true(craft_client_models_get_size(stage.client, fridge, size));
	g_assert_cmpfloat(size[1], >, 1.6f);
	g_assert_cmpfloat(size[1], <, 2.0f);
	g_assert_false(craft_client_models_get_size(stage.client, 0, size));
	/* its boxes are gone, both halves, and still there to walk into */
	{
		guint16 top = lrg_voxel_block_registry_lookup(stage.client->registry, "fridge_top");

		g_assert_cmpint(lrg_voxel_block_registry_get_render_mode(stage.client->registry, top), ==, LRG_VOXEL_RENDER_INVISIBLE);
		g_assert_true(lrg_voxel_block_registry_is_collidable(stage.client->registry, top));
	}

	/* 1. in view near and far, behind the eye, past the range */
	craft_client_models_begin(stage.client);
	for (i = 0; i < 20; i++)
	{
		craft_client_model_instance_init(&copy, (i % 5) - 2.0, 0.0, -6.0 - i / 5);
		craft_client_models_add(stage.client, fridge, &copy);
	}
	for (i = 0; i < 30; i++)
	{
		craft_client_model_instance_init(&copy, (i % 5) - 2.0, 0.0, -40.0 - i / 5);
		craft_client_models_add(stage.client, fridge, &copy);
	}
	for (i = 0; i < 7; i++)
	{
		craft_client_model_instance_init(&copy, i, 0.0, 12.0);
		craft_client_models_add(stage.client, fridge, &copy);
	}
	for (i = 0; i < 11; i++)
	{
		craft_client_model_instance_init(&copy, i, 0.0, -400.0);
		craft_client_models_add(stage.client, fridge, &copy);
	}
	craft_client_models_add(stage.client, 0, &copy);   /* no model: nothing */
	g_assert_cmpfloat(draw(stage.client), >, 10.0);
	craft_client_models_get_stats(stage.client, &stats);
	g_assert_cmpuint(stats.added, ==, 68);
	g_assert_cmpuint(stats.too_far, ==, 11);
	g_assert_cmpuint(stats.simple, ==, 30);
	g_assert_cmpuint(stats.drawn, ==, 50);
	/* fifty copies in two calls: the near form and the far one */
	g_assert_cmpuint(stats.draw_calls, ==, 2);
	g_assert_cmpuint(stats.triangles, >, 0);

	/* 2. nothing added: nothing drawn */
	craft_client_models_begin(stage.client);
	g_assert_cmpfloat(draw(stage.client), ==, 0.0);
	craft_client_models_get_stats(stage.client, &stats);
	g_assert_cmpuint(stats.drawn + stats.draw_calls, ==, 0);

	/* 3. without light the lathe is black but for its lamp */
	craft_client_model_instance_init(&copy, 0.0, 0.8, -1.4);
	copy.yaw = 180.0f;
	memset(copy.tint, 0, sizeof copy.tint);
	craft_client_models_begin(stage.client);
	craft_client_models_add(stage.client, lathe, &copy);
	dark = draw(stage.client);
	copy.glow[0] = 255;
	copy.glow[1] = 40;
	craft_client_models_begin(stage.client);
	craft_client_models_add(stage.client, lathe, &copy);
	lit = draw(stage.client);
	g_test_message("a lathe in the dark: %.3f, with its lamp on: %.3f", dark, lit);
	g_assert_cmpfloat(lit, >, dark + 0.05);
	stage_close(&stage);
}

/* a block of the client's world, as the server would send it */
static void
put(
	CraftClient *self,
	const gchar *name,
	gint         x,
	gint         y,
	gint         z,
	guint16      state
){
	guint16 id = lrg_voxel_block_registry_lookup(self->registry, name);

	g_assert_cmpuint(id, !=, LRG_VOXEL_AIR);
	craft_client_set_block(self, x, y, z, id, state);
}

static void
test_in_world(void)
{
	/* what shines when it runs, and what always does */
	static const struct
	{
		const gchar *name;
		guint16      state;
		gboolean     shines;
	} cases[] = {
		{ "street_light", 0, FALSE }, { "street_light", 1, TRUE }, { "electric_stove", 0, FALSE },
		{ "electric_stove", 0x201, TRUE }, { "vending_machine", 0, TRUE }, { "traffic_light", 0x100, TRUE },
		{ "breaker", 0, FALSE }, { "breaker", 1, TRUE }
	};
	Stage stage;
	CraftClientModelStats stats;
	guint i;

	if (!stage_open(&stage))
		return;
	craft_client_machines_models_loaded(stage.client);
	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		CraftClientModelInstance copy;
		guint16 id = lrg_voxel_block_registry_lookup(stage.client->registry, cases[i].name);

		g_test_message("%s in state 0x%x", cases[i].name, cases[i].state);
		g_assert_cmpuint(craft_client_machines_model_of(stage.client, id, cases[i].state, &copy, NULL), !=, 0);
		g_assert_cmpint(copy.glow[0] != 0, ==, cases[i].shines);
	}

	/* generated shops: a shelf on a shelf, both lower halves.  Five of them
	 * are three models, a fridge with its upper half is one, and so is a
	 * second fridge that stands on it */
	lrg_voxel_world_ensure_chunk(stage.client->world, 0, 0, 0);
	for (i = 0; i < 5; i++)
		put(stage.client, "food_shelf", 2, 1 + (gint)i, 2, 0);
	put(stage.client, "fridge", 4, 1, 2, 0);
	put(stage.client, "fridge_top", 4, 2, 2, 0);
	put(stage.client, "fridge", 4, 3, 2, 0);
	put(stage.client, "fridge_top", 4, 4, 2, 0);
	put(stage.client, "stone", 6, 1, 2, 0);
	craft_client_models_begin(stage.client);
	craft_client_machines_gather(stage.client);
	(void)draw(stage.client);
	craft_client_models_get_stats(stage.client, &stats);
	g_assert_cmpuint(stats.added, ==, 5);
	stage_close(&stage);
}

static void
test_many(void)
{
	static const gchar *const names[] = { "fridge", "small_generator", "fuel_pump", "machining_bench", "stop_sign" };
	Stage stage;
	guint models[G_N_ELEMENTS(names)];
	gdouble ms[2];
	gint64 adding = 0;
	guint way;
	guint i;
	guint f;

	if (!stage_open(&stage))
		return;
	for (i = 0; i < G_N_ELEMENTS(names); i++)
		models[i] = craft_client_models_lookup(stage.client, names[i]);
	for (way = 0; way < 2; way++)
	{
		GTimer *timer;

		/* the second time as before 0.83: a draw per copy */
		stage.client->models_one_by_one = (way == 1);
		timer = g_timer_new();
		for (f = 0; f < 23; f++)
		{
			gint64 start;

			if (f == 3)
				g_timer_start(timer);   /* the first frames compile and grow buffers */
			start = g_get_monotonic_time();

			craft_client_models_begin(stage.client);
			for (i = 0; i < 2000; i++)
			{
				CraftClientModelInstance copy;

				craft_client_model_instance_init(&copy, (i % 40) - 20.0, 0.0, -4.0 - i / 40);
				copy.yaw = 90.0f * (i % 4);
				craft_client_models_add(stage.client, models[i % G_N_ELEMENTS(names)], &copy);
			}
			if (f >= 3)
				adding += g_get_monotonic_time() - start;
			(void)draw(stage.client);
		}
		ms[way] = g_timer_elapsed(timer, NULL) * 1000.0 / 20.0;
		g_timer_destroy(timer);
	}
	g_test_message("2000 models a frame: %.2f ms all at once, %.2f ms one by one; saying where they stand takes %.3f ms",
	               ms[0], ms[1], adding / 40000.0);
	stage_close(&stage);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/models/table", test_table);
	g_test_add_func("/models/fits", test_fits);
	g_test_add_func("/models/refused", test_refused);
	g_test_add_func("/models/mod", test_mod);
	g_test_add_func("/models/bake", test_bake);
	g_test_add_func("/models/bake-refused", test_bake_refused);
	g_test_add_func("/models/instances", test_instances);
	g_test_add_func("/models/in-world", test_in_world);
	g_test_add_func("/models/many", test_many);
	return g_test_run();
}
