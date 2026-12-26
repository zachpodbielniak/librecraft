/*
 * craft-client-look.c: what every window and the HUD share (0.97)
 *
 * One look for all of them: panels, slots, the little pictures of the
 * bars, the names of things as people say them, and the box that tells
 * what is under the mouse.  Windows ask for a scale that fits them, so
 * none is too small to read on a large screen or cut off on a small one.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "librecraft-client.h"
#include "craft-client-private.h"

#include <rlgl.h>
#include <string.h>

/* the tooltip's longest line, in characters, before it is broken */
#define TIP_LINES (8)

/**
 * craft_client_item_label: (skip)
 * @self: the client
 * @item: an item's number
 *
 * Returns: (transfer none): what players read for it ("Jungle log"), ""
 *   for none
 */
const gchar *
craft_client_item_label(
	CraftClient *self,
	guint16      item
){
	const CraftItemDef *def = (item != CRAFT_ITEM_NONE && self->items != NULL) ? craft_item_registry_get(self->items, item) : NULL;
	g_autofree gchar *label = NULL;

	if (def == NULL)
		return "";
	label = craft_recipe_humanize(def->name);
	/* (as many of them as there are items: they may stay) */
	return g_intern_string(label);
}

/**
 * craft_client_pretty: (skip)
 * @self: the client
 * @text: a line from the server or a machine
 *
 * Items are named in lines as the data has them ("needs: 32 oak_planks").
 * People read words: every such name that is an item's or a block's becomes
 * them, in the middle of a line without a capital.
 *
 * Returns: (transfer full): the line to show
 */
gchar *
craft_client_pretty(
	CraftClient *self,
	const gchar *text
){
	GString *out = g_string_new(NULL);
	const gchar *p = text;

	while (*p != '\0')
	{
		const gchar *q = p;
		gboolean joined = FALSE;

		while (g_ascii_isalnum(*q) || *q == '_')
		{
			joined = joined || *q == '_';
			q++;
		}
		if (q == p)
		{
			g_string_append_c(out, *p++);
			continue;
		}
		if (joined && self->items != NULL)
		{
			g_autofree gchar *word = g_strndup(p, (gsize)(q - p));

			if (craft_item_registry_lookup(self->items, word) != CRAFT_ITEM_NONE ||
			    (self->registry != NULL && lrg_voxel_block_registry_lookup(self->registry, word) != LRG_VOXEL_AIR))
			{
				g_autofree gchar *label = craft_recipe_humanize(word);

				if (out->len > 0 && !g_ascii_isupper(label[1]))
					label[0] = g_ascii_tolower(label[0]);
				g_string_append(out, label);
				p = q;
				continue;
			}
		}
		g_string_append_len(out, p, q - p);
		p = q;
	}
	return g_string_free(out, FALSE);
}

/**
 * craft_client_window_scale: (skip)
 * @self: the client
 * @w: a window's width at scale 1
 * @h: its height at scale 1
 *
 * Returns: the GUI scale, or the largest smaller one at which it fits
 */
gint
craft_client_window_scale(
	CraftClient *self,
	gint         w,
	gint         h
){
	gint scale = craft_client_gui_scale(self);

	while (scale > 1 && (w * scale > self->width || h * scale > self->height))
		scale--;
	return scale;
}

/**
 * craft_look_panel: (skip)
 * @x: left
 * @y: top
 * @w: width
 * @h: height
 * @scale: the window's scale
 *
 * The ground a window is drawn on.
 */
void
craft_look_panel(
	gint x,
	gint y,
	gint w,
	gint h,
	gint scale
){
	DrawRectangle(x + 2 * scale, y + 3 * scale, w, h, (Color){ 0, 0, 0, 90 });
	DrawRectangle(x, y, w, h, (Color){ 33, 36, 43, 242 });
	DrawRectangle(x, y, w, scale, (Color){ 92, 99, 114, 255 });
	DrawRectangle(x, y, scale, h, (Color){ 74, 80, 93, 255 });
	DrawRectangle(x, y + h - scale, w, scale, (Color){ 14, 15, 19, 255 });
	DrawRectangle(x + w - scale, y, scale, h, (Color){ 20, 22, 27, 255 });
}

/**
 * craft_look_slot: (skip)
 * @x: left
 * @y: top
 * @w: width
 * @h: height
 * @scale: the window's scale
 *
 * An empty slot, sunk into its panel.
 */
void
craft_look_slot(
	gint x,
	gint y,
	gint w,
	gint h,
	gint scale
){
	DrawRectangle(x, y, w, h, (Color){ 58, 63, 74, 255 });
	DrawRectangle(x, y, w, scale, (Color){ 17, 19, 23, 255 });
	DrawRectangle(x, y, scale, h, (Color){ 17, 19, 23, 255 });
	DrawRectangle(x, y + h - scale, w, scale, (Color){ 88, 95, 109, 255 });
	DrawRectangle(x + w - scale, y, scale, h, (Color){ 88, 95, 109, 255 });
}

/**
 * craft_look_ghost: (skip)
 * @self: the client
 * @name: an item of the kind that goes there
 * @x: left of the slot
 * @y: top of the slot
 * @size: its side
 *
 * The faint picture of what an empty slot is for.
 */
void
craft_look_ghost(
	CraftClient *self,
	const gchar *name,
	gint         x,
	gint         y,
	gint         size
){
	guint16 item = (self->items != NULL) ? craft_item_registry_lookup(self->items, name) : CRAFT_ITEM_NONE;

	if (item == CRAFT_ITEM_NONE ||
	    !craft_client_draw_item_art(self, craft_item_registry_get(self->items, item), x + size / 8, y + size / 8, size - size / 4))
		return;
	DrawRectangle(x + size / 8, y + size / 8, size - size / 4, size - size / 4, (Color){ 58, 63, 74, 205 });
}

/* the bars' pictures, eight by eight: a heart, a drumstick, a drop, a bubble */
static const gchar *const symbols[CRAFT_LOOK_N_SYMBOLS][8] = {
	{ " ## ## ", "#######", "#######", "#######", " ##### ", "  ###  ", "   #   ", "       " },
	{ "   ### ", "  #####", "  #####", "  #####", "  #### ", " ###   ", "##     ", "##     " },
	{ "   #   ", "   #   ", "  ###  ", " ##### ", "#######", "#######", " ##### ", "       " },
	{ "  ###  ", " #   # ", "# #   #", "#     #", "#     #", " #   # ", "  ###  ", "       " }
};

/**
 * craft_look_symbol: (skip)
 * @symbol: which picture
 * @x: left
 * @y: top
 * @scale: how large a dot of it is
 * @full: 0 to 1: how much of it is in its colour, from the left
 * @color: that colour
 *
 * One heart, drumstick, drop or bubble of a bar.
 */
void
craft_look_symbol(
	CraftLookSymbol symbol,
	gint            x,
	gint            y,
	gint            scale,
	gdouble         full,
	Color           color
){
	gint r;
	gint c;

	/* 1. its outline, which is all there is of an empty one */
	for (r = 0; r < 8; r++)
		for (c = 0; symbols[symbol][r][c] != '\0'; c++)
			if (symbols[symbol][r][c] == '#')
				DrawRectangle(x + (c - 1) * scale, y + (r - 1) * scale, 3 * scale, 3 * scale, (Color){ 12, 12, 16, 255 });
	/* 2. the picture: in its colour as far as it is full, lit from above */
	for (r = 0; r < 8; r++)
		for (c = 0; symbols[symbol][r][c] != '\0'; c++)
		{
			gdouble light = (r < 2) ? 1.12 : (r > 4) ? 0.78 : 1.0;
			Color k = (c + 0.5 <= full * 7.0) ? color : (Color){ 62, 62, 70, 255 };

			if (symbols[symbol][r][c] == '#')
				DrawRectangle(x + c * scale, y + r * scale, scale, scale,
				              (Color){ (guint8)MIN(255.0, k.r * light), (guint8)MIN(255.0, k.g * light), (guint8)MIN(255.0, k.b * light), 255 });
		}
}

/* ── blocks as they stand ────────────────────────────────────────────── */

/* a corner of the block (0 to 1 each way) where the picture has it */
static void
corner(
	const Rectangle *dst,
	const gfloat    *p,
	gfloat           u,
	gfloat           v
){
	rlTexCoord2f(u, v);
	rlVertex2f(dst->x + (0.5f + (p[0] - p[2]) * 0.5f) * dst->width,
	           dst->y + ((p[0] + p[2]) * 0.25f + (1.0f - p[1]) * 0.5f) * dst->height);
}

/* one side of a box: its four corners, anticlockwise from the top left */
static void
side(
	const Rectangle *dst,
	const gfloat     p[4][3],
	const gfloat     uv[4],
	const Rectangle *tile,
	guint8           light
){
	static const guint8 at[4][2] = { { 0, 1 }, { 0, 3 }, { 2, 3 }, { 2, 1 } };
	guint i;

	rlColor4ub(light, light, light, 255);
	for (i = 0; i < 4; i++)
		corner(dst, p[i], tile->x + uv[at[i][0]] * tile->width, tile->y + uv[at[i][1]] * tile->height);
}

/**
 * craft_look_block: (skip)
 * @self: the client
 * @block: a cube or box block
 * @x: left
 * @y: top
 * @size: the square's side
 *
 * A block seen from a corner above, as it stands in the world.
 *
 * Returns: %FALSE when it has no such picture (plants, fluids, no tiles)
 */
gboolean
craft_look_block(
	CraftClient *self,
	guint16      block,
	gint         x,
	gint         y,
	gint         size
){
	static const LrgVoxelFace faces[3] = { LRG_VOXEL_FACE_POS_Y, LRG_VOXEL_FACE_NEG_Z, LRG_VOXEL_FACE_POS_X };
	static const LrgVoxelBox whole = { { 0.0f, 0.0f, 0.0f }, { 1.0f, 1.0f, 1.0f }, LRG_VOXEL_BOX_NO_TILE };
	LrgVoxelShape shape = lrg_voxel_block_registry_get_shape(self->registry, block);
	Rectangle dst = { x + size * 0.09f, y + size * 0.09f, size * 0.82f, size * 0.82f };
	Rectangle tiles[3];
	const LrgVoxelBox *boxes = &whole;
	guint n = 1;
	guint across = 0;
	guint down = 0;
	guint i;
	guint order[64];

	if (!IsTextureValid(self->block_atlas) || (shape != LRG_VOXEL_SHAPE_CUBE && shape != LRG_VOXEL_SHAPE_BOXES))
		return FALSE;
	if (shape == LRG_VOXEL_SHAPE_BOXES)
		boxes = lrg_voxel_block_registry_get_boxes(self->registry, block, &n);
	lrg_voxel_block_registry_get_atlas(self->registry, &across, &down);
	if (boxes == NULL || n == 0 || across == 0 || down == 0)
		return FALSE;
	n = MIN(n, (guint)G_N_ELEMENTS(order));
	for (i = 0; i < 3; i++)
	{
		guint16 tile = lrg_voxel_block_registry_get_tile(self->registry, block, faces[i]);

		if (tile == LRG_VOXEL_BLOCK_NO_TILE)
			return FALSE;
		tiles[i] = (Rectangle){ (gfloat)(tile % across) / across, (gfloat)(tile / across) / down, 1.0f / across, 1.0f / down };
	}
	/* what fills little of its cell (a cable, a button) is shown larger */
	{
		gfloat lo[3] = { 1.0f, 1.0f, 1.0f };
		gfloat hi[3] = { 0.0f, 0.0f, 0.0f };
		gfloat most = 0.0f;
		gfloat grow;
		gfloat mx;
		gfloat my;
		guint k;

		for (i = 0; i < n; i++)
			for (k = 0; k < 3; k++)
			{
				lo[k] = MIN(lo[k], boxes[i].min[k]);
				hi[k] = MAX(hi[k], boxes[i].max[k]);
			}
		most = MAX(MAX(hi[0] - lo[0], hi[2] - lo[2]), hi[1] - lo[1]);
		grow = CLAMP(1.0f / MAX(most, 0.05f), 1.0f, 2.4f);
		/* its middle goes to the middle */
		mx = 0.5f + ((lo[0] + hi[0]) - (lo[2] + hi[2])) * 0.25f;
		my = ((lo[0] + hi[0]) + (lo[2] + hi[2])) * 0.125f + (1.0f - (lo[1] + hi[1]) * 0.5f) * 0.5f;
		if (grow > 1.05f)
		{
			dst.x += dst.width * (0.5f - mx * grow);
			dst.y += dst.height * (0.5f - my * grow);
			dst.width *= grow;
			dst.height *= grow;
		}
	}
	/* the boxes furthest from the eye first: low, and far from its corner */
	for (i = 0; i < n; i++)
	{
		guint k = i;
		gfloat near_i = boxes[i].max[0] + boxes[i].max[1] + boxes[i].max[2];

		while (k > 0)
		{
			const LrgVoxelBox *q = &boxes[order[k - 1]];

			if (q->max[0] + q->max[1] + q->max[2] <= near_i)
				break;
			order[k] = order[k - 1];
			k--;
		}
		order[k] = i;
	}
	rlSetTexture(self->block_atlas.id);
	rlBegin(RL_QUADS);
	for (i = 0; i < n; i++)
	{
		const LrgVoxelBox *b = &boxes[order[i]];
		gfloat x0 = b->min[0];
		gfloat y0 = b->min[1];
		gfloat z0 = b->min[2];
		gfloat x1 = b->max[0];
		gfloat y1 = b->max[1];
		gfloat z1 = b->max[2];
		gfloat top[4][3] = { { x0, y1, z0 }, { x0, y1, z1 }, { x1, y1, z1 }, { x1, y1, z0 } };
		gfloat left[4][3] = { { x0, y1, z1 }, { x0, y0, z1 }, { x1, y0, z1 }, { x1, y1, z1 } };
		gfloat right[4][3] = { { x1, y1, z1 }, { x1, y0, z1 }, { x1, y0, z0 }, { x1, y1, z0 } };
		gfloat uv_top[4] = { x0, z0, x1, z1 };
		gfloat uv_left[4] = { x0, 1.0f - y1, x1, 1.0f - y0 };
		gfloat uv_right[4] = { 1.0f - z1, 1.0f - y1, 1.0f - z0, 1.0f - y0 };

		Rectangle own = { 0 };

		/* (a box may have a tile of its own) */
		if (b->tile != LRG_VOXEL_BOX_NO_TILE)
			own = (Rectangle){ (gfloat)((guint)b->tile % across) / across, (gfloat)((guint)b->tile / across) / down, 1.0f / across, 1.0f / down };
		side(&dst, top, uv_top, own.width > 0.0f ? &own : &tiles[0], 255);
		side(&dst, left, uv_left, own.width > 0.0f ? &own : &tiles[1], 208);
		side(&dst, right, uv_right, own.width > 0.0f ? &own : &tiles[2], 150);
	}
	rlEnd();
	rlSetTexture(0);
	return TRUE;
}

/* ── the box beside the mouse ────────────────────────────────────────── */

/**
 * craft_client_tooltip: (skip)
 * @self: the client
 * @st: the stack under the mouse
 * @more: (nullable): another line about it
 *
 * Asks for the box about @st, drawn over everything at the end of the
 * frame (craft_client_tooltip_draw()).
 */
void
craft_client_tooltip(
	CraftClient          *self,
	const CraftItemStack *st,
	const gchar          *more
){
	self->tip = *st;
	g_free(self->tip_more);
	self->tip_more = g_strdup(more);
}

/**
 * craft_client_tooltip_draw: (skip)
 * @self: the client
 * @scale: the window's scale
 *
 * What is under the mouse: its name, then what is worth knowing about it.
 */
void
craft_client_tooltip_draw(
	CraftClient *self,
	gint         scale
){
	const CraftItemDef *def = (self->tip.item != CRAFT_ITEM_NONE) ? craft_item_registry_get(self->items, self->tip.item) : NULL;
	g_autofree gchar *more = g_steal_pointer(&self->tip_more);
	gchar lines[TIP_LINES][96];
	Vector2 mouse = craft_ui_mouse();
	gint n = 0;
	gint w = 0;
	gint h;
	gint x;
	gint y;
	gint i;

	self->tip.item = CRAFT_ITEM_NONE;
	if (def == NULL && more == NULL)
		return;
	/* 1. what there is to say */
	if (def != NULL)
	{
		g_strlcpy(lines[n++], craft_client_item_label(self, def->id), sizeof(lines[0]));
		if (def->kind == CRAFT_ITEM_KIND_TOOL && def->damage > 1.0)
			g_snprintf(lines[n++], sizeof(lines[0]), "%g damage", def->damage);
		if (def->kind == CRAFT_ITEM_KIND_TOOL && def->speed > 1.0)
			g_snprintf(lines[n++], sizeof(lines[0]), "digs %g times as fast", def->speed);
		if (def->food > 0)
			g_snprintf(lines[n++], sizeof(lines[0]), "%g of 10 food", def->food / 2.0);
		if (def->heal > 0.0)
			g_snprintf(lines[n++], sizeof(lines[0]), "heals %g hearts", def->heal / 2.0);
		if (def->durability > 0)
			g_snprintf(lines[n++], sizeof(lines[0]), "%d of %u uses left", MAX(0, (gint)def->durability - (gint)self->tip.damage), def->durability);
	}
	if (more != NULL && *more != '\0' && n < TIP_LINES)
		g_strlcpy(lines[n++], more, sizeof(lines[0]));
	/* 2. where it fits: right of the mouse, else left of it */
	for (i = 0; i < n; i++)
		w = MAX(w, MeasureText(lines[i], (i == 0 ? 10 : 8) * scale));
	w += 8 * scale;
	h = (6 + n * 11) * scale;
	x = (gint)mouse.x + 8 * scale;
	y = (gint)mouse.y - 6 * scale;
	if (x + w > self->width)
		x = MAX(0, (gint)mouse.x - 6 * scale - w);
	y = CLAMP(y, 0, MAX(0, self->height - h));
	/* 3. the box */
	craft_look_panel(x, y, w, h, scale);
	for (i = 0; i < n; i++)
		DrawText(lines[i], x + 4 * scale, y + (4 + i * 11) * scale, (i == 0 ? 10 : 8) * scale,
		         i == 0 ? (Color){ 255, 240, 190, 255 } : (Color){ 190, 197, 210, 255 });
}

/**
 * craft_look_wrapped: (skip)
 * @self: (nullable): a client, or %NULL to measure only
 * @text: some words
 * @x: the left edge
 * @y: the top
 * @w: how wide a line may be, pixels
 * @size: the text's size
 * @color: its colour
 *
 * Text in lines broken between words.
 *
 * Returns: the height it takes, pixels
 */
gint
craft_look_wrapped(
	CraftClient *self,
	const gchar *text,
	gint         x,
	gint         y,
	gint         w,
	gint         size,
	Color        color
){
	g_auto(GStrv) words = g_strsplit(text, " ", -1);
	g_autoptr(GString) line = g_string_new(NULL);
	gint top = y;
	guint i;

	for (i = 0; words[i] != NULL; i++)
	{
		gsize was = line->len;

		if (was > 0)
			g_string_append_c(line, ' ');
		g_string_append(line, words[i]);
		if (was > 0 && MeasureText(line->str, size) > w)
		{
			g_string_truncate(line, was);
			if (self != NULL)
				DrawText(line->str, x, y, size, color);
			y += size + size / 3;
			g_string_assign(line, words[i]);
		}
	}
	if (line->len > 0)
	{
		if (self != NULL)
			DrawText(line->str, x, y, size, color);
		y += size + size / 3;
	}
	return y - top;
}
