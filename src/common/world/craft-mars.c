/* craft-mars.c - Mars's terrain (0.79): rust plains, dunes, canyons, dry
 * river beds, craters, great volcanoes with lava tubes, and ice caps
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Mars is a band of the one world far along Z (craft-dimension.h); its
 * chunks are generated here, from its own (0, 0).  Pure, like every terrain:
 * every choice is a hash of a position and the seed, and a crater or a
 * volcano reaching into a chunk is found by every chunk it touches.
 *
 *   height    70, long swells and small ones; the slow noises below are read
 *             at a place shifted by another, so no border runs straight
 *   dunes     where a slow noise is high: ridges across the wind, 5 high
 *   canyons   along the middle of another: 24 to 40 deep, with steps
 *   rivers    along the middle of a third: 5 deep, floors of clay
 *   craters   in cells of 72 blocks, one in two holding one
 *   volcanoes in cells of 4096, one each: 420 blocks across its foot, 110
 *             high, a caldera at the top; never within 900 blocks of (0, 0),
 *             where ships come down
 *   tubes     lava tubes, where two slow noises in three dimensions cross:
 *             under a volcano wide and many, under the plains few
 *             their walls hold fossils (0.80)
 *   caps      beyond 6000 blocks north and south: ice, thicker further on
 */

#include "librecraft.h"

#include <math.h>
#include <string.h>

#define BASE_Y        (70)
#define CRATER_CELL   (72)
#define VOLCANO_CELL  (4096)
#define VOLCANO_FOOT  (420.0)
#define VOLCANO_HIGH  (110.0)
#define CALDERA       (46.0)
#define CAP_AT        (6000.0)
#define CAP_BLEND     (200.0)
#define BEDROCK_TOP   (3)
#define TUBE_LOW      (14)

struct _CraftMars
{
	guint32 seed;
	guint16 dust;
	guint16 rock;
	guint16 sand;
	guint16 basalt;
	guint16 ice;
	guint16 deep_ice;
	guint16 clay;
	guint16 strata;
	guint16 hematite;
	guint16 perchlorate;
	guint16 rare;
	guint16 fossil;
	guint16 bedrock;
	CraftMarsSites *sites;    /* (owned) what people left there (0.80) */
};

/* what a column is, before its blocks */
typedef struct
{
	gint          top;      /* the Y of its highest block */
	CraftMarsLand land;
	gdouble       cap;      /* how deep the ice of a cap lies on it */
	gdouble       fire;     /* 0..1: how near a volcano's middle */
} Column;

/**
 * craft_mars_new: (skip)
 * @registry: the block registry
 * @seed: the world seed
 *
 * Returns: (transfer full): Mars's generator
 */
CraftMars *
craft_mars_new(
	LrgVoxelBlockRegistry *registry,
	guint32                seed
){
	CraftMars *self = g_new0(CraftMars, 1);
	guint16 *ids[] = { &self->dust, &self->sand, &self->basalt, &self->ice, &self->deep_ice, &self->clay, &self->strata,
	                   &self->hematite, &self->perchlorate, &self->rare, &self->fossil };
	static const gchar *const names[] = { "mars_dust", "mars_sand", "mars_basalt", "mars_ice", "mars_deep_ice", "mars_clay",
	                                      "mars_strata", "hematite_ore", "perchlorate_soil", "mars_rare_ore", "mars_fossil" };
	guint i;

	self->seed = seed ^ 0x6d617273u;
	self->rock = lrg_voxel_block_registry_lookup(registry, "mars_rock");
	if (self->rock == LRG_VOXEL_AIR)
		self->rock = lrg_voxel_block_registry_lookup(registry, "stone");
	/* a registry without one of them (a test's): rock instead */
	for (i = 0; i < G_N_ELEMENTS(ids); i++)
	{
		*ids[i] = lrg_voxel_block_registry_lookup(registry, names[i]);
		if (*ids[i] == LRG_VOXEL_AIR)
			*ids[i] = self->rock;
	}
	self->bedrock = lrg_voxel_block_registry_lookup(registry, "bedrock");
	self->sites = craft_mars_sites_new(registry);
	return self;
}

/**
 * craft_mars_free: (skip)
 * @self: (nullable): Mars's generator
 */
void
craft_mars_free(
	CraftMars *self
){
	if (self == NULL)
		return;
	craft_mars_sites_free(self->sites);
	g_free(self);
}

/**
 * craft_mars_get_seed: (skip)
 * @self: Mars's generator
 *
 * Returns: the seed its places are drawn from
 */
guint32
craft_mars_get_seed(
	CraftMars *self
){
	return self->seed;
}

/**
 * craft_mars_set_seed: (skip)
 * @self: Mars's generator
 * @seed: the world seed
 */
void
craft_mars_set_seed(
	CraftMars *self,
	guint32    seed
){
	self->seed = seed ^ 0x6d617273u;
}

static gdouble
unit3(
	CraftMars *self,
	gint       x,
	gint       y,
	gint       z,
	guint32    salt
){
	return (gdouble)(lrg_voxel_hash3(x, y, z, self->seed ^ salt) & 0xffffff) / (gdouble)0x1000000;
}

static gdouble
ease(
	gdouble f
){
	return f * f * (3.0 - 2.0 * f);
}

/* smooth value noise of the lattice @cell blocks wide, 0..1 */
static gdouble
noise(
	CraftMars *self,
	gint       x,
	gint       z,
	gint       cell,
	guint32    salt
){
	gint gx = (gint)floor((gdouble)x / cell);
	gint gz = (gint)floor((gdouble)z / cell);
	gdouble sx = ease(((gdouble)x - gx * (gdouble)cell) / cell);
	gdouble sz = ease(((gdouble)z - gz * (gdouble)cell) / cell);
	gdouble a = unit3(self, gx, 0, gz, salt);
	gdouble b = unit3(self, gx + 1, 0, gz, salt);
	gdouble c = unit3(self, gx, 0, gz + 1, salt);
	gdouble d = unit3(self, gx + 1, 0, gz + 1, salt);

	return (a + (b - a) * sx) + ((c + (d - c) * sx) - (a + (b - a) * sx)) * sz;
}

/* the same in three dimensions, @high blocks to a cell upwards */
static gdouble
noise3(
	CraftMars *self,
	gint       x,
	gint       y,
	gint       z,
	gint       cell,
	gint       high,
	guint32    salt
){
	gint gx = (gint)floor((gdouble)x / cell);
	gint gy = (gint)floor((gdouble)y / high);
	gint gz = (gint)floor((gdouble)z / cell);
	gdouble sx = ease(((gdouble)x - gx * (gdouble)cell) / cell);
	gdouble sy = ease(((gdouble)y - gy * (gdouble)high) / high);
	gdouble sz = ease(((gdouble)z - gz * (gdouble)cell) / cell);
	gdouble level[2];
	gint k;

	for (k = 0; k < 2; k++)
	{
		gdouble a = unit3(self, gx, gy + k, gz, salt);
		gdouble b = unit3(self, gx + 1, gy + k, gz, salt);
		gdouble c = unit3(self, gx, gy + k, gz + 1, salt);
		gdouble d = unit3(self, gx + 1, gy + k, gz + 1, salt);

		level[k] = (a + (b - a) * sx) + ((c + (d - c) * sx) - (a + (b - a) * sx)) * sz;
	}
	return level[0] + (level[1] - level[0]) * sy;
}

/* how much a volcano raises (x, z), and how near its middle it is (0..1) */
static gdouble
volcano(
	CraftMars *self,
	gint       x,
	gint       z,
	gdouble   *fire
){
	gint cx = (gint)floor((gdouble)x / VOLCANO_CELL);
	gint cz = (gint)floor((gdouble)z / VOLCANO_CELL);
	gdouble margin = 900.0;
	gdouble px = cx * (gdouble)VOLCANO_CELL + margin + unit3(self, cx, 1, cz, 0x701cu) * (VOLCANO_CELL - 2.0 * margin);
	gdouble pz = cz * (gdouble)VOLCANO_CELL + margin + unit3(self, cx, 2, cz, 0x701cu) * (VOLCANO_CELL - 2.0 * margin);
	gdouble d = sqrt((x + 0.5 - px) * (x + 0.5 - px) + (z + 0.5 - pz) * (z + 0.5 - pz));
	gdouble t;

	*fire = 0.0;
	/* (its foot is ragged) */
	d += (noise(self, x, z, 48, 0x701du) - 0.5) * 40.0;
	if (d >= VOLCANO_FOOT)
		return 0.0;
	t = 1.0 - MAX(d, 0.0) / VOLCANO_FOOT;
	*fire = t;
	if (d < CALDERA)
		/* the caldera: a floor 26 below the rim */
		return VOLCANO_HIGH * pow(1.0 - CALDERA / VOLCANO_FOOT, 1.6) - 26.0 * ease(MIN(1.0, (CALDERA - MAX(d, 0.0)) / 14.0));
	return VOLCANO_HIGH * pow(t, 1.6);
}

/* how the crater of (x, z)'s cell, if it has one, changes the ground */
static gdouble
crater(
	CraftMars *self,
	gint       x,
	gint       z
){
	gint cx = (gint)floor((gdouble)x / CRATER_CELL);
	gint cz = (gint)floor((gdouble)z / CRATER_CELL);
	gdouble r;
	gdouble px;
	gdouble pz;
	gdouble d;

	if (unit3(self, cx, 0, cz, 0xc4a7u) > 0.5)
		return 0.0;
	r = 5.0 + pow(unit3(self, cx, 0, cz, 0xc4a8u), 2.0) * 20.0;
	/* the bowl and its rim stay inside the cell: no crater crosses two */
	px = cx * (gdouble)CRATER_CELL + r * 1.3 + unit3(self, cx, 0, cz, 0xc4a9u) * (CRATER_CELL - r * 2.6);
	pz = cz * (gdouble)CRATER_CELL + r * 1.3 + unit3(self, cx, 0, cz, 0xc4aau) * (CRATER_CELL - r * 2.6);
	d = sqrt((x + 0.5 - px) * (x + 0.5 - px) + (z + 0.5 - pz) * (z + 0.5 - pz)) / r;
	if (d < 1.0)
		/* worn by the wind: shallower than the Moon's */
		return -r * 0.26 * (1.0 - d * d) + 1.4 * d * d;
	return (d < 1.3) ? 1.4 * (1.0 - (d - 1.0) / 0.3) : 0.0;
}

static void
column_at(
	CraftMars *self,
	gint       x,
	gint       z,
	Column    *out
){
	gdouble h = BASE_Y + (noise(self, x, z, 160, 0x1111u) - 0.5) * 22.0 + (noise(self, x, z, 34, 0x2222u) - 0.5) * 5.0;
	gdouble fire;
	gdouble up = volcano(self, x, z, &fire);
	gdouble calm = 1.0 - MIN(1.0, fire * 6.0);     /* nothing cuts a volcano's slopes */
	gint wx = x + (gint)((noise(self, x, z, 130, 0x3a21u) - 0.5) * 190.0);
	gint wz = z + (gint)((noise(self, x, z, 130, 0x3a22u) - 0.5) * 190.0);
	gdouble field = noise(self, wx, wz, 420, 0xd04eu);
	gdouble rift = fabs(noise(self, wx, wz, 700, 0xca40u) - 0.5) + (noise(self, x, z, 40, 0xca41u) - 0.5) * 0.012;
	gdouble bed = fabs(noise(self, wx, wz, 380, 0x4eebu) - 0.5) + (noise(self, x, z, 30, 0x4eecu) - 0.5) * 0.008;
	gdouble far = fabs((gdouble)z) + (noise(self, x, z, 120, 0x1cecu) - 0.5) * 160.0 - CAP_AT;

	out->land = CRAFT_MARS_PLAIN;
	out->fire = fire;
	out->cap = 0.0;
	h += crater(self, x, z) * calm;
	/* dunes: ridges across the wind, steep on their lee side */
	if (field > 0.62 && calm > 0.0)
	{
		gdouble share = MIN(1.0, (field - 0.62) * 12.0) * calm;
		gdouble along = (x * 0.92 + z * 0.39) / 26.0 + noise(self, x, z, 60, 0xd04fu) * 2.2;
		gdouble f = along - floor(along);

		h += share * 5.0 * ((f < 0.7) ? ease(f / 0.7) : ease((1.0 - f) / 0.3));
		out->land = CRAFT_MARS_DUNES;
	}
	/* a dry river */
	if (bed < 0.022 && calm > 0.0)
	{
		h -= 5.0 * ease(1.0 - MAX(bed, 0.0) / 0.022) * calm;
		if (bed < 0.013)
			out->land = CRAFT_MARS_RIVER;
	}
	/* a canyon: down in steps, a wide floor */
	if (rift < 0.040 && calm > 0.0)
	{
		gdouble t = MIN(1.0, (0.040 - rift) / 0.022);
		gdouble deep = 24.0 + noise(self, x, z, 500, 0xca42u) * 16.0;
		gdouble steps = 4.0;
		gdouble whole = floor(t * steps);

		/* each step: a ledge, then a wall */
		t = (whole + ease(CLAMP((t * steps - whole - 0.55) / 0.45, 0.0, 1.0))) / steps;
		h -= deep * MIN(t, 1.0) * calm;
		if (t > 0.05)
			out->land = CRAFT_MARS_CANYON;
	}
	h += up;
	if (fire > 0.04)
		out->land = CRAFT_MARS_VOLCANO;
	if (far > 0.0)
	{
		out->cap = 2.0 + 14.0 * ease(MIN(1.0, far / CAP_BLEND));
		h += out->cap * 0.7;
		out->land = CRAFT_MARS_ICE;
	}
	out->top = (gint)floor(h);
}

/* whether a lava tube runs through a block of rock */
static gboolean
tube(
	CraftMars    *self,
	const Column *c,
	gint          x,
	gint          y,
	gint          z
){
	gdouble wide = 0.022 + 0.03 * MIN(1.0, c->fire * 2.0);

	if (y < TUBE_LOW || y > c->top)
		return FALSE;
	/* it opens to the sky in few places: where the ground over it is thin
	 * and the roof has fallen in */
	if (y > c->top - 6 && noise(self, x, z, 44, 0x0f3eu) < 0.72)
		return FALSE;
	if (fabs(noise3(self, x, y, z, 56, 30, 0x7ab1u) - 0.5) > wide)
		return FALSE;
	return fabs(noise3(self, x, y, z, 48, 22, 0x7ab2u) - 0.5) < wide * 2.0;
}

/**
 * craft_mars_surface_height: (skip)
 * @self: Mars's generator
 * @x: X from Mars's origin
 * @z: Z from Mars's origin
 * @out_land: (out) (optional): what the land is like there
 *
 * Returns: the Y of the top solid block (or of a fallen-in lava tube's
 *   floor)
 */
gint
craft_mars_surface_height(
	CraftMars     *self,
	gint           x,
	gint           z,
	CraftMarsLand *out_land
){
	Column c;
	gint y;

	column_at(self, x, z, &c);
	if (out_land != NULL)
		*out_land = c.land;
	for (y = c.top; y > TUBE_LOW && tube(self, &c, x, y, z); y--)
		;
	return y;
}

/**
 * craft_mars_land_to_string: (skip)
 * @land: a kind of land
 *
 * Returns: its name, for players
 */
const gchar *
craft_mars_land_to_string(
	CraftMarsLand land
){
	static const gchar *const names[] = { "rust plains", "dunes", "canyon", "dry river", "volcano", "ice cap" };

	return ((guint)land < G_N_ELEMENTS(names)) ? names[land] : names[0];
}

/* the block of a column at a height at or under its top */
static guint16
block_at(
	CraftMars    *self,
	const Column *c,
	gint          x,
	gint          y,
	gint          z
){
	guint32 h = lrg_voxel_hash3(x, y, z, self->seed ^ 0x04e5u);
	guint32 vein = lrg_voxel_hash3(x >> 1, y >> 1, z >> 1, self->seed ^ 0x04e6u) & 0xffff;
	gint deep = c->top - y;

	if (y < BEDROCK_TOP)
		return self->bedrock;
	/* fossils in the walls of the lava tubes (0.80): the roll first, a tube
	 * costs far more to look for */
	if ((h & 0xffff) < 0x0140 && deep > 4 &&
	    (tube(self, c, x + 1, y, z) || tube(self, c, x - 1, y, z) || tube(self, c, x, y, z + 1) || tube(self, c, x, y, z - 1)))
		return self->fossil;
	if (c->cap > 0.0 && deep < (gint)c->cap)
		return (deep < 2) ? self->ice : self->deep_ice;
	/* what lies on top */
	switch (c->land)
	{
	case CRAFT_MARS_DUNES:
		if (deep < 6)
			return self->sand;
		break;
	case CRAFT_MARS_RIVER:
		if (deep < 3)
			return ((h & 0xff) < 20) ? self->perchlorate : self->clay;
		break;
	case CRAFT_MARS_VOLCANO:
		return ((vein < 0x0180) && deep > 8) ? self->rare : self->basalt;
	case CRAFT_MARS_CANYON:
		/* walls of layers; fossils lie in them, now and then */
		if (y > 24)
			return ((h & 0xffff) < 0x0018 && deep > 2) ? self->fossil : (((y + (gint)(noise(self, x, z, 90, 0x5a5au) * 6.0)) / 3) % 2 == 0) ? self->strata : self->rock;
		break;
	default:
		if (deep < 3)
			return ((h & 0xff) < 5) ? self->perchlorate : self->dust;
		break;
	}
	/* under it: ice in pockets, and ores in veins of eight */
	if (vein < 0x0240 && y < 62)
		return self->hematite;
	if (vein >= 0x0240 && vein < 0x02a0 && y < 34)
		return self->rare;
	if (deep > 7 && deep < 22 && noise3(self, x, y, z, 22, 9, 0x1ce5u) > 0.83)
		return self->deep_ice;
	return self->rock;
}

/**
 * craft_mars_generate: (skip)
 * @self: Mars's generator
 * @cx: chunk X (world chunks)
 * @cy: chunk Y
 * @cz: chunk Z (world chunks: Mars's origin is subtracted here)
 * @chunk: an empty chunk to fill
 */
void
craft_mars_generate(
	CraftMars     *self,
	gint           cx,
	gint           cy,
	gint           cz,
	LrgVoxelChunk *chunk
){
	gint x0 = cx * CRAFT_CHUNK_SIZE;
	gint y0 = cy * CRAFT_CHUNK_SIZE;
	gint z0 = cz * CRAFT_CHUNK_SIZE - CRAFT_MARS_ORIGIN_Z;
	gint lx;
	gint lz;

	for (lz = 0; lz < CRAFT_CHUNK_SIZE; lz++)
		for (lx = 0; lx < CRAFT_CHUNK_SIZE; lx++)
		{
			gint x = x0 + lx;
			gint z = z0 + lz;
			Column c;
			gint ly;

			column_at(self, x, z, &c);
			for (ly = 0; ly < CRAFT_CHUNK_SIZE; ly++)
			{
				gint y = y0 + ly;
				guint16 id;

				if (y > c.top || y < 0 || tube(self, &c, x, y, z))
					continue;
				id = block_at(self, &c, x, y, z);
				if (id != LRG_VOXEL_AIR)
					lrg_voxel_chunk_set(chunk, (guint)lx, (guint)ly, (guint)lz, id);
			}
		}
	craft_mars_sites_generate(self->sites, self, self->seed, x0, y0, z0, chunk);
}
