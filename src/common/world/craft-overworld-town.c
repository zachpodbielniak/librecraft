/* craft-overworld-town.c - city2's settlements: irregular streets, lots and buildings
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The `city` kind (0.56) made every settlement a square of streets 44
 * blocks apart, with boxes for buildings.  `city2` (0.67) keeps its
 * cells, roads between them and building insides (craft-overworld-city.c)
 * and plans the settlement itself here:
 *
 *   where      a settlement stands off its cell's centre, so towns are not
 *              on a lattice, and the highways bend to meet them.
 *   streets    are spaced unevenly, and wider for the avenues.  A plan is
 *              made in "street space", where every street is straight; the
 *              world's streets follow the curve of the avenue they run
 *              beside (town_road_ns(), town_road_ew()).
 *   outline    a block belongs to the settlement when it is inside a lobed
 *              ellipse, so the edge is ragged and no two are alike.
 *   blocks     some neighbours grow together (the street between them is
 *              missing, which makes T-junctions); some are parks, plazas,
 *              car parks or sports fields.
 *   lots       a block is halved until its pieces are lot sized; each looks
 *              at a street it touches, whichever way that is.
 *   buildings  L, T and U shapes, cut corners, towers that step back as
 *              they rise, hip roofs that follow any of them.
 *
 * All of it is a pure function of the recipe, the seed and the position.
 * A plan is made once per settlement and never changes, so any thread may
 * read it without a lock.
 */

#include "craft-overworld-city-private.h"

#include <math.h>
#include <string.h>

#define TOWN_BLEND_NEAR (64)   /* how far from a settlement its level ground reaches into the land */
#define TOWN_FAR        (4096) /* town_outside(): not near this settlement at all */
#define MAX_PARTS       (48)

/* ========================================================================
 * the plan
 * ======================================================================== */

/* one axis: street middles either side of the avenue at 0 */
static gint
plan_streets(
	const OwCity *city,
	CityClass     cls,
	guint32       hash,
	guint32       salt,
	gint         *pos,
	gint         *half
){
	/* spacings around the recipe's pitch, tighter near the middle */
	static const gfloat spread[] = { 0.74f, 0.86f, 1.0f, 1.0f, 1.14f, 1.34f, 1.6f };
	gint side[2][TOWN_MAX / 2];
	gint n_side[2] = { 0, 0 };
	gint limit = (cls == CITY_COMPOUND) ? city->radius[cls] : (gint)((gfloat)city->radius[cls] * 1.4f);
	gint n = 0;
	gint s;
	gint i;

	for (s = 0; s < 2; s++)
	{
		gint at = 0;

		while (n_side[s] < TOWN_MAX / 2)
		{
			guint32 h = ow_hash(n_side[s], (gint)salt + s, 0x57, hash);
			gfloat k = (cls == CITY_COMPOUND) ? 1.0f : spread[h % G_N_ELEMENTS(spread)];
			gint step;

			if (at < limit / 3 && k > 1.2f)
				k = 0.8f;
			step = MAX(26, (gint)lroundf((gfloat)city->pitch[cls] * k));
			if (n_side[s] > 0 && at + step > limit)
				break;
			at += step;
			side[s][n_side[s]++] = at;
		}
	}
	for (i = n_side[0] - 1; i >= 0; i--)
		pos[n++] = -side[0][i];
	pos[n++] = 0;
	for (i = 0; i < n_side[1]; i++)
		pos[n++] = side[1][i];
	/* widths: the avenue and, in a city, another now and then are broad */
	for (i = 0; i < n; i++)
	{
		guint32 h = ow_hash(i, (gint)salt + 7, 0x3d, hash);

		half[i] = 3;
		if (cls == CITY_METRO && (pos[i] == 0 || (h % 5u) == 0))
			half[i] = 5;
		else if (cls == CITY_VILLAGE && pos[i] != 0)
			half[i] = 2;
	}
	return n - 1;
}

static CityZone
plan_zone(
	CityClass cls,
	guint32   hash,
	gfloat    x,
	gfloat    z,
	gfloat    r,          /* 0 at the middle, 1 at the outline */
	gboolean  on_avenue,
	guint32   h
){
	gfloat edge = r + 0.16f * (ow_unit(h * 2654435761u) - 0.5f);

	if (cls == CITY_VILLAGE)
		return ZONE_VILLAGE;
	if (cls == CITY_COMPOUND)
		return ZONE_COMPOUND;
	/* industry fills a wedge of the outer town, downwind */
	if (edge > 0.45f && (hash & 0x300u) != 0)
	{
		gfloat want = ow_unit(ow_hash(3, 0x1d, 5, hash)) * 6.2831853f;
		gfloat d = fabsf(atan2f(z, x) + 3.14159265f - want);

		d = MIN(d, 6.2831853f - d);
		if (d < 0.5f)
			return ZONE_INDUSTRIAL;
	}
	if (edge < ((cls == CITY_METRO) ? 0.36f : 0.3f))
		return ZONE_DOWNTOWN;
	/* shops line the avenues further out than they fill the blocks behind */
	if (edge < ((cls == CITY_METRO) ? 0.55f : 0.48f) || (on_avenue && edge < 0.82f))
		return ZONE_COMMERCIAL;
	return ZONE_SUBURB;
}

static TownUse
plan_use(
	CityZone zone,
	gboolean middle,
	guint32  h
){
	gfloat u = ow_unit(h);

	/* the blocks round the first crossing are always built: the market is there */
	if (middle || zone == ZONE_COMPOUND || zone == ZONE_INDUSTRIAL)
		return TOWN_BUILT;
	if (zone == ZONE_DOWNTOWN)
		return (u < 0.07f) ? TOWN_PLAZA : (u < 0.13f) ? TOWN_PARK : (u < 0.19f) ? TOWN_CAR_PARK : TOWN_BUILT;
	if (zone == ZONE_COMMERCIAL)
		return (u < 0.05f) ? TOWN_PARK : (u < 0.13f) ? TOWN_CAR_PARK : TOWN_BUILT;
	if (zone == ZONE_SUBURB)
		return (u < 0.08f) ? TOWN_PARK : (u < 0.13f) ? TOWN_FIELD : TOWN_BUILT;
	return (u < 0.12f) ? TOWN_PARK : TOWN_BUILT;
}

/*
 * town_plan_new:
 * @city: the recipe
 * @cls: the settlement's class (a village or larger)
 * @hash: its hash
 *
 * Plans a settlement: its streets, which blocks are in it, their zones
 * and what they are for.
 *
 * Returns: (transfer full): the plan; it never changes after this
 */
TownPlan *
town_plan_new(
	OwCity    *city,
	CityClass  cls,
	guint32    hash
){
	TownPlan *p = g_new0(TownPlan, 1);
	gfloat stretch = 0.78f + 0.44f * ow_unit(ow_hash(1, 0x57e, 2, hash));
	gfloat p2 = 6.2831853f * ow_unit(ow_hash(2, 0x57e, 3, hash));
	gfloat p3 = 6.2831853f * ow_unit(ow_hash(3, 0x57e, 4, hash));
	gfloat radius = (gfloat)city->radius[cls];
	gint c0 = 0;
	gint r0 = 0;
	gint i;
	gint j;

	/* 1. the streets */
	p->nx = plan_streets(city, cls, hash, 0x100, p->x, p->hx);
	p->nz = plan_streets(city, cls, hash, 0x200, p->z, p->hz);
	p->pitch = city->pitch[cls];
	while (p->x[c0] != 0)
		c0++;
	while (p->z[r0] != 0)
		r0++;

	/* 2. the outline: a block is in when its middle is inside a lobed ellipse */
	p->blocks = g_new0(TownBlock, (gsize)(p->nx * p->nz));
	for (i = 0; i < TOWN_MAX; i++)
		for (j = 0; j < TOWN_MAX; j++)
			p->owner[i][j] = TOWN_NONE;
	for (i = 0; i < p->nx; i++)
		for (j = 0; j < p->nz; j++)
		{
			gfloat mx = 0.5f * (gfloat)(p->x[i] + p->x[i + 1]);
			gfloat mz = 0.5f * (gfloat)(p->z[j] + p->z[j + 1]);
			gfloat th = atan2f(mz, mx);
			gfloat rim = radius * (1.0f + 0.3f * sinf(2.0f * th + p2) + 0.2f * sinf(3.0f * th + p3));
			gfloat r = hypotf(mx * stretch, mz / stretch) / rim;
			gboolean middle = (i == c0 || i == c0 - 1) && (j == r0 || j == r0 - 1);
			guint32 h = ow_hash(i - c0, 0xb10c, j - r0, hash);
			TownBlock *b;

			if (!middle && cls != CITY_COMPOUND && r > 1.0f)
				continue;
			b = &p->blocks[p->n_blocks];
			b->i0 = b->i1 = (gint8)i;
			b->j0 = b->j1 = (gint8)j;
			b->hash = h;
			b->zone = (guint8)plan_zone(cls, hash, mx, mz, r, i == c0 || i == c0 - 1 || j == r0 || j == r0 - 1, h);
			b->use = (guint8)plan_use((CityZone)b->zone, middle, h);
			p->owner[i][j] = (guint16)p->n_blocks++;
			p->extent = MAX(p->extent, MAX(MAX(ABS(p->x[i]), ABS(p->x[i + 1])), MAX(ABS(p->z[j]), ABS(p->z[j + 1]))));
		}
	p->extent += STREET_HALF + 3;

	/* 3. neighbours that grew together, never across an avenue */
	for (i = 0; cls != CITY_COMPOUND && i < p->nx; i++)
		for (j = 0; j < p->nz; j++)
		{
			TownBlock *b;
			gint i2;
			gint j2;
			guint16 other;

			if (p->owner[i][j] == TOWN_NONE)
				continue;
			b = &p->blocks[p->owner[i][j]];
			if (b->i0 != b->i1 || b->j0 != b->j1 || ((b->hash >> 11) % 100u) >= 45u)
				continue;
			i2 = i + ((b->hash & 0x4000000u) ? 1 : 0);
			j2 = j + ((b->hash & 0x4000000u) ? 0 : 1);
			if (i2 >= p->nx || j2 >= p->nz || (i2 > i && p->x[i2] == 0) || (j2 > j && p->z[j2] == 0))
				continue;
			other = p->owner[i2][j2];
			if (other == TOWN_NONE || p->blocks[other].zone != b->zone || p->blocks[other].i0 != p->blocks[other].i1 ||
			    p->blocks[other].j0 != p->blocks[other].j1)
				continue;
			p->blocks[other].i0 = p->blocks[other].i1 = -1;    /* gone: never drawn */
			b->i1 = (gint8)i2;
			b->j1 = (gint8)j2;
			p->owner[i2][j2] = p->owner[i][j];
		}
	/* 5. what is under it (0.69) */
	p->hash = hash;
	town_under_plan(p, cls);
	return p;
}

void
town_plan_free(
	TownPlan *plan
){
	if (plan == NULL)
		return;
	g_free(plan->blocks);
	g_free(plan);
}

/* moves a cell's settlement off the lattice, as far as the cell leaves room for */
void
town_centre(
	OwCity   *city,
	CityCell *cell
){
	gint extent = (cell->plan != NULL) ? cell->plan->extent : (cell->cls == CITY_RURAL) ? RURAL_REACH : 0;
	gint room = MIN(120, city->cell / 2 - extent - TOWN_BLEND_NEAR - 72);

	/* the origin's town stays: a new player starts in it */
	if (cell->cls == CITY_WILD || room <= 0 || (cell->ci == 0 && cell->cj == 0))
		return;
	cell->cx += (gint)(ow_hash(cell->ci, 0x0ff1, cell->cj, cell->hash) % (guint)(2 * room + 1)) - room;
	cell->cz += (gint)(ow_hash(cell->ci, 0x0ff2, cell->cj, cell->hash) % (guint)(2 * room + 1)) - room;
}

/* ========================================================================
 * curves: the world and street space
 * ======================================================================== */

/* how far a road from @from to @to has moved sideways, @t of the way along;
 * it leaves and arrives straight, with a bend of its own between */
static gint
curve(
	gint    from,
	gint    to,
	gfloat  t,
	guint32 h
){
	gfloat s = sinf(3.14159265f * t);
	gfloat bend = (ow_unit(h) - 0.5f) * 44.0f;

	return from + (gint)lroundf((gfloat)(to - from) * city_smooth(t) + bend * s * s * sinf(6.2831853f * t + 6.2831853f * ow_unit(h * 31u + 7u)));
}

/* the winding of a settlement's own streets, @d blocks along from its
 * middle: it dies out toward the next one, @span away */
static gint
winding(
	const CityCell *cell,
	gint            d,
	gint            span,
	guint32         salt
){
	guint32 h;
	gfloat len;
	gfloat fade;

	if (cell->plan == NULL || cell->cls == CITY_COMPOUND)
		return 0;
	h = ow_hash(1, (gint)salt, 2, cell->hash);
	len = 150.0f + 90.0f * ow_unit(h);
	fade = 1.0f - city_smooth(MIN(1.0f, (gfloat)ABS(d) / (0.5f * (gfloat)MAX(1, span))));
	return (gint)lroundf(((h & 0x80u) ? 11.0f : -11.0f) * fade * sinf(6.2831853f * (gfloat)d / len));
}

/*
 * town_road_ns:
 * @ow: the overworld
 * @cell: a cell
 * @z: block Z, no further than the next cells' settlements
 *
 * Returns: the block X of the north-south road through @cell at @z.  It
 *   passes through this settlement's middle and its neighbours'.
 */
gint
town_road_ns(
	CraftOverworld *ow,
	const CityCell *cell,
	gint            z
){
	CityCell o;
	const CityCell *a = cell;
	const CityCell *b = &o;

	city_cell_info(ow, cell->ci, cell->cj + ((z >= cell->cz) ? 1 : -1), &o);
	if (z < cell->cz)
	{
		a = &o;
		b = cell;
	}
	return curve(a->cx, b->cx, (gfloat)(z - a->cz) / (gfloat)MAX(1, b->cz - a->cz),
	             ow_hash(a->ci, 0x4ad5, a->cj, ow->seed ^ 0x4ad50u)) +
	       winding(a, z - a->cz, b->cz - a->cz, 0x4ad5) + winding(b, z - b->cz, b->cz - a->cz, 0x4ad5);
}

/* the block Z of the east-west road through @cell at @x (see town_road_ns()) */
gint
town_road_ew(
	CraftOverworld *ow,
	const CityCell *cell,
	gint            x
){
	CityCell o;
	const CityCell *a = cell;
	const CityCell *b = &o;

	city_cell_info(ow, cell->ci + ((x >= cell->cx) ? 1 : -1), cell->cj, &o);
	if (x < cell->cx)
	{
		a = &o;
		b = cell;
	}
	/* beside an endless line a road runs as the line does, without bends of its own (0.75) */
	if (cell->line)
		return a->cz + (gint)lroundf((gfloat)(b->cz - a->cz) * city_smooth((gfloat)(x - a->cx) / (gfloat)MAX(1, b->cx - a->cx)));
	return curve(a->cz, b->cz, (gfloat)(x - a->cx) / (gfloat)MAX(1, b->cx - a->cx),
	             ow_hash(a->ci, 0x4ae7, a->cj, ow->seed ^ 0x4ae70u)) +
	       winding(a, x - a->cx, b->cx - a->cx, 0x4ae7) + winding(b, x - b->cx, b->cx - a->cx, 0x4ae7);
}

/* a world column in street space */
void
town_to_street(
	CraftOverworld *ow,
	const CityCell *cell,
	gint            x,
	gint            z,
	gint           *sx,
	gint           *sz
){
	*sx = x - town_road_ns(ow, cell, z);
	*sz = z - town_road_ew(ow, cell, x);
}

/* the world column nearest a point of street space (the curves are gentle:
 * a few rounds settle it) */
static void
from_street(
	CraftOverworld *ow,
	const CityCell *cell,
	gint            sx,
	gint            sz,
	gint           *x,
	gint           *z
){
	gint i;

	*x = cell->cx + sx;
	*z = cell->cz + sz;
	for (i = 0; i < 4; i++)
	{
		gint nx = town_road_ns(ow, cell, *z) + sx;
		gint nz = town_road_ew(ow, cell, *x) + sz;

		*x = nx;
		*z = nz;
	}
}

/* a block's ground in street space, inside the sidewalks round it */
static void
block_rect(
	const TownPlan  *p,
	const TownBlock *b,
	gint            *x0,
	gint            *z0,
	gint            *x1,
	gint            *z1
){
	*x0 = p->x[b->i0] + p->hx[b->i0] + 3;
	*x1 = p->x[b->i1 + 1] - p->hx[b->i1 + 1] - 3;
	*z0 = p->z[b->j0] + p->hz[b->j0] + 3;
	*z1 = p->z[b->j1 + 1] - p->hz[b->j1 + 1] - 3;
}

/* the column of blocks @s is in: -1 before the first street, n after the last */
static gint
interval(
	const gint *pos,
	gint        n,
	gint        s
){
	gint i = -1;

	while (i < n && s >= pos[i + 1])
		i++;
	return i;
}

static guint16
owner_at(
	const TownPlan *p,
	gint            i,
	gint            j
){
	return (i < 0 || j < 0 || i >= p->nx || j >= p->nz) ? TOWN_NONE : p->owner[i][j];
}

/*
 * outside:
 *
 * How far a point of street space is from the settlement: 0 on its
 * streets, sidewalks and blocks, else the distance to the nearest
 * (TOWN_FAR when it is far off).
 */
static gint
outside(
	const TownPlan *p,
	gint            sx,
	gint            sz
){
	gint best = TOWN_FAR;
	gint ci;
	gint cj;
	gint i;
	gint j;

	if (MAX(ABS(sx), ABS(sz)) > p->extent + TOWN_BLEND_NEAR + 2)
		return TOWN_FAR;
	ci = interval(p->x, p->nx, sx);
	cj = interval(p->z, p->nz, sz);
	/* streets are at least 26 apart: three blocks away is past the blend */
	for (i = ci - 3; i <= ci + 3; i++)
		for (j = cj - 3; j <= cj + 3; j++)
		{
			gint dx;
			gint dz;

			if (owner_at(p, i, j) == TOWN_NONE)
				continue;
			dx = MAX(p->x[i] - p->hx[i] - 2 - sx, sx - (p->x[i + 1] + p->hx[i + 1] + 2));
			dz = MAX(p->z[j] - p->hz[j] - 2 - sz, sz - (p->z[j + 1] + p->hz[j + 1] + 2));
			best = MIN(best, MAX(0, MAX(dx, dz)));
			if (best == 0)
				return 0;
		}
	return best;
}

gint
town_outside(
	CraftOverworld *ow,
	const CityCell *cell,
	gint            x,
	gint            z
){
	gint sx;
	gint sz;

	/* a cheap look first: the curves never move a road this far near its middle */
	if (MAX(ABS(x - cell->cx), ABS(z - cell->cz)) > cell->plan->extent + TOWN_BLEND_NEAR + 72)
		return TOWN_FAR;
	town_to_street(ow, cell, x, z, &sx, &sz);
	return outside(cell->plan, sx, sz);
}

/* whether plants, trees and structures keep off: parks let them in */
gboolean
town_claims(
	CraftOverworld *ow,
	const CityCell *cell,
	gint            x,
	gint            z,
	gint            margin
){
	const TownPlan *p = cell->plan;
	gint sx;
	gint sz;
	gint x0;
	gint z0;
	gint x1;
	gint z1;
	guint16 o;

	if (MAX(ABS(x - cell->cx), ABS(z - cell->cz)) > p->extent + 72 + margin)
		return FALSE;
	town_to_street(ow, cell, x, z, &sx, &sz);
	if (outside(p, sx, sz) > margin)
		return FALSE;
	o = owner_at(p, interval(p->x, p->nx, sx), interval(p->z, p->nz, sz));
	if (o == TOWN_NONE || p->blocks[o].use != TOWN_PARK)
		return TRUE;
	block_rect(p, &p->blocks[o], &x0, &z0, &x1, &z1);
	margin = MIN(margin, 4) + 1;
	/* not on the paths across it */
	if (ABS(sx - (x0 + x1) / 2) <= margin || ABS(sz - (z0 + z1) / 2) <= margin)
		return TRUE;
	return sx < x0 + margin || sx > x1 - margin || sz < z0 + margin || sz > z1 - margin;
}

/* ========================================================================
 * streets
 * ======================================================================== */

typedef struct
{
	gboolean road;        /* asphalt */
	gboolean walk;        /* sidewalk */
	gboolean cross;       /* a crossing's box */
	guint    arms;        /* the streets that meet at it: 1 north, 2 south, 4 west, 8 east */
	gboolean zebra_ns;    /* a crosswalk over a north-south street */
	gboolean zebra_ew;
	gboolean line_ns;     /* the painted middle of one */
	gboolean line_ew;
	gboolean avenue;
	gboolean kerbside;    /* the sidewalk's edge away from the road's: lamps stand here */
	gboolean corner;
	gint     along;       /* along the street */
	gint     fx, fz;      /* toward the road */
} StreetPoint;

/* is there a street between blocks @a and @b?  Some at the town's edge (@edge:
 * not on an avenue) back onto the country instead */
static gboolean
street_between(
	const TownPlan *p,
	guint16         a,
	guint16         b,
	gboolean        edge
){
	const TownBlock *k;

	if (a == b)
		return FALSE;
	if (!edge || (a != TOWN_NONE && b != TOWN_NONE))
		return TRUE;
	k = &p->blocks[(a != TOWN_NONE) ? a : b];
	return k->zone == ZONE_COMPOUND || ((k->hash >> 18) % 100u) >= 60u;
}

/* is there a street on line @i between rows @j and @j + 1 (north-south)? */
static gboolean
segment_ns(
	const TownPlan *p,
	gint            i,
	gint            j
){
	return street_between(p, owner_at(p, i - 1, j), owner_at(p, i, j), p->x[i] != 0);
}

static gboolean
segment_ew(
	const TownPlan *p,
	gint            i,
	gint            j
){
	return street_between(p, owner_at(p, i, j - 1), owner_at(p, i, j), p->z[j] != 0);
}

/* the same by axis (0: north-south, line @line, between crossings @j and
 * @j + 1; 1: east-west) */
gboolean
town_segment(
	const TownPlan *p,
	guint           axis,
	gint            line,
	gint            j
){
	return (axis == 0) ? segment_ns(p, line, j) : segment_ew(p, j, line);
}

/* the street line whose asphalt or sidewalk @s is on, or -1 */
gint
town_line_near(
	const gint *pos,
	const gint *half,
	gint        n,
	gint        s
){
	gint i;

	for (i = 0; i <= n; i++)
		if (ABS(s - pos[i]) <= half[i] + 2)
			return i;
	return -1;
}

/* what the streets make of a point of street space; FALSE when nothing */
static gboolean
street_point(
	const TownPlan *p,
	gint            sx,
	gint            sz,
	StreetPoint    *o
){
	gint i;
	gint j;
	gint dx;
	gint dz;

	memset(o, 0, sizeof *o);
	if (MAX(ABS(sx), ABS(sz)) > p->extent)
		return FALSE;
	i = town_line_near(p->x, p->hx, p->nx, sx);
	j = town_line_near(p->z, p->hz, p->nz, sz);
	if (i < 0 && j < 0)
		return FALSE;
	dx = (i >= 0) ? sx - p->x[i] : 0;
	dz = (j >= 0) ? sz - p->z[j] : 0;

	/* 1. a crossing: open toward the streets that are there, sidewalk toward the rest */
	if (i >= 0 && j >= 0)
	{
		gint hx = p->hx[i];
		gint hz = p->hz[j];

		o->arms = (segment_ns(p, i, j - 1) ? 1u : 0u) | (segment_ns(p, i, j) ? 2u : 0u) |
		          (segment_ew(p, i - 1, j) ? 4u : 0u) | (segment_ew(p, i, j) ? 8u : 0u);
		if (o->arms == 0)
			return FALSE;
		o->cross = TRUE;
		o->avenue = p->x[i] == 0 || p->z[j] == 0;
		if (ABS(dx) <= hx && ABS(dz) <= hz)
			o->road = TRUE;
		else if (ABS(dx) <= hx)
			o->zebra_ns = (o->arms & ((dz < 0) ? 1u : 2u)) != 0;
		else if (ABS(dz) <= hz)
			o->zebra_ew = (o->arms & ((dx < 0) ? 4u : 8u)) != 0;
		else
		{
			o->corner = ABS(dx) == hx + 2 && ABS(dz) == hz + 2;
			o->fx = (dx < 0) ? 1 : -1;
		}
		o->road = o->road || o->zebra_ns || o->zebra_ew;
		o->walk = !o->road;
		return TRUE;
	}
	/* 2. along a street */
	if (i >= 0)
	{
		if (!segment_ns(p, i, interval(p->z, p->nz, sz)))
			return FALSE;
		o->road = ABS(dx) <= p->hx[i];
		o->line_ns = dx == 0;
		o->avenue = p->x[i] == 0;
		o->kerbside = ABS(dx) == p->hx[i] + 2;
		o->along = sz;
		o->fx = (dx < 0) ? 1 : -1;
	}
	else
	{
		if (!segment_ew(p, interval(p->x, p->nx, sx), j))
			return FALSE;
		o->road = ABS(dz) <= p->hz[j];
		o->line_ew = dz == 0;
		o->avenue = p->z[j] == 0;
		o->kerbside = ABS(dz) == p->hz[j] + 2;
		o->along = sx;
		o->fz = (dz < 0) ? 1 : -1;
	}
	o->walk = !o->road;
	return TRUE;
}

gboolean
town_is_street(
	CraftOverworld *ow,
	const CityCell *cell,
	gint            x,
	gint            z
){
	StreetPoint pt;
	gint sx;
	gint sz;

	town_to_street(ow, cell, x, z, &sx, &sz);
	return street_point(cell->plan, sx, sz, &pt);
}

static guint16
street_surface(
	OwCity            *city,
	CityClass          cls,
	const StreetPoint *o
){
	gboolean busy = cls == CITY_TOWN || cls == CITY_METRO;

	if (o->walk)
		return city->sidewalk;
	if (busy && o->zebra_ns)
		return city->crosswalk;
	if (busy && o->zebra_ew)
		return city->crosswalk_ew;
	if (o->line_ns)
		return o->avenue ? city->line_yellow_ns : city->line_white_ns;
	if (o->line_ew)
		return o->avenue ? city->line_yellow : city->line_white;
	return city->asphalt;
}

/* lamps, signals, hydrants and mailboxes on the sidewalks */
static void
street_objects(
	OwChunk           *c,
	OwCity            *city,
	const CityCell    *cell,
	const StreetPoint *o,
	gint               x,
	gint               y,
	gint               z
){
	guint32 h = ow_hash(x, 0x57f, z, c->ow->seed ^ 0x57f0u);

	if (cell->cls == CITY_COMPOUND)
		return;
	if (o->corner)
	{
		guint arms = (o->arms & 1u) + ((o->arms >> 1) & 1u) + ((o->arms >> 2) & 1u) + ((o->arms >> 3) & 1u);
		guint16 id = (cell->cls != CITY_VILLAGE && o->avenue) ? city->traffic_light : city->stop_sign;

		if (arms >= 3 && id != LRG_VOXEL_AIR)
			ow_set_state(c, x, y, z, id, city_faced(city, id, o->fx, 0, 0));
		return;
	}
	if (!o->kerbside)
		return;
	if ((((o->along % 13) + 13) % 13) == 6)
	{
		ow_set(c, x, y, z, city->lamp_post);
		ow_set(c, x, y + 1, z, city->lamp_post);
		ow_set(c, x, y + 2, z, city->street_light);
	}
	else if ((h % 47u) == 0)
		ow_set(c, x, y, z, city->hydrant);
	else if (cell->cls != CITY_METRO && (h % 53u) == 1 && city->mailbox != LRG_VOXEL_AIR)
		ow_set_state(c, x, y, z, city->mailbox, city_faced(city, city->mailbox, o->fx, o->fz, 0));
	else if (cell->cls != CITY_VILLAGE && (h % 61u) == 2 && city->bench != LRG_VOXEL_AIR)
		ow_set_state(c, x, y, z, city->bench, city_faced(city, city->bench, o->fx, o->fz, 0));
}

/* ========================================================================
 * lots
 * ======================================================================== */

typedef struct
{
	gint x0, z0, x1, z1;
} Part;

/* the largest a lot of a zone gets before it is halved again, and the least */
static void
lot_limits(
	CityZone zone,
	gint    *most,
	gint    *least
){
	switch (zone)
	{
	case ZONE_DOWNTOWN:   *most = 38; *least = 15; break;
	case ZONE_COMMERCIAL: *most = 33; *least = 14; break;
	case ZONE_INDUSTRIAL: *most = 56; *least = 26; break;
	case ZONE_COMPOUND:   *most = 20; *least = 14; break;
	case ZONE_VILLAGE:    *most = 23; *least = 13; break;
	default:              *most = 21; *least = 12; break;
	}
}

/*
 * block_lots:
 *
 * Cuts a built block into lots: halves it (off centre, by hash) across
 * its longer side until every piece is lot sized, then turns each to a
 * street it touches.  A piece no street touches is a yard.  Lots are
 * world rectangles, drawn in from where the streets round them curve.
 *
 * Returns: how many
 */
static guint
block_lots(
	CraftOverworld  *ow,
	const CityCell  *cell,
	const TownBlock *b,
	CityLot         *out,
	guint            max
){
	const TownPlan *p = cell->plan;
	Part stack[MAX_PARTS];
	guint n_stack = 1;
	guint n = 0;
	guint32 turn = b->hash;
	Part whole;
	gint most;
	gint least;

	block_rect(p, b, &whole.x0, &whole.z0, &whole.x1, &whole.z1);
	lot_limits((CityZone)b->zone, &most, &least);
	/* half of downtown's blocks are cut coarser: room for towers */
	if (b->zone == ZONE_DOWNTOWN && (b->hash & 0x40000000u))
	{
		most += 20;
		least += 15;
	}
	stack[0] = whole;
	while (n_stack > 0 && n < max)
	{
		Part q = stack[--n_stack];
		gint w = q.x1 - q.x0 + 1;
		gint d = q.z1 - q.z0 + 1;
		CityLot *l;
		gint sides[4];
		guint n_sides = 0;
		gint x;
		gint z;
		gint k;
		gint lo;
		gint hi;

		turn = ow_hash(q.x0, 0x5b11 + (gint)n_stack, q.z0, turn);
		/* 1. too big: halve it across the longer side */
		if (MAX(w, d) > most && MAX(w, d) >= 2 * least && n_stack + 2 <= MAX_PARTS)
		{
			gint len = MAX(w, d);
			gint at = CLAMP((gint)((gfloat)len * (0.36f + 0.28f * ow_unit(turn))), least, len - least);
			Part r = q;

			if (w >= d)
			{
				q.x1 = q.x0 + at - 1;
				r.x0 = q.x1 + 1;
			}
			else
			{
				q.z1 = q.z0 + at - 1;
				r.z0 = q.z1 + 1;
			}
			stack[n_stack++] = r;
			stack[n_stack++] = q;
			continue;
		}

		/* 2. where it is in the world: inside the curves along all of it */
		from_street(ow, cell, (q.x0 + q.x1) / 2, (q.z0 + q.z1) / 2, &x, &z);
		l = &out[n];
		memset(l, 0, sizeof *l);
		lo = G_MAXINT;
		hi = G_MININT;
		for (k = -1; k <= 1; k++)
		{
			gint road = town_road_ns(ow, cell, z + k * (d / 2));

			lo = MIN(lo, road);
			hi = MAX(hi, road);
		}
		l->x0 = q.x0 + hi;
		l->x1 = q.x1 + lo;
		lo = G_MAXINT;
		hi = G_MININT;
		for (k = -1; k <= 1; k++)
		{
			gint road = town_road_ew(ow, cell, x + k * (w / 2));

			lo = MIN(lo, road);
			hi = MAX(hi, road);
		}
		l->z0 = q.z0 + hi;
		l->z1 = q.z1 + lo;
		if (l->x1 - l->x0 < 7 || l->z1 - l->z0 < 7)
			continue;

		/* 3. which way it looks: a street it touches, by hash */
		if (q.z0 == whole.z0 && segment_ew(p, b->i0, b->j0) && segment_ew(p, b->i1, b->j0))
			sides[n_sides++] = 0;
		if (q.z1 == whole.z1 && segment_ew(p, b->i0, b->j1 + 1) && segment_ew(p, b->i1, b->j1 + 1))
			sides[n_sides++] = 1;
		if (q.x0 == whole.x0 && segment_ns(p, b->i0, b->j0) && segment_ns(p, b->i0, b->j1))
			sides[n_sides++] = 2;
		if (q.x1 == whole.x1 && segment_ns(p, b->i1 + 1, b->j0) && segment_ns(p, b->i1 + 1, b->j1))
			sides[n_sides++] = 3;
		l->yard = n_sides == 0;
		k = (n_sides > 0) ? sides[(turn >> 5) % n_sides] : 0;
		l->dirz = (k == 0) ? 1 : (k == 1) ? -1 : 0;
		l->dirx = (k == 2) ? 1 : (k == 3) ? -1 : 0;
		l->zone = (CityZone)b->zone;
		l->hash = ow_hash(q.x0, 0x107, q.z0, cell->hash ^ b->hash);
		l->ground = cell->base;
		/* the line's own ground (0.75) */
		if (craft_overworld_line_takes(ow, cell, l))
			continue;
		n++;
	}
	return n;
}

/* ========================================================================
 * open blocks
 * ======================================================================== */

/* a column of a block that is not built on (or the ground between buildings) */
static void
block_ground(
	OwChunk         *c,
	OwCity          *city,
	const CityCell  *cell,
	const TownBlock *b,
	gint             x,
	gint             z,
	gint             sx,
	gint             sz
){
	gint x0;
	gint z0;
	gint x1;
	gint z1;
	gint y = cell->base;
	gint px;
	gint pz;
	gboolean edge;
	guint32 h = ow_hash(x, 0x9a4c, z, c->ow->seed ^ 0x9a40u);

	block_rect(cell->plan, b, &x0, &z0, &x1, &z1);
	px = ABS(sx - (x0 + x1) / 2);
	pz = ABS(sz - (z0 + z1) / 2);
	edge = sx == x0 || sx == x1 || sz == z0 || sz == z1;
	if (b->use == TOWN_PARK || b->use == TOWN_PLAZA)
	{
		/* what stands in the middle is square to the world: street space steps
		 * sideways where the streets bend, which would leave a gap in a pool's rim */
		gint wx;
		gint wz;

		from_street(c->ow, cell, (x0 + x1) / 2, (z0 + z1) / 2, &wx, &wz);
		if (MAX(ABS(x - wx), ABS(z - wz)) <= 5)
		{
			px = ABS(x - wx);
			pz = ABS(z - wz);
		}
		else if (MAX(px, pz) <= 5)
			px = pz = 6;
	}
	switch ((TownUse)b->use)
	{
	case TOWN_PARK:
		/* paths across, meeting round a pond or a bandstand; the trees and
		 * plants of the land's own biome grow in it (town_claims()) */
		if (MAX(px, pz) <= 5)
		{
			if (MAX(px, pz) <= 3 && (b->hash & 0x40u))
			{
				ow_set(c, x, y, z, (MAX(px, pz) == 3) ? city->stone_bricks : c->ow->b_water);
				if (MAX(px, pz) < 3)
					ow_set(c, x, y - 1, z, city->stone_bricks);
			}
			else
				ow_set(c, x, y, z, city->gravel);
			if (MAX(px, pz) == 5 && MIN(px, pz) == 2 && city->bench != LRG_VOXEL_AIR)
				ow_set_state(c, x, y + 1, z, city->bench, city_faced(city, city->bench,
				             (px == 5) ? ((sx > (x0 + x1) / 2) ? -1 : 1) : 0, (pz == 5) ? ((sz > (z0 + z1) / 2) ? -1 : 1) : 0, 0));
		}
		else if (px <= 1 || pz <= 1)
			ow_set(c, x, y, z, city->gravel);
		else if (edge && px > 3 && pz > 3)
			ow_set(c, x, y + 1, z, city->fence);
		break;
	case TOWN_PLAZA:
		ow_set(c, x, y, z, ((sx + sz) & 3) ? city->sidewalk : city->stone_bricks);
		if (MAX(px, pz) == 3)
			ow_set(c, x, y + 1, z, city->stone_bricks);
		else if (MAX(px, pz) < 3)
		{
			ow_set(c, x, y, z, city->stone_bricks);
			ow_set(c, x, y + 1, z, (px == 0 && pz == 0) ? city->stone_bricks : c->ow->b_water);
			if (px == 0 && pz == 0)
			{
				ow_set(c, x, y + 2, z, city->stone_bricks);
				ow_set(c, x, y + 3, z, city->stone_bricks);
			}
		}
		else if ((px % 8) == 6 && (pz % 8) == 6)
		{
			ow_set(c, x, y + 1, z, city->lamp_post);
			ow_set(c, x, y + 2, z, city->lamp_post);
			ow_set(c, x, y + 3, z, city->street_light);
		}
		else if ((px % 8) == 2 && (pz % 8) == 6 && city->bench != LRG_VOXEL_AIR)
			ow_set_state(c, x, y + 1, z, city->bench, city_faced(city, city->bench, 0, (sz > (z0 + z1) / 2) ? -1 : 1, 0));
		break;
	case TOWN_CAR_PARK:
		/* bays both sides of a lane, every 14 rows; lamps between */
		{
			gint row = (sz - z0) % 14;

			ow_set(c, x, y, z, (row < 5 || row > 8) && ((sx - x0) % 4) == 0 ? city->line_white_ns
			                   : (h % 9u) == 0 ? city->cracked : city->parking);
			if (row == 13 && ((sx - x0) % 16) == 8)
			{
				ow_set(c, x, y + 1, z, city->lamp_post);
				ow_set(c, x, y + 2, z, city->lamp_post);
				ow_set(c, x, y + 3, z, city->street_light);
			}
		}
		break;
	case TOWN_FIELD:
		/* mown grass, white lines round it, a goal at each end */
		ow_set(c, x, y, z, city->grass);
		if (sx == x0 + 2 || sx == x1 - 2 || sz == z0 + 2 || sz == z1 - 2 || px == 0)
			ow_set(c, x, y, z, city->concrete);
		if ((sx == x0 + 2 || sx == x1 - 2) && pz <= 2)
		{
			ow_set(c, x, y + 1, z, (pz == 2) ? city->steel_railing : LRG_VOXEL_AIR);
			ow_set(c, x, y + 2, z, city->steel_railing);
		}
		if (edge)
			ow_set(c, x, y + 1, z, city->chain_link);
		break;
	case TOWN_BUILT:
	default:
		/* what no lot covers: paving in the middle of town, the land's own ground elsewhere */
		if (b->zone == ZONE_DOWNTOWN)
			ow_set(c, x, y, z, city->sidewalk);
		else if (b->zone == ZONE_INDUSTRIAL || b->zone == ZONE_COMPOUND)
			ow_set(c, x, y, z, city->cracked);
		break;
	}
}

/* a village's palisade follows its outline; the ways in are where a road goes out */
static void
outline_wall(
	OwChunk        *c,
	OwCity         *city,
	const CityCell *cell,
	gint            x,
	gint            z,
	gint            sx,
	gint            sz
){
	gboolean compound = cell->cls == CITY_COMPOUND;
	gint road = MIN(ABS(sx), ABS(sz));
	gboolean post = (((sx + sz) % 3) + 3) % 3 == 0;
	gint k;

	if (cell->cls != CITY_VILLAGE && !compound)
		return;
	if (road <= 4)
	{
		if (compound && road == 4)
			for (k = 1; k <= 2; k++)
				ow_set(c, x, cell->base + k, z, city->sandbags);
		return;
	}
	if (compound)
	{
		/* a watch post on the wall every 18 blocks, lit */
		gboolean tower = (road % 18) < 3;

		for (k = 1; k <= (tower ? 6 : 4); k++)
			ow_set(c, x, cell->base + k, z, city->concrete);
		ow_set(c, x, cell->base + k, z, (tower && (road % 18) == 1) ? city->floodlight : tower ? city->sandbags : city->chain_link);
		return;
	}
	for (k = 1; k <= (post ? 3 : 2); k++)
		ow_set(c, x, cell->base + k, z, post ? city->oak_log : city->fence);
}

/* wrecks: at most one on each stretch of street, and in some car park bays */
static void
town_wrecks(
	OwChunk        *c,
	OwCity         *city,
	const CityCell *cell
){
	const TownPlan *p = cell->plan;
	guint k;
	gint i;
	gint j;

	for (i = 0; i <= p->nx; i++)
		for (j = 0; j < p->nz; j++)
		{
			gint a;

			/* the two directions share the loop: a street on column i, one on row i */
			for (a = 0; a < 2; a++)
			{
				guint32 h = ow_hash(i, 0xca7 + a, j, cell->hash);
				gint from;
				gint len;
				gint sx;
				gint sz;
				gint x;
				gint z;
				gint lane = (h & 0x10000u) ? 1 : -2;

				if (ow_unit(h) >= city->wreck_chance)
					continue;
				if (a == 0)
				{
					if (!segment_ns(p, i, j))
						continue;
					from = p->z[j] + p->hz[j] + 5;
					len = p->z[j + 1] - p->hz[j + 1] - 9 - from;
					sx = p->x[i] + lane;
					sz = from + (gint)((h >> 8) % (guint)MAX(1, len));
				}
				else
				{
					if (i > p->nz || j >= p->nx || !segment_ew(p, j, i))
						continue;
					from = p->x[j] + p->hx[j] + 5;
					len = p->x[j + 1] - p->hx[j + 1] - 9 - from;
					sx = from + (gint)((h >> 8) % (guint)MAX(1, len));
					sz = p->z[i] + lane;
				}
				/* only the ones this chunk could see are worth placing exactly */
				if (ABS(cell->cx + sx - c->x0) > 160 || ABS(cell->cz + sz - c->z0) > 160)
					continue;
				from_street(c->ow, cell, sx, sz, &x, &z);
				city_draw_car(c, city, x, cell->base + 1, z, a == 1, h);
			}
		}
	for (k = 0; k < p->n_blocks; k++)
	{
		const TownBlock *b = &p->blocks[k];
		gint x0;
		gint z0;
		gint x1;
		gint z1;
		gint bx;
		gint bz;

		if (b->i0 < 0 || b->use != TOWN_CAR_PARK)
			continue;
		block_rect(p, b, &x0, &z0, &x1, &z1);
		if (cell->cx + x1 + 160 < c->x0 || cell->cx + x0 - 160 > c->x0 || cell->cz + z1 + 160 < c->z0 || cell->cz + z0 - 160 > c->z0)
			continue;
		for (bx = x0 + 1; bx + 2 <= x1; bx += 4)
			for (bz = z0; bz + 4 <= z1; bz += 14)
			{
				guint32 h = ow_hash(bx, 0xca9, bz, cell->hash);
				gint x;
				gint z;

				if (ow_unit(h) >= city->wreck_chance * 0.6f)
					continue;
				from_street(c->ow, cell, bx, bz, &x, &z);
				city_draw_car(c, city, x, cell->base + 1, z, FALSE, h);
			}
	}
}

/*
 * town_draw:
 * @c: the chunk being made
 * @cell: a cell with a plan
 *
 * Draws this chunk's part of a settlement: streets, open blocks, lots.
 */
void
town_draw(
	OwChunk        *c,
	const CityCell *cell
){
	OwCity *city = c->ow->city;
	const TownPlan *p = cell->plan;
	gboolean seen[TOWN_MAX * TOWN_MAX] = { FALSE };
	gint y = cell->base;
	gint lx;
	gint lz;
	guint k;

	if (MAX(ABS(c->x0 + 16 - cell->cx), ABS(c->z0 + 16 - cell->cz)) > p->extent + 112)
		return;

	/* 1. column by column: the streets and the ground of every block */
	for (lx = -4; lx < CRAFT_CHUNK_SIZE + 4; lx++)
		for (lz = -4; lz < CRAFT_CHUNK_SIZE + 4; lz++)
		{
			gint x = c->x0 + lx;
			gint z = c->z0 + lz;
			StreetPoint pt;
			gint sx;
			gint sz;
			guint16 o;
			gint out;

			town_to_street(c->ow, cell, x, z, &sx, &sz);
			out = outside(p, sx, sz);
			if (out > 1)
				continue;
			o = owner_at(p, interval(p->x, p->nx, sx), interval(p->z, p->nz, sz));
			/* a lot reaching in from beside the chunk counts too: remember its block */
			if (o != TOWN_NONE)
				seen[o] = TRUE;
			if (lx < 0 || lz < 0 || lx >= CRAFT_CHUNK_SIZE || lz >= CRAFT_CHUNK_SIZE)
				continue;
			if (out == 1)
			{
				outline_wall(c, city, cell, x, z, sx, sz);
				continue;
			}
			if (street_point(p, sx, sz, &pt))
			{
				gint k2;

				ow_set(c, x, y, z, street_surface(city, cell->cls, &pt));
				ow_set(c, x, y - 1, z, city->gravel);
				for (k2 = 1; k2 <= 4; k2++)
					ow_set(c, x, y + k2, z, LRG_VOXEL_AIR);
				if (pt.walk && !town_under_open(p, sx, sz))
					street_objects(c, city, cell, &pt, x, y + 1, z);
			}
			else if (o != TOWN_NONE)
				block_ground(c, city, cell, &p->blocks[o], x, z, sx, sz);
		}

	/* 2. sewers and the subway (0.69) */
	town_under_draw(c, cell);

	/* 3. the lots of the blocks it reaches */
	for (k = 0; k < p->n_blocks; k++)
	{
		CityLot lots[MAX_PARTS];
		guint n;
		guint i;

		if (!seen[k] || p->blocks[k].i0 < 0 || p->blocks[k].use != TOWN_BUILT)
			continue;
		n = block_lots(c->ow, cell, &p->blocks[k], lots, G_N_ELEMENTS(lots));
		for (i = 0; i < n; i++)
			city_draw_lot(c, &lots[i]);
	}
	town_wrecks(c, city, cell);

	/* 4. a village's market stall beside the first crossing (the server staffs it) */
	if (cell->cls == CITY_VILLAGE && city->trade_stall != LRG_VOXEL_AIR)
		ow_set_state(c, cell->cx + 5, y + 1, cell->cz + 5, city->trade_stall, city_faced(city, city->trade_stall, -1, 0, 0));
	/* (0.97) and a merchant's three steps along the pavement, city3 and on:
	 * food, bandages and steel, where there was only somebody to sell fuel */
	if (cell->cls == CITY_VILLAGE && city->climbs && city->trade_stall != LRG_VOXEL_AIR)
	{
		ow_set_state(c, cell->cx + 5, y + 1, cell->cz + 8, city->trade_stall, city_faced(city, city->trade_stall, -1, 0, 1));
		/* (nothing is left hanging of a street light that stood there) */
		ow_set(c, cell->cx + 5, y + 2, cell->cz + 8, LRG_VOXEL_AIR);
		ow_set(c, cell->cx + 5, y + 3, cell->cz + 8, LRG_VOXEL_AIR);
	}
}

/* town_describe: what is at a column inside the settlement; NULL when it is outside */
gchar *
town_describe(
	CraftOverworld *ow,
	const CityCell *cell,
	gint            x,
	gint            z
){
	static const gchar *const uses[] = { "yard", "park", "plaza", "car park", "field" };
	const TownPlan *p = cell->plan;
	const TownBlock *b;
	StreetPoint pt;
	CityLot lots[MAX_PARTS];
	gint sx;
	gint sz;
	guint16 o;
	guint n;
	guint i;

	if (town_outside(ow, cell, x, z) != 0)
		return NULL;
	town_to_street(ow, cell, x, z, &sx, &sz);
	if (street_point(p, sx, sz, &pt))
		return g_strdup("street");
	o = owner_at(p, interval(p->x, p->nx, sx), interval(p->z, p->nz, sz));
	if (o == TOWN_NONE)
		return NULL;
	b = &p->blocks[o];
	n = (b->use == TOWN_BUILT) ? block_lots(ow, cell, b, lots, G_N_ELEMENTS(lots)) : 0;
	for (i = 0; i < n; i++)
		if (x >= lots[i].x0 && x <= lots[i].x1 && z >= lots[i].z0 && z <= lots[i].z1)
		{
			gint bp = lots[i].yard ? -1 : city_pick_blueprint(ow->city, &lots[i]);

			return g_strdup_printf("lot:%s:%s", city_zone_name(lots[i].zone), (bp >= 0) ? ow->city->bp[bp].name : "empty");
		}
	return g_strdup(uses[b->use]);
}

/* a street or garden tree: four of trunk under a round crown */
static void
small_tree(
	OwChunk *c,
	gint     x,
	gint     ground,
	gint     z,
	guint32  h
){
	guint16 log = (h & 1u) ? c->ow->b_birch_log : c->ow->b_oak_log;
	guint16 leaves = (h & 1u) ? c->ow->b_birch_leaves : c->ow->b_oak_leaves;
	gint tall = 3 + (gint)((h >> 1) % 3u);
	gint i;
	gint j;
	gint k;

	ow_set(c, x, ground, z, c->ow->city->dirt);
	for (k = 0; k < 4; k++)
		for (i = -2; i <= 2; i++)
			for (j = -2; j <= 2; j++)
			{
				gint r = (k == 3) ? 1 : 2;
				guint32 leaf = ow_hash(x + i, k, z + j, h);

				if (MAX(ABS(i), ABS(j)) > r || (ABS(i) == r && ABS(j) == r && (k == 3 || (leaf & 3u) != 0)))
					continue;
				ow_set(c, x + i, ground + tall + k - 1, z + j, leaves);
			}
	for (k = 1; k <= tall; k++)
		ow_set(c, x, ground + k, z, log);
}

/* what a lot is covered with, by its zone and which side of the building it is */
typedef enum
{
	COVER_LEAVE,      /* the land's own ground */
	COVER_PAVED,
	COVER_PARKING,
	COVER_YARD        /* cracked asphalt */
} Cover;

static void
cover(
	OwChunk *c,
	gint     x,
	gint     y,
	gint     z,
	Cover    k,
	guint32  h
){
	OwCity *city = c->ow->city;

	switch (k)
	{
	case COVER_PAVED:   ow_set(c, x, y, z, city->sidewalk); break;
	case COVER_PARKING: ow_set(c, x, y, z, city->parking); break;
	case COVER_YARD:    ow_set(c, x, y, z, (h & 3u) ? city->asphalt : city->cracked); break;
	case COVER_LEAVE:
	default:            break;
	}
}

/*
 * town_lot_ground:
 * @f: the lot's building, its size and place set
 * @lot: the lot
 * @lw: its width along the street
 * @ld: its depth
 * @side: where along it the building starts
 * @setback: how far back
 *
 * Lays the ground round a building: a shop's customers park beside it
 * where there is room, a walk runs along its front, and what is left
 * behind is a garden, a service yard or a paved court.  Trees grow where
 * there is grass (and in the pavement downtown).
 */
void
town_lot_ground(
	const Frame   *f,
	const CityLot *lot,
	gint           lw,
	gint           ld,
	gint           side,
	gint           setback
){
	gboolean shops = lot->zone == ZONE_COMMERCIAL || lot->zone == ZONE_CROSSROADS;
	gboolean works = lot->zone == ZONE_INDUSTRIAL || lot->zone == ZONE_COMPOUND;
	Cover behind = COVER_LEAVE;
	Cover beside = COVER_LEAVE;
	gint u;
	gint v;
	guint k;

	if (lot->zone == ZONE_FARM)
		return;
	/* 1. the cover, column by column in the building's own directions */
	if (shops)
	{
		behind = (ld - f->d - setback >= 8 && (lot->hash & 0x100u)) ? COVER_YARD : COVER_LEAVE;
		beside = (lw - f->w >= 6) ? COVER_PARKING : COVER_PAVED;
	}
	else if (works)
		behind = beside = COVER_YARD;
	else if (lot->zone == ZONE_DOWNTOWN)
		behind = beside = COVER_PAVED;
	for (u = -side; beside != COVER_LEAVE && u < lw - side; u++)
		for (v = -setback; v < ld - setback; v++)
		{
			gboolean front = v < 0 || (u >= 0 && u < f->w && v < f->d);
			gint x;
			gint z;

			city_at(f, u, v, &x, &z);
			cover(f->c, x, lot->ground, z, front ? (works ? COVER_YARD : COVER_PAVED) : (v >= f->d) ? behind : beside,
			      ow_hash(x, 0xc0e, z, lot->hash));
		}

	/* 2. trees, clear of the walls and of the neighbours */
	for (k = 0; k < 4 && !works; k++)
	{
		guint32 h = ow_hash((gint)k, 0x7eee, 3, lot->hash);
		gint x;
		gint z;

		u = 3 - side + (gint)(h % (guint)MAX(1, lw - 6));
		v = 3 - setback + (gint)((h >> 10) % (guint)MAX(1, ld - 6));
		if (u >= -3 && u < f->w + 3 && v >= -3 && v < f->d + 3)
			continue;
		if (shops && !(v >= f->d && behind == COVER_LEAVE))
			continue;
		city_at(f, u, v, &x, &z);
		small_tree(f->c, x, lot->ground, z, h);
	}
}

/* a lot nothing is built on: overgrown, or where a building used to be */
void
town_empty_lot(
	OwChunk       *c,
	const CityLot *lot
){
	OwCity *city = c->ow->city;
	gboolean rubble = lot->zone == ZONE_INDUSTRIAL || (lot->hash & 0x700u) == 0;
	gint x;
	gint z;
	guint k;

	if (lot->zone == ZONE_COMPOUND || lot->zone == ZONE_FARM)
		return;
	for (x = lot->x0; x <= lot->x1; x++)
		for (z = lot->z0; z <= lot->z1; z++)
		{
			guint32 h = ow_hash(x, 0xe4b, z, lot->hash);

			if (rubble)
			{
				ow_set(c, x, lot->ground, z, (h % 3u) ? city->cracked : city->gravel);
				if ((h % 23u) == 0)
					ow_set(c, x, lot->ground + 1, z, city->concrete);
			}
			else if (lot->zone == ZONE_DOWNTOWN)
				ow_set(c, x, lot->ground, z, city->grass);
		}
	for (k = 0; k < 5 && !rubble; k++)
	{
		guint32 h = ow_hash((gint)k, 0x7eef, 3, lot->hash);

		x = lot->x0 + 3 + (gint)(h % (guint)MAX(1, lot->x1 - lot->x0 - 5));
		z = lot->z0 + 3 + (gint)((h >> 10) % (guint)MAX(1, lot->z1 - lot->z0 - 5));
		small_tree(c, x, lot->ground, z, h);
	}
}

/* ========================================================================
 * buildings
 * ======================================================================== */

/*
 * town_frame_shape:
 * @f: a frame with its size and floors set
 *
 * Gives a building its footprint: one of the shapes its blueprint allows
 * that its size has room for, and how much is cut.  The door is in the
 * middle of the front and the stairs go up the back east corner, so no
 * shape touches either.
 */
void
town_frame_shape(
	Frame *f
){
	guint32 h = ow_hash((gint)(f->hash & 0xffffu), 0x54a9, f->w * 64 + f->d, f->hash);
	guint allowed = f->bp->shapes;
	guint pick[SHAPE_N];
	guint n = 0;
	guint i;

	f->shaped = TRUE;
	f->shape = SHAPE_RECT;
	f->panes = (h >> 21) % 4u;
	f->cut_w = CLAMP(f->w / 4 + (gint)((h >> 4) % 3u), 2, MAX(2, f->w / 2 - 3));
	f->cut_d = CLAMP(f->d / 3 + (gint)((h >> 7) % 3u), 2, MAX(2, f->d / 2 - 1));
	for (i = 0; i < SHAPE_N; i++)
	{
		if ((allowed & (1u << i)) == 0)
			continue;
		if (i != SHAPE_RECT && (f->w < 11 || f->d < 10))
			continue;
		if (i == SHAPE_STEPPED && (f->floors < 4 || f->w < 14 || f->d < 14))
			continue;
		if (i == SHAPE_U && f->w < 16)
			continue;
		/* (0.97, city3) flats have their access gallery along the front, and a
		 * set-back went right through it: no doors from there on up */
		if (i == SHAPE_STEPPED && f->city->climbs && f->bp->layout == LAYOUT_APARTMENT)
			continue;
		pick[n++] = i;
	}
	if (n > 0)
		f->shape = pick[(h >> 12) % n];
	if (f->shape == SHAPE_CHAMFER)
		f->cut_w = f->cut_d = CLAMP(MIN(f->w, f->d) / 4, 2, 6);
	if (f->shape == SHAPE_STEPPED)
	{
		f->step_from = 2 + (gint)((h >> 15) % 2u);
		f->step_every = MAX(2, (f->floors - f->step_from) / 2);
	}
}

/*
 * town_in_shape:
 * @f: a shaped frame
 * @fl: the floor
 * @u: along the street
 * @v: back from it
 *
 * Returns: whether (@u, @v) is part of the building on floor @fl
 */
gboolean
town_in_shape(
	const Frame *f,
	gint         fl,
	gint         u,
	gint         v
){
	gint eu = f->w - 1 - u;     /* from the east side */
	gint ev = f->d - 1 - v;     /* from the back */

	if (u < 0 || v < 0 || eu < 0 || ev < 0 || fl >= f->floors)
		return FALSE;
	switch (f->shape)
	{
	case SHAPE_L_FRONT_WEST: return !(u < f->cut_w && v < f->cut_d);
	case SHAPE_L_FRONT_EAST: return !(eu < f->cut_w && v < f->cut_d);
	case SHAPE_L_BACK:       return !(u < f->cut_w && ev < f->cut_d);
	case SHAPE_T:            return !((u < f->cut_w || eu < f->cut_w) && v < f->cut_d);
	case SHAPE_U:            return !(u >= f->w / 3 && u < f->w - f->w / 3 - 1 && ev < f->cut_d);
	case SHAPE_CHAMFER:      return u + v >= f->cut_w && eu + v >= f->cut_w && u + ev >= f->cut_w;
	case SHAPE_STEPPED:
		if (fl >= f->step_from)
		{
			/* back from the street and the west: the stairs climb the other corner */
			gint s = 2 * (1 + (fl - f->step_from) / f->step_every);

			return u >= MIN(s, f->w - 9) && v >= MIN(s, f->d - f->fh - 5);
		}
		return TRUE;
	default:
		return TRUE;
	}
}

/* is (u, v) of a floor on its outside wall? */
static gboolean
on_wall(
	const Frame *f,
	gint         fl,
	gint         u,
	gint         v
){
	gint i;
	gint j;

	for (i = -1; i <= 1; i++)
		for (j = -1; j <= 1; j++)
			if (!town_in_shape(f, fl, u + i, v + j))
				return TRUE;
	return FALSE;
}

/*
 * town_may_furnish:
 *
 * The layouts were written for boxes: whether something they place at
 * local (@u, @y, @v) belongs in this building.  Outside the walls only
 * what leans on one stays (awnings, a dumpster); in a wall, only what is
 * on the street front (doors).
 */
gboolean
town_may_furnish(
	const Frame *f,
	gint         u,
	gint         y,
	gint         v
){
	gint fl = CLAMP((y - f->gy - 1) / MAX(1, f->fh), 0, f->floors - 1);

	if (y <= f->gy)
		return TRUE;
	if (u < 0 || v < 0 || u >= f->w || v >= f->d)
		return town_in_shape(f, 0, CLAMP(u, 0, f->w - 1), CLAMP(v, 0, f->d - 1));
	if (!town_in_shape(f, fl, u, v) || (fl == 0 && town_cellar_keeps(f, u, v)))
		return FALSE;
	/* (0.97) the stairs, the cells before their foot, and where they arrive stay
	 * clear: a cabinet stood on the first step, a bed before it */
	if (f->city->climbs && f->floors > 1 && f->d > f->fh + 3 && v > 0)
	{
		if (u == f->w - 2 && v >= f->d - 2 - f->fh && v <= f->d - 2)
			return FALSE;
		if (u == f->w - 3 && (v >= f->d - 3 || (fl > 0 && v == f->d - 2 - f->fh)))
			return FALSE;
	}
	return v == 0 || !on_wall(f, fl, u, v);
}

/* writes a block of the shell itself: anywhere */
void
town_raw(
	const Frame *f,
	gint         u,
	gint         y,
	gint         v,
	guint16      id
){
	gint x;
	gint z;

	city_at(f, u, v, &x, &z);
	ow_set(f->c, x, y, z, id);
}

/* a window in this wall column? by the building's pattern */
static gboolean
pane(
	const Frame *f,
	gint         p,
	gint         rise   /* blocks over the floor */
){
	gint top = f->fh - 1;

	switch (f->panes)
	{
	case 0:  return (p % 3) == 1 && rise == 2;                                     /* singles */
	case 1:  return (p % 4) != 0 && (p % 4) != 3 && rise == 2;                      /* pairs */
	case 2:  return (p % 3) == 1 && rise >= 2 && rise <= MAX(2, top - 1);           /* tall */
	default: return (p % 5) != 0 && rise == 2;                                     /* ribbons */
	}
}

/* rows in from the eaves at (u, v), 0 just outside, for a hip roof; -1 further out */
static gint
hip_ring(
	const Frame *f,
	gint         u,
	gint         v
){
	gint r;

	if (!town_in_shape(f, f->floors - 1, u, v))
	{
		gint i;
		gint j;

		for (i = -1; i <= 1; i++)
			for (j = -1; j <= 1; j++)
				if (town_in_shape(f, f->floors - 1, u + i, v + j))
					return 0;
		return -1;
	}
	for (r = 1; r < 12; r++)
	{
		gint i;

		for (i = -r; i <= r; i++)
			if (!town_in_shape(f, f->floors - 1, u + i, v - r) || !town_in_shape(f, f->floors - 1, u + i, v + r) ||
			    !town_in_shape(f, f->floors - 1, u - r, v + i) || !town_in_shape(f, f->floors - 1, u + r, v + i))
				return r;
	}
	return r;
}

/* machines, a water tank, a stair head: what stands on a flat roof */
static void
roof_things(
	const Frame *f,
	gint         y
){
	OwCity *city = f->city;
	gint fl = f->floors - 1;
	guint32 h = f->hash * 2654435761u;
	gint u;
	gint v;
	gint k;

	for (u = 3; u < f->w - 4; u += 5)
		for (v = 3; v < f->d - 3; v += 6)
		{
			h = ow_hash(u, 0x400f, v, h);
			if (h % 5u > 1u || on_wall(f, fl, u, v) || on_wall(f, fl, u + 1, v) || on_wall(f, fl, u + 1, v + 1))
				continue;
			town_raw(f, u, y, v, city->concrete);
			town_raw(f, u + 1, y, v, (h & 0x100u) ? city->steel_railing : city->concrete);
		}
	/* tall buildings: a tank on legs, or a mast */
	if (f->floors < 5 || f->w < 12)
		return;
	u = f->w - 5;
	v = f->d / 2;
	if (f->hash & 0x800u)
	{
		for (k = 0; k < 9; k++)
			town_raw(f, u, y + k, v, (k == 8) ? city->street_light : city->lamp_post);
		return;
	}
	for (k = 0; k < 6; k++)
	{
		gint i;
		gint j;

		for (i = -1; i <= 1; i++)
			for (j = -1; j <= 1; j++)
				if (k >= 3)
					town_raw(f, u + i, y + k, v + j, (k == 5) ? city->oak_log : f->bp->inner);
				else if (i != 0 && j != 0)
					town_raw(f, u + i, y + k, v + j, city->lamp_post);
	}
}

/*
 * town_shell:
 * @f: a shaped frame
 *
 * The body of a city2 building: like a city building's, but every floor
 * is whatever shape it is.  Where a floor has none above it there is roof.
 */
void
town_shell(
	const Frame *f
){
	const CityBlueprint *bp = f->bp;
	OwCity *city = f->city;
	gint top = f->gy + f->floors * f->fh;
	gint door = f->w / 2;
	gint door_v = 0;
	gboolean pitched = bp->hip || bp->gable;
	guint16 trim = (bp->trim != LRG_VOXEL_AIR) ? bp->trim : f->wall;
	gint fl;
	gint u;
	gint v;
	gint y;

	for (u = 0; u < f->w; u++)
		for (v = 0; v < f->d; v++)
		{
			/* 1. the slab and its footings */
			if (!town_in_shape(f, 0, u, v))
				continue;
			town_raw(f, u, f->gy, v, bp->floor);
			town_raw(f, u, f->gy - 1, v, city->dirt);
			town_raw(f, u, f->gy - 2, v, city->dirt);

			/* 2. each floor over it */
			for (fl = 0; fl < f->floors && town_in_shape(f, fl, u, v); fl++)
			{
				gint yb = f->gy + fl * f->fh;
				gboolean wall = on_wall(f, fl, u, v);
				gboolean last = !town_in_shape(f, fl + 1, u, v);
				/* a corner is a wall column with open air on two sides that meet */
				gboolean ends_u = !town_in_shape(f, fl, u - 1, v) || !town_in_shape(f, fl, u + 1, v);
				gboolean ends_v = !town_in_shape(f, fl, u, v - 1) || !town_in_shape(f, fl, u, v + 1);
				gint p = ends_v ? u : v;
				gboolean light = bp->ceiling == city->ceiling_light && (u % 4) == 2 && (v % 4) == 2;

				if (fl > 0)
					town_raw(f, u, yb, v, wall ? trim : bp->floor);
				for (y = yb + 1; y < yb + f->fh; y++)
				{
					guint16 id = LRG_VOXEL_AIR;

					if (wall)
					{
						id = (fl == 0 && y == yb + 1) ? trim : f->wall;
						if (ends_u != ends_v)
						{
							if (fl == 0 && bp->storefront && v <= 1 && ends_v && y <= yb + 2)
								id = bp->window;
							else if (!(fl == 0 && bp->storefront && v <= 1) && pane(f, p, y - yb))
								id = bp->window;
						}
					}
					town_raw(f, u, y, v, id);
				}
				/* the top of this floor: a roof, or the next floor's slab with lights in it */
				if (last)
				{
					town_raw(f, u, yb + f->fh, v, (light && !wall) ? city->ceiling_light : bp->roof);
					if (wall && !(pitched && fl == f->floors - 1))
						town_raw(f, u, yb + f->fh + 1, v, trim);
				}
				else if (light && !wall)
					town_raw(f, u, yb + f->fh, v, city->ceiling_light);
			}
		}

	/* 3. stairs up the back east corner */
	for (fl = 0; fl + 1 < f->floors && f->d > f->fh + 3; fl++)
	{
		gint yb = f->gy + fl * f->fh;
		gint k;
		Frame bare = *f;

		/* (the stairs are no furniture: they go where none may) */
		if (city->climbs)
			bare.shaped = FALSE;
		for (k = 0; k < f->fh; k++)
		{
			gint sv = f->d - 2 - k;

			/* solid under them; but not where the flight below runs, whose
			 * climbers need the room for their heads (0.97: nobody got past
			 * the second floor) */
			for (y = yb + 1; y < yb + 1 + k; y++)
				town_raw(f, f->w - 2, y, sv, (city->climbs && fl > 0) ? LRG_VOXEL_AIR : bp->floor);
			city_fixture(&bare, f->w - 2, yb + 1 + k, sv, city->planks_stairs, 0, 1, 0);
			town_raw(f, f->w - 2, yb + 2 + k, sv, LRG_VOXEL_AIR);
			town_raw(f, f->w - 2, yb + f->fh, sv, LRG_VOXEL_AIR);
		}
	}

	/* 4. the door, a path to the street and a sign */
	city_fixture(f, door, f->gy + 1, door_v, city->door, 0, -1, 0);
	city_fixture(f, door, f->gy + 2, door_v, city->door, 0, -1, 0);
	if (bp->storefront && f->w >= 12)
	{
		city_fixture(f, door - 1, f->gy + 1, door_v, city->door, 0, -1, 0);
		city_fixture(f, door - 1, f->gy + 2, door_v, city->door, 0, -1, 0);
	}
	for (v = -1; v >= -3; v--)
		town_raw(f, door, f->gy, v, city->concrete);
	if (bp->sign != LRG_VOXEL_AIR)
	{
		city_fixture(f, door, f->gy + f->fh - 1, 0, bp->sign, 0, -1, 0);
		city_fixture(f, door + 1, f->gy + f->fh - 1, 0, bp->sign, 0, -1, 0);
	}

	/* 5. the roof over the last floor */
	if (!pitched)
	{
		roof_things(f, top + 1);
		return;
	}
	if (bp->gable && f->shape == SHAPE_RECT && !(f->hash & 0x2000u))
	{
		/* a plain gable, its ridge along the street */
		for (v = -1; v <= f->d; v++)
			for (u = -1; u <= f->w; u++)
			{
				gint k = MIN(v + 1, f->d - v);

				town_raw(f, u, top + k, v, bp->roof);
				if (u == 0 || u == f->w - 1)
					for (y = top; y < top + k; y++)
						town_raw(f, u, y, v, f->wall);
			}
		return;
	}
	for (v = -1; v <= f->d; v++)
		for (u = -1; u <= f->w; u++)
		{
			gint k = hip_ring(f, u, v);

			if (k >= 0)
				town_raw(f, u, top + k, v, bp->roof);
		}
}

/* ========================================================================
 * for the server (0.77): who can live where, and how they walk there
 * ======================================================================== */

/* from_street() to the block: where a street bends sharply its rounds can end a
 * block or two off, which would be off a sidewalk */
static void
from_street_near(
	CraftOverworld *ow,
	const CityCell *cell,
	gint            sx,
	gint            sz,
	gint           *x,
	gint           *z
){
	gint best = G_MAXINT;
	gint cx;
	gint cz;
	gint dx;
	gint dz;

	from_street(ow, cell, sx, sz, &cx, &cz);
	*x = cx;
	*z = cz;
	for (dx = -3; dx <= 3; dx++)
		for (dz = -3; dz <= 3; dz++)
		{
			gint ax;
			gint az;
			gint off;

			town_to_street(ow, cell, cx + dx, cz + dz, &ax, &az);
			off = ABS(ax - sx) + ABS(az - sz);
			if (off >= best)
				continue;
			best = off;
			*x = cx + dx;
			*z = cz + dz;
		}
}

/* the street a lot looks at, as a point of its sidewalk before street-space column (@sx, @sz) */
static void
lot_front(
	const TownPlan *p,
	const CityLot  *l,
	gint           *sx,
	gint           *sz
){
	gint i;
	gint best = -1;

	if (l->dirz != 0)
	{
		for (i = 0; i <= p->nz; i++)
			if ((l->dirz > 0) ? p->z[i] < *sz : (p->z[i] > *sz && best < 0))
				best = i;
		if (best >= 0)
			*sz = p->z[best] + l->dirz * (p->hz[best] + 1);
	}
	else
	{
		for (i = 0; i <= p->nx; i++)
			if ((l->dirx > 0) ? p->x[i] < *sx : (p->x[i] > *sx && best < 0))
				best = i;
		if (best >= 0)
			*sx = p->x[best] + l->dirx * (p->hx[best] + 1);
	}
}

/*
 * town_lots:
 * @ow: the overworld
 * @cell: a settlement with a plan
 * @out: (element-type CraftTownLot): appended to
 *
 * Every building and open block of a settlement.
 */
void
town_lots(
	CraftOverworld *ow,
	const CityCell *cell,
	GArray         *out
){
	static const gchar *const open_names[] = { "", "park", "plaza", "car_park", "field" };
	const TownPlan *p = cell->plan;
	guint k;

	for (k = 0; k < p->n_blocks; k++)
	{
		const TownBlock *b = &p->blocks[k];
		CityLot lots[MAX_PARTS];
		guint n;
		guint i;

		if (b->i0 < 0)
			continue;
		if (b->use != TOWN_BUILT)
		{
			CraftTownLot l;
			gint x0;
			gint z0;
			gint x1;
			gint z1;

			memset(&l, 0, sizeof l);
			block_rect(p, b, &x0, &z0, &x1, &z1);
			l.building = l.layout = open_names[b->use];
			l.zone = city_zone_name(b->zone);
			from_street(ow, cell, x0, z0, &l.x0, &l.z0);
			from_street(ow, cell, x1, z1, &l.x1, &l.z1);
			from_street(ow, cell, (x0 + x1) / 2, (z0 + z1) / 2, &l.door[0], &l.door[1]);
			/* (whichever street is there: the route looks for the nearest) */
			from_street(ow, cell, (x0 + x1) / 2, z0 - 2, &l.front[0], &l.front[1]);
			l.ground = cell->base;
			l.hash = b->hash;
			g_array_append_val(out, l);
			continue;
		}
		n = block_lots(ow, cell, b, lots, G_N_ELEMENTS(lots));
		for (i = 0; i < n; i++)
		{
			gint bp = (lots[i].forced > 0) ? lots[i].forced - 1 : lots[i].yard ? -1 : city_pick_blueprint(ow->city, &lots[i]);
			CraftTownLot l;
			Frame f;
			gint side;
			gint setback;
			gint ax;
			gint az;
			gint bx;
			gint bz;
			gint sx;
			gint sz;

			if (bp < 0)
				continue;
			memset(&l, 0, sizeof l);
			city_lot_frame(ow->city, &lots[i], bp, &f, &side, &setback);
			city_at(&f, 0, 0, &ax, &az);
			city_at(&f, f.w - 1, f.d - 1, &bx, &bz);
			l.building = f.bp->name;
			l.layout = city_layout_name(f.bp->layout);
			l.zone = city_zone_name(lots[i].zone);
			l.x0 = MIN(ax, bx);
			l.x1 = MAX(ax, bx);
			l.z0 = MIN(az, bz);
			l.z1 = MAX(az, bz);
			l.ground = f.gy;
			l.floors = f.floors;
			l.floor_height = f.fh;
			l.hash = lots[i].hash;
			if (f.bp->drawn != NULL)
				city_at(&f, f.bp->drawn->door[0], f.bp->drawn->door[1], &l.door[0], &l.door[1]);
			else
				city_at(&f, f.w / 2, 0, &l.door[0], &l.door[1]);
			town_to_street(ow, cell, l.door[0], l.door[1], &sx, &sz);
			lot_front(p, &lots[i], &sx, &sz);
			from_street_near(ow, cell, sx, sz, &l.front[0], &l.front[1]);
			g_array_append_val(out, l);
		}
	}
}

/* a place on a street: which, how far along, and which side of it */
typedef struct
{
	guint axis;    /* 0: north-south (line in x[]), 1: east-west */
	gint  line;
	gint  part;    /* between crossings part and part + 1 */
	gint  along;
	gint  side;    /* -1 or 1 */
} StreetSpot;

/* the street nearest a point of street space */
static gboolean
nearest_street(
	const TownPlan *p,
	gint            sx,
	gint            sz,
	StreetSpot     *o
){
	gint best = G_MAXINT;
	guint axis;

	for (axis = 0; axis < 2; axis++)
	{
		const gint *lines = (axis == 0) ? p->x : p->z;
		const gint *cross = (axis == 0) ? p->z : p->x;
		gint n_lines = (axis == 0) ? p->nx : p->nz;
		gint n_cross = (axis == 0) ? p->nz : p->nx;
		gint across = (axis == 0) ? sx : sz;
		gint along = (axis == 0) ? sz : sx;
		gint i;
		gint j;

		for (i = 0; i <= n_lines; i++)
			for (j = 0; j < n_cross; j++)
			{
				gint at = CLAMP(along, cross[j], cross[j + 1]);
				gint d = ABS(across - lines[i]) + ABS(along - at);

				if (d >= best || !town_segment(p, axis, i, j))
					continue;
				best = d;
				o->axis = axis;
				o->line = i;
				o->part = j;
				o->along = at;
				o->side = (across < lines[i]) ? -1 : 1;
			}
	}
	return best < G_MAXINT;
}

/* what a street between two crossings costs to walk: its length, and more when
 * an endless line's station or yard has been built over it (0.75) */
static gint
segment_cost(
	CraftOverworld *ow,
	const CityCell *cell,
	gint            ax,
	gint            az,
	gint            bx,
	gint            bz
){
	gint length = ABS(bx - ax) + ABS(bz - az);
	gint k;
	gint n = MAX(1, length / 6);

	if (!cell->line)
		return length;
	for (k = 0; k <= n; k++)
	{
		g_autofree gchar *what = NULL;
		gint x;
		gint z;

		from_street(ow, cell, ax + (bx - ax) * k / n, az + (bz - az) * k / n, &x, &z);
		what = craft_overworld_line_describe(ow, x, z);
		if (what != NULL && strstr(what, "site:") != NULL)
			return length + 400;
	}
	return length;
}

/* appends the world points from the last one to (@sx, @sz) of street space, a few
 * blocks apart: the streets bend */
static void
walk_to(
	CraftOverworld *ow,
	const CityCell *cell,
	gint           *at,
	gint            sx,
	gint            sz,
	GArray         *out
){
	gint n = MAX(1, MAX(ABS(sx - at[0]), ABS(sz - at[1])) / 8);
	gint k;

	for (k = 1; k <= n; k++)
	{
		CraftTownPoint q;

		from_street_near(ow, cell, at[0] + (sx - at[0]) * k / n, at[1] + (sz - at[1]) * k / n, &q.x, &q.z);
		if (out->len > 0 && g_array_index(out, CraftTownPoint, out->len - 1).x == q.x &&
		    g_array_index(out, CraftTownPoint, out->len - 1).z == q.z)
			continue;
		g_array_append_val(out, q);
	}
	at[0] = sx;
	at[1] = sz;
}

/*
 * town_route:
 * @ow: the overworld
 * @cell: a settlement with a plan
 * @x0: from here
 * @z0: from here
 * @x1: to there
 * @z1: to there
 * @out: (element-type CraftTownPoint): appended to
 *
 * The shortest way along the settlement's sidewalks, from the street
 * nearest the one place to the street nearest the other.
 *
 * Returns: whether there is one
 */
gboolean
town_route(
	CraftOverworld *ow,
	const CityCell *cell,
	gint            x0,
	gint            z0,
	gint            x1,
	gint            z1,
	GArray         *out
){
	const TownPlan *p = cell->plan;
	gint w = p->nx + 1;
	gint total = w * (p->nz + 1);
	gint dist[(TOWN_MAX + 1) * (TOWN_MAX + 1)];
	gint from[(TOWN_MAX + 1) * (TOWN_MAX + 1)];
	gboolean done[(TOWN_MAX + 1) * (TOWN_MAX + 1)];
	gint way[(TOWN_MAX + 1) * (TOWN_MAX + 1)];
	StreetSpot a;
	StreetSpot b;
	gint side[2];
	gint at[2];
	gint end[2];
	gint n_way = 0;
	gint last = -1;
	gint best;
	gint k;
	gint sx;
	gint sz;

	town_to_street(ow, cell, x0, z0, &sx, &sz);
	if (!nearest_street(p, sx, sz, &a))
		return FALSE;
	town_to_street(ow, cell, x1, z1, &sx, &sz);
	if (!nearest_street(p, sx, sz, &b))
		return FALSE;

	/* 1. where it starts and ends: the middle of a sidewalk */
	at[0] = (a.axis == 0) ? p->x[a.line] + a.side * (p->hx[a.line] + 1) : a.along;
	at[1] = (a.axis == 0) ? a.along : p->z[a.line] + a.side * (p->hz[a.line] + 1);
	end[0] = (b.axis == 0) ? p->x[b.line] + b.side * (p->hx[b.line] + 1) : b.along;
	end[1] = (b.axis == 0) ? b.along : p->z[b.line] + b.side * (p->hz[b.line] + 1);
	{
		CraftTownPoint q;

		from_street_near(ow, cell, at[0], at[1], &q.x, &q.z);
		g_array_append_val(out, q);
	}
	if (a.axis == b.axis && a.line == b.line && a.part == b.part)
	{
		walk_to(ow, cell, at, end[0], end[1], out);
		return TRUE;
	}

	/* 2. the crossings between (Dijkstra: there are a few hundred at most) */
	for (k = 0; k < total; k++)
	{
		dist[k] = G_MAXINT;
		from[k] = -1;
		done[k] = FALSE;
	}
#define NODE(i, j) ((j) * w + (i))
	for (k = 0; k < 2; k++)
	{
		gint i = (a.axis == 0) ? a.line : a.part + k;
		gint j = (a.axis == 0) ? a.part + k : a.line;

		dist[NODE(i, j)] = (a.axis == 0) ? ABS(p->z[j] - a.along) : ABS(p->x[i] - a.along);
	}
	for (;;)
	{
		gint c = -1;
		gint i;
		gint j;
		gint d;

		for (k = 0; k < total; k++)
			if (!done[k] && dist[k] < G_MAXINT && (c < 0 || dist[k] < dist[c]))
				c = k;
		if (c < 0)
			break;
		done[c] = TRUE;
		i = c % w;
		j = c / w;
		for (d = 0; d < 4; d++)
		{
			gint ni = i + ((d == 0) ? -1 : (d == 1) ? 1 : 0);
			gint nj = j + ((d == 2) ? -1 : (d == 3) ? 1 : 0);
			gint cost;

			if (ni < 0 || nj < 0 || ni > p->nx || nj > p->nz)
				continue;
			if ((d < 2) ? !segment_ew(p, MIN(i, ni), j) : !segment_ns(p, i, MIN(j, nj)))
				continue;
			cost = dist[c] + segment_cost(ow, cell, p->x[i], p->z[j], p->x[ni], p->z[nj]);
			if (cost < dist[NODE(ni, nj)])
			{
				dist[NODE(ni, nj)] = cost;
				from[NODE(ni, nj)] = c;
			}
		}
	}
	best = G_MAXINT;
	for (k = 0; k < 2; k++)
	{
		gint i = (b.axis == 0) ? b.line : b.part + k;
		gint j = (b.axis == 0) ? b.part + k : b.line;
		gint d = dist[NODE(i, j)];

		if (d == G_MAXINT)
			continue;
		d += (b.axis == 0) ? ABS(p->z[j] - b.along) : ABS(p->x[i] - b.along);
		if (d < best)
		{
			best = d;
			last = NODE(i, j);
		}
	}
	if (last < 0)
		return FALSE;
	for (k = last; k >= 0 && n_way < total; k = from[k])
		way[n_way++] = k;
#undef NODE

	/* 3. along them, keeping to one side of each axis' streets: a corner is
	 * where the sidewalks meet, and the road is crossed there, not between */
	side[a.axis] = a.side;
	side[1 - a.axis] = (b.axis != a.axis) ? b.side : a.side;
	for (k = n_way - 1; k >= 0; k--)
	{
		gint i = way[k] % w;
		gint j = way[k] / w;

		walk_to(ow, cell, at, p->x[i] + side[0] * (p->hx[i] + 1), p->z[j] + side[1] * (p->hz[j] + 1), out);
	}
	/* the other side of the last street: over the crossing first */
	if (side[b.axis] != b.side)
	{
		gint i = way[0] % w;
		gint j = way[0] / w;

		walk_to(ow, cell, at, (b.axis == 0) ? end[0] : p->x[i] + side[0] * (p->hx[i] + 1),
		        (b.axis == 0) ? p->z[j] + side[1] * (p->hz[j] + 1) : end[1], out);
	}
	walk_to(ow, cell, at, end[0], end[1], out);
	return TRUE;
}
