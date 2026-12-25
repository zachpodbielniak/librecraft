/* test-photo.c - photo mode, in a client that really runs
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Each case plays in a subprocess (a window per process, on a private X
 * server): a yard on a flat world, and steps that are taken between its
 * frames, on the client's own thread.
 *
 *   /photo/settings   the key, the pad's button and the options (no window)
 *   /photo/leave      every way it can end, and what is there afterwards
 *   /photo/hurt       falling, dying: the player is as vulnerable as before
 *   /photo/ride       it works from a seat and ends with the ride
 *   /photo/worlds     another world, a lost connection, leaving the world
 *   /photo/camera     where the camera may not go
 *   /photo/controls   the panel by functions and by gamepad; the world's time
 *                     is not touched
 *   /photo/still      a picture as large as the window, 4K, and one drawn in
 *                     parts; no HUD; no file is written over
 *   /photo/trace      a small ray traced picture; called off; the world left
 *                     and the client closed while one is under way
 *
 * Steps wait for what they need rather than for a number of frames: on a
 * loaded machine a frame may take half a second, and the server ticks on.
 */

#include <librecraft.h>
#include <librecraft-client.h>
#include <raylib.h>
#include <glib/gstdio.h>
#include <math.h>
#include <string.h>

#include "client/craft-client-private.h"
#include "client/craft-client-photo.h"

/* seconds a step may take before the case has failed */
#define PATIENCE (90)

typedef gboolean (*Step)(CraftClient *client);   /* TRUE: done, on to the next */

static const Step *steps;
static guint step_at;
static guint step_frames;    /* frames since the step began */
static guint last_frame;
static gint64 step_began;
static CraftClient *running;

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
		g_autofree gchar *path = g_build_filename(g_getenv("CRAFT_PHOTO_DIR"), "opened", NULL);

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
		"/gamemode creative", "/difficulty peaceful", "/time set 4000", "/tp 0.5 66 0.5", "/fill -14 64 -14 14 64 14 concrete", NULL
	};
	const gchar *dir = g_getenv("CRAFT_PHOTO_DIR");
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
	                       "  graphics: { quality: low, view_distance: 2, vertical_view_distance: 2, shadows: false }\n"
	                       "  photo: { pause: false, trace_samples: 2, trace_distance: 32, trace_threads: 2 }\n"
	                       "server:\n"
	                       "  world: { generator: flat, seed: 7 }\n"
	                       "  gameplay: { spawn_animals: false, spawn_monsters: false }\n"
	                       "  weather: { enabled: false }\n%s",
	                       dir, dir, extra != NULL ? extra : "");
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
	g_autofree gchar *dir = g_dir_make_tmp("craft-photo-XXXXXX", &error);
	guint i;

	g_assert_no_error(error);
	for (i = 0; i < 2; i++)
	{
		/* a try starts with nothing the one before left */
		g_autofree gchar *own = g_strdup_printf("%s/%u", dir, i);
		g_autofree gchar *opened = NULL;

		g_assert_cmpint(g_mkdir(own, 0755), ==, 0);
		g_setenv("CRAFT_PHOTO_DIR", own, TRUE);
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

/* everything photo mode can change, changed */
static void
upset(
	CraftClient *c
){
	static const gdouble away[3] = { 2.0, 3.0, 4.0 };
	guint row;

	craft_client_photo_enter(c);
	g_assert_nonnull(c->photo);
	craft_client_photo_move(c, away);
	c->photo->yaw += 77.0;
	c->photo->pitch = -33.0;
	c->photo->freeze = FALSE;
	c->photo->pointer = TRUE;
	for (row = CRAFT_PHOTO_ROW_ZOOM; row <= CRAFT_PHOTO_ROW_LINES; row++)
		craft_client_photo_change(c, (CraftPhotoRow)row, 3);
	g_assert_cmpfloat(craft_client_photo_hour(c, 10.0), !=, 10.0);
	g_assert_cmpfloat(craft_client_photo_zoom(c), >, 1.0);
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

/* ── leaving ───────────────────────────────────────────────────────────── */

static void
press(
	CraftClient *c,
	gint         button,
	gboolean     down
){
	lrg_input_mock_set_gamepad_button_state(c->pad_mock, 0, button, down ? LRG_KEY_STATE_DOWN : LRG_KEY_STATE_UP);
}

static gboolean
leave_by_row(
	CraftClient *c
){
	if (step_frames == 1)
	{
		note(c, &before);
		upset(c);
		return FALSE;
	}
	if (step_frames < 8)
	{
		g_assert_nonnull(c->photo);
		return FALSE;
	}
	if (c->photo != NULL)
	{
		craft_client_photo_activate(c, CRAFT_PHOTO_ROW_LEAVE);
		assert_as_before(c, FALSE);
		return FALSE;
	}
	/* and a few frames of the ordinary picture later */
	if (step_frames < 14)
		return FALSE;
	assert_as_before(c, FALSE);
	return TRUE;
}

/* holds a button until it is closed, lets go, and looks what the game made
 * of it: nothing */
static gboolean
leave_by_button(
	CraftClient *c,
	gint         button
){
	static guint gone;

	if (step_frames == 1)
	{
		gone = 0;
		upset(c);
	}
	else if (step_frames == 5)
		press(c, button, TRUE);
	else if (gone == 0 && step_frames > 5 && c->photo == NULL)
		gone = step_frames;
	else if (gone > 0 && step_frames == gone + 2)
		press(c, button, FALSE);
	else if (gone > 0 && step_frames > gone + 6)
	{
		g_assert_false(c->paused);
		g_assert_false(c->inventory_open);
		assert_as_before(c, FALSE);
		return TRUE;
	}
	return FALSE;
}

static gboolean
leave_by_b(
	CraftClient *c
){
	return leave_by_button(c, GRL_GAMEPAD_BUTTON_RIGHT_FACE_RIGHT);
}

static gboolean
leave_by_menu(
	CraftClient *c
){
	return leave_by_button(c, GRL_GAMEPAD_BUTTON_MIDDLE_RIGHT);
}

/* opened and closed without a frame between, and twice over */
static gboolean
leave_at_once(
	CraftClient *c
){
	upset(c);
	craft_client_photo_leave(c, NULL);
	assert_as_before(c, FALSE);
	craft_client_photo_leave(c, NULL);
	craft_client_photo_enter(c);
	craft_client_photo_enter(c);
	craft_client_photo_leave(c, NULL);
	assert_as_before(c, FALSE);
	return TRUE;
}

/* the server opens a window: the chest beside the player */
static gboolean
leave_by_window(
	CraftClient *c
){
	if (step_frames == 1)
	{
		upset(c);
		craft_client_send(c, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", 2, 65, 0));
	}
	if (!c->inventory_open || c->photo != NULL)
		return FALSE;
	g_assert_cmpstr(c->container_kind, ==, "chest");
	assert_as_before(c, FALSE);
	craft_client_set_inventory_open(c, FALSE);
	return TRUE;
}

/* no photo mode over a window or for the dead */
static gboolean
not_over_a_window(
	CraftClient *c
){
	c->research_open = TRUE;
	craft_client_photo_enter(c);
	g_assert_null(c->photo);
	c->research_open = FALSE;
	c->dead = TRUE;
	craft_client_photo_enter(c);
	g_assert_null(c->photo);
	c->dead = FALSE;
	return TRUE;
}

/* carried off within the world, a long way */
static gboolean
leave_by_teleport(
	CraftClient *c
){
	if (step_frames == 1)
	{
		upset(c);
		craft_client_send(c, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/tp 40.5 65 0.5"));
	}
	if (c->photo != NULL)
		return FALSE;
	g_assert_true(said(c, "somewhere else"));
	assert_as_before(c, TRUE);
	return TRUE;
}

static void
case_leave(void)
{
	static const Step todo[] = {
		leave_by_row, leave_by_b, leave_by_menu, leave_at_once, not_over_a_window, leave_by_window, leave_by_teleport, NULL
	};
	static const gchar *const commands[] = { "/fill 2 65 0 2 65 0 chest", NULL };

	if (in_subprocess())
		play(todo, commands, NULL);
}

/* ── being hurt ────────────────────────────────────────────────────────── */

static gboolean
on_the_tower(
	CraftClient *c
){
	if (step_frames == 1)
		craft_client_send(c, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/gamemode survival"));
	if (c->mode != CRAFT_GAME_MODE_SURVIVAL || !c->on_ground || c->pos[1] < 72.0)
		return FALSE;
	note(c, &before);
	upset(c);
	return TRUE;
}

/* the floor goes: the player falls with the camera above, and it hurts */
static gboolean
fall(
	CraftClient *c
){
	static gdouble was;
	static gboolean fell;

	if (step_frames == 1)
	{
		was = c->health;
		craft_client_send(c, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/fill -1 65 -1 1 72 1 air"));
	}
	if (c->photo != NULL)
	{
		/* standing still is not hanging in the air */
		fell |= c->pos[1] < 71.0;
		g_assert_cmpfloat(c->health, >=, was - 1e-6);
		return FALSE;
	}
	g_assert_true(fell);
	g_assert_cmpfloat(c->health, <, was);
	g_assert_true(said(c, "you were hurt"));
	assert_as_before(c, TRUE);
	return TRUE;
}

static gboolean
die(
	CraftClient *c
){
	if (step_frames == 1)
	{
		upset(c);
		craft_client_send(c, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/tp 0.5 140 0.5"));
		/* (that far is another place: photo mode ends with it) */
		return FALSE;
	}
	if (c->pos[1] > 100.0 && c->photo == NULL)
		craft_client_photo_enter(c);
	if (!c->dead)
		return FALSE;
	/* the frame that saw it has closed it, or the next one does */
	if (c->photo != NULL)
		return FALSE;
	assert_as_before(c, TRUE);
	return TRUE;
}

static void
case_hurt(void)
{
	static const Step todo[] = { on_the_tower, fall, die, NULL };
	static const gchar *const commands[] = { "/fill -1 65 -1 1 72 1 stone", "/tp 0.5 73.2 0.5", NULL };

	if (in_subprocess())
		play(todo, commands, NULL);
}

/* ── riding ────────────────────────────────────────────────────────────── */

static gboolean
get_in(
	CraftClient *c
){
	GHashTableIter iter;
	gpointer v;

	if (step_frames % 20 == 1)
	{
		g_hash_table_iter_init(&iter, c->entities);
		while (g_hash_table_iter_next(&iter, NULL, &v))
		{
			CraftClientEntity *e = v;

			if (craft_client_vehicle_spec(c, e) != NULL)
				craft_client_send(c, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", e->id, FALSE));
		}
	}
	if (c->vehicle == 0 || !c->driving)
		return FALSE;
	note(c, &before);
	craft_client_photo_enter(c);
	return TRUE;
}

/* it goes on rolling with nobody at the wheel, and the camera with it */
static gboolean
ride(
	CraftClient *c
){
	static gdouble start[3];
	static gdouble off[3];
	gdouble eye[3];
	gdouble dir[3];
	guint k;

	craft_client_player_eye(c, eye, dir);
	if (step_frames == 1)
	{
		static const gdouble away[3] = { 0.0, 4.0, 0.0 };

		craft_client_photo_move(c, away);
		c->vstate.speed = 6.0;
		memcpy(start, eye, sizeof start);
		for (k = 0; k < 3; k++)
			off[k] = c->photo->pos[k] - eye[k];
		return FALSE;
	}
	g_assert_nonnull(c->photo);
	if (hypot(eye[0] - start[0], eye[2] - start[2]) < 1.0)
		return FALSE;
	/* (the eye above has moved since the camera was last put beside it by one
	 * frame's way at most) */
	for (k = 0; k < 3; k++)
		g_assert_cmpfloat(fabs(c->photo->pos[k] - eye[k] - off[k]), <, 1.0);
	return TRUE;
}

static gboolean
get_out(
	CraftClient *c
){
	if (step_frames == 1)
		craft_client_send(c, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 0));
	if (c->vehicle != 0 || c->photo != NULL)
		return FALSE;
	g_assert_true(said(c, "your ride did"));
	assert_as_before(c, TRUE);
	return TRUE;
}

static void
case_ride(void)
{
	static const Step todo[] = { get_in, ride, get_out, NULL };
	static const gchar *const commands[] = { "/summon atv 2.5 65 0.5", NULL };

	if (in_subprocess())
		play(todo, commands, NULL);
}

/* ── other worlds ──────────────────────────────────────────────────────── */

static gboolean
to_the_moon(
	CraftClient *c
){
	if (step_frames == 1)
	{
		note(c, &before);
		upset(c);
		craft_client_send(c, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/tp -1599700 120 200"));
	}
	if (c->photo != NULL)
		return FALSE;
	g_assert_cmpint(craft_dimension_at(c->pos[0], c->pos[2]), ==, CRAFT_DIMENSION_MOON);
	assert_as_before(c, TRUE);
	return TRUE;
}

/* the connection goes */
static gboolean
lose_the_server(
	CraftClient *c
){
	if (step_frames == 1)
	{
		upset(c);
		craft_client_trace_start(c, NULL);
		return FALSE;
	}
	if (step_frames == 3)
		craft_connection_close(c->conn, "the wire was cut");
	if (step_frames < 3 || c->state == CRAFT_CLIENT_PLAYING || c->photo != NULL)
		return FALSE;
	g_assert_cmpint(c->state, ==, CRAFT_CLIENT_DISCONNECTED);
	return TRUE;
}

/* and leaving for the title menu clears up the rest */
static gboolean
to_the_title(
	CraftClient *c
){
	/* the button of the screen that says why */
	press(c, GRL_GAMEPAD_BUTTON_RIGHT_FACE_RIGHT, c->state == CRAFT_CLIENT_DISCONNECTED && step_frames % 40 > 20);
	return c->state == CRAFT_CLIENT_MENU && c->trace == NULL;
}

static void
case_worlds(void)
{
	static const Step todo[] = { to_the_moon, lose_the_server, to_the_title, NULL };

	if (in_subprocess())
		play(todo, NULL, NULL);
}

/* ── the camera ────────────────────────────────────────────────────────── */

/* wherever it is, it may be there */
static void
assert_in_bounds(
	CraftClient *c,
	gdouble      limit
){
	const gdouble *at = c->photo->pos;
	gdouble eye[3];
	gdouble dir[3];
	gdouble feet[3];
	gdouble d;
	guint k;
	LrgVoxelRayHit hit;

	craft_client_player_eye(c, eye, dir);
	d = sqrt((at[0] - eye[0]) * (at[0] - eye[0]) + (at[1] - eye[1]) * (at[1] - eye[1]) + (at[2] - eye[2]) * (at[2] - eye[2]));
	g_assert_cmpfloat(d, <=, limit + 1e-6);
	if (d < 1e-6)
		return;
	/* asked of the world, not of the function that is tested */
	memcpy(feet, at, sizeof feet);
	feet[1] -= 0.1;
	g_assert_true(lrg_voxel_world_box_is_clear_d(c->world, feet, 0.1, 0.2));
	for (k = 0; k < 3; k++)
		dir[k] = (at[k] - eye[k]) / d;
	g_assert_false(lrg_voxel_world_raycast(c->world, LRG_VOXEL_RAY_COLLIDABLE, eye[0], eye[1], eye[2], dir[0], dir[1], dir[2], d, &hit));
}

/* a room without a door round the player: the camera stays in it */
static gboolean
in_the_room(
	CraftClient *c
){
	static GRand *rand;
	guint i;

	if (step_frames == 1)
	{
		rand = g_rand_new_with_seed(81);
		craft_client_photo_enter(c);
	}
	for (i = 0; i < 400; i++)
	{
		gdouble way[3];
		guint k;

		for (k = 0; k < 3; k++)
			way[k] = g_rand_double_range(rand, -6.0, 6.0);
		craft_client_photo_move(c, way);
		assert_in_bounds(c, 32.0);
		/* the walls stand at 4, the roof lies on 69; one of them is glass */
		g_assert_cmpfloat(fabs(c->photo->pos[0] - 0.5), <, 3.5);
		g_assert_cmpfloat(fabs(c->photo->pos[2] - 0.5), <, 3.5);
		g_assert_cmpfloat(c->photo->pos[1], <, 69.0);
		g_assert_cmpfloat(c->photo->pos[1], >, 65.0);
	}
	if (step_frames < 5)
		return FALSE;
	/* nor does a script get it out */
	craft_client_photo_run(c, "at=0.5 80 0.5");
	assert_in_bounds(c, 32.0);
	g_assert_cmpfloat(c->photo->pos[1], <, 69.0);
	craft_client_photo_leave(c, NULL);
	craft_client_send(c, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/tp 0.5 73 0.5"));
	g_rand_free(rand);
	return TRUE;
}

/* on the roof, in the open: as far as the limit and no farther */
static gboolean
in_the_open(
	CraftClient *c
){
	static const gdouble far_up[3] = { 3.0, 90.0, 5.0 };
	static const gdouble far_off[3] = { 90.0, 1.0, 0.0 };
	static const gdouble down[3] = { 0.0, -40.0, 0.0 };
	gdouble eye[3];
	gdouble dir[3];
	gdouble d;

	if (!c->on_ground || c->pos[1] < 69.5)
		return FALSE;
	craft_client_photo_enter(c);
	craft_client_photo_move(c, far_up);
	assert_in_bounds(c, 32.0);
	craft_client_player_eye(c, eye, dir);
	d = c->photo->pos[1] - eye[1];
	g_assert_cmpfloat(d, >, 25.0);
	craft_client_photo_move(c, far_off);
	assert_in_bounds(c, 32.0);
	/* into the ground, and into the room under the roof */
	craft_client_photo_move(c, down);
	assert_in_bounds(c, 32.0);
	g_assert_cmpfloat(c->photo->pos[1], >, 65.0);
	/* a nearer limit pulls it in */
	g_assert_true(craft_config_set_double(c->config, "client.photo.distance", 6.0, NULL));
	return TRUE;
}

static gboolean
pulled_in(
	CraftClient *c
){
	if (step_frames < 3)
		return FALSE;
	assert_in_bounds(c, 6.0);
	craft_config_set_double(c->config, "client.photo.distance", 32.0, NULL);
	craft_client_photo_run(c, "at=0.5 73.5 6.5");
	assert_in_bounds(c, 32.0);
	g_assert_cmpfloat(fabs(c->photo->pos[2] - 6.5), <, 1e-6);
	/* a wall goes up between the two */
	craft_client_send(c, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/fill -3 70 3 3 76 3 stone"));
	return TRUE;
}

static gboolean
walled_off(
	CraftClient *c
){
	if (lrg_voxel_world_get_voxel(c->world, 0, 73, 3) == LRG_VOXEL_AIR || step_frames < 3)
		return FALSE;
	/* (the frame after the wall came has moved it) */
	if (c->photo->pos[2] > 3.0)
		return FALSE;
	assert_in_bounds(c, 32.0);
	g_assert_cmpfloat(c->photo->pos[2], >, 1.0);
	/* oil hides what is in it; water does not */
	{
		gdouble eye[3];
		gdouble dir[3];
		const gdouble in_oil[3] = { 21.2, 64.5, 0.5 };
		const gdouble in_water[3] = { 21.2, 64.5, -5.5 };
		const gdouble above[3] = { 21.2, 65.5, 0.5 };

		craft_client_player_eye(c, eye, dir);
		g_assert_cmpstr(lrg_voxel_block_registry_get_name(c->registry, lrg_voxel_world_get_voxel(c->world, 20, 64, 0)), ==, "crude_oil");
		g_assert_cmpstr(lrg_voxel_block_registry_get_name(c->registry, lrg_voxel_world_get_voxel(c->world, 20, 64, -6)), ==, "water");
		g_assert_true(craft_client_photo_allows(c, eye, above));
		g_assert_false(craft_client_photo_allows(c, eye, in_oil));
		g_assert_true(craft_client_photo_allows(c, eye, in_water));
	}
	/* where nothing has arrived it does not go */
	{
		const gdouble eye[3] = { 5000.5, 80.0, 0.5 };
		const gdouble there[3] = { 5003.5, 80.0, 0.5 };

		g_assert_false(craft_client_photo_allows(c, eye, there));
	}
	return TRUE;
}

static void
case_camera(void)
{
	static const Step todo[] = { in_the_room, in_the_open, pulled_in, walled_off, NULL };
	static const gchar *const commands[] = {
		/* a room of stone, one wall of it glass */
		"/fill -4 65 -4 4 69 4 stone", "/fill -3 65 -3 3 68 3 air", "/fill -3 65 -4 3 68 -4 glass",
		/* two pools outside, wide enough to be looked into from the roof */
		"/fill 18 64 -1 21 64 1 crude_oil", "/fill 18 64 -7 21 64 -5 water",
		"/tp 0.5 65 0.5", NULL
	};

	if (in_subprocess())
		play(todo, commands, NULL);
}

/* ── the controls ──────────────────────────────────────────────────────── */

static guint64 time_was;
static gint64 time_at;

static gboolean
another_hour(
	CraftClient *c
){
	if (step_frames == 1)
	{
		time_was = c->world_time;
		time_at = g_get_monotonic_time();
		craft_client_photo_enter(c);
		g_assert_cmpfloat(craft_client_photo_hour(c, 7.5), ==, 7.5);
		craft_client_photo_run(c, "hour=23");
		g_assert_cmpfloat(craft_client_photo_hour(c, 7.5), ==, 23.0);
	}
	/* a night sky, and the server's morning goes on */
	if (step_frames < 5 || c->world_time < time_was + 40)
		return FALSE;
	g_assert_cmpfloat(c->daylight, <, 0.05);
	g_assert_cmpuint(c->world_time - time_was, <=, (guint64)((g_get_monotonic_time() - time_at) / 50000 + 60));
	craft_client_photo_activate(c, CRAFT_PHOTO_ROW_HOUR);
	return TRUE;
}

static gboolean
and_back(
	CraftClient *c
){
	if (step_frames < 3)
		return FALSE;
	g_assert_cmpfloat(c->daylight, >, 0.5);
	return TRUE;
}

/* every control up and down again */
static gboolean
rows(
	CraftClient *c
){
	CraftClientPhoto *p = c->photo;
	guint row;
	guint i;

	for (row = 0; row < CRAFT_PHOTO_N_ROWS; row++)
		for (i = 0; i < 300; i++)
			craft_client_photo_change(c, (CraftPhotoRow)row, i < 150 ? 1 : -1);
	g_assert_cmpfloat(p->fov, >, 5.0);
	g_assert_cmpfloat(p->fov, <=, 110.0);
	g_assert_cmpfloat(p->aperture, ==, 0.0f);
	craft_client_photo_change(c, CRAFT_PHOTO_ROW_LENS, 1);
	g_assert_cmpfloat(p->aperture, ==, 16.0f);
	/* the frame of a 16 : 9 picture in this window */
	{
		gint x;
		gint y;
		gint w;
		gint h;

		g_assert_true(craft_config_set_string(c->config, "client.photo.size", "4k", NULL));
		craft_client_photo_frame(c, &x, &y, &w, &h);
		g_assert_cmpint(ABS(w * 9 - h * 16), <=, 16);
		g_assert_true(w == c->width || h == c->height);
		g_assert_true(craft_config_set_string(c->config, "client.photo.size", "window", NULL));
	}
	/* what is in front is in focus: the pillar */
	craft_client_photo_run(c, "at=0.5 66.5 0.5,face=0.5 66.5 -5.5,lens=1.4,focus=auto");
	return TRUE;
}

static gboolean
focus(
	CraftClient *c
){
	if (fabs(c->photo->focus - 5.5) > 0.1)
		return FALSE;
	craft_client_photo_activate(c, CRAFT_PHOTO_ROW_RESET);
	g_assert_cmpfloat(c->photo->aperture, ==, 0.0f);
	g_assert_cmpuint(c->photo->row, ==, CRAFT_PHOTO_ROW_TAKE);
	return TRUE;
}

/* the d-pad walks the panel, the sticks fly and turn, the player stands */
static gboolean
by_pad(
	CraftClient *c
){
	static gdouble at[3];
	static gdouble yaw;
	static gdouble stood[3];

	switch (step_frames)
	{
	case 1:
		memcpy(stood, c->pos, sizeof stood);
		break;
	case 3:
		press(c, GRL_GAMEPAD_BUTTON_LEFT_FACE_DOWN, TRUE);
		break;
	case 5:
		press(c, GRL_GAMEPAD_BUTTON_LEFT_FACE_DOWN, FALSE);
		break;
	case 7:
		g_assert_cmpuint(c->photo->row, >=, CRAFT_PHOTO_ROW_SIZE);
		memcpy(at, c->photo->pos, sizeof at);
		yaw = c->photo->yaw;
		lrg_input_mock_set_gamepad_axis(c->pad_mock, 0, GRL_GAMEPAD_AXIS_LEFT_Y, -1.0f);
		lrg_input_mock_set_gamepad_axis(c->pad_mock, 0, GRL_GAMEPAD_AXIS_RIGHT_X, 1.0f);
		break;
	default:
		break;
	}
	if (step_frames <= 7 || hypot(c->photo->pos[0] - at[0], c->photo->pos[2] - at[2]) < 0.5 || fabs(c->photo->yaw - yaw) < 2.0)
		return FALSE;
	lrg_input_mock_set_gamepad_axis(c->pad_mock, 0, GRL_GAMEPAD_AXIS_LEFT_Y, 0.0f);
	lrg_input_mock_set_gamepad_axis(c->pad_mock, 0, GRL_GAMEPAD_AXIS_RIGHT_X, 0.0f);
	g_assert_cmpfloat(fabs(c->pos[0] - stood[0]) + fabs(c->pos[1] - stood[1]) + fabs(c->pos[2] - stood[2]), <, 1e-3);
	return TRUE;
}

/* alone, the world can stand still, and goes on afterwards */
static gboolean
frozen(
	CraftClient *c
){
	if (step_frames == 1)
	{
		g_assert_false(craft_client_world_paused(c));
		c->photo->freeze = TRUE;
	}
	if (c->photo != NULL)
	{
		if (!craft_client_world_paused(c))
			return FALSE;
		craft_client_photo_leave(c, NULL);
		return FALSE;
	}
	return !craft_client_world_paused(c);
}

static void
case_controls(void)
{
	static const Step todo[] = { another_hour, and_back, rows, focus, by_pad, frozen, NULL };
	static const gchar *const commands[] = { "/fill 0 65 -6 0 68 -6 bricks", NULL };

	if (in_subprocess())
		play(todo, commands, NULL);
}

/* ── pictures ──────────────────────────────────────────────────────────── */

static gchar *
file_in(
	const gchar *name
){
	return g_build_filename(g_getenv("CRAFT_PHOTO_DIR"), name, NULL);
}

/* the PNGs in the pictures' folder, and nothing half done beside them */
static guint
count_pictures(void)
{
	g_autofree gchar *dir = file_in("pictures");
	g_autoptr(GDir) d = g_dir_open(dir, 0, NULL);
	const gchar *name;
	guint n = 0;

	while (d != NULL && (name = g_dir_read_name(d)) != NULL)
	{
		g_autofree gchar *path = g_build_filename(dir, name, NULL);
		GStatBuf st;

		g_assert_true(g_str_has_prefix(name, "librecraft_photo_"));
		g_assert_true(g_str_has_suffix(name, ".png"));
		g_assert_cmpint(g_stat(path, &st), ==, 0);
		g_assert_cmpint(st.st_size, >, 1000);
		n++;
	}
	return n;
}

static gdouble
difference(
	Image  a,
	Image  b,
	guint *worst
){
	const guint8 *pa = a.data;
	const guint8 *pb = b.data;
	gsize n = (gsize)a.width * (gsize)a.height * 4u;
	gdouble sum = 0.0;
	gsize i;

	g_assert_cmpint(a.width, ==, b.width);
	g_assert_cmpint(a.height, ==, b.height);
	*worst = 0;
	for (i = 0; i < n; i++)
	{
		guint d = (guint)ABS((gint)pa[i] - (gint)pb[i]);

		sum += d;
		*worst = MAX(*worst, d);
	}
	return sum / (gdouble)n;
}

static Image
load(
	const gchar *name
){
	g_autofree gchar *path = file_in(name);
	Image img = LoadImage(path);

	g_assert_nonnull(img.data);
	ImageFormat(&img, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
	return img;
}

/* the window as it is, with and without the panel over it */
static gboolean
window_picture(
	CraftClient *c
){
	static Image plain;
	guint worst;

	if (step_frames == 1)
	{
		g_autofree gchar *file = file_in("window.png");
		g_autofree gchar *words = g_strdup_printf("at=5 69 7,face=0.5 66 0.5,lines=thirds,panel=on,take=%s", file);

		craft_client_photo_run(c, words);
		return FALSE;
	}
	if (craft_client_photo_busy(c))
		return FALSE;
	if (c->photo->panel)
	{
		/* nothing over the next frames: the window is the picture then */
		c->photo->panel = FALSE;
		c->photo->lines = LRG_PHOTO_GRID_NONE;
		c->photo->notice_until = 0.0;
		c->photo->flash = 0.0;
		step_frames = 2;
		return FALSE;
	}
	if (step_frames < 6)
		return FALSE;
	{
		Image shown = LoadImageFromScreen();
		gdouble mean;

		plain = load("window.png");
		ImageFormat(&shown, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
		g_assert_cmpint(plain.width, ==, c->width);
		g_assert_cmpint(plain.height, ==, c->height);
		/* the panel's place shows what is behind it, in the file as in the
		 * window without it */
		mean = difference(plain, shown, &worst);
		g_test_message("file and window: %.3f on average, %u at most", mean, worst);
		g_assert_cmpfloat(mean, <, 1.0);
		UnloadImage(shown);
		UnloadImage(plain);
	}
	return TRUE;
}

static gboolean
in_4k(
	CraftClient *c
){
	if (step_frames == 1)
	{
		g_autofree gchar *file = file_in("large.png");
		g_autofree gchar *words = g_strdup_printf("size=4k,panel=on,take=%s", file);

		craft_client_photo_run(c, words);
		return FALSE;
	}
	if (craft_client_photo_busy(c))
		return FALSE;
	g_assert_cmpuint(c->photo->tiles, ==, 1);
	{
		Image large = load("large.png");
		Image small = load("window.png");
		guint worst;
		gdouble mean;

		g_assert_cmpint(large.width, ==, 3840);
		g_assert_cmpint(large.height, ==, 2160);
		/* the same view, only more of it: the window is not quite 16 : 9 */
		ImageResize(&large, small.height * 16 / 9, small.height);
		{
			gint w = MIN(large.width, small.width);

			ImageCrop(&large, (Rectangle){ (gfloat)((large.width - w) / 2), 0.0f, (gfloat)w, (gfloat)large.height });
			ImageCrop(&small, (Rectangle){ (gfloat)((small.width - w) / 2), 0.0f, (gfloat)w, (gfloat)small.height });
		}
		mean = difference(large, small, &worst);
		g_test_message("4K scaled down and the window: %.3f on average, %u at most", mean, worst);
		g_assert_cmpfloat(mean, <, 6.0);
		UnloadImage(large);
		UnloadImage(small);
	}
	return TRUE;
}

/* a card with small targets: the same picture in parts */
static gboolean
in_parts(
	CraftClient *c
){
	if (step_frames == 1)
	{
		g_autofree gchar *file = file_in("whole.png");
		g_autofree gchar *words = g_strdup_printf("size=1080p,take=%s", file);

		craft_client_photo_run(c, words);
		return FALSE;
	}
	if (craft_client_photo_busy(c))
		return FALSE;
	if (c->photo->most != 1024)
	{
		g_autofree gchar *file = file_in("parts.png");
		g_autofree gchar *words = g_strdup_printf("take=%s", file);

		c->photo->most = 1024;
		craft_client_photo_run(c, words);
		return FALSE;
	}
	g_assert_cmpuint(c->photo->tiles, >, 3);
	{
		Image whole = load("whole.png");
		Image parts = load("parts.png");
		guint worst;
		gdouble mean = difference(whole, parts, &worst);

		g_test_message("in one piece and in %u: %.3f on average, %u at most", c->photo->tiles, mean, worst);
		g_assert_cmpint(parts.width, ==, 1920);
		g_assert_cmpint(parts.height, ==, 1080);
		g_assert_cmpfloat(mean, <, 1.0);
		UnloadImage(whole);
		UnloadImage(parts);
	}
	/* and with one that has no room at all it says so */
	c->photo->most = 256;
	craft_client_photo_take(c, NULL);
	return TRUE;
}

static gboolean
no_room(
	CraftClient *c
){
	if (craft_client_photo_busy(c))
		return FALSE;
	g_assert_nonnull(c->photo->notice);
	g_assert_nonnull(strstr(c->photo->notice, "no room"));
	g_assert_cmpuint(count_pictures(), ==, 0);
	c->photo->most = 0;
	craft_client_photo_run(c, "size=window");
	return TRUE;
}

/* several in the same second, with their own names */
static gboolean
own_names(
	CraftClient *c
){
	static guint taken;

	if (craft_client_photo_busy(c))
		return FALSE;
	if (taken < 4)
	{
		craft_client_photo_take(c, NULL);
		taken++;
		return FALSE;
	}
	g_assert_cmpuint(count_pictures(), ==, 4);
	/* one is asked for and photo mode closed before a frame has seen it: that
	 * is no picture, and no file */
	craft_client_photo_take(c, NULL);
	craft_client_photo_leave(c, NULL);
	return TRUE;
}

/* the shutter and then, before the pixels are back, out: it is written */
static gboolean
kept(
	CraftClient *c
){
	static gboolean left;

	if (step_frames == 1)
	{
		craft_client_photo_enter(c);
		craft_client_photo_take(c, NULL);
		return FALSE;
	}
	if (!left && c->photo->taken != 0)
	{
		craft_client_photo_leave(c, NULL);
		left = TRUE;
	}
	if (!left || craft_client_photo_busy(c))
		return FALSE;
	g_assert_cmpuint(count_pictures(), ==, 5);
	return TRUE;
}

static gboolean
with_a_lens(
	CraftClient *c
){
	if (step_frames == 1)
	{
		g_autofree gchar *file = file_in("lens.png");
		g_autofree gchar *words = g_strdup_printf("size=1080p,at=0.5 66.5 6.5,face=0.5 66.5 0.5,lens=1,fov=40,focus=2,player=off,style=noir,take=%s", file);

		craft_client_photo_run(c, words);
		return FALSE;
	}
	if (craft_client_photo_busy(c))
		return FALSE;
	{
		Image img = load("lens.png");
		const guint8 *px = img.data;
		gsize i;

		g_assert_cmpint(img.width, ==, 1920);
		/* noir has no colour left */
		for (i = 0; i < (gsize)img.width * (gsize)img.height * 4u; i += 404u)
		{
			g_assert_cmpint(ABS((gint)px[i] - (gint)px[i + 1]), <=, 3);
			g_assert_cmpint(ABS((gint)px[i] - (gint)px[i + 2]), <=, 3);
		}
		UnloadImage(img);
	}
	return TRUE;
}

static void
case_still(void)
{
	static const Step todo[] = { window_picture, in_4k, in_parts, no_room, own_names, kept, with_a_lens, NULL };
	static const gchar *const commands[] = {
		"/time set 6000", "/fill 3 65 -3 3 67 -3 bricks", "/fill -3 65 -3 -3 65 -3 fuel_pump", "/fill -2 65 2 -2 65 2 lamp", NULL
	};

	if (in_subprocess())
		play(todo, commands, NULL);
}

/* ── ray tracing ───────────────────────────────────────────────────────── */

static gboolean
trace_one(
	CraftClient *c
){
	if (step_frames == 1)
	{
		g_autofree gchar *file = file_in("trace.png");
		g_autofree gchar *words = g_strdup_printf("at=5 69 7,face=0.5 66 0.5,trace=%s", file);

		craft_client_photo_run(c, words);
		g_assert_nonnull(c->trace);
		/* one at a time */
		craft_client_trace_start(c, NULL);
		return FALSE;
	}
	/* photo mode may be closed meanwhile */
	if (step_frames == 4)
		craft_client_photo_leave(c, NULL);
	if (craft_client_photo_busy(c))
		return FALSE;
	{
		Image img = load("trace.png");
		const guint8 *px = img.data;
		gdouble top = 0.0;
		gdouble low = 0.0;
		gint x;

		g_assert_cmpint(img.width, ==, c->width);
		g_assert_cmpint(img.height, ==, c->height);
		/* sky above, more blue than red; below it the yard, which is not black */
		for (x = 0; x < img.width; x++)
		{
			const guint8 *a = px + ((gsize)10 * img.width + x) * 4;
			const guint8 *b = px + ((gsize)(img.height - 10) * img.width + x) * 4;

			top += a[2] - a[0];
			low += b[0] + b[1] + b[2];
		}
		g_assert_cmpfloat(top / img.width, >, 10.0);
		g_assert_cmpfloat(low / img.width, >, 60.0);
		UnloadImage(img);
	}
	return TRUE;
}

/* one that would take an hour, called off */
static gboolean
call_it_off(
	CraftClient *c
){
	if (step_frames == 1)
	{
		g_autofree gchar *file = file_in("never.png");
		g_autofree gchar *words = g_strdup_printf("trace=%s", file);

		craft_config_set_int(c->config, "client.photo.trace_samples", 4096, NULL);
		craft_config_set_int(c->config, "client.photo.trace_seconds", 3600, NULL);
		craft_client_photo_run(c, words);
		return FALSE;
	}
	if (step_frames == 6)
		craft_client_photo_activate(c, CRAFT_PHOTO_ROW_TRACE);
	if (step_frames < 6 || craft_client_photo_busy(c))
		return FALSE;
	{
		g_autofree gchar *file = file_in("never.png");

		g_assert_false(g_file_test(file, G_FILE_TEST_EXISTS));
	}
	/* before a frame has seen it at all */
	craft_client_trace_start(c, NULL);
	craft_client_trace_cancel(c);
	return TRUE;
}

/* the world is changed under it, left, and another one entered */
static gboolean
leave_under_it(
	CraftClient *c
){
	if (c->trace != NULL && step_frames == 1)
		return FALSE;
	if (step_frames <= 3)
	{
		if (c->trace == NULL)
			craft_client_trace_start(c, NULL);
		craft_client_send(c, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/fill -8 65 -8 8 70 8 stone"));
		return FALSE;
	}
	if (step_frames == 12)
		craft_client_request_leave(c);
	return c->state == CRAFT_CLIENT_MENU && c->photo == NULL;
}

static gboolean
back_again(
	CraftClient *c
){
	if (step_frames == 1)
		craft_client_request_world(c, "yard", NULL);
	return c->state == CRAFT_CLIENT_PLAYING && c->frames_playing > 20 && c->trace == NULL &&
	       lrg_voxel_world_get_chunk_count(c->world) > 0;
}

/* closing the client with one under way: craft_client_run() returns */
static gboolean
close_under_it(
	CraftClient *c
){
	if (step_frames == 1)
	{
		craft_client_photo_enter(c);
		g_assert_nonnull(c->photo);
		craft_client_trace_start(c, NULL);
	}
	return step_frames > 5;
}

static void
case_trace(void)
{
	static const Step todo[] = { trace_one, call_it_off, leave_under_it, back_again, close_under_it, NULL };
	static const gchar *const commands[] = {
		"/fill 3 65 -3 3 67 -3 bricks", "/fill -3 65 -3 -3 65 -3 fuel_pump", "/fill -2 65 2 -2 65 2 lamp",
		"/fill 4 64 3 7 64 6 water", "/fill -6 65 0 -6 67 0 glass", "/summon travel_trailer -8.5 65 6.5", NULL
	};

	if (in_subprocess())
		play(todo, commands, NULL);
}

/* ── the options, without a window ─────────────────────────────────────── */

static void
test_settings(void)
{
	static const gchar *const options[] = {
		"client.photo.distance", "client.photo.pause", "client.photo.show_player", "client.photo.speed", "client.photo.size",
		"client.photo.trace_samples", "client.photo.trace_seconds", "client.photo.trace_threads", "client.photo.trace_distance",
		"client.photo.trace_memory"
	};
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autofree gchar *key = NULL;
	guint i;
	guint k;

	for (i = 0; i < G_N_ELEMENTS(options); i++)
		g_assert_nonnull(craft_config_schema_lookup(options[i]));
	g_assert_cmpstr(craft_client_key_option(CRAFT_KEY_PHOTO), ==, "client.controls.keys.photo");
	g_assert_cmpstr(craft_pad_option(CRAFT_KEY_PHOTO), ==, "client.controls.pad.photo");
	/* a key and a button of its own */
	key = craft_config_get_string(config, "client.controls.keys.photo");
	for (k = 0; k < CRAFT_N_KEYS; k++)
	{
		g_autofree gchar *other = craft_config_get_string(config, craft_client_key_option((CraftKey)k));
		const gchar *pad = craft_pad_option((CraftKey)k);

		if (k == CRAFT_KEY_PHOTO)
			continue;
		g_assert_cmpstr(key, !=, other);
		if (pad != NULL)
		{
			g_autofree gchar *mine = craft_config_get_string(config, "client.controls.pad.photo");
			g_autofree gchar *its = craft_config_get_string(config, pad);

			g_assert_cmpstr(mine, !=, its);
		}
	}
	/* no more than the option allows */
	g_assert_false(craft_config_set_double(config, "client.photo.distance", 1000.0, NULL));
	g_assert_false(craft_config_set_string(config, "client.photo.size", "8k", NULL));
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/photo/settings", test_settings);
	g_test_add_func("/photo/play/leave", case_leave);
	g_test_add_func("/photo/play/hurt", case_hurt);
	g_test_add_func("/photo/play/ride", case_ride);
	g_test_add_func("/photo/play/worlds", case_worlds);
	g_test_add_func("/photo/play/camera", case_camera);
	g_test_add_func("/photo/play/controls", case_controls);
	g_test_add_func("/photo/play/still", case_still);
	g_test_add_func("/photo/play/trace", case_trace);
	g_test_add_data_func("/photo/leave", "/photo/play/leave", run_case);
	g_test_add_data_func("/photo/hurt", "/photo/play/hurt", run_case);
	g_test_add_data_func("/photo/ride", "/photo/play/ride", run_case);
	g_test_add_data_func("/photo/worlds", "/photo/play/worlds", run_case);
	g_test_add_data_func("/photo/camera", "/photo/play/camera", run_case);
	g_test_add_data_func("/photo/controls", "/photo/play/controls", run_case);
	g_test_add_data_func("/photo/still", "/photo/play/still", run_case);
	g_test_add_data_func("/photo/trace", "/photo/play/trace", run_case);
	return g_test_run();
}
