/* craft-client-monitors.c - monitor walls: the pictures computers put on monitors, drawn on their screens (0.39)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A monitor wall's picture comes in MONITOR packets (craft-peripherals.c
 * on the server): where the wall is (its lower left block as you look
 * at it), which way it faces, its size in blocks, and its character cells
 * (a character with a foreground and background colour from the 16-colour
 * palette).  The client keeps one per wall, keyed by that block.
 *
 * Each frame, before the 3D pass, a wall whose picture changed is drawn
 * into its own render texture (CELL_W x CELL_H pixels a character: the
 * background, then the character in raylib's font, or, for the pixel
 * characters setPixel makes, its lit 2 x 3 sub-cells as rectangles).  In
 * the 3D pass every wall within DRAW_RANGE is a textured quad just in
 * front of its screen face.  A wall whose lower left block is no longer
 * a monitor (broken, or the chunk is gone) is forgotten.  Main thread
 * only, like all raylib work.
 */

#include "craft-client-private.h"

#include <math.h>
#include <string.h>
#include <rlgl.h>

#define CELL_W      (8)       /* pixels a character, across */
#define CELL_H      (12)      /* and down */
#define DRAW_RANGE  (96.0)    /* blocks from the camera */
#define MAX_WALLS   (512u)
#define MAX_TEXTURES (48u)    /* walls drawn into textures at once: a server cannot exhaust video memory */
#define SCREEN_PLANE (-3.0f / 16.0f)  /* the screen lies this far from the middle of the block (blocks.yaml: monitor) */
#define FACE_OFFSET (0.002f)  /* in front of the face, so the screen tile never shows through */

/* the 16 colours monitors use (0 white ... 15 black, as programs number them) */
static const Color palette[16] = {
	{ 240, 240, 240, 255 }, { 242, 178, 51, 255 },  { 229, 127, 216, 255 }, { 153, 178, 242, 255 },
	{ 222, 222, 108, 255 }, { 127, 204, 25, 255 },  { 242, 178, 204, 255 }, { 76, 76, 76, 255 },
	{ 153, 153, 153, 255 }, { 76, 153, 178, 255 },  { 178, 102, 229, 255 }, { 51, 102, 204, 255 },
	{ 127, 102, 76, 255 },  { 87, 166, 78, 255 },   { 204, 76, 76, 255 },   { 17, 17, 17, 255 }
};

/* the way a facing looks: north, east, south, west */
static const gint facing_dir[4][2] = { { 0, -1 }, { 1, 0 }, { 0, 1 }, { -1, 0 } };

typedef struct
{
	gunichar c;
	guint8   fg;
	guint8   bg;
} Cell;

typedef struct
{
	gint            origin[3];
	gint            facing;
	gint            width;
	gint            height;
	gint            cols;
	gint            rows;
	Cell           *cells;     /* (owned) cols x rows */
	RenderTexture2D tex;
	gboolean        has_tex;
	gboolean        dirty;     /* the texture is older than the cells */
} Wall;

static gint64
wall_key(
	const gint *p
){
	return ((gint64)(p[0] & 0x3FFFFF) << 42) | ((gint64)(p[2] & 0x3FFFFF) << 20) | (gint64)(p[1] & 0xFFFFF);
}

static void
wall_free(
	gpointer data
){
	Wall *w = data;

	if (w->has_tex)
		UnloadRenderTexture(w->tex);
	g_free(w->cells);
	g_free(w);
}

static GHashTable *
walls(
	CraftClient *self
){
	if (self->monitors == NULL)
		self->monitors = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, wall_free);
	return self->monitors;
}

/**
 * craft_client_monitors_packet:
 * @self: a client
 * @body: a MONITOR body, `(iiiyyyqqa(uyy))`
 *
 * Takes a wall's new picture, or forgets the wall (width 0).
 */
void
craft_client_monitors_packet(
	CraftClient *self,
	GVariant    *body
){
	g_autoptr(GVariant) cells = NULL;
	gint origin[3];
	guint8 facing;
	guint8 width;
	guint8 height;
	guint16 cols;
	guint16 rows;
	gint64 key;
	Wall *w;
	GVariantIter iter;
	guint32 c;
	guint8 fg;
	guint8 bg;
	gsize i = 0;

	g_variant_get(body, "(iiiyyyqq@a(uyy))", &origin[0], &origin[1], &origin[2], &facing, &width, &height, &cols, &rows,
	              &cells);
	key = wall_key(origin);
	if (width == 0 || cols == 0 || rows == 0)
	{
		g_hash_table_remove(walls(self), &key);
		return;
	}
	/* a malformed picture is dropped: never more than the largest wall holds */
	if (facing > 3 || width > 8 || height > 6 || cols > 8 * 16 || rows > 6 * 10 ||
	    g_variant_n_children(cells) != (gsize)cols * rows)
		return;
	w = g_hash_table_lookup(walls(self), &key);
	if (w == NULL)
	{
		if (g_hash_table_size(walls(self)) >= MAX_WALLS)
			return;
		w = g_new0(Wall, 1);
		g_hash_table_insert(walls(self), g_memdup2(&key, sizeof(key)), w);
	}
	/* a new size needs a new texture */
	if (w->has_tex && (w->cols != cols || w->rows != rows))
	{
		UnloadRenderTexture(w->tex);
		w->has_tex = FALSE;
	}
	memcpy(w->origin, origin, sizeof(origin));
	w->facing = facing;
	w->width = width;
	w->height = height;
	w->cols = cols;
	w->rows = rows;
	g_free(w->cells);
	w->cells = g_new0(Cell, (gsize)cols * rows);
	g_variant_iter_init(&iter, cells);
	while (g_variant_iter_next(&iter, "(uyy)", &c, &fg, &bg))
	{
		w->cells[i].c = c;
		w->cells[i].fg = fg & 15;
		w->cells[i].bg = bg & 15;
		i++;
	}
	w->dirty = TRUE;
}

/* draws one wall's cells into its texture */
static void
render_wall(
	Wall *w
){
	gint r;
	gint c;

	if (!w->has_tex)
	{
		w->tex = LoadRenderTexture(w->cols * CELL_W, w->rows * CELL_H);
		SetTextureFilter(w->tex.texture, TEXTURE_FILTER_POINT);
		w->has_tex = TRUE;
	}
	BeginTextureMode(w->tex);
	ClearBackground(palette[15]);
	for (r = 0; r < w->rows; r++)
		for (c = 0; c < w->cols; c++)
		{
			const Cell *cell = &w->cells[r * w->cols + c];
			gint x = c * CELL_W;
			gint y = r * CELL_H;

			DrawRectangle(x, y, CELL_W, CELL_H, palette[cell->bg]);
			if (cell->c >= CRAFT_MONITOR_SEXTANT_BASE && cell->c < CRAFT_MONITOR_SEXTANT_BASE + 64)
			{
				/* setPixel's characters: lit 2 x 3 sub-cells */
				guint bits = cell->c - CRAFT_MONITOR_SEXTANT_BASE;
				guint b;

				for (b = 0; b < 6; b++)
					if (bits & (1u << b))
						DrawRectangle(x + (gint)(b % 2) * (CELL_W / 2), y + (gint)(b / 2) * (CELL_H / 3), CELL_W / 2,
						              CELL_H / 3, palette[cell->fg]);
			}
			else if (cell->c > ' ')
			{
				/* the default font at its own size: scaled, point sampling drops pixels */
				Font font = GetFontDefault();

				DrawTextCodepoint(font, (gint)cell->c, (Vector2){ (gfloat)x + 1.0f, (gfloat)y + 1.0f },
				                  (gfloat)font.baseSize, palette[cell->fg]);
			}
		}
	EndTextureMode();
	w->dirty = FALSE;
}

/* whether the block at @p is still a monitor */
static gboolean
still_monitor(
	CraftClient *self,
	const gint  *p
){
	guint16 id = lrg_voxel_world_get_voxel(self->world, p[0], p[1], p[2]);
	const gchar *name = (id != 0) ? lrg_voxel_block_registry_get_name(lrg_voxel_world_get_registry(self->world), id) : NULL;

	return g_strcmp0(name, "monitor") == 0 || g_strcmp0(name, "advanced_monitor") == 0;
}

/**
 * craft_client_monitors_update:
 * @self: a client
 *
 * Before the 3D pass: forgets walls whose block is gone and draws the
 * changed pictures of walls in range into their textures.
 */
void
craft_client_monitors_update(
	CraftClient *self
){
	GHashTableIter iter;
	gpointer v;
	guint textures = 0;

	if (self->monitors == NULL)
		return;
	/* 1. walls gone; textures of walls out of range given back */
	g_hash_table_iter_init(&iter, self->monitors);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Wall *w = v;
		gdouble d = hypot(w->origin[0] + 0.5 - self->pos[0], w->origin[2] + 0.5 - self->pos[2]);

		if (!still_monitor(self, w->origin))
		{
			g_hash_table_iter_remove(&iter);
			continue;
		}
		if (w->has_tex && d > DRAW_RANGE)
		{
			UnloadRenderTexture(w->tex);
			w->has_tex = FALSE;
			w->dirty = TRUE;
		}
		if (w->has_tex)
			textures++;
	}
	/* 2. changed pictures in range, a texture each up to MAX_TEXTURES */
	g_hash_table_iter_init(&iter, self->monitors);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Wall *w = v;
		gdouble d = hypot(w->origin[0] + 0.5 - self->pos[0], w->origin[2] + 0.5 - self->pos[2]);

		if (!w->dirty || d > DRAW_RANGE || (!w->has_tex && textures >= MAX_TEXTURES))
			continue;
		if (!w->has_tex)
			textures++;
		render_wall(w);
	}
}

/**
 * craft_client_monitors_draw:
 * @self: a client
 *
 * In the 3D pass: each wall in range as a quad over its screen faces.
 */
void
craft_client_monitors_draw(
	CraftClient *self
){
	GHashTableIter iter;
	gpointer v;

	if (self->monitors == NULL)
		return;
	/* a screen shines; its dark parts do not */
	craft_client_glow_begin(self, 1.7f);
	g_hash_table_iter_init(&iter, self->monitors);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		Wall *w = v;
		gint right[2];
		gfloat n[2];
		gfloat left[2];
		gfloat ax;
		gfloat az;
		gfloat bx;
		gfloat bz;
		gfloat y0;
		gfloat y1;

		if (!w->has_tex || hypot(w->origin[0] + 0.5 - self->pos[0], w->origin[2] + 0.5 - self->pos[2]) > DRAW_RANGE)
			continue;
		/* the screen face: the plane in front of the blocks, from the left
		 * edge of the origin block to the right edge of the last one */
		n[0] = (gfloat)facing_dir[w->facing][0];
		n[1] = (gfloat)facing_dir[w->facing][1];
		right[0] = facing_dir[w->facing][1];
		right[1] = -facing_dir[w->facing][0];
		left[0] = (gfloat)(w->origin[0] - self->origin[0]) + 0.5f + n[0] * (SCREEN_PLANE + FACE_OFFSET) - right[0] * 0.5f;
		left[1] = (gfloat)(w->origin[2] - self->origin[2]) + 0.5f + n[1] * (SCREEN_PLANE + FACE_OFFSET) - right[1] * 0.5f;
		ax = left[0];
		az = left[1];
		bx = left[0] + right[0] * w->width;
		bz = left[1] + right[1] * w->width;
		y0 = (gfloat)(w->origin[1] - self->origin[1]);
		y1 = y0 + (gfloat)w->height;

		/* a render texture is upside down: v runs from 1 at the top to 0 */
		rlSetTexture(w->tex.texture.id);
		rlBegin(RL_QUADS);
		rlColor4ub(255, 255, 255, 255);
		rlNormal3f(n[0], 0.0f, n[1]);
		rlTexCoord2f(0.0f, 0.0f);
		rlVertex3f(ax, y0, az);
		rlTexCoord2f(1.0f, 0.0f);
		rlVertex3f(bx, y0, bz);
		rlTexCoord2f(1.0f, 1.0f);
		rlVertex3f(bx, y1, bz);
		rlTexCoord2f(0.0f, 1.0f);
		rlVertex3f(ax, y1, az);
		rlEnd();
		rlSetTexture(0);
	}
	craft_client_glow_end(self);
}

/**
 * craft_client_monitors_reset:
 * @self: a client
 *
 * Forgets every wall (leaving a world).
 */
void
craft_client_monitors_reset(
	CraftClient *self
){
	if (self->monitors != NULL)
		g_hash_table_remove_all(self->monitors);
}

/**
 * craft_client_monitors_shutdown:
 * @self: a client
 *
 * Frees the walls and their textures (while raylib's window is still up).
 */
void
craft_client_monitors_shutdown(
	CraftClient *self
){
	g_clear_pointer(&self->monitors, g_hash_table_unref);
}
