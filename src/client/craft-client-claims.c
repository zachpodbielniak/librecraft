/* craft-client-claims.c - land claims on the client: borders and the entry toast (0.43)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The server sends the claims around the player (CLAIMS) when they change
 * or the player moves far.  With a claim stake in hand their borders are
 * drawn: posts every four blocks and rails at knee and head height,
 * green for the player's own, blue where they are trusted, red where they
 * are not.  Walking into or out of a claim shows a toast with its name,
 * its owner and its entry message.
 */

#define G_LOG_DOMAIN "Librecraft-Client"

#include "librecraft-client.h"
#include "craft-client-private.h"

#include <math.h>
#include <string.h>

#define TOAST_SECONDS (3.5)
#define POST_EVERY    (4)

typedef struct
{
	guint    id;
	gint     x0;
	gint     z0;
	gint     x1;
	gint     z1;
	gchar   *name;
	gchar   *owner;
	gchar   *message;
	guint    role;
} ClientClaim;

static void
claim_clear(
	gpointer data
){
	ClientClaim *c = data;

	g_free(c->name);
	g_free(c->owner);
	g_free(c->message);
}

/**
 * craft_client_claims_packet: (skip)
 * @self: a client
 * @body: a CLAIMS body, `(a(uiiiisssu))`
 *
 * Replaces the claims it knows.
 */
void
craft_client_claims_packet(
	CraftClient *self,
	GVariant    *body
){
	g_autoptr(GVariantIter) iter = NULL;
	ClientClaim c;
	const gchar *name;
	const gchar *owner;
	const gchar *message;

	if (self->claims == NULL)
	{
		self->claims = g_array_new(FALSE, TRUE, sizeof(ClientClaim));
		g_array_set_clear_func(self->claims, claim_clear);
	}
	g_array_set_size(self->claims, 0);
	g_variant_get(body, "(a(uiiiisssu))", &iter);
	while (g_variant_iter_next(iter, "(uiiii&s&s&su)", &c.id, &c.x0, &c.z0, &c.x1, &c.z1, &name, &owner, &message, &c.role))
	{
		/* Fix: CWE-834 / CWE-190 - the packet comes from the server: a claim with inverted or
		 * out-of-world corners, or one thousands of times larger than the server allows,
		 * would overflow x1 + 1 and spin the border loops of craft_client_claims_draw
		 * for billions of posts a frame; such a claim (and any beyond 4096) is skipped */
		if (c.x0 > c.x1 || c.z0 > c.z1 || c.x0 < -30000000 || c.z0 < -30000000 || c.x1 > 30000000 || c.z1 > 30000000 ||
		    (gint64)c.x1 - c.x0 > 65536 || (gint64)c.z1 - c.z0 > 65536 || self->claims->len >= 4096)
			continue;
		c.name = g_strdup(name);
		c.owner = g_strdup(owner);
		c.message = g_strdup(message);
		g_array_append_val(self->claims, c);
	}
}

/**
 * craft_client_claims_free: (skip)
 * @self: a client
 */
void
craft_client_claims_free(
	CraftClient *self
){
	g_clear_pointer(&self->claims, g_array_unref);
	g_clear_pointer(&self->claim_toast, g_free);
}

/**
 * craft_client_claims_at: (skip)
 * @self: a client
 * @x: block X
 * @z: block Z
 *
 * Returns: the claim that column is in, as far as the server told; 0: none
 */
guint
craft_client_claims_at(
	CraftClient *self,
	gint         x,
	gint         z
){
	guint i;

	for (i = 0; self->claims != NULL && i < self->claims->len; i++)
	{
		const ClientClaim *c = &g_array_index(self->claims, ClientClaim, i);

		if (x >= c->x0 && x <= c->x1 && z >= c->z0 && z <= c->z1)
			return c->id;
	}
	return 0;
}

static gboolean
holding_stake(
	CraftClient *self
){
	const CraftItemStack *st = &self->inv[self->selected];
	const CraftItemDef *def = (self->items != NULL && !craft_item_stack_is_empty(st))
	                          ? craft_item_registry_get(self->items, st->item) : NULL;

	return def != NULL && g_strcmp0(def->name, "claim_stake") == 0;
}

static Color
claim_colour(
	const ClientClaim *c
){
	if (c->role == CRAFT_CLAIM_ROLE_OWNER)
		return (Color){ 80, 220, 110, 255 };
	if (c->role >= CRAFT_CLAIM_ROLE_CONTAINER)
		return (Color){ 90, 160, 240, 255 };
	return (Color){ 230, 80, 70, 255 };
}

/* a post at block (x, z), around the player's height */
static void
post(
	CraftClient *self,
	gdouble      x,
	gdouble      z,
	gdouble      y,
	Color        col
){
	Vector3 a = { (gfloat)(x - self->origin[0]), (gfloat)(y - 1.0 - self->origin[1]), (gfloat)(z - self->origin[2]) };
	Vector3 b = { a.x, a.y + 4.0f, a.z };

	DrawLine3D(a, b, col);
}

static void
rail(
	CraftClient *self,
	gdouble      ax,
	gdouble      az,
	gdouble      bx,
	gdouble      bz,
	gdouble      y,
	Color        col
){
	DrawLine3D((Vector3){ (gfloat)(ax - self->origin[0]), (gfloat)(y - self->origin[1]), (gfloat)(az - self->origin[2]) },
	           (Vector3){ (gfloat)(bx - self->origin[0]), (gfloat)(y - self->origin[1]), (gfloat)(bz - self->origin[2]) }, col);
}

/**
 * craft_client_claims_draw: (skip)
 * @self: a client
 *
 * In the 3D pass: with a claim stake in hand, the borders of the claims
 * near the player.
 */
void
craft_client_claims_draw(
	CraftClient *self
){
	gdouble y = self->pos[1];
	guint i;

	if (self->photo != NULL || self->claims == NULL || self->claims->len == 0 || !holding_stake(self))
		return;
	for (i = 0; i < self->claims->len; i++)
	{
		const ClientClaim *c = &g_array_index(self->claims, ClientClaim, i);
		Color col = claim_colour(c);
		gdouble x0 = c->x0;
		gdouble z0 = c->z0;
		gdouble x1 = c->x1 + 1.0;
		gdouble z1 = c->z1 + 1.0;
		gint k;

		/* too far to matter */
		if (x1 < self->pos[0] - 96 || x0 > self->pos[0] + 96 || z1 < self->pos[2] - 96 || z0 > self->pos[2] + 96)
			continue;
		rail(self, x0, z0, x1, z0, y + 0.5, col);
		rail(self, x1, z0, x1, z1, y + 0.5, col);
		rail(self, x1, z1, x0, z1, y + 0.5, col);
		rail(self, x0, z1, x0, z0, y + 0.5, col);
		rail(self, x0, z0, x1, z0, y + 2.5, col);
		rail(self, x1, z0, x1, z1, y + 2.5, col);
		rail(self, x1, z1, x0, z1, y + 2.5, col);
		rail(self, x0, z1, x0, z0, y + 2.5, col);
		for (k = c->x0; k <= c->x1 + 1; k += POST_EVERY)
		{
			post(self, k, z0, y, col);
			post(self, k, z1, y, col);
		}
		for (k = c->z0; k <= c->z1 + 1; k += POST_EVERY)
		{
			post(self, x0, k, y, col);
			post(self, x1, k, y, col);
		}
		post(self, x1, z1, y, col);
	}
}

/**
 * craft_client_claims_hud: (skip)
 * @self: a client
 * @scale: the HUD scale
 *
 * The toast as the player walks into or out of a claim.
 */
void
craft_client_claims_hud(
	CraftClient *self,
	gint         scale
){
	gint x = (gint)floor(self->pos[0]);
	gint z = (gint)floor(self->pos[2]);
	const ClientClaim *here = NULL;
	gdouble now = GetTime();
	guint i;

	for (i = 0; self->claims != NULL && i < self->claims->len; i++)
	{
		const ClientClaim *c = &g_array_index(self->claims, ClientClaim, i);

		if (x >= c->x0 && x <= c->x1 && z >= c->z0 && z <= c->z1)
			here = c;
	}
	if ((here != NULL ? here->id : 0u) != self->claim_here)
	{
		g_clear_pointer(&self->claim_toast, g_free);
		if (here != NULL)
			self->claim_toast = g_strdup_printf("%s - %s%s%s", here->name,
			                                    here->owner[0] != '\0' ? here->owner : "protected land",
			                                    here->message[0] != '\0' ? ": " : "", here->message);
		else
			self->claim_toast = g_strdup("Leaving claimed land");
		self->claim_toast_until = now + TOAST_SECONDS;
		self->claim_here = (here != NULL) ? here->id : 0u;
	}
	if (self->claim_toast != NULL && now < self->claim_toast_until)
	{
		gint size = 10 * scale;
		gint w = MeasureText(self->claim_toast, size);
		gint bx = (self->width - w) / 2;
		gint by = 40 * scale;
		gfloat fade = (gfloat)CLAMP(self->claim_toast_until - now, 0.0, 1.0);

		DrawRectangle(bx - 8 * scale, by - 4 * scale, w + 16 * scale, size + 8 * scale,
		              (Color){ 20, 24, 30, (guint8)(190 * fade) });
		DrawText(self->claim_toast, bx, by, size, (Color){ 245, 240, 220, (guint8)(255 * fade) });
	}
}
