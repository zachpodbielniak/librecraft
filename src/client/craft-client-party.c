/* craft-client-party.c - the player's party on the screen (0.72)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The server sends the party twice a second as PARTY
 * (src/server/craft-party.c). It is drawn as a list at the left (name,
 * health, how far and which way), and as tags in the world where the
 * others and the markers are, seen through whatever is between. The mark
 * key puts a marker on what the player looks at.
 */

#include "librecraft-client.h"
#include "craft-client-private.h"

#include <math.h>
#include <string.h>

#define MARK_REACH   (160.0)
#define MAX_MEMBERS  (32)
#define MAX_MARKERS  (16)
/* a tag this many blocks away or nearer is what draw_name_tags() draws */
#define NEAR_TAG     (64.0)

static void
draw_text_shadow(
	const gchar *text,
	gint         x,
	gint         y,
	gint         size,
	Color        color
){
	DrawText(text, x + 2, y + 2, size, (Color){ 0, 0, 0, 160 });
	DrawText(text, x, y, size, color);
}

static gboolean
sane(
	const gdouble *p
){
	return isfinite(p[0]) && isfinite(p[1]) && isfinite(p[2]);
}

/**
 * craft_client_party_reset: (skip)
 * @self: a client
 */
void
craft_client_party_reset(
	CraftClient *self
){
	g_clear_pointer(&self->party, g_variant_unref);
}

/**
 * craft_client_party_packet: (skip)
 * @self: a client
 * @body: a PARTY body
 */
void
craft_client_party_packet(
	CraftClient *self,
	GVariant    *body
){
	gboolean in = FALSE;

	craft_client_party_reset(self);
	g_variant_get_child(body, 0, "b", &in);
	if (in)
		self->party = g_variant_ref(body);
}

/**
 * craft_client_party_has: (skip)
 * @self: a client
 * @name: a player
 *
 * Returns: whether they are in the player's party
 */
gboolean
craft_client_party_has(
	CraftClient *self,
	const gchar *name
){
	g_autoptr(GVariant) list = NULL;
	GVariantIter iter;
	const gchar *who;

	if (self->party == NULL)
		return FALSE;
	list = g_variant_get_child_value(self->party, 1);
	g_variant_iter_init(&iter, list);
	while (g_variant_iter_next(&iter, "(&sdddddb)", &who, NULL, NULL, NULL, NULL, NULL, NULL))
		if (g_strcmp0(who, name) == 0)
			return TRUE;
	return FALSE;
}

/**
 * craft_client_party_mark: (skip)
 * @self: a client
 *
 * The mark key: a marker on the block looked at, or where the look ends.
 */
void
craft_client_party_mark(
	CraftClient *self
){
	LrgVoxelRayHit hit;
	gdouble eye[3];
	gdouble dir[3];
	gdouble at[3];
	gchar text[3][G_ASCII_DTOSTR_BUF_SIZE];
	g_autofree gchar *line = NULL;
	guint i;

	craft_client_eye(self, eye, dir);
	if (lrg_voxel_world_raycast(self->world, LRG_VOXEL_RAY_VISIBLE, eye[0], eye[1], eye[2], dir[0], dir[1], dir[2], MARK_REACH, &hit))
	{
		at[0] = hit.x + 0.5;
		at[1] = hit.y + 1.0;
		at[2] = hit.z + 0.5;
	}
	else
		for (i = 0; i < 3; i++)
			at[i] = eye[i] + dir[i] * MARK_REACH;
	for (i = 0; i < 3; i++)
		g_ascii_formatd(text[i], sizeof(text[i]), "%.1f", at[i]);
	line = g_strdup_printf("/party mark %s %s %s", text[0], text[1], text[2]);
	craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
}

/* tag: @text over the world at @at; far things are drawn on the line to
 * them, since the camera sees no farther than its far plane */
static void
tag(
	CraftClient   *self,
	const gdouble *at,
	const gchar   *text,
	Color          color,
	gboolean       diamond,
	gint           scale
){
	gdouble eye[3];
	gdouble dir[3];
	gdouble d[3];
	gdouble far;
	gdouble shrink;
	GrlVector3 p;
	GrlVector2 screen;
	gfloat depth;
	gint w = MeasureText(text, 8 * scale);
	gint x;
	gint y;

	craft_client_eye(self, eye, dir);
	d[0] = at[0] - eye[0];
	d[1] = at[1] - eye[1];
	d[2] = at[2] - eye[2];
	far = sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
	shrink = far > 100.0 ? 100.0 / far : 1.0;
	/* render space: relative to the frame's origin */
	p.x = (gfloat)(eye[0] + d[0] * shrink - self->origin[0]);
	p.y = (gfloat)(eye[1] + d[1] * shrink - self->origin[1]);
	p.z = (gfloat)(eye[2] + d[2] * shrink - self->origin[2]);
	if (!lrg_camera3d_project_point(self->camera, &p, self->width, self->height, &screen, &depth))
		return;
	x = (gint)screen.x;
	y = (gint)screen.y;
	if (diamond)
		DrawPoly((Vector2){ (gfloat)x, (gfloat)y }, 4, 4.0f * scale, 0.0f, color);
	DrawRectangle(x - w / 2 - 2 * scale, y - 14 * scale, w + 4 * scale, 10 * scale, (Color){ 0, 0, 0, 120 });
	DrawText(text, x - w / 2, y - 13 * scale, 8 * scale, color);
}

/**
 * craft_client_party_hud: (skip)
 * @self: a client
 * @scale: the interface's scale
 *
 * Draws the party: the list at the left, under the contracts, and the
 * tags in the world.
 */
void
craft_client_party_hud(
	CraftClient *self,
	gint         scale
){
	const Color friend = { 130, 220, 255, 255 };
	const Color mark = { 255, 210, 90, 255 };
	g_autoptr(GVariant) members = NULL;
	g_autoptr(GVariant) markers = NULL;
	GVariantIter iter;
	const gchar *name;
	const gchar *by;
	gdouble p[3];
	gdouble health;
	gdouble yaw;
	gboolean here;
	guint number;
	guint n = 0;
	gint y = self->left_hud_y + 4 * scale;

	if (self->party == NULL || self->dead)
		return;
	members = g_variant_get_child_value(self->party, 1);
	markers = g_variant_get_child_value(self->party, 2);
	draw_text_shadow("Party", 6 * scale, y, 9 * scale, friend);
	y += 14 * scale;
	g_variant_iter_init(&iter, members);
	while (n++ < MAX_MEMBERS && g_variant_iter_next(&iter, "(&sdddddb)", &name, &p[0], &p[1], &p[2], &health, &yaw, &here))
	{
		gdouble dx = p[0] - self->pos[0];
		gdouble dz = p[2] - self->pos[2];
		gdouble far = sqrt(dx * dx + dz * dz);
		const gchar *line;
		gint w;

		if (here && (!sane(p) || !isfinite(health)))
			continue;
		line = !here ? TextFormat("%s, away", name) : health <= 0.0 ? TextFormat("%s, down", name) :
		       TextFormat("%s, %.0f m %s", name, far, craft_client_bearing(self, dx, dz));
		w = MeasureText(line, 8 * scale);
		DrawRectangle(4 * scale, y - scale, MAX(w, 60 * scale) + 4 * scale, 13 * scale, (Color){ 0, 0, 0, 110 });
		DrawText(line, 6 * scale, y, 8 * scale, here ? RAYWHITE : LIGHTGRAY);
		if (here)
		{
			gdouble part = CLAMP(health / 20.0, 0.0, 1.0);

			DrawRectangle(6 * scale, y + 9 * scale, 60 * scale, 2 * scale, (Color){ 60, 20, 20, 200 });
			DrawRectangle(6 * scale, y + 9 * scale, (gint)(60 * scale * part), 2 * scale,
			              part > 0.35 ? (Color){ 110, 210, 90, 255 } : (Color){ 230, 80, 60, 255 });
			/* near ones have their name tag */
			if (far > NEAR_TAG)
			{
				p[1] += CRAFT_PLAYER_HEIGHT + 0.5;
				tag(self, p, TextFormat("%s %.0f m", name, far), friend, TRUE, scale);
			}
		}
		y += 14 * scale;
	}
	n = 0;
	g_variant_iter_init(&iter, markers);
	while (n++ < MAX_MARKERS && g_variant_iter_next(&iter, "(u&s&sddd)", &number, &name, &by, &p[0], &p[1], &p[2]))
	{
		gdouble dx = p[0] - self->pos[0];
		gdouble dz = p[2] - self->pos[2];

		if (sane(p))
			tag(self, p, TextFormat("%s %.0f m", name, sqrt(dx * dx + dz * dz)), mark, TRUE, scale);
	}
}
