/* craft-client-cutscene.c - cutscenes: a few seconds of film when something
 * worth watching happens (0.89)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The server says what happens and where (CUTSCENE, craft-cutscenes.c); the
 * scenes are data (data/cutscenes/, craft-cutscene.c); this plays them.
 *
 * The camera is photo mode's: while a scene runs self->photo is open and
 * `directed`, which already means that everything is drawn from it, that the
 * player stands still, and that closing it gives back all there was.  So
 * there is nothing to restore here, and a scene can end between any two
 * lines: craft_client_cutscene_stop().
 *
 * Of the engine's cinematic part it uses the camera's path (LrgCameraPath)
 * and the easings, not LrgCutsceneDirector: that directs an LrgWorld3D, which
 * librecraft has none of, in floats, which are not enough a million blocks
 * out, and with a camera that knows its way beforehand.  Here the place for
 * the camera has to be found where the scene happens:
 *
 *   - A shot has several ways to be filmed, each may be turned round what it
 *     is about, mirrored, and brought nearer.  The first whose whole path is
 *     free is taken (plan()); a shot with none is left out.
 *   - Free means: loaded, nothing in the way, near the player, in nobody
 *     else's claim, and with a clear line to a point beside what the scene is
 *     about.  That line is what keeps a camera from being behind a wall or
 *     under the ground, and from showing what others hide there.
 *
 * It never costs anybody anything.  A scene waits a moment for the player to
 * let go of the keys, and is forgotten when they do not; it does not begin in
 * danger, and ends with it, with any key that moves, and with any window.
 */

#include "librecraft-client.h"
#include "craft-client-private.h"
#include "craft-client-photo.h"
#include "craft-client-cutscene.h"

#include <errno.h>
#include <math.h>
#include <string.h>
#include <glib/gstdio.h>
#include <rlgl.h>

#define PATIENCE      (2.5)     /* seconds an event waits for hands and world */
#define ASKED_FOR     (10.0)    /* and one an operator asked for */
#define CALM_US       (5 * G_USEC_PER_SEC)
#define FROM_PLAYER   (64.0)    /* no camera is further from its player */
#define CAMERA        (0.25)    /* half its width */
#define STEP          (0.5)     /* blocks between two looks along a path */
#define BAR_SECONDS   (0.5)     /* the bars slide in */
#define HINT_SECONDS  (4.0)     /* the hint is bright that long */
#define STICK         (0.5)
#define MAX_SEEN      (4096)

/* ── the scenes ──────────────────────────────────────────────────────── */

static CraftClientCutscenes *
state_of(
	CraftClient *self
){
	CraftClientCutscenes *c = self->cutscenes;

	if (c == NULL)
	{
		c = self->cutscenes = g_new0(CraftClientCutscenes, 1);
		c->script_at = -1.0;
		c->asked_at = -1000.0;
		c->try_until = G_MAXDOUBLE;
	}
	return c;
}

/* the game's, then the mods': one of the same name takes its place */
static void
load(
	CraftClient          *self,
	CraftClientCutscenes *c
){
	g_autofree gchar *dir = g_build_filename(craft_get_data_dir(), "cutscenes", NULL);
	g_autoptr(GPtrArray) problems = g_ptr_array_new_with_free_func(g_free);
	GPtrArray *mods = (self->mods != NULL) ? craft_mod_host_get_mods(self->mods) : NULL;
	guint i;

	if (c->table != NULL)
		return;
	c->table = craft_cutscene_table_new();
	(void)craft_cutscene_load_dir(c->table, dir, problems);
	for (i = 0; mods != NULL && i < mods->len; i++)
	{
		g_autofree gchar *theirs = g_build_filename(craft_mod_get_directory(g_ptr_array_index(mods, i)), "cutscenes", NULL);

		(void)craft_cutscene_load_dir(c->table, theirs, problems);
	}
	for (i = 0; i < problems->len; i++)
		g_warning("%s; it is left out", (const gchar *)g_ptr_array_index(problems, i));
}

/* ── what was seen ───────────────────────────────────────────────────── */

/* the file scenes that were seen are kept in: this player's, whatever world */
static gchar *
seen_path(void)
{
	return g_build_filename(g_get_user_state_dir(), "librecraft", "cutscenes-seen", NULL);
}

static void
load_seen(
	CraftClientCutscenes *c
){
	g_autofree gchar *path = seen_path();
	g_autofree gchar *text = NULL;
	g_auto(GStrv) lines = NULL;
	guint i;

	if (c->seen != NULL)
		return;
	c->seen = g_ptr_array_new_with_free_func(g_free);
	if (!g_file_get_contents(path, &text, NULL, NULL) || !g_utf8_validate(text, -1, NULL))
		return;
	lines = g_strsplit(text, "\n", MAX_SEEN + 2);
	for (i = 0; lines[i] != NULL && i < MAX_SEEN; i++)
		if (*lines[i] != '\0' && *lines[i] != '#')
			g_ptr_array_add(c->seen, g_strdup(lines[i]));
}

static gboolean
was_seen(
	CraftClientCutscenes *c,
	const gchar          *what
){
	load_seen(c);
	return g_ptr_array_find_with_equal_func(c->seen, what, g_str_equal, NULL);
}

static void
note_seen(
	CraftClientCutscenes *c,
	const gchar          *what
){
	g_autofree gchar *path = seen_path();
	g_autofree gchar *dir = g_path_get_dirname(path);
	g_autoptr(GString) out = g_string_new("# Cutscenes seen (librecraft); delete a line to see one again\n");
	g_autoptr(GError) error = NULL;
	guint i;

	if (was_seen(c, what))
		return;
	/* the oldest go first */
	if (c->seen->len >= MAX_SEEN)
		g_ptr_array_remove_index(c->seen, 0);
	g_ptr_array_add(c->seen, g_strdup(what));
	for (i = 0; i < c->seen->len; i++)
		g_string_append_printf(out, "%s\n", (const gchar *)g_ptr_array_index(c->seen, i));
	if (g_mkdir_with_parents(dir, 0755) != 0 || !g_file_set_contents(path, out->str, -1, &error))
		g_message("cutscenes: %s is not kept: %s", path, error != NULL ? error->message : g_strerror(errno));
}

/* this scene at this place of this world */
static gchar *
place_key(
	CraftClient   *self,
	const gchar   *name,
	const gdouble *at
){
	g_autofree gchar *world = (self->integrated != NULL) ? g_path_get_basename(craft_server_get_world_dir(self->integrated)) : NULL;

	return g_strdup_printf("%s %d,%d,%d %s", name, (gint)floor(at[0]), (gint)floor(at[1]), (gint)floor(at[2]),
	                       world != NULL ? world : self->address != NULL ? self->address : "?");
}

/* ── what the server is told ─────────────────────────────────────────── */

static void
tell(
	CraftClient       *self,
	CraftCutsceneState state
){
	if (self->conn != NULL && self->state == CRAFT_CLIENT_PLAYING)
		craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_CUTSCENE_STATE, "(u)", (guint)state));
}

/**
 * craft_client_cutscene_configure: (skip)
 * @self: a client
 *
 * The settings, or the world, changed: tells the server whether this player
 * watches cutscenes, and ends one that is not wanted any more.
 */
void
craft_client_cutscene_configure(
	CraftClient *self
){
	CraftClientCutscenes *c = state_of(self);
	gboolean on = craft_config_get_boolean(self->config, "client.cutscenes.enabled");

	if (self->state != CRAFT_CLIENT_PLAYING || c->told == (on ? 1 : -1))
		return;
	c->told = on ? 1 : -1;
	tell(self, on ? CRAFT_CUTSCENE_STATE_ON : CRAFT_CUTSCENE_STATE_OFF);
	if (!on)
		craft_client_cutscene_stop(self);
}

/* ── places ──────────────────────────────────────────────────────────── */

/* [right, up, ahead] of something at @at that faces @yaw, in the world */
static void
place(
	const gdouble *at,
	gdouble        yaw,
	gboolean       mirrored,
	gdouble        right,
	gdouble        up,
	gdouble        ahead,
	gdouble       *out
){
	gdouble a = yaw * G_PI / 180.0;
	gdouble r = mirrored ? -right : right;

	out[0] = at[0] + cos(a) * r - sin(a) * ahead;
	out[1] = at[1] + up;
	out[2] = at[2] - sin(a) * r - cos(a) * ahead;
}

/* where the entity a scene is about is drawn now; gone, where it was last */
static gboolean
follow(
	CraftClient          *self,
	CraftClientCutscenes *c
){
	const CraftClientEntity *e;
	gdouble f;
	guint k;

	if (c->entity == 0)
		return FALSE;
	/* what one drives is where one's own physics has it */
	if (c->entity == self->vehicle && self->driving)
	{
		memcpy(c->entity_at, self->vstate.pos, sizeof(c->entity_at));
		return TRUE;
	}
	e = g_hash_table_lookup(self->entities, GUINT_TO_POINTER(c->entity));
	if (e == NULL)
		return FALSE;
	f = MIN(1.0, (gdouble)(g_get_monotonic_time() - e->moved_at) / 50000.0);
	for (k = 0; k < 3; k++)
		c->entity_at[k] = e->prev[k] + (e->pos[k] - e->prev[k]) * f;
	return TRUE;
}

static gdouble
distance(
	const gdouble *a,
	const gdouble *b
){
	return sqrt((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]));
}

/* whether the player's own body would fill the picture from here */
static gboolean
in_the_player(
	CraftClient   *self,
	const gdouble *at
){
	return fabs(at[0] - self->pos[0]) < 0.8 && fabs(at[2] - self->pos[2]) < 0.8 && at[1] > self->pos[1] - 0.4 && at[1] < self->pos[1] + 2.3;
}

/**
 * craft_client_cutscene_allows: (skip)
 * @self: a client
 * @open: (array fixed-size=3): a point beside what the scene is about, in
 *   the open
 * @at: (array fixed-size=3): where the camera would be
 *
 * The rule for a scene's camera (see the top of the file).
 *
 * Returns: whether it may be there
 */
gboolean
craft_client_cutscene_allows(
	CraftClient   *self,
	const gdouble *open,
	const gdouble *at
){
	gdouble feet[3] = { at[0], at[1] - CAMERA, at[2] };
	gdouble far = distance(open, at);
	guint claim = craft_client_claims_at(self, (gint)floor(at[0]), (gint)floor(at[2]));
	CraftChunkPos chunk;
	LrgVoxelRayHit hit;

	if (!isfinite(far) || distance(at, self->pos) > FROM_PLAYER)
		return FALSE;
	/* what has not arrived reads as air */
	craft_chunk_pos_from_block((gint)floor(at[0]), (gint)floor(at[1]), (gint)floor(at[2]), &chunk);
	if (at[1] < self->min_y || (at[1] <= self->max_y && !lrg_voxel_world_has_chunk(self->world, chunk.x, chunk.y, chunk.z)))
		return FALSE;
	/* nothing round it, and nothing it is in: no water, no leaves of a plant */
	if (lrg_voxel_world_get_voxel(self->world, (gint)floor(at[0]), (gint)floor(at[1]), (gint)floor(at[2])) != LRG_VOXEL_AIR ||
	    !lrg_voxel_world_box_is_clear_d(self->world, feet, CAMERA, 2.0 * CAMERA))
		return FALSE;
	/* Fix: CWE-200 - over somebody's land only when the player is on it too */
	if (claim != 0 && claim != craft_client_claims_at(self, (gint)floor(self->pos[0]), (gint)floor(self->pos[2])))
		return FALSE;
	if (far < 1e-3)
		return TRUE;
	return !lrg_voxel_world_raycast(self->world, LRG_VOXEL_RAY_COLLIDABLE, open[0], open[1], open[2], (at[0] - open[0]) / far,
	                                (at[1] - open[1]) / far, (at[2] - open[2]) / far, far, &hit);
}

/* the point in the open for this turn of the scene; FALSE: there is none.  It
 * is no further from the anchor than a wall between lets it be: with the anchor
 * itself in a block (a rack, a door) it is right in front of that */
static gboolean
find_open(
	CraftClient          *self,
	CraftClientCutscenes *c,
	gdouble               turn,
	gboolean              mirrored,
	gdouble              *out
){
	const CraftCutscene *s = c->scene;
	guint up;

	for (up = 0; up < 3; up++)
	{
		gdouble over[3] = { c->at[0], c->at[1] + s->open[1] + up - 0.1, c->at[2] };
		gdouble feet[3];
		gdouble far;
		LrgVoxelRayHit hit;

		place(c->at, c->yaw + turn, mirrored, s->open[0], s->open[1] + up, s->open[2], out);
		memcpy(feet, out, sizeof(feet));
		feet[1] -= 0.1;
		if (!lrg_voxel_world_box_is_clear_d(self->world, feet, 0.1, 0.2))
			continue;
		far = distance(over, feet);
		if (far < 0.1 || (far < 1.0 && !lrg_voxel_world_box_is_clear_d(self->world, over, 0.05, 0.1)) ||
		    !lrg_voxel_world_raycast(self->world, LRG_VOXEL_RAY_COLLIDABLE, over[0], over[1], over[2], (feet[0] - over[0]) / far,
		                             (feet[1] - over[1]) / far, (feet[2] - over[2]) / far, far, &hit))
			return TRUE;
	}
	return FALSE;
}

/* ── finding room for a shot ─────────────────────────────────────────── */

/* the camera's place @t (0 to 1) of the way along the shot that is planned */
static void
along(
	const CraftClientCutscenes *c,
	const CraftClientShotPlan  *plan,
	gdouble                     t,
	gdouble                    *out
){
	gfloat p[3] = { 0.0f, 0.0f, 0.0f };

	(void)lrg_camera_path_evaluate(plan->path, (gfloat)t * plan->length, p, NULL);
	place(c->at, c->yaw + plan->turn, plan->mirrored, (gdouble)p[0], (gdouble)p[1], (gdouble)p[2], out);
}

/* whether the whole way is free: both ends first, they fail most often */
static gboolean
way_is_free(
	CraftClient                *self,
	const CraftClientCutscenes *c,
	const CraftClientShotPlan  *plan
){
	guint n = (guint)CLAMP(ceil((gdouble)plan->length / STEP), 1.0, 400.0);
	guint i;

	for (i = 0; i <= n; i++)
	{
		guint k = (i == 1) ? n : (i == 0) ? 0 : i - 1;
		gdouble at[3];

		along(c, plan, (gdouble)k / n, at);
		if (!craft_client_cutscene_allows(self, plan->open, at) || (c->scene->player && in_the_player(self, at)))
			return FALSE;
	}
	return TRUE;
}

/*
 * plan:
 *
 * Finds a way to film shot @index, here and now.  The best way first, as
 * drawn; then nearer, turned and mirrored; then the next way.  It begins with
 * the turn of the shot before, so that a scene does not jump round what it is
 * about when it need not.
 *
 * Returns: %FALSE when there is no room for it
 */
static gboolean
plan(
	CraftClient          *self,
	CraftClientCutscenes *c,
	guint                 index
){
	const CraftCutscene *s = c->scene;
	const CraftCutsceneShot *shot = &s->shots[index];
	guint first_turn = c->plan.turn_at;
	gboolean first_side = c->plan.mirrored;
	guint t;
	guint n;
	guint r;
	guint side;

	for (t = 0; t < shot->n_tries; t++)
		for (n = 0; n < s->n_shrink; n++)
		{
			const CraftCutsceneTry *way = &shot->tries[t];
			g_autoptr(LrgCameraPath) path = NULL;
			guint i;

			if (GetTime() > c->try_until)
				return FALSE;
			path = lrg_camera_path_new();

			for (i = 0; i < way->n_points; i++)
				lrg_camera_path_add_point(path, way->path[i * 3] * (gfloat)s->shrink[n],
				                          /* nearer, but not into the floor */
				                          MAX(way->path[i * 3 + 1] * (gfloat)s->shrink[n], MIN(way->path[i * 3 + 1], 0.5f)),
				                          way->path[i * 3 + 2] * (gfloat)s->shrink[n]);
			for (r = 0; r < s->n_turns; r++)
				for (side = 0; side < (s->mirror ? 2u : 1u); side++)
				{
					CraftClientShotPlan p;

					memset(&p, 0, sizeof(p));
					p.path = path;
					p.length = lrg_camera_path_get_length(path);
					p.way = way;
					p.turn_at = (first_turn + r) % s->n_turns;
					p.turn = s->turns[p.turn_at];
					p.mirrored = (side != 0) != first_side;
					if (!find_open(self, c, p.turn, p.mirrored, p.open) || !way_is_free(self, c, &p))
						continue;
					g_clear_object(&c->plan.path);
					c->plan = p;
					c->plan.path = (LrgCameraPath *)g_steal_pointer(&path);
					return TRUE;
				}
		}
	return FALSE;
}

/* the first shot from @from on there is room for, or n_shots */
static guint
next_shot(
	CraftClient          *self,
	CraftClientCutscenes *c,
	guint                 from
){
	while (from < c->scene->n_shots && !plan(self, c, from))
		from++;
	return from;
}

static gdouble
begins_at(
	const CraftCutscene *s,
	guint                shot
){
	gdouble at = 0.0;
	guint i;

	for (i = 0; i < shot; i++)
		at += s->shots[i].seconds;
	return at;
}

/* ── beginning and ending ────────────────────────────────────────────── */

/* the player should have their own eyes now.  (What hunts them only the
 * server knows: it sends a CUTSCENE without a name) */
static gboolean
in_danger(
	CraftClient *self
){
	if (self->dead)
		return TRUE;
	/* at the wheel, or with a hand on a train's throttle */
	if (self->train_driving || (self->vehicle != 0 && self->driving && !(self->vstate.on_ground && fabs(self->vstate.speed) < 0.3)))
		return TRUE;
	if (self->mode != CRAFT_GAME_MODE_SURVIVAL)
		return FALSE;
	return (self->hurt_at != 0 && g_get_monotonic_time() - self->hurt_at < CALM_US) || self->air < 0.5 ||
	       (self->vehicle == 0 && self->train == 0 && !self->on_ground && self->vel[1] < -10.0) ||
	       (self->o2_shown && !self->o2_air && self->o2_left < 60);
}

static gboolean
window_open(
	CraftClient *self
){
	return self->paused || self->chat_open || self->inventory_open || self->board_open || self->book_open || self->research_open;
}

/* what the player does with their hands: any of these gives them back.  The
 * order does not matter, only that every key that acts is here */
static const CraftKey acting[] = {
	CRAFT_KEY_FORWARD, CRAFT_KEY_BACK, CRAFT_KEY_LEFT, CRAFT_KEY_RIGHT, CRAFT_KEY_JUMP, CRAFT_KEY_SNEAK, CRAFT_KEY_SPRINT,
	CRAFT_KEY_ATTACK, CRAFT_KEY_USE, CRAFT_KEY_PICK_BLOCK, CRAFT_KEY_INVENTORY, CRAFT_KEY_DROP, CRAFT_KEY_CHAT, CRAFT_KEY_COMMAND,
	CRAFT_KEY_RELOAD, CRAFT_KEY_RESEARCH, CRAFT_KEY_RECIPE_BOOK, CRAFT_KEY_TRAIN_REVERSE, CRAFT_KEY_HORN, CRAFT_KEY_PARTY_MARK, CRAFT_KEY_PHOTO,
	CRAFT_KEY_SWAP_HANDS, CRAFT_KEY_DRIVE_VIEW, CRAFT_KEY_GO_INSIDE, CRAFT_KEY_LIGHT_HEAD, CRAFT_KEY_LIGHT_CARS, CRAFT_KEY_LIGHT_LEFT,
	CRAFT_KEY_LIGHT_RIGHT
};

static gdouble
stick(
	CraftClient *self
){
	gdouble x = 0.0;
	gdouble y = 0.0;

	if (craft_pad_connected(self->pad))
		craft_pad_stick(self->pad, FALSE, &x, &y);
	return MAX(fabs(x), fabs(y));
}

/* whether they are at something now: then no scene begins */
static gboolean
hands_busy(
	CraftClient *self
){
	guint i;

	for (i = 0; i < G_N_ELEMENTS(acting); i++)
		if (craft_client_key_held(self, acting[i]))
			return TRUE;
	return stick(self) > STICK;
}

/* what waits is forgotten; whoever waits for us is told */
static void
forget(
	CraftClient          *self,
	CraftClientCutscenes *c,
	const gchar          *why
){
	if (c->wanted == NULL)
		return;
	if (c->wanted_asked && why != NULL && self->state == CRAFT_CLIENT_PLAYING)
	{
		g_autofree gchar *text = g_strdup_printf("cutscene %s: %s", c->wanted, why);

		craft_client_add_chat(self, text);
	}
	if (why != NULL)
		g_debug("cutscene %s: %s", c->wanted, why);
	g_clear_pointer(&c->wanted, g_free);
	tell(self, CRAFT_CUTSCENE_STATE_OVER);
}

/**
 * craft_client_cutscene_stop: (skip)
 * @self: a client
 *
 * Ends the scene that plays, if one does: the player has their eyes and hands
 * back before the next frame.
 */
void
craft_client_cutscene_stop(
	CraftClient *self
){
	CraftClientCutscenes *c = self->cutscenes;

	if (c == NULL || c->scene == NULL)
		return;
	g_clear_pointer(&c->scene, craft_cutscene_unref);
	g_clear_object(&c->plan.path);
	c->ended++;
	if (self->photo != NULL && self->photo->directed)
		craft_client_photo_leave(self, NULL);
	tell(self, CRAFT_CUTSCENE_STATE_OVER);
}

/**
 * craft_client_cutscene_reset: (skip)
 * @self: a client that leaves its world
 */
void
craft_client_cutscene_reset(
	CraftClient *self
){
	CraftClientCutscenes *c = self->cutscenes;

	if (c == NULL)
		return;
	craft_client_cutscene_stop(self);
	g_clear_pointer(&c->wanted, g_free);
	c->told = 0;
	self->hurt_at = 0;
}

/**
 * craft_client_cutscene_free: (skip)
 * @self: a client that is no more
 */
void
craft_client_cutscene_free(
	CraftClient *self
){
	CraftClientCutscenes *c = self->cutscenes;

	if (c == NULL)
		return;
	g_clear_pointer(&c->scene, craft_cutscene_unref);
	g_clear_object(&c->plan.path);
	g_clear_pointer(&c->table, g_hash_table_unref);
	g_clear_pointer(&c->seen, g_ptr_array_unref);
	g_free(c->wanted);
	g_free(c->script);
	g_clear_pointer(&self->cutscenes, g_free);
}

/**
 * craft_client_cutscene_playing: (skip)
 * @self: a client
 *
 * Returns: whether a scene plays now
 */
gboolean
craft_client_cutscene_playing(
	CraftClient *self
){
	return self->cutscenes != NULL && self->cutscenes->scene != NULL;
}

/**
 * craft_client_cutscene_asked: (skip)
 * @self: a client whose player just sent /cutscene
 *
 * Only then does a scene that says it was asked for play whatever the
 * settings say.
 */
void
craft_client_cutscene_asked(
	CraftClient *self
){
	state_of(self)->asked_at = GetTime();
}

/**
 * craft_client_cutscene_packet: (skip)
 * @self: a client
 * @body: a CUTSCENE body, `(sudddda{sv})`
 *
 * Something worth watching happens, or danger does.  One that comes while
 * another waits or plays is watched after it, if it is still news by then;
 * a third is not.
 */
void
craft_client_cutscene_packet(
	CraftClient *self,
	GVariant    *body
){
	CraftClientCutscenes *c = state_of(self);
	g_autoptr(GVariant) more = NULL;
	const gchar *name;
	gdouble at[3];
	gdouble yaw;
	guint entity;
	gboolean asked = FALSE;

	g_variant_get(body, "(&sudddd@a{sv})", &name, &entity, &at[0], &at[1], &at[2], &yaw, &more);
	if (*name == '\0')
	{
		craft_client_cutscene_stop(self);
		forget(self, c, "danger");
		return;
	}
	/* Fix: CWE-20 - a place is the server's word: only one that is near */
	if (!isfinite(at[0]) || !isfinite(at[1]) || !isfinite(at[2]) || !isfinite(yaw) || distance(at, self->pos) > 2.0 * FROM_PLAYER)
	{
		tell(self, CRAFT_CUTSCENE_STATE_OVER);
		return;
	}
	g_variant_lookup(more, "asked", "b", &asked);
	/* Fix: CWE-345 - that the player asked is for this client to know */
	asked = asked && GetTime() - c->asked_at < 10.0;
	if (c->wanted != NULL && !asked)
	{
		g_debug("cutscene %s: another waits", name);
		return;
	}
	g_free(c->wanted);
	c->wanted = g_strdup(name);
	c->wanted_entity = entity;
	memcpy(c->wanted_at, at, sizeof(at));
	c->wanted_yaw = fmod(yaw, 360.0);
	c->wanted_asked = asked;
	c->wanted_since = GetTime();
}

/* whether a scene is switched off, or was seen and is not wanted again */
static gboolean
unwanted(
	CraftClient          *self,
	CraftClientCutscenes *c,
	const CraftCutscene  *s
){
	g_auto(GStrv) off = NULL;
	g_autofree gchar *key = NULL;
	guint i;

	if (c->wanted_asked)
		return FALSE;
	if (!craft_config_get_boolean(self->config, "client.cutscenes.enabled"))
		return TRUE;
	off = craft_config_get_string_list(self->config, "client.cutscenes.disabled");
	for (i = 0; off != NULL && off[i] != NULL; i++)
		if (g_ascii_strcasecmp(g_strstrip(off[i]), s->name) == 0)
			return TRUE;
	if (craft_config_get_boolean(self->config, "client.cutscenes.once") && was_seen(c, s->name))
		return TRUE;
	key = place_key(self, s->name, c->wanted_at);
	return s->once && was_seen(c, key);
}

/* begins what waits, when it may; forgets it, when it may not any more */
static void
try_to_begin(
	CraftClient          *self,
	CraftClientCutscenes *c
){
	CraftCutscene *s;
	const gchar *why = NULL;
	gdouble patience = c->wanted_asked ? ASKED_FOR : PATIENCE;
	guint shot;

	load(self, c);
	s = g_hash_table_lookup(c->table, c->wanted);
	if (s == NULL)
	{
		forget(self, c, "there is none of that name");
		return;
	}
	if (unwanted(self, c, s))
	{
		forget(self, c, "not wanted");
		return;
	}

	/* 1. the player: nothing in their hands, nothing on the screen, no danger */
	if (self->photo != NULL || window_open(self))
		why = "a window is open";
	else if (hands_busy(self))
		why = "the player is busy";
	else if (self->mode == CRAFT_GAME_MODE_SPECTATOR || in_danger(self))
		why = "danger";
	/* 2. the world: what it is about, and room for a camera.  Both may still
	 * be on their way here */
	if (why == NULL)
	{
		c->entity = c->wanted_entity;
		memcpy(c->at, c->wanted_at, sizeof(c->at));
		memcpy(c->entity_at, c->wanted_at, sizeof(c->entity_at));
		c->yaw = c->wanted_yaw;
		if (!follow(self, c) && s->needs_entity)
			why = "what it is about is not there";
	}
	if (why == NULL)
	{
		c->scene = craft_cutscene_ref(s);
		c->plan.turn_at = 0;
		c->plan.mirrored = FALSE;
		/* Fix: CWE-400 - a frame is not held up for long, whatever a mod wrote */
		c->try_until = GetTime() + 0.05;
		shot = next_shot(self, c, 0);
		c->try_until = G_MAXDOUBLE;
		if (shot < s->n_shots)
			craft_client_photo_lend(self, s->player);
		if (shot >= s->n_shots || self->photo == NULL)
		{
			why = "there is no room for its camera here";
			g_clear_pointer(&c->scene, craft_cutscene_unref);
		}
		else
		{
			c->shot = shot;
			c->time = begins_at(s, shot);
			c->last = GetTime();
			c->sound = 0;
			c->stick_out = FALSE;
			c->began++;
		}
	}
	if (why != NULL)
	{
		if (GetTime() - c->wanted_since > patience)
			forget(self, c, why);
		return;
	}
	g_message("cutscene %s at %.1f %.1f %.1f", s->name, c->at[0], c->at[1], c->at[2]);
	/* one that was asked for was not seen by chance */
	if (!c->wanted_asked)
	{
		g_autofree gchar *key = place_key(self, s->name, c->at);

		note_seen(c, s->name);
		if (s->once)
			note_seen(c, key);
	}
	g_clear_pointer(&c->wanted, g_free);
}

/* ── playing ─────────────────────────────────────────────────────────── */

static gdouble
mix(
	const gdouble *v,
	gdouble        t
){
	return v[0] + (v[1] - v[0]) * t;
}

/* a tremble that never repeats to the eye, -1 to 1 */
static gdouble
tremble(
	gdouble t,
	gdouble seed
){
	return (sin(t * 23.0 + seed) + 0.7 * sin(t * 37.3 + seed * 2.1) + 0.5 * sin(t * 61.7 + seed * 3.7)) / 2.2;
}

/* the camera as it is @t (0 to 1) of the way through the shot; FALSE: it
 * cannot be there any more */
static gboolean
aim(
	CraftClient          *self,
	CraftClientCutscenes *c,
	gdouble               t
){
	const CraftCutsceneShot *shot = &c->scene->shots[c->shot];
	const CraftCutsceneTry *way = c->plan.way;
	CraftClientPhoto *p = self->photo;
	gdouble e = CLAMP((gdouble)lrg_easing_apply(shot->ease, (gfloat)t), 0.0, 1.0);
	gdouble about[3];
	gdouble target[3];
	gdouble d[3];
	gdouble shake;
	guint k;

	(void)follow(self, c);
	along(c, &c->plan, e, p->pos);
	if (!craft_client_cutscene_allows(self, c->plan.open, p->pos))
		return FALSE;
	for (k = 0; k < 3; k++)
		about[k] = c->at[k] + (way->at_entity ? (c->entity_at[k] - c->at[k]) * mix(way->follow, e) : 0.0);
	place(about, c->yaw + c->plan.turn, c->plan.mirrored, way->look[0][0] + (way->look[1][0] - way->look[0][0]) * e,
	      way->look[0][1] + (way->look[1][1] - way->look[0][1]) * e, way->look[0][2] + (way->look[1][2] - way->look[0][2]) * e, target);
	for (k = 0; k < 3; k++)
		d[k] = target[k] - p->pos[k];
	if (fabs(d[0]) + fabs(d[2]) > 1e-3)
		p->yaw = atan2(-d[0], -d[2]) * 180.0 / G_PI;
	p->pitch = CLAMP(atan2(d[1], sqrt(d[0] * d[0] + d[2] * d[2])) * 180.0 / G_PI, -89.0, 89.0);
	/* (only the way it looks trembles: its place was checked) */
	shake = mix(way->shake, t);
	p->yaw += shake * tremble(c->time, 0.0);
	p->pitch = CLAMP(p->pitch + shake * tremble(c->time, 1.7), -89.0, 89.0);
	p->roll = mix(way->roll, e) * (c->plan.mirrored ? -1.0 : 1.0) + 0.5 * shake * tremble(c->time, 4.1);
	p->fov = mix(way->fov, e);
	p->aperture = (gfloat)way->lens;
	p->focus = CLAMP(distance(target, p->pos), 0.2, 500.0);
	lrg_photo_look_set_exposure(p->look, (gfloat)mix(way->exposure, e));
	craft_client_photo_configure(self);
	return TRUE;
}

/**
 * craft_client_cutscene_update: (skip)
 * @self: a client, its player moved for this frame
 *
 * Begins a scene that waits, or moves the one that plays on; ends it when it
 * is over, or something came between.
 */
void
craft_client_cutscene_update(
	CraftClient *self
){
	CraftClientCutscenes *c = self->cutscenes;
	const CraftCutscene *s;
	gdouble now;
	gdouble starts;
	gboolean here;

	if (c == NULL)
		return;
	if (self->state != CRAFT_CLIENT_PLAYING)
	{
		craft_client_cutscene_reset(self);
		return;
	}
	/* --cutscene: when the --exec lines are done and their world is drawn */
	if (c->script != NULL && !c->script_sent && self->pending_commands->len == 0 && GetTime() >= self->pending_resume &&
	    self->frames_playing >= self->shot_from + 30 && lrg_voxel_renderer_is_meshing_idle(self->renderer))
	{
		g_autofree gchar *line = g_strdup_printf("/cutscene %s", c->script);

		c->script_sent = TRUE;
		c->script_since = GetTime();
		if (*c->script != '\0')
		{
			c->asked_at = GetTime();
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
		}
	}
	/* (four times a second: it looks for room in many ways) */
	if (c->scene == NULL && c->wanted != NULL && GetTime() - c->tried_at >= 0.25)
	{
		c->tried_at = GetTime();
		try_to_begin(self, c);
	}
	if (c->scene == NULL)
		return;

	/* 1. whatever ends it.  Photo mode knows what comes between a camera and
	 * its player: death, a hit, a window, another seat, another place */
	if (self->photo == NULL || !self->photo->directed || in_danger(self) || craft_client_photo_broken(self) != NULL)
	{
		craft_client_cutscene_stop(self);
		return;
	}

	/* 2. on, by the clock and not by frames: what is watched goes on as well */
	s = c->scene;
	now = GetTime();
	if (now - c->last > 0.25)
		g_debug("cutscene %s: %.2f s without a picture at %.2f", s->name, now - c->last, c->time);
	c->time += CLAMP(now - c->last, 0.0, 1.0);
	c->last = now;
	while (c->sound < s->n_sounds && s->sounds[c->sound].at <= c->time)
	{
		craft_client_audio_play_named(self, s->sounds[c->sound].name, c->entity != 0 ? c->entity_at : c->at, s->sounds[c->sound].pitch);
		c->sound++;
	}

	/* 3. the shot, the next one, or the end.  One without room any more (a
	 * door shut, a tree grew) makes place for the next */
	starts = begins_at(s, c->shot);
	here = c->time < starts + s->shots[c->shot].seconds && aim(self, c, (c->time - starts) / s->shots[c->shot].seconds);
	while (!here)
	{
		guint next;

		c->try_until = GetTime() + 0.05;
		next = next_shot(self, c, c->shot + 1);
		c->try_until = G_MAXDOUBLE;

		if (next >= s->n_shots)
		{
			craft_client_cutscene_stop(self);
			return;
		}
		c->shot = next;
		starts = begins_at(s, next);
		c->time = MAX(c->time, starts);
		here = c->time < starts + s->shots[next].seconds && aim(self, c, (c->time - starts) / s->shots[next].seconds);
	}
}

/* ── the player ──────────────────────────────────────────────────────── */

/**
 * craft_client_cutscene_input: (skip)
 * @self: a client, before anything read this frame's keys
 *
 * Skips the scene.  Escape and B only do that; every key that does something
 * in the game ends it and then does what it always does, in this same frame.
 * A key that was down when it began has to be let go of first.
 */
void
craft_client_cutscene_input(
	CraftClient *self
){
	CraftClientCutscenes *c = self->cutscenes;
	gboolean out;
	guint i;

	if (c == NULL || c->scene == NULL)
		return;
	if (IsKeyPressed(KEY_ESCAPE) || craft_ui_pad_edge(CRAFT_PAD_NAV_BACK) || craft_ui_pad_edge(CRAFT_PAD_NAV_MENU))
	{
		craft_client_cutscene_stop(self);
		c->skipped_at = self->frames_playing + 1;
		return;
	}
	for (i = 0; i < G_N_ELEMENTS(acting); i++)
		if (craft_client_key_hit(self, acting[i]))
		{
			craft_client_cutscene_stop(self);
			return;
		}
	out = stick(self) > STICK;
	if (out && !c->stick_out)
		craft_client_cutscene_stop(self);
	c->stick_out = out;
}

/**
 * craft_client_cutscene_skipped: (skip)
 * @self: a client
 *
 * Returns: whether this frame's Escape was the scene's: the game menu does
 *   not open with it
 */
gboolean
craft_client_cutscene_skipped(
	CraftClient *self
){
	return self->cutscenes != NULL && self->cutscenes->skipped_at == self->frames_playing + 1;
}

/* ── drawing ─────────────────────────────────────────────────────────── */

/**
 * craft_client_cutscene_lights: (skip)
 * @self: a client
 * @at: (out) (array fixed-size=3): what the lights come on round
 *
 * Returns: how far from @at the lights of racks are on; below 0: no scene
 *   has a hand on them
 */
gdouble
craft_client_cutscene_lights(
	CraftClient *self,
	gdouble     *at
){
	const CraftClientCutscenes *c = self->cutscenes;
	gdouble t;

	if (c == NULL || c->scene == NULL || c->scene->lights[1] <= 0.0 || c->time >= c->scene->lights[1])
		return -1.0;
	memcpy(at, c->at, sizeof(c->at));
	t = (c->time - c->scene->lights[0]) / MAX(c->scene->lights[1] - c->scene->lights[0], 1e-3);
	/* the first few one by one, the rest in a rush */
	return (t > 0.0) ? t * t * 24.0 : 0.0;
}

/**
 * craft_client_cutscene_gain: (skip)
 * @self: a client
 *
 * A picture that is made darker darkens lamps as well.  The little lights of
 * racks are what such a scene is about: they are drawn that much stronger.
 *
 * Not all the way: beyond that they lose their colour.
 *
 * Returns: how much stronger, 1 to 2.5
 */
gfloat
craft_client_cutscene_gain(
	CraftClient *self
){
	if (!craft_client_cutscene_playing(self) || self->photo == NULL)
		return 1.0f;
	return CLAMP(exp2f(-lrg_photo_look_get_exposure(self->photo->look)), 1.0f, 2.5f);
}

/* @text over two lines at most, in the middle, above @bottom */
static void
subtitle(
	CraftClient *self,
	const gchar *text,
	gint         bottom,
	gint         size,
	guint8       alpha
){
	g_auto(GStrv) words = g_strsplit(text, " ", -1);
	g_autoptr(GString) line = g_string_new(NULL);
	g_autoptr(GPtrArray) lines = g_ptr_array_new_with_free_func(g_free);
	gint most = self->width * 4 / 5;
	guint i;

	for (i = 0; words[i] != NULL; i++)
	{
		g_autofree gchar *longer = (line->len > 0) ? g_strdup_printf("%s %s", line->str, words[i]) : g_strdup(words[i]);

		if (line->len > 0 && MeasureText(longer, size) > most)
		{
			g_ptr_array_add(lines, g_strdup(line->str));
			g_string_assign(line, words[i]);
		}
		else
			g_string_assign(line, longer);
	}
	g_ptr_array_add(lines, g_strdup(line->str));
	for (i = 0; i < lines->len; i++)
	{
		const gchar *one = g_ptr_array_index(lines, i);
		gint x = (self->width - MeasureText(one, size)) / 2;
		gint y = bottom - (gint)(lines->len - i) * (size * 5 / 4);

		DrawText(one, x + MAX(size / 10, 1), y + MAX(size / 10, 1), size, (Color){ 0, 0, 0, (guint8)(alpha * 4 / 5) });
		DrawText(one, x, y, size, (Color){ 240, 240, 235, alpha });
	}
}

/**
 * craft_client_cutscene_draw: (skip)
 * @self: a client, its picture in the window
 * @scale: the HUD's scale
 *
 * The bars, the darkness at both ends, the words, and how to skip it: all
 * there is over the picture.
 */
void
craft_client_cutscene_draw(
	CraftClient *self,
	gint         scale
){
	CraftClientCutscenes *c = self->cutscenes;
	const CraftCutscene *s;
	gint size = 10 * scale;
	gint bar = 0;
	gdouble played;
	gdouble dark;
	guint i;

	if (c == NULL || c->scene == NULL)
		return;
	s = c->scene;
	played = c->time - begins_at(s, 0);

	/* 1. the darkness, under the bars and the words */
	dark = (s->fade[0] > 0.0) ? 1.0 - played / s->fade[0] : 0.0;
	if (s->fade[1] > 0.0)
		dark = MAX(dark, 1.0 - (s->seconds - c->time) / s->fade[1]);
	if (dark > 0.0)
		DrawRectangle(0, 0, self->width, self->height, (Color){ 0, 0, 0, (guint8)(255.0 * MIN(dark, 1.0)) });

	/* 2. the bars */
	if (s->letterbox > 0.0 && craft_config_get_boolean(self->config, "client.cutscenes.letterbox"))
	{
		gdouble in = CLAMP(MIN(played, s->seconds - c->time) / BAR_SECONDS, 0.0, 1.0);

		bar = (gint)MAX((self->height - self->width / s->letterbox) / 2.0 * in, 0.0);
		DrawRectangle(0, 0, self->width, bar, BLACK);
		DrawRectangle(0, self->height - bar, self->width, bar, BLACK);
	}

	/* 3. the words */
	for (i = 0; i < s->n_lines && craft_config_get_boolean(self->config, "client.cutscenes.subtitles"); i++)
	{
		const CraftCutsceneLine *l = &s->lines[i];
		gdouble show = MIN(c->time - l->at, l->at + l->seconds - c->time) / 0.3;

		if (show > 0.0)
			subtitle(self, l->text, self->height - bar - size, size * 6 / 5, (guint8)(255.0 * MIN(show, 1.0)));
	}

	/* 4. how to be rid of it: bright at first, then out of the way */
	{
		g_autofree gchar *hint = craft_ui_pad_mode()
		                         ? g_strdup_printf("%s, or walk: skip", craft_pad_role_label(self->pad, "face-east"))
		                         : g_strdup("Esc, or walk: skip");
		gint small = MAX(size * 7 / 10, 10);
		guint8 a = (played < HINT_SECONDS) ? 220 : 110;
		gint x = self->width - MeasureText(hint, small) - small;
		gint y = self->height - small - small / 2;

		DrawText(hint, x + 1, y + 1, small, (Color){ 0, 0, 0, a });
		DrawText(hint, x, y, small, (Color){ 225, 228, 235, a });
	}
}

/* ── scripts ─────────────────────────────────────────────────────────── */

/**
 * craft_client_set_cutscene:
 * @self: a client
 * @script: NAME, or NAME@SECONDS, or @SECONDS
 *
 * For scripted screenshots (0.89).  Once the world is joined and the queued
 * commands are done the scene NAME plays about what the player looks at;
 * without a NAME the one that a command brought about is waited for.  With
 * SECONDS the screenshot is taken that far into it.
 *
 * Returns: whether @script makes sense
 */
gboolean
craft_client_set_cutscene(
	CraftClient *self,
	const gchar *script
){
	CraftClientCutscenes *c;
	const gchar *at;
	gchar *end = NULL;
	gdouble seconds = -1.0;

	g_return_val_if_fail(CRAFT_IS_CLIENT(self), FALSE);
	g_return_val_if_fail(script != NULL, FALSE);

	at = strchr(script, '@');
	if (at != NULL)
	{
		seconds = g_ascii_strtod(at + 1, &end);
		if (end == at + 1 || *end != '\0' || !(seconds >= 0.0 && seconds <= CRAFT_CUTSCENE_LONGEST))
			return FALSE;
	}
	else if (*script == '\0')
		return FALSE;
	c = state_of(self);
	g_free(c->script);
	c->script = (at != NULL) ? g_strndup(script, (gsize)(at - script)) : g_strdup(script);
	c->script_at = seconds;
	c->script_sent = FALSE;
	return TRUE;
}

/**
 * craft_client_cutscene_shot: (skip)
 * @self: a client with a screenshot to take
 *
 * Returns: 0: --cutscene has no say in when it is taken; 1: not yet; 2: now;
 *   3: the scene did not come, or was over before
 */
guint
craft_client_cutscene_shot(
	CraftClient *self
){
	CraftClientCutscenes *c = self->cutscenes;

	if (c == NULL || c->script == NULL || c->script_at < 0.0 || self->state != CRAFT_CLIENT_PLAYING)
		return 0;
	if (c->script_done)
		return 2;
	if (c->scene != NULL && c->time >= c->script_at)
	{
		c->script_done = TRUE;
		return 2;
	}
	if (c->scene != NULL)
	{
		c->script_played = TRUE;
		return 1;
	}
	if (c->script_played)
		return 3;
	return (c->script_sent && GetTime() - c->script_since > 60.0) ? 3 : 1;
}
