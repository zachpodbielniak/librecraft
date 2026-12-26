/* craft-rail.c - railways (0.48): track geometry and rolling stock
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A railway is not made of blocks: it is a graph of pieces of track, each
 * a straight or a circular arc between two points, kept by the server and
 * drawn by the client (rails, sleepers and the ballast's top) over a bed
 * of ballast blocks.  Both sides build a piece from the same three things
 * (where it starts, its heading there, where it ends) with the functions
 * here, so they agree to the last digit on where every train is.
 *
 * Headings live in the x-z plane; a turn is positive from +x towards +z,
 * the same way a rotation of (x, z) by an angle a is
 * (x cos a - z sin a, x sin a + z cos a).
 *
 * data/rolling-stock.yaml holds the railway's rules (`railway:`) and every
 * locomotive and car (`stock:`); its order is the kind's number on the
 * wire, so it only grows at the end.
 */

#include "librecraft.h"

#include <math.h>
#include <string.h>
#include <yaml-glib.h>

#define MAX_STOCK  (64)
#define MAX_FUELS  (8)

/* ── geometry ────────────────────────────────────────────────────────── */

/* rot: (x, z) turned by a radians */
static void
rot(
	const gdouble *v,
	gdouble        a,
	gdouble       *out
){
	gdouble c = cos(a);
	gdouble s = sin(a);
	gdouble x = v[0] * c - v[1] * s;
	gdouble z = v[0] * s + v[1] * c;

	out[0] = x;
	out[1] = z;
}

/**
 * craft_rail_geom_make:
 * @pa: (array fixed-size=3): where the track starts
 * @ha: (array fixed-size=2) (nullable): its heading there (x, z), or
 *   %NULL for a straight towards @pb
 * @pb: (array fixed-size=3): where it ends
 * @out: (out caller-allocates): the piece
 *
 * Builds the piece of track leaving @pa along @ha and reaching @pb: a
 * straight when @pb lies on that heading, otherwise the one circular arc
 * that does (a quarter of a degree off still counts as straight).  The
 * end must lie ahead of the heading, at least half a block away.  Limits
 * (the tightest curve, the steepest grade) are the caller's.
 *
 * Returns: whether there is such a piece
 */
gboolean
craft_rail_geom_make(
	const gdouble *pa,
	const gdouble *ha,
	const gdouble *pb,
	CraftRailGeom *out
){
	gdouble d[2];
	gdouble h[2];
	gdouble dist;
	gdouble cross;
	gdouble dot;
	gdouble n;

	g_return_val_if_fail(pa != NULL && pb != NULL && out != NULL, FALSE);
	memset(out, 0, sizeof(*out));
	d[0] = pb[0] - pa[0];
	d[1] = pb[2] - pa[2];
	dist = sqrt(d[0] * d[0] + d[1] * d[1]);
	if (!isfinite(dist) || dist < 0.5 || !isfinite(pa[1]) || !isfinite(pb[1]))
		return FALSE;
	if (ha == NULL)
	{
		h[0] = d[0] / dist;
		h[1] = d[1] / dist;
	}
	else
	{
		n = sqrt(ha[0] * ha[0] + ha[1] * ha[1]);
		if (!isfinite(n) || n < 1e-9)
			return FALSE;
		h[0] = ha[0] / n;
		h[1] = ha[1] / n;
	}
	memcpy(out->pa, pa, sizeof(out->pa));
	memcpy(out->pb, pb, sizeof(out->pb));
	out->ha[0] = h[0];
	out->ha[1] = h[1];
	cross = h[0] * d[1] - h[1] * d[0];
	dot = h[0] * d[0] + h[1] * d[1];
	if (dot <= 0.0)
		return FALSE;

	/* 1. on the heading (within a quarter of a degree): a straight */
	if (fabs(cross) / dist < sin(0.25 * G_PI / 180.0))
	{
		out->arc = FALSE;
		out->length = dist;
		out->hb[0] = h[0];
		out->hb[1] = h[1];
		return TRUE;
	}

	/*
	 * 2. otherwise the arc tangent to the heading at pa through pb: its
	 * curvature is 2 cross / |d|^2 and it turns through twice the angle
	 * between the heading and the chord
	 */
	{
		gdouble k = 2.0 * cross / (dist * dist);
		gdouble nl[2] = { -h[1], h[0] };

		out->arc = TRUE;
		out->radius = 1.0 / fabs(k);
		out->turn = 2.0 * atan2(cross, dot);
		out->length = out->radius * fabs(out->turn);
		out->centre[0] = pa[0] + nl[0] / k;
		out->centre[1] = pa[2] + nl[1] / k;
		rot(h, out->turn, out->hb);
	}
	return TRUE;
}

/**
 * craft_rail_geom_at:
 * @geom: a piece of track
 * @s: blocks from its start (clamped to the piece)
 * @pos: (out caller-allocates) (array fixed-size=3) (nullable): the point
 *   on the centre line, at the rail head's height
 * @heading: (out caller-allocates) (array fixed-size=2) (nullable): the
 *   heading there, from start to end
 *
 * Where along a piece of track a point is.
 */
void
craft_rail_geom_at(
	const CraftRailGeom *geom,
	gdouble              s,
	gdouble             *pos,
	gdouble             *heading
){
	gdouble f;

	g_return_if_fail(geom != NULL);
	f = (geom->length > 0.0) ? CLAMP(s, 0.0, geom->length) / geom->length : 0.0;
	if (!geom->arc)
	{
		if (pos != NULL)
		{
			pos[0] = geom->pa[0] + (geom->pb[0] - geom->pa[0]) * f;
			pos[1] = geom->pa[1] + (geom->pb[1] - geom->pa[1]) * f;
			pos[2] = geom->pa[2] + (geom->pb[2] - geom->pa[2]) * f;
		}
		if (heading != NULL)
		{
			heading[0] = geom->ha[0];
			heading[1] = geom->ha[1];
		}
		return;
	}
	if (pos != NULL)
	{
		gdouble r[2] = { geom->pa[0] - geom->centre[0], geom->pa[2] - geom->centre[1] };
		gdouble q[2];

		rot(r, geom->turn * f, q);
		pos[0] = geom->centre[0] + q[0];
		pos[1] = geom->pa[1] + (geom->pb[1] - geom->pa[1]) * f;
		pos[2] = geom->centre[1] + q[1];
	}
	if (heading != NULL)
		rot(geom->ha, geom->turn * f, heading);
}

static gdouble
dist_at(
	const CraftRailGeom *geom,
	gdouble              s,
	const gdouble       *p
){
	gdouble q[3];

	craft_rail_geom_at(geom, s, q, NULL);
	return (q[0] - p[0]) * (q[0] - p[0]) + (q[1] - p[1]) * (q[1] - p[1]) + (q[2] - p[2]) * (q[2] - p[2]);
}

/**
 * craft_rail_geom_project:
 * @geom: a piece of track
 * @point: (array fixed-size=3): a point
 * @distance: (out) (optional): how far the point is from the track
 *
 * Finds the point of the track nearest @point: a coarse pass along the
 * piece, then a narrowing search around the best sample (the distance
 * along one piece has a single valley near the track).
 *
 * Returns: blocks along the piece from its start
 */
gdouble
craft_rail_geom_project(
	const CraftRailGeom *geom,
	const gdouble       *point,
	gdouble             *distance
){
	guint n;
	guint i;
	guint best = 0;
	gdouble best_d = G_MAXDOUBLE;
	gdouble lo;
	gdouble hi;
	gdouble step;

	g_return_val_if_fail(geom != NULL && point != NULL, 0.0);
	n = (guint)CLAMP(ceil(geom->length * 2.0), 4.0, 512.0);
	step = geom->length / n;
	for (i = 0; i <= n; i++)
	{
		gdouble d = dist_at(geom, i * step, point);

		if (d < best_d)
		{
			best_d = d;
			best = i;
		}
	}
	lo = MAX(0.0, (best - 1.0) * step);
	hi = MIN(geom->length, (best + 1.0) * step);
	for (i = 0; i < 40; i++)
	{
		gdouble m1 = lo + (hi - lo) / 3.0;
		gdouble m2 = hi - (hi - lo) / 3.0;

		if (dist_at(geom, m1, point) < dist_at(geom, m2, point))
			hi = m2;
		else
			lo = m1;
	}
	if (distance != NULL)
		*distance = sqrt(dist_at(geom, (lo + hi) * 0.5, point));
	return (lo + hi) * 0.5;
}

/**
 * craft_rail_geom_grade:
 * @geom: a piece of track
 *
 * Returns: the rise per block along it (negative going down)
 */
gdouble
craft_rail_geom_grade(
	const CraftRailGeom *geom
){
	g_return_val_if_fail(geom != NULL, 0.0);
	return (geom->length > 0.0) ? (geom->pb[1] - geom->pa[1]) / geom->length : 0.0;
}

/* ── the rolling stock table ─────────────────────────────────────────── */

struct _CraftRollingStockTable
{
	GPtrArray       *stock;    /* (element-type CraftRollingStock) owned */
	CraftRailLimits  limits;
};

static void
stock_free(
	gpointer data
){
	CraftRollingStock *s = data;

	g_free(s->name);
	g_free(s->label);
	g_free(s->model);
	g_strfreev(s->fuels);
	g_free(s->fuel_values);
	g_free(s->sound);
	g_free(s);
}

static gdouble
num(
	YamlMapping *m,
	const gchar *key,
	gdouble      fallback,
	gdouble      lo,
	gdouble      hi
){
	YamlNode *n = (m != NULL) ? yaml_mapping_get_member(m, key) : NULL;
	const gchar *text;
	gchar *end = NULL;
	gdouble v;

	if (n == NULL || yaml_node_get_node_type(n) != YAML_NODE_SCALAR)
		return fallback;
	text = yaml_node_get_scalar(n);
	if (text == NULL)
		return fallback;
	v = g_ascii_strtod(text, &end);
	if (end == text || !isfinite(v))
		return fallback;
	return CLAMP(v, lo, hi);
}

static gchar *
str(
	YamlMapping *m,
	const gchar *key
){
	YamlNode *n = yaml_mapping_get_member(m, key);

	if (n == NULL || yaml_node_get_node_type(n) != YAML_NODE_SCALAR || yaml_node_get_scalar(n) == NULL)
		return NULL;
	return g_strdup(yaml_node_get_scalar(n));
}

/* a name is 1 to 32 of a-z, 0-9 and _: it is an item's, and a file's */
static gboolean
valid_name(
	const gchar *name
){
	gsize i;
	gsize len = (name != NULL) ? strlen(name) : 0;

	if (len == 0 || len > 32)
		return FALSE;
	for (i = 0; i < len; i++)
		if (!g_ascii_islower(name[i]) && !g_ascii_isdigit(name[i]) && name[i] != '_')
			return FALSE;
	return TRUE;
}

/* fuels: `{item: value, ...}`, at most eight, every name a plain name */
static void
read_fuels(
	YamlMapping       *m,
	CraftRollingStock *s
){
	YamlMapping *f = yaml_mapping_get_mapping_member(m, "fuels");
	GPtrArray *names = g_ptr_array_new();
	GArray *values = g_array_new(FALSE, FALSE, sizeof(gdouble));
	guint i;

	for (i = 0; f != NULL && i < yaml_mapping_get_size(f) && names->len < MAX_FUELS; i++)
	{
		const gchar *key = yaml_mapping_get_key(f, i);
		YamlNode *v = yaml_mapping_get_value(f, i);
		const gchar *text = (v != NULL && yaml_node_get_node_type(v) == YAML_NODE_SCALAR) ? yaml_node_get_scalar(v) : NULL;
		gdouble value = (text != NULL) ? g_ascii_strtod(text, NULL) : 0.0;

		if (!valid_name(key) || !isfinite(value) || value <= 0.0)
			continue;
		value = MIN(value, 1000000.0);
		g_ptr_array_add(names, g_strdup(key));
		g_array_append_val(values, value);
	}
	g_ptr_array_add(names, NULL);
	s->fuels = (gchar **)g_ptr_array_free(names, FALSE);
	s->fuel_values = (gdouble *)g_array_free(values, FALSE);
}

static void
read_limits(
	YamlMapping     *m,
	CraftRailLimits *l
){
	l->gauge = num(m, "gauge", 1.5, 0.5, 3.0);
	l->min_radius = num(m, "min-radius", 12.0, 4.0, 200.0);
	l->max_grade = num(m, "max-grade", 0.04, 0.0, 0.25);
	l->max_length = num(m, "max-length", 64.0, 4.0, 128.0);
	l->clearance = num(m, "clearance", 5.0, 2.0, 8.0);
	l->curve_accel = num(m, "curve-accel", 6.0, 0.5, 40.0);
	l->derail = num(m, "derail", 1.5, 1.0, 10.0);
	l->rolling = num(m, "rolling", 0.002, 0.0, 0.1);
	l->brake = num(m, "brake", 1.2, 0.1, 10.0);
	l->emergency = num(m, "emergency", 2.0, 0.1, 20.0);
	l->coupler = num(m, "coupler", 0.6, 0.0, 3.0);
	l->mast_reach = num(m, "mast-reach", 24.0, 4.0, 64.0);
	l->track_per_block = num(m, "track-per-block", 1.0, 0.0, 16.0);
}

/**
 * craft_rolling_stock_table_add_dir:
 * @self: a table
 * @dir: (type filename): the directory rolling-stock.yaml is in
 * @rules: take the railway's rules from it too (the game's own file)
 * @error: return location for a #GError
 *
 * Adds a file's locomotives and cars after those there are (a mod's,
 * 0.81).  A missing file adds nothing; with an error nothing was added.
 *
 * Returns: whether the file was right, or not there
 */
gboolean
craft_rolling_stock_table_add_dir(
	CraftRollingStockTable  *self,
	const gchar             *dir,
	gboolean                 rules,
	GError                 **error
){
	g_autofree gchar *path = g_build_filename(dir, "rolling-stock.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlMapping *top;
	YamlSequence *list;
	guint before;
	guint i;

	g_return_val_if_fail(self != NULL && dir != NULL, FALSE);
	before = self->stock->len;
	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return TRUE;
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: %s", path, local->message);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	if (top == NULL)
		return TRUE;
	if (rules)
		read_limits(yaml_mapping_get_mapping_member(top, "railway"), &self->limits);
	list = yaml_mapping_get_sequence_member(top, "stock");
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list); i++)
	{
		YamlNode *n = yaml_sequence_get_element(list, i);
		YamlMapping *m = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(n) : NULL;
		g_autofree gchar *traction = NULL;
		CraftRollingStock *s;

		if (m == NULL)
			continue;
		if (self->stock->len >= MAX_STOCK)
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY, "%s: there are %d kinds of car already, and no room for more", path, MAX_STOCK);
			g_ptr_array_set_size(self->stock, before);
			return FALSE;
		}
		s = g_new0(CraftRollingStock, 1);
		s->name = str(m, "name");
		s->model = str(m, "model");
		if (!valid_name(s->name) || craft_rolling_stock_table_find(self, s->name) >= 0 ||
		    (s->model != NULL && (strstr(s->model, "/") != NULL || strstr(s->model, "..") != NULL)))
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY,
			            "%s: rolling stock %u has no name, a name that is not 1-32 of a-z, 0-9 and _, a name already used, "
			            "or a model that is not a plain file name", path, i);
			stock_free(s);
			g_ptr_array_set_size(self->stock, (gint)before);
			return FALSE;
		}
		s->label = str(m, "label");
		if (s->label == NULL)
			s->label = g_strdup(s->name);
		traction = str(m, "traction");
		s->traction = (g_strcmp0(traction, "steam") == 0) ? CRAFT_TRACTION_STEAM
		              : (g_strcmp0(traction, "fuel") == 0) ? CRAFT_TRACTION_FUEL
		              : (g_strcmp0(traction, "electric") == 0) ? CRAFT_TRACTION_ELECTRIC
		              : (g_strcmp0(traction, "battery") == 0) ? CRAFT_TRACTION_BATTERY
		              : (g_strcmp0(traction, "hand") == 0) ? CRAFT_TRACTION_HAND : CRAFT_TRACTION_NONE;
		read_fuels(m, s);
		s->length = num(m, "length", 12.0, 2.0, 30.0);
		s->width = num(m, "width", 3.0, 1.5, 5.0);
		s->height = num(m, "height", 4.0, 1.0, 6.0);
		s->mass = num(m, "mass", 20.0, 0.1, 500.0);
		s->power = (s->traction != CRAFT_TRACTION_NONE) ? num(m, "power", 500.0, 0.1, 20000.0) : 0.0;
		s->effort = (s->traction != CRAFT_TRACTION_NONE) ? num(m, "effort", 100.0, 0.1, 2000.0) : 0.0;
		s->max_speed = num(m, "max-speed", 20.0, 1.0, 40.0);
		s->burn = num(m, "burn", 0.0, 0.0, 1000.0);
		s->idle = num(m, "idle", 0.0, 0.0, 100.0);
		s->tank = num(m, "tank", 0.0, 0.0, 10000000.0);
		s->draw = num(m, "draw", 0.0, 0.0, 10000000.0);
		s->firebox = num(m, "firebox", 0.0, 0.0, 10000.0);
		s->cargo = (guint)num(m, "cargo", 0.0, 0.0, 54.0);
		s->fluid_tank = (guint)num(m, "fluid-tank", 0.0, 0.0, 1000000.0);
		s->seats = (guint)num(m, "seats", s->traction != CRAFT_TRACTION_NONE ? 1.0 : 0.0, 0.0, 8.0);
		s->cab = num(m, "cab", 0.35, -0.5, 0.5);
		s->flip = num(m, "flip", 0.0, 0.0, 1.0) > 0.5;
		{
			g_autofree gchar *room = str(m, "room");

			s->room = g_strcmp0(room, "true") == 0;
		}
		{
			g_autofree gchar *heated = str(m, "heated");

			s->heated = g_strcmp0(heated, "true") == 0;
		}
		{
			g_autofree gchar *paint = str(m, "paint");
			guint64 rgb = 0xffffff;

			/* "#rrggbb" */
			if (paint != NULL && paint[0] == '#' && strlen(paint) == 7)
				g_ascii_string_to_unsigned(paint + 1, 16, 0, 0xffffff, &rgb, NULL);
			s->paint = (guint32)rgb;
		}
		s->sound = str(m, "sound");
		if (s->sound != NULL && !valid_name(s->sound))
			g_clear_pointer(&s->sound, g_free);
		/* a locomotive is driven: it has a seat */
		if (s->traction != CRAFT_TRACTION_NONE && s->seats == 0)
			s->seats = 1;
		g_ptr_array_add(self->stock, s);
	}
	return TRUE;
}

/**
 * craft_rolling_stock_table_load:
 * @data_dir: (nullable): where rolling-stock.yaml is (%NULL: the game's
 *   data directory)
 * @error: return location for a #GError
 *
 * Reads the railway's rules and every locomotive and car.  A missing file
 * is an empty table (no trains); a malformed one, or a kind without a
 * plain unique name, is an error.  Every number is clamped to a sane
 * range.
 *
 * Returns: (transfer full) (nullable): the table
 */
CraftRollingStockTable *
craft_rolling_stock_table_load(
	const gchar  *data_dir,
	GError      **error
){
	CraftRollingStockTable *self = g_new0(CraftRollingStockTable, 1);

	self->stock = g_ptr_array_new_with_free_func(stock_free);
	read_limits(NULL, &self->limits);
	if (!craft_rolling_stock_table_add_dir(self, data_dir != NULL ? data_dir : craft_get_data_dir(), TRUE, error))
	{
		craft_rolling_stock_table_free(self);
		return NULL;
	}
	return self;
}

/**
 * craft_rolling_stock_table_free:
 * @self: (nullable): a table
 */
void
craft_rolling_stock_table_free(
	CraftRollingStockTable *self
){
	if (self == NULL)
		return;
	g_ptr_array_unref(self->stock);
	g_free(self);
}

/**
 * craft_rolling_stock_table_get_count:
 * @self: a table
 *
 * Returns: how many kinds it has
 */
guint
craft_rolling_stock_table_get_count(
	CraftRollingStockTable *self
){
	g_return_val_if_fail(self != NULL, 0);
	return self->stock->len;
}

/**
 * craft_rolling_stock_table_get:
 * @self: a table
 * @index: a kind's number
 *
 * Returns: (transfer none) (nullable): the kind, %NULL past the end
 */
const CraftRollingStock *
craft_rolling_stock_table_get(
	CraftRollingStockTable *self,
	guint                   index
){
	g_return_val_if_fail(self != NULL, NULL);
	return (index < self->stock->len) ? g_ptr_array_index(self->stock, index) : NULL;
}

/**
 * craft_rolling_stock_table_find:
 * @self: a table
 * @name: a kind's name
 *
 * Returns: its number, -1 when there is none
 */
gint
craft_rolling_stock_table_find(
	CraftRollingStockTable *self,
	const gchar            *name
){
	guint i;

	g_return_val_if_fail(self != NULL, -1);
	for (i = 0; name != NULL && i < self->stock->len; i++)
		if (g_strcmp0(((CraftRollingStock *)g_ptr_array_index(self->stock, i))->name, name) == 0)
			return (gint)i;
	return -1;
}

/**
 * craft_rolling_stock_table_get_limits:
 * @self: a table
 *
 * Returns: (transfer none): the railway's rules
 */
const CraftRailLimits *
craft_rolling_stock_table_get_limits(
	CraftRollingStockTable *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return &self->limits;
}

/**
 * craft_rolling_stock_fuel_value:
 * @stock: a kind
 * @item: an item's name
 *
 * Returns: what one @item is worth to it (mB a canister holds, seconds of
 *   full power a piece of coal gives), 0 when it does not burn it
 */
gdouble
craft_rolling_stock_fuel_value(
	const CraftRollingStock *stock,
	const gchar             *item
){
	guint i;

	g_return_val_if_fail(stock != NULL, 0.0);
	for (i = 0; item != NULL && stock->fuels != NULL && stock->fuels[i] != NULL; i++)
		if (g_strcmp0(stock->fuels[i], item) == 0)
			return stock->fuel_values[i];
	return 0.0;
}
