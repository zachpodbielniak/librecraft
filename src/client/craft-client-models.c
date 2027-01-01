/* craft-client-models.c - drawing many copies of a model
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A city has hundreds of fridges and a data centre thousands of servers.
 * Drawn one by one, each is a draw call and a dozen uniforms in every pass.
 * Here everybody only says what stands where, once a frame:
 *
 *   1. craft_client_models_begin() empties the lists;
 *   2. whoever has something to draw (the machine table, the campers'
 *      rooms, racks) calls craft_client_models_add() per copy.  That appends
 *      40 bytes: what is past the model's range is dropped, what is far goes
 *      to the list of its simpler form;
 *   3. craft_client_models_draw() draws all lists, once per shadow pass and
 *      once in the colour pass, each form of a model with one draw call per
 *      mesh.  Copies outside the pass's view are left out first.
 *
 * The colour program is the light set's own lit shader (its GLSL library)
 * with a vertex stage that places the copy, so a model looks the same as
 * when raylib draws it.  A driver that cannot compile it gets the copies one
 * by one.
 *
 * Main thread only.
 */

#include "librecraft-client.h"
#include "craft-client-private.h"

#include <math.h>
#include <stddef.h>
#include <string.h>
#include <rlgl.h>

/* beyond this many blocks (times the zoom of a scope) a model is drawn in
 * its simpler form: a sixteenth of a block is two or three pixels there */
#define SIMPLE_DISTANCE (16.0)
/* buffers per form, one for each pass of a frame: writing to a buffer the
 * same frame already draws from would make the driver wait */
#define N_PASSES (5)
/* where a copy's numbers go: past every attribute raylib gives a name */
#define ATTRIBUTE_PLACE (10)
#define ATTRIBUTE_TURN  (11)
#define ATTRIBUTE_TINT  (12)
#define ATTRIBUTE_GLOW  (13)

/* a copy as the vertex stage reads it */
typedef struct
{
	gfloat place[4];   /* render space, and the scale */
	gfloat turn[4];    /* cos and sin of the yaw, cos and sin of the nod */
	guint8 tint[4];
	guint8 glow[4];
} Copy;

/* a model file and the copies of it this frame */
typedef struct
{
	gboolean loaded;
	Model    model;
	gfloat   middle[3];         /* model units: the middle of its box */
	gfloat   radius;            /* model units: around that */
	guint    triangles;
	GArray  *copies;            /* (element-type Copy) */
	guint    buffers[N_PASSES];
	guint    room[N_PASSES];    /* copies each buffer holds */
} Form;

typedef struct
{
	const CraftModelDef *def;
	gboolean             tried;
	Form                 near;
	Form                 far;
	gfloat               size[3];     /* blocks, as it stands */
	gfloat               scale;       /* model units to blocks */
	gfloat               lift;        /* blocks from the model's origin up to its base */
	gfloat               centre[2];   /* its middle in x and z, blocks (subtracted) */
	Texture2D            icon;        /* the item's picture; id 0 without one */
} Entry;

struct _CraftClientModels
{
	GPtrArray             *entries;   /* (element-type Entry): the table's, in its order */
	GHashTable            *icons;     /* block id -> Texture2D (the entry's) */
	GArray                *seen;      /* (element-type Copy): the copies in view of a pass */
	guint                  pass;      /* passes drawn this frame */
	gdouble                eye[3];
	CraftClientModelStats  stats;
	GrlShader             *lit;       /* (nullable) */
	GrlShader             *caster;    /* (nullable) */
	gint                   gain_loc;  /* of glowGain in @lit */
	gboolean               tried;     /* the programs were compiled, or could not be */
};

/* how a copy is placed, the same in both programs */
#define PLACE_GLSL \
	"layout(location = 10) in vec4 copyPlace;\n" \
	"layout(location = 11) in vec4 copyTurn;\n" \
	"vec3 turned(vec3 v) {\n" \
	"    v = vec3(v.x, copyTurn.z * v.y - copyTurn.w * v.z, copyTurn.w * v.y + copyTurn.z * v.z);\n" \
	"    return vec3(copyTurn.x * v.x + copyTurn.y * v.z, v.y, -copyTurn.y * v.x + copyTurn.x * v.z);\n" \
	"}\n"

static const gchar lit_vs[] =
	"in vec3 vertexPosition;\n"
	"in vec2 vertexTexCoord;\n"
	"in vec3 vertexNormal;\n"
	"in vec4 vertexColor;\n"
	"in vec2 vertexTexCoord2;\n"
	"layout(location = 12) in vec4 copyTint;\n"
	"layout(location = 13) in vec4 copyGlow;\n"
	PLACE_GLSL
	"uniform mat4 mvp;\n"
	"out vec3 fragPosition;\n"
	"out vec2 fragTexCoord;\n"
	"out vec4 fragColor;\n"
	"out vec3 fragNormal;\n"
	"out vec4 fragGlow;\n"
	"out float fragShine;\n"
	"void main() {\n"
	"    fragPosition = copyPlace.xyz + turned(vertexPosition) * copyPlace.w;\n"
	"    fragTexCoord = vertexTexCoord;\n"
	"    fragColor = vec4(vertexColor.rgb * copyTint.rgb, vertexColor.a);\n"
	"    fragNormal = turned(vertexNormal);\n"
	/* the model marks its glowing parts with its second texture coordinate */
	"    fragGlow = vec4(copyGlow.rgb, clamp(vertexTexCoord2.x, 0.0, 1.0));\n"
	"    fragShine = copyGlow.a;\n"
	"    gl_Position = mvp * vec4(fragPosition, 1.0);\n"
	"}\n";

/* the light set's library goes between these two */
static const gchar lit_fs_head[] =
	"in vec3 fragPosition;\n"
	"in vec2 fragTexCoord;\n"
	"in vec4 fragColor;\n"
	"in vec3 fragNormal;\n"
	"in vec4 fragGlow;\n"
	"in float fragShine;\n"
	"uniform float glowGain;\n"
	"out vec4 finalColor;\n";

static const gchar lit_fs_main[] =
	"void main() {\n"
	"    float len = length(fragNormal);\n"
	"    vec3 n = len > 0.0 ? fragNormal / len : vec3(0.0, 1.0, 0.0);\n"
	"    LrgSurface s = lrg_surface(fragPosition, n, fragTexCoord, fragColor);\n"
	"    if (s.albedo.a < alphaCutoff) discard;\n"
	/* a lamp that is on hides the light that falls on it */
	"    float on = fragGlow.a * max(fragGlow.r, max(fragGlow.g, fragGlow.b));\n"
	/* what lights a street is brighter than white, like the blocks that do
	 * (lrg_voxel_renderer_set_glow()): the picture makes a halo of the rest */
	"    s.emission += lrg_to_linear(texture(texture0, fragTexCoord).rgb * colDiffuse.rgb * fragGlow.rgb) * fragGlow.a *\n"
	"        (1.0 + glowGain * fragShine);\n"
	"    s.albedo.rgb *= 1.0 - on;\n"
	"    finalColor = lrg_light_surface(fragPosition, n, fragTexCoord, s);\n"
	"}\n";

/* the sun's shadow maps hold the window depth (libregnum's caster, mode 0) */
static const gchar caster_vs[] =
	"in vec3 vertexPosition;\n"
	"in vec2 vertexTexCoord;\n"
	PLACE_GLSL
	"uniform mat4 mvp;\n"
	"out vec2 fragTexCoord;\n"
	"void main() {\n"
	"    fragTexCoord = vertexTexCoord;\n"
	"    gl_Position = mvp * vec4(copyPlace.xyz + turned(vertexPosition) * copyPlace.w, 1.0);\n"
	"}\n";

static const gchar caster_fs[] =
	"in vec2 fragTexCoord;\n"
	"uniform sampler2D texture0;\n"
	"uniform vec4 colDiffuse;\n"
	"out vec4 finalColor;\n"
	"void main() {\n"
	"    if (texture(texture0, fragTexCoord).a * colDiffuse.a < 0.5) discard;\n"
	"    finalColor = vec4(gl_FragCoord.z, 0.0, 0.0, 1.0);\n"
	"}\n";

/* ── loading ─────────────────────────────────────────────────────────── */

static void
form_clear(
	Form *form
){
	guint i;

	if (form->loaded)
	{
		for (i = 0; i < N_PASSES; i++)
			if (form->buffers[i] != 0)
				rlUnloadVertexBuffer(form->buffers[i]);
		UnloadModel(form->model);
	}
	g_clear_pointer(&form->copies, g_array_unref);
	memset(form, 0, sizeof *form);
}

static void
entry_free(
	gpointer data
){
	Entry *entry = data;

	form_clear(&entry->near);
	form_clear(&entry->far);
	if (entry->icon.id != 0)
		UnloadTexture(entry->icon);
	g_free(entry);
}

/* form_load: a model file on the GPU, measured */
static gboolean
form_load(
	Form        *form,
	const gchar *path,
	BoundingBox *box
){
	gint i;

	if (path == NULL || !g_file_test(path, G_FILE_TEST_IS_REGULAR))
		return FALSE;
	form->model = LoadModel(path);
	if (!IsModelValid(form->model))
	{
		g_message("librecraft: %s does not load; drawing the block instead", path);
		UnloadModel(form->model);
		memset(form, 0, sizeof *form);
		return FALSE;
	}
	*box = GetModelBoundingBox(form->model);
	form->middle[0] = (box->min.x + box->max.x) * 0.5f;
	form->middle[1] = (box->min.y + box->max.y) * 0.5f;
	form->middle[2] = (box->min.z + box->max.z) * 0.5f;
	form->radius = 0.5f * sqrtf((box->max.x - box->min.x) * (box->max.x - box->min.x) +
	                            (box->max.y - box->min.y) * (box->max.y - box->min.y) +
	                            (box->max.z - box->min.z) * (box->max.z - box->min.z));
	for (i = 0; i < form->model.meshCount; i++)
		form->triangles += (guint)form->model.meshes[i].triangleCount;
	form->copies = g_array_new(FALSE, FALSE, sizeof(Copy));
	form->loaded = TRUE;
	return TRUE;
}

/* entry_load: the files of an entry, once, and how it stands in its block */
static gboolean
entry_load(
	Entry *entry
){
	const CraftModelDef *def = entry->def;
	BoundingBox box;
	gfloat ext[3];
	guint k;

	if (entry->tried)
		return entry->near.loaded;
	entry->tried = TRUE;
	if (!form_load(&entry->near, def->file, &box))
		return FALSE;
	ext[0] = box.max.x - box.min.x;
	ext[1] = box.max.y - box.min.y;
	ext[2] = box.max.z - box.min.z;
	entry->scale = 1.0f;
	if (def->fill > 0.0f)
	{
		/* the longest side spans `fill` blocks, centred, on the floor */
		entry->scale = def->fill / MAX(MAX(ext[0], ext[2]), MAX(ext[1], 1e-3f));
		entry->lift = -box.min.y * entry->scale;
		entry->centre[0] = (box.min.x + box.max.x) * 0.5f * entry->scale;
		entry->centre[1] = (box.min.z + box.max.z) * 0.5f * entry->scale;
	}
	for (k = 0; k < 3; k++)
		entry->size[k] = ext[k] * entry->scale;
	(void)form_load(&entry->far, def->far, &box);
	return TRUE;
}

/* icon_load: the picture of an entry's item, graded as the other icons are */
static void
icon_load(
	CraftClient *self,
	Entry       *entry
){
	const CraftModelDef *def = entry->def;
	g_autofree gchar *base = g_strdup_printf("icon-%s.png", def->name);
	g_autofree gchar *path = (def->icon != NULL) ? craft_client_palette_graded_file(self, def->icon, base) : NULL;

	if (path == NULL)
		return;
	entry->icon = LoadTexture(path);
	if (!IsTextureValid(entry->icon))
	{
		memset(&entry->icon, 0, sizeof entry->icon);
		return;
	}
	SetTextureFilter(entry->icon, TEXTURE_FILTER_POINT);
	g_hash_table_insert(self->models->icons, GUINT_TO_POINTER((guint)def->id), &entry->icon);
}

/**
 * craft_client_models_icon: (skip)
 * @self: a client
 * @block: a block
 *
 * Returns: (transfer none) (nullable): the picture of the block's item when
 *   its model has one
 */
const Texture2D *
craft_client_models_icon(
	CraftClient *self,
	guint16      block
){
	return (self->models != NULL) ? g_hash_table_lookup(self->models->icons, GUINT_TO_POINTER((guint)block)) : NULL;
}

/**
 * craft_client_models_load: (skip)
 * @self: a client whose window is open
 *
 * Reads data/models.yaml and the mods' and loads the models that stand for
 * blocks.  Those blocks' boxes, and the ones of their upper halves, are not
 * drawn from then on; walking into them, aiming and light keep the boxes.  A
 * missing or broken model leaves the block as it is.
 */
void
craft_client_models_load(
	CraftClient *self
){
	g_autoptr(GError) error = NULL;
	GPtrArray *mods;
	guint i;

	if (self->models != NULL)
		return;
	self->model_table = craft_model_table_load(NULL, self->registry, &error);
	if (self->model_table == NULL)
	{
		g_warning("librecraft: %s; every block is drawn as boxes", error->message);
		return;
	}
	mods = (self->mods != NULL) ? craft_mod_host_get_mods(self->mods) : NULL;
	for (i = 0; mods != NULL && i < mods->len; i++)
	{
		CraftMod *mod = g_ptr_array_index(mods, i);
		g_autoptr(GError) local = NULL;

		if (!craft_model_table_add_dir(self->model_table, craft_mod_get_directory(mod), &local))
			g_warning("mod %s: %s; its models are left out", craft_mod_get_id(mod), local->message);
	}

	self->models = g_new0(CraftClientModels, 1);
	self->models->entries = g_ptr_array_new_with_free_func(entry_free);
	self->models->icons = g_hash_table_new(g_direct_hash, g_direct_equal);
	self->models->seen = g_array_new(FALSE, FALSE, sizeof(Copy));
	for (i = 0; i < craft_model_table_get_count(self->model_table); i++)
	{
		Entry *entry = g_new0(Entry, 1);
		guint j;

		entry->def = craft_model_table_get(self->model_table, i);
		g_ptr_array_add(self->models->entries, entry);
		if (entry->def->id == 0 || !entry_load(entry))
			continue;
		lrg_voxel_block_registry_set_render_mode(self->registry, entry->def->id, LRG_VOXEL_RENDER_INVISIBLE);
		if (entry->def->top != 0)
			lrg_voxel_block_registry_set_render_mode(self->registry, entry->def->top, LRG_VOXEL_RENDER_INVISIBLE);
		for (j = 0; entry->def->shell != NULL && j < entry->def->shell->len; j++)
			lrg_voxel_block_registry_set_render_mode(self->registry, g_array_index(entry->def->shell, guint16, j), LRG_VOXEL_RENDER_INVISIBLE);
		icon_load(self, entry);
	}
}

/**
 * craft_client_models_unload: (skip)
 * @self: a client whose window is still open
 *
 * Frees the models, their buffers and programs.
 */
void
craft_client_models_unload(
	CraftClient *self
){
	CraftClientModels *models = self->models;

	if (models != NULL)
	{
		if (models->lit != NULL && self->lights != NULL)
			lrg_light_set_forget_shader(self->lights, models->lit);
		g_clear_object(&models->lit);
		g_clear_object(&models->caster);
		g_hash_table_unref(models->icons);
		g_ptr_array_unref(models->entries);
		g_array_unref(models->seen);
		g_free(models);
		self->models = NULL;
	}
	g_clear_pointer(&self->model_table, craft_model_table_free);
}

/* program: a shader from two stages, or %NULL where it does not compile */
static GrlShader *
program(
	const gchar *vs,
	const gchar *fs,
	const gchar *what
){
	g_autoptr(GError) error = NULL;
	g_autoptr(GrlShader) shader = lrg_glsl_shader_new_from_memory(vs, fs, &error);
	Shader *handle = (shader != NULL) ? (Shader *)grl_shader_get_handle(shader) : NULL;

	/* raylib hands back its default program when one does not compile */
	if (handle == NULL || handle->id == 0 || handle->id == rlGetShaderIdDefault())
	{
		g_message("librecraft: no program for %s; models are drawn one by one", what);
		return NULL;
	}
	return g_steal_pointer(&shader);
}

static void
compile(
	CraftClient *self
){
	CraftClientModels *models = self->models;
	g_autofree gchar *fs = NULL;

	if (models->tried)
		return;
	models->tried = TRUE;
	/* without the light set's shader the world is drawn unlit too */
	if (self->lights == NULL || lrg_light_set_get_shader(self->lights) == NULL)
		return;
	fs = g_strconcat(lit_fs_head, lrg_light_set_get_glsl_library(), lit_fs_main, NULL);
	models->lit = program(lit_vs, fs, "models");
	if (models->lit != NULL)
		models->gain_loc = GetShaderLocation(*(const Shader *)grl_shader_get_handle(models->lit), "glowGain");
	models->caster = program(caster_vs, caster_fs, "the shadows of models");
}

/* ── what stands where ───────────────────────────────────────────────── */

/**
 * craft_client_model_instance_init: (skip)
 * @instance: (out caller-allocates): the copy
 * @x: world X
 * @y: world Y of the floor it stands on
 * @z: world Z
 *
 * A copy at a place: looking to -Z, its own size, in full light, its lamps
 * off.
 */
void
craft_client_model_instance_init(
	CraftClientModelInstance *instance,
	gdouble                   x,
	gdouble                   y,
	gdouble                   z
){
	g_return_if_fail(instance != NULL);

	memset(instance, 0, sizeof *instance);
	instance->pos[0] = x;
	instance->pos[1] = y;
	instance->pos[2] = z;
	instance->scale = 1.0f;
	memset(instance->tint, 255, sizeof instance->tint);
}

/**
 * craft_client_models_lookup: (skip)
 * @self: a client
 * @name: a model's name in data/models.yaml (or a mod's)
 *
 * Finds a model and loads its files when nobody did yet.  Ask once and keep
 * the answer; it holds until the window closes.
 *
 * Returns: the model for craft_client_models_add(), 0 when there is none or
 *   its file does not load
 */
guint
craft_client_models_lookup(
	CraftClient *self,
	const gchar *name
){
	gint index;

	g_return_val_if_fail(CRAFT_IS_CLIENT(self), 0);

	if (self->models == NULL)
		return 0;
	index = craft_model_table_find(self->model_table, name);
	if (index < 0 || !entry_load(g_ptr_array_index(self->models->entries, index)))
		return 0;
	return (guint)index + 1;
}

/* entry_of: the entry of a model a lookup returned */
static Entry *
entry_of(
	CraftClient *self,
	guint        model
){
	Entry *entry;

	if (self->models == NULL || model == 0 || model > self->models->entries->len)
		return NULL;
	entry = g_ptr_array_index(self->models->entries, model - 1);
	return entry->near.loaded ? entry : NULL;
}

/**
 * craft_client_models_get_size: (skip)
 * @self: a client
 * @model: from craft_client_models_lookup()
 * @size: (out caller-allocates) (array fixed-size=3): width, height and
 *   depth in blocks at scale 1
 *
 * Returns: whether there is such a model
 */
gboolean
craft_client_models_get_size(
	CraftClient *self,
	guint        model,
	gfloat      *size
){
	Entry *entry;

	g_return_val_if_fail(CRAFT_IS_CLIENT(self) && size != NULL, FALSE);

	entry = entry_of(self, model);
	if (entry == NULL)
		return FALSE;
	memcpy(size, entry->size, sizeof entry->size);
	return TRUE;
}

/**
 * craft_client_models_light: (skip)
 * @self: a client
 * @x: world X
 * @y: world Y
 * @z: world Z
 * @tint: (out caller-allocates) (array fixed-size=4): the light there, for
 *   an instance's tint
 *
 * How bright the world's light makes a place.  Ask for a cell the light gets
 * into (above or in front of a thing), and once for things that stand
 * together: this looks a chunk up.
 */
void
craft_client_models_light(
	CraftClient *self,
	gdouble      x,
	gdouble      y,
	gdouble      z,
	guint8      *tint
){
	gfloat l;

	g_return_if_fail(CRAFT_IS_CLIENT(self) && tint != NULL);

	/* the light set brings day and night; without its shader the tint has to */
	l = craft_client_light_at(self, x, y, z, self->lights == NULL || lrg_light_set_get_shader(self->lights) == NULL);
	tint[0] = tint[1] = tint[2] = (guint8)(255.0f * l);
	tint[3] = 255;
}

/**
 * craft_client_models_begin: (skip)
 * @self: a client, its render origin set for this frame
 *
 * Forgets the last frame's copies.  What is drawn this frame is added
 * between this and the first pass.
 */
void
craft_client_models_begin(
	CraftClient *self
){
	CraftClientModels *models = self->models;
	gdouble dir[3];
	guint i;

	if (models == NULL)
		return;
	compile(self);
	craft_client_eye(self, models->eye, dir);
	models->pass = 0;
	memset(&models->stats, 0, sizeof models->stats);
	for (i = 0; i < models->entries->len; i++)
	{
		Entry *entry = g_ptr_array_index(models->entries, i);

		if (entry->near.loaded)
			g_array_set_size(entry->near.copies, 0);
		if (entry->far.loaded)
			g_array_set_size(entry->far.copies, 0);
	}
}

/**
 * craft_client_models_add: (skip)
 * @self: a client
 * @model: from craft_client_models_lookup(); 0 is ignored
 * @instance: the copy
 *
 * Draws a copy of a model in this frame, with its shadow.  Cheap enough for
 * thousands a frame; it has to be said again every frame, from a function
 * that draw_world() in craft-client.c calls after
 * craft_client_models_begin().
 */
void
craft_client_models_add(
	CraftClient                    *self,
	guint                           model,
	const CraftClientModelInstance *instance
){
	CraftClientModels *models;
	Entry *entry;
	Form *form;
	Copy *copy;
	gdouble dx;
	gdouble dy;
	gdouble dz;
	gdouble d2;
	gdouble simple;
	gfloat scale;
	gfloat c;
	gfloat s;
	gfloat rad;
	guint n;

	g_return_if_fail(instance != NULL);

	entry = entry_of(self, model);
	if (entry == NULL)
		return;
	models = self->models;
	models->stats.added++;

	/* 1. how far: past its range it is not drawn (height does not count, as
	 * for the terrain), far away its simpler form does */
	dx = instance->pos[0] - models->eye[0];
	dy = instance->pos[1] - models->eye[1];
	dz = instance->pos[2] - models->eye[2];
	d2 = dx * dx + dz * dz;
	if (d2 > (gdouble)entry->def->range * entry->def->range)
	{
		models->stats.too_far++;
		return;
	}
	simple = SIMPLE_DISTANCE * craft_client_photo_zoom(self);
	form = (entry->far.loaded && d2 + dy * dy > simple * simple) ? &entry->far : &entry->near;
	if (form == &entry->far)
		models->stats.simple++;

	/* 2. the copy in render space: the middle the model file has turns with
	 * it, so a turned model stays on its place */
	rad = (instance->yaw + entry->def->turn) * (gfloat)G_PI / 180.0f;
	c = cosf(rad);
	s = sinf(rad);
	scale = instance->scale;
	n = form->copies->len;
	g_array_set_size(form->copies, n + 1);
	copy = &g_array_index(form->copies, Copy, n);
	copy->place[0] = (gfloat)(instance->pos[0] - self->origin[0]) - (entry->centre[0] * c + entry->centre[1] * s) * scale;
	copy->place[1] = (gfloat)(instance->pos[1] - self->origin[1]) + entry->lift * scale;
	copy->place[2] = (gfloat)(instance->pos[2] - self->origin[2]) - (-entry->centre[0] * s + entry->centre[1] * c) * scale;
	copy->place[3] = entry->scale * scale;
	copy->turn[0] = c;
	copy->turn[1] = s;
	copy->turn[2] = 1.0f;
	copy->turn[3] = 0.0f;
	if (instance->nod != 0.0f)
	{
		copy->turn[2] = cosf(instance->nod * (gfloat)G_PI / 180.0f);
		copy->turn[3] = sinf(instance->nod * (gfloat)G_PI / 180.0f);
	}
	memcpy(copy->tint, instance->tint, sizeof copy->tint);
	memcpy(copy->glow, instance->glow, sizeof copy->glow);
}

/**
 * craft_client_models_get_stats: (skip)
 * @self: a client
 * @stats: (out caller-allocates): what the last frame drew
 */
void
craft_client_models_get_stats(
	CraftClient           *self,
	CraftClientModelStats *stats
){
	g_return_if_fail(CRAFT_IS_CLIENT(self) && stats != NULL);

	memset(stats, 0, sizeof *stats);
	if (self->models != NULL)
		*stats = self->models->stats;
}

/* ── drawing ─────────────────────────────────────────────────────────── */

/* product: a x b (raylib's Matrix lies in memory row by row) */
static Matrix
product(
	Matrix a,
	Matrix b
){
	const gfloat *x = (const gfloat *)&a;
	const gfloat *y = (const gfloat *)&b;
	Matrix out;
	gfloat *o = (gfloat *)&out;
	guint r;
	guint c;

	for (r = 0; r < 4; r++)
		for (c = 0; c < 4; c++)
			o[r * 4 + c] = x[r * 4] * y[c] + x[r * 4 + 1] * y[4 + c] + x[r * 4 + 2] * y[8 + c] + x[r * 4 + 3] * y[12 + c];
	return out;
}

/* planes_of: the six sides of what @m shows, pointing in, unit length */
static void
planes_of(
	const Matrix *m,
	gfloat        planes[6][4]
){
	const gfloat *e = (const gfloat *)m;
	guint i;
	guint k;

	for (i = 0; i < 6; i++)
	{
		gfloat sign = (i % 2 == 0) ? 1.0f : -1.0f;
		gfloat len;

		for (k = 0; k < 4; k++)
			planes[i][k] = e[12 + k] + sign * e[(i / 2) * 4 + k];
		len = sqrtf(planes[i][0] * planes[i][0] + planes[i][1] * planes[i][1] + planes[i][2] * planes[i][2]);
		for (k = 0; k < 4 && len > 0.0f; k++)
			planes[i][k] /= len;
	}
}

/* pick: the copies of @form in view, into models->seen */
static void
pick(
	CraftClientModels *models,
	const Form        *form,
	gfloat             planes[6][4]
){
	guint i;
	guint p;

	g_array_set_size(models->seen, 0);
	for (i = 0; i < form->copies->len; i++)
	{
		const Copy *copy = &g_array_index(form->copies, Copy, i);
		const gfloat *m = form->middle;
		gfloat r = form->radius * copy->place[3];
		gfloat y = copy->turn[2] * m[1] - copy->turn[3] * m[2];
		gfloat z = copy->turn[3] * m[1] + copy->turn[2] * m[2];
		gfloat at[3];

		at[0] = copy->place[0] + (copy->turn[0] * m[0] + copy->turn[1] * z) * copy->place[3];
		at[1] = copy->place[1] + y * copy->place[3];
		at[2] = copy->place[2] + (-copy->turn[1] * m[0] + copy->turn[0] * z) * copy->place[3];
		for (p = 0; p < 6; p++)
			if (planes[p][0] * at[0] + planes[p][1] * at[1] + planes[p][2] * at[2] + planes[p][3] < -r)
				break;
		if (p == 6)
			g_array_append_val(models->seen, *copy);
	}
}

/* attribute: four numbers of each copy, one step per copy */
static void
attribute(
	guint    index,
	gint     type,
	gboolean normalized,
	gsize    offset
){
	rlEnableVertexAttribute(index);
	rlSetVertexAttribute(index, 4, type, normalized, (gint)sizeof(Copy), (gint)offset);
	rlSetVertexAttributeDivisor(index, 1);
}

/* draw_form: the copies in models->seen with one draw call per mesh */
static void
draw_form(
	CraftClientModels *models,
	Form              *form,
	const Shader      *shader
){
	static const gfloat white[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	static const gfloat none[2] = { 0.0f, 0.0f };
	guint n = models->seen->len;
	guint slot = MIN(models->pass, N_PASSES - 1);
	gint i;

	/* 1. the copies on the GPU, with room to grow */
	if (form->buffers[slot] == 0 || form->room[slot] < n)
	{
		if (form->buffers[slot] != 0)
			rlUnloadVertexBuffer(form->buffers[slot]);
		form->room[slot] = MAX(n + n / 2, 16u);
		form->buffers[slot] = rlLoadVertexBuffer(NULL, (gint)(form->room[slot] * sizeof(Copy)), TRUE);
	}
	rlUpdateVertexBuffer(form->buffers[slot], models->seen->data, (gint)(n * sizeof(Copy)), 0);

	/* 2. each mesh with its picture and colour */
	for (i = 0; i < form->model.meshCount; i++)
	{
		const Mesh *mesh = &form->model.meshes[i];
		const Material *material = &form->model.materials[form->model.meshMaterial[i]];
		const MaterialMap *map = &material->maps[MATERIAL_MAP_ALBEDO];
		gfloat color[4];
		gint unit = 0;

		if (mesh->vaoId == 0)
			continue;
		color[0] = (gfloat)map->color.r / 255.0f;
		color[1] = (gfloat)map->color.g / 255.0f;
		color[2] = (gfloat)map->color.b / 255.0f;
		color[3] = (gfloat)map->color.a / 255.0f;
		rlSetUniform(shader->locs[SHADER_LOC_COLOR_DIFFUSE], color, SHADER_UNIFORM_VEC4, 1);
		rlActiveTextureSlot(0);
		rlEnableTexture(map->texture.id != 0 ? map->texture.id : rlGetTextureIdDefault());
		rlSetUniform(shader->locs[SHADER_LOC_MAP_ALBEDO], &unit, SHADER_UNIFORM_INT, 1);

		rlEnableVertexArray(mesh->vaoId);
		rlEnableVertexBuffer(form->buffers[slot]);
		attribute(ATTRIBUTE_PLACE, RL_FLOAT, FALSE, offsetof(Copy, place));
		attribute(ATTRIBUTE_TURN, RL_FLOAT, FALSE, offsetof(Copy, turn));
		attribute(ATTRIBUTE_TINT, RL_UNSIGNED_BYTE, TRUE, offsetof(Copy, tint));
		attribute(ATTRIBUTE_GLOW, RL_UNSIGNED_BYTE, TRUE, offsetof(Copy, glow));
		/* what a mesh without colours or glowing parts reads instead: this is
		 * the context's, and another draw may have changed it */
		rlSetVertexAttributeDefault(RL_DEFAULT_SHADER_ATTRIB_LOCATION_COLOR, white, RL_SHADER_ATTRIB_VEC4, 4);
		rlSetVertexAttributeDefault(RL_DEFAULT_SHADER_ATTRIB_LOCATION_TEXCOORD2, none, RL_SHADER_ATTRIB_VEC2, 2);
		if (mesh->indices != NULL)
			rlDrawVertexArrayElementsInstanced(0, mesh->triangleCount * 3, NULL, (gint)n);
		else
			rlDrawVertexArrayInstanced(0, mesh->vertexCount, (gint)n);
		models->stats.draw_calls++;
	}
	rlDisableTexture();
	rlDisableVertexArray();
	rlDisableVertexBuffer();
	rlDisableVertexBufferElement();
}

/* draw_one_by_one: the copies in models->seen the way raylib does it, where
 * there is no program for many at once */
static void
draw_one_by_one(
	CraftClient *self,
	Form        *form
){
	guint i;

	craft_client_model_shader(self, &form->model);
	for (i = 0; i < self->models->seen->len; i++)
	{
		const Copy *copy = &g_array_index(self->models->seen, Copy, i);
		Matrix keep = form->model.transform;
		gfloat s = copy->place[3];
		Color tint = { copy->tint[0], copy->tint[1], copy->tint[2], 255 };

		memset(&form->model.transform, 0, sizeof form->model.transform);
		form->model.transform.m0 = 1.0f;
		form->model.transform.m5 = copy->turn[2];
		form->model.transform.m6 = copy->turn[3];
		form->model.transform.m9 = -copy->turn[3];
		form->model.transform.m10 = copy->turn[2];
		form->model.transform.m15 = 1.0f;
		DrawModelEx(form->model, (Vector3){ copy->place[0], copy->place[1], copy->place[2] }, (Vector3){ 0.0f, 1.0f, 0.0f },
		            atan2f(copy->turn[1], copy->turn[0]) * 180.0f / (gfloat)G_PI, (Vector3){ s, s, s }, tint);
		form->model.transform = keep;
		self->models->stats.draw_calls += (guint)form->model.meshCount;
	}
}

/**
 * craft_client_models_foreach: (skip)
 * @self: a client, this frame's copies added
 * @func: called for each
 * @data: for @func
 *
 * Every copy of this frame, in view or not, with its place in render space
 * (raylib's Matrix) and the colour its glowing parts shine in: for a picture
 * that is not drawn by the graphics card.
 */
void
craft_client_models_foreach(
	CraftClient          *self,
	CraftClientModelsFunc func,
	gpointer              data
){
	CraftClientModels *models = self->models;
	guint i;
	guint k;
	guint n;

	for (i = 0; models != NULL && i < models->entries->len; i++)
	{
		Entry *entry = g_ptr_array_index(models->entries, i);

		for (k = 0; k < 2; k++)
		{
			Form *form = (k == 0) ? &entry->near : &entry->far;

			for (n = 0; form->loaded && n < form->copies->len; n++)
			{
				const Copy *copy = &g_array_index(form->copies, Copy, n);
				gfloat s = copy->place[3];
				gfloat cy = copy->turn[0];
				gfloat sy = copy->turn[1];
				gfloat cx = copy->turn[2];
				gfloat sx = copy->turn[3];
				Matrix m;

				/* what turned() in PLACE_GLSL does, as columns */
				memset(&m, 0, sizeof m);
				m.m0 = cy * s;
				m.m2 = -sy * s;
				m.m4 = sy * sx * s;
				m.m5 = cx * s;
				m.m6 = cy * sx * s;
				m.m8 = sy * cx * s;
				m.m9 = -sx * s;
				m.m10 = cy * cx * s;
				m.m12 = copy->place[0];
				m.m13 = copy->place[1];
				m.m14 = copy->place[2];
				m.m15 = 1.0f;
				func(self, &form->model, &m, copy->glow, data);
			}
		}
	}
}

/**
 * craft_client_models_draw: (skip)
 * @self: a client inside a shadow pass or its 3D pass
 *
 * Draws this frame's copies with the pass's program (self->shadow_pass says
 * which), leaving out what the pass does not see.
 */
void
craft_client_models_draw(
	CraftClient *self
){
	CraftClientModels *models = self->models;
	const Shader *shader = NULL;
	gfloat planes[6][4];
	Matrix view;
	guint i;
	guint k;

	if (models == NULL)
		return;
	rlDrawRenderBatchActive();
	view = product(rlGetMatrixProjection(), rlGetMatrixModelview());
	planes_of(&view, planes);

	/* the light set's numbers for this frame, into our own program */
	if (self->models_one_by_one)
		shader = NULL;
	else if (self->shadow_pass)
		shader = (models->caster != NULL) ? (const Shader *)grl_shader_get_handle(models->caster) : NULL;
	else if (models->lit != NULL && lrg_light_set_bind_shader(self->lights, models->lit))
		shader = (const Shader *)grl_shader_get_handle(models->lit);
	if (!self->shadow_pass)
	{
		models->stats.drawn = 0;
		models->stats.draw_calls = 0;
		models->stats.triangles = 0;
	}
	if (shader != NULL)
	{
		rlEnableShader(shader->id);
		rlSetUniformMatrix(shader->locs[SHADER_LOC_MATRIX_MVP], view);
		if (!self->shadow_pass)
		{
			/* 0 in the plain picture, which holds nothing brighter than white */
			gfloat gain = (self->renderer != NULL) ? lrg_voxel_renderer_get_glow(self->renderer) : 0.0f;

			rlSetUniform(models->gain_loc, &gain, SHADER_UNIFORM_FLOAT, 1);
		}
	}
	for (i = 0; i < models->entries->len; i++)
	{
		Entry *entry = g_ptr_array_index(models->entries, i);

		for (k = 0; k < 2; k++)
		{
			Form *form = (k == 0) ? &entry->near : &entry->far;

			if (!form->loaded || form->copies->len == 0)
				continue;
			pick(models, form, planes);
			if (models->seen->len == 0)
				continue;
			if (shader != NULL)
				draw_form(models, form, shader);
			else
				draw_one_by_one(self, form);
			models->stats.drawn += models->seen->len;
			models->stats.triangles += (guint64)form->triangles * models->seen->len;
		}
	}
	if (shader != NULL)
		rlDisableShader();
	models->pass++;
}
