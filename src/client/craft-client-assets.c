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

#include <rlgl.h>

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
	/* the Deep's (0.31): rigged, their walk with the skin */
	{ "ash_wraith",  "ash_wraith.glb",  "ash_wraith.glb",  2.1f, 1.0f, 0.0f },
	{ "magma_brute", "magma_brute.glb", "magma_brute.glb", 2.2f, 1.4f, 0.0f },
	/* traders (0.37): rigged, their walk with the skin */
	{ "trader_fuel",     "trader_fuel.glb",     "trader_fuel.glb",     1.8f, 0.9f, 0.0f },
	{ "trader_merchant", "trader_merchant.glb", "trader_merchant.glb", 1.8f, 0.9f, 0.0f },
	{ "trader_deep",     "trader_deep.glb",     "trader_deep.glb",     1.8f, 0.9f, 0.0f },
	/* robots (0.40): one model for now (a kind of robot is a spec, not a class) */
	{ "robot",           "worker_robot.glb",    NULL,                  0.95f, 0.95f, 0.0f },
	{ "cargo_drone",     "cargo_drone.glb",     NULL,                  0.6f,  1.3f,  0.03f },
	/* 0.41: the armoured two (the golem rigged; the crawler bobs as it scuttles) */
	{ "scrap_golem",     "scrap_golem.glb",     "scrap_golem.glb",     2.4f, 1.3f, 0.0f },
	{ "sentinel",        "sentinel.glb",        NULL,                  1.3f, 1.2f, 0.09f },
	{ "cinder_crawler",  "cinder_crawler.glb",  NULL,                  0.8f, 1.5f, 0.05f },
	/* 0.42: the farm's animals (the cow above) */
	{ "pig",             "pig.glb",             NULL,                  0.9f, 1.3f, 0.04f },
	{ "chicken",         "chicken.glb",         NULL,                  0.7f, 0.6f, 0.05f },
	{ "sheep",           "sheep.glb",           NULL,                  1.3f, 1.3f, 0.04f },
	/* 0.44: the boss (rigged) and the rocket on its way up */
	{ "cinder_colossus", "cinder_colossus.glb", "cinder_colossus.glb", 5.0f, 3.0f, 0.0f },
	{ "rocket",          "rocket.glb",          NULL,                  8.0f, 2.0f, 0.0f },
	/* 0.57: people (entity kind "human"; the server's `model` picks one), rigged */
	{ "scav_a",          "scav_a.glb",          "scav_a.glb",          1.8f, 0.9f, 0.0f },
	{ "scav_b",          "scav_b.glb",          "scav_b.glb",          1.8f, 0.9f, 0.0f },
	{ "pmc",             "pmc.glb",             "pmc.glb",             1.85f, 0.9f, 0.0f },
	{ "raider",          "raider.glb",          "raider.glb",          1.85f, 0.9f, 0.0f },
	{ "raider_boss",     "raider_boss.glb",     "raider_boss.glb",     2.15f, 1.1f, 0.0f },
	{ "village_guard",   "village_guard.glb",   "village_guard.glb",   1.85f, 0.9f, 0.0f },
	{ "survivor",        "survivor.glb",        "survivor.glb",        1.8f, 0.9f, 0.0f },
	/* 0.77: who lives in a town, by what they do */
	{ "town_keeper",     "town_keeper.glb",     "town_keeper.glb",     1.8f, 0.9f, 0.0f },
	{ "town_woman",      "town_woman.glb",      "town_woman.glb",      1.7f, 0.9f, 0.0f },
	{ "town_farmer",     "town_farmer.glb",     "town_farmer.glb",     1.85f, 0.9f, 0.0f },
	{ "town_doctor",     "town_doctor.glb",     "town_doctor.glb",     1.7f, 0.9f, 0.0f },
	{ "town_worker",     "town_worker.glb",     "town_worker.glb",     1.8f, 0.9f, 0.0f },
	/* 0.58: zombie-survival's zombies, rigged (the crawler is the walker, face down) */
	{ "zombie_runner",   "zombie_runner.glb",   "zombie_runner.glb",   1.85f, 0.9f, 0.0f },
	{ "zombie_brute",    "zombie_brute.glb",    "zombie_brute.glb",    2.4f, 1.4f, 0.0f },
	{ "zombie_screamer", "zombie_screamer.glb", "zombie_screamer.glb", 1.9f, 1.0f, 0.0f },
	{ "zombie_crawler",  "zombie.glb",          "zombie.glb",          1.9f, 1.0f, 0.0f },
};

/*
 * load_texture:
 *
 * A texture from @path with nearest-neighbour filtering (the
 * art is pixel art), or an invalid one when the file is not there.
 */
static Texture2D
load_texture(
	const gchar *path
){
	Texture2D tex = { 0 };

	if (path == NULL || !g_file_test(path, G_FILE_TEST_IS_REGULAR))
		return tex;
	tex = LoadTexture(path);
	if (IsTextureValid(tex))
		SetTextureFilter(tex, TEXTURE_FILTER_POINT);
	else
		g_message("librecraft: %s does not load; drawing colours instead", path);
	return tex;
}

/* the frame of a walk with the feet nearest each other: how one stands (0.97;
 * the first frame is a stride, and a guard at his post was frozen in it) */
static guint
standing_frame(
	const Model          *model,
	const ModelAnimation *walk
){
	gint feet[2] = { -1, -1 };
	guint best = 0;
	gfloat least = G_MAXFLOAT;
	gint i;

	for (i = 0; i < (gint)MIN(model->skeleton.boneCount, walk->boneCount); i++)
	{
		g_autofree gchar *name = g_ascii_strdown(model->skeleton.bones[i].name, -1);

		if (strstr(name, "foot") != NULL && feet[strstr(name, "right") != NULL] < 0)
			feet[strstr(name, "right") != NULL] = i;
	}
	if (feet[0] < 0 || feet[1] < 0)
		return 0;
	for (i = 0; i < walk->keyframeCount; i++)
	{
		Vector3 a = walk->keyframePoses[i][feet[0]].translation;
		Vector3 b = walk->keyframePoses[i][feet[1]].translation;
		/* (one behind the other or one lifted; apart sideways is how one stands) */
		gfloat d = fabsf(a.z - b.z) + fabsf(a.y - b.y);

		if (d < least)
		{
			least = d;
			best = (guint)i;
		}
	}
	return best;
}

/* @t turned by @degrees about the axis across the body, through @pivot */
static void
bend(
	Transform *t,
	Vector3    pivot,
	gfloat     degrees
){
	gfloat a = degrees * (gfloat)G_PI / 180.0f;
	gfloat y = t->translation.y - pivot.y;
	gfloat z = t->translation.z - pivot.z;
	gfloat s = sinf(a * 0.5f);
	gfloat c = cosf(a * 0.5f);
	Quaternion q = t->rotation;

	t->translation.y = pivot.y + y * cosf(a) - z * sinf(a);
	t->translation.z = pivot.z + y * sinf(a) + z * cosf(a);
	/* (s, 0, 0, c) * q */
	t->rotation.x = c * q.x + s * q.w;
	t->rotation.y = c * q.y - s * q.z;
	t->rotation.z = c * q.z + s * q.y;
	t->rotation.w = c * q.w - s * q.x;
}

/*
 * sitting:
 *
 * The pose somebody sits in (0.97), made of the one they stand in: the
 * thighs forward from the hips, the shins down from the knees.  The rigs
 * have a walk and nothing else, and a driver stood through the roof.
 *
 * Returns: (transfer full) (nullable): a transform for each bone, or %NULL
 *   for a rig without legs by these names
 */
static Transform *
sitting(
	const Model          *model,
	const ModelAnimation *walk,
	guint                 frame,
	gfloat               *hips
){
	static const gchar *const thighs[2] = { "leftupleg", "rightupleg" };
	static const gchar *const shins[2] = { "leftleg", "rightleg" };
	gint n = (gint)MIN(model->skeleton.boneCount, walk->boneCount);
	Transform *pose;
	guint side;
	gint joint[2][2] = { { -1, -1 }, { -1, -1 } };
	gint i;

	for (i = 0; i < n; i++)
	{
		g_autofree gchar *name = g_ascii_strdown(model->skeleton.bones[i].name, -1);

		for (side = 0; side < 2; side++)
		{
			if (g_str_has_suffix(name, thighs[side]))
				joint[side][0] = i;
			else if (g_str_has_suffix(name, shins[side]))
				joint[side][1] = i;
		}
	}
	if (joint[0][0] < 0 || joint[0][1] < 0 || joint[1][0] < 0 || joint[1][1] < 0)
		return NULL;
	pose = g_new(Transform, walk->boneCount);
	memcpy(pose, walk->keyframePoses[frame], sizeof(Transform) * walk->boneCount);
	*hips = pose[joint[0][0]].translation.y;
	for (side = 0; side < 2; side++)
	{
		guint k;

		for (k = 0; k < 2; k++)
		{
			Vector3 pivot = pose[joint[side][k]].translation;

			for (i = 0; i < n; i++)
			{
				gint up = i;
				guint steps;

				/* (the joint's own bone and all below it) */
				for (steps = 0; up >= 0 && up != joint[side][k] && steps < 64; steps++)
					up = model->skeleton.bones[up].parent;
				if (up == joint[side][k])
					bend(&pose[i], pivot, k == 0 ? -80.0f : 70.0f);
			}
		}
	}
	return pose;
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
		{
			mob->anim_count = count;
			mob->idle = standing_frame(&mob->model, &mob->anims[0]);
			mob->sit = sitting(&mob->model, &mob->anims[0], mob->idle, &mob->hips);
			mob->hips = mob->hips * mob->scale + mob->lift;
		}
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

	g_autofree gchar *blocks = NULL;
	g_autofree gchar *items = NULL;
	guint tx = 0;
	guint ty = 0;

	craft_blocks_untint_textured(self->registry);
	/* the palette's art (0.32): vivid draws a graded copy of the atlases,
	 * and the voxel renderer meshes from the registry's atlas, so it is
	 * pointed at the same copy */
	craft_client_palette_update(self);
	blocks = craft_client_palette_graded_path(self, "textures/blocks.png");
	items = craft_client_palette_graded_path(self, "textures/items.png");
	if (blocks != NULL && lrg_voxel_block_registry_get_atlas(self->registry, &tx, &ty) != NULL)
		lrg_voxel_block_registry_set_atlas(self->registry, blocks, tx, ty);
	self->block_atlas = load_texture(blocks);
	self->item_atlas = load_texture(items);
	for (i = 0; i < CRAFT_CLIENT_N_MOBS; i++)
		load_mob(&self->mobs[i], &mob_art[i]);
	craft_client_models_load(self);
	craft_client_machines_models_loaded(self);
	craft_client_racks_hide_blocks(self);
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
		g_free(mob->sit);
		memset(mob, 0, sizeof *mob);
	}
	craft_client_models_unload(self);
}

/**
 * craft_client_draw_item_art:
 * @self: a client
 * @def: (nullable): the item
 * @x: left edge, pixels
 * @y: top edge, pixels
 * @size: the cell, pixels
 *
 * Draws an item's picture into a cell: its icon from the item atlas, a
 * block item's picture of its model, or its side tile from the block atlas.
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

	/* a block that is a model in the world is one here too (0.83) */
	if (def->block != 0)
	{
		const Texture2D *icon = craft_client_models_icon(self, def->block);

		if (icon != NULL)
		{
			src = (Rectangle){ 0.0f, 0.0f, (gfloat)icon->width, (gfloat)icon->height };
			DrawTexturePro(*icon, src, dst, (Vector2){ 0, 0 }, 0.0f, WHITE);
			return TRUE;
		}
	}

	/* (0.97) a block as it stands, seen from a corner; a plant as its picture */
	if (def->block != 0 && craft_look_block(self, def->block, x, y, size))
		return TRUE;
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

/* (0.127) how far a fall has come, 0 standing .. 1 down: slowly at first */
static gfloat
fallen_by(
	gint64 fell_at
){
	gdouble t = (gdouble)(g_get_monotonic_time() - fell_at) / (0.55 * G_USEC_PER_SEC);

	return (gfloat)CLAMP(t * t, 0.0, 1.0);
}

/**
 * craft_client_entity_place: (skip)
 * @self: a client
 * @e: an entity
 * @f: how far it has come from its last place to its new one, 0..1
 * @out: (out caller-allocates) (array fixed-size=3): where to draw it
 *
 * What lies in a camper or a car is drawn where that is drawn, not where it
 * was when the server last said (0.127): at speed it hung behind the train.
 */
void
craft_client_entity_place(
	CraftClient             *self,
	const CraftClientEntity *e,
	gdouble                  f,
	gdouble                 *out
){
	guint i;

	if (e->aboard != 0 && craft_client_rv_to_world(self, e->aboard, e->at, out))
		return;
	for (i = 0; i < 3; i++)
		out[i] = e->prev[i] + (e->pos[i] - e->prev[i]) * f;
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
	const gchar *kind = e->kind;
	gdouble dx = e->pos[0] - e->prev[0];
	gdouble dz = e->pos[2] - e->prev[2];
	gboolean moving = (dx * dx + dz * dz) > 1e-4;
	gfloat dt = GetFrameTime();
	gfloat lift;
	gfloat size = 1.0f;
	gboolean baby = FALSE;
	gboolean sheared = FALSE;
	const gchar *robot;
	guint i;

	/* a person (0.57) is drawn by the model the server names */
	if (g_strcmp0(kind, "human") == 0 && e->extra != NULL)
		g_variant_lookup(e->extra, "model", "&s", &kind);
	/* (0.91) and a robot that has a model of its own */
	if (g_strcmp0(kind, "robot") == 0 && e->extra != NULL && g_variant_lookup(e->extra, "model", "&s", &robot) && g_strcmp0(robot, "cargo_drone") == 0)
		kind = robot;
	for (i = 0; i < CRAFT_CLIENT_N_MOBS; i++)
		if (g_strcmp0(kind, mob_art[i].kind) == 0)
		{
			mob = &self->mobs[i];
			art = &mob_art[i];
		}
	if (mob == NULL || !mob->loaded)
		return FALSE;
	/* a baby animal (0.42) is half size */
	if (e->extra != NULL && g_variant_lookup(e->extra, "baby", "b", &baby) && baby)
		size = 0.5f;
	/* a sheep without its wool is thin and pink (0.97: it looked as before) */
	if (e->extra != NULL)
		g_variant_lookup(e->extra, "sheared", "b", &sheared);

	/* the pose: 30 frames a second while walking, held while standing (a
	 * shadow pass draws the pose the colour pass will) */
	if (moving && !self->shadow_pass && !self->drawn_before)
		e->anim += dt * 30.0f;
	lift = mob->lift;
	/* the hips on the seat, a little over what the rider's place is given as */
	if (e->seated)
		lift -= (mob->sit != NULL) ? mob->hips - 0.22f : 0.45f;
	if (mob->anim_count > 0 && !self->shadow_pass)
	{
		ModelAnimation *walk = &mob->anims[0];

		if (e->seated && mob->sit != NULL)
		{
			ModelAnimation sit = *walk;
			ModelAnimPose one = mob->sit;

			sit.keyframeCount = 1;
			sit.keyframePoses = &one;
			UpdateModelAnimation(mob->model, sit, 0.0f);
		}
		else
			UpdateModelAnimation(mob->model, *walk, moving ? fmodf(e->anim, (gfloat)MAX(walk->keyframeCount, 1)) : (gfloat)mob->idle);
	}
	else if (moving)
	{
		lift += art->bob * fabsf(sinf(e->anim * 0.35f));
	}

	/* lit like the terrain around it: the light set's shader, tinted by the
	 * voxel light at its middle */
	craft_client_model_shader(self, &mob->model);
	{
		guint8 l = (guint8)(255.0f * craft_client_light_at(self, e->pos[0], e->pos[1] + art->height * 0.5,
		                                                   e->pos[2], self->model_shader == NULL));

		/* a crawler (0.58) is the walker's model laid face down, its head
		 * forward: rlgl's matrix turns it (raymath is not gnu89) */
		if (g_strcmp0(kind, "zombie_crawler") == 0)
		{
			rlPushMatrix();
			rlTranslatef(feet.x, feet.y + 0.3f, feet.z);
			rlRotatef((gfloat)e->yaw + 180.0f, 0.0f, 1.0f, 0.0f);
			rlTranslatef(0.0f, 0.0f, -0.9f);
			rlRotatef(90.0f, 1.0f, 0.0f, 0.0f);
			craft_client_draw_model(self, &mob->model, (Vector3){ 0.0f, 0.0f, 0.0f }, 0.0f,
			                        (Vector3){ mob->scale * size, mob->scale * size, mob->scale * size }, WHITE, (gfloat)l / 255.0f);
			rlPopMatrix();
			return TRUE;
		}
		/* (0.127) hit: red for a moment, and bent back; dead: over onto its
		 * back, or an animal onto its side */
		{
			gdouble since = (e->hit_at > 0) ? (gdouble)(g_get_monotonic_time() - e->hit_at) / G_USEC_PER_SEC : 10.0;
			gboolean legs = (mob->anim_count == 0);
			gfloat over = (e->fell_at > 0) ? fallen_by(e->fell_at) : 0.0f;

			if (since < 0.35 || e->fell_at > 0)
			{
				Color hit = (since < 0.16) ? (Color){ 255, 120, 110, 255 } : sheared ? (Color){ 255, 205, 190, 255 } : WHITE;
				gfloat bend = (since < 0.35) ? 16.0f * sinf((gfloat)(since / 0.35 * G_PI)) * (1.0f - over) : 0.0f;
				gfloat half = art->width * size * 0.3f;

				rlPushMatrix();
				rlTranslatef(feet.x, feet.y + (legs ? half : 0.16f) * over, feet.z);
				rlRotatef((gfloat)e->yaw + 180.0f, 0.0f, 1.0f, 0.0f);
				if (legs)
					rlRotatef(88.0f * over, 0.0f, 0.0f, 1.0f);
				rlRotatef(-bend - (legs ? 0.0f : 88.0f * over), 1.0f, 0.0f, 0.0f);
				craft_client_draw_model(self, &mob->model, (Vector3){ 0.0f, lift * size, 0.0f }, 0.0f,
				                        (Vector3){ mob->scale * size * (sheared ? 0.78f : 1.0f), mob->scale * size, mob->scale * size },
				                        hit, (gfloat)l / 255.0f);
				rlPopMatrix();
				return TRUE;
			}
		}
		/* models face +Z; a yaw of 0 looks toward -Z, so turn half a circle more */
		craft_client_draw_model(self, &mob->model, (Vector3){ feet.x, feet.y + lift * size, feet.z }, (gfloat)e->yaw + 180.0f,
		                        (Vector3){ mob->scale * size * (sheared ? 0.78f : 1.0f), mob->scale * size, mob->scale * size },
		                        sheared ? (Color){ 255, 205, 190, 255 } : WHITE, (gfloat)l / 255.0f);
	}
	return TRUE;
}

/**
 * craft_client_person_moved: (skip)
 * @body: what is drawn of a player
 * @pos: (array fixed-size=3): where they are now
 * @yaw: which way they look, degrees
 *
 * They are drawn from where they were to there (0.97): twenty places a
 * second are a stutter.
 */
void
craft_client_person_moved(
	CraftClientEntity *body,
	const gdouble     *pos,
	gdouble            yaw
){
	gint64 now = g_get_monotonic_time();
	gdouble f = MIN(1.0, (now - body->moved_at) / 60000.0);
	guint i;

	/* (from where they are drawn: a place that comes early does not jump) */
	for (i = 0; i < 3; i++)
		body->prev[i] += (body->pos[i] - body->prev[i]) * f;
	/* put elsewhere, not walked */
	if (hypot(pos[0] - body->pos[0], pos[2] - body->pos[2]) > 6.0 || fabs(pos[1] - body->pos[1]) > 8.0)
		memcpy(body->prev, pos, sizeof body->prev);
	memcpy(body->pos, pos, sizeof body->pos);
	body->yaw = yaw;
	body->moved_at = now;
}

/* who a player looks like: nobody who is an enemy anywhere */
static const gchar *
look_of(
	const gchar *name
){
	static const gchar *const looks[] = { "survivor", "town_worker", "town_woman", "town_farmer", "town_keeper" };

	return looks[g_str_hash(name != NULL ? name : "") % G_N_ELEMENTS(looks)];
}

/* and a body whose model is not known any more (the world was saved since):
 * its owner is then a faction's label, or a player's name */
static const gchar *
look_of_dead(
	const gchar *owner
){
	static const gchar *const known[][2] = {
		{ "scav", "scav_a" }, { "pmc", "pmc" }, { "raider", "raider" }, { "bandit", "scav_b" }, { "villager", "village_guard" },
		{ "survivor", "survivor" }
	};
	g_autofree gchar *low = g_ascii_strdown(owner != NULL ? owner : "", -1);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(known); i++)
		if (g_str_has_prefix(low, known[i][0]) && strlen(low) <= strlen(known[i][0]) + 1)
			return known[i][1];
	return look_of(owner);
}

/**
 * craft_client_draw_lying: (skip)
 * @self: a client in its 3D pass, or a shadow pass
 * @e: a body
 * @feet: where it lies, in this frame's render space
 *
 * Somebody dead, on their back, as they looked alive (0.97).
 *
 * Returns: %FALSE when there is no model for them
 */
gboolean
craft_client_draw_lying(
	CraftClient       *self,
	CraftClientEntity *e,
	Vector3            feet
){
	const gchar *model = NULL;
	const gchar *owner = NULL;
	gdouble yaw = 0.0;
	CraftClientMob *mob = NULL;
	gfloat light;
	guint i;

	if (e->extra != NULL)
	{
		g_variant_lookup(e->extra, "model", "&s", &model);
		g_variant_lookup(e->extra, "owner", "&s", &owner);
		g_variant_lookup(e->extra, "yaw", "d", &yaw);
	}
	model = (model != NULL) ? model : look_of_dead(owner);
	for (i = 0; i < CRAFT_CLIENT_N_MOBS; i++)
		if (g_strcmp0(model, mob_art[i].kind) == 0)
			mob = &self->mobs[i];
	if (mob == NULL || !mob->loaded)
		return FALSE;
	if (mob->anim_count > 0 && !self->shadow_pass)
		UpdateModelAnimation(mob->model, mob->anims[0], (gfloat)mob->idle);
	craft_client_model_shader(self, &mob->model);
	light = craft_client_light_at(self, e->pos[0], e->pos[1] + 0.5, e->pos[2], self->model_shader == NULL);
	rlPushMatrix();
	{
		/* (0.127) who was just seen to die falls into it */
		gfloat over = (e->fell_at > 0) ? fallen_by(e->fell_at) : 1.0f;

		rlTranslatef(feet.x, feet.y + 0.16f * over, feet.z);
		rlRotatef((gfloat)yaw + 180.0f, 0.0f, 1.0f, 0.0f);
		rlTranslatef(0.0f, 0.0f, 0.9f * over);
		rlRotatef(-90.0f * over, 1.0f, 0.0f, 0.0f);
	}
	craft_client_draw_model(self, &mob->model, (Vector3){ 0.0f, 0.0f, 0.0f }, 0.0f, (Vector3){ mob->scale, mob->scale, mob->scale }, WHITE, light);
	rlPopMatrix();
	return TRUE;
}

/**
 * craft_client_draw_person: (skip)
 * @self: a client in its 3D pass, or a shadow pass
 * @body: a player's body
 * @name: their name, which picks who they look like
 * @seated: they sit
 * @at: (out caller-allocates) (array fixed-size=3): where they are drawn
 *
 * A player, as one of the game's people (0.97; they were two boxes).
 */
void
craft_client_draw_person(
	CraftClient       *self,
	CraftClientEntity *body,
	const gchar       *name,
	gboolean           seated,
	gdouble           *at
){
	gint64 now = g_get_monotonic_time();
	gdouble f = MIN(1.0, (now - body->moved_at) / 60000.0);
	Vector3 feet;
	guint i;

	/* standing still: nothing comes any more */
	if (now - body->moved_at > 160000)
		memcpy(body->prev, body->pos, sizeof body->prev);
	for (i = 0; i < 3; i++)
		at[i] = body->prev[i] + (body->pos[i] - body->prev[i]) * f;
	body->kind = (gchar *)look_of(name);
	body->seated = seated;
	feet.x = (gfloat)(at[0] - self->origin[0]);
	feet.y = (gfloat)(at[1] - self->origin[1]);
	feet.z = (gfloat)(at[2] - self->origin[2]);
	if (!craft_client_draw_mob(self, body, feet) && !self->shadow_pass)
		craft_client_draw_cube(self, (Vector3){ feet.x, feet.y + 0.9f, feet.z }, 0.6f, 1.8f, 0.35f, (Color){ 60, 110, 190, 255 },
		                       craft_client_light_at(self, at[0], at[1] + 1.0, at[2], TRUE));
}

/* ── lighting of models and boxes ─────────────────────────────────────── */

/**
 * craft_client_light_at:
 * @self: a client
 * @x: world X
 * @y: world Y
 * @z: world Z
 * @with_daylight: scale sky light by the time of day (for things drawn
 *   unlit; models drawn with the light set get day and night from it)
 *
 * How bright the voxel light makes a point, on the curve the mesher uses
 * for terrain (max of sky and block light, above the mesher's minimum),
 * so a model or box standing in a cave is as dark as the cave.
 *
 * Returns: a brightness factor, 0..1
 */
gfloat
craft_client_light_at(
	CraftClient *self,
	gdouble      x,
	gdouble      y,
	gdouble      z,
	gboolean     with_daylight
){
	guint8 packed = lrg_voxel_world_get_light(self->world, (gint)floor(x), (gint)floor(y), (gint)floor(z));
	gfloat sky = (gfloat)(packed >> 4);
	gfloat block = (gfloat)(packed & 0x0f);
	gfloat min = (self->renderer != NULL)
	             ? lrg_voxel_mesher_get_min_light(lrg_voxel_renderer_get_mesher(self->renderer)) : 0.08f;
	gfloat level;

	if (with_daylight)
		sky *= 0.25f + 0.75f * self->daylight;
	level = MAX(sky, block) / 15.0f;
	return min + (1.0f - min) * powf(CLAMP(level, 0.0f, 1.0f), 1.4f);
}

/**
 * craft_client_shade:
 * @c: a colour
 * @f: a brightness factor
 *
 * Returns: @c's red, green and blue times @f (alpha kept)
 */
Color
craft_client_shade(
	Color  c,
	gfloat f
){
	f = CLAMP(f, 0.0f, 1.0f);
	return (Color){ (guint8)(c.r * f), (guint8)(c.g * f), (guint8)(c.b * f), c.a };
}

/**
 * craft_client_draw_cube: (skip)
 * @self: a client in its 3D pass
 * @centre: its middle, render space
 * @width: along X
 * @height: along Y
 * @length: along Z
 * @color: its own colour
 * @light: the light on it, 0 .. 1 (craft_client_light_at())
 *
 * A box in the world.  The picture being traced, if there is one, takes the
 * box as well: with its colour, without the light, which it works out.
 */
void
craft_client_draw_cube(
	CraftClient *self,
	Vector3      centre,
	gfloat       width,
	gfloat       height,
	gfloat       length,
	Color        color,
	gfloat       light
){
	if (self->trace != NULL)
		craft_client_trace_add_cube(self, centre, width, height, length, color);
	DrawCube(centre, width, height, length, craft_client_shade(color, light));
}

/**
 * craft_client_draw_model: (skip)
 * @self: a client in a shadow pass or its 3D pass
 * @model: the model, its shader set
 * @at: where its origin goes, render space
 * @degrees: how far it is turned about Y
 * @scale: its size along its own axes
 * @color: what its colours are multiplied with
 * @light: the light on it, 0 .. 1
 *
 * DrawModelEx(), for the traced picture too, like craft_client_draw_cube().
 */
void
craft_client_draw_model(
	CraftClient *self,
	const Model *model,
	Vector3      at,
	gfloat       degrees,
	Vector3      scale,
	Color        color,
	gfloat       light
){
	if (self->trace != NULL && !self->shadow_pass)
		craft_client_trace_add_model(self, model, at, degrees, scale, color);
	DrawModelEx(*model, at, (Vector3){ 0.0f, 1.0f, 0.0f }, degrees, scale, craft_client_shade(color, light));
}

/**
 * craft_client_model_shader:
 * @self: a client
 * @model: a mob or machine model about to be drawn
 *
 * Points every material of @model at this pass's shader: the light set's
 * lit shader (sun, ambient, torches, fog, shadows) in the colour pass,
 * the shadow caster's in a shadow pass, raylib's default when the light
 * set has no shader.
 */
void
craft_client_model_shader(
	CraftClient *self,
	Model       *model
){
	Shader shader;
	gint i;

	if (self->model_shader != NULL)
		shader = *self->model_shader;
	else
	{
		/* raylib's default shader, as LoadMaterialDefault() hands out */
		shader.id = rlGetShaderIdDefault();
		shader.locs = rlGetShaderLocsDefault();
	}
	for (i = 0; i < model->materialCount; i++)
		model->materials[i].shader = shader;
}

/**
 * craft_client_draw_model_casters:
 * @self: a client inside a shadow pass
 * @caster: the shadow renderer's caster shader
 *
 * Draws the mob and machine models into the shadow map, so they cast sun
 * shadows like terrain (a machine's own cube is hidden, so its model has
 * to).  Poses are not advanced here.
 */
void
craft_client_draw_model_casters(
	CraftClient *self,
	GrlShader   *caster
){
	GHashTableIter iter;
	gpointer v;
	gint64 now = g_get_monotonic_time();

	self->model_shader = (Shader *)grl_shader_get_handle(caster);
	self->shadow_pass = TRUE;
	g_hash_table_iter_init(&iter, self->entities);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftClientEntity *e = v;
		gdouble f = MIN(1.0, (now - e->moved_at) / 50000.0);
		gdouble w[3];
		Vector3 p;

		craft_client_entity_place(self, e, f, w);
		p = (Vector3){ (gfloat)(w[0] - self->origin[0]), (gfloat)(w[1] - self->origin[1]), (gfloat)(w[2] - self->origin[2]) };
		if (g_strcmp0(e->kind, "body") == 0)
			craft_client_draw_lying(self, e, p);
		else
			craft_client_draw_mob(self, e, p);
	}
	g_hash_table_iter_init(&iter, self->players);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftRemotePlayer *p = v;
		gdouble at[3];

		craft_client_draw_person(self, &p->body, p->name, p->seated, at);
	}
	craft_client_gore_draw(self);
	craft_client_models_draw(self);
	craft_client_racks_draw(self);
	self->shadow_pass = FALSE;
	self->model_shader = NULL;
}
