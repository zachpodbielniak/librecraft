/* craft-client-hands.c - what is in the player's hands, and in other players'
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Draws the hand's item at the lower right of the view and the off hand's at
 * the lower left (0.95), and both beside the bodies of other players.  An
 * empty hand is an arm; an empty off hand is nothing.
 *
 *   blocks   a cube or a block made of boxes is one voxel of an LrgVoxelGrid,
 *            drawn with the world's own material: the same tiles, shape and
 *            light as when it stands somewhere.
 *   others   everything with an icon (tools, food, guns, plants, and blocks
 *            that are models) is its icon with a thickness: every solid
 *            pixel a little box, made into a mesh once and kept.
 *
 * In first person all of it is drawn small and close to the eye (NEAR times
 * its size, at NEAR times its distance): that looks the same, and never
 * reaches into the wall the player stands at.  The numbers in the transforms
 * are for a view 70 degrees high; other angles are evened out.
 *
 * The light held things give is craft-client-floodlights.c's, from
 * craft_client_hands_light().  Everything here runs on the main thread.
 */

#include "craft-client-private.h"

#include <math.h>
#include <rlgl.h>
#include <string.h>

#define NEAR         (0.25f)
#define ICON         (32)      /* pixels of an icon's side */
#define SWING_TIME   (0.28)    /* seconds of a swing */
#define EQUIP_TIME   (0.22)    /* seconds for another item to come up */
#define KEPT_GRIDS   (128u)    /* cached single blocks, before all are dropped */

struct _CraftClientHands
{
	GHashTable *grids;     /* block | light << 16 -> LrgVoxelGrid (one block of it, lit) */
	GHashTable *sprites;   /* item id -> Mesh * (0 vertices: it has no picture) */
	Mesh        box;       /* one unit each way: the arm's parts */
	Image       icons;     /* the atlases, read back once */
	Image       tiles;
	gboolean    read;
	guint16     shown[2];  /* the items up now, hand and off hand */
	gdouble     rise[2];   /* 0: just changed, 1: up */
	gdouble     swing;     /* 0..1 through a swing; 0: none */
	gdouble     swing_off;
	gdouble     walk;      /* how far they walked, for the bob */
	gdouble     sway;      /* 0 standing .. 1 walking */
	gdouble     kick;      /* a shot pushes the gun back, 1 .. 0 */
	gint64      last_shot;
};

static void
sprite_free(
	gpointer data
){
	Mesh *mesh = data;

	if (mesh->vaoId != 0 || mesh->vertices != NULL)
		UnloadMesh(*mesh);
	g_free(mesh);
}

static CraftClientHands *
hands_of(
	CraftClient *self
){
	if (self->hands == NULL)
	{
		self->hands = g_new0(CraftClientHands, 1);
		self->hands->grids = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_object_unref);
		self->hands->sprites = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, sprite_free);
		self->hands->rise[0] = self->hands->rise[1] = 1.0;
	}
	return self->hands;
}

/**
 * craft_client_hands_clear: (skip)
 * @self: a client whose window is open
 *
 * Drops every cached block and picture: another server may number its items
 * differently, and the window's textures go with it.
 */
void
craft_client_hands_clear(
	CraftClient *self
){
	CraftClientHands *h = self->hands;

	if (h == NULL)
		return;
	self->hands = NULL;
	g_hash_table_unref(h->grids);
	if (h->box.vertexCount > 0)
		UnloadMesh(h->box);
	g_hash_table_unref(h->sprites);
	if (h->icons.data != NULL)
		UnloadImage(h->icons);
	if (h->tiles.data != NULL)
		UnloadImage(h->tiles);
	g_free(h);
}

/**
 * craft_client_hands_light: (skip)
 * @def: (nullable): an item held in either hand
 * @glow: (out): the light it gives all round, as a block's emission, 0 none
 * @beam: (out): how many blocks its beam reaches, 0 none
 *
 * Returns: whether it gives any light
 */
gboolean
craft_client_hands_light(
	const CraftItemDef *def,
	guint              *glow,
	guint              *beam
){
	*glow = (def != NULL) ? def->glow : 0;
	*beam = (def != NULL) ? def->beam : 0;
	/* (a lamp with a beam shines that way only) */
	if (*beam > 0)
		*glow = 0;
	return *glow > 0 || *beam > 0;
}

/* ── pictures with a thickness ───────────────────────────────────────── */

typedef struct
{
	gfloat *v;
	gfloat *n;
	guint8 *c;
	guint   quads;
} Quads;

/* one quad, its corners given counter-clockwise as seen from outside */
static void
quad(
	Quads        *q,
	const gfloat  p[4][3],
	gfloat        nx,
	gfloat        ny,
	gfloat        nz,
	Color         color
){
	static const guint order[6] = { 0, 1, 2, 0, 2, 3 };
	guint i;

	for (i = 0; i < 6; i++)
	{
		guint at = q->quads * 6 + i;

		memcpy(&q->v[at * 3], p[order[i]], 3 * sizeof(gfloat));
		q->n[at * 3] = nx;
		q->n[at * 3 + 1] = ny;
		q->n[at * 3 + 2] = nz;
		q->c[at * 4] = color.r;
		q->c[at * 4 + 1] = color.g;
		q->c[at * 4 + 2] = color.b;
		q->c[at * 4 + 3] = 255;
	}
	q->quads++;
}

/*
 * thicken:
 *
 * The @side x @side pixels of @image at (@x0, @y0) as a mesh: one unit wide
 * and high about its middle, a sixteenth thick, a face for every solid pixel
 * in front and behind and for every edge between solid and clear.
 */
static Mesh *
thicken(
	Image image,
	gint  x0,
	gint  y0,
	gint  side
){
	Mesh *mesh = g_new0(Mesh, 1);
	g_autofree Color *px = g_new0(Color, (gsize)side * side);
	const gfloat d = 1.0f / 32.0f;
	Quads q;
	guint n = 0;
	gint x;
	gint y;
	gint k;
	static const gint step[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };

#define SOLID(X, Y) ((X) >= 0 && (Y) >= 0 && (X) < side && (Y) < side && px[(Y) * side + (X)].a >= 128)
	for (y = 0; y < side; y++)
		for (x = 0; x < side; x++)
			if (x0 + x < image.width && y0 + y < image.height)
				px[y * side + x] = GetImageColor(image, x0 + x, y0 + y);
	/* count first: raylib owns (and frees) arrays of the right size */
	for (y = 0; y < side; y++)
		for (x = 0; x < side; x++)
		{
			if (!SOLID(x, y))
				continue;
			n += 2;
			for (k = 0; k < 4; k++)
				n += SOLID(x + step[k][0], y + step[k][1]) ? 0 : 1;
		}
	if (n == 0)
		return mesh;
	mesh->vertexCount = (int)(n * 6);
	mesh->triangleCount = (int)(n * 2);
	mesh->vertices = MemAlloc((guint)(n * 6 * 3 * sizeof(gfloat)));
	mesh->normals = MemAlloc((guint)(n * 6 * 3 * sizeof(gfloat)));
	mesh->colors = MemAlloc((guint)(n * 6 * 4));
	mesh->texcoords = MemAlloc((guint)(n * 6 * 2 * sizeof(gfloat)));
	q.v = mesh->vertices;
	q.n = mesh->normals;
	q.c = mesh->colors;
	q.quads = 0;
	for (y = 0; y < side; y++)
		for (x = 0; x < side; x++)
		{
			Color c;
			gfloat l = (gfloat)x / side - 0.5f;
			gfloat r = (gfloat)(x + 1) / side - 0.5f;
			gfloat t = 0.5f - (gfloat)y / side;
			gfloat b = 0.5f - (gfloat)(y + 1) / side;

			if (!SOLID(x, y))
				continue;
			c = px[y * side + x];
			{
				const gfloat front[4][3] = { { l, b, d }, { r, b, d }, { r, t, d }, { l, t, d } };
				const gfloat back[4][3] = { { r, b, -d }, { l, b, -d }, { l, t, -d }, { r, t, -d } };

				quad(&q, front, 0.0f, 0.0f, 1.0f, c);
				quad(&q, back, 0.0f, 0.0f, -1.0f, c);
			}
			if (!SOLID(x + 1, y))
			{
				const gfloat p[4][3] = { { r, b, d }, { r, b, -d }, { r, t, -d }, { r, t, d } };

				quad(&q, p, 1.0f, 0.0f, 0.0f, c);
			}
			if (!SOLID(x - 1, y))
			{
				const gfloat p[4][3] = { { l, b, -d }, { l, b, d }, { l, t, d }, { l, t, -d } };

				quad(&q, p, -1.0f, 0.0f, 0.0f, c);
			}
			if (!SOLID(x, y + 1))
			{
				const gfloat p[4][3] = { { l, b, -d }, { r, b, -d }, { r, b, d }, { l, b, d } };

				quad(&q, p, 0.0f, -1.0f, 0.0f, c);
			}
			if (!SOLID(x, y - 1))
			{
				const gfloat p[4][3] = { { l, t, d }, { r, t, d }, { r, t, -d }, { l, t, -d } };

				quad(&q, p, 0.0f, 1.0f, 0.0f, c);
			}
		}
#undef SOLID
	UploadMesh(mesh, FALSE);
	return mesh;
}

/* an item's picture as a mesh, made the first time it is held */
static Mesh *
sprite_of(
	CraftClient        *self,
	const CraftItemDef *def
){
	CraftClientHands *h = hands_of(self);
	Mesh *mesh = g_hash_table_lookup(h->sprites, GUINT_TO_POINTER((guint)def->id));
	const Texture2D *model;

	if (mesh != NULL)
		return mesh;
	if (!h->read)
	{
		h->read = TRUE;
		if (IsTextureValid(self->item_atlas))
			h->icons = LoadImageFromTexture(self->item_atlas);
		if (IsTextureValid(self->block_atlas))
			h->tiles = LoadImageFromTexture(self->block_atlas);
	}
	model = (def->icon < 0 && def->block != 0) ? craft_client_models_icon(self, def->block) : NULL;
	if (def->icon >= 0 && h->icons.data != NULL)
	{
		gint across = MAX(h->icons.width / ICON, 1);

		mesh = thicken(h->icons, (def->icon % across) * ICON, (def->icon / across) * ICON, ICON);
	}
	else if (model != NULL)
	{
		Image image = LoadImageFromTexture(*model);

		/* (a picture of a model may be larger than an icon) */
		if (image.data != NULL && image.width > ICON)
			ImageResizeNN(&image, ICON, ICON);
		mesh = thicken(image, 0, 0, MIN(MAX(image.width, 1), ICON));
		UnloadImage(image);
	}
	else if (def->block != 0 && h->tiles.data != NULL)
	{
		guint across = 0;
		guint16 tile = lrg_voxel_block_registry_get_tile(self->registry, def->block, LRG_VOXEL_FACE_NEG_Z);

		lrg_voxel_block_registry_get_atlas(self->registry, &across, NULL);
		if (tile != LRG_VOXEL_BLOCK_NO_TILE && across > 0)
		{
			gint side = h->tiles.width / (gint)across;

			mesh = thicken(h->tiles, (gint)(tile % across) * side, (gint)(tile / across) * side, side);
		}
	}
	if (mesh == NULL)
		mesh = g_new0(Mesh, 1);
	g_hash_table_insert(h->sprites, GUINT_TO_POINTER((guint)def->id), mesh);
	return mesh;
}

/* ── one held thing ──────────────────────────────────────────────────── */

/* whether an item is drawn as the block it is (else as its picture) */
static gboolean
as_block(
	CraftClient        *self,
	const CraftItemDef *def
){
	LrgVoxelShape shape;

	if (def->block == 0 || craft_client_models_icon(self, def->block) != NULL)
		return FALSE;
	/* (a torch has an icon for the inventory and is a torch in the hand) */
	shape = lrg_voxel_block_registry_get_shape(self->registry, def->block);
	return shape == LRG_VOXEL_SHAPE_BOXES || (shape == LRG_VOXEL_SHAPE_CUBE && def->icon < 0);
}

/* block @id alone in a grid, lit by @light (sky << 4 | lamps) on every side */
static LrgVoxelGrid *
grid_of(
	CraftClient *self,
	guint16      id,
	guint8       light
){
	CraftClientHands *h = hands_of(self);
	gpointer key = GUINT_TO_POINTER((guint)id | ((guint)light << 16));
	LrgVoxelGrid *grid = g_hash_table_lookup(h->grids, key);
	LrgVoxelChunk *chunk;

	if (grid != NULL)
		return grid;
	if (g_hash_table_size(h->grids) >= KEPT_GRIDS)
		g_hash_table_remove_all(h->grids);
	/* a cell of air on every side, so that the faces have their light from it */
	grid = lrg_voxel_grid_new(self->registry, 3, 3, 3, 1.0f);
	lrg_voxel_grid_set_voxel(grid, 1, 1, 1, id, 0);
	lrg_voxel_grid_set_pivot(grid, 1.5, 1.5, 1.5);
	chunk = lrg_voxel_world_get_chunk(lrg_voxel_grid_get_world(grid), 0, 0, 0);
	if (chunk != NULL)
		memset(lrg_voxel_chunk_get_light_data(chunk), light, LRG_VOXEL_CHUNK_VOLUME);
	g_hash_table_insert(h->grids, key, grid);
	return grid;
}

/* a mesh at the current matrix, in the light of the place @at */
static void
draw_lit(
	CraftClient   *self,
	const Mesh    *mesh,
	Color          color,
	const gdouble *at
){
	Material material = LoadMaterialDefault();

	if (self->model_shader != NULL)
		material.shader = *self->model_shader;
	material.maps[MATERIAL_MAP_DIFFUSE].color =
		craft_client_shade(color, craft_client_light_at(self, at[0], at[1], at[2], self->model_shader == NULL));
	DrawMesh(*mesh, material, (Matrix){ 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 });
	/* (its maps only: the shader and the texture are not its own) */
	MemFree(material.maps);
}

/*
 * draw_item:
 *
 * An item about the origin of the current matrix, one unit large: a block
 * standing, a picture in the plane of X and Y.
 */
static void
draw_item(
	CraftClient        *self,
	const CraftItemDef *def,
	const gdouble      *at,
	gfloat              size
){
	if (as_block(self, def))
	{
		LrgVoxelGrid *grid = grid_of(self, def->block,
		                             lrg_voxel_world_get_light(self->world, (gint)floor(at[0]), (gint)floor(at[1]), (gint)floor(at[2])));

		/* (at the render origin: the matrix places it) */
		lrg_voxel_grid_set_pose(grid, self->origin[0], self->origin[1], self->origin[2], 0.0f);
		rlPushMatrix();
		rlScalef(size, size, size);
		lrg_voxel_renderer_draw_grid(self->renderer, grid, FALSE);
		lrg_voxel_renderer_draw_grid(self->renderer, grid, TRUE);
		rlPopMatrix();
	}
	else
	{
		Mesh *mesh = sprite_of(self, def);

		if (mesh->vertexCount == 0)
			return;
		rlPushMatrix();
		rlScalef(size, size, size);
		draw_lit(self, mesh, WHITE, at);
		rlPopMatrix();
	}
}

/**
 * craft_client_hands_draw_item: (skip)
 * @self: a client in its 3D pass
 * @def: an item
 * @at: (array fixed-size=3): where its middle is
 * @turn: degrees about the vertical
 * @size: how large, in blocks
 *
 * An item lying in the world, as it looks in a hand (0.97).
 */
void
craft_client_hands_draw_item(
	CraftClient        *self,
	const CraftItemDef *def,
	const gdouble      *at,
	gfloat              turn,
	gfloat              size
){
	rlDrawRenderBatchActive();
	rlDisableBackfaceCulling();
	rlPushMatrix();
	rlTranslatef((gfloat)(at[0] - self->origin[0]), (gfloat)(at[1] - self->origin[1]), (gfloat)(at[2] - self->origin[2]));
	rlRotatef(turn, 0.0f, 1.0f, 0.0f);
	draw_item(self, def, at, as_block(self, def) ? size * 0.7f : size);
	rlDrawRenderBatchActive();
	rlPopMatrix();
	rlEnableBackfaceCulling();
}

/* whether a picture is of something long that points along itself: a gun */
static gboolean
is_gun(
	CraftClient        *self,
	const CraftItemDef *def
){
	const CraftGunSpec *gun = (self->combat != NULL) ? craft_combat_table_gun(self->combat, def->id) : NULL;

	return gun != NULL && gun->draw_ticks == 0;
}

/* ── the player's own ────────────────────────────────────────────────── */

/**
 * craft_client_hands_update: (skip)
 * @self: a client in a world
 * @dt: seconds since the last frame
 *
 * What moves in the hands: another item comes up from below, a swing, the
 * bob of walking, a gun's kick.
 */
void
craft_client_hands_update(
	CraftClient *self,
	gdouble      dt
){
	CraftClientHands *h = hands_of(self);
	guint16 now[2];
	gdouble speed = sqrt(self->vel[0] * self->vel[0] + self->vel[2] * self->vel[2]);
	gboolean playing = self->state == CRAFT_CLIENT_PLAYING && !self->dead;
	guint i;

	now[0] = self->inv[self->selected].item;
	now[1] = self->armour[CRAFT_ARMOUR_OFFHAND].item;
	for (i = 0; i < 2; i++)
	{
		if (now[i] != h->shown[i])
		{
			h->shown[i] = now[i];
			h->rise[i] = 0.0;
		}
		h->rise[i] = MIN(1.0, h->rise[i] + dt / EQUIP_TIME);
	}
	/* an attack swings again and again while the key is down */
	if (h->swing > 0.0)
		h->swing = (h->swing + dt / SWING_TIME < 1.0) ? h->swing + dt / SWING_TIME : 0.0;
	if (h->swing_off > 0.0)
		h->swing_off = (h->swing_off + dt / SWING_TIME < 1.0) ? h->swing_off + dt / SWING_TIME : 0.0;
	if (playing && h->swing <= 0.0 && craft_client_key_down(self, CRAFT_KEY_ATTACK))
		h->swing = 0.001;
	if (self->on_ground && speed > 0.5)
	{
		h->walk += speed * dt;
		h->sway = MIN(1.0, h->sway + dt * 5.0);
	}
	else
		h->sway = MAX(0.0, h->sway - dt * 5.0);
	if (self->next_shot != h->last_shot)
	{
		h->last_shot = self->next_shot;
		h->kick = 1.0;
	}
	h->kick = MAX(0.0, h->kick - dt * 7.0);
}

/**
 * craft_client_hands_swing: (skip)
 * @self: a client
 * @offhand: the off hand moves, not the hand
 *
 * Something was placed or used.
 */
void
craft_client_hands_swing(
	CraftClient *self,
	gboolean     offhand
){
	CraftClientHands *h = hands_of(self);

	*(offhand ? &h->swing_off : &h->swing) = 0.001;
}

/* a part of the arm: its middle along it, and its size */
static void
draw_part(
	CraftClient   *self,
	gfloat         along,
	gfloat         thick,
	gfloat         length,
	Color          color,
	const gdouble *at
){
	CraftClientHands *h = self->hands;

	if (h->box.vertexCount == 0)
		h->box = GenMeshCube(1.0f, 1.0f, 1.0f);
	rlPushMatrix();
	rlTranslatef(0.0f, 0.0f, along);
	rlScalef(thick, thick, length);
	draw_lit(self, &h->box, color, at);
	rlPopMatrix();
}

/* an arm: a sleeve and a fist, from the lower corner forwards */
static void
draw_arm(
	CraftClient   *self,
	const gdouble *at
){
	rlTranslatef(0.05f, -0.12f, 0.12f);
	rlRotatef(28.0f, 0.0f, 1.0f, 0.0f);
	rlRotatef(24.0f, 1.0f, 0.0f, 0.0f);
	draw_part(self, -0.22f, 0.21f, 0.34f, (Color){ 225, 180, 140, 255 }, at);
	draw_part(self, 0.30f, 0.23f, 0.70f, (Color){ 60, 110, 190, 255 }, at);
}

/* one hand in the view: @side 1 right, -1 left */
static void
draw_hand(
	CraftClient        *self,
	const CraftItemDef *def,
	gfloat              side,
	gdouble             rise,
	gdouble             swing,
	const gdouble      *eye
){
	CraftClientHands *h = self->hands;
	gfloat s = (gfloat)swing;
	gfloat root = sinf(sqrtf(s) * (gfloat)G_PI);
	gfloat bob = (gfloat)h->sway;
	gfloat step = (gfloat)(h->walk * 1.9);
	gfloat drop = (gfloat)((1.0 - rise) * 0.6);

	rlPushMatrix();
	rlTranslatef(side * 0.56f, -0.50f - drop, -0.72f);
	rlTranslatef(sinf(step) * 0.035f * bob, -fabsf(cosf(step)) * 0.035f * bob, 0.0f);
	/* a swing goes in towards the middle, forwards and back */
	rlTranslatef(-side * 0.36f * root, 0.18f * sinf(sqrtf(s) * 2.0f * (gfloat)G_PI), -0.22f * sinf(s * (gfloat)G_PI));
	rlRotatef(-55.0f * root, 1.0f, 0.0f, 0.0f);
	if (def == NULL)
		draw_arm(self, eye);
	else if (as_block(self, def))
	{
		/* (a thing of boxes stands on the cell's floor: a torch comes up a little) */
		if (lrg_voxel_block_registry_get_shape(self->registry, def->block) == LRG_VOXEL_SHAPE_BOXES)
			rlTranslatef(-side * 0.05f, 0.14f, 0.0f);
		rlRotatef(side * 45.0f, 0.0f, 1.0f, 0.0f);
		draw_item(self, def, eye, 0.40f);
	}
	else if (is_gun(self, def))
	{
		/* along the view, its muzzle ahead */
		rlTranslatef(-side * 0.12f, 0.14f, 0.05f + 0.10f * (gfloat)h->kick);
		rlRotatef(8.0f * (gfloat)h->kick, 1.0f, 0.0f, 0.0f);
		rlRotatef(84.0f * side, 0.0f, 1.0f, 0.0f);
		if (side < 0.0f)
			rlScalef(-1.0f, 1.0f, 1.0f);
		draw_item(self, def, eye, 0.85f);
	}
	else if (self->combat != NULL && craft_combat_table_armour(self->combat, def->id) != NULL &&
	         craft_combat_table_armour(self->combat, def->id)->slot == CRAFT_ARMOUR_OFFHAND)
	{
		/* a shield: its face ahead, beside the view */
		rlTranslatef(side * 0.02f, 0.02f, 0.0f);
		rlRotatef(-side * 14.0f, 0.0f, 1.0f, 0.0f);
		draw_item(self, def, eye, g_strcmp0(def->name, "pocket_knife") == 0 ? 0.42f : 0.80f);
	}
	else
	{
		/* a tool points ahead; anything else shows its face */
		rlTranslatef(-side * 0.04f, 0.16f, 0.0f);
		rlRotatef(side * (def->kind == CRAFT_ITEM_KIND_TOOL ? 82.0f : 22.0f), 0.0f, 1.0f, 0.0f);
		rlRotatef(side * 12.0f, 0.0f, 0.0f, 1.0f);
		if (side < 0.0f)
			rlScalef(-1.0f, 1.0f, 1.0f);
		/* (0.97) a knife or a bottle is no spade: it filled a third of the view */
		draw_item(self, def, eye, (def->kind == CRAFT_ITEM_KIND_TOOL && g_strcmp0(def->name, "pocket_knife") != 0) ? 0.62f : 0.40f);
	}
	rlDrawRenderBatchActive();
	rlPopMatrix();
}

/**
 * craft_client_hands_draw: (skip)
 * @self: a client in its 3D pass
 *
 * The player's own hands, over the lower corners of the view.  Nobody's are
 * seen through a scope, from a photo or a cutscene's camera, at a steering
 * wheel, or with `client.graphics.show_hands` off.
 */
void
craft_client_hands_draw(
	CraftClient *self
){
	gdouble eye[3];
	gdouble dir[3];
	gdouble yaw = self->yaw * G_PI / 180.0;
	gfloat r[3];
	gfloat u[3];
	gfloat m[16];
	gfloat even;
	CraftClientHands *h = hands_of(self);
	const CraftItemDef *off;

	if (self->dead || self->photo != NULL || craft_client_chase_active(self) || self->mode == CRAFT_GAME_MODE_SPECTATOR || self->zoom > 1.01 || self->driving ||
	    self->train_driving || craft_client_cutscene_playing(self) ||
	    !craft_config_get_boolean(self->config, "client.graphics.show_hands"))
		return;
	craft_client_eye(self, eye, dir);
	/* the axes of the view: right, up and (towards the viewer) back */
	r[0] = (gfloat)cos(yaw);
	r[1] = 0.0f;
	r[2] = (gfloat)-sin(yaw);
	u[0] = (gfloat)(r[1] * dir[2] - r[2] * dir[1]);
	u[1] = (gfloat)(r[2] * dir[0] - r[0] * dir[2]);
	u[2] = (gfloat)(r[0] * dir[1] - r[1] * dir[0]);
	even = tanf((gfloat)craft_config_get_int(self->config, "client.graphics.fov") * 0.5f * DEG2RAD) / tanf(35.0f * DEG2RAD);
	m[0] = r[0] * NEAR * even;
	m[1] = r[1] * NEAR * even;
	m[2] = r[2] * NEAR * even;
	m[3] = 0.0f;
	m[4] = u[0] * NEAR * even;
	m[5] = u[1] * NEAR * even;
	m[6] = u[2] * NEAR * even;
	m[7] = 0.0f;
	m[8] = (gfloat)-dir[0] * NEAR;
	m[9] = (gfloat)-dir[1] * NEAR;
	m[10] = (gfloat)-dir[2] * NEAR;
	m[11] = 0.0f;
	m[12] = (gfloat)(eye[0] - self->origin[0]);
	m[13] = (gfloat)(eye[1] - self->origin[1]);
	m[14] = (gfloat)(eye[2] - self->origin[2]);
	m[15] = 1.0f;
	rlDrawRenderBatchActive();
	/* (mirrored pictures turn their faces round) */
	rlDisableBackfaceCulling();
	rlPushMatrix();
	rlMultMatrixf(m);
	draw_hand(self, craft_client_held(self), 1.0f, h->rise[0], h->swing, eye);
	off = craft_client_offhand(self);
	if (off != NULL)
		draw_hand(self, off, -1.0f, h->rise[1], h->swing_off, eye);
	rlPopMatrix();
	rlEnableBackfaceCulling();
}

/* ── other players' ──────────────────────────────────────────────────── */

/**
 * craft_client_hands_draw_player: (skip)
 * @self: a client in its 3D pass
 * @feet: where the player stands
 * @yaw: degrees they face
 * @held: (array fixed-size=2): the items in the hand and the off hand
 *
 * What another player holds, at their sides.
 */
void
craft_client_hands_draw_player(
	CraftClient   *self,
	const gdouble *feet,
	gdouble        yaw,
	const guint16 *held
){
	gdouble at[3] = { feet[0], feet[1] + 1.0, feet[2] };
	guint i;

	for (i = 0; i < 2; i++)
	{
		const CraftItemDef *def = (held[i] != CRAFT_ITEM_NONE) ? craft_item_registry_get(self->items, held[i]) : NULL;
		gfloat side = (i == 0) ? 1.0f : -1.0f;

		if (def == NULL)
			continue;
		rlDrawRenderBatchActive();
		rlDisableBackfaceCulling();
		rlPushMatrix();
		rlTranslatef((gfloat)(feet[0] - self->origin[0]), (gfloat)(feet[1] + 0.86 - self->origin[1]), (gfloat)(feet[2] - self->origin[2]));
		rlRotatef((gfloat)yaw, 0.0f, 1.0f, 0.0f);
		rlTranslatef(side * 0.34f, 0.0f, -0.14f);
		if (as_block(self, def))
			draw_item(self, def, at, 0.35f);
		else
		{
			rlRotatef(90.0f, 0.0f, 1.0f, 0.0f);
			/* (as in one's own hand: a knife is no sword) */
			draw_item(self, def, at, (def->kind == CRAFT_ITEM_KIND_TOOL || (self->combat != NULL && craft_combat_table_weapon(self->combat, def->id) != NULL &&
			                                                                g_strcmp0(def->name, "pocket_knife") != 0)) ? 0.65f : 0.36f);
		}
		rlDrawRenderBatchActive();
		rlPopMatrix();
		rlEnableBackfaceCulling();
	}
}
