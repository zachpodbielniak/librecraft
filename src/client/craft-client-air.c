/* craft-client-air.c - the air around, on the screen (0.94): a gas meter's
 * numbers, the haze of fumes, what a diver's tank still has
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * GASES comes once a second while there is something in the air (craft-gases.c).
 */

#include "craft-client-private.h"

#include <math.h>

/**
 * craft_client_wears: (skip)
 * @self: a client
 * @name: an item
 *
 * Returns: whether the player wears it
 */
gboolean
craft_client_wears(
	CraftClient *self,
	const gchar *name
){
	guint16 item = (self->items != NULL) ? craft_item_registry_lookup(self->items, name) : CRAFT_ITEM_NONE;
	guint i;

	for (i = 0; item != CRAFT_ITEM_NONE && i < CRAFT_ARMOUR_N_SLOTS; i++)
		if (self->armour[i].item == item && self->armour[i].count > 0)
			return TRUE;
	return FALSE;
}

/* a line with a shadow, at the left over the chat */
static void
line_at(
	const gchar *text,
	gint         x,
	gint         y,
	gint         size,
	Color        color
){
	DrawText(text, x + 1, y + 1, size, (Color){ 0, 0, 0, 170 });
	DrawText(text, x, y, size, color);
}

/**
 * craft_client_air_hud: (skip)
 * @self: a client
 * @scale: the HUD's
 */
void
craft_client_air_hud(
	CraftClient *self,
	gint         scale
){
	gint fs = 9 * scale;
	const CraftItemStack *tank = &self->armour[CRAFT_ARMOUR_BACK];
	const CraftItemDef *def = craft_item_stack_is_empty(tank) ? NULL : craft_item_registry_get(self->items, tank->item);

	/* 1. fumes: the edges darken and pulse, more the worse it is */
	self->room_haze += (self->room_bad - self->room_haze) * MIN(1.0, GetFrameTime() * 0.8);
	if (self->room_haze > 0.05)
	{
		guint8 a = (guint8)(CLAMP(self->room_haze * (0.85 + 0.15 * sin(GetTime() * 2.6)), 0.0, 1.0) * 200.0);
		Color thick = { 46, 42, 34, a };
		Color none = { 46, 42, 34, 0 };
		gint w = self->width / 3;
		gint h = self->height / 3;

		DrawRectangleGradientH(0, 0, w, self->height, thick, none);
		DrawRectangleGradientH(self->width - w, 0, w, self->height, none, thick);
		DrawRectangleGradientV(0, 0, self->width, h, thick, none);
		DrawRectangleGradientV(0, self->height - h, self->width, h, none, thick);
	}
	/* 2. the meter, for who carries one */
	if (self->room_meter)
	{
		gint x = self->width - 118 * scale;
		gint y = self->height - 122 * scale;
		Color good = { 150, 255, 180, 255 };
		Color bad = { 255, 120, 90, 255 };

		DrawRectangle(x - 5 * scale, y - 4 * scale, 116 * scale, 41 * scale, (Color){ 18, 28, 24, 205 });
		DrawRectangleLines(x - 5 * scale, y - 4 * scale, 116 * scale, 41 * scale, (Color){ 224, 162, 27, 255 });
		line_at(TextFormat("oxygen  %.1f %%", self->room_oxygen), x, y, fs, self->room_oxygen < 17.0 ? bad : good);
		line_at(TextFormat("fumes  %.2f %%", self->room_fumes), x, y + 12 * scale, fs, self->room_bad >= 0.34 ? bad : good);
		line_at(TextFormat("coal gas  %.1f %%%s", self->room_gas, (self->room_gas >= 5.0 && self->room_gas <= 15.0) ? "  EXPLOSIVE" : ""), x,
		        y + 24 * scale, fs, self->room_gas >= 2.0 ? bad : good);
	}
	/* 3. a diver's tank, while it is needed or not full */
	if (def != NULL && g_strcmp0(def->name, "scuba_tank") == 0 && (self->eye_fluid != LRG_VOXEL_AIR || tank->damage > 0))
	{
		gint left = MAX((gint)def->durability - (gint)tank->damage, 0);
		gfloat f = (gfloat)left / (gfloat)MAX(def->durability, 1u);
		gint w = 90 * scale;
		gint x = self->width / 2 - w / 2;
		gint y = self->height - 64 * scale;

		DrawRectangle(x - scale, y - scale, w + 2 * scale, 7 * scale, (Color){ 0, 0, 0, 160 });
		DrawRectangle(x, y, (gint)((gfloat)w * f), 5 * scale, f < 0.12f ? (Color){ 235, 80, 60, 255 } : (Color){ 110, 200, 235, 255 });
		line_at(TextFormat("tank  %d:%02d", left / 60, left % 60), x, y - 11 * scale, 8 * scale, RAYWHITE);
	}
}
