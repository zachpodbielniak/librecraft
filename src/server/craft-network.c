/* craft-network.c - global networks: pipelines, transmission lines and
 * chunk loaders, on the global tick
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A region's power network stops at the region's edge (craft-power-grid.c)
 * and its chunks unload when nobody is near.  Pipelines and transmission
 * lines are meant to cross the world, so they are kept here instead, as a
 * graph the server saves (networks.yaml), not as blocks it must load:
 *
 *   nodes      every conductor block's position, per kind: hv_line for
 *              power; pipeline, pump stations, valves and flow meters for
 *              pipes.  Region threads report placing and breaking them
 *              (craft_net_block_changed(), under the lock); the graph is
 *              then marked dirty.
 *   ends       the devices: substations, terminals, pump stations, valves,
 *              flow meters, chunk loaders, each with a CraftNetEndpoint the
 *              device in its region shares (craft_entity_tick_net_endpoint()).
 *              Ends keep their state (energy, fluid, running) while their
 *              chunk is unloaded: a remote pump station keeps the state it
 *              had (a chunk loader there keeps it powered).
 *   tick       on the global tick, between region ticks: components are
 *              found again when dirty (breadth first over the saved nodes;
 *              a closed valve cuts), then each transmission line moves
 *              energy (craft_net_flow_power()) and each pipeline fluid
 *              (craft_net_flow_fluid(), in batches, 2 % lost to mixing when
 *              the fluid changes).
 *   loaders    a powered chunk loader keeps the 3 x 3 x 3 chunks around it
 *              loaded and its region ticking (the server asks for them as it
 *              does for players' views).  Players may place at most
 *              server.gameplay.chunk_loaders_per_player.
 */

#include "craft-server-private.h"

#include <string.h>
#include <yaml-glib.h>

#define TRANSMIX   (0.02)

/*
 * Fix: CWE-400 / CWE-770 uncontrolled resource consumption: pipeline and
 * line blocks are cheap to place, so a griefer could grow the graph (memory,
 * networks.yaml, the per-tick walk of the ends) without bound.  Blocks past
 * these caps are refused at placement (craft_net_has_room()) and, should
 * one get in anyway (an operator's /fill), are simply left out of the graph.
 */
#define NET_MAX_NODES   (262144u)   /* conductor blocks per kind */
#define NET_MAX_ENDS    (8192u)     /* devices, all kinds */

/* longest owner or fluid name read back from networks.yaml */
#define NET_MAX_NAME    (64u)
/* a portal joins the portals within this many blocks of where it leads (0.31) */
#define PORTAL_LINK     (8)

/*
 * Fix: CWE-400: a rebuild of the components walks every node.  A valve
 * toggled every tick (a computer can) would make that walk run every tick;
 * a dirty graph of N nodes waits N / NET_REBUILD_NODES_PER_TICK ticks
 * between rebuilds (nothing for small networks, ~0.1 s per 2k nodes).
 */
#define NET_REBUILD_NODES_PER_TICK   (2048u)

static const gint dirs[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };

typedef struct
{
	CraftNetUnitKind  kind;
	CraftNetEndpoint *ep;        /* (owned) */
	gchar            *owner;     /* (owned) who placed it ("" for the server) */
	gboolean          seen_open; /* a valve's state when the components were found */
	guint             comp;      /* its component (0: none) */
} NetEnd;

struct _CraftGlobalNet
{
	GMutex      lock;
	GHashTable *nodes[2];        /* block key → GUINT component (0 until found) */
	GHashTable *ends;            /* block key → NetEnd (owned) */
	GHashTable *portals;         /* block key set: portal blocks, power nodes linked to the portal they lead to (0.31) */
	GHashTable *batch;           /* pipe component → interned fluid it carried last tick */
	GHashTable *length[2];       /* component → GUINT blocks */
	gboolean    dirty;
	gboolean    built;           /* the components were found at least once */
	guint64     ticks;           /* craft_net_tick() calls */
	guint64     last_rebuild;    /* ticks at the last component search */
	gboolean    warned_full;     /* the caps were hit (warn once) */
	gboolean    changed;         /* to save */
};

/* who is placing a block on this thread right now (craft_net_set_placer()) */
static __thread const gchar *placer = NULL;

static void
end_free(
	gpointer data
){
	NetEnd *e = data;

	craft_net_endpoint_unref(e->ep);
	g_free(e->owner);
	g_free(e);
}

/**
 * craft_net_new: (skip)
 *
 * Returns: (transfer full): an empty global network
 */
CraftGlobalNet *
craft_net_new(void)
{
	CraftGlobalNet *n = g_new0(CraftGlobalNet, 1);
	guint k;

	g_mutex_init(&n->lock);
	for (k = 0; k < 2; k++)
	{
		n->nodes[k] = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
		n->length[k] = g_hash_table_new(g_direct_hash, g_direct_equal);
	}
	n->ends = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, end_free);
	n->portals = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	n->batch = g_hash_table_new(g_direct_hash, g_direct_equal);
	return n;
}

/**
 * craft_net_free: (skip)
 * @n: (nullable): a network
 */
void
craft_net_free(
	CraftGlobalNet *n
){
	guint k;

	if (n == NULL)
		return;
	for (k = 0; k < 2; k++)
	{
		g_hash_table_unref(n->nodes[k]);
		g_hash_table_unref(n->length[k]);
	}
	g_hash_table_unref(n->ends);
	g_hash_table_unref(n->portals);
	g_hash_table_unref(n->batch);
	g_mutex_clear(&n->lock);
	g_free(n);
}

/* the node kind a block is, or -1 */
static gint
node_kind(
	const gchar *block
){
	/* a portal block (0.31) carries a line through to the other world */
	if (g_strcmp0(block, "hv_line") == 0 || g_strcmp0(block, "portal") == 0)
		return CRAFT_NET_POWER;
	if (g_strcmp0(block, "pipeline") == 0 || g_strcmp0(block, "pump_station") == 0 ||
	    g_strcmp0(block, "pipeline_valve") == 0 || g_strcmp0(block, "flow_meter") == 0)
		return CRAFT_NET_PIPE;
	return -1;
}

/* the end kind a block is, or -1 */
static gint
end_kind(
	const gchar *block
){
	static const gchar *const names[] = {
		"substation", "pipeline_terminal", "pump_station", "pipeline_valve", "flow_meter", "chunk_loader"
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(names); i++)
		if (g_strcmp0(block, names[i]) == 0)
			return (gint)i;
	return -1;
}

/* adds a block to the graph (the lock held) */
static void
add_block(
	CraftGlobalNet *n,
	gint64          key,
	const gchar    *block,
	const gchar    *owner
){
	gint nk = node_kind(block);
	gint ek = end_kind(block);

	/* Fix: CWE-770 allocation without limits: a full graph takes no more blocks */
	if ((nk >= 0 && g_hash_table_size(n->nodes[nk]) >= NET_MAX_NODES) ||
	    (ek >= 0 && g_hash_table_size(n->ends) >= NET_MAX_ENDS))
	{
		if (!n->warned_full)
			g_warning("global networks are full (%u conductor blocks per kind, %u devices): '%s' is left out",
			          NET_MAX_NODES, NET_MAX_ENDS, block);
		n->warned_full = TRUE;
		return;
	}
	if (nk >= 0 && !g_hash_table_contains(n->nodes[nk], &key))
	{
		g_hash_table_insert(n->nodes[nk], g_memdup2(&key, sizeof(key)), GUINT_TO_POINTER(0));
		n->dirty = TRUE;
		n->changed = TRUE;
	}
	if (nk >= 0 && g_strcmp0(block, "portal") == 0)
		g_hash_table_add(n->portals, g_memdup2(&key, sizeof(key)));
	if (ek >= 0 && !g_hash_table_contains(n->ends, &key))
	{
		NetEnd *e = g_new0(NetEnd, 1);

		e->kind = (CraftNetUnitKind)ek;
		e->ep = craft_net_endpoint_new();
		e->owner = g_strdup(owner != NULL ? owner : "");
		e->seen_open = TRUE;
		if (e->kind == CRAFT_NET_UNIT_VALVE)
		{
			/* a new valve is open */
			CraftNetUnit *probe = CRAFT_NET_UNIT(craft_net_unit_new_for_block("pipeline_valve"));

			craft_net_unit_set_endpoint(probe, e->ep);
			g_object_unref(probe);
		}
		g_hash_table_insert(n->ends, g_memdup2(&key, sizeof(key)), e);
		n->dirty = TRUE;
		n->changed = TRUE;
	}
}

static void
remove_block(
	CraftGlobalNet *n,
	gint64          key
){
	guint k;

	for (k = 0; k < 2; k++)
		if (g_hash_table_remove(n->nodes[k], &key))
			n->dirty = TRUE;
	if (g_hash_table_remove(n->ends, &key))
		n->dirty = TRUE;
	g_hash_table_remove(n->portals, &key);
	n->changed = TRUE;
}

/**
 * craft_net_has_room: (skip)
 * @self: the server
 * @block: the name of a block about to be placed
 *
 * Whether the global graph can take @block (the caps keep a griefer from
 * growing it without bound).  Blocks that are no part of a network always fit.
 *
 * Returns: %FALSE when the graph is full for that kind of block
 */
gboolean
craft_net_has_room(
	CraftServer *self,
	const gchar *block
){
	CraftGlobalNet *n = self->net;
	gint nk = node_kind(block);
	gint ek = end_kind(block);
	gboolean room = TRUE;

	if (n == NULL || (nk < 0 && ek < 0))
		return TRUE;
	g_mutex_lock(&n->lock);
	if (nk >= 0 && g_hash_table_size(n->nodes[nk]) >= NET_MAX_NODES)
		room = FALSE;
	if (ek >= 0 && g_hash_table_size(n->ends) >= NET_MAX_ENDS)
		room = FALSE;
	g_mutex_unlock(&n->lock);
	return room;
}

/**
 * craft_net_set_placer: (skip)
 * @name: (nullable): the player placing a block on this thread, or %NULL
 *   when done
 *
 * Who owns a chunk loader placed meanwhile (the per-player limit).
 */
void
craft_net_set_placer(
	const gchar *name
){
	placer = name;
}

/**
 * craft_net_block_changed: (skip)
 * @self: the server
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @old_id: what was there
 * @new_id: what is there now
 *
 * A block changed in a region (its thread): pipeline, line and device
 * blocks join or leave the global graph.
 */
void
craft_net_block_changed(
	CraftServer *self,
	gint         x,
	gint         y,
	gint         z,
	guint16      old_id,
	guint16      new_id
){
	CraftGlobalNet *n = self->net;
	const gchar *was = lrg_voxel_block_registry_get_name(self->registry, old_id);
	const gchar *now = lrg_voxel_block_registry_get_name(self->registry, new_id);
	gint64 key = craft_block_key(x, y, z);

	if (n == NULL || (node_kind(was) < 0 && end_kind(was) < 0 && node_kind(now) < 0 && end_kind(now) < 0))
		return;
	g_mutex_lock(&n->lock);
	if (node_kind(was) >= 0 || end_kind(was) >= 0)
		remove_block(n, key);
	if (node_kind(now) >= 0 || end_kind(now) >= 0)
		add_block(n, key, now, placer);
	g_mutex_unlock(&n->lock);
}

/**
 * craft_entity_tick_net_endpoint:
 * @ctx: the tick context
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * The global network's endpoint for a device's block.  A device block the
 * graph does not know yet (a world from before it was saved) joins it now.
 *
 * Returns: (transfer full) (nullable): the endpoint, or %NULL when the
 *   block is no device of a global network
 */
CraftNetEndpoint *
craft_entity_tick_net_endpoint(
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z
){
	CraftServer *self;
	CraftGlobalNet *n;
	gint64 key = craft_block_key(x, y, z);
	NetEnd *e;
	CraftNetEndpoint *out = NULL;

	g_return_val_if_fail(ctx != NULL, NULL);
	self = ctx->server;
	n = self->net;
	if (n == NULL)
		return NULL;
	g_mutex_lock(&n->lock);
	e = g_hash_table_lookup(n->ends, &key);
	if (e == NULL)
	{
		const gchar *block = lrg_voxel_block_registry_get_name(self->registry,
		                                                       lrg_voxel_world_get_voxel(ctx->region->world, x, y, z));

		if (end_kind(block) >= 0)
		{
			add_block(n, key, block, NULL);
			e = g_hash_table_lookup(n->ends, &key);
		}
	}
	if (e != NULL)
		out = craft_net_endpoint_ref(e->ep);
	g_mutex_unlock(&n->lock);
	return out;
}

/**
 * craft_net_owner_loaders: (skip)
 * @self: the server
 * @owner: a player's name
 *
 * Returns: how many chunk loaders @owner has placed
 */
guint
craft_net_owner_loaders(
	CraftServer *self,
	const gchar *owner
){
	GHashTableIter iter;
	gpointer v;
	guint count = 0;

	if (self->net == NULL || owner == NULL)
		return 0;
	g_mutex_lock(&self->net->lock);
	g_hash_table_iter_init(&iter, self->net->ends);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		NetEnd *e = v;

		if (e->kind == CRAFT_NET_UNIT_CHUNK_LOADER && g_ascii_strcasecmp(e->owner, owner) == 0)
			count++;
	}
	g_mutex_unlock(&self->net->lock);
	return count;
}

/* ── components ──────────────────────────────────────────────────────── */

/* whether a pipe node conducts: a closed valve does not */
static gboolean
conducts(
	CraftGlobalNet *n,
	gint64          key
){
	NetEnd *e = g_hash_table_lookup(n->ends, &key);

	return e == NULL || e->kind != CRAFT_NET_UNIT_VALVE || craft_net_endpoint_get_running(e->ep);
}

static void
find_components(
	CraftGlobalNet *n
){
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	guint next = 1;
	guint kind;

	for (kind = 0; kind < 2; kind++)
	{
		g_autoptr(GArray) queue = g_array_new(FALSE, FALSE, sizeof(gint64));
		g_autoptr(GArray) order = g_array_sized_new(FALSE, FALSE, sizeof(gint64), g_hash_table_size(n->nodes[kind]));
		guint o;

		g_hash_table_remove_all(n->length[kind]);
		/*
		 * Fix: CWE-407 inefficient algorithmic complexity: the search used to start
		 * its hash iteration over after every component (inserting a key
		 * invalidates an iterator), which is O(components x nodes): thousands of
		 * lone pipeline blocks made it quadratic.  The keys are listed once and
		 * each visited once, so the whole search is O(nodes).
		 */
		g_hash_table_iter_init(&iter, n->nodes[kind]);
		while (g_hash_table_iter_next(&iter, &k, &v))
		{
			g_array_append_val(order, *(gint64 *)k);
			g_hash_table_iter_replace(&iter, GUINT_TO_POINTER(0));
		}
		for (o = 0; o < order->len; o++)
		{
			gint64 first = g_array_index(order, gint64, o);
			guint comp;
			guint head;
			guint len = 0;

			if (GPOINTER_TO_UINT(g_hash_table_lookup(n->nodes[kind], &first)) != 0 ||
			    (kind == CRAFT_NET_PIPE && !conducts(n, first)))
				continue;
			comp = next++;
			g_array_set_size(queue, 0);
			g_array_append_val(queue, first);
			g_hash_table_insert(n->nodes[kind], g_memdup2(&first, sizeof(first)), GUINT_TO_POINTER(comp));
			for (head = 0; head < queue->len; head++)
			{
				gint x;
				gint y;
				gint z;
				guint d;

				len++;
				craft_block_key_to_pos(g_array_index(queue, gint64, head), &x, &y, &z);
				for (d = 0; d < 6; d++)
				{
					gint64 nk = craft_block_key(x + dirs[d][0], y + dirs[d][1], z + dirs[d][2]);
					gpointer have;

					if (!g_hash_table_lookup_extended(n->nodes[kind], &nk, NULL, &have) || GPOINTER_TO_UINT(have) != 0 ||
					    (kind == CRAFT_NET_PIPE && !conducts(n, nk)))
						continue;
					g_hash_table_insert(n->nodes[kind], g_memdup2(&nk, sizeof(nk)), GUINT_TO_POINTER(comp));
					g_array_append_val(queue, nk);
				}
				/* a portal (0.31): the portals where it leads are joined to it */
				if (kind == CRAFT_NET_POWER && g_hash_table_size(n->portals) > 1 &&
				    g_hash_table_contains(n->portals, &g_array_index(queue, gint64, head)))
				{
					GHashTableIter pi;
					gpointer pk;
					gdouble tx;
					gdouble tz;

					craft_dimension_portal_target(x, z, &tx, &tz);
					g_hash_table_iter_init(&pi, n->portals);
					while (g_hash_table_iter_next(&pi, &pk, NULL))
					{
						gint64 other = *(gint64 *)pk;
						gpointer have;
						gint ox;
						gint oy;
						gint oz;

						craft_block_key_to_pos(other, &ox, &oy, &oz);
						if (fabs(ox - tx) > PORTAL_LINK || fabs(oz - tz) > PORTAL_LINK ||
						    !g_hash_table_lookup_extended(n->nodes[kind], &other, NULL, &have) || GPOINTER_TO_UINT(have) != 0)
							continue;
						g_hash_table_insert(n->nodes[kind], g_memdup2(&other, sizeof(other)), GUINT_TO_POINTER(comp));
						g_array_append_val(queue, other);
					}
				}
			}
			g_hash_table_insert(n->length[kind], GUINT_TO_POINTER(comp), GUINT_TO_POINTER(len));
		}
	}

	/* each end's component: its own node's, or a neighbouring node's of its kind */
	g_hash_table_iter_init(&iter, n->ends);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		NetEnd *e = v;
		gint kind_of = (e->kind == CRAFT_NET_UNIT_SUBSTATION) ? CRAFT_NET_POWER
		               : (e->kind == CRAFT_NET_UNIT_CHUNK_LOADER) ? -1 : CRAFT_NET_PIPE;
		gint x;
		gint y;
		gint z;
		guint d;

		e->comp = 0;
		e->seen_open = (e->kind != CRAFT_NET_UNIT_VALVE) || craft_net_endpoint_get_running(e->ep);
		if (kind_of < 0)
			continue;
		e->comp = GPOINTER_TO_UINT(g_hash_table_lookup(n->nodes[kind_of], k));
		if (e->comp != 0)
			continue;
		craft_block_key_to_pos(*(gint64 *)k, &x, &y, &z);
		for (d = 0; d < 6 && e->comp == 0; d++)
		{
			gint64 nk = craft_block_key(x + dirs[d][0], y + dirs[d][1], z + dirs[d][2]);

			e->comp = GPOINTER_TO_UINT(g_hash_table_lookup(n->nodes[kind_of], &nk));
		}
	}
	g_hash_table_remove_all(n->batch);
	n->dirty = FALSE;
	n->built = TRUE;
	n->last_rebuild = n->ticks;
}

/**
 * craft_net_tick: (skip)
 * @self: the server
 *
 * Once a global tick, between region ticks: finds the components again
 * when the graph (or a valve) changed, and moves power and fluid along
 * every line.
 */
void
craft_net_tick(
	CraftServer *self
){
	CraftGlobalNet *n = self->net;
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	g_autoptr(GHashTable) groups = NULL;
	gdouble dt = 1.0 / self->tick_rate;

	if (n == NULL)
		return;
	g_mutex_lock(&n->lock);

	/* 1. a valve that opened or closed changes the components */
	g_hash_table_iter_init(&iter, n->ends);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		NetEnd *e = v;

		if (e->kind == CRAFT_NET_UNIT_VALVE && e->seen_open != craft_net_endpoint_get_running(e->ep))
			n->dirty = TRUE;
	}
	n->ticks++;
	if (n->dirty && (!n->built || n->ticks - n->last_rebuild >=
	                 (g_hash_table_size(n->nodes[0]) + g_hash_table_size(n->nodes[1])) / NET_REBUILD_NODES_PER_TICK))
		find_components(n);

	/* 2. group the ends by component: senders, receivers, pumps, meters */
	groups = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, (GDestroyNotify)g_ptr_array_unref);
	g_hash_table_iter_init(&iter, n->ends);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		NetEnd *e = v;
		GPtrArray *list;

		if (e->comp == 0 || e->kind == CRAFT_NET_UNIT_CHUNK_LOADER)
			continue;
		/* power and pipe component numbers never collide: power's are odd keys */
		list = g_hash_table_lookup(groups, GUINT_TO_POINTER(e->comp * 2 + (e->kind == CRAFT_NET_UNIT_SUBSTATION ? 1 : 0)));
		if (list == NULL)
		{
			list = g_ptr_array_new();
			g_hash_table_insert(groups, GUINT_TO_POINTER(e->comp * 2 + (e->kind == CRAFT_NET_UNIT_SUBSTATION ? 1 : 0)), list);
		}
		g_ptr_array_add(list, e);
	}

	/* 3. each line */
	g_hash_table_iter_init(&iter, groups);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		guint gkey = GPOINTER_TO_UINT(k);
		guint comp = gkey / 2;
		gboolean power = (gkey & 1) != 0;
		GPtrArray *list = v;
		g_autoptr(GPtrArray) senders = g_ptr_array_new();
		g_autoptr(GPtrArray) receivers = g_ptr_array_new();
		CraftNetFlow flow;
		guint pumps = 0;
		gdouble moved;
		guint i;

		for (i = 0; i < list->len; i++)
		{
			NetEnd *e = g_ptr_array_index(list, i);
			gboolean sending;

			if (e->kind == CRAFT_NET_UNIT_PUMP_STATION && craft_net_endpoint_get_running(e->ep))
				pumps++;
			if (e->kind != CRAFT_NET_UNIT_SUBSTATION && e->kind != CRAFT_NET_UNIT_TERMINAL)
				continue;
			sending = craft_net_endpoint_get_sending(e->ep);
			g_ptr_array_add(sending ? senders : receivers, e->ep);
		}
		memset(&flow, 0, sizeof(flow));
		flow.senders = (CraftNetEndpoint **)senders->pdata;
		flow.n_senders = senders->len;
		flow.receivers = (CraftNetEndpoint **)receivers->pdata;
		flow.n_receivers = receivers->len;
		flow.length = GPOINTER_TO_UINT(g_hash_table_lookup(n->length[power ? CRAFT_NET_POWER : CRAFT_NET_PIPE],
		                                                   GUINT_TO_POINTER(comp)));
		flow.pumps = pumps;
		flow.dt = dt;
		if (power)
			moved = craft_net_flow_power(&flow);
		else
		{
			const gchar *batch = g_hash_table_lookup(n->batch, GUINT_TO_POINTER(comp));

			flow.batch = &batch;
			moved = craft_net_flow_fluid(&flow, TRANSMIX);
			g_hash_table_insert(n->batch, GUINT_TO_POINTER(comp), (gpointer)batch);
		}
		/* meters, valves and pumps show the line's flow */
		for (i = 0; i < list->len; i++)
		{
			NetEnd *e = g_ptr_array_index(list, i);

			if (e->kind == CRAFT_NET_UNIT_FLOW_METER || e->kind == CRAFT_NET_UNIT_VALVE || e->kind == CRAFT_NET_UNIT_PUMP_STATION)
				craft_net_endpoint_set_flow(e->ep, moved);
		}
		if (moved > 0.0)
			n->changed = TRUE;
	}
	g_mutex_unlock(&n->lock);
}

/* ── chunk loaders ───────────────────────────────────────────────────── */

/**
 * craft_net_loaders_wanted: (skip)
 * @self: the server (global tick)
 * @wanted: (element-type gint64 gint64): section key → monotonic time,
 *   as players' views mark them
 * @now: the monotonic time
 *
 * Marks the sections around every powered chunk loader as wanted, and
 * asks for their chunks to be loaded.
 */
void
craft_net_loaders_wanted(
	CraftServer *self,
	GHashTable  *wanted,
	gint64       now
){
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	g_autoptr(GArray) at = g_array_new(FALSE, FALSE, sizeof(gint64));
	g_autoptr(GArray) ghosts = g_array_new(FALSE, FALSE, sizeof(gint64));
	guint i;

	if (self->net == NULL)
		return;
	g_mutex_lock(&self->net->lock);
	g_hash_table_iter_init(&iter, self->net->ends);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		NetEnd *e = v;

		if (e->kind == CRAFT_NET_UNIT_CHUNK_LOADER && craft_net_endpoint_get_running(e->ep))
			g_array_append_val(at, *(gint64 *)k);
	}
	g_mutex_unlock(&self->net->lock);

	for (i = 0; i < at->len; i++)
	{
		gint x;
		gint y;
		gint z;
		CraftChunkPos c;
		gint dx;
		gint dy;
		gint dz;

		craft_block_key_to_pos(g_array_index(at, gint64, i), &x, &y, &z);
		craft_chunk_pos_from_block(x, y, z, &c);
		/*
		 * Fix: CWE-613 / CWE-672 a "running" flag outliving its device: a loader's
		 * state is kept while its chunk is unloaded and only its own region tick
		 * clears it.  Were its block gone by a path that never reported it
		 * (the world edited offline), nothing would ever tick it and it would keep
		 * these chunks loaded forever.  Where its chunk is loaded the block is
		 * checked and a stale entry dropped.
		 */
		{
			gint64 skey0 = craft_server_section_of_chunk(self, c.x, c.z);
			CraftTickRegion *home = g_hash_table_lookup(self->section_owner, &skey0);

			if (home != NULL && lrg_voxel_world_has_chunk(home->world, c.x, c.y, c.z) &&
			    g_strcmp0(lrg_voxel_block_registry_get_name(self->registry, lrg_voxel_world_get_voxel(home->world, x, y, z)),
			              "chunk_loader") != 0)
			{
				g_array_append_val(ghosts, g_array_index(at, gint64, i));
				continue;
			}
		}
		for (dz = -1; dz <= 1; dz++)
			for (dx = -1; dx <= 1; dx++)
			{
				gint64 skey = craft_server_section_of_chunk(self, c.x + dx, c.z + dz);
				gint64 *t = g_hash_table_lookup(wanted, &skey);
				CraftTickRegion *owner = g_hash_table_lookup(self->section_owner, &skey);

				if (t == NULL)
					g_hash_table_insert(wanted, g_memdup2(&skey, sizeof(skey)), g_memdup2(&now, sizeof(now)));
				else
					*t = now;
				for (dy = -1; dy <= 1; dy++)
				{
					CraftChunkPos cc = { c.x + dx, c.y + dy, c.z + dz };

					if (owner == NULL || !lrg_voxel_world_has_chunk(owner->world, cc.x, cc.y, cc.z))
						craft_server_request_chunk(self, craft_chunk_pos_key(&cc));
				}
			}
	}

	/* drop the stale entries found above */
	if (ghosts->len > 0)
	{
		g_mutex_lock(&self->net->lock);
		for (i = 0; i < ghosts->len; i++)
			remove_block(self->net, g_array_index(ghosts, gint64, i));
		g_mutex_unlock(&self->net->lock);
	}
}

/* ── saving ──────────────────────────────────────────────────────────── */

/**
 * craft_net_yaml_quote: (skip)
 * @text: (nullable): any string
 *
 * Fix: CWE-117 / CWE-116 improper output neutralization: owner names (player
 * input) and fluid names went into networks.yaml through g_strescape(), which
 * writes octal escapes (\303) a YAML double-quoted scalar does not know, or
 * through no escaping at all; either breaks the file, and craft_net_load()
 * then refuses to open the world.  This writes a valid double-quoted scalar:
 * backslash and quote escaped, control characters as \xNN, invalid UTF-8
 * replaced.
 *
 * Returns: (transfer full): @text as a quoted YAML scalar, quotes included
 */
gchar *
craft_net_yaml_quote(
	const gchar *text
){
	g_autofree gchar *valid = g_utf8_make_valid(text != NULL ? text : "", -1);
	GString *out = g_string_new("\"");
	const guchar *c;

	for (c = (const guchar *)valid; *c != '\0'; c++)
	{
		if (*c == '"' || *c == '\\')
			g_string_append_printf(out, "\\%c", (gchar)*c);
		else if (*c < 0x20 || *c == 0x7f)
			g_string_append_printf(out, "\\x%02X", (guint)*c);
		else
			g_string_append_c(out, (gchar)*c);
	}
	g_string_append_c(out, '"');
	return g_string_free(out, FALSE);
}

static const gchar *const kind_names[] = {
	"substation", "terminal", "pump_station", "valve", "flow_meter", "chunk_loader"
};

/**
 * craft_net_save: (skip)
 * @self: the server
 *
 * Writes networks.yaml (a generated file: whole) when anything changed.
 */
void
craft_net_save(
	CraftServer *self
){
	g_autofree gchar *path = NULL;
	g_autoptr(GString) text = NULL;
	g_autoptr(GError) error = NULL;
	CraftGlobalNet *n = self->net;
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	guint kind;

	if (n == NULL)
		return;
	g_mutex_lock(&n->lock);
	if (!n->changed)
	{
		g_mutex_unlock(&n->lock);
		return;
	}
	path = g_build_filename(self->world_dir, "networks.yaml", NULL);
	text = g_string_new("# Global networks (pipelines, transmission lines) and chunk loaders.\n"
	                    "# Written by the server; positions are blocks.\n");
	for (kind = 0; kind < 2; kind++)
	{
		g_string_append(text, kind == CRAFT_NET_POWER ? "power:\n" : "pipe:\n");
		g_hash_table_iter_init(&iter, n->nodes[kind]);
		while (g_hash_table_iter_next(&iter, &k, NULL))
		{
			gint x;
			gint y;
			gint z;

			craft_block_key_to_pos(*(gint64 *)k, &x, &y, &z);
			g_string_append_printf(text, "  - [%d, %d, %d]\n", x, y, z);
		}
		if (g_hash_table_size(n->nodes[kind]) == 0)
			g_string_append(text, "  []\n");
	}
	/* which power nodes are portal blocks (0.31: format 13) */
	g_string_append(text, "portals:\n");
	g_hash_table_iter_init(&iter, n->portals);
	while (g_hash_table_iter_next(&iter, &k, NULL))
	{
		gint x;
		gint y;
		gint z;

		craft_block_key_to_pos(*(gint64 *)k, &x, &y, &z);
		g_string_append_printf(text, "  - [%d, %d, %d]\n", x, y, z);
	}
	if (g_hash_table_size(n->portals) == 0)
		g_string_append(text, "  []\n");
	g_string_append(text, "ends:\n");
	g_hash_table_iter_init(&iter, n->ends);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		NetEnd *e = v;
		gint x;
		gint y;
		gint z;
		g_autofree gchar *owner = craft_net_yaml_quote(e->owner);

		craft_block_key_to_pos(*(gint64 *)k, &x, &y, &z);
		g_string_append_printf(text, "  - { at: [%d, %d, %d], kind: %s, owner: %s, ", x, y, z, kind_names[e->kind], owner);
		craft_net_endpoint_append_state(e->ep, text);
		g_string_append(text, " }\n");
	}
	if (g_hash_table_size(n->ends) == 0)
		g_string_append(text, "  []\n");
	n->changed = FALSE;
	g_mutex_unlock(&n->lock);
	if (!g_file_set_contents(path, text->str, (gssize)text->len, &error))
		g_warning("saving %s: %s", path, error->message);
}

/*
 * Fix: CWE-190 / CWE-20 a position read from networks.yaml is cast to a gint
 * and packed into a 22/12/22 bit key: a value out of range would wrap onto
 * another block.  Only positions inside the key's range are taken.
 */
static gboolean
pos_in_range(
	YamlSequence *p,
	gint64       *key
){
	gint64 x = yaml_sequence_get_int_element(p, 0);
	gint64 y = yaml_sequence_get_int_element(p, 1);
	gint64 z = yaml_sequence_get_int_element(p, 2);

	if (x < -(1 << 21) || x >= (1 << 21) || y < -(1 << 11) || y >= (1 << 11) || z < -(1 << 21) || z >= (1 << 21))
		return FALSE;
	*key = craft_block_key((gint)x, (gint)y, (gint)z);
	return TRUE;
}

/**
 * craft_net_load: (skip)
 * @self: the server (world open)
 * @error: return location for a #GError
 *
 * Reads networks.yaml (absent: no networks yet).
 *
 * Returns: %TRUE on success
 */
gboolean
craft_net_load(
	CraftServer  *self,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(self->world_dir, "networks.yaml", NULL);
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) local = NULL;
	CraftGlobalNet *n = self->net;
	YamlNode *root;
	YamlMapping *top;
	guint kind;
	guint i;

	if (n == NULL || !g_file_test(path, G_FILE_TEST_EXISTS))
		return TRUE;
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: %s", path, local->message);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
		return TRUE;
	top = yaml_node_get_mapping(root);
	g_mutex_lock(&n->lock);
	for (kind = 0; kind < 2; kind++)
	{
		const gchar *name = (kind == CRAFT_NET_POWER) ? "power" : "pipe";
		YamlSequence *list = yaml_mapping_has_member(top, name) ? yaml_mapping_get_sequence_member(top, name) : NULL;

		for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
		{
			YamlNode *el = yaml_sequence_get_element(list, i);
			YamlSequence *p = (el != NULL && yaml_node_get_node_type(el) == YAML_NODE_SEQUENCE) ? yaml_node_get_sequence(el) : NULL;
			gint64 key;

			/* Fix: CWE-770 / CWE-400 the file is input: a huge list must not grow the graph past its caps */
			if (g_hash_table_size(n->nodes[kind]) >= NET_MAX_NODES)
			{
				g_warning("%s: more than %u %s blocks: the rest are ignored", path, NET_MAX_NODES, name);
				break;
			}
			if (p == NULL || yaml_sequence_get_length(p) != 3 || !pos_in_range(p, &key))
				continue;
			g_hash_table_insert(n->nodes[kind], g_memdup2(&key, sizeof(key)), GUINT_TO_POINTER(0));
		}
	}
	/* portal blocks among the power nodes (0.31): a list of positions, each
	 * also a power node (the caps hold) */
	{
		YamlSequence *list = yaml_mapping_has_member(top, "portals") ? yaml_mapping_get_sequence_member(top, "portals") : NULL;

		for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
		{
			YamlNode *el = yaml_sequence_get_element(list, i);
			YamlSequence *p = (el != NULL && yaml_node_get_node_type(el) == YAML_NODE_SEQUENCE) ? yaml_node_get_sequence(el) : NULL;
			gint64 key;

			if (g_hash_table_size(n->portals) >= NET_MAX_NODES || g_hash_table_size(n->nodes[CRAFT_NET_POWER]) >= NET_MAX_NODES)
				break;
			if (p == NULL || yaml_sequence_get_length(p) != 3 || !pos_in_range(p, &key))
			{
				/* dropped: write the cleaned list back at the next save */
				n->changed = TRUE;
				continue;
			}
			g_hash_table_add(n->portals, g_memdup2(&key, sizeof(key)));
			g_hash_table_replace(n->nodes[CRAFT_NET_POWER], g_memdup2(&key, sizeof(key)), GUINT_TO_POINTER(0));
		}
	}
	{
		YamlSequence *list = yaml_mapping_has_member(top, "ends") ? yaml_mapping_get_sequence_member(top, "ends") : NULL;

		for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
		{
			YamlNode *el = yaml_sequence_get_element(list, i);
			YamlMapping *m = (el != NULL && yaml_node_get_node_type(el) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(el) : NULL;
			YamlSequence *p = (m != NULL && yaml_mapping_has_member(m, "at")) ? yaml_mapping_get_sequence_member(m, "at") : NULL;
			const gchar *kind_name = (m != NULL && yaml_mapping_has_member(m, "kind")) ? yaml_mapping_get_string_member(m, "kind") : NULL;
			const gchar *owner_name = (m != NULL && yaml_mapping_has_member(m, "owner")) ? yaml_mapping_get_string_member(m, "owner") : NULL;
			NetEnd *e;
			gint64 key;
			guint j;
			gint ek = -1;

			if (g_hash_table_size(n->ends) >= NET_MAX_ENDS)
			{
				g_warning("%s: more than %u devices: the rest are ignored", path, NET_MAX_ENDS);
				break;
			}
			if (p == NULL || yaml_sequence_get_length(p) != 3 || kind_name == NULL || !pos_in_range(p, &key))
				continue;
			for (j = 0; j < G_N_ELEMENTS(kind_names); j++)
				if (g_strcmp0(kind_name, kind_names[j]) == 0)
					ek = (gint)j;
			if (ek < 0)
				continue;
			e = g_new0(NetEnd, 1);
			e->kind = (CraftNetUnitKind)ek;
			e->ep = craft_net_endpoint_new();
			/* an owner is a player's name: bounded, valid UTF-8 */
			e->owner = (owner_name != NULL && strlen(owner_name) <= NET_MAX_NAME && g_utf8_validate(owner_name, -1, NULL))
			           ? g_strdup(owner_name) : g_strdup("");
			craft_net_endpoint_load_state(e->ep, m);
			e->seen_open = TRUE;
			g_hash_table_replace(n->ends, g_memdup2(&key, sizeof(key)), e);
		}
	}
	n->dirty = TRUE;
	g_mutex_unlock(&n->lock);
	return TRUE;
}
