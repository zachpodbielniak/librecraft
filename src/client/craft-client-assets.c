/* craft-client-assets.c - textures and models the client draws with
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The art under data/ (generated, see assets/manifest.yaml):
 *
 *   textures/blocks.png  the voxel atlas blocks.yaml indexes (the voxel
 *                        renderer loads it itself; the HUD draws block
 *                        icons from it)
 *   textures/items.png   item icons, 32 px, 8 across (items.yaml `icon:`)
 *   models/<mob>.glb     mob models; zombie.glb is rigged and carries its
 *                        own walk cycle (the animation file is the model)
 *
 * Every piece is optional: a missing or broken file leaves the old
 * coloured boxes and squares in its place, so a data directory without
 * the art (a server install, a test) still plays.
 *
 * Everything here runs on the main thread, after the window exists
 * (raylib needs the GL context) and before it closes.
 */

#include "craft-client-private.h"

#define ICON_PX        (32)
#define ICONS_ACROSS   (8)

/* the model each mob kind draws, how tall it stands and how it moves */
typedef struct
{
	const gchar *kind;      /* the server's entity kind */
	const gchar *file;      /* under data/models */
	const gchar *walk;      /* (nullable) an animation file for the rig */
	gfloat       height;    /* blocks, feet to top, at most */
	gfloat       width;     /* blocks across its longer side, at most */
	gfloat       bob;       /* blocks of bounce while walking (unrigged) */
} MobArt;

static const MobArt mob_art[CRAFT_CLIENT_N_MOBS] = {
	{ "zombie", "zombie.glb", "zombie.glb", 1.9f, 1.0f, 0.0f },
	{ "spider", "spider.glb", NULL,         0.9f, 1.4f, 0.06f },
	{ "cow",    "cow.glb",    NULL,         1.4f, 1.0f, 0.04f },
};

/*
 * load_texture:
 *
 * A texture under the data directory with nearest-neighbour filtering (the
 * art is pixel art), or an invalid one when the file is not there.
 */
static Texture2D
load_texture(
	const gchar *relative
){
	g_autofree gchar *path = g_build_filename(craft_get_data_dir(), relative, NULL);
	Texture2D tex = { 0 };

	if (!g_file_test(path, G_FILE_TEST_IS_REGULAR))
		return tex;
	tex = LoadTexture(path);
	if (IsTextureValid(tex))
		SetTextureFilter(tex, TEXTURE_FILTER_POINT);
	else
		g_message("librecraft: %s does not load; drawing colours instead", path);
	return tex;
}

/*
 * load_mob:
 *
 * One mob's model, its walk animation when it has a rig, and the
 * transform that stands it on its feet at its height: Meshy exports
 * models at their own scale with the origin near the middle.
 */
static void
load_mob(
	CraftClientMob *mob,
	const MobArt   *art
){
	g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "models", art->file, NULL);
	BoundingBox box;

	memset(mob, 0, sizeof *mob);
	if (!g_file_test(path, G_FILE_TEST_IS_REGULAR))
		return;
	mob->model = LoadModel(path);
	if (!IsModelValid(mob->model))
	{
		g_message("librecraft: %s does not load; drawing boxes instead", path);
		return;
	}
	if (mob->model.skeleton.boneCount > 0)
	{
		/* a skinned mesh.  Meshy's rig keeps the mesh at 1/100 under an
		 * armature node with the inverse scale, and raylib skins without
		 * node transforms: the bind pose is in metres, the vertices are
		 * not, and every vertex would collapse onto its bone.  Scale the
		 * vertices by the power of ten that brings the mesh to the
		 * skeleton's size before anything poses them (CPU skinning reads
		 * mesh.vertices, GPU skinning the uploaded buffer). */
		gfloat top = 0.0f;
		gfloat tall;
		guint b;

		for (b = 0; b < (guint)mob->model.skeleton.boneCount; b++)
			top = MAX(top, mob->model.skeleton.bindPose[b].translation.y);
		box = GetModelBoundingBox(mob->model);
		tall = box.max.y - box.min.y;
		if (top > 0.0001f && tall > 0.0001f)
		{
			gfloat fix = powf(10.0f, roundf(log10f(top / tall)));
			gint m;

			if (fix > 1.5f || fix < 0.75f)
				for (m = 0; m < mob->model.meshCount; m++)
				{
					Mesh *mesh = &mob->model.meshes[m];
					gint v;

					for (v = 0; v < mesh->vertexCount * 3; v++)
						mesh->vertices[v] *= fix;
					/* the GPU skinning path reads the uploaded buffer, not
					 * mesh.vertices: send the rescaled rest pose */
					UpdateMeshBuffer(*mesh, 0, mesh->vertices, mesh->vertexCount * 3 * (gint)sizeof(gfloat), 0);
				}
		}
		mob->scale = (top > 0.0001f) ? art->height / top : 1.0f;
		mob->lift = 0.0f;
	}
	else
	{
		/* a plain mesh: fit it in height × width, whichever is tighter */
		gfloat tall;
		gfloat wide;

		box = GetModelBoundingBox(mob->model);
		tall = box.max.y - box.min.y;
		wide = MAX(box.max.x - box.min.x, box.max.z - box.min.z);
		mob->scale = MIN(tall > 0.0001f ? art->height / tall : 1.0f, wide > 0.0001f ? art->width / wide : 1.0f);
		mob->lift = -box.min.y * mob->scale;
	}
	mob->loaded = TRUE;

	/* the walk cycle: only kept when its skeleton matches the model's */
	if (art->walk != NULL)
	{
		g_autofree gchar *walk = g_build_filename(craft_get_data_dir(), "models", art->walk, NULL);
		gint count = 0;

		if (g_file_test(walk, G_FILE_TEST_IS_REGULAR))
			mob->anims = LoadModelAnimations(walk, &count);
		if (mob->anims != NULL && count > 0 && IsModelAnimationValid(mob->model, mob->anims[0]))
			mob->anim_count = count;
		else if (mob->anims != NULL)
		{
			g_message("librecraft: %s does not fit %s; the mob slides", walk, path);
			UnloadModelAnimations(mob->anims, count);
			mob->anims = NULL;
		}
	}
}

/**
 * craft_client_assets_load:
 * @self: a client whose window is open
 *
 * Loads the atlases and mob models, and untints the textured blocks of
 * the client's registry so the voxel renderer draws the tiles as painted
 * (the item registry already took its colours from the tinted values).
 * Call once, after the window opens and before the voxel renderer meshes.
 */
void
craft_client_assets_load(
	CraftClient *self
){
	guint i;

	craft_blocks_untint_textured(self->registry);
	self->block_atlas = load_texture("textures/blocks.png");
	self->item_atlas = load_texture("textures/items.png");
	for (i = 0; i < CRAFT_CLIENT_N_MOBS; i++)
		load_mob(&self->mobs[i], &mob_art[i]);
	craft_client_machines_load_models(self);
}

/**
 * craft_client_assets_unload:
 * @self: a client whose window is still open
 *
 * Frees the GPU side of what craft_client_assets_load() loaded.
 */
void
craft_client_assets_unload(
	CraftClient *self
){
	guint i;

	if (IsTextureValid(self->block_atlas))
		UnloadTexture(self->block_atlas);
	if (IsTextureValid(self->item_atlas))
		UnloadTexture(self->item_atlas);
	memset(&self->block_atlas, 0, sizeof self->block_atlas);
	memset(&self->item_atlas, 0, sizeof self->item_atlas);
	for (i = 0; i < CRAFT_CLIENT_N_MOBS; i++)
	{
		CraftClientMob *mob = &self->mobs[i];

		if (mob->anims != NULL)
			UnloadModelAnimations(mob->anims, mob->anim_count);
		if (mob->loaded)
			UnloadModel(mob->model);
		memset(mob, 0, sizeof *mob);
	}
	craft_client_machines_unload_models(self);
}

/**
 * craft_client_draw_item_art:
 * @self: a client
 * @def: (nullable): the item
 * @x: left edge, pixels
 * @y: top edge, pixels
 * @size: the cell, pixels
 *
 * Draws an item's picture into a cell: its icon from the item atlas, or a
 * block item's side tile from the block atlas.
 *
 * Returns: %FALSE when there is no art for it (the caller draws colours)
 */
gboolean
craft_client_draw_item_art(
	CraftClient        *self,
	const CraftItemDef *def,
	gint                x,
	gint                y,
	gint                size
){
	Rectangle dst = { (gfloat)x, (gfloat)y, (gfloat)size, (gfloat)size };
	Rectangle src;
	guint tiles_x = 0;
	guint16 tile;

	if (def == NULL)
		return FALSE;

	/* a material, tool or food: its own icon */
	if (def->icon >= 0 && IsTextureValid(self->item_atlas))
	{
		gint across = MAX(self->item_atlas.width / ICON_PX, 1);

		if (def->icon >= across * (self->item_atlas.height / ICON_PX))
			return FALSE;
		src = (Rectangle){ (gfloat)((def->icon % across) * ICON_PX), (gfloat)((def->icon / across) * ICON_PX),
		                   ICON_PX, ICON_PX };
		DrawTexturePro(self->item_atlas, src, dst, (Vector2){ 0, 0 }, 0.0f, WHITE);
		return TRUE;
	}

	/* a block: the face the player sees from the side */
	if (def->block == 0 || !IsTextureValid(self->block_atlas))
		return FALSE;
	tile = lrg_voxel_block_registry_get_tile(self->registry, def->block, LRG_VOXEL_FACE_NEG_Z);
	if (tile == LRG_VOXEL_BLOCK_NO_TILE)
		return FALSE;
	lrg_voxel_block_registry_get_atlas(self->registry, &tiles_x, NULL);
	tiles_x = MAX(tiles_x, 1u);
	{
		gfloat tw = (gfloat)self->block_atlas.width / (gfloat)tiles_x;

		src = (Rectangle){ (gfloat)(tile % tiles_x) * tw, (gfloat)(tile / tiles_x) * tw, tw, tw };
	}
	/* an inset square, so a block reads as smaller than its slot */
	dst = (Rectangle){ (gfloat)(x + size / 8), (gfloat)(y + size / 8), (gfloat)(size - size / 4),
	                   (gfloat)(size - size / 4) };
	DrawTexturePro(self->block_atlas, src, dst, (Vector2){ 0, 0 }, 0.0f, WHITE);
	return TRUE;
}

/**
 * craft_client_draw_mob:
 * @self: a client
 * @e: the entity
 * @feet: where its feet are, in this frame's render space
 *
 * Draws a mob with its model: turned to face where it walks, standing on
 * @feet, the rigged ones playing their walk cycle while they move and the
 * others bobbing.  The pose advances with the frame time.
 *
 * Returns: %FALSE when the kind has no model (the caller draws boxes)
 */
gboolean
craft_client_draw_mob(
	CraftClient       *self,
	CraftClientEntity *e,
	Vector3            feet
){
	CraftClientMob *mob = NULL;
	const MobArt *art = NULL;
	gdouble dx = e->pos[0] - e->prev[0];
	gdouble dz = e->pos[2] - e->prev[2];
	gboolean moving = (dx * dx + dz * dz) > 1e-4;
	gfloat dt = GetFrameTime();
	gfloat lift;
	guint i;

	for (i = 0; i < CRAFT_CLIENT_N_MOBS; i++)
		if (g_strcmp0(e->kind, mob_art[i].kind) == 0)
		{
			mob = &self->mobs[i];
			art = &mob_art[i];
		}
	if (mob == NULL || !mob->loaded)
		return FALSE;

	/* the pose: 30 frames a second while walking, held while standing */
	if (moving)
		e->anim += dt * 30.0f;
	lift = mob->lift;
	if (mob->anim_count > 0)
	{
		ModelAnimation *walk = &mob->anims[0];

		UpdateModelAnimation(mob->model, *walk, moving ? fmodf(e->anim, (gfloat)MAX(walk->keyframeCount, 1)) : 0.0f);
	}
	else if (moving)
	{
		lift += art->bob * fabsf(sinf(e->anim * 0.35f));
	}

	/* models face +Z; a yaw of 0 looks toward -Z, so turn half a circle more */
	DrawModelEx(mob->model, (Vector3){ feet.x, feet.y + lift, feet.z }, (Vector3){ 0.0f, 1.0f, 0.0f },
	            (gfloat)e->yaw + 180.0f, (Vector3){ mob->scale, mob->scale, mob->scale }, WHITE);
	return TRUE;
}
