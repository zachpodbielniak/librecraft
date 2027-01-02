/* craft-train.c - railways (0.48): trains: setting them down, coupling,
 * running them (power, fuel, grades, curves, brakes, signals, buffers),
 * schedules, riders and drivers, saving
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A train is a consist of cars, front first, and a path: the pieces of
 * track it covers, front first, each with the direction forwards runs
 * along it, and how far into the first one its front is.  The whole
 * train moves as one: its speed is a number along the track, so it
 * needs no physics step of its own and keeps running where no player
 * is (the network is global).  Going backwards turns the path round,
 * moves the new front and turns it back.
 *
 * Each tick (the global tick, under the railway's lock):
 *   1. every locomotive pulls with its throttle share of the lesser of
 *      its tractive effort and its power over the speed, if its fuel,
 *      fire and water, overhead line or battery allow; what it pulls with
 *      burns fuel (and dirties the air, craft-pollution.c) or draws on the
 *      mast feeding it;
 *   2. rolling resistance, the grade and the brakes oppose it; the train
 *      protection brakes hard for a red signal, the end of the track or
 *      (running to a schedule) the station and the curves ahead;
 *   3. it moves; a car on a curve taken at the railway's derail factor
 *      times the curve's limit leaves the track (a tank car of crude
 *      spills it, craft-spills.c);
 *   4. two trains meeting: slowly they couple, harder they stop, very
 *      hard they derail.
 */

#include "craft-railway-private.h"
#include "craft-railway.h"

#include <math.h>
#include <string.h>

#define GRAVITY           (9.81)
#define COUPLE_SPEED      (3.0)    /* blocks/s: trains meeting slower couple */
#define CRASH_SPEED       (10.0)   /* blocks/s: faster they derail */
#define CHARGE_KW         (400.0)  /* a battery locomotive charges this fast */
#define TOWER_REACH       (8.0)
#define USE_REACH         (6.0)
#define FILL_MB           (1000.0)
#define CARGO_TONNE       (0.01)   /* tonnes an item weighs, roughly */
#define STOP_SHORT        (3.0)    /* blocks short of a red signal a train stops */
#define ROUTE_STATES      (20000u)
#define ALONE_SECONDS     (4.0)    /* nobody on it for so long: it brakes (0.128) */
#define STRUCK_SECONDS    (2u)     /* between two knocks a train gives the same player (0.128) */
#define OWNER_MAX_TRAINS  (32u)    /* trains one player may have standing at once */

/* ── cars and trains ─────────────────────────────────────────────────── */

void
craft_train_car_clear(
	TrainCar *car
){
	g_clear_object(&car->cargo);
	g_clear_pointer(&car->fluid, g_free);
	g_clear_pointer(&car->fuel_name, g_free);
}

static void
stop_free(
	gpointer data
){
	RailStop *s = data;

	g_free(s->station);
	g_free(s);
}

void
craft_train_free(
	gpointer data
){
	Train *t = data;
	guint i;

	for (i = 0; i < t->cars->len; i++)
		craft_train_car_clear(&g_array_index(t->cars, TrainCar, i));
	g_array_unref(t->cars);
	g_array_unref(t->path);
	if (t->stops != NULL)
		g_ptr_array_unref(t->stops);
	g_free(t->owner);
	g_free(t->status);
	g_free(t);
}

static Train *
train_new(
	CraftRailway *rail
){
	Train *t = g_new0(Train, 1);

	t->id = rail->next_train++;
	t->cars = g_array_new(FALSE, TRUE, sizeof(TrainCar));
	t->path = g_array_new(FALSE, FALSE, sizeof(PathStep));
	t->stops = g_ptr_array_new_with_free_func(stop_free);
	t->moving = 1;
	t->reverser = 1;
	return t;
}

static const CraftRollingStock *
stock_of(
	CraftRailway   *rail,
	const TrainCar *car
){
	return craft_rolling_stock_table_get(rail->stock, car->kind);
}

/* @rs as this very car is: with what it is fitted with (0.76) */
static const CraftRollingStock *
fitted(
	const CraftRollingStock *rs,
	const TrainCar          *car,
	CraftRollingStock       *out
){
	if (rs == NULL || car->fit == 0)
		return rs;
	craft_train_fitted(rs, car, out);
	return out;
}

static gdouble
seg_len(
	CraftRailway *rail,
	guint         seg
){
	RailSegment *s = craft_rail_segment(rail, seg);

	return (s != NULL) ? s->geom.length : 0.0;
}

gdouble
craft_train_length(
	CraftRailway *rail,
	Train        *t
){
	const CraftRailLimits *lim = craft_rolling_stock_table_get_limits(rail->stock);
	gdouble total = 0.0;
	guint i;

	for (i = 0; i < t->cars->len; i++)
	{
		const CraftRollingStock *rs = stock_of(rail, &g_array_index(t->cars, TrainCar, i));

		total += (rs != NULL) ? rs->length : 10.0;
	}
	return total + lim->coupler * (t->cars->len > 0 ? t->cars->len - 1 : 0);
}

/* blocks from the train's front to car @i's front */
static gdouble
car_offset(
	CraftRailway *rail,
	Train        *t,
	guint         index
){
	const CraftRailLimits *lim = craft_rolling_stock_table_get_limits(rail->stock);
	gdouble d = 0.0;
	guint i;

	for (i = 0; i < index && i < t->cars->len; i++)
	{
		const CraftRollingStock *rs = stock_of(rail, &g_array_index(t->cars, TrainCar, i));

		d += ((rs != NULL) ? rs->length : 10.0) + lim->coupler;
	}
	return d;
}

/* the path step and distance into it of the point @d blocks behind the front */
static guint
locate(
	CraftRailway *rail,
	Train        *t,
	gdouble       d,
	gdouble      *u
){
	guint i;

	if (t->path->len == 0)
	{
		*u = 0.0;
		return 0;
	}
	if (d <= t->front_u)
	{
		*u = t->front_u - d;
		return 0;
	}
	d -= t->front_u;
	for (i = 1; i < t->path->len; i++)
	{
		gdouble l = seg_len(rail, g_array_index(t->path, PathStep, i).seg);

		if (d <= l)
		{
			*u = l - d;
			return i;
		}
		d -= l;
	}
	*u = 0.0;
	return t->path->len - 1;
}

static void
point_behind(
	CraftRailway *rail,
	Train        *t,
	gdouble       d,
	gdouble      *pos,
	gdouble      *heading
){
	gdouble u;
	guint i = locate(rail, t, d, &u);

	if (t->path->len == 0)
	{
		memset(pos, 0, sizeof(gdouble) * 3);
		return;
	}
	craft_rail_point_at(rail, &g_array_index(t->path, PathStep, i), u, pos, heading);
}

/**
 * craft_train_car_pose: (skip)
 * @rail: the railway
 * @t: a train
 * @index: one of its cars
 * @pos: (out) (array fixed-size=3): its middle at the rail head
 * @yaw: (out): its heading in degrees (0: -z; the client's vehicles' way),
 *   the way the car faces
 *
 * Where a car is: between its two bogies, a seventh of its length in from
 * each end, so a car on a curve sits across it as a real one does.
 */
void
craft_train_car_pose(
	CraftRailway *rail,
	Train        *t,
	guint         index,
	gdouble      *pos,
	gdouble      *yaw
){
	TrainCar *car = &g_array_index(t->cars, TrainCar, index);
	const CraftRollingStock *rs = stock_of(rail, car);
	gdouble len = (rs != NULL) ? rs->length : 10.0;
	gdouble d = car_offset(rail, t, index);
	gdouble f[3];
	gdouble b[3];
	gdouble hx;
	gdouble hz;
	gdouble n;

	point_behind(rail, t, d + len / 7.0, f, NULL);
	point_behind(rail, t, d + len * 6.0 / 7.0, b, NULL);
	pos[0] = (f[0] + b[0]) * 0.5;
	pos[1] = (f[1] + b[1]) * 0.5;
	pos[2] = (f[2] + b[2]) * 0.5;
	hx = f[0] - b[0];
	hz = f[2] - b[2];
	n = sqrt(hx * hx + hz * hz);
	if (n < 1e-9)
	{
		gdouble h[2];

		point_behind(rail, t, d + len * 0.5, f, h);
		hx = h[0];
		hz = h[1];
	}
	*yaw = atan2(-hx, -hz) * 180.0 / G_PI + (car->flipped ? 180.0 : 0.0);
	*yaw = fmod(*yaw + 720.0, 360.0);
}

gboolean
craft_train_on_segment(
	Train *t,
	guint  seg
){
	guint i;

	for (i = 0; i < t->path->len; i++)
		if (g_array_index(t->path, PathStep, i).seg == seg)
			return TRUE;
	return FALSE;
}

/* ── the path ────────────────────────────────────────────────────────── */

/* the path covers the whole train, extended back along the track */
static gboolean
path_extend_back(
	CraftRailway *rail,
	Train        *t,
	gdouble       length
){
	gdouble covered;
	guint i;

	if (t->path->len == 0)
		return FALSE;
	covered = t->front_u;
	for (i = 1; i < t->path->len; i++)
		covered += seg_len(rail, g_array_index(t->path, PathStep, i).seg);
	while (covered < length - 1e-9 && t->path->len < 4096)
	{
		PathStep last = g_array_index(t->path, PathStep, t->path->len - 1);
		PathStep prev;

		if (!craft_rail_next(rail, last.seg, last.dir, FALSE, &prev))
			return FALSE;
		g_array_append_val(t->path, prev);
		covered += seg_len(rail, prev.seg);
	}
	return covered >= length - 1e-9;
}

/* drops the pieces behind the train's back */
static void
path_trim(
	CraftRailway *rail,
	Train        *t,
	gdouble       length
){
	gdouble covered = t->front_u;
	guint keep = 1;

	while (keep < t->path->len && covered < length - 1e-9)
	{
		covered += seg_len(rail, g_array_index(t->path, PathStep, keep).seg);
		keep++;
	}
	if (keep < t->path->len)
		g_array_set_size(t->path, keep);
}

/*
 * advance:
 *
 * Moves the front forwards by @d along the track, across nodes as the
 * points are set.  At the end of the track it stops at the buffer.
 * Returns how far it went.
 */
static gdouble
advance(
	CraftRailway *rail,
	Train        *t,
	gdouble       d,
	gboolean     *buffer
){
	gdouble l0;

	*buffer = FALSE;
	if (t->path->len == 0)
		return 0.0;
	t->front_u += d;
	l0 = seg_len(rail, g_array_index(t->path, PathStep, 0).seg);
	while (t->front_u > l0)
	{
		PathStep first = g_array_index(t->path, PathStep, 0);
		PathStep next;

		if (!craft_rail_next(rail, first.seg, first.dir, TRUE, &next))
		{
			gdouble short_by = t->front_u - l0;

			t->front_u = l0;
			*buffer = TRUE;
			path_trim(rail, t, craft_train_length(rail, t));
			return d - short_by;
		}
		t->front_u -= l0;
		g_array_prepend_val(t->path, next);
		l0 = seg_len(rail, next.seg);
	}
	path_trim(rail, t, craft_train_length(rail, t));
	return d;
}

/* turns the path round: the back becomes the front (the cars stay put) */
static gboolean
path_reverse(
	CraftRailway *rail,
	Train        *t
){
	gdouble length = craft_train_length(rail, t);
	gdouble u;
	guint j;
	guint i;
	g_autoptr(GArray) rev = NULL;

	if (!path_extend_back(rail, t, length))
		return FALSE;
	j = locate(rail, t, length, &u);
	rev = g_array_sized_new(FALSE, FALSE, sizeof(PathStep), j + 1);
	for (i = j + 1; i-- > 0;)
	{
		PathStep st = g_array_index(t->path, PathStep, i);

		st.dir = (gint8)-st.dir;
		g_array_append_val(rev, st);
	}
	t->front_u = seg_len(rail, g_array_index(t->path, PathStep, j).seg) - u;
	g_array_set_size(t->path, 0);
	g_array_append_vals(t->path, rev->data, rev->len);
	return TRUE;
}

/* moves the whole train @d blocks the way it is moving (+1 front first) */
static gdouble
move_train(
	CraftRailway *rail,
	Train        *t,
	gint8         way,
	gdouble       d,
	gboolean     *buffer
){
	gdouble went;

	if (way > 0)
		return advance(rail, t, d, buffer);
	if (!path_reverse(rail, t))
	{
		*buffer = TRUE;
		return 0.0;
	}
	went = advance(rail, t, d, buffer);
	path_reverse(rail, t);
	return went;
}

/* turns a whole train round: its cars in the other order, each the other way */
static void
train_reverse(
	CraftRailway *rail,
	Train        *t
){
	guint i;
	guint n = t->cars->len;

	path_reverse(rail, t);
	for (i = 0; i < n / 2; i++)
	{
		TrainCar a = g_array_index(t->cars, TrainCar, i);

		g_array_index(t->cars, TrainCar, i) = g_array_index(t->cars, TrainCar, n - 1 - i);
		g_array_index(t->cars, TrainCar, n - 1 - i) = a;
	}
	for (i = 0; i < n; i++)
		g_array_index(t->cars, TrainCar, i).flipped = !g_array_index(t->cars, TrainCar, i).flipped;
	t->reverser = (gint8)-t->reverser;
	t->moving = (gint8)-t->moving;
}

/* the stretch of each piece a train covers */
typedef struct
{
	guint   seg;
	gdouble lo;
	gdouble hi;
} Cover;

static void
covers(
	CraftRailway *rail,
	Train        *t,
	GArray       *out
){
	gdouble left = craft_train_length(rail, t);
	guint i;

	g_array_set_size(out, 0);
	for (i = 0; i < t->path->len && left > 1e-9; i++)
	{
		PathStep st = g_array_index(t->path, PathStep, i);
		gdouble l = seg_len(rail, st.seg);
		gdouble hi = (i == 0) ? t->front_u : l;
		gdouble lo = MAX(0.0, hi - left);
		Cover c;

		left -= hi - lo;
		c.seg = st.seg;
		c.lo = (st.dir > 0) ? lo : l - hi;
		c.hi = (st.dir > 0) ? hi : l - lo;
		g_array_append_val(out, c);
	}
}

/* the gap between two trains on shared track (negative: they overlap), G_MAXDOUBLE apart */
static gdouble
gap_between(
	CraftRailway *rail,
	Train        *a,
	Train        *b
){
	g_autoptr(GArray) ca = g_array_new(FALSE, FALSE, sizeof(Cover));
	g_autoptr(GArray) cb = g_array_new(FALSE, FALSE, sizeof(Cover));
	gdouble best = G_MAXDOUBLE;
	guint i;
	guint j;

	covers(rail, a, ca);
	covers(rail, b, cb);
	for (i = 0; i < ca->len; i++)
	{
		Cover *x = &g_array_index(ca, Cover, i);

		for (j = 0; j < cb->len; j++)
		{
			Cover *y = &g_array_index(cb, Cover, j);
			gdouble g;

			if (x->seg != y->seg)
				continue;
			g = MAX(y->lo - x->hi, x->lo - y->hi);
			best = MIN(best, g);
		}
	}
	/* across a node the covers do not share a piece: measure the ends */
	if (best == G_MAXDOUBLE)
	{
		gdouble ends[2][2][3];
		gdouble la = craft_train_length(rail, a);
		gdouble lb = craft_train_length(rail, b);
		guint p;
		guint q;

		point_behind(rail, a, 0.0, ends[0][0], NULL);
		point_behind(rail, a, la, ends[0][1], NULL);
		point_behind(rail, b, 0.0, ends[1][0], NULL);
		point_behind(rail, b, lb, ends[1][1], NULL);
		for (p = 0; p < 2; p++)
			for (q = 0; q < 2; q++)
			{
				gdouble dx = ends[0][p][0] - ends[1][q][0];
				gdouble dy = ends[0][p][1] - ends[1][q][1];
				gdouble dz = ends[0][p][2] - ends[1][q][2];

				if (fabs(dy) < 1.5)
					best = MIN(best, sqrt(dx * dx + dz * dz));
			}
	}
	return best;
}

/* Fix: CWE-862 -- trains of two owners stay apart: coupled, one of them had
 * both, and could take the other's cars off with all that was built in them */
/* whether some car of it is still as it was found (0.76) */
static gboolean
is_broken(
	Train *t
){
	guint i;

	for (i = 0; i < t->cars->len; i++)
		if (g_array_index(t->cars, TrainCar, i).broken != 0)
			return TRUE;
	return FALSE;
}

static gboolean
same_owner(
	Train *a,
	Train *b
){
	return a->owner == NULL || b->owner == NULL || g_ascii_strcasecmp(a->owner, b->owner) == 0;
}

/*
 * couple:
 *
 * Joins @b to @a where their ends meet, keeping @a (its number, its
 * schedule): the train coming behind is turned to match, and @a's path
 * is extended back over it.  @b is freed (its cars move into @a).
 */
static gboolean
couple(
	CraftRailway *rail,
	Train        *a,
	Train        *b
){
	gdouble ends[2][2][3];
	gdouble la = craft_train_length(rail, a);
	gdouble lb = craft_train_length(rail, b);
	gdouble best = G_MAXDOUBLE;
	guint ea = 0;
	guint eb = 0;
	guint p;
	guint q;
	Train *front;
	Train *back;

	if (a->cars->len + b->cars->len > RAIL_MAX_CARS || a->derailed || b->derailed || is_broken(a) || is_broken(b) || !same_owner(a, b))
		return FALSE;
	/* a train nobody owned is whoever's it is coupled to */
	if (a->owner == NULL)
		a->owner = g_strdup(b->owner);
	point_behind(rail, a, 0.0, ends[0][0], NULL);
	point_behind(rail, a, la, ends[0][1], NULL);
	point_behind(rail, b, 0.0, ends[1][0], NULL);
	point_behind(rail, b, lb, ends[1][1], NULL);
	for (p = 0; p < 2; p++)
		for (q = 0; q < 2; q++)
		{
			gdouble dx = ends[0][p][0] - ends[1][q][0];
			gdouble dz = ends[0][p][2] - ends[1][q][2];
			gdouble d = dx * dx + dz * dz;

			if (d < best)
			{
				best = d;
				ea = p;
				eb = q;
			}
		}
	/* b's touching end must be its front when it comes behind a's back,
	 * its back when it goes in front of a's front */
	if (ea == eb)
		train_reverse(rail, b);
	if (ea == 1)
	{
		front = a;
		back = b;
	}
	else
	{
		front = b;
		back = a;
	}
	/* the result keeps a's number: when b leads, a takes b's place in the front */
	if (front == b)
	{
		GArray *cars = b->cars;
		GArray *path = b->path;
		gdouble fu = b->front_u;

		g_array_append_vals(cars, a->cars->data, a->cars->len);
		g_array_set_size(a->cars, 0);
		b->cars = a->cars;
		b->path = a->path;
		a->cars = cars;
		a->path = path;
		a->front_u = fu;
		a->reverser = b->reverser;
		a->moving = b->moving;
	}
	else
	{
		g_array_append_vals(a->cars, back->cars->data, back->cars->len);
		g_array_set_size(back->cars, 0);
	}
	path_extend_back(rail, a, craft_train_length(rail, a));
	a->speed = 0.0;
	g_hash_table_remove(rail->trains, GUINT_TO_POINTER(b->id));
	return TRUE;
}

/* couples @t to any train it was set down against */
static Train *
couple_neighbours(
	CraftRailway *rail,
	Train        *t
){
	const CraftRailLimits *lim = craft_rolling_stock_table_get_limits(rail->stock);
	gboolean again = TRUE;

	while (again)
	{
		GHashTableIter iter;
		gpointer v;
		Train *other = NULL;

		again = FALSE;
		g_hash_table_iter_init(&iter, rail->trains);
		while (g_hash_table_iter_next(&iter, NULL, &v))
		{
			gdouble g;

			if (v == t || !same_owner(t, v))
				continue;
			g = gap_between(rail, t, v);
			if (g < lim->coupler + 1.0)
			{
				other = v;
				break;
			}
		}
		/* the older train keeps its number */
		if (other != NULL && other->id < t->id && couple(rail, other, t))
		{
			t = other;
			again = TRUE;
		}
		else if (other != NULL && couple(rail, t, other))
			again = TRUE;
	}
	return t;
}

/**
 * craft_train_place: (skip)
 * @self: the server
 * @rail: the railway (locked)
 * @kind: a rolling stock number
 * @seg: the piece of track
 * @s: blocks along it: the car's middle
 * @facing: +1 to face the way the piece runs, -1 the other way
 * @owner: (nullable): who set it down
 * @creative: full of fuel
 * @why: (out) (optional) (transfer full): why not
 *
 * Sets one car down on the track; against another train it couples.
 *
 * Returns: (transfer none) (nullable): the train it is now part of
 */
Train *
craft_train_place(
	CraftServer   *self,
	CraftRailway  *rail,
	guint16        kind,
	guint          seg,
	gdouble        s,
	gint8          facing,
	const gchar   *owner,
	gboolean       creative,
	gchar        **why
){
	const CraftRollingStock *rs = craft_rolling_stock_table_get(rail->stock, kind);
	RailSegment *sg = craft_rail_segment(rail, seg);
	Train *t;
	TrainCar car;
	PathStep st;
	gboolean buffer;
	GHashTableIter iter;
	gpointer v;

	if (rs == NULL || sg == NULL)
		return NULL;
	if (g_hash_table_size(rail->trains) >= RAIL_MAX_TRAINS)
	{
		if (why != NULL)
			*why = g_strdup("There are too many trains.");
		return NULL;
	}
	/* Fix: CWE-400 uncontrolled resource consumption — every automatic train runs a route search
	 * (up to ROUTE_STATES) each global tick, and creative players place cars for free: one player
	 * may not fill the whole RAIL_MAX_TRAINS table and stall the tick */
	if (owner != NULL)
	{
		guint mine = 0;

		g_hash_table_iter_init(&iter, rail->trains);
		while (g_hash_table_iter_next(&iter, NULL, &v))
			if (((Train *)v)->owner != NULL && g_ascii_strcasecmp(((Train *)v)->owner, owner) == 0)
				mine++;
		if (mine >= OWNER_MAX_TRAINS)
		{
			if (why != NULL)
				*why = g_strdup_printf("You already have %u trains: couple cars together or pick some up.", mine);
			return NULL;
		}
	}
	t = train_new(rail);
	t->owner = g_strdup(owner);
	memset(&car, 0, sizeof(car));
	car.kind = kind;
	if (rs->cargo > 0)
		car.cargo = craft_inventory_new(rs->cargo, self->items);
	if (creative)
	{
		car.fuel = (rs->traction == CRAFT_TRACTION_STEAM) ? rs->firebox : rs->tank;
		car.water = (rs->traction == CRAFT_TRACTION_STEAM) ? rs->tank : 0.0;
		if (rs->traction == CRAFT_TRACTION_FUEL && rs->fuels != NULL && rs->fuels[0] != NULL)
			car.fuel_name = g_strndup(rs->fuels[0], strlen(rs->fuels[0]) - (g_str_has_suffix(rs->fuels[0], "_canister") ? 9 : 0));
		if (rs->traction == CRAFT_TRACTION_STEAM && rs->fuels != NULL && rs->fuels[0] != NULL)
			car.fuel_name = g_strdup(rs->fuels[0]);
	}
	g_array_append_val(t->cars, car);

	/* its middle at s: the front half a car ahead, the path back over the rest */
	st.seg = seg;
	st.dir = (facing >= 0) ? 1 : -1;
	g_array_append_val(t->path, st);
	t->front_u = (st.dir > 0) ? s : sg->geom.length - s;
	advance(rail, t, rs->length * 0.5, &buffer);
	if (!path_extend_back(rail, t, rs->length))
	{
		if (why != NULL)
			*why = g_strdup("There is not enough track there.");
		craft_train_free(t);
		return NULL;
	}

	/* not into another train */
	g_hash_table_iter_init(&iter, rail->trains);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		if (gap_between(rail, t, v) < -0.5)
		{
			if (why != NULL)
				*why = g_strdup("There is a train there.");
			craft_train_free(t);
			return NULL;
		}
	}
	t->status = g_strdup("standing");
	g_hash_table_insert(rail->trains, GUINT_TO_POINTER(t->id), t);
	return couple_neighbours(rail, t);
}

/**
 * craft_railway_behind: (skip)
 * @self: the server
 * @t: a train (the railway locked)
 * @gap: blocks behind its back
 * @seg: (out): the piece of track there
 * @s: (out): blocks along it
 * @facing: (out): +1 when the train faces the way the piece runs
 *
 * Returns: whether there is track that far behind it
 */
gboolean
craft_railway_behind(
	CraftServer *self,
	Train       *t,
	gdouble      gap,
	guint       *seg,
	gdouble     *s,
	gint8       *facing
){
	CraftRailway *rail = self->railway;
	gdouble length = craft_train_length(rail, t);
	gdouble u;
	guint i;
	PathStep st;
	gdouble l;

	if (!path_extend_back(rail, t, length + gap))
		return FALSE;
	i = locate(rail, t, length + gap, &u);
	st = g_array_index(t->path, PathStep, i);
	l = seg_len(rail, st.seg);
	path_trim(rail, t, length);
	*seg = st.seg;
	*s = (st.dir > 0) ? u : l - u;
	*facing = st.dir;
	return TRUE;
}

/* ── schedules ───────────────────────────────────────────────────────── */

/**
 * craft_railway_set_schedule: (skip)
 * @self: the server
 * @id: a train
 * @stops: (array zero-terminated=1): its stops: "Name", "Name:30"
 *   (seconds), "Name:full" or "Name:empty"
 * @why: (out) (optional) (transfer full): why not
 *
 * Gives a train a schedule and starts it running to it.
 *
 * Returns: whether it could (every station must exist)
 */
gboolean
craft_railway_set_schedule(
	CraftServer        *self,
	guint               id,
	const gchar *const *stops,
	gchar             **why
){
	CraftRailway *rail = self->railway;
	Train *t;
	g_autoptr(GPtrArray) list = g_ptr_array_new_with_free_func(stop_free);
	guint i;
	gboolean ok = TRUE;

	g_rec_mutex_lock(&rail->lock);
	t = g_hash_table_lookup(rail->trains, GUINT_TO_POINTER(id));
	for (i = 0; t != NULL && stops[i] != NULL && ok; i++)
	{
		g_auto(GStrv) parts = g_strsplit(stops[i], ":", 2);
		RailStop *stop;
		const gchar *wait = (parts[0] != NULL) ? parts[1] : NULL;

		if (i >= RAIL_MAX_STOPS || parts[0] == NULL || craft_rail_station_named(rail, g_strstrip(parts[0])) == NULL)
		{
			if (why != NULL)
				*why = g_strdup_printf("No station called \"%s\" (or more than %u stops).", parts[0] != NULL ? parts[0] : "",
				                       RAIL_MAX_STOPS);
			ok = FALSE;
			break;
		}
		stop = g_new0(RailStop, 1);
		stop->station = g_strdup(craft_rail_station_named(rail, parts[0])->name);
		stop->wait = (wait == NULL) ? 10 : (g_strcmp0(wait, "full") == 0) ? RAIL_WAIT_FULL
		             : (g_strcmp0(wait, "empty") == 0) ? RAIL_WAIT_EMPTY : (gint)CLAMP(g_ascii_strtoll(wait, NULL, 10), 0, 3600);
		g_ptr_array_add(list, stop);
	}
	if (t == NULL)
	{
		if (why != NULL && *why == NULL)
			*why = g_strdup("No such train.");
		ok = FALSE;
	}
	if (ok && list->len == 0)
	{
		if (why != NULL)
			*why = g_strdup("A schedule needs a stop.");
		ok = FALSE;
	}
	if (ok)
	{
		g_ptr_array_unref(t->stops);
		t->stops = g_steal_pointer(&list);
		t->stop = 0;
		t->automatic = TRUE;
		t->at_station = 0;
		t->waited = 0.0;
	}
	g_rec_mutex_unlock(&rail->lock);
	return ok;
}

/* ── seeing ahead ────────────────────────────────────────────────────── */

/* where a train's leading end is: its front going forwards, its back reversed going backwards */
static gboolean
lead(
	CraftRailway *rail,
	Train        *t,
	PathStep     *st,
	gdouble      *u
){
	if (t->path->len == 0)
		return FALSE;
	if (t->moving > 0)
	{
		*st = g_array_index(t->path, PathStep, 0);
		*u = t->front_u;
		return TRUE;
	}
	{
		gdouble length = craft_train_length(rail, t);
		gdouble ub;
		guint i;

		if (!path_extend_back(rail, t, length))
			return FALSE;
		i = locate(rail, t, length, &ub);
		*st = g_array_index(t->path, PathStep, i);
		*u = seg_len(rail, st->seg) - ub;
		st->dir = (gint8)-st->dir;
		path_trim(rail, t, length);
		return TRUE;
	}
}

/*
 * route_to:
 *
 * The shortest way from @from (at @u along it) to the station: Dijkstra
 * over pieces taken in a direction, across every branch whatever the
 * points say.  Fills @route with the pieces after @from, in order.
 * Returns the distance, or a negative number when there is no way.
 */
typedef struct
{
	guint   key;    /* seg << 1 | forward */
	gdouble cost;   /* blocks to the end of this piece */
} RouteNode;

static gint
route_cmp(
	gconstpointer a,
	gconstpointer b,
	gpointer      data
){
	gdouble x = ((const RouteNode *)a)->cost;
	gdouble y = ((const RouteNode *)b)->cost;

	(void)data;
	return (x > y) - (x < y);
}

static gdouble
route_to(
	CraftRailway  *rail,
	const PathStep *from,
	gdouble        u,
	RailStation   *target,
	GArray        *route
){
	g_autoptr(GHashTable) best = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
	g_autoptr(GHashTable) prev = g_hash_table_new(g_direct_hash, g_direct_equal);
	GSequence *queue = g_sequence_new(g_free);
	gdouble found = -1.0;
	guint found_key = 0;
	guint visited = 0;
	guint start = (from->seg << 1) | (from->dir > 0 ? 1u : 0u);
	RouteNode *rn;

	g_array_set_size(route, 0);
	/* the station on the piece it is on, ahead of it */
	if (target->seg == from->seg)
	{
		gdouble l = seg_len(rail, from->seg);
		gdouble ut = (from->dir > 0) ? target->s : l - target->s;

		if (ut >= u - 0.5)
		{
			g_sequence_free(queue);
			return MAX(0.0, ut - u);
		}
	}
	rn = g_new0(RouteNode, 1);
	rn->key = start;
	rn->cost = seg_len(rail, from->seg) - u;
	g_hash_table_insert(best, GUINT_TO_POINTER(start), g_memdup2(&rn->cost, sizeof(gdouble)));
	g_sequence_insert_sorted(queue, rn, route_cmp, NULL);
	while (g_sequence_get_length(queue) > 0 && visited++ < ROUTE_STATES)
	{
		GSequenceIter *it = g_sequence_get_begin_iter(queue);
		RouteNode cur = *(RouteNode *)g_sequence_get(it);
		gdouble *known = g_hash_table_lookup(best, GUINT_TO_POINTER(cur.key));
		PathStep st = { cur.key >> 1, (cur.key & 1u) ? 1 : -1 };
		RailSegment *sg;
		RailNode *n;
		guint8 side;
		guint8 leave;
		guint8 i;

		g_sequence_remove(it);
		if (known != NULL && *known < cur.cost - 1e-9)
			continue;
		if (found >= 0.0 && cur.cost >= found)
			break;
		sg = craft_rail_segment(rail, st.seg);
		if (sg == NULL)
			continue;
		n = craft_rail_node(rail, sg->node[st.dir > 0 ? 1 : 0]);
		if (n == NULL)
			continue;
		side = sg->side[st.dir > 0 ? 1 : 0];
		leave = 1 - side;
		for (i = 0; i < n->n[leave]; i++)
		{
			RailEnd e = n->ends[leave][i];
			gint8 dir = (e.end == 0) ? 1 : -1;
			guint key = (e.seg << 1) | (dir > 0 ? 1u : 0u);
			gdouble l = seg_len(rail, e.seg);
			gdouble cost;
			gdouble *old;

			/* the station on this piece: the distance to it ends the search */
			if (e.seg == target->seg)
			{
				gdouble ut = (dir > 0) ? target->s : l - target->s;

				if (found < 0.0 || cur.cost + ut < found)
				{
					found = cur.cost + ut;
					found_key = key;
					g_hash_table_replace(prev, GUINT_TO_POINTER(key), GUINT_TO_POINTER(cur.key));
				}
				continue;
			}
			cost = cur.cost + l;
			old = g_hash_table_lookup(best, GUINT_TO_POINTER(key));
			if (old != NULL && *old <= cost)
				continue;
			g_hash_table_replace(best, GUINT_TO_POINTER(key), g_memdup2(&cost, sizeof(gdouble)));
			g_hash_table_replace(prev, GUINT_TO_POINTER(key), GUINT_TO_POINTER(cur.key));
			rn = g_new0(RouteNode, 1);
			rn->key = key;
			rn->cost = cost;
			g_sequence_insert_sorted(queue, rn, route_cmp, NULL);
		}
	}
	g_sequence_free(queue);
	if (found < 0.0)
		return -1.0;
	/* back from the station's piece to the start */
	{
		guint k = found_key;
		guint guard = 0;

		while (k != start && guard++ < ROUTE_STATES)
		{
			PathStep st = { k >> 1, (k & 1u) ? 1 : -1 };

			g_array_prepend_val(route, st);
			k = GPOINTER_TO_UINT(g_hash_table_lookup(prev, GUINT_TO_POINTER(k)));
			if (k == 0)
				break;
		}
	}
	return found;
}

/* sets the points along a route for it (not under another train); FALSE when some are held */
static gboolean
set_route_points(
	CraftRailway   *rail,
	Train          *t,
	const PathStep *from,
	GArray         *route,
	gdouble        *held_at
){
	PathStep cur = *from;
	gdouble dist = 0.0;
	guint i;

	for (i = 0; i < route->len; i++)
	{
		PathStep next = g_array_index(route, PathStep, i);
		guint8 side;
		guint node = craft_rail_exit_node(rail, &cur, &side);
		RailNode *n = craft_rail_node(rail, node);
		guint8 leave = 1 - side;
		guint8 k;

		dist += (i == 0) ? 0.0 : seg_len(rail, cur.seg);
		if (n != NULL && n->n[leave] == 2)
		{
			for (k = 0; k < 2; k++)
			{
				if (n->ends[leave][k].seg != next.seg)
					continue;
				if (n->points[leave] != k)
				{
					/* points held by another train: wait short of them */
					GHashTableIter iter;
					gpointer v;
					gboolean locked = FALSE;

					g_hash_table_iter_init(&iter, rail->trains);
					while (g_hash_table_iter_next(&iter, NULL, &v))
						if (v != t && (craft_train_on_segment(v, n->ends[leave][0].seg) || craft_train_on_segment(v, n->ends[leave][1].seg)))
							locked = TRUE;
					if (locked)
					{
						*held_at = dist;
						return FALSE;
					}
					n->points[leave] = k;
				}
			}
		}
		cur = next;
		if (dist > 400.0)
			break;
	}
	return TRUE;
}

/*
 * look_ahead:
 *
 * Walks the track ahead of the leading end as the points are set, up to
 * @horizon blocks, and returns the distance it must stop within: a red
 * signal (less a few blocks), the end of the track.  @curve gets the
 * lowest speed the curves ahead allow given the distance to brake.
 */
static gdouble
look_ahead(
	CraftRailway *rail,
	Train        *t,
	gdouble       horizon,
	gdouble       brake,
	gdouble      *curve
){
	const CraftRailLimits *lim = craft_rolling_stock_table_get_limits(rail->stock);
	PathStep st;
	gdouble u;
	gdouble dist;
	guint guard = 0;

	*curve = G_MAXDOUBLE;
	t->at_signal = FALSE;
	if (!lead(rail, t, &st, &u))
		return 0.0;
	dist = seg_len(rail, st.seg) - u;
	while (dist < horizon && guard++ < 256)
	{
		guint8 side;
		RailNode *n = craft_rail_node(rail, craft_rail_exit_node(rail, &st, &side));
		PathStep next;
		RailSegment *sg;

		if (n != NULL && n->signal[1 - side] != 0 && n->aspect[1 - side] == 0)
		{
			t->at_signal = TRUE;
			return MAX(0.0, dist - STOP_SHORT);
		}
		if (!craft_rail_next(rail, st.seg, st.dir, TRUE, &next))
			return MAX(0.0, dist - 0.5);
		sg = craft_rail_segment(rail, next.seg);
		if (sg != NULL && sg->geom.arc)
		{
			gdouble vc = sqrt(lim->curve_accel * sg->geom.radius);

			*curve = MIN(*curve, sqrt(vc * vc + 2.0 * brake * dist));
		}
		st = next;
		dist += seg_len(rail, st.seg);
	}
	return G_MAXDOUBLE;
}

/* ── running ─────────────────────────────────────────────────────────── */

static gboolean
cargo_full(
	CraftRailway *rail,
	Train        *t,
	gboolean      empty
){
	guint i;
	gboolean any = FALSE;

	for (i = 0; i < t->cars->len; i++)
	{
		TrainCar *car = &g_array_index(t->cars, TrainCar, i);
		const CraftRollingStock *rs = stock_of(rail, car);
		guint k;

		if (rs == NULL)
			continue;
		if (rs->fluid_tank > 0)
		{
			any = TRUE;
			if (empty ? car->fluid_mb > 0.5 : car->fluid_mb < rs->fluid_tank - 0.5)
				return FALSE;
		}
		for (k = 0; car->cargo != NULL && k < craft_inventory_get_size(car->cargo); k++)
		{
			const CraftItemStack *st = craft_inventory_get(car->cargo, k);

			any = TRUE;
			if (empty ? !craft_item_stack_is_empty(st) : craft_item_stack_is_empty(st))
				return FALSE;
		}
	}
	return any;
}

static void
set_status(
	Train       *t,
	const gchar *format,
	...
) G_GNUC_PRINTF(2, 3);

static void
set_status(
	Train       *t,
	const gchar *format,
	...
){
	va_list args;

	g_free(t->status);
	va_start(args, format);
	t->status = g_strdup_vprintf(format, args);
	va_end(args);
}

/*
 * drive_schedule:
 *
 * The automatic driver: stands at a station until its stop's condition is
 * met, then routes to the next stop (backwards when only that way leads
 * there), throws the points ahead and runs at what lets it stop there.
 * Returns the distance to stop within (G_MAXDOUBLE: none).
 */
static gdouble
drive_schedule(
	CraftRailway *rail,
	Train        *t,
	gdouble       dt
){
	RailStop *stop;
	RailStation *st;
	PathStep from;
	gdouble u;
	gdouble dist;
	gdouble held = G_MAXDOUBLE;
	g_autoptr(GArray) route = g_array_new(FALSE, FALSE, sizeof(PathStep));

	if (t->stops == NULL || t->stops->len == 0)
	{
		t->automatic = FALSE;
		return G_MAXDOUBLE;
	}
	stop = g_ptr_array_index(t->stops, t->stop % t->stops->len);
	st = craft_rail_station_named(rail, stop->station);

	/* 1. standing at a station: wait, then on to the next stop */
	if (t->at_station != 0)
	{
		gboolean done;

		t->waited += dt;
		t->throttle = 0.0;
		t->brake = 1.0;
		done = (stop->wait == RAIL_WAIT_FULL) ? (cargo_full(rail, t, FALSE) || t->waited > 600.0)
		       : (stop->wait == RAIL_WAIT_EMPTY) ? (cargo_full(rail, t, TRUE) || t->waited > 600.0)
		       : (t->waited >= stop->wait);
		set_status(t, "at %s (%s)", stop->station, stop->wait == RAIL_WAIT_FULL ? "loading" : stop->wait == RAIL_WAIT_EMPTY ? "unloading" : "waiting");
		if (!done)
			return 0.0;
		t->at_station = 0;
		t->waited = 0.0;
		t->stop = (t->stop + 1) % t->stops->len;
		stop = g_ptr_array_index(t->stops, t->stop);
		st = craft_rail_station_named(rail, stop->station);
	}
	if (st == NULL || st->seg == 0)
	{
		set_status(t, "no station \"%s\" on the track", stop->station);
		t->throttle = 0.0;
		t->brake = 1.0;
		return 0.0;
	}

	/* 2. the way there, this way round or (standing) the other */
	if (!lead(rail, t, &from, &u))
		return 0.0;
	dist = route_to(rail, &from, u, st, route);
	if (dist < 0.0 && t->speed < 0.05)
	{
		t->moving = (gint8)-t->moving;
		t->reverser = t->moving;
		if (lead(rail, t, &from, &u))
			dist = route_to(rail, &from, u, st, route);
		if (dist < 0.0)
		{
			t->moving = (gint8)-t->moving;
			t->reverser = t->moving;
		}
	}
	if (dist < 0.0)
	{
		set_status(t, "no way to %s", stop->station);
		t->throttle = 0.0;
		t->brake = 1.0;
		return 0.0;
	}
	t->to_go = dist;
	set_route_points(rail, t, &from, route, &held);

	/* 3. arrived */
	if (dist < 1.0 && t->speed < 0.6)
	{
		t->at_station = st->key;
		t->speed = 0.0;
		t->waited = 0.0;
		set_status(t, "at %s", stop->station);
		return 0.0;
	}
	set_status(t, "to %s, %.0f blocks", stop->station, dist);
	t->reverser = t->moving;
	return MIN(dist, held);
}

/* the overhead line or the fire: what one locomotive may give (0..1) */
static gdouble
supply(
	CraftServer       *self,
	CraftRailway      *rail,
	Train             *t,
	guint              index,
	const gdouble     *pos,
	gdouble            throttle
){
	TrainCar *car = &g_array_index(t->cars, TrainCar, index);
	const CraftRollingStock *rs = stock_of(rail, car);

	(void)self;
	/* the horde got to it (0.76) */
	if (car->hurt >= 100.0)
		return 0.0;
	switch (rs->traction)
	{
	case CRAFT_TRACTION_STEAM:
		return (car->fuel > 0.0 && car->water > 0.0) ? 1.0 : 0.0;
	case CRAFT_TRACTION_FUEL:
		return (car->fuel > 0.0) ? 1.0 : 0.0;
	case CRAFT_TRACTION_BATTERY:
		return (car->fuel > 0.0) ? 1.0 : 0.0;
	case CRAFT_TRACTION_HAND:
		/* somebody at the pump */
		return (car->riders[0] != 0) ? 1.0 : 0.0;
	case CRAFT_TRACTION_ELECTRIC:
		{
			RailMast *m = craft_rail_mast_for(rail, pos);

			if (m == NULL || rail->ticks > m->settled + 40)
				return 0.0;
			m->want += throttle * rs->draw;
			return m->ratio;
		}
	case CRAFT_TRACTION_NONE:
	default:
		return 0.0;
	}
}

/* burns what a locomotive used this tick, and dirties the air with it */
static void
burn(
	CraftServer   *self,
	CraftRailway  *rail,
	Train         *t,
	guint          index,
	const gdouble *pos,
	gdouble        used_kw,
	gdouble        dt
){
	TrainCar *car = &g_array_index(t->cars, TrainCar, index);
	const CraftRollingStock *base = stock_of(rail, car);
	CraftRollingStock fit;
	const CraftRollingStock *rs = fitted(base, car, &fit);
	gdouble share;

	if (rs == NULL)
		return;
	share = (rs->power > 0.0) ? used_kw / rs->power : 0.0;

	switch (rs->traction)
	{
	case CRAFT_TRACTION_STEAM:
		{
			gdouble fire = share * dt;
			gdouble value = craft_rolling_stock_fuel_value(rs, car->fuel_name);
			gdouble before = car->fuel;

			/* the fire banked down while parked; it burns a little while worked */
			car->fuel = MAX(0.0, car->fuel - fire - ((t->speed > 0.05 || t->throttle > 0.0 || t->automatic) ? 0.02 * dt : 0.0));
			car->water = MAX(0.0, car->water - rs->burn * share * dt);
			/* a whole piece burnt: its smoke */
			if (value > 0.0 && floor(before / value) != floor(car->fuel / value))
				craft_pollution_emit_item(self, NULL, (gint)floor(pos[0]), (gint)floor(pos[1]) + 4, (gint)floor(pos[2]),
				                          car->fuel_name, 1, t->owner);
			break;
		}
	case CRAFT_TRACTION_FUEL:
		{
			/* the engine idles while the train is worked (moving, the throttle
			 * open or running to a schedule); a parked train is shut down */
			gboolean running = t->speed > 0.05 || t->throttle > 0.0 || t->automatic;
			gdouble mb = (rs->burn * share + (running ? rs->idle : 0.0)) * dt;

			mb = MIN(mb, car->fuel);
			car->fuel -= mb;
			if (mb > 0.0 && car->fuel_name != NULL)
				craft_pollution_emit_fuel(self, NULL, (gint)floor(pos[0]), (gint)floor(pos[1]) + 4, (gint)floor(pos[2]),
				                          car->fuel_name, mb, t->owner);
			break;
		}
	case CRAFT_TRACTION_BATTERY:
		car->fuel = MAX(0.0, car->fuel - used_kw * dt);
		break;
	case CRAFT_TRACTION_HAND:    /* it costs whoever pumps: ride_along() */
	case CRAFT_TRACTION_ELECTRIC:
	case CRAFT_TRACTION_NONE:
	default:
		break;
	}
}

static gdouble
train_mass(
	CraftRailway *rail,
	Train        *t
){
	gdouble m = 0.0;
	guint i;

	for (i = 0; i < t->cars->len; i++)
	{
		TrainCar *car = &g_array_index(t->cars, TrainCar, i);
		const CraftRollingStock *base = stock_of(rail, car);
		CraftRollingStock fit;
		const CraftRollingStock *rs = fitted(base, car, &fit);
		guint k;

		m += (rs != NULL) ? rs->mass : 20.0;
		m += car->fluid_mb / 1000.0;
		for (k = 0; car->cargo != NULL && k < craft_inventory_get_size(car->cargo); k++)
			m += craft_inventory_get(car->cargo, k)->count * CARGO_TONNE;
	}
	return MAX(m, 1.0);
}

/* a derailed train: stopped, its riders thrown, its tank cars of crude spilt */
static void
derail(
	CraftServer  *self,
	CraftRailway *rail,
	Train        *t
){
	guint i;

	t->derailed = TRUE;
	t->speed = 0.0;
	t->throttle = 0.0;
	t->automatic = FALSE;
	set_status(t, "derailed");
	for (i = 0; i < t->cars->len; i++)
	{
		TrainCar *car = &g_array_index(t->cars, TrainCar, i);
		gdouble pos[3];
		gdouble yaw;

		if (car->fluid == NULL || car->fluid_mb < 1.0 || !(g_strcmp0(car->fluid, "crude_oil") == 0 || g_str_has_suffix(car->fluid, "_crude")))
			continue;
		craft_train_car_pose(rail, t, i, pos, &yaw);
		craft_spills_queue(self, (gint)floor(pos[0]), (gint)floor(pos[1]), (gint)floor(pos[2]), (guint)MIN(car->fluid_mb, 64000.0));
		car->fluid_mb = 0.0;
		g_clear_pointer(&car->fluid, g_free);
	}
}

/* any car past its curve's derail speed */
static gboolean
too_fast_for_curves(
	CraftRailway *rail,
	Train        *t
){
	const CraftRailLimits *lim = craft_rolling_stock_table_get_limits(rail->stock);
	guint i;

	for (i = 0; i < t->path->len; i++)
	{
		RailSegment *sg = craft_rail_segment(rail, g_array_index(t->path, PathStep, i).seg);

		if (sg != NULL && sg->geom.arc && t->speed > lim->derail * sqrt(lim->curve_accel * sg->geom.radius))
			return TRUE;
	}
	return FALSE;
}

/* the grade under the train's middle, along the way it moves */
static gdouble
grade_along(
	CraftRailway *rail,
	Train        *t
){
	gdouble u;
	guint i = locate(rail, t, craft_train_length(rail, t) * 0.5, &u);
	PathStep st;
	RailSegment *sg;

	if (t->path->len == 0)
		return 0.0;
	st = g_array_index(t->path, PathStep, i);
	sg = craft_rail_segment(rail, st.seg);
	return (sg != NULL) ? craft_rail_geom_grade(&sg->geom) * st.dir * t->moving : 0.0;
}

/* one tick of one train: forces, speed, the move; returns how far it went */
static void
step_train(
	CraftServer  *self,
	CraftRailway *rail,
	Train        *t,
	gdouble       dt
){
	const CraftRailLimits *lim = craft_rolling_stock_table_get_limits(rail->stock);
	gdouble mass = train_mass(rail, t);
	gdouble pull = 0.0;
	gdouble vmax = G_MAXDOUBLE;
	gdouble limit = G_MAXDOUBLE;
	gdouble curve = G_MAXDOUBLE;
	gdouble resist;
	gdouble brake;
	gdouble grade;
	gdouble a;
	gdouble v;
	gboolean buffer = FALSE;
	gdouble power_seen = -1.0;
	guint i;

	if (t->derailed || is_broken(t) || t->cars->len == 0 || t->path->len == 0)
		return;

	/* (0.128) nobody in the cab, a seat or a room of it for a while, no schedule
	 * and no command: it stops, however it was left (who drove it died, or
	 * jumped out of a car behind) */
	t->alone += dt;
	if (!t->automatic && !t->ordered && t->alone > ALONE_SECONDS && (t->throttle > 0.0 || t->speed > 0.0))
	{
		t->throttle = 0.0;
		t->brake = 1.0;
	}

	/* 0. standing still, the train may set off either way */
	if (t->speed < 1e-6 && t->reverser != t->moving)
		t->moving = t->reverser;

	/* 1. the schedule and the train protection: the distance to stop within */
	if (t->automatic)
		limit = drive_schedule(rail, t, dt);
	limit = MIN(limit, look_ahead(rail, t, t->speed * t->speed / (2.0 * lim->emergency) + 40.0, lim->brake, &curve));
	t->held = (limit < G_MAXDOUBLE && t->speed > sqrt(2.0 * lim->emergency * MAX(0.0, limit)) - 0.05);
	if (t->automatic)
	{
		gdouble target = MIN(curve, sqrt(2.0 * lim->brake * MAX(0.0, limit - 0.5)));

		for (i = 0; i < t->cars->len; i++)
		{
			TrainCar *car = &g_array_index(t->cars, TrainCar, i);
			CraftRollingStock fit;
			const CraftRollingStock *rs = fitted(stock_of(rail, car), car, &fit);

			if (rs != NULL)
				target = MIN(target, rs->max_speed);
		}
		t->throttle = (t->speed < target - 0.3) ? 1.0 : (t->speed < target) ? 0.3 : 0.0;
		t->brake = (t->speed > target + 0.3) ? 1.0 : 0.0;
	}

	/* 2. what the locomotives pull with, and what it costs them */
	for (i = 0; i < t->cars->len; i++)
	{
		TrainCar *car = &g_array_index(t->cars, TrainCar, i);
		const CraftRollingStock *base = stock_of(rail, car);
		CraftRollingStock fit;
		const CraftRollingStock *rs = fitted(base, car, &fit);
		gdouble pos[3];
		gdouble yaw;
		gdouble share;
		gdouble f;
		gdouble used;

		if (rs == NULL)
			continue;
		vmax = MIN(vmax, rs->max_speed);
		if (rs->traction == CRAFT_TRACTION_NONE)
			continue;
		craft_train_car_pose(rail, t, i, pos, &yaw);
		/* a battery locomotive under a live line charges */
		if (rs->traction == CRAFT_TRACTION_BATTERY && car->fuel < rs->tank)
		{
			RailMast *m = craft_rail_mast_for(rail, pos);

			if (m != NULL && rail->ticks <= m->settled + 40)
			{
				gdouble kw = MIN(CHARGE_KW, (rs->tank - car->fuel) / dt);

				m->want += rs->draw * (kw / CHARGE_KW);
				car->fuel = MIN(rs->tank, car->fuel + kw * m->ratio * dt);
			}
		}
		/* a steam engine standing by a water tower takes on water */
		if (rs->traction == CRAFT_TRACTION_STEAM && t->speed < 0.1 && car->water < rs->tank)
		{
			GHashTableIter iter;
			gpointer k;

			g_hash_table_iter_init(&iter, rail->towers);
			while (g_hash_table_iter_next(&iter, &k, NULL))
			{
				gint p[3];

				craft_block_key_to_pos(*(gint64 *)k, &p[0], &p[1], &p[2]);
				if (fabs(p[0] + 0.5 - pos[0]) <= TOWER_REACH && fabs(p[2] + 0.5 - pos[2]) <= TOWER_REACH &&
				    fabs(p[1] - pos[1]) <= 8.0)
				{
					car->water = rs->tank;
					break;
				}
			}
		}
		share = supply(self, rail, t, i, pos, t->throttle);
		if (rs->traction == CRAFT_TRACTION_ELECTRIC || rs->traction == CRAFT_TRACTION_BATTERY)
			power_seen = (rs->traction == CRAFT_TRACTION_ELECTRIC) ? share : car->fuel / MAX(rs->tank, 1.0);
		f = (t->speed < rs->max_speed) ? t->throttle * share * MIN(rs->effort, rs->power / MAX(t->speed, 0.5)) : 0.0;
		used = f * t->speed;
		if (t->throttle > 0.0 && share > 0.0)
			used = MAX(used, t->throttle * share * rs->power * 0.05);
		/* the reverser against the way it moves: the engine brakes it */
		pull += (t->reverser == t->moving) ? f : -f;
		burn(self, rail, t, i, pos, used, dt);
	}
	t->power = power_seen;

	/* 3. what opposes it: rolling, the grade, the brakes (harder when protection holds it) */
	grade = grade_along(rail, t);
	resist = mass * GRAVITY * lim->rolling + 0.0004 * mass * t->speed * t->speed;
	brake = mass * lim->brake * CLAMP(t->brake, 0.0, 1.0) + (t->held ? mass * lim->emergency : 0.0);
	if (t->held)
		pull = MIN(pull, 0.0);
	v = t->speed;
	if (v < 1e-6)
	{
		gdouble drive = pull - mass * GRAVITY * grade;

		/* at rest it moves only if pulled (or pushed downhill) past what holds it */
		if (fabs(drive) <= resist + brake)
			a = 0.0;
		else if (drive > 0.0)
			a = (drive - resist - brake) / mass;
		else
		{
			/* rolling back down the grade */
			t->moving = (gint8)-t->moving;
			a = (-drive - resist - brake) / mass;
		}
	}
	else
		a = (pull - mass * GRAVITY * grade - resist - brake) / mass;
	v += a * dt;
	if (v < 0.0)
		v = 0.0;
	if (vmax < G_MAXDOUBLE && v > vmax * 1.5)
		v = vmax * 1.5;
	t->speed = v;

	/* 4. the move */
	if (v > 0.0)
	{
		gdouble went = move_train(rail, t, t->moving, v * dt, &buffer);

		if (buffer)
		{
			if (t->speed > CRASH_SPEED)
				derail(self, rail, t);
			t->speed = 0.0;
			(void)went;
		}
	}
	if (t->speed > 0.0 && too_fast_for_curves(rail, t))
		derail(self, rail, t);
	/* (0.97) stopped where the track ends: those aboard are told what is wrong
	 * with it, once; it was "a red signal", and nobody knew what to do */
	if (t->speed > 2.0)
		t->end_told = FALSE;
	else if (t->held && !t->at_signal && t->speed < 0.05 && !t->end_told)
	{
		GHashTableIter iter;
		gpointer k;

		/* (nobody aboard yet: whoever gets in is told) */
		g_hash_table_iter_init(&iter, self->sessions);
		while (g_hash_table_iter_next(&iter, NULL, &k))
		{
			CraftSession *s = k;
			g_autofree gchar *text = (s->train == t->id) ? craft_rail_line_advice(self, rail, s->pos) : NULL;

			if (text != NULL)
				craft_rail_tell(s, "%s", text);
			t->end_told |= s->train == t->id;
		}
	}
	if (!t->automatic && !t->derailed)
	{
		if (t->held)
			set_status(t, "%s", t->at_signal ? "held at a red signal" : "the track ends ahead");
		else if (t->speed > 0.05)
			set_status(t, "%.0f blocks/s", t->speed);
		else
			set_status(t, "%s", "standing");
	}
}

/* (0.97) whoever is aboard hears that it held: the moment one has worked for
 * went by without a word */
static void
tell_coupled(
	CraftServer *self,
	const Train *t,
	guint        gone
){
	GHashTableIter iter;
	gpointer k;

	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &k))
	{
		CraftSession *s = k;

		if (s->train != 0 && (s->train == t->id || s->train == gone))
			craft_rail_tell(s, "Coupled: the train is %u cars long now.", t->cars->len);
	}
}

/* trains that ran into each other: couple, stop, or derail */
static void
meetings(
	CraftServer  *self,
	CraftRailway *rail,
	GHashTable   *before
){
	const CraftRailLimits *lim = craft_rolling_stock_table_get_limits(rail->stock);
	g_autoptr(GPtrArray) list = g_hash_table_get_values_as_ptr_array(rail->trains);
	guint i;
	guint j;

	for (i = 0; i < list->len; i++)
	{
		for (j = i + 1; j < list->len; j++)
		{
			Train *a = g_ptr_array_index(list, i);
			Train *b = g_ptr_array_index(list, j);
			gdouble g;
			gdouble closing;

			if (a == NULL || b == NULL || (a->speed < 1e-6 && b->speed < 1e-6))
				continue;
			g = gap_between(rail, a, b);
			if (g > lim->coupler * 0.5)
				continue;
			closing = a->speed + b->speed;
			if (closing >= CRASH_SPEED)
			{
				derail(self, rail, a);
				derail(self, rail, b);
				continue;
			}
			/* back to where they were (touching, not through each other) */
			{
				GArray *pa = g_hash_table_lookup(before, a);
				GArray *pb = g_hash_table_lookup(before, b);

				if (pa != NULL && a->speed > 0.0)
				{
					g_array_set_size(a->path, 0);
					g_array_append_vals(a->path, pa->data, pa->len - 1);
					a->front_u = g_array_index(pa, PathStep, pa->len - 1).seg / 1e6;
				}
				if (pb != NULL && b->speed > 0.0)
				{
					g_array_set_size(b->path, 0);
					g_array_append_vals(b->path, pb->data, pb->len - 1);
					b->front_u = g_array_index(pb, PathStep, pb->len - 1).seg / 1e6;
				}
			}
			a->speed = 0.0;
			b->speed = 0.0;
			if (closing < COUPLE_SPEED)
			{
				guint gone = MAX(a->id, b->id);   /* (its riders are the other's when it has joined) */

				if (a->id < b->id && couple(rail, a, b))
				{
					g_ptr_array_index(list, j) = NULL;
					tell_coupled(self, a, gone);
				}
				else if (a->id > b->id && couple(rail, b, a))
				{
					g_ptr_array_index(list, i) = NULL;
					tell_coupled(self, b, gone);
				}
			}
		}
	}
}

/* a copy of a train's path, its front_u stowed in a last step (seg = front_u * 1e6) */
static GArray *
save_path(
	Train *t
){
	GArray *copy = g_array_sized_new(FALSE, FALSE, sizeof(PathStep), t->path->len + 1);
	PathStep tail;

	g_array_append_vals(copy, t->path->data, t->path->len);
	tail.seg = (guint)lrint(t->front_u * 1e6);
	tail.dir = 0;
	g_array_append_val(copy, tail);
	return copy;
}

/**
 * craft_train_tick_all: (skip)
 * @self: the server
 * @rail: the railway (locked)
 *
 * One tick of every train.
 */
void
craft_train_tick_all(
	CraftServer  *self,
	CraftRailway *rail
){
	g_autoptr(GHashTable) before = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, (GDestroyNotify)g_array_unref);
	g_autoptr(GPtrArray) list = g_hash_table_get_values_as_ptr_array(rail->trains);
	gdouble dt = 1.0 / MAX(self->tick_rate, 1u);
	guint i;

	for (i = 0; i < list->len; i++)
	{
		Train *t = g_ptr_array_index(list, i);

		g_hash_table_insert(before, t, save_path(t));
		t->tick = rail->ticks;
		step_train(self, rail, t, dt);
	}
	meetings(self, rail, before);
}

/**
 * craft_railway_longest: (skip)
 * @self: the server
 * @s: a player
 *
 * Returns: how many cars, engines among them, the longest train of theirs
 *   (or of their party's) has (0.97)
 */
guint
craft_railway_longest(
	CraftServer        *self,
	const CraftSession *s
){
	CraftRailway *rail = self->railway;
	GHashTableIter iter;
	gpointer v;
	guint n = 0;

	if (rail == NULL)
		return 0;
	g_rec_mutex_lock(&rail->lock);
	g_hash_table_iter_init(&iter, rail->trains);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const Train *t = v;

		if ((t->owner != NULL && g_ascii_strcasecmp(t->owner, s->name) == 0) || (t->party != 0 && t->party == s->party_id))
			n = MAX(n, t->cars->len);
	}
	g_rec_mutex_unlock(&rail->lock);
	return n;
}

/* ── riders ──────────────────────────────────────────────────────────── */

static gboolean owns(CraftSession *s, Train *t);
static void send_state(CraftRailway *rail, CraftSession *s, Train *t);

/* where seat @seat of car @index is */
static void
seat_pos(
	CraftRailway *rail,
	Train        *t,
	guint         index,
	guint         seat,
	gdouble      *pos
){
	TrainCar *car = &g_array_index(t->cars, TrainCar, index);
	const CraftRollingStock *rs = stock_of(rail, car);
	gdouble yaw;
	gdouble along;
	gdouble fx;
	gdouble fz;

	craft_train_car_pose(rail, t, index, pos, &yaw);
	if (rs == NULL)
		return;
	if (rs->traction != CRAFT_TRACTION_NONE && seat == 0)
		along = rs->cab * rs->length;
	else
		along = (((seat + 0.5) / MAX(rs->seats, 1u)) - 0.5) * rs->length * 0.7;
	/* the car faces yaw: its front is along (-sin yaw, -cos yaw) */
	fx = -sin(yaw * G_PI / 180.0);
	fz = -cos(yaw * G_PI / 180.0);
	pos[0] += fx * along;
	pos[2] += fz * along;
	pos[1] += MIN(1.2, rs->height * 0.25);
}

/* finds where session @id rides; FALSE when it does not */
static gboolean
find_rider(
	CraftRailway *rail,
	guint         id,
	Train       **train,
	guint        *car,
	guint        *seat
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, rail->trains);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Train *t = v;
		guint c;
		guint k;

		for (c = 0; c < t->cars->len; c++)
			for (k = 0; k < RAIL_MAX_SEATS; k++)
				if (g_array_index(t->cars, TrainCar, c).riders[k] == id)
				{
					*train = t;
					*car = c;
					*seat = k;
					return TRUE;
				}
	}
	return FALSE;
}

static void
send_ride(
	CraftSession *s
){
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_TRAIN_RIDE, "(uuub)", s->train, s->train_car, s->train_seat,
	                                              s->train != 0 && s->train_driving));
}

/* puts a player down beside a car, on whatever is there */
static void
step_off(
	CraftServer  *self,
	CraftRailway *rail,
	CraftSession *s,
	Train        *t,
	guint         index
){
	gdouble pos[3];
	gdouble yaw;
	const CraftRollingStock *rs = stock_of(rail, &g_array_index(t->cars, TrainCar, index));
	gdouble side = (rs != NULL) ? rs->width * 0.5 + 0.9 : 2.4;
	gdouble r;

	craft_train_car_pose(rail, t, index, pos, &yaw);
	r = yaw * G_PI / 180.0;
	/* its right: the front turned a quarter clockwise seen from above */
	pos[0] += cos(r) * side;
	pos[2] += -sin(r) * side;
	pos[1] += 0.05;
	memcpy(s->pos, pos, sizeof(s->pos));
	s->fall_peak = pos[1];
	s->moved = TRUE;
	/* (their client's last word from the seat is still on its way: taken for
	 * true it put them before their own train, 0.121) */
	s->put_room = 0;
	s->put_ticks = MAX(self->tick_rate / 2, 1u);
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_TELEPORT, "(ddddd)", s->pos[0], s->pos[1], s->pos[2], s->yaw, s->pitch));
}

/**
 * craft_railway_dismount: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player getting out
 *
 * Returns: whether they rode a train (and are now beside it)
 */
gboolean
craft_railway_dismount(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftRailway *rail = self->railway;
	Train *t;
	guint car;
	guint seat;

	(void)region;
	if (rail == NULL || s->train == 0)
		return FALSE;
	g_rec_mutex_lock(&rail->lock);
	if (find_rider(rail, s->id, &t, &car, &seat))
	{
		g_array_index(t->cars, TrainCar, car).riders[seat] = 0;
		/* (0.128) out of the cab onto the ground: it stops.  It rolled on for a
		 * kilometre with nobody on it, and over its owner when they came back */
		if (s->train_driving && !t->automatic)
		{
			t->throttle = 0.0;
			t->brake = 1.0;
			t->ordered = FALSE;
		}
		step_off(self, rail, s, t, car);
	}
	g_rec_mutex_unlock(&rail->lock);
	s->train = 0;
	s->train_driving = FALSE;
	send_ride(s);
	return TRUE;
}

/**
 * craft_railway_through: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player in a cab, or in the room of a car
 *
 * From the cab into the nearest car of that train one can be in, at any
 * speed, and from such a car into the cab (0.121).  The only way out of a
 * cab led onto the ground beside the line.
 */
void
craft_railway_through(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftRailway *rail = self->railway;
	CraftVehicle *aboard;
	Train *t;
	guint car;
	guint seat;
	guint d;

	if (rail == NULL || s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR || s->vehicle != 0)
		return;
	g_rec_mutex_lock(&rail->lock);
	/* 1. out of a seat: the nearest room, of two as near the one behind */
	if (s->train != 0 && find_rider(rail, s->id, &t, &car, &seat))
	{
		const gchar *why = "There is no car with a room on this train.";

		for (d = 1; d < t->cars->len; d++)
		{
			guint side;

			for (side = 0; side < 2; side++)
			{
				gint at = (side == 0) ? (gint)(car + d) : (gint)car - (gint)d;
				CraftVehicle *v;
				gdouble from[3];
				gdouble to[3];
				gdouble yaw;

				if (at < 0 || at >= (gint)t->cars->len || g_array_index(t->cars, TrainCar, at).room == 0)
					continue;
				v = craft_car_room_find(region, g_array_index(t->cars, TrainCar, at).room);
				if (v == NULL)
					continue;
				/* (someone else's locked car: they are told) */
				if (!craft_car_room_seats(region, s, g_array_index(t->cars, TrainCar, at).room))
				{
					why = NULL;
					continue;
				}
				craft_train_car_pose(rail, t, car, from, &yaw);
				if (!craft_car_room_inside_end(v, from, to))
				{
					why = "There is no room to stand in that car.";
					continue;
				}
				g_array_index(t->cars, TrainCar, car).riders[seat] = 0;
				s->train = 0;
				s->train_driving = FALSE;
				send_ride(s);
				craft_car_room_put(self, s, v, to);
				g_rec_mutex_unlock(&rail->lock);
				return;
			}
		}
		/* (still seated: the client waits to hear how it went) */
		send_ride(s);
		if (why != NULL)
			craft_rail_tell(s, "%s", why);
		g_rec_mutex_unlock(&rail->lock);
		return;
	}
	/* 2. in a room: the nearest cab of the train it belongs to */
	aboard = (s->train == 0) ? craft_mobile_grid_aboard(region, s->pos) : NULL;
	if (aboard != NULL)
	{
		GHashTableIter iter;
		gpointer value;
		guint64 uid = craft_vehicle_get_uid(aboard);

		g_hash_table_iter_init(&iter, rail->trains);
		while (g_hash_table_iter_next(&iter, NULL, &value))
		{
			guint i;
			guint best = G_MAXUINT;
			guint room = G_MAXUINT;

			t = value;
			for (i = 0; i < t->cars->len; i++)
				if (uid != 0 && g_array_index(t->cars, TrainCar, i).room == uid)
					room = i;
			if (room == G_MAXUINT)
				continue;
			for (i = 0; i < t->cars->len; i++)
			{
				const CraftRollingStock *rs = stock_of(rail, &g_array_index(t->cars, TrainCar, i));

				if (rs == NULL || rs->traction == CRAFT_TRACTION_NONE || rs->seats == 0)
					continue;
				if (best == G_MAXUINT || ABS((gint)i - (gint)room) < ABS((gint)best - (gint)room))
					best = i;
			}
			if (best == G_MAXUINT)
				craft_rail_tell(s, "There is no engine on this train.");
			else if (!owns(s, t))
				craft_rail_tell(s, "That is not your train.");
			else if (t->derailed || g_array_index(t->cars, TrainCar, best).broken != 0)
				craft_rail_tell(s, "Nobody drives it as it is: look at it from outside.");
			else if (g_array_index(t->cars, TrainCar, best).riders[0] != 0)
				craft_rail_tell(s, "Somebody is at the controls.");
			else
			{
				g_array_index(t->cars, TrainCar, best).riders[0] = s->id;
				s->train = t->id;
				s->train_car = best;
				s->train_seat = 0;
				s->train_driving = TRUE;
				seat_pos(rail, t, best, 0, s->pos);
				send_ride(s);
				send_state(rail, s, t);
			}
			break;
		}
	}
	g_rec_mutex_unlock(&rail->lock);
}

/**
 * craft_railway_nearest_room: (skip)
 * @self: the server
 * @s: a player in a cab or a seat of a train
 * @uid: (out): the room of the car nearest to them
 * @at: (out) (array fixed-size=3): a place to stand in it, in the world
 *
 * Returns: whether their train has a car with a room (0.121)
 */
gboolean
craft_railway_nearest_room(
	CraftServer  *self,
	CraftSession *s,
	guint64      *uid,
	gdouble      *at
){
	CraftRailway *rail = self->railway;
	gboolean found = FALSE;
	Train *t;
	guint car;
	guint seat;

	if (rail == NULL || self->car_rooms == NULL || s->train == 0)
		return FALSE;
	g_rec_mutex_lock(&rail->lock);
	if (find_rider(rail, s->id, &t, &car, &seat))
	{
		guint d;
		guint side;

		for (d = 0; d < t->cars->len && !found; d++)
			for (side = 0; side < 2 && !found; side++)
			{
				gint i = (side == 0) ? (gint)(car + d) : (gint)car - (gint)d;
				CraftVehicle *v;
				gdouble from[3];
				gdouble yaw;

				if (i < 0 || i >= (gint)t->cars->len || g_array_index(t->cars, TrainCar, i).room == 0)
					continue;
				v = g_hash_table_lookup(self->car_rooms, &g_array_index(t->cars, TrainCar, i).room);
				if (v == NULL || craft_entity_is_removed(CRAFT_ENTITY(v)))
					continue;
				craft_train_car_pose(rail, t, car, from, &yaw);
				found = craft_car_room_inside_end(v, from, at);
				if (found)
					*uid = g_array_index(t->cars, TrainCar, i).room;
			}
	}
	g_rec_mutex_unlock(&rail->lock);
	return found;
}

/**
 * craft_railway_halt: (skip)
 * @self: the server, about to save for the last time
 *
 * Whoever drives finds their train where they left it, and sits in it again:
 * it stands from here on.  One without anybody at the controls runs on when
 * the world is opened again, as it always did (0.121).
 */
void
craft_railway_halt(
	CraftServer *self
){
	CraftRailway *rail = self->railway;
	GHashTableIter iter;
	gpointer v;

	if (rail == NULL)
		return;
	g_rec_mutex_lock(&rail->lock);
	g_hash_table_iter_init(&iter, rail->trains);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Train *t = v;
		guint i;

		/* (who closes the game has often left the seat a moment before this, and
		 * the train is braking by itself: as good as driven) */
		if (!t->automatic && t->throttle <= 0.0 && t->brake >= 1.0)
			t->speed = 0.0;

		for (i = 0; i < t->cars->len; i++)
		{
			const TrainCar *car = &g_array_index(t->cars, TrainCar, i);
			const CraftRollingStock *rs = stock_of(rail, car);

			if (rs == NULL || rs->traction == CRAFT_TRACTION_NONE || car->riders[0] == 0)
				continue;
			t->throttle = 0.0;
			t->brake = 1.0;    /* (it may stand on a slope) */
			t->speed = 0.0;
			break;
		}
	}
	g_rec_mutex_unlock(&rail->lock);
}

/**
 * craft_railway_session_left: (skip)
 * @self: the server
 * @s: a player leaving
 *
 * Their seat is free again.
 */
void
craft_railway_session_left(
	CraftServer  *self,
	CraftSession *s
){
	CraftRailway *rail = self->railway;
	Train *t;
	guint car;
	guint seat;

	if (rail == NULL)
		return;
	g_rec_mutex_lock(&rail->lock);
	while (find_rider(rail, s->id, &t, &car, &seat))
	{
		g_array_index(t->cars, TrainCar, car).riders[seat] = 0;
		/* (0.121) nobody is at the controls any more: it stops.  And who has no
		 * room to come back to stands beside the line then, not on it: they came
		 * back before their own train, and it ran over them */
		if (s->train_driving)
		{
			t->throttle = 0.0;
			t->brake = 1.0;
		}
		if (s->aboard == 0)
			step_off(self, rail, s, t, car);
	}
	g_rec_mutex_unlock(&rail->lock);
	s->train = 0;
}

static GVariant *
trains_near(
	CraftRailway  *rail,
	const gdouble *at
){
	GVariantBuilder b;
	GHashTableIter iter;
	gpointer v;

	g_variant_builder_init(&b, G_VARIANT_TYPE("a(uqda(qudddd))"));
	g_hash_table_iter_init(&iter, rail->trains);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Train *t = v;
		GVariantBuilder cars;
		gboolean near = FALSE;
		guint i;
		guint16 flags = (guint16)((t->horn ? 1 : 0) | (t->derailed ? 2 : 0) | (t->speed > 0.05 ? 4 : 0) | 8 | (t->lights << 8));

		g_variant_builder_init(&cars, G_VARIANT_TYPE("a(qudddd)"));
		for (i = 0; i < t->cars->len; i++)
		{
			TrainCar *car = &g_array_index(t->cars, TrainCar, i);
			gdouble pos[3];
			gdouble yaw;

			craft_train_car_pose(rail, t, i, pos, &yaw);
			if (fabs(pos[0] - at[0]) < RAIL_SEND_RANGE && fabs(pos[2] - at[2]) < RAIL_SEND_RANGE)
				near = TRUE;
			g_variant_builder_add(&cars, "(qudddd)", (guint16)(car->kind | (car->flipped ? 0x8000u : 0u)),
			                      car->fit | ((guint32)car->hurt << 24), pos[0], pos[1], pos[2], yaw);
		}
		if (near)
			g_variant_builder_add(&b, "(uqda(qudddd))", t->id, flags, t->speed * t->moving, &cars);
		else
			g_variant_builder_clear(&cars);
	}
	return g_variant_ref_sink(g_variant_new("(a(uqda(qudddd)))", &b));
}

/* what a rider's dashboard shows */
static void
send_state(
	CraftRailway *rail,
	CraftSession *s,
	Train        *t
){
	gdouble fuel = -1.0;
	gdouble water = -1.0;
	guint i;

	for (i = 0; i < t->cars->len; i++)
	{
		TrainCar *car = &g_array_index(t->cars, TrainCar, i);
		const CraftRollingStock *base = stock_of(rail, car);
		CraftRollingStock fit;
		const CraftRollingStock *rs = fitted(base, car, &fit);

		if (rs == NULL || rs->traction == CRAFT_TRACTION_NONE)
			continue;
		if (rs->traction == CRAFT_TRACTION_FUEL)
			fuel = car->fuel / MAX(rs->tank, 1.0);
		else if (rs->traction == CRAFT_TRACTION_STEAM)
		{
			fuel = car->fuel / MAX(rs->firebox, 1.0);
			water = car->water / MAX(rs->tank, 1.0);
		}
		break;
	}
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_TRAIN_STATE, "(dddddds)", t->speed, t->throttle, t->brake,
	                                              fuel, water, t->power, t->status != NULL ? t->status : ""));
}

/*
 * hit_by_trains:
 *
 * A player on foot standing where a moving car is gets hurt by its speed
 * and thrown clear.
 */
static void
hit_by_trains(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftRailway    *rail,
	CraftSession    *s
){
	GHashTableIter iter;
	gpointer v;

	if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR || s->train != 0)
		return;
	g_hash_table_iter_init(&iter, rail->trains);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Train *t = v;
		guint i;

		if (t->speed < 1.5)
			continue;
		for (i = 0; i < t->cars->len; i++)
		{
			const CraftRollingStock *rs = stock_of(rail, &g_array_index(t->cars, TrainCar, i));
			gdouble pos[3];
			gdouble yaw;
			gdouble r;
			gdouble dx;
			gdouble dz;
			gdouble along;
			gdouble across;

			if (rs == NULL)
				continue;
			craft_train_car_pose(rail, t, i, pos, &yaw);
			/* 0.74: who stands in or on a car one lives in rides with it */
			if (rs->room && s->pos[1] > pos[1] + 0.9)
				continue;
			dx = s->pos[0] - pos[0];
			dz = s->pos[2] - pos[2];
			if (dx * dx + dz * dz > rs->length * rs->length)
				continue;
			r = yaw * G_PI / 180.0;
			along = dx * -sin(r) + dz * -cos(r);
			across = dx * cos(r) + dz * -sin(r);
			if (fabs(along) > rs->length * 0.5 || fabs(across) > rs->width * 0.5 + 0.3 ||
			    s->pos[1] < pos[1] - 1.0 || s->pos[1] > pos[1] + rs->height)
				continue;
			/* (not who is on their way into it, or back into it, 0.121) */
			if (s->aboard != 0 || s->put_ticks != 0)
				continue;
			/* (0.128: once, not again while it still passes: it killed in two
			 * seconds at a walking pace.  Who just came back is only put aside) */
			if (s->struck_ticks == 0)
				craft_player_hurt_by(self, region, s, t->speed * 1.5, "train");
			s->struck_ticks = STRUCK_SECONDS * MAX(self->tick_rate, 1u);
			s->pos[0] = pos[0] + cos(r) * (across >= 0.0 ? 1.0 : -1.0) * (rs->width * 0.5 + 1.0);
			s->pos[2] = pos[2] - sin(r) * (across >= 0.0 ? 1.0 : -1.0) * (rs->width * 0.5 + 1.0);
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_TELEPORT, "(ddddd)", s->pos[0], s->pos[1], s->pos[2],
			                                              s->yaw, s->pitch));
			return;
		}
	}
}

/* (0.127) creatures on the track are run over by any train */
static void
run_over(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftRailway    *rail
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, rail->trains);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Train *t = v;
		guint i;

		if (t->speed < 3.0)
			continue;
		for (i = 0; i < t->cars->len; i++)
		{
			const CraftRollingStock *rs = stock_of(rail, &g_array_index(t->cars, TrainCar, i));
			gdouble pos[3];
			gdouble yaw;
			guint k;

			if (rs == NULL)
				continue;
			craft_train_car_pose(rail, t, i, pos, &yaw);
			/* Fix: CWE-400 - only where somebody is: every region went through
			 * all its creatures for each car of every train in the world */
			for (k = 0; k < region->sessions->len; k++)
			{
				const CraftSession *near = g_ptr_array_index(region->sessions, k);

				if (fabs(near->pos[0] - pos[0]) < 128.0 && fabs(near->pos[2] - pos[2]) < 128.0)
					break;
			}
			if (k == region->sessions->len)
				continue;
			craft_hits_by_car(self, region, pos, yaw, rs->length, rs->width, rs->height, rs->room != CRAFT_CAR_ROOM_NONE, t->speed * t->moving);
		}
	}
}

/* 0.97: who left the game in a seat is found in it again, when the train
 * still stands there: they woke on the track under it, in the cold and among
 * whatever waited there.  Only in a seat they could take */
static void
sit_again(
	CraftRailway    *rail,
	CraftTickRegion *region,
	CraftSession    *s
){
	GHashTableIter iter;
	gpointer v;
	guint i;
	guint k;

	if (s->joined_ticks == 0 || s->dead || s->vehicle != 0 || s->train != 0 || s->mode == CRAFT_GAME_MODE_SPECTATOR)
		return;
	/* sent elsewhere since (they may have fallen a little: the seat's height) */
	if (fabs(s->pos[0] - s->joined_at[0]) > 1.5 || fabs(s->pos[2] - s->joined_at[2]) > 1.5 || fabs(s->pos[1] - s->joined_at[1]) > 3.0)
	{
		s->joined_ticks = 0;
		return;
	}
	g_hash_table_iter_init(&iter, rail->trains);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Train *t = v;

		for (i = 0; !t->derailed && i < t->cars->len; i++)
		{
			TrainCar *car = &g_array_index(t->cars, TrainCar, i);
			const CraftRollingStock *rs = stock_of(rail, car);

			for (k = 0; rs != NULL && car->broken == 0 && k < rs->seats && k < RAIL_MAX_SEATS; k++)
			{
				gdouble at[3];

				seat_pos(rail, t, i, k, at);
				if (car->riders[k] != 0 || fabs(at[0] - s->joined_at[0]) + fabs(at[1] - s->joined_at[1]) +
				    fabs(at[2] - s->joined_at[2]) > 0.3)
					continue;
				if (k == 0 && rs->traction != CRAFT_TRACTION_NONE && !owns(s, t))
					continue;
				/* (without a word: this is asked every tick, till the room is here) */
				if (rs->room)
				{
					CraftVehicle *room = craft_car_room_find(region, car->room);

					if (room == NULL)
						continue;
					if (!craft_mobile_grid_may_touch(room, s))
					{
						s->joined_ticks = 0;
						return;
					}
				}
				car->riders[k] = s->id;
				s->joined_ticks = 0;
				return;
			}
		}
	}
}

/* (0.128) somebody in the room of a running train's car: it is not alone */
static void
mind_train(
	CraftRailway    *rail,
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftVehicle *v = NULL;
	GHashTableIter iter;
	gpointer value;
	guint i;

	g_hash_table_iter_init(&iter, rail->trains);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		Train *t = value;

		if (t->speed <= 0.0 && t->throttle <= 0.0)
			continue;
		/* (looked for only when some train runs at all) */
		if (v == NULL)
			v = craft_mobile_grid_aboard(region, s->pos);
		if (v == NULL)
			return;
		for (i = 0; i < t->cars->len; i++)
			if (g_array_index(t->cars, TrainCar, i).room != 0 && g_array_index(t->cars, TrainCar, i).room == craft_vehicle_get_uid(v))
			{
				t->alone = 0.0;
				return;
			}
	}
}

/**
 * craft_railway_session_tick: (skip)
 * @self: the server
 * @region: the player's region (its thread)
 * @s: a player
 *
 * A rider sits where their seat is (and is thrown off a derailed train);
 * the trains near the player are sent ten times a second, a rider's
 * dashboard four times; a player on foot in a moving car's way is hit.
 */
void
craft_railway_session_tick(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftRailway *rail = self->railway;
	Train *t = NULL;
	guint car = 0;
	guint seat = 0;
	gboolean riding;
	g_autoptr(GVariant) near = NULL;

	if (rail == NULL)
		return;
	g_rec_mutex_lock(&rail->lock);
	sit_again(rail, region, s);
	riding = find_rider(rail, s->id, &t, &car, &seat);
	if (riding && t->derailed)
	{
		g_array_index(t->cars, TrainCar, car).riders[seat] = 0;
		step_off(self, rail, s, t, car);
		s->train = 0;
		s->train_driving = FALSE;
		send_ride(s);
		craft_player_hurt_by(self, region, s, 4.0, "train");
		riding = FALSE;
	}
	if (riding && !s->dead)
		t->alone = 0.0;
	else if (!s->dead && (region->ticks + s->id) % 10 == 0)
		mind_train(rail, region, s);
	if (riding)
	{
		const CraftRollingStock *rs = stock_of(rail, &g_array_index(t->cars, TrainCar, car));
		gboolean driving = (seat == 0 && rs != NULL && rs->traction != CRAFT_TRACTION_NONE);

		/* pumping a trolley is work: hungry three times as fast (0.76) */
		if (driving && rs->traction == CRAFT_TRACTION_HAND && t->throttle > 0.0)
			s->food_ticks += 2;

		if (s->train != t->id || s->train_car != car || s->train_seat != seat || s->train_driving != driving)
		{
			s->train = t->id;
			s->train_car = car;
			s->train_seat = seat;
			s->train_driving = driving;
			send_ride(s);
		}
		seat_pos(rail, t, car, seat, s->pos);
		{
			gdouble at[3];

			craft_train_car_pose(rail, t, car, at, &s->seat_yaw);
		}
		s->on_ground = TRUE;
		s->fall_peak = s->pos[1];
		s->moved = TRUE;
		if ((region->ticks + s->id) % 5 == 0)
			send_state(rail, s, t);
	}
	else if (s->train != 0)
	{
		s->train = 0;
		s->moved = TRUE;   /* (the others hear that they no longer sit) */
		s->train_driving = FALSE;
		send_ride(s);
	}
	if ((region->ticks + s->id) % 2 == 0 && g_hash_table_size(rail->trains) > 0)
		near = trains_near(rail, s->pos);
	if (s->struck_ticks > 0)
		s->struck_ticks--;
	hit_by_trains(self, region, rail, s);
	if (region->sessions->len > 0 && g_ptr_array_index(region->sessions, 0) == s)
		run_over(self, region, rail);
	g_rec_mutex_unlock(&rail->lock);
	if (near != NULL)
		craft_session_send(s, craft_packet_new(CRAFT_PACKET_TRAINS, near));
}

/* ── using a car ─────────────────────────────────────────────────────── */

/* the load of a car, for its owner */
static gchar *
load_of(
	CraftServer       *self,
	TrainCar          *car,
	const CraftRollingStock *rs
){
	GString *out = g_string_new(rs->label);
	guint k;
	guint used = 0;

	if (rs->fluid_tank > 0)
		g_string_append_printf(out, ": %.0f of %u mB%s%s", car->fluid_mb, rs->fluid_tank, car->fluid != NULL ? " of " : "",
		                       car->fluid != NULL ? car->fluid : "");
	if (car->cargo != NULL)
	{
		g_autoptr(GHashTable) counts = g_hash_table_new(g_direct_hash, g_direct_equal);
		GHashTableIter iter;
		gpointer key;
		gpointer value;

		for (k = 0; k < craft_inventory_get_size(car->cargo); k++)
		{
			const CraftItemStack *st = craft_inventory_get(car->cargo, k);

			if (craft_item_stack_is_empty(st))
				continue;
			used++;
			g_hash_table_insert(counts, GUINT_TO_POINTER(st->item),
			                    GUINT_TO_POINTER(GPOINTER_TO_UINT(g_hash_table_lookup(counts, GUINT_TO_POINTER(st->item))) + st->count));
		}
		g_string_append_printf(out, ": %u of %u slots", used, craft_inventory_get_size(car->cargo));
		g_hash_table_iter_init(&iter, counts);
		while (g_hash_table_iter_next(&iter, &key, &value))
		{
			const CraftItemDef *def = craft_item_registry_get(self->items, (guint16)GPOINTER_TO_UINT(key));

			if (def != NULL)
				g_string_append_printf(out, ", %u %s", GPOINTER_TO_UINT(value), def->name);
		}
	}
	return g_string_free(out, FALSE);
}

/* a locomotive's fuel, fire or water from what is held */
static gboolean
refuel(
	CraftServer             *self,
	CraftTickRegion         *region,
	CraftSession            *s,
	TrainCar                *car,
	const CraftRollingStock *rs,
	const CraftItemDef      *def
){
	const CraftItemStack *held = craft_inventory_get(s->inventory, s->selected);
	CraftRollingStock fit;
	gdouble value;
	CraftItemStack left;
	const gchar *empty = NULL;

	if (def == NULL)
		return FALSE;
	rs = fitted(rs, car, &fit);
	left = *held;
	/* water for a steam engine, a bucket at a time */
	if (rs->traction == CRAFT_TRACTION_STEAM && g_strcmp0(def->name, "water_bucket") == 0)
	{
		if (car->water + FILL_MB > rs->tank)
		{
			craft_rail_tell(s, "The water tank is full.");
			return TRUE;
		}
		car->water += FILL_MB;
		empty = "bucket";
	}
	/* a jerry can (0.97): as much of what is in it as goes in */
	else if (g_strcmp0(def->name, "jerry_can") == 0)
	{
		guint mb;
		const gchar *fluid = craft_jerry_can_look(held->data, &mb);
		g_autofree gchar *name = (fluid != NULL) ? g_strdup_printf("%s_canister", fluid) : NULL;
		guint put = (guint)MIN((gdouble)mb, MAX(0.0, floor(rs->tank - car->fuel)));

		if (rs->traction == CRAFT_TRACTION_STEAM || rs->tank == 0)
			return FALSE;
		if (fluid == NULL || craft_rolling_stock_fuel_value(rs, name) <= 0.0 || put == 0)
		{
			craft_rail_tell(s, "%s", fluid == NULL ? "The can is empty." : put == 0 ? "The tank is full." : "It does not burn that.");
			return TRUE;
		}
		car->fuel += put;
		g_free(car->fuel_name);
		car->fuel_name = g_strdup(fluid);
		left.data = craft_jerry_can_pack(mb - put, fluid);
		craft_inventory_set(s->inventory, s->selected, &left);
		s->inv_dirty = TRUE;
		craft_guide_event(self, s, CRAFT_GUIDE_GOAL_FUEL, "train", 1);
		craft_rail_tell(s, "%s: fuel %.0f mB.", rs->label, car->fuel);
		return TRUE;
	}
	else
	{
		value = craft_rolling_stock_fuel_value(rs, def->name);
		if (value <= 0.0)
			return FALSE;
		if (rs->traction == CRAFT_TRACTION_STEAM)
		{
			if (car->fuel + value > rs->firebox)
			{
				craft_rail_tell(s, "The firebox is full.");
				return TRUE;
			}
			car->fuel += value;
			g_free(car->fuel_name);
			car->fuel_name = g_strdup(def->name);
		}
		else
		{
			if (car->fuel + value > rs->tank)
			{
				craft_rail_tell(s, "The tank is full.");
				return TRUE;
			}
			car->fuel += value;
			g_free(car->fuel_name);
			car->fuel_name = g_strndup(def->name, strlen(def->name) - (g_str_has_suffix(def->name, "_canister") ? 9 : 0));
			empty = "canister";
		}
	}
	if (s->mode == CRAFT_GAME_MODE_SURVIVAL)
	{
		left.count--;
		craft_inventory_set(s->inventory, s->selected, left.count > 0 ? &left : NULL);
		if (empty != NULL)
		{
			CraftItemStack back = { craft_item_registry_lookup(self->items, empty), 1, 0, 0 };

			if (back.item != CRAFT_ITEM_NONE && craft_inventory_add(s->inventory, &back) > 0)
				craft_region_spawn_item(self, region, s->pos, &back, NULL);
		}
		s->inv_dirty = TRUE;
	}
	craft_guide_event(self, s, CRAFT_GUIDE_GOAL_FUEL, "train", 1);
	craft_rail_tell(s, "%s: %s %.0f %s.", rs->label,
	                rs->traction == CRAFT_TRACTION_STEAM ? (empty != NULL ? "water" : "fire") : "fuel",
	                rs->traction == CRAFT_TRACTION_STEAM ? (empty != NULL ? car->water : car->fuel) : car->fuel,
	                rs->traction == CRAFT_TRACTION_STEAM && empty == NULL ? "seconds" : "mB");
	return TRUE;
}

static gboolean
owns(
	CraftSession *s,
	Train        *t
){
	/* Fix: CWE-862 missing authorization — a train with no recorded owner (a damaged or hand-edited
	 * save) belonged to everyone: anyone could drive, uncouple or pick it up.  Now only operators
	 * may, as /train does (may_run in craft-railway.c) */
	return s->op || (t->owner != NULL && g_ascii_strcasecmp(t->owner, s->name) == 0) ||
	       (t->party != 0 && t->party == s->party_id);
}

/* uncouples behind car @index: the cars behind make a train of their own */
static void
uncouple(
	CraftRailway *rail,
	Train        *t,
	guint         index
){
	const CraftRailLimits *lim = craft_rolling_stock_table_get_limits(rail->stock);
	Train *rest;
	gdouble d = car_offset(rail, t, index + 1);
	gdouble u;
	guint i;
	guint j;

	if (index + 1 >= t->cars->len || g_hash_table_size(rail->trains) >= RAIL_MAX_TRAINS)
		return;
	(void)lim;
	path_extend_back(rail, t, craft_train_length(rail, t));
	j = locate(rail, t, d, &u);
	rest = train_new(rail);
	rest->owner = g_strdup(t->owner);
	rest->reverser = t->reverser;
	rest->moving = t->moving;
	rest->speed = t->speed;
	for (i = j; i < t->path->len; i++)
		g_array_append_val(rest->path, g_array_index(t->path, PathStep, i));
	rest->front_u = u;
	for (i = index + 1; i < t->cars->len; i++)
		g_array_append_val(rest->cars, g_array_index(t->cars, TrainCar, i));
	g_array_set_size(t->cars, index + 1);
	path_trim(rail, t, craft_train_length(rail, t));
	path_trim(rail, rest, craft_train_length(rail, rest));
	rest->status = g_strdup("standing");
	g_hash_table_insert(rail->trains, GUINT_TO_POINTER(rest->id), rest);
}

/* takes an end car off the track, back into the player's hand */
static void
pick_up(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftRailway    *rail,
	CraftSession    *s,
	Train           *t,
	guint            index
){
	TrainCar *car = &g_array_index(t->cars, TrainCar, index);
	const CraftRollingStock *rs = stock_of(rail, car);
	guint k;
	CraftItemStack item = { craft_item_registry_lookup(self->items, rs->name), 1, 0, 0 };

	if (index != 0 && index != t->cars->len - 1)
	{
		craft_rail_tell(s, "Only a car at either end comes off: uncouple it first (sneak and use).");
		return;
	}
	for (k = 0; k < RAIL_MAX_SEATS; k++)
		if (car->riders[k] != 0)
		{
			craft_rail_tell(s, "Someone is riding in it.");
			return;
		}
	if (car->fluid_mb > 0.5 || (car->cargo != NULL && !cargo_full(rail, t, TRUE) && t->cars->len == 1))
	{
		craft_rail_tell(s, "Unload it first.");
		return;
	}
	for (k = 0; car->cargo != NULL && k < craft_inventory_get_size(car->cargo); k++)
		if (!craft_item_stack_is_empty(craft_inventory_get(car->cargo, k)))
		{
			craft_rail_tell(s, "Unload it first.");
			return;
		}
	if (t->speed > 0.1)
	{
		craft_rail_tell(s, "It is moving.");
		return;
	}
	/* (0.81) a mod's car is no item: taking it off would lose it */
	if (item.item == CRAFT_ITEM_NONE && !s->op)
	{
		craft_rail_tell(s, "%s cannot be carried: it stays on the rails.", rs->label);
		return;
	}
	/* 0.74: a car one lives in: empty, and with all it was made with */
	if (rs->room && !craft_car_room_take(self, region, s, car->room))
		return;
	craft_train_fit_strip(self, region, s, car);
	if (t->cars->len == 1)
	{
		g_hash_table_remove(rail->trains, GUINT_TO_POINTER(t->id));
	}
	else if (index == 0)
	{
		/* the front car goes: the front moves back past it */
		gdouble d = car_offset(rail, t, 1);
		gdouble u;
		guint j;

		path_extend_back(rail, t, craft_train_length(rail, t));
		j = locate(rail, t, d, &u);
		g_array_remove_range(t->path, 0, j);
		t->front_u = u;
		craft_train_car_clear(car);
		g_array_remove_index(t->cars, 0);
		path_trim(rail, t, craft_train_length(rail, t));
	}
	else
	{
		craft_train_car_clear(car);
		g_array_remove_index(t->cars, index);
		path_trim(rail, t, craft_train_length(rail, t));
	}
	if (s->mode == CRAFT_GAME_MODE_SURVIVAL && item.item != CRAFT_ITEM_NONE)
	{
		if (craft_inventory_add(s->inventory, &item) > 0)
			craft_region_spawn_item(self, region, s->pos, &item, NULL);
		s->inv_dirty = TRUE;
	}
}

/**
 * craft_railway_cab: (skip)
 * @self: the server
 * @s: a player
 * @out_warm: (out): whether an engine keeps it warm
 *
 * Returns: whether they sit in a train's closed car or engine (0.97)
 */
gboolean
craft_railway_cab(
	CraftServer  *self,
	CraftSession *s,
	gboolean     *out_warm
){
	CraftRailway *rail = self->railway;
	gboolean in = FALSE;
	Train *t;
	guint i;

	*out_warm = FALSE;
	if (rail == NULL || s->train == 0)
		return FALSE;
	g_rec_mutex_lock(&rail->lock);
	t = g_hash_table_lookup(rail->trains, GUINT_TO_POINTER(s->train));
	if (t != NULL && s->train_car < t->cars->len)
	{
		const CraftRollingStock *rs = stock_of(rail, &g_array_index(t->cars, TrainCar, s->train_car));

		in = rs != NULL && rs->heated;
	}
	for (i = 0; in && !*out_warm && i < t->cars->len; i++)
	{
		const TrainCar *car = &g_array_index(t->cars, TrainCar, i);
		const CraftRollingStock *rs = stock_of(rail, car);

		*out_warm = rs != NULL && rs->heated && car->broken == 0 &&
		            (rs->traction == CRAFT_TRACTION_ELECTRIC || (rs->traction != CRAFT_TRACTION_NONE && car->fuel > 0.0));
	}
	g_rec_mutex_unlock(&rail->lock);
	return in;
}

static void
use_car(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	guint            id,
	guint            index,
	guint            how
){
	CraftRailway *rail = self->railway;
	Train *t;
	TrainCar *car;
	const CraftRollingStock *rs;
	const CraftItemStack *held = craft_inventory_get(s->inventory, s->selected);
	const CraftItemDef *def = (held != NULL && !craft_item_stack_is_empty(held)) ? craft_item_registry_get(self->items, held->item) : NULL;
	gdouble pos[3];
	gdouble yaw;
	gdouble dx;
	gdouble dz;

	if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR || s->vehicle != 0 || s->train != 0)
		return;
	g_rec_mutex_lock(&rail->lock);
	t = g_hash_table_lookup(rail->trains, GUINT_TO_POINTER(id));
	if (t == NULL || index >= t->cars->len)
	{
		g_rec_mutex_unlock(&rail->lock);
		return;
	}
	car = &g_array_index(t->cars, TrainCar, index);
	rs = stock_of(rail, car);
	craft_train_car_pose(rail, t, index, pos, &yaw);
	dx = pos[0] - s->pos[0];
	dz = pos[2] - s->pos[2];
	if (rs == NULL || sqrt(dx * dx + dz * dz) > rs->length * 0.5 + USE_REACH || fabs(pos[1] - s->pos[1]) > 6.0)
	{
		g_rec_mutex_unlock(&rail->lock);
		return;
	}
	/* as it was found: it is mended first, by anyone (0.76) */
	if (car->broken != 0)
		craft_train_repair(self, region, s, t, car, rs, def != NULL && g_strcmp0(def->name, "wrench") == 0);
	else if (how == 0 && car->hurt > 0.0 && !t->derailed && owns(s, t) && def != NULL && g_strcmp0(def->name, "wrench") == 0)
		craft_train_horde_mend(self, region, s, car, rs);
	else if (how == 2)
	{
		/* (its owner's party may drive and uncouple, not pocket it) */
		if ((!s->op && (t->owner == NULL || g_ascii_strcasecmp(t->owner, s->name) != 0)) ||
		    !craft_claims_check(self, s, (gint)floor(pos[0]), (gint)floor(pos[1]), (gint)floor(pos[2]), CRAFT_CLAIM_ACTION_BUILD))
			craft_rail_tell(s, "That is not your train.");
		else
			pick_up(self, region, rail, s, t, index);
	}
	else if (how == 1)
	{
		if (!owns(s, t))
			craft_rail_tell(s, "That is not your train.");
		else if (index + 1 >= t->cars->len)
			craft_rail_tell(s, "Nothing is coupled behind it.");
		else if (t->speed > 0.1)
			craft_rail_tell(s, "It is moving.");
		else
		{
			uncouple(rail, t, index);
			craft_rail_tell(s, "Uncoupled.");
		}
	}
	else if (t->derailed)
	{
		if (owns(s, t) && def != NULL && g_strcmp0(def->name, "wrench") == 0)
		{
			t->derailed = FALSE;
			set_status(t, "%s", "standing");
			craft_rail_tell(s, "Back on the rails.");
		}
		else
			craft_rail_tell(s, "It is off the rails: its owner puts it back with a wrench.");
	}
	else if (owns(s, t) && craft_train_fit_part(self, region, s, t, index, def))
		;
	else if (rs->traction != CRAFT_TRACTION_NONE && refuel(self, region, s, car, rs, def))
		;
	else if (rs->room && !craft_car_room_seats(region, s, car->room))
		;
	else if (rs->seats > 0)
	{
		guint k;
		guint first = (rs->traction != CRAFT_TRACTION_NONE && !owns(s, t)) ? 1 : 0;

		for (k = first; k < rs->seats && k < RAIL_MAX_SEATS; k++)
			if (car->riders[k] == 0)
				break;
		if (k >= rs->seats || k >= RAIL_MAX_SEATS)
			craft_rail_tell(s, "There is no room in it.");
		else
		{
			car->riders[k] = s->id;
			s->train = t->id;
			s->train_car = index;
			s->train_seat = k;
			s->train_driving = (k == 0 && rs->traction != CRAFT_TRACTION_NONE);
			seat_pos(rail, t, index, k, s->pos);
			send_ride(s);
			send_state(rail, s, t);
		}
	}
	else
	{
		g_autofree gchar *load = load_of(self, car, rs);

		craft_rail_tell(s, "%s", load);
		/* what it is fitted with, and what the horde did to it (0.76) */
		{
			g_autofree gchar *fitted_with = craft_train_fit_describe(car);

			if (fitted_with != NULL)
				craft_rail_tell(s, "Fitted: %s.", fitted_with);
			if (car->hurt > 0.0)
				craft_rail_tell(s, "%.0f%% damaged.", car->hurt);
		}
	}
	g_rec_mutex_unlock(&rail->lock);
}

/**
 * craft_railway_handle: (skip)
 * @self: the server
 * @region: the player's region
 * @s: the player
 * @packet: what they sent
 *
 * TRAIN_CONTROL (the driver's throttle, brake, direction and horn) and
 * TRAIN_USE (a car used).
 *
 * Returns: whether the packet was the railway's
 */
gboolean
craft_railway_handle(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftPacket     *packet
){
	CraftRailway *rail = self->railway;
	GVariant *body = craft_packet_get_body(packet);

	if (rail == NULL)
		return FALSE;
	switch (craft_packet_get_packet_type(packet))
	{
	case CRAFT_PACKET_TRAIN_CONTROL:
		{
			guint id;
			gdouble throttle;
			gdouble brake;
			guchar backwards;
			gboolean horn;
			Train *t;
			guint car;
			guint seat;

			g_variant_get(body, "(uddyb)", &id, &throttle, &brake, &backwards, &horn);
			if (!isfinite(throttle) || !isfinite(brake))
				return TRUE;
			g_rec_mutex_lock(&rail->lock);
			if (find_rider(rail, s->id, &t, &car, &seat) && t->id == id && seat == 0 &&
			    stock_of(rail, &g_array_index(t->cars, TrainCar, car))->traction != CRAFT_TRACTION_NONE)
			{
				gint8 want = backwards ? -1 : 1;

				/* the cab may face the train's back: its forwards is the train's backwards */
				if (g_array_index(t->cars, TrainCar, car).flipped)
					want = (gint8)-want;
				t->throttle = CLAMP(throttle, 0.0, 1.0);
				t->brake = CLAMP(brake, 0.0, 1.0);
				if (t->speed < 0.2)
					t->reverser = want;
				t->horn = horn;
				t->ordered = FALSE;
				if (t->throttle > 0.0 || t->brake > 0.0)
					t->automatic = FALSE;
			}
			g_rec_mutex_unlock(&rail->lock);
			return TRUE;
		}
	case CRAFT_PACKET_TRAIN_LIGHTS:
		{
			guint id;
			guchar lights;
			Train *t;
			guint car;
			guint seat;

			g_variant_get(body, "(uy)", &id, &lights);
			g_rec_mutex_lock(&rail->lock);
			/* Fix: CWE-862 - the driver's switches, and those of who stands in
			 * one of its cars and may touch what is in it; nobody else's */
			if (find_rider(rail, s->id, &t, &car, &seat))
			{
				if (t->id == id && seat == 0 && stock_of(rail, &g_array_index(t->cars, TrainCar, car))->traction != CRAFT_TRACTION_NONE)
					t->lights = lights & CRAFT_TRAIN_LIGHTS_ALL;
			}
			else if (!s->dead && s->mode != CRAFT_GAME_MODE_SPECTATOR && (t = g_hash_table_lookup(rail->trains, GUINT_TO_POINTER(id))) != NULL)
			{
				CraftVehicle *v = craft_mobile_grid_aboard(region, s->pos);

				for (car = 0; v != NULL && car < t->cars->len; car++)
					if (g_array_index(t->cars, TrainCar, car).room == craft_vehicle_get_uid(v) && craft_mobile_grid_may_touch(v, s))
						t->lights = lights & CRAFT_TRAIN_LIGHTS_ALL;
			}
			g_rec_mutex_unlock(&rail->lock);
			return TRUE;
		}
	case CRAFT_PACKET_TRAIN_USE:
		{
			guint id;
			guint car;
			guchar how;

			g_variant_get(body, "(uuy)", &id, &car, &how);
			use_car(self, region, s, id, car, how);
			return TRUE;
		}
	default:
		return FALSE;
	}
}

/* ── saving and showing ──────────────────────────────────────────────── */

/**
 * craft_train_save: (skip)
 * @self: the server
 * @rail: the railway (locked)
 * @t: a train
 * @out: where to write its YAML
 */
void
craft_train_save(
	CraftServer  *self,
	CraftRailway *rail,
	Train        *t,
	GString      *out
){
	guint i;

	g_string_append_printf(out, "  - id: %u\n    owner: ", t->id);
	craft_railway_quoted(out, t->owner != NULL ? t->owner : "");
	/* 0.76 (world format 41): the hidden stop it still stands at */
	if (t->site != 0)
		g_string_append_printf(out, "\n    site: %" G_GINT64_FORMAT "\n    touched: %s", t->site, t->touched ? "true" : "false");
	if (t->lights != 0)
		g_string_append_printf(out, "\n    lights: %u", t->lights);
	g_string_append_printf(out, "\n    front: %.6f\n    speed: %.4f\n    moving: %d\n    reverser: %d\n    throttle: %.3f\n"
	                       "    brake: %.3f\n    automatic: %s\n    derailed: %s\n    stop: %u\n    path:\n",
	                       t->front_u, t->speed, t->moving, t->reverser, t->throttle, t->brake, t->automatic ? "true" : "false",
	                       t->derailed ? "true" : "false", t->stop);
	for (i = 0; i < t->path->len; i++)
		g_string_append_printf(out, "      - [%u, %d]\n", g_array_index(t->path, PathStep, i).seg, g_array_index(t->path, PathStep, i).dir);
	g_string_append(out, "    stops:\n");
	for (i = 0; t->stops != NULL && i < t->stops->len; i++)
	{
		RailStop *st = g_ptr_array_index(t->stops, i);
		g_autofree gchar *s = (st->wait == RAIL_WAIT_FULL) ? g_strdup_printf("%s:full", st->station)
		                      : (st->wait == RAIL_WAIT_EMPTY) ? g_strdup_printf("%s:empty", st->station)
		                      : g_strdup_printf("%s:%d", st->station, st->wait);

		g_string_append(out, "      - ");
		craft_railway_quoted(out, s);
		g_string_append_c(out, '\n');
	}
	g_string_append(out, "    cars:\n");
	for (i = 0; i < t->cars->len; i++)
	{
		TrainCar *car = &g_array_index(t->cars, TrainCar, i);
		const CraftRollingStock *rs = stock_of(rail, car);
		guint k;

		g_string_append(out, "      - kind: ");
		craft_railway_quoted(out, rs != NULL ? rs->name : "");
		g_string_append_printf(out, "\n        flipped: %s\n        fuel: %.3f\n        water: %.3f\n        fluid-mb: %.3f\n",
		                       car->flipped ? "true" : "false", car->fuel, car->water, car->fluid_mb);
		if (car->fuel_name != NULL)
		{
			g_string_append(out, "        fuel-name: ");
			craft_railway_quoted(out, car->fuel_name);
			g_string_append_c(out, '\n');
		}
		if (car->fluid != NULL)
		{
			g_string_append(out, "        fluid: ");
			craft_railway_quoted(out, car->fluid);
			g_string_append_c(out, '\n');
		}
		/* 0.74 (world format 39): its room in vehicles.yaml */
		if (car->room != 0)
			g_string_append_printf(out, "        room: %" G_GUINT64_FORMAT "\n", car->room);
		/* 0.76 (world format 41) */
		if (car->broken != 0)
			g_string_append_printf(out, "        broken: %u\n", car->broken);
		if (car->fit != 0)
			g_string_append_printf(out, "        fit: %u\n", car->fit);
		if (car->hurt > 0.0)
			g_string_append_printf(out, "        hurt: %.1f\n", car->hurt);
		g_string_append(out, "        cargo:\n");
		for (k = 0; car->cargo != NULL && k < craft_inventory_get_size(car->cargo); k++)
		{
			const CraftItemStack *st = craft_inventory_get(car->cargo, k);
			const CraftItemDef *def;

			if (craft_item_stack_is_empty(st))
				continue;
			def = craft_item_registry_get(self->items, st->item);
			if (def == NULL)
				continue;
			g_string_append_printf(out, "          - [%u, ", k);
			craft_railway_quoted(out, def->name);
			g_string_append_printf(out, ", %u, %u, %u]\n", st->count, st->damage, st->data);
		}
	}
}

static gdouble
num(
	YamlMapping *m,
	const gchar *key,
	gdouble      fallback,
	gdouble      lo,
	gdouble      hi
){
	YamlNode *n = yaml_mapping_get_member(m, key);
	const gchar *text = (n != NULL && yaml_node_get_node_type(n) == YAML_NODE_SCALAR) ? yaml_node_get_scalar(n) : NULL;
	gchar *end = NULL;
	gdouble v;

	if (text == NULL)
		return fallback;
	v = g_ascii_strtod(text, &end);
	return (end == text || !isfinite(v)) ? fallback : CLAMP(v, lo, hi);
}

static gboolean
yes(
	YamlMapping *m,
	const gchar *key
){
	const gchar *t = yaml_mapping_get_string_member(m, key);

	return g_strcmp0(t, "true") == 0;
}

/* a plain fluid or fuel name (a-z, 0-9, _), as written by the server */
static gchar *
plain_name(
	const gchar *text
){
	const gchar *c;

	if (text == NULL || *text == '\0' || strlen(text) > 48)
		return NULL;
	for (c = text; *c != '\0'; c++)
		if (!g_ascii_islower(*c) && !g_ascii_isdigit(*c) && *c != '_')
			return NULL;
	return g_strdup(text);
}

/**
 * craft_train_load: (skip)
 * @self: the server
 * @rail: the railway (locked)
 * @m: a train's YAML
 *
 * A train as saved: its path must still be track it can stand on, every
 * car a known kind; otherwise it is dropped.
 *
 * Returns: (transfer full) (nullable): the train
 */
Train *
craft_train_load(
	CraftServer  *self,
	CraftRailway *rail,
	YamlMapping  *m
){
	Train *t;
	YamlSequence *seq;
	guint i;
	gdouble id = num(m, "id", 0.0, 0.0, (gdouble)G_MAXUINT32);
	const gchar *owner = yaml_mapping_get_string_member(m, "owner");

	if (id < 1.0 || g_hash_table_contains(rail->trains, GUINT_TO_POINTER((guint)id)))
		return NULL;
	t = train_new(rail);
	rail->next_train--;
	t->id = (guint)id;
	t->owner = (owner != NULL && *owner != '\0' && strlen(owner) <= 16) ? g_strdup(owner) : NULL;
	t->front_u = num(m, "front", 0.0, 0.0, 1000.0);
	t->speed = num(m, "speed", 0.0, 0.0, 60.0);
	t->moving = (num(m, "moving", 1.0, -1.0, 1.0) < 0.0) ? -1 : 1;
	t->reverser = (num(m, "reverser", 1.0, -1.0, 1.0) < 0.0) ? -1 : 1;
	t->throttle = num(m, "throttle", 0.0, 0.0, 1.0);
	t->brake = num(m, "brake", 0.0, 0.0, 1.0);
	t->automatic = yes(m, "automatic");
	t->derailed = yes(m, "derailed");
	t->lights = (guint8)num(m, "lights", 0.0, 0.0, (gdouble)CRAFT_TRAIN_LIGHTS_ALL);
	t->stop = (guint)num(m, "stop", 0.0, 0.0, RAIL_MAX_STOPS);
	{
		const gchar *site = yaml_mapping_get_string_member(m, "site");

		if (t->owner != NULL || site == NULL || !g_ascii_string_to_signed(site, 10, G_MININT64, G_MAXINT64, &t->site, NULL))
			t->site = 0;
		t->touched = yes(m, "touched");
	}

	/* the path: every piece must exist and follow the last */
	seq = yaml_mapping_get_sequence_member(m, "path");
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq) && i < 4096; i++)
	{
		YamlSequence *r = yaml_sequence_get_sequence_element(seq, i);
		PathStep st;

		if (r == NULL || yaml_sequence_get_length(r) < 2)
			break;
		st.seg = (guint)CLAMP(yaml_sequence_get_int_element(r, 0), 0, G_MAXUINT32);
		st.dir = (yaml_sequence_get_int_element(r, 1) < 0) ? -1 : 1;
		if (craft_rail_segment(rail, st.seg) == NULL)
			break;
		g_array_append_val(t->path, st);
	}

	/* the cars */
	seq = yaml_mapping_get_sequence_member(m, "cars");
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq) && t->cars->len < RAIL_MAX_CARS; i++)
	{
		YamlMapping *c = yaml_sequence_get_mapping_element(seq, i);
		gint kind = (c != NULL) ? craft_rolling_stock_table_find(rail->stock, yaml_mapping_get_string_member(c, "kind")) : -1;
		const CraftRollingStock *rs = (kind >= 0) ? craft_rolling_stock_table_get(rail->stock, (guint)kind) : NULL;
		YamlSequence *cargo;
		TrainCar car;
		guint k;

		if (rs == NULL)
		{
			/* a mod's car, and the mod is gone (0.81): said by the caller */
			if (c != NULL)
			{
				const gchar *gone = yaml_mapping_get_string_member(c, "kind");
				gchar *shown = g_strescape(gone != NULL ? gone : "?", NULL);

				if (rail->missing_cars == NULL)
					rail->missing_cars = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
				k = GPOINTER_TO_UINT(g_hash_table_lookup(rail->missing_cars, shown));
				g_hash_table_replace(rail->missing_cars, shown, GUINT_TO_POINTER(k + 1));
			}
			continue;
		}
		memset(&car, 0, sizeof(car));
		car.kind = (guint16)kind;
		car.flipped = yes(c, "flipped");
		car.fit = (guint32)num(c, "fit", 0.0, 0.0, (gdouble)((1u << (CRAFT_TRAIN_FITS * 2)) - 1u));
		car.hurt = num(c, "hurt", 0.0, 0.0, 100.0);
		{
			/* (a bigger tank holds more) */
			CraftRollingStock fit;
			const CraftRollingStock *own = fitted(rs, &car, &fit);

			car.fuel = num(c, "fuel", 0.0, 0.0, MAX(own->tank, own->firebox));
			car.water = num(c, "water", 0.0, 0.0, own->tank);
		}
		car.fluid_mb = num(c, "fluid-mb", 0.0, 0.0, rs->fluid_tank);
		car.fuel_name = plain_name(yaml_mapping_get_string_member(c, "fuel-name"));
		car.fluid = plain_name(yaml_mapping_get_string_member(c, "fluid"));
		if (car.fluid == NULL)
			car.fluid_mb = 0.0;
		car.broken = (guint)num(c, "broken", 0.0, 0.0, RAIL_BROKEN_ALL);
		if (rs->room)
		{
			g_autofree gchar *room = plain_name(yaml_mapping_get_string_member(c, "room"));

			if (room == NULL || !g_ascii_string_to_unsigned(room, 10, 1, G_MAXUINT64, &car.room, NULL))
				car.room = 0;
		}
		if (rs->cargo > 0)
			car.cargo = craft_inventory_new(rs->cargo, self->items);
		cargo = yaml_mapping_get_sequence_member(c, "cargo");
		for (k = 0; car.cargo != NULL && cargo != NULL && k < yaml_sequence_get_length(cargo); k++)
		{
			YamlSequence *r = yaml_sequence_get_sequence_element(cargo, k);
			CraftItemStack st;
			gint64 slot;

			if (r == NULL || yaml_sequence_get_length(r) < 4)
				continue;
			slot = yaml_sequence_get_int_element(r, 0);
			st.item = craft_item_registry_lookup(self->items, yaml_sequence_get_string_element(r, 1));
			st.count = (guint16)CLAMP(yaml_sequence_get_int_element(r, 2), 0, 64);
			st.damage = (guint16)CLAMP(yaml_sequence_get_int_element(r, 3), 0, 65535);
			st.data = (yaml_sequence_get_length(r) > 4) ? (guint16)CLAMP(yaml_sequence_get_int_element(r, 4), 0, 65535) : 0;
			if (slot < 0 || slot >= (gint64)rs->cargo || st.item == CRAFT_ITEM_NONE || st.count == 0)
				continue;
			craft_inventory_set(car.cargo, (guint)slot, &st);
		}
		g_array_append_val(t->cars, car);
	}

	/* the stops */
	seq = yaml_mapping_get_sequence_member(m, "stops");
	for (i = 0; seq != NULL && i < yaml_sequence_get_length(seq) && t->stops->len < RAIL_MAX_STOPS; i++)
	{
		const gchar *text = yaml_sequence_get_string_element(seq, i);
		g_auto(GStrv) parts = (text != NULL) ? g_strsplit(text, ":", 2) : NULL;
		RailStop *stop;

		if (parts == NULL || parts[0] == NULL || !craft_railway_valid_station_name(parts[0]))
			continue;
		stop = g_new0(RailStop, 1);
		stop->station = g_strdup(parts[0]);
		stop->wait = (parts[1] == NULL) ? 10 : (g_strcmp0(parts[1], "full") == 0) ? RAIL_WAIT_FULL
		             : (g_strcmp0(parts[1], "empty") == 0) ? RAIL_WAIT_EMPTY : (gint)CLAMP(g_ascii_strtoll(parts[1], NULL, 10), 0, 3600);
		g_ptr_array_add(t->stops, stop);
	}

	/* standing on track it can stand on, or not at all */
	if (t->cars->len == 0 || t->path->len == 0 || t->front_u > seg_len(rail, g_array_index(t->path, PathStep, 0).seg) + 1e-6 ||
	    !path_extend_back(rail, t, craft_train_length(rail, t)))
	{
		g_message("librecraft: railways.yaml: train %u no longer fits its track; dropped", t->id);
		craft_train_free(t);
		return NULL;
	}
	path_trim(rail, t, craft_train_length(rail, t));
	if (t->stops->len == 0)
		t->automatic = FALSE;
	t->status = g_strdup(t->derailed ? "derailed" : "standing");
	return t;
}

/**
 * craft_train_describe: (skip)
 * @self: the server
 * @rail: the railway (locked)
 * @t: a train
 *
 * Returns: (transfer full): one line about it
 */
gchar *
craft_train_describe(
	CraftServer  *self,
	CraftRailway *rail,
	Train        *t
){
	GString *out = g_string_new(NULL);
	gdouble pos[3] = { 0.0, 0.0, 0.0 };
	gdouble yaw;
	guint i;

	(void)self;
	if (t->cars->len > 0)
		craft_train_car_pose(rail, t, 0, pos, &yaw);
	g_string_append_printf(out, "train %u (%s): ", t->id, t->owner != NULL ? t->owner : "nobody");
	for (i = 0; i < t->cars->len; i++)
	{
		const CraftRollingStock *rs = stock_of(rail, &g_array_index(t->cars, TrainCar, i));

		g_string_append_printf(out, "%s%s", i > 0 ? ", " : "", rs != NULL ? rs->label : "?");
	}
	g_string_append_printf(out, "; at %.0f %.0f %.0f, %.1f blocks/s, %s", pos[0], pos[1], pos[2], t->speed,
	                       t->status != NULL ? t->status : "");
	return g_string_free(out, FALSE);
}

/**
 * craft_railway_portal_html: (skip)
 * @self: the server
 *
 * Returns: (transfer full): the trains and stations as HTML rows for the
 *   portal's Trains page (escaped)
 */
gchar *
craft_railway_portal_html(
	CraftServer *self
){
	CraftRailway *rail = self->railway;
	GString *out = g_string_new(NULL);
	g_autoptr(GPtrArray) trains = NULL;
	GHashTableIter iter;
	gpointer v;
	guint i;

	if (rail == NULL)
		return g_string_free(out, FALSE);
	g_rec_mutex_lock(&rail->lock);
	trains = g_hash_table_get_values_as_ptr_array(rail->trains);
	g_string_append(out, "<h2>Trains</h2>\n");
	if (trains->len == 0)
		g_string_append(out, "<p>No trains yet.</p>\n");
	else
		g_string_append(out, "<table><tr><th>Train</th><th>Owner</th><th>Cars</th><th>Where</th><th>Speed</th><th>Doing</th></tr>\n");
	for (i = 0; i < trains->len; i++)
	{
		Train *t = g_ptr_array_index(trains, i);
		gdouble pos[3] = { 0.0, 0.0, 0.0 };
		gdouble yaw;
		g_autofree gchar *owner = g_markup_escape_text(t->owner != NULL ? t->owner : "", -1);
		g_autofree gchar *status = g_markup_escape_text(t->status != NULL ? t->status : "", -1);
		GString *cars = g_string_new(NULL);
		g_autofree gchar *cars_text = NULL;
		guint c;

		if (t->cars->len > 0)
			craft_train_car_pose(rail, t, 0, pos, &yaw);
		for (c = 0; c < t->cars->len; c++)
		{
			const CraftRollingStock *rs = stock_of(rail, &g_array_index(t->cars, TrainCar, c));

			g_string_append_printf(cars, "%s%s", c > 0 ? ", " : "", rs != NULL ? rs->label : "?");
		}
		cars_text = g_markup_escape_text(cars->str, -1);
		g_string_free(cars, TRUE);
		g_string_append_printf(out, "<tr><td>%u</td><td>%s</td><td>%s</td><td>%.0f %.0f %.0f</td><td>%.1f</td><td>%s</td></tr>\n",
		                       t->id, owner, cars_text, pos[0], pos[1], pos[2], t->speed, status);
	}
	if (trains->len > 0)
		g_string_append(out, "</table>\n");
	g_string_append(out, "<h2>Stations</h2>\n");
	if (g_hash_table_size(rail->stations) == 0)
		g_string_append(out, "<p>No stations yet.</p>\n");
	else
		g_string_append(out, "<table><tr><th>Station</th><th>Where</th><th>Mode</th></tr>\n");
	g_hash_table_iter_init(&iter, rail->stations);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		RailStation *st = v;
		g_autofree gchar *name = g_markup_escape_text(st->name, -1);

		g_string_append_printf(out, "<tr><td>%s</td><td>%d %d %d</td><td>%s</td></tr>\n", name, st->pos[0], st->pos[1], st->pos[2],
		                       st->mode == RAIL_STATION_LOAD ? "load" : st->mode == RAIL_STATION_UNLOAD ? "unload"
		                       : st->mode == RAIL_STATION_BOTH ? "both" : "none");
	}
	if (g_hash_table_size(rail->stations) > 0)
		g_string_append(out, "</table>\n");
	g_rec_mutex_unlock(&rail->lock);
	return g_string_free(out, FALSE);
}
