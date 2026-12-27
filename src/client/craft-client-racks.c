/* craft-client-racks.c - racks as they look: frames, servers, lights, and their window (0.83)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A rack's blocks are invisible; what stands there is drawn from one mesh
 * per rack, built again only when what is in it changes: the frame, and
 * every server at its true height with its own front (data/textures/
 * racks.png, drawn by tools/craft-rack-textures.py in the order of
 * data/compute.yaml).  So a hall of full racks is one draw a rack.  The
 * lights are a second mesh drawn without shading, over the first, so they
 * glow in the dark; their colour says how a server is doing.
 *
 * Which racks there are comes from the machine tracker (their blocks), so
 * an empty frame shows at once; the RACK packets say what is in them.
 *
 * Pointing at a rack with gear in hand shows a ghost where it would go, by
 * the server's own rules (craft_compute_rack_find()).
 */
#include "librecraft-client.h"
#include "craft-client-private.h"

#include <math.h>
#include <string.h>
#include <raylib.h>
#include <rlgl.h>

#define DRAW_RANGE    (80.0)    /* blocks */
#define GLOW_RANGE    (48.0)
#define SHEET_W       (512.0f)
#define SHEET_H       (1024.0f)
#define SHEET_UNIT    (16.0f)   /* pixels a height unit */
#define SHEET_PARTS   (896.0f)  /* where the frame's own surfaces begin */
#define MAX_QUADS     (1600)
#define UH            ((gfloat)CRAFT_RACK_UNIT_HEIGHT)
#define NO_UNIT       (0xffu)

/* the four surfaces of the frame, 128 pixels wide each */
enum
{
	SURFACE_FRAME,
	SURFACE_SIDE,
	SURFACE_MESH,
	SURFACE_PIPE
};

typedef struct
{
	gboolean  built;
	guint16   block;
	guint     flags;
	guint16   item[CRAFT_RACK_MAX_UNITS];
	guint8    state[CRAFT_RACK_MAX_UNITS];
	Mesh      body;
	Mesh      glow;
	gboolean  has_glow;
	Mesh      door;          /* (0.93) from its hinge to -X */
	gboolean  has_door;
	gfloat    hinge[2];      /* X and Z of that in the rack */
	gfloat    open;          /* 0 shut to 1 wide open */
	gboolean  opening;
} Seen;

struct _CraftClientRacks
{
	GHashTable *seen;          /* block key → Seen (owned) */
	Texture2D   sheet;
	Texture2D   lights;        /* the same, without smaller copies: a far lamp stays a bright point */
	gboolean    has_sheet;
	Material    material;
	gboolean    has_material;
	guint       selected;      /* the unit whose server the window shows, NO_UNIT: none */
	gboolean    naming;
	GString    *name;
};

/* one key per block (as the machine tracker's) */
static gint64
rack_key(
	gint x,
	gint y,
	gint z
){
	return (gint64)((((guint64)(x + (1 << 25)) & 0x3ffffffu) << 38) | (((guint64)(y + (1 << 11)) & 0xfffu) << 26) |
	                ((guint64)(z + (1 << 25)) & 0x3ffffffu));
}

static void
unbuild(
	Seen *r
){
	if (!r->built)
		return;
	UnloadMesh(r->body);
	if (r->has_glow)
		UnloadMesh(r->glow);
	if (r->has_door)
		UnloadMesh(r->door);
	r->built = r->has_glow = r->has_door = FALSE;
}

static void
seen_free(
	gpointer data
){
	Seen *r = data;

	unbuild(r);
	g_free(r);
}

static struct _CraftClientRacks *
racks_of(
	CraftClient *self
){
	if (self->racks == NULL)
	{
		self->racks = g_new0(struct _CraftClientRacks, 1);
		self->racks->seen = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, seen_free);
		self->racks->selected = NO_UNIT;
		self->racks->name = g_string_new(NULL);
	}
	return self->racks;
}

/**
 * craft_client_racks_spec:
 * @self: a client
 * @id: a block id
 *
 * Returns: (transfer none) (nullable): the rack @id is the lowest cell of;
 *   %NULL for anything without height units, too (a workstation)
 */
const CraftRackSpec *
craft_client_racks_spec(
	CraftClient *self,
	guint16      id
){
	const CraftRackSpec *spec = (self->compute_table != NULL && id != LRG_VOXEL_AIR)
	                            ? craft_compute_table_get_rack(self->compute_table, id) : NULL;

	return (spec != NULL && spec->units > 0) ? spec : NULL;
}

/**
 * craft_client_racks_hide_blocks:
 * @self: a client, its window open and its registries loaded
 *
 * Loads the racks' picture and makes their blocks invisible, all their
 * cells.  Without the picture they stay the boxes they are.
 */
void
craft_client_racks_hide_blocks(
	CraftClient *self
){
	struct _CraftClientRacks *racks = racks_of(self);
	g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "textures", "racks.png", NULL);
	guint i;

	if (self->compute_table == NULL || !g_file_test(path, G_FILE_TEST_IS_REGULAR))
		return;
	if (!racks->has_sheet)
	{
		racks->sheet = LoadTexture(path);
		if (racks->sheet.id == 0)
			return;
		GenTextureMipmaps(&racks->sheet);
		SetTextureFilter(racks->sheet, TEXTURE_FILTER_POINT);
		/* far servers would shimmer: smaller pictures there, pixels near */
		rlTextureParameters(racks->sheet.id, RL_TEXTURE_MIN_FILTER, RL_TEXTURE_FILTER_NEAREST_MIP_LINEAR);
		racks->lights = LoadTexture(path);
		SetTextureFilter(racks->lights, TEXTURE_FILTER_POINT);
		racks->has_sheet = TRUE;
	}
	if (!racks->has_material)
	{
		racks->material = LoadMaterialDefault();
		SetMaterialTexture(&racks->material, MATERIAL_MAP_DIFFUSE, racks->sheet);
		racks->has_material = TRUE;
	}
	for (i = 1; i < lrg_voxel_block_registry_get_count(self->registry); i++)
	{
		guint16 whole = craft_parts_whole(self->parts, (guint16)i);

		if (craft_client_racks_spec(self, whole) != NULL)
			lrg_voxel_block_registry_set_render_mode(self->registry, (guint16)i, LRG_VOXEL_RENDER_INVISIBLE);
	}
}

/**
 * craft_client_racks_packet:
 * @self: a client
 * @body: a RACK packet's body
 *
 * What is in a rack near the player.
 */
void
craft_client_racks_packet(
	CraftClient *self,
	GVariant    *body
){
	struct _CraftClientRacks *racks = racks_of(self);
	g_autoptr(GVariantIter) it = NULL;
	Seen now;
	Seen *r;
	gint x;
	gint y;
	gint z;
	gint64 key;
	guint8 flags;
	guint8 unit;
	guint16 item;
	guint8 state;

	memset(&now, 0, sizeof(now));
	g_variant_get(body, "(iiiya(yqy))", &x, &y, &z, &flags, &it);
	while (g_variant_iter_next(it, "(yqy)", &unit, &item, &state))
		if (unit < CRAFT_RACK_MAX_UNITS)
		{
			now.item[unit] = item;
			now.state[unit] = state;
		}
	key = rack_key(x, y, z);
	r = g_hash_table_lookup(racks->seen, &key);
	/* Fix: CWE-770 - a server cannot make us remember racks without end */
	if (r == NULL)
	{
		if (g_hash_table_size(racks->seen) >= 20000)
			return;
		r = g_new0(Seen, 1);
		g_hash_table_insert(racks->seen, g_memdup2(&key, sizeof(key)), r);
	}
	r->flags = flags;
	if (memcmp(r->item, now.item, sizeof(now.item)) == 0 && memcmp(r->state, now.state, sizeof(now.state)) == 0)
		return;
	memcpy(r->item, now.item, sizeof(now.item));
	memcpy(r->state, now.state, sizeof(now.state));
	unbuild(r);
}

/* ── the mesh ────────────────────────────────────────────────────────── */

typedef struct
{
	gfloat *pos;
	gfloat *uv;
	gfloat *normal;
	guint8 *color;
	guint   quads;
} Build;

static void
build_begin(
	Build *b
){
	b->pos = MemAlloc(MAX_QUADS * 6 * 3 * sizeof(gfloat));
	b->uv = MemAlloc(MAX_QUADS * 6 * 2 * sizeof(gfloat));
	b->normal = MemAlloc(MAX_QUADS * 6 * 3 * sizeof(gfloat));
	b->color = MemAlloc(MAX_QUADS * 6 * 4);
	b->quads = 0;
}

static gboolean
build_end(
	Build *b,
	Mesh  *mesh
){
	memset(mesh, 0, sizeof(*mesh));
	mesh->vertexCount = (gint)(b->quads * 6);
	mesh->triangleCount = (gint)(b->quads * 2);
	mesh->vertices = b->pos;
	mesh->texcoords = b->uv;
	mesh->normals = b->normal;
	mesh->colors = b->color;
	if (b->quads == 0)
	{
		UnloadMesh(*mesh);
		return FALSE;
	}
	UploadMesh(mesh, FALSE);
	return TRUE;
}

/* one side of a box: corners in the order lower left, lower right, upper right, upper left as seen from outside */
static void
quad(
	Build        *b,
	const gfloat  c[4][3],
	const gfloat *n,
	gfloat        u0,
	gfloat        v0,
	gfloat        u1,
	gfloat        v1,
	Color         color
){
	static const gint order[6] = { 0, 1, 2, 0, 2, 3 };
	const gfloat uv[4][2] = { { u0, v1 }, { u1, v1 }, { u1, v0 }, { u0, v0 } };
	guint i;

	if (b->quads >= MAX_QUADS)
		return;
	for (i = 0; i < 6; i++)
	{
		guint at = b->quads * 6 + i;

		memcpy(b->pos + at * 3, c[order[i]], 3 * sizeof(gfloat));
		memcpy(b->normal + at * 3, n, 3 * sizeof(gfloat));
		b->uv[at * 2] = uv[order[i]][0] / SHEET_W;
		b->uv[at * 2 + 1] = uv[order[i]][1] / SHEET_H;
		b->color[at * 4] = color.r;
		b->color[at * 4 + 1] = color.g;
		b->color[at * 4 + 2] = color.b;
		b->color[at * 4 + 3] = color.a;
	}
	b->quads++;
}

/* the front (-Z) of a box, with a rectangle of the sheet; seen from the front its left is +X */
static void
front(
	Build  *b,
	gfloat  x0,
	gfloat  y0,
	gfloat  x1,
	gfloat  y1,
	gfloat  z,
	gfloat  u0,
	gfloat  v0,
	gfloat  u1,
	gfloat  v1,
	Color   color
){
	const gfloat c[4][3] = { { x1, y0, z }, { x0, y0, z }, { x0, y1, z }, { x1, y1, z } };
	static const gfloat n[3] = { 0.0f, 0.0f, -1.0f };

	quad(b, c, n, u0, v0, u1, v1, color);
}

/* a box covered with one of the frame's surfaces, @lit how bright; @no_front leaves its front to the caller */
static void
box(
	Build    *b,
	gfloat    x0,
	gfloat    y0,
	gfloat    z0,
	gfloat    x1,
	gfloat    y1,
	gfloat    z1,
	guint     surface,
	guint8    lit,
	gboolean  no_front
){
	/* 100 pixels a block, so that a side panel is one picture */
	const gfloat s = 124.0f;
	const gfloat u = surface * 128.0f + 2.0f;
	const gfloat v = SHEET_PARTS + 2.0f;
	const Color col = { lit, lit, lit, 255 };
	const gfloat w = MIN((x1 - x0) * s, 124.0f);
	const gfloat h = MIN((y1 - y0) * s, 124.0f);
	const gfloat d = MIN((z1 - z0) * s, 124.0f);
	const gfloat cl[4][3] = { { x0, y0, z0 }, { x0, y0, z1 }, { x0, y1, z1 }, { x0, y1, z0 } };
	const gfloat cr[4][3] = { { x1, y0, z1 }, { x1, y0, z0 }, { x1, y1, z0 }, { x1, y1, z1 } };
	const gfloat cb[4][3] = { { x0, y0, z1 }, { x1, y0, z1 }, { x1, y1, z1 }, { x0, y1, z1 } };
	const gfloat ct[4][3] = { { x0, y1, z1 }, { x1, y1, z1 }, { x1, y1, z0 }, { x0, y1, z0 } };
	const gfloat cd[4][3] = { { x0, y0, z0 }, { x1, y0, z0 }, { x1, y0, z1 }, { x0, y0, z1 } };
	static const gfloat nl[3] = { -1.0f, 0.0f, 0.0f };
	static const gfloat nr[3] = { 1.0f, 0.0f, 0.0f };
	static const gfloat nb[3] = { 0.0f, 0.0f, 1.0f };
	static const gfloat nt[3] = { 0.0f, 1.0f, 0.0f };
	static const gfloat nd[3] = { 0.0f, -1.0f, 0.0f };

	quad(b, cl, nl, u, v, u + d, v + h, col);
	quad(b, cr, nr, u, v, u + d, v + h, col);
	quad(b, cb, nb, u, v, u + w, v + h, col);
	quad(b, ct, nt, u, v, u + w, v + d, col);
	quad(b, cd, nd, u, v, u + w, v + d, col);
	if (!no_front)
		front(b, x0, y0, x1, y1, z0, u, v, u + w, v + h, col);
}

/* where a kind of gear's picture begins, in units from the top of the sheet */
static gint
sheet_row(
	CraftComputeTable *table,
	guint16            item
){
	guint row = 0;
	guint i;

	for (i = 0; i < craft_compute_table_get_n_gear(table); i++)
	{
		const CraftGearSpec *g = craft_compute_table_get_gear_at(table, i);

		if (g->item == item)
			return ((row + g->units) * SHEET_UNIT <= SHEET_PARTS) ? (gint)row : -1;
		row += g->units;
	}
	return -1;
}

/* the frame: a foot, a roof, posts, and walls unless it is an open one */
static void
build_frame(
	Build               *b,
	const CraftRackSpec *spec,
	gfloat               z0
){
	const gfloat y0 = (gfloat)spec->base;
	const gfloat y1 = y0 + (gfloat)spec->units * UH;
	const gfloat w = 0.47f;
	const gfloat back = 0.48f;
	const gfloat foot = (spec->base > 0.15) ? y0 - 0.05f : 0.0f;    /* a cabinet hangs */
	const gfloat post = 0.045f;
	gint side;

	box(b, -w, foot, z0, w, y0 - 0.004f, back, SURFACE_FRAME, 220, FALSE);
	box(b, -w, y1 + 0.004f, z0, w, y1 + 0.055f, back, SURFACE_SIDE, 255, FALSE);
	for (side = -1; side <= 1; side += 2)
	{
		gfloat a = side < 0 ? -w : w - post;

		box(b, a, y0 - 0.004f, z0, a + post, y1 + 0.004f, z0 + post, SURFACE_FRAME, 255, FALSE);
		box(b, a, y0 - 0.004f, back - post, a + post, y1 + 0.004f, back, SURFACE_FRAME, 200, FALSE);
		if (!spec->open)
			box(b, side < 0 ? -w + 0.006f : w - 0.018f, y0, z0 + post, side < 0 ? -w + 0.018f : w - 0.006f, y1, back - post, SURFACE_SIDE, 235, TRUE);
		/* copper manifolds down the front of a liquid cooled one, and pipes at its back */
		if (spec->liquid)
		{
			gfloat p = side < 0 ? -w + 0.008f : w - 0.036f;

			box(b, p, y0, z0 - 0.022f, p + 0.028f, y1, z0, SURFACE_PIPE, 255, FALSE);
			box(b, side * 0.22f - 0.04f, 0.0f, back, side * 0.22f + 0.04f, y1, back + 0.02f, SURFACE_PIPE, 230, FALSE);
		}
	}
	if (!spec->open)
		box(b, -w + post, y0, back - 0.02f, w - post, y1, back - 0.008f, SURFACE_SIDE, 200, FALSE);
}

/* a door of bars in a frame, so that the lights are seen through it; drawn
 * from its hinge at the origin to -X */
static gboolean
build_door(
	Build               *b,
	const CraftRackSpec *spec
){
	const gfloat y0 = (gfloat)spec->base + 0.004f;
	const gfloat y1 = (gfloat)spec->base + (gfloat)spec->units * UH - 0.004f;
	const gfloat w = 0.93f;
	const gfloat t = 0.014f;
	gfloat y;
	gint i;

	if (spec->open)
		return FALSE;
	box(b, -0.03f, y0, -t, 0.0f, y1, 0.0f, SURFACE_FRAME, 235, FALSE);
	box(b, -w, y0, -t, -w + 0.03f, y1, 0.0f, SURFACE_FRAME, 235, FALSE);
	box(b, -w + 0.03f, y0, -t, -0.03f, y0 + 0.03f, 0.0f, SURFACE_FRAME, 225, FALSE);
	box(b, -w + 0.03f, y1 - 0.03f, -t, -0.03f, y1, 0.0f, SURFACE_FRAME, 225, FALSE);
	for (i = 1; i < 6; i++)
		box(b, -w * i / 6.0f - 0.003f, y0 + 0.03f, -t * 0.7f, -w * i / 6.0f + 0.003f, y1 - 0.03f, -t * 0.3f, SURFACE_SIDE, 210, FALSE);
	for (y = y0 + 0.44f; y < y1 - 0.2f; y += 0.44f)
		box(b, -w + 0.03f, y, -t, -0.03f, y + 0.012f, 0.0f, SURFACE_FRAME, 215, FALSE);
	/* the handle, on the far side from the hinge */
	box(b, -w + 0.006f, (y0 + y1) * 0.5f - 0.06f, -t - 0.016f, -w + 0.02f, (y0 + y1) * 0.5f + 0.06f, -t, SURFACE_SIDE, 255, FALSE);
	return TRUE;
}

static void
build(
	CraftClient         *self,
	Seen                *r,
	const CraftRackSpec *spec
){
	const gfloat z0 = -0.48f + (gfloat)spec->front;
	Build b;
	Build g;
	guint i;

	build_begin(&b);
	build_begin(&g);
	build_frame(&b, spec, z0);
	for (i = 0; i < spec->units; i++)
	{
		const CraftGearSpec *gear = craft_compute_table_get_gear(self->compute_table, r->item[i]);
		gint row = (gear != NULL) ? sheet_row(self->compute_table, gear->item) : -1;
		gfloat y0;
		gfloat y1;
		gfloat v0;
		gfloat v1;
		gfloat z = z0 + 0.006f;
		const Color white = { 255, 255, 255, 255 };

		if (row < 0 || i + gear->units > spec->units)
			continue;
		y0 = (gfloat)spec->base + (gfloat)i * UH + 0.0002f;
		y1 = y0 + (gfloat)gear->units * UH - 0.0004f;
		v0 = (gfloat)row * SHEET_UNIT;
		v1 = v0 + (gfloat)gear->units * SHEET_UNIT;
		/* a panel is only a panel; a server reaches to the back */
		box(&b, -0.42f, y0, z, 0.42f, y1, gear->kind == CRAFT_RACK_KIND_BLANK ? z + 0.012f : 0.42f, SURFACE_FRAME, 150, TRUE);
		front(&b, -0.42f, y0, 0.42f, y1, z, 0.0f, v0, 256.0f, v1, white);
		if (r->state[i] != CRAFT_SERVER_STATE_OFF || gear->kind == CRAFT_RACK_KIND_POWER || gear->kind == CRAFT_RACK_KIND_BATTERY)
		{
			/* green as they are, dimmer when idle, red when it cannot run */
			Color c = (r->state[i] == CRAFT_SERVER_STATE_IDLE) ? (Color){ 150, 150, 150, 255 } : white;

			if (r->state[i] == CRAFT_SERVER_STATE_TROUBLE)
			{
				/* the red lamp of the power strip's switch, at its right */
				gint strip = 0;
				guint k;

				for (k = 0; k < craft_compute_table_get_n_gear(self->compute_table); k++)
				{
					const CraftGearSpec *s = craft_compute_table_get_gear_at(self->compute_table, k);

					if (s->kind == CRAFT_RACK_KIND_POWER)
						strip = sheet_row(self->compute_table, s->item);
				}
				front(&g, -0.405f, (y0 + y1) * 0.5f - 0.009f, -0.375f, (y0 + y1) * 0.5f + 0.009f, z - 0.004f,
				      256.0f + 220.0f, strip * SHEET_UNIT + 7.0f, 256.0f + 224.0f, strip * SHEET_UNIT + 9.0f, white);
			}
			else
				front(&g, -0.42f, y0, 0.42f, y1, z - 0.003f, 256.0f, v0, 512.0f, v1, c);
		}
	}
	build_end(&b, &r->body);
	r->has_glow = build_end(&g, &r->glow);
	{
		Build d;

		build_begin(&d);
		(void)build_door(&d, spec);
		r->has_door = build_end(&d, &r->door);
		r->hinge[0] = 0.465f;
		r->hinge[1] = z0 - (spec->liquid ? 0.026f : 0.004f);
	}
	r->built = TRUE;
}

/* a turn about Y, then a move, as raylib's matrix (raymath is not gnu89) */
static Matrix
placed(
	gfloat x,
	gfloat y,
	gfloat z,
	gint   facing
){
	/* facing 0 looks to -Z, then clockwise from above */
	static const gfloat cs[4] = { 1.0f, 0.0f, -1.0f, 0.0f };
	static const gfloat sn[4] = { 0.0f, -1.0f, 0.0f, 1.0f };
	Matrix m;

	memset(&m, 0, sizeof(m));
	m.m0 = cs[facing & 3];
	m.m8 = sn[facing & 3];
	m.m2 = -sn[facing & 3];
	m.m10 = cs[facing & 3];
	m.m5 = 1.0f;
	m.m15 = 1.0f;
	m.m12 = x;
	m.m13 = y;
	m.m14 = z;
	return m;
}

/* where a rack's door is: @at with the door's turn about its hinge before it */
static Matrix
swung(
	const Matrix *at,
	const Seen   *r
){
	const gfloat a = -1.95f * r->open * r->open * (3.0f - 2.0f * r->open);
	const gfloat ca = cosf(a);
	const gfloat sa = sinf(a);
	Matrix m = *at;

	m.m0 = at->m0 * ca - at->m8 * sa;
	m.m10 = m.m0;
	m.m8 = at->m8 * ca + at->m0 * sa;
	m.m2 = -m.m8;
	m.m12 = at->m12 + at->m0 * r->hinge[0] + at->m8 * r->hinge[1];
	m.m14 = at->m14 + at->m2 * r->hinge[0] + at->m10 * r->hinge[1];
	return m;
}

/* doors swing for whoever points at the rack with something for it (or to
 * take something out), and for a window that is open, anybody's */
static void
swing_doors(
	CraftClient *self
){
	const CraftItemDef *held = craft_client_held(self);
	gboolean wants = (held != NULL && self->compute_table != NULL && craft_compute_table_get_gear(self->compute_table, held->id) != NULL) ||
	                 craft_client_key_down(self, CRAFT_KEY_SNEAK);
	gfloat step = GetFrameTime() * 3.2f;
	gint base[3] = { 0, 0, 0 };
	gint unit = -1;
	gint64 aimed = 0;
	gboolean has = wants && self->photo == NULL && craft_client_racks_aim(self, base, &unit) != NULL;
	GHashTableIter iter;
	gpointer k;
	gpointer v;

	if (has)
		aimed = rack_key(base[0], base[1], base[2]);
	g_hash_table_iter_init(&iter, self->racks->seen);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		Seen *r = v;
		gboolean open = (r->flags & 16u) != 0 || (has && *(gint64 *)k == aimed);

		if (!r->has_door)
			continue;
		if (open != r->opening)
		{
			gint64 key = *(gint64 *)k;
			gdouble at[3];

			at[0] = (gdouble)(gint)((guint64)key >> 38 & 0x3ffffffu) - (1 << 25) + 0.5;
			at[1] = (gdouble)(gint)((guint64)key >> 26 & 0xfffu) - (1 << 11) + 0.8;
			at[2] = (gdouble)(gint)((guint64)key & 0x3ffffffu) - (1 << 25) + 0.5;
			craft_client_audio_play_named(self, open ? "rack_open" : "rack_close", at, 1.0);
			r->opening = open;
		}
		r->open = open ? MIN(r->open + step, 1.0f) : MAX(r->open - step, 0.0f);
	}
}

/**
 * craft_client_racks_busy:
 * @self: a client
 * @range: blocks
 * @where: (out) (array fixed-size=3): the nearest of them
 *
 * Returns: how many racks that run are that near the player
 */
guint
craft_client_racks_busy(
	CraftClient *self,
	gdouble      range,
	gdouble     *where
){
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	gdouble best = range * range;
	guint n = 0;
	guint i;

	if (self->racks == NULL)
		return 0;
	g_hash_table_iter_init(&iter, self->racks->seen);
	while (g_hash_table_iter_next(&iter, &k, &v))
	{
		const Seen *r = v;
		gint64 key = *(gint64 *)k;
		gdouble at[3];
		gdouble d;

		for (i = 0; i < CRAFT_RACK_MAX_UNITS && r->state[i] != CRAFT_SERVER_STATE_IDLE && r->state[i] != CRAFT_SERVER_STATE_BUSY; i++)
			;
		if (i == CRAFT_RACK_MAX_UNITS)
			continue;
		at[0] = (gdouble)(gint)((guint64)key >> 38 & 0x3ffffffu) - (1 << 25) + 0.5;
		at[1] = (gdouble)(gint)((guint64)key >> 26 & 0xfffu) - (1 << 11) + 0.8;
		at[2] = (gdouble)(gint)((guint64)key & 0x3ffffffu) - (1 << 25) + 0.5;
		d = (at[0] - self->pos[0]) * (at[0] - self->pos[0]) + (at[1] - self->pos[1]) * (at[1] - self->pos[1]) + (at[2] - self->pos[2]) * (at[2] - self->pos[2]);
		if (d >= range * range)
			continue;
		n++;
		if (d < best)
		{
			best = d;
			memcpy(where, at, sizeof(at));
		}
	}
	return n;
}

/**
 * craft_client_racks_draw:
 * @self: a client, drawing the world or its shadows
 *
 * Draws the racks near the camera.
 */
void
craft_client_racks_draw(
	CraftClient *self
){
	static const gint front_of[4][2] = { { 0, -1 }, { 1, 0 }, { 0, 1 }, { -1, 0 } };
	struct _CraftClientRacks *racks = self->racks;
	g_autoptr(GArray) glows = NULL;
	GHashTableIter iter;
	gpointer v;
	gdouble eye[3];
	gdouble dir[3];
	gdouble round[3];
	gdouble lit = craft_client_cutscene_lights(self, round);   /* (0.89) */
	guint i;
	typedef struct { Seen *r; Matrix m; gfloat far; gint x; gint z; } Glow;

	if (racks == NULL || !racks->has_material || self->machines == NULL)
		return;
	craft_client_eye(self, eye, dir);
	if (!self->shadow_pass)
		swing_doors(self);
	glows = g_array_new(FALSE, FALSE, sizeof(Glow));
	if (self->model_shader != NULL)
		racks->material.shader = *self->model_shader;
	else
	{
		racks->material.shader.id = rlGetShaderIdDefault();
		racks->material.shader.locs = rlGetShaderLocsDefault();
	}
	g_hash_table_iter_init(&iter, self->machines);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const CraftClientMachine *m = v;
		const CraftRackSpec *spec = craft_client_racks_spec(self, m->id);
		gdouble dx = m->x + 0.5 - eye[0];
		gdouble dz = m->z + 0.5 - eye[2];
		gint64 key;
		gint facing;
		Seen *r;
		Matrix at;
		guint8 l;

		if (spec == NULL || dx * dx + dz * dz > DRAW_RANGE * DRAW_RANGE)
			continue;
		key = rack_key(m->x, m->y, m->z);
		r = g_hash_table_lookup(racks->seen, &key);
		if (r == NULL)
		{
			r = g_new0(Seen, 1);
			g_hash_table_insert(racks->seen, g_memdup2(&key, sizeof(key)), r);
		}
		/* another rack where one stood */
		if (r->built && r->block != m->id)
			unbuild(r);
		if (!r->built)
		{
			r->block = m->id;
			build(self, r, spec);
		}
		facing = lrg_voxel_block_registry_facing_of(self->registry, m->id, m->state) & 3;
		at = placed((gfloat)(m->x + 0.5 - self->origin[0]), (gfloat)(m->y - self->origin[1]), (gfloat)(m->z + 0.5 - self->origin[2]), facing);
		/* as bright as the air before it: its own cells are solid */
		l = (guint8)(255.0f * craft_client_light_at(self, m->x + 0.5 + front_of[facing][0], m->y + 0.9, m->z + 0.5 + front_of[facing][1],
		                                            self->model_shader == NULL));
		racks->material.maps[MATERIAL_MAP_DIFFUSE].color = (Color){ l, l, l, 255 };
		DrawMesh(r->body, racks->material, at);
		if (r->has_door)
			DrawMesh(r->door, racks->material, swung(&at, r));
		if (lit >= 0.0 && sqrt((m->x + 0.5 - round[0]) * (m->x + 0.5 - round[0]) + (m->z + 0.5 - round[2]) * (m->z + 0.5 - round[2])) > lit)
			continue;
		if (r->has_glow && !self->shadow_pass && dx * dx + dz * dz < GLOW_RANGE * GLOW_RANGE)
		{
			Glow g = { r, at, 0.0f, m->x, m->z };

			g_array_append_val(glows, g);
		}
	}
	if (glows->len == 0)
		return;
	/* the lights, unshaded, over the fronts; no brighter than keeps their
	 * colour, which says how a server does */
	if (!craft_client_glow_shader(self, 1.5f * craft_client_cutscene_gain(self), &racks->material.shader))
	{
		racks->material.shader.id = rlGetShaderIdDefault();
		racks->material.shader.locs = rlGetShaderLocsDefault();
	}
	racks->material.maps[MATERIAL_MAP_DIFFUSE].texture = racks->lights;
	rlDrawRenderBatchActive();
	rlDisableDepthMask();
	for (i = 0; i < glows->len; i++)
	{
		const Glow *g = &g_array_index(glows, Glow, i);
		/* they flicker as they work, each rack in its own time */
		gdouble t = GetTime() * 7.0 + g->x * 1.7 + g->z * 2.3;
		guint8 f = (guint8)(205.0 + 50.0 * ((((gint64)t * 2654435761u) >> 7) & 7u) / 7.0);

		racks->material.maps[MATERIAL_MAP_DIFFUSE].color = (Color){ f, f, f, 255 };
		DrawMesh(g->r->glow, racks->material, g->m);
	}
	rlEnableDepthMask();
	racks->material.maps[MATERIAL_MAP_DIFFUSE].texture = racks->sheet;
}

/* ── pointing ────────────────────────────────────────────────────────── */

/**
 * craft_client_racks_aim:
 * @self: a client
 * @base: (out) (array fixed-size=3): the rack's lowest block
 * @unit: (out): the unit the player points at, -1 when not at its front
 *
 * Returns: (transfer none) (nullable): the rack the player points at
 */
const CraftRackSpec *
craft_client_racks_aim(
	CraftClient *self,
	gint        *base,
	gint        *unit
){
	const CraftRackSpec *spec;
	guint16 id;
	guint16 state;
	gdouble eye[3];
	gdouble dir[3];
	gdouble from[3];

	*unit = -1;
	if (!self->has_target || self->parts == NULL)
		return NULL;
	id = craft_parts_whole(self->parts, self->target.id);
	spec = craft_client_racks_spec(self, id);
	if (spec == NULL)
		return NULL;
	base[0] = self->target.x;
	base[1] = self->target.y;
	base[2] = self->target.z;
	/* down to its lowest cell */
	while (lrg_voxel_world_get_voxel(self->world, base[0], base[1], base[2]) != id && base[1] > self->target.y - 3)
		base[1]--;
	if (lrg_voxel_world_get_voxel(self->world, base[0], base[1], base[2]) != id)
		return NULL;
	state = lrg_voxel_world_get_state(self->world, base[0], base[1], base[2]);
	craft_client_eye(self, eye, dir);
	from[0] = eye[0] - base[0];
	from[1] = eye[1] - base[1];
	from[2] = eye[2] - base[2];
	*unit = craft_compute_rack_aim(spec, lrg_voxel_block_registry_facing_of(self->registry, id, state) & 3, from, dir);
	return spec;
}

/* what is in the rack at @base, as slots */
static void
slots_at(
	CraftClient    *self,
	const gint     *base,
	CraftItemStack *slots
){
	gint64 key = rack_key(base[0], base[1], base[2]);
	const Seen *r = (self->racks != NULL) ? g_hash_table_lookup(self->racks->seen, &key) : NULL;
	guint i;

	memset(slots, 0, sizeof(CraftItemStack) * CRAFT_RACK_MAX_UNITS);
	for (i = 0; r != NULL && i < CRAFT_RACK_MAX_UNITS; i++)
	{
		slots[i].item = r->item[i];
		slots[i].count = (r->item[i] != CRAFT_ITEM_NONE) ? 1 : 0;
	}
}

/**
 * craft_client_racks_use:
 * @self: a client whose player just used what they point at
 *
 * Gear in hand goes into the rack pointed at; sneaking, what is pointed at
 * comes out.
 *
 * Returns: whether that was what the use was for
 */
gboolean
craft_client_racks_use(
	CraftClient *self
){
	const CraftItemDef *held = craft_client_held(self);
	gboolean gear = held != NULL && self->compute_table != NULL && craft_compute_table_get_gear(self->compute_table, held->id) != NULL;
	gboolean sneak = craft_client_key_down(self, CRAFT_KEY_SNEAK) || IsKeyDown(KEY_LEFT_SHIFT);
	gint base[3];
	gint unit;

	if (craft_client_racks_aim(self, base, &unit) == NULL)
		return FALSE;
	/* (0.97) from the side or behind only its window opens: say where it goes in */
	if (gear && !sneak && unit < 0)
		craft_client_add_chat(self, "It goes in at the front of the rack.");
	if (unit < 0 || (!gear && !sneak))
		return FALSE;
	craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_RACK_USE, "(iiiyb)", base[0], base[1], base[2], (guint8)unit, !gear || sneak));
	return TRUE;
}

/**
 * craft_client_racks_draw_ghost:
 * @self: a client, inside the 3D pass, after the world
 *
 * Where the gear in hand would go in the rack pointed at.
 */
void
craft_client_racks_draw_ghost(
	CraftClient *self
){
	static const gint front_of[4][2] = { { 0, -1 }, { 1, 0 }, { 0, 1 }, { -1, 0 } };
	const CraftItemDef *held = craft_client_held(self);
	const CraftRackSpec *spec;
	const CraftGearSpec *gear;
	CraftItemStack slots[CRAFT_RACK_MAX_UNITS];
	gint base[3];
	gint unit;
	gint at;
	gint facing;
	gfloat y;
	gfloat h;
	Vector3 c;
	Color color;

	if (held == NULL || self->compute_table == NULL || (gear = craft_compute_table_get_gear(self->compute_table, held->id)) == NULL ||
	    (spec = craft_client_racks_aim(self, base, &unit)) == NULL || unit < 0)
		return;
	slots_at(self, base, slots);
	at = craft_compute_rack_find(self->compute_table, spec, slots, (guint)unit, held->id);
	/* red where it will not go */
	color = (at >= 0) ? (Color){ 90, 230, 120, 110 } : (Color){ 235, 70, 60, 110 };
	if (at < 0)
		at = MIN(unit, (gint)spec->units - (gint)MIN(gear->units, spec->units));
	facing = lrg_voxel_block_registry_facing_of(self->registry, spec->block, lrg_voxel_world_get_state(self->world, base[0], base[1], base[2])) & 3;
	y = (gfloat)spec->base + at * UH;
	h = gear->units * UH;
	c.x = (gfloat)(base[0] + 0.5 - self->origin[0]) + front_of[facing][0] * (0.45f - (gfloat)spec->front);
	c.y = (gfloat)(base[1] - self->origin[1]) + y + h * 0.5f;
	c.z = (gfloat)(base[2] + 0.5 - self->origin[2]) + front_of[facing][1] * (0.45f - (gfloat)spec->front);
	{
		gfloat wx = (facing & 1) != 0 ? 0.10f : 0.85f;
		gfloat wz = (facing & 1) != 0 ? 0.85f : 0.10f;

		DrawCube(c, wx, h, wz, color);
		DrawCubeWires(c, wx, h, wz, (Color){ color.r, color.g, color.b, 255 });
	}
}

/**
 * craft_client_racks_hint:
 * @self: a client
 *
 * Returns: (transfer full) (nullable): a line about what the player points
 *   at in a rack, for the HUD
 */
gchar *
craft_client_racks_hint(
	CraftClient *self
){
	static const gchar *const doing[] = { "off", "idle", "computing", "cannot run" };
	const CraftItemDef *held = craft_client_held(self);
	const CraftRackSpec *spec;
	const CraftGearSpec *gear;
	CraftItemStack slots[CRAFT_RACK_MAX_UNITS];
	gint base[3];
	gint unit;
	gint at;
	gint64 key;
	const Seen *r;

	if ((spec = craft_client_racks_aim(self, base, &unit)) == NULL || unit < 0)
		return NULL;
	if (held != NULL && (gear = craft_compute_table_get_gear(self->compute_table, held->id)) != NULL)
		return g_strdup_printf("%s, %uU", gear->label, gear->units);
	slots_at(self, base, slots);
	at = craft_compute_rack_at(self->compute_table, spec, slots, (guint)unit);
	if (at < 0)
		return g_strdup_printf("U%d: free", unit + 1);
	gear = craft_compute_table_get_gear(self->compute_table, slots[at].item);
	key = rack_key(base[0], base[1], base[2]);
	r = g_hash_table_lookup(self->racks->seen, &key);
	if (!craft_compute_gear_runs(gear))
		return g_strdup(gear->label);
	return g_strdup_printf("%s: %s", gear->label, doing[MIN(r->state[at], 3u)]);
}

/* ── the window ──────────────────────────────────────────────────────── */

/* the rack of the open window, by the block its description names */
static const CraftRackSpec *
window_spec(
	CraftClient *self
){
	guint16 block = 0;

	if (g_strcmp0(self->container_kind, "rack") != 0 || self->container_props == NULL)
		return NULL;
	{
		g_autoptr(GVariant) v = g_variant_lookup_value(self->container_props, "rack", G_VARIANT_TYPE("(qdddddddubb)"));

		if (v == NULL)
			return NULL;
		g_variant_get_child(v, 0, "q", &block);
	}
	return (self->compute_table != NULL) ? craft_compute_table_get_rack(self->compute_table, block) : NULL;
}

/**
 * craft_client_racks_window_width:
 * @self: a client with a rack's window open
 * @scale: the interface's scale
 *
 * Returns: how much room at the left of the window the rack's picture takes
 */
gint
craft_client_racks_window_width(
	CraftClient *self,
	gint         scale
){
	const CraftRackSpec *spec = window_spec(self);

	return (spec != NULL && spec->units > 0) ? MIN(200 * scale, self->width / 3) + 72 * scale : 0;
}

static gboolean
button(
	CraftClient *self,
	const gchar *label,
	gint         x,
	gint         y,
	gint         w,
	gint         h,
	gint         scale,
	Color        color
){
	Rectangle r = { (gfloat)x, (gfloat)y, (gfloat)w, (gfloat)h };
	gboolean over = CheckCollisionPointRec(craft_ui_mouse(), r);
	gint size = 7 * scale;

	craft_ui_target(r);
	DrawRectangleRec(r, over ? (Color){ (guint8)MIN(color.r + 26, 255), (guint8)MIN(color.g + 26, 255), (guint8)MIN(color.b + 26, 255), 255 } : color);
	DrawRectangleLinesEx(r, (gfloat)scale, (Color){ 30, 30, 34, 255 });
	while (size > 4 && MeasureText(label, size) > w - 4 * scale)
		size--;
	DrawText(label, x + (w - MeasureText(label, size)) / 2, y + (h - size) / 2, size, RAYWHITE);
	if (over && craft_ui_pressed(MOUSE_BUTTON_LEFT))
	{
		craft_client_audio_play(self, CRAFT_SOUND_CLICK, NULL);
		return TRUE;
	}
	return FALSE;
}

static void
act(
	CraftClient *self,
	const gchar *id,
	const gchar *arg
){
	craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", id, arg));
}

/* a bar with a label left of it and a number in it */
static void
bar(
	const gchar *label,
	const gchar *text,
	gdouble      part,
	Color        color,
	gint         x,
	gint         y,
	gint         w,
	gint         scale
){
	gint lw = 44 * scale;

	DrawText(label, x, y + 2 * scale, 7 * scale, (Color){ 190, 194, 204, 255 });
	DrawRectangle(x + lw, y, w - lw, 11 * scale, (Color){ 60, 62, 68, 255 });
	DrawRectangle(x + lw, y, (gint)((w - lw) * CLAMP(part, 0.0, 1.0)), 11 * scale, color);
	DrawText(text, x + lw + 4 * scale, y + 2 * scale, 7 * scale, RAYWHITE);
}

/**
 * craft_client_racks_window_picture:
 * @self: a client with a rack's window open
 * @x: left edge
 * @scale: the interface's scale
 *
 * The rack seen from the front, unit by unit: its machines can be picked
 * up and put in with the mouse as in any slot.  The knob beside one shows
 * its settings.
 *
 * Returns: the slot the mouse is over, -1 for none
 */
gint
craft_client_racks_window_picture(
	CraftClient *self,
	gint         x,
	gint         scale
){
	struct _CraftClientRacks *racks = racks_of(self);
	const CraftRackSpec *spec = window_spec(self);
	const CraftGearSpec *carried;
	Vector2 mouse = craft_ui_mouse();
	gint w = MIN(200 * scale, self->width / 3);
	gint unit_h;
	gint h;
	gint top;
	gint hover = -1;
	gint i;

	if (spec == NULL || spec->units == 0 || !racks->has_sheet)
		return -1;
	unit_h = CLAMP((self->height - 40 * scale) / (gint)spec->units, 3, w / 14);
	h = unit_h * (gint)spec->units;
	top = (self->height - h) / 2;
	DrawRectangle(x - 6 * scale, top - 8 * scale, w + 12 * scale, h + 16 * scale, (Color){ 52, 55, 61, 255 });
	DrawRectangle(x - 1 * scale, top - 1 * scale, w + 2 * scale, h + 2 * scale, (Color){ 16, 17, 20, 255 });
	carried = craft_item_stack_is_empty(&self->cursor) ? NULL : craft_compute_table_get_gear(self->compute_table, self->cursor.item);
	for (i = 0; i < (gint)spec->units; i++)
	{
		gint y = top + h - (i + 1) * unit_h;

		DrawLine(x, y, x + w, y, (Color){ 34, 36, 41, 255 });
		if (i % 5 == 0)
			DrawText(TextFormat("%d", i + 1), x + w / 2 - 4, y + (unit_h - 10) / 2, 10, (Color){ 60, 64, 72, 255 });
	}
	for (i = 0; i < (gint)spec->units; i++)
	{
		const CraftGearSpec *g = craft_item_stack_is_empty(&self->container[i]) ? NULL
		                         : craft_compute_table_get_gear(self->compute_table, self->container[i].item);
		gint row = (g != NULL) ? sheet_row(self->compute_table, g->item) : -1;
		Rectangle to;

		if (row < 0)
			continue;
		to = (Rectangle){ (gfloat)x, (gfloat)(top + h - (i + (gint)g->units) * unit_h), (gfloat)w, (gfloat)((gint)g->units * unit_h) };
		DrawTexturePro(racks->sheet, (Rectangle){ 0.0f, row * SHEET_UNIT, 256.0f, g->units * SHEET_UNIT }, to, (Vector2){ 0, 0 }, 0.0f, WHITE);
		craft_ui_target(to);
		if (CheckCollisionPointRec(mouse, to))
		{
			hover = i;
			if (carried == NULL)
				DrawRectangleRec(to, (Color){ 255, 255, 255, 40 });
		}
		/* its knob */
		if (craft_compute_gear_runs(g))
		{
			gint k = MIN(unit_h * (gint)g->units, 12 * scale);
			Rectangle knob = { (gfloat)(x + w + 8 * scale), to.y + (to.height - k) / 2, (gfloat)(14 * scale), (gfloat)k };
			gboolean on = racks->selected == (guint)i;

			craft_ui_target(knob);
			DrawRectangleRec(knob, on ? (Color){ 214, 156, 46, 255 } : (Color){ 90, 94, 102, 255 });
			DrawRectangleLinesEx(knob, 1.0f, (Color){ 30, 30, 34, 255 });
			if (CheckCollisionPointRec(mouse, knob) && craft_ui_pressed(MOUSE_BUTTON_LEFT))
				racks->selected = on ? NO_UNIT : (guint)i;
		}
	}
	/* (0.93) units that are to let or let: whose, and a click switches a tenant's off */
	{
		g_autoptr(GVariant) bays = (self->container_props != NULL) ? g_variant_lookup_value(self->container_props, "bays", G_VARIANT_TYPE("a(yyxsb)")) : NULL;
		gsize k;

		for (k = 0; bays != NULL && k < g_variant_n_children(bays); k++)
		{
			const gchar *tenant;
			guint8 from;
			guint8 units;
			gint64 price;
			gboolean off;
			Rectangle to;

			g_variant_get_child(bays, k, "(yyx&sb)", &from, &units, &price, &tenant, &off);
			if (units == 0 || (guint)from + units > spec->units)
				continue;
			to = (Rectangle){ (gfloat)x, (gfloat)(top + h - (from + units) * unit_h), (gfloat)w, (gfloat)(units * unit_h) };
			DrawRectangleRec(to, (*tenant == '\0') ? (Color){ 60, 110, 150, 255 } : off ? (Color){ 120, 60, 50, 255 } : (Color){ 60, 120, 80, 255 });
			DrawRectangleLinesEx(to, 1.0f, (Color){ 16, 17, 20, 255 });
			DrawText((*tenant == '\0') ? TextFormat("To let: %lld an hour", (long long)price) : TextFormat("%s%s", tenant, off ? " (off)" : ""),
			         x + 4 * scale, (gint)(to.y + (to.height - MIN(7 * scale, (gint)to.height)) / 2), MIN(7 * scale, (gint)to.height), RAYWHITE);
			if (*tenant == '\0')
				continue;
			craft_ui_target(to);
			if (carried == NULL && CheckCollisionPointRec(mouse, to) && craft_ui_pressed(MOUSE_BUTTON_LEFT))
				act(self, "bay:power", TextFormat("%u", from));
		}
	}
	/* what is on the cursor would go here */
	if (carried != NULL && mouse.x >= x && mouse.x < x + w && mouse.y >= top && mouse.y < top + h)
	{
		gint unit = (gint)((top + h - 1 - mouse.y) / unit_h);
		gint at = craft_compute_rack_find(self->compute_table, spec, self->container, (guint)CLAMP(unit, 0, (gint)spec->units - 1), carried->item);

		if (at >= 0)
		{
			Rectangle to = { (gfloat)x, (gfloat)(top + h - (at + (gint)carried->units) * unit_h), (gfloat)w, (gfloat)((gint)carried->units * unit_h) };

			DrawRectangleRec(to, (Color){ 90, 230, 120, 90 });
			DrawRectangleLinesEx(to, (gfloat)scale, (Color){ 90, 230, 120, 255 });
			hover = at;
		}
		else
			hover = -1;
	}
	return hover;
}

/**
 * craft_client_racks_window_panel:
 * @self: a client with a rack's window open
 * @x: left edge
 * @y: top
 * @w: width
 * @scale: the interface's scale
 *
 * The rack's meters and switches, and the settings of the server whose knob
 * was pressed.
 */
void
craft_client_racks_window_panel(
	CraftClient *self,
	gint         x,
	gint         y,
	gint         w,
	gint         scale
){
	static const gchar *const alarm_text[] = { "not enough electricity", "too hot: it runs slower", "the emergency shutoff is open",
	                                           "add power strips: it may draw no more", "on battery",
	                                           "a server is worn out", "somebody broke in: it stands still" };
	static const gchar *const limit_text[] = { "100 %", "75 %", "50 %", "25 %" };
	const Color grey = { 84, 88, 96, 255 };
	struct _CraftClientRacks *racks = racks_of(self);
	g_autoptr(GVariant) info = NULL;
	g_autoptr(GVariant) servers = NULL;
	guint16 block;
	gdouble temperature;
	gdouble ambient;
	gdouble watts;
	gdouble max_watts;
	gdouble cooling;
	gdouble battery;
	gdouble battery_size;
	guint32 alarms;
	gboolean bridged;
	gboolean on;
	gint bw = (w - 3 * scale) / 2;     /* two to a row: raylib's letters have a least size */
	gint bh = 13 * scale;
	guint i;
	gint line;

	if (self->container_props == NULL || (info = g_variant_lookup_value(self->container_props, "rack", G_VARIANT_TYPE("(qdddddddubb)"))) == NULL)
		return;
	g_variant_get(info, "(qdddddddubb)", &block, &temperature, &ambient, &watts, &max_watts, &cooling, &battery, &battery_size, &alarms, &bridged, &on);

	/* 1. the meters */
	bar("Heat", TextFormat("%.0f degrees, the air %.0f", temperature, ambient), temperature / 120.0,
	    temperature > CRAFT_COMPUTE_HOT ? (Color){ 210, 60, 40, 255 } : temperature > 50.0 ? (Color){ 214, 150, 46, 255 } : (Color){ 70, 150, 210, 255 },
	    x, y, w, scale);
	bar("Power", TextFormat("%.2f of %.0f kW", watts / 1000.0, max_watts / 1000.0), watts / MAX(max_watts, 1.0), (Color){ 90, 170, 90, 255 }, x, y + 14 * scale, w, scale);
	bar("Cooling", TextFormat("%.2f kW", cooling / 1000.0), cooling / MAX(watts, 1.0), (Color){ 90, 190, 220, 255 }, x, y + 28 * scale, w, scale);
	if (battery_size > 0.0)
		bar("Battery", TextFormat("%.0f of %.0f Wh", battery, battery_size), battery / battery_size, (Color){ 130, 200, 90, 255 }, x, y + 42 * scale, w, scale);
	y += 58 * scale;

	/* 2. what is wrong */
	line = 0;
	for (i = 0; i < G_N_ELEMENTS(alarm_text) && line < 2; i++)
		if ((alarms & (1u << i)) != 0)
			DrawText(alarm_text[i], x, y + (line++) * 9 * scale, 7 * scale, (i == 4) ? (Color){ 40, 90, 40, 255 } : (Color){ 170, 30, 20, 255 });
	y += 20 * scale;

	/* 3. the rack's switches */
	if (button(self, on ? "Switch off" : "Switch on", x, y, bw, bh, scale, grey))
		act(self, "power", "");
	if (button(self, bridged ? "Shutoff: bridged!" : "Shutoff: armed", x + bw + 3 * scale, y, bw, bh, scale, bridged ? (Color){ 170, 60, 40, 255 } : grey))
		act(self, "shutoff", "");
	y += 15 * scale;
	if ((alarms & (1u << 2)) != 0 && button(self, "Reset", x + bw + 3 * scale, y, bw, bh, scale, (Color){ 200, 130, 40, 255 }))
		act(self, "reset", "");
	if (button(self, racks->naming ? "Done" : "Rename", x, y, bw, bh, scale, racks->naming ? (Color){ 214, 156, 46, 255 } : grey))
	{
		if (racks->naming)
			act(self, "name", racks->name->str);
		racks->naming = !racks->naming;
		g_string_truncate(racks->name, 0);
	}
	y += 17 * scale;
	if (racks->naming)
	{
		gint c;

		craft_ui_text(racks->name->str, TRUE);
		while ((c = craft_ui_char()) > 0)
			if (c >= 32 && racks->name->len < 60)
				g_string_append_unichar(racks->name, (gunichar)c);
		if ((craft_ui_key_pressed(KEY_BACKSPACE) || IsKeyPressedRepeat(KEY_BACKSPACE)) && racks->name->len > 0)
			g_string_truncate(racks->name, (gsize)(g_utf8_prev_char(racks->name->str + racks->name->len) - racks->name->str));
		if (craft_ui_key_pressed(KEY_ENTER))
		{
			act(self, "name", racks->name->str);
			racks->naming = FALSE;
			g_string_truncate(racks->name, 0);
		}
		DrawRectangle(x, y, w, 12 * scale, (Color){ 30, 32, 37, 255 });
		DrawText(TextFormat("%s_", racks->name->str), x + 4 * scale, y + 2 * scale, 8 * scale, RAYWHITE);
		return;
	}

	/* 4. the chosen server */
	servers = g_variant_lookup_value(self->container_props, "servers", G_VARIANT_TYPE("a(yyuyyybdd)"));
	for (i = 0; servers != NULL && i < g_variant_n_children(servers); i++)
	{
		static const gchar *const actions[] = { "server:power", "server:job", "server:priority", "server:limit" };
		const CraftGearSpec *g;
		guint8 unit;
		guint8 state;
		guint32 serial;
		guint8 job;
		guint8 priority;
		guint8 limit;
		gboolean off;
		gdouble load;
		gdouble draw;
		g_autofree gchar *arg = NULL;
		guint k;

		g_variant_get_child(servers, i, "(yyuyyybdd)", &unit, &state, &serial, &job, &priority, &limit, &off, &load, &draw);
		if (unit != racks->selected || unit >= G_N_ELEMENTS(self->container) ||
		    (g = craft_compute_table_get_gear(self->compute_table, self->container[unit].item)) == NULL)
			continue;
		DrawText(TextFormat("U%u no. %u: %.0f %%, %.0f W, %u %% worn", unit + 1, serial, load * 100.0, draw, (guint)self->container[unit].damage / 10u), x, y, 7 * scale, (Color){ 190, 194, 204, 255 });
		arg = g_strdup_printf("%u", unit);
		/* (0.92) worth a circuit board from half on */
		if (self->container[unit].damage >= 500 && button(self, "Mend (a circuit board)", x, y + 41 * scale, 2 * bw + 3 * scale, bh, scale, (Color){ 200, 130, 40, 255 }))
			act(self, "server:mend", arg);
		for (k = 0; k < 4; k++)
		{
			const gchar *label = (k == 0) ? (off ? "Off" : "On") : (k == 1) ? TextFormat("For: %s", craft_rack_job_to_string((CraftRackJob)job))
			                     : (k == 2) ? TextFormat("Priority %u", priority) : TextFormat("Up to %s", limit_text[limit & 3]);

			if (button(self, label, x + (gint)(k % 2) * (bw + 3 * scale), y + 11 * scale + (gint)(k / 2) * 15 * scale, bw, bh, scale, (k == 0 && !off) ? (Color){ 60, 130, 70, 255 } : grey))
				act(self, actions[k], arg);
		}
		return;
	}
	DrawText("Knobs show a server's settings.", x, y + 4 * scale, 7 * scale, (Color){ 160, 165, 176, 255 });
}

/**
 * craft_client_racks_reset:
 * @self: a client
 *
 * Forgets every rack (leaving a world).
 */
void
craft_client_racks_reset(
	CraftClient *self
){
	if (self->racks == NULL)
		return;
	g_hash_table_remove_all(self->racks->seen);
	self->racks->selected = NO_UNIT;
	self->racks->naming = FALSE;
}

/**
 * craft_client_racks_shutdown:
 * @self: a client whose window is still open
 *
 * Frees the racks' meshes and picture.
 */
void
craft_client_racks_shutdown(
	CraftClient *self
){
	struct _CraftClientRacks *racks = self->racks;

	if (racks == NULL)
		return;
	self->racks = NULL;
	g_hash_table_unref(racks->seen);
	if (racks->has_material)
	{
		/* its shader and texture are not its own */
		MemFree(racks->material.maps);
	}
	if (racks->has_sheet)
	{
		UnloadTexture(racks->sheet);
		UnloadTexture(racks->lights);
	}
	g_string_free(racks->name, TRUE);
	g_free(racks);
}
