/* craft-power-grid.c - a tick region's electricity
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Each tick region keeps its own networks (CraftPowerGrid), on its own
 * thread, like everything else in its shard:
 *
 *   1. Find them: when a wire or a device changed in the region (or once
 *      a second anyway, which also covers chunks moving between regions),
 *      every power device's ports are followed onto touching conductor
 *      blocks and each run of touching wire carrying one current (AC or
 *      DC; different kinds splice where they touch) is flooded (breadth
 *      first, in loaded chunks of the region, at most 4096 blocks): one
 *      network, at the limits of its weakest kind (the lowest insulation
 *      and ampacity) and the average resistance of its blocks.  A
 *      converter's back face is its input and its front its output, by the
 *      block's facing.  Wind turbines count their tower, solar panels look
 *      up for open sky (both cached here).
 *   2. Tell the devices the daylight and wind (time of day; the weather
 *      later) and solve every network (craft_power_solve()).
 *   3. Deal with what went wrong, by server.power.failures_* for the
 *      world's game mode: wire carrying more than its ampacity heats, and
 *      after two seconds of it one of its blocks melts (in the harsh mode
 *      a high-voltage one explodes); a device fed more than 110 % of its
 *      voltage burns out (in the harsh mode with a bang) and leaves scrap;
 *      a voltage over a wire's insulation melts the wire.  The forgiving
 *      mode never breaks anything: the solver holds an overload to the
 *      ampacity and wrong voltages simply do not run.
 *
 * Long networks that must reach across regions or into unloaded chunks
 * (transmission lines, pipelines) are the global network's (a later
 * version): a region's network stops at the region's edge.
 */

#include "craft-server-private.h"

#include <math.h>
#include <string.h>

#define MAX_CONDUCTORS   (4096)
#define REBUILD_TICKS    (20)
/*
 * Fix: CWE-400 / CWE-770 - a player placing and breaking wire every tick
 * made the region find every network again every tick (a flood over every
 * conductor and a walk over every block entity).  A change rebuilds at
 * once when the grid has been quiet; after a rebuild the next one waits
 * REBUILD_HOLD_MIN ticks plus four ticks' worth per tick the last one cost,
 * so rebuilding never takes much more than a fifth of the region's tick
 * (and never longer than the periodic REBUILD_TICKS).
 */
#define REBUILD_HOLD_MIN (2)
/*
 * Fix: CWE-400 - one overvoltage on a network of thousands of lamps burned
 * (and, harsh, exploded) every one of them in a single tick.  At most this
 * many blocks break per region tick; the rest go on the next ones, if the
 * fault is still there.
 */
#define MAX_BREAKS_PER_TICK (8)
#define HEAT_LIMIT       (2.0)     /* seconds-equivalent of overload before a block melts */
#define SKY_REACH        (48)
#define MAX_TOWER        (64)

static const gint dirs[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };

typedef struct
{
	const CraftPowerWire *wire;        /* the kind it was found from */
	CraftPowerWire        mixed;       /* the limits it runs at: the weakest of its kinds */
	GArray               *conductors;  /* (element-type gint64) block keys */
	GArray               *nodes;       /* (element-type CraftPowerNode) */
	GArray               *where;       /* (element-type gint64) each node's block key */
	gdouble               volts;       /* what a source on it sets, 0 for none; and what they offer: found by rebuild() */
	gdouble               own;         /* what stands on it could give, less what the loads put on it so far take */
	gint                  links;       /* the first breaker or converter that feeds it, -1: none */
	gboolean              spoilt;      /* two voltages on it, or more than its insulation bears: it gives nothing */
	gdouble               heat;
	guint                 id;
	gint64                key;         /* its lowest block: what its heat is kept by */
	CraftPowerReport      report;
} Network;

struct _CraftPowerGrid
{
	gboolean    dirty;
	gboolean    built_once;   /* a rebuild has happened (the first is never held) */
	guint       hold;         /* ticks a dirty grid waits after the last rebuild */
	guint64     built;        /* region tick it was built at */
	GPtrArray  *networks;     /* (element-type Network) owned */
	GHashTable *network_of;   /* conductor key → Network (unowned) */
	GPtrArray  *devices;      /* (element-type CraftPowerDevice) refs: every device, for orphans */
	GHashTable *placed;       /* CraftPowerDevice → port mask on a network */
	GHashTable *shared;       /* set of device + port: sources on several networks */
	GHashTable *chosen;       /* load's device + port → key of the run it draws from: kept when another is hardly better */
	GHashTable *tower;        /* CraftPowerUnit → tower height */
	GHashTable *sky;          /* CraftPowerUnit → open sky (1/2) */
	GHashTable *heat;         /* lowest conductor key → heat, kept across rebuilds */
	guint       next_id;
};

static void
network_free(
	gpointer data
){
	Network *n = data;

	g_array_unref(n->conductors);
	g_array_unref(n->nodes);
	g_array_unref(n->where);
	g_free(n);
}

/**
 * craft_power_grid_new: (skip)
 *
 * Returns: (transfer full): an empty grid for a region
 */
CraftPowerGrid *
craft_power_grid_new(void)
{
	CraftPowerGrid *g = g_new0(CraftPowerGrid, 1);

	g->dirty = TRUE;
	g->networks = g_ptr_array_new_with_free_func(network_free);
	g->network_of = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	g->devices = g_ptr_array_new_with_free_func(g_object_unref);
	g->placed = g_hash_table_new(g_direct_hash, g_direct_equal);
	g->shared = g_hash_table_new(g_direct_hash, g_direct_equal);
	g->chosen = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	g->tower = g_hash_table_new(g_direct_hash, g_direct_equal);
	g->sky = g_hash_table_new(g_direct_hash, g_direct_equal);
	g->heat = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	g->next_id = 1;
	return g;
}

/**
 * craft_power_grid_free: (skip)
 * @g: (nullable): a grid
 */
void
craft_power_grid_free(
	CraftPowerGrid *g
){
	if (g == NULL)
		return;
	g_ptr_array_unref(g->networks);
	g_hash_table_unref(g->network_of);
	g_ptr_array_unref(g->devices);
	g_hash_table_unref(g->placed);
	g_hash_table_unref(g->shared);
	g_hash_table_unref(g->chosen);
	g_hash_table_unref(g->tower);
	g_hash_table_unref(g->sky);
	g_hash_table_unref(g->heat);
	g_free(g);
}

/**
 * craft_power_grid_mark_dirty: (skip)
 * @g: (nullable): a region's grid
 *
 * A wire or device changed: find the networks again before the next solve.
 */
void
craft_power_grid_mark_dirty(
	CraftPowerGrid *g
){
	if (g != NULL)
		g->dirty = TRUE;
}

static gboolean
loaded(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	CraftChunkPos c;

	craft_chunk_pos_from_block(x, y, z, &c);
	return lrg_voxel_world_has_chunk(region->world, c.x, c.y, c.z);
}

static void
key_to_pos(
	gint64  key,
	gint   *x,
	gint   *y,
	gint   *z
);

/* the wire a block is, or NULL */
static const CraftPowerWire *
wire_at(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	guint16 id;

	if (!loaded(region, x, y, z))
		return NULL;
	id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	return (id != LRG_VOXEL_AIR) ? g_hash_table_lookup(self->power_wire_of, GUINT_TO_POINTER(id)) : NULL;
}

/* floods the run of @wire from (x,y,z) into a new network */
static Network *
flood(
	CraftServer          *self,
	CraftTickRegion      *region,
	CraftPowerGrid       *g,
	const CraftPowerWire *wire,
	gint                  x,
	gint                  y,
	gint                  z
){
	Network *n = g_new0(Network, 1);
	guint head = 0;
	gint64 key = craft_block_key(x, y, z);

	gdouble ohms = wire->resistance;
	gboolean mixed = FALSE;

	n->wire = wire;
	n->mixed = *wire;
	n->conductors = g_array_new(FALSE, FALSE, sizeof(gint64));
	n->nodes = g_array_new(FALSE, FALSE, sizeof(CraftPowerNode));
	n->where = g_array_new(FALSE, FALSE, sizeof(gint64));
	n->id = g->next_id++;
	g_array_append_val(n->conductors, key);
	g_hash_table_insert(g->network_of, g_memdup2(&key, sizeof(key)), n);
	while (head < n->conductors->len && n->conductors->len < MAX_CONDUCTORS)
	{
		gint cx;
		gint cy;
		gint cz;
		guint d;

		key_to_pos(g_array_index(n->conductors, gint64, head++), &cx, &cy, &cz);
		for (d = 0; d < 6; d++)
		{
			gint nx = cx + dirs[d][0];
			gint ny = cy + dirs[d][1];
			gint nz = cz + dirs[d][2];
			gint64 nk = craft_block_key(nx, ny, nz);

			const CraftPowerWire *other;

			if (g_hash_table_contains(g->network_of, &nk) || (other = wire_at(self, region, nx, ny, nz)) == NULL ||
			    other->current != wire->current)
				continue;
			/* a splice: the network runs at its weakest kind's limits */
			if (other != wire)
			{
				mixed = TRUE;
				n->mixed.max_voltage = MIN(n->mixed.max_voltage, other->max_voltage);
				n->mixed.ampacity = MIN(n->mixed.ampacity, other->ampacity);
			}
			ohms += other->resistance;
			g_array_append_val(n->conductors, nk);
			g_hash_table_insert(g->network_of, g_memdup2(&nk, sizeof(nk)), n);
		}
	}
	n->mixed.resistance = ohms / (gdouble)n->conductors->len;
	if (mixed)
		n->mixed.label = NULL;   /* described by its first kind, "and others" */
	g_ptr_array_add(g->networks, n);
	return n;
}

/* craft_block_key()'s inverse */
static void
key_to_pos(
	gint64  key,
	gint   *x,
	gint   *y,
	gint   *z
){
	craft_block_key_to_pos(key, x, y, z);
}

/* the faces a port's mask means for a block facing @facing */
static guint8
resolve_faces(
	guint8 faces,
	guint  facing
){
	/* front: north -Z (5), east +X (0), south +Z (4), west -X (1) */
	static const guint front[4] = { 5, 0, 4, 1 };
	static const guint back[4] = { 4, 1, 5, 0 };
	guint8 out = faces & CRAFT_POWER_FACES_ALL;

	if ((faces & CRAFT_POWER_FACES_FRONT) != 0)
		out |= (guint8)(1u << front[facing & 3]);
	if ((faces & CRAFT_POWER_FACES_BACK) != 0)
		out |= (guint8)(1u << back[facing & 3]);
	return out;
}

/* tower blocks straight under a wind turbine */
static guint
tower_under(
	CraftServer          *self,
	CraftTickRegion      *region,
	const CraftPowerSpec *spec,
	gint                  x,
	gint                  y,
	gint                  z
){
	guint16 tower = (spec->tower != NULL) ? lrg_voxel_block_registry_lookup(self->registry, spec->tower) : 0;
	guint n = 0;

	while (tower != 0 && n < MAX_TOWER && loaded(region, x, y - 1 - (gint)n, z) &&
	       lrg_voxel_world_get_voxel(region->world, x, y - 1 - (gint)n, z) == tower)
		n++;
	return n;
}

/* no block (within SKY_REACH, in loaded chunks) above a solar panel */
static gboolean
open_sky(
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	gint i;

	for (i = 1; i <= SKY_REACH && loaded(region, x, y + i, z); i++)
		if (lrg_voxel_world_get_voxel(region->world, x, y + i, z) != LRG_VOXEL_AIR)
			return FALSE;
	return TRUE;
}

/* a port and the runs of wire it touches, until it is known which are live */
typedef struct
{
	CraftPowerDevice *device;
	CraftPowerPort    port;
	guint             index;
	gint64            where;
	Network          *nets[6];
	guint             n_nets;
	gboolean          passes;    /* the back of a breaker or a converter: what it wants is what goes through it */
} Reach;

/* a breaker or a converter, from the run at its back to the one at its front */
typedef struct
{
	Network       *in;
	Network       *out;
	CraftPowerPort need;   /* what it can take at its back */
	gdouble        most;
	gint           next;   /* the next one into the same run, -1: none */
} Link;

static void
attach(
	Network     *n,
	const Reach *at
){
	CraftPowerNode node;

	memset(&node, 0, sizeof(node));
	node.device = at->device;
	node.port = at->index;
	g_array_append_val(n->nodes, node);
	g_array_append_val(n->where, at->where);
}

/* a source, a battery or a load that regulates says what its wire is at */
static void
powers(
	Network     *n,
	const Reach *at,
	const Reach *back,
	GArray      *links,
	gdouble      dt
){
	if (at->port.current != CRAFT_POWER_ANY && at->port.current != n->wire->current)
		return;
	if (at->port.voltage > 0.0)
	{
		if (n->volts > 0.0 && fabs(n->volts - at->port.voltage) > 0.05 * MAX(n->volts, at->port.voltage))
			n->spoilt = TRUE;
		n->volts = MAX(n->volts, at->port.voltage);
		if (n->volts > n->mixed.max_voltage * 1.0001)
			n->spoilt = TRUE;
	}
	if (at->port.role != CRAFT_POWER_ROLE_LOAD)
	{
		/* (its share: what stands on two runs can't give each of them all) */
		gdouble could = craft_power_device_could(at->device, at->index, dt) / MAX(at->n_nets, 1u);

		if (at->index == 1)
		{
			Link l;

			if (back->n_nets > 0 && back->nets[0] != n)
			{
				l.in = back->nets[0];
				l.need = back->port;
				l.out = n;
				l.most = could;
				g_array_append_val(links, l);
			}
		}
		else
			n->own += could;
	}
}

/* where a load's choice is kept: its block, and which of its ports */
static gint64
choice_key(
	const Reach *at
){
	return at->where ^ ((gint64)at->index << 62);
}

/* how many breakers and converters in a row are looked through, and how many
 * in all for one load (a maze of them must not cost the tick its time) */
#define LOOK_THROUGH (4)
#define LOOKS        (64)

/* whether what stands at the back of @l is of use to it: a converter shows
 * its voltage whatever it is fed */
static gboolean
usable(
	const Link *l
){
	return !l->in->spoilt && l->in->volts >= l->need.min_voltage * 0.9 &&
	       (l->need.max_voltage <= 0.0 || l->in->volts <= l->need.max_voltage * 1.1) &&
	       (l->need.current == CRAFT_POWER_ANY || l->need.current == l->in->wire->current);
}

/* what a run could give yet: what stands on it, and through a breaker or a
 * converter what stands behind that and is not used already */
static gdouble
spare(
	const Network *n,
	const GArray  *links,
	guint          deep,
	guint         *looks
){
	gdouble sum = n->own;
	gint i;

	for (i = n->links; i >= 0 && deep > 0 && *looks > 0; i = g_array_index(links, Link, i).next)
	{
		const Link *l = &g_array_index(links, Link, i);

		(*looks)--;
		if (usable(l))
			sum += MAX(0.0, MIN(l->most, spare(l->in, links, deep - 1, looks)));
	}
	return sum;
}

/* @watts of it are taken: of what stands on the run first, then through what
 * feeds it, so that the next load sees what is left everywhere */
static void
take(
	Network *n,
	GArray  *links,
	gdouble  watts,
	guint    deep,
	guint   *looks
){
	gdouble here = CLAMP(n->own, 0.0, watts);
	gint i;

	n->own -= here;
	watts -= here;
	for (i = n->links; i >= 0 && deep > 0 && watts > 0.0 && *looks > 0; i = g_array_index(links, Link, i).next)
	{
		Link *l = &g_array_index(links, Link, i);
		gdouble through;

		(*looks)--;
		if (!usable(l))
			continue;
		through = MIN(watts, MAX(0.0, MIN(l->most, spare(l->in, links, deep - 1, looks))));
		if (through <= 0.0)
			continue;
		take(l->in, links, through, deep - 1, looks);
		l->most -= through;
		watts -= through;
	}
	/* (more than there is: it runs short) */
	n->own -= watts;
}

/*
 * best_run:
 *
 * The run of wire a load draws from (0.97): the one that can cover most of
 * what it wants, beside the loads it has already; else one with a voltage,
 * else one of its current, else any (so that the machine can say what is
 * wrong).  A machine used to be on all of them and to believe whichever was
 * solved last, so a loose end of cable on its other side switched it off.
 * It is looked at again with every rebuild, once a second at least: when
 * one feed fails the other takes over.  It stays where it is unless the
 * other is clearly better, or loads would go to and fro.
 */
static Network *
best_run(
	CraftPowerGrid *g,
	const Reach    *at,
	GArray         *links,
	gdouble         dt
){
	gint64 where = choice_key(at);
	const gint64 *had = g_hash_table_lookup(g->chosen, &where);
	gdouble want = MAX(1.0, craft_power_device_want(at->device, at->index, dt));
	Network *best = NULL;
	gdouble most = -1.0;
	guint i;

	for (i = 0; i < at->n_nets; i++)
	{
		Network *n = at->nets[i];
		guint looks = LOOKS;
		gdouble left = spare(n, links, LOOK_THROUGH, &looks);
		gdouble score = 0.0;

		if (at->port.current == CRAFT_POWER_ANY || at->port.current == n->wire->current)
		{
			score = 1.0;
			if (n->volts > 0.0)
				score = 2.0;
			if (n->volts > 0.0 && !n->spoilt && n->volts >= at->port.min_voltage * 0.9 &&
			    (at->port.max_voltage <= 0.0 || n->volts <= at->port.max_voltage * 1.1))
				score = 3.0 + CLAMP(left / want, 0.0, 1.0);
			/* (no loyalty to a wire that has nothing) */
			if (had != NULL && *had == n->key && left > 0.0)
				score += 0.15;
		}
		if (score > most)
		{
			most = score;
			best = n;
		}
	}
	if (best != NULL)
	{
		guint looks = LOOKS;

		/* (not for a breaker or a converter: the loads behind it take it through
		 * there, and counted twice a feed in use looked worse than an idle one:
		 * a machine between two of them went to and fro) */
		if (!at->passes)
			take(best, links, want, LOOK_THROUGH, &looks);
		if (had == NULL || *had != best->key)
			g_hash_table_replace(g->chosen, g_memdup2(&where, sizeof(where)), g_memdup2(&best->key, sizeof(gint64)));
	}
	return best;
}

static void
rebuild(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftPowerGrid  *g
){
	GHashTableIter iter;
	gpointer v;
	gint64 started = g_get_monotonic_time();
	gint64 tick_us = G_USEC_PER_SEC / MAX(self->tick_rate, 1u);
	gdouble dt = 1.0 / MAX(self->tick_rate, 1u);
	g_autoptr(GArray) loads = g_array_new(FALSE, FALSE, sizeof(Reach));
	g_autoptr(GArray) links = g_array_new(FALSE, FALSE, sizeof(Link));

	g_ptr_array_set_size(g->networks, 0);
	g_hash_table_remove_all(g->shared);
	g_hash_table_remove_all(g->network_of);
	g_ptr_array_set_size(g->devices, 0);
	g_hash_table_remove_all(g->placed);
	g_hash_table_remove_all(g->tower);
	g_hash_table_remove_all(g->sky);
	g->dirty = FALSE;
	g->built_once = TRUE;
	g->built = region->ticks;

	g_hash_table_iter_init(&iter, region->block_entities);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftBlockEntity *be = v;
		CraftPowerDevice *dev;
		CraftPowerPort ports[2];
		guint n_ports;
		guint mask = 0;
		Reach back;
		guint p;
		gint x;
		gint y;
		gint z;
		guint facing;

		if (!CRAFT_IS_POWER_DEVICE(be))
			continue;
		dev = CRAFT_POWER_DEVICE(be);
		g_ptr_array_add(g->devices, g_object_ref(dev));
		craft_block_entity_get_position(be, &x, &y, &z);
		facing = (lrg_voxel_world_get_state(region->world, x, y, z) >> CRAFT_BLOCK_STATE_FACING_SHIFT) & 3;

		/* the world around a panel or a turbine */
		if (CRAFT_IS_POWER_UNIT(be))
		{
			const CraftPowerSpec *spec = craft_power_unit_get_spec(CRAFT_POWER_UNIT(be));

			if (spec->kind == CRAFT_POWER_KIND_WIND)
				g_hash_table_insert(g->tower, be, GUINT_TO_POINTER(tower_under(self, region, spec, x, y, z)));
			else if (spec->kind == CRAFT_POWER_KIND_SOLAR)
				g_hash_table_insert(g->sky, be, GUINT_TO_POINTER(open_sky(region, x, y, z) ? 2u : 1u));
		}

		/* each port and the runs it touches; what gives power goes on all of its
		 * own current (it shares its output between them, see the tick) */
		n_ports = craft_power_device_get_ports(dev, ports);
		memset(&back, 0, sizeof(back));
		for (p = 0; p < n_ports; p++)
		{
			guint8 faces = resolve_faces(ports[p].faces, facing);
			gboolean fits = FALSE;
			Reach at;
			guint d;
			guint k;

			memset(&at, 0, sizeof(at));
			at.device = dev;
			at.port = ports[p];
			at.index = p;
			at.where = craft_block_key(x, y, z);
			at.passes = n_ports == 2 && p == 0;
			for (d = 0; d < 6; d++)
			{
				const CraftPowerWire *wire;
				Network *net;
				gint nx = x + dirs[d][0];
				gint ny = y + dirs[d][1];
				gint nz = z + dirs[d][2];
				gint64 nk = craft_block_key(nx, ny, nz);

				if ((faces & (1u << d)) == 0 || (wire = wire_at(self, region, nx, ny, nz)) == NULL)
					continue;
				net = g_hash_table_lookup(g->network_of, &nk);
				if (net == NULL)
					net = flood(self, region, g, wire, nx, ny, nz);
				for (k = 0; k < at.n_nets && at.nets[k] != net; k++)
					;
				if (k == at.n_nets)
					at.nets[at.n_nets++] = net;
				fits = fits || ports[p].current == CRAFT_POWER_ANY || ports[p].current == wire->current;
			}
			if (at.n_nets == 0)
				continue;
			mask |= 1u << p;
			if (p == 0)
				back = at;
			if (ports[p].role == CRAFT_POWER_ROLE_LOAD)
			{
				g_array_append_val(loads, at);
				continue;
			}
			for (k = 0; k < at.n_nets; k++)
			{
				if (fits && ports[p].current != CRAFT_POWER_ANY && ports[p].current != at.nets[k]->wire->current)
					continue;
				attach(at.nets[k], &at);
				powers(at.nets[k], &at, &back, links, dt);
			}
			if (at.n_nets > 1)
				g_hash_table_add(g->shared, (gchar *)dev + p);
		}
		g_hash_table_insert(g->placed, dev, GUINT_TO_POINTER(mask));
	}

	/* the choices of machines long gone: start afresh now and then */
	if (g_hash_table_size(g->chosen) > 2 * loads->len + 64)
		g_hash_table_remove_all(g->chosen);

	/* what each run is known by: its lowest block (the first found depends on
	 * which device was looked at first) */
	{
		guint i;
		guint k;

		for (i = 0; i < g->networks->len; i++)
		{
			Network *n = g_ptr_array_index(g->networks, i);

			n->key = g_array_index(n->conductors, gint64, 0);
			for (k = 1; k < n->conductors->len; k++)
				n->key = MIN(n->key, g_array_index(n->conductors, gint64, k));
		}
	}

	/* what feeds each run through a breaker or a converter */
	{
		guint i;

		for (i = 0; i < g->networks->len; i++)
			((Network *)g_ptr_array_index(g->networks, i))->links = -1;
		for (i = 0; i < links->len; i++)
		{
			Link *l = &g_array_index(links, Link, i);

			l->next = l->out->links;
			l->out->links = (gint)i;
		}
	}

	/* the loads, now that it is known which wire is live: those that set a
	 * voltage of their own (a charge controller's input) first, then those with
	 * one wire, then whoever has a choice, of what the others leave */
	{
		guint pass;
		guint i;

		for (pass = 0; pass < 3; pass++)
			for (i = 0; i < loads->len; i++)
			{
				const Reach *at = &g_array_index(loads, Reach, i);
				Network *n;

				if (pass != ((at->port.voltage > 0.0) ? 0u : (at->n_nets == 1) ? 1u : 2u))
					continue;
				n = best_run(g, at, links, dt);
				if (n == NULL)
					continue;
				attach(n, at);
				powers(n, at, at, links, dt);
			}
	}

	/* a network keeps its heat across a rebuild (keyed by its lowest block) */
	{
		guint i;

		for (i = 0; i < g->networks->len; i++)
		{
			Network *n = g_ptr_array_index(g->networks, i);
			gdouble *h = g_hash_table_lookup(g->heat, &n->key);

			n->heat = (h != NULL) ? *h : 0.0;
		}
		g_hash_table_remove_all(g->heat);
	}

	/* how long the next change must wait: more for a rebuild that was dear */
	g->hold = (guint)CLAMP(REBUILD_HOLD_MIN + 4 * (g_get_monotonic_time() - started) / MAX(tick_us, (gint64)1),
	                       REBUILD_HOLD_MIN, REBUILD_TICKS);
}

/* the sun and the wind at this moment (the weather adds to these later) */
static void
environment(
	CraftServer           *self,
	CraftPowerEnvironment *env
){
	guint64 time;
	guint64 t;
	gdouble ticks;

	g_mutex_lock(&self->level_lock);
	time = self->level->time;
	g_mutex_unlock(&self->level_lock);
	t = time % 24000;
	/* sunrise at 0, noon at 6000, sunset at 12000 */
	env->daylight = (t < 12000) ? sin(G_PI * (gdouble)t / 12000.0) : 0.0;
	env->daylight = MAX(0.0, env->daylight);
	env->night = (t >= 12500 && t < 23500);
	/* a slow, deterministic breeze between calm and a gale */
	ticks = (gdouble)time;
	env->wind = 7.0 + 3.5 * sin(ticks / 9000.0 * 2.0 * G_PI) + 2.0 * sin(ticks / 1700.0 + 1.3) +
	            0.8 * sin(ticks / 311.0 + 0.4);
	env->wind = MAX(0.0, env->wind);
}

static CraftPowerFailures
failures_now(
	CraftServer *self
){
	CraftGameMode mode;

	g_mutex_lock(&self->level_lock);
	mode = self->level->game_mode;
	g_mutex_unlock(&self->level_lock);
	switch (mode)
	{
	case CRAFT_GAME_MODE_SURVIVAL:
		return self->power_failures_survival;
	case CRAFT_GAME_MODE_CREATIVE:
		return self->power_failures_creative;
	default:
		return CRAFT_POWER_FAILURES_FORGIVING;
	}
}

/* a block melts or burns out: gone, with an optional bang and scrap */
static void
destroy_block(
	CraftServer     *self,
	CraftTickRegion *region,
	gint64           key,
	gboolean         bang,
	gboolean         scrap,
	gboolean         bolt,
	const gchar     *why
){
	g_autoptr(GArray) edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	CraftBlockEdit e;
	gdouble pos[3];
	gint x;
	gint y;
	gint z;

	craft_block_key_to_pos(key, &x, &y, &z);
	e.x = x;
	e.y = y;
	e.z = z;
	e.old_id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	e.new_id = LRG_VOXEL_AIR;
	/*
	 * Fix: CWE-367 / CWE-285 - the key was found when the networks were (a
	 * rebuild may be held back), and the block there can have been replaced
	 * since.  Only a wire or a device may melt or burn: never whatever
	 * someone put in its place (stone, a chest of another player).
	 */
	if (e.old_id == LRG_VOXEL_AIR || !craft_power_is_power_block(self, e.old_id))
		return;
	pos[0] = x + 0.5;
	pos[1] = y + 0.5;
	pos[2] = z + 0.5;
	g_message("power: %s at %d %d %d %s", lrg_voxel_block_registry_get_name(self->registry, e.old_id), x, y, z, why);
	/* (0.97) whoever stands by sees what happened, and why: it was said to the
	 * server's log only, and a lamp just turned into scrap */
	{
		const CraftPowerSpec *spec = craft_power_table_get_spec(craft_power_table_get_default(), lrg_voxel_block_registry_get_name(self->registry, e.old_id));
		const CraftPowerWire *wire = craft_power_table_get_wire(craft_power_table_get_default(), lrg_voxel_block_registry_get_name(self->registry, e.old_id));
		g_autofree gchar *what = craft_recipe_humanize(lrg_voxel_block_registry_get_name(self->registry, e.old_id));
		/* (0.122: after a bolt it spoke of volts and a transformer) */
		g_autofree gchar *line = bolt
		                         ? g_strdup_printf("Lightning burnt out the %s. A lightning rod near your machines draws the bolts, and a breaker in their wire trips instead.",
		                                           what)
		                         : (scrap && spec != NULL && spec->max_voltage > 0.0)
		                         ? g_strdup_printf("The %s burnt out: it takes at most %.0f V, and this wire carries more. A transformer lowers it.", what,
		                                           spec->max_voltage)
		                         : (!scrap && wire != NULL)
		                         ? g_strdup_printf("The %s melted: it carries %.0f A, and the machines behind it drew more. Give some a line of their own, or lay a thicker one.",
		                                           what, wire->ampacity)
		                         : g_strdup_printf("The %s %s.", what, scrap ? "burnt out: too high a voltage" : "melted: more was drawn through it than it carries");
		CraftBlockEntity *it = g_hash_table_lookup(region->block_entities, &key);
		const gchar *owner = (it != NULL) ? craft_block_entity_get_owner(it) : NULL;
		guint i;

		for (i = 0; i < region->sessions->len; i++)
		{
			CraftSession *s = g_ptr_array_index(region->sessions, i);

			if (fabs(s->pos[0] - pos[0]) < 24.0 && fabs(s->pos[1] - pos[1]) < 24.0 && fabs(s->pos[2] - pos[2]) < 24.0)
				craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
			/* (0.122: and whose it was, from further off: where it stood) */
			else if (owner != NULL && g_strcmp0(s->name, owner) == 0)
			{
				g_autofree gchar *where = g_strdup_printf("Your %s at %d %d %d: %s", what, x, y, z, line);

				craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", where));
			}
		}
	}
	lrg_voxel_world_set_voxel(region->world, x, y, z, LRG_VOXEL_AIR);
	g_array_append_val(edits, e);
	craft_region_apply_edits(self, region, edits, 0.0);
	if (scrap && self->power_scrap != 0)
	{
		CraftItemStack st = { self->power_scrap, 1, 0, 0 };

		craft_region_spawn_item(self, region, pos, &st, NULL);
	}
	if (bang)
		craft_region_explode(self, region, pos, 1.5, 0, 0);
}

/**
 * craft_power_region_tick: (skip)
 * @self: the server
 * @region: the region (its thread)
 *
 * Solves the region's networks for this tick, before its block entities
 * tick (so they know what they got).
 */
void
craft_power_region_tick(
	CraftServer     *self,
	CraftTickRegion *region
){
	CraftPowerGrid *g;
	CraftPowerEnvironment env;
	CraftPowerFailures failures;
	guint16 vent;
	g_autoptr(GArray) burn = NULL;     /* device keys that burn out */
	g_autoptr(GArray) melt = NULL;     /* conductor keys that melt */
	g_autoptr(GArray) bangs = NULL;    /* per entry of burn then melt: explode */
	g_autoptr(GHashTable) sums = NULL; /* device + port → what it settled in all: sources on several networks */
	gdouble dt = 1.0 / self->tick_rate;
	guint i;

	if (self->power == NULL || self->power_wire_of == NULL)
		return;
	if (region->power == NULL)
		region->power = craft_power_grid_new();
	g = region->power;
	/* a change rebuilds at once when quiet, then at the pace rebuild() allows; and every REBUILD_TICKS anyway */
	if ((g->dirty && (!g->built_once || region->ticks < g->built || region->ticks - g->built >= g->hold)) ||
	    region->ticks < g->built || region->ticks - g->built >= REBUILD_TICKS)
		rebuild(self, region, g);
	if (g->devices->len == 0)
		return;
	environment(self, &env);
	env.vent = FALSE;
	vent = lrg_voxel_block_registry_lookup(self->registry, "geothermal_vent");
	failures = failures_now(self);
	burn = g_array_new(FALSE, FALSE, sizeof(gint64));
	melt = g_array_new(FALSE, FALSE, sizeof(gint64));
	bangs = g_array_new(FALSE, FALSE, sizeof(gboolean));
	sums = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);

	/* 1. what the devices see */
	for (i = 0; i < g->devices->len; i++)
	{
		CraftPowerDevice *dev = g_ptr_array_index(g->devices, i);

		if (CRAFT_IS_POWER_UNIT(dev))
		{
			guint sky = GPOINTER_TO_UINT(g_hash_table_lookup(g->sky, dev));
			CraftPowerEnvironment here = env;
			CraftWeather w;
			gint bx;
			gint by;
			gint bz;

			/* the weather where it stands: clouds dim the sun, storms blow */
			craft_block_entity_get_position(CRAFT_BLOCK_ENTITY(dev), &bx, &by, &bz);
			craft_server_weather_at(self, bx, bz, &w);
			here.daylight *= w.sunlight;
			here.wind *= w.wind;
			/* a geothermal generator runs on the vent under it */
			here.vent = vent != LRG_VOXEL_AIR && lrg_voxel_world_get_voxel(region->world, bx, by - 1, bz) == vent;
			craft_power_unit_set_environment(CRAFT_POWER_UNIT(dev), &here,
			                                 GPOINTER_TO_UINT(g_hash_table_lookup(g->tower, dev)), sky != 1);
		}
	}

	/* 2. ports on no network learn so (a lamp goes out when its wire is cut) */
	for (i = 0; i < g->devices->len; i++)
	{
		CraftPowerDevice *dev = g_ptr_array_index(g->devices, i);
		guint mask = GPOINTER_TO_UINT(g_hash_table_lookup(g->placed, dev));
		CraftPowerPort ports[2];
		guint n = craft_power_device_get_ports(dev, ports);
		guint p;

		for (p = 0; p < n; p++)
		{
			CraftPowerFlow flow;

			if ((mask & (1u << p)) != 0)
				continue;
			memset(&flow, 0, sizeof(flow));
			flow.fault = CRAFT_POWER_FAULT_UNCONNECTED;
			craft_power_device_settle(dev, p, &flow, dt);
		}
	}

	/* 3. solve, and collect what breaks */
	for (i = 0; i < g->networks->len; i++)
	{
		Network *n = g_ptr_array_index(g->networks, i);
		g_autofree CraftPowerFlow *flows = g_new0(CraftPowerFlow, MAX(n->nodes->len, 1u));
		guint j;

		if (n->nodes->len == 0)
			continue;
		/* what a source on several networks has given the others this tick is
		 * not there a second time (0.97: a generator gave its full power on
		 * every side that had a wire) */
		for (j = 0; g_hash_table_size(g->shared) > 0 && j < n->nodes->len; j++)
		{
			CraftPowerNode *node = &g_array_index(n->nodes, CraftPowerNode, j);
			gpointer key = (gchar *)node->device + node->port;
			const CraftPowerFlow *had = g_hash_table_lookup(sums, key);

			node->shared = g_hash_table_contains(g->shared, key);
			node->used = (had != NULL) ? had->taken : 0.0;
			node->got = (had != NULL) ? had->given : 0.0;
		}
		craft_power_solve(&n->mixed, n->conductors->len, (const CraftPowerNode *)(gpointer)n->nodes->data, n->nodes->len,
		                  dt, failures, n->id, flows, &n->report);
		for (j = 0; g_hash_table_size(g->shared) > 0 && j < n->nodes->len; j++)
		{
			const CraftPowerNode *node = &g_array_index(n->nodes, CraftPowerNode, j);
			gpointer key = (gchar *)node->device + node->port;
			CraftPowerFlow *sum;

			if (!node->shared)
				continue;
			sum = g_hash_table_lookup(sums, key);
			if (sum == NULL)
				g_hash_table_insert(sums, key, g_memdup2(&flows[j], sizeof(CraftPowerFlow)));
			else
			{
				sum->taken += flows[j].taken;
				sum->given += flows[j].given;
				sum->asked += flows[j].asked;
				sum->voltage = MAX(sum->voltage, flows[j].voltage);
				/* (a fault on any of them is one to be told of) */
				if (sum->fault == CRAFT_POWER_FAULT_NONE)
					sum->fault = flows[j].fault;
			}
		}
		if (failures == CRAFT_POWER_FAILURES_FORGIVING)
			continue;

		/* overload (or too much voltage for the insulation): the wire heats, then melts */
		if (n->report.overloaded || n->report.fault == CRAFT_POWER_FAULT_INSULATION)
		{
			gdouble over = (n->report.fault == CRAFT_POWER_FAULT_INSULATION)
			               ? 2.0 : pow(n->report.current / n->mixed.ampacity, 2.0) - 1.0;

			n->heat += MAX(0.05, over) * dt;
		}
		else
			n->heat = MAX(0.0, n->heat - dt * 0.5);
		if (n->heat >= HEAT_LIMIT)
		{
			/* the block that melts: a hash of the network and the tick picks it */
			guint pick = (guint)((region->ticks * 2654435761u + n->id) % n->conductors->len);
			gboolean bang = (failures == CRAFT_POWER_FAILURES_HARSH && n->report.voltage > 1000.0);

			if (melt->len < MAX_BREAKS_PER_TICK)
			{
				g_array_append_val(melt, g_array_index(n->conductors, gint64, pick));
				g_array_append_val(bangs, bang);
				n->heat = 0.0;
			}
		}

		/* overvoltage: the device burns out */
		for (j = 0; j < n->nodes->len; j++)
		{
			if (flows[j].fault == CRAFT_POWER_FAULT_OVERVOLTAGE)
			{
				gint64 at = g_array_index(n->where, gint64, j);
				guint k;
				gboolean seen = FALSE;

				for (k = 0; k < burn->len; k++)
					seen = seen || (g_array_index(burn, gint64, k) == at);
				if (!seen && burn->len < MAX_BREAKS_PER_TICK)
					g_array_append_val(burn, at);
			}
		}
	}

	/* keep each network's heat for the next rebuild */
	for (i = 0; i < g->networks->len; i++)
	{
		Network *n = g_ptr_array_index(g->networks, i);

		if (n->heat > 0.0)
			g_hash_table_insert(g->heat, g_memdup2(&n->key, sizeof(gint64)), g_memdup2(&n->heat, sizeof(gdouble)));
		/* (it has just melted, or cooled: the next block takes its two seconds as well) */
		else
			g_hash_table_remove(g->heat, &n->key);
	}

	/* the sources on several networks hear it once, in sum: a substation that
	 * heard of each in turn asked its line for what the last of them wanted */
	for (i = 0; i < g->devices->len; i++)
	{
		CraftPowerDevice *dev = g_ptr_array_index(g->devices, i);
		guint p;

		for (p = 0; p < 2; p++)
		{
			const CraftPowerFlow *sum = g_hash_table_lookup(sums, (gchar *)dev + p);

			if (sum != NULL)
				craft_power_device_settle(dev, p, sum, dt);
		}
	}

	/* 4. break things (after solving: the grid is rebuilt next tick) */
	for (i = 0; i < burn->len; i++)
		destroy_block(self, region, g_array_index(burn, gint64, i), failures == CRAFT_POWER_FAILURES_HARSH, TRUE, FALSE,
		              "burnt out (overvoltage)");
	for (i = 0; i < melt->len; i++)
		destroy_block(self, region, g_array_index(melt, gint64, i), g_array_index(bangs, gboolean, i), FALSE, FALSE,
		              "melted (overloaded)");
	if (burn->len > 0 || melt->len > 0)
		g->dirty = TRUE;
}

/**
 * craft_power_describe_at: (skip)
 * @self: the server
 * @region: the region
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * A multimeter's reading of the network a wire or device at a block is
 * on: voltage, current, supply, demand, loss, members and faults.
 *
 * Returns: (transfer full) (nullable): the reading, %NULL when there is
 *   no network there
 */
gchar *
craft_power_describe_at(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z
){
	CraftPowerGrid *g = region->power;
	gint64 key = craft_block_key(x, y, z);
	Network *n = NULL;
	guint i;

	(void)self;
	if (g == NULL)
		return NULL;
	n = g_hash_table_lookup(g->network_of, &key);
	for (i = 0; n == NULL && i < g->networks->len; i++)
	{
		Network *m = g_ptr_array_index(g->networks, i);
		guint j;

		for (j = 0; j < m->where->len; j++)
			if (g_array_index(m->where, gint64, j) == key)
				n = m;
	}
	if (n == NULL)
		return NULL;
	return g_strdup_printf("%s%s: %.0f V %s, %.1f A of %.0f A (%.0f %%), supply %.0f W, demand %.0f W, loss %.0f W, "
	                       "%u blocks, %u ports%s%s",
	                       n->wire->label, n->mixed.label == NULL ? " and others" : "", n->report.voltage,
	                       n->wire->current == CRAFT_POWER_DC ? "DC" : "AC",
	                       n->report.current, n->mixed.ampacity,
	                       n->mixed.ampacity > 0.0 ? 100.0 * n->report.current / n->mixed.ampacity : 0.0,
	                       n->report.supply, n->report.demand, n->report.loss, n->conductors->len, n->nodes->len,
	                       n->report.fault != CRAFT_POWER_FAULT_NONE ? "; " : "",
	                       n->report.fault != CRAFT_POWER_FAULT_NONE ? craft_power_fault_to_string(n->report.fault) : "");
}

/**
 * craft_power_init: (skip)
 * @self: the server (registry and items loaded)
 *
 * The power table (the process's default, which every device refers to),
 * which blocks are wires and devices, and the failure modes from
 * server.power.*.  Without the table electricity is off: no network is
 * ever solved.
 */
void
craft_power_init(
	CraftServer *self
){
	CraftPowerTable *table = craft_power_table_get_default();
	g_autofree gchar *survival = NULL;
	g_autofree gchar *creative = NULL;
	guint16 id;

	self->power_wire_of = g_hash_table_new(g_direct_hash, g_direct_equal);
	self->power_spec_of = g_hash_table_new(g_direct_hash, g_direct_equal);
	self->power_failures_survival = CRAFT_POWER_FAILURES_DAMAGE;
	self->power_failures_creative = CRAFT_POWER_FAILURES_FORGIVING;
	survival = craft_config_get_string(self->config, "server.power.failures_survival");
	creative = craft_config_get_string(self->config, "server.power.failures_creative");
	craft_power_failures_from_string(survival, &self->power_failures_survival);
	craft_power_failures_from_string(creative, &self->power_failures_creative);
	self->power_scrap = craft_item_registry_lookup(self->items, "electronic_scrap");
	if (table == NULL || !craft_config_get_boolean(self->config, "server.power.enabled"))
		return;
	self->power = g_object_ref(table);
	for (id = 1; id < lrg_voxel_block_registry_get_count(self->registry); id++)
	{
		const gchar *name = lrg_voxel_block_registry_get_name(self->registry, id);
		const CraftPowerWire *w = craft_power_table_get_wire(table, name);
		const CraftPowerSpec *s = craft_power_table_get_spec(table, name);

		if (w != NULL)
			g_hash_table_insert(self->power_wire_of, GUINT_TO_POINTER(id), (gpointer)w);
		if (s != NULL)
			g_hash_table_insert(self->power_spec_of, GUINT_TO_POINTER(id), (gpointer)s);
	}
}

/**
 * craft_power_clear: (skip)
 * @self: the server
 */
void
craft_power_clear(
	CraftServer *self
){
	g_clear_object(&self->power);
	g_clear_pointer(&self->power_wire_of, g_hash_table_unref);
	g_clear_pointer(&self->power_spec_of, g_hash_table_unref);
}

/**
 * craft_power_is_power_block: (skip)
 * @self: the server
 * @id: a block
 *
 * Returns: whether @id is a wire or a power device (changing it changes a
 *   network)
 */
gboolean
craft_power_is_power_block(
	CraftServer *self,
	guint16      id
){
	if (self->power_wire_of == NULL || id == LRG_VOXEL_AIR)
		return FALSE;
	return g_hash_table_contains(self->power_wire_of, GUINT_TO_POINTER(id)) ||
	       g_hash_table_contains(self->power_spec_of, GUINT_TO_POINTER(id));
}

/**
 * craft_power_surge: (skip)
 * @self: the server
 * @region: the region (its thread)
 * @x: block X of the strike
 * @y: block Y
 * @z: block Z
 * @radius: how far (in blocks, each axis) the surge reaches into wires
 *   and devices
 *
 * Lightning: every network with a wire or device within @radius of the
 * strike takes a surge.  Its breakers trip and its fuses blow; of the
 * networks with neither, one device is lost to it (the one nearest the
 * strike burns out to scrap, with a bang in the harsh mode) unless failures
 * are forgiving.
 *
 * Returns: breakers and fuses opened plus the device burnt
 */
guint
craft_power_surge(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	gint             radius
){
	CraftPowerGrid *g = region->power;
	CraftPowerFailures failures = failures_now(self);
	gint64 burn = 0;
	gint burn_d = G_MAXINT;
	gboolean burns = FALSE;
	guint opened = 0;
	guint i;

	if (g == NULL || g->networks == NULL)
		return 0;
	for (i = 0; i < g->networks->len; i++)
	{
		Network *n = g_ptr_array_index(g->networks, i);
		gint64 nearest = 0;
		gint best = G_MAXINT;
		gboolean touched = FALSE;
		guint protect = 0;
		guint j;

		/* 1. does the surge reach it, and which device is nearest */
		for (j = 0; j < n->conductors->len + n->where->len; j++)
		{
			gint64 key = (j < n->conductors->len) ? g_array_index(n->conductors, gint64, j)
			                                       : g_array_index(n->where, gint64, j - n->conductors->len);
			gint bx;
			gint by;
			gint bz;
			gint d;

			craft_block_key_to_pos(key, &bx, &by, &bz);
			d = MAX(MAX(ABS(bx - x), ABS(by - y)), ABS(bz - z));
			if (d <= radius)
				touched = TRUE;
			if (j >= n->conductors->len && d < best)
			{
				best = d;
				nearest = key;
			}
		}
		if (!touched)
			continue;

		/* 2. its breakers and fuses open */
		for (j = 0; j < n->nodes->len; j++)
		{
			CraftPowerDevice *dev = g_array_index(n->nodes, CraftPowerNode, j).device;
			const CraftPowerSpec *s;

			if (dev == NULL || !CRAFT_IS_POWER_UNIT(dev))
				continue;
			s = craft_power_unit_get_spec(CRAFT_POWER_UNIT(dev));
			if (s->kind != CRAFT_POWER_KIND_BREAKER && s->kind != CRAFT_POWER_KIND_FUSE)
				continue;
			protect++;
			if (craft_power_unit_is_on(CRAFT_POWER_UNIT(dev)))
			{
				craft_power_unit_set_on(CRAFT_POWER_UNIT(dev), FALSE);
				opened++;
			}
		}

		/* 3. unprotected: the nearest device takes it.  One for the whole strike
		 * (0.122): a pump, its refinery and their generators, each on a wire of
		 * its own, were all gone with a single bolt */
		if (protect == 0 && failures != CRAFT_POWER_FAILURES_FORGIVING && best < burn_d)
		{
			burn = nearest;
			burn_d = best;
			burns = TRUE;
		}
	}
	if (burns)
	{
		destroy_block(self, region, burn, failures == CRAFT_POWER_FAILURES_HARSH, TRUE, TRUE, "burnt out (lightning)");
		g->dirty = TRUE;
	}
	return opened + (burns ? 1u : 0u);
}

/**
 * craft_power_unguarded: (skip)
 * @self: the server
 * @region: the region (its thread)
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @radius: how far to look (in blocks, each axis)
 * @at: (out) (array fixed-size=3): the device's block
 *
 * The nearest power device a strike would burn out (0.122): one of a
 * network with no breaker and no fuse in it.
 *
 * Returns: whether there is one
 */
gboolean
craft_power_unguarded(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	gint             radius,
	gint            *at
){
	CraftPowerGrid *g = region->power;
	gint best = radius + 1;
	guint i;

	if (g == NULL || g->networks == NULL || failures_now(self) == CRAFT_POWER_FAILURES_FORGIVING)
		return FALSE;
	for (i = 0; i < g->networks->len; i++)
	{
		Network *n = g_ptr_array_index(g->networks, i);
		gboolean guarded = FALSE;
		guint j;

		for (j = 0; j < n->nodes->len && !guarded; j++)
		{
			CraftPowerDevice *dev = g_array_index(n->nodes, CraftPowerNode, j).device;
			const CraftPowerSpec *s;

			if (dev == NULL || !CRAFT_IS_POWER_UNIT(dev))
				continue;
			s = craft_power_unit_get_spec(CRAFT_POWER_UNIT(dev));
			guarded = s->kind == CRAFT_POWER_KIND_BREAKER || s->kind == CRAFT_POWER_KIND_FUSE;
		}
		for (j = 0; j < n->where->len && !guarded; j++)
		{
			gint p[3];
			gint d;

			craft_block_key_to_pos(g_array_index(n->where, gint64, j), &p[0], &p[1], &p[2]);
			d = MAX(MAX(ABS(p[0] - x), ABS(p[1] - y)), ABS(p[2] - z));
			if (d >= best)
				continue;
			best = d;
			memcpy(at, p, sizeof(p));
		}
	}
	return best <= radius;
}

/**
 * craft_power_grid_summarize: (skip)
 * @self: the server
 * @region: an idle region (the global tick owns it between region ticks)
 * @out: (element-type CraftPortalPower): where to add its networks
 * @max: add no more than this many in all
 *
 * Copies what the last solve found for each of the region's networks with
 * a device on it (bare wire is left out), for the web portal (0.36).
 */
void
craft_power_grid_summarize(
	CraftServer     *self,
	CraftTickRegion *region,
	GPtrArray       *out,
	guint            max
){
	CraftPowerGrid *g = region->power;
	guint i;

	(void)self;
	if (g == NULL)
		return;
	for (i = 0; i < g->networks->len && out->len < max; i++)
	{
		Network *n = g_ptr_array_index(g->networks, i);
		CraftPortalPower *p;
		gint64 key;

		if (n->nodes->len == 0 || n->conductors->len == 0)
			continue;
		p = g_new0(CraftPortalPower, 1);
		p->label = g_strdup(n->wire != NULL && n->wire->label != NULL ? n->wire->label : "wire");
		p->dc = (n->wire != NULL && n->wire->current == CRAFT_POWER_DC);
		p->voltage = n->report.voltage;
		p->supply = n->report.supply;
		p->demand = n->report.demand;
		p->delivered = n->report.delivered;
		p->loss = n->report.loss;
		p->current = n->report.current;
		p->ampacity = n->mixed.ampacity;
		p->fault = (n->report.fault != CRAFT_POWER_FAULT_NONE) ? g_strdup(craft_power_fault_to_string(n->report.fault)) : NULL;
		p->overloaded = n->report.overloaded;
		p->conductors = n->conductors->len;
		p->devices = n->nodes->len;
		key = g_array_index(n->conductors, gint64, 0);
		craft_block_key_to_pos(key, &p->pos[0], &p->pos[1], &p->pos[2]);
		g_ptr_array_add(out, p);
	}
}
