/* craft-client-wires.c - overhead wires: the cables strung between
 * utility poles, drawn sagging between their crossarms
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The server sends every span in one WIRES packet when a player joins and
 * again whenever a span is strung or a pole goes (craft-network.c).  The
 * client keeps the list as it came and draws each span as three cables,
 * one from each insulator of one pole's crossarm to the same insulator
 * of the other's, hanging as a catenary-like curve (a parabola, which
 * looks the same at these sags): the middle drops SAG_PER_BLOCK for
 * every block of span.
 *
 * Only spans with an end within DRAW_RANGE of the camera are drawn, as
 * line segments (raylib's DrawLine3D, a handful a span), so even a long
 * transmission line costs little.  Everything here runs on the main
 * thread.
 */

#include "craft-client-private.h"

#include <math.h>
#include <string.h>

#define SEGMENTS        (12)      /* line pieces a cable */
#define SAG_PER_BLOCK   (0.045)   /* blocks the middle hangs, per block of span */
#define DRAW_RANGE      (160.0)   /* blocks from the camera to either pole */
#define CROSSARM_Y      (0.92)    /* the insulators' tops, above the pole's block */
#define MAX_SPANS       (16384u)  /* as many as a server may hold */

/**
 * craft_client_wires_packet:
 * @self: a client
 * @body: a WIRES body, `(a(iiiiii))`
 *
 * Takes the server's list of spans in place of the last one.  A list
 * longer than any server keeps is cut short.
 */
void
craft_client_wires_packet(
	CraftClient *self,
	GVariant    *body
){
	g_autoptr(GVariant) list = g_variant_get_child_value(body, 0);
	GVariantIter iter;
	gint v[6];

	if (self->wires == NULL)
		self->wires = g_array_new(FALSE, FALSE, sizeof(CraftClientWire));
	g_array_set_size(self->wires, 0);
	g_variant_iter_init(&iter, list);
	while (self->wires->len < MAX_SPANS &&
	       g_variant_iter_next(&iter, "(iiiiii)", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]))
	{
		CraftClientWire w;

		memcpy(w.a, v, sizeof(w.a));
		memcpy(w.b, v + 3, sizeof(w.b));
		g_array_append_val(self->wires, w);
	}
}

/**
 * craft_client_wires_reset:
 * @self: a client
 *
 * Forgets every span (leaving a world).
 */
void
craft_client_wires_reset(
	CraftClient *self
){
	if (self->wires != NULL)
		g_array_set_size(self->wires, 0);
}

/**
 * craft_client_wires_shutdown:
 * @self: a client
 *
 * Frees the list (closing the client).
 */
void
craft_client_wires_shutdown(
	CraftClient *self
){
	g_clear_pointer(&self->wires, g_array_unref);
}

/* arm_offset: where an insulator of pole @p sits, across the crossarm
 * (the arm runs across its facing): @k is -1, 0 or 1 */
static void
arm_offset(
	CraftClient *self,
	const gint  *p,
	gint         k,
	gdouble     *out
){
	guint16 state = lrg_voxel_world_get_state(self->world, p[0], p[1], p[2]);
	guint facing = (state >> 8) & 3u;
	gdouble across = 0.40 * (gdouble)k;

	out[0] = p[0] + 0.5;
	out[1] = p[1] + CROSSARM_Y;
	out[2] = p[2] + 0.5;
	/* the arm lies along X when the pole faces north or south (0, 2),
	 * along Z when east or west (1, 3): the boxes rotate with facing */
	if (facing == 0 || facing == 2)
		out[0] += across;
	else
		out[2] += across;
}

/**
 * craft_client_wires_draw:
 * @self: a client
 *
 * Draws the spans near the camera, in the 3D pass (after the terrain, so
 * the depth test hides cables behind hills).
 */
void
craft_client_wires_draw(
	CraftClient *self
){
	Color copper = { 58, 46, 40, 255 };
	guint i;

	if (self->wires == NULL || self->wires->len == 0)
		return;
	for (i = 0; i < self->wires->len; i++)
	{
		CraftClientWire *w = &g_array_index(self->wires, CraftClientWire, i);
		gdouble da = hypot(w->a[0] + 0.5 - self->pos[0], w->a[2] + 0.5 - self->pos[2]);
		gdouble db = hypot(w->b[0] + 0.5 - self->pos[0], w->b[2] + 0.5 - self->pos[2]);
		gint flip = 1;
		gint k;

		if (MIN(da, db) > DRAW_RANGE)
			continue;
		/* pair the insulators by side of the span (left with left): an arm
		 * may lie either way, so compare where each pole's k = 1 insulator
		 * falls across the line between them, and mirror the far one when
		 * they fall on opposite sides (else the cables cross) */
		{
			gdouble pa[3];
			gdouble pb[3];
			gdouble perp[2] = { -(gdouble)(w->b[2] - w->a[2]), (gdouble)(w->b[0] - w->a[0]) };
			gdouble sa;
			gdouble sb;

			arm_offset(self, w->a, 1, pa);
			arm_offset(self, w->b, 1, pb);
			sa = (pa[0] - w->a[0] - 0.5) * perp[0] + (pa[2] - w->a[2] - 0.5) * perp[1];
			sb = (pb[0] - w->b[0] - 0.5) * perp[0] + (pb[2] - w->b[2] - 0.5) * perp[1];
			if (sa * sb < 0.0)
				flip = -1;
		}
		for (k = -1; k <= 1; k++)
		{
			gdouble a[3];
			gdouble b[3];
			gdouble span;
			gdouble sag;
			Vector3 last;
			gint s;

			arm_offset(self, w->a, k, a);
			arm_offset(self, w->b, k * flip, b);
			span = sqrt((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]));
			sag = SAG_PER_BLOCK * span;
			last = (Vector3){ (gfloat)(a[0] - self->origin[0]), (gfloat)(a[1] - self->origin[1]),
			                  (gfloat)(a[2] - self->origin[2]) };
			for (s = 1; s <= SEGMENTS; s++)
			{
				gdouble t = (gdouble)s / SEGMENTS;
				gdouble y = a[1] + (b[1] - a[1]) * t - sag * 4.0 * t * (1.0 - t);
				Vector3 next = { (gfloat)(a[0] + (b[0] - a[0]) * t - self->origin[0]),
				                 (gfloat)(y - self->origin[1]),
				                 (gfloat)(a[2] + (b[2] - a[2]) * t - self->origin[2]) };

				DrawLine3D(last, next, copper);
				last = next;
			}
		}
	}
}
