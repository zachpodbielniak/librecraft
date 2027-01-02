/* craft-control-acts.c - what a controller can do, with the player's own keys and mouse
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every act here turns the head, holds keys and clicks (craft-client-
 * input.c) and then looks at what came of it.  Two things only are not a
 * hand's: the head turns at once, and filling the crafting grid goes
 * through the recipe book's own button (craft_client_recipes_fill()).
 *
 * Walking finds a path through the loaded blocks (libregnum's
 * its own search: a step up is a jump, three down is a drop) and
 * follows it cell by cell; when it gets no nearer it jumps, opens the door
 * in the way or looks for another path.
 */

#include "craft-control-private.h"

#include <math.h>
#include <string.h>

#define REACH      (4.4)    /* blocks the arm reaches (the client's own is 5) */
#define EYE        (1.62)

/* ── hand and head ───────────────────────────────────────────────────── */

/**
 * craft_control_action: (skip)
 * @c: the client
 * @key: what a key is for
 * @seconds: how long; 0 for a tap
 *
 * Presses whatever is bound to it.
 */
void
craft_control_action(
	CraftClient *c,
	CraftKey     key,
	gdouble      seconds
){
	craft_input_hold(c->keys[key], seconds);
}

/**
 * craft_control_look_at: (skip)
 * @c: the client
 * @at: (array fixed-size=3): a place
 */
void
craft_control_look_at(
	CraftClient   *c,
	const gdouble *at
){
	gdouble eye[3];
	gdouble dir[3];
	gdouble dx;
	gdouble dy;
	gdouble dz;

	craft_client_eye(c, eye, dir);
	dx = at[0] - eye[0];
	dy = at[1] - eye[1];
	dz = at[2] - eye[2];
	if (hypot(dx, dz) > 1e-6)
		c->yaw = atan2(-dx, -dz) * 180.0 / G_PI;
	c->pitch = CLAMP(atan2(dy, hypot(dx, dz)) * 180.0 / G_PI, -89.0, 89.0);
}

static gdouble
away(
	const gdouble *a,
	const gdouble *b
){
	return hypot(hypot(a[0] - b[0], a[1] - b[1]), a[2] - b[2]);
}

/* the next of the places on a cell worth aiming at: its middle, then its sides */
static void
aim_point(
	const gint *cell,
	guint       n,
	gdouble    *at
){
	static const gdouble where[][3] = {
		{ 0.5, 0.5, 0.5 }, { 0.5, 0.95, 0.5 }, { 0.5, 0.05, 0.5 }, { 0.05, 0.5, 0.5 }, { 0.95, 0.5, 0.5 }, { 0.5, 0.5, 0.05 }, { 0.5, 0.5, 0.95 },
		{ 0.2, 0.8, 0.2 }, { 0.8, 0.8, 0.8 }, { 0.2, 0.2, 0.8 }, { 0.8, 0.2, 0.2 }
	};
	guint i;

	for (i = 0; i < 3; i++)
		at[i] = cell[i] + where[n % G_N_ELEMENTS(where)][i];
}

#define AIM_POINTS (11u)

#define WORLD_OR_LEAVE G_STMT_START { (void)command; if (!craft_control_playing(self, call)) return; go_on(self->client); } G_STMT_END

/* the pause menu is left before anything is done in the world: a stray Escape
 * opened it, and a paused world answers nothing */
static void
go_on(
	CraftClient *c
){
	if (c->paused)
		craft_client_set_paused(c, FALSE);
}

/* ── walking ─────────────────────────────────────────────────────────── */

/**
 * craft_control_walk_clear: (skip)
 * @w: a walk
 */
void
craft_control_walk_clear(
	CraftWalk *w
){
	g_clear_pointer(&w->path, g_array_unref);
}

/**
 * craft_control_walk_to: (skip)
 * @w: a walk
 * @x: where to
 * @y: where to
 * @z: where to
 * @within: how near is there
 */
void
craft_control_walk_to(
	CraftWalk *w,
	gdouble    x,
	gdouble    y,
	gdouble    z,
	gdouble    within
){
	craft_control_walk_clear(w);
	memset(w, 0, sizeof(*w));
	w->goal[0] = x;
	w->goal[1] = y;
	w->goal[2] = z;
	w->within = MAX(within, 0.1);
	w->best = G_MAXDOUBLE;
}

/* one cell the search has been to */
typedef struct
{
	gint    at[3];
	guint   from;      /* the one before it in the list, itself for the first */
	gfloat  cost;
	gfloat  whole;     /* the cost, and what is left as the crow flies */
	gboolean done;
} Node;

#define MOST_NODES (30000u)

/* the block in a cell: the world's, or that of a train car or camper standing there */
static guint16
block_in(
	CraftClient *c,
	gint         x,
	gint         y,
	gint         z
){
	guint16 id = lrg_voxel_world_get_voxel(c->world, x, y, z);
	gdouble mid[3] = { x + 0.5, y + 0.5, z + 0.5 };

	return (id != LRG_VOXEL_AIR) ? id : craft_client_rv_voxel(c, mid);
}

/* a door, gate or hatch: a player opens it on the way */
static gboolean
is_door(
	CraftClient *c,
	guint16      id
){
	const gchar *name = (id != LRG_VOXEL_AIR) ? lrg_voxel_block_registry_get_name(c->registry, id) : NULL;

	return name != NULL && strstr(name, "_open") == NULL && strstr(name, "doorway") == NULL && (strstr(name, "door") != NULL || strstr(name, "gate") != NULL) && strstr(name, "blast") == NULL &&
	       strstr(name, "reinforced") == NULL && strstr(name, "crank") == NULL && strstr(name, "gateway") == NULL;
}

/* how high a block fills its cell: 0 when nothing stops a body */
static gfloat
height_of(
	CraftClient *c,
	gint         x,
	gint         y,
	gint         z
){
	guint16 id = block_in(c, x, y, z);
	const LrgVoxelBox *boxes;
	const gchar *name;
	gfloat top = 0.0f;
	guint n = 0;
	guint i;

	if (id == LRG_VOXEL_AIR || !lrg_voxel_block_registry_is_collidable(c->registry, id))
		return 0.0f;
	/* (an open door stands aside) */
	name = lrg_voxel_block_registry_get_name(c->registry, id);
	if (name != NULL && (strstr(name, "door_open") != NULL || strstr(name, "doorway") != NULL))
		return 0.0f;
	boxes = lrg_voxel_block_registry_get_collision_boxes(c->registry, id, &n);
	if (boxes == NULL || n == 0)
		return 1.0f;
	for (i = 0; i < n; i++)
		top = MAX(top, boxes[i].max[1]);
	return top;
}

/* what it costs to have the feet in a cell; below 0: they cannot be there */
static gfloat
foothold(
	CraftClient *c,
	gint         x,
	gint         y,
	gint         z
){
	guint16 id = block_in(c, x, y, z);
	gfloat cost = 1.0f;

	if (height_of(c, x, y, z) > 0.6f)
	{
		if (!is_door(c, id))
			return -1.0f;
		cost += 2.0f;
	}
	if (height_of(c, x, y + 1, z) > 0.0f && !is_door(c, block_in(c, x, y + 1, z)))
		return -1.0f;
	if (id != LRG_VOXEL_AIR && lrg_voxel_block_registry_is_fluid(c->registry, id))
	{
		const gchar *name = lrg_voxel_block_registry_get_name(c->registry, id);

		/* swum through, but for lava */
		return (name != NULL && strstr(name, "lava") != NULL) ? -1.0f : 4.0f;
	}
	if (height_of(c, x, y, z) > 0.0f || height_of(c, x, y - 1, z) > 0.55f)
		return cost;
	id = block_in(c, x, y - 1, z);
	return (id != LRG_VOXEL_AIR && lrg_voxel_block_registry_is_fluid(c->registry, id)) ? 4.0f : -1.0f;
}

/* the open list: a heap of node numbers, the cheapest first */
static void
heap_push(
	GArray      *heap,
	const Node  *nodes,
	guint        n
){
	guint i = heap->len;

	g_array_append_val(heap, n);
	while (i > 0)
	{
		guint up = (i - 1) / 2;
		guint *h = (guint *)heap->data;

		if (nodes[h[up]].whole <= nodes[h[i]].whole)
			break;
		n = h[up];
		h[up] = h[i];
		h[i] = n;
		i = up;
	}
}

static guint
heap_pop(
	GArray     *heap,
	const Node *nodes
){
	guint *h = (guint *)heap->data;
	guint best = h[0];
	guint i = 0;

	h[0] = h[heap->len - 1];
	g_array_set_size(heap, heap->len - 1);
	for (;;)
	{
		guint k = 2 * i + 1;
		guint t;

		if (k >= heap->len)
			break;
		if (k + 1 < heap->len && nodes[h[k + 1]].whole < nodes[h[k]].whole)
			k++;
		if (nodes[h[i]].whole <= nodes[h[k]].whole)
			break;
		t = h[i];
		h[i] = h[k];
		h[k] = t;
		i = k;
	}
	return best;
}

/* whether there is rock or a roof over a cell; a tree is none */
static gboolean
covered(
	CraftClient *c,
	gint         x,
	gint         y,
	gint         z
){
	gint up;

	for (up = 2; up < 48; up++)
	{
		const gchar *name;

		if (height_of(c, x, y + up, z) <= 0.0f)
			continue;
		name = lrg_voxel_block_registry_get_name(c->registry, block_in(c, x, y + up, z));
		if (name == NULL || (strstr(name, "leaves") == NULL && strstr(name, "_log") == NULL))
			return TRUE;
	}
	return FALSE;
}

/*
 * craft_control_walk_plan:
 *
 * A* over the cells feet can be in: steps up one, falls of three, through
 * doors and water.  Ends within the walk's `within` of its goal; if that is
 * not reached, at the nearest place there is to it.  Where no height was asked
 * for that is not one far below in the rock: a few steps nearer at the bottom of
 * a mine is no nearer (0.98: a night walk went forty blocks back down its own shaft).
 */
gboolean
craft_control_walk_plan(
	CraftControl *self,
	CraftWalk    *w
){
	static const gint ways[8][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 }, { 1, 1 }, { 1, -1 }, { -1, 1 }, { -1, -1 } };
	CraftClient *c = self->client;
	g_autoptr(GArray) nodes = g_array_new(FALSE, TRUE, sizeof(Node));
	g_autoptr(GArray) heap = g_array_new(FALSE, FALSE, sizeof(guint));
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	Node first;
	guint best = 0;
	gdouble best_d;
	guint reached = G_MAXUINT;
	gint k;

	craft_control_walk_clear(w);
	w->at = 0;
	w->best = G_MAXDOUBLE;
	w->stuck = 0.0;
	/* 1. where the feet are: here, or on the edge of the block beside */
	memset(&first, 0, sizeof(first));
	first.at[0] = (gint)floor(c->pos[0]);
	first.at[1] = (gint)floor(c->pos[1] + 0.2);
	first.at[2] = (gint)floor(c->pos[2]);
	for (k = 0; k < 4 && foothold(c, first.at[0], first.at[1], first.at[2]) < 0.0f; k++)
		first.at[1]--;
	if (k == 4)
		first.at[1] += 4;
	/* (by the highest it set out from: it plans again wherever a way ends, and
	 * would go down by stages) */
	w->top = w->planned ? MAX(w->top, first.at[1]) : first.at[1];
	w->planned = TRUE;
#define LEFT(N) (hypot(hypot((N)->at[0] + 0.5 - w->goal[0], (N)->at[2] + 0.5 - w->goal[2]), w->level ? 0.0 : (N)->at[1] - w->goal[1]))
	first.whole = (gfloat)LEFT(&first);
	best_d = first.whole;
	g_array_append_val(nodes, first);
	heap_push(heap, (const Node *)nodes->data, 0);
	/* 2. the search */
	while (heap->len > 0 && nodes->len < MOST_NODES)
	{
		guint at = heap_pop(heap, (const Node *)nodes->data);
		Node here = g_array_index(nodes, Node, at);
		gdouble left = LEFT(&here);
		gdouble worth = left;

		if (here.done)
			continue;
		g_array_index(nodes, Node, at).done = TRUE;
		if (w->level && worth < best_d - 0.01 && here.at[1] < w->top - 6 && covered(c, here.at[0], here.at[1], here.at[2]))
			worth += 2.0 * (w->top - 6 - here.at[1]);
		if (worth < best_d - 0.01)
		{
			best = at;
			best_d = worth;
		}
		if (hypot(here.at[0] + 0.5 - w->goal[0], here.at[2] + 0.5 - w->goal[2]) <= w->within && (w->level || fabs(here.at[1] - w->goal[1]) <= MAX(w->within, 1.6)))
		{
			reached = at;
			break;
		}
		for (k = 0; k < 8; k++)
		{
			Node next = { { here.at[0] + ways[k][0], here.at[1], here.at[2] + ways[k][1] }, at, 0.0f, 0.0f, FALSE };
			gfloat cost = foothold(c, next.at[0], next.at[1], next.at[2]);
			gfloat far_ = (k < 4) ? 1.0f : 1.42f;
			gint64 key;
			gint64 *kept;
			gpointer was;

			/* (round a corner only where both sides of it are open) */
			if (k >= 4 && (cost < 0.0f || foothold(c, here.at[0] + ways[k][0], here.at[1], here.at[2]) < 0.0f ||
			               foothold(c, here.at[0], here.at[1], here.at[2] + ways[k][1]) < 0.0f))
				continue;
			if (cost < 0.0f && height_of(c, next.at[0], next.at[1], next.at[2]) > 0.55f)
			{
				/* a step up, with room to jump */
				if (height_of(c, here.at[0], here.at[1] + 2, here.at[2]) > 0.0f)
					continue;
				next.at[1]++;
				cost = foothold(c, next.at[0], next.at[1], next.at[2]) + 0.6f;
				if (cost < 0.6f)
					continue;
			}
			else if (cost < 0.0f)
			{
				gint fall;

				/* over an edge: at most three down */
				if (height_of(c, next.at[0], next.at[1] + 1, next.at[2]) > 0.0f)
					continue;
				for (fall = 1; fall <= 3 && height_of(c, next.at[0], next.at[1] - fall, next.at[2]) <= 0.55f; fall++)
					if ((cost = foothold(c, next.at[0], next.at[1] - fall, next.at[2])) >= 0.0f)
						break;
				if (fall > 3 || cost < 0.0f)
					continue;
				next.at[1] -= fall;
				cost += 0.3f * (gfloat)fall;
			}
			next.cost = here.cost + cost * far_;
			next.whole = next.cost + (gfloat)LEFT(&next);
			key = lrg_voxel_chunk_key(next.at[0], next.at[1], next.at[2]);
			if (g_hash_table_lookup_extended(seen, &key, NULL, &was) && g_array_index(nodes, Node, GPOINTER_TO_UINT(was)).cost <= next.cost)
				continue;
			kept = g_new(gint64, 1);
			*kept = key;
			g_hash_table_replace(seen, kept, GUINT_TO_POINTER(nodes->len));
			g_array_append_val(nodes, next);
			heap_push(heap, (const Node *)nodes->data, nodes->len - 1);
		}
	}
#undef LEFT
	/* 3. back along it */
	w->partial = reached == G_MAXUINT;
	if (w->partial)
	{
		reached = best;
		/* (as near as one gets, and that is here, or no better than here) */
		if (best == 0 || best_d > g_array_index(nodes, Node, 0).whole - 1.0)
			return FALSE;
	}
	{
		guint n = 0;
		guint at;

		for (at = reached; at != 0; at = g_array_index(nodes, Node, at).from)
			n++;
		w->path = g_array_new(FALSE, FALSE, sizeof(gint));
		g_array_set_size(w->path, n * 3);
		for (at = reached; at != 0; at = g_array_index(nodes, Node, at).from)
		{
			n--;
			memcpy(&g_array_index(w->path, gint, n * 3), g_array_index(nodes, Node, at).at, 3 * sizeof(gint));
		}
		if (w->path->len == 0)
		{
			g_array_append_vals(w->path, first.at, 3);
		}
	}
	return TRUE;
}

/* a shut door right ahead: a player opens it */
static gboolean
door_ahead(
	CraftClient *c,
	gint        *cell
){
	gdouble r = c->yaw * G_PI / 180.0;
	gint k;

	for (k = 0; k < 2; k++)
	{
		gint at[3] = { (gint)floor(c->pos[0] - sin(r) * 0.8), (gint)floor(c->pos[1] + 0.2) + k, (gint)floor(c->pos[2] - cos(r) * 0.8) };
		guint16 id = block_in(c, at[0], at[1], at[2]);

		if (is_door(c, id) && lrg_voxel_block_registry_is_collidable(c->registry, id))
		{
			memcpy(cell, at, sizeof(at));
			return TRUE;
		}
	}
	return FALSE;
}

static gboolean on_the_brink (CraftClient *c,
                              const gint  *cell);

/*
 * edges:
 *
 * The last inches to a place, a tap at a time, let go of in between: it slides
 * on for a moment.  Crouched (0.103): a tap at a run is almost half a block
 * where the picture is slow, and it went to and fro over the middle for good.
 */
static void
edges(
	CraftClient *c,
	gdouble      x,
	gdouble      z,
	gdouble     *pause,
	gdouble      dt
){
	c->yaw = atan2(-(x - c->pos[0]), -(z - c->pos[2])) * 180.0 / G_PI;
	craft_control_action(c, CRAFT_KEY_SNEAK, 0.15);
	*pause -= dt;
	if (*pause <= 0.0)
	{
		craft_control_action(c, CRAFT_KEY_FORWARD, 0.0);
		*pause = 0.1;
	}
}

/*
 * gets_off:
 *
 * Whoever sits at a throttle or a wheel has no legs to walk with: the keys
 * work the engine.  A walk brakes, and gets out once it stands (0.121: a
 * player starved in the cab of a train without fuel, "stuck" on every way).
 *
 * Returns: whether it still sits
 */
static gboolean
gets_off(
	CraftControl *self,
	CraftWalk    *w,
	gdouble       dt
){
	CraftClient *c = self->client;
	gboolean driving = (c->train != 0) ? c->train_driving : (c->vehicle != 0 && c->driving);
	gdouble speed = (c->train != 0) ? fabs(c->train_dash[0]) : fabs(c->vstate.speed);

	if (c->train == 0 && c->vehicle == 0)
		return FALSE;
	/* (a passenger has no brake, and nobody steps off at full speed) */
	if (speed > 0.6)
	{
		if (driving)
			craft_control_action(c, CRAFT_KEY_JUMP, 0.1);
		return TRUE;
	}
	w->knock -= dt;
	if (w->knock <= 0.0)
	{
		w->knock = 1.0;
		craft_control_action(c, CRAFT_KEY_SNEAK, 0.15);
	}
	return TRUE;
}

/**
 * craft_control_walk: (skip)
 * @self: the control surface
 * @w: a walk
 * @dt: seconds since the last frame
 * @why: (out) (transfer full): what stopped it
 *
 * One frame of walking.
 *
 * Returns: whether it goes on, is there or cannot get there
 */
CraftJobState
craft_control_walk(
	CraftControl  *self,
	CraftWalk     *w,
	gdouble        dt,
	gchar        **why
){
	CraftClient *c = self->client;
	const gint *cell;
	gdouble to[3];
	gdouble d;
	gint k;

	if (c->dead)
	{
		*why = g_strdup("the player died");
		return CRAFT_JOB_FAILED;
	}
	if (gets_off(self, w, dt))
		return CRAFT_JOB_GOES_ON;
	if (hypot(w->goal[0] - c->pos[0], w->goal[2] - c->pos[2]) <= w->within && (w->level || fabs(w->goal[1] - c->pos[1]) <= MAX(w->within, 1.6)))
		return CRAFT_JOB_DONE;
	if (w->path == NULL || w->at >= w->path->len / 3)
	{
		if (w->path != NULL && !w->partial)
		{
			/* (the way ends in the right block, and who wants to be nearer to the
			 * middle than that goes the last inches a tap at a time.  It said
			 * "done" with a foot on the next block, 0.98) */
			d = hypot(w->goal[0] - c->pos[0], w->goal[2] - c->pos[2]);
			w->stuck += dt;
			if (w->within >= 0.45 || d > 1.2 || w->stuck > 2.0)
				return CRAFT_JOB_DONE;
			edges(c, w->goal[0], w->goal[2], &w->knock, dt);
			return CRAFT_JOB_GOES_ON;
		}
		/* in the air no way can be looked for: it comes down first, and does not
		 * walk on meanwhile (0.115: a step off a ledge became a fall of thirty
		 * blocks beside it) */
		if (!c->on_ground && c->swim_fluid == 0 && w->stuck < 4.0)
		{
			w->stuck += dt;
			return CRAFT_JOB_GOES_ON;
		}
		w->stuck = 0.0;
		if (++w->replans > 24 || !craft_control_walk_plan(self, w))
		{
			/* in water, or just come to where it stands: straight on, and try again */
			if (w->replans <= 24 && (c->swim_fluid != 0 || w->replans < 3))
			{
				gint feet[3] = { (gint)floor(c->pos[0]), (gint)floor(c->pos[1] + 0.05), (gint)floor(c->pos[2]) };

				craft_control_look_at(c, w->goal);
				c->pitch = 0.0;
				/* (not over the edge: a river ran beside a shaft fifty blocks
				 * deep, and it swam into it, twice, 0.100) */
				if (craft_control_drop_ahead(c, w->goal))
				{
					*why = g_strdup_printf("no way there from %.0f %.0f %.0f: there is a drop", c->pos[0], c->pos[1], c->pos[2]);
					return CRAFT_JOB_FAILED;
				}
				/* (nor blindly beside one) */
				if (c->swim_fluid == 0 && on_the_brink(c, feet))
					craft_control_action(c, CRAFT_KEY_SNEAK, 0.25);
				craft_control_action(c, CRAFT_KEY_FORWARD, 0.2);
				if (c->swim_fluid != 0 || (w->replans % 3) == 0)
					craft_control_action(c, CRAFT_KEY_JUMP, 0.2);
				return CRAFT_JOB_GOES_ON;
			}
			*why = g_strdup_printf("no way there from %.0f %.0f %.0f", c->pos[0], c->pos[1], c->pos[2]);
			return CRAFT_JOB_FAILED;
		}
	}
	cell = &g_array_index(w->path, gint, w->at * 3);
	to[0] = cell[0] + 0.5;
	to[1] = cell[1];
	to[2] = cell[2] + 0.5;
	d = hypot(to[0] - c->pos[0], to[2] - c->pos[2]);
	if (d < 0.45 && fabs(to[1] - c->pos[1]) < 1.1)
	{
		w->at++;
		w->best = G_MAXDOUBLE;
		w->stuck = 0.0;
		return CRAFT_JOB_GOES_ON;
	}
	c->yaw = atan2(-(to[0] - c->pos[0]), -(to[2] - c->pos[2])) * 180.0 / G_PI;
	c->pitch = -8.0;
	craft_control_action(c, CRAFT_KEY_FORWARD, 0.12);
	/* a shut door is opened, not walked against */
	if (d < 1.6 && w->knock <= 0.0)
		for (k = 0; k < 2; k++)
			if (is_door(c, block_in(c, cell[0], cell[1] + k, cell[2])) && height_of(c, cell[0], cell[1] + k, cell[2]) > 0.0f)
			{
				gdouble at[3] = { cell[0] + 0.5, cell[1] + k + 0.5, cell[2] + 0.5 };

				craft_control_look_at(c, at);
				craft_control_action(c, CRAFT_KEY_USE, 0.0);
				w->knock = 0.8;
				return CRAFT_JOB_GOES_ON;
			}
	w->knock -= dt;
	/* a long straight way is run */
	if (w->path->len / 3 - w->at > 6 && c->food > 6.0)
		craft_control_action(c, CRAFT_KEY_SPRINT, 0.12);
	if ((to[1] > c->pos[1] + 0.6 && d < 1.4) || c->swim_fluid != 0)
		craft_control_action(c, CRAFT_KEY_JUMP, 0.1);
	if (d < w->best - 0.05)
	{
		w->best = d;
		w->stuck = 0.0;
	}
	else
		w->stuck += dt;
	if (w->stuck > 0.7)
	{
		gint door[3];

		if (w->stuck < 1.1 && door_ahead(c, door))
		{
			gdouble at[3] = { door[0] + 0.5, door[1] + 0.5, door[2] + 0.5 };

			craft_control_look_at(c, at);
			craft_control_action(c, CRAFT_KEY_USE, 0.0);
			w->stuck = 1.2;
		}
		else if (w->stuck > 1.0)
			craft_control_action(c, CRAFT_KEY_JUMP, 0.1);
		if (w->stuck > 2.4)
		{
			/* another way, if there is one */
			w->partial = TRUE;
			craft_control_walk_clear(w);
			if (++w->replans > 6)
			{
				*why = g_strdup_printf("stuck at %.0f %.0f %.0f", c->pos[0], c->pos[1], c->pos[2]);
				return CRAFT_JOB_FAILED;
			}
		}
	}
	return CRAFT_JOB_GOES_ON;
}

/* ── digging ─────────────────────────────────────────────────────────── */

/* near enough to a cell's middle for the arm */
static gboolean
in_arm(
	CraftClient *c,
	const gint  *cell
){
	gdouble eye[3] = { c->pos[0], c->pos[1] + EYE, c->pos[2] };
	gdouble mid[3] = { cell[0] + 0.5, cell[1] + 0.5, cell[2] + 0.5 };

	return away(eye, mid) <= REACH;
}

/* whether a body cannot be in a cell */
static gboolean
solid(
	CraftClient *c,
	gint         x,
	gint         y,
	gint         z
){
	return lrg_voxel_block_registry_is_collidable(c->registry, lrg_voxel_world_get_voxel(c->world, x, y, z));
}

static CraftJobState step_hold (CraftControl *self,
                                CraftJob     *job,
                                gdouble       dt);

/* sends @job off to get @name out of the pack into the hand; it goes on where
 * it was after that */
static void
fetches(
	CraftClient *c,
	CraftJob    *job,
	const gchar *name
){
	guint i;

	craft_input_release(c->keys[CRAFT_KEY_ATTACK]);
	/* into a place without a tool: pickaxe and shovel pushed each other out */
	for (i = 0; i < 9; i++)
	{
		const CraftItemDef *def = craft_item_stack_is_empty(&c->inv[(c->selected + i) % 9])
		                          ? NULL : craft_item_registry_get(c->items, c->inv[(c->selected + i) % 9].item);

		if (def == NULL || def->tool == CRAFT_TOOL_NONE)
		{
			if (i > 0)
				craft_input_hold(KEY_ONE + (gint)((c->selected + i) % 9), 0.0);
			break;
		}
	}
	job->then = job->step;
	job->then_what = g_steal_pointer(&job->what);
	job->then_phase = job->phase;
	job->then_tries = job->tries;
	job->then_midway = TRUE;
	job->fetches = step_hold;
	job->phase = 0;
	job->tries = 0;
	job->timer = 0.0;
	job->step = step_hold;
	job->what = g_strdup(name);
}

/*
 * ready_tool:
 *
 * The quickest of what is on the hotbar goes into the hand, as a player would
 * do before digging; nothing there digs faster: what is held stays.  When the
 * hotbar has nothing the block gives way to, and the pack has (0.97), that is
 * fetched first: with two pickaxes in the pack a stair out of a mine was
 * scratched with a tin ingot, until the one who dug had starved.
 *
 * Returns: whether @job is off fetching it (it goes on where it was after)
 */
static gboolean
ready_tool(
	CraftClient *c,
	CraftJob    *job,
	guint16      block
){
	const CraftItemDef *fetch = NULL;
	gdouble now = craft_material_table_break_time(c->materials, block, craft_client_held(c));
	gint best = -1;
	guint i;

	for (i = 0; i < 9; i++)
	{
		const CraftItemDef *def = craft_item_stack_is_empty(&c->inv[i]) ? NULL : craft_item_registry_get(c->items, c->inv[i].item);
		gdouble t;

		if (def == NULL || def->tool == CRAFT_TOOL_NONE)
			continue;
		t = craft_material_table_break_time(c->materials, block, def);
		if (t >= 0.0 && (now < 0.0 || t < now * 0.95))
		{
			now = t;
			best = (gint)i;
		}
	}
	if (best >= 0 && (guint)best != c->selected)
		craft_input_hold(KEY_ONE + best, 0.0);
	if (job->then != NULL || c->grid_on || job->then_failed)
		return FALSE;
	/* (it takes two seconds to fetch: it has to save more than that) */
	for (i = 9; i < CRAFT_CLIENT_INV_SLOTS; i++)
	{
		const CraftItemDef *def = craft_item_stack_is_empty(&c->inv[i]) ? NULL : craft_item_registry_get(c->items, c->inv[i].item);
		gdouble t;

		if (def == NULL || def->tool == CRAFT_TOOL_NONE)
			continue;
		t = craft_material_table_break_time(c->materials, block, def);
		if (t >= 0.0 && (now < 0.0 || (now - t > 2.5 && t < now * 0.5)))
		{
			now = t;
			fetch = def;
		}
	}
	if (fetch == NULL)
		return FALSE;
	fetches(c, job, fetch->name);
	return TRUE;
}

/* whether stepping into a cell means falling further than one walks away from */
static gboolean
drops_off(
	CraftClient *c,
	gint         x,
	gint         y,
	gint         z
){
	gint down;

	for (down = 0; down <= 4; down++)
	{
		guint16 id = lrg_voxel_world_get_voxel(c->world, x, y - down, z);

		if (solid(c, x, y - down, z))
			return FALSE;
		/* (water catches; lava and oil do not) */
		if (id != LRG_VOXEL_AIR && lrg_voxel_block_registry_is_fluid(c->registry, id))
			return !g_str_has_prefix(lrg_voxel_block_registry_get_name(c->registry, id), "water");
	}
	return TRUE;
}

/* on_the_brink: whether a drop is beside a cell, on any side: who comes down
 * into that at a run slides on over the edge (0.115: forty blocks, to its death,
 * out of the stair it had dug down a mountain side) */
static gboolean
on_the_brink(
	CraftClient *c,
	const gint  *cell
){
	static const gint side[4][2] = { { 1, 0 }, { 0, 1 }, { -1, 0 }, { 0, -1 } };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(side); i++)
		if (drops_off(c, cell[0] + side[i][0], cell[1], cell[2] + side[i][1]))
			return TRUE;
	return FALSE;
}

/**
 * craft_control_drop_ahead: (skip)
 * @c: the client
 * @goal: where to, straight on
 *
 * Returns: whether the next step or the one after it goes over an edge
 */
gboolean
craft_control_drop_ahead(
	CraftClient   *c,
	const gdouble *goal
){
	gdouble dx = goal[0] - c->pos[0];
	gdouble dz = goal[2] - c->pos[2];
	gdouble d = hypot(dx, dz);
	gdouble on;

	if (d < 0.01)
		return FALSE;
	for (on = 0.7; on <= MIN(d, 1.9) + 0.01; on += 0.4)
		if (drops_off(c, (gint)floor(c->pos[0] + dx / d * on), (gint)floor(c->pos[1] + 0.05), (gint)floor(c->pos[2] + dz / d * on)))
			return TRUE;
	return FALSE;
}

/**
 * craft_control_may_sink: (skip)
 * @c: the client
 * @on: (out) (array fixed-size=3): the block that bears the player
 *
 * Whether the block under the player's feet can go: there is firm ground
 * under it, and nothing beside it that would run into the hole.  From a
 * pillar or a ledge with a drop all round that is the way down (0.103): every
 * dig and every walk from up there failed for a quarter of an hour.
 *
 * Returns: %TRUE when one lands a block lower, and dry
 */
gboolean
craft_control_may_sink(
	CraftClient *c,
	gint        *on
){
	static const gint side[4][2] = { { 1, 0 }, { 0, 1 }, { -1, 0 }, { 0, -1 } };
	gint y = (gint)floor(c->pos[1] + 0.05);
	gdouble best = 0.8;
	gboolean found = FALSE;
	gint x;
	gint z;
	guint i;

	/* (what bears it: with its middle over the edge that is the next column) */
	for (x = (gint)floor(c->pos[0]) - 1; x <= (gint)floor(c->pos[0]) + 1; x++)
		for (z = (gint)floor(c->pos[2]) - 1; z <= (gint)floor(c->pos[2]) + 1; z++)
		{
			gdouble off = MAX(fabs(x + 0.5 - c->pos[0]), fabs(z + 0.5 - c->pos[2]));

			if (solid(c, x, y - 1, z) && off < best)
			{
				best = off;
				found = TRUE;
				on[0] = x;
				on[1] = y - 1;
				on[2] = z;
			}
		}
	if (!found || !solid(c, on[0], y - 2, on[2]))
		return FALSE;
	for (i = 0; i < 4; i++)
	{
		guint16 id = lrg_voxel_world_get_voxel(c->world, on[0] + side[i][0], y - 1, on[2] + side[i][1]);

		if (id != LRG_VOXEL_AIR && lrg_voxel_block_registry_is_fluid(c->registry, id))
			return FALSE;
	}
	return TRUE;
}

/**
 * craft_control_dry_way: (skip)
 * @c: the client
 * @to: a cell
 *
 * Whether the stair that would be dug from the player's feet to @to meets no
 * water, lava or oil, as far as the world is loaded: the same steps as
 * tunnel() takes, so that it is known before the first block goes (0.101).
 *
 * Returns: %TRUE when it does not
 */
gboolean
craft_control_dry_way(
	CraftClient *c,
	const gint  *to
){
	gint at[3] = { (gint)floor(c->pos[0]), (gint)floor(c->pos[1] + 0.05), (gint)floor(c->pos[2]) };
	guint n;

	for (n = 0; n < 64; n++)
	{
		gint dx = to[0] - at[0];
		gint dy = to[1] - at[1];
		gint dz = to[2] - at[2];
		gint k;

		/* (what is left goes round and round in one place) */
		if (MAX(ABS(dx), ABS(dz)) < 2)
			return TRUE;
		if (ABS(dx) >= ABS(dz))
			at[0] += (dx > 0) ? 1 : -1;
		else
			at[2] += (dz > 0) ? 1 : -1;
		at[1] += (dy < 0) ? -1 : (dy > 1) ? 1 : 0;
		/* (the room a body needs on that step, and that of the step before) */
		for (k = 0; k < 3; k++)
		{
			guint16 id = lrg_voxel_world_get_voxel(c->world, at[0], at[1] + k, at[2]);

			if (id != LRG_VOXEL_AIR && lrg_voxel_block_registry_is_fluid(c->registry, id))
				return FALSE;
		}
	}
	return TRUE;
}

/**
 * craft_control_keeps: (skip)
 * @c: the client
 * @id: a block
 *
 * Whether a block is something set up to be used, or part of its wiring: no
 * way is dug through it (0.105).  A desk went that way with its research half
 * done, twice in one play.
 *
 * Returns: %TRUE when a way goes round it
 */
gboolean
craft_control_keeps(
	CraftClient *c,
	guint16      id
){
	const gchar *name = (id != LRG_VOXEL_AIR) ? lrg_voxel_block_registry_get_name(c->registry, id) : NULL;

	if (name == NULL)
		return FALSE;
	if (c->usable != NULL && g_hash_table_contains(c->usable, GUINT_TO_POINTER((guint)craft_parts_whole(c->parts, id))))
		return TRUE;
	return strstr(name, "cable") != NULL || strstr(name, "pipe") != NULL || strstr(name, "lamp") != NULL;
}

/* whether the next step that way would go through such a thing */
static gboolean
step_keeps(
	CraftClient *c,
	const gint  *feet,
	const gint  *go,
	gint         step
){
	gint k;

	if (step > 0 && craft_control_keeps(c, lrg_voxel_world_get_voxel(c->world, feet[0], feet[1] + 2, feet[2])))
		return TRUE;
	for (k = MIN(step, 0); k <= ((step > 0) ? 2 : 1); k++)
		if (!(step > 0 && k == 0) && craft_control_keeps(c, lrg_voxel_world_get_voxel(c->world, feet[0] + go[0], feet[1] + k, feet[2] + go[1])))
			return TRUE;
	return FALSE;
}

/*
 * tunnel:
 *
 * One frame of digging a way to a cell no path leads to: a stair a block
 * wide and high enough to walk, down or up as it needs to be.  It stops
 * before water, oil and lava, and digs straight down only from a height with
 * a drop before it, where the block below is known to be firm.
 */
static CraftJobState
tunnel(
	CraftControl *self,
	CraftJob     *job,
	gdouble       dt
){
	CraftClient *c = self->client;
	gint feet[3] = { (gint)floor(c->pos[0]), (gint)floor(c->pos[1] + 0.05), (gint)floor(c->pos[2]) };
	gint dx = job->cell[0] - feet[0];
	gint dy = job->cell[1] - feet[1];
	gint dz = job->cell[2] - feet[2];
	gint go[2] = { 0, 0 };
	gint step;
	gint todo[4][3];
	guint n = 0;
	guint i;

	job->number[2] += dt;
	if (job->number[2] > 9.0)
	{
		job->why = g_strdup_printf("the way there cannot be dug from %d %d %d", feet[0], feet[1], feet[2]);
		return CRAFT_JOB_FAILED;
	}
	/* in the middle of a hop onto the step: on, and no looking for the next one
	 * from up there */
	if (!c->on_ground && c->swim_fluid == 0 && job->number[3] <= 0.0)
	{
		gdouble at[3] = { job->step_to[0] + 0.5, c->pos[1] + EYE, job->step_to[2] + 0.5 };

		/* (towards the middle of the block it steps onto, and no further.  A step
		 * may go four down: it kept walking as it fell, over a ledge one block
		 * wide and into the shaft behind it, to its death, 0.110) */
		if (job->stepping > 0.0)
		{
			if (hypot(at[0] - c->pos[0], at[2] - c->pos[2]) <= 0.2)
			{
				craft_input_release(c->keys[CRAFT_KEY_FORWARD]);
				return CRAFT_JOB_GOES_ON;
			}
			craft_control_look_at(c, at);
		}
		/* (the step is over and it comes down: straight down.  With the key held
		 * it glided over the next edge, forty blocks to its death, 0.115) */
		else if (c->vel[1] <= 0.0)
		{
			craft_input_release(c->keys[CRAFT_KEY_FORWARD]);
			return CRAFT_JOB_GOES_ON;
		}
		craft_control_action(c, CRAFT_KEY_FORWARD, 0.05);
		return CRAFT_JOB_GOES_ON;
	}
	/* the block under its feet goes, and then it is looked again */
	if (job->sinks)
	{
		gdouble at[3] = { job->sink[0] + 0.5, job->sink[1] + 0.5, job->sink[2] + 0.5 };

		if (feet[1] <= job->sink[1])
		{
			craft_input_release(c->keys[CRAFT_KEY_ATTACK]);
			job->sinks = FALSE;
			job->lowered++;
			job->number[2] = 0.0;
			job->number[3] = 0.0;
			return CRAFT_JOB_GOES_ON;
		}
		job->number[3] = 1.0;
		if (!solid(c, job->sink[0], job->sink[1], job->sink[2]))
			return CRAFT_JOB_GOES_ON;
		/* (from the middle of it: with a foot over the edge it would hang on the
		 * next one, or step off) */
		if (hypot(at[0] - c->pos[0], at[2] - c->pos[2]) > 0.14)
		{
			craft_input_release(c->keys[CRAFT_KEY_ATTACK]);
			edges(c, at[0], at[2], &job->walk.knock, dt);
			return CRAFT_JOB_GOES_ON;
		}
		craft_control_look_at(c, at);
		if (ready_tool(c, job, lrg_voxel_world_get_voxel(c->world, job->sink[0], job->sink[1], job->sink[2])))
			return CRAFT_JOB_GOES_ON;
		craft_control_action(c, CRAFT_KEY_ATTACK, 0.15);
		if (c->has_target)
			job->number[2] = MAX(0.0, job->number[2] - dt * 0.8);
		return CRAFT_JOB_GOES_ON;
	}
	/* a step begun is finished: on the edge between two cells the way is another
	 * from each of them, and it went to and fro there for good */
	if (job->stepping > 0.0)
	{
		gdouble at[3] = { job->step_to[0] + 0.5, c->pos[1] + EYE, job->step_to[2] + 0.5 };

		job->stepping -= dt;
		if (hypot(at[0] - c->pos[0], at[2] - c->pos[2]) > 0.3)
		{
			craft_control_look_at(c, at);
			if (c->swim_fluid == 0 && on_the_brink(c, job->step_to))
				craft_control_action(c, CRAFT_KEY_SNEAK, 0.15);
			craft_control_action(c, CRAFT_KEY_FORWARD, 0.05);
			if (job->step_to[1] > feet[1] || c->swim_fluid != 0)
				craft_control_action(c, CRAFT_KEY_JUMP, 0.05);
			return CRAFT_JOB_GOES_ON;
		}
		job->stepping = 0.0;
	}
	/* 1. which way: along the longer side; right over or under it, round in a spiral */
	if (MAX(ABS(dx), ABS(dz)) >= 2)
	{
		if (ABS(dx) >= ABS(dz))
			go[0] = (dx > 0) ? 1 : -1;
		else
			go[1] = (dz > 0) ? 1 : -1;
	}
	else
	{
		static const gint round[4][2] = { { 1, 0 }, { 0, 1 }, { -1, 0 }, { 0, -1 } };

		go[0] = round[(guint)feet[1] & 3u][0];
		go[1] = round[(guint)feet[1] & 3u][1];
	}
	step = (dy < 0) ? -1 : (dy > 1) ? 1 : 0;
	/* (round what somebody set up: a step to the side, that of the goal first) */
	if (step_keeps(c, feet, go, step))
	{
		gint side = (go[0] != 0) ? ((dz < 0) ? -1 : 1) : ((dx < 0) ? -1 : 1);
		gint first[2] = { go[1] != 0 ? side : 0, go[0] != 0 ? side : 0 };
		gint other[2] = { -first[0], -first[1] };

		if (!step_keeps(c, feet, first, step))
			memcpy(go, first, sizeof(go));
		else if (!step_keeps(c, feet, other, step))
			memcpy(go, other, sizeof(go));
		else
		{
			job->why = g_strdup_printf("what is set up here is in the way at %d %d %d", feet[0] + go[0], feet[1], feet[2] + go[1]);
			return CRAFT_JOB_FAILED;
		}
	}
	/* 2. what has to go for a body to take that step, from the top */
#define TODO(X, Y, Z) G_STMT_START { todo[n][0] = (X); todo[n][1] = (Y); todo[n][2] = (Z); n++; } G_STMT_END
	if (step > 0)
		TODO(feet[0], feet[1] + 2, feet[2]);
	if (step > 0)
		TODO(feet[0] + go[0], feet[1] + 2, feet[2] + go[1]);
	TODO(feet[0] + go[0], feet[1] + 1, feet[2] + go[1]);
	if (step <= 0)
		TODO(feet[0] + go[0], feet[1], feet[2] + go[1]);
	if (step < 0)
		TODO(feet[0] + go[0], feet[1] - 1, feet[2] + go[1]);
#undef TODO
	for (i = 0; i < n; i++)
	{
		guint16 id = lrg_voxel_world_get_voxel(c->world, todo[i][0], todo[i][1], todo[i][2]);

		if (id != LRG_VOXEL_AIR && lrg_voxel_block_registry_is_fluid(c->registry, id) &&
		    /* (up and out one goes through water as well, 0.97: a trickle from
		     * above kept a miner in the hole for good) */
		    !(g_strcmp0(job->name, "surface") == 0 && g_strcmp0(lrg_voxel_block_registry_get_name(c->registry, id), "water") == 0))
		{
			job->why = g_strdup_printf("%s is in the way at %d %d %d", lrg_voxel_block_registry_get_name(c->registry, id), todo[i][0], todo[i][1], todo[i][2]);
			return CRAFT_JOB_FAILED;
		}
	}
	for (i = 0; i < n; i++)
		if (solid(c, todo[i][0], todo[i][1], todo[i][2]))
		{
			gdouble at[3] = { todo[i][0] + 0.5, todo[i][1] + 0.5, todo[i][2] + 0.5 };

			craft_control_look_at(c, at);
			if (ready_tool(c, job, lrg_voxel_world_get_voxel(c->world, todo[i][0], todo[i][1], todo[i][2])))
				return CRAFT_JOB_GOES_ON;
			craft_control_action(c, CRAFT_KEY_ATTACK, 0.15);
			/* (what is hard takes its time) */
			if (c->has_target)
				job->number[2] = MAX(0.0, job->number[2] - dt * 0.8);
			job->number[3] = 1.0;
			return CRAFT_JOB_GOES_ON;
		}
	/* 3. the step itself */
	if (job->number[3] > 0.0)
	{
		craft_input_release(c->keys[CRAFT_KEY_ATTACK]);
		job->number[3] = 0.0;
		job->number[2] = 0.0;
	}
	{
		gdouble at[3] = { feet[0] + go[0] + 0.5, c->pos[1] + EYE, feet[2] + go[1] + 0.5 };

		if (drops_off(c, feet[0] + go[0], feet[1], feet[2] + go[1]))
		{
			/* (down through what it stands on, a block at a time, until the edge is
			 * low enough to step off) */
			if (job->lowered < 16 && g_strcmp0(job->name, "surface") != 0 && craft_control_may_sink(c, job->sink))
			{
				job->sinks = TRUE;
				return CRAFT_JOB_GOES_ON;
			}
			job->why = g_strdup_printf("there is a drop at %d %d %d", feet[0] + go[0], feet[1], feet[2] + go[1]);
			return CRAFT_JOB_FAILED;
		}
		job->step_to[0] = feet[0] + go[0];
		job->step_to[1] = feet[1] + step;
		job->step_to[2] = feet[2] + go[1];
		job->stepping = 1.2;
		craft_control_look_at(c, at);
		/* (crouched it takes three times as long) */
		if (c->swim_fluid == 0 && on_the_brink(c, job->step_to))
		{
			job->stepping = 2.5;
			craft_control_action(c, CRAFT_KEY_SNEAK, 0.15);
		}
		craft_control_action(c, CRAFT_KEY_FORWARD, 0.1);
		if (step > 0 || c->swim_fluid != 0)
			craft_control_action(c, CRAFT_KEY_JUMP, 0.1);
	}
	return CRAFT_JOB_GOES_ON;
}

/**
 * craft_control_step_walk: (skip)
 * @self: the control surface
 * @job: a walk
 * @dt: seconds since the last frame
 *
 * phase 0 walks; where no way leads on and it may dig (0.97), 1 digs one
 * towards the goal for a few blocks, and then it is walked again: a canyon
 * with walls all round held one for days who only walked.
 *
 * Returns: whether it goes on, is there or cannot get there
 */
CraftJobState
craft_control_step_walk(
	CraftControl *self,
	CraftJob     *job,
	gdouble       dt
){
	CraftClient *c = self->client;
	CraftJobState s;

	/* after somebody who moves */
	if (job->entity != 0)
	{
		const CraftClientEntity *e = g_hash_table_lookup(c->entities, GUINT_TO_POINTER(job->entity));

		if (e == NULL)
		{
			job->why = g_strdup("it is gone");
			return CRAFT_JOB_FAILED;
		}
		if (away(e->pos, job->walk.goal) > 1.5)
			craft_control_walk_to(&job->walk, e->pos[0], e->pos[1], e->pos[2], job->walk.within);
	}
	if (job->phase == 0)
	{
		s = craft_control_walk(self, &job->walk, dt, &job->why);
		if (s != CRAFT_JOB_FAILED || !job->any || c->dead || job->why == NULL || !g_str_has_prefix(job->why, "no way there"))
			return s;
		if (++job->tries > 24)
			return s;
		g_clear_pointer(&job->why, g_free);
		job->phase = 1;
		job->number[0] = c->pos[0];
		job->number[1] = c->pos[2];
		job->number[2] = 0.0;
		job->number[3] = 0.0;
		job->stepping = 0.0;
	}
	job->cell[0] = (gint)floor(job->walk.goal[0]);
	job->cell[1] = (gint)floor(job->walk.goal[1]);
	job->cell[2] = (gint)floor(job->walk.goal[2]);
	/* (there, by the way it dug: that is no nearer to the middle than this,
	 * however near was asked) */
	if (hypot(job->walk.goal[0] - c->pos[0], job->walk.goal[2] - c->pos[2]) <= MAX(job->walk.within, 0.45) &&
	    (job->walk.level || fabs(job->walk.goal[1] - c->pos[1]) <= MAX(job->walk.within, 1.6)))
	{
		craft_input_release(c->keys[CRAFT_KEY_ATTACK]);
		return CRAFT_JOB_DONE;
	}
	s = tunnel(self, job, dt);
	{
		gdouble went = hypot(c->pos[0] - job->number[0], c->pos[2] - job->number[1]);

		if (s == CRAFT_JOB_GOES_ON && (went < 6.0 || job->stepping > 0.0 || !c->on_ground))
			return CRAFT_JOB_GOES_ON;
		craft_input_release(c->keys[CRAFT_KEY_ATTACK]);
		/* (it came out at a drop, or to water: from there one may walk again, but
		 * not when it got nowhere) */
		if (s == CRAFT_JOB_FAILED && went < 1.5)
			return s;
	}
	g_clear_pointer(&job->why, g_free);
	job->phase = 0;
	{
		/* (whether its height matters is cleared with the way) */
		gboolean level = job->walk.level;

		craft_control_walk_to(&job->walk, job->walk.goal[0], job->walk.goal[1], job->walk.goal[2], job->walk.within);
		job->walk.level = level;
	}
	return CRAFT_JOB_GOES_ON;
}

/* whether nothing but a tree is over a cell */
static gboolean
under_the_sky(
	CraftClient *c,
	gint         x,
	gint         y,
	gint         z
){
	gint k;

	for (k = y + 2; k <= MIN(c->max_y, y + 96); k++)
		if (solid(c, x, k, z))
		{
			const gchar *name = lrg_voxel_block_registry_get_name(c->registry, lrg_voxel_world_get_voxel(c->world, x, k, z));

			if (name == NULL || (!g_str_has_suffix(name, "_leaves") && !g_str_has_suffix(name, "_log")))
				return FALSE;
		}
	return TRUE;
}

/* whether one can walk away from a cell under the open sky: neither only about in
 * a pit, nor back down (0.97: the way up it had dug itself was counted, so it
 * took a slot at the foot of a cliff for the open country, and was stuck in it
 * for two days) */
static gboolean
leads_out(
	CraftClient *c,
	const gint  *feet
){
	static const gint side[4][2] = { { 1, 0 }, { 0, 1 }, { -1, 0 }, { 0, -1 } };
	static const gint rise[5] = { 1, 0, -1, -2, -3 };
	gint been[48][3];
	guint n = 1;
	guint i;
	guint j;

	memcpy(been[0], feet, sizeof been[0]);
	for (i = 0; i < n; i++)
		for (j = 0; j < G_N_ELEMENTS(side); j++)
		{
			guint k;

			for (k = 0; k < G_N_ELEMENTS(rise); k++)
			{
				gint x = been[i][0] + side[j][0];
				gint y = been[i][1] + rise[k];
				gint z = been[i][2] + side[j][1];
				guint had = 0;

				if (solid(c, x, y, z) || solid(c, x, y + 1, z) || !solid(c, x, y - 1, z) ||
				    (rise[k] > 0 && solid(c, been[i][0], been[i][1] + 2, been[i][2])) ||
				    (rise[k] < 0 && solid(c, x, been[i][1] + 1, z)))
					continue;
				while (had < n && (been[had][0] != x || been[had][1] != y || been[had][2] != z))
					had++;
				if (had == n && under_the_sky(c, x, y, z))
				{
					been[n][0] = x;
					been[n][1] = y;
					been[n][2] = z;
					if (++n == G_N_ELEMENTS(been))
						return TRUE;
				}
				break;
			}
		}
	return FALSE;
}

/* whether a pickaxe is carried */
static gboolean
has_pickaxe(
	CraftClient *c
){
	guint i;

	for (i = 0; i < CRAFT_CLIENT_INV_SLOTS; i++)
	{
		const CraftItemDef *def = craft_item_stack_is_empty(&c->inv[i]) ? NULL : craft_item_registry_get(c->items, c->inv[i].item);

		if (def != NULL && def->tool == CRAFT_TOOL_PICKAXE)
			return TRUE;
	}
	return FALSE;
}

/* sand and gravel: one block less below, and what lay on it comes down */
static gboolean
falls(
	CraftClient *c,
	guint16      id
){
	const gchar *name = (id != LRG_VOXEL_AIR) ? lrg_voxel_block_registry_get_name(c->registry, id) : NULL;

	return name != NULL && (g_str_has_suffix(name, "sand") || g_str_has_suffix(name, "gravel"));
}

/**
 * craft_control_dry_above: (skip)
 * @c: a client in a world
 * @x: block X
 * @y: the feet's block Y
 * @z: block Z
 *
 * Whether nothing falls or flows down on who digs straight up from here.  One
 * came up under a river (0.99): its gravel filled the shaft again as fast as it
 * was dug, and then came the water.
 *
 * Returns: %TRUE when there is neither, up to the sky
 */
gboolean
craft_control_dry_above(
	CraftClient *c,
	gint         x,
	gint         y,
	gint         z
){
	gint h;

	for (h = y + 2; h <= MIN(c->max_y, y + 96); h++)
	{
		guint16 id = lrg_voxel_world_get_voxel(c->world, x, h, z);

		if (id != LRG_VOXEL_AIR && (lrg_voxel_block_registry_is_fluid(c->registry, id) || falls(c, id)))
			return FALSE;
	}
	return TRUE;
}

/*
 * aside:
 *
 * From under a river or loose ground to where one can dig straight up: the
 * nearest such column along the four ways, as the cell a level tunnel leads to.
 *
 * Returns: whether there is one within some twenty blocks
 */
static gboolean
aside(
	CraftClient *c,
	CraftJob    *job,
	const gint   feet[3]
){
	static const gint side[4][2] = { { 1, 0 }, { 0, 1 }, { -1, 0 }, { 0, -1 } };
	gint k;
	guint i;

	for (k = 1; k <= 20; k++)
		for (i = 0; i < 4; i++)
		{
			/* (a way that ended at a drop or at water is not tried again) */
			if ((job->sides & (1u << i)) != 0 || !craft_control_dry_above(c, feet[0] + side[i][0] * k, feet[1], feet[2] + side[i][1] * k))
				continue;
			job->count = i;
			/* (no nearer than two, or it would be a stair on the spot) */
			job->cell[0] = feet[0] + side[i][0] * MAX(k, 2);
			job->cell[1] = feet[1];
			job->cell[2] = feet[2] + side[i][1] * MAX(k, 2);
			return TRUE;
		}
	return FALSE;
}

/**
 * craft_control_best_stair: (skip)
 * @c: a client in a world
 *
 * Which way a stair up is out soonest: the blocks it has to break until
 * nothing is overhead, and its steps.  It always began to the east, and in a
 * hillside that was as often as not into the mountain, with a hundred blocks
 * to break and the open air ten the other way (0.98).
 *
 * Returns: 0 east, 1 south, 2 west, 3 north, as step_surface() counts them
 */
guint
craft_control_best_stair(
	CraftClient *c
){
	static const gint side[4][2] = { { 1, 0 }, { 0, 1 }, { -1, 0 }, { 0, -1 } };
	gint x = (gint)floor(c->pos[0]);
	gint y = (gint)floor(c->pos[1] + 0.05);
	gint z = (gint)floor(c->pos[2]);
	guint best = 0;
	guint least = G_MAXUINT;
	guint i;

	for (i = 0; i < 4; i++)
	{
		guint cost = 0;
		gint k;

		for (k = 1; k <= 64; k++)
		{
			gint px = x + side[i][0] * k;
			gint pz = z + side[i][1] * k;
			gint h;

			/* (each step takes the block to stand in and the two over it; what
			 * flows in from the side stops it) */
			for (h = 0; h < 3; h++)
			{
				guint16 id = lrg_voxel_world_get_voxel(c->world, px, y + k + h, pz);

				if (lrg_voxel_block_registry_is_fluid(c->registry, id))
					cost += 60;
				else if (falls(c, id))
					cost += 12;
				else if (solid(c, px, y + k + h, pz))
					cost += 3;
			}
			cost++;
			for (h = MIN(c->max_y, y + k + 96); h > y + k + 2 && !solid(c, px, h, pz); h--)
				;
			if (h <= y + k + 2)
				break;
		}
		if (cost < least)
		{
			least = cost;
			best = i;
		}
	}
	return best;
}

/* the rubble carried that a pillar can be made of; NULL: none */
static const CraftItemDef *
pillar_of(
	CraftClient *c
){
	static const gchar *const kinds[] = { "cobblestone", "dirt", "granite", "marble", "limestone", "sandstone", "basalt" };
	guint k;
	guint i;

	for (k = 0; k < G_N_ELEMENTS(kinds); k++)
	{
		guint16 item = craft_item_registry_lookup(c->items, kinds[k]);

		for (i = 0; item != CRAFT_ITEM_NONE && i < CRAFT_INVENTORY_PLAYER_SIZE; i++)
			if (!craft_item_stack_is_empty(&c->inv[i]) && c->inv[i].item == item)
				return craft_item_registry_get(c->items, item);
	}
	return NULL;
}

/**
 * craft_control_hemmed: (skip)
 * @c: a client in a world
 *
 * Whether what is set up here shuts the player in on all four sides (0.119).
 * No way is dug through a machine or its pipes, so the only one out is over
 * them.  One built its chemical works about the dip it stood in, and was there
 * until the end.
 *
 * Returns: whether it does
 */
gboolean
craft_control_hemmed(
	CraftClient *c
){
	static const gint side[4][2] = { { 1, 0 }, { 0, 1 }, { -1, 0 }, { 0, -1 } };
	gint x = (gint)floor(c->pos[0]);
	gint y = (gint)floor(c->pos[1] + 0.05);
	gint z = (gint)floor(c->pos[2]);
	gint k;

	for (k = 0; k < 4; k++)
		if (!craft_control_keeps(c, lrg_voxel_world_get_voxel(c->world, x + side[k][0], y, z + side[k][1])) &&
		    !craft_control_keeps(c, lrg_voxel_world_get_voxel(c->world, x + side[k][0], y + 1, z + side[k][1])))
			return FALSE;
	return TRUE;
}

/**
 * craft_control_pillars: (skip)
 * @c: a client in a world
 *
 * Whether the way up from here is a pillar: the block overhead goes, and one
 * from the bag comes under the feet.  By hand every block takes seconds, and a
 * stair has three to a step: one who climbed forty blocks like that starved on
 * the way (0.98).  Not into what flows or falls, and not in the open, where
 * there would be nothing to step off onto.
 *
 * Returns: whether it is
 */
gboolean
craft_control_pillars(
	CraftClient *c
){
	static const gint side[4][2] = { { 1, 0 }, { 0, 1 }, { -1, 0 }, { 0, -1 } };
	gint x = (gint)floor(c->pos[0]);
	gint y = (gint)floor(c->pos[1] + 0.05);
	gint z = (gint)floor(c->pos[2]);
	gboolean hemmed = craft_control_hemmed(c);
	gboolean walled = hemmed || solid(c, x, y + 2, z) || solid(c, x, y + 3, z);
	gint k;

	/* (between its own machines with a pickaxe too, but not up through one) */
	if (hemmed && craft_control_keeps(c, lrg_voxel_world_get_voxel(c->world, x, y + 2, z)))
		return FALSE;
	if ((has_pickaxe(c) && !hemmed) || pillar_of(c) == NULL || c->swim_fluid != 0 || !solid(c, x, y - 1, z))
		return FALSE;
	if (!craft_control_dry_above(c, x, y, z))
		return FALSE;
	for (k = 2; k <= 3; k++)
	{
		guint16 id = lrg_voxel_world_get_voxel(c->world, x, y + k, z);

		if (id != LRG_VOXEL_AIR && strcmp(lrg_voxel_block_registry_get_name(c->registry, id), "bedrock") == 0)
			return FALSE;
	}
	for (k = 0; k < 4; k++)
		walled |= solid(c, x + side[k][0], y + 1, z + side[k][1]);
	return walled;
}

/**
 * craft_control_opens: (skip)
 * @c: a client in a world
 * @x: the block's cell
 * @y: its height
 * @z: and z
 *
 * Whether the use key works that block (a furnace, a bench, a door) rather
 * than putting what is in the hand against it: then one crouches for that.
 *
 * Returns: whether it does
 */
gboolean
craft_control_opens(
	CraftClient *c,
	gint         x,
	gint         y,
	gint         z
){
	guint16 id = lrg_voxel_world_get_voxel(c->world, x, y, z);

	return c->usable != NULL && g_hash_table_contains(c->usable, GUINT_TO_POINTER((guint)craft_parts_whole(c->parts, id)));
}

/*
 * pillar:
 *
 * One frame of that: into the middle of the cell, the block overhead away, a
 * jump, and at the top of it one is put under the feet.
 */
static CraftJobState
pillar(
	CraftControl *self,
	CraftJob     *job,
	gdouble       dt
){
	CraftClient *c = self->client;
	const CraftItemDef *of = pillar_of(c);
	gint feet[3] = { (gint)floor(c->pos[0]), (gint)floor(c->pos[1] + 0.05), (gint)floor(c->pos[2]) };
	gdouble at[3] = { feet[0] + 0.5, 0.0, feet[2] + 0.5 };

	(void)self;
	/* in the air: down at what it stood on, and the block onto it once the feet
	 * are over the cell it goes into */
	if (job->phase == 1)
	{
		job->timer += dt;
		at[1] = job->step_to[1] - 0.01;
		craft_control_look_at(c, at);
		if (c->pos[1] > job->step_to[1] + 1.02 && job->number[1] <= 0.0)
		{
			craft_control_action(c, CRAFT_KEY_USE, 0.0);
			job->number[1] = 0.15;
		}
		job->number[1] -= dt;
		if (job->timer > 0.3 && c->on_ground)
			job->phase = 0;
		return CRAFT_JOB_GOES_ON;
	}
	if (!c->on_ground)
		return CRAFT_JOB_GOES_ON;
	/* the middle, or the block overhead is not the only one in the way */
	if (hypot(at[0] - c->pos[0], at[2] - c->pos[2]) > 0.18 && job->number[2] < 1.5)
	{
		job->number[2] += dt;
		at[1] = c->pos[1] + EYE;
		craft_control_look_at(c, at);
		craft_control_action(c, CRAFT_KEY_FORWARD, 0.02);
		return CRAFT_JOB_GOES_ON;
	}
	if (solid(c, feet[0], feet[1] + 2, feet[2]))
	{
		at[1] = feet[1] + 2.5;
		craft_control_look_at(c, at);
		craft_control_action(c, CRAFT_KEY_ATTACK, 0.15);
		return CRAFT_JOB_GOES_ON;
	}
	craft_input_release(c->keys[CRAFT_KEY_ATTACK]);
	if (craft_client_held(c) != of)
	{
		fetches(c, job, of->name);
		return CRAFT_JOB_GOES_ON;
	}
	/* (off its own furnace or bench: crouched, or the key opens that instead of
	 * putting the block on it.  It hopped on its furnace for twelve minutes with
	 * the bag full of cobblestone, 0.106) */
	if (craft_control_opens(c, feet[0], feet[1] - 1, feet[2]))
		craft_control_action(c, CRAFT_KEY_SNEAK, 1.2);
	job->step_to[1] = feet[1];
	job->phase = 1;
	job->timer = 0.0;
	job->number[1] = 0.0;
	job->number[2] = 0.0;
	at[1] = feet[1] - 0.01;
	craft_control_look_at(c, at);
	craft_control_action(c, CRAFT_KEY_JUMP, 0.05);
	return CRAFT_JOB_GOES_ON;
}

/*
 * step_surface:
 *
 * Up a stair of one's own to where nothing is overhead and one can walk
 * away: out of a mine, and out of an open pit.  By hand it is a pillar.
 */
static CraftJobState
step_surface(
	CraftControl *self,
	CraftJob     *job,
	gdouble       dt
){
	CraftClient *c = self->client;
	gint feet[3] = { (gint)floor(c->pos[0]), (gint)floor(c->pos[1] + 0.05), (gint)floor(c->pos[2]) };
	gint y;

	if (c->dead)
	{
		job->why = g_strdup("the player died");
		return CRAFT_JOB_FAILED;
	}
	/* (by hand it is ten times as slow: whoever climbs may have the wood for
	 * another, and is told rather than left to scratch) */
	if (job->tooled && c->on_ground && !has_pickaxe(c))
	{
		craft_input_release(c->keys[CRAFT_KEY_ATTACK]);
		job->why = g_strdup("the last pickaxe is worn out: make another, or call it again to go on by hand");
		return CRAFT_JOB_FAILED;
	}
	/* how far up the last block over the head is */
	for (y = MIN(c->max_y, feet[1] + 96); y > feet[1] + 1 && !solid(c, feet[0], y, feet[2]); y--)
		;
	/* (a canyon walled all round is under the sky too: `rise` goes up its side) */
	if (y <= feet[1] + 1 && c->on_ground && leads_out(c, feet) && c->pos[1] >= job->number[0])
		return CRAFT_JOB_DONE;
	if (job->phase == 1 || (job->then == NULL && !job->then_failed && job->stepping <= 0.0 && craft_control_pillars(c)))
		return pillar(self, job, dt);
	/* by hand, and under a river or loose gravel: out from under it first (0.99) */
	if (!has_pickaxe(c) && pillar_of(c) != NULL && c->swim_fluid == 0 && job->sides != 15u && y > feet[1] + 1 &&
	    !craft_control_dry_above(c, feet[0], feet[1], feet[2]) && aside(c, job, feet))
	{
		CraftJobState s = tunnel(self, job, dt);

		if (s != CRAFT_JOB_FAILED)
			return s;
		g_clear_pointer(&job->why, g_free);
		craft_input_release(c->keys[CRAFT_KEY_ATTACK]);
		job->sides |= 1u << job->count;
		job->number[2] = 0.0;
		job->number[3] = 0.0;
		job->stepping = 0.0;
		return CRAFT_JOB_GOES_ON;
	}
	/* a stair rises as far as it goes: along the way it began, and another way
	 * where that ends at a cliff, or in something that does not break */
	{
		static const gint side[4][2] = { { 1, 0 }, { 0, 1 }, { -1, 0 }, { 0, -1 } };
		CraftJobState s;

		job->cell[0] = feet[0] + side[job->tries & 3u][0] * 48;
		job->cell[1] = feet[1] + 48;
		job->cell[2] = feet[2] + side[job->tries & 3u][1] * 48;
		s = tunnel(self, job, dt);
		if (s == CRAFT_JOB_FAILED && job->tries < 14)
		{
			g_clear_pointer(&job->why, g_free);
			craft_input_release(c->keys[CRAFT_KEY_ATTACK]);
			job->tries++;
			job->number[2] = 0.0;
			job->number[3] = 0.0;
			job->stepping = 0.0;
			return CRAFT_JOB_GOES_ON;
		}
		return s;
	}
}

static void
on_surface(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;

	WORLD_OR_LEAVE;
	/* (from the bottom of the world with a stone pickaxe, or a few steps by hand) */
	{
		/* (0.128) unless told, as long as the depth takes, at four seconds and a
		 * half a block through deepslate: from a hundred below it was cut off
		 * halfway up, walked down again and began anew, twice */
		gdouble deep = MAX(0.0, 64.0 - self->client->pos[1]);
		CraftJob *job = craft_control_begin(self, "surface", call, step_surface,
		                                    CLAMP(lrg_command_call_get_double(call, "seconds", CLAMP(60.0 + 4.5 * deep, 240.0, 900.0)), 5.0, 900.0));

		if (job != NULL)
		{
			job->tooled = has_pickaxe(self->client);
			job->tries = craft_control_best_stair(self->client);
		}
		if (job != NULL && lrg_command_call_has_param(call, "rise"))
			job->number[0] = self->client->pos[1] + CLAMP(lrg_command_call_get_double(call, "rise", 0.0), 0.0, 96.0);
		else if (job != NULL)
			job->number[0] = -G_MAXDOUBLE;
	}
}

/**
 * craft_control_only_rubble: (skip)
 * @line: what the server said
 * @wanted: (nullable): what is being got
 *
 * Whether it speaks of no room for nothing but earth and stone, and ore or wood
 * is what one is after (0.134).  In a small bag every digging for tin broke off
 * over the first stone that lay there, and something useful was thrown away to
 * make room for it.
 *
 * Returns: whether that may lie
 */
gboolean
craft_control_only_rubble(
	const gchar *line,
	const gchar *wanted
){
	static const gchar *const kinds[] = { "cobblestone", "stone", "dirt", "gravel", "sand", "red_sand", "sandstone", "limestone", "basalt", "granite", "marble",
	                                      "deepslate", "clay", "mud", "magma", "moss_block", NULL };
	g_autoptr(GString) said = NULL;
	g_auto(GStrv) names = NULL;
	const gchar *open;
	const gchar *shut;
	guint i;
	guint k;

	if (line == NULL || wanted == NULL || !g_str_has_prefix(line, "No room for: ") || (strstr(wanted, "_ore") == NULL && strstr(wanted, "_log") == NULL && strstr(wanted, "raw_") == NULL))
		return FALSE;
	/* (without the sizes first: there are commas in those as well) */
	said = g_string_new(line + strlen("No room for: "));
	while ((open = strstr(said->str, " (")) != NULL && (shut = strchr(open, ')')) != NULL)
		g_string_erase(said, open - said->str, shut - open + 1);
	names = g_strsplit(said->str, ", ", -1);
	for (i = 0; names[i] != NULL; i++)
	{
		for (k = 0; kinds[k] != NULL; k++)
		{
			g_autofree gchar *label = craft_recipe_humanize(kinds[k]);

			if (g_ascii_strcasecmp(names[i], label) == 0)
				break;
		}
		if (kinds[k] == NULL)
			return FALSE;
	}
	return i > 0;
}

/* whether the server said since the job began that what lies here does not fit */
static gboolean
no_room(
	CraftControl *self,
	CraftJob     *job
){
	guint i;

	for (i = self->said->len; i > 0 && self->said_n - (self->said->len - i) > job->said_from; i--)
		if (g_str_has_prefix(g_ptr_array_index(self->said, i - 1), "No room for:") &&
		    !craft_control_only_rubble(g_ptr_array_index(self->said, i - 1), job->what))
			return TRUE;
	return FALSE;
}

/*
 * left_lying:
 *
 * What a dig brought down and did not get: the nearest thing lying within a
 * few blocks that is worth a detour, 0 for none.  The one it went after last
 * is not tried twice.
 */
static guint
left_lying(
	CraftClient *c,
	CraftJob    *job
){
	static const gchar *const plenty[] = { "cobblestone", "dirt", "gravel", "sand", "stone", NULL };
	GHashTableIter it;
	gpointer v;
	gdouble best = 4.5;
	guint found = 0;

	g_hash_table_iter_init(&it, c->entities);
	while (g_hash_table_iter_next(&it, NULL, &v))
	{
		const CraftClientEntity *e = v;
		gdouble d;

		if (g_strcmp0(e->kind, "item") != 0 || e->item == 0 || e->id == job->entity ||
		    g_strv_contains(plenty, craft_item_registry_get(c->items, e->item)->name))
			continue;
		d = sqrt((e->pos[0] - c->pos[0]) * (e->pos[0] - c->pos[0]) + (e->pos[1] - c->pos[1]) * (e->pos[1] - c->pos[1]) +
		         (e->pos[2] - c->pos[2]) * (e->pos[2] - c->pos[2]));
		if (d < best)
		{
			best = d;
			found = e->id;
		}
	}
	return found;
}

static gboolean is_lava (CraftClient *c, gint x, gint y, gint z);

/* over_lava: under this cell is lava, right away or down a hole */
static gboolean
over_lava(
	CraftClient *c,
	const gint  *cell
){
	gint i;

	for (i = 1; i <= 6; i++)
	{
		if (is_lava(c, cell[0], cell[1] - i, cell[2]))
			return TRUE;
		if (lrg_voxel_world_get_voxel(c->world, cell[0], cell[1] - i, cell[2]) != LRG_VOXEL_AIR)
			return FALSE;
	}
	return FALSE;
}

/* whether one stands on this very cell */
static gboolean
stands_on(
	CraftClient *c,
	const gint  *cell
){
	return (gint)floor(c->pos[0]) == cell[0] && (gint)floor(c->pos[2]) == cell[2] && c->pos[1] > cell[1] && c->pos[1] < cell[1] + 1.6;
}

/*
 * off_it:
 *
 * Off the cell one is about to dig, when lava is under it: to a block beside
 * it that bears one, and is not over a hole itself.
 *
 * Returns: whether there is one to go to
 */
static gboolean
off_it(
	CraftClient *c,
	CraftJob    *job
){
	static const gint next[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
	guint i;

	for (i = 0; i < 4; i++)
	{
		gint x = job->cell[0] + next[i][0];
		gint z = job->cell[2] + next[i][1];

		if (lrg_voxel_block_registry_is_collidable(c->registry, lrg_voxel_world_get_voxel(c->world, x, job->cell[1], z)) &&
		    lrg_voxel_world_get_voxel(c->world, x, job->cell[1] + 1, z) == LRG_VOXEL_AIR &&
		    lrg_voxel_world_get_voxel(c->world, x, job->cell[1] + 2, z) == LRG_VOXEL_AIR)
		{
			craft_control_walk_to(&job->walk, x + 0.5, job->cell[1] + 1, z + 0.5, 0.25);
			return TRUE;
		}
	}
	return FALSE;
}

/* whether anything carried, or the bare hand, breaks a block of @id so that it
 * is no work of minutes */
static gboolean
breaks(
	CraftClient *c,
	guint16      id
){
	guint i;

	if (c->materials == NULL || craft_material_table_harvests(c->materials, id, NULL))
		return TRUE;
	for (i = 0; i < CRAFT_CLIENT_INV_SLOTS; i++)
		if (!craft_item_stack_is_empty(&c->inv[i]) &&
		    craft_material_table_harvests(c->materials, id, craft_item_registry_get(c->items, c->inv[i].item)))
			return TRUE;
	return FALSE;
}

/*
 * round_it:
 *
 * What stands before the block to dig does not break (0.99: the steel leg of a
 * derrick, before the seep beside it): on to the next place next to it, on its
 * level or a step up, that has room for a body.
 *
 * Returns: whether there is one left
 */
static gboolean
round_it(
	CraftClient *c,
	CraftJob    *job
){
	static const gint next[8][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 }, { 1, 1 }, { 1, -1 }, { -1, 1 }, { -1, -1 } };

	while (job->sides < 16)
	{
		gint x = job->cell[0] + next[job->sides & 7u][0];
		gint y = job->cell[1] + ((job->sides < 8) ? 1 : 0);
		gint z = job->cell[2] + next[job->sides & 7u][1];

		job->sides++;
		if (solid(c, x, y, z) || solid(c, x, y + 1, z) || !solid(c, x, y - 1, z) ||
		    lrg_voxel_block_registry_is_fluid(c->registry, lrg_voxel_world_get_voxel(c->world, x, y, z)))
			continue;
		craft_control_walk_to(&job->walk, x + 0.5, y, z + 0.5, 0.4);
		job->closer = TRUE;
		job->phase = 1;
		job->tries = 0;
		job->timer = 0.0;
		return TRUE;
	}
	return FALSE;
}

/* as much of one vein as a dig takes beyond what was asked for */
#define VEIN_MOST (16u)

/*
 * step_dig:
 *
 * phase 0 picks the next one, 1 walks to it, 2 aims, 3 digs, 4 picks up what
 * fell; 5 digs a way to one no path leads to, 6 to what fell where none does;
 * 7 steps off a block that has lava under it (0.97: it dug itself into a pool).
 */
static CraftJobState
step_dig(
	CraftControl *self,
	CraftJob     *job,
	gdouble       dt
){
	CraftClient *c = self->client;
	gdouble at[3];

	if (c->dead)
	{
		job->why = g_strdup("the player died");
		return CRAFT_JOB_FAILED;
	}
	switch (job->phase)
	{
	case 0:
		json_object_set_int_member(job->extra, "dug", job->done);
		if (job->done > 0 && no_room(self, job))
		{
			job->why = g_strdup("it lies at the feet: there is no room for it in the inventory");
			return CRAFT_JOB_FAILED;
		}
		if (job->done >= job->count)
		{
			gint more[3];

			/* the rest of the vein, while one stands before it (0.104): one ore was
			 * dug of eight, and minutes later the next was looked for */
			if (!job->vein || !job->any || job->done >= VEIN_MOST || !craft_control_nearest(self, job->what, 6, TRUE, more) ||
			    ABS(more[0] - job->cell[0]) > 2 || ABS(more[1] - job->cell[1]) > 2 || ABS(more[2] - job->cell[2]) > 2)
				return CRAFT_JOB_DONE;
		}
		/* (0.97) what lies open; only stone, earth and the like, which one knows
		 * to be under one's feet, is dug for as well.  Ore was seen through rock */
		if (job->any && !craft_control_nearest(self, job->what, 40, TRUE, job->cell) &&
		    (strstr(job->what, "_ore") != NULL || !craft_control_nearest(self, job->what, 32, FALSE, job->cell)))
		{
			job->why = g_strdup_printf("no %s in sight within 40 blocks", job->what);
			return (job->done > 0) ? CRAFT_JOB_DONE : CRAFT_JOB_FAILED;
		}
		job->block = lrg_voxel_world_get_voxel(c->world, job->cell[0], job->cell[1], job->cell[2]);
		if (job->block == LRG_VOXEL_AIR)
		{
			job->why = g_strdup("nothing is there");
			return CRAFT_JOB_FAILED;
		}
		craft_control_walk_to(&job->walk, job->cell[0] + 0.5, job->cell[1], job->cell[2] + 0.5, 1.0);
		/* (from the shore under a pond: a walk ends right over it, in the water) */
		if (job->straight && !in_arm(c, job->cell))
		{
			job->phase = 5;
			job->number[2] = 0.0;
			job->stepping = 0.0;
		}
		else
			job->phase = 1;
		job->tries = 0;
		job->timer = 0.0;
		return CRAFT_JOB_GOES_ON;
	case 7:
		{
			g_autofree gchar *why = NULL;

			if (craft_control_walk(self, &job->walk, dt, &why) == CRAFT_JOB_GOES_ON)
				return CRAFT_JOB_GOES_ON;
			if ((gint)floor(c->pos[0]) == job->cell[0] && (gint)floor(c->pos[2]) == job->cell[2])
			{
				job->why = g_strdup("lava is under it, and there is nothing beside it to stand on");
				return CRAFT_JOB_FAILED;
			}
			job->phase = 2;
			job->tries = 0;
			job->timer = 0.0;
			return CRAFT_JOB_GOES_ON;
		}
	case 1:
		if (!job->closer && in_arm(c, job->cell))
		{
			job->phase = 2;
			if (stands_on(c, job->cell) && over_lava(c, job->cell))
			{
				if (!off_it(c, job))
				{
					job->why = g_strdup("lava is under it, and there is nothing beside it to stand on");
					return CRAFT_JOB_FAILED;
				}
				job->phase = 7;
			}
			job->timer = 0.0;
			return CRAFT_JOB_GOES_ON;
		}
		{
			CraftJobState s = craft_control_walk(self, &job->walk, dt, &job->why);

			/* (no path in there: a way is dug) */
			if (s != CRAFT_JOB_GOES_ON && !c->dead)
			{
				g_clear_pointer(&job->why, g_free);
				job->phase = 5;
				job->closer = FALSE;
				job->number[2] = 0.0;
				job->stepping = 0.0;
			}
			return CRAFT_JOB_GOES_ON;
		}
	case 5:
		if (in_arm(c, job->cell))
		{
			craft_input_release(c->keys[CRAFT_KEY_ATTACK]);
			/* (by way of what is asked when one walked there) */
			job->phase = 1;
			job->timer = 0.0;
			return CRAFT_JOB_GOES_ON;
		}
		return tunnel(self, job, dt);
	case 2:
		/* turn until the crosshair is on it: a frame a place */
		if (job->timer > 0.0 && c->has_target && c->target.x == job->cell[0] && c->target.y == job->cell[1] && c->target.z == job->cell[2])
		{
			if (ready_tool(c, job, job->block))
				return CRAFT_JOB_GOES_ON;
			job->phase = 3;
			job->timer = 0.0;
			return CRAFT_JOB_GOES_ON;
		}
		if (job->tries >= AIM_POINTS)
		{
			if (job->tries < 100 && c->has_target && (craft_control_keeps(c, c->target.id) || (!breaks(c, c->target.id) && breaks(c, job->block))) &&
			    round_it(c, job))
				return CRAFT_JOB_GOES_ON;
			/* what is in front of it goes first, as a player would */
			if (job->tries < 100 && c->has_target && !craft_control_keeps(c, c->target.id) && in_arm(c, (gint[3]){ c->target.x, c->target.y, c->target.z }))
			{
				memcpy(job->wanted, job->cell, sizeof(job->wanted));
				job->cell[0] = c->target.x;
				job->cell[1] = c->target.y;
				job->cell[2] = c->target.z;
				job->block = c->target.id;
				job->tries = 100;
				job->number[0] = 1.0;    /* not the one that was wanted */
				job->phase = 3;
				job->timer = 0.0;
				return CRAFT_JOB_GOES_ON;
			}
			job->why = g_strdup_printf("cannot get the crosshair on it%s%s", c->has_target ? ": in the way is " : "",
			                           c->has_target ? lrg_voxel_block_registry_get_name(c->registry, c->target.id) : "");
			return CRAFT_JOB_FAILED;
		}
		aim_point(job->cell, job->tries++, at);
		craft_control_look_at(c, at);
		job->timer = 1.0;
		return CRAFT_JOB_GOES_ON;
	case 3:
		if (lrg_voxel_world_get_voxel(c->world, job->cell[0], job->cell[1], job->cell[2]) != job->block)
		{
			craft_input_release(c->keys[CRAFT_KEY_ATTACK]);
			if (job->number[0] > 0.0)
			{
				job->number[0] = 0.0;
				if (!job->any && ++job->number[1] < 12.0)
				{
					job->cell[0] = job->wanted[0];
					job->cell[1] = job->wanted[1];
					job->cell[2] = job->wanted[2];
					job->phase = 0;
					return CRAFT_JOB_GOES_ON;
				}
			}
			else
				job->done++;
			/* (what falls from over lava the game hands over: not to the hole) */
			if (over_lava(c, job->cell))
			{
				job->phase = 0;
				return job->any ? CRAFT_JOB_GOES_ON : CRAFT_JOB_DONE;
			}
			job->phase = 4;
			job->timer = 0.0;
			craft_control_walk_to(&job->walk, job->cell[0] + 0.5, job->cell[1], job->cell[2] + 0.5, 0.9);
			return CRAFT_JOB_GOES_ON;
		}
		job->timer += dt;
		if (job->timer > 25.0)
		{
			job->why = g_strdup_printf("%s does not break with %s", lrg_voxel_block_registry_get_name(c->registry, job->block),
			                           craft_client_held(c) != NULL ? craft_client_held(c)->name : "a bare hand");
			return CRAFT_JOB_FAILED;
		}
		/* (pushed, or slid off a ledge: the crosshair goes back onto it) */
		if (!c->has_target || c->target.x != job->cell[0] || c->target.y != job->cell[1] || c->target.z != job->cell[2])
		{
			aim_point(job->cell, job->tries++, at);
			craft_control_look_at(c, at);
		}
		craft_control_action(c, CRAFT_KEY_ATTACK, 0.15);
		return CRAFT_JOB_GOES_ON;
	case 6:
	{
		const CraftClientEntity *e = g_hash_table_lookup(c->entities, GUINT_TO_POINTER(job->entity));
		CraftJobState s = CRAFT_JOB_DONE;

		job->timer += dt;
		if (e != NULL && job->timer < 14.0)
		{
			job->cell[0] = (gint)floor(e->pos[0]);
			job->cell[1] = (gint)floor(e->pos[1] + 0.05);
			job->cell[2] = (gint)floor(e->pos[2]);
			s = tunnel(self, job, dt);
		}
		if (s == CRAFT_JOB_GOES_ON)
			return CRAFT_JOB_GOES_ON;
		g_clear_pointer(&job->why, g_free);
		craft_input_release(c->keys[CRAFT_KEY_ATTACK]);
		job->phase = 0;
		return job->any ? CRAFT_JOB_GOES_ON : CRAFT_JOB_DONE;
	}
	default:
		/* what fell is picked up by walking over it; not for long */
		job->timer += dt;
		{
			g_autofree gchar *why = NULL;

			if (job->timer < 0.35)
				return CRAFT_JOB_GOES_ON;
			if (job->timer > 2.5 || craft_control_walk(self, &job->walk, dt, &why) != CRAFT_JOB_GOES_ON)
			{
				guint left = left_lying(c, job);

				job->phase = 0;
				/* (it fell down the hole, or behind a corner: a player goes after it) */
				if (left != 0)
				{
					job->entity = left;
					job->number[2] = 0.0;
					job->number[3] = 0.0;
					job->stepping = 0.0;
					job->timer = 0.0;
					job->phase = 6;
					return CRAFT_JOB_GOES_ON;
				}
			}
			if (job->phase == 0 && !job->any)
				return CRAFT_JOB_DONE;
		}
		return CRAFT_JOB_GOES_ON;
	}
}

/* ── using, placing, fighting ────────────────────────────────────────── */

/*
 * next_side:
 *
 * On to the next free cell beside a block that something hides from where one
 * stands (0.97: a furnace stood before the research desk, and it was given up).
 *
 * Returns: whether there is one left
 */
static gboolean
next_side(
	CraftClient *c,
	CraftJob    *job
){
	static const gint next[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };

	while (job->sides < 4)
	{
		gint x = job->cell[0] + next[job->sides][0];
		gint z = job->cell[2] + next[job->sides][1];

		job->sides++;
		/* (not into the water or the lava beside it) */
		if (lrg_voxel_block_registry_is_fluid(c->registry, lrg_voxel_world_get_voxel(c->world, x, job->cell[1], z)))
			continue;
		if (lrg_voxel_block_registry_is_collidable(c->registry, lrg_voxel_world_get_voxel(c->world, x, job->cell[1], z)) ||
		    lrg_voxel_block_registry_is_collidable(c->registry, lrg_voxel_world_get_voxel(c->world, x, job->cell[1] + 1, z)))
			continue;
		craft_control_walk_to(&job->walk, x + 0.5, job->cell[1], z + 0.5, 0.4);
		job->closer = TRUE;
		job->tries = 0;
		job->timer = 0.0;
		return TRUE;
	}
	return FALSE;
}

/* the place on an entity to aim at */
static void
middle_of(
	const CraftClientEntity *e,
	gdouble                 *at
){
	gdouble half;
	gdouble height;

	craft_client_creature_size(e->kind, &half, &height);
	at[0] = e->pos[0];
	at[1] = e->pos[1] + MAX(height, 0.6) * 0.6;
	at[2] = e->pos[2];
}

/*
 * before_fitting:
 *
 * Where to stand to get at a camper's fitting that cannot be seen from here:
 * two blocks before it, on whichever side is open.  Its door stands over the
 * ground, back in its frame, and shows only from in front.
 */
static void
before_fitting(
	CraftClient *c,
	CraftJob    *job,
	gdouble     *at
){
	static const gint sides[4][2] = { { 2, 0 }, { -2, 0 }, { 0, 2 }, { 0, -2 } };
	gdouble best = G_MAXDOUBLE;
	gdouble out[3] = { at[0], floor(at[1]), at[2] };
	guint i;

	for (i = 0; i < 4; i++)
	{
		gint cell[3] = { job->cell[0] + sides[i][0], job->cell[1], job->cell[2] + sides[i][1] };
		gint next[3] = { job->cell[0] + sides[i][0] / 2, job->cell[1], job->cell[2] + sides[i][1] / 2 };
		gdouble p[3];
		gdouble q[3];
		gdouble d;

		if (!craft_client_rv_middle(c, job->rv, cell, p) || !craft_client_rv_middle(c, job->rv, next, q) ||
		    craft_client_rv_voxel(c, p) != LRG_VOXEL_AIR || craft_client_rv_voxel(c, q) != LRG_VOXEL_AIR)
			continue;
		d = hypot(p[0] - c->pos[0], p[2] - c->pos[2]);
		if (d >= best)
			continue;
		best = d;
		out[0] = p[0];
		out[1] = (p[1] - c->pos[1] > 1.2 && p[1] - c->pos[1] < 4.0) ? floor(c->pos[1] + 0.01) : floor(p[1]);
		out[2] = p[2];
	}
	memcpy(at, out, sizeof(out));
}

/*
 * step_use:
 *
 * phase 0 walks there, 1 aims, 2 presses, 3 sees what comes of it.
 */
static CraftJobState
step_use(
	CraftControl *self,
	CraftJob     *job,
	gdouble       dt
){
	CraftClient *c = self->client;
	const CraftClientEntity *e = (job->entity != 0) ? g_hash_table_lookup(c->entities, GUINT_TO_POINTER(job->entity)) : NULL;
	gdouble at[3];
	gboolean near;

	if (job->entity != 0 && e == NULL && job->phase < 3)
	{
		job->why = g_strdup("it is gone");
		return CRAFT_JOB_FAILED;
	}
	if (e != NULL)
		middle_of(e, at);
	else if (job->train != 0)
	{
		gdouble yaw;

		if (!craft_client_trains_car_pose(c, job->train, job->car, at, &yaw))
		{
			job->why = g_strdup("no such car is known here");
			return CRAFT_JOB_FAILED;
		}
		at[1] += 1.6;
		/* (0.97) one with a room is its floor and walls, and long: its near side */
		craft_client_rv_car_side(c, job->train, job->car, c->pos, at);
	}
	else if (job->rv != 0)
	{
		/* (it may be under way: where its cell is now) */
		if (!craft_client_rv_middle(c, job->rv, job->cell, at))
		{
			job->why = g_strdup("it is gone");
			return CRAFT_JOB_FAILED;
		}
		if (job->phase == 1)
		{
			static const gdouble off[3] = { 0.0, 0.3, -0.3 };

			at[0] += off[job->tries % 3];
			at[1] += off[job->tries / 3 % 3];
			at[2] += off[job->tries / 9 % 3];
		}
	}
	else
		aim_point(job->cell, job->tries, at);
	{
		gdouble eye[3] = { c->pos[0], c->pos[1] + EYE, c->pos[2] };

		near = away(eye, at) < ((e != NULL) ? 3.4 : (job->train != 0) ? 5.0 : REACH);
	}
	if (job->train != 0 && job->phase == 1)
	{
		/* its side fills the view: looked at is aimed at, if nothing is before it */
		guint train = 0;
		guint car = 0;
		gboolean below = FALSE;
		gdouble eye[3];
		gdouble dir[3];

		craft_control_look_at(c, at);
		if ((job->timer += dt) < 0.15)
			return CRAFT_JOB_GOES_ON;
		craft_client_eye(c, eye, dir);
		if (!(c->rv_has_target && craft_client_rv_car(c, c->rv_target_id, &train, &car, &below)) &&
		    !craft_client_trains_aim(c, eye, dir, 6.0, &train, &car))
			train = 0;
		if (train != job->train || car != job->car)
		{
			job->why = g_strdup("cannot get the crosshair on that car: something is before it");
			return CRAFT_JOB_FAILED;
		}
		if (job->number[0] > 0.0)
			craft_control_action(c, CRAFT_KEY_SNEAK, 1.5);
		job->phase = 2;
		return CRAFT_JOB_GOES_ON;
	}
	switch (job->phase)
	{
	case 0:
		if (near && !job->closer)
		{
			job->phase = 1;
			return CRAFT_JOB_GOES_ON;
		}
		if (e != NULL && away(e->pos, job->walk.goal) > 1.0)
			craft_control_walk_to(&job->walk, e->pos[0], e->pos[1], e->pos[2], job->closer ? 1.1 : 1.8);
		{
			CraftJobState s = craft_control_walk(self, &job->walk, dt, &job->why);

			if (s == CRAFT_JOB_DONE && near)
			{
				job->phase = 1;
				job->tries = 0;
				job->timer = 0.0;
				return CRAFT_JOB_GOES_ON;
			}
			/* (no way to this side of it: the next) */
			if (s != CRAFT_JOB_GOES_ON && job->sides > 0 && !c->dead && next_side(c, job))
			{
				g_clear_pointer(&job->why, g_free);
				return CRAFT_JOB_GOES_ON;
			}
			if (s == CRAFT_JOB_DONE)
			{
				job->why = g_strdup("it is out of reach");
				return CRAFT_JOB_FAILED;
			}
			return s;
		}
	case 1:
		craft_control_look_at(c, at);
		if (job->timer > 0.0)
		{
			/* (somebody behind a shelf is not used, the shelf is: whom the game names is meant) */
			gboolean on = (job->rv != 0) ? c->rv_has_target && c->rv_target_id == job->rv && c->rv_target.x == job->cell[0] && c->rv_target.y == job->cell[1] && c->rv_target.z == job->cell[2] : (e != NULL) ? c->looking_at == e->id || !c->has_target || c->target.distance > 5.5 : c->has_target && c->target.x == job->cell[0] && c->target.y == job->cell[1] && c->target.z == job->cell[2];

			/* (water stops no crosshair, but a bottle is filled at the first of it
			 * one looks at) */
			if (!on && e == NULL && job->rv == 0 && job->train == 0 &&
			    lrg_voxel_block_registry_is_fluid(c->registry, lrg_voxel_world_get_voxel(c->world, job->cell[0], job->cell[1], job->cell[2])))
			{
				gdouble eye[3];
				gdouble dir[3];
				LrgVoxelRayHit hit;

				craft_client_eye(c, eye, dir);
				on = lrg_voxel_world_raycast(c->world, LRG_VOXEL_RAY_ANY, eye[0], eye[1], eye[2], dir[0], dir[1], dir[2], 4.5, &hit) &&
				     hit.id == lrg_voxel_world_get_voxel(c->world, job->cell[0], job->cell[1], job->cell[2]);
			}
			if (on || ++job->tries >= AIM_POINTS)
			{
				/* (near, but behind something, or a floor above: up to it) */
				if (!on && !job->closer)
				{
					job->closer = TRUE;
					job->phase = 0;
					if (e != NULL)
						craft_control_walk_to(&job->walk, e->pos[0], e->pos[1], e->pos[2], 1.1);
					else if (job->rv != 0)
					{
						before_fitting(c, job, at);
						craft_control_walk_to(&job->walk, at[0], at[1], at[2], 1.0);
					}
					else
						craft_control_walk_to(&job->walk, job->cell[0] + 0.5, job->cell[1], job->cell[2] + 0.5, 1.5);
					return CRAFT_JOB_GOES_ON;
				}
				/* (a furnace before the desk: from another side it is seen) */
				if (!on && e == NULL && job->rv == 0 && job->train == 0 && next_side(c, job))
				{
					job->phase = 0;
					return CRAFT_JOB_GOES_ON;
				}
				if (!on)
				{
					job->why = g_strdup_printf("cannot get the crosshair on it%s%s", c->has_target ? ": in the way is " : "",
					                           c->has_target ? lrg_voxel_block_registry_get_name(c->registry, c->target.id) : "");
					return CRAFT_JOB_FAILED;
				}
				if (job->number[0] > 0.0)
					craft_control_action(c, CRAFT_KEY_SNEAK, 1.5);
				job->phase = 2;
				return CRAFT_JOB_GOES_ON;
			}
			/* the crosshair is where the last frame looked: a frame for the next place,
			 * or it is pressed a place too far */
			job->timer = -dt;
		}
		job->timer += dt;
		return CRAFT_JOB_GOES_ON;
	case 2:
		craft_control_action(c, CRAFT_KEY_USE, job->number[1]);
		job->phase = 3;
		job->timer = 0.0;
		return CRAFT_JOB_GOES_ON;
	default:
	{
		/* (what has a window gets longer to show it: a busy server answered
		 * after this had gone on, and it was taken for shut) */
		guint16 id = (e == NULL && job->rv == 0 && job->train == 0) ? lrg_voxel_world_get_voxel(c->world, job->cell[0], job->cell[1], job->cell[2]) : LRG_VOXEL_AIR;
		gboolean slow = id != LRG_VOXEL_AIR && c->container_kind == NULL && craft_block_entity_is_storage(lrg_voxel_block_registry_get_name(c->registry, id));

		job->timer += dt;
		return (job->timer > (slow ? 3.0 : 0.6) + job->number[1]) ? CRAFT_JOB_DONE : CRAFT_JOB_GOES_ON;
	}
	}
}

/*
 * shows:
 *
 * Which part of somebody can be hit from here: the middle, the head over a
 * wall or the legs under a table, or a shoulder round a corner (0.98: a zombie
 * that showed only that bit, and was never hit back).  FALSE: all of them is
 * behind something.
 */
static gboolean
shows(
	CraftClient             *c,
	const CraftClientEntity *e,
	gdouble                 *at
){
	static const gdouble parts[] = { 0.6, 0.9, 0.25 };
	gdouble half;
	gdouble height;
	gdouble flat;
	guint i;

	craft_client_creature_size(e->kind, &half, &height);
	flat = MAX(hypot(e->pos[0] - c->pos[0], e->pos[2] - c->pos[2]), 0.01);
	for (i = 0; i < 3 * G_N_ELEMENTS(parts); i++)
	{
		/* the middle line first, then a little within either side of them */
		gdouble aside = ((i < 3) ? 0.0 : (i < 6) ? 0.75 : -0.75) * half;
		gdouble to[3] = { e->pos[0] - (e->pos[2] - c->pos[2]) / flat * aside, e->pos[1] + MAX(height, 0.6) * parts[i % 3],
		                  e->pos[2] + (e->pos[0] - c->pos[0]) / flat * aside };
		gdouble d[3] = { to[0] - c->pos[0], to[1] - (c->pos[1] + EYE), to[2] - c->pos[2] };
		gdouble far_ = MAX(sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]), 0.01);
		LrgVoxelRayHit hit;

		if (lrg_voxel_world_raycast(c->world, LRG_VOXEL_RAY_COLLIDABLE, c->pos[0], c->pos[1] + EYE, c->pos[2],
		                            d[0] / far_, d[1] / far_, d[2] / far_, far_, &hit) && hit.distance < far_ - ((i < 3) ? half : 0.3 * half))
			continue;
		memcpy(at, to, sizeof(to));
		return TRUE;
	}
	return FALSE;
}

/**
 * craft_control_sees: (skip)
 * @c: a client in a world
 * @e: somebody
 *
 * Returns: whether any part of them shows from where the player stands
 */
gboolean
craft_control_sees(
	CraftClient             *c,
	const CraftClientEntity *e
){
	gdouble at[3];

	return shows(c, e, at);
}

/* whether a block can go into a cell: air, or grass and ferns, which make way
 * (0.98: in a meadow or a jungle there was "no free ground" anywhere).  Water
 * makes way as well, but nobody wants their furnace in the lake */
static gboolean
gives_way(
	CraftClient *c,
	gint         x,
	gint         y,
	gint         z
){
	guint16 id = lrg_voxel_world_get_voxel(c->world, x, y, z);

	return id == LRG_VOXEL_AIR || (craft_blocks_is_replaceable(c->registry, id) && !lrg_voxel_block_registry_is_fluid(c->registry, id));
}

/*
 * craft_control_free_spot:
 *
 * A cell in reach to put something down in: on the ground, open above, and
 * not where the player stands; before them rather than behind.
 */
gboolean
craft_control_free_spot(
	CraftClient *c,
	guint        nth,
	gint        *cell
){
	GArray *found = g_array_new(FALSE, FALSE, 4 * sizeof(gint));
	gint base[3] = { (gint)floor(c->pos[0]), (gint)floor(c->pos[1] + 0.01), (gint)floor(c->pos[2]) };
	gdouble yaw = c->yaw * G_PI / 180.0;
	gint x;
	gint y;
	gint z;
	guint i;
	gboolean ok;

	for (y = -1; y <= 1; y++)
		for (z = -3; z <= 3; z++)
			for (x = -3; x <= 3; x++)
			{
				/* (the last: how good a place it is, in hundredths) */
				gint at[4] = { base[0] + x, base[1] + y, base[2] + z, 0 };
				gdouble ahead = -sin(yaw) * x - cos(yaw) * z;
				gdouble far_ = sqrt((gdouble)(x * x + z * z));
				gboolean bare = lrg_voxel_world_get_voxel(c->world, at[0], at[1], at[2]) == LRG_VOXEL_AIR;

				if ((x == 0 && z == 0) || !in_arm(c, at) || !gives_way(c, at[0], at[1], at[2]) || !gives_way(c, at[0], at[1] + 1, at[2]) ||
				    height_of(c, at[0], at[1] - 1, at[2]) < 0.95f)
					continue;
				at[3] = (gint)((ahead - fabs(far_ - 2.0) * 2.0 - ABS(y)) * 100.0);
				/* (bare ground rather than grass, which has to be aimed at) */
				if (!bare)
					at[3] -= 300;
				/* right beside the player only where there is nothing else: in a
				 * tunnel there is not */
				if (ABS(x) < 2 && ABS(z) < 2)
					at[3] -= 2000;
				g_array_append_vals(found, at, 1);
			}
	/* the best of them, or the next best, and so on */
	for (i = 0; i < nth && found->len > 0; i++)
	{
		guint k;
		guint best = 0;

		for (k = 1; k < found->len; k++)
			if (((gint *)found->data)[4 * k + 3] > ((gint *)found->data)[4 * best + 3])
				best = k;
		if (i + 1 == nth)
			memcpy(cell, &((gint *)found->data)[4 * best], 3 * sizeof(gint));
		g_array_remove_index(found, best);
	}
	ok = i == nth;
	g_array_unref(found);
	return ok;
}

/* whether all of a block goes there: the head of a bed behind its foot, as
 * whoever lays it looks, and the upper parts of a fridge */
static gboolean
has_room(
	CraftClient *c,
	const gint  *cell,
	guint16      id
){
	guint16 laid;
	guint high;
	guint i;
	gint dx;
	gint dz;

	if (id == LRG_VOXEL_AIR || c->parts == NULL)
		return TRUE;
	high = craft_parts_height(c->parts, id);
	for (i = 1; i < high; i++)
		if (!gives_way(c, cell[0], cell[1] + (gint)i, cell[2]))
			return FALSE;
	laid = craft_parts_laid(c->parts, id);
	if (laid != id)
	{
		/* (it will be looking at the cell) */
		gdouble yaw = atan2(-(cell[0] + 0.5 - c->pos[0]), -(cell[2] + 0.5 - c->pos[2])) * 180.0 / G_PI;

		(void)craft_parts_head_of(c->parts, laid, craft_blocks_placed_state(c->registry, laid, (gfloat)yaw), &dx, &dz);
		/* (what grows there gives way too; whoever stands there does not) */
		return gives_way(c, cell[0] + dx, cell[1], cell[2] + dz) &&
		       !(fabs(c->pos[0] - cell[0] - dx - 0.5) < 0.8 && fabs(c->pos[2] - cell[2] - dz - 0.5) < 0.8);
	}
	return TRUE;
}

/* the block the hand would put down, 0 for none */
static guint16
block_held(
	CraftClient *c
){
	const CraftItemDef *def = craft_client_held(c);

	return (def != NULL) ? def->block : LRG_VOXEL_AIR;
}

/*
 * craft_control_room_for:
 * @c: the client
 * @id: the block to put down, 0 for one of an ordinary size
 * @nth: (inout): how many places were thought of before; and with this one
 * @cell: (out): the place
 *
 * The next best free place that has room for the whole of it (0.98: a bed was
 * put down with a wall behind it, and the night was spent in a hole).
 */
gboolean
craft_control_room_for(
	CraftClient *c,
	guint16      id,
	guint       *nth,
	gint        *cell
){
	while (craft_control_free_spot(c, ++*nth, cell))
		if (has_room(c, cell, id))
			return TRUE;
	return FALSE;
}

/* a flower or a mushroom: nothing one walks round, and in the way of the
 * crosshair all the same */
static gboolean
is_bloom(
	CraftClient *c,
	guint16      id
){
	static const gchar *const tags[] = { "flowers", "mushrooms" };
	const gchar *name = (id != LRG_VOXEL_AIR) ? lrg_voxel_block_registry_get_name(c->registry, id) : NULL;
	guint i;
	guint k;

	for (i = 0; name != NULL && c->recipe_index != NULL && i < G_N_ELEMENTS(tags); i++)
	{
		const GPtrArray *m = craft_recipe_index_tag_members(c->recipe_index, tags[i]);

		for (k = 0; m != NULL && k < m->len; k++)
			if (g_strcmp0(g_ptr_array_index((GPtrArray *)m, k), name) == 0)
				return TRUE;
	}
	return FALSE;
}

/* where to look on the neighbour @n of a cell, @s away from it, for the side
 * that faces the cell: a wire is a thin thing in the middle of its own, and
 * looking for the wall of a full block one looks past it (0.112) */
static void
facing_side(
	CraftClient *c,
	const gint  *n,
	const gint  *s,
	gdouble     *at
){
	guint boxes_n = 0;
	const LrgVoxelBox *boxes = lrg_voxel_block_registry_get_collision_boxes(c->registry, lrg_voxel_world_get_voxel(c->world, n[0], n[1], n[2]), &boxes_n);
	guint i;

	for (i = 0; i < 3; i++)
	{
		gdouble lo = (boxes != NULL && boxes_n > 0) ? boxes[0].min[i] : 0.0;
		gdouble hi = (boxes != NULL && boxes_n > 0) ? boxes[0].max[i] : 1.0;

		at[i] = n[i] + ((s[i] > 0) ? lo + 0.01 : (s[i] < 0) ? hi - 0.01 : (lo + hi) / 2.0);
	}
}

/* puts what is held into a cell: finds a side of a neighbour to click */
static CraftJobState
step_place(
	CraftControl *self,
	CraftJob     *job,
	gdouble       dt
){
	static const gint sides[6][3] = { { 0, -1, 0 }, { 1, 0, 0 }, { -1, 0, 0 }, { 0, 0, 1 }, { 0, 0, -1 }, { 0, 1, 0 } };
	CraftClient *c = self->client;

	/* standing where it is to go: out of there first */
	if (job->phase < 2 && c->on_ground && fabs(c->pos[0] - job->cell[0] - 0.5) < 0.85 && fabs(c->pos[2] - job->cell[2] - 0.5) < 0.85 &&
	    job->cell[1] + 1 > c->pos[1] + 0.01 && job->cell[1] < c->pos[1] + 1.8 && job->number[2] < 2.5)
	{
		job->number[2] += dt;
		/* (another way when the first one is walled off) */
		craft_control_action(c, job->number[2] < 0.8 ? CRAFT_KEY_BACK : job->number[2] < 1.6 ? CRAFT_KEY_LEFT : CRAFT_KEY_RIGHT, 0.05);
		return CRAFT_JOB_GOES_ON;
	}
	switch (job->phase)
	{
	case 0:
		if (in_arm(c, job->cell))
		{
			guint16 there = lrg_voxel_world_get_voxel(c->world, job->cell[0], job->cell[1], job->cell[2]);

			/* (it said that no side could be seen, 0.112) */
			if (!job->any && lrg_voxel_block_registry_is_collidable(c->registry, there))
			{
				job->why = g_strdup_printf("%s stands there already", lrg_voxel_block_registry_get_name(c->registry, there));
				return CRAFT_JOB_FAILED;
			}
			job->phase = 1;
			job->tries = 0;
			job->timer = 0.0;
			return CRAFT_JOB_GOES_ON;
		}
		{
			CraftJobState s = craft_control_walk(self, &job->walk, dt, &job->why);

			if (s == CRAFT_JOB_DONE)
			{
				job->why = g_strdup("it is out of reach");
				return CRAFT_JOB_FAILED;
			}
			return s;
		}
	case 1:
		/* (grass that stands in the cell makes way for what is put on it: the
		 * crosshair is on it then and not on what is behind, 0.97) */
		if (job->timer > 0.0 && c->has_target &&
		    ((c->target.prev_x == job->cell[0] && c->target.prev_y == job->cell[1] && c->target.prev_z == job->cell[2]) ||
		     (c->target.x == job->cell[0] && c->target.y == job->cell[1] && c->target.z == job->cell[2] &&
		      craft_blocks_is_replaceable(c->registry, c->target.id))))
		{
			job->block = lrg_voxel_world_get_voxel(c->world, job->cell[0], job->cell[1], job->cell[2]);
			{
				const CraftItemStack *hand = &c->inv[c->selected];
				const CraftItemDef *def = craft_item_stack_is_empty(hand) ? NULL : craft_item_registry_get(c->items, hand->item);

				job->wanted[0] = (def != NULL) ? hand->item : 0;
				job->wanted[1] = (def != NULL) ? craft_control_count(self, def->name) : 0;
			}
			/* (against a machine or a door one sneaks, or its window opens) */
			if (job->number[3] == 0.0 && c->usable != NULL &&
			    g_hash_table_contains(c->usable, GUINT_TO_POINTER((guint)craft_parts_whole(c->parts, c->target.id))))
			{
				craft_control_action(c, CRAFT_KEY_SNEAK, 1.2);
				job->number[3] = 1.0;
				return CRAFT_JOB_GOES_ON;
			}
			craft_control_action(c, CRAFT_KEY_USE, 0.0);
			job->phase = 2;
			job->timer = 0.0;
			return CRAFT_JOB_GOES_ON;
		}
		/* and grass before it is mown, with what blooms in it (0.112: a mushroom
		 * beside it kept a generator from its place for half an hour) */
		if (job->timer > 0.0 && c->has_target && job->number[0] < 8.0 &&
		    (craft_blocks_is_replaceable(c->registry, c->target.id) || is_bloom(c, c->target.id)) &&
		    !lrg_voxel_block_registry_is_collidable(c->registry, c->target.id))
		{
			job->number[0] += 1.0;
			job->tries = MAX(job->tries, 1u) - 1u;
			craft_control_action(c, CRAFT_KEY_ATTACK, 0.1);
			job->timer = 0.0;
			return CRAFT_JOB_GOES_ON;
		}
		while (job->tries < 6)
		{
			const gint *s = sides[job->tries++];
			gint n[3] = { job->cell[0] + s[0], job->cell[1] + s[1], job->cell[2] + s[2] };
			gdouble at[3];

			if (!lrg_voxel_block_registry_is_collidable(c->registry, lrg_voxel_world_get_voxel(c->world, n[0], n[1], n[2])))
				continue;
			facing_side(c, n, s, at);
			craft_control_look_at(c, at);
			job->timer = 1.0;
			return CRAFT_JOB_GOES_ON;
		}
		/* (behind a branch: another place will do, when none was named) */
		if (job->any && job->entity++ < 7 && craft_control_room_for(c, block_held(c), &job->done, job->cell))
		{
			job->tries = 0;
			job->timer = 0.0;
			return CRAFT_JOB_GOES_ON;
		}
		/* a cable or a table in the line of sight: from beside the cell one
		 * looks down on its floor (0.97) */
		if (!job->closer)
		{
			job->closer = TRUE;
			job->number[1] = 0.0;
			job->phase = 3;
			craft_control_walk_to(&job->walk, job->cell[0] + 0.5, job->cell[1], job->cell[2] + 0.5, 1.4);
			return CRAFT_JOB_GOES_ON;
		}
		job->why = g_strdup("no side to put it against can be seen from here");
		return CRAFT_JOB_FAILED;
	case 3:
		{
			g_autofree gchar *why = NULL;

			job->number[1] += dt;
			if (job->number[1] < 4.0 && craft_control_walk(self, &job->walk, dt, &why) == CRAFT_JOB_GOES_ON)
				return CRAFT_JOB_GOES_ON;
			job->phase = 1;
			job->tries = 0;
			job->timer = 0.0;
			return CRAFT_JOB_GOES_ON;
		}
	default:
		job->timer += dt;
		if (lrg_voxel_world_get_voxel(c->world, job->cell[0], job->cell[1], job->cell[2]) != job->block && job->timer > 0.5)
		{
			/* (another than the first thought of, when nobody named one) */
			JsonArray *used = json_array_new();
			guint i;

			for (i = 0; i < 3; i++)
				json_array_add_int_element(used, job->cell[i]);
			json_object_set_array_member(job->extra, "cell", used);
			return CRAFT_JOB_DONE;
		}
		if (job->timer < 1.2)
			return CRAFT_JOB_GOES_ON;
		/* (a robot or a truck stands there without being a block: it has left
		 * the hand all the same) */
		{
			const CraftItemDef *def = (job->wanted[0] > 0) ? craft_item_registry_get(c->items, (guint16)job->wanted[0]) : NULL;

			if (def != NULL && craft_control_count(self, def->name) < job->wanted[1])
				return CRAFT_JOB_DONE;
		}
		/* (a bed is two long and a fridge two high, and only the server knows
		 * whether there is room for all of it: elsewhere then, when no place was
		 * named.  One bed that did not fit was a night out, 0.98) */
		/* (a busy server answers late, and then there were two of them) */
		if (job->timer < 3.0)
			return CRAFT_JOB_GOES_ON;
		if (job->any && job->entity++ < 7 && craft_control_room_for(c, block_held(c), &job->done, job->cell))
		{
			job->phase = 1;
			job->tries = 0;
			job->timer = 0.0;
			job->number[0] = 0.0;
			job->number[3] = 0.0;
			return CRAFT_JOB_GOES_ON;
		}
		job->why = g_strdup("it was not put there (see said)");
		return CRAFT_JOB_FAILED;
	}
}

/*
 * step_aside:
 *
 * What a player's feet do in a fight (0.97): out of a ring where something is
 * about to land (the Colossus's embers and lava say where: `lands`), away from
 * lava, and with a gun in hand backwards from what comes too near.  It strafes,
 * so the eyes and the gun stay on the foe.
 */
static gboolean
is_lava(
	CraftClient *c,
	gint         x,
	gint         y,
	gint         z
){
	guint16 id = lrg_voxel_world_get_voxel(c->world, x, y, z);

	return id != LRG_VOXEL_AIR && g_strcmp0(lrg_voxel_block_registry_get_name(c->registry, id), "lava") == 0;
}

/* how far one gets from a place in a direction, at most @most */
static gdouble
open_way(
	CraftClient *c,
	gdouble      x0,
	gdouble      z0,
	gdouble      dx,
	gdouble      dz,
	gdouble      most
){
	gdouble step;

	/* walls, pits and lava end it */
	for (step = 0.7; step < most; step += 0.7)
	{
		gint x = (gint)floor(x0 + dx * step);
		gint y = (gint)floor(c->pos[1] + 0.1);
		gint z = (gint)floor(z0 + dz * step);

		if (solid(c, x, y, z) || solid(c, x, y + 1, z) || !(solid(c, x, y - 1, z) || solid(c, x, y - 2, z)) ||
		    is_lava(c, x, y, z) || is_lava(c, x, y - 1, z))
			break;
	}
	return step - 0.7;
}

/* how near (@x, @z) is to the nearest of @foes, each an x and a z */
static gdouble
nearest_foe_to(
	const GArray *foes,
	gdouble       x,
	gdouble       z
){
	gdouble near = 99.0;
	guint i;

	for (i = 0; i + 1 < foes->len; i += 2)
		near = MIN(near, hypot(g_array_index(foes, gdouble, i) - x, g_array_index(foes, gdouble, i + 1) - z));
	return near;
}

static void
step_aside(
	CraftClient   *c,
	CraftJob      *job,
	gdouble        dt,
	const gdouble *foe,
	gboolean       keep_off
){
	static const struct { CraftKey key; gdouble ahead; gdouble right; } ways[] = {
		{ CRAFT_KEY_LEFT, 0.0, -1.0 }, { CRAFT_KEY_RIGHT, 0.0, 1.0 }, { CRAFT_KEY_BACK, -1.0, 0.0 }, { CRAFT_KEY_FORWARD, 1.0, 0.0 } };
	gdouble yaw = c->yaw * G_PI / 180.0;
	gdouble rings[12][3];
	g_autoptr(GArray) foes = g_array_new(FALSE, FALSE, sizeof(gdouble));
	gdouble best = -100.0;
	gdouble far = away(foe, c->pos);
	GHashTableIter iter;
	gpointer v;
	gboolean danger = FALSE;
	guint n = 0;
	guint k;
	guint pick = 0;

	g_hash_table_iter_init(&iter, c->entities);
	while (g_hash_table_iter_next(&iter, NULL, &v) && n < G_N_ELEMENTS(rings))
	{
		const CraftClientEntity *e = v;
		gdouble l[4];

		/* (0.124: from all of them, not from one into the arms of the next: two
		 * zombies killed it every time, and one never touched it) */
		if (craft_control_is_foe(e) && away(e->pos, c->pos) < 9.0)
		{
			g_array_append_val(foes, e->pos[0]);
			g_array_append_val(foes, e->pos[2]);
		}
		if (e->extra == NULL || !g_variant_lookup(e->extra, "lands", "(dddd)", &l[0], &l[1], &l[2], &l[3]) ||
		    !isfinite(l[0] + l[1] + l[2] + l[3]))
			continue;
		rings[n][0] = l[0];
		rings[n][1] = l[2];
		rings[n][2] = CLAMP(l[3], 0.0, 16.0) + 0.6;
		danger = danger || hypot(l[0] - c->pos[0], l[2] - c->pos[2]) < rings[n][2];
		n++;
	}
	g_array_append_val(foes, foe[0]);
	g_array_append_val(foes, foe[2]);
	far = nearest_foe_to(foes, c->pos[0], c->pos[2]);
	for (k = 0; k < 9 && !danger; k++)
	{
		gint x = (gint)floor(c->pos[0]) + (gint)(k % 3) - 1;
		gint y = (gint)floor(c->pos[1] + 0.1);
		gint z = (gint)floor(c->pos[2]) + (gint)(k / 3) - 1;

		danger = is_lava(c, x, y, z) || is_lava(c, x, y - 1, z);
	}
	/* (a way once taken is kept for a moment: no dithering in a corner) */
	job->number[1] = MAX(0.0, job->number[1] - dt);
	if (!danger && !(keep_off && (far < 11.0 || job->number[1] > 0.0)))
		return;
	for (k = 0; k < G_N_ELEMENTS(ways); k++)
	{
		gdouble dx = -sin(yaw) * ways[k].ahead + cos(yaw) * ways[k].right;
		gdouble dz = -cos(yaw) * ways[k].ahead - sin(yaw) * ways[k].right;
		gdouble score = 20.0;
		gdouble step;
		guint r;

		/* as far as one gets in a second and a half */
		step = open_way(c, c->pos[0], c->pos[2], dx, dz, 6.4);
		for (r = 0; r < n; r++)
			score = MIN(score, hypot(rings[r][0] - c->pos[0] - dx * step, rings[r][1] - c->pos[2] - dz * step) - rings[r][2]);
		/* never through the foe's arms, and further from it before all else */
		{
			gdouble t;
			gdouble near = 99.0;

			for (t = 0.7; t <= step + 0.01; t += 0.7)
				near = MIN(near, nearest_foe_to(foes, c->pos[0] + dx * t, c->pos[2] + dz * t));
			if (near < MIN(far, 5.0) - 0.3)
				score = -8.0;
		}
		score = MIN(score, 3.0) + step * 0.4 + 1.2 * MIN(nearest_foe_to(foes, c->pos[0] + dx * step, c->pos[2] + dz * step), 14.0);
		/* open ground is worth more than a corner, however far that is */
		score += 0.35 * (open_way(c, c->pos[0] + dx * step, c->pos[2] + dz * step, dx, dz, 6.4) +
		                 open_way(c, c->pos[0] + dx * step, c->pos[2] + dz * step, dz, -dx, 6.4) +
		                 open_way(c, c->pos[0] + dx * step, c->pos[2] + dz * step, -dz, dx, 6.4));
		if (job->number[1] > 0.0 && job->phase == k + 1)
			score += 2.5;
		if (step >= 0.7 && score > best)
		{
			best = score;
			pick = k;
		}
	}
	if (best > -100.0)
	{
		if (job->phase != pick + 1 || job->number[1] <= 0.0)
			job->number[1] = 1.2;
		job->phase = pick + 1;
		craft_control_action(c, ways[pick].key, 0.12);
	}
}

/* whether the gun in the hand has a round in it, or one carried fits it */
static gboolean
can_shoot(
	CraftClient        *c,
	const CraftGunSpec *gun
){
	guint i;

	if (gun->magazine > 0 && craft_gun_data_count(c->inv[c->selected].data) > 0)
		return TRUE;
	for (i = 0; i < G_N_ELEMENTS(c->inv); i++)
	{
		const CraftAmmoSpec *a = craft_item_stack_is_empty(&c->inv[i]) ? NULL : craft_combat_table_ammo(c->combat, c->inv[i].item);

		if (a != NULL && g_strcmp0(a->calibre, gun->calibre) == 0)
			return TRUE;
	}
	return FALSE;
}

/*
 * step_heal:
 *
 * Who is badly hurt takes the best medicine of their belt in the middle of the
 * fight, and the weapon again (0.97: only the feet went on, and a boss was
 * fought to the death with eight first aid kits unused).  Meanwhile
 * step_aside() keeps walking.  number[2] is the time to the next move of the
 * hand, number[3] the belt's place to go back to plus one, `closer` whether
 * the medicine was taken.
 *
 * Returns: whether the hands are busy with it
 */
#define FIGHT_HEALS_AT (11.0)

static gboolean
step_heal(
	CraftClient   *c,
	CraftJob      *job,
	gdouble        dt,
	const gdouble *foe
){
	job->number[2] = MAX(0.0, job->number[2] - dt);
	if (job->number[3] > 0.0)
	{
		/* over the foe's head: a click at a creature would mean the creature */
		gdouble up[3] = { foe[0], c->pos[1] + 60.0, foe[2] };

		craft_control_look_at(c, up);
		if (job->number[2] > 0.0)
			return TRUE;
		if (!job->closer)
		{
			craft_control_action(c, CRAFT_KEY_USE, 0.0);
			job->closer = TRUE;
			job->number[2] = 0.2;
			return TRUE;
		}
		craft_input_hold(KEY_ONE + (gint)job->number[3] - 1, 0.0);
		job->number[3] = 0.0;
		job->number[2] = 0.8;
		job->closer = FALSE;
		/* (the weapon is in the hand by then) */
		job->number[0] = MAX(job->number[0], 0.2);
		return TRUE;
	}
	if (c->health <= FIGHT_HEALS_AT && job->number[2] <= 0.0)
	{
		gdouble best = 0.0;
		gint pick = -1;
		gint i;

		for (i = 0; i < CRAFT_HOTBAR_SIZE; i++)
		{
			const CraftItemDef *def = craft_item_stack_is_empty(&c->inv[i]) ? NULL : craft_item_registry_get(c->items, c->inv[i].item);

			if (def != NULL && def->heal > best)
			{
				best = def->heal;
				pick = i;
			}
		}
		if (pick >= 0)
		{
			job->number[3] = (gdouble)c->selected + 1.0;
			job->number[2] = 0.15;
			job->closer = FALSE;
			/* (a burst still held would swallow the press that takes it) */
			craft_input_release(c->keys[CRAFT_KEY_USE]);
			craft_input_hold(KEY_ONE + pick, 0.0);
			return TRUE;
		}
	}
	return FALSE;
}

/*
 * at_ones_throat:
 *
 * The attacker that has come within arm's reach while another is fought, the
 * nearest one (0.97: a boss's helpers bit a player to death who had eyes for
 * the boss alone).  One already turned to is kept a little further.
 */
#define THROAT (4.5)

static const CraftClientEntity *
at_ones_throat(
	CraftClient *c,
	CraftJob    *job
){
	const CraftClientEntity *best = NULL;
	gdouble near = THROAT;
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, c->entities);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const CraftClientEntity *e = v;
		gdouble d = away(e->pos, c->pos) - ((e->id == job->train) ? 2.0 : 0.0);
		gdouble at[3];

		/* (`car` is one no way led to, `stepping` how long it is let be) */
		if (e->id == job->entity || d >= near || (e->id == job->car && job->stepping > 0.0))
			continue;
		middle_of(e, at);
		if (!craft_control_is_foe(e) || !shows(c, e, at))
			continue;
		best = e;
		near = d;
	}
	job->train = (best != NULL) ? best->id : 0;
	return best;
}

/*
 * gather:
 *
 * What the dead left within a few steps is picked up before the fight is over
 * (0.97): it lay two blocks away, and a hungry hunter walked on and starved.
 * Not with an enemy near, and for a few seconds at most: @timer counts them,
 * number[2] those for the one thing under way.
 */
#define GATHERS (8.0)
#define GATHERS_THAT (100) /* the phase: @entity is the thing gone for */

static CraftJobState
gather(
	CraftControl *self,
	CraftJob     *job,
	gdouble       dt
){
	CraftClient *c = self->client;
	const CraftClientEntity *e = (job->phase == GATHERS_THAT) ? g_hash_table_lookup(c->entities, GUINT_TO_POINTER(job->entity)) : NULL;
	guint next;

	/* (the time for this is not the fight's: a kill in its last seconds is one) */
	if (!job->gathers)
	{
		job->gathers = TRUE;
		job->phase = 0;
		job->timer = 0.0;
		job->limit = MAX(job->limit, job->took + GATHERS + 1.0);
	}
	job->timer += dt;
	job->number[2] -= dt;
	/* (what falls takes a moment to be there) */
	if (job->timer < 0.5)
		return CRAFT_JOB_GOES_ON;
	if (job->timer > GATHERS || at_ones_throat(c, job) != NULL)
		return CRAFT_JOB_DONE;
	if (e != NULL && job->number[2] > 0.0)
	{
		/* (it rolls and falls: after it) */
		if (away(e->pos, job->walk.goal) > 0.6)
			craft_control_walk_to(&job->walk, e->pos[0], e->pos[1], e->pos[2], 0.5);
		if (craft_control_walk(self, &job->walk, dt, &job->why) == CRAFT_JOB_FAILED)
			job->number[2] = 0.0;
		g_clear_pointer(&job->why, g_free);
		return CRAFT_JOB_GOES_ON;
	}
	next = left_lying(c, job);
	if (next == 0)
		return CRAFT_JOB_DONE;
	job->entity = next;
	job->phase = GATHERS_THAT;
	job->number[2] = 2.5;
	job->walk.goal[1] = -1.0e6;
	return CRAFT_JOB_GOES_ON;
}

/* how near one is that no way leads to for it to be waited for, and how long */
#define STANDS_WITHIN (6.0)
#define STANDS_FOR (6.0)

/* what has only its hands or teeth hits from 1.6 blocks off */
#define ARMS_LENGTH (2.5)
/* until the arm is ready again it keeps this far off, or stands where it is (0.124) */
#define BACKS_OFF (5.0)
#define SWINGS_SOON (0.2)

/* until it is dead: after it, facing it, a blow whenever the arm is ready, or
 * shots; and what it leaves */
static CraftJobState
step_fight(
	CraftControl *self,
	CraftJob     *job,
	gdouble       dt
){
	CraftClient *c = self->client;
	const CraftClientEntity *e = g_hash_table_lookup(c->entities, GUINT_TO_POINTER(job->entity));
	const CraftItemDef *held = craft_client_held(c);
	const CraftGunSpec *gun = (held != NULL && c->combat != NULL) ? craft_combat_table_gun(c->combat, held->id) : NULL;
	gdouble at[3];
	gdouble d;

	if (c->dead)
	{
		job->why = g_strdup("the player died");
		return CRAFT_JOB_FAILED;
	}
	if (e == NULL || job->gathers)
	{
		/* (the weapon goes back into the hand first, if a kit was in it) */
		if (job->number[3] > 0.0)
		{
			craft_input_hold(KEY_ONE + (gint)job->number[3] - 1, 0.0);
			job->number[3] = 0.0;
		}
		/* (gone out of sight is gone too: whoever asked sees the chat and the loot) */
		return gather(self, job, dt);
	}
	/* what bites comes first, then the one meant again */
	job->stepping = MAX(0.0, job->stepping - dt);
	{
		const CraftClientEntity *other = at_ones_throat(c, job);

		/* (whichever is nearer: with both there it hit the one and was bitten by
		 * the other, 0.124) */
		if (other != NULL && away(other->pos, c->pos) < away(e->pos, c->pos) + 0.3)
			e = other;
	}
	middle_of(e, at);
	d = away(e->pos, c->pos);
	/* (0.106: it swung on from fourteen of health down to two) */
	if (c->health <= job->breaks_at)
	{
		job->why = g_strdup_printf("too badly hurt to go on: %.0f of health", c->health);
		return CRAFT_JOB_FAILED;
	}
	if (c->on_ground)
		/* (with a kit in the hand too: it stood in a boss's arms to bandage itself) */
		/* (0.106: nor in anybody's arms with a blade that reaches three times as
		 * far as they do: back, and the blows go on; two zombies killed it in four
		 * seconds where it stood) */
		step_aside(c, job, dt, e->pos, job->number[3] > 0.0 || (gun != NULL && can_shoot(c, gun)) || (gun == NULL && (d < ARMS_LENGTH || (d < BACKS_OFF && job->number[0] > SWINGS_SOON))));
	if (step_heal(c, job, dt, e->pos))
		return CRAFT_JOB_GOES_ON;
	/* (0.97: at arm's length too, while there are rounds: it clubbed a boss with
	 * a loaded rifle) */
	if (gun != NULL && (d > 3.0 || can_shoot(c, gun)))
	{
		gboolean seen = shows(c, e, at);

		craft_control_look_at(c, at);
		/* too far, or behind something: nearer, not into the wall before it */
		if (d > 28.0 || !seen)
		{
			if (away(e->pos, job->walk.goal) > 3.0)
				craft_control_walk_to(&job->walk, e->pos[0], e->pos[1], e->pos[2], seen ? 24.0 : 2.0);
			(void)craft_control_walk(self, &job->walk, dt, &job->why);
			g_clear_pointer(&job->why, g_free);
			return CRAFT_JOB_GOES_ON;
		}
		job->number[0] -= dt;
		if (job->number[0] <= 0.0)
		{
			/* (0.123: it pulled the trigger of a jammed gun for a quarter of an hour) */
			gboolean empty = gun->magazine > 0 && (craft_gun_data_count(c->inv[c->selected].data) == 0 || craft_client_gun_jammed(c));

			craft_control_action(c, empty ? CRAFT_KEY_RELOAD : CRAFT_KEY_USE, gun->automatic ? 0.3 : 0.0);
			job->done++;
			job->number[0] = empty ? MAX(1.5, gun->reload_ticks / 20.0 + 0.1) : 0.45;
		}
		return CRAFT_JOB_GOES_ON;
	}
	/* (0.124: nor up to them with an arm that is not ready) */
	if (job->number[0] > SWINGS_SOON && d < BACKS_OFF + 1.0 && shows(c, e, at))
	{
		job->number[0] -= dt;
		craft_control_look_at(c, at);
		return CRAFT_JOB_GOES_ON;
	}
	/* (no nearer than the weapon needs: who stands close is bitten; but not
	 * from behind a corner, where every swing hits the wall) */
	if ((d > 1.6 && !shows(c, e, at)) ||
	    d > ((held != NULL && c->combat != NULL && craft_combat_table_weapon(c->combat, held->id) != NULL)
	         ? craft_combat_table_weapon(c->combat, held->id)->reach - 0.9 : 2.6))
	{
		CraftJobState s;

		if (away(e->pos, job->walk.goal) > 1.2)
			craft_control_walk_to(&job->walk, e->pos[0], e->pos[1], e->pos[2], 1.6);
		s = craft_control_walk(self, &job->walk, dt, &job->why);
		if (s == CRAFT_JOB_FAILED && e->id != job->entity)
		{
			/* a zombie behind a fence is no reason to give up on the one meant */
			g_clear_pointer(&job->why, g_free);
			job->car = e->id;
			job->stepping = 6.0;
			job->walk.goal[1] = -1.0e6;
			return CRAFT_JOB_GOES_ON;
		}
		/* no way to it, and it is right there: it comes by itself, over the
		 * ledge or round the corner, and is met facing it (0.98: a spider bit
		 * its player to death in a shaft while every fight ended at once) */
		if (s == CRAFT_JOB_FAILED && d < STANDS_WITHIN && job->stands < STANDS_FOR)
		{
			g_clear_pointer(&job->why, g_free);
			job->walk.goal[1] = -1.0e6;
			job->stands += MAX(dt, 0.05);
			craft_control_look_at(c, at);
			return CRAFT_JOB_GOES_ON;
		}
		if (s == CRAFT_JOB_FAILED)
			return s;
		return CRAFT_JOB_GOES_ON;
	}
	job->stands = 0.0;
	craft_control_look_at(c, at);
	job->number[0] -= dt;
	if (job->number[0] <= 0.0)
	{
		const CraftWeaponSpec *w = (held != NULL && c->combat != NULL) ? craft_combat_table_weapon(c->combat, held->id) : NULL;

		craft_control_action(c, CRAFT_KEY_ATTACK, 0.0);
		job->done++;
		/* (a swing before the last has recovered hits at a fraction) */
		job->number[0] = (w != NULL) ? w->cooldown / 20.0 + 0.05 : 0.55;
	}
	return CRAFT_JOB_GOES_ON;
}

/* ── windows ─────────────────────────────────────────────────────────── */

/* the pointer there, then a press: two frames, as a hand does it */
static CraftJobState
step_click(
	CraftControl *self,
	CraftJob     *job,
	gdouble       dt
){
	CraftClient *c = self->client;

	(void)c;
	switch (job->phase)
	{
	case 0:
		craft_input_point((gfloat)job->cell[0], (gfloat)job->cell[1]);
		if (job->number[0] > 0.0)
			craft_input_hold(KEY_LEFT_SHIFT, 20.0);
		job->phase = 1;
		return CRAFT_JOB_GOES_ON;
	case 1:
		job->phase = 2;
		return CRAFT_JOB_GOES_ON;
	case 2:
		craft_input_hold(CRAFT_INPUT_MOUSE_BASE + (gint)job->entity, 0.0);
		if (--job->count == 0)
		{
			job->phase = 3;
			job->timer = 0.0;
		}
		else
			job->phase = 1;
		return CRAFT_JOB_GOES_ON;
	default:
		job->timer += dt;
		/* (held until the click was seen, however slow the frames are) */
		if (job->number[0] > 0.0 && job->timer > dt * 1.5)
		{
			craft_input_release(KEY_LEFT_SHIFT);
			job->number[0] = 0.0;
		}
		return (job->timer > 0.6 && job->number[0] <= 0.0) ? CRAFT_JOB_DONE : CRAFT_JOB_GOES_ON;
	}
}

static CraftJobState
step_wait(
	CraftControl *self,
	CraftJob     *job,
	gdouble       dt
){
	CraftClient *c = self->client;

	(void)dt;
	if (job->what != NULL)
	{
		guint i;

		for (i = self->said->len; i > 0 && self->said_n - (self->said->len - i) > job->said_from; i--)
			if (strstr(g_ptr_array_index(self->said, i - 1), job->what) != NULL)
				return CRAFT_JOB_DONE;
	}
	if (c->dead)
	{
		job->why = g_strdup("the player died");
		return CRAFT_JOB_DONE;
	}
	/* (a few frames at least: a key pressed for this has to be seen) */
	if (job->took < job->number[0] || job->tries++ < 3)
		return CRAFT_JOB_GOES_ON;
	if (job->what != NULL)
		job->why = g_strdup_printf("the chat did not say \"%s\"", job->what);
	return (job->what != NULL) ? CRAFT_JOB_FAILED : CRAFT_JOB_DONE;
}

/* the grid is filled by the recipe book's button; the output is clicked */
static CraftJobState
step_craft(
	CraftControl *self,
	CraftJob     *job,
	gdouble       dt
){
	CraftClient *c = self->client;
	const CraftRecipeEntry *e = craft_recipe_index_get(c->recipe_index, job->block);
	gint have = craft_control_count(self, job->what);

	job->timer += dt;
	switch (job->phase)
	{
	case 0:
		/* a table's recipe wants a table */
		if (e->width > 2 || e->height > 2 || g_strcmp0(e->station, "crafting_table") == 0)
		{
			if (c->inventory_open && c->grid_size == 3)
			{
				job->phase = 2;
				job->timer = 0.0;
				return CRAFT_JOB_GOES_ON;
			}
			if (!craft_control_nearest(self, "crafting_table", 24, TRUE, job->cell))
			{
				job->why = g_strdup("it takes a crafting table, and none is within 24 blocks");
				return CRAFT_JOB_FAILED;
			}
			craft_control_walk_to(&job->walk, job->cell[0] + 0.5, job->cell[1], job->cell[2] + 0.5, 1.2);
			job->phase = 1;
			job->tries = 0;
			job->timer = 0.0;
			return CRAFT_JOB_GOES_ON;
		}
		if (!c->inventory_open)
		{
			craft_control_action(c, CRAFT_KEY_INVENTORY, 0.0);
			job->timer = 0.0;
			job->phase = 5;
			return CRAFT_JOB_GOES_ON;
		}
		job->phase = 2;
		job->timer = 0.0;
		return CRAFT_JOB_GOES_ON;
	case 1:
	{
		gdouble at[3];

		if (c->inventory_open && c->grid_size == 3)
		{
			job->phase = 2;
			job->timer = 0.0;
			return CRAFT_JOB_GOES_ON;
		}
		if (!in_arm(c, job->cell) || job->closer)
		{
			CraftJobState s = craft_control_walk(self, &job->walk, dt, &job->why);

			job->timer = 0.0;
			if (s == CRAFT_JOB_FAILED)
				return s;
			if (s == CRAFT_JOB_DONE)
				job->closer = FALSE;
			return CRAFT_JOB_GOES_ON;
		}
		aim_point(job->cell, job->tries, at);
		craft_control_look_at(c, at);
		if (job->timer > 0.12)
		{
			gboolean on = c->has_target && c->target.x == job->cell[0] && c->target.y == job->cell[1] && c->target.z == job->cell[2];

			/* (a press at what is before the table would set down what is held) */
			if (on && job->timer < 0.5)
				return CRAFT_JOB_GOES_ON;
			job->timer = 0.0;
			/* (pressed where one looks: the next place to look at came with it,
			 * and the press went past the table) */
			if (on && job->number[2] < 3.0)
			{
				job->number[2] += 1.0;
				craft_control_action(c, CRAFT_KEY_USE, 0.0);
				return CRAFT_JOB_GOES_ON;
			}
			if (++job->tries > AIM_POINTS)
			{
				/* in reach, and behind something: up to it, once */
				if (job->number[3] > 0.0)
				{
					/* (and what it was: on its own the message told nobody why, 0.122) */
					job->why = g_strdup_printf("the crafting table does not open: pressed %.0f times from %.1f blocks, the crosshair is on %s%s%s", job->number[2],
					                           hypot(job->cell[0] + 0.5 - c->pos[0], job->cell[2] + 0.5 - c->pos[2]),
					                           c->has_target ? lrg_voxel_block_registry_get_name(c->registry, c->target.id) : "nothing",
					                           craft_client_key_down(c, CRAFT_KEY_SNEAK) ? ", sneaking" : "", c->inventory_open ? ", a window is open" : "");
					return CRAFT_JOB_FAILED;
				}
				job->number[3] = 1.0;
				job->tries = 0;
				job->closer = TRUE;
				craft_control_walk_to(&job->walk, job->cell[0] + 0.5, job->cell[1], job->cell[2] + 0.5, 1.3);
				return CRAFT_JOB_GOES_ON;
			}
			if (on)
				craft_control_action(c, CRAFT_KEY_USE, 0.0);
		}
		return CRAFT_JOB_GOES_ON;
	}
	case 5:
		if (c->inventory_open || job->timer > 1.0)
			job->phase = 0;
		return CRAFT_JOB_GOES_ON;
	case 2:
		if (job->timer < 0.15)
			return CRAFT_JOB_GOES_ON;
		job->number[0] = have;
		craft_client_recipes_fill(c, e, FALSE);
		job->phase = 3;
		job->timer = 0.0;
		return CRAFT_JOB_GOES_ON;
	case 3:
		if (!craft_item_stack_is_empty(&c->output))
		{
			/* the output's slot is the last one the window draws with that item */
			const GArray *slots = craft_input_slots();
			gint i;

			for (i = (slots != NULL) ? (gint)slots->len - 1 : -1; i >= 0; i--)
			{
				const CraftScreenSlot *s = &g_array_index(slots, CraftScreenSlot, (guint)i);

				if (s->item == c->output.item && s->count == c->output.count)
				{
					craft_input_point(s->x + s->size / 2.0f, s->y + s->size / 2.0f);
					craft_input_hold(KEY_LEFT_SHIFT, 5.0);
					job->phase = 4;
					job->timer = 0.0;
					return CRAFT_JOB_GOES_ON;
				}
			}
		}
		if (job->timer > 1.5)
		{
			const CraftResearchNode *n = (c->research != NULL && c->research_done != NULL)
			                             ? craft_research_table_unlocked_by(c->research, craft_item_registry_lookup(c->items, job->what)) : NULL;

			job->why = (n != NULL && c->research_done[n->index] == 0)
			           ? g_strdup_printf("it takes the research %s first", n->name)
			           : g_strdup("the grid makes nothing (see recipe: what is missing)");
			return CRAFT_JOB_FAILED;
		}
		return CRAFT_JOB_GOES_ON;
	default:
		if (job->phase == 4 && job->timer > 0.05)
		{
			craft_input_hold(CRAFT_INPUT_MOUSE_BASE + MOUSE_BUTTON_LEFT, 0.0);
			job->phase = 6;
			job->timer = 0.0;
		}
		if (job->phase == 6 && have > (gint)job->number[0])
		{
			craft_input_release(KEY_LEFT_SHIFT);
			job->done += (guint)(have - (gint)job->number[0]);
			json_object_set_int_member(job->extra, "made", job->done);
			if (job->done >= job->count)
			{
				craft_control_action(c, CRAFT_KEY_INVENTORY, 0.0);
				job->phase = 7;
				job->timer = 0.0;
				return CRAFT_JOB_GOES_ON;
			}
			job->phase = 2;
			job->timer = 0.0;
		}
		if (job->phase == 7)
			return (job->timer > 0.3) ? CRAFT_JOB_DONE : CRAFT_JOB_GOES_ON;
		if (job->phase == 6 && job->timer > 1.5)
		{
			job->why = g_strdup("it was made and did not arrive (no room?)");
			return CRAFT_JOB_FAILED;
		}
		return CRAFT_JOB_GOES_ON;
	}
}

/*
 * step_hold:
 *
 * Gets an item into the hand: its hotbar key, or through the inventory with
 * the mouse, as a player would.
 */
static CraftJobState
step_hold(
	CraftControl *self,
	CraftJob     *job,
	gdouble       dt
){
	CraftClient *c = self->client;
	guint16 item = craft_item_registry_lookup(c->items, job->what);
	guint i;

	job->timer += dt;
	switch (job->phase)
	{
	case 0:
		for (i = 0; i < CRAFT_HOTBAR_SIZE; i++)
			if (c->inv[i].item == item && c->inv[i].count > 0)
			{
				craft_input_hold(KEY_ONE + (gint)i, 0.0);
				job->phase = 5;
				job->timer = 0.0;
				return CRAFT_JOB_GOES_ON;
			}
		if (item == CRAFT_ITEM_NONE || craft_control_count(self, job->what) == 0)
		{
			job->why = g_strdup_printf("the player carries no %s", job->what);
			return CRAFT_JOB_FAILED;
		}
		if (!c->inventory_open)
			craft_control_action(c, CRAFT_KEY_INVENTORY, 0.0);
		job->phase = 1;
		job->timer = 0.0;
		return CRAFT_JOB_GOES_ON;
	case 1:
		if (job->timer < 0.25)
			return CRAFT_JOB_GOES_ON;
		{
			const GArray *slots = craft_input_slots();

			for (i = 0; slots != NULL && i < slots->len; i++)
			{
				const CraftScreenSlot *s = &g_array_index(slots, CraftScreenSlot, i);

				if (s->item == item)
				{
					craft_input_point(s->x + s->size / 2.0f, s->y + s->size / 2.0f);
					job->phase = 2;
					job->timer = 0.0;
					return CRAFT_JOB_GOES_ON;
				}
			}
		}
		job->why = g_strdup("the inventory does not show it");
		return CRAFT_JOB_FAILED;
	case 2:
		if (job->timer < 0.05)
			return CRAFT_JOB_GOES_ON;
		if (c->grid_on)
			/* over an item a digit binds it to that quick slot */
			craft_input_hold(KEY_FIVE, 0.0);
		else
			craft_input_hold(CRAFT_INPUT_MOUSE_BASE + MOUSE_BUTTON_LEFT, 0.0);
		job->phase = 3;
		job->timer = 0.0;
		return CRAFT_JOB_GOES_ON;
	case 3:
		if (job->timer < 0.35)
			return CRAFT_JOB_GOES_ON;
		if (!c->grid_on)
		{
			/* down into the selected hotbar slot; what was there comes along and goes where this was */
			craft_input_point((gfloat)c->hotbar_at[c->selected][0], (gfloat)c->hotbar_at[c->selected][1]);
			job->phase = 4;
			job->timer = 0.0;
			return CRAFT_JOB_GOES_ON;
		}
		job->phase = 6;
		job->timer = 0.0;
		return CRAFT_JOB_GOES_ON;
	case 4:
		if (job->timer < 0.05)
			return CRAFT_JOB_GOES_ON;
		craft_input_hold(CRAFT_INPUT_MOUSE_BASE + MOUSE_BUTTON_LEFT, 0.0);
		job->phase = 6;
		job->timer = 0.0;
		return CRAFT_JOB_GOES_ON;
	case 6:
		if (job->timer < 0.35)
			return CRAFT_JOB_GOES_ON;
		if (c->inventory_open)
			craft_control_action(c, CRAFT_KEY_INVENTORY, 0.0);
		job->phase = 7;
		job->timer = 0.0;
		return CRAFT_JOB_GOES_ON;
	case 7:
		if (job->timer < 0.3)
			return CRAFT_JOB_GOES_ON;
		if (++job->tries > 2)
		{
			job->why = g_strdup("it did not get into the hand");
			return CRAFT_JOB_FAILED;
		}
		job->phase = 0;
		return CRAFT_JOB_GOES_ON;
	default:
		return (job->timer > 0.15) ? CRAFT_JOB_DONE : CRAFT_JOB_GOES_ON;
	}
}

static CraftJobState
step_respawn(
	CraftControl *self,
	CraftJob     *job,
	gdouble       dt
){
	job->timer += dt;
	if (!self->client->dead)
		return (job->timer > 1.0) ? CRAFT_JOB_DONE : CRAFT_JOB_GOES_ON;
	if (job->number[0] <= 0.0)
	{
		craft_input_hold(KEY_R, 0.0);
		job->number[0] = 1.0;
		job->timer = 0.0;
	}
	job->number[0] -= dt;
	return CRAFT_JOB_GOES_ON;
}

/* ── the tools ───────────────────────────────────────────────────────── */

/* a cell from x, y and z, or the nearest block that fits `block` */
static gboolean
cell_of(
	CraftControl   *self,
	LrgCommandCall *call,
	gint           *cell
){
	const gchar *what = lrg_command_call_get_string(call, "block");

	if (lrg_command_call_has_param(call, "x") && lrg_command_call_has_param(call, "y") && lrg_command_call_has_param(call, "z"))
	{
		cell[0] = (gint)floor(lrg_command_call_get_double(call, "x", 0.0));
		cell[1] = (gint)floor(lrg_command_call_get_double(call, "y", 0.0));
		cell[2] = (gint)floor(lrg_command_call_get_double(call, "z", 0.0));
		return TRUE;
	}
	if (what != NULL)
	{
		if (craft_control_nearest(self, what, 48, TRUE, cell))
			return TRUE;
		lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_NOT_FOUND, "no %s within 48 blocks", what);
		return FALSE;
	}
	lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_INVALID_PARAMS, "say x, y and z, or block");
	return FALSE;
}

/* the entity `entity` names: an id, or the nearest of a kind or a name */
static guint
entity_of(
	CraftControl   *self,
	LrgCommandCall *call
){
	CraftClient *c = self->client;
	const gchar *what = lrg_command_call_get_string(call, "entity");
	GHashTableIter iter;
	gpointer v;
	guint best = 0;
	gdouble best_d = G_MAXDOUBLE;

	if (what == NULL)
		return 0;
	if (g_ascii_isdigit(*what))
		best = g_hash_table_contains(c->entities, GUINT_TO_POINTER((guint)g_ascii_strtoull(what, NULL, 10)))
		       ? (guint)g_ascii_strtoull(what, NULL, 10) : 0;
	else
	{
		g_hash_table_iter_init(&iter, c->entities);
		while (g_hash_table_iter_next(&iter, NULL, &v))
		{
			const CraftClientEntity *e = v;
			gdouble d = away(e->pos, c->pos);
			const gchar *item = (g_strcmp0(e->kind, "item") == 0) ? craft_item_registry_get(c->items, e->item)->name : NULL;

			if (d < best_d && (g_pattern_match_simple(what, e->kind) || (e->vehicle != NULL && g_pattern_match_simple(what, e->vehicle)) ||
			                   (item != NULL && g_pattern_match_simple(what, item))))
			{
				best = e->id;
				best_d = d;
			}
		}
	}
	if (best == 0)
		lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_NOT_FOUND, "nobody and nothing here is %s", what);
	return best;
}

static void
answer_ok(
	LrgCommandCall *call
){
	JsonObject *o = json_object_new();

	json_object_set_boolean_member(o, "ok", TRUE);
	lrg_command_call_return_object(call, o);
}

static void
on_look(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;
	CraftClient *c = self->client;

	WORLD_OR_LEAVE;
	if (lrg_command_call_get_string(call, "entity") != NULL)
	{
		guint id = entity_of(self, call);
		gdouble at[3];

		if (id == 0)
			return;
		middle_of(g_hash_table_lookup(c->entities, GUINT_TO_POINTER(id)), at);
		craft_control_look_at(c, at);
	}
	else if (lrg_command_call_has_param(call, "x"))
	{
		gdouble at[3] = { lrg_command_call_get_double(call, "x", 0.0), lrg_command_call_get_double(call, "y", 0.0), lrg_command_call_get_double(call, "z", 0.0) };

		craft_control_look_at(c, at);
	}
	else
	{
		c->yaw = lrg_command_call_get_double(call, "yaw", c->yaw);
		c->pitch = CLAMP(lrg_command_call_get_double(call, "pitch", c->pitch), -89.0, 89.0);
	}
	/* (answered two frames on, when the crosshair has caught up) */
	(void)craft_control_begin(self, "look", call, step_wait, 5.0);
	self->job->number[0] = 0.08;
}

static void
on_walk(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;
	CraftJob *job;
	gdouble within = lrg_command_call_get_double(call, "within", 1.0);
	gint cell[3];
	guint id = 0;
	const CraftClientEntity *e;

	WORLD_OR_LEAVE;
	if (lrg_command_call_get_string(call, "entity") != NULL && (id = entity_of(self, call)) == 0)
		return;
	/* (without y: the ground there, as far as it is loaded) */
	if (id == 0 && lrg_command_call_has_param(call, "x") && lrg_command_call_has_param(call, "z") && !lrg_command_call_has_param(call, "y"))
	{
		gint y;

		cell[0] = (gint)floor(lrg_command_call_get_double(call, "x", 0.0));
		cell[2] = (gint)floor(lrg_command_call_get_double(call, "z", 0.0));
		for (y = MIN((gint)self->client->pos[1] + 48, self->client->max_y); y > self->client->min_y; y--)
			if (lrg_voxel_block_registry_is_collidable(self->client->registry, lrg_voxel_world_get_voxel(self->client->world, cell[0], y, cell[2])))
				break;
		cell[1] = (y > self->client->min_y) ? y + 1 : (gint)floor(self->client->pos[1]);
	}
	else if (id == 0 && !cell_of(self, call, cell))
		return;
	job = craft_control_begin(self, "walk", call, craft_control_step_walk, lrg_command_call_get_double(call, "seconds", 90.0));
	job->entity = id;
	job->any = lrg_command_call_get_boolean(call, "dig", FALSE);
	e = (id != 0) ? g_hash_table_lookup(self->client->entities, GUINT_TO_POINTER(id)) : NULL;
	if (e != NULL)
		craft_control_walk_to(&job->walk, e->pos[0], e->pos[1], e->pos[2], MAX(within, 1.5));
	else
		craft_control_walk_to(&job->walk, cell[0] + 0.5, cell[1], cell[2] + 0.5, within);
	/* (no height given: any will do, on the ground or on the water over it) */
	job->walk.level = id == 0 && lrg_command_call_has_param(call, "x") && !lrg_command_call_has_param(call, "y");
}

/*
 * with_item:
 *
 * A call's `with`: that item goes into the hand before @job begins.
 */
static void
with_item(
	CraftJob       *job,
	LrgCommandCall *call
){
	const gchar *with = lrg_command_call_get_string(call, "with");

	if (with == NULL || *with == '\0')
		return;
	job->then = job->step;
	job->then_what = g_steal_pointer(&job->what);
	job->then_phase = job->phase;
	job->phase = 0;
	job->step = step_hold;
	job->what = g_strdup(with);
}

static gboolean
shown(
	guint16  item,
	gboolean own,
	gfloat  *x,
	gfloat  *y
);

/* throws away what is in the hand: one, or with ctrl all of it */
static CraftJobState
step_drop(
	CraftControl *self,
	CraftJob     *job,
	gdouble       dt
){
	CraftClient *c = self->client;

	if (job->phase == 0)
	{
		if (craft_client_held(c) == NULL)
		{
			job->why = g_strdup("nothing is held");
			return CRAFT_JOB_FAILED;
		}
		job->count = c->inv[c->selected].count;
		job->block = c->inv[c->selected].item;
		/* (away from the feet, or it is picked up again) */
		/* (held until it has been seen to fall: at six frames a second it was up
		 * again before the drop key came down, and one piece went of sixty-four,
		 * 0.126) */
		if (!job->any)
			craft_input_hold(KEY_LEFT_CONTROL, 5.0);
		job->phase = 1;
		job->timer = 0.0;
		return CRAFT_JOB_GOES_ON;
	}
	job->timer += dt;
	if (job->phase == 1 && job->timer > 0.15)
	{
		craft_control_action(c, CRAFT_KEY_DROP, 0.0);
		job->phase = 2;
	}
	if (job->timer <= 0.8)
		return CRAFT_JOB_GOES_ON;
	/* (0.121: it said "done" of a pistol it still had, fifty times) */
	if (c->inv[c->selected].item == job->block && c->inv[c->selected].count >= job->count)
	{
		if (job->timer < 2.0)
			return CRAFT_JOB_GOES_ON;
		craft_input_release(KEY_LEFT_CONTROL);
		job->why = g_strdup("it is still in the hand");
		return CRAFT_JOB_FAILED;
	}
	craft_input_release(KEY_LEFT_CONTROL);
	return CRAFT_JOB_DONE;
}

/*
 * step_clear:
 *
 * One stack after another out of the open inventory, with the drop key over
 * its slot (0.112), until no more than @keeps of it are left.
 */
static CraftJobState
step_clear(
	CraftControl *self,
	CraftJob     *job,
	gdouble       dt
){
	CraftClient *c = self->client;
	gfloat x = 0.0f;
	gfloat y = 0.0f;

	job->timer += dt;
	switch (job->phase)
	{
	case 0:
		if (craft_control_count(self, job->what) <= job->keeps)
			return CRAFT_JOB_DONE;
		if (!c->inventory_open)
			craft_control_action(c, CRAFT_KEY_INVENTORY, 0.0);
		job->phase = 1;
		job->timer = 0.0;
		return CRAFT_JOB_GOES_ON;
	case 1:
		if (job->timer < ((job->done == 0) ? 0.25 : 0.12))
			return CRAFT_JOB_GOES_ON;
		/* (not heard, or no more of it: one try for every slot there is, and some) */
		if (craft_control_count(self, job->what) <= job->keeps || ++job->done > CRAFT_CLIENT_INV_SLOTS + 8 || !shown(job->block, FALSE, &x, &y))
		{
			if (craft_control_count(self, job->what) > job->keeps)
				job->why = g_strdup("the inventory does not let go of it");
			craft_control_action(c, CRAFT_KEY_INVENTORY, 0.0);
			job->phase = 3;
			job->timer = 0.0;
			return CRAFT_JOB_GOES_ON;
		}
		craft_input_point(x, y);
		craft_input_hold(KEY_LEFT_CONTROL, 0.3);
		job->phase = 2;
		return CRAFT_JOB_GOES_ON;
	case 2:
		/* (the mouse is there since the last frame) */
		craft_control_action(c, CRAFT_KEY_DROP, 0.0);
		job->phase = 1;
		job->timer = 0.0;
		return CRAFT_JOB_GOES_ON;
	default:
		if (job->timer < 0.25)
			return CRAFT_JOB_GOES_ON;
		return (job->why == NULL) ? CRAFT_JOB_DONE : CRAFT_JOB_FAILED;
	}
}

/*
 * faces_the_open:
 *
 * Turns to where there is most room, of eight ways: thrown at the rock face a
 * stack comes back to the feet, and is picked up with the next step (0.112).
 */
static void
faces_the_open(
	CraftClient *c
){
	gdouble eye[3];
	gdouble dir[3];
	gdouble at[3];
	gdouble best = -1.0;
	guint way = 0;
	guint i;

	craft_client_eye(c, eye, dir);
	for (i = 0; i < 8; i++)
	{
		gdouble a = i * G_PI / 4.0;
		gdouble far_ = 0.5;

		while (far_ < 6.0 &&
		       !lrg_voxel_block_registry_is_collidable(c->registry, lrg_voxel_world_get_voxel(c->world, (gint)floor(eye[0] + cos(a) * far_), (gint)floor(eye[1]),
		                                                                                       (gint)floor(eye[2] + sin(a) * far_))))
			far_ += 0.5;
		if (far_ > best)
		{
			best = far_;
			way = i;
		}
	}
	at[0] = eye[0] + cos(way * G_PI / 4.0) * 4.0;
	at[1] = eye[1] + 0.6;
	at[2] = eye[2] + sin(way * G_PI / 4.0) * 4.0;
	craft_control_look_at(c, at);
}

static void
on_drop(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;
	const gchar *with = lrg_command_call_get_string(call, "with");
	CraftJob *job;

	WORLD_OR_LEAVE;
	if (lrg_command_call_has_param(call, "keep") &&
	    (with == NULL || *with == '\0' || lrg_command_call_get_boolean(call, "one", FALSE)))
	{
		lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_INVALID_PARAMS, "keep goes with an item in with, and not with one");
		return;
	}
	if (lrg_command_call_has_param(call, "keep"))
	{
		if (self->client->grid_on)
		{
			lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_REFUSED, "keep is for the plain inventory: this mode's is a grid");
			return;
		}
		if (craft_control_count(self, with) == 0)
		{
			lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_NOT_FOUND, "the player carries no %s", with);
			return;
		}
		job = craft_control_begin(self, "drop", call, step_clear, 40.0);
		job->what = g_strdup(with);
		job->block = craft_item_registry_lookup(self->client->items, with);
		job->keeps = (gint)CLAMP(lrg_command_call_get_int(call, "keep", 0), 0, 4096);
		faces_the_open(self->client);
		return;
	}
	job = craft_control_begin(self, "drop", call, step_drop, 20.0);
	job->any = lrg_command_call_get_boolean(call, "one", FALSE);
	with_item(job, call);
}

static void
on_dig(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;
	const gchar *what = lrg_command_call_get_string(call, "block");
	CraftJob *job;
	gint cell[3];

	WORLD_OR_LEAVE;
	if (!cell_of(self, call, cell))
		return;
	job = craft_control_begin(self, "dig", call, step_dig, lrg_command_call_get_double(call, "seconds", 120.0));
	memcpy(job->cell, cell, sizeof(cell));
	job->any = !lrg_command_call_has_param(call, "x");
	job->what = g_strdup(what);
	job->count = (guint)CLAMP(lrg_command_call_get_int(call, "count", 1), 1, 256);
	job->vein = lrg_command_call_get_boolean(call, "vein", FALSE);
	job->straight = !job->any && lrg_command_call_get_boolean(call, "straight", FALSE);
	with_item(job, call);
}

static void
on_use(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;
	CraftJob *job;
	gint cell[3] = { 0, 0, 0 };
	guint id = 0;
	guint rv = 0;
	gdouble mid[3] = { 0.0, 0.0, 0.0 };

	WORLD_OR_LEAVE;
	/* nothing said: what is held, wherever the player looks */
	if (!lrg_command_call_has_param(call, "x") && lrg_command_call_get_string(call, "block") == NULL &&
	    lrg_command_call_get_string(call, "entity") == NULL && !lrg_command_call_has_param(call, "train"))
	{
		job = craft_control_begin(self, "use", call, step_use, 30.0);
		job->phase = 2;
		job->number[1] = lrg_command_call_get_double(call, "seconds", 0.0);
		/* eaten or drunk with the head up: at a shelf the shelf would be used */
		if (lrg_command_call_get_boolean(call, "up", FALSE))
			self->client->pitch = 80.0;
		with_item(job, call);
		return;
	}
	if (lrg_command_call_get_string(call, "entity") != NULL)
	{
		if ((id = entity_of(self, call)) == 0)
			return;
	}
	else if (lrg_command_call_has_param(call, "train"))
	{
		gdouble yaw;
		guint train = (guint)MAX(lrg_command_call_get_int(call, "train", 0), 0);
		guint car = (guint)MAX(lrg_command_call_get_int(call, "car", 0), 0);
		gdouble at[3];

		if (!craft_client_trains_car_pose(self->client, train, car, at, &yaw))
		{
			lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_NOT_FOUND, "no such car is known here: see train_cars in the state");
			return;
		}
		job = craft_control_begin(self, "use", call, step_use, 90.0);
		job->train = train;
		job->car = car;
		job->number[0] = lrg_command_call_get_boolean(call, "sneak", FALSE) ? 1.0 : 0.0;
		craft_control_walk_to(&job->walk, at[0], at[1], at[2], 3.6);
		with_item(job, call);
		return;
	}
	else if (lrg_command_call_get_string(call, "block") != NULL && !lrg_command_call_has_param(call, "x") &&
	         !craft_control_nearest(self, lrg_command_call_get_string(call, "block"), 48, TRUE, cell) &&
	         craft_client_rv_find(self->client, lrg_command_call_get_string(call, "block"), 48.0, &rv, cell) &&
	         craft_client_rv_middle(self->client, rv, cell, mid))
	{
		/* a fitting of a camper or a train car */
	}
	else if (!cell_of(self, call, cell))
		return;
	job = craft_control_begin(self, "use", call, step_use, 90.0);
	job->entity = id;
	job->rv = rv;
	memcpy(job->cell, cell, sizeof(cell));
	job->number[0] = lrg_command_call_get_boolean(call, "sneak", FALSE) ? 1.0 : 0.0;
	job->number[1] = lrg_command_call_get_double(call, "seconds", 0.0);
	if (rv != 0)
		craft_control_walk_to(&job->walk, mid[0], floor(mid[1]), mid[2], 1.4);
	else
		craft_control_walk_to(&job->walk, cell[0] + 0.5, cell[1], cell[2] + 0.5, 1.4);
	with_item(job, call);
}

/* how high over @y (-3 to 1) a wheel stands at a column; G_MININT: none can,
 * for a wall, a drop, water or ground that is not loaded */
static gint
wheel_at(
	CraftClient *c,
	gint         x,
	gint         y,
	gint         z
){
	gint dy;

	for (dy = 1; dy >= -3; dy--)
	{
		guint16 under = lrg_voxel_world_get_voxel(c->world, x, y + dy - 1, z);
		gint k;

		if (!lrg_voxel_world_has_chunk(c->world, x >> CRAFT_CHUNK_SHIFT, (y + dy) >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT))
			return G_MININT;
		if (under == LRG_VOXEL_AIR)
			continue;
		if (lrg_voxel_block_registry_is_fluid(c->registry, under))
			return G_MININT;
		if (!lrg_voxel_block_registry_is_collidable(c->registry, under))
			continue;
		for (k = 0; k < 2; k++)
		{
			guint16 over = lrg_voxel_world_get_voxel(c->world, x, y + dy + k, z);

			if (over != LRG_VOXEL_AIR && (lrg_voxel_block_registry_is_collidable(c->registry, over) || lrg_voxel_block_registry_is_fluid(c->registry, over)))
				return G_MININT;
		}
		return dy;
	}
	return G_MININT;
}

/**
 * craft_control_open_road: (skip)
 * @c: the client
 * @from: (array fixed-size=3): where a vehicle stands
 * @yaw: a heading, degrees
 * @most: how far to look
 *
 * How far something two blocks wide gets that way over the ground: up one
 * block at a time, down three, through no water and no wood (0.121).
 *
 * Returns: blocks
 */
gdouble
craft_control_open_road(
	CraftClient   *c,
	const gdouble *from,
	gdouble        yaw,
	gdouble        most
){
	gdouble a = yaw * G_PI / 180.0;
	gdouble fx = -sin(a);
	gdouble fz = -cos(a);
	gint y = (gint)floor(from[1] + 0.2);
	gdouble d;

	for (d = 1.0; d < most; d += 1.0)
	{
		static const gdouble wide[3] = { 0.0, 0.9, -0.9 };
		gint level = G_MININT;
		guint i;

		for (i = 0; i < 3; i++)
		{
			gint dy = wheel_at(c, (gint)floor(from[0] + fx * d - fz * wide[i]), y, (gint)floor(from[2] + fz * d + fx * wide[i]));

			if (dy == G_MININT)
				return d - 1.0;
			level = MAX(level, dy);
		}
		y += level;
	}
	return most;
}

/* the heading a driver takes: the one wanted when that is open, else the
 * nearest to it that is open for longer */
static gdouble
best_heading(
	CraftClient *c,
	gdouble      want,
	gdouble      now,
	gdouble     *open
){
	gdouble best = -G_MAXDOUBLE;
	gdouble out = want;
	gint i;

	for (i = -11; i <= 12; i++)
	{
		gdouble yaw = want + i * 15.0;
		gdouble free_ = craft_control_open_road(c, c->vstate.pos, yaw, 26.0);
		gdouble turn = fabs(fmod(yaw - now + 900.0, 360.0) - 180.0);
		/* (a turn costs, and so does going somewhere else) */
		gdouble worth = free_ - fabs(i * 15.0) * 0.1 - turn * 0.04;

		if (worth > best)
		{
			best = worth;
			out = yaw;
			*open = free_;
		}
	}
	return out;
}

/*
 * step_drive:
 *
 * At the wheel or the throttle, with the keys a player has.  A train keeps
 * its track; a vehicle is steered at the place, or for so many blocks just on,
 * over ground that is open (0.121: straight on, it went into the first cave),
 * and backs off when it gets no further.
 */
static CraftJobState
step_drive(
	CraftControl *self,
	CraftJob     *job,
	gdouble       dt
){
	CraftClient *c = self->client;
	gboolean train = c->train != 0 && c->train_driving;
	gdouble at[3] = { c->pos[0], c->pos[1], c->pos[2] };
	gdouble left;
	gdouble speed;
	gdouble most = job->number[2];
	gboolean stop;

	if (c->dead || (!train && (c->vehicle == 0 || !c->driving)))
	{
		job->why = g_strdup(c->dead ? "the player died" : "the player is not at the controls any more");
		return CRAFT_JOB_FAILED;
	}
	speed = fabs(train ? c->train_dash[0] : c->vstate.speed);
	/* how far it went, and how far is left */
	job->number[3] += hypot(at[0] - job->walk.goal[0], at[2] - job->walk.goal[2]);
	job->walk.goal[0] = at[0];
	job->walk.goal[2] = at[2];
	left = job->any ? hypot(job->number[0] - at[0], job->number[1] - at[2]) : job->number[0] - job->number[3];
	json_object_set_double_member(job->extra, "went", floor(job->number[3]));
	json_object_set_double_member(job->extra, "left", floor(MAX(left, 0.0)));
	/* it has been nearer: gone past (a track bends, a vehicle may turn yet) */
	if (job->any && train && left > job->walk.best + 25.0)
		left = 0.0;
	job->walk.best = MIN(job->walk.best, left);
	if (train)
	{
		/* a train takes long to stop */
		stop = job->phase == 9 || left <= speed * speed / 2.4 + 2.0;
		if (stop)
		{
			job->phase = 9;
			craft_control_action(c, CRAFT_KEY_BACK, 0.1);
			craft_control_action(c, CRAFT_KEY_JUMP, 0.1);
			return (speed < 0.1) ? CRAFT_JOB_DONE : CRAFT_JOB_GOES_ON;
		}
		if (c->train_backwards != job->closer)
		{
			if (speed > 0.15)
				craft_control_action(c, CRAFT_KEY_JUMP, 0.1);
			else if ((job->timer += dt) > 0.5)
			{
				craft_control_action(c, CRAFT_KEY_TRAIN_REVERSE, 0.0);
				job->timer = 0.0;
			}
			return CRAFT_JOB_GOES_ON;
		}
		if (speed < most * 0.92)
			craft_control_action(c, CRAFT_KEY_FORWARD, 0.05);
		else if (speed > most)
			craft_control_action(c, CRAFT_KEY_BACK, 0.05);
	}
	else
	{
		gdouble want = job->any ? atan2(-(job->number[0] - at[0]), -(job->number[1] - at[2])) * 180.0 / G_PI : c->vstate.yaw;
		gdouble open = 26.0;
		gdouble off;

		/* (on land: a boat and an aircraft have no road; and not for the last few
		 * blocks, which may end at a wall) */
		if (c->vspec != NULL && c->vspec->mode == CRAFT_VEHICLE_LAND && (!job->any || left > 12.0))
			want = best_heading(c, want, c->vstate.yaw, &open);
		off = fmod(want - c->vstate.yaw + 900.0, 360.0) - 180.0;

		/* backing off from what it ran into, the wheel the other way */
		if (job->phase == 1)
		{
			craft_control_action(c, CRAFT_KEY_BACK, 0.05);
			craft_control_action(c, (job->tries % 2 == 0) ? CRAFT_KEY_LEFT : CRAFT_KEY_RIGHT, 0.05);
			if ((job->timer += dt) > 1.6)
			{
				job->phase = 0;
				job->timer = 0.0;
			}
			return CRAFT_JOB_GOES_ON;
		}
		stop = job->phase == 9 || left <= 3.0;
		if (stop)
		{
			job->phase = 9;
			craft_control_action(c, CRAFT_KEY_JUMP, 0.1);
			return (speed < 0.3) ? CRAFT_JOB_DONE : CRAFT_JOB_GOES_ON;
		}
		if (fabs(off) > 5.0)
			craft_control_action(c, off > 0.0 ? CRAFT_KEY_LEFT : CRAFT_KEY_RIGHT, 0.04);
		/* slower into a bend and near the place */
		most = MIN(most, MAX(3.0, MIN(MIN(left * 0.8, open * 0.6), 24.0 - fabs(off) * 0.25)));
		if (speed < most)
			craft_control_action(c, CRAFT_KEY_FORWARD, 0.05);
		else if (speed > most + 2.0)
			craft_control_action(c, CRAFT_KEY_JUMP, 0.05);
	}
	/* no further? */
	/* (by the ground it covers: pushing at a tree its wheels still turn a
	 * little, and it stood there for good) */
	if (!train && hypot(at[0] - job->was[0], at[2] - job->was[1]) > 2.0)
	{
		job->was[0] = at[0];
		job->was[1] = at[2];
		job->walk.stuck = 0.0;
	}
	else if (!train || speed < 0.4)
		job->walk.stuck += dt;
	else
		job->walk.stuck = 0.0;
	if (job->walk.stuck > (train ? 12.0 : 3.5))
	{
		job->walk.stuck = 0.0;
		if (train || ++job->tries > 7)
		{
			gdouble fuel = train ? c->train_dash[3] : c->vfuel;

			job->why = g_strdup_printf("it does not go on from %.0f %.0f%s", at[0], at[2], fuel <= 0.0 && (train || c->vtank > 0.0) ? ": no fuel" : "");
			return CRAFT_JOB_FAILED;
		}
		job->phase = 1;
		job->timer = 0.0;
	}
	return CRAFT_JOB_GOES_ON;
}

static void
on_drive(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;
	CraftClient *c = self->client;
	CraftJob *job;
	gboolean place = lrg_command_call_has_param(call, "x") && lrg_command_call_has_param(call, "z");
	gdouble x = lrg_command_call_get_double(call, "x", 0.0);
	gdouble z = lrg_command_call_get_double(call, "z", 0.0);
	gdouble blocks = lrg_command_call_get_double(call, "blocks", 0.0);
	gboolean back = blocks < 0.0;

	WORLD_OR_LEAVE;
	if (!(c->train != 0 && c->train_driving) && !(c->vehicle != 0 && c->driving))
	{
		lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_NOT_FOUND, "the player is at no controls: use a vehicle or a locomotive first");
		return;
	}
	if (!place && blocks == 0.0)
	{
		lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_NOT_FOUND, "say where to (x and z), or how many blocks");
		return;
	}
	if (place && c->train != 0)
	{
		/* which end of the train it is at */
		gdouble pos[3];
		gdouble yaw;

		if (craft_client_trains_car_pose(c, c->train, 0, pos, &yaw))
			back = -sin(yaw * G_PI / 180.0) * (x - pos[0]) - cos(yaw * G_PI / 180.0) * (z - pos[2]) < 0.0;
	}
	job = craft_control_begin(self, "drive", call, step_drive, lrg_command_call_get_double(call, "seconds", 180.0));
	job->any = place;
	job->closer = back;
	job->number[0] = place ? x : fabs(blocks);
	job->number[1] = z;
	job->number[2] = CLAMP(lrg_command_call_get_double(call, "speed", 14.0), 1.0, 60.0);
	job->walk.goal[0] = c->pos[0];
	job->walk.goal[2] = c->pos[2];
	job->was[0] = c->pos[0];
	job->was[1] = c->pos[2];
	job->walk.best = G_MAXDOUBLE;
}

static void
on_place(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;
	CraftJob *job;
	gint cell[3];
	guint nth = 0;
	guint16 id = LRG_VOXEL_AIR;

	WORLD_OR_LEAVE;
	if (!lrg_command_call_has_param(call, "x"))
	{
		const gchar *what = lrg_command_call_get_string(call, "with");
		const CraftItemDef *def = (what != NULL && *what != '\0')
		                          ? craft_item_registry_get(self->client->items, craft_item_registry_lookup(self->client->items, what)) : NULL;

		id = (def != NULL) ? def->block : block_held(self->client);
		if (!craft_control_room_for(self->client, id, &nth, cell))
		{
			lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_NOT_FOUND, "no free ground within reach: say x, y and z");
			return;
		}
	}
	else if (!cell_of(self, call, cell))
		return;
	job = craft_control_begin(self, "place", call, step_place, 60.0);
	{
		JsonArray *at = json_array_new();
		guint i;

		for (i = 0; i < 3; i++)
			json_array_add_int_element(at, cell[i]);
		json_object_set_array_member(job->extra, "cell", at);
	}
	job->any = !lrg_command_call_has_param(call, "x");
	job->done = nth;
	with_item(job, call);
	memcpy(job->cell, cell, sizeof(cell));
	craft_control_walk_to(&job->walk, cell[0] + 0.5, cell[1], cell[2] + 0.5, 2.4);
}

static void
on_fight(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;
	CraftJob *job;
	guint id;

	WORLD_OR_LEAVE;
	id = entity_of(self, call);
	if (id == 0)
		return;
	job = craft_control_begin(self, "fight", call, step_fight, lrg_command_call_get_double(call, "seconds", 60.0));
	job->entity = id;
	job->breaks_at = lrg_command_call_get_double(call, "until_health", 0.0);
	with_item(job, call);
}

/* where the screen shows a stack of @item, with @own only what one carries and
 * not what lies in the open window; FALSE when it does not */
static gboolean
shown(
	guint16  item,
	gboolean own,
	gfloat  *x,
	gfloat  *y
){
	const GArray *slots = craft_input_slots();
	guint i;

	for (i = 0; slots != NULL && i < slots->len; i++)
	{
		const CraftScreenSlot *s = &g_array_index(slots, CraftScreenSlot, i);

		if (s->item == item && !(own && s->box >= 0))
		{
			*x = s->x + s->size / 2.0f;
			*y = s->y + s->size / 2.0f;
			return TRUE;
		}
	}
	return FALSE;
}

/*
 * step_stow:
 *
 * With the grid inventory: takes a stack and puts it into the first cell of
 * a part of it that has room for it, by its caption.
 */
static CraftJobState
step_stow(
	CraftControl *self,
	CraftJob     *job,
	gdouble       dt
){
	CraftClient *c = self->client;
	gfloat x = 0.0f;
	gfloat y = 0.0f;

	job->timer += dt;
	switch (job->phase)
	{
	case 0:
		if (!c->inventory_open)
			craft_control_action(c, CRAFT_KEY_INVENTORY, 0.0);
		job->phase = 1;
		job->timer = 0.0;
		return CRAFT_JOB_GOES_ON;
	case 1:
		if (job->timer < 0.3)
			return CRAFT_JOB_GOES_ON;
		if (!shown(job->block, FALSE, &x, &y))
		{
			job->why = g_strdup("the inventory does not show it");
			return CRAFT_JOB_FAILED;
		}
		craft_input_point(x, y);
		job->phase = 2;
		return CRAFT_JOB_GOES_ON;
	case 2:
		craft_input_hold(CRAFT_INPUT_MOUSE_BASE + MOUSE_BUTTON_LEFT, 0.0);
		job->phase = 3;
		job->timer = 0.0;
		return CRAFT_JOB_GOES_ON;
	case 3:
	{
		const GArray *texts = craft_input_texts();
		gint cell = 0;
		gint scale = craft_client_grid_scale(c, &cell);
		guint i;

		if (job->timer < 0.6)
			return CRAFT_JOB_GOES_ON;
		/* the cells begin under the caption: one after another is tried */
		for (i = 0; texts != NULL && i < texts->len; i++)
		{
			const CraftScreenText *t = &g_array_index(texts, CraftScreenText, i);

			if (g_ascii_strncasecmp(t->text, job->what, strlen(job->what)) == 0)
			{
				craft_input_point(t->x + (gfloat)((job->tries % 3u) * (guint)cell) + cell / 2.0f,
				                  t->y + 10.0f * scale + (gfloat)((job->tries / 3u) * (guint)cell) + cell / 2.0f);
				job->phase = 4;
				job->timer = 0.0;
				return CRAFT_JOB_GOES_ON;
			}
		}
		job->why = g_strdup_printf("the inventory has no \"%s\"", job->what);
		return CRAFT_JOB_FAILED;
	}
	case 4:
		craft_input_hold(CRAFT_INPUT_MOUSE_BASE + MOUSE_BUTTON_LEFT, 0.0);
		job->phase = 5;
		job->timer = 0.0;
		return CRAFT_JOB_GOES_ON;
	case 5:
		if (job->timer < 0.6)
			return CRAFT_JOB_GOES_ON;
		if (!craft_item_stack_is_empty(&c->cursor) && ++job->tries < 9)
		{
			job->phase = 3;
			return CRAFT_JOB_GOES_ON;
		}
		if (!craft_item_stack_is_empty(&c->cursor))
			job->why = g_strdup("there is no room for it");
		craft_control_action(c, CRAFT_KEY_INVENTORY, 0.0);
		job->phase = 6;
		job->timer = 0.0;
		return CRAFT_JOB_GOES_ON;
	default:
		if (job->timer < 0.4)
			return CRAFT_JOB_GOES_ON;
		return (job->why == NULL) ? CRAFT_JOB_DONE : CRAFT_JOB_FAILED;
	}
}

static void
on_stow(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;
	const gchar *item = lrg_command_call_get_string(call, "item");
	const gchar *into = lrg_command_call_get_string(call, "into");
	CraftJob *job;

	WORLD_OR_LEAVE;
	if (!self->client->grid_on)
	{
		lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_REFUSED, "this mode's inventory has no parts to put things in");
		return;
	}
	if (craft_control_count(self, item) == 0)
	{
		lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_NOT_FOUND, "the player carries no %s", item);
		return;
	}
	job = craft_control_begin(self, "stow", call, step_stow, 30.0);
	job->block = craft_item_registry_lookup(self->client->items, item);
	job->what = g_strdup((into != NULL) ? into : "Secure container");
}

/* the first thing carried that burns */
static guint16
fuel_carried(
	CraftControl *self
){
	static const gchar *const burns[] = { "coal", "charcoal", "*_planks", "stick", "*_log", NULL };
	CraftClient *c = self->client;
	guint k;
	guint i;

	for (k = 0; burns[k] != NULL; k++)
		for (i = 0; i < CRAFT_CLIENT_INV_SLOTS; i++)
			if (!craft_item_stack_is_empty(&c->inv[i]) &&
			    g_pattern_match_simple(burns[k], craft_item_registry_get(c->items, c->inv[i].item)->name))
				return c->inv[i].item;
	return CRAFT_ITEM_NONE;
}

/* the mouse onto a slot of the open window */
static void
points_at_only(
	const CraftScreenSlot *slot
){
	craft_input_point(slot->x + slot->size / 2.0f, slot->y + slot->size / 2.0f);
}

/* and for a shift click */
static void
points_at(
	const CraftScreenSlot *slot
){
	craft_input_point(slot->x + slot->size / 2.0f, slot->y + slot->size / 2.0f);
	craft_input_hold(KEY_LEFT_SHIFT, 5.0);
}

/*
 * step_smelt:
 *
 * The furnace's window is open: what is to be smelted goes in with a shift
 * click, then fuel, and what came of it is taken out the same way.  Its time
 * runs from here on, not from the start of the way there (0.102).
 *
 * What is in it already comes out first: an ingot of tin was left where the
 * iron was to come out, and nothing melts then; it stood before it until its
 * time was over, twice.  And nothing stays behind: a shift click puts the whole
 * stack of coal in, and fifteen pieces of it were left there each time.
 */
static CraftJobState
step_smelt(
	CraftControl *self,
	CraftJob     *job,
	gdouble       dt
){
	CraftClient *c = self->client;
	guint16 fuel;
	gfloat x = 0.0f;
	gfloat y = 0.0f;

	job->timer += dt;
	if (job->phase == 10)
		return (job->timer > 0.4) ? CRAFT_JOB_DONE : CRAFT_JOB_GOES_ON;
	if (job->phase > 0 && g_strcmp0(c->container_kind, "furnace") != 0)
	{
		job->why = g_strdup("the furnace's window is shut");
		return CRAFT_JOB_FAILED;
	}
	switch (job->phase)
	{
	case 0:
		if (g_strcmp0(c->container_kind, "furnace") == 0)
		{
			job->phase = 1;
			job->limit = job->took + 30.0 + 1.2 * job->piece * job->count;
			job->number[0] = craft_control_count(self, job->what);
		}
		else if (job->timer > 2.0)
		{
			job->why = g_strdup_printf("the furnace does not open: the crosshair is on %s%s%s%s", c->has_target ? lrg_voxel_block_registry_get_name(c->registry, c->target.id) : "nothing",
			                           craft_client_key_down(c, CRAFT_KEY_SNEAK) ? ", sneaking" : "", c->inventory_open ? ", the inventory is open" : "",
			                           c->container_kind != NULL ? ", another window is open" : "");
			return CRAFT_JOB_FAILED;
		}
		job->timer = (job->phase == 1) ? 0.0 : job->timer;
		return CRAFT_JOB_GOES_ON;
	case 1:
		if (job->timer < 0.3)
			return CRAFT_JOB_GOES_ON;
		if (job->empties)
		{
			job->phase = 13;
			job->timer = 0.0;
			return CRAFT_JOB_GOES_ON;
		}
		/* what lies in it from another time comes out first: it is in the way,
		 * or it is just what is wanted */
		if (job->tries < 4)
		{
			gint old = !craft_item_stack_is_empty(&c->container[2]) ? 2 :
			           (!craft_item_stack_is_empty(&c->container[0]) && c->container[0].item != job->block) ? 0 : -1;

			if (craft_input_box_slot(old) != NULL)
			{
				points_at(craft_input_box_slot(old));
				job->tries++;
				job->phase = 11;
				job->timer = 0.0;
				return CRAFT_JOB_GOES_ON;
			}
		}
		if (craft_control_count(self, job->what) >= (gint)(job->number[0] + job->count))
		{
			job->phase = 13;
			job->timer = 0.0;
			return CRAFT_JOB_GOES_ON;
		}
		/* what it is made of (not what lies in the furnace already) */
		if (shown(job->block, TRUE, &x, &y))
		{
			craft_input_point(x, y);
			if (job->halves)
				job->phase = 16;
			else
			{
				craft_input_hold(KEY_LEFT_SHIFT, 5.0);
				job->phase = 2;
			}
		}
		else
			job->phase = 4;
		job->timer = 0.0;
		return CRAFT_JOB_GOES_ON;
	case 2:
	case 5:
	case 8:
	case 11:
	case 14:
		/* (the mouse is there since the last frame) */
		craft_input_hold(CRAFT_INPUT_MOUSE_BASE + MOUSE_BUTTON_LEFT, 0.0);
		job->phase++;
		job->timer = 0.0;
		return CRAFT_JOB_GOES_ON;
	case 3:
	case 6:
	case 9:
	case 12:
	case 15:
		if (job->timer < 0.5)
			return CRAFT_JOB_GOES_ON;
		craft_input_release(KEY_LEFT_SHIFT);
		job->phase = (job->phase == 3) ? 4 : (job->phase == 12) ? 1 : (job->phase == 15) ? 13 : 7;
		job->timer = 0.0;
		return CRAFT_JOB_GOES_ON;
	/* half of a stack, for a second fire is to have the rest (0.112): the right
	 * button takes it up, the left one lays it into the furnace */
	case 16:
	case 20:
		craft_input_hold(CRAFT_INPUT_MOUSE_BASE + MOUSE_BUTTON_RIGHT, 0.0);
		job->phase++;
		job->timer = 0.0;
		return CRAFT_JOB_GOES_ON;
	case 17:
	case 21:
		if (job->timer < 0.35)
			return CRAFT_JOB_GOES_ON;
		{
			const CraftScreenSlot *slot = craft_input_box_slot((job->phase == 17) ? 0 : 1);

			if (slot != NULL)
				points_at_only(slot);
		}
		job->phase++;
		job->timer = 0.0;
		return CRAFT_JOB_GOES_ON;
	case 18:
	case 22:
		craft_input_hold(CRAFT_INPUT_MOUSE_BASE + MOUSE_BUTTON_LEFT, 0.0);
		job->phase++;
		job->timer = 0.0;
		return CRAFT_JOB_GOES_ON;
	case 19:
	case 23:
		if (job->timer < 0.35)
			return CRAFT_JOB_GOES_ON;
		job->phase = (job->phase == 19) ? 4 : 7;
		job->timer = 0.0;
		return CRAFT_JOB_GOES_ON;
	case 13:
		/* done: the rest of the ore and of the fuel goes back into the bag */
		{
			gint left = (job->empties && !craft_item_stack_is_empty(&c->container[2])) ? 2 :
			            !craft_item_stack_is_empty(&c->container[0]) ? 0 : !craft_item_stack_is_empty(&c->container[1]) ? 1 : -1;

			if (craft_input_box_slot(left) != NULL && job->sides < (job->empties ? 5u : 3u))
			{
				points_at(craft_input_box_slot(left));
				job->sides++;
				job->phase = 14;
			}
			else
			{
				craft_control_action(c, CRAFT_KEY_INVENTORY, 0.0);
				job->phase = 10;
			}
		}
		job->timer = 0.0;
		return CRAFT_JOB_GOES_ON;
	case 4:
		/* fuel, when there is none in it */
		fuel = fuel_carried(self);
		if (!craft_item_stack_is_empty(&c->container[1]) || c->container_burn > 0.0)
			job->phase = 7;
		else if (fuel != CRAFT_ITEM_NONE && shown(fuel, TRUE, &x, &y))
		{
			craft_input_point(x, y);
			if (job->halves)
				job->phase = 20;
			else
			{
				craft_input_hold(KEY_LEFT_SHIFT, 5.0);
				job->phase = 5;
			}
		}
		else
		{
			job->why = g_strdup("nothing carried burns: it wants coal, charcoal or wood");
			return CRAFT_JOB_FAILED;
		}
		job->timer = 0.0;
		return CRAFT_JOB_GOES_ON;
	default:
		/* (it burns: it needs nobody to look on, 0.105) */
		if (job->leaves && c->container_burn > 0.0 && !craft_item_stack_is_empty(&c->container[0]))
		{
			craft_control_action(c, CRAFT_KEY_INVENTORY, 0.0);
			job->phase = 10;
			job->timer = 0.0;
			return CRAFT_JOB_GOES_ON;
		}
		/* until enough is done, or all of it; and what is done by the end of its
		 * time is not left in it */
		if (craft_control_count(self, job->what) >= (gint)(job->number[0] + job->count))
		{
			job->phase = 13;
			job->timer = 0.0;
			return CRAFT_JOB_GOES_ON;
		}
		if (!craft_item_stack_is_empty(&c->container[2]) &&
		    (c->container[2].count + craft_control_count(self, job->what) >= (gint)(job->number[0] + job->count) || craft_item_stack_is_empty(&c->container[0]) ||
		     job->took > job->limit - 4.0))
		{
			if (craft_input_box_slot(2) != NULL)
			{
				points_at(craft_input_box_slot(2));
				job->phase = 8;
				job->timer = 0.0;
			}
			return CRAFT_JOB_GOES_ON;
		}
		if (craft_item_stack_is_empty(&c->container[0]) && craft_item_stack_is_empty(&c->container[2]) && job->timer > 3.0)
		{
			job->why = g_strdup("nothing is left in it to smelt");
			return CRAFT_JOB_FAILED;
		}
		if (c->container_burn <= 0.0 && craft_item_stack_is_empty(&c->container[1]) && job->timer > 3.0)
			job->phase = 4;
		return CRAFT_JOB_GOES_ON;
	}
}

static void
on_smelt(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;
	CraftClient *c = self->client;
	const gchar *item = lrg_command_call_get_string(call, "item");
	GPtrArray *ways;
	guint gives = 1;
	gdouble piece = 10.0;
	guint16 from = CRAFT_ITEM_NONE;
	const gchar *way;
	CraftJob *job;
	gint cell[3];
	guint i;

	WORLD_OR_LEAVE;
	ways = (c->recipe_index != NULL) ? craft_recipe_index_making(c->recipe_index, item) : NULL;
	/* what is carried that becomes it */
	for (i = 0; ways != NULL && from == CRAFT_ITEM_NONE && i < ways->len; i++)
	{
		const CraftRecipeEntry *e = g_ptr_array_index(ways, i);
		const CraftRecipePart *part = (e->inputs->len > 0) ? g_ptr_array_index(e->inputs, 0) : NULL;
		guint k;

		if (e->kind != CRAFT_RECIPE_KIND_SMELT || part == NULL)
			continue;
		/* (one piece of hematite is two ingots) */
		piece = (e->seconds > 0.0) ? e->seconds : 10.0;
		gives = (e->outputs->len > 0) ? MAX(((CraftRecipePart *)g_ptr_array_index(e->outputs, 0))->count, 1u) : 1;
		for (k = 0; k < CRAFT_CLIENT_INV_SLOTS; k++)
		{
			const gchar *name = craft_item_stack_is_empty(&c->inv[k]) ? NULL : craft_item_registry_get(c->items, c->inv[k].item)->name;
			const GPtrArray *m = (part->name[0] == '#') ? craft_recipe_index_tag_members(c->recipe_index, part->name + 1) : NULL;
			guint j;

			if (name == NULL)
				continue;
			if (g_strcmp0(name, part->name) == 0)
				from = c->inv[k].item;
			for (j = 0; m != NULL && j < m->len; j++)
				if (g_strcmp0(name, g_ptr_array_index((GPtrArray *)m, j)) == 0)
					from = c->inv[k].item;
		}
	}
	way = lrg_command_call_get_string(call, "do");
	if (way != NULL && way[0] != '\0' && strcmp(way, "leave") != 0 && strcmp(way, "fetch") != 0)
	{
		lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_INVALID_PARAMS, "do is leave or fetch, not %s", way);
		return;
	}
	if (from == CRAFT_ITEM_NONE && g_strcmp0(way, "fetch") != 0)
	{
		lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_NOT_FOUND, "nothing carried smelts into %s (see recipe)", item);
		return;
	}
	/* (this one: where there are two, each is emptied of its own, 0.112) */
	if (lrg_command_call_has_param(call, "x") && lrg_command_call_has_param(call, "y") && lrg_command_call_has_param(call, "z"))
	{
		cell[0] = (gint)floor(lrg_command_call_get_double(call, "x", 0.0));
		cell[1] = (gint)floor(lrg_command_call_get_double(call, "y", 0.0));
		cell[2] = (gint)floor(lrg_command_call_get_double(call, "z", 0.0));
		if (g_strcmp0(lrg_voxel_block_registry_get_name(c->registry, lrg_voxel_world_get_voxel(c->world, cell[0], cell[1], cell[2])), "furnace") != 0)
		{
			lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_NOT_FOUND, "no furnace stands at %d %d %d", cell[0], cell[1], cell[2]);
			return;
		}
	}
	else if (!craft_control_nearest(self, "furnace", 32, TRUE, cell))
	{
		lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_NOT_FOUND, "no furnace within 32 blocks");
		return;
	}
	i = (guint)CLAMP(lrg_command_call_get_int(call, "count", 1), 1, 64);
	/* (0.97) no more than there is of it: with two sand it stood a minute and a
	 * half before the furnace waiting for the third glass */
	{
		const CraftItemDef *in = craft_item_registry_get(c->items, from);

		if (in != NULL)
			i = MIN(i, (guint)MAX(craft_control_count(self, in->name), 1) * gives);
	}
	job = craft_control_begin(self, "smelt", call, step_use, 150.0);
	memcpy(job->cell, cell, sizeof(cell));
	craft_control_walk_to(&job->walk, cell[0] + 0.5, cell[1], cell[2] + 0.5, 1.4);
	job->then = step_smelt;
	job->then_what = g_strdup(item);
	job->piece = piece;
	job->block_then = from;
	job->count = i;
	job->leaves = g_strcmp0(way, "leave") == 0;
	job->empties = g_strcmp0(way, "fetch") == 0;
	job->halves = job->leaves && !c->grid_on && lrg_command_call_get_boolean(call, "half", FALSE);
}

static void
on_craft(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;
	CraftClient *c = self->client;
	const gchar *item = lrg_command_call_get_string(call, "item");
	GPtrArray *ways;
	const CraftRecipeEntry *best = NULL;
	guint best_lacks = G_MAXUINT;
	CraftJob *job;
	guint i;

	WORLD_OR_LEAVE;
	ways = (c->recipe_index != NULL) ? craft_recipe_index_making(c->recipe_index, item) : NULL;
	/* the way the player lacks least for */
	for (i = 0; ways != NULL && i < ways->len; i++)
	{
		const CraftRecipeEntry *e = g_ptr_array_index(ways, i);
		guint lacks = 0;
		guint k;

		if (e->kind != CRAFT_RECIPE_KIND_SHAPED && e->kind != CRAFT_RECIPE_KIND_SHAPELESS)
			continue;
		for (k = 0; k < e->inputs->len; k++)
		{
			const CraftRecipePart *part = g_ptr_array_index(e->inputs, k);
			gint have = 0;

			if (part->name[0] == '#')
			{
				const GPtrArray *m = craft_recipe_index_tag_members(c->recipe_index, part->name + 1);
				guint j;

				for (j = 0; m != NULL && j < m->len; j++)
					have += craft_control_count(self, g_ptr_array_index((GPtrArray *)m, j));
			}
			else
				have = craft_control_count(self, part->name);
			lacks += (have < (gint)part->count) ? part->count - (guint)have : 0;
		}
		if (lacks < best_lacks)
		{
			best = e;
			best_lacks = lacks;
		}
	}
	if (best == NULL)
	{
		lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_NOT_FOUND, "%s is not made in a crafting grid (see recipe)", item);
		return;
	}
	job = craft_control_begin(self, "craft", call, step_craft, 60.0);
	job->what = g_strdup(item);
	job->block = (guint16)best->index;
	job->count = (guint)CLAMP(lrg_command_call_get_int(call, "count", 1), 1, 640);
}

static void
on_hold(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;

	WORLD_OR_LEAVE;
	craft_control_begin(self, "hold", call, step_hold, 12.0)->what = g_strdup(lrg_command_call_get_string(call, "item"));
}

static void
on_key(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;
	const gchar *name = lrg_command_call_get_string(call, "key");
	gdouble seconds = CLAMP(lrg_command_call_get_double(call, "seconds", 0.0), 0.0, 120.0);
	gint code = -1;
	guint k;

	(void)command;
	/* what a key is for ("jump", "use"), or the key itself ("ESCAPE") */
	for (k = 0; k < CRAFT_N_KEYS && code < 0; k++)
		if (g_strcmp0(craft_client_key_option((CraftKey)k) + strlen("client.controls.keys."), name) == 0)
			code = self->client->keys[k];
	if (code < 0)
		code = craft_client_key_code(name);
	if (code <= 0)
	{
		lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_NOT_FOUND, "no key and no action is called %s", name);
		return;
	}
	(void)craft_control_begin(self, "key", call, step_wait, seconds + 5.0);
	self->job->number[0] = seconds + 0.25;
	craft_input_hold(code, seconds);
}

static void
on_click(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;
	const gchar *text = lrg_command_call_get_string(call, "text");
	const gchar *item = lrg_command_call_get_string(call, "item");
	const gchar *button = lrg_command_call_get_string(call, "button");
	gint nth = (gint)lrg_command_call_get_int(call, "nth", 1);
	gint x = (gint)lrg_command_call_get_double(call, "x", -1.0);
	gint y = (gint)lrg_command_call_get_double(call, "y", -1.0);
	CraftJob *job;
	guint i;

	(void)command;
	if (text != NULL)
	{
		const GArray *texts = craft_input_texts();
		gint pass;

		/* the very words first, then words that hold them */
		for (pass = 0; pass < 2 && x < 0; pass++)
			for (i = 0; texts != NULL && i < texts->len && x < 0; i++)
			{
				const CraftScreenText *t = &g_array_index(texts, CraftScreenText, i);

				if ((pass == 0) ? g_ascii_strcasecmp(t->text, text) == 0 : strstr(t->text, text) != NULL)
					if (--nth == 0)
					{
						x = t->x + t->w / 2;
						y = t->y + t->size / 2;
					}
			}
	}
	else if (item != NULL)
	{
		const GArray *slots = craft_input_slots();
		const gboolean own = lrg_command_call_get_boolean(call, "own", FALSE);
		gint pass;

		/* (one's own things are drawn below what is in the box: the lowest of
		 * them.  Five ingots were taken back out of a desk by the click that was
		 * to put the other three in, 0.98) */
		for (i = 0; own && slots != NULL && i < slots->len; i++)
		{
			const CraftScreenSlot *s = &g_array_index(slots, CraftScreenSlot, i);
			const CraftItemDef *def = (s->item != CRAFT_ITEM_NONE) ? craft_item_registry_get(self->client->items, s->item) : NULL;

			if (def != NULL && s->box < 0 && g_strcmp0(def->name, item) == 0 && s->y + s->size / 2 > y)
			{
				x = s->x + s->size / 2;
				y = s->y + s->size / 2;
			}
		}
		/* (what lies in the open window before what one carries, whichever the
		 * screen draws first, 0.135) */
		for (pass = 0; !own && pass < 2 && x < 0; pass++)
			for (i = 0; slots != NULL && i < slots->len && x < 0; i++)
			{
				const CraftScreenSlot *s = &g_array_index(slots, CraftScreenSlot, i);
				const CraftItemDef *def = (s->item != CRAFT_ITEM_NONE) ? craft_item_registry_get(self->client->items, s->item) : NULL;

				if (def != NULL && (s->box >= 0) == (pass == 0) && g_strcmp0(def->name, item) == 0 && --nth == 0)
				{
					x = s->x + s->size / 2;
					y = s->y + s->size / 2;
				}
			}
	}
	if (x < 0 || y < 0)
	{
		lrg_command_call_return_new_error(call, LRG_COMMAND_ERROR_NOT_FOUND, "the screen does not show %s", text != NULL ? text : item != NULL ? item : "that");
		return;
	}
	job = craft_control_begin(self, "click", call, step_click, 10.0);
	job->cell[0] = x;
	job->cell[1] = y;
	job->entity = (g_strcmp0(button, "right") == 0) ? MOUSE_BUTTON_RIGHT : (g_strcmp0(button, "middle") == 0) ? MOUSE_BUTTON_MIDDLE : MOUSE_BUTTON_LEFT;
	job->number[0] = lrg_command_call_get_boolean(call, "shift", FALSE) ? 1.0 : 0.0;
	job->count = (guint)CLAMP(lrg_command_call_get_int(call, "times", 1), 1, 64);
}

static void
on_type(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	(void)command;
	(void)user_data;
	craft_input_type(lrg_command_call_get_string(call, "text"));
	answer_ok(call);
}

static void
on_scroll(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;

	(void)command;
	craft_input_turn_wheel((gfloat)lrg_command_call_get_double(call, "by", -1.0));
	self->wheel = 2;
	answer_ok(call);
}

static void
on_say(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;

	WORLD_OR_LEAVE;
	craft_client_send(self->client, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", lrg_command_call_get_string(call, "text")));
	(void)craft_control_begin(self, "say", call, step_wait, 10.0);
	self->job->number[0] = lrg_command_call_get_double(call, "seconds", 0.5);
}

static void
on_wait(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;
	gdouble seconds = CLAMP(lrg_command_call_get_double(call, "seconds", 1.0), 0.0, 600.0);
	CraftJob *job;

	WORLD_OR_LEAVE;
	job = craft_control_begin(self, "wait", call, step_wait, seconds + 10.0);
	job->number[0] = seconds;
	job->what = g_strdup(lrg_command_call_get_string(call, "said"));
}

static void
on_respawn(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;

	WORLD_OR_LEAVE;
	(void)craft_control_begin(self, "respawn", call, step_respawn, 20.0);
}

/**
 * craft_control_add_acts: (skip)
 * @self: the control surface
 *
 * Registers everything that can be done.
 */
void
craft_control_add_acts(
	CraftControl *self
){
	static const gchar *const buttons[] = { "left", "right", "middle", NULL };
	const LrgCommandFlags late = LRG_COMMAND_FLAG_ASYNC;
	const LrgCommandParamFlags must = LRG_COMMAND_PARAM_FLAG_REQUIRED;
	const LrgCommandParamFlags may = LRG_COMMAND_PARAM_FLAG_NONE;
	const LrgCommandParamType number = LRG_COMMAND_PARAM_NUMBER;
	const LrgCommandParamType string = LRG_COMMAND_PARAM_STRING;
	LrgCommand *c;

#define CELL(C) G_STMT_START { \
		lrg_command_add_param_full((C), "x", number, may, "the cell's x"); \
		lrg_command_add_param_full((C), "y", number, may, "its y"); \
		lrg_command_add_param_full((C), "z", number, may, "its z"); \
		lrg_command_add_param_full((C), "block", string, may, "or the nearest block with this name (* for anything)"); \
	} G_STMT_END
#define WITH(C) lrg_command_add_param_full((C), "with", string, may, "the item to do it with, taken into the hand first")
#define SOMEBODY(C, F) lrg_command_add_param_full((C), "entity", string, (F), "an id from state, or the nearest of this kind, vehicle or lying item")
	c = craft_control_tool(self, "look", "Turns the head: to yaw and pitch (degrees; yaw 0 is north, -z; pitch up is positive), to a place or to a creature.", late, on_look);
	lrg_command_add_param_full(c, "yaw", number, may, "degrees");
	lrg_command_add_param_full(c, "pitch", number, may, "degrees, -89 to 89");
	lrg_command_add_param_full(c, "x", number, may, "or a place: x");
	lrg_command_add_param_full(c, "y", number, may, "y");
	lrg_command_add_param_full(c, "z", number, may, "z");
	SOMEBODY(c, may);
	c = craft_control_tool(self, "walk", "Walks to a cell, a block or a creature, round what is in the way; answers on arrival, or says why not. Without y: the ground at x and z.", late, on_walk);
	CELL(c);
	SOMEBODY(c, may);
	lrg_command_add_param_full(c, "within", number, may, "how near is there (1)");
	lrg_command_add_param_full(c, "seconds", number, may, "give up after (90)");
	lrg_command_add_param_full(c, "dig", LRG_COMMAND_PARAM_BOOLEAN, may, "where no way leads on, dig one");
	c = craft_control_tool(self, "dig", "Walks to a block, breaks it with what is held and picks up what falls; with `block` and `count` one after another.", late, on_dig);
	CELL(c);
	lrg_command_add_param_full(c, "count", LRG_COMMAND_PARAM_INT, may, "how many (1)");
	lrg_command_add_param_full(c, "vein", LRG_COMMAND_PARAM_BOOLEAN, may, "with `block`: and the rest of the vein the last one was in, up to 16");
	lrg_command_add_param_full(c, "straight", LRG_COMMAND_PARAM_BOOLEAN, may, "with x, y, z: a stair to it from where you stand, instead of walking over to it first (under a pond, say)");
	lrg_command_add_param_full(c, "seconds", number, may, "give up after (120)");
	WITH(c);
	c = craft_control_tool(self, "surface", "Out of a pit or a mine: digs a stair up until nothing is overhead and there is a way to walk on. Without a pickaxe it is a pillar of the rubble carried: a block a step to break instead of three.", late, on_surface);
	lrg_command_add_param_full(c, "rise", number, may, "and at least so many blocks higher: out of a canyon with walls all round");
	lrg_command_add_param_full(c, "seconds", number, may, "give up after (without: as long as the depth takes, four minutes at least and fifteen at most)");
	c = craft_control_tool(self, "use", "Walks to a block or a creature and presses use on it (opens a window, a door, a body; talks, trades, gets in). Without any: uses what is held.", late, on_use);
	CELL(c);
	SOMEBODY(c, may);
	lrg_command_add_param_full(c, "train", LRG_COMMAND_PARAM_INT, may, "a railway car instead: its train (state, train_cars)");
	lrg_command_add_param_full(c, "car", LRG_COMMAND_PARAM_INT, may, "which car of it (0, the front)");
	lrg_command_add_param_full(c, "sneak", LRG_COMMAND_PARAM_BOOLEAN, may, "while sneaking");
	lrg_command_add_param_full(c, "up", LRG_COMMAND_PARAM_BOOLEAN, may, "with nothing else: look up first, away from what could be used instead (to eat, drink or take medicine)");
	lrg_command_add_param_full(c, "seconds", number, may, "hold the key this long");
	WITH(c);
	c = craft_control_tool(self, "drive", "Drives what the player sits in, a vehicle or a train: to a place (x and z), or so many blocks on; and stops there.", late, on_drive);
	lrg_command_add_param_full(c, "x", number, may, "where to: its x (a train: as near as its track comes)");
	lrg_command_add_param_full(c, "z", number, may, "its z");
	lrg_command_add_param_full(c, "blocks", number, may, "or how far (a train: backwards when negative)");
	lrg_command_add_param_full(c, "speed", number, may, "at most, blocks a second");
	lrg_command_add_param_full(c, "seconds", number, may, "give up after (180)");
	c = craft_control_tool(self, "place", "Puts a block or a machine into a cell, against a neighbour; without a cell on the ground before the player.", late, on_place);
	lrg_command_add_param_full(c, "with", string, may, "what to put there (what is held)");
	lrg_command_add_param_full(c, "x", number, may, "the cell's x");
	lrg_command_add_param_full(c, "y", number, may, "its y");
	lrg_command_add_param_full(c, "z", number, may, "its z");
	c = craft_control_tool(self, "fight", "Goes after a creature and hits it, or shoots it with the gun in hand, until it is dead, and picks up what it leaves nearby.", late, on_fight);
	SOMEBODY(c, must);
	lrg_command_add_param_full(c, "seconds", number, may, "give up after (60)");
	lrg_command_add_param_full(c, "until_health", number, may, "leave the fight with this much health or less (0: to the end)");
	WITH(c);
	c = craft_control_tool(self, "craft", "Crafts an item in the inventory's grid, or at the nearest crafting table.", late, on_craft);
	lrg_command_add_param_full(c, "item", string, must, "the item");
	lrg_command_add_param_full(c, "count", LRG_COMMAND_PARAM_INT, may, "at least this many (1)");
	c = craft_control_tool(self, "smelt", "Smelts what is carried into an item in the nearest furnace, with fuel that is carried, and takes it out, with what is left of the ore and the fuel.", late, on_smelt);
	lrg_command_add_param_full(c, "item", string, must, "what it becomes");
	lrg_command_add_param_full(c, "count", LRG_COMMAND_PARAM_INT, may, "at least this many (1)");
	lrg_command_add_param_full(c, "do", string, may, "leave: fill and light it, and go; fetch: take out what is in it by now (ten seconds each, steel thirty)");
	lrg_command_add_param_full(c, "half", LRG_COMMAND_PARAM_BOOLEAN, may, "with leave: only half of the stack of ore and of the coal, for a second furnace has the rest");
	lrg_command_add_param_full(c, "x", number, may, "with y and z: in the furnace there, not in the nearest");
	lrg_command_add_param_full(c, "y", number, may, "its height");
	lrg_command_add_param_full(c, "z", number, may, "its z");
	c = craft_control_tool(self, "drop", "Throws away what is held (the whole stack), to make room.", late, on_drop);
	WITH(c);
	lrg_command_add_param_full(c, "one", LRG_COMMAND_PARAM_BOOLEAN, may, "only one of it");
	lrg_command_add_param_full(c, "keep", LRG_COMMAND_PARAM_INT, may, "with an item in with: stack after stack of it, until no more than this many are left");
	c = craft_control_tool(self, "stow", "Puts a stack into a part of the grid inventory (zombie and haul modes): the secure container, the backpack, the rig, the pockets.", late, on_stow);
	lrg_command_add_param_full(c, "item", string, must, "what");
	lrg_command_add_param_full(c, "into", string, may, "Secure container (as without), Backpack, Rig or Pockets");
	c = craft_control_tool(self, "hold", "Gets an item into the hand, out of the inventory if need be.", late, on_hold);
	lrg_command_add_param_full(c, "item", string, must, "the item");
	c = craft_control_tool(self, "key", "Presses a key: what it is for (jump, sneak, use, attack, inventory, swap_hands, drop...) or itself (ESCAPE, E, 1).", late, on_key);
	lrg_command_add_param_full(c, "key", string, must, "the action or the key");
	lrg_command_add_param_full(c, "seconds", number, may, "hold it this long (a tap)");
	c = craft_control_tool(self, "click", "Clicks in a window or a menu: on words it shows, on a stack, or at a place (see screen).", late, on_click);
	lrg_command_add_param_full(c, "text", string, may, "words the screen shows");
	lrg_command_add_param_full(c, "item", string, may, "or a stack of this item");
	lrg_command_add_param_full(c, "own", LRG_COMMAND_PARAM_BOOLEAN, may, "of what one carries, not of what lies in the box that is open");
	lrg_command_add_param_full(c, "nth", LRG_COMMAND_PARAM_INT, may, "which of several (1)");
	lrg_command_add_param_full(c, "x", number, may, "or pixels from the left");
	lrg_command_add_param_full(c, "y", number, may, "and from the top");
	lrg_command_param_set_choices(lrg_command_add_param_full(c, "button", string, may, "which button (left)"), buttons);
	lrg_command_add_param_full(c, "shift", LRG_COMMAND_PARAM_BOOLEAN, may, "with shift: a stack moves over at once");
	lrg_command_add_param_full(c, "times", LRG_COMMAND_PARAM_INT, may, "how often (1)");
	c = craft_control_tool(self, "type", "Types text into the field that has the keyboard.", LRG_COMMAND_FLAG_NONE, on_type);
	lrg_command_add_param_full(c, "text", string, must, "the text");
	c = craft_control_tool(self, "scroll", "Turns the mouse wheel.", LRG_COMMAND_FLAG_NONE, on_scroll);
	lrg_command_add_param_full(c, "by", number, may, "notches, up is positive (-1)");
	c = craft_control_tool(self, "say", "Says something in the chat, or runs a /command; answers with what the chat said then.", late, on_say);
	lrg_command_add_param_full(c, "text", string, must, "the line");
	lrg_command_add_param_full(c, "seconds", number, may, "listen this long (0.5)");
	c = craft_control_tool(self, "wait", "Waits; with `said`, until the chat says that.", late, on_wait);
	lrg_command_add_param_full(c, "seconds", number, may, "how long (1)");
	lrg_command_add_param_full(c, "said", string, may, "words to wait for");
	(void)craft_control_tool(self, "respawn", "Comes back after dying.", late, on_respawn);
#undef CELL
#undef SOMEBODY
}
