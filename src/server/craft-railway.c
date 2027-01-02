/* craft-railway.c - railways (0.48): the track network, laying it, the
 * lineside blocks (stations, signals, points levers, overhead line masts,
 * water towers), saving it, and the /track, /train and /station commands
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Railway track is not made of blocks.  The network is a graph: nodes
 * (where pieces meet) and pieces of track between them, each a straight
 * or a circular arc (craft_rail_geom_make), kept here and drawn by the
 * client from the RAILWAY packet.  Laying a piece makes its bed in the
 * world: ballast under a three-block wide footprint, the ground cleared
 * five blocks above the rails, shallow dips filled; anything built in the
 * way, deep gaps (build trestles) and other people's claims refuse it.
 *
 * The track layer lays a piece between two uses: where the track starts
 * (the end of existing track to carry it on, or a block), then where it
 * goes, up to 64 blocks away.  From a track end the new piece leaves along
 * the old one's heading, curving as one arc to reach the target; ending on
 * another track end, it joins it with one arc or, when that would not
 * line up, two (a biarc).  A track end that already has a piece on the
 * same side gets a second one: a set of points.
 *
 * Trains (craft-train.c) run on the graph and the global tick; regions
 * reach the railway under its lock (see craft-railway-private.h).
 */

#include "craft-railway-private.h"
#include "craft-railway.h"

#include <math.h>
#include <string.h>

#define LAYER_START_REACH  (8.0)    /* blocks: the start of a piece */
#define LAYER_END_REACH    (64.0)   /* blocks: where it goes */
#define SNAP_NODE          (1.6)    /* blocks: a use this near a track end means that end */
#define LINESIDE_REACH     (5.0)    /* blocks: a station or signal this near the track belongs to it */
#define LEVER_REACH        (6.0)
#define MAX_TURN           (G_PI * 0.5)
#define BED_HALF           (1.4)    /* blocks either side of the centre line the bed covers */
#define FILL_DEPTH         (3)      /* blocks of dip filled under the bed */
#define MAX_BED_CELLS      (16384u)

/* ── basics ──────────────────────────────────────────────────────────── */

/**
 * craft_rail_tell: (skip)
 * @s: a player
 * @format: a printf format
 * @...: its arguments
 *
 * A chat line to one player.
 */
void
craft_rail_tell(
	CraftSession *s,
	const gchar  *format,
	...
){
	va_list args;
	g_autofree gchar *text = NULL;

	if (s == NULL)
		return;
	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", text));
}

static void
station_free(
	gpointer data
){
	RailStation *st = data;

	g_free(st->name);
	g_free(st);
}

static gint64 *
key_dup(
	gint64 key
){
	return g_memdup2(&key, sizeof(key));
}

/**
 * craft_railway_init: (skip)
 * @self: the server
 * @error: return location for a #GError
 *
 * Reads data/rolling-stock.yaml and makes the empty network.
 *
 * Returns: whether it could
 */
gboolean
craft_railway_init(
	CraftServer  *self,
	GError      **error
){
	CraftRailway *rail;
	CraftRollingStockTable *stock = craft_rolling_stock_table_load(NULL, error);

	if (stock == NULL)
		return FALSE;
	/* mods' cars after the game's (0.81): the clients do the same, in the
	 * same order, since a train's cars go out by their numbers */
	{
		g_autoptr(GPtrArray) dirs = craft_server_mod_data_dirs(self, "rolling-stock.yaml");
		guint i;

		for (i = 0; i < dirs->len; i++)
			if (!craft_rolling_stock_table_add_dir(stock, g_ptr_array_index(dirs, i), FALSE, error))
			{
				craft_rolling_stock_table_free(stock);
				return FALSE;
			}
	}
	rail = g_new0(CraftRailway, 1);
	g_rec_mutex_init(&rail->lock);
	rail->stock = stock;
	rail->nodes = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
	rail->segments = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
	rail->stations = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, station_free);
	rail->masts = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	rail->signals = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
	rail->towers = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	rail->levers = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	rail->horde = craft_train_horde_new();
	rail->trains = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, craft_train_free);
	rail->next_node = 1;
	rail->next_seg = 1;
	rail->next_train = 1;
	self->railway = rail;
	return TRUE;
}

/**
 * craft_railway_free: (skip)
 * @self: the server
 */
void
craft_railway_free(
	CraftServer *self
){
	CraftRailway *rail = self->railway;

	if (rail == NULL)
		return;
	g_hash_table_unref(rail->trains);
	g_hash_table_unref(rail->nodes);
	g_hash_table_unref(rail->segments);
	g_hash_table_unref(rail->stations);
	g_hash_table_unref(rail->masts);
	g_hash_table_unref(rail->signals);
	g_hash_table_unref(rail->towers);
	g_hash_table_unref(rail->levers);
	g_clear_pointer(&rail->city_refused, g_hash_table_unref);
	craft_rail_line_clear(rail);
	craft_train_base_clear(rail);
	craft_train_sites_clear(rail);
	g_clear_pointer(&rail->horde, craft_train_horde_free);
	craft_rolling_stock_table_free(rail->stock);
	g_clear_pointer(&rail->missing_cars, g_hash_table_unref);
	g_clear_pointer(&rail->restocked, g_hash_table_unref);
	g_rec_mutex_clear(&rail->lock);
	g_free(rail);
	self->railway = NULL;
}

/**
 * craft_railway_is_stock: (skip)
 * @self: the server
 * @item: an item
 *
 * Any thread: the table never changes once loaded.
 *
 * Returns: whether @item is a locomotive or a car
 */
gboolean
craft_railway_is_stock(
	CraftServer *self,
	guint16      item
){
	const CraftItemDef *def = (item != CRAFT_ITEM_NONE) ? craft_item_registry_get(self->items, item) : NULL;

	gint kind = (def != NULL && self->railway != NULL) ? craft_rolling_stock_table_find(self->railway->stock, def->name) : -1;

	/* a hand trolley can always be made: it is how one fetches fuel */
	return kind >= 0 && craft_rolling_stock_table_get(self->railway->stock, (guint)kind)->traction != CRAFT_TRACTION_HAND;
}

/**
 * craft_railway_get_stock: (skip)
 * @self: the server
 *
 * Returns: (transfer none) (nullable): the rolling stock table
 */
CraftRollingStockTable *
craft_railway_get_stock(
	CraftServer *self
){
	return (self->railway != NULL) ? self->railway->stock : NULL;
}

RailNode *
craft_rail_node(
	CraftRailway *rail,
	guint         id
){
	return g_hash_table_lookup(rail->nodes, GUINT_TO_POINTER(id));
}

RailSegment *
craft_rail_segment(
	CraftRailway *rail,
	guint         id
){
	return g_hash_table_lookup(rail->segments, GUINT_TO_POINTER(id));
}

/* ── walking the graph ───────────────────────────────────────────────── */

/**
 * craft_rail_next: (skip)
 * @rail: the railway
 * @seg: a piece of track
 * @dir: +1 when forwards runs from its start to its end
 * @forwards: the piece after it going forwards (%FALSE: the one before)
 * @out: (out): that piece, with its direction
 *
 * Steps across the node at the piece's far end (or near end, going back):
 * a train arriving through one side of a node leaves through the other,
 * along the piece the points there are set for.
 *
 * Returns: whether the track goes on (%FALSE at its end)
 */
gboolean
craft_rail_next(
	CraftRailway *rail,
	guint         seg,
	gint8         dir,
	gboolean      forwards,
	PathStep     *out
){
	RailSegment *s = craft_rail_segment(rail, seg);
	RailNode *n;
	guint8 end;
	guint8 side;
	guint8 leave;
	RailEnd e;

	if (s == NULL)
		return FALSE;
	/* forwards leaves by the end it runs to; backwards by the one it came from */
	end = forwards ? ((dir > 0) ? 1 : 0) : ((dir > 0) ? 0 : 1);
	n = craft_rail_node(rail, s->node[end]);
	if (n == NULL)
		return FALSE;
	side = s->side[end];
	leave = 1 - side;
	if (n->n[leave] == 0)
		return FALSE;
	e = n->ends[leave][(n->n[leave] > 1) ? (n->points[leave] % n->n[leave]) : 0];
	out->seg = e.seg;
	/* going forwards it enters the next piece at the end touching the node;
	 * going back it leaves the previous one by that end */
	if (forwards)
		out->dir = (e.end == 0) ? 1 : -1;
	else
		out->dir = (e.end == 1) ? 1 : -1;
	return TRUE;
}

/**
 * craft_rail_exit_node: (skip)
 * @rail: the railway
 * @step: a piece and direction
 * @side: (out) (optional): the side of the node it arrives through
 *
 * Returns: the node a train going forwards along @step reaches, 0: none
 */
guint
craft_rail_exit_node(
	CraftRailway   *rail,
	const PathStep *step,
	guint8         *side
){
	RailSegment *s = craft_rail_segment(rail, step->seg);
	guint8 end = (step->dir > 0) ? 1 : 0;

	if (s == NULL)
		return 0;
	if (side != NULL)
		*side = s->side[end];
	return s->node[end];
}

/**
 * craft_rail_point_at: (skip)
 * @rail: the railway
 * @step: a piece and direction
 * @u: blocks along it from where forwards enters it
 * @pos: (out) (array fixed-size=3) (optional): the point
 * @heading: (out) (array fixed-size=2) (optional): the heading going forwards
 */
void
craft_rail_point_at(
	CraftRailway   *rail,
	const PathStep *step,
	gdouble         u,
	gdouble        *pos,
	gdouble        *heading
){
	RailSegment *s = craft_rail_segment(rail, step->seg);
	gdouble h[2];

	if (s == NULL)
	{
		if (pos != NULL)
			memset(pos, 0, sizeof(gdouble) * 3);
		if (heading != NULL)
		{
			heading[0] = 1.0;
			heading[1] = 0.0;
		}
		return;
	}
	craft_rail_geom_at(&s->geom, (step->dir > 0) ? u : s->geom.length - u, pos, h);
	if (heading != NULL)
	{
		heading[0] = h[0] * step->dir;
		heading[1] = h[1] * step->dir;
	}
}

/**
 * craft_rail_nearest: (skip)
 * @rail: the railway
 * @p: (array fixed-size=3): a point
 * @within: the farthest the track may be
 * @seg: (out) (optional): the nearest piece
 * @s: (out) (optional): blocks along it
 * @dist: (out) (optional): how far
 *
 * Returns: whether any track is within @within of @p
 */
gboolean
craft_rail_nearest(
	CraftRailway  *rail,
	const gdouble *p,
	gdouble        within,
	guint         *seg,
	gdouble       *s,
	gdouble       *dist
){
	GHashTableIter iter;
	gpointer v;
	gdouble best = within;
	gboolean found = FALSE;

	g_hash_table_iter_init(&iter, rail->segments);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		RailSegment *sg = v;
		const CraftRailGeom *g = &sg->geom;
		gdouble d;
		gdouble at;
		gdouble mx = (g->pa[0] + g->pb[0]) * 0.5;
		gdouble mz = (g->pa[2] + g->pb[2]) * 0.5;

		/* a piece whose middle is further than half its length plus the
		 * reach cannot be the one */
		if (fabs(mx - p[0]) > g->length * 0.75 + within + 1.0 || fabs(mz - p[2]) > g->length * 0.75 + within + 1.0)
			continue;
		at = craft_rail_geom_project(g, p, &d);
		if (d <= best)
		{
			best = d;
			found = TRUE;
			if (seg != NULL)
				*seg = sg->id;
			if (s != NULL)
				*s = at;
		}
	}
	if (dist != NULL)
		*dist = found ? best : G_MAXDOUBLE;
	return found;
}

/**
 * craft_rail_station_named: (skip)
 * @rail: the railway
 * @name: a station's name
 *
 * Returns: (transfer none) (nullable): the station (names compare without
 *   case)
 */
RailStation *
craft_rail_station_named(
	CraftRailway *rail,
	const gchar  *name
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, rail->stations);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (((RailStation *)v)->name != NULL && name != NULL && g_ascii_strcasecmp(((RailStation *)v)->name, name) == 0)
			return v;
	return NULL;
}

gboolean
craft_rail_segment_occupied(
	CraftRailway *rail,
	guint         seg
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, rail->trains);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (craft_train_on_segment(v, seg))
			return TRUE;
	return FALSE;
}

/* ── nodes and pieces ────────────────────────────────────────────────── */

RailNode *
craft_rail_node_new(
	CraftRailway  *rail,
	const gdouble *pos,
	const gdouble *dir
){
	RailNode *n = g_new0(RailNode, 1);

	n->id = rail->next_node++;
	memcpy(n->pos, pos, sizeof(n->pos));
	n->dir[0] = dir[0];
	n->dir[1] = dir[1];
	g_hash_table_insert(rail->nodes, GUINT_TO_POINTER(n->id), n);
	return n;
}

static void
node_attach(
	RailNode *n,
	guint8    side,
	guint     seg,
	guint8    end
){
	if (n->n[side] >= 2)
		return;
	n->ends[side][n->n[side]].seg = seg;
	n->ends[side][n->n[side]].end = end;
	n->n[side]++;
}

static void
node_detach(
	RailNode *n,
	guint     seg
){
	guint8 side;
	guint8 i;

	for (side = 0; side < 2; side++)
	{
		for (i = 0; i < n->n[side]; i++)
		{
			if (n->ends[side][i].seg != seg)
				continue;
			if (i == 0 && n->n[side] == 2)
				n->ends[side][0] = n->ends[side][1];
			n->n[side]--;
			n->points[side] = 0;
			break;
		}
	}
}

/* the side of node @n a piece arriving with heading @h hangs on: it lies behind @h */
guint8
craft_rail_arrival_side(
	const RailNode *n,
	const gdouble  *h
){
	return (-(h[0] * n->dir[0] + h[1] * n->dir[1]) > 0.0) ? 1 : 0;
}

/* makes a piece from node a (side sa) to node b (side sb) */
RailSegment *
craft_rail_segment_new(
	CraftRailway        *rail,
	const CraftRailGeom *geom,
	RailNode            *a,
	guint8               sa,
	RailNode            *b,
	guint8               sb
){
	RailSegment *s = g_new0(RailSegment, 1);

	s->id = rail->next_seg++;
	s->geom = *geom;
	s->node[0] = a->id;
	s->node[1] = b->id;
	s->side[0] = sa;
	s->side[1] = sb;
	node_attach(a, sa, s->id, 0);
	node_attach(b, sb, s->id, 1);
	g_hash_table_insert(rail->segments, GUINT_TO_POINTER(s->id), s);
	craft_rail_touched(rail, &s->geom);
	rail->dirty = TRUE;
	rail->power_dirty = TRUE;
	rail->signals_dirty = TRUE;
	return s;
}

void
craft_rail_segment_remove(
	CraftRailway *rail,
	guint         id
){
	RailSegment *s = craft_rail_segment(rail, id);
	guint i;

	if (s == NULL)
		return;
	for (i = 0; i < 2; i++)
	{
		RailNode *n = craft_rail_node(rail, s->node[i]);

		if (n == NULL)
			continue;
		node_detach(n, id);
		if (n->n[0] == 0 && n->n[1] == 0)
			g_hash_table_remove(rail->nodes, GUINT_TO_POINTER(n->id));
	}
	craft_rail_touched(rail, &s->geom);
	g_hash_table_remove(rail->segments, GUINT_TO_POINTER(id));
	rail->dirty = TRUE;
	rail->power_dirty = TRUE;
	rail->signals_dirty = TRUE;
}

/* the nearest track end within @reach of @p with room on a side, or NULL */
static RailNode *
node_near(
	CraftRailway  *rail,
	const gdouble *p,
	gdouble        reach
){
	GHashTableIter iter;
	gpointer v;
	RailNode *best = NULL;
	gdouble best_d = reach * reach;

	g_hash_table_iter_init(&iter, rail->nodes);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		RailNode *n = v;
		gdouble dx = n->pos[0] - p[0];
		gdouble dz = n->pos[2] - p[2];
		gdouble d = dx * dx + dz * dz;

		if (fabs(n->pos[1] - p[1]) > 1.5 || d > best_d)
			continue;
		best = n;
		best_d = d;
	}
	return best;
}

/* ── the bed ─────────────────────────────────────────────────────────── */

/* what laying track may clear away: the ground and what grows on it */
static gboolean
clearable(
	CraftServer *self,
	guint16      id
){
	const gchar *name;
	static const gchar *const plain[] = {
		"stone", "dirt", "grass", "sand", "red_sand", "gravel", "clay", "snow", "ice", "packed_ice",
		"sandstone", "deepslate", "granite", "marble", "basalt", "mud", "moss_block", "podzol",
		"mossy_cobblestone", "cracked_stone_bricks", "oil_shale", "cactus", "sugar_cane", "cobweb",
		"tall_grass", "fern", "poppy", "dandelion", "bluebell", "dead_bush", "sapling",
		"red_mushroom", "brown_mushroom", "red_mushroom_cap", "brown_mushroom_cap", "mushroom_stem",
		"tar_sand", "scorched_earth", "ash", "deep_rock", "dripstone", "magma", "berry_bush",
		"ballast", "oil_film", "fire", NULL
	};
	guint i;

	if (id == LRG_VOXEL_AIR)
		return TRUE;
	name = lrg_voxel_block_registry_get_name(self->registry, id);
	if (name == NULL)
		return FALSE;
	for (i = 0; plain[i] != NULL; i++)
		if (g_strcmp0(name, plain[i]) == 0)
			return TRUE;
	return g_str_has_suffix(name, "_grass") || g_str_has_suffix(name, "_ore") || g_str_has_suffix(name, "_log") ||
	       g_str_has_suffix(name, "_leaves") || g_str_has_suffix(name, "_terracotta") ||
	       g_str_has_prefix(name, "oil_stained_") || g_str_has_prefix(name, "oil_soaked_");
}

/* what a bed may rest on or keep in place: trestles, ballast, platforms */
static gboolean
bed_keeps(
	CraftServer *self,
	guint16      id
){
	const gchar *name = lrg_voxel_block_registry_get_name(self->registry, id);

	return g_strcmp0(name, "trestle") == 0 || g_strcmp0(name, "ballast") == 0 || g_strcmp0(name, "station_platform") == 0;
}

/* the region whose shard holds block (x, y, z): @hint's, or (on the global
 * tick, the regions resting) whichever owns it; NULL when not loaded */
CraftTickRegion *
craft_rail_cell_region(
	CraftServer     *self,
	CraftTickRegion *hint,
	gint             x,
	gint             y,
	gint             z
){
	CraftTickRegion *r = hint;

	if (r == NULL)
	{
		CraftChunkPos c;
		gint64 skey;

		craft_chunk_pos_from_block(x, y, z, &c);
		skey = craft_server_section_of_chunk(self, c.x, c.z);
		r = g_hash_table_lookup(self->section_owner, &skey);
	}
	if (r == NULL || !lrg_voxel_world_has_chunk(r->world, x >> CRAFT_CHUNK_SHIFT, y >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT))
		return NULL;
	return r;
}

typedef struct
{
	gint     x;
	gint     y;
	gint     z;
	guint16  id;
} BedEdit;

/*
 * plan_bed:
 *
 * Works out the bed of a piece without changing anything: every cell of
 * its footprint, ballast at the rails' block less one, clear above for the
 * clearance, a dip of up to three blocks filled.  Fails (and says why) on
 * something built in the way, a deep gap, water, an unloaded chunk or a
 * claim the player may not build in.
 */
static gboolean
plan_bed(
	CraftServer         *self,
	CraftTickRegion     *hint,
	CraftSession        *s,
	const CraftRailGeom *geom,
	GArray              *edits,
	gchar              **why
){
	const CraftRailLimits *lim = craft_rolling_stock_table_get_limits(self->railway->stock);
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	gint clear = (gint)ceil(lim->clearance);
	gdouble t;

	for (t = 0.0; t <= geom->length + 1e-9; t += 0.25)
	{
		gdouble p[3];
		gdouble h[2];
		gdouble lat;

		craft_rail_geom_at(geom, t, p, h);
		for (lat = -BED_HALF; lat <= BED_HALF + 1e-9; lat += BED_HALF / 2.0)
		{
			gint x = (gint)floor(p[0] - h[1] * lat);
			gint z = (gint)floor(p[2] + h[0] * lat);
			gint yb = (gint)floor(p[1] + 1e-6) - 1;
			gint64 key = craft_block_key(x, yb, z);
			CraftTickRegion *r;
			guint16 id;
			gint k;

			if (g_hash_table_contains(seen, &key))
				continue;
			g_hash_table_add(seen, key_dup(key));
			if (g_hash_table_size(seen) > MAX_BED_CELLS)
			{
				*why = g_strdup("That piece of track is too big to lay at once.");
				return FALSE;
			}

			/* 1. the clearance above the rails */
			for (k = 1; k <= clear; k++)
			{
				r = craft_rail_cell_region(self, hint, x, yb + k, z);
				if (r == NULL)
				{
					*why = g_strdup_printf("The ground at %d %d %d is not loaded here: lay shorter pieces.", x, yb + k, z);
					return FALSE;
				}
				id = lrg_voxel_world_get_voxel(r->world, x, yb + k, z);
				if (id == LRG_VOXEL_AIR)
					continue;
				if (!clearable(self, id))
				{
					*why = g_strdup_printf("%s at %d %d %d is in the way.",
					                       lrg_voxel_block_registry_get_name(self->registry, id), x, yb + k, z);
					return FALSE;
				}
				if (s != NULL && !craft_claims_check(self, s, x, yb + k, z, CRAFT_CLAIM_ACTION_BUILD))
				{
					*why = g_strdup("");
					return FALSE;
				}
				{
					BedEdit e = { x, yb + k, z, LRG_VOXEL_AIR };

					g_array_append_val(edits, e);
				}
			}

			/* 2. the bed itself: ballast, unless a trestle or ballast is there */
			r = craft_rail_cell_region(self, hint, x, yb, z);
			if (r == NULL)
			{
				*why = g_strdup_printf("The ground at %d %d %d is not loaded here: lay shorter pieces.", x, yb, z);
				return FALSE;
			}
			id = lrg_voxel_world_get_voxel(r->world, x, yb, z);
			if (!bed_keeps(self, id))
			{
				BedEdit e = { x, yb, z, 0 };

				if (!clearable(self, id))
				{
					*why = g_strdup_printf("%s at %d %d %d is in the way of the bed.",
					                       lrg_voxel_block_registry_get_name(self->registry, id), x, yb, z);
					return FALSE;
				}
				if (s != NULL && !craft_claims_check(self, s, x, yb, z, CRAFT_CLAIM_ACTION_BUILD))
				{
					*why = g_strdup("");
					return FALSE;
				}
				e.id = lrg_voxel_block_registry_lookup(self->registry, "ballast");
				g_array_append_val(edits, e);
			}
			else if (g_strcmp0(lrg_voxel_block_registry_get_name(self->registry, id), "trestle") == 0)
				continue;

			/* 3. under it: a shallow dip is filled, a deep gap needs trestles */
			for (k = 1; k <= FILL_DEPTH + 1; k++)
			{
				guint16 below;

				r = craft_rail_cell_region(self, hint, x, yb - k, z);
				if (r == NULL)
					break;
				below = lrg_voxel_world_get_voxel(r->world, x, yb - k, z);
				if (below != LRG_VOXEL_AIR && !lrg_voxel_block_registry_is_fluid(self->registry, below) &&
				    lrg_voxel_block_registry_is_collidable(self->registry, below))
					break;
				if (k > FILL_DEPTH)
				{
					*why = g_strdup_printf("There is no ground under %d %d %d: build trestles up to the track there.", x, yb, z);
					return FALSE;
				}
				if (s != NULL && !craft_claims_check(self, s, x, yb - k, z, CRAFT_CLAIM_ACTION_BUILD))
				{
					*why = g_strdup("");
					return FALSE;
				}
				{
					BedEdit e = { x, yb - k, z, lrg_voxel_block_registry_lookup(self->registry, "ballast") };

					g_array_append_val(edits, e);
				}
			}
		}
	}
	return TRUE;
}

/* makes the planned bed, region by region, telling everyone */
static void
build_bed(
	CraftServer     *self,
	CraftTickRegion *hint,
	GArray          *plan
){
	g_autoptr(GHashTable) by_region = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, (GDestroyNotify)g_array_unref);
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	guint i;

	for (i = 0; i < plan->len; i++)
	{
		BedEdit *b = &g_array_index(plan, BedEdit, i);
		CraftTickRegion *r = craft_rail_cell_region(self, hint, b->x, b->y, b->z);
		GArray *edits;
		CraftBlockEdit e;

		if (r == NULL)
			continue;
		e.x = b->x;
		e.y = b->y;
		e.z = b->z;
		e.old_id = lrg_voxel_world_get_voxel(r->world, b->x, b->y, b->z);
		e.new_id = b->id;
		if (e.old_id == e.new_id)
			continue;
		edits = g_hash_table_lookup(by_region, r);
		if (edits == NULL)
		{
			edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
			g_hash_table_insert(by_region, r, edits);
		}
		lrg_voxel_world_set_voxel(r->world, b->x, b->y, b->z, b->id);
		lrg_voxel_world_set_state(r->world, b->x, b->y, b->z, 0);
		g_array_append_val(edits, e);
	}
	g_hash_table_iter_init(&iter, by_region);
	while (g_hash_table_iter_next(&iter, &k, &v))
		craft_region_apply_edits(self, k, v, 0.0);
}

/* ── laying track ────────────────────────────────────────────────────── */

/* takes @n of @item from @inv (the caller counted them) */
static void
take_items(
	CraftInventory *inv,
	guint16         item,
	guint           n
){
	guint i;

	for (i = 0; i < craft_inventory_get_size(inv) && n > 0; i++)
	{
		CraftItemStack st = *craft_inventory_get(inv, i);
		guint take;

		if (craft_item_stack_is_empty(&st) || st.item != item)
			continue;
		take = MIN(n, (guint)st.count);
		st.count = (guint16)(st.count - take);
		n -= take;
		craft_inventory_set(inv, i, st.count > 0 ? &st : NULL);
	}
}

/*
 * biarc:
 *
 * Two arcs from p0 (heading h0) to p1 arriving with heading h1, meeting
 * where their headings agree (the equal-tangent biarc).  Returns the
 * junction and its heading.
 */
static gboolean
biarc(
	const gdouble *p0,
	const gdouble *h0,
	const gdouble *p1,
	const gdouble *h1,
	gdouble       *junction,
	gdouble       *hj
){
	gdouble v[2] = { p1[0] - p0[0], p1[2] - p0[2] };
	gdouble t[2] = { h0[0] + h1[0], h0[1] + h1[1] };
	gdouble vv = v[0] * v[0] + v[1] * v[1];
	gdouble vt = v[0] * t[0] + v[1] * t[1];
	gdouble hh = h0[0] * h1[0] + h0[1] * h1[1];
	gdouble denom = 2.0 * (1.0 - hh);
	gdouble d;
	gdouble q0[2];
	gdouble q1[2];
	gdouble n;

	if (fabs(denom) < 1e-9)
	{
		gdouble vh = v[0] * h1[0] + v[1] * h1[1];

		if (fabs(vh) < 1e-9)
			return FALSE;
		d = vv / (4.0 * vh);
	}
	else
		d = (-vt + sqrt(vt * vt + denom * vv)) / denom;
	if (!isfinite(d) || d <= 0.0)
		return FALSE;
	q0[0] = p0[0] + d * h0[0];
	q0[1] = p0[2] + d * h0[1];
	q1[0] = p1[0] - d * h1[0];
	q1[1] = p1[2] - d * h1[1];
	junction[0] = (q0[0] + q1[0]) * 0.5;
	junction[2] = (q0[1] + q1[1]) * 0.5;
	hj[0] = q1[0] - q0[0];
	hj[1] = q1[1] - q0[1];
	n = sqrt(hj[0] * hj[0] + hj[1] * hj[1]);
	if (n < 1e-9)
	{
		hj[0] = h0[0];
		hj[1] = h0[1];
	}
	else
	{
		hj[0] /= n;
		hj[1] /= n;
	}
	return TRUE;
}

/* within the railway's limits: a curve not too tight, nor too long, nor
 * too steep, turning at most a quarter turn */
static gboolean
within_limits(
	const CraftRailLimits *lim,
	const CraftRailGeom   *g,
	gchar                **why
){
	if (g->length > lim->max_length + 1e-6)
	{
		*why = g_strdup_printf("That is %.0f blocks: lay at most %.0f at once.", g->length, lim->max_length);
		return FALSE;
	}
	if (g->arc && g->radius < lim->min_radius - 1e-6)
	{
		*why = g_strdup_printf("That curve is too tight (radius %.1f; at least %.0f).", g->radius, lim->min_radius);
		return FALSE;
	}
	if (g->arc && fabs(g->turn) > MAX_TURN + 1e-6)
	{
		*why = g_strdup("That curve turns more than a quarter turn: lay it in two pieces.");
		return FALSE;
	}
	if (fabs(craft_rail_geom_grade(g)) > lim->max_grade + 1e-6)
	{
		*why = g_strdup_printf("That is too steep (1 in %.0f; at most 1 in %.0f).", 1.0 / fabs(craft_rail_geom_grade(g)),
		                       1.0 / MAX(lim->max_grade, 1e-6));
		return FALSE;
	}
	return TRUE;
}

/*
 * lay:
 *
 * Lays track from @p0 to @p1.  A start or end within reach of a track end
 * joins it.  @s (nullable) is the player laying it (claims, items, chat);
 * @hint (nullable) their region (without, the global tick's: commands).
 * Returns the node it ended at (the next piece starts there), 0 on failure
 * with @why set.
 */
static guint
lay(
	CraftServer     *self,
	CraftTickRegion *hint,
	CraftSession    *s,
	const gdouble   *p0_in,
	guint            from_node,
	const gdouble   *p1_in,
	gboolean         free_of_charge,
	gdouble         *laid,
	gchar          **why
){
	CraftRailway *rail = self->railway;
	const CraftRailLimits *lim = craft_rolling_stock_table_get_limits(rail->stock);
	RailNode *a = (from_node != 0) ? craft_rail_node(rail, from_node) : NULL;
	RailNode *b;
	gdouble p0[3];
	gdouble p1[3];
	gdouble h0[2];
	gdouble h1[2];
	gboolean want_h1 = FALSE;
	guint8 sa = 1;
	guint8 sb = 0;
	CraftRailGeom g1;
	CraftRailGeom g2;
	gboolean two = FALSE;
	gdouble junction[3];
	gdouble hj[2];
	g_autoptr(GArray) plan = g_array_new(FALSE, FALSE, sizeof(BedEdit));
	guint need;

	memcpy(p0, p0_in, sizeof(p0));
	memcpy(p1, p1_in, sizeof(p1));
	if (a == NULL)
		a = node_near(rail, p0, SNAP_NODE);
	b = node_near(rail, p1, SNAP_NODE);
	if (b != NULL && b == a)
		b = NULL;

	/* 1. the start: a track end carries on along its heading; anywhere else
	 * a straight towards the target, snapped to the eight compass points */
	if (a != NULL)
	{
		gdouble v[2] = { p1[0] - a->pos[0], p1[2] - a->pos[2] };

		memcpy(p0, a->pos, sizeof(p0));
		sa = (v[0] * a->dir[0] + v[1] * a->dir[1] >= 0.0) ? 1 : 0;
		h0[0] = (sa == 1) ? a->dir[0] : -a->dir[0];
		h0[1] = (sa == 1) ? a->dir[1] : -a->dir[1];
		if (a->n[sa] >= 2)
		{
			*why = g_strdup("That track end already has a set of points: start further along.");
			return 0;
		}
	}
	else
	{
		gdouble ang = atan2(p1[2] - p0[2], p1[0] - p0[0]);
		gdouble snapped = round(ang / (G_PI / 4.0)) * (G_PI / 4.0);

		if (fabs(ang - snapped) < 5.0 * G_PI / 180.0)
			ang = snapped;
		h0[0] = cos(ang);
		h0[1] = sin(ang);
		if (b == NULL)
		{
			/* the end on that line (keeping its height) */
			gdouble along = (p1[0] - p0[0]) * h0[0] + (p1[2] - p0[2]) * h0[1];

			p1[0] = p0[0] + h0[0] * along;
			p1[2] = p0[2] + h0[1] * along;
		}
	}

	/* 2. the end: another track end joins with the heading it needs */
	if (b != NULL)
	{
		memcpy(p1, b->pos, sizeof(p1));
		sb = (b->n[1] < b->n[0]) ? 1 : (b->n[0] < b->n[1]) ? 0 : 255;
		if (sb == 255)
		{
			/* both sides alike: the one the track arrives at naturally */
			gdouble v[2] = { p1[0] - p0[0], p1[2] - p0[2] };

			sb = (v[0] * b->dir[0] + v[1] * b->dir[1] < 0.0) ? 1 : 0;
		}
		if (b->n[sb] >= 2)
		{
			*why = g_strdup("That track end already has a set of points.");
			return 0;
		}
		/* a piece hanging on side 1 arrives heading against +dir */
		h1[0] = (sb == 1) ? -b->dir[0] : b->dir[0];
		h1[1] = (sb == 1) ? -b->dir[1] : b->dir[1];
		want_h1 = TRUE;
	}

	/* 3. the geometry: one arc, or (to meet a heading) two */
	if (!craft_rail_geom_make(p0, h0, p1, &g1))
	{
		*why = g_strdup("The track cannot go there from here: aim ahead of the track end.");
		return 0;
	}
	if (want_h1 && g1.hb[0] * h1[0] + g1.hb[1] * h1[1] < cos(1.0 * G_PI / 180.0))
	{
		gdouble total;

		junction[1] = 0.0;
		if (!biarc(p0, h0, p1, h1, junction, hj) || !craft_rail_geom_make(p0, h0, junction, &g1) ||
		    !craft_rail_geom_make(junction, hj, p1, &g2))
		{
			*why = g_strdup("The track cannot join that track end from here.");
			return 0;
		}
		/* the height shared out along the two */
		total = g1.length + g2.length;
		junction[1] = p0[1] + (p1[1] - p0[1]) * (g1.length / MAX(total, 1e-9));
		craft_rail_geom_make(p0, h0, junction, &g1);
		craft_rail_geom_make(junction, hj, p1, &g2);
		two = TRUE;
		if (g2.hb[0] * h1[0] + g2.hb[1] * h1[1] < cos(2.0 * G_PI / 180.0))
		{
			*why = g_strdup("The track cannot join that track end from here.");
			return 0;
		}
	}
	if (!within_limits(lim, &g1, why) || (two && !within_limits(lim, &g2, why)))
		return 0;

	/* Fix: CWE-770 unbounded allocation — the loader caps the graph, so laying must too
	 * (creative players lay for free; every query walks every piece) */
	if (g_hash_table_size(rail->segments) + 2 > RAIL_MAX_SEGMENTS || g_hash_table_size(rail->nodes) + 3 > RAIL_MAX_NODES)
	{
		*why = g_strdup("The railway is as big as it can get.");
		return 0;
	}

	/* 4. the bed, and what it takes */
	if (!plan_bed(self, hint, s, &g1, plan, why) || (two && !plan_bed(self, hint, s, &g2, plan, why)))
		return 0;
	need = (guint)ceil((g1.length + (two ? g2.length : 0.0)) * lim->track_per_block);
	if (!free_of_charge && need > 0 && s != NULL)
	{
		guint16 track = craft_item_registry_lookup(self->items, "railway_track");

		if (craft_inventory_count(s->inventory, track) < need)
		{
			*why = g_strdup_printf("That takes %u railway track; you have %u.", need, craft_inventory_count(s->inventory, track));
			return 0;
		}
		take_items(s->inventory, track, need);
		s->inv_dirty = TRUE;
	}
	build_bed(self, hint, plan);

	/* 5. the graph */
	if (a == NULL)
		a = craft_rail_node_new(rail, p0, h0);
	if (b == NULL)
		b = craft_rail_node_new(rail, two ? g2.pb : g1.pb, two ? g2.hb : g1.hb);
	if (two)
	{
		RailNode *j = craft_rail_node_new(rail, junction, hj);

		craft_rail_segment_new(rail, &g1, a, sa, j, 0);
		craft_rail_segment_new(rail, &g2, j, 1, b, want_h1 ? sb : craft_rail_arrival_side(b, g2.hb));
	}
	else
		craft_rail_segment_new(rail, &g1, a, sa, b, want_h1 ? sb : craft_rail_arrival_side(b, g1.hb));
	if (laid != NULL)
		*laid = g1.length + (two ? g2.length : 0.0);
	return b->id;
}

/* ── lineside blocks ─────────────────────────────────────────────────── */

static gboolean
named(
	CraftServer *self,
	guint16      id,
	const gchar *name
){
	return id != LRG_VOXEL_AIR && g_strcmp0(lrg_voxel_block_registry_get_name(self->registry, id), name) == 0;
}

/* a station's stop: the nearest track to the block */
void
craft_rail_anchor_station(
	CraftRailway *rail,
	RailStation  *st
){
	gdouble p[3] = { st->pos[0] + 0.5, st->pos[1] + 0.5, st->pos[2] + 0.5 };
	gdouble d;

	if (!craft_rail_nearest(rail, p, LINESIDE_REACH, &st->seg, &st->s, &d))
		st->seg = 0;
}

/*
 * attach_signal:
 *
 * A signal protects the track beside it, for trains travelling towards
 * its front: at the nearest node, or (further than two blocks from one)
 * at a node made there by splitting the piece in two.
 */
static gboolean
attach_signal(
	CraftRailway *rail,
	RailSignal   *sig
){
	static const gdouble facing[4][2] = { { 0.0, -1.0 }, { 1.0, 0.0 }, { 0.0, 1.0 }, { -1.0, 0.0 } };
	gdouble p[3] = { sig->pos[0] + 0.5, sig->pos[1] + 0.5, sig->pos[2] + 0.5 };
	gdouble travel[2] = { -facing[sig->facing & 3][0], -facing[sig->facing & 3][1] };
	guint seg;
	gdouble s;
	gdouble d;
	RailSegment *sg;
	RailNode *n;

	sig->node = 0;
	if (!craft_rail_nearest(rail, p, LINESIDE_REACH, &seg, &s, &d))
		return FALSE;
	sg = craft_rail_segment(rail, seg);
	if (s < 2.0)
		n = craft_rail_node(rail, sg->node[0]);
	else if (s > sg->geom.length - 2.0)
		n = craft_rail_node(rail, sg->node[1]);
	else
	{
		/* split the piece at the signal: not under a train */
		CraftRailGeom g1;
		CraftRailGeom g2;
		gdouble at[3];
		gdouble h[2];
		RailNode *a = craft_rail_node(rail, sg->node[0]);
		RailNode *b = craft_rail_node(rail, sg->node[1]);
		guint8 sa = sg->side[0];
		guint8 sb = sg->side[1];
		CraftRailGeom whole = sg->geom;
		gint64 line = sg->line;

		if (a == NULL || b == NULL || craft_rail_segment_occupied(rail, seg) ||
		    g_hash_table_size(rail->segments) + 2 > RAIL_MAX_SEGMENTS || g_hash_table_size(rail->nodes) + 3 > RAIL_MAX_NODES)
			return FALSE;
		craft_rail_geom_at(&whole, s, at, h);
		if (!craft_rail_geom_make(whole.pa, whole.ha, at, &g1) || !craft_rail_geom_make(at, h, whole.pb, &g2))
			return FALSE;
		craft_rail_segment_remove(rail, seg);
		/* removing may have dropped a or b when it was their only piece */
		if (craft_rail_node(rail, a->id) == NULL)
			a = craft_rail_node_new(rail, whole.pa, whole.ha);
		if (craft_rail_node(rail, b->id) == NULL)
			b = craft_rail_node_new(rail, whole.pb, whole.hb);
		n = craft_rail_node_new(rail, at, h);
		/* both halves of a generated piece stay generated (0.75) */
		craft_rail_segment_new(rail, &g1, a, sa, n, 0)->line = line;
		craft_rail_segment_new(rail, &g2, n, 1, b, sb)->line = line;
	}
	if (n == NULL)
		return FALSE;
	sig->node = n->id;
	sig->side = (travel[0] * n->dir[0] + travel[1] * n->dir[1] > 0.0) ? 1 : 0;
	n->signal[sig->side] = sig->key;
	n->aspect[sig->side] = 1;
	rail->signals_dirty = TRUE;
	return TRUE;
}

/**
 * craft_railway_block_changed: (skip)
 * @self: the server
 * @region: the region that changed it
 * @x: block X
 * @y: block Y
 * @z: block Z
 * @old_id: what was there
 * @new_id: what is there now
 *
 * Keeps the railway's records of its lineside blocks: a station, signal,
 * points lever, overhead line mast or water tower placed or broken.
 */
void
craft_railway_block_changed(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint16          old_id,
	guint16          new_id
){
	CraftRailway *rail = self->railway;
	gint64 key = craft_block_key(x, y, z);

	if (rail == NULL || old_id == new_id)
		return;
	if (!named(self, old_id, "train_station") && !named(self, new_id, "train_station") &&
	    !named(self, old_id, "rail_signal") && !named(self, new_id, "rail_signal") &&
	    !named(self, old_id, "catenary_mast") && !named(self, new_id, "catenary_mast") &&
	    !named(self, old_id, "water_tower") && !named(self, new_id, "water_tower") &&
	    !named(self, old_id, "points_lever") && !named(self, new_id, "points_lever"))
		return;
	g_rec_mutex_lock(&rail->lock);
	/* 1. what went */
	if (named(self, old_id, "train_station"))
		g_hash_table_remove(rail->stations, &key);
	if (named(self, old_id, "catenary_mast"))
	{
		g_hash_table_remove(rail->masts, &key);
		rail->power_dirty = TRUE;
		rail->dirty = TRUE;
	}
	if (named(self, old_id, "water_tower"))
		g_hash_table_remove(rail->towers, &key);
	if (named(self, old_id, "points_lever"))
		g_hash_table_remove(rail->levers, &key);
	if (named(self, old_id, "rail_signal"))
	{
		RailSignal *sig = g_hash_table_lookup(rail->signals, &key);
		RailNode *n = (sig != NULL) ? craft_rail_node(rail, sig->node) : NULL;

		if (n != NULL && n->signal[sig->side] == key)
			n->signal[sig->side] = 0;
		g_hash_table_remove(rail->signals, &key);
		rail->signals_dirty = TRUE;
	}
	/* 2. what came */
	if (named(self, new_id, "train_station"))
	{
		RailStation *st = g_new0(RailStation, 1);

		st->key = key;
		st->pos[0] = x;
		st->pos[1] = y;
		st->pos[2] = z;
		st->name = g_strdup_printf("Station %d %d", x, z);
		st->mode = RAIL_STATION_BOTH;
		craft_rail_anchor_station(rail, st);
		g_hash_table_replace(rail->stations, key_dup(key), st);
	}
	if (named(self, new_id, "catenary_mast"))
	{
		RailMast *m = g_new0(RailMast, 1);

		m->key = key;
		m->pos[0] = x;
		m->pos[1] = y;
		m->pos[2] = z;
		m->ratio = 0.0;
		g_hash_table_replace(rail->masts, key_dup(key), m);
		rail->power_dirty = TRUE;
		rail->dirty = TRUE;
	}
	if (named(self, new_id, "water_tower"))
		g_hash_table_replace(rail->towers, key_dup(key), NULL);
	if (named(self, new_id, "points_lever"))
		g_hash_table_replace(rail->levers, key_dup(key), NULL);
	if (named(self, new_id, "rail_signal"))
	{
		RailSignal *sig = g_new0(RailSignal, 1);
		guint16 state = lrg_voxel_world_get_state(region->world, x, y, z);

		sig->key = key;
		sig->pos[0] = x;
		sig->pos[1] = y;
		sig->pos[2] = z;
		sig->facing = (guint8)((state >> CRAFT_BLOCK_STATE_FACING_SHIFT) & 3u);
		attach_signal(rail, sig);
		g_hash_table_replace(rail->signals, key_dup(key), sig);
		rail->signals_dirty = TRUE;
	}
	g_rec_mutex_unlock(&rail->lock);
}

/* the nearest node with a set of points to block (x, y, z) */
static RailNode *
points_near(
	CraftRailway *rail,
	gint          x,
	gint          y,
	gint          z,
	guint8       *side
){
	GHashTableIter iter;
	gpointer v;
	RailNode *best = NULL;
	gdouble best_d = LEVER_REACH * LEVER_REACH;

	g_hash_table_iter_init(&iter, rail->nodes);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		RailNode *n = v;
		gdouble dx = n->pos[0] - (x + 0.5);
		gdouble dz = n->pos[2] - (z + 0.5);
		gdouble d = dx * dx + dz * dz;

		if ((n->n[0] < 2 && n->n[1] < 2) || d > best_d || fabs(n->pos[1] - y) > 4.0)
			continue;
		best = n;
		best_d = d;
		*side = (n->n[1] >= 2) ? 1 : 0;
	}
	return best;
}

/* a set of points has a train on it: it stays */
static gboolean
points_locked(
	CraftRailway *rail,
	RailNode     *n,
	guint8        side
){
	guint8 i;

	for (i = 0; i < n->n[side]; i++)
		if (craft_rail_segment_occupied(rail, n->ends[side][i].seg))
			return TRUE;
	return FALSE;
}

/**
 * craft_railway_throw_points: (skip)
 * @self: the server
 * @x: block X near the points
 * @y: block Y
 * @z: block Z
 * @which: 0 or 1 to set them, -1 to switch them over
 * @why: (out) (optional) (transfer full): what happened, for the player
 *
 * Returns: the way they are now set, -1 when there are none or a train is
 *   on them
 */
gint
craft_railway_throw_points(
	CraftServer *self,
	gint         x,
	gint         y,
	gint         z,
	gint         which,
	gchar      **why
){
	CraftRailway *rail = self->railway;
	RailNode *n;
	guint8 side = 0;
	gint set = -1;

	g_rec_mutex_lock(&rail->lock);
	n = points_near(rail, x, y, z, &side);
	if (n == NULL)
	{
		if (why != NULL)
			*why = g_strdup("There are no points within six blocks.");
	}
	else if (points_locked(rail, n, side))
	{
		if (why != NULL)
			*why = g_strdup("A train is on the points.");
	}
	else
	{
		n->points[side] = (which < 0) ? (guint8)((n->points[side] + 1) % 2) : (guint8)(which & 1);
		set = n->points[side];
		rail->signals_dirty = TRUE;
		if (why != NULL)
		{
			RailSegment *on = craft_rail_segment(rail, n->ends[side][set].seg);
			RailSegment *off = craft_rail_segment(rail, n->ends[side][1 - set].seg);

			/* (0.122: "the first track" told nobody which.  One of them goes on
			 * straight, the other turns off it) */
			if (on != NULL && off != NULL && on->geom.arc != off->geom.arc)
				*why = g_strdup(on->geom.arc ? "Points set for the track that turns off." : "Points set straight on.");
			else
				*why = g_strdup_printf("Points set for the %s track.", (set == 0) ? "first" : "second");
		}
	}
	g_rec_mutex_unlock(&rail->lock);
	return set;
}

/**
 * craft_railway_use_block: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player using a block
 * @name: the block's name
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * A points lever throws the points nearest it.
 *
 * Returns: whether the railway took the use
 */
gboolean
craft_railway_use_block(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	const gchar     *name,
	gint             x,
	gint             y,
	gint             z
){
	g_autofree gchar *why = NULL;
	gint set;

	craft_train_leads_ask(self, s, name, x, z);
	if (craft_train_sites_use(self, region, s, name, x, y, z))
		return TRUE;
	if (self->railway == NULL || g_strcmp0(name, "points_lever") != 0)
		return FALSE;
	if (!craft_claims_check(self, s, x, y, z, CRAFT_CLAIM_ACTION_USE))
		return TRUE;
	set = craft_railway_throw_points(self, x, y, z, -1, &why);
	if (set >= 0)
	{
		guint16 state = lrg_voxel_world_get_state(region->world, x, y, z);

		state = (guint16)((state & ~CRAFT_BLOCK_STATE_OWN_MASK) | (guint16)set);
		lrg_voxel_world_set_state(region->world, x, y, z, state);
		craft_region_broadcast_block_state(region, x, y, z, lrg_voxel_world_get_voxel(region->world, x, y, z), state);
	}
	craft_rail_tell(s, "%s", why);
	return TRUE;
}

/* ── overhead lines ──────────────────────────────────────────────────── */

/* the mast feeding point @p (within reach), NULL when none */
RailMast *
craft_rail_mast_for(
	CraftRailway  *rail,
	const gdouble *p
){
	const CraftRailLimits *lim = craft_rolling_stock_table_get_limits(rail->stock);
	GHashTableIter iter;
	gpointer v;
	RailMast *best = NULL;
	gdouble best_d = lim->mast_reach * lim->mast_reach;

	g_hash_table_iter_init(&iter, rail->masts);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		RailMast *m = v;
		gdouble dx = m->pos[0] + 0.5 - p[0];
		gdouble dz = m->pos[2] + 0.5 - p[2];
		gdouble d = dx * dx + dz * dz;

		if (d <= best_d && fabs(m->pos[1] - p[1]) < 8.0)
		{
			best = m;
			best_d = d;
		}
	}
	return best;
}

/* which pieces an overhead line covers all along: for the client to draw */
static void
feed_segments(
	CraftRailway *rail
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, rail->segments);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		RailSegment *sg = v;
		gdouble t;
		gboolean all = (g_hash_table_size(rail->masts) > 0);

		for (t = 0.0; all && t <= sg->geom.length + 1e-9; t += 2.0)
		{
			gdouble p[3];

			craft_rail_geom_at(&sg->geom, t, p, NULL);
			if (craft_rail_mast_for(rail, p) == NULL)
				all = FALSE;
		}
		if (all != sg->electrified)
			rail->dirty = TRUE;
		sg->electrified = all;
	}
	rail->power_dirty = FALSE;
}

/*
 * A catenary mast: a load on its power network.  It asks for what the
 * electric and charging battery locomotives it feeds drew last tick, and
 * the share it got is what they get.
 */
struct _CraftCatenaryMast
{
	CraftBlockEntity parent_instance;
	CraftPowerFlow   power;
};

static void craft_catenary_mast_power_init (CraftPowerDeviceInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftCatenaryMast, craft_catenary_mast, CRAFT_TYPE_BLOCK_ENTITY,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_POWER_DEVICE, craft_catenary_mast_power_init))

static guint
mast_ports(
	CraftPowerDevice *dev,
	CraftPowerPort   *ports
){
	CraftPowerTable *table = craft_power_table_get_default();
	const CraftPowerSpec *spec = (table != NULL) ? craft_power_table_get_spec(table, "catenary_mast") : NULL;

	(void)dev;
	if (spec == NULL)
		return 0;
	memset(ports, 0, sizeof(CraftPowerPort) * 2);
	ports[0].role = CRAFT_POWER_ROLE_LOAD;
	ports[0].current = spec->current;
	ports[0].min_voltage = spec->min_voltage;
	ports[0].max_voltage = spec->max_voltage;
	ports[0].faces = CRAFT_POWER_FACES_ALL;
	return 1;
}

static RailMast *
mast_record(
	CraftBlockEntity *entity
){
	CraftServer *server = craft_server_get_default();
	gint x;
	gint y;
	gint z;
	gint64 key;

	if (server == NULL || server->railway == NULL)
		return NULL;
	craft_block_entity_get_position(entity, &x, &y, &z);
	key = craft_block_key(x, y, z);
	return g_hash_table_lookup(server->railway->masts, &key);
}

static gdouble
mast_want(
	CraftPowerDevice *dev,
	guint             port,
	gdouble           dt
){
	CraftServer *server = craft_server_get_default();
	RailMast *m;
	gdouble want = 0.0;

	(void)port;
	(void)dt;
	if (server == NULL || server->railway == NULL)
		return 0.0;
	g_rec_mutex_lock(&server->railway->lock);
	m = mast_record(CRAFT_BLOCK_ENTITY(dev));
	if (m != NULL)
	{
		want = m->want;
		m->asked = want;
	}
	g_rec_mutex_unlock(&server->railway->lock);
	return want;
}

static void
mast_settle(
	CraftPowerDevice     *dev,
	guint                 port,
	const CraftPowerFlow *flow,
	gdouble               dt
){
	CraftServer *server = craft_server_get_default();
	RailMast *m;

	(void)port;
	(void)dt;
	CRAFT_CATENARY_MAST(dev)->power = *flow;
	if (server == NULL || server->railway == NULL)
		return;
	g_rec_mutex_lock(&server->railway->lock);
	m = mast_record(CRAFT_BLOCK_ENTITY(dev));
	if (m != NULL)
	{
		m->given = flow->given;
		/* a live line with nothing to feed is ready for the next train */
		m->ratio = (m->asked > 1.0) ? CLAMP(flow->given / m->asked, 0.0, 1.0) : (flow->voltage > 0.0 ? 1.0 : 0.0);
		m->settled = server->railway->ticks;
	}
	g_rec_mutex_unlock(&server->railway->lock);
}

static void
craft_catenary_mast_power_init(
	CraftPowerDeviceInterface *iface
){
	iface->get_ports = mast_ports;
	iface->want = mast_want;
	iface->settle = mast_settle;
}

static void
craft_catenary_mast_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftCatenaryMast *self = CRAFT_CATENARY_MAST(entity);
	g_autofree gchar *line = g_strdup_printf("text:line: %.0f V, feeding %.0f kW", self->power.voltage, self->power.given / 1000.0);

	g_variant_dict_insert(props, "title", "s", "Overhead line mast");
	g_variant_dict_insert(props, line, "s", "");
}

static void
craft_catenary_mast_class_init(
	CraftCatenaryMastClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	be->kind = "catenary_mast";
	be->describe = craft_catenary_mast_describe;
}

static void
craft_catenary_mast_init(
	CraftCatenaryMast *self
){
	(void)self;
}

/**
 * craft_catenary_mast_new: (skip)
 *
 * Returns: (transfer full): an overhead line mast
 */
CraftBlockEntity *
craft_catenary_mast_new(void)
{
	return g_object_new(CRAFT_TYPE_CATENARY_MAST, NULL);
}

/* ── stations ────────────────────────────────────────────────────────── */

/*
 * A station: where it stands, its name and mode live in the railway's
 * record (so routes reach it unloaded); the block entity works the
 * chests and tanks beside it for the train standing there, shows its
 * window, and answers computers (peripheral `station`).
 */
struct _CraftTrainStation
{
	CraftBlockEntity parent_instance;
	guint            ticks;
};

G_DEFINE_FINAL_TYPE(CraftTrainStation, craft_train_station, CRAFT_TYPE_BLOCK_ENTITY)

static RailStation *
station_record(
	CraftServer      *server,
	CraftBlockEntity *entity
){
	gint x;
	gint y;
	gint z;
	gint64 key;

	craft_block_entity_get_position(entity, &x, &y, &z);
	key = craft_block_key(x, y, z);
	return g_hash_table_lookup(server->railway->stations, &key);
}

static Train *
standing_at(
	CraftRailway *rail,
	gint64        key
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, rail->trains);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (((Train *)v)->at_station == key && ((Train *)v)->speed < 0.05)
			return v;
	return NULL;
}

static const gchar *
mode_name(
	guint mode
){
	return (mode == RAIL_STATION_LOAD) ? "load" : (mode == RAIL_STATION_UNLOAD) ? "unload"
	       : (mode == RAIL_STATION_BOTH) ? "both" : "none";
}

/*
 * work_train:
 *
 * One pass of loading and unloading: up to a stack an item car moves
 * between the train and each chest beside the station, and a bucket's
 * worth (a thousand mB) a tank car and each tank.  Loading fills the
 * train from the chests; unloading empties it into them.
 */
static void
work_train(
	CraftServer     *server,
	CraftEntityTick *ctx,
	RailStation     *st,
	Train           *t
){
	static const gint around[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 0, 1 }, { 0, 0, -1 }, { 0, 1, 0 }, { 0, -1, 0 } };
	guint i;

	for (i = 0; i < 6; i++)
	{
		gint bx = st->pos[0] + around[i][0];
		gint by = st->pos[1] + around[i][1];
		gint bz = st->pos[2] + around[i][2];
		CraftBlockEntity *be = craft_region_block_entity_at(ctx->region, bx, by, bz);
		CraftInventory *inv;
		guint c;

		if (be == NULL)
			continue;
		inv = CRAFT_IS_TANK(be) ? NULL : craft_block_entity_get_inventory(be);
		for (c = 0; c < t->cars->len; c++)
		{
			TrainCar *car = &g_array_index(t->cars, TrainCar, c);
			const CraftRollingStock *rs = craft_rolling_stock_table_get(server->railway->stock, car->kind);

			if (rs == NULL)
				continue;
			/* items: a stack at a time */
			if (inv != NULL && car->cargo != NULL)
			{
				CraftInventory *from = (st->mode == RAIL_STATION_UNLOAD) ? car->cargo : inv;
				CraftInventory *to = (st->mode == RAIL_STATION_UNLOAD) ? inv : car->cargo;
				guint k;

				if (st->mode == RAIL_STATION_BOTH)
				{
					from = inv;
					to = car->cargo;
				}
				for (k = 0; k < craft_inventory_get_size(from); k++)
				{
					CraftItemStack moving = *craft_inventory_get(from, k);
					guint left;

					if (craft_item_stack_is_empty(&moving))
						continue;
					left = craft_inventory_add(to, &moving);
					if (left == moving.count)
						continue;
					moving.count = (guint16)left;
					craft_inventory_set(from, k, left > 0 ? &moving : NULL);
					craft_block_entity_changed(be);
					break;
				}
			}
			/* fluids: a thousand mB at a time */
			if (CRAFT_IS_TANK(be) && rs->fluid_tank > 0)
			{
				CraftTank *tank = CRAFT_TANK(be);

				if (st->mode != RAIL_STATION_UNLOAD && craft_tank_get_amount(tank) > 0 &&
				    (car->fluid == NULL || g_strcmp0(car->fluid, craft_tank_get_fluid(tank)) == 0))
				{
					guint room = (guint)MAX(0.0, rs->fluid_tank - car->fluid_mb);
					g_autofree gchar *what = g_strdup(craft_tank_get_fluid(tank));
					guint got = craft_tank_drain(tank, what, MIN(room, 1000u));

					if (got > 0)
					{
						if (car->fluid == NULL)
							car->fluid = g_steal_pointer(&what);
						car->fluid_mb += got;
					}
				}
				else if (st->mode == RAIL_STATION_UNLOAD && car->fluid != NULL && car->fluid_mb > 0.0 &&
				         CRAFT_IS_FLUID_HANDLER(be))
				{
					guint put = craft_fluid_handler_fill(CRAFT_FLUID_HANDLER(be), car->fluid,
					                                     (guint)MIN(car->fluid_mb, 1000.0), FALSE);

					car->fluid_mb -= put;
					if (car->fluid_mb <= 0.5)
					{
						car->fluid_mb = 0.0;
						g_clear_pointer(&car->fluid, g_free);
					}
				}
			}
		}
	}
}

static void
craft_train_station_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftTrainStation *self = CRAFT_TRAIN_STATION(entity);
	CraftServer *server = ctx->server;
	RailStation *st;
	Train *t;

	if (++self->ticks < 10 || server->railway == NULL)
		return;
	self->ticks = 0;
	g_rec_mutex_lock(&server->railway->lock);
	st = station_record(server, entity);
	t = (st != NULL) ? standing_at(server->railway, st->key) : NULL;
	if (st != NULL && t != NULL && st->mode != RAIL_STATION_NONE && !t->derailed)
		work_train(server, ctx, st, t);
	g_rec_mutex_unlock(&server->railway->lock);
	craft_block_entity_changed(entity);
}

static void
craft_train_station_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftServer *server = craft_server_get_default();
	RailStation *st;
	Train *t;
	g_autofree gchar *name = NULL;
	g_autofree gchar *train = NULL;
	g_autofree gchar *mode = NULL;

	g_variant_dict_insert(props, "title", "s", "Train station");
	if (server == NULL || server->railway == NULL)
		return;
	g_rec_mutex_lock(&server->railway->lock);
	st = station_record(server, entity);
	if (st != NULL)
	{
		t = standing_at(server->railway, st->key);
		name = g_strdup_printf("text:%s%s", st->name, st->seg == 0 ? " (no track within five blocks)" : "");
		mode = g_strdup_printf("Mode: %s", mode_name(st->mode));
		train = (t != NULL) ? g_strdup_printf("text:standing: %s", t->status != NULL ? t->status : "a train")
		                    : g_strdup("text:no train standing");
		g_variant_dict_insert(props, name, "s", "");
		g_variant_dict_insert(props, train, "s", "");
		g_variant_dict_insert(props, "button:0:mode", "s", mode);
		if (t != NULL)
			g_variant_dict_insert(props, "button:1:depart", "s", "Send it on");
	}
	g_rec_mutex_unlock(&server->railway->lock);
}

static void
craft_train_station_action(
	CraftBlockEntity *entity,
	const gchar      *id,
	const gchar      *arg
){
	CraftServer *server = craft_server_get_default();
	RailStation *st;

	(void)arg;
	if (server == NULL || server->railway == NULL)
		return;
	g_rec_mutex_lock(&server->railway->lock);
	st = station_record(server, entity);
	if (st != NULL && g_strcmp0(id, "mode") == 0)
		st->mode = (st->mode + 1) % 4;
	else if (st != NULL && g_strcmp0(id, "depart") == 0)
	{
		Train *t = standing_at(server->railway, st->key);

		if (t != NULL)
			t->waited = G_MAXDOUBLE / 4.0;
	}
	g_rec_mutex_unlock(&server->railway->lock);
	craft_block_entity_changed(entity);
}

/* a train as a computer sees it */
static GVariant *
train_variant(
	CraftServer *server,
	Train       *t
){
	GVariantBuilder b;
	guint i;
	guint slots = 0;
	guint used = 0;

	g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
	g_variant_builder_add(&b, "{sv}", "id", g_variant_new_double(t->id));
	g_variant_builder_add(&b, "{sv}", "cars", g_variant_new_double(t->cars->len));
	g_variant_builder_add(&b, "{sv}", "speed", g_variant_new_double(t->speed));
	g_variant_builder_add(&b, "{sv}", "status", g_variant_new_string(t->status != NULL ? t->status : ""));
	g_variant_builder_add(&b, "{sv}", "automatic", g_variant_new_boolean(t->automatic));
	for (i = 0; i < t->cars->len; i++)
	{
		TrainCar *car = &g_array_index(t->cars, TrainCar, i);
		guint k;

		for (k = 0; car->cargo != NULL && k < craft_inventory_get_size(car->cargo); k++)
		{
			slots++;
			if (!craft_item_stack_is_empty(craft_inventory_get(car->cargo, k)))
				used++;
		}
	}
	(void)server;
	g_variant_builder_add(&b, "{sv}", "slots", g_variant_new_double(slots));
	g_variant_builder_add(&b, "{sv}", "used", g_variant_new_double(used));
	return g_variant_builder_end(&b);
}

static GVariant *
craft_train_station_call(
	CraftBlockEntity *entity,
	gpointer          computer,
	const gchar      *method,
	GVariant         *args,
	gboolean         *handled,
	GError          **error
){
	CraftServer *server = craft_server_get_default();
	RailStation *st;
	GVariant *ret = NULL;

	(void)computer;
	*handled = TRUE;
	if (server == NULL || server->railway == NULL)
	{
		*handled = FALSE;
		return NULL;
	}
	g_rec_mutex_lock(&server->railway->lock);
	st = station_record(server, entity);
	if (st == NULL)
		*handled = FALSE;
	else if (g_strcmp0(method, "name") == 0)
		ret = g_variant_new_string(st->name);
	else if (g_strcmp0(method, "mode") == 0)
		ret = g_variant_new_string(mode_name(st->mode));
	else if (g_strcmp0(method, "setMode") == 0)
	{
		const gchar *m = NULL;

		if (args != NULL && g_variant_n_children(args) > 0)
		{
			g_autoptr(GVariant) a = g_variant_get_child_value(args, 0);

			if (g_variant_is_of_type(a, G_VARIANT_TYPE_STRING))
				m = g_variant_get_string(a, NULL);
		}
		if (g_strcmp0(m, "load") == 0 || g_strcmp0(m, "unload") == 0 || g_strcmp0(m, "both") == 0 || g_strcmp0(m, "none") == 0)
		{
			st->mode = (g_strcmp0(m, "load") == 0) ? RAIL_STATION_LOAD : (g_strcmp0(m, "unload") == 0) ? RAIL_STATION_UNLOAD
			           : (g_strcmp0(m, "both") == 0) ? RAIL_STATION_BOTH : RAIL_STATION_NONE;
			ret = g_variant_new_boolean(TRUE);
		}
		else
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "mode is load, unload, both or none");
	}
	else if (g_strcmp0(method, "train") == 0)
	{
		Train *t = standing_at(server->railway, st->key);

		ret = (t != NULL) ? train_variant(server, t) : g_variant_new_boolean(FALSE);
	}
	else if (g_strcmp0(method, "depart") == 0)
	{
		Train *t = standing_at(server->railway, st->key);

		if (t != NULL)
			t->waited = G_MAXDOUBLE / 4.0;
		ret = g_variant_new_boolean(t != NULL);
	}
	else if (g_strcmp0(method, "schedule") == 0)
	{
		Train *t = standing_at(server->railway, st->key);
		GPtrArray *stops = g_ptr_array_new();
		guint i;

		/* station.schedule("Quarry", "Docks:30", "Mine:full"): the train standing here */
		for (i = 0; args != NULL && i < g_variant_n_children(args) && stops->len < RAIL_MAX_STOPS; i++)
		{
			g_autoptr(GVariant) a = g_variant_get_child_value(args, i);

			if (g_variant_is_of_type(a, G_VARIANT_TYPE_STRING))
				g_ptr_array_add(stops, (gpointer)g_variant_get_string(a, NULL));
		}
		g_ptr_array_add(stops, NULL);
		if (t != NULL && stops->len > 1)
			ret = g_variant_new_boolean(craft_railway_set_schedule(server, t->id, (const gchar *const *)stops->pdata, NULL));
		else
			ret = g_variant_new_boolean(FALSE);
		g_ptr_array_unref(stops);
	}
	else
		*handled = FALSE;
	g_rec_mutex_unlock(&server->railway->lock);
	return (ret != NULL) ? g_variant_ref_sink(ret) : NULL;
}

static void
craft_train_station_class_init(
	CraftTrainStationClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	be->kind = "station";
	be->tick = craft_train_station_tick;
	be->describe = craft_train_station_describe;
	be->action = craft_train_station_action;
	be->call = craft_train_station_call;
}

static void
craft_train_station_init(
	CraftTrainStation *self
){
	(void)self;
}

/**
 * craft_train_station_new: (skip)
 *
 * Returns: (transfer full): a train station
 */
CraftBlockEntity *
craft_train_station_new(void)
{
	return g_object_new(CRAFT_TYPE_TRAIN_STATION, NULL);
}

/* ── the track layer and rolling stock in hand ───────────────────────── */

/**
 * craft_player_aimed_block: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player
 * @reach: blocks
 * @out: (out) (array fixed-size=3): the first solid block along their view
 *
 * Returns: whether there is one
 */
gboolean
craft_player_aimed_block(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gdouble          reach,
	gint            *out
){
	gdouble yaw = s->yaw * G_PI / 180.0;
	gdouble pitch = s->pitch * G_PI / 180.0;
	gdouble eye[3] = { s->pos[0], s->pos[1] + 1.62, s->pos[2] };
	gdouble dir[3] = { -sin(yaw) * cos(pitch), sin(pitch), -cos(yaw) * cos(pitch) };
	gdouble t;

	for (t = 0.0; t <= reach; t += 0.05)
	{
		gint c[3] = { (gint)floor(eye[0] + dir[0] * t), (gint)floor(eye[1] + dir[1] * t), (gint)floor(eye[2] + dir[2] * t) };
		guint16 id;

		if (!lrg_voxel_world_has_chunk(region->world, c[0] >> CRAFT_CHUNK_SHIFT, c[1] >> CRAFT_CHUNK_SHIFT, c[2] >> CRAFT_CHUNK_SHIFT))
			return FALSE;
		id = lrg_voxel_world_get_voxel(region->world, c[0], c[1], c[2]);
		if (id == LRG_VOXEL_AIR || !lrg_voxel_block_registry_is_collidable(self->registry, id))
			continue;
		memcpy(out, c, sizeof(gint) * 3);
		return TRUE;
	}
	return FALSE;
}

/**
 * craft_railway_use_item: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player using what they hold
 *
 * The track layer lays track (a start, then where it goes; sneaking
 * cancels a start, or takes up the piece aimed at); a locomotive or car
 * goes down on the track aimed at, facing away from the player, coupling
 * to a train it is set down against.
 *
 * Returns: whether the railway took the use
 */
gboolean
craft_railway_use_item(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftRailway *rail = self->railway;
	const CraftItemStack *held = craft_inventory_get(s->inventory, s->selected);
	const CraftItemDef *def = (held != NULL && !craft_item_stack_is_empty(held)) ? craft_item_registry_get(self->items, held->item) : NULL;
	gboolean sneak = s->use_sneak;
	gint kind;
	gint c[3];

	if (rail == NULL || def == NULL)
		return FALSE;
	kind = craft_rolling_stock_table_find(rail->stock, def->name);
	if (g_strcmp0(def->name, "track_layer") != 0 && kind < 0)
		return FALSE;
	if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR || s->vehicle != 0 || s->train != 0)
		return TRUE;

	/* 1. a locomotive or car: onto the track aimed at */
	if (kind >= 0)
	{
		gdouble p[3];
		guint seg;
		gdouble at;
		gdouble d;
		g_autofree gchar *why = NULL;
		Train *t;
		gdouble yaw = s->yaw * G_PI / 180.0;
		gdouble look[2] = { -sin(yaw), -cos(yaw) };

		if (!craft_player_aimed_block(self, region, s, 8.0, c))
		{
			craft_rail_tell(s, "Aim at the track to set it down on.");
			return TRUE;
		}
		p[0] = c[0] + 0.5;
		p[1] = c[1] + 1.0;
		p[2] = c[2] + 0.5;
		g_rec_mutex_lock(&rail->lock);
		if (!craft_rail_nearest(rail, p, 2.5, &seg, &at, &d))
		{
			g_rec_mutex_unlock(&rail->lock);
			craft_rail_tell(s, "Set it down on railway track (not minecart rails).");
			return TRUE;
		}
		if (!craft_claims_check(self, s, c[0], c[1], c[2], CRAFT_CLAIM_ACTION_BUILD))
		{
			g_rec_mutex_unlock(&rail->lock);
			return TRUE;
		}
		{
			gdouble h[2];
			RailSegment *sg = craft_rail_segment(rail, seg);

			craft_rail_geom_at(&sg->geom, at, NULL, h);
			t = craft_train_place(self, rail, (guint16)kind, seg, at, (h[0] * look[0] + h[1] * look[1] >= 0.0) ? 1 : -1,
			                      s->name, s->mode == CRAFT_GAME_MODE_CREATIVE, &why);
		}
		g_rec_mutex_unlock(&rail->lock);
		if (t == NULL)
		{
			craft_rail_tell(s, "%s", why != NULL ? why : "It does not fit there.");
			return TRUE;
		}
		if (s->mode == CRAFT_GAME_MODE_SURVIVAL)
		{
			CraftItemStack left = *held;

			left.count--;
			craft_inventory_set(s->inventory, s->selected, left.count > 0 ? &left : NULL);
			s->inv_dirty = TRUE;
		}
		return TRUE;
	}

	/* 2. the track layer: sneaking cancels a start, or takes up a piece */
	if (sneak)
	{
		if (s->track_started)
		{
			s->track_started = FALSE;
			craft_rail_tell(s, "Track layer cleared.");
			return TRUE;
		}
		if (craft_player_aimed_block(self, region, s, LAYER_START_REACH, c))
		{
			gdouble p[3] = { c[0] + 0.5, c[1] + 1.0, c[2] + 0.5 };
			guint seg;
			gdouble at;
			gdouble d;
			gdouble length = 0.0;
			gboolean taken = FALSE;
			gboolean busy = FALSE;
			gboolean ours = FALSE;

			g_rec_mutex_lock(&rail->lock);
			if (craft_rail_nearest(rail, p, 2.0, &seg, &at, &d))
			{
				RailSegment *sg = craft_rail_segment(rail, seg);
				gdouble mid[3];

				length = sg->geom.length;
				busy = craft_rail_segment_occupied(rail, seg);
				/* Fix: CWE-639 authorization bypass — the piece may run through claims the aimed
				 * block is not in: the player must also be allowed to build at its ends and middle */
				craft_rail_geom_at(&sg->geom, sg->geom.length * 0.5, mid, NULL);
				/* the world's own lines are everyone's (0.75): and laid for nothing, so not worth items */
				ours = sg->line != 0;
				if (!busy && !ours && craft_claims_check(self, s, c[0], c[1], c[2], CRAFT_CLAIM_ACTION_BUILD) &&
				    craft_claims_check(self, s, (gint)floor(sg->geom.pa[0]), (gint)floor(sg->geom.pa[1]), (gint)floor(sg->geom.pa[2]), CRAFT_CLAIM_ACTION_BUILD) &&
				    craft_claims_check(self, s, (gint)floor(sg->geom.pb[0]), (gint)floor(sg->geom.pb[1]), (gint)floor(sg->geom.pb[2]), CRAFT_CLAIM_ACTION_BUILD) &&
				    craft_claims_check(self, s, (gint)floor(mid[0]), (gint)floor(mid[1]), (gint)floor(mid[2]), CRAFT_CLAIM_ACTION_BUILD))
				{
					craft_rail_segment_remove(rail, seg);
					taken = TRUE;
				}
			}
			g_rec_mutex_unlock(&rail->lock);
			if (busy)
				craft_rail_tell(s, "A train is on that track.");
			else if (ours)
				craft_rail_tell(s, "That track belongs to the line: it stays.");
			else if (taken)
			{
				CraftItemStack back = { craft_item_registry_lookup(self->items, "railway_track"), 0, 0, 0 };
				const CraftRailLimits *lim = craft_rolling_stock_table_get_limits(rail->stock);
				guint n = (guint)floor(length * lim->track_per_block);

				craft_rail_tell(s, "Took up %.0f blocks of track.", length);
				while (n > 0 && s->mode == CRAFT_GAME_MODE_SURVIVAL && back.item != CRAFT_ITEM_NONE)
				{
					guint rest;

					back.count = (guint16)MIN(n, 64u);
					n -= back.count;
					rest = craft_inventory_add(s->inventory, &back);
					/* Fix: CWE-682 item duplication — craft_inventory_add returns how many did
					 * NOT fit; drop only that remainder, not the whole stack again */
					if (rest > 0)
					{
						back.count = (guint16)rest;
						craft_region_spawn_item(self, region, s->pos, &back, NULL);
					}
				}
				s->inv_dirty = TRUE;
			}
		}
		return TRUE;
	}

	/* 3. the first use: where it starts */
	if (!s->track_started)
	{
		gdouble p[3];
		RailNode *n;

		if (!craft_player_aimed_block(self, region, s, LAYER_START_REACH, c))
		{
			craft_rail_tell(s, "Aim at the ground (or the end of a track) where the track should start.");
			return TRUE;
		}
		p[0] = c[0] + 0.5;
		p[1] = c[1] + 1.0;
		p[2] = c[2] + 0.5;
		g_rec_mutex_lock(&rail->lock);
		n = node_near(rail, p, SNAP_NODE);
		s->track_node = (n != NULL) ? n->id : 0;
		if (n != NULL)
			memcpy(p, n->pos, sizeof(p));
		g_rec_mutex_unlock(&rail->lock);
		memcpy(s->track_from, p, sizeof(p));
		s->track_started = TRUE;
		craft_rail_tell(s, "%s Now use it where the track should go (up to %.0f blocks; sneak to cancel).",
		                s->track_node != 0 ? "Carrying on from the end of the track." : "The track starts here.",
		                craft_rolling_stock_table_get_limits(rail->stock)->max_length);
		return TRUE;
	}

	/* 4. the second use: lay it */
	{
		gdouble p[3];
		g_autofree gchar *why = NULL;
		gdouble laid = 0.0;
		guint end;

		if (!craft_player_aimed_block(self, region, s, LAYER_END_REACH, c))
		{
			craft_rail_tell(s, "Aim at the ground where the track should go.");
			return TRUE;
		}
		p[0] = c[0] + 0.5;
		p[1] = c[1] + 1.0;
		p[2] = c[2] + 0.5;
		g_rec_mutex_lock(&rail->lock);
		end = lay(self, region, s, s->track_from, s->track_node, p, s->mode == CRAFT_GAME_MODE_CREATIVE, &laid, &why);
		if (end != 0)
		{
			RailNode *n = craft_rail_node(rail, end);

			s->track_node = end;
			memcpy(s->track_from, n->pos, sizeof(s->track_from));
		}
		g_rec_mutex_unlock(&rail->lock);
		if (end == 0)
		{
			if (why != NULL && *why != '\0')
				craft_rail_tell(s, "%s", why);
			return TRUE;
		}
		craft_rail_tell(s, "Laid %.0f blocks of track. Use it again to carry on; sneak to stop.", laid);
	}
	return TRUE;
}

/* ── telling the clients ─────────────────────────────────────────────── */

/* the track a client draws: all of it, or (@at given, 0.75) what is within
 * CRAFT_RAIL_TELL_RANGE of there, so an endless line costs no more than a short one */
static GVariant *
railway_variant(
	CraftRailway *rail,
	const gdouble *at
){
	GVariantBuilder segs;
	GVariantBuilder masts;
	GHashTableIter iter;
	gpointer v;

	g_variant_builder_init(&segs, G_VARIANT_TYPE("a(udddddddddb)"));
	g_hash_table_iter_init(&iter, rail->segments);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		RailSegment *sg = v;

		if (at != NULL && !craft_rail_geom_within(&sg->geom, at, CRAFT_RAIL_TELL_RANGE))
			continue;
		g_variant_builder_add(&segs, "(udddddddddb)", sg->id, sg->geom.pa[0], sg->geom.pa[1], sg->geom.pa[2],
		                      sg->geom.ha[0], sg->geom.ha[1], sg->geom.pb[0], sg->geom.pb[1], sg->geom.pb[2], 0.0,
		                      sg->electrified);
	}
	g_variant_builder_init(&masts, G_VARIANT_TYPE("a(iii)"));
	g_hash_table_iter_init(&iter, rail->masts);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		RailMast *m = v;

		g_variant_builder_add(&masts, "(iii)", m->pos[0], m->pos[1], m->pos[2]);
	}
	return g_variant_ref_sink(g_variant_new("(a(udddddddddb)a(iii))", &segs, &masts));
}

static GVariant *
signals_variant(
	CraftRailway *rail
){
	GVariantBuilder b;
	GHashTableIter iter;
	gpointer v;

	g_variant_builder_init(&b, G_VARIANT_TYPE("a(iiiyy)"));
	g_hash_table_iter_init(&iter, rail->signals);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		RailSignal *sig = v;
		RailNode *n = craft_rail_node(rail, sig->node);

		g_variant_builder_add(&b, "(iiiyy)", sig->pos[0], sig->pos[1], sig->pos[2], sig->facing,
		                      (guchar)((n != NULL) ? n->aspect[sig->side] : 0));
	}
	return g_variant_ref_sink(g_variant_new("(a(iiiyy))", &b));
}

/**
 * craft_railway_session_joined: (skip)
 * @self: the server
 * @s: a player who just joined (global tick)
 *
 * Tells them the network (on an endless line, the part near them) and
 * every signal.
 */
void
craft_railway_session_joined(
	CraftServer  *self,
	CraftSession *s
){
	g_autoptr(GVariant) track = NULL;
	g_autoptr(GVariant) sigs = NULL;

	if (self->railway == NULL)
		return;
	g_rec_mutex_lock(&self->railway->lock);
	{
		gboolean near = craft_rail_line_active(self);

		track = railway_variant(self->railway, near ? s->pos : NULL);
		s->rail_told[0] = s->pos[0];
		s->rail_told[1] = s->pos[2];
	}
	sigs = signals_variant(self->railway);
	g_rec_mutex_unlock(&self->railway->lock);
	craft_session_send(s, craft_packet_new(CRAFT_PACKET_RAILWAY, track));
	craft_session_send(s, craft_packet_new(CRAFT_PACKET_RAIL_SIGNALS, sigs));
}

/*
 * block_free:
 *
 * Whether the block of track beyond node @n's side @side is clear of
 * trains: everything reachable leaving that way, up to the next node with
 * a signal (either way).
 */
static gboolean
block_free(
	CraftRailway *rail,
	RailNode     *n,
	guint8        side
){
	g_autoptr(GQueue) todo = g_queue_new();
	g_autoptr(GHashTable) seen = g_hash_table_new(g_direct_hash, g_direct_equal);
	guint8 i;

	for (i = 0; i < n->n[side]; i++)
		g_queue_push_tail(todo, GUINT_TO_POINTER(n->ends[side][i].seg | ((guint)n->ends[side][i].end << 31)));
	while (!g_queue_is_empty(todo) && g_hash_table_size(seen) < 4096)
	{
		guint packed = GPOINTER_TO_UINT(g_queue_pop_head(todo));
		guint seg = packed & 0x7fffffffu;
		guint8 entered = (guint8)(packed >> 31);
		RailSegment *sg = craft_rail_segment(rail, seg);
		RailNode *far;
		guint8 fs;
		guint8 leave;

		if (sg == NULL || g_hash_table_contains(seen, GUINT_TO_POINTER(seg)))
			continue;
		g_hash_table_add(seen, GUINT_TO_POINTER(seg));
		if (craft_rail_segment_occupied(rail, seg))
			return FALSE;
		far = craft_rail_node(rail, sg->node[1 - entered]);
		if (far == NULL)
			continue;
		if (far->signal[0] != 0 || far->signal[1] != 0)
			continue;
		fs = sg->side[1 - entered];
		leave = 1 - fs;
		for (i = 0; i < far->n[leave]; i++)
			g_queue_push_tail(todo, GUINT_TO_POINTER(far->ends[leave][i].seg | ((guint)far->ends[leave][i].end << 31)));
	}
	return TRUE;
}

/* settles every signal's aspect; whether any changed */
static gboolean
settle_signals(
	CraftRailway *rail
){
	GHashTableIter iter;
	gpointer v;
	gboolean changed = FALSE;

	g_hash_table_iter_init(&iter, rail->signals);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		RailSignal *sig = v;
		RailNode *n = craft_rail_node(rail, sig->node);
		guint8 aspect;

		if (n == NULL)
			continue;
		aspect = block_free(rail, n, sig->side) ? 1 : 0;
		if (aspect != n->aspect[sig->side])
		{
			n->aspect[sig->side] = aspect;
			changed = TRUE;
		}
	}
	return changed;
}

/*
 * city_lines:
 *
 * A city world's railways (0.56): the generator draws a level bed along
 * some rows (craft_world_generator_rail_row); here the global tick lays
 * the track on it, a 64-block piece at a time, wherever a player comes
 * within 128 blocks of the line, so a line is real track (trains, signals,
 * stations) as far as anyone has been.  A piece is laid when its ends have
 * no track yet; one that cannot be laid (something built in the way) is
 * not tried again this run; one in ground not loaded is tried later.
 * Every 2 seconds, on the global tick with the regions resting.
 */
#define CITY_PIECE  (64)
#define CITY_REACH  (128)

static void
city_lines(
	CraftServer *self
){
	CraftRailway *rail = self->railway;
	GHashTableIter iter;
	gpointer v;

	if (self->generator == NULL || craft_world_generator_city_cell(self->generator) == 0 || rail->ticks % 40 != 0)
		return;
	if (rail->city_refused == NULL)
		rail->city_refused = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftSession *s = v;
		gint line = 0;
		gint bed = 0;
		gint k;
		gint px = (gint)floor(s->pos[0]);

		if (s->dead || !craft_world_generator_rail_row(self->generator, (gint)floor(s->pos[2]), &line, &bed) ||
		    fabs(s->pos[2] - line) > CITY_REACH || craft_dimension_at(px, s->pos[2]) != CRAFT_DIMENSION_OVERWORLD)
			continue;
		for (k = (gint)floor((gdouble)(px - CITY_REACH) / CITY_PIECE); k <= (gint)floor((gdouble)(px + CITY_REACH) / CITY_PIECE); k++)
		{
			gdouble p0[3] = { k * CITY_PIECE + 0.5, bed + 1.0, line + 0.5 };
			gdouble p1[3] = { (k + 1) * CITY_PIECE + 0.5, bed + 1.0, line + 0.5 };
			gint64 key = ((gint64)line << 32) ^ (gint64)(guint32)k;
			RailNode *a = node_near(rail, p0, SNAP_NODE);
			RailNode *b = node_near(rail, p1, SNAP_NODE);
			g_autofree gchar *why = NULL;
			gdouble laid = 0.0;

			/* laid already: both ends have track */
			if ((a != NULL && b != NULL) || g_hash_table_contains(rail->city_refused, &key))
				continue;
			{
				guint first = rail->next_seg;

				if (lay(self, NULL, NULL, p0, (a != NULL) ? a->id : 0, p1, TRUE, &laid, &why) != 0)
				{
					/* the world's own (0.75), not to be taken up */
					for (; first < rail->next_seg; first++)
						if (craft_rail_segment(rail, first) != NULL)
							craft_rail_segment(rail, first)->line = -1;
					continue;
				}
			}
			/* ground not loaded: later; anything else: not this run */
			if (why != NULL && strstr(why, "not loaded") == NULL)
			{
				g_message("railway: the city line at z %d could not be laid from x %d: %s", line, k * CITY_PIECE, why);
				g_hash_table_add(rail->city_refused, key_dup(key));
			}
		}
	}
}

/*
 * tell_near:
 *
 * On an endless line everyone is told of the track around them alone: when
 * they have come CRAFT_RAIL_TELL_STEP blocks since the last time, or when
 * track changed near them (@changed; with nothing noted as touched, the
 * overhead lines did: everyone's).
 */
static void
tell_near(
	CraftServer  *self,
	CraftRailway *rail,
	gboolean      changed
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftSession *s = v;
		gboolean tell = fabs(s->pos[0] - s->rail_told[0]) > CRAFT_RAIL_TELL_STEP || fabs(s->pos[2] - s->rail_told[1]) > CRAFT_RAIL_TELL_STEP;
		guint i;

		if (changed && (rail->touched == NULL || rail->touched->len == 0))
			tell = TRUE;
		for (i = 0; !tell && changed && i < rail->touched->len; i++)
			tell = craft_rail_geom_within(&g_array_index(rail->touched, CraftRailGeom, i), s->pos, CRAFT_RAIL_TELL_RANGE);
		if (!tell)
			continue;
		s->rail_told[0] = s->pos[0];
		s->rail_told[1] = s->pos[2];
		{
			g_autoptr(GVariant) near = railway_variant(rail, s->pos);

			craft_session_send(s, craft_packet_new(CRAFT_PACKET_RAILWAY, near));
		}
	}
}

/**
 * craft_railway_global_tick: (skip)
 * @self: the server
 *
 * The global tick's part: every train runs (craft_train_tick_all), the
 * signals settle, and everyone is told of track or signal changes.
 */
void
craft_railway_global_tick(
	CraftServer *self
){
	CraftRailway *rail = self->railway;
	g_autoptr(GVariant) track = NULL;
	g_autoptr(GVariant) sigs = NULL;
	GHashTableIter iter;
	gpointer v;
	GHashTableIter mi;
	gpointer mv;
	gboolean changed = FALSE;

	if (rail == NULL)
		return;
	g_rec_mutex_lock(&rail->lock);
	rail->ticks++;
	/* a city world's railways are laid where players go (0.56) */
	city_lines(self);
	/* an endless line's, near players and trains (0.75) */
	craft_rail_line_tick(self, rail);
	craft_train_sites_tick(self, rail);
	if (rail->power_dirty)
		feed_segments(rail);
	/* the masts ask for what their trains draw this tick */
	g_hash_table_iter_init(&mi, rail->masts);
	while (g_hash_table_iter_next(&mi, NULL, &mv))
		((RailMast *)mv)->want = 0.0;
	craft_train_tick_all(self, rail);
	if (settle_signals(rail) || rail->signals_dirty)
	{
		rail->signals_dirty = FALSE;
		sigs = signals_variant(rail);
	}
	if (rail->dirty)
	{
		rail->dirty = FALSE;
		if (!craft_rail_line_active(self))
			track = railway_variant(rail, NULL);
		changed = TRUE;
	}
	if (craft_rail_line_active(self))
		tell_near(self, rail, changed);
	if (changed && rail->touched != NULL)
		g_array_set_size(rail->touched, 0);
	g_rec_mutex_unlock(&rail->lock);
	if (track == NULL && sigs == NULL)
		return;
	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		if (track != NULL)
			craft_session_send(v, craft_packet_new(CRAFT_PACKET_RAILWAY, track));
		if (sigs != NULL)
			craft_session_send(v, craft_packet_new(CRAFT_PACKET_RAIL_SIGNALS, sigs));
	}
}

/* ── saving ──────────────────────────────────────────────────────────── */

static void
quoted(
	GString     *out,
	const gchar *text
){
	const gchar *c;

	g_string_append_c(out, '"');
	for (c = text; c != NULL && *c != '\0'; c++)
	{
		if (*c == '"' || *c == '\\')
			g_string_append_printf(out, "\\%c", *c);
		else if ((guchar)*c < 0x20 || *c == 0x7f)
			g_string_append_printf(out, "\\x%02x", (guint)(guchar)*c);
		else
			g_string_append_c(out, *c);
	}
	g_string_append_c(out, '"');
}

/**
 * craft_railway_quoted: (skip)
 * @out: where to write
 * @text: a string
 *
 * Appends @text as a double-quoted YAML scalar.
 */
void
craft_railway_quoted(
	GString     *out,
	const gchar *text
){
	quoted(out, text);
}

static gint
compare_uint(
	gconstpointer a,
	gconstpointer b
){
	guint x = GPOINTER_TO_UINT(*(gconstpointer *)a);
	guint y = GPOINTER_TO_UINT(*(gconstpointer *)b);

	return (x > y) - (x < y);
}

/**
 * craft_railway_save: (skip)
 * @self: the server
 *
 * Writes railways.yaml: the track, the lineside records and every train
 * (the global tick, the regions resting).
 */
void
craft_railway_save(
	CraftServer *self
){
	CraftRailway *rail = self->railway;
	g_autofree gchar *path = NULL;
	g_autoptr(GString) out = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) keys = NULL;
	GHashTableIter iter;
	gpointer v;
	guint i;

	if (rail == NULL || self->world_dir == NULL)
		return;
	path = g_build_filename(self->world_dir, "railways.yaml", NULL);
	out = g_string_new("# Railways (0.48): the track, its lineside records and the trains.  Written by the server.\n");
	g_rec_mutex_lock(&rail->lock);
	g_string_append(out, "nodes:\n");
	keys = g_hash_table_get_keys_as_ptr_array(rail->nodes);
	g_ptr_array_sort(keys, compare_uint);
	for (i = 0; i < keys->len; i++)
	{
		RailNode *n = g_hash_table_lookup(rail->nodes, keys->pdata[i]);

		g_string_append_printf(out, "  - [%u, %.6f, %.6f, %.6f, %.9f, %.9f, %u, %u]\n", n->id, n->pos[0], n->pos[1], n->pos[2],
		                       n->dir[0], n->dir[1], n->points[0], n->points[1]);
	}
	g_ptr_array_unref(g_steal_pointer(&keys));
	g_string_append(out, "segments:\n");
	keys = g_hash_table_get_keys_as_ptr_array(rail->segments);
	g_ptr_array_sort(keys, compare_uint);
	for (i = 0; i < keys->len; i++)
	{
		RailSegment *sg = g_hash_table_lookup(rail->segments, keys->pdata[i]);

		/* id, the nodes and sides it hangs on (the geometry is rebuilt from
		 * them), and (0.75) which piece of the world's own line it is, 0: none */
		g_string_append_printf(out, "  - [%u, %u, %u, %u, %u, %" G_GINT64_FORMAT "]\n", sg->id, sg->node[0], sg->side[0], sg->node[1], sg->side[1],
		                       sg->line);
	}
	craft_rail_line_save(rail, out);
	craft_train_base_save(rail, out);
	craft_train_sites_save(rail, out);
	g_string_append(out, "stations:\n");
	g_hash_table_iter_init(&iter, rail->stations);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		RailStation *st = v;

		g_string_append_printf(out, "  - { pos: [%d, %d, %d], mode: %s, name: ", st->pos[0], st->pos[1], st->pos[2], mode_name(st->mode));
		quoted(out, st->name);
		g_string_append(out, " }\n");
	}
	g_string_append(out, "signals:\n");
	g_hash_table_iter_init(&iter, rail->signals);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		RailSignal *sig = v;

		g_string_append_printf(out, "  - [%d, %d, %d, %u, %u, %u]\n", sig->pos[0], sig->pos[1], sig->pos[2], sig->facing,
		                       sig->node, sig->side);
	}
	g_string_append(out, "masts:\n");
	g_hash_table_iter_init(&iter, rail->masts);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		g_string_append_printf(out, "  - [%d, %d, %d]\n", ((RailMast *)v)->pos[0], ((RailMast *)v)->pos[1], ((RailMast *)v)->pos[2]);
	g_string_append(out, "towers:\n");
	g_hash_table_iter_init(&iter, rail->towers);
	while (g_hash_table_iter_next(&iter, &v, NULL))
	{
		gint p[3];

		craft_block_key_to_pos(*(gint64 *)v, &p[0], &p[1], &p[2]);
		g_string_append_printf(out, "  - [%d, %d, %d]\n", p[0], p[1], p[2]);
	}
	g_string_append(out, "levers:\n");
	g_hash_table_iter_init(&iter, rail->levers);
	while (g_hash_table_iter_next(&iter, &v, NULL))
	{
		gint p[3];

		craft_block_key_to_pos(*(gint64 *)v, &p[0], &p[1], &p[2]);
		g_string_append_printf(out, "  - [%d, %d, %d]\n", p[0], p[1], p[2]);
	}
	g_string_append(out, "trains:\n");
	g_ptr_array_unref(g_steal_pointer(&keys));
	keys = g_hash_table_get_keys_as_ptr_array(rail->trains);
	g_ptr_array_sort(keys, compare_uint);
	for (i = 0; i < keys->len; i++)
		craft_train_save(self, rail, g_hash_table_lookup(rail->trains, keys->pdata[i]), out);
	g_rec_mutex_unlock(&rail->lock);
	if (!g_file_set_contents(path, out->str, (gssize)out->len, &error))
		g_message("librecraft: cannot save %s: %s", path, error->message);
}

/* a sequence member's numbers; FALSE unless there are at least @want, all finite */
static gboolean
row(
	YamlNode *n,
	gdouble  *out,
	guint     want
){
	YamlSequence *seq = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SEQUENCE) ? yaml_node_get_sequence(n) : NULL;
	guint i;

	if (seq == NULL || yaml_sequence_get_length(seq) < want)
		return FALSE;
	for (i = 0; i < want; i++)
	{
		YamlNode *e = yaml_sequence_get_element(seq, i);
		const gchar *t = (e != NULL && yaml_node_get_node_type(e) == YAML_NODE_SCALAR) ? yaml_node_get_scalar(e) : NULL;
		gchar *end = NULL;

		if (t == NULL)
			return FALSE;
		out[i] = g_ascii_strtod(t, &end);
		if (end == t || !isfinite(out[i]))
			return FALSE;
	}
	return TRUE;
}

static gboolean
in_world(
	const gdouble *p
){
	return fabs(p[0]) <= 2097151.0 && fabs(p[2]) <= 2097151.0 && fabs(p[1]) <= 4096.0;
}

/* (bounded) the integer at row[i] */
static gboolean
small_uint(
	gdouble v,
	guint   max
){
	return v >= 0.0 && v <= (gdouble)max && floor(v) == v;
}

/* nothing is missing: leave to drop cars (from a backup, or never needed)
 * must not wait for the day a mod fails to load */
static void
take_back_drop(
	CraftServer *self
){
	g_autoptr(CraftWorldMods) wm = craft_world_mods_load(self->world_dir);
	g_autoptr(GError) error = NULL;

	if (!wm->drop_missing_cars)
		return;
	wm->drop_missing_cars = FALSE;
	if (!craft_world_mods_save(wm, self->world_dir, &error))
		g_message("librecraft: mods.yaml: %s", error->message);
	if (self->mod_state != NULL)
		craft_server_mods_forget_drop(self);
}

/*
 * give_up_cars:
 *
 * The world has cars that neither the game nor its mods know.  They are
 * given up only when its mods.yaml says so, only this once, and only with
 * a copy of the world made first: a mod that fails to load another day
 * must not cost anyone a train.
 *
 * Returns: whether to open the world without them
 */
static gboolean
give_up_cars(
	CraftServer   *self,
	CraftRailway  *rail,
	GError       **error
){
	g_autoptr(CraftWorldMods) wm = craft_world_mods_load(self->world_dir);
	g_autoptr(GString) names = g_string_new(NULL);
	g_autoptr(GList) keys = g_list_sort(g_hash_table_get_keys(rail->missing_cars), (GCompareFunc)g_strcmp0);
	g_autofree gchar *copy = NULL;
	GList *l;

	for (l = keys; l != NULL; l = l->next)
		g_string_append_printf(names, "%s%u %s", l != keys ? ", " : "",
		                       GPOINTER_TO_UINT(g_hash_table_lookup(rail->missing_cars, l->data)), (const gchar *)l->data);
	if (!wm->drop_missing_cars)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD,
		            "trains in this world have cars that the game and the mods here do not have (%s). Put their mod back, or give "
		            "all of these cars up, with what is in them, by `drop_missing_cars: true` in the world's mods.yaml", names->str);
		return FALSE;
	}
	copy = craft_world_backup_create(self->world_dir, NULL, "cars", error);
	if (copy == NULL)
	{
		g_prefix_error(error, "cars are only given up with a copy of the world: ");
		return FALSE;
	}
	wm->drop_missing_cars = FALSE;
	if (!craft_world_mods_save(wm, self->world_dir, error))
		return FALSE;
	if (self->mod_state != NULL)
		craft_server_mods_forget_drop(self);
	g_message("librecraft: cars given up (mods.yaml): %s. The world as it was is in %s", names->str, copy);
	return TRUE;
}

/**
 * craft_railway_load: (skip)
 * @self: the server
 * @error: return location for a #GError
 *
 * Reads railways.yaml.  Hostile or broken rows are dropped one by one (a
 * node out of the world or with no heading, a piece whose nodes are gone
 * or whose geometry no longer works out, a record with a bad name); a
 * missing file is an empty railway.
 *
 * Returns: %FALSE only when the file cannot be parsed at all
 */
gboolean
craft_railway_load(
	CraftServer  *self,
	GError      **error
){
	CraftRailway *rail = self->railway;
	g_autofree gchar *path = NULL;
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlMapping *top;
	YamlSequence *list;
	guint i;
	gsize size = 0;
	g_autofree gchar *text = NULL;

	if (rail == NULL || self->world_dir == NULL)
		return TRUE;
	path = g_build_filename(self->world_dir, "railways.yaml", NULL);
	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return TRUE;
	if (!g_file_get_contents(path, &text, &size, &local) || size > 64u * 1024u * 1024u)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: %s", path, local != NULL ? local->message : "too large");
		return FALSE;
	}
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_data(parser, text, (gssize)size, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_IO, "%s: %s", path, local->message);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	if (top == NULL)
		return TRUE;
	g_rec_mutex_lock(&rail->lock);

	/* 1. nodes */
	list = yaml_mapping_get_sequence_member(top, "nodes");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && g_hash_table_size(rail->nodes) < RAIL_MAX_NODES; i++)
	{
		gdouble r[8];
		gdouble len;
		RailNode *n;

		if (!row(yaml_sequence_get_element(list, i), r, 8) || !small_uint(r[0], RAIL_MAX_NODES * 64) || r[0] == 0.0 ||
		    !in_world(r + 1) || g_hash_table_contains(rail->nodes, GUINT_TO_POINTER((guint)r[0])))
			continue;
		len = sqrt(r[4] * r[4] + r[5] * r[5]);
		if (len < 0.5 || len > 1.5)
			continue;
		n = g_new0(RailNode, 1);
		n->id = (guint)r[0];
		memcpy(n->pos, r + 1, sizeof(n->pos));
		n->dir[0] = r[4] / len;
		n->dir[1] = r[5] / len;
		n->points[0] = (guint8)(r[6] != 0.0);
		n->points[1] = (guint8)(r[7] != 0.0);
		g_hash_table_insert(rail->nodes, GUINT_TO_POINTER(n->id), n);
		rail->next_node = MAX(rail->next_node, n->id + 1);
	}

	/* 2. pieces: rebuilt from their nodes (a piece that no longer works out goes) */
	list = yaml_mapping_get_sequence_member(top, "segments");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && g_hash_table_size(rail->segments) < RAIL_MAX_SEGMENTS; i++)
	{
		gdouble r[6];
		RailNode *a;
		RailNode *b;
		CraftRailGeom g;
		gdouble ha[2];
		RailSegment *sg;

		if (!row(yaml_sequence_get_element(list, i), r, 5) || !small_uint(r[0], RAIL_MAX_SEGMENTS * 64) || r[0] == 0.0 ||
		    !small_uint(r[2], 1) || !small_uint(r[4], 1) || g_hash_table_contains(rail->segments, GUINT_TO_POINTER((guint)r[0])))
			continue;
		a = craft_rail_node(rail, (guint)r[1]);
		b = craft_rail_node(rail, (guint)r[3]);
		if (a == NULL || b == NULL || a == b || a->n[(guint)r[2]] >= 2 || b->n[(guint)r[4]] >= 2)
			continue;
		ha[0] = (r[2] == 1.0) ? a->dir[0] : -a->dir[0];
		ha[1] = (r[2] == 1.0) ? a->dir[1] : -a->dir[1];
		if (!craft_rail_geom_make(a->pos, ha, b->pos, &g) || g.length > 200.0)
			continue;
		sg = g_new0(RailSegment, 1);
		sg->id = (guint)r[0];
		sg->geom = g;
		sg->node[0] = a->id;
		sg->node[1] = b->id;
		sg->side[0] = (guint8)r[2];
		sg->side[1] = (guint8)r[4];
		/* (0.75; a file edited by hand may leave it out) */
		if (row(yaml_sequence_get_element(list, i), r, 6) && floor(r[5]) == r[5] && fabs(r[5]) < 9007199254740992.0)
			sg->line = (gint64)r[5];
		node_attach(a, sg->side[0], sg->id, 0);
		node_attach(b, sg->side[1], sg->id, 1);
		g_hash_table_insert(rail->segments, GUINT_TO_POINTER(sg->id), sg);
		rail->next_seg = MAX(rail->next_seg, sg->id + 1);
	}

	craft_rail_line_load(rail, yaml_mapping_get_sequence_member(top, "opened"));
	craft_train_base_load(rail, yaml_mapping_get_sequence_member(top, "bases"));
	craft_train_sites_load(rail, yaml_mapping_get_sequence_member(top, "found"));
	craft_train_sites_load_locks(rail, yaml_mapping_get_sequence_member(top, "sites"));

	/* 3. stations */
	list = yaml_mapping_get_sequence_member(top, "stations");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && g_hash_table_size(rail->stations) < 65536; i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		gdouble p[3];
		const gchar *name = (m != NULL) ? yaml_mapping_get_string_member(m, "name") : NULL;
		const gchar *mode = (m != NULL) ? yaml_mapping_get_string_member(m, "mode") : NULL;
		RailStation *st;

		if (m == NULL || !row(yaml_mapping_get_member(m, "pos"), p, 3) || !in_world(p) || name == NULL ||
		    !craft_railway_valid_station_name(name))
			continue;
		st = g_new0(RailStation, 1);
		st->pos[0] = (gint)p[0];
		st->pos[1] = (gint)p[1];
		st->pos[2] = (gint)p[2];
		st->key = craft_block_key(st->pos[0], st->pos[1], st->pos[2]);
		st->name = g_strdup(name);
		st->mode = (g_strcmp0(mode, "load") == 0) ? RAIL_STATION_LOAD : (g_strcmp0(mode, "unload") == 0) ? RAIL_STATION_UNLOAD
		           : (g_strcmp0(mode, "none") == 0) ? RAIL_STATION_NONE : RAIL_STATION_BOTH;
		craft_rail_anchor_station(rail, st);
		g_hash_table_replace(rail->stations, key_dup(st->key), st);
	}

	/* 4. signals: back on their nodes */
	list = yaml_mapping_get_sequence_member(top, "signals");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && g_hash_table_size(rail->signals) < 65536; i++)
	{
		gdouble r[6];
		RailSignal *sig;
		RailNode *n;

		if (!row(yaml_sequence_get_element(list, i), r, 6) || !in_world(r) || !small_uint(r[3], 3) || !small_uint(r[5], 1))
			continue;
		sig = g_new0(RailSignal, 1);
		sig->pos[0] = (gint)r[0];
		sig->pos[1] = (gint)r[1];
		sig->pos[2] = (gint)r[2];
		sig->key = craft_block_key(sig->pos[0], sig->pos[1], sig->pos[2]);
		sig->facing = (guint8)r[3];
		sig->node = (guint)r[4];
		sig->side = (guint8)r[5];
		n = craft_rail_node(rail, sig->node);
		if (n != NULL)
		{
			n->signal[sig->side] = sig->key;
			n->aspect[sig->side] = 1;
		}
		else
			sig->node = 0;
		g_hash_table_replace(rail->signals, key_dup(sig->key), sig);
	}

	/* 5. masts, water towers, levers */
	list = yaml_mapping_get_sequence_member(top, "masts");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && g_hash_table_size(rail->masts) < 65536; i++)
	{
		gdouble r[3];
		RailMast *m;

		if (!row(yaml_sequence_get_element(list, i), r, 3) || !in_world(r))
			continue;
		m = g_new0(RailMast, 1);
		m->pos[0] = (gint)r[0];
		m->pos[1] = (gint)r[1];
		m->pos[2] = (gint)r[2];
		m->key = craft_block_key(m->pos[0], m->pos[1], m->pos[2]);
		g_hash_table_replace(rail->masts, key_dup(m->key), m);
	}
	list = yaml_mapping_get_sequence_member(top, "towers");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && g_hash_table_size(rail->towers) < 65536; i++)
	{
		gdouble r[3];

		if (row(yaml_sequence_get_element(list, i), r, 3) && in_world(r))
			g_hash_table_replace(rail->towers, key_dup(craft_block_key((gint)r[0], (gint)r[1], (gint)r[2])), NULL);
	}
	list = yaml_mapping_get_sequence_member(top, "levers");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && g_hash_table_size(rail->levers) < 65536; i++)
	{
		gdouble r[3];

		if (row(yaml_sequence_get_element(list, i), r, 3) && in_world(r))
			g_hash_table_replace(rail->levers, key_dup(craft_block_key((gint)r[0], (gint)r[1], (gint)r[2])), NULL);
	}

	/* 6. trains */
	list = yaml_mapping_get_sequence_member(top, "trains");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && g_hash_table_size(rail->trains) < RAIL_MAX_TRAINS; i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		Train *t = (m != NULL) ? craft_train_load(self, rail, m) : NULL;

		if (t != NULL)
		{
			g_hash_table_insert(rail->trains, GUINT_TO_POINTER(t->id), t);
			rail->next_train = MAX(rail->next_train, t->id + 1);
		}
	}
	/* a car no mod here adds would be lost at the next save, with all that
	 * is in it: stop before that, unless the world is told to go on */
	if (rail->missing_cars != NULL && !give_up_cars(self, rail, error))
	{
		g_rec_mutex_unlock(&rail->lock);
		return FALSE;
	}
	if (rail->missing_cars == NULL)
		take_back_drop(self);
	rail->dirty = TRUE;
	rail->power_dirty = TRUE;
	rail->signals_dirty = TRUE;
	g_rec_mutex_unlock(&rail->lock);
	return TRUE;
}

/**
 * craft_railway_dup_car_of: (skip)
 * @self: the server
 * @names: a set of cars' names
 *
 * Returns: (transfer full) (nullable): one of them that is in a train
 */
gchar *
craft_railway_dup_car_of(
	CraftServer *self,
	GHashTable  *names
){
	CraftRailway *rail = self->railway;
	gchar *out = NULL;
	GHashTableIter iter;
	gpointer v;
	guint i;

	if (rail == NULL)
		return NULL;
	g_rec_mutex_lock(&rail->lock);
	g_hash_table_iter_init(&iter, rail->trains);
	while (out == NULL && g_hash_table_iter_next(&iter, NULL, &v))
	{
		const Train *t = v;

		for (i = 0; out == NULL && i < t->cars->len; i++)
		{
			const CraftRollingStock *rs = craft_rolling_stock_table_get(rail->stock, g_array_index(t->cars, TrainCar, i).kind);

			if (rs != NULL && g_hash_table_contains(names, rs->name))
				out = g_strdup(rs->name);
		}
	}
	g_rec_mutex_unlock(&rail->lock);
	return out;
}

/**
 * craft_railway_valid_station_name:
 * @name: a name
 *
 * Returns: whether @name may name a station: 1 to 32 printable characters,
 *   no quotes, no colon (schedules use it)
 */
gboolean
craft_railway_valid_station_name(
	const gchar *name
){
	const gchar *c;
	glong len;

	if (name == NULL || !g_utf8_validate(name, -1, NULL))
		return FALSE;
	len = g_utf8_strlen(name, -1);
	if (len < 1 || len > 32)
		return FALSE;
	for (c = name; *c != '\0'; c++)
		if ((guchar)*c < 0x20 || *c == 0x7f || *c == '"' || *c == '\\' || *c == ':' || *c == '<' || *c == '>' || *c == '&')
			return FALSE;
	return TRUE;
}

/* ── commands ────────────────────────────────────────────────────────── */

static void
say(
	CraftServer  *self,
	CraftSession *to,
	const gchar  *format,
	...
) G_GNUC_PRINTF(3, 4);

static void
say(
	CraftServer  *self,
	CraftSession *to,
	const gchar  *format,
	...
){
	va_list args;
	g_autofree gchar *text = NULL;

	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);
	craft_server_reply(self, to, text);
}

static RailStation *
station_near_player(
	CraftRailway *rail,
	CraftSession *s
){
	GHashTableIter iter;
	gpointer v;
	RailStation *best = NULL;
	gdouble best_d = 8.0 * 8.0;

	if (s == NULL)
		return NULL;
	g_hash_table_iter_init(&iter, rail->stations);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		RailStation *st = v;
		gdouble dx = st->pos[0] + 0.5 - s->pos[0];
		gdouble dy = st->pos[1] + 0.5 - s->pos[1];
		gdouble dz = st->pos[2] + 0.5 - s->pos[2];
		gdouble d = dx * dx + dy * dy + dz * dz;

		if (d < best_d)
		{
			best = st;
			best_d = d;
		}
	}
	return best;
}

/* the train a command names: a number, or (no number) the one the player rides */
static Train *
named_train(
	CraftRailway *rail,
	CraftSession *from,
	const gchar  *arg
){
	guint64 id;
	GHashTableIter iter;
	gpointer v;

	if (arg != NULL && g_ascii_string_to_unsigned(arg, 10, 1, G_MAXUINT32, &id, NULL))
		return g_hash_table_lookup(rail->trains, GUINT_TO_POINTER((guint)id));
	if (from == NULL)
		return NULL;
	g_hash_table_iter_init(&iter, rail->trains);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Train *t = v;
		guint c;
		guint k;

		for (c = 0; c < t->cars->len; c++)
			for (k = 0; k < RAIL_MAX_SEATS; k++)
				if (g_array_index(t->cars, TrainCar, c).riders[k] == from->id)
					return t;
	}
	return NULL;
}

/* whether @from may run @t: an operator, or its owner */
static gboolean
may_run(
	CraftSession *from,
	gboolean      op,
	Train        *t
){
	return op || (from != NULL && t->owner != NULL && g_ascii_strcasecmp(t->owner, from->name) == 0);
}

/**
 * craft_railway_command: (skip)
 * @self: the server
 * @from: (nullable): the player (NULL: the console)
 * @op: whether they are an operator
 * @cmd: "track", "train" or "station"
 * @argc: the arguments after the command
 * @argv: (array length=argc): them
 *
 * /track lay|info|remove, /train list|spawn|schedule|auto|go|stop|rerail|
 * remove|name, /station list|name|mode (the global tick: the regions rest).
 */
void
craft_railway_command(
	CraftServer   *self,
	CraftSession  *from,
	gboolean       op,
	const gchar   *cmd,
	gint           argc,
	gchar        **argv
){
	CraftRailway *rail = self->railway;
	const gchar *sub = (argc > 0) ? argv[0] : "help";

	if (rail == NULL)
		return;
	g_rec_mutex_lock(&rail->lock);
	if (g_strcmp0(cmd, "track") == 0)
	{
		if (g_strcmp0(sub, "info") == 0)
		{
			GHashTableIter iter;
			gpointer v;
			gdouble total = 0.0;
			guint points = 0;

			g_hash_table_iter_init(&iter, rail->segments);
			while (g_hash_table_iter_next(&iter, NULL, &v))
				total += ((RailSegment *)v)->geom.length;
			g_hash_table_iter_init(&iter, rail->nodes);
			while (g_hash_table_iter_next(&iter, NULL, &v))
				points += (((RailNode *)v)->n[0] >= 2) + (((RailNode *)v)->n[1] >= 2);
			say(self, from, "railway: %u pieces, %.0f blocks of track, %u sets of points, %u stations, %u signals, %u masts, %u trains",
			    g_hash_table_size(rail->segments), total, points, g_hash_table_size(rail->stations),
			    g_hash_table_size(rail->signals), g_hash_table_size(rail->masts), g_hash_table_size(rail->trains));
		}
		else if (g_strcmp0(sub, "blocked") == 0)
		{
			g_autofree gchar *text = craft_rail_line_blocked(self, rail, (from != NULL) ? from->pos : NULL);

			say(self, from, "track: %s", text);
		}
		else if (g_strcmp0(sub, "lay") == 0 && op && argc == 7)
		{
			gdouble p0[3];
			gdouble p1[3];
			gint i;
			g_autofree gchar *why = NULL;
			gdouble laid = 0.0;

			for (i = 0; i < 3; i++)
			{
				p0[i] = g_ascii_strtod(argv[1 + i], NULL) + ((i == 1) ? 0.0 : 0.0);
				p1[i] = g_ascii_strtod(argv[4 + i], NULL);
			}
			if (!in_world(p0) || !in_world(p1))
				say(self, from, "track: out of the world");
			else if (lay(self, NULL, NULL, p0, 0, p1, TRUE, &laid, &why) == 0)
				say(self, from, "track: %s", why != NULL ? why : "cannot lay that");
			else
				say(self, from, "track: laid %.1f blocks", laid);
		}
		else if (g_strcmp0(sub, "open") == 0 && op && from != NULL)
			/* (0.76) the closed stop one stands at */
			say(self, from, "track: %s", craft_train_sites_open(self, from) ? "opened" : "nothing closed here");
		else if (g_strcmp0(sub, "remove") == 0 && op && argc == 2)
		{
			guint64 id = g_ascii_strtoull(argv[1], NULL, 10);

			if (craft_rail_segment(rail, (guint)id) == NULL)
				say(self, from, "track: no piece %s", argv[1]);
			else if (craft_rail_segment_occupied(rail, (guint)id))
				say(self, from, "track: a train is on it");
			else if (craft_rail_segment(rail, (guint)id)->line > 0)
				say(self, from, "track: that piece belongs to the line: it would only be laid again");
			else
			{
				craft_rail_segment_remove(rail, (guint)id);
				say(self, from, "track: removed");
			}
		}
		else if (g_strcmp0(sub, "points") == 0 && op && argc == 5)
		{
			g_autofree gchar *why = NULL;

			craft_railway_throw_points(self, (gint)g_ascii_strtoll(argv[1], NULL, 10), (gint)g_ascii_strtoll(argv[2], NULL, 10),
			                           (gint)g_ascii_strtoll(argv[3], NULL, 10), (gint)g_ascii_strtoll(argv[4], NULL, 10), &why);
			say(self, from, "track: %s", why);
		}
		else
			say(self, from, "track: info, blocked%s", op ? ", lay X1 Y1 Z1 X2 Y2 Z2, remove ID, points X Y Z 0|1, open" : "");
	}
	else if (g_strcmp0(cmd, "station") == 0)
	{
		RailStation *st = station_near_player(rail, from);

		if (g_strcmp0(sub, "list") == 0)
		{
			GHashTableIter iter;
			gpointer v;

			g_hash_table_iter_init(&iter, rail->stations);
			while (g_hash_table_iter_next(&iter, NULL, &v))
				say(self, from, "station \"%s\" at %d %d %d (%s)%s", ((RailStation *)v)->name, ((RailStation *)v)->pos[0],
				    ((RailStation *)v)->pos[1], ((RailStation *)v)->pos[2], mode_name(((RailStation *)v)->mode),
				    ((RailStation *)v)->seg == 0 ? ", no track" : "");
		}
		else if ((g_strcmp0(sub, "name") == 0 || g_strcmp0(sub, "mode") == 0) && argc >= 2)
		{
			g_autofree gchar *value = g_strjoinv(" ", argv + 1);

			if (st == NULL)
				say(self, from, "station: stand within eight blocks of a station");
			else if (from != NULL && !op && !craft_claims_allows(self, from->name, FALSE, st->pos[0], st->pos[2], CRAFT_CLAIM_ACTION_BUILD, NULL))
				say(self, from, "station: not yours to change");
			else if (g_strcmp0(sub, "name") == 0)
			{
				if (!craft_railway_valid_station_name(value))
					say(self, from, "station: a name is 1-32 characters, without quotes, colons, < > or &");
				else if (craft_rail_station_named(rail, value) != NULL && craft_rail_station_named(rail, value) != st)
					say(self, from, "station: another station is called that");
				else
				{
					g_free(st->name);
					st->name = g_strdup(value);
					say(self, from, "station: named \"%s\"", st->name);
				}
			}
			else
			{
				guint m = (g_strcmp0(value, "load") == 0) ? RAIL_STATION_LOAD : (g_strcmp0(value, "unload") == 0) ? RAIL_STATION_UNLOAD
				          : (g_strcmp0(value, "both") == 0) ? RAIL_STATION_BOTH : (g_strcmp0(value, "none") == 0) ? RAIL_STATION_NONE : 99;

				if (m == 99)
					say(self, from, "station: mode is load, unload, both or none");
				else
				{
					st->mode = m;
					say(self, from, "station \"%s\": %s", st->name, mode_name(m));
				}
			}
		}
		else
			say(self, from, "station: list, name NAME, mode load|unload|both|none (the station nearest you)");
	}
	else if (g_strcmp0(cmd, "train") == 0)
	{
		Train *t = named_train(rail, from, (argc > 1) ? argv[1] : NULL);

		if (g_strcmp0(sub, "list") == 0)
		{
			GHashTableIter iter;
			gpointer v;

			g_hash_table_iter_init(&iter, rail->trains);
			while (g_hash_table_iter_next(&iter, NULL, &v))
			{
				g_autofree gchar *d = craft_train_describe(self, rail, v);

				say(self, from, "%s", d);
			}
		}
		else if (g_strcmp0(sub, "spawn") == 0 && op && argc == 2 && from != NULL)
		{
			g_auto(GStrv) kinds = g_strsplit(argv[1], ",", RAIL_MAX_CARS + 1);
			guint seg;
			gdouble at;
			gdouble d;
			gdouble yaw = from->yaw * G_PI / 180.0;
			gdouble look[2] = { -sin(yaw), -cos(yaw) };
			guint i;
			Train *first = NULL;
			gint8 facing = 1;

			seg = 0;
			at = 0.0;
			if (!craft_rail_nearest(rail, from->pos, 8.0, &seg, &at, &d))
				say(self, from, "train: no track within eight blocks");

			if (craft_rail_segment(rail, seg) != NULL)
			{
				gdouble h[2];

				craft_rail_geom_at(&craft_rail_segment(rail, seg)->geom, at, NULL, h);
				facing = (h[0] * look[0] + h[1] * look[1] >= 0.0) ? 1 : -1;
			}
			for (i = 0; kinds[i] != NULL && i < RAIL_MAX_CARS && craft_rail_segment(rail, seg) != NULL; i++)
			{
				gint k = craft_rolling_stock_table_find(rail->stock, kinds[i]);
				const CraftRollingStock *rs = (k >= 0) ? craft_rolling_stock_table_get(rail->stock, (guint)k) : NULL;
				g_autofree gchar *why = NULL;
				Train *t2;

				if (rs == NULL)
				{
					say(self, from, "train: no kind %s", kinds[i]);
					break;
				}
				/* each car after the first goes just behind the train so far, and couples */
				if (first != NULL &&
				    !craft_railway_behind(self, first, craft_rolling_stock_table_get_limits(rail->stock)->coupler + rs->length * 0.5 + 0.05,
				                          &seg, &at, &facing))
				{
					say(self, from, "train: the track ends behind it");
					break;
				}
				t2 = craft_train_place(self, rail, (guint16)k, seg, at, facing, from->name, TRUE, &why);
				if (t2 == NULL)
				{
					say(self, from, "train: %s", why != NULL ? why : "no room");
					break;
				}
				first = t2;
			}
			if (first != NULL)
				say(self, from, "train: %u", first->id);
		}
		else if (g_strcmp0(sub, "fit") == 0 && op && argc == 5)
		{
			/* (0.76) fit TRAIN CAR PART LEVEL */
			Train *t = g_hash_table_lookup(rail->trains, GUINT_TO_POINTER((guint)g_ascii_strtoull(argv[1], NULL, 10)));
			guint64 car = g_ascii_strtoull(argv[2], NULL, 10);

			if (t == NULL || car >= t->cars->len || !craft_train_fit_set(&g_array_index(t->cars, TrainCar, (guint)car), argv[3], (guint)CLAMP(g_ascii_strtoll(argv[4], NULL, 10), 0, 3)))
				say(self, from, "train: fit TRAIN CAR PART 0-3 (cars count from 0)");
			else
				say(self, from, "train: fitted");
		}
		else if (g_strcmp0(sub, "board") == 0 && from != NULL)
		{
			/* the free seat nearest the player within ten blocks (a locomotive's
			 * cab only for its owner or an operator), as using the car does */
			GHashTableIter iter;
			gpointer v;
			Train *best = NULL;
			guint best_car = 0;
			guint best_seat = 0;
			gdouble best_d = 10.0 * 10.0;

			g_hash_table_iter_init(&iter, rail->trains);
			while (g_hash_table_iter_next(&iter, NULL, &v))
			{
				Train *tr = v;
				guint c;

				for (c = 0; c < tr->cars->len && !tr->derailed; c++)
				{
					TrainCar *car = &g_array_index(tr->cars, TrainCar, c);
					const CraftRollingStock *rs = craft_rolling_stock_table_get(rail->stock, car->kind);
					gdouble pos[3];
					gdouble yaw;
					gdouble d;
					guint k;
					guint first;

					if (rs == NULL || rs->seats == 0)
						continue;
					/* 0.74: not into a locked car */
					if (rs->room)
					{
						CraftVehicle *room = craft_car_room_find(from->region, car->room);

						if (room == NULL || !craft_mobile_grid_may_touch(room, from))
							continue;
					}
					first = (rs->traction != CRAFT_TRACTION_NONE && !may_run(from, op, tr)) ? 1 : 0;
					craft_train_car_pose(rail, tr, c, pos, &yaw);
					d = (pos[0] - from->pos[0]) * (pos[0] - from->pos[0]) + (pos[2] - from->pos[2]) * (pos[2] - from->pos[2]);
					for (k = first; k < rs->seats && k < RAIL_MAX_SEATS; k++)
						if (car->riders[k] == 0 && d < best_d)
						{
							best = tr;
							best_car = c;
							best_seat = k;
							best_d = d;
							break;
						}
				}
			}
			if (from->train != 0 || from->vehicle != 0)
				say(self, from, "train: you are riding already");
			else if (best == NULL)
				say(self, from, "train: no free seat within ten blocks");
			else
			{
				g_array_index(best->cars, TrainCar, best_car).riders[best_seat] = from->id;
				say(self, from, "train %u: aboard", best->id);
			}
		}
		else if (t == NULL && g_strcmp0(sub, "help") != 0)
			say(self, from, "train: no such train (give its number, or ride it)");
		else if (t != NULL && !may_run(from, op, t))
			say(self, from, "train: not yours to run");
		else if (t != NULL && g_strcmp0(sub, "schedule") == 0)
		{
			gint skip = (argc > 1 && g_ascii_isdigit(argv[1][0])) ? 2 : 1;
			g_autofree gchar *why = NULL;

			if (argc - skip < 1)
				say(self, from, "train: schedule [ID] STATION[:SECONDS|:full|:empty] ...");
			else if (!craft_railway_set_schedule(self, t->id, (const gchar *const *)(argv + skip), &why))
				say(self, from, "train: %s", why);
			else
				say(self, from, "train %u: %d stops, running", t->id, argc - skip);
		}
		else if (t != NULL && g_strcmp0(sub, "auto") == 0)
		{
			t->automatic = !t->automatic && t->stops != NULL && t->stops->len > 0;
			say(self, from, "train %u: %s", t->id, t->automatic ? "running to its schedule" : "driven by hand");
		}
		else if (t != NULL && g_strcmp0(sub, "go") == 0)
		{
			t->throttle = 1.0;
			t->brake = 0.0;
			t->ordered = TRUE;
			say(self, from, "train %u: full throttle", t->id);
		}
		else if (t != NULL && g_strcmp0(sub, "stop") == 0)
		{
			t->throttle = 0.0;
			t->brake = 1.0;
			t->automatic = FALSE;
			t->ordered = FALSE;
			say(self, from, "train %u: braking", t->id);
		}
		else if (t != NULL && g_strcmp0(sub, "reverse") == 0)
		{
			if (t->speed > 0.1)
				say(self, from, "train %u: stop it first", t->id);
			else
			{
				t->reverser = -t->reverser;
				say(self, from, "train %u: %s", t->id, t->reverser > 0 ? "forwards" : "backwards");
			}
		}
		else if (t != NULL && g_strcmp0(sub, "rerail") == 0)
		{
			t->derailed = FALSE;
			t->speed = 0.0;
			say(self, from, "train %u: back on the rails", t->id);
		}
		else if (t != NULL && g_strcmp0(sub, "remove") == 0 && op)
		{
			say(self, from, "train %u: removed", t->id);
			g_hash_table_remove(rail->trains, GUINT_TO_POINTER(t->id));
		}
		else
			say(self, from, "train: list, board, schedule [ID] STATION[:SECONDS|:full|:empty]..., auto, go, stop, reverse, rerail%s",
			    op ? ", spawn KIND[,KIND...], remove" : "");
	}
	g_rec_mutex_unlock(&rail->lock);
}
