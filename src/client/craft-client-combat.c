/* craft-client-combat.c - guns, bows and armour on the client: firing, reloading, recoil, scopes, the HUD (0.41)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The client reads data/combat.yaml too, to know what the held item does:
 *
 *   a gun     the use key fires (held down, an automatic keeps firing at
 *             its rate); each shot is a SHOOT with where the player
 *             aims, and kicks the view up by the gun's recoil.  The
 *             client keeps to the gun's rate itself; the server holds it
 *             to it anyway.  The reload key sends RELOAD (it also clears
 *             a jam); the zoom key looks through a scope.
 *   a bow     held use draws it (a bar under the crosshair); letting go
 *             looses an arrow with the draw so far.
 *   the HUD   the held gun's rounds and their kind, the draw and the
 *             reload as bars, the armour worn.
 *
 * Main thread only.
 */

#include "craft-client-private.h"

#include <math.h>
#include <string.h>

/**
 * craft_client_combat_load: (skip)
 * @self: a client
 *
 * Reads the combat table once the items are known.
 */
void
craft_client_combat_load(
	CraftClient *self
){
	g_autoptr(GError) error = NULL;

	g_clear_object(&self->combat);
	g_clear_object(&self->hearing);
	self->ringing = 0.0;
	self->room_fumes = self->room_gas = self->room_bad = self->room_haze = 0.0;
	self->room_oxygen = 21.0;
	self->room_meter = FALSE;
	if (self->items == NULL)
		return;
	/* what is worn over the ears (0.94) */
	self->hearing = craft_hearing_table_load(NULL, self->items, &error);
	if (self->hearing == NULL)
		g_message("librecraft: hearing data does not load (%s)", error->message);
	g_clear_error(&error);
	self->combat = craft_combat_table_load(NULL, self->items, &error);
	if (self->combat == NULL)
		g_message("librecraft: combat data does not load (%s); guns will not fire", error->message);
}

/* the held item's gun spec, or %NULL */
static const CraftGunSpec *
held_gun(
	CraftClient *self
){
	const CraftItemStack *st = &self->inv[self->selected];

	return (self->combat != NULL && !craft_item_stack_is_empty(st)) ? craft_combat_table_gun(self->combat, st->item) : NULL;
}

/**
 * craft_client_combat_reach: (skip)
 * @self: a client
 *
 * Returns: how far the held weapon reaches (a spear further)
 */
gdouble
craft_client_combat_reach(
	CraftClient *self
){
	const CraftItemStack *st = &self->inv[self->selected];
	const CraftWeaponSpec *w = (self->combat != NULL && !craft_item_stack_is_empty(st))
	                           ? craft_combat_table_weapon(self->combat, st->item) : NULL;

	return (w != NULL) ? w->reach : 4.5;
}

/* sends one shot and kicks the view */
static void
shoot(
	CraftClient        *self,
	const CraftGunSpec *gun,
	gdouble             draw
){
	craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_SHOOT, "(ddd)", self->yaw, self->pitch, draw));
	self->next_shot = g_get_monotonic_time() + (gint64)gun->fire_ticks * 50000;
	/* recoil: up, and a little to a side.  A muzzle brake in the hotbar takes
	 * nearly half of it, but not over a suppressor (0.94) */
	{
		guint16 brake = craft_item_registry_lookup(self->items, "muzzle_brake");
		guint16 suppressor = craft_item_registry_lookup(self->items, "suppressor");
		gdouble recoil = gun->recoil;
		gboolean braked = FALSE;
		gboolean suppressed = FALSE;
		guint i;

		for (i = 0; i < CRAFT_INVENTORY_HOTBAR; i++)
		{
			braked = braked || (brake != CRAFT_ITEM_NONE && self->inv[i].item == brake);
			suppressed = suppressed || (suppressor != CRAFT_ITEM_NONE && self->inv[i].item == suppressor);
		}
		if (braked && !suppressed && gun->magazine > 0)
			recoil *= 0.55;
		self->pitch = MIN(89.0, self->pitch + recoil * (0.7 + 0.3 * g_random_double()));
		self->yaw += recoil * 0.25 * (g_random_double() - 0.5);
	}
}

/**
 * craft_client_gun_jammed: (skip)
 * @self: a client
 *
 * Returns: whether the gun in the hand is jammed: only a reload or a cleaning
 *   kit helps (0.123)
 */
gboolean
craft_client_gun_jammed(
	CraftClient *self
){
	return self->selected < G_N_ELEMENTS(self->jammed) && self->jammed[self->selected] != CRAFT_ITEM_NONE &&
	       self->jammed[self->selected] == self->inv[self->selected].item;
}

/**
 * craft_client_combat_update: (skip)
 * @self: a client
 * @dt: seconds since the last frame
 *
 * The use, reload and zoom keys with a gun or bow in hand.
 *
 * Returns: %TRUE when the held item is a gun or bow (the use key is
 *   taken: no block is used or placed)
 */
gboolean
craft_client_combat_update(
	CraftClient *self,
	gdouble      dt
){
	const CraftGunSpec *gun = held_gun(self);
	gint64 now = g_get_monotonic_time();

	/* the zoom lasts only while a scoped gun is held and the key is down */
	self->holds_scope = gun != NULL && gun->zoom > 1.0;
	self->zoom = (gun != NULL && gun->zoom > 1.0 && craft_client_key_down(self, CRAFT_KEY_ZOOM)) ? gun->zoom : 1.0;
	if (gun == NULL)
	{
		self->drawing = 0.0;
		self->reloading = 0.0;
		return FALSE;
	}

	/* the reload key: the server fills it (or clears a jam) over its reload time */
	if (craft_client_key_pressed(self, CRAFT_KEY_RELOAD) && self->reloading <= 0.0)
	{
		craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_RELOAD, "()"));
		self->reloading = gun->reload_ticks / 20.0;
		self->reload_total = self->reloading;
	}
	if (self->reloading > 0.0)
		self->reloading = MAX(0.0, self->reloading - dt);

	/* a bow: drawn while held, loosed on release */
	if (gun->draw_ticks > 0)
	{
		if (craft_client_key_down(self, CRAFT_KEY_USE))
			self->drawing = MIN(1.0, self->drawing + dt * 20.0 / gun->draw_ticks);
		else if (self->drawing > 0.0)
		{
			if (now >= self->next_shot)
				shoot(self, gun, self->drawing);
			self->drawing = 0.0;
		}
		return TRUE;
	}
	/* a gun: a press fires, an automatic keeps firing while held */
	if (self->reloading <= 0.0 && now >= self->next_shot &&
	    (craft_client_key_pressed(self, CRAFT_KEY_USE) || (gun->automatic && craft_client_key_down(self, CRAFT_KEY_USE))))
		shoot(self, gun, 1.0);
	return TRUE;
}

/**
 * craft_client_combat_hud: (skip)
 * @self: a client
 * @scale: the GUI scale
 *
 * The held gun's rounds, the bow's draw, the reload, the armour worn.
 */
void
craft_client_combat_hud(
	CraftClient *self,
	gint         scale
){
	/* (nobody shoots at the controls, and their keys are written there) */
	const CraftGunSpec *gun = (self->train_driving || self->driving) ? NULL : held_gun(self);
	gint cx = self->width / 2;
	gint y = self->height - 58 * scale;
	gdouble armour = 0.0;
	gdouble ballistic = 0.0;
	gint free_from = cx + 40 * scale;
	guint i;

	/* the armour worn: its points against blades and against bullets */
	for (i = 0; self->combat != NULL && i < 4; i++)
	{
		const CraftArmourSpec *a = craft_item_stack_is_empty(&self->armour[i]) ? NULL
		                           : craft_combat_table_armour(self->combat, self->armour[i].item);

		if (a != NULL)
		{
			armour += a->protect[CRAFT_DAMAGE_SLASH];
			ballistic += a->protect[CRAFT_DAMAGE_BALLISTIC];
		}
	}
	/* (at the controls the dashboard is written there) */
	/* (a wool hat is no "Armour 0, against bullets 0") */
	if ((armour >= 0.5 || ballistic >= 0.5) && self->vehicle == 0 && self->train == 0)
	{
		g_autofree gchar *text = g_strdup_printf("Armour %.0f, against bullets %.0f", armour, ballistic);

		/* (0.97) over the line that says how warm one is and the bar of a suit's air */
		/* (0.123: where one only gets thirsty the name is as high, and it stood in it) */
		if ((self->needs_flags & 3u) != 0)
			y -= 14 * scale;   /* (and over the name of what is held, which is higher there) */
		/* (the same test as the gauge's own: aboard a ship on its way there is one too) */
		if (self->o2_shown && craft_dimension_airless(craft_dimension_at(self->pos[0], self->pos[2])))
			y -= 20 * scale;
		DrawText(text, cx - 91 * scale + 1, y - 10 * scale + 1, 7 * scale, (Color){ 0, 0, 0, 190 });   /* (on a white wall it was not to be read) */
		DrawText(text, cx - 91 * scale, y - 10 * scale, 7 * scale, (Color){ 200, 210, 220, 255 });
		/* the rounds stand beside it, not on it (0.97) */
		free_from = MAX(free_from, cx - 91 * scale + MeasureText(text, 7 * scale) + 8 * scale);
		y = self->height - 58 * scale;
	}
	if (gun == NULL)
		return;

	/* the rounds loaded and their kind */
	if (gun->magazine > 0)
	{
		guint32 data = self->inv[self->selected].data;
		guint16 round = craft_gun_data_round(data);
		const CraftItemDef *def = (round != 0) ? craft_item_registry_get(self->items, round) : NULL;
		g_autofree gchar *text = g_strdup_printf("%u / %u  %s%s", craft_gun_data_count(data), gun->magazine,
		                                         def != NULL ? craft_client_item_label(self, def->id) : "empty",
		                                         craft_gun_data_fouling(data) > 120 ? "  (fouled)" : "");

		DrawText(text, free_from, y - 10 * scale, 8 * scale, RAYWHITE);
	}
	/* (0.123) a jam, where one looks while nothing comes out: it was one line in
	 * the chat, gone in a few seconds */
	if (craft_client_gun_jammed(self) && self->reloading <= 0.0)
	{
		g_autofree gchar *text = craft_client_guide_text(self, "JAMMED: reload with {reload}");
		gint w = MeasureText(text, 10 * scale);

		DrawRectangle(cx - w / 2 - 4 * scale, self->height / 2 + 14 * scale, w + 8 * scale, 14 * scale, (Color){ 0, 0, 0, 130 });
		DrawText(text, cx - w / 2, self->height / 2 + 16 * scale, 10 * scale, (Color){ 255, 120, 90, 255 });
	}
	/* a bow's draw, a reload */
	if (self->drawing > 0.0 || self->reloading > 0.0)
	{
		gdouble f = (self->drawing > 0.0) ? self->drawing : 1.0 - self->reloading / MAX(self->reload_total, 0.01);
		gint w = 40 * scale;

		DrawRectangle(cx - w / 2, self->height / 2 + 12 * scale, w, 3 * scale, (Color){ 40, 40, 44, 200 });
		DrawRectangle(cx - w / 2, self->height / 2 + 12 * scale, (gint)(w * CLAMP(f, 0.0, 1.0)), 3 * scale,
		              self->drawing > 0.0 ? (Color){ 230, 200, 80, 230 } : (Color){ 120, 180, 230, 230 });
	}
	/* a scope's view: dark around a circle */
	if (self->zoom > 1.0)
	{
		gint r = MIN(self->width, self->height) * 2 / 5;

		DrawRing((Vector2){ (gfloat)cx, (gfloat)self->height / 2.0f }, (gfloat)r, (gfloat)(self->width + self->height), 0.0f,
		         360.0f, 64, (Color){ 5, 5, 8, 255 });
		DrawLine(cx - r, self->height / 2, cx + r, self->height / 2, (Color){ 10, 10, 10, 255 });
		DrawLine(cx, self->height / 2 - r, cx, self->height / 2 + r, (Color){ 10, 10, 10, 255 });
	}
}

/**
 * craft_client_draw_projectile: (skip)
 * @self: a client
 * @e: a projectile entity
 * @at: (array fixed-size=3): where it is drawn this frame
 *
 * An arrow as a short brown shaft, a bullet as a thin grey streak, a
 * tracer as a bright orange one, each along its flight.  One that says where
 * it lands (0.97, the Colossus's embers) has a glowing ring drawn there.
 */
void
craft_client_draw_projectile(
	CraftClient       *self,
	CraftClientEntity *e,
	const gdouble     *at
){
	gdouble v[3] = { 0.0, 0.0, -1.0 };
	gboolean tracer = FALSE;
	gboolean arrow = FALSE;
	gdouble speed;
	gdouble len;
	Vector3 a;
	Vector3 b;

	if (e->extra != NULL)
	{
		g_variant_lookup(e->extra, "tracer", "b", &tracer);
		g_variant_lookup(e->extra, "arrow", "b", &arrow);
		g_variant_lookup(e->extra, "velocity", "(ddd)", &v[0], &v[1], &v[2]);
	}
	{
		gdouble l[4];

		if (e->extra != NULL && g_variant_lookup(e->extra, "lands", "(dddd)", &l[0], &l[1], &l[2], &l[3]) && isfinite(l[0] + l[1] + l[2]) &&
		    l[3] > 0.0 && l[3] < 16.0)
		{
			/* it fills as the ember comes nearer */
			gfloat full = (gfloat)CLAMP(1.0 - (at[1] - l[1]) / 16.0, 0.0, 1.0);
			Vector3 c = { (gfloat)(l[0] - self->origin[0]), (gfloat)(l[1] - self->origin[1]) + 0.03f, (gfloat)(l[2] - self->origin[2]) };
			guint k;

			/* one's own feet are out of sight: the screen says it (craft_client_boss_bar()) */
			if (hypot(self->pos[0] - l[0], self->pos[2] - l[2]) < l[3] + 0.3 && fabs(self->pos[1] - l[1]) < 3.0)
			{
				self->ember_surge = FALSE;
				g_variant_lookup(e->extra, "surge", "b", &self->ember_surge);
				self->ember_at = g_get_monotonic_time();
			}
			for (k = 0; k < 32; k++)
			{
				gfloat a0 = (gfloat)k * (gfloat)G_PI / 16.0f;
				gfloat a1 = (gfloat)(k + 1) * (gfloat)G_PI / 16.0f;
				Vector3 p = { c.x + cosf(a0) * (gfloat)l[3], c.y, c.z + sinf(a0) * (gfloat)l[3] };
				Vector3 q = { c.x + cosf(a1) * (gfloat)l[3], c.y, c.z + sinf(a1) * (gfloat)l[3] };

				DrawCylinderEx(p, q, 0.07f, 0.07f, 5, (Color){ 255, 120, 30, 255 });
			}
			DrawCylinder(c, (gfloat)l[3] * full, (gfloat)l[3] * full, 0.02f, 24, (Color){ 255, 90, 20, 110 });
		}
	}
	speed = sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
	if (speed < 0.01)
		return;
	/* the streak shows the distance of about a frame's flight */
	len = arrow ? 0.7 : MIN(tracer ? 6.0 : 2.5, speed / 60.0);
	a = (Vector3){ (gfloat)(at[0] - self->origin[0]), (gfloat)(at[1] - self->origin[1]), (gfloat)(at[2] - self->origin[2]) };
	b = (Vector3){ a.x - (gfloat)(v[0] / speed * len), a.y - (gfloat)(v[1] / speed * len), a.z - (gfloat)(v[2] / speed * len) };
	if (tracer)
		DrawCylinderEx(a, b, 0.04f, 0.02f, 5, (Color){ 255, 150, 40, 255 });
	else if (arrow)
		DrawCylinderEx(a, b, 0.025f, 0.025f, 5, (Color){ 120, 84, 50, 255 });
	else
		DrawCylinderEx(a, b, 0.012f, 0.006f, 4, (Color){ 200, 200, 190, 180 });
}
