/* craft-noise.c - the noise worlds are made of
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A saved world holds only the chunks someone changed; the rest must come
 * out of its seed block for block as it did before.  So the sum of octaves
 * is kept here and not taken from the engine: libregnum 0.34 made
 * lrg_noise_fbm2() finer, which is better for textures and would have moved
 * hills and caves in every world.  The arithmetic is that of libregnum 0.33,
 * rounding included: do not improve it (tests/test-golden.c).
 */
#include "librecraft.h"

static guint32
mix(
	guint32 h
){
	h ^= h >> 16;
	h *= 0x7feb352dU;
	h ^= h >> 15;
	h *= 0x846ca68bU;
	h ^= h >> 16;
	return h;
}

/* [0, 4096) from a hash */
static gdouble
shift(
	guint32 h
){
	return (gfloat)(h >> 8) * (1.0f / 16777216.0f) * 4096.0;
}

/* the seed of octave @i and how far it is shifted, so that octaves do not
 * share their zeros at the origin */
static guint32
octave(
	guint32  seed,
	gint     i,
	gdouble *off
){
	guint32 h = mix(seed ^ ((guint32)(i + 1) * 0x9e3779b9U));

	off[0] = shift(mix(h ^ 0x68e31da4U));
	off[1] = shift(mix(h ^ 0xb5297a4dU));
	off[2] = shift(mix(h ^ 0x1b56c4e9U));
	return h;
}

/**
 * craft_noise_fbm2: (skip)
 * @x: X
 * @z: Z
 * @octaves: how many layers of noise are added up
 * @seed: the seed
 *
 * Simplex noise in octaves, each twice as fine and half as strong.
 *
 * Returns: a value in [-1, 1], the same for ever
 */
gfloat
craft_noise_fbm2(
	gfloat  x,
	gfloat  z,
	gint    octaves,
	guint32 seed
){
	gdouble sum = 0.0;
	gdouble norm = 0.0;
	gdouble amp = 1.0;
	gdouble freq = 1.0;
	gint i;

	g_return_val_if_fail(octaves > 0, 0.0f);
	for (i = 0; i < octaves; i++)
	{
		gdouble off[3];
		guint32 s = octave(seed, i, off);

		sum += amp * (gdouble)lrg_noise_simplex2((gfloat)((gdouble)x * freq + off[0]), (gfloat)((gdouble)z * freq + off[1]), s);
		norm += amp;
		amp *= 0.5;
		freq *= 2.0;
	}
	return (gfloat)CLAMP(sum / norm, -1.0, 1.0);
}

/**
 * craft_noise_fbm3: (skip)
 * @x: X
 * @y: Y
 * @z: Z
 * @octaves: how many layers of noise are added up
 * @seed: the seed
 *
 * craft_noise_fbm2() in three dimensions.
 *
 * Returns: a value in [-1, 1], the same for ever
 */
gfloat
craft_noise_fbm3(
	gfloat  x,
	gfloat  y,
	gfloat  z,
	gint    octaves,
	guint32 seed
){
	gdouble sum = 0.0;
	gdouble norm = 0.0;
	gdouble amp = 1.0;
	gdouble freq = 1.0;
	gint i;

	g_return_val_if_fail(octaves > 0, 0.0f);
	for (i = 0; i < octaves; i++)
	{
		gdouble off[3];
		guint32 s = octave(seed, i, off);

		sum += amp * (gdouble)lrg_noise_simplex3((gfloat)((gdouble)x * freq + off[0]), (gfloat)((gdouble)y * freq + off[1]),
		                                         (gfloat)((gdouble)z * freq + off[2]), s);
		norm += amp;
		amp *= 0.5;
		freq *= 2.0;
	}
	return (gfloat)CLAMP(sum / norm, -1.0, 1.0);
}
