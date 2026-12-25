/* craft-client-plan.c - the ghost of what the AI wants to build (0.87)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The server sends the blocks of a plan (BUILD_PLAN) and takes them away
 * again when it is built or refused.  Blocks to come are blue-green
 * boxes, blocks to go are red ones.
 */
#include "librecraft-client.h"

#include "craft-client-private.h"

#include <math.h>
#include <raylib.h>

/* more than a server's largest plan */
#define PLAN_MOST (8192)
#define PLAN_FAR  (96.0)

typedef struct
{
	gint    at[3];
	guint16 id;
} Cell;

/**
 * craft_client_plan_packet: (skip)
 * @self: a client
 * @body: a BUILD_PLAN body
 */
void
craft_client_plan_packet(
	CraftClient *self,
	GVariant    *body
){
	g_autoptr(GVariantIter) list = NULL;
	Cell c;

	g_clear_pointer(&self->plan, g_array_unref);
	g_variant_get(body, "(a(iiiq))", &list);
	while (g_variant_iter_next(list, "(iiiq)", &c.at[0], &c.at[1], &c.at[2], &c.id))
	{
		/* Fix: CWE-789 - a server's list has an end here, whatever it sends */
		if (self->plan != NULL && self->plan->len >= PLAN_MOST)
			break;
		if (self->plan == NULL)
			self->plan = g_array_new(FALSE, FALSE, sizeof(Cell));
		g_array_append_val(self->plan, c);
	}
}

/* a place as one number: 26 bits across, 12 up */
static gint64
cell_key(
	gint x,
	gint y,
	gint z
){
	return ((gint64)(x & 0x3ffffff) << 38) | ((gint64)(z & 0x3ffffff) << 12) | (gint64)(y & 0xfff);
}

/* whether the plan has a block of the same sort there: the face between them
 * is not drawn, so that a wall is a wall and no lattice */
static gboolean
planned(
	GHashTable *cells,
	gint        x,
	gint        y,
	gint        z,
	gboolean    gone
){
	gint64 key = cell_key(x, y, z);
	gpointer v;

	return g_hash_table_lookup_extended(cells, &key, NULL, &v) && (GPOINTER_TO_UINT(v) != 0) == gone;
}

/**
 * craft_client_plan_draw: (skip)
 * @self: a client, inside the 3D pass, after the world
 */
void
craft_client_plan_draw(
	CraftClient *self
){
	/* the four corners of each side, counter-clockwise from outside */
	static const gint sides[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
	static const guint8 corners[6][4][3] = {
		{ { 1, 0, 0 }, { 1, 1, 0 }, { 1, 1, 1 }, { 1, 0, 1 } }, { { 0, 0, 1 }, { 0, 1, 1 }, { 0, 1, 0 }, { 0, 0, 0 } },
		{ { 0, 1, 0 }, { 0, 1, 1 }, { 1, 1, 1 }, { 1, 1, 0 } }, { { 0, 0, 1 }, { 0, 0, 0 }, { 1, 0, 0 }, { 1, 0, 1 } },
		{ { 1, 0, 1 }, { 1, 1, 1 }, { 0, 1, 1 }, { 0, 0, 1 } }, { { 0, 0, 0 }, { 0, 1, 0 }, { 1, 1, 0 }, { 1, 0, 0 } }
	};
	g_autoptr(GHashTable) cells = NULL;
	guint8 pulse = (guint8)(80.0 + 30.0 * sin(GetTime() * 3.0));
	guint i;
	guint k;
	guint j;

	if (self->plan == NULL)
		return;
	cells = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	for (i = 0; i < self->plan->len; i++)
	{
		const Cell *c = &g_array_index(self->plan, Cell, i);
		gint64 key = cell_key(c->at[0], c->at[1], c->at[2]);

		g_hash_table_replace(cells, g_memdup2(&key, sizeof(key)), GUINT_TO_POINTER(c->id == LRG_VOXEL_AIR ? 1u : 0u));
	}
	for (i = 0; i < self->plan->len; i++)
	{
		const Cell *c = &g_array_index(self->plan, Cell, i);
		gboolean gone = c->id == LRG_VOXEL_AIR;
		Color fill = gone ? (Color){ 235, 80, 60, pulse } : (Color){ 80, 220, 210, pulse };
		Color line = gone ? (Color){ 255, 150, 130, 255 } : (Color){ 190, 255, 250, 255 };

		if (fabs(c->at[0] - self->pos[0]) > PLAN_FAR || fabs(c->at[2] - self->pos[2]) > PLAN_FAR)
			continue;
		for (k = 0; k < 6; k++)
		{
			Vector3 p[4];

			if (planned(cells, c->at[0] + sides[k][0], c->at[1] + sides[k][1], c->at[2] + sides[k][2], gone))
				continue;
			/* a hair outside, so that a block to go is covered and does not flicker */
			for (j = 0; j < 4; j++)
			{
				p[j].x = (gfloat)(c->at[0] - self->origin[0] + corners[k][j][0] + sides[k][0] * 0.01);
				p[j].y = (gfloat)(c->at[1] - self->origin[1] + corners[k][j][1] + sides[k][1] * 0.01);
				p[j].z = (gfloat)(c->at[2] - self->origin[2] + corners[k][j][2] + sides[k][2] * 0.01);
			}
			DrawTriangle3D(p[0], p[1], p[2], fill);
			DrawTriangle3D(p[0], p[2], p[3], fill);
			for (j = 0; j < 4; j++)
				DrawLine3D(p[j], p[(j + 1) & 3], line);
		}
	}
}
