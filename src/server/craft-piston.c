/* craft-piston.c - pistons: blocks that push, and pull, other blocks (0.126)
 *
 * Copyright (C) 2027 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A piston is one block while it is in and two while it is out: its body and,
 * in the cell before it, its head.  Six blocks are bodies that are in (plain
 * and sticky, each along the ground, up and down), three are bodies that are
 * out, three are heads; those keep in bit 1 of their state whether they are
 * sticky.  Whether it is to be in or out is craft-gplstone.c's to say.
 *
 * A move is one change of all its cells at once (craft_region_apply_edits(),
 * as everything else), so wires, tracks and rooms learn of it, and nothing can
 * fall into a cell that is empty for a moment only and be lost.  Every cell is
 * told of as a block that went and one that came, which is also why nothing moves that has more
 * to it than its block and its state: no chest, no machine, no half of a
 * door.  Nor does anything go into or come out of somebody's claim or
 * hideout (craft_claims_link_allows()), and what nobody can break stays.
 *
 * All of it runs on the thread of the region it is in.
 */

#define G_LOG_DOMAIN "Librecraft"

#include "librecraft.h"
#include "craft-server-private.h"

#include <math.h>
#include <string.h>

/* how many blocks it pushes, and how hard one may be (obsidian has 50) */
#define PUSH_MOST     (12)
#define HARD_MOST     (30.0)

#define STATE_STICKY  (0x02u)

typedef enum
{
	SHAPE_NONE,
	SHAPE_IN,
	SHAPE_OUT,
	SHAPE_HEAD
} Shape;

struct _CraftPistons
{
	guint16  in[2][3];   /* plain or sticky; along the ground, up, down */
	guint16  out[3];
	guint16  head[3];
	guint8  *fixed;      /* by block id: it does not move */
	guint    n;
};

static const gint front_of[4][2] = { { 0, -1 }, { 1, 0 }, { 0, 1 }, { -1, 0 } };

/* ── what is what ────────────────────────────────────────────────────── */

/* what of a piston @id is, which way it pushes and whether it is sticky */
static Shape
shape_of(
	CraftServer *self,
	guint16      id,
	guint        state,
	gint        *dir,
	gboolean    *sticky
){
	const CraftPistons *p = self->pistons;
	Shape shape = SHAPE_NONE;
	guint way = 0;
	guint i;

	if (id == LRG_VOXEL_AIR)
		return SHAPE_NONE;
	for (i = 0; i < 3 && shape == SHAPE_NONE; i++)
	{
		way = i;
		if (id == p->in[0][i] || id == p->in[1][i])
			shape = SHAPE_IN;
		else if (id == p->out[i])
			shape = SHAPE_OUT;
		else if (id == p->head[i])
			shape = SHAPE_HEAD;
	}
	if (shape == SHAPE_NONE)
		return SHAPE_NONE;
	*sticky = (shape == SHAPE_IN) ? id == p->in[1][way] : (state & STATE_STICKY) != 0;
	dir[0] = (way == 0) ? front_of[(state >> CRAFT_BLOCK_STATE_FACING_SHIFT) & 3u][0] : 0;
	dir[1] = (way == 1) ? 1 : (way == 2) ? -1 : 0;
	dir[2] = (way == 0) ? front_of[(state >> CRAFT_BLOCK_STATE_FACING_SHIFT) & 3u][1] : 0;
	return shape;
}

static guint
way_of(
	const gint *dir
){
	return (dir[1] > 0) ? 1u : (dir[1] < 0) ? 2u : 0u;
}

static gboolean
loaded(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	CraftChunkPos cp;

	craft_chunk_pos_from_block(x, y, z, &cp);
	return lrg_voxel_world_get_chunk(region->world, cp.x, cp.y, cp.z) != NULL;
}

/* whether the block there may be taken along */
static gboolean
moves(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint16 id = lrg_voxel_world_get_voxel(region->world, x, y, z);

	return id < self->pistons->n && self->pistons->fixed[id] == 0 && craft_region_block_entity_at(region, x, y, z) == NULL;
}

/* whether the cell is empty for a piston: air, water, grass */
static gboolean
empty(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	return craft_blocks_is_replaceable(self->registry, lrg_voxel_world_get_voxel(region->world, x, y, z));
}

static void
put(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint16          id,
	guint16          state
){
	g_autoptr(GArray) edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	CraftBlockEdit e = { x, y, z, lrg_voxel_world_get_voxel(region->world, x, y, z), id };

	lrg_voxel_world_set_voxel(region->world, x, y, z, id);
	lrg_voxel_world_set_state(region->world, x, y, z, state);
	g_array_append_val(edits, e);
	craft_region_apply_edits(self, region, edits, 0.0);
}

/* what breaks when a block comes: a flower, dust, a crop with what it bears */
static void
crush(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	const gdouble pos[3] = { x + 0.5, y + 0.3, z + 0.5 };
	const guint16 id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	const guint16 state = lrg_voxel_world_get_state(region->world, x, y, z);
	g_autoptr(GArray) items = NULL;
	guint i;

	if (!craft_nature_dig(self, region, x, y, z, id, state))
		items = craft_material_table_roll_drops(self->materials, id, NULL, g_random_int());
	put(self, region, x, y, z, LRG_VOXEL_AIR, 0);
	for (i = 0; items != NULL && i < items->len; i++)
		craft_region_spawn_item(self, region, pos, &g_array_index(items, CraftItemStack, i), NULL);
}

/* one cell of a move, written and noted */
static void
write_cell(
	CraftTickRegion *region,
	GArray          *edits,
	gint             x,
	gint             y,
	gint             z,
	guint16          id,
	guint16          state
){
	CraftBlockEdit e = { x, y, z, lrg_voxel_world_get_voxel(region->world, x, y, z), id };

	lrg_voxel_world_set_voxel(region->world, x, y, z, id);
	lrg_voxel_world_set_state(region->world, x, y, z, state);
	g_array_append_val(edits, e);
}

/* and all of them told at once; the signals beside them are looked at anew,
 * also where stone took the place of stone */
static void
tell(
	CraftServer     *self,
	CraftTickRegion *region,
	GArray          *edits
){
	guint i;

	craft_region_apply_edits(self, region, edits, 0.0);
	for (i = 0; i < edits->len; i++)
	{
		const CraftBlockEdit *e = &g_array_index(edits, CraftBlockEdit, i);

		craft_gplstone_wake(region, e->x, e->y, e->z, CRAFT_GPLSTONE_MAX);
	}
}

/* ── whoever stands in the way ───────────────────────────────────────── */

static gboolean
solid(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	return !loaded(region, x, y, z) || lrg_voxel_block_registry_is_collidable(self->registry, lrg_voxel_world_get_voxel(region->world, x, y, z));
}

static gboolean
stands_in(
	const gdouble *pos,
	gdouble        half,
	gdouble        tall,
	gint           x,
	gint           y,
	gint           z
){
	return pos[0] + half > x && pos[0] - half < x + 1 && pos[2] + half > z && pos[2] - half < z + 1 && pos[1] + tall > y && pos[1] < y + 1;
}

/* whether a body of that size has room a block further on */
static gboolean
has_room(
	CraftServer     *self,
	CraftTickRegion *region,
	const gdouble   *pos,
	gdouble          half,
	gdouble          tall,
	const gint      *dir
){
	gint x;
	gint y;
	gint z;

	/* Fix: CWE-841: nor over the border, where every step back is refused */
	if (!craft_dimension_in_border(self->level->border, pos[0] + dir[0], pos[2] + dir[2]))
		return FALSE;
	for (x = (gint)floor(pos[0] + dir[0] - half + 0.01); x <= (gint)floor(pos[0] + dir[0] + half - 0.01); x++)
		for (z = (gint)floor(pos[2] + dir[2] - half + 0.01); z <= (gint)floor(pos[2] + dir[2] + half - 0.01); z++)
			for (y = (gint)floor(pos[1] + dir[1] + 0.01); y <= (gint)floor(pos[1] + dir[1] + tall - 0.01); y++)
				if (solid(self, region, x, y, z))
					return FALSE;
	return TRUE;
}

/* whether a body of that size is in one of @n cells from (@x, @y, @z) on */
static gboolean
stands_along(
	const gdouble *pos,
	gdouble        half,
	gdouble        tall,
	gint           x,
	gint           y,
	gint           z,
	const gint    *dir,
	gint           n
){
	gint i;

	for (i = 0; i < n; i++)
		if (stands_in(pos, half, tall, x + dir[0] * i, y + dir[1] * i, z + dir[2] * i))
			return TRUE;
	return FALSE;
}

/*
 * shove:
 *
 * Everybody and everything in the @n cells that are about to hold another
 * block (also on a slab or beside a fence in them) goes a block on.
 *
 * Returns: %FALSE when somebody has nowhere to go: then it does not push
 */
static gboolean
shove(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	const gint      *dir,
	gint             n,
	gboolean         only_look
){
	guint pass;
	guint i;

	for (pass = 0; pass < (only_look ? 1u : 2u); pass++)
	{
		for (i = 0; i < region->sessions->len; i++)
		{
			CraftSession *s = g_ptr_array_index(region->sessions, i);

			if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR || s->vehicle != 0 || s->train != 0 ||
			    !stands_along(s->pos, CRAFT_PLAYER_HALF_WIDTH, CRAFT_PLAYER_HEIGHT, x, y, z, dir, n))
				continue;
			if (pass == 0)
			{
				if (only_look || !has_room(self, region, s->pos, CRAFT_PLAYER_HALF_WIDTH, CRAFT_PLAYER_HEIGHT, dir))
					return FALSE;
				continue;
			}
			s->pos[0] += dir[0];
			s->pos[1] += dir[1];
			s->pos[2] += dir[2];
			/* (pushed aside in a fall one still falls) */
			if (dir[1] > 0)
				s->fall_peak = MAX(s->fall_peak, s->pos[1]);
			s->moved = TRUE;
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_TELEPORT, "(ddddd)", s->pos[0], s->pos[1], s->pos[2], s->yaw, s->pitch));
		}
		for (i = 0; i < region->entities->len; i++)
		{
			CraftEntity *e = g_ptr_array_index(region->entities, i);
			gdouble pos[3];
			gdouble half;
			gdouble tall;

			craft_entity_get_position(e, pos);
			craft_entity_get_size(e, &half, &tall);
			if (!stands_along(pos, half, tall, x, y, z, dir, n))
				continue;
			/* (a truck or a camper is more than it can shift; what lies about finds
			 * its own way out) */
			if (pass == 0 && !CRAFT_IS_ITEM_ENTITY(e) && (only_look || CRAFT_IS_VEHICLE(e) || !has_room(self, region, pos, half, tall, dir)))
				return FALSE;
			if (pass == 1)
				craft_entity_set_position(e, pos[0] + dir[0], pos[1] + dir[1], pos[2] + dir[2]);
		}
	}
	return TRUE;
}

/* ── out and in ──────────────────────────────────────────────────────── */

/* sand that was taken over a hole falls into it */
static void
let_fall(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	g_autoptr(GArray) falls = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));

	craft_world_settle_falling(region->world, self->materials, x, y, z, falls);
	if (falls->len > 0)
		craft_region_apply_edits(self, region, falls, 0.0);
}

static CraftPistonResult
push(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint            state,
	const gint      *dir,
	gboolean         sticky
){
	const guint way = way_of(dir);
	const guint16 look = (guint16)((state & ~(guint)CRAFT_BLOCK_STATE_OWN_MASK) | (sticky ? STATE_STICKY : 0u));
	g_autoptr(GArray) edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	gint n;
	gint i;

	/* 1. how much stands before it, as far as the first empty cell */
	for (n = 0;; n++)
	{
		const gint cx = x + dir[0] * (n + 1);
		const gint cy = y + dir[1] * (n + 1);
		const gint cz = z + dir[2] * (n + 1);

		if (cy < self->level->min_y || cy > self->level->max_y || !loaded(region, cx, cy, cz) ||
		    !craft_dimension_in_border(self->level->border, cx + 0.5, cz + 0.5) ||
		    /* Fix: CWE-862: nor over the border of somebody's claim or hideout */
		    !craft_claims_link_allows(self, x, z, cx, cz))
			return CRAFT_PISTON_STUCK;
		if (empty(self, region, cx, cy, cz))
			break;
		if (!moves(self, region, cx, cy, cz))
			return CRAFT_PISTON_STUCK;
		if (!lrg_voxel_block_registry_is_collidable(self->registry, lrg_voxel_world_get_voxel(region->world, cx, cy, cz)))
			break;
		if (n >= PUSH_MOST)
			return CRAFT_PISTON_STUCK;
	}
	if (!shove(self, region, x + dir[0], y + dir[1], z + dir[2], dir, n + 1, FALSE))
		return CRAFT_PISTON_WAITS;

	/* 2. all of it at once, from the far end on */
	region->piston_moves = TRUE;
	if (!empty(self, region, x + dir[0] * (n + 1), y + dir[1] * (n + 1), z + dir[2] * (n + 1)))
		crush(self, region, x + dir[0] * (n + 1), y + dir[1] * (n + 1), z + dir[2] * (n + 1));
	for (i = n; i > 0; i--)
	{
		const gint fx = x + dir[0] * i;
		const gint fy = y + dir[1] * i;
		const gint fz = z + dir[2] * i;

		write_cell(region, edits, fx + dir[0], fy + dir[1], fz + dir[2], lrg_voxel_world_get_voxel(region->world, fx, fy, fz),
		           lrg_voxel_world_get_state(region->world, fx, fy, fz));
	}
	write_cell(region, edits, x + dir[0], y + dir[1], z + dir[2], self->pistons->head[way], look);
	write_cell(region, edits, x, y, z, self->pistons->out[way], look);
	tell(self, region, edits);
	region->piston_moves = FALSE;
	for (i = 1; i <= n && dir[1] == 0; i++)
		let_fall(self, region, x + dir[0] * (i + 1), y, z + dir[2] * (i + 1));
	craft_region_sound_near(region, "door_open", x + 0.5, y + 0.5, z + 0.5);
	return CRAFT_PISTON_DONE;
}

static CraftPistonResult
pull(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint            state,
	const gint      *dir,
	gboolean         sticky
){
	const guint way = way_of(dir);
	const gint hx = x + dir[0];
	const gint hy = y + dir[1];
	const gint hz = z + dir[2];
	const gint bx = x + dir[0] * 2;
	const gint by = y + dir[1] * 2;
	const gint bz = z + dir[2] * 2;
	const guint16 look = (guint16)(state & ~(guint)CRAFT_BLOCK_STATE_OWN_MASK);
	g_autoptr(GArray) edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	gboolean takes = FALSE;
	gboolean heads;
	gint hd[3];
	gboolean hs;

	if (!loaded(region, hx, hy, hz))
		return CRAFT_PISTON_WAITS;
	heads = shape_of(self, lrg_voxel_world_get_voxel(region->world, hx, hy, hz), lrg_voxel_world_get_state(region->world, hx, hy, hz), hd, &hs) == SHAPE_HEAD;
	/* (nobody is walled in who stands beside its rod: then it comes back alone) */
	if (sticky && by >= self->level->min_y && by <= self->level->max_y && loaded(region, bx, by, bz) && (heads || empty(self, region, hx, hy, hz)))
		takes = !empty(self, region, bx, by, bz) && moves(self, region, bx, by, bz) &&
		        lrg_voxel_block_registry_is_collidable(self->registry, lrg_voxel_world_get_voxel(region->world, bx, by, bz)) &&
		        craft_claims_link_allows(self, x, z, bx, bz) && shove(self, region, hx, hy, hz, dir, 1, TRUE);
	region->piston_moves = TRUE;
	if (takes)
	{
		write_cell(region, edits, hx, hy, hz, lrg_voxel_world_get_voxel(region->world, bx, by, bz), lrg_voxel_world_get_state(region->world, bx, by, bz));
		write_cell(region, edits, bx, by, bz, LRG_VOXEL_AIR, 0);
	}
	else if (heads)
		write_cell(region, edits, hx, hy, hz, LRG_VOXEL_AIR, 0);
	write_cell(region, edits, x, y, z, self->pistons->in[sticky ? 1 : 0][way], look);
	tell(self, region, edits);
	region->piston_moves = FALSE;
	if (takes && dir[1] == 0)
		let_fall(self, region, hx, hy, hz);
	craft_region_sound_near(region, "door_close", x + 0.5, y + 0.5, z + 0.5);
	return CRAFT_PISTON_DONE;
}

/**
 * craft_piston_front: (skip)
 * @self: the server
 * @region: the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @dir: (out caller-allocates) (array fixed-size=3): which way it pushes
 * @out: (out): whether it is out
 *
 * Returns: whether a piston's body is there
 */
gboolean
craft_piston_front(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	gint            *dir,
	gboolean        *out
){
	gboolean sticky;
	Shape shape = shape_of(self, lrg_voxel_world_get_voxel(region->world, x, y, z), lrg_voxel_world_get_state(region->world, x, y, z), dir, &sticky);

	*out = shape == SHAPE_OUT;
	return shape == SHAPE_IN || shape == SHAPE_OUT;
}

/**
 * craft_piston_move: (skip)
 * @self: the server
 * @region: the region
 * @x: block X of its body
 * @y: block Y
 * @z: block Z
 * @out: whether it is to be out
 *
 * Returns: what came of it: %CRAFT_PISTON_WAITS when somebody stands in its
 *   way, %CRAFT_PISTON_STUCK when what is before it does not move
 */
CraftPistonResult
craft_piston_move(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	gboolean         out
){
	guint state = lrg_voxel_world_get_state(region->world, x, y, z);
	gint dir[3];
	gboolean sticky;
	Shape shape = shape_of(self, lrg_voxel_world_get_voxel(region->world, x, y, z), state, dir, &sticky);

	if (shape == SHAPE_IN && out)
		return push(self, region, x, y, z, state, dir, sticky);
	if (shape == SHAPE_OUT && !out)
		return pull(self, region, x, y, z, state, dir, sticky);
	return CRAFT_PISTON_DONE;
}

/**
 * craft_piston_block_changed: (skip)
 * @self: the server
 * @region: the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @old_id: what was there
 *
 * Who breaks the head or the body of a piston that is out has broken both,
 * and gets one piston for it.
 */
void
craft_piston_block_changed(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint16          old_id
){
	static const gint around[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
	gint dir[3];
	gboolean sticky;
	Shape was;
	guint k;

	if (region->piston_moves || self->pistons == NULL)
		return;
	/* (its state is gone with it: the other half knows which way) */
	was = shape_of(self, old_id, 0, dir, &sticky);
	if (was != SHAPE_OUT && was != SHAPE_HEAD)
		return;
	for (k = 0; k < 6; k++)
	{
		const gint nx = x + around[k][0];
		const gint ny = y + around[k][1];
		const gint nz = z + around[k][2];
		const gint sign = (was == SHAPE_HEAD) ? -1 : 1;
		Shape other;

		if (!loaded(region, nx, ny, nz))
			continue;
		other = shape_of(self, lrg_voxel_world_get_voxel(region->world, nx, ny, nz), lrg_voxel_world_get_state(region->world, nx, ny, nz), dir, &sticky);
		if (other != ((was == SHAPE_HEAD) ? SHAPE_OUT : SHAPE_HEAD) || dir[0] * sign != around[k][0] || dir[1] * sign != around[k][1] ||
		    dir[2] * sign != around[k][2])
			continue;
		{
			const gdouble pos[3] = { nx + 0.5, ny + 0.5, nz + 0.5 };
			CraftItemStack st = { 0, 1, 0, 0 };

			region->piston_moves = TRUE;
			put(self, region, nx, ny, nz, LRG_VOXEL_AIR, 0);
			region->piston_moves = FALSE;
			st.item = craft_item_registry_for_block(self->items, self->pistons->in[sticky ? 1 : 0][0]);
			if (st.item != CRAFT_ITEM_NONE)
				craft_region_spawn_item(self, region, pos, &st, NULL);
		}
		return;
	}
	/* (a blast took both: what stuck to it is gone, the piston lies there) */
	if (was == SHAPE_OUT)
	{
		const gdouble pos[3] = { x + 0.5, y + 0.5, z + 0.5 };
		CraftItemStack st = { craft_item_registry_for_block(self->items, self->pistons->in[0][0]), 1, 0, 0 };

		if (st.item != CRAFT_ITEM_NONE)
			craft_region_spawn_item(self, region, pos, &st, NULL);
	}
}

/* ── tables ──────────────────────────────────────────────────────────── */

/* what is more than a block: on the server's maps, half of something, or a
 * box nobody has looked into yet */
static gboolean
stays(
	CraftServer *self,
	guint16      id,
	const gchar *name
){
	static const gchar *const never[] = {
		"portal", "portal_frame", "pipeline", "hv_line", "fibre_line", "utility_pole", "wind_tower", "antenna_mast", "rail", "powered_rail", "railway_track",
		"rail_signal", "points_lever", "catenary_mast", "water_tower", "loot_chest", "base_core", "hideout_expansion", "outpost_core", "colossus_altar",
		"garage_door", "garage_door_open", "return_capsule", "security_core", "job_board", "bank_terminal", "launch_pad", "chunk_loader", NULL
	};
	static const gchar *const kinds[] = { "ship_", "camper_", "car_", "wreck_", "hideout_", NULL };
	const CraftMaterial *m = craft_material_table_get(self->materials, id);
	g_autoptr(CraftBlockEntity) e = NULL;
	guint i;

	if (m == NULL || m->hardness < 0.0 || m->hardness >= HARD_MOST || g_strv_contains(never, name))
		return TRUE;
	for (i = 0; kinds[i] != NULL; i++)
		if (g_str_has_prefix(name, kinds[i]))
			return TRUE;
	if (craft_parts_whole(self->parts, id) != id || craft_parts_upper(self->parts, id) != LRG_VOXEL_AIR || craft_parts_is_bed(self->parts, id) ||
	    craft_parts_laid(self->parts, id) != id || craft_wreck_is_part(&self->wreck, id) || craft_wreck_is_look(&self->wreck, id))
		return TRUE;
	e = craft_block_entity_new_for_block(name, self->items, self->smelting);
	return e != NULL;
}

/**
 * craft_pistons_init: (skip)
 * @self: the server, its registries loaded
 */
void
craft_pistons_init(
	CraftServer *self
){
	static const gchar *const ways[3] = { "", "_up", "_down" };
	CraftPistons *p = g_new0(CraftPistons, 1);
	guint i;

	self->pistons = p;
	p->n = lrg_voxel_block_registry_get_count(self->registry);
	p->fixed = g_new0(guint8, p->n);
	for (i = 1; i < p->n; i++)
	{
		const gchar *name = lrg_voxel_block_registry_get_name(self->registry, (guint16)i);

		p->fixed[i] = (name == NULL || stays(self, (guint16)i, name)) ? 1 : 0;
	}
	for (i = 0; i < 3; i++)
	{
		g_autofree gchar *plain = g_strconcat("gplstone_piston", ways[i], NULL);
		g_autofree gchar *sticky = g_strconcat("gplstone_sticky_piston", ways[i], NULL);
		g_autofree gchar *out = g_strconcat("gplstone_piston_out", ways[i], NULL);
		g_autofree gchar *head = g_strconcat("gplstone_piston_head", ways[i], NULL);

		p->in[0][i] = lrg_voxel_block_registry_lookup(self->registry, plain);
		p->in[1][i] = lrg_voxel_block_registry_lookup(self->registry, sticky);
		p->out[i] = lrg_voxel_block_registry_lookup(self->registry, out);
		p->head[i] = lrg_voxel_block_registry_lookup(self->registry, head);
		if (p->out[i] < p->n)
			p->fixed[p->out[i]] = 1;
		if (p->head[i] < p->n)
			p->fixed[p->head[i]] = 1;
	}
}

/**
 * craft_pistons_clear: (skip)
 * @self: the server
 */
void
craft_pistons_clear(
	CraftServer *self
){
	CraftPistons *p = g_steal_pointer(&self->pistons);

	if (p == NULL)
		return;
	g_free(p->fixed);
	g_free(p);
}
