/* craft-control.c - driving the client from outside
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The control surface (0.97; docs/control/index.org): named tools with
 * typed parameters that answer JSON, served on a local socket by
 * libregnum's LrgControlServer.  librecraftctl calls them from a shell and
 * passes them on to agents as an MCP server; the brain (craft-brain.c) uses
 * the same jobs from inside.
 *
 *   craft-control-sense.c   what is there: the player, the things around,
 *                           the screen's words
 *   craft-control-acts.c    what can be done: look, walk, dig, place, use,
 *                           fight, craft, click, type
 *   this file               the socket, the one job that runs, what it
 *                           changed, pictures, worlds
 *
 * An act is done with the player's own keys and mouse (craft-client-
 * input.c), never by a packet of its own: a controller can do what a player
 * can, in the way a player can, and is stopped by what stops a player.
 *
 * What takes time is a job.  The call is answered when it is over, with
 * what came of it: how long it took, what was gained and lost, what the
 * chat said.  One job runs at a time; a new one ends the one before.
 *
 * Everything runs on the client's main thread: the socket is polled from
 * its main context, which the client runs once a frame.
 */

#include "craft-control-private.h"

#include <errno.h>
#include <rlgl.h>
#include <math.h>
#include <string.h>
#include <unistd.h>
#include <glib/gstdio.h>

#define KEPT_LINES     (400u)
#define POLL_MS        (10)
#define SOCKET_LONGEST (100u)

/* ── jobs ────────────────────────────────────────────────────────────── */

/* everything carried, by item */
static GHashTable *
carried(
	CraftClient *c
){
	GHashTable *t = g_hash_table_new(g_direct_hash, g_direct_equal);
	guint i;

#define ADD(ST) G_STMT_START { \
		const CraftItemStack *st_ = (ST); \
		if (!craft_item_stack_is_empty(st_)) \
			g_hash_table_insert(t, GUINT_TO_POINTER((guint)st_->item), \
			                    GUINT_TO_POINTER(GPOINTER_TO_UINT(g_hash_table_lookup(t, GUINT_TO_POINTER((guint)st_->item))) + st_->count)); \
	} G_STMT_END
	for (i = 0; i < G_N_ELEMENTS(c->inv); i++)
		ADD(&c->inv[i]);
	for (i = 0; i < G_N_ELEMENTS(c->armour); i++)
		ADD(&c->armour[i]);
	for (i = 0; i < G_N_ELEMENTS(c->grid_gear); i++)
		ADD(&c->grid_gear[i]);
	ADD(&c->cursor);
#undef ADD
	return t;
}

/* what @now has more of than @was */
static JsonObject *
more_of(
	CraftClient *c,
	GHashTable  *now,
	GHashTable  *was
){
	JsonObject *o = json_object_new();
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	g_hash_table_iter_init(&iter, now);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		guint n = GPOINTER_TO_UINT(v);
		guint before = GPOINTER_TO_UINT(g_hash_table_lookup(was, k));
		const CraftItemDef *def = craft_item_registry_get(c->items, (guint16)GPOINTER_TO_UINT(k));

		if (n > before && def != NULL)
			json_object_set_int_member(o, def->name, (gint64)(n - before));
	}
	return o;
}

static void
job_free(
	CraftJob *job
){
	if (job == NULL)
		return;
	craft_control_walk_clear(&job->walk);
	g_clear_object(&job->call);
	g_clear_pointer(&job->had, g_hash_table_unref);
	g_clear_pointer(&job->extra, json_object_unref);
	g_free(job->name);
	g_free(job->what);
	g_free(job->then_what);
	g_free(job->why);
	g_free(job);
}

/* the chat since line @from */
static JsonArray *
said_since(
	CraftControl *self,
	guint64       from
){
	JsonArray *a = json_array_new();
	guint64 first = self->said_n - self->said->len;
	guint i;

	for (i = (from > first) ? (guint)(from - first) : 0; i < self->said->len; i++)
		json_array_add_string_element(a, g_ptr_array_index(self->said, i));
	return a;
}

/* a job is over: whoever waits hears what came of it */
static void
finish(
	CraftControl *self,
	gboolean      ok
){
	CraftJob *job = g_steal_pointer(&self->job);
	CraftClient *c = self->client;

	if (job == NULL)
		return;
	craft_input_release_all();
	/* (what could not be made leaves no window open: every key after it went
	 * there, and the player seemed to have stopped answering) */
	if (!ok && c->inventory_open && (g_strcmp0(job->name, "craft") == 0 || job->then_midway))
	{
		c->inventory_open = FALSE;
		g_clear_pointer(&c->container_kind, g_free);
		craft_client_send(c, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0));
	}
	if (job->call != NULL && !lrg_command_call_is_done(job->call))
	{
		JsonObject *o = (job->extra != NULL) ? json_object_ref(job->extra) : json_object_new();

		json_object_set_boolean_member(o, "ok", ok);
		json_object_set_string_member(o, "job", job->name);
		if (job->why != NULL)
			json_object_set_string_member(o, "why", job->why);
		json_object_set_double_member(o, "took", floor(job->took * 10.0 + 0.5) / 10.0);
		if (c->state == CRAFT_CLIENT_PLAYING && c->items != NULL)
		{
			g_autoptr(GHashTable) now = carried(c);
			JsonObject *gained = more_of(c, now, job->had);
			JsonObject *lost = more_of(c, job->had, now);
			JsonArray *at = json_array_new();
			guint i;

			if (json_object_get_size(gained) > 0)
				json_object_set_object_member(o, "gained", gained);
			else
				json_object_unref(gained);
			if (json_object_get_size(lost) > 0)
				json_object_set_object_member(o, "lost", lost);
			else
				json_object_unref(lost);
			if (c->health != job->health)
				json_object_set_double_member(o, "health", c->health);
			if (c->dead)
				json_object_set_boolean_member(o, "dead", TRUE);
			if (craft_control_window_kind(c) != NULL)
				json_object_set_string_member(o, "window", craft_control_window_kind(c));
			for (i = 0; i < 3; i++)
				json_array_add_double_element(at, floor(c->pos[i] * 10.0 + 0.5) / 10.0);
			json_object_set_array_member(o, "at", at);
		}
		if (self->said_n > job->said_from)
			json_object_set_array_member(o, "said", said_since(self, job->said_from));
		lrg_command_call_return_object(job->call, o);
	}
	job_free(job);
}

/**
 * craft_control_begin: (skip)
 * @self: the control surface
 * @name: what it is called in its answer
 * @call: (nullable): who waits for it; %NULL for the brain's own
 * @step: what it does each frame
 * @limit: seconds it may take
 *
 * Starts a job; the one that runs ends first ("something else came").
 *
 * Returns: (transfer none): the job, to be told more
 */
CraftJob *
craft_control_begin(
	CraftControl   *self,
	const gchar    *name,
	LrgCommandCall *call,
	CraftJobStep    step,
	gdouble         limit
){
	CraftJob *job = g_new0(CraftJob, 1);

	craft_control_drop(self, "something else came");
	job->name = g_strdup(name);
	job->call = (call != NULL) ? g_object_ref(call) : NULL;
	job->step = step;
	job->limit = limit;
	job->extra = json_object_new();
	job->had = carried(self->client);
	job->said_from = self->said_n;
	job->health = self->client->health;
	job->health_seen = job->health;
	memcpy(job->from, self->client->pos, sizeof(job->from));
	self->job = job;
	return job;
}

/**
 * craft_control_drop: (skip)
 * @self: the control surface
 * @why: why
 *
 * Ends the job that runs, unfinished.
 */
void
craft_control_drop(
	CraftControl *self,
	const gchar  *why
){
	if (self->job == NULL)
		return;
	g_free(self->job->why);
	self->job->why = g_strdup(why);
	finish(self, FALSE);
}

/**
 * craft_control_frame: (skip)
 * @self: the control surface
 * @dt: seconds since the last frame
 *
 * A new frame, before anything reads its input.
 */
void
craft_control_frame(
	CraftControl *self,
	gdouble       dt
){
	self->frames++;
	craft_input_begin(dt);
	if (self->wheel > 0 && --self->wheel == 0)
		craft_input_turn_wheel(0.0f);
	if (self->job != NULL)
	{
		CraftJob *job = self->job;
		CraftJobState s;

		job->took += dt;
		if (job->call != NULL && lrg_command_call_is_cancelled(job->call))
		{
			craft_control_drop(self, "nobody waits for it any more");
			return;
		}
		/* (what waits for a window to open waits for frames, however slow they are) */
		s = job->step(self, job, MIN(dt, 0.1));
		/* (a tool that would not come is no reason to stop: it digs on with what
		 * it has, and does not try again) */
		if (s == CRAFT_JOB_FAILED && job->then_midway && job->step == job->fetches)
		{
			g_clear_pointer(&job->why, g_free);
			job->then_failed = TRUE;
			if (self->client->inventory_open)
				craft_control_action(self->client, CRAFT_KEY_INVENTORY, 0.0);
			s = CRAFT_JOB_DONE;
		}
		/* (hunger is nobody to see to: it stopped the very climb that led to
		 * something to eat, again and again, until the player had starved) */
		{
			gdouble lost = job->health_seen - self->client->health;

			if (self->client->food <= 0.0 && lost > 0.0 && lost <= 1.05)
				job->hunger += lost;
			job->health_seen = self->client->health;
		}
		/* work is put down when something keeps hurting whoever does it: the
		 * caller decides what to do about it (it swung on to its death) */
		if (s == CRAFT_JOB_GOES_ON && self->client->health < job->health - job->hunger - 4.5 &&
		    (g_strcmp0(job->name, "dig") == 0 || g_strcmp0(job->name, "smelt") == 0 || g_strcmp0(job->name, "craft") == 0 ||
		     g_strcmp0(job->name, "place") == 0 || g_strcmp0(job->name, "surface") == 0))
		{
			g_free(job->why);
			job->why = g_strdup("something hurts the player: see to that first (state says who is near)");
			s = CRAFT_JOB_FAILED;
		}
		/* the item is in the hand: now what it is for */
		if (s == CRAFT_JOB_DONE && job->then != NULL)
		{
			job->step = job->then;
			job->then = NULL;
			g_free(job->what);
			job->what = g_steal_pointer(&job->then_what);
			job->phase = job->then_phase;
			/* (one that had begun already goes on just where it was, 0.97) */
			if (!job->then_midway)
			{
				job->block = job->block_then;
				job->number[0] = (job->block_then != 0) ? -1.0 : job->number[0];
			}
			job->tries = job->then_midway ? job->then_tries : 0;
			job->then_midway = FALSE;
			job->timer = 0.0;
			s = CRAFT_JOB_GOES_ON;
		}
		if (s == CRAFT_JOB_GOES_ON && job->took > job->limit)
		{
			if (job->why == NULL)
				job->why = g_strdup_printf("not done after %.0f s", job->limit);
			s = CRAFT_JOB_FAILED;
		}
		if (s != CRAFT_JOB_GOES_ON && self->job == job)
			finish(self, s == CRAFT_JOB_DONE);
	}
	if (self->brain != NULL)
		craft_brain_frame(self->brain);
}

/**
 * craft_control_said: (skip)
 * @self: the control surface
 * @text: a line the chat shows
 */
void
craft_control_said(
	CraftControl *self,
	const gchar  *text
){
	g_ptr_array_add(self->said, g_strdup(text));
	self->said_n++;
	if (self->said->len > KEPT_LINES)
		g_ptr_array_remove_index(self->said, 0);
}

/**
 * craft_control_blind: (skip)
 * @self: the control surface
 *
 * Returns: whether this frame's world needs no drawing
 */
gboolean
craft_control_blind(
	CraftControl *self
){
	return self->blind && self->shot == NULL;
}

static void
on_sight(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;
	JsonObject *o = json_object_new();

	(void)command;
	self->blind = !lrg_command_call_get_boolean(call, "on", TRUE);
	json_object_set_boolean_member(o, "drawn", !self->blind);
	lrg_command_call_return_object(call, o);
}

/**
 * craft_control_drawn: (skip)
 * @self: the control surface
 *
 * The frame is drawn and not shown yet: a picture that was asked for.
 */
void
craft_control_drawn(
	CraftControl *self
){
	Image image;
	g_autofree gchar *dir = NULL;
	gboolean ok;

	if (self->shot == NULL)
	{
		/* (nothing to draw is no reason to spin) */
		if (self->blind)
			g_usleep(20000);
		return;
	}
	if (self->looks > 0)
	{
		self->looks--;
		return;
	}
	rlDrawRenderBatchActive();
	image = LoadImageFromScreen();
	dir = g_path_get_dirname(self->shot);
	(void)g_mkdir_with_parents(dir, 0755);
	ok = image.data != NULL && ExportImage(image, self->shot);
	if (self->shot_call != NULL)
	{
		if (ok)
		{
			JsonObject *o = json_object_new();

			json_object_set_boolean_member(o, "ok", TRUE);
			json_object_set_string_member(o, "path", self->shot);
			json_object_set_int_member(o, "width", image.width);
			json_object_set_int_member(o, "height", image.height);
			lrg_command_call_return_object(self->shot_call, o);
		}
		else
			lrg_command_call_return_new_error(self->shot_call, LRG_COMMAND_ERROR_FAILED, "could not write %s", self->shot);
	}
	UnloadImage(image);
	g_clear_pointer(&self->shot, g_free);
	g_clear_object(&self->shot_call);
}

/* ── tools of its own ────────────────────────────────────────────────── */

/**
 * craft_control_tool: (skip)
 * @self: the control surface
 * @name: the tool's name
 * @description: what it does, for people and agents
 * @flags: what kind it is
 * @func: does it
 *
 * Returns: (transfer none): the command, for its parameters
 */
LrgCommand *
craft_control_tool(
	CraftControl      *self,
	const gchar       *name,
	const gchar       *description,
	LrgCommandFlags    flags,
	LrgCommandHandler  func
){
	LrgCommand *c = lrg_command_registry_add(self->registry, name, NULL, description, func, self, NULL);

	g_assert(c != NULL);
	lrg_command_set_flags(c, flags);
	return c;
}

/**
 * craft_control_playing: (skip)
 * @self: the control surface
 * @call: a call that needs a world
 *
 * Returns: whether the player is in one; else @call is answered already
 */
gboolean
craft_control_playing(
	CraftControl   *self,
	LrgCommandCall *call
){
	if (self->client->state == CRAFT_CLIENT_PLAYING)
		return TRUE;
	lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_REFUSED, "not in a world (see state)");
	return FALSE;
}

static void
on_version(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	JsonObject *o = json_object_new();

	(void)command;
	(void)user_data;
	json_object_set_string_member(o, "name", "librecraft");
	json_object_set_string_member(o, "version", craft_get_version());
	json_object_set_int_member(o, "protocol", CRAFT_PROTOCOL_VERSION);
	lrg_command_call_return_object(call, o);
}

static void
on_state(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	(void)command;
	lrg_command_call_return_object(call, craft_control_state(user_data, lrg_command_call_get_double(call, "radius", 24.0)));
}

static void
on_screen(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	(void)command;
	lrg_command_call_return_object(call, craft_control_screen(user_data));
}

static void
on_messages(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;
	JsonObject *o = json_object_new();
	gint64 last = lrg_command_call_get_int(call, "last", 20);
	gint64 since = lrg_command_call_get_int(call, "since", -1);

	(void)command;
	json_object_set_array_member(o, "said", said_since(self, (since >= 0) ? (guint64)since
	                                                         : self->said_n - MIN((guint64)MAX(last, 0), self->said_n)));
	json_object_set_int_member(o, "next", (gint64)self->said_n);
	lrg_command_call_return_object(call, o);
}

static void
on_find(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;
	JsonObject *o;

	(void)command;
	if (!craft_control_playing(self, call))
		return;
	o = json_object_new();
	json_object_set_array_member(o, "found", craft_control_find(self, lrg_command_call_get_string(call, "block"),
	                                                            (gint)lrg_command_call_get_int(call, "radius", 24),
	                                                            (guint)lrg_command_call_get_int(call, "most", 8)));
	lrg_command_call_return_object(call, o);
}

static void
on_recipe(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;

	(void)command;
	if (craft_control_playing(self, call))
		lrg_command_call_return_object(call, craft_control_recipes(self, lrg_command_call_get_string(call, "item")));
}

static void
on_screenshot(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;
	const gchar *path = lrg_command_call_get_string(call, "path");

	(void)command;
	if (self->shot != NULL)
	{
		lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_REFUSED, "another picture is being taken");
		return;
	}
	if (path == NULL || !g_path_is_absolute(path) || !g_str_has_suffix(path, ".png"))
	{
		lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_INVALID_PARAMS, "path must be absolute and end in .png");
		return;
	}
	self->shot = g_strdup(path);
	self->shot_call = g_object_ref(call);
	/* (the chunks that came unseen have to be made visible first) */
	self->looks = self->blind ? 30 : 0;
}

/* waits for a world that was asked for to be there and to have ground */
static CraftJobState
step_world(
	CraftControl *self,
	CraftJob     *job,
	gdouble       dt
){
	CraftClient *c = self->client;

	(void)dt;
	/* (the frames around the start still show the world before) */
	if (++job->phase < 5)
		return CRAFT_JOB_GOES_ON;
	if (c->state == CRAFT_CLIENT_DISCONNECTED)
	{
		job->why = g_strdup(c->status);
		return CRAFT_JOB_FAILED;
	}
	if (c->state != CRAFT_CLIENT_PLAYING || c->pending_world != NULL)
	{
		job->timer = 0.0;
		return CRAFT_JOB_GOES_ON;
	}
	job->timer += dt;
	if (!(c->dead || c->on_ground || c->flying || c->swim_fluid != 0 || c->train != 0 || c->vehicle != 0) || job->timer < 1.5 || c->pending_commands->len > 0)
		return CRAFT_JOB_GOES_ON;
	g_clear_pointer(&job->had, g_hash_table_unref);
	job->had = carried(c);
	return CRAFT_JOB_DONE;
}

static void
on_world(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;
	CraftClient *c = self->client;
	const gchar *name = lrg_command_call_get_string(call, "name");
	const gchar *mode = lrg_command_call_get_string(call, "mode");
	const gchar *seed = lrg_command_call_get_string(call, "seed");
	g_autoptr(GError) error = NULL;

	(void)command;
	if (name == NULL || *name == '\0' || strchr(name, '/') != NULL || *name == '.')
	{
		lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_INVALID_PARAMS, "a world's name has no / and does not begin with a dot");
		return;
	}
	/* (a world that exists keeps what it was made with) */
	if ((mode != NULL && !craft_config_set_string(c->config, "server.world.mode", mode, &error)) ||
	    (seed != NULL && !craft_config_set_string(c->config, "server.world.seed", seed, &error)))
	{
		lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_INVALID_PARAMS, "%s", error->message);
		return;
	}
	(void)craft_control_begin(self, "world", call, step_world, 240.0);
	craft_client_request_world(c, name, NULL);
}

static void
on_connect(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;

	(void)command;
	if (self->client->state == CRAFT_CLIENT_PLAYING)
	{
		lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_REFUSED, "in a world already: leave it first (key ESCAPE, then the menu)");
		return;
	}
	(void)craft_control_begin(self, "connect", call, step_world, 120.0);
	craft_client_connect(self->client, lrg_command_call_get_string(call, "address"));
}

static void
on_config(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;
	CraftConfig *config = self->client->config;
	const gchar *key = lrg_command_call_get_string(call, "key");
	const gchar *value = lrg_command_call_get_string(call, "value");
	const CraftConfigOption *opt = craft_config_schema_lookup(key);
	g_autofree gchar *now = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok = TRUE;
	JsonObject *o;

	(void)command;
	if (opt == NULL)
	{
		lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_NOT_FOUND, "no setting is called %s", key);
		return;
	}
	if (value != NULL)
	{
		switch (opt->type)
		{
		case CRAFT_CONFIG_TYPE_BOOLEAN:
			ok = craft_config_set_boolean(config, key, g_ascii_strcasecmp(value, "true") == 0, &error);
			break;
		case CRAFT_CONFIG_TYPE_INT:
			ok = craft_config_set_int(config, key, g_ascii_strtoll(value, NULL, 10), &error);
			break;
		case CRAFT_CONFIG_TYPE_DOUBLE:
			ok = craft_config_set_double(config, key, g_ascii_strtod(value, NULL), &error);
			break;
		default:
			ok = craft_config_set_string(config, key, value, &error);
			break;
		}
		if (!ok)
		{
			lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_INVALID_PARAMS, "%s", error->message);
			return;
		}
	}
	now = (opt->type == CRAFT_CONFIG_TYPE_BOOLEAN) ? g_strdup(craft_config_get_boolean(config, key) ? "true" : "false")
	      : (opt->type == CRAFT_CONFIG_TYPE_INT) ? g_strdup_printf("%" G_GINT64_FORMAT, craft_config_get_int(config, key))
	      : (opt->type == CRAFT_CONFIG_TYPE_DOUBLE) ? g_strdup_printf("%g", craft_config_get_double(config, key))
	      : craft_config_get_string(config, key);
	o = json_object_new();
	json_object_set_string_member(o, "key", key);
	json_object_set_string_member(o, "value", now != NULL ? now : "");
	lrg_command_call_return_object(call, o);
}

static void
on_stop(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;
	JsonObject *o = json_object_new();

	(void)command;
	json_object_set_boolean_member(o, "stopped", self->job != NULL);
	craft_control_drop(self, "stopped");
	craft_input_release_all();
	lrg_command_call_return_object(call, o);
}

static void
on_quit(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;
	JsonObject *o = json_object_new();

	(void)command;
	json_object_set_boolean_member(o, "ok", TRUE);
	lrg_command_call_return_object(call, o);
	self->client->quit = TRUE;
}

static void
add_own(
	CraftControl *self
){
	const LrgCommandFlags look = LRG_COMMAND_FLAG_READ_ONLY;
	const LrgCommandFlags late = LRG_COMMAND_FLAG_ASYNC;
	const LrgCommandParamFlags must = LRG_COMMAND_PARAM_FLAG_REQUIRED;
	const LrgCommandParamFlags may = LRG_COMMAND_PARAM_FLAG_NONE;
	LrgCommand *c;

	(void)craft_control_tool(self, "version", "The program, its version and its protocol.", look, on_version);
	c = craft_control_tool(self, "state", "What is there now: the player (place, health, food, what ails them, what they carry), what the crosshair is on, "
	                       "creatures and people around, the guide's step, the open window, the time and the world.", look, on_state);
	lrg_command_add_param_full(c, "radius", LRG_COMMAND_PARAM_NUMBER, may, "blocks around the player to list creatures in (24)");
	(void)craft_control_tool(self, "screen", "What the last frame shows: every line of text and every slot with its place in pixels, and text that runs into other "
	                         "text or off the screen.", look, on_screen);
	c = craft_control_tool(self, "messages", "The chat.", look, on_messages);
	lrg_command_add_param_full(c, "last", LRG_COMMAND_PARAM_INT, may, "how many lines from the end (20)");
	lrg_command_add_param_full(c, "since", LRG_COMMAND_PARAM_INT, may, "from this line on: an earlier answer's `next`");
	c = craft_control_tool(self, "find", "The nearest blocks of a kind that the client has loaded.", look, on_find);
	lrg_command_add_param_full(c, "block", LRG_COMMAND_PARAM_STRING, must, "a block's name; * stands for anything (\"*_log\")");
	lrg_command_add_param_full(c, "radius", LRG_COMMAND_PARAM_INT, may, "blocks to look (24, at most 64)");
	lrg_command_add_param_full(c, "most", LRG_COMMAND_PARAM_INT, may, "how many (8)");
	c = craft_control_tool(self, "recipe", "Every way to make an item, and what it is missing.", look, on_recipe);
	lrg_command_add_param_full(c, "item", LRG_COMMAND_PARAM_STRING, must, "the item");
	c = craft_control_tool(self, "screenshot", "Writes the next frame as a PNG.", late, on_screenshot);
	lrg_command_add_param_full(c, "path", LRG_COMMAND_PARAM_STRING, must, "an absolute path that ends in .png");
	c = craft_control_tool(self, "sight", "Whether the world is drawn. on=false: only windows, words and the pictures asked for with screenshot; much faster where a processor draws.",
	                       0, on_sight);
	lrg_command_add_param_full(c, "on", LRG_COMMAND_PARAM_BOOLEAN, LRG_COMMAND_PARAM_FLAG_REQUIRED, "false: not drawn");
	c = craft_control_tool(self, "world", "Starts a single-player world, new or not; answers when the player stands in it.", late, on_world);
	lrg_command_add_param_full(c, "name", LRG_COMMAND_PARAM_STRING, must, "the world's name");
	lrg_command_add_param_full(c, "mode", LRG_COMMAND_PARAM_STRING, may, "a new world's mode (survival, zombie-survival, haul-or-nothing, zombie-train...)");
	lrg_command_add_param_full(c, "seed", LRG_COMMAND_PARAM_STRING, may, "a new world's seed");
	c = craft_control_tool(self, "connect", "Joins a server; answers when the player stands in its world.", late, on_connect);
	lrg_command_add_param_full(c, "address", LRG_COMMAND_PARAM_STRING, must, "host, host:port or a ws:// URL");
	c = craft_control_tool(self, "config", "Reads a setting, or sets it for this run.", LRG_COMMAND_FLAG_NONE, on_config);
	lrg_command_add_param_full(c, "key", LRG_COMMAND_PARAM_STRING, must, "the setting (client.graphics.fov)");
	lrg_command_add_param_full(c, "value", LRG_COMMAND_PARAM_STRING, may, "its new value");
	(void)craft_control_tool(self, "stop", "Lets go of every key and ends what is being done.", LRG_COMMAND_FLAG_NONE, on_stop);
	(void)craft_control_tool(self, "quit", "Saves and closes the game.", LRG_COMMAND_FLAG_DESTRUCTIVE, on_quit);
}

/* ── the socket ──────────────────────────────────────────────────────── */

/**
 * craft_control_new: (skip)
 * @client: the client
 *
 * Returns: (transfer full): its control surface, which nothing reaches yet
 */
CraftControl *
craft_control_new(
	CraftClient *client
){
	CraftControl *self = g_new0(CraftControl, 1);

	self->client = client;
	self->registry = lrg_command_registry_new();
	self->said = g_ptr_array_new_with_free_func(g_free);
	craft_input_set_controlled(TRUE);
	add_own(self);
	craft_control_add_acts(self);
	self->brain = craft_brain_new(self);
	return self;
}

/**
 * craft_control_free: (skip)
 * @self: (transfer full): the control surface
 */
void
craft_control_free(
	CraftControl *self
){
	g_clear_pointer(&self->brain, craft_brain_free);
	craft_control_drop(self, "the game closes");
	if (self->shot_call != NULL)
		lrg_command_call_return_new_error(self->shot_call, LRG_COMMAND_ERROR_CANCELLED, "the game closes");
	g_clear_object(&self->shot_call);
	g_free(self->shot);
	if (self->server != NULL)
		lrg_control_server_close(self->server);
	g_clear_object(&self->server);
	g_clear_object(&self->registry);
	g_ptr_array_unref(self->said);
	craft_input_set_controlled(FALSE);
	g_free(self);
}

/**
 * craft_control_listen: (skip)
 * @self: the control surface
 * @name: a socket's path, or a bare name
 * @error: return location for a #GError
 *
 * Serves the tools.  The socket is the user's alone (mode 0600, in a
 * directory of mode 0700, peers of another user hung up on), and nothing
 * listens on a network.
 *
 * Returns: whether it listens
 */
gboolean
craft_control_listen(
	CraftControl  *self,
	const gchar   *name,
	GError       **error
){
	g_autofree gchar *path = NULL;
	g_autofree gchar *instance = NULL;
	g_autofree gchar *identity = g_strdup_printf("librecraft %s", craft_get_version());
	JsonObject *info;

	if (strchr(name, '/') == NULL)
	{
		g_autofree gchar *dir = lrg_control_runtime_dir("librecraft");
		g_autofree gchar *file = g_strdup_printf("%s.sock", name);

		if (g_mkdir_with_parents(dir, 0700) != 0)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "cannot make %s: %s", dir, g_strerror(errno));
			return FALSE;
		}
		path = g_build_filename(dir, file, NULL);
	}
	else
		path = g_canonicalize_filename(name, NULL);
	if (strlen(path) >= SOCKET_LONGEST)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "too long for a socket: %s", path);
		return FALSE;
	}
	instance = g_path_get_basename(path);
	if (g_str_has_suffix(instance, ".sock"))
		instance[strlen(instance) - 5] = '\0';
	self->server = lrg_control_server_new(self->registry);
	lrg_control_server_set_identity(self->server, identity, instance);
	info = json_object_new();
	json_object_set_int_member(info, "pid", (gint64)getpid());
	lrg_control_server_set_info(self->server, info);
	json_object_unref(info);
	if (!lrg_control_server_listen(self->server, path, error))
	{
		g_clear_object(&self->server);
		return FALSE;
	}
	lrg_control_server_attach(self->server, NULL, POLL_MS);
	g_message("control: librecraftctl reaches this game on %s", path);
	return TRUE;
}
