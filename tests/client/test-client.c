/* test-client.c - the client draws what it should: scenes rendered in a
 * real window (a private X server, see build-aux/xrun.sh) and checked by
 * their pixels
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Each scene runs the whole client in a subprocess (a window per process):
 * a flat single-player world at a fixed time with commands typed at join,
 * a fixed view, a screenshot after a number of frames.  The parent loads
 * the picture and measures it:
 *
 *   /client/palette-dawn   the horizon at 06:00: classic is warm (red over
 *                          blue, the orange dawn), vivid cool (blue over red)
 *   /client/work-light     at midnight the ground ahead is brighter with a
 *                          work light shining on it than without
 *   /client/title          the title menu draws a picture, not a blank
 *
 * Rendering is software OpenGL under Xvfb, so every check compares two
 * pictures of the same scene or asks for a wide margin, never exact
 * colours.
 */

#include <librecraft.h>
#include <librecraft-client.h>
#include <raylib.h>
#include <glib/gstdio.h>
#include <math.h>
#include <string.h>

#define FRAMES (240)

/* the scene the subprocess renders: from the environment the parent set */
static gchar *
scene_dir(void)
{
	const gchar *d = g_getenv("CRAFT_TEST_SCENE_DIR");

	return g_strdup(d != NULL ? d : g_get_tmp_dir());
}

/*
 * render:
 * In the subprocess: the client in a flat world (or the title menu when
 * @world is NULL), @commands typed at join, looking along @yaw, @pitch,
 * with the palette @palette; the screenshot written to @out.
 */
static void
render(
	const gchar        *world,
	const gchar        *palette,
	const gchar *const *commands,
	gdouble             yaw,
	gdouble             pitch,
	const gchar        *out
){
	g_autofree gchar *dir = scene_dir();
	g_autofree gchar *saves = g_build_filename(dir, "saves", NULL);
	g_autofree gchar *path = g_build_filename(dir, "client.yaml", NULL);
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftConfig) config = NULL;
	g_autoptr(CraftClient) client = NULL;
	guint i;

	yaml = g_strdup_printf("client:\n"
	                       "  integrated_server:\n"
	                       "    saves_directory: '%s'\n"
	                       "  graphics:\n"
	                       "    palette: %s\n"
	                       "    view_distance: 3\n"
	                       "    vertical_view_distance: 2\n"
	                       "server:\n"
	                       "  world:\n"
	                       "    generator: flat\n"
	                       "    daylight_cycle: false\n",
	                       saves, palette);
	g_assert_true(g_file_set_contents(path, yaml, -1, &error));
	g_assert_no_error(error);
	config = craft_config_load(CRAFT_CONFIG_ROLE_CLIENT, path, &error);
	g_assert_no_error(error);
	client = craft_client_new(config);
	craft_client_set_audio_enabled(client, FALSE);
	for (i = 0; commands != NULL && commands[i] != NULL; i++)
		craft_client_queue_command(client, commands[i]);
	craft_client_set_view(client, yaw, pitch);
	craft_client_set_screenshot(client, out, FRAMES);
	if (world != NULL)
	{
		g_assert_true(craft_client_start_singleplayer(client, world, &error));
		g_assert_no_error(error);
	}
	else
		g_assert_true(craft_client_open_menu(client, "title"));
	craft_client_run(client);
}

/* the mean colour of a rectangle of @path, fractions of its size */
static void
mean_rgb(
	const gchar *path,
	gfloat       x0,
	gfloat       y0,
	gfloat       x1,
	gfloat       y1,
	gdouble     *out,
	gdouble     *stddev
){
	Image img = LoadImage(path);
	Color *px;
	gint xa;
	gint xb;
	gint ya;
	gint yb;
	gint x;
	gint y;
	gdouble sum[3] = { 0.0, 0.0, 0.0 };
	gdouble sq = 0.0;
	gdouble n = 0.0;

	g_assert_nonnull(img.data);
	px = LoadImageColors(img);
	xa = (gint)(x0 * img.width);
	xb = (gint)(x1 * img.width);
	ya = (gint)(y0 * img.height);
	yb = (gint)(y1 * img.height);
	for (y = ya; y < yb; y++)
		for (x = xa; x < xb; x++)
		{
			Color c = px[y * img.width + x];
			gdouble l = 0.299 * c.r + 0.587 * c.g + 0.114 * c.b;

			sum[0] += c.r;
			sum[1] += c.g;
			sum[2] += c.b;
			sq += l * l;
			n += 1.0;
		}
	g_assert_cmpfloat(n, >, 0.0);
	for (x = 0; x < 3; x++)
		out[x] = sum[x] / n;
	if (stddev != NULL)
	{
		gdouble mean = 0.299 * out[0] + 0.587 * out[1] + 0.114 * out[2];

		*stddev = sqrt(MAX(sq / n - mean * mean, 0.0));
	}
	UnloadImageColors(px);
	UnloadImage(img);
}

/* run the scene test @child in a subprocess, writing @name.png */
static gchar *
run_scene(
	const gchar *child,
	const gchar *name
){
	g_autofree gchar *dir = scene_dir();
	gchar *out = g_strdup_printf("%s/%s.png", dir, name);

	/* the private X server may still be starting when the first scene runs
	 * (GLFW then finds no display): a failed scene is tried once more */
	g_test_trap_subprocess(child, 600 * G_USEC_PER_SEC, G_TEST_SUBPROCESS_DEFAULT);
	if (!g_test_trap_has_passed())
	{
		g_test_message("%s failed once; again", child);
		g_usleep(2 * G_USEC_PER_SEC);
		g_test_trap_subprocess(child, 600 * G_USEC_PER_SEC, G_TEST_SUBPROCESS_INHERIT_STDERR);
	}
	g_test_trap_assert_passed();
	g_assert_true(g_file_test(out, G_FILE_TEST_IS_REGULAR));
	g_test_message("%s", out);
	return out;
}

/* ── the scenes (subprocess side) ──────────────────────────────────────── */

static const gchar *const dawn_commands[] = {
	"/gamemode creative", "/weather clear 86400", "/time set 0", "/tp 0.5 70 0.5", NULL
};

static void
scene_dawn_classic(void)
{
	g_autofree gchar *dir = scene_dir();
	g_autofree gchar *out = g_build_filename(dir, "dawn-classic.png", NULL);

	/* only inside its subprocess: the parent runs it there */
	if (!g_test_subprocess())
	{
		g_test_skip("rendered by its check in a subprocess");
		return;
	}

	render("dawn-classic", "classic", dawn_commands, 0.0, 4.0, out);
}

static void
scene_dawn_vivid(void)
{
	g_autofree gchar *dir = scene_dir();
	g_autofree gchar *out = g_build_filename(dir, "dawn-vivid.png", NULL);

	/* only inside its subprocess: the parent runs it there */
	if (!g_test_subprocess())
	{
		g_test_skip("rendered by its check in a subprocess");
		return;
	}

	render("dawn-vivid", "vivid", dawn_commands, 0.0, 4.0, out);
}

static void
scene_night_dark(void)
{
	static const gchar *const commands[] = {
		"/gamemode creative", "/difficulty peaceful", "/weather clear 86400", "/time set 18000", "/tp 0.5 65 0.5", NULL
	};
	g_autofree gchar *dir = scene_dir();
	g_autofree gchar *out = g_build_filename(dir, "night-dark.png", NULL);

	/* only inside its subprocess: the parent runs it there */
	if (!g_test_subprocess())
	{
		g_test_skip("rendered by its check in a subprocess");
		return;
	}

	render("night-dark", "vivid", commands, 0.0, -35.0, out);
}

static void
scene_night_lit(void)
{
	/* a work light two blocks ahead, facing the player: its lens (on its
	 * back) and its beam look the way the player does */
	static const gchar *const commands[] = {
		"/gamemode creative", "/difficulty peaceful", "/weather clear 86400", "/time set 18000", "/tp 0.5 65 0.5",
		"/fill 0 65 -2 0 65 -2 work_light south", NULL
	};
	g_autofree gchar *dir = scene_dir();
	g_autofree gchar *out = g_build_filename(dir, "night-lit.png", NULL);

	/* only inside its subprocess: the parent runs it there */
	if (!g_test_subprocess())
	{
		g_test_skip("rendered by its check in a subprocess");
		return;
	}

	render("night-lit", "vivid", commands, 0.0, -35.0, out);
}

static void
scene_title(void)
{
	g_autofree gchar *dir = scene_dir();
	g_autofree gchar *out = g_build_filename(dir, "title.png", NULL);

	/* only inside its subprocess: the parent runs it there */
	if (!g_test_subprocess())
	{
		g_test_skip("rendered by its check in a subprocess");
		return;
	}

	render(NULL, "vivid", NULL, 0.0, 0.0, out);
}

/* (0.70) the settings worked by a pretend gamepad: to the controls tab, down
 * to Sneak, across to its gamepad button, and the right bumper for it; then
 * back, which saves */
static void
scene_pad_rebind(void)
{
	g_autofree gchar *dir = scene_dir();
	g_autofree gchar *out = g_build_filename(dir, "pad-rebind.png", NULL);
	g_autofree gchar *path = g_build_filename(dir, "pad.yaml", NULL);
	g_autofree gchar *role = NULL;
	g_autofree gchar *key = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftConfig) config = NULL;
	g_autoptr(CraftConfig) again = NULL;
	g_autoptr(CraftClient) client = NULL;

	/* only inside its subprocess: the parent runs it there */
	if (!g_test_subprocess())
	{
		g_test_skip("rendered by its check in a subprocess");
		return;
	}

	g_assert_true(g_file_set_contents(path, "# my settings\nclient:\n  player:\n    name: Tester\n", -1, &error));
	g_assert_no_error(error);
	config = craft_config_load(CRAFT_CONFIG_ROLE_CLIENT, path, &error);
	g_assert_no_error(error);
	client = craft_client_new(config);
	craft_client_set_audio_enabled(client, FALSE);
	craft_client_set_screenshot(client, out, FRAMES);
	g_assert_true(craft_client_open_menu(client, "settings"));
	craft_client_set_pad_script(client, "wait,rb*2,wait,down*9,right*2,a,wait,rb,wait,left,a,wait,b,wait*2");
	craft_client_run(client);
	role = craft_config_get_string(config, "client.controls.pad.sneak");
	g_assert_cmpstr(role, ==, "page-next");
	/* one to the left is the x beside the key: Sneak has no key now */
	key = craft_config_get_string(config, "client.controls.keys.sneak");
	g_assert_cmpstr(key, ==, "NONE");
	/* leaving the screen wrote it */
	again = craft_config_load(CRAFT_CONFIG_ROLE_CLIENT, path, &error);
	g_assert_no_error(error);
	g_free(role);
	role = craft_config_get_string(again, "client.controls.pad.sneak");
	g_assert_cmpstr(role, ==, "page-next");
}

/* ── the checks (parent side) ──────────────────────────────────────────── */

static void
test_palette_dawn(void)
{
	g_autofree gchar *classic = run_scene("/client/scene/dawn-classic", "dawn-classic");
	g_autofree gchar *vivid = run_scene("/client/scene/dawn-vivid", "dawn-vivid");
	gdouble c[3];
	gdouble v[3];

	/* the sky just above the horizon (a flat world's horizon is at the
	 * middle of the picture, looking 4 degrees up) */
	mean_rgb(classic, 0.2f, 0.30f, 0.8f, 0.42f, c, NULL);
	mean_rgb(vivid, 0.2f, 0.30f, 0.8f, 0.42f, v, NULL);
	g_test_message("dawn sky: classic %.0f %.0f %.0f, vivid %.0f %.0f %.0f", c[0], c[1], c[2], v[0], v[1], v[2]);
	g_assert_cmpfloat(c[0], >, c[2]);          /* classic: the orange dawn */
	g_assert_cmpfloat(v[2], >, v[0] + 20.0);   /* vivid: cool */
}

static void
test_work_light(void)
{
	g_autofree gchar *dark = run_scene("/client/scene/night-dark", "night-dark");
	g_autofree gchar *lit = run_scene("/client/scene/night-lit", "night-lit");
	gdouble d[3];
	gdouble l[3];
	gdouble ld;
	gdouble ll;

	/* the ground in the lower middle of the picture */
	mean_rgb(dark, 0.3f, 0.55f, 0.7f, 0.9f, d, NULL);
	mean_rgb(lit, 0.3f, 0.55f, 0.7f, 0.9f, l, NULL);
	ld = 0.299 * d[0] + 0.587 * d[1] + 0.114 * d[2];
	ll = 0.299 * l[0] + 0.587 * l[1] + 0.114 * l[2];
	g_test_message("ground at midnight: %.1f dark, %.1f with a work light", ld, ll);
	g_assert_cmpfloat(ll, >, ld * 1.3 + 5.0);
}

static void
test_title(void)
{
	g_autofree gchar *title = run_scene("/client/scene/title", "title");
	gdouble m[3];
	gdouble sd;

	mean_rgb(title, 0.0f, 0.0f, 1.0f, 1.0f, m, &sd);
	g_test_message("title: mean %.0f %.0f %.0f, deviation %.1f", m[0], m[1], m[2], sd);
	g_assert_cmpfloat(sd, >, 12.0);
}

static void
test_pad_rebind(void)
{
	g_autofree gchar *out = run_scene("/client/scene/pad-rebind", "pad-rebind");

	g_assert_nonnull(out);
}

/* a rack with a server in hand, or nothing */
static void
rack_scene(
	const gchar *name,
	gboolean     holding
){
	static const gchar *const empty[] = {
		"/gamemode creative", "/difficulty peaceful", "/weather clear 86400", "/time set 6000", "/tp 0.5 65 2.4",
		"/fill 0 65 0 0 65 0 rack_full south", NULL
	};
	const gchar *with[] = {
		"/gamemode creative", "/difficulty peaceful", "/weather clear 86400", "/time set 6000", "/tp 0.5 65 2.4",
		"/fill 0 65 0 0 65 0 rack_full south", "/give Player server_gpu_2 1", NULL
	};
	g_autofree gchar *dir = scene_dir();
	g_autofree gchar *file = g_strdup_printf("%s.png", name);
	g_autofree gchar *out = g_build_filename(dir, file, NULL);

	if (!g_test_subprocess())
	{
		g_test_skip("rendered by its check in a subprocess");
		return;
	}
	render(name, "vivid", holding ? with : empty, 0.0, -9.0, out);
}

static void
scene_rack_empty(void)
{
	rack_scene("rack-empty", FALSE);
}

static void
scene_rack_ghost(void)
{
	rack_scene("rack-ghost", TRUE);
}

/* a rack's own blocks are invisible, as those of every machine drawn as a
 * model are: they can be pointed at all the same (until 0.82 they could
 * not), and the green outline shows where the server in hand would go */
static void
test_rack_aim(void)
{
	g_autofree gchar *empty = run_scene("/client/scene/rack-empty", "rack-empty");
	g_autofree gchar *ghost = run_scene("/client/scene/rack-ghost", "rack-ghost");
	gdouble e[3];
	gdouble g[3];

	mean_rgb(empty, 0.45f, 0.42f, 0.55f, 0.5f, e, NULL);
	mean_rgb(ghost, 0.45f, 0.42f, 0.55f, 0.5f, g, NULL);
	g_test_message("behind the crosshair: green %.1f without, %.1f with a server in hand", e[1], g[1]);
	g_assert_cmpfloat(g[1] - g[0], >, e[1] - e[0] + 15.0);
}

/* remove_tree: a directory and everything under it */
static void
remove_tree(
	const gchar *path
){
	g_autoptr(GDir) d = g_dir_open(path, 0, NULL);
	const gchar *name;

	while (d != NULL && (name = g_dir_read_name(d)) != NULL)
	{
		g_autofree gchar *child = g_build_filename(path, name, NULL);

		if (g_file_test(child, G_FILE_TEST_IS_DIR) && !g_file_test(child, G_FILE_TEST_IS_SYMLINK))
			remove_tree(child);
		else
			g_remove(child);
	}
	g_rmdir(path);
}

int
main(
	int    argc,
	char **argv
){
	g_autofree gchar *dir = NULL;
	g_autoptr(GError) error = NULL;
	gint ret;

	g_test_init(&argc, &argv, NULL);
	/* the parent makes the scenes' directory; its subprocesses inherit it */
	if (g_getenv("CRAFT_TEST_SCENE_DIR") == NULL)
	{
		dir = g_dir_make_tmp("craft-client-XXXXXX", &error);
		g_assert_no_error(error);
		g_setenv("CRAFT_TEST_SCENE_DIR", dir, TRUE);
	}
	g_test_add_func("/client/scene/dawn-classic", scene_dawn_classic);
	g_test_add_func("/client/scene/dawn-vivid", scene_dawn_vivid);
	g_test_add_func("/client/scene/night-dark", scene_night_dark);
	g_test_add_func("/client/scene/night-lit", scene_night_lit);
	g_test_add_func("/client/scene/title", scene_title);
	g_test_add_func("/client/scene/pad-rebind", scene_pad_rebind);
	g_test_add_func("/client/palette-dawn", test_palette_dawn);
	g_test_add_func("/client/work-light", test_work_light);
	g_test_add_func("/client/scene/rack-empty", scene_rack_empty);
	g_test_add_func("/client/scene/rack-ghost", scene_rack_ghost);
	g_test_add_func("/client/rack-aim", test_rack_aim);
	g_test_add_func("/client/title", test_title);
	g_test_add_func("/client/pad-rebind", test_pad_rebind);
	ret = g_test_run();
	/* the parent made the directory: the pictures and the worlds go with it
	 * (CRAFT_TEST_KEEP_SCENES=1 keeps them to look at) */
	if (dir != NULL && g_getenv("CRAFT_TEST_KEEP_SCENES") == NULL)
		remove_tree(dir);
	return ret;
}
