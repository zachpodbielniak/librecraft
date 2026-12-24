/* craft-noise.h - the noise worlds are made of
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_NOISE_H
#define CRAFT_NOISE_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <libregnum.h>

G_BEGIN_DECLS

gfloat
craft_noise_fbm2(
	gfloat  x,
	gfloat  z,
	gint    octaves,
	guint32 seed
);

gfloat
craft_noise_fbm3(
	gfloat  x,
	gfloat  y,
	gfloat  z,
	gint    octaves,
	guint32 seed
);

G_END_DECLS

#endif /* CRAFT_NOISE_H */
