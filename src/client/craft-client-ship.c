/* craft-client-ship.c - aboard the ship to Mars (0.79): the stars, the Moon
 * left behind and Mars growing ahead, and the ship's gauges
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The ship itself is blocks and stands still; that it goes somewhere is
 * told by what is outside.  Its nose is to the north (-Z), so Mars is there.
 */

#include "librecraft-client.h"
#include "craft-client-private.h"

#include <graylib.h>
#include <math.h>
#include <raylib.h>

#define STARS      (420)
#define FAR_AWAY   (180.0f)
#define STALE      (5 * G_USEC_PER_SEC)

/**
 * craft_client_ship_state: (skip)
 * @self: a client
 * @body: a SHIP packet's body
 *
 * Fix: CWE-1284 - the numbers are a server's: any that make no sense are
 * put within bounds before they size a bar or a planet.
 */
void
craft_client_ship_state(
	CraftClient *self,
	GVariant    *body
){
	CraftVoyage v = { 0 };
	gboolean home;

	g_variant_get(body, "(ddddddddu)", &v.done, &v.length, &v.air, &v.power, &v.heat, &v.water, &v.hull, &v.storm_left, &v.active);
	/* bound for the Moon, or over it (0x100) */
	home = (v.active & 0x100u) != 0;
	v.active &= 0xffu;
	v.spares = 1.0;
	if (!craft_voyage_check(&v))
		return;
	self->ship = v;
	self->ship_home = home;
	self->ship_at = g_get_monotonic_time();
}

/* a number from 0 to 1 that is @i's, always the same */
static gfloat
spread(
	guint i,
	guint k
){
	guint32 h = (i * 374761393u + k * 668265263u) ^ 0x5bd1e995u;

	h = (h ^ (h >> 13)) * 1274126177u;
	h ^= h >> 16;
	return (gfloat)(h & 0xffffu) / 65535.0f;
}

/* a ball far off in a direction, with patches on the face that is seen */
static void
planet(
	Vector3       eye,
	Vector3       dir,
	gfloat        r,
	Color         base,
	const gfloat (*spots)[3],
	const Color  *colours,
	guint         n
){
	Vector3 c = { eye.x + dir.x * FAR_AWAY, eye.y + dir.y * FAR_AWAY, eye.z + dir.z * FAR_AWAY };
	guint i;

	DrawSphereEx(c, r, 32, 32, base);
	for (i = 0; i < n; i++)
	{
		gfloat a = spots[i][0];
		gfloat b = spots[i][1];
		gfloat depth = sqrtf(MAX(0.0f, 1.0f - a * a - b * b)) * 0.94f;
		/* (it lies almost along Z: across is X, up is Y) */
		Vector3 p = { c.x + a * r, c.y + b * r, c.z - dir.z * depth * r };

		DrawSphereEx(p, r * spots[i][2], 14, 14, colours[i]);
	}
}

/**
 * craft_client_ship_draw_sky: (skip)
 * @self: a client
 *
 * In the crossing: stars all round, the Moon shrinking astern and Mars
 * ahead, from a spark to more than the window holds.  Drawn before the
 * blocks, which cover it.
 */
void
craft_client_ship_draw_sky(
	CraftClient *self
){
	static const gfloat craters[][3] = { { -0.3f, 0.3f, 0.22f }, { 0.35f, -0.1f, 0.28f }, { -0.1f, -0.45f, 0.18f } };
	static const Color greys[] = { { 120, 120, 118, 255 }, { 105, 105, 104, 255 }, { 130, 130, 128, 255 } };
	/* the dark plains, the great canyon, the volcano, the ice at the poles */
	static const gfloat marks[][3] = { { -0.40f, 0.12f, 0.30f }, { 0.35f, -0.22f, 0.34f }, { -0.05f, -0.10f, 0.12f },
	                                   { 0.12f, -0.12f, 0.12f }, { 0.48f, 0.35f, 0.14f }, { 0.0f, 0.93f, 0.26f }, { 0.05f, -0.95f, 0.20f } };
	static const Color reds[] = { { 140, 66, 40, 255 }, { 150, 74, 46, 255 }, { 112, 48, 32, 255 }, { 112, 48, 32, 255 },
	                              { 214, 140, 96, 255 }, { 240, 236, 232, 255 }, { 236, 230, 226, 255 } };
	Vector3 eye;
	Vector3 ahead = { 0.05f, 0.04f, -0.998f };
	Vector3 astern = { 0.12f, 0.10f, 0.988f };
	gfloat share;
	guint i;

	if (craft_dimension_at(self->pos[0], self->pos[2]) != CRAFT_DIMENSION_TRANSIT)
		return;
	eye.x = (gfloat)(self->pos[0] - self->origin[0]);
	eye.y = (gfloat)(self->pos[1] + 1.6 - self->origin[1]);
	eye.z = (gfloat)(self->pos[2] - self->origin[2]);
	for (i = 0; i < STARS; i++)
	{
		gfloat up = spread(i, 1) * 2.0f - 1.0f;
		gfloat round = spread(i, 2) * 6.2831853f;
		gfloat flat = sqrtf(1.0f - up * up);
		gfloat size = 0.18f + spread(i, 3) * spread(i, 4) * 0.6f;
		guint8 light = (guint8)(130.0f + spread(i, 5) * 125.0f);
		Vector3 at = { eye.x + cosf(round) * flat * (FAR_AWAY + 60.0f), eye.y + up * (FAR_AWAY + 60.0f),
		               eye.z + sinf(round) * flat * (FAR_AWAY + 60.0f) };
		Color c = { light, light, light, 255 };

		/* a few are warm, a few blue */
		if (i % 7 == 0)
			c.b = (guint8)(light * 0.7f);
		else if (i % 7 == 3)
			c.r = (guint8)(light * 0.75f);
		DrawCube(at, size, size, size, c);
	}
	share = (self->ship_at != 0 && self->ship.length > 0.0) ? (gfloat)CLAMP(self->ship.done / self->ship.length, 0.0, 1.0) : 0.0f;
	if (self->ship_home)
	{
		/* the way back: the ship has turned round */
		planet(eye, astern, 70.0f / (1.0f + 25.0f * share), (Color){ 186, 96, 58, 255 }, marks, reds, G_N_ELEMENTS(marks));
		planet(eye, ahead, 50.0f / (1.0f + 25.0f * (1.0f - share)), (Color){ 150, 150, 147, 255 }, craters, greys, G_N_ELEMENTS(craters));
		return;
	}
	/* near things grow as one over the distance: slowly, then all at once */
	planet(eye, ahead, 70.0f / (1.0f + 25.0f * (1.0f - share)), (Color){ 186, 96, 58, 255 }, marks, reds, G_N_ELEMENTS(marks));
	planet(eye, astern, 50.0f / (1.0f + 25.0f * share), (Color){ 150, 150, 147, 255 }, craters, greys, G_N_ELEMENTS(craters));
}

/**
 * craft_client_ship_hud: (skip)
 * @self: a client
 * @scale: the HUD's scale
 *
 * Aboard: how far, how long still, the five stores, and what is wrong.
 */
void
craft_client_ship_hud(
	CraftClient *self,
	gint         scale
){
	static const gchar *const troubles[CRAFT_VOYAGE_N_FAULTS] = {
		"HULL BREACH", "REACTOR TRIPPED", "FIRE", "OFF COURSE", "SOLAR STORM" };
	const CraftVoyage *v = &self->ship;
	const gdouble stores[] = { v->air, v->power, v->heat, v->water, v->hull };
	static const gchar *const names[] = { "Air", "Power", "Heat", "Water", "Hull" };
	gint w = 110 * scale;
	gint fs = 8 * scale;
	/* (the guide has the right) */
	gint x = 10 * scale;
	gint y = 10 * scale;
	gint left;
	guint i;

	if (self->ship_at == 0 || g_get_monotonic_time() - self->ship_at > STALE ||
	    craft_dimension_at(self->pos[0], self->pos[2]) != CRAFT_DIMENSION_TRANSIT)
		return;
	left = (gint)MAX(v->length - v->done, 0.0);
	DrawRectangle(x - 4 * scale, y - 4 * scale, w + 8 * scale, 74 * scale, (Color){ 0, 0, 0, 150 });
	DrawText(left > 0 ? TextFormat("%s %d:%02d", self->ship_home ? "The Moon" : "Mars", left / 60, left % 60)
	                  : TextFormat("In orbit of %s", self->ship_home ? "the Moon" : "Mars"), x, y, fs, (Color){ 240, 170, 120, 255 });
	y += 10 * scale;
	DrawRectangle(x, y, w, 4 * scale, (Color){ 60, 50, 46, 255 });
	DrawRectangle(x, y, (gint)(w * CLAMP(v->done / v->length, 0.0, 1.0)), 4 * scale, (Color){ 214, 108, 62, 255 });
	y += 8 * scale;
	for (i = 0; i < G_N_ELEMENTS(stores); i++, y += 10 * scale)
	{
		Color c = (stores[i] < 0.25) ? (Color){ 230, 70, 60, 255 } : (stores[i] < 0.5) ? (Color){ 255, 170, 60, 255 }
		                                                                               : (Color){ 120, 200, 255, 255 };

		DrawText(names[i], x, y, fs, (Color){ 220, 220, 220, 255 });
		DrawRectangle(x + 36 * scale, y + scale, w - 36 * scale, 6 * scale, (Color){ 50, 50, 56, 255 });
		DrawRectangle(x + 36 * scale, y + scale, (gint)((w - 36 * scale) * stores[i]), 6 * scale, c);
	}
	/* below the panel, blinking: what to see to */
	y += 6 * scale;
	for (i = 0; i < CRAFT_VOYAGE_N_FAULTS; i++)
	{
		if (!craft_voyage_has(v, (CraftVoyageFault)i))
			continue;
		/* (0.97) on a ground of its own: red on the ship's white walls was not to be read */
		DrawRectangle(x - 4 * scale, y - 2 * scale, w + 8 * scale, 13 * scale,
		              (g_get_monotonic_time() / (G_USEC_PER_SEC / 2)) % 2 == 0 ? (Color){ 150, 24, 16, 230 } : (Color){ 0, 0, 0, 190 });
		DrawText(troubles[i], x, y, 10 * scale, (Color){ 255, 226, 216, 255 });
		y += 14 * scale;
	}
}
