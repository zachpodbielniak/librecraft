/* craft-client-photo-trace.c - photo mode's ray traced picture
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * libregnum's LrgPathTracer follows the light through a copy of what is
 * around the camera: the sun and the sky, light from wall to wall, lamps
 * that light what is near them, water that mirrors the shore.
 *
 * One frame collects, on the main thread, while it is drawn:
 *
 *   chunks    the meshes the voxel renderer keeps in memory.  It replaces a
 *             chunk's mesh and never changes one (lrg_voxel_renderer_set_
 *             chunk_mesh()), so a reference is a copy: nothing is copied and
 *             the world itself, which has one owner, is not touched
 *   models    of blocks, creatures, vehicles, trains: their corners, copied
 *             (craft_client_draw_model() and craft_client_models_foreach())
 *   boxes     what is drawn as one: players (craft_client_draw_cube())
 *   light     sun, sky, fog, and the beams of floodlights
 *
 * From then on everything belongs to one thread, which builds the scene,
 * renders it with some more threads and hands back pixels.  The world may
 * change, be left or be forgotten meanwhile.  The main thread only looks at
 * two numbers, how far it is and whether it is done, and can call it off.
 *
 * What it may use is bounded: client.photo.trace_memory, _threads, _seconds,
 * _samples and _distance.
 */

#include "librecraft-client.h"
#include "craft-client-private.h"
#include "craft-client-photo.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <raylib.h>
#include <rlgl.h>
#ifdef __linux__
#include <sys/resource.h>
#endif

/* bytes: what the tracer takes for a pixel (its documentation) and for a
 * triangle with its corners and its place in the search tree */
#define PIXEL_BYTES    (250u)
#define TRIANGLE_BYTES (260u)
/* a picture's pixels are read with smooth edges: enlarged, they keep theirs */
#define ENLARGE        (4)
/* lamps that light the scene, the nearest */
#define MAX_LAMPS      (128u)

/* what a block's picture is made of */
typedef enum
{
	STUFF_PLAIN,
	STUFF_LEAF,
	STUFF_WATER
} Stuff;

typedef struct
{
	gboolean known;
	Stuff    stuff;
	gfloat   roughness;
	gfloat   metallic;
} Tile;

/* a chunk or a camper's room */
typedef struct
{
	LrgVoxelMeshData *part[2];    /* (owned) (nullable) solid, transparent */
	gfloat            matrix[16]; /* column major, as the tracer has it */
	gdouble           far;
} Chunk;

/* a model's mesh, or a box */
typedef struct
{
	LrgMeshData *mesh;            /* (owned) */
	gint         image;           /* in @images, -1: none */
	gboolean     shines;          /* it is the glowing part of a model */
	gfloat       color[3];        /* of its glow */
	guint        id;              /* the tracer's */
} Shape;

typedef struct
{
	guint  shape;
	gfloat matrix[16];
	gfloat color[3];              /* linear, multiplies its colours */
	gfloat glow[4];               /* the colour it shines in, how far beyond white */
} Place;

struct _CraftClientTrace
{
	GThread               *thread;    /* (nullable) not before the frame that collects */
	gint                   done;      /* atomic */
	gint                   progress;  /* atomic: thousandths */
	GCancellable          *cancel;    /* (owned) */
	gboolean               recording; /* this frame's things are taken down */
	gchar                 *file;      /* (owned) (nullable) */

	/* what the frame collected */
	GArray                *chunks;    /* (element-type Chunk) */
	GArray                *shapes;    /* (element-type Shape) */
	GArray                *places;    /* (element-type Place) */
	GHashTable            *known;     /* a mesh's corners in memory -> its Shape + 1, for those that never move */
	GPtrArray             *images;    /* (element-type GrlImage) */
	GHashTable            *image_ids; /* a texture's id -> its image + 1 */
	guint64                triangles;
	guint64                most_triangles;
	GArray                *lights;    /* (element-type LrgLight3DDesc) */
	LrgEnvironment        *sky;       /* (owned) */
	LrgCamera3D           *camera;    /* (owned) */

	/* the blocks' pictures */
	gchar                 *atlas;     /* (owned) (nullable) */
	guint                  tiles_x;
	guint                  tiles_y;
	Tile                  *tiles;     /* (owned) */

	/* the picture */
	gint                   width;
	gint                   height;
	gfloat                 aperture;
	gfloat                 focus;
	guint                  samples;
	guint                  seconds;
	guint                  threads;
	LrgPathTracer         *tracer;    /* (owned) */
	LrgPostProcessor      *chain;     /* (owned) the glow and the film curve, on the processor */
	LrgPhotoLook          *look;      /* (owned) */
	guint8                *pixels;    /* (owned) (nullable) from malloc() */
	GError                *error;     /* (owned) (nullable) */
	gint64                 began;
};

/* ── matrices ────────────────────────────────────────────────────────── */

static void
columns(
	const Matrix *m,
	gfloat       *out
){
	out[0] = m->m0;
	out[1] = m->m1;
	out[2] = m->m2;
	out[3] = m->m3;
	out[4] = m->m4;
	out[5] = m->m5;
	out[6] = m->m6;
	out[7] = m->m7;
	out[8] = m->m8;
	out[9] = m->m9;
	out[10] = m->m10;
	out[11] = m->m11;
	out[12] = m->m12;
	out[13] = m->m13;
	out[14] = m->m14;
	out[15] = m->m15;
}

/* out: @a after @b */
static void
times(
	const gfloat *a,
	const gfloat *b,
	gfloat       *out
){
	gfloat m[16];
	guint c;
	guint r;

	for (c = 0; c < 4; c++)
		for (r = 0; r < 4; r++)
			m[c * 4 + r] = a[r] * b[c * 4] + a[4 + r] * b[c * 4 + 1] + a[8 + r] * b[c * 4 + 2] + a[12 + r] * b[c * 4 + 3];
	memcpy(out, m, sizeof m);
}

/* what a draw call's own matrix is put behind: rlPushMatrix() and its like */
static void
place_on_stack(
	gfloat *matrix
){
	Matrix m = rlGetMatrixTransform();
	gfloat outer[16];

	columns(&m, outer);
	times(outer, matrix, matrix);
}

static gfloat
linear(
	guint8 c
){
	return powf((gfloat)c / 255.0f, 2.2f);
}

/* ── taking things down (main thread, during the frame) ──────────────── */

static void
chunk_clear(
	gpointer data
){
	Chunk *c = data;

	g_clear_object(&c->part[0]);
	g_clear_object(&c->part[1]);
}

static void
shape_clear(
	gpointer data
){
	g_clear_pointer(&((Shape *)data)->mesh, lrg_mesh_data_free);
}

static void
trace_free(
	CraftClientTrace *t
){
	if (t->thread != NULL)
		g_thread_join(t->thread);
	g_clear_object(&t->cancel);
	g_clear_pointer(&t->chunks, g_array_unref);
	g_clear_pointer(&t->shapes, g_array_unref);
	g_clear_pointer(&t->places, g_array_unref);
	g_clear_pointer(&t->known, g_hash_table_unref);
	g_clear_pointer(&t->images, g_ptr_array_unref);
	g_clear_pointer(&t->image_ids, g_hash_table_unref);
	g_clear_pointer(&t->lights, g_array_unref);
	g_clear_object(&t->sky);
	g_clear_object(&t->camera);
	g_clear_object(&t->tracer);
	g_clear_object(&t->chain);
	g_clear_object(&t->look);
	g_clear_error(&t->error);
	g_free(t->atlas);
	g_free(t->tiles);
	g_free(t->file);
	free(t->pixels);
	g_free(t);
}

/**
 * craft_client_trace_start: (skip)
 * @self: a client in photo mode
 * @file: (nullable): where to; %NULL for a new file in the usual folder
 *
 * Has the next frame traced, in the background.  One at a time.
 */
void
craft_client_trace_start(
	CraftClient *self,
	const gchar *file
){
	CraftClientTrace *t;
	gint64 threads;

	if (self->photo == NULL)
		return;
	if (self->trace != NULL)
	{
		craft_client_photo_say(self, "One moment: the last ray traced picture is not finished yet");
		return;
	}
	t = g_new0(CraftClientTrace, 1);
	t->file = g_strdup(file);
	t->cancel = g_cancellable_new();
	t->chunks = g_array_new(FALSE, TRUE, sizeof(Chunk));
	g_array_set_clear_func(t->chunks, chunk_clear);
	t->shapes = g_array_new(FALSE, TRUE, sizeof(Shape));
	g_array_set_clear_func(t->shapes, shape_clear);
	t->places = g_array_new(FALSE, TRUE, sizeof(Place));
	t->known = g_hash_table_new(g_direct_hash, g_direct_equal);
	t->images = g_ptr_array_new_with_free_func(g_object_unref);
	t->image_ids = g_hash_table_new(g_direct_hash, g_direct_equal);
	t->lights = g_array_new(FALSE, TRUE, sizeof(LrgLight3DDesc));
	t->samples = (guint)craft_config_get_int(self->config, "client.photo.trace_samples");
	t->seconds = (guint)craft_config_get_int(self->config, "client.photo.trace_seconds");
	threads = craft_config_get_int(self->config, "client.photo.trace_threads");
	/* half of them, and never the last one: the game goes on */
	t->threads = (threads > 0) ? (guint)threads : MAX(g_get_num_processors() / 2u, 1u);
	t->most_triangles = (guint64)craft_config_get_int(self->config, "client.photo.trace_memory") * 1024u * 1024u / 2u / TRIANGLE_BYTES;
	t->began = g_get_monotonic_time();
	t->recording = TRUE;
	self->trace = t;
	craft_client_photo_say(self, "Tracing in the background: you can go on");
}

/**
 * craft_client_trace_cancel: (skip)
 * @self: a client
 *
 * Calls the picture being traced off, if there is one, and does not wait: its
 * thread notices within a moment and craft_client_trace_poll() clears up.
 */
void
craft_client_trace_cancel(
	CraftClient *self
){
	if (self->trace != NULL)
		g_cancellable_cancel(self->trace->cancel);
}

/**
 * craft_client_trace_finish: (skip)
 * @self: a client that is closing
 *
 * Calls it off and waits until its thread has ended.
 */
void
craft_client_trace_finish(
	CraftClient *self
){
	craft_client_trace_cancel(self);
	g_clear_pointer(&self->trace, trace_free);
}

/**
 * craft_client_trace_progress: (skip)
 * @self: a client
 *
 * Returns: how much of the picture being traced is done, 0 .. 1
 */
gdouble
craft_client_trace_progress(
	CraftClient *self
){
	return (self->trace != NULL) ? g_atomic_int_get(&self->trace->progress) / 1000.0 : 0.0;
}

/* a shape's place; the colour as it is on the screen */
static void
place(
	CraftClientTrace *t,
	guint             shape,
	const gfloat     *matrix,
	Color             color,
	const guint8     *glow
){
	Place p;
	guint k;

	memset(&p, 0, sizeof p);
	p.shape = shape;
	memcpy(p.matrix, matrix, sizeof p.matrix);
	p.color[0] = linear(color.r);
	p.color[1] = linear(color.g);
	p.color[2] = linear(color.b);
	for (k = 0; glow != NULL && k < 4; k++)
		p.glow[k] = (gfloat)glow[k] / 255.0f;
	g_array_append_val(t->places, p);
}

/* what a texture on the card looks like, asked for once: -1 for plain white */
static gint
image_of(
	CraftClientTrace *t,
	Texture2D         texture
){
	guint at;
	Image raw;
	GrlImage *image;

	if (texture.id == 0 || texture.id == rlGetTextureIdDefault())
		return -1;
	at = GPOINTER_TO_UINT(g_hash_table_lookup(t->image_ids, GUINT_TO_POINTER(texture.id)));
	if (at != 0)
		return (gint)at - 1;
	raw = LoadImageFromTexture(texture);
	if (raw.data == NULL)
		return -1;
	ImageFormat(&raw, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
	image = grl_image_new_from_pixels(raw.width, raw.height, GRL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8, raw.data);
	UnloadImage(raw);
	if (image == NULL)
		return -1;
	g_ptr_array_add(t->images, image);
	g_hash_table_insert(t->image_ids, GUINT_TO_POINTER(texture.id), GUINT_TO_POINTER(t->images->len));
	return (gint)t->images->len - 1;
}

/* the triangles of @mesh that glow, or the ones that do not; NULL without any */
static LrgMeshData *
copy_mesh(
	const Mesh *mesh,
	gboolean    glowing,
	gfloat     *glow_color
){
	const gfloat *pos = (mesh->animVertices != NULL) ? mesh->animVertices : mesh->vertices;
	const gfloat *nrm = (mesh->animNormals != NULL) ? mesh->animNormals : mesh->normals;
	g_autofree guint32 *index = g_new(guint32, (gsize)MAX(mesh->triangleCount, 1) * 3u);
	LrgMeshData *out;
	gsize n = 0;
	gint i;
	guint k;

	glow_color[0] = glow_color[1] = glow_color[2] = 0.0f;
	for (i = 0; pos != NULL && i < mesh->triangleCount; i++)
	{
		guint32 v[3];
		gboolean shines;

		for (k = 0; k < 3; k++)
			v[k] = (mesh->indices != NULL) ? mesh->indices[(gsize)i * 3u + k] : (guint32)i * 3u + k;
		shines = mesh->texcoords2 != NULL && mesh->texcoords2[v[0] * 2u] > 0.5f;
		if (shines != glowing)
			continue;
		for (k = 0; k < 3; k++)
		{
			index[n++] = v[k];
			glow_color[k] += (mesh->colors != NULL) ? (gfloat)mesh->colors[v[0] * 4u + k] / 255.0f : 1.0f;
		}
	}
	if (n == 0)
		return NULL;
	for (k = 0; k < 3; k++)
		glow_color[k] /= (gfloat)(n / 3u);
	out = lrg_mesh_data_new_from_triangles(pos, (gsize)mesh->vertexCount * 3u, index, n, NULL);
	if (out == NULL)
		return NULL;
	if (nrm != NULL)
		lrg_mesh_data_set_normals(out, nrm, (gsize)mesh->vertexCount * 3u);
	if (mesh->texcoords != NULL)
		lrg_mesh_data_set_uvs(out, mesh->texcoords, (gsize)mesh->vertexCount * 2u);
	if (mesh->colors != NULL)
	{
		gfloat *c = lrg_mesh_data_edit_colors(out);

		for (i = 0; c != NULL && i < mesh->vertexCount; i++)
		{
			for (k = 0; k < 3; k++)
				c[(gsize)i * 4u + k] = linear(mesh->colors[(gsize)i * 4u + k]);
			c[(gsize)i * 4u + 3u] = (gfloat)mesh->colors[(gsize)i * 4u + 3u] / 255.0f;
		}
	}
	return out;
}

/* every mesh of a model at a place */
static void
add_model(
	CraftClientTrace *t,
	const Model      *model,
	const gfloat     *matrix,
	Color             color,
	const guint8     *glow
){
	gint i;
	guint part;

	for (i = 0; i < model->meshCount; i++)
	{
		const Mesh *mesh = &model->meshes[i];
		const MaterialMap *map = &model->materials[model->meshMaterial[i]].maps[MATERIAL_MAP_ALBEDO];
		/* one that is bent into a pose is another every time */
		gboolean stays = mesh->animVertices == NULL;

		for (part = 0; part < 2; part++)
		{
			gconstpointer key = (const guint8 *)mesh->vertices + part;
			guint at = stays ? GPOINTER_TO_UINT(g_hash_table_lookup(t->known, key)) : 0;
			Color c = { (guint8)(color.r * map->color.r / 255), (guint8)(color.g * map->color.g / 255),
			            (guint8)(color.b * map->color.b / 255), 255 };

			if (at == 0)
			{
				Shape s;

				if (t->triangles + (guint)mesh->triangleCount > t->most_triangles)
					return;
				memset(&s, 0, sizeof s);
				s.mesh = copy_mesh(mesh, part == 1, s.color);
				/* (G_MAXUINT: known to be empty) */
				at = G_MAXUINT;
				if (s.mesh != NULL)
				{
					s.image = image_of(t, map->texture);
					s.shines = part == 1;
					t->triangles += lrg_mesh_data_get_n_triangles(s.mesh);
					g_array_append_val(t->shapes, s);
					at = t->shapes->len;
				}
				if (stays)
					g_hash_table_insert(t->known, (gpointer)key, GUINT_TO_POINTER(at));
			}
			if (at != G_MAXUINT)
				place(t, at - 1, matrix, c, glow);
		}
	}
}

/**
 * craft_client_trace_add_model: (skip)
 * @self: a client
 * @model: the model, in the pose it is drawn in
 * @at: its place, render space
 * @degrees: about Y
 * @scale: along its axes
 * @color: what its colours are multiplied with
 *
 * What craft_client_draw_model() draws, for the picture this frame is taken
 * down for; nothing in any other frame.
 */
void
craft_client_trace_add_model(
	CraftClient *self,
	const Model *model,
	Vector3      at,
	gfloat       degrees,
	Vector3      scale,
	Color        color
){
	CraftClientTrace *t = self->trace;
	gfloat a = degrees * (gfloat)G_PI / 180.0f;
	gfloat own[16];
	gfloat m[16] = { 0 };

	/* (nor a picture drawn once more for a file) */
	if (t == NULL || !t->recording || self->drawn_before)
		return;
	m[0] = cosf(a) * scale.x;
	m[2] = -sinf(a) * scale.x;
	m[5] = scale.y;
	m[8] = sinf(a) * scale.z;
	m[10] = cosf(a) * scale.z;
	m[12] = at.x;
	m[13] = at.y;
	m[14] = at.z;
	m[15] = 1.0f;
	columns(&model->transform, own);
	times(m, own, m);
	place_on_stack(m);
	add_model(t, model, m, color, NULL);
}

/**
 * craft_client_trace_add_cube: (skip)
 * @self: a client
 * @centre: its middle, render space
 * @width: along X
 * @height: along Y
 * @length: along Z
 * @color: its colour
 *
 * craft_client_trace_add_model() for a box.
 */
void
craft_client_trace_add_cube(
	CraftClient *self,
	Vector3      centre,
	gfloat       width,
	gfloat       height,
	gfloat       length,
	Color        color
){
	CraftClientTrace *t = self->trace;
	/* an address nobody else has */
	static const gchar key[] = "box";
	guint at;
	gfloat m[16] = { 0 };

	if (t == NULL || !t->recording || self->drawn_before)
		return;
	at = GPOINTER_TO_UINT(g_hash_table_lookup(t->known, key));
	if (at == 0)
	{
		Shape s;
		gfloat pos[24][3];
		gfloat nrm[24][3];
		guint32 index[36];
		guint f;
		guint k;

		memset(nrm, 0, sizeof nrm);
		for (f = 0; f < 6; f++)
		{
			static const guint corner[6] = { 0, 1, 2, 0, 2, 3 };
			/* the face looks along axis d, to its end e */
			guint d = f / 2;
			gfloat e = (f % 2 == 0) ? 0.5f : -0.5f;

			for (k = 0; k < 4; k++)
			{
				gfloat a = (k == 1 || k == 2) ? 0.5f : -0.5f;
				gfloat b = (k >= 2) ? 0.5f : -0.5f;

				pos[f * 4 + k][d] = e;
				pos[f * 4 + k][(d + 1) % 3] = (e > 0.0f) ? a : b;
				pos[f * 4 + k][(d + 2) % 3] = (e > 0.0f) ? b : a;
				nrm[f * 4 + k][d] = e * 2.0f;
			}
			for (k = 0; k < 6; k++)
				index[f * 6 + k] = f * 4 + corner[k];
		}
		memset(&s, 0, sizeof s);
		s.image = -1;
		s.mesh = lrg_mesh_data_new_from_triangles(pos[0], 72, index, 36, NULL);
		lrg_mesh_data_set_normals(s.mesh, nrm[0], 72);
		g_array_append_val(t->shapes, s);
		at = t->shapes->len;
		g_hash_table_insert(t->known, (gpointer)key, GUINT_TO_POINTER(at));
	}
	m[0] = width;
	m[5] = height;
	m[10] = length;
	m[12] = centre.x;
	m[13] = centre.y;
	m[14] = centre.z;
	m[15] = 1.0f;
	place_on_stack(m);
	place(t, at - 1, m, color, NULL);
}

/**
 * craft_client_trace_add_beam: (skip)
 * @self: a client
 * @pos: (array fixed-size=3): where it comes from, world coordinates
 * @dir: where to
 * @radius: how far it reaches
 * @inner: degrees from its middle to where it begins to fade
 * @outer: degrees to where it ends
 * @intensity: how bright
 *
 * A floodlight's beam, for the picture this frame is taken down for.
 */
void
craft_client_trace_add_beam(
	CraftClient      *self,
	const gdouble    *pos,
	const GrlVector3 *dir,
	gfloat            radius,
	gfloat            inner,
	gfloat            outer,
	gfloat            intensity
){
	CraftClientTrace *t = self->trace;
	LrgLight3DDesc d;
	guint k;

	if (t == NULL || !t->recording)
		return;
	lrg_light3d_desc_init(&d);
	d.kind = LRG_LIGHT3D_SPOT;
	/* (the tracer takes light as the light set does: as a screen shows it) */
	d.color[0] = 0.92f;
	d.color[1] = 0.96f;
	d.color[2] = 1.0f;
	d.intensity = intensity;
	d.range = radius;
	d.inner_angle = inner * (gfloat)G_PI / 180.0f;
	d.outer_angle = outer * (gfloat)G_PI / 180.0f;
	for (k = 0; k < 3; k++)
		d.position[k] = (gfloat)(pos[k] - self->origin[k]);
	d.direction[0] = dir->x;
	d.direction[1] = dir->y;
	d.direction[2] = dir->z;
	g_array_append_val(t->lights, d);
}

/**
 * craft_client_trace_set_light: (skip)
 * @self: a client
 * @to_sun: where the sun is
 * @sun: (nullable): its light, %NULL while it is down
 * @ambient: the light that comes from everywhere
 * @horizon: the sky low over the ground
 * @fog: how thick the air is, per block
 *
 * The sky of the picture this frame is taken down for.
 */
void
craft_client_trace_set_light(
	CraftClient      *self,
	const GrlVector3 *to_sun,
	const GrlColor   *sun,
	const GrlColor   *ambient,
	const GrlColor   *horizon,
	gfloat            fog
){
	CraftClientTrace *t = self->trace;
	GrlColor top;
	gfloat zenith[3];
	gfloat low[4];
	gfloat ground[3];
	gfloat floor_of[3];

	if (t == NULL || !t->recording)
		return;
	lrg_sky_dome_get_zenith_color(self->sky, &top);
	/* light from everywhere is what the sky gives; where there is no air the
	 * sky is black, and shadows are as dark as they really are there */
	floor_of[0] = floor_of[1] = floor_of[2] = 0.0f;
	if (!craft_dimension_airless(craft_dimension_at(self->pos[0], self->pos[2])))
	{
		floor_of[0] = (gfloat)ambient->r / 255.0f;
		floor_of[1] = (gfloat)ambient->g / 255.0f;
		floor_of[2] = (gfloat)ambient->b / 255.0f;
	}
	zenith[0] = MAX((gfloat)top.r / 255.0f, floor_of[0] * 0.8f);
	zenith[1] = MAX((gfloat)top.g / 255.0f, floor_of[1] * 0.8f);
	zenith[2] = MAX((gfloat)top.b / 255.0f, floor_of[2] * 0.8f);
	low[0] = MAX((gfloat)horizon->r / 255.0f, floor_of[0] * 0.8f);
	low[1] = MAX((gfloat)horizon->g / 255.0f, floor_of[1] * 0.8f);
	low[2] = MAX((gfloat)horizon->b / 255.0f, floor_of[2] * 0.8f);
	low[3] = 1.0f;
	ground[0] = low[0] * 0.6f;
	ground[1] = low[1] * 0.6f;
	ground[2] = low[2] * 0.6f;
	g_clear_object(&t->sky);
	t->sky = lrg_environment_new();
	lrg_environment_set_sky_source(t->sky, LRG_ENVIRONMENT_SKY_GRADIENT);
	lrg_environment_set_gradient(t->sky, zenith, low, ground);
	if (fog > 0.0f)
		lrg_environment_set_fog(t->sky, TRUE, LRG_FOG_TYPE_EXPONENTIAL, low, fog, 0.0f, 0.0f);
	if (sun != NULL)
	{
		LrgLight3DDesc d;

		lrg_light3d_desc_init(&d);
		d.kind = LRG_LIGHT3D_DIRECTIONAL;
		d.color[0] = (gfloat)sun->r / 255.0f;
		d.color[1] = (gfloat)sun->g / 255.0f;
		d.color[2] = (gfloat)sun->b / 255.0f;
		d.direction[0] = -to_sun->x;
		d.direction[1] = -to_sun->y;
		d.direction[2] = -to_sun->z;
		g_array_append_val(t->lights, d);
	}
}

static void
add_block_model(
	CraftClient  *self,
	const Model  *model,
	const Matrix *at,
	const guint8 *glow,
	gpointer      data
){
	gfloat m[16];

	(void)self;
	/* (the program that draws the copies takes the corners as the file has them) */
	columns(at, m);
	add_model(data, model, m, WHITE, glow);
}

static void
add_room(
	CraftClient  *self,
	LrgVoxelGrid *grid,
	gpointer      data
){
	CraftClientTrace *t = data;
	Chunk c;

	memset(&c, 0, sizeof c);
	c.part[0] = lrg_voxel_mesh_data_new();
	c.part[1] = lrg_voxel_mesh_data_new();
	lrg_voxel_grid_get_model_matrix(grid, self->origin, c.matrix);
	if (lrg_voxel_grid_mesh(grid, lrg_voxel_renderer_get_mesher(self->renderer), c.part[0], c.part[1]))
		g_array_append_val(t->chunks, c);
	else
		chunk_clear(&c);
}

static gint
nearer(
	gconstpointer a,
	gconstpointer b
){
	gdouble x = ((const Chunk *)a)->far;
	gdouble y = ((const Chunk *)b)->far;

	return (x > y) - (x < y);
}

/* the chunks within reach, the nearest first, as many as there is room for */
static void
add_chunks(
	CraftClient *self
){
	CraftClientTrace *t = self->trace;
	g_autoptr(GArray) all = lrg_voxel_world_get_chunk_coords(self->world);
	gdouble reach = (gdouble)craft_config_get_int(self->config, "client.photo.trace_distance") + CRAFT_CHUNK_SIZE * 0.87;
	guint i;
	guint k;

	for (i = 0; all != NULL && i + 2 < all->len; i += 3)
	{
		const gint *at = &g_array_index(all, gint, i);
		Chunk c;
		gdouble d2 = 0.0;

		memset(&c, 0, sizeof c);
		if (!lrg_voxel_renderer_get_chunk_mesh(self->renderer, at[0], at[1], at[2], &c.part[0], &c.part[1]))
			continue;
		for (k = 0; k < 3; k++)
		{
			gdouble d = (at[k] + 0.5) * CRAFT_CHUNK_SIZE - self->photo->pos[k];

			d2 += d * d;
		}
		c.far = sqrt(d2);
		if (c.far > reach || (c.part[0] == NULL && c.part[1] == NULL))
			continue;
		if (c.part[0] != NULL)
			g_object_ref(c.part[0]);
		if (c.part[1] != NULL)
			g_object_ref(c.part[1]);
		c.matrix[0] = c.matrix[5] = c.matrix[10] = c.matrix[15] = 1.0f;
		lrg_voxel_renderer_get_chunk_offset(self->renderer, at[0], at[1], at[2], &c.matrix[12]);
		g_array_append_val(t->chunks, c);
	}
	g_array_sort(t->chunks, nearer);
	for (i = 0; i < t->chunks->len; i++)
	{
		const Chunk *c = &g_array_index(t->chunks, Chunk, i);

		for (k = 0; k < 2; k++)
			if (c->part[k] != NULL)
				t->triangles += lrg_voxel_mesh_data_get_index_count(c->part[k]) / 3u;
		if (t->triangles > t->most_triangles)
		{
			g_message("photo: %u of %u chunks are in the traced picture (client.photo.trace_memory)", i, t->chunks->len);
			g_array_set_size(t->chunks, i);
			break;
		}
	}
}

/* the light of lamps, fires and lava, as the game's own picture has it from
 * the nearest few: here from every one that is near enough to matter */
static void
add_lamps(
	CraftClient *self
){
	CraftClientTrace *t = self->trace;
	const gdouble *at = self->photo->pos;
	g_autoptr(GArray) near = lrg_voxel_lighting_get_emitters(self->lighting, at[0], at[1], at[2],
	                                                          (gdouble)craft_config_get_int(self->config, "client.photo.trace_distance"),
	                                                          MAX_LAMPS);
	guint i;

	for (i = 0; near != NULL && i < near->len; i++)
	{
		const LrgVoxelEmitter *e = &g_array_index(near, LrgVoxelEmitter, i);
		LrgLight3DDesc d;
		guint8 rgba[4];

		lrg_voxel_block_registry_get_color(self->registry, e->id, rgba);
		lrg_light3d_desc_init(&d);
		d.kind = LRG_LIGHT3D_POINT;
		d.color[0] = (gfloat)rgba[0] / 255.0f;
		d.color[1] = (gfloat)rgba[1] / 255.0f;
		d.color[2] = (gfloat)rgba[2] / 255.0f;
		d.intensity = 1.6f;
		d.range = (gfloat)(e->level + 1) * 1.25f;
		d.position[0] = (gfloat)(e->x + 0.5 - self->origin[0]);
		d.position[1] = (gfloat)(e->y + 0.5 - self->origin[1]);
		d.position[2] = (gfloat)(e->z + 0.5 - self->origin[2]);
		g_array_append_val(t->lights, d);
	}
}

/* what each picture in the atlas is a picture of */
static void
know_tiles(
	CraftClient *self
){
	CraftClientTrace *t = self->trace;
	guint n = lrg_voxel_block_registry_get_count(self->registry);
	guint id;
	guint face;

	t->atlas = g_strdup(lrg_voxel_block_registry_get_atlas(self->registry, &t->tiles_x, &t->tiles_y));
	t->tiles = g_new0(Tile, (gsize)MAX(t->tiles_x * t->tiles_y, 1u));
	for (id = 1; id < n; id++)
	{
		const gchar *name = lrg_voxel_block_registry_get_name(self->registry, (guint16)id);

		for (face = 0; face < 6; face++)
		{
			guint tile = lrg_voxel_block_registry_get_tile(self->registry, (guint16)id, (LrgVoxelFace)face);

			if (tile >= t->tiles_x * t->tiles_y || t->tiles[tile].known)
				continue;
			t->tiles[tile].known = TRUE;
			lrg_voxel_block_registry_get_material(self->registry, (guint16)id, &t->tiles[tile].roughness, &t->tiles[tile].metallic);
			if (name != NULL && (g_str_has_suffix(name, "leaves") || g_str_has_suffix(name, "grass")))
				t->tiles[tile].stuff = STUFF_LEAF;
			else if (g_strcmp0(name, "water") == 0)
				t->tiles[tile].stuff = STUFF_WATER;
		}
	}
}

/* ── the thread ──────────────────────────────────────────────────────── */

/* the enlarged picture of tile @tile, or of what shines in it; @holes: some
 * of it is not there */
static GrlImage *
tile_image(
	const CraftClientTrace *t,
	const Image            *atlas,
	guint                   tile,
	gboolean                shine,
	gboolean               *holes
){
	gint w = atlas->width / (gint)t->tiles_x;
	gint h = atlas->height / (gint)t->tiles_y;
	gint x0 = (gint)(tile % t->tiles_x) * w;
	gint y0 = (gint)(tile / t->tiles_x) * h;
	g_autofree guint8 *px = g_malloc((gsize)w * (gsize)h * ENLARGE * ENLARGE * 4u);
	gint x;
	gint y;

	*holes = FALSE;
	for (y = 0; y < h * ENLARGE; y++)
		for (x = 0; x < w * ENLARGE; x++)
		{
			const guint8 *from = (const guint8 *)atlas->data +
			                     ((gsize)(y0 + y / ENLARGE) * (gsize)atlas->width + (gsize)(x0 + x / ENLARGE)) * 4u;
			guint8 *to = px + ((gsize)y * (gsize)(w * ENLARGE) + (gsize)x) * 4u;

			memcpy(to, from, 4);
			*holes |= from[3] < 128;
			if (shine)
			{
				/* only the bright parts, as the shader has it */
				gfloat m = (gfloat)MAX(from[0], MAX(from[1], from[2])) / 255.0f;
				gfloat k = CLAMP((m - 0.45f) / 0.45f, 0.0f, 1.0f);

				k = k * k * (3.0f - 2.0f * k);
				to[0] = (guint8)(from[0] * k);
				to[1] = (guint8)(from[1] * k);
				to[2] = (guint8)(from[2] * k);
				to[3] = 255;
			}
		}
	return grl_image_new_from_pixels(w * ENLARGE, h * ENLARGE, GRL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8, px);
}

/* the material of what shows tile @tile (or none: beyond the last), glowing
 * in step @glow, in the solid or the transparent part of a chunk */
static LrgMaterial *
tile_material(
	CraftClientTrace *t,
	const Image      *atlas,
	guint             tile,
	guint             glow,
	gboolean          clear
){
	static const gfloat strength[4] = { 0.0f, 1.6f, 2.2f, 2.9f };
	LrgMaterial *m = lrg_material_new();
	const Tile *k = (tile < t->tiles_x * t->tiles_y) ? &t->tiles[tile] : NULL;
	gboolean holes = FALSE;

	lrg_material_set_base_color(m, 1.0f, 1.0f, 1.0f, 1.0f);
	lrg_material_set_roughness(m, (k != NULL && k->known) ? CLAMP(k->roughness, 0.15f, 1.0f) : 0.9f);
	lrg_material_set_metallic(m, (k != NULL && k->known) ? CLAMP(k->metallic, 0.0f, 0.7f) : 0.0f);
	if (k != NULL && atlas->data != NULL && k->stuff != STUFF_WATER)
	{
		g_autoptr(GrlImage) picture = tile_image(t, atlas, tile, FALSE, &holes);

		lrg_path_tracer_set_material_image(t->tracer, m, LRG_MATERIAL_SLOT_ALBEDO, picture);
		if (glow > 0)
		{
			gboolean any;
			g_autoptr(GrlImage) shine = tile_image(t, atlas, tile, TRUE, &any);

			lrg_path_tracer_set_material_image(t->tracer, m, LRG_MATERIAL_SLOT_EMISSION, shine);
			lrg_material_set_emission_color(m, 1.0f, 1.0f, 1.0f);
			lrg_material_set_emission_strength(m, strength[MIN(glow, 3u)]);
		}
	}
	if (k != NULL && k->stuff == STUFF_WATER)
	{
		/* a sheet with nothing under it but the bottom: it mirrors the more
		 * the flatter one looks at it, and tints what is seen through it */
		lrg_material_set_base_color(m, 0.62f, 0.80f, 0.86f, 1.0f);
		lrg_material_set_metallic(m, 0.0f);
		lrg_material_set_roughness(m, 0.0f);
		lrg_material_set_transmission(m, 1.0f);
		lrg_material_set_ior(m, 1.33f);
		lrg_material_set_thin_walled(m, TRUE);
		lrg_material_set_double_sided(m, TRUE);
	}
	else if (clear)
	{
		lrg_material_set_blend_mode(m, LRG_MATERIAL_BLEND_ALPHA);
		lrg_material_set_roughness(m, 0.1f);
		lrg_material_set_double_sided(m, TRUE);
	}
	else if (holes)
	{
		lrg_material_set_blend_mode(m, LRG_MATERIAL_BLEND_CUTOUT);
		lrg_material_set_double_sided(m, TRUE);
	}
	else if (glow == 0)
		/* fields and roads are no varnish: less of the sky on them, seen flat */
		lrg_material_set_ior(m, 1.25f);
	if (k != NULL && k->stuff == STUFF_LEAF)
		lrg_material_set_translucency(m, 0.35f);
	return m;
}

/* one part of a chunk, a material slot for each picture in it; @shining: its
 * lamps, or all but them.  Lamps cast no shadow: their light comes from a
 * point inside them (add_lamps()) */
static void
build_chunk(
	CraftClientTrace *t,
	const Image      *atlas,
	GHashTable       *materials,
	LrgVoxelMeshData *data,
	const gfloat     *matrix,
	gboolean          clear,
	gboolean          shining
){
	g_autoptr(LrgMeshData) mesh = NULL;
	g_autoptr(GHashTable) slots = g_hash_table_new(g_direct_hash, g_direct_equal);
	g_autoptr(GArray) keys = g_array_new(FALSE, FALSE, sizeof(guint));
	g_autofree guint32 *part = NULL;
	g_autofree guint32 *index = NULL;
	const guint32 *every;
	const gfloat *pos;
	const gfloat *v;
	const gfloat *layers;
	const guint8 *bytes;
	gfloat *colors;
	guint white = t->tiles_x * t->tiles_y;
	guint np = 0;
	guint ni = 0;
	guint nl = 0;
	guint n = 0;
	guint i;
	guint id;

	if (data == NULL || lrg_voxel_mesh_data_is_empty(data))
		return;
	pos = lrg_voxel_mesh_data_get_positions(data, &np);
	every = lrg_voxel_mesh_data_get_indices(data, &n);
	layers = lrg_voxel_mesh_data_get_layers(data, &nl);
	if (nl != np / 3u)
		layers = NULL;
	index = g_new(guint32, MAX(n, 1u));
	for (i = 0; i + 2u < n; i += 3u)
		if ((layers != NULL && layers[every[i]] >= LRG_VOXEL_GLOW_LAYER) == shining)
		{
			memcpy(index + ni, every + i, 3u * sizeof(guint32));
			ni += 3u;
		}
	if (ni == 0)
		return;
	mesh = lrg_mesh_data_new_from_triangles(pos, np, index, ni, NULL);
	if (mesh == NULL)
		return;
	v = lrg_voxel_mesh_data_get_normals(data, &n);
	if (v != NULL && n == np)
		lrg_mesh_data_set_normals(mesh, v, n);
	v = lrg_voxel_mesh_data_get_texcoords(data, &n);
	if (v != NULL && n == np / 3u * 2u)
		lrg_mesh_data_set_uvs(mesh, v, n);

	/* 1. the corners' colours: under a picture they are only the light that
	 * fell there in the game, which is what the tracer is for.  Their alpha
	 * is the block's */
	bytes = lrg_voxel_mesh_data_get_colors(data, &n);
	colors = (bytes != NULL && n == np / 3u * 4u) ? lrg_mesh_data_edit_colors(mesh) : NULL;
	for (i = 0; colors != NULL && i < np / 3u; i++)
	{
		gboolean plain = layers == NULL || fmodf(layers[i], LRG_VOXEL_GLOW_LAYER) >= (gfloat)white;

		colors[i * 4u] = plain ? linear(bytes[i * 4u]) : 1.0f;
		colors[i * 4u + 1u] = plain ? linear(bytes[i * 4u + 1u]) : 1.0f;
		colors[i * 4u + 2u] = plain ? linear(bytes[i * 4u + 2u]) : 1.0f;
		colors[i * 4u + 3u] = (gfloat)bytes[i * 4u + 3u] / 255.0f;
	}

	/* 2. the triangles of each picture together */
	part = g_new(guint32, MAX(ni / 3u, 1u));
	for (i = 0; i < ni / 3u; i++)
	{
		gfloat layer = (layers != NULL) ? layers[index[i * 3u]] : (gfloat)white;
		guint glow = (guint)(layer / LRG_VOXEL_GLOW_LAYER);
		guint tile = (guint)(layer - (gfloat)glow * LRG_VOXEL_GLOW_LAYER + 0.5f);
		guint key = tile * 8u + glow * 2u + (clear ? 1u : 0u);
		guint slot = GPOINTER_TO_UINT(g_hash_table_lookup(slots, GUINT_TO_POINTER(key + 1u)));

		if (slot == 0)
		{
			g_array_append_val(keys, key);
			slot = keys->len;
			g_hash_table_insert(slots, GUINT_TO_POINTER(key + 1u), GUINT_TO_POINTER(slot));
		}
		part[i] = slot - 1u;
	}
	lrg_mesh_data_set_submesh(mesh, 0, "0", 0);
	for (i = 1; i < keys->len; i++)
	{
		g_autofree gchar *name = g_strdup_printf("%u", i);

		lrg_mesh_data_begin_submesh(mesh, name, i);
	}
	if (!lrg_mesh_data_assign_submeshes(mesh, part, ni / 3u))
		return;
	id = lrg_path_tracer_add_mesh(t->tracer, mesh);
	if (id == LRG_PATH_TRACER_INVALID_ID)
		return;

	/* 3. their materials, each made once */
	for (i = 0; i < keys->len; i++)
	{
		guint key = g_array_index(keys, guint, i);
		LrgMaterial *m = g_hash_table_lookup(materials, GUINT_TO_POINTER(key + 1u));

		if (m == NULL)
		{
			m = tile_material(t, atlas, key / 8u, (key / 2u) & 3u, clear);
			g_hash_table_insert(materials, GUINT_TO_POINTER(key + 1u), m);
		}
		lrg_path_tracer_set_mesh_material(t->tracer, id, i, G_OBJECT(m));
	}
	id = lrg_path_tracer_add_instance(t->tracer, id, NULL, matrix, NULL);
	if (shining && id != LRG_PATH_TRACER_INVALID_ID)
		lrg_path_tracer_set_instance_visibility(t->tracer, id, LRG_PATH_TRACER_VISIBLE_CAMERA | LRG_PATH_TRACER_VISIBLE_INDIRECT);
}

/* models and boxes */
static void
build_places(
	CraftClientTrace *t
){
	g_autoptr(GPtrArray) plain = g_ptr_array_new_with_free_func(g_object_unref);
	guint i;

	/* one material for each picture, the first for none */
	for (i = 0; i <= t->images->len; i++)
	{
		LrgMaterial *m = lrg_material_new();

		lrg_material_set_base_color(m, 1.0f, 1.0f, 1.0f, 1.0f);
		lrg_material_set_roughness(m, 0.75f);
		lrg_material_set_double_sided(m, TRUE);
		if (i > 0)
			lrg_path_tracer_set_material_image(t->tracer, m, LRG_MATERIAL_SLOT_ALBEDO, g_ptr_array_index(t->images, i - 1));
		g_ptr_array_add(plain, m);
	}
	for (i = 0; i < t->shapes->len; i++)
	{
		Shape *s = &g_array_index(t->shapes, Shape, i);

		s->id = lrg_path_tracer_add_mesh(t->tracer, s->mesh);
	}
	for (i = 0; i < t->places->len; i++)
	{
		const Place *p = &g_array_index(t->places, Place, i);
		const Shape *s = &g_array_index(t->shapes, Shape, p->shape);
		LrgMaterial *m = g_ptr_array_index(plain, (guint)(s->image + 1));
		g_autoptr(LrgMaterial) own = NULL;
		guint id;

		if (s->id == LRG_PATH_TRACER_INVALID_ID)
			continue;
		if (s->shines && p->glow[0] + p->glow[1] + p->glow[2] > 0.0f)
		{
			own = lrg_material_new();
			lrg_material_set_base_color(own, 0.0f, 0.0f, 0.0f, 1.0f);
			lrg_material_set_emission_color(own, s->color[0] * p->glow[0], s->color[1] * p->glow[1], s->color[2] * p->glow[2]);
			lrg_material_set_emission_strength(own, 1.0f + 2.0f * p->glow[3]);
			lrg_material_set_double_sided(own, TRUE);
			m = own;
		}
		id = lrg_path_tracer_add_instance(t->tracer, s->id, G_OBJECT(m), p->matrix, NULL);
		if (id != LRG_PATH_TRACER_INVALID_ID)
		{
			lrg_path_tracer_set_instance_color(t->tracer, id, p->color[0], p->color[1], p->color[2]);
			/* a street lamp does not stand in its own light */
			if (p->glow[3] > 0.0f)
				lrg_path_tracer_set_instance_visibility(t->tracer, id, LRG_PATH_TRACER_VISIBLE_CAMERA | LRG_PATH_TRACER_VISIBLE_INDIRECT);
		}
	}
}

/* the tracer says how far it is, on the thread it is run on */
static void
on_progress(
	LrgPathTracer *tracer,
	gdouble        fraction,
	guint          samples,
	gpointer       data
){
	CraftClientTrace *t = data;

	(void)tracer;
	(void)samples;
	g_atomic_int_set(&t->progress, (gint)CLAMP(fraction * 1000.0, 0.0, 1000.0));
}

/* light to pixels: the glow and the film curve of the game's own picture */
static gboolean
develop(
	CraftClientTrace *t
){
	LrgHdrCanvas *canvas = lrg_path_tracer_get_canvas(t->tracer, LRG_PATH_TRACER_OUTPUT_COLOR);
	gsize n = (gsize)t->width * (gsize)t->height;
	const gfloat *light;
	g_autofree gfloat *px = NULL;
	gsize got = 0;
	gsize i;
	guint k;

	light = (canvas != NULL) ? lrg_hdr_canvas_get_data(canvas, &got) : NULL;
	if (light == NULL || got < n * 4u)
	{
		g_set_error_literal(&t->error, G_IO_ERROR, G_IO_ERROR_FAILED, "nothing was rendered");
		return FALSE;
	}
	/* the chain works on what a screen shows, with more than white in it */
	px = g_new(gfloat, n * 4u);
	for (i = 0; i < n; i++)
	{
		for (k = 0; k < 3; k++)
			px[i * 4u + k] = powf(MAX(light[i * 4u + k], 0.0f), 1.0f / 2.2f);
		px[i * 4u + 3u] = 1.0f;
	}
	if (!lrg_post_processor_apply_to_buffer(t->chain, px, (guint)t->width, (guint)t->height, 0.0f, &t->error))
		return FALSE;
	t->pixels = malloc(n * 4u);
	if (t->pixels == NULL)
	{
		g_set_error_literal(&t->error, G_IO_ERROR, G_IO_ERROR_NO_SPACE, "not enough memory");
		return FALSE;
	}
	for (i = 0; i < n * 4u; i++)
		t->pixels[i] = (guint8)(CLAMP(px[i], 0.0f, 1.0f) * 255.0f + 0.5f);
	return TRUE;
}

static gpointer
trace_thread(
	gpointer data
){
	CraftClientTrace *t = data;
	LrgPathTracerSettings *settings = lrg_path_tracer_get_settings(t->tracer);
	g_autoptr(GHashTable) materials = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_object_unref);
	Image atlas;
	guint i;
	guint k;

#ifdef __linux__
	/* behind the game; the threads this one starts take it over */
	(void)setpriority(PRIO_PROCESS, 0, 10);
#endif
	/* 1. the scene */
	memset(&atlas, 0, sizeof atlas);
	if (t->atlas != NULL)
	{
		atlas = LoadImage(t->atlas);
		if (atlas.data != NULL)
			ImageFormat(&atlas, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
	}
	for (i = 0; i < t->chunks->len && !g_cancellable_is_cancelled(t->cancel); i++)
	{
		Chunk *c = &g_array_index(t->chunks, Chunk, i);

		for (k = 0; k < 4; k++)
			build_chunk(t, &atlas, materials, c->part[k & 1], c->matrix, (k & 1) != 0, k >= 2);
		/* the tracer has a copy: not both at once */
		chunk_clear(c);
	}
	UnloadImage(atlas);
	build_places(t);
	for (i = 0; i < t->lights->len; i++)
	{
		const LrgLight3DDesc *d = &g_array_index(t->lights, LrgLight3DDesc, i);

		/* a lamp is as large as its block: soft shadows */
		lrg_path_tracer_add_light(t->tracer, d, (d->kind == LRG_LIGHT3D_POINT) ? 0.3f : -1.0f);
	}
	if (t->sky != NULL)
	{
		lrg_path_tracer_set_environment(t->tracer, t->sky);
		lrg_path_tracer_set_atmosphere(t->tracer, t->sky);
	}
	lrg_path_tracer_set_camera(t->tracer, t->camera, NULL);
	lrg_path_tracer_set_lens(t->tracer, 0.024f, t->aperture / CRAFT_PHOTO_BLUR, t->focus, 7, 0.0f);
	lrg_path_tracer_settings_set_size(settings, (guint)t->width, (guint)t->height);
	g_object_set(settings, "samples", t->samples, "time-limit", (gfloat)t->seconds, "threads", t->threads, "max-bounces", 5u,
	             "denoise", TRUE, "denoiser", LRG_PATH_TRACER_DENOISER_FINE, "sun-angle", 0.5f, NULL);

	/* 2. the light, 3. the picture */
	g_signal_connect(t->tracer, "progress", G_CALLBACK(on_progress), t);
	if (lrg_path_tracer_render(t->tracer, t->cancel, &t->error))
		develop(t);
	g_atomic_int_set(&t->done, 1);
	return NULL;
}

/* ── the main thread again ───────────────────────────────────────────── */

/**
 * craft_client_trace_collect: (skip)
 * @self: a client in photo mode that has just drawn its frame
 *
 * Takes down what the drawing did not, and starts the thread; does nothing
 * unless this is the frame that is to be traced.
 */
void
craft_client_trace_collect(
	CraftClient *self
){
	CraftClientTrace *t = self->trace;
	CraftClientPhoto *p = self->photo;
	guint64 pixels;
	guint64 most;
	gfloat up[3];
	gfloat fov;
	gdouble eye[3];
	gdouble dir[3];
	LrgPostEffect *effect;

	if (t == NULL || !t->recording)
		return;
	t->recording = FALSE;
	craft_client_models_foreach(self, add_block_model, t);
	craft_client_rv_foreach(self, add_room, t);
	add_chunks(self);
	add_lamps(self);
	know_tiles(self);

	/* the size that was chosen, or what there is memory for */
	craft_client_photo_aspect(self, &t->width, &t->height);
	pixels = (guint64)t->width * (guint64)t->height;
	most = (guint64)craft_config_get_int(self->config, "client.photo.trace_memory") * 1024u * 1024u / 2u / PIXEL_BYTES;
	if (pixels > most)
	{
		gdouble k = sqrt((gdouble)most / (gdouble)pixels);

		t->width = MAX((gint)(t->width * k), 16);
		t->height = MAX((gint)(t->height * k), 16);
	}
	craft_client_eye(self, eye, dir);
	craft_client_photo_lens(self, up, &fov, NULL);
	t->camera = lrg_camera3d_new();
	lrg_camera3d_set_position_xyz(t->camera, (gfloat)(eye[0] - self->origin[0]), (gfloat)(eye[1] - self->origin[1]),
	                              (gfloat)(eye[2] - self->origin[2]));
	lrg_camera3d_set_target_xyz(t->camera, (gfloat)(eye[0] - self->origin[0] + dir[0]), (gfloat)(eye[1] - self->origin[1] + dir[1]),
	                            (gfloat)(eye[2] - self->origin[2] + dir[2]));
	lrg_camera3d_set_up_xyz(t->camera, up[0], up[1], up[2]);
	lrg_camera3d_set_fovy(t->camera, fov);
	t->aperture = p->aperture;
	t->focus = (gfloat)p->focus;
	t->look = craft_client_photo_copy_look(p->look, TRUE);

	/* the tracer has the light right: no exposure that follows the eye */
	t->chain = craft_client_picture_new_chain(self);
	effect = lrg_post_processor_get_effect(t->chain, "auto-exposure");
	if (effect != NULL)
		lrg_post_processor_remove_effect(t->chain, effect);
	t->tracer = lrg_path_tracer_new();
	t->thread = g_thread_try_new("photo-trace", trace_thread, t, &t->error);
	if (t->thread == NULL)
		g_atomic_int_set(&t->done, 1);
}

/**
 * craft_client_trace_poll: (skip)
 * @self: a client
 *
 * Has the traced picture written once it is there.
 */
void
craft_client_trace_poll(
	CraftClient *self
){
	CraftClientTrace *t = self->trace;

	if (t == NULL)
		return;
	/* called off before a frame collected anything */
	if (t->thread == NULL && !g_atomic_int_get(&t->done))
	{
		if (self->photo == NULL || g_cancellable_is_cancelled(t->cancel))
			craft_client_trace_finish(self);
		return;
	}
	if (!g_atomic_int_get(&t->done))
		return;
	self->trace = NULL;
	if (t->pixels != NULL && !g_cancellable_is_cancelled(t->cancel))
	{
		g_message("photo: traced %d x %d with %u paths a pixel, %" G_GUINT64_FORMAT " triangles, in %.1f s", t->width, t->height,
		          lrg_path_tracer_get_samples(t->tracer), t->triangles, (g_get_monotonic_time() - t->began) / 1e6);
		craft_client_photo_write(self, g_steal_pointer(&t->pixels), t->width, t->height, FALSE, g_steal_pointer(&t->look), t->file);
	}
	else if (!g_cancellable_is_cancelled(t->cancel))
	{
		g_autofree gchar *text = g_strdup_printf("No ray traced picture: %s", t->error != NULL ? t->error->message : "it failed");

		g_message("photo: %s", text);
		craft_client_photo_say(self, text);
	}
	trace_free(t);
}
