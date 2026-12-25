/* test-cutscenes.c - cutscenes, in a client that really runs (0.89)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Each case plays in a subprocess, as in test-photo.c: a yard on a flat world
 * and steps that are taken between its frames.  What the server would say is
 * said here (test-cutscenes.c in tests/ has whom it tells); /cutscene goes the
 * whole way.
 *
 *   /cutscene/ends      every way one can end gives everything back
 *   /cutscene/waits     busy hands, danger, windows: it waits, then forgets
 *   /cutscene/camera    every scene in cramped places: the camera is never in
 *                       anything, never behind a wall, and there is none
 *                       where there is no room
 *   /cutscene/settings  off, one by one, once, once for a place
 *   /cutscene/several   one after another; the third is not watched
 *   /cutscene/mods      a mod's scenes, and one of the game's its own way
 *   /cutscene/command   /cutscene by way of the server; --cutscene
 */

#include <librecraft.h>
#include <librecraft-client.h>
#include <raylib.h>
#include <glib/gstdio.h>
#include <math.h>
#include <string.h>

#include "client/craft-client-private.h"
#include "client/craft-client-photo.h"
#include "client/craft-client-cutscene.h"

/* seconds a step may take before the case has failed */
#define PATIENCE (90)

typedef gboolean (*Step)(CraftClient *client);   /* TRUE: done, on to the next */

static const Step *steps;
static guint step_at;
static guint step_frames;    /* frames since the step began */
static guint last_frame;
static gint64 step_began;
static CraftClient *running;
static gchar *mod_paths;     /* (nullable) a line for the settings */

/* ── the subprocess ────────────────────────────────────────────────────── */

/* between two frames: the client runs the main context there */
static gboolean
on_tick(
	gpointer data
){
	CraftClient *client = data;
	static gboolean opened;

	/* (what run_case() looks for) */
	if (!opened)
	{
		g_autofree gchar *path = g_build_filename(g_getenv("CRAFT_SCENE_DIR"), "opened", NULL);

		opened = g_file_set_contents(path, "", 0, NULL);
	}
	/* a world is there and has settled */
	if (step_at == 0 && step_frames == 0 &&
	    (client->state != CRAFT_CLIENT_PLAYING || client->pending_commands->len > 0 || GetTime() < client->pending_resume ||
	     !client->on_ground || !lrg_voxel_renderer_is_meshing_idle(client->renderer) || !client->pad_script_done))
		return G_SOURCE_CONTINUE;
	if (client->state == CRAFT_CLIENT_PLAYING && client->frames_playing == last_frame)
		return G_SOURCE_CONTINUE;
	last_frame = client->frames_playing;
	if (step_frames++ == 0)
		step_began = g_get_monotonic_time();
	if (steps[step_at](client))
	{
		step_at++;
		step_frames = 0;
		if (steps[step_at] == NULL)
		{
			client->quit = TRUE;
			return G_SOURCE_REMOVE;
		}
	}
	else if (g_get_monotonic_time() - step_began > PATIENCE * G_USEC_PER_SEC)
		g_error("step %u of the case does not come to an end", step_at);
	/* (counted from 1 while a step runs: 0 means it has not begun) */
	return G_SOURCE_CONTINUE;
}

static gboolean
in_subprocess(void)
{
	if (g_test_subprocess())
		return TRUE;
	g_test_skip("played by its case in a subprocess");
	return FALSE;
}

/* the yard, and @todo in it */
static void
play(
	const Step         *todo,
	const gchar *const *commands,
	const gchar        *extra
){
	static const gchar *const yard[] = {
		"/gamemode creative", "/difficulty peaceful", "/time set 4000", "/tp 0.5 66 0.5", "/weather clear 86400", "/fill -14 64 -14 14 64 14 concrete", NULL
	};
	const gchar *dir = g_getenv("CRAFT_SCENE_DIR");
	g_autofree gchar *path = g_build_filename(dir, "client.yaml", NULL);
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftConfig) config = NULL;
	g_autoptr(CraftClient) client = NULL;
	guint i;

	yaml = g_strdup_printf("client:\n"
	                       "  integrated_server: { saves_directory: '%s/saves' }\n"
	                       "  screenshots: { directory: '%s/pictures' }\n"
	                       "  display: { width: 960, height: 540, vsync: false, fps_limit: 200 }\n"
	                       "  graphics: { quality: low, view_distance: 2, vertical_view_distance: 2, shadows: false }\n%s"
	                       "server:\n"
	                       "  world: { generator: flat, seed: 7 }\n"
	                       "  gameplay: { spawn_animals: false, spawn_monsters: false }\n"
	                       "  weather: { enabled: false }\n%s",
	                       dir, dir, mod_paths != NULL ? mod_paths : "", extra != NULL ? extra : "");
	g_assert_true(g_file_set_contents(path, yaml, -1, &error));
	g_assert_no_error(error);
	config = craft_config_load(CRAFT_CONFIG_ROLE_CLIENT, path, &error);
	g_assert_no_error(error);
	client = craft_client_new(config);
	craft_client_set_audio_enabled(client, FALSE);
	/* a pad that presses nothing by itself: the steps do */
	craft_client_set_pad_script(client, "wait");
	for (i = 0; yard[i] != NULL; i++)
		craft_client_queue_command(client, yard[i]);
	for (i = 0; commands != NULL && commands[i] != NULL; i++)
		craft_client_queue_command(client, commands[i]);
	craft_client_queue_command(client, "/sleep 2");
	steps = todo;
	running = client;
	g_timeout_add(2, on_tick, client);
	g_assert_true(craft_client_start_singleplayer(client, "yard", &error));
	g_assert_no_error(error);
	g_assert_cmpint(craft_client_run(client), ==, 0);
	/* every step had its turn: the window did not close early */
	g_assert_null(steps[step_at]);
}

/* ── the parent's side ─────────────────────────────────────────────────── */

static void
run_case(
	gconstpointer data
){
	const gchar *child = data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("craft-scene-XXXXXX", &error);
	guint i;

	g_assert_no_error(error);
	for (i = 0; i < 2; i++)
	{
		/* a try starts with nothing the one before left */
		g_autofree gchar *own = g_strdup_printf("%s/%u", dir, i);
		g_autofree gchar *opened = NULL;

		g_assert_cmpint(g_mkdir(own, 0755), ==, 0);
		g_setenv("CRAFT_SCENE_DIR", own, TRUE);
		/* what was seen is this case's own */
		g_setenv("XDG_STATE_HOME", own, TRUE);
		g_test_trap_subprocess(child, 900 * G_USEC_PER_SEC, G_TEST_SUBPROCESS_INHERIT_STDERR);
		if (g_test_trap_has_passed())
			break;
		/* the private X server may still be starting (as in test-client.c):
		 * only a window that never opened is forgiven */
		opened = g_strdup_printf("%s/opened", own);
		if (g_file_test(opened, G_FILE_TEST_EXISTS))
			break;
		g_test_message("%s: no display yet; again", child);
		g_usleep(2 * G_USEC_PER_SEC);
	}
	g_test_trap_assert_passed();
}

/* ── what is the same afterwards ───────────────────────────────────────── */

typedef struct
{
	gdouble  eye[3];
	gdouble  dir[3];
	gfloat   up[3];
	gfloat   fov;
	gfloat   aspect;
	gdouble  yaw;
	gdouble  pitch;
	guint    selected;
	gdouble  hour;
	gchar   *picture;
	gdouble  zoom;
	gboolean pointer;
	gboolean paused;
} Before;

static Before before;

static void
note(
	CraftClient *c,
	Before      *b
){
	craft_client_eye(c, b->eye, b->dir);
	craft_client_photo_lens(c, b->up, &b->fov, &b->aspect);
	b->yaw = c->yaw;
	b->pitch = c->pitch;
	b->selected = c->selected;
	b->hour = craft_client_photo_hour(c, 10.0);
	g_free(b->picture);
	b->picture = craft_client_picture_describe(c);
	b->zoom = craft_client_photo_zoom(c);
	b->pointer = craft_client_photo_wants_pointer(c);
	b->paused = craft_client_photo_pauses(c);
}

/* @moved: the player was, by what ended it */
static void
assert_as_before(
	CraftClient *c,
	gboolean     moved
){
	Before now;
	guint k;

	g_assert_null(c->photo);
	memset(&now, 0, sizeof now);
	note(c, &now);
	for (k = 0; k < 3; k++)
	{
		if (!moved)
			g_assert_cmpfloat(fabs(now.eye[k] - before.eye[k]), <, 1e-3);
		g_assert_cmpfloat(fabs(now.dir[k] - before.dir[k]), <, 1e-9);
		g_assert_cmpfloat(now.up[k], ==, before.up[k]);
	}
	g_assert_cmpfloat(now.fov, ==, before.fov);
	g_assert_cmpfloat(now.aspect, ==, before.aspect);
	g_assert_cmpfloat(now.yaw, ==, before.yaw);
	g_assert_cmpfloat(now.pitch, ==, before.pitch);
	g_assert_cmpuint(now.selected, ==, before.selected);
	g_assert_cmpfloat(now.hour, ==, before.hour);
	g_assert_cmpfloat(now.zoom, ==, before.zoom);
	g_assert_cmpint(now.pointer, ==, before.pointer);
	g_assert_cmpint(now.paused, ==, before.paused);
	/* the window's own chain, of the window's own size */
	g_assert_cmpstr(now.picture, ==, before.picture);
	g_free(now.picture);
}

/* the last chat line that says why it ended */
static gboolean
said(
	CraftClient *c,
	const gchar *what
){
	guint i;

	for (i = 0; i < c->chat->len; i++)
		if (strstr(((CraftChatLine *)g_ptr_array_index(c->chat, i))->text, what) != NULL)
			return TRUE;
	return FALSE;
}

/* ── events ────────────────────────────────────────────────────────────── */

/* what the server sends when something happens */
static void
happens(
	CraftClient *c,
	const gchar *name,
	guint        entity,
	gdouble      x,
	gdouble      y,
	gdouble      z,
	gboolean     asked
){
	GVariantBuilder more;
	g_autoptr(GVariant) body = NULL;

	g_variant_builder_init(&more, G_VARIANT_TYPE_VARDICT);
	/* the player typed /cutscene a moment ago */
	if (asked)
		craft_client_cutscene_asked(c);
	if (asked)
		g_variant_builder_add(&more, "{sv}", "asked", g_variant_new_boolean(TRUE));
	body = g_variant_ref_sink(g_variant_new("(sudddda{sv})", name, entity, x, y, z, 180.0, &more));
	craft_client_cutscene_packet(c, body);
}

/* a step's worth of time gone by, for what waits or plays */
static void
hurry(
	CraftClient *c,
	gdouble      seconds
){
	c->cutscenes->wanted_since -= seconds;
	c->cutscenes->last -= MIN(seconds, 0.9);
}

static void
press(
	CraftClient *c,
	gint         button,
	gboolean     down
){
	lrg_input_mock_set_gamepad_button_state(c->pad_mock, 0, button, down ? LRG_KEY_STATE_DOWN : LRG_KEY_STATE_UP);
}

static void
push(
	CraftClient *c,
	gfloat       by
){
	lrg_input_mock_set_gamepad_axis(c->pad_mock, 0, GRL_GAMEPAD_AXIS_LEFT_Y, by);
}

/* ── ending ────────────────────────────────────────────────────────────── */

/* begins one over the pad in the yard, lets it play a moment, does @how, and
 * looks at what is there afterwards */
static gboolean
ends(
	CraftClient *c,
	void       (*how)(CraftClient *c),
	gboolean     moved
){
	static guint stage;
	static guint at;

	if (step_frames == 1)
	{
		stage = 0;
		c->hurt_at = 0;
		note(c, &before);
		happens(c, "blast_door", 0, 0.5, 65.0, -5.5, FALSE);
		g_assert_false(craft_client_cutscene_playing(c));
		return FALSE;
	}
	if (stage == 0)
	{
		if (!craft_client_cutscene_playing(c) || c->cutscenes->time < 0.3)
			return FALSE;
		/* it has the camera, and the player has none of the keys */
		g_assert_nonnull(c->photo);
		g_assert_true(c->photo->directed);
		g_assert_false(craft_client_photo_pauses(c));
		g_assert_false(craft_client_photo_wants_pointer(c));
		{
			gdouble eye[3];
			gdouble dir[3];

			craft_client_eye(c, eye, dir);
			g_assert_cmpfloat(fabs(eye[0] - before.eye[0]) + fabs(eye[1] - before.eye[1]) + fabs(eye[2] - before.eye[2]), >, 1.0);
		}
		stage = 1;
		at = step_frames;
		how(c);
		return FALSE;
	}
	if (craft_client_cutscene_playing(c))
		return FALSE;
	/* a frame or two later, everything let go of */
	if (stage == 1)
	{
		stage = 2;
		at = step_frames;
		return FALSE;
	}
	if (step_frames < at + 3)
		return FALSE;
	press(c, GRL_GAMEPAD_BUTTON_RIGHT_FACE_RIGHT, FALSE);
	press(c, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN, FALSE);
	press(c, GRL_GAMEPAD_BUTTON_MIDDLE_RIGHT, FALSE);
	push(c, 0.0f);
	c->dead = FALSE;
	c->research_open = FALSE;
	if (step_frames < at + 8)
		return FALSE;
	/* the game made nothing else of it */
	g_assert_false(c->paused);
	g_assert_null(c->photo);
	g_assert_null(c->cutscenes->wanted);
	g_assert_cmpuint(c->cutscenes->began, ==, c->cutscenes->ended);
	assert_as_before(c, moved);
	return TRUE;
}

static void
nothing(
	CraftClient *c
){
	(void)c;
}

/* by itself, hurried along */
static gboolean
ends_by_itself(
	CraftClient *c
){
	if (craft_client_cutscene_playing(c))
		hurry(c, 0.2);
	return ends(c, nothing, FALSE);
}

static void
press_b(
	CraftClient *c
){
	press(c, GRL_GAMEPAD_BUTTON_RIGHT_FACE_RIGHT, TRUE);
}

static gboolean
ends_by_b(
	CraftClient *c
){
	return ends(c, press_b, FALSE);
}

static void
press_menu(
	CraftClient *c
){
	press(c, GRL_GAMEPAD_BUTTON_MIDDLE_RIGHT, TRUE);
}

static gboolean
ends_by_menu(
	CraftClient *c
){
	return ends(c, press_menu, FALSE);
}

static void
press_jump(
	CraftClient *c
){
	press(c, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN, TRUE);
}

static gboolean
ends_by_jump(
	CraftClient *c
){
	return ends(c, press_jump, TRUE);
}

static void
walk(
	CraftClient *c
){
	push(c, -1.0f);
}

/* and they walk: control is back with the same push */
static gboolean
ends_by_walking(
	CraftClient *c
){
	if (!ends(c, walk, TRUE))
		return FALSE;
	g_assert_cmpfloat(fabs(c->pos[0] - before.eye[0]) + fabs(c->pos[2] - before.eye[2]), >, 0.01);
	return TRUE;
}

static void
be_hurt(
	CraftClient *c
){
	c->health -= 1.0;
}

static gboolean
ends_by_a_hit(
	CraftClient *c
){
	if (!ends(c, be_hurt, FALSE))
		return FALSE;
	c->health = 20.0;
	return TRUE;
}

static void
die(
	CraftClient *c
){
	c->dead = TRUE;
}

static gboolean
ends_by_death(
	CraftClient *c
){
	return ends(c, die, FALSE);
}

static void
a_window(
	CraftClient *c
){
	c->research_open = TRUE;
}

static gboolean
ends_by_a_window(
	CraftClient *c
){
	return ends(c, a_window, FALSE);
}

/* the server's word that something comes for them */
static void
be_warned(
	CraftClient *c
){
	happens(c, "", 0, 0.0, 0.0, 0.0, FALSE);
	/* at once, not with the next frame */
	g_assert_false(craft_client_cutscene_playing(c));
	g_assert_null(c->photo);
}

static gboolean
ends_by_danger(
	CraftClient *c
){
	return ends(c, be_warned, FALSE);
}

static void
switch_off(
	CraftClient *c
){
	g_assert_true(craft_config_set_boolean(c->config, "client.cutscenes.enabled", FALSE, NULL));
	craft_client_cutscene_configure(c);
	g_assert_false(craft_client_cutscene_playing(c));
	g_assert_true(craft_config_set_boolean(c->config, "client.cutscenes.enabled", TRUE, NULL));
	craft_client_cutscene_configure(c);
}

static gboolean
ends_by_the_settings(
	CraftClient *c
){
	return ends(c, switch_off, FALSE);
}

static void
photo_words(
	CraftClient *c
){
	/* /photo of a script: the scene makes place for it */
	craft_client_photo_run(c, "leave");
	g_assert_null(c->photo);
}

static gboolean
ends_by_photo(
	CraftClient *c
){
	return ends(c, photo_words, FALSE);
}

static void
be_carried_off(
	CraftClient *c
){
	craft_client_send(c, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/tp 40.5 65 0.5"));
}

/* last: the yard is far away afterwards */
static gboolean
ends_by_teleport(
	CraftClient *c
){
	return ends(c, be_carried_off, TRUE);
}

static void
case_ends(void)
{
	static const Step todo[] = {
		ends_by_itself, ends_by_b, ends_by_menu, ends_by_a_hit, ends_by_death, ends_by_a_window, ends_by_danger, ends_by_the_settings,
		ends_by_photo, ends_by_jump, ends_by_walking, ends_by_teleport, NULL
	};

	if (in_subprocess())
		play(todo, NULL, NULL);
}

/* ── waiting ───────────────────────────────────────────────────────────── */

/* what is pushed when it happens is no wish to skip it: it waits for that */
static gboolean
waits_for_hands(
	CraftClient *c
){
	static guint count;

	if (step_frames == 1)
	{
		count = c->cutscenes->began;
		push(c, -1.0f);
		return FALSE;
	}
	if (step_frames == 3)
		happens(c, "blast_door", 0, c->pos[0], 65.0, c->pos[2] - 5.0, FALSE);
	if (step_frames < 8)
	{
		c->cutscenes->wanted_since = GetTime();
		g_assert_cmpuint(c->cutscenes->began, ==, count);
		return FALSE;
	}
	if (step_frames == 8)
	{
		g_assert_nonnull(c->cutscenes->wanted);
		push(c, 0.0f);
	}
	if (c->cutscenes->began == count)
	{
		c->cutscenes->wanted_since = GetTime();
		return FALSE;
	}
	craft_client_cutscene_stop(c);
	return TRUE;
}

/* @set makes it a bad moment, all the time it waits: it is forgotten */
static gboolean
forgets(
	CraftClient *c,
	void       (*set)(CraftClient *c)
){
	static guint count;

	if (step_frames == 1)
	{
		count = c->cutscenes->began;
		c->hurt_at = 0;
		happens(c, "blast_door", 0, c->pos[0], 65.0, c->pos[2] - 5.0, FALSE);
	}
	set(c);
	if (step_frames == 10)
		hurry(c, 30.0);
	g_assert_cmpuint(c->cutscenes->began, ==, count);
	if (c->cutscenes->wanted != NULL || step_frames < 10)
		return FALSE;
	c->mode = CRAFT_GAME_MODE_CREATIVE;
	c->hurt_at = 0;
	c->air = 1.0;
	c->paused = FALSE;
	c->train_driving = FALSE;
	c->o2_shown = FALSE;
	return TRUE;
}

static void
just_hurt(
	CraftClient *c
){
	c->mode = CRAFT_GAME_MODE_SURVIVAL;
	c->hurt_at = g_get_monotonic_time() - G_USEC_PER_SEC;
}

static void
short_of_breath(
	CraftClient *c
){
	c->mode = CRAFT_GAME_MODE_SURVIVAL;
	c->air = 0.3;
}

static void
short_of_oxygen(
	CraftClient *c
){
	c->mode = CRAFT_GAME_MODE_SURVIVAL;
	c->o2_shown = TRUE;
	c->o2_air = FALSE;
	c->o2_left = 30;
}

static void
at_the_throttle(
	CraftClient *c
){
	c->train_driving = TRUE;
}

static void
in_the_menu(
	CraftClient *c
){
	c->paused = TRUE;
}

static gboolean
forgets_hurt(
	CraftClient *c
){
	return forgets(c, just_hurt);
}

static gboolean
forgets_drowning(
	CraftClient *c
){
	return forgets(c, short_of_breath);
}

static gboolean
forgets_airless(
	CraftClient *c
){
	return forgets(c, short_of_oxygen);
}

static gboolean
forgets_driving(
	CraftClient *c
){
	return forgets(c, at_the_throttle);
}

static gboolean
forgets_menu(
	CraftClient *c
){
	return forgets(c, in_the_menu);
}

/* photo mode is the player's own: a scene does not take the camera from it */
static gboolean
forgets_photo(
	CraftClient *c
){
	if (step_frames == 1)
	{
		craft_client_photo_enter(c);
		g_assert_false(c->photo->directed);
		happens(c, "blast_door", 0, c->pos[0], 65.0, c->pos[2] - 5.0, FALSE);
	}
	if (step_frames == 5)
		hurry(c, 30.0);
	g_assert_false(craft_client_cutscene_playing(c));
	g_assert_nonnull(c->photo);
	if (c->cutscenes->wanted != NULL)
		return FALSE;
	craft_client_photo_leave(c, NULL);
	return TRUE;
}

/* and it does not come up out of the ground of a hole one falls into */
static gboolean
forgets_nowhere(
	CraftClient *c
){
	if (step_frames == 1)
	{
		/* not near, and not a place at all */
		happens(c, "blast_door", 0, 5000.0, 65.0, 0.0, FALSE);
		g_assert_null(c->cutscenes->wanted);
		happens(c, "blast_door", 0, NAN, 65.0, 0.0, FALSE);
		g_assert_null(c->cutscenes->wanted);
		/* about an entity that never comes */
		happens(c, "colossus", 123456, c->pos[0], 65.0, c->pos[2] - 6.0, FALSE);
		happens(c, "no_such_scene", 0, c->pos[0], 65.0, c->pos[2], FALSE);
		g_assert_cmpstr(c->cutscenes->wanted, ==, "colossus");
	}
	if (step_frames == 5)
		hurry(c, 30.0);
	g_assert_false(craft_client_cutscene_playing(c));
	return c->cutscenes->wanted == NULL;
}

static void
case_waits(void)
{
	static const Step todo[] = {
		waits_for_hands, forgets_hurt, forgets_drowning, forgets_airless, forgets_driving, forgets_menu, forgets_photo, forgets_nowhere, NULL
	};

	if (in_subprocess())
		play(todo, NULL, NULL);
}

/* ── the camera ────────────────────────────────────────────────────────── */

static const gchar *const names[] = {
	"rocket_launch", "crew_launch", "mars_landing", "mars_touchdown", "blast_door", "colossus", "datacenter"
};

/* where things happen: x, y, z, the box the camera has to stay in, and
 * whether there is room for any */
static const struct
{
	const gchar *what;
	gdouble      at[3];
	gdouble      low[3];
	gdouble      high[3];
	gint         room;      /* 1 for all of them, 0 for none, -1: some */
} places[] = {
	{ "the open yard", { 0.5, 65.0, -5.5 }, { -64.0, 65.0, -64.0 }, { 64.0, 128.0, 64.0 }, 1 },
	/* 7 x 4 x 7, closed */
	{ "a room", { 23.5, 65.0, 3.5 }, { 20.0, 65.0, 0.0 }, { 27.0, 69.0, 7.0 }, -1 },
	/* 3 x 3 x 3 */
	{ "a closet", { 23.5, 65.0, -8.5 }, { 22.0, 65.0, -10.0 }, { 25.0, 68.0, -7.0 }, -1 },
	/* a shaft one block wide */
	{ "a shaft", { 23.5, 65.0, -20.5 }, { 23.0, 65.0, -21.0 }, { 24.0, 90.0, -20.0 }, -1 },
	/* in the rock */
	{ "solid ground", { 23.5, 40.0, 23.5 }, { 0.0, 0.0, 0.0 }, { 0.0, 0.0, 0.0 }, 0 }
};

static gboolean
every_scene_everywhere(
	CraftClient *c
){
	static guint n;
	static guint waited;
	static guint began;
	guint place = n / G_N_ELEMENTS(names);
	const gchar *name = names[n % G_N_ELEMENTS(names)];
	const gdouble *at = places[MIN(place, G_N_ELEMENTS(places) - 1)].at;
	guint k;

	if (place >= G_N_ELEMENTS(places))
		return TRUE;
	step_began = g_get_monotonic_time();
	if (waited == 0)
	{
		GHashTableIter iter;
		gpointer v;
		guint cow = 0;

		/* anything will do for what it is about */
		g_hash_table_iter_init(&iter, c->entities);
		while (g_hash_table_iter_next(&iter, NULL, &v))
			if (g_strcmp0(((CraftClientEntity *)v)->kind, "cow") == 0)
				cow = ((CraftClientEntity *)v)->id;
		if (cow == 0)
			return FALSE;
		began = (c->cutscenes != NULL) ? c->cutscenes->began : 0;
		happens(c, name, cow, at[0], at[1], at[2], TRUE);
		waited = 1;
		return FALSE;
	}
	waited++;
	if (craft_client_cutscene_playing(c))
	{
		const gdouble *p = c->photo->pos;
		gdouble feet[3] = { p[0], p[1] - 0.2, p[2] };

		/* (not every frame is far from the last: half a second each) */
		hurry(c, 0.35);
		for (k = 0; k < 3; k++)
			if (p[k] < places[place].low[k] || p[k] > places[place].high[k])
				g_error("%s in %s: the camera is at %.2f %.2f %.2f", name, places[place].what, p[0], p[1], p[2]);
		g_assert_true(lrg_voxel_world_box_is_clear_d(c->world, feet, 0.2, 0.4));
		g_assert_cmpuint(lrg_voxel_world_get_voxel(c->world, (gint)floor(p[0]), (gint)floor(p[1]), (gint)floor(p[2])), ==, LRG_VOXEL_AIR);
		g_assert_cmpfloat(hypot(p[0] - at[0], p[2] - at[2]), <=, CRAFT_CUTSCENE_FAR + 0.1);
		g_assert_true(isfinite(c->photo->yaw) && isfinite(c->photo->pitch) && isfinite(c->photo->roll));
		/* not in the player's own head */
		g_assert_true(!c->cutscenes->scene->player || craft_client_photo_outside(c));
		return FALSE;
	}
	if (c->cutscenes->wanted != NULL)
	{
		if (waited == 4)
			hurry(c, 30.0);
		return FALSE;
	}
	g_test_message("%s in %s: %s", name, places[place].what, c->cutscenes->began > began ? "played" : "no room");
	if (places[place].room >= 0)
		g_assert_cmpuint(c->cutscenes->began, ==, began + (guint)places[place].room);
	n++;
	waited = 0;
	return FALSE;
}

/* the door shuts while it plays: the camera is never left in it */
static gboolean
walled_in(
	CraftClient *c
){
	static guint wall;

	if (step_frames == 1)
	{
		happens(c, "blast_door", 0, 0.5, 65.0, -5.5, TRUE);
		wall = 0;
		return FALSE;
	}
	if (wall == 0)
	{
		gint x;
		gint y;
		gint z;

		if (!craft_client_cutscene_playing(c))
			return FALSE;
		/* everything but the player's own cell is solid from here on */
		for (x = -13; x <= 13; x++)
			for (y = 65; y <= 74; y++)
				for (z = -13; z <= 13; z++)
					if (ABS(x) > 1 || ABS(z) > 1)
						craft_client_set_block(c, x, y, z, lrg_voxel_block_registry_lookup(c->registry, "stone"), 0);
		wall = 1;
		return FALSE;
	}
	g_assert_false(craft_client_cutscene_playing(c));
	g_assert_null(c->photo);
	return TRUE;
}

static void
case_camera(void)
{
	static const Step todo[] = { every_scene_everywhere, walled_in, NULL };
	static const gchar *const commands[] = {
		"/fill 19 64 -1 27 69 7 stone", "/fill 20 65 0 26 68 6 air",
		"/fill 21 64 -11 25 68 -6 stone", "/fill 22 65 -10 24 67 -8 air",
		"/fill 21 64 -23 25 90 -18 stone", "/fill 23 65 -21 23 90 -21 air",
		"/fill 13 20 13 33 64 33 stone",
		"/summon cow 4 65 4", NULL
	};

	if (in_subprocess())
		play(todo, commands, NULL);
}

/* ── settings ──────────────────────────────────────────────────────────── */

/* @name happens at @x: whether it plays */
static gint
plays(
	CraftClient *c,
	const gchar *name,
	gdouble      x
){
	static guint count;
	static guint begun_at;

	if (begun_at == 0)
	{
		begun_at = step_frames;
		count = c->cutscenes->began;
		c->hurt_at = 0;
		happens(c, name, 0, x, 65.0, -5.5, FALSE);
		return -1;
	}
	if (c->cutscenes->began > count)
	{
		begun_at = 0;
		craft_client_cutscene_stop(c);
		return 1;
	}
	if (c->cutscenes->wanted == NULL)
	{
		begun_at = 0;
		return 0;
	}
	return -1;
}

static gboolean
the_settings(
	CraftClient *c
){
	static guint at;
	/* what is set, what happens, where, and whether it plays */
	static const struct { const gchar *key; const gchar *value; const gchar *name; gdouble x; gint want; } rows[] = {
		{ NULL, NULL, "blast_door", 0.5, 1 },
		{ NULL, NULL, "blast_door", 0.5, 1 },
		{ "client.cutscenes.disabled", "colossus, Blast_Door", "blast_door", 0.5, 0 },
		{ NULL, NULL, "datacenter", 0.5, 1 },
		/* that one is for each place once, whatever is set */
		{ "client.cutscenes.disabled", "", "datacenter", 0.5, 0 },
		{ NULL, NULL, "datacenter", 6.5, 1 },
		{ NULL, NULL, "blast_door", 0.5, 1 },
		{ "client.cutscenes.once", "true", "blast_door", 6.5, 0 },
		{ NULL, NULL, "datacenter", -6.5, 0 },
		{ "client.cutscenes.once", "false", "datacenter", -6.5, 1 },
		{ "client.cutscenes.letterbox", "false", "blast_door", 0.5, 1 },
		{ "client.cutscenes.subtitles", "false", "blast_door", 0.5, 1 },
		{ "client.cutscenes.enabled", "false", "blast_door", 0.5, 0 }
	};
	gint got;

	step_began = g_get_monotonic_time();
	if (rows[at].key != NULL && step_frames > 0)
	{
		if (g_str_has_suffix(rows[at].key, "disabled"))
		{
			g_auto(GStrv) list = g_strsplit(rows[at].value, ",", -1);

			(void)craft_config_set_string_list(c->config, rows[at].key, (const gchar * const *)list, NULL);
		}
		else
			(void)craft_config_set_boolean(c->config, rows[at].key, *rows[at].value == 't', NULL);
	}
	got = plays(c, rows[at].name, rows[at].x);
	if (got < 0)
		return FALSE;
	g_test_message("%u: %s at %g: %s", at, rows[at].name, rows[at].x, got ? "played" : "did not");
	g_assert_cmpint(got, ==, rows[at].want);
	if (++at < G_N_ELEMENTS(rows))
		return FALSE;
	/* it is written down, to be read again another day */
	{
		g_autofree gchar *path = g_build_filename(g_getenv("XDG_STATE_HOME"), "librecraft", "cutscenes-seen", NULL);
		g_autofree gchar *text = NULL;

		g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
		g_assert_nonnull(strstr(text, "\nblast_door\n"));
		g_assert_nonnull(strstr(text, "\ndatacenter 0,65,-6 yard"));
		g_assert_null(strstr(text, "\nblast_door 0"));
		/* (0.93) a server that says the player asked for it, when they did not:
		 * switched off is switched off */
		happens(c, "blast_door", 0, 0.5, 65.0, -5.5, TRUE);
		g_assert_true(c->cutscenes->wanted_asked);
		c->cutscenes->asked_at = -100.0;
		{
			GVariantBuilder more;
			g_autoptr(GVariant) body = NULL;

			g_clear_pointer(&c->cutscenes->wanted, g_free);
			g_variant_builder_init(&more, G_VARIANT_TYPE_VARDICT);
			g_variant_builder_add(&more, "{sv}", "asked", g_variant_new_boolean(TRUE));
			body = g_variant_ref_sink(g_variant_new("(sudddda{sv})", "blast_door", 0, 0.5, 65.0, -5.5, 180.0, &more));
			craft_client_cutscene_packet(c, body);
			g_assert_false(c->cutscenes->wanted_asked);
			g_clear_pointer(&c->cutscenes->wanted, g_free);
		}
		g_clear_pointer(&c->cutscenes->seen, g_ptr_array_unref);
		g_assert_true(craft_config_set_boolean(c->config, "client.cutscenes.enabled", TRUE, NULL));
	}
	return TRUE;
}

static gboolean
read_again(
	CraftClient *c
){
	gint got = plays(c, "datacenter", 0.5);

	if (got < 0)
		return FALSE;
	g_assert_cmpint(got, ==, 0);
	return TRUE;
}

static void
case_settings(void)
{
	static const Step todo[] = { the_settings, read_again, NULL };

	if (in_subprocess())
		play(todo, NULL, NULL);
}

/* ── several ───────────────────────────────────────────────────────────── */

static gboolean
two_of_three(
	CraftClient *c
){
	if (step_frames == 1)
	{
		happens(c, "blast_door", 0, 0.5, 65.0, -5.5, FALSE);
		return FALSE;
	}
	if (c->cutscenes->began == 0)
		return FALSE;
	if (c->cutscenes->began == 1 && c->cutscenes->wanted == NULL && c->cutscenes->ended == 0)
	{
		/* in one tick, while the first plays */
		happens(c, "datacenter", 0, 0.5, 65.0, -5.5, FALSE);
		happens(c, "blast_door", 0, 6.5, 65.0, -5.5, FALSE);
		g_assert_cmpstr(c->cutscenes->wanted, ==, "datacenter");
		return FALSE;
	}
	/* the first is over soon enough for the second */
	if (c->cutscenes->began == 1 && c->cutscenes->ended == 0)
	{
		g_assert_cmpstr(c->cutscenes->scene->name, ==, "blast_door");
		c->cutscenes->wanted_since = GetTime();
		c->cutscenes->last -= 0.4;
		return FALSE;
	}
	if (c->cutscenes->began == 1)
		return FALSE;
	g_assert_cmpstr(c->cutscenes->scene != NULL ? c->cutscenes->scene->name : "datacenter", ==, "datacenter");
	g_assert_null(c->cutscenes->wanted);
	craft_client_cutscene_stop(c);
	return TRUE;
}

/* news of a while ago is none */
static gboolean
too_late(
	CraftClient *c
){
	static guint count;

	if (step_frames == 1)
	{
		count = c->cutscenes->began;
		happens(c, "blast_door", 0, 0.5, 65.0, -5.5, FALSE);
		return FALSE;
	}
	if (c->cutscenes->began == count)
		return FALSE;
	if (c->cutscenes->wanted == NULL && c->cutscenes->ended < c->cutscenes->began && c->cutscenes->time < 1.0)
	{
		happens(c, "blast_door", 0, 6.5, 65.0, -5.5, FALSE);
		c->cutscenes->time += 1.0;
		return FALSE;
	}
	if (craft_client_cutscene_playing(c))
	{
		/* (as long ago as it is when the first has run its length) */
		hurry(c, 0.4);
		return FALSE;
	}
	if (c->cutscenes->wanted != NULL)
	{
		c->cutscenes->wanted_since -= 10.0;
		c->hurt_at = g_get_monotonic_time();
		c->mode = CRAFT_GAME_MODE_SURVIVAL;
		return FALSE;
	}
	c->mode = CRAFT_GAME_MODE_CREATIVE;
	c->hurt_at = 0;
	g_assert_cmpuint(c->cutscenes->began, ==, count + 1);
	return TRUE;
}

static void
case_several(void)
{
	static const Step todo[] = { two_of_three, too_late, NULL };

	if (in_subprocess())
		play(todo, NULL, NULL);
}

/* ── mods ──────────────────────────────────────────────────────────────── */

static gboolean
mods_scenes(
	CraftClient *c
){
	const CraftCutscene *s;

	if (step_frames == 1)
	{
		happens(c, "tea_time", 0, 0.5, 65.0, -5.5, FALSE);
		return FALSE;
	}
	if (!craft_client_cutscene_playing(c))
		return FALSE;
	g_assert_cmpstr(c->cutscenes->scene->title, ==, "Tea time");
	/* the game's, as the mod has it; the broken one is left out */
	s = g_hash_table_lookup(c->cutscenes->table, "blast_door");
	g_assert_cmpstr(s->title, ==, "Mine");
	g_assert_null(g_hash_table_lookup(c->cutscenes->table, "broken"));
	g_assert_nonnull(g_hash_table_lookup(c->cutscenes->table, "colossus"));
	craft_client_cutscene_stop(c);
	return TRUE;
}

static void
case_mods(void)
{
	static const Step todo[] = { mods_scenes, NULL };
	static const struct { const gchar *name; const gchar *text; } files[] = {
		{ "mod.yaml", "id: tea\nname: Tea\nversion: \"1\"\nside: client\napi: 1\n" },
		{ "cutscenes/tea_time.yaml", "title: Tea time\nshots: [ { seconds: 3, path: [2, 1, 4] } ]\n" },
		{ "cutscenes/blast_door.yaml", "title: Mine\nshots: [ { seconds: 3, path: [2, 1, 4] } ]\n" },
		{ "cutscenes/broken.yaml", "title: Broken\n" }
	};
	const gchar *dir = g_getenv("CRAFT_SCENE_DIR");
	g_autofree gchar *extra = NULL;
	guint i;

	if (!in_subprocess())
		return;
	for (i = 0; i < G_N_ELEMENTS(files); i++)
	{
		g_autofree gchar *path = g_build_filename(dir, "mods", "tea", files[i].name, NULL);
		g_autofree gchar *parent = g_path_get_dirname(path);

		g_assert_cmpint(g_mkdir_with_parents(parent, 0755), ==, 0);
		g_assert_true(g_file_set_contents(path, files[i].text, -1, NULL));
	}
	/* (what is wrong with a file is a warning) */
	g_log_set_always_fatal(G_LOG_FATAL_MASK);
	g_log_set_fatal_mask("Librecraft-Client", G_LOG_FATAL_MASK);
	mod_paths = g_strdup_printf("  mods: { paths: ['%s/mods'] }\n", dir);
	play(todo, NULL, extra);
	g_free(mod_paths);
}

/* ── by way of the server ──────────────────────────────────────────────── */

/* --cutscene NAME@SECONDS, after the --exec lines */
static gboolean
by_script(
	CraftClient *c
){
	static gdouble looked;

	/* at the floor before one's feet; the server hears of it a moment later */
	if (step_frames == 1)
	{
		c->yaw = 0.0;
		c->pitch = -35.0;
		looked = GetTime();
	}
	if (GetTime() - looked < 1.0)
		return FALSE;
	if (c->cutscenes->script == NULL)
	{
		g_assert_false(craft_client_set_cutscene(c, ""));
		g_assert_false(craft_client_set_cutscene(c, "x@"));
		g_assert_false(craft_client_set_cutscene(c, "x@soon"));
		g_assert_false(craft_client_set_cutscene(c, "x@-1"));
		g_assert_false(craft_client_set_cutscene(c, "x@900"));
		g_assert_true(craft_client_set_cutscene(c, "blast_door@0.5"));
	}
	if (c->cutscenes->began == 0)
	{
		g_assert_cmpuint(craft_client_cutscene_shot(c), ==, 1);
		return FALSE;
	}
	if (craft_client_cutscene_playing(c) && c->cutscenes->time < 0.5)
	{
		g_assert_cmpuint(craft_client_cutscene_shot(c), ==, 1);
		return FALSE;
	}
	g_assert_cmpuint(craft_client_cutscene_shot(c), ==, 2);
	/* the server knows what they look at */
	g_assert_cmpfloat(c->cutscenes->at[1], ==, 64.0);
	g_assert_cmpfloat(c->cutscenes->at[2], <, 0.5);
	craft_client_cutscene_stop(c);
	/* asked for, it was not seen by chance */
	g_assert_true(c->cutscenes->seen == NULL || c->cutscenes->seen->len == 0);
	g_clear_pointer(&c->cutscenes->script, g_free);
	return TRUE;
}

static gboolean
nobody_knows(
	CraftClient *c
){
	if (step_frames == 1)
		craft_client_send(c, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/cutscene no_such_scene"));
	g_assert_false(craft_client_cutscene_playing(c));
	return said(c, "there is none of that name");
}

static void
case_command(void)
{
	static const Step todo[] = { by_script, nobody_knows, NULL };

	if (in_subprocess())
		play(todo, NULL, NULL);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/cutscene/play/ends", case_ends);
	g_test_add_func("/cutscene/play/waits", case_waits);
	g_test_add_func("/cutscene/play/camera", case_camera);
	g_test_add_func("/cutscene/play/settings", case_settings);
	g_test_add_func("/cutscene/play/several", case_several);
	g_test_add_func("/cutscene/play/mods", case_mods);
	g_test_add_func("/cutscene/play/command", case_command);
	g_test_add_data_func("/cutscene/ends", "/cutscene/play/ends", run_case);
	g_test_add_data_func("/cutscene/waits", "/cutscene/play/waits", run_case);
	g_test_add_data_func("/cutscene/camera", "/cutscene/play/camera", run_case);
	g_test_add_data_func("/cutscene/settings", "/cutscene/play/settings", run_case);
	g_test_add_data_func("/cutscene/several", "/cutscene/play/several", run_case);
	g_test_add_data_func("/cutscene/mods", "/cutscene/play/mods", run_case);
	g_test_add_data_func("/cutscene/command", "/cutscene/play/command", run_case);
	return g_test_run();
}
