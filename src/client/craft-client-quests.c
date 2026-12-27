/* craft-client-quests.c - the contract tracker (0.64)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The server sends the player's contracts as QUESTS (src/server/
 * craft-quests.c): a title, the progress and, for those that lead
 * somewhere (a trader to hand in at, a settlement to deliver to, a
 * compound), the place. The HUD lists them down the left side, each with
 * how far away and which way its place is.
 */

#include "librecraft-client.h"
#include "craft-client-private.h"

#include <math.h>

/**
 * craft_client_quests_packet: (skip)
 * @self: a client
 * @body: a QUESTS body
 */
void
craft_client_quests_packet(
	CraftClient *self,
	GVariant    *body
){
	g_clear_pointer(&self->quests, g_variant_unref);
	self->quests = g_variant_get_child_value(body, 0);
}

/**
 * craft_client_quests_reset: (skip)
 * @self: a client
 */
void
craft_client_quests_reset(
	CraftClient *self
){
	g_clear_pointer(&self->quests, g_variant_unref);
}

/**
 * craft_client_bearing: (skip)
 * @self: a client
 * @dx: X from the player
 * @dz: Z from the player
 *
 * Returns: (transfer none): which way that is from where they face
 */
const gchar *
craft_client_bearing(
	CraftClient *self,
	gdouble      dx,
	gdouble      dz
){
	gdouble yaw = self->yaw * G_PI / 180.0;
	gdouble ang = atan2(-dx, -dz) - yaw;

	while (ang > G_PI)
		ang -= 2.0 * G_PI;
	while (ang < -G_PI)
		ang += 2.0 * G_PI;
	return (fabs(ang) < G_PI / 8) ? "ahead" : (fabs(ang) > 7 * G_PI / 8) ? "behind"
	       : (ang > 0) ? "to your left" : "to your right";
}

/**
 * craft_client_quests_hud: (skip)
 * @self: a client
 * @scale: the HUD's scale
 *
 * The tracker: each contract's title and progress, and its place's
 * distance and bearing.
 */
void
craft_client_quests_hud(
	CraftClient *self,
	gint         scale
){
	GVariantIter iter;
	const gchar *title;
	const gchar *progress;
	gdouble x;
	gdouble z;
	gboolean where;
	gint y = 60 * scale;

	self->left_hud_y = y;
	if (self->quests == NULL || g_variant_n_children(self->quests) == 0 || self->dead)
		return;
	DrawText("Contracts", 6 * scale, y, 9 * scale, (Color){ 255, 220, 120, 255 });
	y += 11 * scale;
	g_variant_iter_init(&iter, self->quests);
	while (g_variant_iter_next(&iter, "(&s&sddb)", &title, &progress, &x, &z, &where))
	{
		const gchar *line;

		if (where && isfinite(x) && isfinite(z) && craft_dimension_at(x, z) == craft_dimension_at(self->pos[0], self->pos[2]))
		{
			gdouble dx = x - self->pos[0];
			gdouble dz = z - self->pos[2];

			line = TextFormat("%s: %s, %.0f m %s", title, progress, sqrt(dx * dx + dz * dz), craft_client_bearing(self, dx, dz));
		}
		else
			line = TextFormat("%s: %s", title, progress);
		DrawRectangle(4 * scale, y - scale, MeasureText(line, 8 * scale) + 4 * scale, 10 * scale, (Color){ 0, 0, 0, 110 });
		DrawText(line, 6 * scale, y, 8 * scale, RAYWHITE);
		y += 11 * scale;
	}
	self->left_hud_y = y;
}
