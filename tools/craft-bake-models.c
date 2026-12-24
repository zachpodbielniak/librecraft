/* craft-bake-models.c - models from text files
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A developer tool (`make models`): turns data/models/src/NAME.mesh.yaml into
 * data/models/NAME.glb, NAME.far.glb (the same without its small parts) and
 * the item's picture data/models/icons/NAME.png.  The results are committed;
 * building the game never needs this.
 *
 * libregnum's LrgMeshRecipe makes one smooth shape of one colour.  A fridge
 * is a dozen boxes with pictures on some sides, so this tool adds a list of
 * parts on top: boxes, cylinders, tubes and whole recipes, measured in
 * sixteenths of a block like the boxes of data/blocks.yaml.
 *
 * How a part gets its look: every face is painted as a small picture of its
 * own, 32 pixels to a block like the block atlas, from a tile of the atlas or
 * a plain colour with a little grain and a lighter and a darker rim.  All
 * different pictures go into one texture that the GLB carries, so a model is
 * one mesh with one material, which is what drawing hundreds of them wants.
 *
 * The same input gives the same bytes: nothing random, no dates, numbers
 * rounded before they are written, parts in the order of the file.
 *
 * tests/client/test-models.c includes this file for bake_model(); it defines
 * CRAFT_BAKE_NO_MAIN.
 */

#include "librecraft.h"

#include <math.h>
#include <raylib.h>
#include <string.h>
#include <yaml-glib.h>

#define TILE_PX     (32)     /* of the block atlas */
#define MAX_PARTS   (512)
#define MAX_SIDES   (32)
#define MAX_TEXTURE (2048)
#define EPSILON     (1e-5)
/* a picture's border inside the texture: multisampling reads a little past
 * the edge of a face */
#define PAD         (1)

/* what a face shows */
typedef struct
{
	gint     tile;       /* of the atlas, -1: a plain colour */
	gint     area[4];    /* x, y, width, height in the tile's pixels; width 0:
	                      * the tile lies on the face at its own size */
	Color    color;
	gdouble  bevel;
	gdouble  grain;
	gdouble  glow;
} Look;

/* a painted face */
typedef struct
{
	gint   w;
	gint   h;
	Color *px;           /* (owned) */
	gint   x;            /* in the texture */
	gint   y;
} Picture;

typedef struct
{
	gdouble p[3];
	gdouble n[3];
	guint   picture;
	gdouble uv[2];       /* 0..1 in the picture */
	gdouble glow;
} Vertex;

typedef struct
{
	gchar      *path;
	gdouble     unit;        /* lengths to a block */
	gdouble     density;     /* pixels to a block */
	Image       atlas;
	Color      *atlas_px;
	gint        across;
	GHashTable *colors;      /* name -> Color* */
	GArray     *vertices;    /* (element-type Vertex) */
	GArray     *indices;     /* (element-type guint32) */
	GPtrArray  *pictures;    /* (element-type Picture) */
	/* how the part being added is turned about the block's middle, and where
	 * its mesh is moved */
	gdouble     cos_turn;
	gdouble     sin_turn;
} Bake;

/* what is wrong, with the place in the file */
static gboolean
refuse(
	GError     **error,
	const gchar *where,
	const gchar *what
){
	g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "%s: %s", where, what);
	return FALSE;
}

/* ── reading ─────────────────────────────────────────────────────────── */

static gboolean
check_keys(
	YamlMapping        *m,
	const gchar *const *keys,
	const gchar        *where,
	GError            **error
){
	guint i;

	for (i = 0; i < yaml_mapping_get_size(m); i++)
		if (!g_strv_contains(keys, yaml_mapping_get_key(m, i)))
		{
			g_autofree gchar *what = g_strdup_printf("there is no key %s", yaml_mapping_get_key(m, i));

			return refuse(error, where, what);
		}
	return TRUE;
}

static gboolean
scalar_number(
	YamlNode *node,
	gdouble  *out
){
	const gchar *text = (node != NULL && yaml_node_get_node_type(node) == YAML_NODE_SCALAR) ? yaml_node_get_scalar(node) : NULL;
	gchar *end = NULL;

	if (text == NULL)
		return FALSE;
	*out = g_ascii_strtod(text, &end);
	return end != text && *end == '\0' && isfinite(*out);
}

/* number: the number at @key, what @out holds without the key */
static gboolean
number(
	YamlMapping *m,
	const gchar *key,
	gdouble      minimum,
	gdouble      maximum,
	gdouble     *out,
	const gchar *where,
	GError     **error
){
	gdouble v;

	if (!yaml_mapping_has_member(m, key))
		return TRUE;
	if (!scalar_number(yaml_mapping_get_member(m, key), &v) || v < minimum || v > maximum)
	{
		g_autofree gchar *what = g_strdup_printf("%s is a number from %g to %g", key, minimum, maximum);

		return refuse(error, where, what);
	}
	*out = v;
	return TRUE;
}

/* numbers: a list of exactly @n numbers */
static gboolean
numbers(
	YamlNode    *node,
	guint        n,
	gdouble     *out,
	const gchar *key,
	const gchar *where,
	GError     **error
){
	YamlSequence *s = (node != NULL && yaml_node_get_node_type(node) == YAML_NODE_SEQUENCE) ? yaml_node_get_sequence(node) : NULL;
	guint i;

	if (s != NULL && yaml_sequence_get_length(s) == n)
	{
		for (i = 0; i < n; i++)
			if (!scalar_number(yaml_sequence_get_element(s, i), &out[i]) || fabs(out[i]) > 1024.0)
				break;
		if (i == n)
			return TRUE;
	}
	{
		g_autofree gchar *what = g_strdup_printf("%s is a list of %u numbers", key, n);

		return refuse(error, where, what);
	}
}

/* color_of: a colour's name in the file, or #rrggbb */
static gboolean
color_of(
	Bake        *bake,
	const gchar *text,
	Color       *out,
	const gchar *where,
	GError     **error
){
	const Color *named = (text != NULL) ? g_hash_table_lookup(bake->colors, text) : NULL;
	guint k;

	if (named != NULL)
	{
		*out = *named;
		return TRUE;
	}
	if (text != NULL && text[0] == '#' && strlen(text) == 7)
	{
		for (k = 1; k < 7 && g_ascii_isxdigit(text[k]); k++)
			;
		if (k == 7)
		{
			guint64 v = g_ascii_strtoull(text + 1, NULL, 16);

			*out = (Color){ (guint8)(v >> 16), (guint8)(v >> 8), (guint8)v, 255 };
			return TRUE;
		}
	}
	{
		g_autofree gchar *what = g_strdup_printf("%s is no colour: \"#rrggbb\", or a name under colors:", text != NULL ? text : "that");

		return refuse(error, where, what);
	}
}

/* read_look: the keys of a face over what the part said */
static gboolean
read_look(
	Bake        *bake,
	YamlMapping *m,
	Look        *look,
	const gchar *where,
	GError     **error
){
	gdouble v;

	if (yaml_mapping_has_member(m, "tile"))
	{
		v = -1.0;
		if (!number(m, "tile", 0.0, bake->across * (bake->atlas.height / TILE_PX) - 1.0, &v, where, error))
			return FALSE;
		look->tile = (gint)v;
		look->area[2] = 0;
		/* a tile is shown as it is painted, unless a colour is given too */
		look->color = WHITE;
		look->bevel = 0.0;
		look->grain = 0.0;
	}
	if (yaml_mapping_has_member(m, "area"))
	{
		gdouble a[4];
		guint k;

		if (!numbers(yaml_mapping_get_member(m, "area"), 4, a, "area", where, error))
			return FALSE;
		if (look->tile < 0 || a[0] < 0.0 || a[1] < 0.0 || a[2] < 1.0 || a[3] < 1.0 || a[0] + a[2] > TILE_PX || a[1] + a[3] > TILE_PX)
			return refuse(error, where, "area is x, y, width and height of a part of the tile, in its 32 pixels");
		for (k = 0; k < 4; k++)
			look->area[k] = (gint)a[k];
	}
	if (yaml_mapping_has_member(m, "color") && !color_of(bake, yaml_mapping_get_string_member(m, "color"), &look->color, where, error))
		return FALSE;
	return number(m, "bevel", 0.0, 1.0, &look->bevel, where, error) && number(m, "grain", 0.0, 1.0, &look->grain, where, error) &&
	       number(m, "glow", 0.0, 1.0, &look->glow, where, error);
}

/* ── painting ────────────────────────────────────────────────────────── */

static guint8
scaled(
	guint8  v,
	gdouble f
){
	return (guint8)CLAMP(floor(v * f + 0.5), 0.0, 255.0);
}

static Color
shaded(
	Color   c,
	gdouble f
){
	return (Color){ scaled(c.r, f), scaled(c.g, f), scaled(c.b, f), c.a };
}

/* speck: -1, 0 or 1 from a pixel's place, so that the grain never moves */
static gint
speck(
	gint x,
	gint y
){
	guint32 h = (guint32)x * 374761393u + (guint32)y * 668265263u;

	h = (h ^ (h >> 13)) * 1274126177u;
	h ^= h >> 16;
	return (h % 7 == 0) ? 1 : (h % 7 == 1) ? -1 : 0;
}

/*
 * paint:
 *
 * The picture of a face of @w x @h pixels; @u0 and @v0 are where its corner
 * lies, so that a tile runs on from one part to the next.  Equal pictures are
 * kept once.
 *
 * Returns: its number
 */
static guint
paint(
	Bake       *bake,
	const Look *look,
	gint        w,
	gint        h,
	gint        u0,
	gint        v0
){
	Picture *pic = g_new0(Picture, 1);
	gint x;
	gint y;
	guint i;

	pic->w = w;
	pic->h = h;
	pic->px = g_new(Color, (gsize)w * (gsize)h);
	for (y = 0; y < h; y++)
		for (x = 0; x < w; x++)
		{
			Color c = look->color;
			gdouble f = 1.0;

			if (look->tile >= 0)
			{
				gint tx;
				gint ty;
				Color t;

				if (look->area[2] > 0)
				{
					tx = look->area[0] + x * look->area[2] / w;
					ty = look->area[1] + y * look->area[3] / h;
				}
				else
				{
					tx = (((u0 + x) * TILE_PX / (gint)bake->density) % TILE_PX + TILE_PX) % TILE_PX;
					ty = (((v0 + y) * TILE_PX / (gint)bake->density) % TILE_PX + TILE_PX) % TILE_PX;
				}
				t = bake->atlas_px[((look->tile / bake->across) * TILE_PX + ty) * bake->atlas.width +
				                   (look->tile % bake->across) * TILE_PX + tx];
				if (t.a >= 128)
					c = (Color){ (guint8)(t.r * c.r / 255), (guint8)(t.g * c.g / 255), (guint8)(t.b * c.b / 255), 255 };
			}
			f += look->grain * speck(u0 + x, v0 + y);
			/* light on the upper left rim, shade on the lower right one: what
			 * every tile of the atlas does */
			if (w >= 4 && h >= 4)
			{
				if (x == 0 || y == 0)
					f += look->bevel;
				else if (x == w - 1 || y == h - 1)
					f -= look->bevel;
			}
			c = shaded(c, f);
			c.a = 255;
			pic->px[y * w + x] = c;
		}
	for (i = 0; i < bake->pictures->len; i++)
	{
		const Picture *other = g_ptr_array_index(bake->pictures, i);

		if (other->w == w && other->h == h && memcmp(other->px, pic->px, sizeof(Color) * (gsize)w * (gsize)h) == 0)
		{
			g_free(pic->px);
			g_free(pic);
			return i;
		}
	}
	g_ptr_array_add(bake->pictures, pic);
	return bake->pictures->len - 1;
}

/* ── shapes ──────────────────────────────────────────────────────────── */

static gdouble
dot3(
	const gdouble *a,
	const gdouble *b
){
	return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static void
cross3(
	const gdouble *a,
	const gdouble *b,
	gdouble       *out
){
	gdouble r[3];

	r[0] = a[1] * b[2] - a[2] * b[1];
	r[1] = a[2] * b[0] - a[0] * b[2];
	r[2] = a[0] * b[1] - a[1] * b[0];
	memcpy(out, r, sizeof r);
}

static gdouble
unit3(
	gdouble *a
){
	gdouble len = sqrt(dot3(a, a));
	guint k;

	for (k = 0; k < 3 && len > EPSILON; k++)
		a[k] /= len;
	return len;
}

/* add_vertex: a corner in the file's lengths, turned as the part is */
static void
add_vertex(
	Bake          *bake,
	const gdouble *p,
	const gdouble *n,
	guint          picture,
	gdouble        u,
	gdouble        v,
	gdouble        glow
){
	gdouble half = bake->unit * 0.5;
	gdouble x = p[0] - half;
	gdouble z = p[2] - half;
	Vertex out;

	/* the block's floor has its middle at 0 0 0, and one unit is a block */
	out.p[0] = (bake->cos_turn * x + bake->sin_turn * z) / bake->unit;
	out.p[1] = p[1] / bake->unit;
	out.p[2] = (-bake->sin_turn * x + bake->cos_turn * z) / bake->unit;
	out.n[0] = bake->cos_turn * n[0] + bake->sin_turn * n[2];
	out.n[1] = n[1];
	out.n[2] = -bake->sin_turn * n[0] + bake->cos_turn * n[2];
	out.picture = picture;
	out.uv[0] = u;
	out.uv[1] = v;
	out.glow = glow;
	g_array_append_val(bake->vertices, out);
}

/*
 * add_face:
 * @corners: a flat convex face, counter-clockwise from outside
 * @right: where the right of its picture is
 *
 * A face with a picture of its own, measured in the plane it lies in.
 */
static void
add_face(
	Bake          *bake,
	gdouble        corners[][3],
	guint          n_corners,
	const gdouble *right,
	const Look    *look
){
	gdouble a[3] = { 0.0, 0.0, 0.0 };
	gdouble normal[3] = { 0.0, 0.0, 0.0 };
	gdouble r[3];
	gdouble down[3];
	gdouble lo[2] = { G_MAXDOUBLE, G_MAXDOUBLE };
	gdouble hi[2] = { -G_MAXDOUBLE, -G_MAXDOUBLE };
	/* a sign keeps its pixels in the simpler form: with half of them its
	 * letters fall apart */
	gdouble scale = ((look->area[2] > 0) ? TILE_PX : bake->density) / bake->unit;
	guint32 first = bake->vertices->len;
	guint picture;
	guint i;
	guint k;

	/* 1. the plane (Newell's sum, so a corner may repeat) */
	for (i = 0; i < n_corners; i++)
	{
		const gdouble *p = corners[i];
		const gdouble *q = corners[(i + 1) % n_corners];

		cross3(p, q, a);
		for (k = 0; k < 3; k++)
			normal[k] += a[k];
	}
	if (unit3(normal) < EPSILON)
		return;
	for (k = 0; k < 3; k++)
		r[k] = right[k] - dot3(right, normal) * normal[k];
	unit3(r);
	cross3(r, normal, down);

	/* 2. its size in that plane, and the picture */
	for (i = 0; i < n_corners; i++)
	{
		lo[0] = MIN(lo[0], dot3(corners[i], r));
		hi[0] = MAX(hi[0], dot3(corners[i], r));
		lo[1] = MIN(lo[1], dot3(corners[i], down));
		hi[1] = MAX(hi[1], dot3(corners[i], down));
	}
	picture = paint(bake, look, MAX((gint)floor((hi[0] - lo[0]) * scale + 0.5), 1), MAX((gint)floor((hi[1] - lo[1]) * scale + 0.5), 1),
	                (gint)floor(lo[0] * scale + 0.5), (gint)floor(lo[1] * scale + 0.5));

	/* 3. corners and a fan of triangles */
	for (i = 0; i < n_corners; i++)
		add_vertex(bake, corners[i], normal, picture, (dot3(corners[i], r) - lo[0]) / MAX(hi[0] - lo[0], EPSILON),
		           (dot3(corners[i], down) - lo[1]) / MAX(hi[1] - lo[1], EPSILON), look->glow);
	for (i = 1; i + 1 < n_corners; i++)
	{
		guint32 t[3];

		t[0] = first;
		t[1] = first + i;
		t[2] = first + i + 1;
		g_array_append_vals(bake->indices, t, 3);
	}
}

/* the sides of a box as one sees them standing in front of the block: `left`
 * is on one's left */
static const gchar *const side_names[] = { "front", "back", "left", "right", "top", "bottom" };

/* a corner per digit: 0..3 around the floor from (x0, z0) counter-clockwise
 * seen from above, 4..7 over them; each side counter-clockwise from outside,
 * and where the right of its picture is */
static const struct
{
	guint   corner[4];
	gdouble right[3];
} box_sides[6] = {
	{ { 5, 1, 0, 4 }, { -1.0, 0.0, 0.0 } },   /* front, -Z */
	{ { 7, 3, 2, 6 }, { 1.0, 0.0, 0.0 } },    /* back, +Z */
	{ { 6, 2, 1, 5 }, { 0.0, 0.0, -1.0 } },   /* left, +X */
	{ { 4, 0, 3, 7 }, { 0.0, 0.0, 1.0 } },    /* right, -X */
	{ { 6, 5, 4, 7 }, { -1.0, 0.0, 0.0 } },   /* top */
	{ { 1, 2, 3, 0 }, { -1.0, 0.0, 0.0 } }    /* bottom */
};

static void
add_box(
	Bake          *bake,
	const gdouble *box,
	const gdouble *top,
	const Look    *looks,
	const guint   *left_out
){
	gdouble at[8][3];
	guint s;
	guint i;
	guint k;

	for (i = 0; i < 8; i++)
	{
		gboolean high = i >= 4;
		gboolean x1 = (i % 4 == 1 || i % 4 == 2);
		gboolean z1 = (i % 4 >= 2);

		at[i][0] = high ? (x1 ? top[2] : top[0]) : (x1 ? box[3] : box[0]);
		at[i][1] = high ? box[4] : box[1];
		at[i][2] = high ? (z1 ? top[3] : top[1]) : (z1 ? box[5] : box[2]);
	}
	for (s = 0; s < 6; s++)
	{
		gdouble face[4][3];

		if (left_out[s])
			continue;
		for (i = 0; i < 4; i++)
			for (k = 0; k < 3; k++)
				face[i][k] = at[box_sides[s].corner[i]][k];
		add_face(bake, face, 4, box_sides[s].right, &looks[s]);
	}
}

/* ring: @sides corners around @at, across @axis, a flat side toward @ref */
static void
ring(
	const gdouble *at,
	const gdouble *axis,
	const gdouble *ref,
	gdouble        radius,
	guint          sides,
	gdouble        turn,
	gdouble        out[][3]
){
	gdouble u[3];
	gdouble v[3];
	guint i;
	guint k;
	/* the radius is to the flat sides, so that a square tube of radius 1 is 2 wide */
	gdouble r = radius / cos(G_PI / sides);

	for (k = 0; k < 3; k++)
		u[k] = ref[k] - dot3(ref, axis) * axis[k];
	unit3(u);
	cross3(axis, u, v);
	for (i = 0; i < sides; i++)
	{
		gdouble a = (turn / 180.0 + (2.0 * i + 1.0) / sides) * G_PI;

		for (k = 0; k < 3; k++)
			out[i][k] = at[k] + r * (cos(a) * u[k] + sin(a) * v[k]);
	}
}

/* reference: what an axis's flat side looks at: up, or the front when the
 * axis itself goes up */
static void
reference(
	const gdouble *axis,
	gdouble       *ref
){
	ref[0] = 0.0;
	ref[1] = (fabs(axis[1]) > 0.9) ? 0.0 : 1.0;
	ref[2] = (fabs(axis[1]) > 0.9) ? -1.0 : 0.0;
}

/*
 * add_tube:
 * @points: (array length=n_points): the middle line
 * @radii: one for each point
 * @looks: the sides, the end at the first point, the end at the last
 *
 * A pipe through some points with @sides flat sides; a cylinder or cone is
 * one with two points.  Rings at the bends lie halfway between the two
 * directions, so the pipe does not break there.
 */
static void
add_tube(
	Bake          *bake,
	gdouble        points[][3],
	const gdouble *radii,
	guint          n_points,
	guint          sides,
	gdouble        turn,
	const Look    *looks,
	const guint   *left_out
){
	g_autofree gdouble *mem = g_new0(gdouble, (gsize)n_points * MAX_SIDES * 3);
	gdouble (*rings)[MAX_SIDES][3] = (gdouble (*)[MAX_SIDES][3])mem;
	gdouble first[3];
	gdouble last[3];
	gdouble ref[3];
	guint p;
	guint i;
	guint k;

	for (k = 0; k < 3; k++)
	{
		first[k] = points[1][k] - points[0][k];
		last[k] = points[n_points - 1][k] - points[n_points - 2][k];
	}
	unit3(first);
	unit3(last);
	reference(first, ref);
	for (p = 0; p < n_points; p++)
	{
		gdouble in[3];
		gdouble out[3];
		gdouble axis[3];
		gdouble u[3];

		for (k = 0; k < 3; k++)
		{
			in[k] = (p > 0) ? points[p][k] - points[p - 1][k] : first[k];
			out[k] = (p + 1 < n_points) ? points[p + 1][k] - points[p][k] : last[k];
		}
		unit3(in);
		unit3(out);
		for (k = 0; k < 3; k++)
			axis[k] = in[k] + out[k];
		if (unit3(axis) < EPSILON)
			memcpy(axis, in, sizeof axis);
		ring(points[p], axis, ref, radii[p], sides, turn, rings[p]);
		/* carried on to the next point, so that the pipe does not twist */
		for (k = 0; k < 3; k++)
			u[k] = ref[k] - dot3(ref, axis) * axis[k];
		if (unit3(u) > EPSILON)
			memcpy(ref, u, sizeof ref);
	}
	for (p = 0; p + 1 < n_points && !left_out[0]; p++)
		for (i = 0; i < sides; i++)
		{
			guint j = (i + 1) % sides;
			gdouble face[4][3];
			gdouble right[3];

			for (k = 0; k < 3; k++)
			{
				face[0][k] = rings[p][i][k];
				face[1][k] = rings[p][j][k];
				face[2][k] = rings[p + 1][j][k];
				face[3][k] = rings[p + 1][i][k];
				right[k] = face[1][k] - face[0][k];
			}
			add_face(bake, face, 4, right, &looks[0]);
		}
	for (i = 1; i <= 2; i++)
	{
		const gdouble *axis = (i == 1) ? first : last;
		gdouble face[MAX_SIDES][3];
		gdouble up[3];
		gdouble right[3];
		gdouble from[3];

		if (left_out[i])
			continue;
		for (p = 0; p < sides; p++)
			memcpy(face[p], (i == 1) ? rings[0][sides - 1 - p] : rings[n_points - 1][p], sizeof face[p]);
		/* seen from outside, up is up; looking down, the front is below */
		for (k = 0; k < 3; k++)
			from[k] = (i == 1) ? axis[k] : -axis[k];
		reference(axis, up);
		if (up[1] < 0.5)
			up[2] = (from[1] < 0.0) ? 1.0 : -1.0;
		cross3(from, up, right);
		add_face(bake, face, sides, right, &looks[i]);
	}
}

/* add_recipe: a whole LrgMeshRecipe in one colour; its lengths are blocks */
static gboolean
add_recipe(
	Bake          *bake,
	const gchar   *file,
	const gdouble *at,
	const Look    *look,
	const gchar   *where,
	GError       **error
){
	g_autofree gchar *dir = g_path_get_dirname(bake->path);
	g_autofree gchar *path = g_build_filename(dir, file, NULL);
	g_autoptr(LrgMeshRecipe) recipe = lrg_mesh_recipe_new_from_file(path, error);
	g_autoptr(LrgMeshData) mesh = (recipe != NULL) ? lrg_mesh_recipe_build(recipe, error) : NULL;
	const gfloat *positions;
	const gfloat *normals;
	const guint32 *indices;
	guint32 first = bake->vertices->len;
	gsize n = 0;
	gsize n_normals = 0;
	gsize n_indices = 0;
	guint picture;
	gsize i;

	if (mesh == NULL)
	{
		g_prefix_error(error, "%s: ", where);
		return FALSE;
	}
	if (!lrg_mesh_data_has_attribute(mesh, LRG_MESH_ATTRIBUTE_NORMAL))
		lrg_mesh_data_compute_normals(mesh, 35.0f);
	positions = lrg_mesh_data_get_positions(mesh, &n);
	normals = lrg_mesh_data_get_normals(mesh, &n_normals);
	indices = lrg_mesh_data_get_indices(mesh, &n_indices);
	if (n == 0 || n_normals != n)
		return refuse(error, where, "the recipe makes no mesh");
	/* its surface has no picture of its own: one flat colour */
	picture = paint(bake, look, 4, 4, 0, 0);
	for (i = 0; i < n / 3; i++)
	{
		gdouble p[3];
		gdouble q[3];
		guint k;

		for (k = 0; k < 3; k++)
		{
			p[k] = positions[i * 3 + k] * bake->unit + at[k];
			q[k] = normals[i * 3 + k];
		}
		add_vertex(bake, p, q, picture, 0.5, 0.5, look->glow);
	}
	for (i = 0; i < n_indices; i++)
	{
		guint32 v = first + indices[i];

		g_array_append_val(bake->indices, v);
	}
	return TRUE;
}

/* ── parts ───────────────────────────────────────────────────────────── */

/* read_faces: the looks of a part's sides; `faces: {NAME: {...}}`, or
 * `NAME: none` to leave one out */
static gboolean
read_faces(
	Bake               *bake,
	YamlMapping        *m,
	const gchar *const *names,
	guint               n_names,
	Look               *looks,
	guint              *left_out,
	const gchar        *where,
	GError            **error
){
	static const gchar *const keys[] = { "tile", "area", "color", "bevel", "grain", "glow", NULL };
	YamlMapping *faces = yaml_mapping_get_mapping_member(m, "faces");
	guint i;
	guint k;

	if (faces == NULL)
		return !yaml_mapping_has_member(m, "faces") || refuse(error, where, "faces is a mapping");
	for (i = 0; i < yaml_mapping_get_size(faces); i++)
	{
		const gchar *name = yaml_mapping_get_key(faces, i);
		YamlMapping *f = yaml_mapping_get_mapping_member(faces, name);
		g_autofree gchar *at = g_strdup_printf("%s: %s", where, name);

		for (k = 0; k < n_names && g_strcmp0(names[k], name) != 0; k++)
			;
		if (k == n_names)
			return refuse(error, at, "there is no such face");
		if (f == NULL && g_strcmp0(yaml_mapping_get_string_member(faces, name), "none") == 0)
		{
			left_out[k] = TRUE;
			continue;
		}
		if (f == NULL)
			return refuse(error, at, "is none, or a mapping");
		if (!check_keys(f, keys, at, error) || !read_look(bake, f, &looks[k], at, error))
			return FALSE;
	}
	return TRUE;
}

/* add_part: one entry of parts:, once for each turn of `also:` */
static gboolean
add_part(
	Bake        *bake,
	YamlMapping *m,
	const gchar *where,
	GError     **error
){
	static const gchar *const keys[] = {
		"box", "top", "cylinder", "tube", "recipe", "at", "radius", "radius2", "sides", "turn", "also", "detail", "simple",
		"faces", "tile", "area", "color", "bevel", "grain", "glow", NULL
	};
	static const gchar *const kinds[] = { "box", "cylinder", "tube", "recipe" };
	static const gchar *const ends[] = { "side", "start", "end" };
	YamlSequence *also = yaml_mapping_get_sequence_member(m, "also");
	Look looks[6];
	guint left_out[6] = { FALSE, FALSE, FALSE, FALSE, FALSE, FALSE };
	gdouble radius = 1.0;
	gdouble sides = 8.0;
	gdouble turn = 0.0;
	gdouble radius2;
	const gchar *kind = NULL;
	guint i;
	guint t;

	if (!check_keys(m, keys, where, error))
		return FALSE;
	for (i = 0; i < G_N_ELEMENTS(kinds); i++)
		if (yaml_mapping_has_member(m, kinds[i]))
		{
			if (kind != NULL)
				return refuse(error, where, "is one of box, cylinder, tube and recipe, not two");
			kind = kinds[i];
		}
	if (kind == NULL)
		return refuse(error, where, "needs a box, cylinder, tube or recipe");

	/* 1. the look of all faces, then of each */
	memset(looks, 0, sizeof looks);
	looks[0].tile = -1;
	looks[0].color = WHITE;
	looks[0].bevel = 0.12;
	looks[0].grain = 0.04;
	if (!read_look(bake, m, &looks[0], where, error))
		return FALSE;
	for (i = 1; i < 6; i++)
		looks[i] = looks[0];
	if (!read_faces(bake, m, (*kind == 'b') ? side_names : ends, (*kind == 'b') ? 6 : 3, looks, left_out, where, error) ||
	    !number(m, "radius", 0.05, 64.0, &radius, where, error))
		return FALSE;
	radius2 = radius;
	if (!number(m, "radius2", 0.0, 64.0, &radius2, where, error) || !number(m, "sides", 3.0, MAX_SIDES, &sides, where, error) ||
	    !number(m, "turn", -360.0, 360.0, &turn, where, error))
		return FALSE;
	if (yaml_mapping_has_member(m, "also") && also == NULL)
		return refuse(error, where, "also is a list of degrees");

	/* 2. the shape, as it is and turned about the block's middle */
	for (t = 0; t <= (also != NULL ? yaml_sequence_get_length(also) : 0); t++)
	{
		gdouble degrees = 0.0;

		if (t > 0 && !scalar_number(yaml_sequence_get_element(also, t - 1), &degrees))
			return refuse(error, where, "also is a list of degrees");
		bake->cos_turn = cos(degrees * G_PI / 180.0);
		bake->sin_turn = sin(degrees * G_PI / 180.0);

		if (g_strcmp0(kind, "box") == 0)
		{
			gdouble box[6];
			gdouble top[4];

			if (!numbers(yaml_mapping_get_member(m, "box"), 6, box, "box", where, error))
				return FALSE;
			if (box[3] <= box[0] || box[4] <= box[1] || box[5] <= box[2])
				return refuse(error, where, "box is x0, y0, z0, x1, y1, z1, the second corner beyond the first");
			top[0] = box[0];
			top[1] = box[2];
			top[2] = box[3];
			top[3] = box[5];
			if (yaml_mapping_has_member(m, "top") && !numbers(yaml_mapping_get_member(m, "top"), 4, top, "top", where, error))
				return FALSE;
			if (top[2] < top[0] || top[3] < top[1])
				return refuse(error, where, "top is x0, z0, x1, z1 of the upper side");
			add_box(bake, box, top, looks, left_out);
		}
		else if (g_strcmp0(kind, "cylinder") == 0)
		{
			gdouble c[6];
			gdouble r[2];
			gdouble (*points)[3] = (gdouble (*)[3])c;

			if (!numbers(yaml_mapping_get_member(m, "cylinder"), 6, c, "cylinder", where, error))
				return FALSE;
			if (c[0] == c[3] && c[1] == c[4] && c[2] == c[5])
				return refuse(error, where, "cylinder is the middles of its two ends");
			r[0] = radius;
			r[1] = MAX(radius2, 1e-3);
			add_tube(bake, points, r, 2, (guint)sides, turn, looks, left_out);
		}
		else if (g_strcmp0(kind, "tube") == 0)
		{
			YamlSequence *list = yaml_mapping_get_sequence_member(m, "tube");
			guint n = (list != NULL) ? yaml_sequence_get_length(list) : 0;
			g_autofree gdouble *mem = NULL;
			g_autofree gdouble *r = NULL;

			if (n < 2 || n > 64)
				return refuse(error, where, "tube is a list of 2 to 64 points");
			mem = g_new0(gdouble, (gsize)n * 3);
			r = g_new0(gdouble, n);
			for (i = 0; i < n; i++)
			{
				if (!numbers(yaml_sequence_get_element(list, i), 3, mem + (gsize)i * 3, "a point of tube", where, error))
					return FALSE;
				r[i] = radius + (radius2 - radius) * i / (n - 1);
			}
			add_tube(bake, (gdouble (*)[3])mem, r, n, (guint)sides, turn, looks, left_out);
		}
		else
		{
			const gchar *file = yaml_mapping_get_string_member(m, "recipe");
			gdouble at[3];

			at[0] = bake->unit * 0.5;
			at[1] = 0.0;
			at[2] = bake->unit * 0.5;
			if (yaml_mapping_has_member(m, "at") && !numbers(yaml_mapping_get_member(m, "at"), 3, at, "at", where, error))
				return FALSE;
			if (file == NULL || !add_recipe(bake, file, at, &looks[0], where, error))
				return file != NULL ? FALSE : refuse(error, where, "recipe is the name of a file");
		}
	}
	return TRUE;
}

/* ── the texture and the file ────────────────────────────────────────── */

static gint
compare_pictures(
	gconstpointer a,
	gconstpointer b,
	gpointer      user_data
){
	GPtrArray *pictures = user_data;
	guint ia = *(const guint *)a;
	guint ib = *(const guint *)b;
	const Picture *pa = g_ptr_array_index(pictures, ia);
	const Picture *pb = g_ptr_array_index(pictures, ib);

	if (pa->h != pb->h)
		return pb->h - pa->h;
	if (pa->w != pb->w)
		return pb->w - pa->w;
	return (ia < ib) ? -1 : (ia > ib) ? 1 : 0;
}

/* pack: every picture into rows of one texture, the tallest first */
static gboolean
pack(
	Bake  *bake,
	gint  *out_width,
	gint  *out_height
){
	g_autofree guint *order = g_new(guint, bake->pictures->len);
	gint width;
	guint i;

	for (i = 0; i < bake->pictures->len; i++)
		order[i] = i;
	g_sort_array(order, bake->pictures->len, sizeof(guint), compare_pictures, bake->pictures);
	for (width = 32; width <= MAX_TEXTURE; width *= 2)
	{
		gint x = 0;
		gint y = 0;
		gint row = 0;
		gint height = 1;
		gboolean fits = TRUE;

		for (i = 0; i < bake->pictures->len && fits; i++)
		{
			Picture *pic = g_ptr_array_index(bake->pictures, order[i]);

			fits = pic->w + 2 * PAD <= width;
			if (x + pic->w + 2 * PAD > width)
			{
				x = 0;
				y += row;
				row = 0;
			}
			pic->x = x + PAD;
			pic->y = y + PAD;
			x += pic->w + 2 * PAD;
			row = MAX(row, pic->h + 2 * PAD);
		}
		while (height < y + row)
			height *= 2;
		if (fits && height <= width)
		{
			*out_width = width;
			*out_height = height;
			return TRUE;
		}
	}
	return FALSE;
}

/* rounded: numbers a compiler may not disagree about in the last bits */
static gfloat
rounded(
	gdouble v,
	gdouble steps
){
	gdouble r = floor(v * steps + 0.5) / steps;

	return (r == 0.0) ? 0.0f : (gfloat)r;
}

static GBytes *
write_glb(
	Bake        *bake,
	const gchar *name,
	GError     **error
){
	g_autoptr(LrgMeshData) mesh = lrg_mesh_data_new();
	g_autoptr(LrgGltfWriter) writer = lrg_gltf_writer_new();
	g_autoptr(LrgMaterial) material = lrg_material_new();
	g_autoptr(GrlImage) image = NULL;
	g_autofree Color *px = NULL;
	g_autofree gfloat *floats = NULL;
	gboolean glows = FALSE;
	gsize n = bake->vertices->len;
	gint width = 0;
	gint height = 0;
	guint index;
	gsize i;
	gint x;
	gint y;

	if (n == 0)
		return refuse(error, bake->path, "has no parts") ? NULL : NULL;
	if (!pack(bake, &width, &height))
		return refuse(error, bake->path, "its pictures do not fit into one texture") ? NULL : NULL;

	/* 1. the texture, each picture with its rim repeated around it */
	px = g_new0(Color, (gsize)width * (gsize)height);
	for (i = 0; i < bake->pictures->len; i++)
	{
		const Picture *pic = g_ptr_array_index(bake->pictures, i);

		for (y = -PAD; y < pic->h + PAD; y++)
			for (x = -PAD; x < pic->w + PAD; x++)
				px[(pic->y + y) * width + pic->x + x] = pic->px[CLAMP(y, 0, pic->h - 1) * pic->w + CLAMP(x, 0, pic->w - 1)];
	}
	for (i = 0; i < (gsize)width * (gsize)height; i++)
		px[i].a = 255;
	image = grl_image_new_from_pixels(width, height, GRL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8, (const guint8 *)px);

	/* 2. the mesh */
	floats = g_new(gfloat, n * 3);
	for (i = 0; i < n * 3; i++)
		floats[i] = rounded(g_array_index(bake->vertices, Vertex, i / 3).p[i % 3], 4096.0);
	lrg_mesh_data_add_vertices(mesh, floats, n * 3);
	lrg_mesh_data_set_indices(mesh, (const guint32 *)bake->indices->data, bake->indices->len);
	for (i = 0; i < n * 3; i++)
		floats[i] = rounded(g_array_index(bake->vertices, Vertex, i / 3).n[i % 3], 1024.0);
	lrg_mesh_data_set_normals(mesh, floats, n * 3);
	for (i = 0; i < n; i++)
	{
		const Vertex *v = &g_array_index(bake->vertices, Vertex, i);
		const Picture *pic = g_ptr_array_index(bake->pictures, v->picture);

		floats[i * 2] = rounded((pic->x + v->uv[0] * pic->w) / width, 65536.0);
		floats[i * 2 + 1] = rounded((pic->y + v->uv[1] * pic->h) / height, 65536.0);
		glows |= v->glow > 0.0;
	}
	lrg_mesh_data_set_uvs(mesh, floats, n * 2);
	/* the second coordinate says how much a part glows (the vertex stage of
	 * src/client/craft-client-models.c reads it) */
	for (i = 0; i < n; i++)
	{
		floats[i * 2] = rounded(g_array_index(bake->vertices, Vertex, i).glow, 256.0);
		floats[i * 2 + 1] = 0.0f;
	}
	if (glows)
		lrg_mesh_data_set_uv2(mesh, floats, n * 2);

	/* 3. the file */
	lrg_material_set_name(material, name);
	lrg_gltf_writer_set_nearest_filter(writer, TRUE);
	index = lrg_gltf_writer_add_mesh(writer, name, mesh, NULL);
	lrg_gltf_writer_set_material(writer, index, 0, material);
	lrg_gltf_writer_set_material_image(writer, material, LRG_MATERIAL_SLOT_ALBEDO, image);
	return lrg_gltf_writer_to_glb(writer, error);
}

static void
picture_free(
	gpointer data
){
	Picture *pic = data;

	g_free(pic->px);
	g_free(pic);
}

static void
bake_clear(
	Bake *bake
){
	if (bake->atlas_px != NULL)
		UnloadImageColors(bake->atlas_px);
	if (bake->atlas.data != NULL)
		UnloadImage(bake->atlas);
	g_free(bake->path);
	g_clear_pointer(&bake->colors, g_hash_table_unref);
	g_clear_pointer(&bake->vertices, g_array_unref);
	g_clear_pointer(&bake->indices, g_array_unref);
	g_clear_pointer(&bake->pictures, g_ptr_array_unref);
}

G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC(Bake, bake_clear)

/* how the item's picture is taken */
typedef struct
{
	gboolean wanted;
	gdouble  angle;      /* degrees, to which side the camera stands */
	gdouble  pitch;      /* degrees it looks down */
	gdouble  colors;
	gdouble  scale;      /* pixels to a block, 0: as large as fits */
} Icon;

/*
 * bake_model:
 * @path: a .mesh.yaml with parts:, or a plain LrgMeshRecipe
 * @atlas: the block atlas its tiles come from
 * @simple: the form for far away: without the parts marked `detail: true`,
 *   with those marked `simple: true`
 * @out_simpler: (out) (optional): whether there are such parts
 * @out_icon: (out) (optional): how its icon is taken
 *
 * Returns: (transfer full) (nullable): the GLB
 */
static GBytes *
bake_model(
	const gchar *path,
	const gchar *atlas,
	gboolean     simple,
	gboolean    *out_simpler,
	Icon        *out_icon,
	GError     **error
){
	static const gchar *const keys[] = { "version", "unit", "colors", "icon", "parts", NULL };
	static const gchar *const icon_keys[] = { "angle", "pitch", "colors", "scale", NULL };
	g_auto(Bake) bake = { 0 };
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) local = NULL;
	g_autofree gchar *base = g_path_get_basename(path);
	g_autofree gchar *name = g_strndup(base, strcspn(base, "."));
	Icon icon = { TRUE, 35.0, 25.0, 24.0, 0.0 };
	gboolean simpler = FALSE;
	YamlNode *root;
	YamlMapping *top;
	YamlMapping *colors;
	YamlMapping *im;
	YamlSequence *parts;
	guint i;

	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "%s: %s", path, local->message);
		return NULL;
	}
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	if (top == NULL)
	{
		refuse(error, path, "is no mapping");
		return NULL;
	}

	bake.path = g_strdup(path);
	bake.unit = 16.0;
	bake.density = simple ? TILE_PX / 2.0 : TILE_PX;   /* half the pixels far away: they flicker less */
	bake.cos_turn = 1.0;
	bake.colors = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	bake.vertices = g_array_new(FALSE, FALSE, sizeof(Vertex));
	bake.indices = g_array_new(FALSE, FALSE, sizeof(guint32));
	bake.pictures = g_ptr_array_new_with_free_func(picture_free);

	/* a plain recipe is a model of one part */
	if (!yaml_mapping_has_member(top, "parts"))
	{
		Look look = { -1, { 0, 0, 0, 0 }, WHITE, 0.0, 0.0, 0.0 };
		gdouble at[3] = { 8.0, 0.0, 8.0 };

		if (!add_recipe(&bake, base, at, &look, path, error))
			return NULL;
		if (out_simpler != NULL)
			*out_simpler = FALSE;
		if (out_icon != NULL)
			*out_icon = icon;
		return write_glb(&bake, name, error);
	}
	if (!check_keys(top, keys, path, error) || !number(top, "unit", 1.0, 1024.0, &bake.unit, path, error))
		return NULL;

	/* 1. the atlas and the colours by name */
	bake.atlas = LoadImage(atlas);
	if (bake.atlas.data == NULL || bake.atlas.width < TILE_PX)
	{
		refuse(error, atlas, "does not read as an image");
		return NULL;
	}
	bake.atlas_px = LoadImageColors(bake.atlas);
	bake.across = bake.atlas.width / TILE_PX;
	colors = yaml_mapping_get_mapping_member(top, "colors");
	for (i = 0; colors != NULL && i < yaml_mapping_get_size(colors); i++)
	{
		const gchar *key = yaml_mapping_get_key(colors, i);
		Color c;

		if (!color_of(&bake, yaml_mapping_get_string_member(colors, key), &c, path, error))
			return NULL;
		g_hash_table_replace(bake.colors, g_strdup(key), g_memdup2(&c, sizeof c));
	}

	/* 2. the icon */
	im = yaml_mapping_get_mapping_member(top, "icon");
	if (im == NULL && yaml_mapping_has_member(top, "icon"))
	{
		icon.wanted = FALSE;
		if (g_strcmp0(yaml_mapping_get_string_member(top, "icon"), "none") != 0)
		{
			refuse(error, path, "icon is none, or a mapping");
			return NULL;
		}
	}
	if (im != NULL && (!check_keys(im, icon_keys, path, error) || !number(im, "angle", -360.0, 360.0, &icon.angle, path, error) ||
	                   !number(im, "pitch", 0.0, 90.0, &icon.pitch, path, error) ||
	                   !number(im, "colors", 2.0, 256.0, &icon.colors, path, error) ||
	                   !number(im, "scale", 0.0, 64.0, &icon.scale, path, error)))
		return NULL;

	/* 3. the parts */
	parts = yaml_mapping_get_sequence_member(top, "parts");
	if (parts == NULL || yaml_sequence_get_length(parts) == 0 || yaml_sequence_get_length(parts) > MAX_PARTS)
	{
		refuse(error, path, "parts is a list of 1 to 512 parts");
		return NULL;
	}
	for (i = 0; i < yaml_sequence_get_length(parts); i++)
	{
		YamlNode *node = yaml_sequence_get_element(parts, i);
		YamlMapping *m = (yaml_node_get_node_type(node) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(node) : NULL;
		g_autofree gchar *where = g_strdup_printf("%s: part %u", path, i + 1);
		gboolean near_only;
		gboolean far_only;

		if (m == NULL)
		{
			refuse(error, where, "is no mapping");
			return NULL;
		}
		/* small things are left out far away, and one box can stand there for
		 * a dozen */
		near_only = yaml_mapping_has_member(m, "detail") && yaml_mapping_get_boolean_member(m, "detail");
		far_only = yaml_mapping_has_member(m, "simple") && yaml_mapping_get_boolean_member(m, "simple");
		if (near_only && far_only)
		{
			refuse(error, where, "is detail or simple, not both");
			return NULL;
		}
		simpler |= near_only || far_only;
		if (simple ? near_only : far_only)
			continue;
		if (!add_part(&bake, m, where, error))
			return NULL;
	}
	if (out_simpler != NULL)
		*out_simpler = simpler;
	if (out_icon != NULL)
		*out_icon = icon;
	return write_glb(&bake, name, error);
}

/*
 * crop:
 *
 * The icon out of a larger picture: its middle, from the top of the thing
 * down.  A sign is told by its plate, not by its post.
 */
static GrlImage *
crop(
	GrlImage *image
){
	const guint8 *px = grl_image_get_pixels(image, NULL);   /* RGBA, the baker's format */
	gint width = grl_image_get_width(image);
	gint height = grl_image_get_height(image);
	GrlRectangle region = { (gfloat)((width - TILE_PX) / 2), 0.0f, (gfloat)TILE_PX, (gfloat)TILE_PX };
	gint i;

	for (i = 0; i < width * height && px[i * 4 + 3] == 0; i++)
		;
	region.y = (gfloat)MIN(i / width, height - TILE_PX);
	return grl_image_from_region(image, &region);
}

/*
 * bake_icon:
 *
 * The 32 pixel picture of a model, as a PNG, taken by libregnum's sprite
 * baker: few colours, three steps of light, a dark line around it, like the
 * hand-made icons.
 */
static gboolean
bake_icon(
	const gchar *glb,
	const Icon  *icon,
	const gchar *png,
	GError     **error
){
	g_autoptr(LrgSpriteBaker) baker = lrg_sprite_baker_new();
	g_autoptr(LrgSpriteSheet) sheet = NULL;
	g_autoptr(GrlImage) image = NULL;
	gfloat angle = (gfloat)icon->angle;
	guint frame = (icon->scale > 0.0) ? TILE_PX * 6 : TILE_PX;

	if (!lrg_sprite_baker_set_model_file(baker, glb, error))
		return FALSE;
	lrg_sprite_baker_set_direction_angles(baker, &angle, 1);
	/* our models look to -Z */
	g_object_set(baker, "view", LRG_SPRITE_BAKER_VIEW_CUSTOM, "pitch", (gdouble)icon->pitch, "front", 180.0,
	             "frame-width", frame, "frame-height", frame, "pixels-per-unit", icon->scale, "margin", 1u, "palette-size", (guint)icon->colors,
	             "outline", LRG_PIXEL_OUTLINE_OUTER, "columns", 1u, "padding", 0u, NULL);
	sheet = lrg_sprite_baker_bake(baker, "icon", NULL, error);
	if (sheet == NULL)
		return FALSE;
	image = (icon->scale > 0.0) ? crop(lrg_sprite_baker_get_image(baker)) : g_object_ref(lrg_sprite_baker_get_image(baker));
	if (!grl_image_export(image, png))
	{
		refuse(error, png, "cannot be written");
		return FALSE;
	}
	return TRUE;
}

#ifndef CRAFT_BAKE_NO_MAIN

static gchar    *opt_out = NULL;
static gchar    *opt_atlas = NULL;
static gboolean  opt_no_icons = FALSE;
static gboolean  opt_quiet = FALSE;
static gboolean  opt_license = FALSE;
static gchar   **opt_files = NULL;

static const GOptionEntry entries[] = {
	{ "out", 'o', 0, G_OPTION_ARG_FILENAME, &opt_out, "Where the models go, icons/ below it (default data/models)", "DIR" },
	{ "atlas", 'a', 0, G_OPTION_ARG_FILENAME, &opt_atlas, "The block atlas (default data/textures/blocks.png)", "FILE" },
	{ "no-icons", 0, 0, G_OPTION_ARG_NONE, &opt_no_icons, "Make no item pictures", NULL },
	{ "quiet", 'q', 0, G_OPTION_ARG_NONE, &opt_quiet, "Say nothing unless something is wrong", NULL },
	{ "license", 0, 0, G_OPTION_ARG_NONE, &opt_license, "Print the license and exit", NULL },
	{ G_OPTION_REMAINING, 0, 0, G_OPTION_ARG_FILENAME_ARRAY, &opt_files, NULL, "[FILE...]" },
	{ NULL }
};

/* write_if_new: leaves an unchanged file alone, with its date */
static gboolean
write_if_new(
	const gchar *path,
	GBytes      *bytes,
	GError     **error
){
	g_autofree gchar *old = NULL;
	gsize old_size = 0;
	gsize size = 0;
	gconstpointer data = g_bytes_get_data(bytes, &size);

	if (g_file_get_contents(path, &old, &old_size, NULL) && old_size == size && memcmp(old, data, size) == 0)
		return TRUE;
	return g_file_set_contents(path, data, (gssize)size, error);
}

/* bake_file: the model, its simpler form and its icon */
static gboolean
bake_file(
	const gchar *path,
	const gchar *out,
	const gchar *atlas,
	GError     **error
){
	g_autofree gchar *base = g_path_get_basename(path);
	g_autofree gchar *name = g_strndup(base, strcspn(base, "."));
	g_autofree gchar *glb_name = g_strconcat(name, ".glb", NULL);
	g_autofree gchar *far_name = g_strconcat(name, ".far.glb", NULL);
	g_autofree gchar *png_name = g_strconcat(name, ".png", NULL);
	g_autofree gchar *glb = g_build_filename(out, glb_name, NULL);
	g_autofree gchar *far = g_build_filename(out, far_name, NULL);
	g_autofree gchar *icons = g_build_filename(out, "icons", NULL);
	g_autofree gchar *png = g_build_filename(icons, png_name, NULL);
	g_autoptr(GBytes) model = NULL;
	g_autoptr(GBytes) simple = NULL;
	gboolean simpler = FALSE;
	Icon icon;

	model = bake_model(path, atlas, FALSE, &simpler, &icon, error);
	if (model == NULL || !write_if_new(glb, model, error))
		return FALSE;
	if (simpler)
	{
		simple = bake_model(path, atlas, TRUE, NULL, NULL, error);
		if (simple == NULL || !write_if_new(far, simple, error))
			return FALSE;
	}
	if (icon.wanted && !opt_no_icons)
	{
		if (g_mkdir_with_parents(icons, 0755) != 0)
			return refuse(error, icons, "cannot be made");
		if (!bake_icon(glb, &icon, png, error))
			return FALSE;
	}
	if (!opt_quiet)
		g_print("%-24s %6" G_GSIZE_FORMAT " bytes%s\n", glb_name, g_bytes_get_size(model), simpler ? ", and a simpler form" : "");
	return TRUE;
}

int
main(
	int    argc,
	char **argv
){
	g_autoptr(GOptionContext) context = g_option_context_new("- bake models from text files");
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) files = g_ptr_array_new_with_free_func(g_free);
	g_autofree gchar *out = NULL;
	g_autofree gchar *atlas = NULL;
	gboolean failed = FALSE;
	guint i;

	g_option_context_add_main_entries(context, entries, NULL);
	g_option_context_set_summary(context,
		"Turns NAME.mesh.yaml into NAME.glb, a simpler NAME.far.glb and icons/NAME.png.\n"
		"Without files: everything in data/models/src.");
	g_option_context_set_description(context,
		"Examples:\n"
		"  craft-bake-models                                  all of the game's models\n"
		"  craft-bake-models data/models/src/fridge.mesh.yaml one of them\n"
		"  craft-bake-models -o mods/my_mod/models mods/my_mod/src/lamp.mesh.yaml\n"
		"\n"
		"docs/development/make-a-model.org shows how to write one.\n");
	if (!g_option_context_parse(context, &argc, &argv, &error))
	{
		g_printerr("craft-bake-models: %s\n", error->message);
		return 1;
	}
	if (opt_license)
	{
		g_print("craft-bake-models: AGPL-3.0-or-later, Copyright (C) 2026 Zach Podbielniak\n"
		        "https://www.gnu.org/licenses/agpl-3.0.html\n");
		return 0;
	}
	SetTraceLogLevel(LOG_WARNING);
	out = (opt_out != NULL) ? g_strdup(opt_out) : g_build_filename(craft_get_data_dir(), "models", NULL);
	atlas = (opt_atlas != NULL) ? g_strdup(opt_atlas) : g_build_filename(craft_get_data_dir(), "textures", "blocks.png", NULL);
	if (opt_files != NULL)
		for (i = 0; opt_files[i] != NULL; i++)
			g_ptr_array_add(files, g_strdup(opt_files[i]));
	else
	{
		g_autofree gchar *src = g_build_filename(craft_get_data_dir(), "models", "src", NULL);
		g_autoptr(GDir) dir = g_dir_open(src, 0, &error);
		const gchar *name;

		if (dir == NULL)
		{
			g_printerr("craft-bake-models: %s\n", error->message);
			return 1;
		}
		while ((name = g_dir_read_name(dir)) != NULL)
			if (g_str_has_suffix(name, ".mesh.yaml") && !g_str_has_prefix(name, "part-"))
				g_ptr_array_add(files, g_build_filename(src, name, NULL));
		g_ptr_array_sort_values(files, (GCompareFunc)g_strcmp0);
	}
	if (g_mkdir_with_parents(out, 0755) != 0)
	{
		g_printerr("craft-bake-models: cannot make %s\n", out);
		return 1;
	}
	for (i = 0; i < files->len; i++)
	{
		g_autoptr(GError) local = NULL;

		if (!bake_file(g_ptr_array_index(files, i), out, atlas, &local))
		{
			g_printerr("craft-bake-models: %s\n", local->message);
			failed = TRUE;
		}
	}
	return failed ? 1 : 0;
}

#endif /* CRAFT_BAKE_NO_MAIN */
