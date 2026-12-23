/* craft-overworld-under.c - what is under a city2 settlement (0.69)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Three things, by depth below the street:
 *
 *  - basements (4 blocks of room right under a building): drawn with the
 *    building, in its own frame (town_cellar());
 *  - sewers (towns and cities): a tunnel under the middle of every street,
 *    8 down, a channel of water between two walkways, reached by stairwells
 *    in the sidewalks;
 *  - the subway (cities): a line under each of the two avenues, 17 and 25
 *    down, with stations where the street above leaves room for the stairs,
 *    and dead trains in them.
 *
 * Sewers and the subway are drawn column by column like the streets they
 * follow.  A column says what is open in it (Bore: a few spans of height,
 * relative to the street); a block next to an opening is wall, floor or
 * roof.  Because a column looks at its neighbours' bores and not at its
 * own distance from a middle line, the lining is whole where a street
 * bends, and no cave or lake below the town can break in.  Everything is
 * a function of the plan and the place, so chunks may be made in any order.
 */

#include "craft-overworld-city-private.h"

#include <string.h>

#define SEWER_FEET     (-8)     /* where one stands on a sewer's walkway, from the street block's height */
#define SEWER_TOP      (-6)
#define SEWER_HALF     (2)      /* open |d| <= 2; the channel is d = 0 */
#define SEWER_RUN      (9)      /* steps of a stairwell */
#define SEWER_LANDING  (3)

#define TUBE_HALF      (4)      /* a subway tunnel is open |d| <= 4 */
#define HALL_HALF      (7)      /* … and a station |d| <= 7 */
#define PLATFORM       (4)      /* platforms are |d| >= 4 */
#define TUBE_HEIGHT    (4)
#define HALL_LENGTH    (28)
#define STATION_GAP    (56)     /* tunnel between two stations, at least */

#define DEEPEST        (28)     /* nothing reaches further below the street */
#define TALLEST        (6)      /* how much above it a stairwell clears */
#define COVERED_FROM   (6)      /* a stairwell's steps have a roof from this one on */

typedef enum
{
	BORE_WALK = 1,      /* a sewer's walkway */
	BORE_CHANNEL,       /* its water */
	BORE_STEPS,         /* a stairwell down to a sewer */
	BORE_LANDING,
	BORE_TUBE,          /* a subway tunnel's track */
	BORE_HALL,          /* the track through a station */
	BORE_PLATFORM,
	BORE_STAIRS         /* the stairs down to a station */
} BoreKind;

typedef struct
{
	gint8    lo;        /* the open cells, inclusive, from the street block's height */
	gint8    hi;
	guint8   kind;      /* BoreKind */
	guint8   axis;      /* 0: along Z, 1: along X */
	gint16   d;         /* across: from the street's middle */
	gint16   s;         /* along: from the start of what it is (steps, a station) or the settlement's middle */
	guint8   which;     /* the station's number on its line */
} Bore;

#define MAX_BORES (5)

typedef struct
{
	Bore  b[MAX_BORES];
	guint n;
} Column;

/* how deep a line's track lies: its bed, from the street block */
static gint
tube_bed(
	guint axis
){
	return (axis == 0) ? -18 : -26;
}

/* a subway line's stairs: steps from the sidewalk to the platform */
static gint
stairs_run(
	guint axis
){
	return -1 - tube_bed(axis);
}

/*
 * town_under_plan:
 * @p: a planned settlement
 * @cls: its class
 *
 * Chooses the subway's stations: under each avenue, in every block of
 * street long enough for the stairs down, not nearer than STATION_GAP to
 * the last.  Called once, while @p is still being made.
 */
void
town_under_plan(
	TownPlan  *p,
	CityClass  cls
){
	guint axis;

	p->sewers = cls == CITY_TOWN || cls == CITY_METRO;
	if (cls != CITY_METRO)
		return;
	for (axis = 0; axis < 2; axis++)
	{
		const gint *cross = (axis == 0) ? p->x : p->z;      /* the avenue is one of these */
		const gint *pos = (axis == 0) ? p->z : p->x;        /* … and these cross it */
		const gint *half = (axis == 0) ? p->hz : p->hx;
		gint n = (axis == 0) ? p->nz : p->nx;
		gint line = -1;
		gint last = G_MININT / 2;
		gint i;

		for (i = 0; i <= ((axis == 0) ? p->nx : p->nz); i++)
			if (cross[i] == 0)
				line = i;
		if (line < 0)
			continue;
		p->tube[axis] = TRUE;
		p->tube_from[axis] = G_MAXINT;
		p->tube_to[axis] = G_MININT;
		for (i = 0; i < n; i++)
			if (town_segment(p, axis, line, i))
			{
				p->tube_from[axis] = MIN(p->tube_from[axis], pos[i]);
				p->tube_to[axis] = MAX(p->tube_to[axis], pos[i + 1]);
			}
		if (p->tube_from[axis] > p->tube_to[axis])
		{
			p->tube[axis] = FALSE;
			continue;
		}
		for (i = 0; i < n && p->n_stations[axis] < TOWN_STATIONS; i++)
		{
			gint a = pos[i] + half[i] + 4;
			gint b = a + stairs_run(axis);

			if (!town_segment(p, axis, line, i) || b + 3 > pos[i + 1] - half[i + 1] - 3 || a < last + STATION_GAP ||
			    b + HALL_LENGTH + 2 > p->tube_to[axis])
				continue;
			p->station[axis][p->n_stations[axis]++] = a;
			last = b + HALL_LENGTH;
		}
		/* a line with nowhere to get on is no line */
		if (p->n_stations[axis] == 0)
			p->tube[axis] = FALSE;
	}
}

static void
bore_add(
	Column   *c,
	gint      lo,
	gint      hi,
	BoreKind  kind,
	guint     axis,
	gint      d,
	gint      s,
	guint     which
){
	Bore *b;

	if (c->n >= MAX_BORES)
		return;
	b = &c->b[c->n++];
	b->lo = (gint8)lo;
	b->hi = (gint8)hi;
	b->kind = (guint8)kind;
	b->axis = (guint8)axis;
	b->d = (gint16)d;
	b->s = (gint16)s;
	b->which = (guint8)which;
}

/* the steps of a flight going down along s from 0: step k is one lower each */
static void
bore_steps(
	Column   *c,
	gint      k,
	BoreKind  kind,
	guint     axis,
	gint      d,
	guint     which
){
	bore_add(c, 1 - k, (k < COVERED_FROM) ? TALLEST : 4 - k, kind, axis, d, k, which);
}

/*
 * stairwell:
 *
 * Whether street @axis/@line between crossings @j and @j + 1 has a way down
 * to its sewer: where it starts (@from) and on which side (@side: -1 or 1).
 * One side street in three has one, never an avenue (the subway's stairs
 * are there).
 */
static gboolean
stairwell(
	const TownPlan *p,
	guint           axis,
	gint            line,
	gint            j,
	gint           *from,
	gint           *side
){
	const gint *cross = (axis == 0) ? p->x : p->z;
	const gint *pos = (axis == 0) ? p->z : p->x;
	const gint *half = (axis == 0) ? p->hz : p->hx;
	gint n = (axis == 0) ? p->nz : p->nx;
	guint32 h = ow_hash(line, 0x5e3 + (gint)axis, j, p->hash);

	if (j < 0 || j >= n || cross[line] == 0 || h % 3u != 0 || !town_segment(p, axis, line, j))
		return FALSE;
	*from = pos[j] + half[j] + 4;
	*side = (h & 0x100u) ? 1 : -1;
	return *from + SEWER_RUN + SEWER_LANDING + 2 <= pos[j + 1] - half[j + 1] - 3;
}

/* the sewer (and its stairwell) of the street along @axis at a point: @d
 * across, @s along */
static void
sewer_bores(
	const TownPlan *p,
	guint           axis,
	gint            line,
	gint            d,
	gint            s,
	Column         *c
){
	const gint *pos = (axis == 0) ? p->z : p->x;
	const gint *half = (axis == 0) ? p->hz : p->hx;
	const gint *own = (axis == 0) ? p->hx : p->hz;
	gint n = (axis == 0) ? p->nz : p->nx;
	gint at = town_line_near(pos, half, n, s);
	gint j = 0;
	gint from;
	gint side;

	while (j < n && s >= pos[j + 1])
		j++;
	/* 1. the tunnel: along the segment, and through a crossing as far as its middle */
	if (ABS(d) <= SEWER_HALF)
	{
		gboolean open;

		if (s < pos[0] - SEWER_HALF || s > pos[n] + SEWER_HALF)
			open = FALSE;
		else if (at >= 0 && ABS(s - pos[at]) <= SEWER_HALF)
			open = town_segment(p, axis, line, at - 1) || town_segment(p, axis, line, at);
		else
			open = town_segment(p, axis, line, j);
		if (open)
			bore_add(c, SEWER_FEET, SEWER_TOP, (d == 0) ? BORE_CHANNEL : BORE_WALK, axis, d, s, 0);
	}
	/* 2. the stairwell */
	if (stairwell(p, axis, line, j, &from, &side))
	{
		gint k = s - from;
		gint e = d * side;

		if (k >= 1 && k <= SEWER_RUN && (e == own[line] + 1 || e == own[line] + 2))
			bore_steps(c, k, BORE_STEPS, axis, d, 0);
		else if (k > SEWER_RUN && k <= SEWER_RUN + SEWER_LANDING && e > SEWER_HALF && e <= own[line] + 2)
			bore_add(c, SEWER_FEET, SEWER_TOP, BORE_LANDING, axis, d, k, 0);
	}
}

/* the subway line along @axis at a point */
static void
tube_bores(
	const TownPlan *p,
	guint           axis,
	gint            d,
	gint            s,
	Column         *c
){
	gint bed = tube_bed(axis);
	gint run = stairs_run(axis);
	guint i;

	if (!p->tube[axis] || ABS(d) > HALL_HALF || s <= p->tube_from[axis] || s >= p->tube_to[axis])
		return;
	for (i = 0; i < p->n_stations[axis]; i++)
	{
		gint k = s - p->station[axis][i];

		if (k >= 1 && k <= run && ABS(d) >= HALL_HALF - 1)
		{
			bore_steps(c, k, BORE_STAIRS, axis, d, i);
			return;
		}
		if (k > run && k <= run + HALL_LENGTH)
		{
			if (ABS(d) >= PLATFORM)
				bore_add(c, bed + 2, bed + TUBE_HEIGHT + 1, BORE_PLATFORM, axis, d, k - run, i);
			else
				bore_add(c, bed + 1, bed + TUBE_HEIGHT + 1, BORE_HALL, axis, d, k - run, i);
			return;
		}
	}
	if (ABS(d) <= TUBE_HALF)
		bore_add(c, bed + 1, bed + TUBE_HEIGHT, BORE_TUBE, axis, d, s, 0);
}

/* everything open below (@sx, @sz) of street space */
static void
column_at(
	const TownPlan *p,
	gint            sx,
	gint            sz,
	Column         *c
){
	c->n = 0;
	if (p->sewers)
	{
		gint i = town_line_near(p->x, p->hx, p->nx, sx);
		gint j = town_line_near(p->z, p->hz, p->nz, sz);

		if (i >= 0)
			sewer_bores(p, 0, i, sx - p->x[i], sz, c);
		if (j >= 0)
			sewer_bores(p, 1, j, sz - p->z[j], sx, c);
	}
	tube_bores(p, 0, sx, sz, c);
	tube_bores(p, 1, sz, sx, c);
}

/*
 * town_under_open:
 * @p: a plan
 * @sx: street space
 * @sz: street space
 *
 * Returns: whether a stairwell opens here: no street lamp stands on it
 */
gboolean
town_under_open(
	const TownPlan *p,
	gint            sx,
	gint            sz
){
	Column c;
	guint i;

	if (!p->sewers)
		return FALSE;
	column_at(p, sx, sz, &c);
	for (i = 0; i < c.n; i++)
		if (c.b[i].hi >= 0)
			return TRUE;
	return FALSE;
}

/* one of a train's two wagons, over the west track: @s from the platform's
 * start; the middle one block is the aisle */
static void
train(
	OwChunk    *c,
	OwCity     *city,
	const Bore *b,
	gint        x,
	gint        y,          /* the wagon's floor */
	gint        z,
	guint32     h
){
	gint track = (h & 1u) ? 2 : -2;
	gint across = b->d - track;
	gint s = b->s - 3;
	gint at;
	guint16 body = (h & 2u) ? city->car_rust : city->car_red;

	if (s < 0 || s >= 22 || s == 11 || ABS(across) > 1)
		return;
	at = (s > 11) ? s - 12 : s;
	ow_set(c, x, y, z, body);
	ow_set(c, x, y + 3, z, body);
	if (across == 0)
	{
		/* the aisle; the wagon's outer end is shut, with a trunk of someone's things */
		ow_set(c, x, y + 1, z, LRG_VOXEL_AIR);
		ow_set(c, x, y + 2, z, LRG_VOXEL_AIR);
		if (s == 0 || s == 21)
		{
			ow_set_state(c, x, y + 1, z, city->trunk, city_faced(city, city->trunk, (b->axis == 1) ? ((s == 0) ? 1 : -1) : 0,
			                                                 (b->axis == 0) ? ((s == 0) ? 1 : -1) : 0, OW_LOOT_WRECK));
			ow_set(c, x, y + 2, z, city->glass);
		}
	}
	else
	{
		gboolean door = at == 3 || at == 7;

		ow_set(c, x, y + 1, z, door ? LRG_VOXEL_AIR : body);
		ow_set(c, x, y + 2, z, door ? LRG_VOXEL_AIR : city->glass);
	}
}

/* what stands on a platform, along its wall */
static void
platform_things(
	OwChunk    *c,
	OwCity     *city,
	const Bore *b,
	gint        x,
	gint        y,
	gint        z,
	guint32     h
){
	gint in = (b->d < 0) ? 1 : -1;
	gint dx = (b->axis == 0) ? in : 0;
	gint dz = (b->axis == 0) ? 0 : in;
	guint16 id = LRG_VOXEL_AIR;
	guint8 loot = 0;

	if (ABS(b->d) != HALL_HALF || b->s < 4 || (b->s % 3) != 1)
		return;
	switch ((h >> 4) % 9u)
	{
	case 0: case 1: id = city->bench; break;
	case 2: id = city->snack_shelf; loot = (h & 1u) ? OW_LOOT_CONVENIENCE : 0; break;
	case 3: id = city->locker; loot = (h & 1u) ? OW_LOOT_HARDWARE : OW_LOOT_OFFICE; break;
	case 4: id = city->dumpster; loot = OW_LOOT_DUMPSTER; break;
	case 5: id = (h & 0x300u) ? city->bench : city->gun_rack; loot = (h & 0x300u) ? 0 : OW_LOOT_POLICE; break;
	default: return;
	}
	if (id != LRG_VOXEL_AIR)
		ow_set_state(c, x, y, z, id, city_faced(city, id, dx, dz, loot));
}

/* fills one bore of a column in: floors, water, steps, lights, things */
static void
furnish(
	OwChunk        *c,
	const CityCell *cell,
	const Bore     *b,
	gint            x,
	gint            z
){
	OwCity *city = c->ow->city;
	gint g = cell->base;
	guint32 h = ow_hash(x, 0x0de, z, c->ow->seed ^ 0x5e3e5u);
	gint down_x = (b->axis == 1) ? 1 : 0;
	gint down_z = (b->axis == 0) ? 1 : 0;

	switch ((BoreKind)b->kind)
	{
	case BORE_CHANNEL:
		ow_set(c, x, g + b->lo - 1, z, c->ow->b_water);
		if ((((b->s % 14) + 14) % 14) == 7 && (h & 3u) != 0)
			ow_set(c, x, g + b->hi + 1, z, city->ceiling_light);
		break;
	case BORE_WALK:
		/* what the city washed down, and what someone hid here */
		if (ABS(b->d) == SEWER_HALF && h % 53u == 0)
		{
			gint in = (b->d < 0) ? 1 : -1;
			guint pick = (h >> 8) % 5u;
			guint16 id = (pick == 0) ? city->locker : (pick == 1) ? city->dumpster : (pick == 2) ? city->barrel
			             : (pick == 3) ? city->toolbox : city->pallet;
			guint8 loot = (pick == 0) ? OW_LOOT_HARDWARE : (pick == 1) ? OW_LOOT_DUMPSTER : 0;

			if (id != LRG_VOXEL_AIR)
				ow_set_state(c, x, g + b->lo, z, id, city_faced(city, id, (b->axis == 0) ? in : 0, (b->axis == 0) ? 0 : in, loot));
		}
		break;
	case BORE_LANDING:
		break;
	case BORE_STEPS:
	case BORE_STAIRS:
		if (city->stone_stairs != LRG_VOXEL_AIR)
			ow_set_state(c, x, g + b->lo, z, city->stone_stairs, city_faced(city, city->stone_stairs, down_x, down_z, 0));
		if (b->s >= COVERED_FROM && (b->s % 6) == 0)
			ow_set(c, x, g + b->hi + 1, z, city->ceiling_light);
		break;
	case BORE_TUBE:
	case BORE_HALL:
		ow_set(c, x, g + b->lo - 1, z, (ABS(b->d) == 2 && city->rail != LRG_VOXEL_AIR) ? city->rail : city->ballast);
		if (b->kind == BORE_TUBE)
		{
			if (b->d == 0 && (((b->s % 18) + 18) % 18) == 9 && (h % 3u) == 0)
				ow_set(c, x, g + b->hi + 1, z, city->ceiling_light);
			break;
		}
		/* a row of columns between the tracks, and in most stations a train that never left */
		if (b->d == 0 && (b->s % 7) == 4)
		{
			gint y;

			for (y = b->lo; y <= b->hi; y++)
				ow_set(c, x, g + y, z, city->concrete);
		}
		h = ow_hash((gint)b->axis, 0x7a1, (gint)b->which, cell->hash);
		if (h % 10u < 7u)
			train(c, city, b, x, g + b->lo, z, h >> 4);
		break;
	case BORE_PLATFORM:
		if (ABS(b->d) == PLATFORM)
			ow_set(c, x, g + b->lo - 1, z, city->stone_bricks);
		if (ABS(b->d) == PLATFORM + 1 && (b->s % 6) == 3)
			ow_set(c, x, g + b->hi + 1, z, city->ceiling_light);
		platform_things(c, city, b, x, g + b->lo, z, h);
		break;
	}
}

/*
 * town_under_draw:
 * @c: the chunk
 * @cell: a settlement with a plan
 *
 * Draws the sewers and the subway that reach into the chunk.  After the
 * streets (a stairwell opens through a sidewalk) and before the lots.
 */
void
town_under_draw(
	OwChunk        *c,
	const CityCell *cell
){
	OwCity *city = c->ow->city;
	const TownPlan *p = cell->plan;
	const gint wide = CRAFT_CHUNK_SIZE + 2;
	g_autofree Column *cols = NULL;
	gint g = cell->base;
	gint lx;
	gint lz;
	gboolean any = FALSE;

	if (!p->sewers || c->y0 > g + TALLEST || c->y0 + CRAFT_CHUNK_SIZE <= g - DEEPEST)
		return;
	/* 1. what is open in every column, and in those around the chunk */
	cols = g_new0(Column, (gsize)(wide * wide));
	for (lx = 0; lx < wide; lx++)
		for (lz = 0; lz < wide; lz++)
		{
			Column *col = &cols[lx * wide + lz];
			gint sx;
			gint sz;

			town_to_street(c->ow, cell, c->x0 + lx - 1, c->z0 + lz - 1, &sx, &sz);
			if (MAX(ABS(sx), ABS(sz)) > p->extent)
				continue;
			column_at(p, sx, sz, col);
			any = any || col->n > 0;
		}
	if (!any)
		return;

	for (lx = 1; lx <= CRAFT_CHUNK_SIZE; lx++)
		for (lz = 1; lz <= CRAFT_CHUNK_SIZE; lz++)
		{
			const Column *own = &cols[lx * wide + lz];
			gint x = c->x0 + lx - 1;
			gint z = c->z0 + lz - 1;
			gint i;
			gint j;
			guint k;
			gint y;

			/* 2. the lining: every block beside, over or under an opening */
			for (i = -1; i <= 1; i++)
				for (j = -1; j <= 1; j++)
				{
					const Column *near = &cols[(lx + i) * wide + lz + j];

					for (k = 0; k < near->n; k++)
					{
						const Bore *b = &near->b[k];
						gboolean sewer = b->kind <= BORE_LANDING;
						gint low = b->lo - ((b->kind == BORE_CHANNEL) ? 2 : 1);

						for (y = low; y <= MIN(b->hi + 1, -1); y++)
						{
							guint32 h = ow_hash(x * 3 + y, 0x111, z, c->ow->seed);

							ow_set(c, x, g + y, z, !sewer ? city->concrete
							       : (h % 3u == 0) ? c->ow->b_mossy_stone_bricks : city->stone_bricks);
						}
					}
				}
			/* 3. the openings */
			for (k = 0; k < own->n; k++)
				for (y = own->b[k].lo; y <= own->b[k].hi; y++)
					ow_set(c, x, g + y, z, LRG_VOXEL_AIR);
		}
	/* 4. what is in them (after every wall: a neighbour's lining would cover it) */
	for (lx = 1; lx <= CRAFT_CHUNK_SIZE; lx++)
		for (lz = 1; lz <= CRAFT_CHUNK_SIZE; lz++)
		{
			const Column *own = &cols[lx * wide + lz];
			gint x = c->x0 + lx - 1;
			gint z = c->z0 + lz - 1;
			gint i;
			guint k;

			for (k = 0; k < own->n; k++)
				furnish(c, cell, &own->b[k], x, z);
			/* a railing round a stairwell's open end: beside the road, and over its roof's edge */
			if (own->n > 0 && own->b[own->n - 1].kind == BORE_PLATFORM)
				continue;
			for (i = 0; i < 4; i++)
			{
				static const gint step[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
				const Column *near = &cols[(lx + step[i][0]) * wide + lz + step[i][1]];
				gboolean pit = FALSE;
				gboolean mine = FALSE;

				for (k = 0; k < near->n; k++)
					pit = pit || (near->b[k].hi >= 0 && near->b[k].s > 1);
				for (k = 0; k < own->n; k++)
					mine = mine || own->b[k].hi >= 0;
				if (pit && !mine && ow_get(c, x, g + 1, z) == LRG_VOXEL_AIR && city->steel_railing != LRG_VOXEL_AIR)
				{
					ow_set(c, x, g + 1, z, city->steel_railing);
					break;
				}
			}
		}
}

/*
 * town_under_describe:
 * @ow: the overworld
 * @cell: a settlement
 * @x: block X
 * @y: block Y
 * @z: block Z
 *
 * Returns: (transfer none) (nullable): "sewer", "subway" or "station" when
 *   the block is in one's open space, "basement" when it is in the four
 *   blocks under a lot's ground
 */
const gchar *
town_under_describe(
	CraftOverworld *ow,
	const CityCell *cell,
	gint            x,
	gint            y,
	gint            z
){
	const TownPlan *p = cell->plan;
	gint dy = y - cell->base;
	Column c;
	gint sx;
	gint sz;
	guint i;

	if (p == NULL || dy >= 0 || dy < -DEEPEST || town_outside(ow, cell, x, z) != 0)
		return NULL;
	town_to_street(ow, cell, x, z, &sx, &sz);
	column_at(p, sx, sz, &c);
	for (i = 0; i < c.n; i++)
		if (dy >= c.b[i].lo && dy <= c.b[i].hi)
			switch ((BoreKind)c.b[i].kind)
			{
			case BORE_TUBE:     return "subway";
			case BORE_HALL:
			case BORE_PLATFORM:
			case BORE_STAIRS:   return "station";
			default:            return "sewer";
			}
	if (dy >= -4 && !town_is_street(ow, cell, x, z))
		return "basement";
	return NULL;
}

/* ========================================================================
 * basements
 * ======================================================================== */

#define CELLAR_STEPS (5)

/* where a cellar's stairs begin: down from (w - 3, top) toward the back */
static gint
cellar_top(
	const Frame *f
){
	return f->d - 8;
}

/*
 * town_cellar_plan:
 * @f: a building's frame, its shape chosen
 *
 * Decides whether the building has a basement: by what it is, and only
 * where the stairs fit beside the ones going up.
 */
void
town_cellar_plan(
	Frame *f
){
	guint chance;
	gint u;
	gint v;

	f->cellar = FALSE;
	switch (f->bp->layout)
	{
	case LAYOUT_HOUSE:      chance = 45; break;
	case LAYOUT_APARTMENT:  chance = 60; break;
	case LAYOUT_STORE:      chance = 40; break;
	case LAYOUT_GUN_SHOP:   chance = 70; break;
	case LAYOUT_OFFICE:     chance = 70; break;
	case LAYOUT_POLICE:     chance = 90; break;
	case LAYOUT_HOSPITAL:   chance = 90; break;
	case LAYOUT_RESTAURANT: chance = 50; break;
	case LAYOUT_CHURCH:     chance = 60; break;
	default:                return;
	}
	if (f->w < 9 || f->d < 11 || ow_hash((gint)f->hash, 0xce1, 7, f->hash) % 100u >= chance)
		return;
	for (u = f->w - 5; u < f->w - 1; u++)
		for (v = cellar_top(f) - 1; v < f->d - 1; v++)
			if (!town_in_shape(f, 0, u, v))
				return;
	f->cellar = TRUE;
}

/*
 * town_cellar_keeps:
 *
 * Returns: whether (@u, @v) of the ground floor is the cellar stairs' own:
 *   no furniture or inner wall there
 */
gboolean
town_cellar_keeps(
	const Frame *f,
	gint         u,
	gint         v
){
	return f->cellar && u >= f->w - 4 && u <= f->w - 3 && v >= cellar_top(f) - 1 && v <= f->d - 2;
}

/* a row of @id along the cellar's west and east walls, facing in */
static void
cellar_row(
	const Frame *f,
	guint16      id,
	guint        every,
	guint        filled,        /* one in this many has loot */
	guint8       loot
){
	gint side;
	gint v;

	for (side = 0; side < 2; side++)
		for (v = 2; v < f->d - 2; v++)
		{
			gint u = (side == 0) ? 1 : f->w - 2;
			guint32 h = ow_hash(v, 0xce2 + side, u, f->hash);

			if ((guint)v % every != 0 || !town_in_shape(f, 0, u - 1, v) || !town_in_shape(f, 0, u + 1, v) || (side == 1 && v >= cellar_top(f)))
				continue;
			city_fixture(f, u, f->gy - 4, v, id, (side == 0) ? 1 : -1, 0, (h % filled == 0) ? loot : 0);
		}
}

/*
 * town_cellar:
 * @f: a frame with a cellar
 *
 * Digs and furnishes it: a room under the whole footprint, lined with
 * stone brick, stairs up beside the building's own.  After the layout.
 */
void
town_cellar(
	const Frame *f
){
	OwCity *city = f->city;
	const CityBlueprint *bp = f->bp;
	gint floor = f->gy - 5;
	gint feet = f->gy - 4;
	gint u;
	gint v;
	gint k;
	gint y;

	/* 1. the room */
	for (u = 0; u < f->w; u++)
		for (v = 0; v < f->d; v++)
		{
			gboolean wall = FALSE;
			gint i;
			gint j;

			if (!town_in_shape(f, 0, u, v))
				continue;
			for (i = -1; i <= 1 && !wall; i++)
				for (j = -1; j <= 1 && !wall; j++)
					wall = !town_in_shape(f, 0, u + i, v + j);
			town_raw(f, u, floor, v, (bp->layout == LAYOUT_HOUSE) ? city->stone_bricks : city->concrete);
			for (y = feet; y < f->gy; y++)
				town_raw(f, u, y, v, wall ? city->stone_bricks : LRG_VOXEL_AIR);
			if (!wall && (u % 6) == 3 && (v % 6) == 3 && (ow_hash(u, 0xce3, v, f->hash) & 1u))
				town_raw(f, u, f->gy, v, city->ceiling_light);
		}
	/* 2. what is kept there */
	switch (bp->layout)
	{
	case LAYOUT_HOUSE:
		cellar_row(f, city->cabinet, 4, 3, OW_LOOT_KITCHEN);
		city_fixture(f, 2, feet, 1, city->freezer, 0, 1, OW_LOOT_KITCHEN);
		city_fixture(f, 4, feet, 1, city->toolbox, 0, 1, 0);
		city_fixture(f, 5, feet, 1, city->locker, 0, 1, OW_LOOT_GARAGE);
		/* one in six was ready for this */
		if (ow_hash(3, 0xce4, 5, f->hash) % 6u == 0)
		{
			city_fixture(f, 3, feet, f->d - 2, city->gun_rack, 0, -1, OW_LOOT_GUN_SHOP);
			city_fixture(f, 4, feet, f->d - 2, city->food_shelf, 0, -1, OW_LOOT_GROCERY);
			city_fixture(f, 1, feet, f->d - 2, city->bed, 0, -1, 0);
		}
		break;
	case LAYOUT_APARTMENT:
		/* a cage of storage lockers each */
		cellar_row(f, city->locker, 2, 5, OW_LOOT_HOUSE);
		break;
	case LAYOUT_STORE:
	case LAYOUT_RESTAURANT:
		cellar_row(f, city->pallet, 2, 1, 0);
		city_fixture(f, 3, feet, f->d - 2, (bp->shelves != LRG_VOXEL_AIR) ? bp->shelves : city->food_shelf, 0, -1, bp->loot[0]);
		city_fixture(f, 4, feet, f->d - 2, (bp->shelves != LRG_VOXEL_AIR) ? bp->shelves : city->food_shelf, 0, -1, bp->loot[0]);
		city_fixture(f, 3, feet, 1, city->freezer, 0, 1, bp->loot[1]);
		break;
	case LAYOUT_GUN_SHOP:
	case LAYOUT_POLICE:
		cellar_row(f, city->gun_rack, 3, 3, bp->loot[0]);
		city_fixture(f, 3, feet, 1, city->locker, 0, 1, bp->loot[1]);
		break;
	case LAYOUT_HOSPITAL:
		for (v = 2; v < f->d - 3; v += 3)
			for (u = 3; u < f->w - 5; u += 4)
				if (town_in_shape(f, 0, u - 2, v) && town_in_shape(f, 0, u + 2, v))
					city_fixture(f, u, feet, v, city->bed, 0, 1, 0);
		cellar_row(f, city->locker, 3, 3, OW_LOOT_HOSPITAL);
		break;
	case LAYOUT_OFFICE:
		/* a bank's is a vault: a steel room with a door and the cash in it */
		if (g_strcmp0(bp->name, "bank") == 0 && f->w >= 12)
		{
			for (u = 1; u <= 6; u++)
				for (v = 1; v <= 6; v++)
					for (y = feet; y < f->gy; y++)
						if (u == 6 || v == 6)
							town_raw(f, u, y, v, city->steel_block);
			city_fixture(f, 6, feet, 3, city->door, 1, 0, 0);
			city_fixture(f, 6, feet + 1, 3, city->door, 1, 0, 0);
			for (v = 1; v <= 5; v++)
				if (town_in_shape(f, 0, 0, v))
					city_fixture(f, 1, feet, v, city->locker, 1, 0, (v & 1) ? OW_LOOT_OFFICE : OW_LOOT_POLICE);
			break;
		}
		cellar_row(f, city->locker, 2, 6, bp->loot[1]);
		break;
	default:
		cellar_row(f, city->bench, 4, 1, 0);
		city_fixture(f, 3, feet, 1, city->cabinet, 0, 1, bp->loot[0]);
		break;
	}
	/* 3. the way down: nothing left in it or at its foot */
	for (v = cellar_top(f) - 1; v <= f->d - 2; v++)
		for (u = f->w - 4; u <= f->w - 3; u++)
			for (y = feet; y < f->gy; y++)
				town_raw(f, u, y, v, LRG_VOXEL_AIR);
	for (k = 1; k <= CELLAR_STEPS; k++)
	{
		gint sv = cellar_top(f) + k;

		for (y = f->gy + 2 - k; y <= f->gy; y++)
			town_raw(f, f->w - 3, y, sv, LRG_VOXEL_AIR);
		city_fixture(f, f->w - 3, f->gy + 1 - k, sv, city->planks_stairs, 0, 1, 0);
	}
}
