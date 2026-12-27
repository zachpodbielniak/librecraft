/* craft-railway-line.c - the endless line's real track (0.75)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A `mainline` world's generator says where its railway runs
 * (craft_world_generator_line_pieces) and has made the beds.  A line of
 * two million blocks cannot all be track at once, so here the global tick
 *
 *   lays      the pieces near every player and every train, from the same
 *             geometry the beds were drawn from.  The ground need not be
 *             loaded: a train outruns the chunks around it.
 *   waits     for a piece that is blocked in a new world (a barricade, a
 *             fallen bridge, a hidden siding): it is laid once its way is
 *             clear and its bed whole, looked at while someone is near,
 *             and then stays open for good (saved).
 *   forgets   generated pieces far from every player and train that
 *             nothing of a player's hangs on; they are laid again when
 *             someone comes back.
 *   records   the station blocks, water towers and points levers the
 *             generator placed: nobody placed them, so nobody told the
 *             railway.
 *
 * The network therefore stays a few hundred pieces a player, however far
 * anyone has been.  Everything here runs on the global tick with the
 * regions resting, under the railway's lock.
 */

#include "craft-railway-private.h"

#include <math.h>
#include <string.h>

#define LINE_REACH      (640)       /* track is laid this far around players and trains */
#define LINE_KEEP       (2048.0)    /* … and forgotten beyond this */
#define LINE_LAY_TICKS  (20)
#define LINE_DROP_TICKS (200)
#define LINE_SAME       (0.3)       /* two ends this near are one node */
#define LOOK_REACH      (128.0)     /* a blocked piece is looked at with a player this near */
#define WAY_TOLD_TICKS (200)    /* and says how many blocks are left no oftener than this */
#define WAY_CLEAR       (6)         /* open blocks over the bed */
#define STOP_REACH      (128)       /* a stop's lineside blocks are looked for this near its middle */

/**
 * craft_rail_line_active: (skip)
 * @self: the server
 *
 * Returns: whether this world has an endless line
 */
gboolean
craft_rail_line_active(
	CraftServer *self
){
	return self->generator != NULL && craft_world_generator_has_mainline(self->generator);
}

/**
 * craft_rail_line_clear: (skip)
 * @rail: the railway
 *
 * Frees what is kept here.
 */
void
craft_rail_line_clear(
	CraftRailway *rail
){
	g_clear_pointer(&rail->line_laid, g_hash_table_unref);
	g_clear_pointer(&rail->line_opened, g_hash_table_unref);
	g_clear_pointer(&rail->way_left, g_hash_table_unref);
	g_clear_pointer(&rail->line_stops, g_hash_table_unref);
	g_clear_pointer(&rail->touched, g_array_unref);
}

/**
 * craft_rail_touched: (skip)
 * @rail: the railway
 * @geom: a piece just laid or taken up
 *
 * Notes it, so only players near it are told.
 */
void
craft_rail_touched(
	CraftRailway        *rail,
	const CraftRailGeom *geom
){
	if (rail->touched == NULL)
		rail->touched = g_array_new(FALSE, FALSE, sizeof(CraftRailGeom));
	g_array_append_vals(rail->touched, geom, 1);
}

/**
 * craft_rail_geom_within: (skip)
 * @geom: a piece
 * @at: (array fixed-size=3): a place
 * @range: blocks
 *
 * Returns: whether either end is within @range of @at, along X and along Z
 */
gboolean
craft_rail_geom_within(
	const CraftRailGeom *geom,
	const gdouble       *at,
	gdouble              range
){
	return (fabs(geom->pa[0] - at[0]) <= range && fabs(geom->pa[2] - at[2]) <= range) ||
	       (fabs(geom->pb[0] - at[0]) <= range && fabs(geom->pb[2] - at[2]) <= range);
}

static gint64 *
key_dup(
	gint64 key
){
	return g_memdup2(&key, sizeof key);
}

/* counts the pieces of track that carry each key: signals split pieces, and
 * loading brings them back */
static void
count_laid(
	CraftRailway *rail
){
	GHashTableIter iter;
	gpointer v;

	if (rail->line_laid == NULL)
		rail->line_laid = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	g_hash_table_remove_all(rail->line_laid);
	g_hash_table_iter_init(&iter, rail->segments);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		RailSegment *sg = v;

		if (sg->line > 0)
			g_hash_table_replace(rail->line_laid, key_dup(sg->line),
			                     GUINT_TO_POINTER(GPOINTER_TO_UINT(g_hash_table_lookup(rail->line_laid, &sg->line)) + 1));
	}
}

/* the node at @p, or NULL */
static RailNode *
node_at(
	CraftRailway  *rail,
	const gdouble *p
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, rail->nodes);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		RailNode *n = v;

		if (fabs(n->pos[0] - p[0]) < LINE_SAME && fabs(n->pos[2] - p[2]) < LINE_SAME && fabs(n->pos[1] - p[1]) < LINE_SAME)
			return n;
	}
	return NULL;
}

/* makes track of a piece; FALSE when there is no room for it in the graph */
static gboolean
lay_piece(
	CraftRailway         *rail,
	const CraftLinePiece *p
){
	RailNode *a = node_at(rail, p->geom.pa);
	RailNode *b = node_at(rail, p->geom.pb);
	guint8 sa = 1;
	guint8 sb = 0;

	/* Fix: CWE-770 — bounded as laying by hand is */
	if (g_hash_table_size(rail->segments) + 1 > RAIL_MAX_SEGMENTS || g_hash_table_size(rail->nodes) + 2 > RAIL_MAX_NODES)
		return FALSE;
	if (a != NULL)
		sa = (p->geom.ha[0] * a->dir[0] + p->geom.ha[1] * a->dir[1] >= 0.0) ? 1 : 0;
	if (b != NULL)
		sb = craft_rail_arrival_side(b, p->geom.hb);
	/* a player's points took the place */
	if ((a != NULL && a->n[sa] >= 2) || (b != NULL && b->n[sb] >= 2) || (a != NULL && a == b))
		return FALSE;
	if (a == NULL)
		a = craft_rail_node_new(rail, p->geom.pa, p->geom.ha);
	if (b == NULL)
		b = craft_rail_node_new(rail, p->geom.pb, p->geom.hb);
	craft_rail_segment_new(rail, &p->geom, a, sa, b, sb)->line = p->key;
	g_hash_table_replace(rail->line_laid, key_dup(p->key), GUINT_TO_POINTER(1));
	/* a side with a siding on it: the points stay set for the line, whichever
	 * of the two was laid first */
	if (!p->side)
	{
		if (a->n[sa] == 2)
			a->points[sa] = 1;
		if (b->n[sb] == 2)
			b->points[sb] = 1;
	}
	return TRUE;
}

/*
 * look_at:
 *
 * What still blocks a piece: how many blocks stand in its way, how many of
 * its bed are missing.  FALSE when some of it is not loaded.
 */
static gboolean
look_at(
	CraftServer         *self,
	const CraftRailGeom *geom,
	guint               *in_way,
	guint               *missing,
	gdouble             *first,
	guint               *wet,
	guint               *over
){
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	gdouble t;

	*in_way = 0;
	*missing = 0;
	if (first != NULL)
		first[0] = first[1] = -1.0;
	if (wet != NULL)
		*wet = 0;
	if (over != NULL)
		*over = 0;
	for (t = 0.0; t <= geom->length + 1e-9; t += 0.5)
	{
		gdouble p[3];
		gdouble h[2];
		gint lat;

		craft_rail_geom_at(geom, t, p, h);
		for (lat = -1; lat <= 1; lat++)
		{
			gint x = (gint)floor(p[0] - h[1] * lat);
			gint z = (gint)floor(p[2] + h[0] * lat);
			gint y = (gint)floor(p[1] + 1e-6) - 1;
			gint64 key = craft_block_key(x, y, z);
			gint k;

			if (g_hash_table_contains(seen, &key))
				continue;
			g_hash_table_add(seen, key_dup(key));
			for (k = 0; k <= WAY_CLEAR; k++)
			{
				CraftTickRegion *r = craft_rail_cell_region(self, NULL, x, y + k, z);
				guint16 id;
				gboolean solid;

				if (r == NULL)
					return FALSE;
				id = lrg_voxel_world_get_voxel(r->world, x, y + k, z);
				solid = id != LRG_VOXEL_AIR && !lrg_voxel_block_registry_is_fluid(self->registry, id) &&
				        lrg_voxel_block_registry_is_collidable(self->registry, id);
				if (first != NULL && ((k == 0) != solid || (k > 0 && id != LRG_VOXEL_AIR && lrg_voxel_block_registry_is_fluid(self->registry, id))))
				{
					/* where it begins and where it ends */
					first[0] = (first[0] < 0.0) ? t : first[0];
					first[1] = t;
				}
				if (wet != NULL && k > 0 && !solid && id != LRG_VOXEL_AIR && lrg_voxel_block_registry_is_fluid(self->registry, id))
					(*wet)++;
				if (k == 0 && !solid)
					(*missing)++;
				/* water over the rails is in the way as well (a flooded cutting) */
				else if (k > 0 && (solid || (id != LRG_VOXEL_AIR && lrg_voxel_block_registry_is_fluid(self->registry, id))))
				{
					(*in_way)++;
					/* (the highest: the one that is overlooked) */
					if (over != NULL)
						*over = MAX(*over, (guint)k);
				}
			}
		}
	}
	return TRUE;
}

static gboolean
opened(
	CraftRailway *rail,
	gint64        key
){
	return rail->line_opened != NULL && g_hash_table_contains(rail->line_opened, &key);
}

/*
 * tell_left:
 *
 * Whoever clears a piece on foot is told how it goes (0.97): how many blocks
 * are left, and that those overhead count too.  A thicket was cut down to
 * nine leaves four blocks up, and nothing said that these were what the
 * track waited for.  Only when something went since the last look: a locked
 * door is no digging matter.
 */
static void
tell_left(
	CraftServer          *self,
	CraftRailway         *rail,
	const CraftLinePiece *p,
	const gdouble        *mid,
	guint                 in_way,
	guint                 missing,
	guint                 over
){
	guint left = in_way + missing;
	gpointer had = NULL;
	gboolean known;
	GHashTableIter iter;
	gpointer v;
	g_autofree gchar *line = NULL;

	if (rail->way_left == NULL)
		rail->way_left = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	known = g_hash_table_lookup_extended(rail->way_left, &p->key, NULL, &had);
	/* (not at every leaf: every ten seconds, and the last few each time) */
	if (known && left < GPOINTER_TO_UINT(had) && left > 6 && rail->ticks - rail->way_told < WAY_TOLD_TICKS)
		return;
	g_hash_table_replace(rail->way_left, key_dup(p->key), GUINT_TO_POINTER(left));
	/* (a door that is still rolling up is not something one digs away) */
	if (!known || left >= GPOINTER_TO_UINT(had) || craft_train_sites_rolling(self, rail, (gint)floor(mid[0]), (gint)floor(mid[2])))
		return;
	rail->way_told = rail->ticks;
	if (in_way > 0)
		line = g_strdup_printf("In the way of the track yet: %u block%s, up to %u high over its bed.", in_way, in_way == 1 ? "" : "s", over);
	else
		line = g_strdup_printf("Missing from the bed of the track yet: %u block%s.", missing, missing == 1 ? "" : "s");
	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (fabs(((CraftSession *)v)->pos[0] - mid[0]) < LOOK_REACH && fabs(((CraftSession *)v)->pos[2] - mid[2]) < LOOK_REACH)
			craft_rail_tell(v, "%s", line);
}

/* a blocked piece with a player near: is it clear yet? */
static gboolean
try_open(
	CraftServer          *self,
	CraftRailway         *rail,
	const CraftLinePiece *p
){
	GHashTableIter iter;
	gpointer v;
	guint in_way;
	guint missing;
	guint over;
	gdouble mid[3];
	gboolean near = FALSE;

	craft_rail_geom_at(&p->geom, p->geom.length * 0.5, mid, NULL);
	g_hash_table_iter_init(&iter, self->sessions);
	while (!near && g_hash_table_iter_next(&iter, NULL, &v))
		near = fabs(((CraftSession *)v)->pos[0] - mid[0]) < LOOK_REACH && fabs(((CraftSession *)v)->pos[2] - mid[2]) < LOOK_REACH;
	if (!near || !look_at(self, &p->geom, &in_way, &missing, NULL, NULL, &over))
		return FALSE;
	if (in_way > 0 || missing > 0)
	{
		tell_left(self, rail, p, mid, in_way, missing, over);
		return FALSE;
	}
	if (rail->line_opened == NULL)
		rail->line_opened = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	g_hash_table_add(rail->line_opened, key_dup(p->key));
	if (rail->clear_told != 0 && rail->ticks - rail->clear_told < 100)
		return TRUE;
	rail->clear_told = rail->ticks;
	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (fabs(((CraftSession *)v)->pos[0] - mid[0]) < LOOK_REACH && fabs(((CraftSession *)v)->pos[2] - mid[2]) < LOOK_REACH)
			craft_rail_tell(v, "%s", p->side ? "The siding is clear: trains can use it." : "The line is clear: trains can pass.");
	return TRUE;
}

/* stations whose track was not there (or went) find it again */
static void
anchor_stations(
	CraftRailway *rail
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, rail->stations);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (((RailStation *)v)->seg == 0 || craft_rail_segment(rail, ((RailStation *)v)->seg) == NULL)
			craft_rail_anchor_station(rail, v);
}

/*
 * record_stop:
 *
 * Puts the lineside blocks of the stop at @st on record, once all of its
 * trackside ground is loaded.  A station someone broke is simply not there.
 */
static void
record_stop(
	CraftServer         *self,
	CraftRailway        *rail,
	const CraftLineStop *st
){
	gint64 key = craft_block_key(st->x, 0, st->z);
	gint x;
	gint y;
	gint z;
	const guint16 board = lrg_voxel_block_registry_lookup(self->registry, "train_station");
	const guint16 tower = lrg_voxel_block_registry_lookup(self->registry, "water_tower");
	const guint16 lever = lrg_voxel_block_registry_lookup(self->registry, "points_lever");

	if (rail->line_stops == NULL)
		rail->line_stops = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	if (g_hash_table_contains(rail->line_stops, &key))
		return;
	for (x = st->x - STOP_REACH; x <= st->x + STOP_REACH; x += CRAFT_CHUNK_SIZE / 2)
		for (z = st->z - 8; z <= st->z + 16; z += 8)
			for (y = st->y; y <= st->y + 12; y += 12)
				if (craft_rail_cell_region(self, NULL, x, y, z) == NULL)
					return;
	g_hash_table_add(rail->line_stops, key_dup(key));
	for (x = st->x - STOP_REACH; x <= st->x + STOP_REACH; x++)
		for (z = st->z - 8; z <= st->z + 16; z++)
			for (y = st->y + 1; y <= st->y + 6; y++)
			{
				CraftTickRegion *r = craft_rail_cell_region(self, NULL, x, y, z);
				guint16 id = (r != NULL) ? lrg_voxel_world_get_voxel(r->world, x, y, z) : LRG_VOXEL_AIR;
				gint64 at = craft_block_key(x, y, z);

				if (id == LRG_VOXEL_AIR || (id != board && id != tower && id != lever))
					continue;
				if (id == tower && !g_hash_table_contains(rail->towers, &at))
					g_hash_table_add(rail->towers, key_dup(at));
				if (id == lever && !g_hash_table_contains(rail->levers, &at))
					g_hash_table_add(rail->levers, key_dup(at));
				if (id == board && !g_hash_table_contains(rail->stations, &at))
				{
					RailStation *s = g_new0(RailStation, 1);
					guint n = 2;

					s->key = at;
					s->pos[0] = x;
					s->pos[1] = y;
					s->pos[2] = z;
					s->mode = RAIL_STATION_BOTH;
					s->name = g_strdup(st->name);
					/* two stops of one name: the second is numbered */
					while (craft_rail_station_named(rail, s->name) != NULL && n < 1000)
					{
						g_free(s->name);
						s->name = g_strdup_printf("%.26s %u", st->name, n++);
					}
					craft_rail_anchor_station(rail, s);
					g_hash_table_replace(rail->stations, key_dup(at), s);
				}
			}
}

/* (element-type gdouble): x, y, z of every player and both ends of every train */
static GArray *
anchors_new(
	CraftServer  *self,
	CraftRailway *rail
){
	GArray *out = g_array_new(FALSE, FALSE, sizeof(gdouble) * 3);
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (craft_dimension_at((gint)floor(((CraftSession *)v)->pos[0]), (gint)floor(((CraftSession *)v)->pos[2])) == CRAFT_DIMENSION_OVERWORLD)
			g_array_append_vals(out, ((CraftSession *)v)->pos, 1);
	g_hash_table_iter_init(&iter, rail->trains);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Train *t = v;
		gdouble p[3];
		gdouble yaw;

		/* (what stands hidden and untouched holds no line for itself: 0.76) */
		if (t->cars->len == 0 || (t->site != 0 && !t->touched))
			continue;
		craft_train_car_pose(rail, t, 0, p, &yaw);
		g_array_append_vals(out, p, 1);
		if (t->cars->len > 1)
		{
			craft_train_car_pose(rail, t, t->cars->len - 1, p, &yaw);
			g_array_append_vals(out, p, 1);
		}
	}
	return out;
}

/* nothing but the line itself at a node: no branch of a player's, no signal */
static gboolean
node_plain(
	CraftRailway *rail,
	guint         id
){
	RailNode *n = craft_rail_node(rail, id);
	guint side;
	guint i;

	if (n == NULL)
		return TRUE;
	if (n->signal[0] != 0 || n->signal[1] != 0)
		return FALSE;
	for (side = 0; side < 2; side++)
		for (i = 0; i < n->n[side]; i++)
		{
			RailSegment *o = craft_rail_segment(rail, n->ends[side][i].seg);

			if (o != NULL && o->line == 0)
				return FALSE;
		}
	return TRUE;
}

static void
forget_far(
	CraftRailway *rail,
	GArray       *anchors
){
	g_autoptr(GArray) gone = g_array_new(FALSE, FALSE, sizeof(guint));
	GHashTableIter iter;
	gpointer v;
	guint i;

	g_hash_table_iter_init(&iter, rail->segments);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		RailSegment *sg = v;
		gboolean near = FALSE;

		if (sg->line <= 0)
			continue;
		for (i = 0; !near && i < anchors->len; i++)
			near = craft_rail_geom_within(&sg->geom, (const gdouble *)(gpointer)(anchors->data + i * sizeof(gdouble) * 3), LINE_KEEP);
		if (near || !node_plain(rail, sg->node[0]) || !node_plain(rail, sg->node[1]) || craft_rail_segment_occupied(rail, sg->id))
			continue;
		g_array_append_val(gone, sg->id);
	}
	for (i = 0; i < gone->len; i++)
	{
		RailSegment *sg = craft_rail_segment(rail, g_array_index(gone, guint, i));

		g_hash_table_remove(rail->line_laid, &sg->line);
		craft_rail_segment_remove(rail, sg->id);
	}
}

/* every piece near (@x, @z) that is not laid and nothing blocks */
static gboolean
lay_near(
	CraftServer  *self,
	CraftRailway *rail,
	gint          x,
	gint          z
){
	g_autoptr(GArray) pieces = craft_world_generator_line_pieces(self->generator, x, z, LINE_REACH);
	gboolean laid = FALSE;
	guint k;

	for (k = 0; k < pieces->len; k++)
	{
		const CraftLinePiece *p = &g_array_index(pieces, CraftLinePiece, k);

		if (g_hash_table_contains(rail->line_laid, &p->key) || (p->blocked && !opened(rail, p->key) && !try_open(self, rail, p)))
			continue;
		laid |= lay_piece(rail, p);
	}
	return laid;
}

/**
 * craft_rail_line_lay_near: (skip)
 * @self: the server
 * @rail: the railway (locked)
 * @x: block X
 * @z: block Z
 *
 * Lays the line around a place now, before anyone is there: for a train that
 * is to stand on it (0.76).
 */
void
craft_rail_line_lay_near(
	CraftServer  *self,
	CraftRailway *rail,
	gint          x,
	gint          z
){
	if (!craft_rail_line_active(self))
		return;
	if (rail->line_laid == NULL)
		count_laid(rail);
	if (lay_near(self, rail, x, z))
		anchor_stations(rail);
}

/**
 * craft_rail_line_tick: (skip)
 * @self: the server
 * @rail: the railway (locked)
 *
 * Once a second: see the head of this file.
 */
void
craft_rail_line_tick(
	CraftServer  *self,
	CraftRailway *rail
){
	g_autoptr(GArray) anchors = NULL;
	g_autoptr(GHashTable) done = NULL;
	guint i;
	gboolean laid = FALSE;

	if (!craft_rail_line_active(self) || (rail->ticks % LINE_LAY_TICKS != 1))
		return;
	if (rail->line_laid == NULL)
		count_laid(rail);
	anchors = anchors_new(self, rail);
	done = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	for (i = 0; i < anchors->len; i++)
	{
		const gdouble *at = (const gdouble *)(gpointer)(anchors->data + i * sizeof(gdouble) * 3);
		gint64 place = ((gint64)floor(at[0] / 64.0) << 32) ^ (gint64)(guint32)(gint)floor(at[2] / 64.0);
		gint o;

		/* a party in one place asks once */
		if (g_hash_table_contains(done, &place))
			continue;
		g_hash_table_add(done, key_dup(place));
		laid |= lay_near(self, rail, (gint)floor(at[0]), (gint)floor(at[2]));
		for (o = -1; o <= 1; o++)
		{
			CraftLineStop st;

			if (craft_world_generator_line_stop(self->generator, (gint)floor(at[0]), (gint)floor(at[2]), o, &st) &&
			    fabs(at[0] - st.x) < 2.0 * STOP_REACH && fabs(at[2] - st.z) < 2.0 * STOP_REACH)
				record_stop(self, rail, &st);
		}
	}
	if (laid)
		anchor_stations(rail);
	if (rail->ticks % LINE_DROP_TICKS == 1)
		forget_far(rail, anchors);
}

/**
 * craft_rail_line_advice: (skip)
 * @self: the server
 * @rail: the railway (locked)
 * @pos: (array fixed-size=3): where the asker's train stands
 *
 * What stops a train on the endless line where the track ends (0.97): how
 * far the gap is, and what has to be done about it.
 *
 * Returns: (transfer full) (nullable): it, %NULL when no blocked piece is
 *   near
 */
gchar *
craft_rail_line_advice(
	CraftServer   *self,
	CraftRailway  *rail,
	const gdouble *pos
){
	g_autoptr(GArray) pieces = NULL;
	const CraftLinePiece *best = NULL;
	gdouble best_d = 24.0;   /* a train stops at the piece's end */
	guint in_way = 0;
	guint missing = 0;
	guint wet = 0;
	gdouble trouble[2] = { 0.0, 0.0 };
	gdouble at[3];
	gdouble far_[3];
	guint i;

	if (!craft_rail_line_active(self))
		return NULL;
	pieces = craft_world_generator_line_pieces(self->generator, (gint)floor(pos[0]), (gint)floor(pos[2]), LINE_REACH);
	for (i = 0; i < pieces->len; i++)
	{
		const CraftLinePiece *p = &g_array_index(pieces, CraftLinePiece, i);
		gdouble d;

		if (!p->blocked || p->side || opened(rail, p->key))
			continue;
		craft_rail_geom_project(&p->geom, pos, &d);
		if (d < best_d)
		{
			best = p;
			best_d = d;
		}
	}
	if (best == NULL)
		return NULL;
	if (!look_at(self, &best->geom, &in_way, &missing, trouble, &wet, NULL))
		return g_strdup("The line ahead is blocked. Go and see by what: once the way is clear, track is laid by itself.");
	if (in_way == 0 && missing == 0)
		return g_strdup("The way ahead is clear: track is being laid.");
	/* where along it the trouble begins, from where the train stands: the
	 * piece is longer than that, and may be entered from either end */
	craft_rail_geom_at(&best->geom, trouble[0], at, NULL);
	craft_rail_geom_at(&best->geom, trouble[1], far_, NULL);
	return g_strdup_printf("The line is blocked %.0f blocks ahead. %s%s%s Then track is laid by itself.",
	                       MAX(MIN(hypot(at[0] - pos[0], at[2] - pos[2]), hypot(far_[0] - pos[0], far_[2] - pos[2])), 1.0),
	                       missing > 0 ? "Part of its bed is gone: fill the gap with solid blocks, three wide and level with the gravel." : "",
	                       (missing > 0 && in_way > 0) ? " " : "",
	                       in_way == 0 ? "" : (wet * 2 > in_way) ? "Water stands over it: it has to be drained or filled in."
	                       : "Dig away what stands on the bed, six blocks high and three wide.");
}

/**
 * craft_rail_line_blocked: (skip)
 * @self: the server
 * @rail: the railway (locked)
 * @pos: (nullable) (array fixed-size=3): where the asker stands
 *
 * Returns: (transfer full): what the nearest blocked track still needs, for
 *   `/track blocked`
 */
gchar *
craft_rail_line_blocked(
	CraftServer   *self,
	CraftRailway  *rail,
	const gdouble *pos
){
	g_autoptr(GArray) pieces = NULL;
	const CraftLinePiece *best = NULL;
	gdouble best_d = G_MAXDOUBLE;
	guint i;
	guint in_way = 0;
	guint missing = 0;

	if (!craft_rail_line_active(self) || pos == NULL)
		return g_strdup("only on an endless line, and only for a player");
	pieces = craft_world_generator_line_pieces(self->generator, (gint)floor(pos[0]), (gint)floor(pos[2]), LINE_REACH);
	for (i = 0; i < pieces->len; i++)
	{
		const CraftLinePiece *p = &g_array_index(pieces, CraftLinePiece, i);
		gdouble d;

		if (!p->blocked || opened(rail, p->key))
			continue;
		craft_rail_geom_project(&p->geom, pos, &d);
		if (d < best_d)
		{
			best = p;
			best_d = d;
		}
	}
	if (best == NULL)
		return g_strdup("nothing is blocked near here");
	if (!look_at(self, &best->geom, &in_way, &missing, NULL, NULL, NULL))
		return g_strdup_printf("blocked %.0f blocks from here: go nearer to see by what", best_d);
	return g_strdup_printf("the %s is blocked %.0f blocks from here: %u blocks in the way, %u of its bed missing",
	                       best->side ? "siding" : "line", best_d, in_way, missing);
}

/**
 * craft_rail_line_save: (skip)
 * @rail: the railway (locked)
 * @out: railways.yaml
 *
 * Writes which blocked pieces were cleared.
 */
void
craft_rail_line_save(
	CraftRailway *rail,
	GString      *out
){
	GHashTableIter iter;
	gpointer k;

	g_string_append(out, "opened:\n");
	if (rail->line_opened == NULL)
		return;
	g_hash_table_iter_init(&iter, rail->line_opened);
	while (g_hash_table_iter_next(&iter, &k, NULL))
		g_string_append_printf(out, "  - %" G_GINT64_FORMAT "\n", *(gint64 *)k);
}

/**
 * craft_rail_line_load: (skip)
 * @rail: the railway (locked), its track loaded
 * @opened: (nullable): railways.yaml's `opened`
 *
 * Reads them back; anything that is not a whole number is left out.
 */
void
craft_rail_line_load(
	CraftRailway *rail,
	YamlSequence *opened
){
	guint i;

	for (i = 0; opened != NULL && i < yaml_sequence_get_length(opened) && i < 1000000; i++)
	{
		YamlNode *n = yaml_sequence_get_element(opened, i);
		const gchar *t = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_scalar(n) : NULL;
		gint64 key;

		if (t == NULL || !g_ascii_string_to_signed(t, 10, 1, G_MAXINT64, &key, NULL))
			continue;
		if (rail->line_opened == NULL)
			rail->line_opened = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
		g_hash_table_add(rail->line_opened, key_dup(key));
	}
	count_laid(rail);
}
