/* craft-gplstone.c - GPLstone: signals between blocks (0.124)
 *
 * Copyright (C) 2027 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A signal is a number from 0 to 15.  Levers, buttons, pressure plates and
 * motion sensors make one, dust carries it (one less with every block), a
 * repeater makes it strong again and late, a gate and a comparator make a
 * new one from several, and doors, lamps, machines, TNT, points and
 * computers do something about it.
 *
 * Everything is in the blocks' states, which are saved with the world:
 *
 *   dust, sensor     bits 0-3 the signal
 *   lever, button,
 *   plate            bit 0 on
 *   repeater         bit 0 on, bits 1-2 its delay
 *   gate             bit 0 on, bits 1-3 what it does (CraftGplstoneGate)
 *   comparator       bits 0-3 the signal, bit 4 it subtracts
 *
 * so nothing is kept beside them but a list of cells to look at again,
 * which is empty between two ticks.  What must happen later (a repeater, a
 * button springing back) is a block tick, and those are saved with their
 * chunk too.
 *
 * All of it runs on the thread of the region it is in.
 *
 * A signal goes only where an inserter might reach: into somebody's claim
 * not from outside it (craft_claims_link_allows()), or a lever at the fence
 * would open every door behind it.
 */

#define G_LOG_DOMAIN "Librecraft"

#include "librecraft.h"
#include "craft-server-private.h"

#include <math.h>
#include <string.h>
#include <yaml-glib.h>

/* a change reaches no further along dust than a signal does */
#define REACH           (CRAFT_GPLSTONE_MAX)
/* cells of dust looked at in one region tick; the rest wait for the next */
#define DUST_BUDGET     (16000)
/* and of one network at once: a solid cube of it is no wiring */
#define DUST_MAX        (8192)
/* a garage door is no higher (craft-nature.c) */
#define GARAGE_MAX      (16)

#define BUTTON_TICKS    (20)
#define PLATE_TICKS     (10)
#define SENSOR_TICKS    (10)
#define COMPARE_TICKS   (10)
#define GATE_TICKS      (2)
#define PISTON_TICKS    (2)
#define PISTON_WAITS    (10)
/* how many move in one region tick */
#define PISTONS_A_TICK  (32)
#define SENSOR_RANGE    (6.0)

#define STATE_ON        (0x01u)
#define STATE_LEVEL     (0x0fu)
#define STATE_SUBTRACT  (0x10u)

/* what a block is to a signal */
typedef enum
{
	PART_NONE,
	PART_DUST,
	PART_LEVER,
	PART_BUTTON,
	PART_PLATE,
	PART_SENSOR,
	PART_REPEATER,
	PART_GATE,
	PART_COMPARATOR,
	PART_SOURCE,      /* always on */
	PART_PORT,
	/* and what only listens */
	PART_DOOR,
	PART_TNT,
	PART_POINTS,
	PART_PISTON,
	PART_SWAP         /* another block while it has a signal */
} Part;

static const struct
{
	const gchar *name;
	Part         part;
} parts[] = {
	{ "gplstone_dust", PART_DUST },
	{ "gplstone_lever", PART_LEVER },
	{ "gplstone_button", PART_BUTTON },
	{ "gplstone_lever_wall", PART_LEVER },
	{ "gplstone_lever_ceiling", PART_LEVER },
	{ "gplstone_button_wall", PART_BUTTON },
	{ "gplstone_button_ceiling", PART_BUTTON },
	{ "gplstone_piston", PART_PISTON },
	{ "gplstone_piston_up", PART_PISTON },
	{ "gplstone_piston_down", PART_PISTON },
	{ "gplstone_sticky_piston", PART_PISTON },
	{ "gplstone_sticky_piston_up", PART_PISTON },
	{ "gplstone_sticky_piston_down", PART_PISTON },
	{ "gplstone_piston_out", PART_PISTON },
	{ "gplstone_piston_out_up", PART_PISTON },
	{ "gplstone_piston_out_down", PART_PISTON },
	{ "gplstone_plate", PART_PLATE },
	{ "gplstone_sensor", PART_SENSOR },
	{ "gplstone_repeater", PART_REPEATER },
	{ "gplstone_gate", PART_GATE },
	{ "gplstone_comparator", PART_COMPARATOR },
	{ "gplstone_block", PART_SOURCE },
	{ "gplstone_port", PART_PORT },
	{ "door", PART_DOOR },
	{ "door_open", PART_DOOR },
	{ "reinforced_door", PART_DOOR },
	{ "reinforced_door_open", PART_DOOR },
	{ "airlock_door", PART_DOOR },
	{ "airlock_door_open", PART_DOOR },
	{ "garage_door", PART_DOOR },
	{ "garage_door_open", PART_DOOR },
	{ "tnt", PART_TNT },
	{ "points_lever", PART_POINTS }
};

/* a cell to look at again */
typedef struct
{
	gint     x;
	gint     y;
	gint     z;
	guint    was;     /* the strongest signal it had from what changed */
	gboolean gone;    /* something that spoke to it was taken away */
} Wake;

/* the server's tables (self->gplstone), read only once it runs */
struct _CraftGplstone
{
	guint8     *part;     /* by block id */
	guint8     *open;     /* by block id: an open door */
	guint16    *swap;     /* by block id: what it becomes; 0 nothing */
	guint8     *lit;      /* by block id: it is the one with a signal */
	guint8     *fixed;    /* by block id: what it is fixed to: a FIXED_* */
	guint       n;
	GHashTable *obeys;    /* (element-type utf8) kinds of block entities switched on and off */
};

enum
{
	FIXED_NOT,
	FIXED_BELOW,
	FIXED_WALL,
	FIXED_ABOVE
};

static const gint dirs[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };

/* which way a block looks; a signal leaves at its back, away from who set it down */
static const gint front_of[4][2] = { { 0, -1 }, { 1, 0 }, { 0, 1 }, { -1, 0 } };

static const gchar *const gate_names[CRAFT_GPLSTONE_N_GATES] = { "NOT", "AND", "OR", "XOR", "LATCH" };
static const gchar *const gate_says[CRAFT_GPLSTONE_N_GATES] = {
	"on while none of its inputs is", "on while all of its inputs are", "on while any of its inputs is",
	"on while an odd number of its inputs are", "its left input switches it on, its right one off"
};

/* ── what a gate makes of it ─────────────────────────────────────────── */

/**
 * craft_gplstone_gate_output:
 * @gate: what the gate does
 * @inputs: (array fixed-size=3): the signals at its left, its front and its
 *   right; -1 where nothing is joined
 * @was: whether it is on now
 *
 * Returns: whether it is to be on
 */
gboolean
craft_gplstone_gate_output(
	CraftGplstoneGate gate,
	const gint       *inputs,
	gboolean          was
){
	guint on = 0;
	guint joined = 0;
	guint i;

	g_return_val_if_fail(inputs != NULL, FALSE);
	for (i = 0; i < 3; i++)
	{
		if (inputs[i] >= 0)
			joined++;
		if (inputs[i] > 0)
			on++;
	}
	switch (gate)
	{
	case CRAFT_GPLSTONE_GATE_NOT:
		return on == 0;
	case CRAFT_GPLSTONE_GATE_AND:
		return joined > 0 && on == joined;
	case CRAFT_GPLSTONE_GATE_OR:
		return on > 0;
	case CRAFT_GPLSTONE_GATE_XOR:
		return (on & 1u) != 0;
	case CRAFT_GPLSTONE_GATE_LATCH:
		/* (off wins: what is to stop something has to) */
		if (inputs[2] > 0)
			return FALSE;
		return inputs[0] > 0 || was;
	case CRAFT_GPLSTONE_N_GATES:
	default:
		return FALSE;
	}
}

/**
 * craft_gplstone_compare:
 * @back: the signal that goes in
 * @side: the stronger of the two at its sides
 * @subtract: whether it takes one from the other
 *
 * Returns: the signal a comparator gives: @back unless @side is stronger,
 *   or what is left of it
 */
guint
craft_gplstone_compare(
	guint    back,
	guint    side,
	gboolean subtract
){
	if (subtract)
		return (back > side) ? back - side : 0u;
	return (back >= side) ? back : 0u;
}

/**
 * craft_gplstone_fill_level:
 * @filled: how full something is, 0 to 1
 *
 * Returns: the signal a comparator gives for it: 0 only when it is empty,
 *   15 only when it is full
 */
guint
craft_gplstone_fill_level(
	gdouble filled
){
	if (!(filled > 0.0))
		return 0;
	if (filled >= 1.0)
		return CRAFT_GPLSTONE_MAX;
	return 1u + (guint)floor(filled * (CRAFT_GPLSTONE_MAX - 1));
}

/* ── cells ───────────────────────────────────────────────────────────── */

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

static Part
part_at(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint16 id = loaded(region, x, y, z) ? lrg_voxel_world_get_voxel(region->world, x, y, z) : LRG_VOXEL_AIR;

	return (id < self->gplstone->n) ? (Part)self->gplstone->part[id] : PART_NONE;
}

static gboolean
speaks(
	Part part
){
	return part >= PART_DUST && part <= PART_PORT;
}

static guint
state_at(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	return lrg_voxel_world_get_state(region->world, x, y, z);
}

static void
set_id(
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

/*
 * out_level:
 *
 * What the block at (@x, @y, @z) says in direction @dir, an index into
 * dirs[]; a repeater, a gate and a comparator speak at their back only.
 *
 * Returns: the signal, or -1 when it says nothing that way
 */
static gint
out_level(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint            dir
){
	Part part = part_at(self, region, x, y, z);
	CraftBlockEntity *e;
	guint state;
	const gint *f;

	if (!speaks(part))
	{
		CraftBlockEntityClass *klass;

		/* (a block entity of its own kind, a mod's: it may have a say) */
		e = loaded(region, x, y, z) ? craft_region_block_entity_at(region, x, y, z) : NULL;
		klass = (e != NULL) ? CRAFT_BLOCK_ENTITY_GET_CLASS(e) : NULL;
		return (klass != NULL && klass->signal_out != NULL) ? CLAMP(klass->signal_out(e), -1, CRAFT_GPLSTONE_MAX) : -1;
	}
	state = state_at(region, x, y, z);
	switch (part)
	{
	case PART_DUST:
	case PART_SENSOR:
		return (gint)(state & STATE_LEVEL);
	case PART_LEVER:
	case PART_BUTTON:
	case PART_PLATE:
		return ((state & STATE_ON) != 0) ? CRAFT_GPLSTONE_MAX : 0;
	case PART_SOURCE:
		return CRAFT_GPLSTONE_MAX;
	case PART_PORT:
		e = craft_region_block_entity_at(region, x, y, z);
		return (e != NULL) ? CLAMP(CRAFT_BLOCK_ENTITY_GET_CLASS(e)->signal_out(e), 0, CRAFT_GPLSTONE_MAX) : 0;
	default:
		f = front_of[(state >> CRAFT_BLOCK_STATE_FACING_SHIFT) & 3u];
		if (dirs[dir][0] != -f[0] || dirs[dir][1] != 0 || dirs[dir][2] != -f[1])
			return -1;
		if (part == PART_COMPARATOR)
			return (gint)(state & STATE_LEVEL);
		return ((state & STATE_ON) != 0) ? CRAFT_GPLSTONE_MAX : 0;
	}
}

/* the direction index of (@dx, 0, @dz) */
static guint
side_index(
	gint dx,
	gint dz
){
	return (dx > 0) ? 0u : (dx < 0) ? 1u : (dz > 0) ? 4u : 5u;
}

/*
 * fixed_to:
 *
 * A lever, a button and a plate are fixed to a block: the one below them, a
 * wall, a ceiling (0.126).
 *
 * Returns: its direction, an index into dirs[], or 6 for what is not
 */
static guint
fixed_to(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint16 id = loaded(region, x, y, z) ? lrg_voxel_world_get_voxel(region->world, x, y, z) : LRG_VOXEL_AIR;
	const gint *f;

	if (id >= self->gplstone->n)
		return 6;
	switch (self->gplstone->fixed[id])
	{
	case FIXED_BELOW:
		return 3;
	case FIXED_ABOVE:
		return 2;
	case FIXED_WALL:
		f = front_of[(state_at(region, x, y, z) >> CRAFT_BLOCK_STATE_FACING_SHIFT) & 3u];
		return side_index(-f[0], -f[1]);
	case FIXED_NOT:
	default:
		return 6;
	}
}

/*
 * through:
 *
 * What a plain block at (@x, @y, @z) passes on to who touches it at
 * (@tx, @ty, @tz): the signal of the levers, buttons and plates fixed to it
 * (0.126), so that a button outside works what is inside.
 *
 * Returns: the signal, or -1 when none is fixed to it
 */
static gint
through(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	gint             tx,
	gint             tz
){
	gint best = -1;
	guint k;

	if (part_at(self, region, x, y, z) != PART_NONE || !loaded(region, x, y, z) ||
	    !lrg_voxel_block_registry_is_collidable(self->registry, lrg_voxel_world_get_voxel(region->world, x, y, z)))
		return -1;
	for (k = 0; k < 6; k++)
	{
		const gint dx = x + dirs[k][0];
		const gint dy = y + dirs[k][1];
		const gint dz = z + dirs[k][2];

		if (fixed_to(self, region, dx, dy, dz) != (k ^ 1u) || !craft_claims_link_allows(self, dx, dz, x, z) ||
		    !craft_claims_link_allows(self, dx, dz, tx, tz))
			continue;
		best = MAX(best, out_level(self, region, dx, dy, dz, k ^ 1u));
	}
	return best;
}

/* what comes into (@x, @y, @z) from direction @dir: -1 when nothing is joined there */
static gint
in_level(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint            dir
){
	const gint nx = x + dirs[dir][0];
	const gint ny = y + dirs[dir][1];
	const gint nz = z + dirs[dir][2];
	gint level = out_level(self, region, nx, ny, nz, dir ^ 1u);

	/* Fix: CWE-284: not out of the open into somebody's claim */
	if (level >= 0 && !craft_claims_link_allows(self, nx, nz, x, z))
		level = -1;
	return MAX(level, through(self, region, nx, ny, nz, x, z));
}

/* the strongest signal at a block, and how many blocks are joined to it */
static guint
strongest(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint           *joined
){
	gint best = 0;
	guint k;

	for (k = 0; k < 6; k++)
	{
		gint level = in_level(self, region, x, y, z, k);

		if (level >= 0 && joined != NULL)
			(*joined)++;
		best = MAX(best, level);
	}
	return (guint)best;
}

/* ── the list of what to look at ─────────────────────────────────────── */

static void
wake(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint            was,
	gboolean         gone
){
	gint64 key = craft_block_key(x, y, z);
	Wake *w;

	if (region->gpl_waking == NULL)
		region->gpl_waking = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	w = g_hash_table_lookup(region->gpl_waking, &key);
	if (w == NULL)
	{
		w = g_new0(Wake, 1);
		w->x = x;
		w->y = y;
		w->z = z;
		g_hash_table_insert(region->gpl_waking, g_memdup2(&key, sizeof(key)), w);
	}
	w->was = MAX(w->was, was);
	w->gone = w->gone || gone;
}

static void
wake_around(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint            was,
	gboolean         gone
){
	guint k;

	for (k = 0; k < 6; k++)
		wake(region, x + dirs[k][0], y + dirs[k][1], z + dirs[k][2], was, gone);
}

/* a part's low byte, told to everyone, and what stands around it woken */
static void
set_state(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint            own,
	guint            was
){
	guint state = state_at(region, x, y, z);
	guint16 want = (guint16)((state & ~(guint)CRAFT_BLOCK_STATE_OWN_MASK) | (own & CRAFT_BLOCK_STATE_OWN_MASK));

	if (want == state)
		return;
	lrg_voxel_world_set_state(region->world, x, y, z, want);
	craft_region_broadcast_block_state(region, x, y, z, lrg_voxel_world_get_voxel(region->world, x, y, z), want);
	wake_around(region, x, y, z, was, FALSE);
	/* (and what touches the block it is fixed to) */
	{
		guint to = fixed_to(self, region, x, y, z);

		if (to < 6)
			wake_around(region, x + dirs[to][0], y + dirs[to][1], z + dirs[to][2], was, FALSE);
	}
}

/* ── dust ────────────────────────────────────────────────────────────── */

typedef struct
{
	gint     x;
	gint     y;
	gint     z;
	guint    depth;
	guint    level;
} Dust;

/*
 * run_dust:
 *
 * Works out the signal of every piece of dust a change at (@x, @y, @z) can
 * reach.  No signal runs further than fifteen blocks, so nothing further off
 * owes what it has to this one: what lies just outside counts as it is.
 *
 * When that was all of the network, its cells go into @done: whoever else
 * of it was woken in the same pass has been seen to.
 *
 * Returns: how many cells were looked at
 */
static guint
run_dust(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	GHashTable      *done
){
	g_autoptr(GArray) cells = g_array_new(FALSE, TRUE, sizeof(Dust));
	g_autoptr(GHashTable) index = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	g_autoptr(GArray) changes = g_array_new(FALSE, TRUE, sizeof(LrgVoxelFluidChange));
	GArray *at[CRAFT_GPLSTONE_MAX + 1];
	Dust first = { x, y, z, 0, 0 };
	gint64 key = craft_block_key(x, y, z);
	gboolean whole = TRUE;
	guint i;
	guint k;
	gint level;

	/* 1. the dust it is joined to, and what else speaks to each piece */
	g_array_append_val(cells, first);
	g_hash_table_insert(index, g_memdup2(&key, sizeof(key)), GUINT_TO_POINTER(1));
	for (i = 0; i < cells->len; i++)
	{
		Dust c = g_array_index(cells, Dust, i);

		for (k = 0; k < 6; k++)
		{
			Dust n = { c.x + dirs[k][0], c.y + dirs[k][1], c.z + dirs[k][2], c.depth + 1, 0 };

			if (part_at(self, region, n.x, n.y, n.z) != PART_DUST)
			{
				c.level = (guint)MAX((gint)c.level, in_level(self, region, c.x, c.y, c.z, k));
				continue;
			}
			/* (across a claim's border dust is not joined either way) */
			if (!craft_claims_link_allows(self, c.x, c.z, n.x, n.z) || !craft_claims_link_allows(self, n.x, n.z, c.x, c.z))
				continue;
			key = craft_block_key(n.x, n.y, n.z);
			if (g_hash_table_contains(index, &key))
				continue;
			if (n.depth > REACH || cells->len >= DUST_MAX)
			{
				guint beyond = state_at(region, n.x, n.y, n.z) & STATE_LEVEL;

				c.level = MAX(c.level, beyond > 0 ? beyond - 1 : 0u);
				whole = FALSE;
				continue;
			}
			g_array_append_val(cells, n);
			g_hash_table_insert(index, g_memdup2(&key, sizeof(key)), GUINT_TO_POINTER(cells->len));
		}
		g_array_index(cells, Dust, i).level = c.level;
	}

	/* 2. from the strongest down, each gives one less to those beside it */
	for (level = 0; level <= CRAFT_GPLSTONE_MAX; level++)
		at[level] = g_array_new(FALSE, FALSE, sizeof(guint));
	for (i = 0; i < cells->len; i++)
		g_array_append_val(at[g_array_index(cells, Dust, i).level], i);
	for (level = CRAFT_GPLSTONE_MAX; level > 1; level--)
		for (i = 0; i < at[level]->len; i++)
		{
			const Dust c = g_array_index(cells, Dust, g_array_index(at[level], guint, i));

			/* (it was given more since) */
			if (c.level != (guint)level)
				continue;
			for (k = 0; k < 6; k++)
			{
				const gint nx = c.x + dirs[k][0];
				const gint nz = c.z + dirs[k][2];
				guint n;

				key = craft_block_key(nx, c.y + dirs[k][1], nz);
				n = GPOINTER_TO_UINT(g_hash_table_lookup(index, &key));
				if (n == 0 || g_array_index(cells, Dust, n - 1).level >= (guint)level - 1 ||
				    !craft_claims_link_allows(self, c.x, c.z, nx, nz) || !craft_claims_link_allows(self, nx, nz, c.x, c.z))
					continue;
				n--;
				g_array_index(cells, Dust, n).level = (guint)level - 1;
				g_array_append_val(at[level - 1], n);
			}
		}
	for (level = 0; level <= CRAFT_GPLSTONE_MAX; level++)
		g_array_unref(at[level]);

	/* 3. written down, and told to the players and to what stands beside it */
	for (i = 0; i < cells->len; i++)
	{
		const Dust *c = &g_array_index(cells, Dust, i);
		guint was = state_at(region, c->x, c->y, c->z) & STATE_LEVEL;
		LrgVoxelFluidChange change;

		if (whole)
		{
			key = craft_block_key(c->x, c->y, c->z);
			g_hash_table_add(done, g_memdup2(&key, sizeof(key)));
		}
		if (was == c->level)
			continue;
		lrg_voxel_world_set_state(region->world, c->x, c->y, c->z, (guint16)c->level);
		memset(&change, 0, sizeof(change));
		change.x = c->x;
		change.y = c->y;
		change.z = c->z;
		change.new_id = lrg_voxel_world_get_voxel(region->world, c->x, c->y, c->z);
		change.new_state = (guint16)c->level;
		g_array_append_val(changes, change);
		for (k = 0; k < 6; k++)
		{
			key = craft_block_key(c->x + dirs[k][0], c->y + dirs[k][1], c->z + dirs[k][2]);
			if (!g_hash_table_contains(index, &key))
				wake(region, c->x + dirs[k][0], c->y + dirs[k][1], c->z + dirs[k][2], was, FALSE);
		}
	}
	if (changes->len > 0)
		craft_region_broadcast_block_states(region, changes);
	return cells->len;
}

/* ── what reckons ────────────────────────────────────────────────────── */

/* how full the block at (@x, @y, @z) is, -1 when that is nothing it has */
static gdouble
how_full(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	CraftBlockEntity *e;
	CraftBlockEntityClass *klass;
	CraftInventory *inv;
	gdouble sum = 0.0;
	guint i;
	guint n;

	if (!loaded(region, x, y, z))
		return -1.0;
	y = craft_parts_main_y(self, region, x, y, z);
	e = craft_region_block_entity_at(region, x, y, z);
	if (e == NULL)
		return -1.0;
	klass = CRAFT_BLOCK_ENTITY_GET_CLASS(e);
	if (klass->signal_full != NULL)
		return klass->signal_full(e);
	if (CRAFT_IS_POWER_UNIT(e))
		return craft_power_unit_get_charge(CRAFT_POWER_UNIT(e));
	inv = craft_block_entity_get_inventory(e);
	n = (inv != NULL) ? craft_inventory_get_size(inv) : 0;
	if (n == 0)
		return -1.0;
	for (i = 0; i < n; i++)
	{
		const CraftItemStack *st = craft_inventory_get(inv, i);
		const CraftItemDef *def = craft_item_stack_is_empty(st) ? NULL : craft_item_registry_get(self->items, st->item);

		if (def != NULL)
			sum += (gdouble)st->count / (gdouble)MAX(def->max_stack, 1u);
	}
	return CLAMP(sum / (gdouble)n, 0.0, 1.0);
}

/*
 * reckon:
 *
 * What a repeater, a gate or a comparator is to show, by what it hears now.
 *
 * Returns: its low byte
 */
static guint
reckon(
	CraftServer     *self,
	CraftTickRegion *region,
	Part             part,
	gint             x,
	gint             y,
	gint             z,
	gboolean        *watches
){
	guint state = state_at(region, x, y, z);
	guint own = state & CRAFT_BLOCK_STATE_OWN_MASK;
	guint facing = (state >> CRAFT_BLOCK_STATE_FACING_SHIFT) & 3u;
	const gint *f = front_of[facing];
	const gint *r = front_of[(facing + 1) & 3u];
	/* as one looks along the signal, its back to the front: left is @r */
	gint left = in_level(self, region, x, y, z, side_index(r[0], r[1]));
	gint into = in_level(self, region, x, y, z, side_index(f[0], f[1]));
	gint right = in_level(self, region, x, y, z, side_index(-r[0], -r[1]));

	if (part == PART_REPEATER)
		return (own & ~STATE_ON) | (into > 0 ? STATE_ON : 0u);
	if (part == PART_GATE)
	{
		gint in[3];

		in[0] = left;
		in[1] = into;
		in[2] = right;
		return (own & ~STATE_ON) |
		       (craft_gplstone_gate_output((CraftGplstoneGate)MIN((own >> 1) & 7u, CRAFT_GPLSTONE_N_GATES - 1u), in, (own & STATE_ON) != 0) ? STATE_ON : 0u);
	}
	/* a comparator reads what is before it, when that holds anything */
	{
		const gdouble full = how_full(self, region, x + f[0], y, z + f[1]);

		if (full >= 0.0 && craft_claims_link_allows(self, x + f[0], z + f[1], x, z) &&
		    /* Fix: CWE-200: nor what a stranger keeps in a chest at the border */
		    craft_claims_link_allows(self, x, z, x + f[0], z + f[1]))
		{
			into = MAX(into, (gint)craft_gplstone_fill_level(full));
			if (watches != NULL)
				*watches = TRUE;
		}
	}
	return (own & STATE_SUBTRACT) |
	       craft_gplstone_compare((guint)MAX(into, 0), (guint)MAX(MAX(left, right), 0), (own & STATE_SUBTRACT) != 0);
}

/* ── what listens ────────────────────────────────────────────────────── */

static void
light_tnt(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	g_autoptr(CraftEntity) tnt = craft_primed_tnt_new(80);

	set_id(self, region, x, y, z, LRG_VOXEL_AIR, 0);
	craft_entity_set_position(tnt, x + 0.5, y, z + 0.5);
	craft_entity_set_velocity(tnt, 0.0, 2.0, 0.0);
	craft_region_spawn(self, region, tnt);
}

static void
move_door(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint            was
){
	guint16 id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	gboolean open = self->gplstone->open[id] != 0;
	guint signal = strongest(self, region, x, y, z, NULL);
	gint dy = craft_parts_other_half(self->parts, region->world, x, y, z, id);
	guint hung = 0;
	guint i;

	/* (a garage door hears all the way down, rolled up too: then its top cell
	 * knows how many hung below it) */
	if (open && id == lrg_voxel_block_registry_lookup(self->registry, "garage_door_open"))
		hung = MIN(state_at(region, x, y, z) & CRAFT_BLOCK_STATE_OWN_MASK, (guint)GARAGE_MAX);
	for (i = 1; i <= hung; i++)
		if (loaded(region, x, y - (gint)i, z))
			signal = MAX(signal, strongest(self, region, x, y - (gint)i, z, NULL));
	/* (either half hears for both) */
	if (dy != 0 && loaded(region, x, y + dy, z))
		signal = MAX(signal, strongest(self, region, x, y + dy, z, NULL));
	if (signal > 0 ? open : (!open || was == 0))
		return;
	craft_nature_swing_door(self, region, x, y, z);
	/* (somebody stands in it: it shuts when they are through) */
	if (signal == 0 && self->gplstone->open[lrg_voxel_world_get_voxel(region->world, x, y, z)] != 0)
		craft_region_schedule_tick(region, x, y, z, 10);
}

/* what changed beside an empty cell a garage door hung in: it is rolled up above */
static void
tell_garage(
	CraftServer     *self,
	CraftTickRegion *region,
	const Wake      *w
){
	guint16 rolled = lrg_voxel_block_registry_lookup(self->registry, "garage_door_open");
	gint up;

	for (up = 1; up <= GARAGE_MAX && loaded(region, w->x, w->y + up, w->z); up++)
	{
		guint16 id = lrg_voxel_world_get_voxel(region->world, w->x, w->y + up, w->z);

		if (id == LRG_VOXEL_AIR)
			continue;
		if (id == rolled && (state_at(region, w->x, w->y + up, w->z) & CRAFT_BLOCK_STATE_OWN_MASK) >= (guint)up)
			move_door(self, region, w->x, w->y + up, w->z, w->was);
		return;
	}
}

/* the signal at a piston: not what comes in at its face */
static guint
at_piston(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	gboolean        *out
){
	gint dir[3];
	gint best = 0;
	guint k;

	if (!craft_piston_front(self, region, x, y, z, dir, out))
		return 0;
	for (k = 0; k < 6; k++)
		if (dirs[k][0] != dir[0] || dirs[k][1] != dir[1] || dirs[k][2] != dir[2])
			best = MAX(best, in_level(self, region, x, y, z, k));
	return (guint)best;
}

static void
throw_points(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint            was
){
	guint signal = strongest(self, region, x, y, z, NULL);
	gint set;

	/* (a lever thrown by hand stays so until the signal changes) */
	if (self->railway == NULL || (signal == 0 && was == 0))
		return;
	set = craft_railway_throw_points(self, x, y, z, signal > 0 ? 1 : 0, NULL);
	if (set >= 0)
	{
		guint state = state_at(region, x, y, z);
		guint16 want = (guint16)((state & ~(guint)CRAFT_BLOCK_STATE_OWN_MASK) | (guint)set);

		if (want != state)
		{
			lrg_voxel_world_set_state(region->world, x, y, z, want);
			craft_region_broadcast_block_state(region, x, y, z, lrg_voxel_world_get_voxel(region->world, x, y, z), want);
		}
	}
	/* (a train stands on them: again in a second) */
	else
		craft_region_schedule_tick(region, x, y, z, 20);
}

/* a machine: on with a signal, off without, and its own again once nothing is joined */
static void
tell_machine(
	CraftServer     *self,
	CraftTickRegion *region,
	const Wake      *w
){
	gint y = craft_parts_main_y(self, region, w->x, w->y, w->z);
	CraftBlockEntity *e = craft_region_block_entity_at(region, w->x, y, w->z);
	CraftBlockEntityClass *klass = (e != NULL) ? CRAFT_BLOCK_ENTITY_GET_CLASS(e) : NULL;
	guint joined = 0;
	guint signal;

	if (klass == NULL || (klass->signal_in == NULL && !g_hash_table_contains(self->gplstone->obeys, klass->kind)))
		return;
	signal = strongest(self, region, w->x, y, w->z, &joined);
	/* (what is two high listens with both) */
	if (w->y != y || craft_parts_other_half(self->parts, region->world, w->x, y, w->z, lrg_voxel_world_get_voxel(region->world, w->x, y, w->z)) != 0)
		signal = MAX(signal, strongest(self, region, w->x, y + 1, w->z, &joined));
	if (klass->signal_in != NULL)
		klass->signal_in(e, region, signal, joined);
	else if (joined > 0)
		craft_block_entity_set_enabled(e, signal > 0);
	else if (w->gone)
		craft_block_entity_set_enabled(e, TRUE);
}

/* ── the tick ────────────────────────────────────────────────────────── */

static void
look_at(
	CraftServer     *self,
	CraftTickRegion *region,
	const Wake      *w,
	GHashTable      *done
){
	CraftGplstone *g = self->gplstone;
	Part part = part_at(self, region, w->x, w->y, w->z);
	gint64 key;
	guint16 id;

	switch (part)
	{
	case PART_DUST:
		/* (too much for one tick: it waits, and is saved with its chunk) */
		key = craft_block_key(w->x, w->y, w->z);
		if (g_hash_table_contains(done, &key))
			break;
		if (region->gpl_budget <= 0)
			craft_region_schedule_tick(region, w->x, w->y, w->z, 1);
		else
			region->gpl_budget -= (gint)run_dust(self, region, w->x, w->y, w->z, done);
		break;
	case PART_REPEATER:
	case PART_GATE:
	case PART_COMPARATOR:
	{
		guint own = state_at(region, w->x, w->y, w->z) & CRAFT_BLOCK_STATE_OWN_MASK;
		gboolean watches = FALSE;

		if (reckon(self, region, part, w->x, w->y, w->z, &watches) != own)
			craft_region_schedule_tick(region, w->x, w->y, w->z, (part == PART_REPEATER) ? 2u * (1u + ((own >> 1) & 3u)) : GATE_TICKS);
		else if (watches)
			craft_region_schedule_tick(region, w->x, w->y, w->z, COMPARE_TICKS);
		break;
	}
	case PART_SENSOR:
		craft_region_schedule_tick(region, w->x, w->y, w->z, SENSOR_TICKS);
		break;
	case PART_PORT:
		tell_machine(self, region, w);
		break;
	case PART_DOOR:
		move_door(self, region, w->x, w->y, w->z, w->was);
		break;
	case PART_TNT:
		if (strongest(self, region, w->x, w->y, w->z, NULL) > 0)
			light_tnt(self, region, w->x, w->y, w->z);
		break;
	case PART_POINTS:
		throw_points(self, region, w->x, w->y, w->z, w->was);
		break;
	case PART_PISTON:
	{
		gboolean out = FALSE;

		if ((at_piston(self, region, w->x, w->y, w->z, &out) > 0) != out)
			craft_region_schedule_tick(region, w->x, w->y, w->z, PISTON_TICKS);
		break;
	}
	case PART_SWAP:
		id = lrg_voxel_world_get_voxel(region->world, w->x, w->y, w->z);
		if ((strongest(self, region, w->x, w->y, w->z, NULL) > 0) != (g->lit[id] != 0))
			set_id(self, region, w->x, w->y, w->z, g->swap[id], (guint16)state_at(region, w->x, w->y, w->z));
		break;
	case PART_NONE:
		if (!loaded(region, w->x, w->y, w->z))
			break;
		if (lrg_voxel_world_get_voxel(region->world, w->x, w->y, w->z) == LRG_VOXEL_AIR)
			tell_garage(self, region, w);
		else
			tell_machine(self, region, w);
		break;
	case PART_LEVER:
	case PART_BUTTON:
	case PART_PLATE:
	case PART_SOURCE:
	default:
		break;
	}
}

/**
 * craft_gplstone_settle: (skip)
 * @self: the server
 * @region: the region
 *
 * Looks at everything a change woke, until nothing more changes.  What
 * reckons (gates, repeaters) answers in a later tick, so no wiring can keep
 * this busy for good.
 */
void
craft_gplstone_settle(
	CraftServer     *self,
	CraftTickRegion *region
){
	while (region->gpl_waking != NULL && g_hash_table_size(region->gpl_waking) > 0)
	{
		g_autoptr(GHashTable) now = g_steal_pointer(&region->gpl_waking);
		g_autoptr(GHashTable) done = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
		GHashTableIter iter;
		gpointer v;

		g_hash_table_iter_init(&iter, now);
		while (g_hash_table_iter_next(&iter, NULL, &v))
			look_at(self, region, v, done);
	}
}

/* whoever stands on a plate */
static gboolean
stood_on(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint i;

	for (i = 0; i < region->sessions->len; i++)
	{
		const CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (!s->dead && s->mode != CRAFT_GAME_MODE_SPECTATOR && s->pos[0] + 0.3 > x && s->pos[0] - 0.3 < x + 1 && s->pos[2] + 0.3 > z && s->pos[2] - 0.3 < z + 1 &&
		    s->pos[1] > y - 0.1 && s->pos[1] < y + 0.3)
			return TRUE;
	}
	for (i = 0; i < region->entities->len; i++)
	{
		gdouble p[3];

		craft_entity_get_position(g_ptr_array_index(region->entities, i), p);
		if ((gint)floor(p[0]) == x && (gint)floor(p[2]) == z && p[1] > y - 0.1 && p[1] < y + 0.5)
			return TRUE;
	}
	return FALSE;
}

/* what a motion sensor sees: the nearer, the stronger */
static guint
sensed(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	const gdouble at[3] = { x + 0.5, y + 0.5, z + 0.5 };
	gdouble best = SENSOR_RANGE;
	guint i;

	(void)self;
	for (i = 0; i < region->sessions->len; i++)
	{
		const CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (!s->dead && s->mode != CRAFT_GAME_MODE_SPECTATOR)
			best = MIN(best, sqrt((s->pos[0] - at[0]) * (s->pos[0] - at[0]) + (s->pos[1] + 0.9 - at[1]) * (s->pos[1] + 0.9 - at[1]) +
			                      (s->pos[2] - at[2]) * (s->pos[2] - at[2])));
	}
	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		const gchar *kind = craft_entity_get_kind(e);
		gdouble p[3];

		/* (what lies about and what flies past is nobody) */
		if (g_strcmp0(kind, "item") == 0 || g_strcmp0(kind, "projectile") == 0 || g_strcmp0(kind, "body") == 0 || g_strcmp0(kind, "tnt") == 0)
			continue;
		craft_entity_get_position(e, p);
		best = MIN(best, sqrt((p[0] - at[0]) * (p[0] - at[0]) + (p[1] + 0.5 - at[1]) * (p[1] + 0.5 - at[1]) + (p[2] - at[2]) * (p[2] - at[2])));
	}
	if (best >= SENSOR_RANGE)
		return 0;
	return (guint)CLAMP((gint)ceil(CRAFT_GPLSTONE_MAX * (1.0 - best / (SENSOR_RANGE + 1.0))), 1, CRAFT_GPLSTONE_MAX);
}

/**
 * craft_gplstone_block_tick: (skip)
 * @self: the server
 * @region: the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * A block tick that is due: a button springs back, a repeater passes on
 * what it heard, a sensor looks round.
 *
 * Returns: whether the block is one of these
 */
gboolean
craft_gplstone_block_tick(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	Part part = part_at(self, region, x, y, z);
	guint own;
	guint to;

	if (part == PART_NONE)
		return FALSE;
	own = state_at(region, x, y, z) & CRAFT_BLOCK_STATE_OWN_MASK;
	switch (part)
	{
	case PART_BUTTON:
		if ((own & STATE_ON) != 0)
		{
			set_state(self, region, x, y, z, 0, CRAFT_GPLSTONE_MAX);
			craft_region_sound_near(region, "click", x + 0.5, y + 0.5, z + 0.5);
		}
		break;
	case PART_PLATE:
		if (stood_on(region, x, y, z))
			craft_region_schedule_tick(region, x, y, z, PLATE_TICKS);
		else if ((own & STATE_ON) != 0)
		{
			set_state(self, region, x, y, z, 0, CRAFT_GPLSTONE_MAX);
			craft_region_sound_near(region, "click", x + 0.5, y + 0.5, z + 0.5);
		}
		break;
	case PART_SENSOR:
		set_state(self, region, x, y, z, sensed(self, region, x, y, z), own & STATE_LEVEL);
		craft_region_schedule_tick(region, x, y, z, SENSOR_TICKS);
		break;
	case PART_REPEATER:
	case PART_GATE:
	case PART_COMPARATOR:
	{
		gboolean watches = FALSE;

		to = reckon(self, region, part, x, y, z, &watches);
		set_state(self, region, x, y, z, to, (part == PART_COMPARATOR) ? (own & STATE_LEVEL) : ((own & STATE_ON) != 0) ? CRAFT_GPLSTONE_MAX : 0u);
		/* (what it reads tells nobody when it changes) */
		if (watches)
			craft_region_schedule_tick(region, x, y, z, COMPARE_TICKS);
		break;
	}
	case PART_PISTON:
	{
		gboolean out = FALSE;
		gboolean want = at_piston(self, region, x, y, z, &out) > 0;

		if (want == out)
			break;
		if (region->pistons_moved >= PISTONS_A_TICK)
			craft_region_schedule_tick(region, x, y, z, 1);
		else
		{
			region->pistons_moved++;
			/* (stuck: it tries again when something around it changes) */
			if (craft_piston_move(self, region, x, y, z, want) == CRAFT_PISTON_WAITS)
				craft_region_schedule_tick(region, x, y, z, PISTON_WAITS);
		}
		return TRUE;
	}
	case PART_DUST:
		wake(region, x, y, z, 0, FALSE);
		break;
	case PART_POINTS:
	case PART_DOOR:
		wake(region, x, y, z, CRAFT_GPLSTONE_MAX, FALSE);
		return FALSE;
	default:
		break;
	}
	/* (what only listens may have water of its own to wake) */
	return speaks(part);
}

/* a plate under somebody's feet goes down at once */
static void
press_plate(
	CraftServer     *self,
	CraftTickRegion *region,
	gdouble          px,
	gdouble          py,
	gdouble          pz
){
	const gint x = (gint)floor(px);
	const gint y = (gint)floor(py + 0.1);
	const gint z = (gint)floor(pz);

	if (part_at(self, region, x, y, z) != PART_PLATE || (state_at(region, x, y, z) & STATE_ON) != 0 || !stood_on(region, x, y, z))
		return;
	set_state(self, region, x, y, z, STATE_ON, 0);
	craft_region_sound_near(region, "click", x + 0.5, y + 0.5, z + 0.5);
	craft_region_schedule_tick(region, x, y, z, PLATE_TICKS);
}

/**
 * craft_gplstone_region_tick: (skip)
 * @self: the server
 * @region: the region
 *
 * Every tick: who steps on a plate, then whatever changed.
 */
void
craft_gplstone_region_tick(
	CraftServer     *self,
	CraftTickRegion *region
){
	guint i;

	region->gpl_budget = DUST_BUDGET;
	region->pistons_moved = 0;
	if ((region->ticks & 1u) == 0)
	{
		for (i = 0; i < region->sessions->len; i++)
		{
			const CraftSession *s = g_ptr_array_index(region->sessions, i);

			if (!s->dead && s->mode != CRAFT_GAME_MODE_SPECTATOR)
				press_plate(self, region, s->pos[0], s->pos[1], s->pos[2]);
		}
		for (i = 0; i < region->entities->len; i++)
		{
			gdouble p[3];

			craft_entity_get_position(g_ptr_array_index(region->entities, i), p);
			press_plate(self, region, p[0], p[1], p[2]);
		}
	}
	craft_gplstone_settle(self, region);
}

/* a lever or a button on a wall or a ceiling that is gone */
static void
drop_hung(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint            from
){
	guint16 id = loaded(region, x, y, z) ? lrg_voxel_world_get_voxel(region->world, x, y, z) : LRG_VOXEL_AIR;
	const gdouble pos[3] = { x + 0.5, y + 0.5, z + 0.5 };
	g_autoptr(GArray) items = NULL;
	guint i;

	if (id == LRG_VOXEL_AIR || id >= self->gplstone->n || (self->gplstone->fixed[id] != FIXED_WALL && self->gplstone->fixed[id] != FIXED_ABOVE) ||
	    fixed_to(self, region, x, y, z) != from)
		return;
	items = craft_material_table_roll_drops(self->materials, id, NULL, g_random_int());
	set_id(self, region, x, y, z, LRG_VOXEL_AIR, 0);
	for (i = 0; i < items->len; i++)
		craft_region_spawn_item(self, region, pos, &g_array_index(items, CraftItemStack, i), NULL);
}

/**
 * craft_gplstone_block_changed: (skip)
 * @self: the server
 * @region: the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @old_id: what was there
 * @new_id: what is there now
 *
 * A block came or went: it, and when it had a say what stands around it,
 * is looked at before the tick ends.
 */
void
craft_gplstone_block_changed(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint16          old_id,
	guint16          new_id
){
	CraftGplstone *g = self->gplstone;
	gboolean spoke = old_id < g->n && speaks((Part)g->part[old_id]);
	guint k;

	/* Fix: CWE-862: only what it could speak to is told that it went; a piece
	 * of dust broken at the border switched the neighbour's machines on */
	for (k = 0; spoke && k < 6; k++)
		if (craft_claims_link_allows(self, x, z, x + dirs[k][0], z + dirs[k][2]))
		{
			wake(region, x + dirs[k][0], y + dirs[k][1], z + dirs[k][2], CRAFT_GPLSTONE_MAX, TRUE);
			/* (which of them it was fixed to went with its state) */
			if (g->fixed[old_id] != FIXED_NOT)
				wake_around(region, x + dirs[k][0], y + dirs[k][1], z + dirs[k][2], CRAFT_GPLSTONE_MAX, FALSE);
		}
	for (k = 0; k < 6 && !lrg_voxel_block_registry_is_collidable(self->registry, new_id); k++)
		drop_hung(self, region, x + dirs[k][0], y + dirs[k][1], z + dirs[k][2], k ^ 1u);
	if (new_id == LRG_VOXEL_AIR || new_id >= g->n)
		return;
	wake(region, x, y, z, 0, FALSE);
	/* (also a mod's block that speaks: its entity is there by now) */
	if (speaks((Part)g->part[new_id]) || craft_region_block_entity_at(region, x, y, z) != NULL)
		wake_around(region, x, y, z, 0, FALSE);
}

/**
 * craft_gplstone_wake: (skip)
 * @region: the region
 * @x: block X of a block entity that says something else now
 * @y: block Y
 * @z: block Z
 * @was: what it said before
 *
 * For block entities with a `signal_out` of their own.
 */
void
craft_gplstone_wake(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint            was
){
	wake_around(region, x, y, z, MIN(was, (guint)CRAFT_GPLSTONE_MAX), FALSE);
}

/**
 * craft_gplstone_use: (skip)
 * @self: the server
 * @region: the region
 * @s: the player
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * The use key on a lever or a button, or on something that can be set:
 * a repeater's delay, what a gate does, whether a comparator subtracts.
 *
 * Returns: whether it was one of them
 */
gboolean
craft_gplstone_use(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gint             x,
	gint             y,
	gint             z
){
	Part part = part_at(self, region, x, y, z);
	g_autofree gchar *line = NULL;
	guint own;

	if (part != PART_LEVER && part != PART_BUTTON && part != PART_REPEATER && part != PART_GATE && part != PART_COMPARATOR && part != PART_PORT)
		return FALSE;
	own = state_at(region, x, y, z) & CRAFT_BLOCK_STATE_OWN_MASK;
	switch (part)
	{
	case PART_LEVER:
		set_state(self, region, x, y, z, own ^ STATE_ON, ((own & STATE_ON) != 0) ? CRAFT_GPLSTONE_MAX : 0u);
		break;
	case PART_BUTTON:
		if ((own & STATE_ON) != 0)
			return TRUE;
		set_state(self, region, x, y, z, STATE_ON, 0);
		craft_region_schedule_tick(region, x, y, z, BUTTON_TICKS);
		break;
	case PART_REPEATER:
	{
		guint delay = ((own >> 1) + 1) & 3u;

		set_state(self, region, x, y, z, (own & STATE_ON) | (delay << 1), 0);
		line = g_strdup_printf("Repeater: %.1f s late.", (delay + 1) * 0.1);
		break;
	}
	case PART_GATE:
	{
		guint gate = (((own >> 1) & 7u) + 1) % CRAFT_GPLSTONE_N_GATES;

		set_state(self, region, x, y, z, (own & STATE_ON) | (gate << 1), ((own & STATE_ON) != 0) ? CRAFT_GPLSTONE_MAX : 0u);
		line = g_strdup_printf("Gate: %s, %s.", gate_names[gate], gate_says[gate]);
		break;
	}
	case PART_COMPARATOR:
		set_state(self, region, x, y, z, own ^ STATE_SUBTRACT, own & STATE_LEVEL);
		line = g_strdup((own & STATE_SUBTRACT) != 0 ? "Comparator: passes what comes in, unless a side is stronger."
		                                            : "Comparator: takes the stronger side from what comes in.");
		break;
	default:
	{
		CraftBlockEntity *e = craft_region_block_entity_at(region, x, y, z);

		line = g_strdup_printf("GPLstone port: %u comes in, %d goes out. A computer sets it: peripheral.call(side, \"setOutput\", 15).",
		                       strongest(self, region, x, y, z, NULL), e != NULL ? CRAFT_BLOCK_ENTITY_GET_CLASS(e)->signal_out(e) : 0);
		break;
	}
	}
	craft_region_sound_near(region, "click", x + 0.5, y + 0.5, z + 0.5);
	wake(region, x, y, z, 0, FALSE);
	if (line != NULL)
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
	return TRUE;
}

/* ── the port ────────────────────────────────────────────────────────── */

struct _CraftGplstonePort
{
	CraftBlockEntity parent_instance;

	guint out;      /* what a computer set */
	guint shown;    /* what its neighbours know of */
	guint in;
	gboolean looked; /* since it was loaded (what comes in is not saved) */
};

G_DEFINE_FINAL_TYPE(CraftGplstonePort, craft_gplstone_port, CRAFT_TYPE_BLOCK_ENTITY)

static gint
craft_gplstone_port_signal_out(
	CraftBlockEntity *entity
){
	return (gint)CRAFT_GPLSTONE_PORT(entity)->out;
}

static void
craft_gplstone_port_signal_in(
	CraftBlockEntity *entity,
	gpointer          region,
	guint             signal,
	guint             joined
){
	static const gchar *const side_names[6] = { "east", "west", "top", "bottom", "south", "north" };
	CraftGplstonePort *self = CRAFT_GPLSTONE_PORT(entity);
	gint x;
	gint y;
	gint z;
	guint k;

	(void)joined;
	if (self->in == signal)
		return;
	self->in = signal;
	/* the computers beside it hear of it, by the side it is on */
	craft_block_entity_get_position(entity, &x, &y, &z);
	for (k = 0; k < 6; k++)
	{
		CraftBlockEntity *e = loaded(region, x + dirs[k][0], y + dirs[k][1], z + dirs[k][2])
		                      ? craft_region_block_entity_at(region, x + dirs[k][0], y + dirs[k][1], z + dirs[k][2]) : NULL;

		/* Fix: CWE-862: nor does a port outside a claim tell a computer in it */
		if (e != NULL && CRAFT_IS_COMPUTER(e) &&
		    craft_claims_link_allows(((CraftTickRegion *)region)->server, x, z, x + dirs[k][0], z + dirs[k][2]))
			craft_computer_queue_event(CRAFT_COMPUTER(e), g_variant_new_parsed("('gplstone', [<%s>, <%x>])", side_names[k ^ 1u], (gint64)signal));
	}
}

static void
craft_gplstone_port_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftGplstonePort *self = CRAFT_GPLSTONE_PORT(entity);
	gint x;
	gint y;
	gint z;

	if (self->looked && self->shown == self->out)
		return;
	craft_block_entity_get_position(entity, &x, &y, &z);
	if (!self->looked)
	{
		self->looked = TRUE;
		wake(ctx->region, x, y, z, 0, FALSE);
		if (self->shown == self->out)
			return;
	}
	craft_gplstone_wake(ctx->region, x, y, z, self->shown);
	self->shown = self->out;
}

static GVariant *
craft_gplstone_port_call(
	CraftBlockEntity *entity,
	gpointer          computer,
	const gchar      *method,
	GVariant         *args,
	gboolean         *handled,
	GError          **error
){
	CraftGplstonePort *self = CRAFT_GPLSTONE_PORT(entity);

	(void)computer;
	*handled = TRUE;
	if (g_strcmp0(method, "getInput") == 0)
		return g_variant_ref_sink(g_variant_new_int64((gint64)self->in));
	if (g_strcmp0(method, "getOutput") == 0)
		return g_variant_ref_sink(g_variant_new_int64((gint64)self->out));
	if (g_strcmp0(method, "setOutput") == 0)
	{
		g_autoptr(GVariant) first = NULL;
		gdouble level = -1.0;

		/* (the one argument, bare or first of several) */
		if (args != NULL && g_variant_is_of_type(args, G_VARIANT_TYPE_TUPLE) && g_variant_n_children(args) > 0)
			first = g_variant_get_child_value(args, 0);
		else if (args != NULL)
			first = g_variant_ref(args);
		if (first != NULL && g_variant_is_of_type(first, G_VARIANT_TYPE_VARIANT))
		{
			GVariant *inner = g_variant_get_variant(first);

			g_variant_unref(first);
			first = inner;
		}
		if (first != NULL && g_variant_is_of_type(first, G_VARIANT_TYPE_BOOLEAN))
			level = g_variant_get_boolean(first) ? CRAFT_GPLSTONE_MAX : 0.0;
		else if (first != NULL && g_variant_is_of_type(first, G_VARIANT_TYPE_DOUBLE))
			level = g_variant_get_double(first);
		else if (first != NULL && g_variant_is_of_type(first, G_VARIANT_TYPE_INT64))
			level = (gdouble)g_variant_get_int64(first);
		if (!(level >= 0.0 && level <= CRAFT_GPLSTONE_MAX))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "setOutput takes true, false or a number from 0 to %d", CRAFT_GPLSTONE_MAX);
			return NULL;
		}
		if (self->out != (guint)level)
		{
			self->out = (guint)level;
			craft_block_entity_changed(entity);
		}
		return NULL;
	}
	*handled = FALSE;
	return NULL;
}

static void
craft_gplstone_port_save(
	CraftBlockEntity *entity,
	GVariantDict     *state
){
	g_variant_dict_insert(state, "out", "u", (guint32)CRAFT_GPLSTONE_PORT(entity)->out);
}

static void
craft_gplstone_port_load(
	CraftBlockEntity *entity,
	GVariant         *state
){
	CraftGplstonePort *self = CRAFT_GPLSTONE_PORT(entity);
	guint32 out = 0;

	if (g_variant_lookup(state, "out", "u", &out))
		self->out = MIN(out, (guint32)CRAFT_GPLSTONE_MAX);
	/* (the dust around it was saved knowing of it) */
	self->shown = self->out;
}

static guint16
craft_gplstone_port_block_state(
	CraftBlockEntity *entity
){
	CraftGplstonePort *self = CRAFT_GPLSTONE_PORT(entity);

	return (self->out > 0 || self->in > 0) ? STATE_ON : 0u;
}

static void
craft_gplstone_port_class_init(
	CraftGplstonePortClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	be->kind = "gplstone_port";
	be->tick = craft_gplstone_port_tick;
	be->save = craft_gplstone_port_save;
	be->load = craft_gplstone_port_load;
	be->call = craft_gplstone_port_call;
	be->block_state = craft_gplstone_port_block_state;
	be->signal_out = craft_gplstone_port_signal_out;
	be->signal_in = craft_gplstone_port_signal_in;
}

static void
craft_gplstone_port_init(
	CraftGplstonePort *self
){
	(void)self;
}

/**
 * craft_gplstone_port_new:
 *
 * Returns: (transfer full): a port: what a computer reads and sets a signal
 *   with
 */
CraftBlockEntity *
craft_gplstone_port_new(void)
{
	return g_object_new(CRAFT_TYPE_GPLSTONE_PORT, NULL);
}

/* ── tables ──────────────────────────────────────────────────────────── */

/* one gplstone.yaml: the game's, or a mod's that adds to it */
static gboolean
read_table(
	CraftServer  *self,
	const gchar  *path,
	GError      **error
){
	CraftGplstone *g = self->gplstone;
	g_autoptr(YamlParser) parser = yaml_parser_new();
	YamlNode *root;
	YamlMapping *map;
	YamlSequence *list;
	guint i;

	if (!yaml_parser_load_from_file(parser, path, error))
	{
		g_prefix_error(error, "%s: ", path);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	map = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	if (map == NULL)
		return TRUE;
	list = yaml_mapping_has_member(map, "obeys") ? yaml_mapping_get_sequence_member(map, "obeys") : NULL;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
		if (yaml_sequence_get_string_element(list, i) != NULL)
			g_hash_table_add(g->obeys, g_strdup(yaml_sequence_get_string_element(list, i)));
	list = yaml_mapping_has_member(map, "swaps") ? yaml_mapping_get_sequence_member(map, "swaps") : NULL;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		const gchar *off = (m != NULL && yaml_mapping_has_member(m, "without")) ? yaml_mapping_get_string_member(m, "without") : NULL;
		const gchar *on = (m != NULL && yaml_mapping_has_member(m, "with")) ? yaml_mapping_get_string_member(m, "with") : NULL;
		guint16 a = (off != NULL) ? lrg_voxel_block_registry_lookup(self->registry, off) : LRG_VOXEL_AIR;
		guint16 b = (on != NULL) ? lrg_voxel_block_registry_lookup(self->registry, on) : LRG_VOXEL_AIR;

		if (a == LRG_VOXEL_AIR || b == LRG_VOXEL_AIR || a == b || g->part[a] != PART_NONE || g->part[b] != PART_NONE)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: swaps: \"%s\" and \"%s\" are not two blocks free for it", path,
			            off != NULL ? off : "(none)", on != NULL ? on : "(none)");
			return FALSE;
		}
		g->part[a] = g->part[b] = PART_SWAP;
		g->swap[a] = b;
		g->swap[b] = a;
		g->lit[b] = 1;
	}
	return TRUE;
}

/**
 * craft_gplstone_init: (skip)
 * @self: the server, its registries and mods loaded
 * @error: return location for a #GError
 *
 * Finds the blocks and reads data/gplstone.yaml and the mods'.
 *
 * Returns: %FALSE when the game's own file is broken (a mod's is left out,
 *   with a warning)
 */
gboolean
craft_gplstone_init(
	CraftServer  *self,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "gplstone.yaml", NULL);
	g_autoptr(GPtrArray) more = craft_server_mod_data_dirs(self, "gplstone.yaml");
	CraftGplstone *g = g_new0(CraftGplstone, 1);
	guint i;

	self->gplstone = g;
	g->n = lrg_voxel_block_registry_get_count(self->registry);
	g->part = g_new0(guint8, g->n);
	g->open = g_new0(guint8, g->n);
	g->swap = g_new0(guint16, g->n);
	g->lit = g_new0(guint8, g->n);
	g->fixed = g_new0(guint8, g->n);
	g->obeys = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	for (i = 0; i < G_N_ELEMENTS(parts); i++)
	{
		guint16 id = lrg_voxel_block_registry_lookup(self->registry, parts[i].name);

		if (id == LRG_VOXEL_AIR || id >= g->n)
			continue;
		g->part[id] = (guint8)parts[i].part;
		if (parts[i].part == PART_LEVER || parts[i].part == PART_BUTTON || parts[i].part == PART_PLATE)
			g->fixed[id] = g_str_has_suffix(parts[i].name, "_wall") ? FIXED_WALL : g_str_has_suffix(parts[i].name, "_ceiling") ? FIXED_ABOVE : FIXED_BELOW;
		g->open[id] = g_str_has_suffix(parts[i].name, "_open") ? 1 : 0;
		/* (its top half hears too, and is told apart by it) */
		if (craft_parts_upper(self->parts, id) != LRG_VOXEL_AIR)
		{
			g->part[craft_parts_upper(self->parts, id)] = (guint8)parts[i].part;
			g->open[craft_parts_upper(self->parts, id)] = g->open[id];
		}
	}
	if (!read_table(self, path, error))
		return FALSE;
	for (i = 0; i < more->len; i++)
	{
		g_autoptr(GError) local = NULL;
		g_autofree gchar *theirs = g_build_filename(g_ptr_array_index(more, i), "gplstone.yaml", NULL);

		if (!read_table(self, theirs, &local))
			g_warning("%s", local->message);
	}
	return TRUE;
}

/**
 * craft_gplstone_clear: (skip)
 * @self: the server
 */
void
craft_gplstone_clear(
	CraftServer *self
){
	CraftGplstone *g = g_steal_pointer(&self->gplstone);

	if (g == NULL)
		return;
	g_free(g->part);
	g_free(g->open);
	g_free(g->swap);
	g_free(g->lit);
	g_free(g->fixed);
	g_hash_table_unref(g->obeys);
	g_free(g);
}
