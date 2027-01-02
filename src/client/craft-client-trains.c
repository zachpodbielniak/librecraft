/* craft-client-trains.c - railways (0.48): the track (rails, sleepers,
 * the ballast's shoulder), overhead lines, signal lamps and trains; riding
 * and driving them
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The server sends the whole network (RAILWAY) when it changes: each
 * piece of track as its start, heading and end, rebuilt here with the
 * same craft_rail_geom_make() it was laid with, and turned into one mesh
 * per piece (two rails on sleepers, and where the track climbs between
 * whole blocks, a ballast shoulder down to the ballast blocks).  Trains
 * come ten times a second (TRAINS): every car's middle and heading;
 * cars are drawn between the last two, so they glide rather than jump.
 *
 * A rider sits where their seat is in the car drawn; a driver's keys are
 * the throttle (forward and back), the brake (jump), the direction (X)
 * and the horn (H), sent as TRAIN_CONTROL ten times a second while they
 * change.  Sneak gets out.
 */

#include "craft-client-private.h"

#include <rlgl.h>

#include <math.h>
#include <string.h>

#define SEND_EVERY      (G_USEC_PER_SEC / 10)
#define DRAW_RANGE      (320.0)
#define RAIL_LIFT       (0.26)    /* the rail head above the ballast's top: where wheels run */
#define SLEEPER_STEP    (0.62)
#define WIRE_HEIGHT     (5.7)     /* the contact wire over the rails */
#define MAX_SEGS        (65536u)
#define MAX_KINDS       (64u)
#define MAX_TRAINS      (1024u)   /* the server's RAIL_MAX_TRAINS */
#define MAX_CARS        (32u)     /* the server's RAIL_MAX_CARS */
#define MAX_PIECE       (256.0)   /* longer than any piece the server lays (its limit is 128, the loader's 200) */
#define MAX_COORD       (3.0e7)   /* the world's edge, with room to spare */

typedef struct
{
	guint          id;
	CraftRailGeom  geom;
	gboolean       electrified;
	Model          model;
	gboolean       built;
	gdouble        mid[3];
} RailSeg;

typedef struct
{
	guint16  kind;
	guint32  fit;       /* what it is fitted with (0.76) */
	guint    hurt;      /* 0 to 100 */
	gboolean flipped;
	gdouble  pos[3];
	gdouble  prev[3];
	gdouble  yaw;
	gdouble  prev_yaw;
} Car;

typedef struct
{
	guint    id;
	guint16  flags;
	gdouble  speed;
	GArray  *cars;      /* (element-type Car) */
	gint64   at;        /* when the latest poses came */
	gint64   interval;  /* between the last two */
	gdouble  clack;     /* seconds to the next rail joint sound */
	gboolean horn_was;
} ClientTrain;

typedef struct
{
	Model    model;
	gboolean loaded;
	gboolean tried;
	gfloat   ext[3];    /* the model's extent along x, y, z */
	gfloat   centre[3];
	gfloat   minimum_y;
} TrainArt;

static void
seg_free(
	gpointer data
){
	RailSeg *s = data;

	if (s->built && IsWindowReady())
		UnloadModel(s->model);
	g_free(s);
}

static void
train_free(
	gpointer data
){
	ClientTrain *t = data;

	g_array_unref(t->cars);
	g_free(t);
}

/* ── setup ───────────────────────────────────────────────────────────── */

/**
 * craft_client_trains_init: (skip)
 * @self: a client
 *
 * Reads data/rolling-stock.yaml (models load when first drawn).
 */
void
craft_client_trains_init(
	CraftClient *self
){
	g_autoptr(GError) error = NULL;

	self->rolling_stock = craft_rolling_stock_table_load(NULL, &error);
	if (self->rolling_stock == NULL)
		g_message("librecraft: no trains: %s", error->message);
	self->trains = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, train_free);
	self->rail_segs = g_ptr_array_new_with_free_func(seg_free);
	self->rail_masts = g_array_new(FALSE, FALSE, sizeof(gint) * 3);
	self->rail_signals = g_array_new(FALSE, FALSE, sizeof(gint) * 5);
	self->train_models = g_new0(TrainArt, MAX_KINDS);
}

/**
 * craft_client_trains_set_mods: (skip)
 * @self: a client joining a server
 * @stock: (nullable): `a(ss)`: the mods whose cars the server's table has,
 *   in order, with their fingerprints
 *
 * Makes the table of rolling stock the server's (0.81): packets name cars
 * by their number in it.
 *
 * Returns: (transfer full) (nullable): why it cannot be; %NULL when it is
 */
gchar *
craft_client_trains_set_mods(
	CraftClient *self,
	GVariant    *stock
){
	CraftRollingStockTable *table;
	TrainArt *art = self->train_models;
	g_autoptr(GError) error = NULL;
	gsize n = (stock != NULL) ? g_variant_n_children(stock) : 0;
	CraftVehicleTable *vehicles;
	g_autoptr(CraftModHost) own = NULL;
	gsize i;

	/* the game's own table is there already, unless mods were added to it */
	if (n == 0 && !self->rolling_stock_modded)
		return NULL;
	table = craft_rolling_stock_table_load(NULL, &error);
	vehicles = craft_vehicle_table_load(NULL, NULL);
	for (i = 0; table != NULL && i < n; i++)
	{
		const gchar *id;
		const gchar *print;
		CraftMod *mod;
		g_autofree gchar *ours = NULL;

		g_variant_get_child(stock, i, "(&s&s)", &id, &print);
		/* found is enough: a mod switched off here still has its data */
		/* one's own world has them from where its server found them */
		if (self->integrated != NULL && own == NULL)
			own = craft_client_new_server_mods(self);
		mod = (own != NULL) ? craft_mod_host_find(own, id)
		      : (self->mods != NULL) ? craft_mod_host_find(self->mods, id) : NULL;
		if (mod == NULL)
		{
			craft_rolling_stock_table_free(table);
			craft_vehicle_table_free(vehicles);
			return g_strdup_printf("it has train cars of the mod %s, which is not installed here", id);
		}
		ours = craft_mod_dup_fixed_fingerprint(mod);
		if (g_strcmp0(ours, print) != 0)
		{
			craft_rolling_stock_table_free(table);
			craft_vehicle_table_free(vehicles);
			return g_strdup_printf("its mod %s has other train cars than yours: get the same version", id);
		}
		if (!craft_rolling_stock_table_add_dir(table, craft_mod_get_directory(mod), FALSE, &error) ||
		    (vehicles != NULL && !craft_vehicle_table_add_rooms(vehicles, craft_mod_get_directory(mod), &error)))
			g_clear_pointer(&table, craft_rolling_stock_table_free);
	}
	if (table == NULL)
	{
		craft_vehicle_table_free(vehicles);
		return g_strdup(error->message);
	}
	/* the rooms of those cars are vehicles; nothing of the last world is
	 * left that points into the old table */
	if (vehicles != NULL)
	{
		craft_vehicle_table_free(self->vehicle_table);
		self->vehicle_table = vehicles;
	}
	/* the models are kept by number: load them again as they are drawn */
	for (i = 0; art != NULL && i < MAX_KINDS; i++)
		if (art[i].loaded && IsWindowReady())
			UnloadModel(art[i].model);
	if (art != NULL)
		memset(art, 0, sizeof(TrainArt) * MAX_KINDS);
	craft_rolling_stock_table_free(self->rolling_stock);
	self->rolling_stock = table;
	self->rolling_stock_modded = n > 0;
	return NULL;
}

/**
 * craft_client_trains_reset: (skip)
 * @self: a client leaving a world
 */
void
craft_client_trains_reset(
	CraftClient *self
){
	if (self->rail_segs != NULL)
		g_ptr_array_set_size(self->rail_segs, 0);
	if (self->rail_masts != NULL)
		g_array_set_size(self->rail_masts, 0);
	if (self->rail_signals != NULL)
		g_array_set_size(self->rail_signals, 0);
	if (self->trains != NULL)
		g_hash_table_remove_all(self->trains);
	self->train = 0;
	self->train_driving = FALSE;
	self->train_throttle = 0.0;
	self->train_brake = 0.0;
	g_clear_pointer(&self->train_status, g_free);
	if (self->train_engine_on)
		craft_client_audio_set_engine(self, NULL, 0.0f, 1.0f);
	self->train_engine_on = FALSE;
}

/**
 * craft_client_trains_shutdown: (skip)
 * @self: a client whose window is still open
 */
void
craft_client_trains_shutdown(
	CraftClient *self
){
	TrainArt *art = self->train_models;
	guint i;

	craft_client_trains_reset(self);
	g_clear_pointer(&self->rail_segs, g_ptr_array_unref);
	g_clear_pointer(&self->rail_masts, g_array_unref);
	g_clear_pointer(&self->rail_signals, g_array_unref);
	g_clear_pointer(&self->trains, g_hash_table_unref);
	for (i = 0; art != NULL && i < MAX_KINDS; i++)
		if (art[i].loaded && IsWindowReady())
			UnloadModel(art[i].model);
	g_clear_pointer(&self->train_models, g_free);
	g_clear_pointer(&self->rolling_stock, craft_rolling_stock_table_free);
}

/* ── the track's meshes ──────────────────────────────────────────────── */

typedef struct
{
	GArray *v;    /* floats: x y z */
	GArray *n;    /* floats */
	GArray *c;    /* bytes: r g b a */
} Builder;

static void
put(
	Builder       *b,
	const gfloat  *p,
	const gfloat  *n,
	Color          col
){
	guchar rgba[4] = { col.r, col.g, col.b, col.a };

	g_array_append_vals(b->v, p, 3);
	g_array_append_vals(b->n, n, 3);
	g_array_append_vals(b->c, rgba, 4);
}

/* one quad, its corners counter-clockwise seen from outside */
static void
quad(
	Builder      *b,
	const gfloat *a,
	const gfloat *c1,
	const gfloat *c2,
	const gfloat *d,
	Color         col
){
	gfloat u[3] = { c1[0] - a[0], c1[1] - a[1], c1[2] - a[2] };
	gfloat w[3] = { d[0] - a[0], d[1] - a[1], d[2] - a[2] };
	gfloat n[3] = { u[1] * w[2] - u[2] * w[1], u[2] * w[0] - u[0] * w[2], u[0] * w[1] - u[1] * w[0] };
	gfloat l = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);

	if (l > 1e-9f)
	{
		n[0] /= l;
		n[1] /= l;
		n[2] /= l;
	}
	put(b, a, n, col);
	put(b, c1, n, col);
	put(b, c2, n, col);
	put(b, a, n, col);
	put(b, c2, n, col);
	put(b, d, n, col);
}

/* a box: a centre, its forward and right in x-z, half sizes along, across, up */
static void
box(
	Builder       *b,
	const gdouble *c,
	const gdouble *fwd,
	gdouble        along,
	gdouble        across,
	gdouble        lo,
	gdouble        hi,
	Color          top,
	Color          side
){
	gfloat p[8][3];
	gint i;
	/* right of forward (x, z): (-fz, fx) turned the other way is left; either works for a box */
	gdouble r[2] = { -fwd[1], fwd[0] };

	for (i = 0; i < 8; i++)
	{
		gdouble sa = (i & 1) ? along : -along;
		gdouble sc = (i & 2) ? across : -across;
		gdouble y = (i & 4) ? hi : lo;

		p[i][0] = (gfloat)(c[0] + fwd[0] * sa + r[0] * sc);
		p[i][1] = (gfloat)(c[1] + y);
		p[i][2] = (gfloat)(c[2] + fwd[1] * sa + r[1] * sc);
	}
	quad(b, p[4], p[6], p[7], p[5], top);   /* top */
	quad(b, p[0], p[1], p[3], p[2], side);  /* bottom */
	quad(b, p[0], p[4], p[5], p[1], side);
	quad(b, p[2], p[3], p[7], p[6], side);
	quad(b, p[0], p[2], p[6], p[4], side);
	quad(b, p[1], p[5], p[7], p[3], side);
}

/*
 * build_seg:
 *
 * The mesh of one piece, relative to its middle: sleepers every 0.62
 * blocks, two rails 1.5 apart along the curve, and under the sleepers,
 * where the rails are above a whole block, a ballast shoulder down to it.
 */
static void
build_seg(
	CraftClient *self,
	RailSeg     *seg
){
	const CraftRailLimits *lim = (self->rolling_stock != NULL) ? craft_rolling_stock_table_get_limits(self->rolling_stock) : NULL;
	gdouble gauge = (lim != NULL) ? lim->gauge : 1.5;
	Builder b;
	Mesh mesh;
	gdouble s;
	gdouble step;
	guint n;
	gint side;
	Color sleeper_top = { 92, 66, 44, 255 };
	Color sleeper_side = { 70, 50, 34, 255 };
	Color rail_top = { 196, 198, 206, 255 };
	Color rail_side = { 112, 104, 96, 255 };
	Color ballast_top = { 128, 126, 122, 255 };
	Color ballast_side = { 104, 102, 98, 255 };

	b.v = g_array_new(FALSE, FALSE, sizeof(gfloat));
	b.n = g_array_new(FALSE, FALSE, sizeof(gfloat));
	b.c = g_array_new(FALSE, FALSE, sizeof(guchar));
	craft_rail_geom_at(&seg->geom, seg->geom.length * 0.5, seg->mid, NULL);

	/* 1. sleepers, and the shoulder under them on a climb */
	for (s = SLEEPER_STEP * 0.5; s < seg->geom.length; s += SLEEPER_STEP)
	{
		gdouble p[3];
		gdouble h[2];
		gdouble c[3];
		gdouble lift;

		craft_rail_geom_at(&seg->geom, s, p, h);
		c[0] = p[0] - seg->mid[0];
		c[1] = p[1] - seg->mid[1];
		c[2] = p[2] - seg->mid[2];
		box(&b, c, h, 0.12, gauge * 0.5 + 0.45, 0.0, 0.12, sleeper_top, sleeper_side);
		lift = p[1] - floor(p[1] + 1e-6);
		if (lift > 0.02)
			box(&b, c, h, SLEEPER_STEP * 0.5 + 0.01, gauge * 0.5 + 0.7, -lift, 0.0, ballast_top, ballast_side);
	}

	/* 2. the rails: short straight lengths along the curve */
	n = (guint)CLAMP(ceil(seg->geom.length / (seg->geom.arc ? 0.5 : 4.0)), 1.0, 512.0);
	step = seg->geom.length / n;
	for (side = -1; side <= 1; side += 2)
	{
		guint i;

		for (i = 0; i < n; i++)
		{
			gdouble p0[3];
			gdouble p1[3];
			gdouble h0[2];
			gdouble h1[2];
			gdouble c[3];
			gdouble fwd[2];
			gdouble len;

			craft_rail_geom_at(&seg->geom, i * step, p0, h0);
			craft_rail_geom_at(&seg->geom, (i + 1) * step, p1, h1);
			p0[0] += -h0[1] * side * gauge * 0.5;
			p0[2] += h0[0] * side * gauge * 0.5;
			p1[0] += -h1[1] * side * gauge * 0.5;
			p1[2] += h1[0] * side * gauge * 0.5;
			fwd[0] = p1[0] - p0[0];
			fwd[1] = p1[2] - p0[2];
			len = sqrt(fwd[0] * fwd[0] + fwd[1] * fwd[1]);
			if (len < 1e-6)
				continue;
			fwd[0] /= len;
			fwd[1] /= len;
			c[0] = (p0[0] + p1[0]) * 0.5 - seg->mid[0];
			c[1] = (p0[1] + p1[1]) * 0.5 - seg->mid[1];
			c[2] = (p0[2] + p1[2]) * 0.5 - seg->mid[2];
			box(&b, c, fwd, len * 0.5 + 0.02, 0.045, 0.12, RAIL_LIFT, rail_top, rail_side);
		}
	}

	/* 3. into a mesh the GPU holds */
	memset(&mesh, 0, sizeof(mesh));
	mesh.vertexCount = (gint)(b.v->len / 3);
	mesh.triangleCount = mesh.vertexCount / 3;
	mesh.vertices = MemAlloc((guint)(b.v->len * sizeof(gfloat)));
	mesh.normals = MemAlloc((guint)(b.n->len * sizeof(gfloat)));
	mesh.colors = MemAlloc((guint)b.c->len);
	memcpy(mesh.vertices, b.v->data, b.v->len * sizeof(gfloat));
	memcpy(mesh.normals, b.n->data, b.n->len * sizeof(gfloat));
	memcpy(mesh.colors, b.c->data, b.c->len);
	g_array_unref(b.v);
	g_array_unref(b.n);
	g_array_unref(b.c);
	if (mesh.vertexCount == 0)
	{
		UnloadMesh(mesh);
		return;
	}
	UploadMesh(&mesh, FALSE);
	seg->model = LoadModelFromMesh(mesh);
	seg->built = TRUE;
}

/* ── packets ─────────────────────────────────────────────────────────── */

static void
railway_packet(
	CraftClient *self,
	GVariant    *body
){
	g_autoptr(GVariant) segs = g_variant_get_child_value(body, 0);
	g_autoptr(GVariant) masts = g_variant_get_child_value(body, 1);
	GVariantIter iter;
	guint id;
	gdouble v[10];
	gboolean live;
	gint m[3];

	g_ptr_array_set_size(self->rail_segs, 0);
	g_variant_iter_init(&iter, segs);
	while (self->rail_segs->len < MAX_SEGS &&
	       g_variant_iter_next(&iter, "(udddddddddb)", &id, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &live))
	{
		RailSeg *s = g_new0(RailSeg, 1);
		gdouble pa[3] = { v[0], v[1], v[2] };
		gdouble ha[2] = { v[3], v[4] };
		gdouble pb[3] = { v[5], v[6], v[7] };

		/* Fix: CWE-400 / CWE-835 resource exhaustion — a hostile server could send a piece with a
		 * huge (finite) length or far-off coordinates; build_seg() walks every sleeper along it.
		 * Refuse what the server's own limits could never lay. */
		if (fabs(pa[0]) > MAX_COORD || fabs(pa[1]) > MAX_COORD || fabs(pa[2]) > MAX_COORD ||
		    fabs(pb[0]) > MAX_COORD || fabs(pb[1]) > MAX_COORD || fabs(pb[2]) > MAX_COORD ||
		    !craft_rail_geom_make(pa, ha, pb, &s->geom) || s->geom.length > MAX_PIECE)
		{
			g_free(s);
			continue;
		}
		s->id = id;
		s->electrified = live;
		g_ptr_array_add(self->rail_segs, s);
	}
	g_array_set_size(self->rail_masts, 0);
	g_variant_iter_init(&iter, masts);
	while (self->rail_masts->len < MAX_SEGS && g_variant_iter_next(&iter, "(iii)", &m[0], &m[1], &m[2]))
		g_array_append_vals(self->rail_masts, m, 1);
}

static void
signals_packet(
	CraftClient *self,
	GVariant    *body
){
	g_autoptr(GVariant) list = g_variant_get_child_value(body, 0);
	GVariantIter iter;
	gint p[3];
	guchar facing;
	guchar aspect;

	g_array_set_size(self->rail_signals, 0);
	g_variant_iter_init(&iter, list);
	while (self->rail_signals->len < MAX_SEGS && g_variant_iter_next(&iter, "(iiiyy)", &p[0], &p[1], &p[2], &facing, &aspect))
	{
		gint row[5] = { p[0], p[1], p[2], facing & 3, aspect != 0 };

		g_array_append_vals(self->rail_signals, row, 1);
	}
}

static void
trains_packet(
	CraftClient *self,
	GVariant    *body
){
	g_autoptr(GVariant) list = g_variant_get_child_value(body, 0);
	g_autoptr(GHashTable) seen = g_hash_table_new(g_direct_hash, g_direct_equal);
	GVariantIter iter;
	GVariantIter *cars;
	guint id;
	guint16 flags;
	gdouble speed;
	gint64 now = g_get_monotonic_time();
	GHashTableIter hi;
	gpointer k;
	guint count = 0;

	g_variant_iter_init(&iter, list);
	while (g_variant_iter_next(&iter, "(uqda(qudddd))", &id, &flags, &speed, &cars))
	{
		ClientTrain *t;
		guint16 kind;
		guint32 fit;
		gdouble x;
		gdouble y;
		gdouble z;
		gdouble yaw;
		guint i = 0;
		gboolean fresh;

		/* Fix: CWE-770 allocation without limits — a hostile server could list millions of trains or
		 * cars; the server never has more than MAX_TRAINS trains of MAX_CARS cars, so drop the rest */
		if (++count > MAX_TRAINS || g_variant_iter_n_children(cars) > MAX_CARS)
		{
			g_variant_iter_free(cars);
			continue;
		}
		t = g_hash_table_lookup(self->trains, GUINT_TO_POINTER(id));
		if (t == NULL)
		{
			t = g_new0(ClientTrain, 1);
			t->id = id;
			t->cars = g_array_new(FALSE, TRUE, sizeof(Car));
			g_hash_table_insert(self->trains, GUINT_TO_POINTER(id), t);
		}
		fresh = (g_variant_iter_n_children(cars) != t->cars->len);
		if (fresh)
			g_array_set_size(t->cars, g_variant_iter_n_children(cars));
		while (i < t->cars->len && g_variant_iter_next(cars, "(qudddd)", &kind, &fit, &x, &y, &z, &yaw))
		{
			Car *c = &g_array_index(t->cars, Car, i++);

			if (fresh || c->kind != (kind & 0x7fffu))
			{
				c->prev[0] = x;
				c->prev[1] = y;
				c->prev[2] = z;
				c->prev_yaw = yaw;
			}
			else
			{
				/* where it was drawn last, so it glides on from there */
				memcpy(c->prev, c->pos, sizeof(c->prev));
				c->prev_yaw = c->yaw;
			}
			c->kind = kind & 0x7fffu;
			c->fit = fit & 0xffffffu;
			c->hurt = MIN(fit >> 24, 100u);
			c->flipped = (kind & 0x8000u) != 0;
			c->pos[0] = x;
			c->pos[1] = y;
			c->pos[2] = z;
			c->yaw = yaw;
		}
		g_variant_iter_free(cars);
		t->interval = (t->at > 0) ? CLAMP(now - t->at, G_USEC_PER_SEC / 40, G_USEC_PER_SEC / 2) : G_USEC_PER_SEC / 10;
		t->at = now;
		t->speed = speed;
		/* a horn sounded: once as it starts */
		if ((flags & 1) && !t->horn_was && t->cars->len > 0)
		{
			Car *c = &g_array_index(t->cars, Car, 0);
			const CraftRollingStock *rs = (self->rolling_stock != NULL) ? craft_rolling_stock_table_get(self->rolling_stock, c->kind) : NULL;

			craft_client_audio_play_named(self, (rs != NULL && rs->traction == CRAFT_TRACTION_STEAM) ? "steam_whistle" : "train_horn",
			                              c->pos, 1.0);
		}
		t->horn_was = (flags & 1) != 0;
		t->flags = flags;
		g_hash_table_add(seen, GUINT_TO_POINTER(id));
	}
	/* the trains not sent went out of range */
	g_hash_table_iter_init(&hi, self->trains);
	while (g_hash_table_iter_next(&hi, &k, NULL))
		if (!g_hash_table_contains(seen, k))
			g_hash_table_iter_remove(&hi);
}

/**
 * craft_client_trains_packet: (skip)
 * @self: a client
 * @type: RAILWAY, RAIL_SIGNALS, TRAINS, TRAIN_RIDE or TRAIN_STATE
 * @body: its body
 */
void
craft_client_trains_packet(
	CraftClient     *self,
	CraftPacketType  type,
	GVariant        *body
){
	if (self->trains == NULL)
		return;
	switch (type)
	{
	case CRAFT_PACKET_RAILWAY:
		railway_packet(self, body);
		break;
	case CRAFT_PACKET_RAIL_SIGNALS:
		signals_packet(self, body);
		break;
	case CRAFT_PACKET_TRAINS:
		trains_packet(self, body);
		break;
	case CRAFT_PACKET_TRAIN_RIDE:
		{
			guint id;
			guint car;
			guint seat;
			gboolean driving;

			g_variant_get(body, "(uuub)", &id, &car, &seat, &driving);
			if (id == 0 || !driving)
			{
				self->train_throttle = 0.0;
				self->train_brake = 0.0;
				self->train_horn = FALSE;
			}
			if (id == 0 && self->train_engine_on)
			{
				craft_client_audio_set_engine(self, NULL, 0.0f, 1.0f);
				self->train_engine_on = FALSE;
			}
			self->train = id;
			self->train_car = car;
			self->train_seat = seat;
			self->train_driving = driving;
			self->train_dismount_sent = FALSE;
			break;
		}
	case CRAFT_PACKET_TRAIN_STATE:
		{
			const gchar *status;

			g_variant_get(body, "(dddddd&s)", &self->train_dash[0], &self->train_dash[1], &self->train_dash[2],
			              &self->train_dash[3], &self->train_dash[4], &self->train_dash[5], &status);
			g_free(self->train_status);
			self->train_status = g_utf8_make_valid(status, (gssize)MIN(strlen(status), 160));
			break;
		}
	default:
		break;
	}
}

/* ── where a car is drawn ────────────────────────────────────────────── */

static gdouble
lerp_angle(
	gdouble a,
	gdouble b,
	gdouble t
){
	gdouble d = fmod(b - a + 540.0, 360.0) - 180.0;

	return a + d * t;
}

/* the moment this frame shows.  Every part of a train is where it was then: at
 * 14 blocks a second the doors, placed a little earlier than the car they
 * are in, hung beside it (0.121) */
static gint64 shown_at;

/**
 * craft_client_trains_frame: (skip)
 *
 * A new frame begins, before anybody asks where a car is.
 */
void
craft_client_trains_frame(void)
{
	shown_at = g_get_monotonic_time();
}

static void
car_now(
	ClientTrain *t,
	guint        index,
	gdouble     *pos,
	gdouble     *yaw
){
	Car *c = &g_array_index(t->cars, Car, index);
	gdouble f = CLAMP((gdouble)(((shown_at != 0) ? shown_at : g_get_monotonic_time()) - t->at) / (gdouble)MAX(t->interval, 1), 0.0, 1.0);

	pos[0] = c->prev[0] + (c->pos[0] - c->prev[0]) * f;
	pos[1] = c->prev[1] + (c->pos[1] - c->prev[1]) * f;
	pos[2] = c->prev[2] + (c->pos[2] - c->prev[2]) * f;
	*yaw = lerp_angle(c->prev_yaw, c->yaw, f);
}

/**
 * craft_client_trains_car_pose: (skip)
 * @self: a client
 * @train: a train
 * @car: which car of it
 * @pos: (out caller-allocates) (array fixed-size=3): its middle at the rail
 *   head, where it is drawn now
 * @yaw: (out): its heading, degrees
 *
 * Returns: whether the train is known here
 */
gboolean
craft_client_trains_car_pose(
	CraftClient *self,
	guint        train,
	guint        car,
	gdouble     *pos,
	gdouble     *yaw
){
	ClientTrain *t = (self->trains != NULL) ? g_hash_table_lookup(self->trains, GUINT_TO_POINTER(train)) : NULL;

	if (t == NULL || car >= t->cars->len)
		return FALSE;
	car_now(t, car, pos, yaw);
	return TRUE;
}

/**
 * craft_client_trains_foreach: (skip)
 * @self: a client
 * @func: (scope call): called for every car known here
 * @user_data: for @func
 *
 * Every car of every train the server told of (0.97).
 */
void
craft_client_trains_foreach(
	CraftClient        *self,
	CraftClientCarFunc  func,
	gpointer            user_data
){
	GHashTableIter iter;
	gpointer v;

	if (self->trains == NULL)
		return;
	g_hash_table_iter_init(&iter, self->trains);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		ClientTrain *t = v;
		guint i;

		for (i = 0; i < t->cars->len; i++)
		{
			const CraftRollingStock *rs = (self->rolling_stock != NULL)
			                              ? craft_rolling_stock_table_get(self->rolling_stock, g_array_index(t->cars, Car, i).kind) : NULL;
			gdouble pos[3];
			gdouble yaw;

			car_now(t, i, pos, &yaw);
			func(t->id, i, rs, pos, yaw, t->speed, user_data);
		}
	}
}

/**
 * craft_client_train_lights: (skip)
 * @self: a client
 * @train: a train
 *
 * Returns: which of its lights are on, #CraftTrainLights (0.127)
 */
guint
craft_client_train_lights(
	CraftClient *self,
	guint        train
){
	const ClientTrain *t = (self->trains != NULL) ? g_hash_table_lookup(self->trains, GUINT_TO_POINTER(train)) : NULL;

	return (t != NULL) ? ((guint)t->flags >> 8) & CRAFT_TRAIN_LIGHTS_ALL : 0;
}

/**
 * craft_client_train_switch: (skip)
 * @self: a client
 * @lights: the lights that are on, #CraftTrainLights
 * @turned: who drives sits in a cab that faces the train's back: their left is its right
 *
 * Returns: @lights after the keys pressed this frame
 */
guint
craft_client_train_switch(
	CraftClient *self,
	guint        lights,
	gboolean     turned
){
	if (craft_client_key_pressed(self, CRAFT_KEY_LIGHT_HEAD))
		lights ^= CRAFT_TRAIN_LIGHTS_HEAD;
	if (craft_client_key_pressed(self, CRAFT_KEY_LIGHT_LEFT))
		lights ^= turned ? CRAFT_TRAIN_LIGHTS_RIGHT : CRAFT_TRAIN_LIGHTS_LEFT;
	if (craft_client_key_pressed(self, CRAFT_KEY_LIGHT_RIGHT))
		lights ^= turned ? CRAFT_TRAIN_LIGHTS_LEFT : CRAFT_TRAIN_LIGHTS_RIGHT;
	if (craft_client_key_pressed(self, CRAFT_KEY_LIGHT_CARS))
	{
		/* off, inside, both, outside, and off again */
		gboolean in = (lights & CRAFT_TRAIN_LIGHTS_INSIDE) != 0;
		gboolean out = (lights & CRAFT_TRAIN_LIGHTS_OUTSIDE) != 0;

		lights &= ~(guint)(CRAFT_TRAIN_LIGHTS_INSIDE | CRAFT_TRAIN_LIGHTS_OUTSIDE);
		if (!out)
			lights |= CRAFT_TRAIN_LIGHTS_INSIDE | (in ? CRAFT_TRAIN_LIGHTS_OUTSIDE : 0);
		else if (in)
			lights |= CRAFT_TRAIN_LIGHTS_OUTSIDE;
	}
	return lights;
}

/* the light keys, for the train one drives or stands in */
static void
switch_lights(
	CraftClient *self,
	guint        train,
	gboolean     turned
){
	ClientTrain *t = (self->trains != NULL) ? g_hash_table_lookup(self->trains, GUINT_TO_POINTER(train)) : NULL;
	guint now = craft_client_train_lights(self, train);
	guint want = (t != NULL) ? craft_client_train_switch(self, now, turned) : now;

	if (want == now)
		return;
	craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_TRAIN_LIGHTS, "(uy)", train, (guchar)want));
	/* (at once: two presses in a row both count; the server's word follows) */
	t->flags = (guint16)((t->flags & 0xffu) | (want << 8));
	craft_client_audio_play_named(self, "click", NULL, 0.6);
}

/**
 * craft_client_trains_on_foot: (skip)
 * @self: a client whose player sits nowhere
 *
 * In a car of a train the light keys work as they do in its cab (0.127).
 */
void
craft_client_trains_on_foot(
	CraftClient *self
){
	guint train = self->dead ? 0 : craft_client_rv_train(self);

	if (train != 0)
		switch_lights(self, train, FALSE);
}

/**
 * craft_client_trains_lamps: (skip)
 * @self: a client
 * @func: (scope call): called for every lamp that is on: where it is, its
 *   heading and how far down it points (degrees), which one of
 *   #CraftTrainLights it is
 * @user_data: for @func
 */
void
craft_client_trains_lamps(
	CraftClient         *self,
	CraftClientLampFunc  func,
	gpointer             user_data
){
	GHashTableIter iter;
	gpointer v;

	if (self->trains == NULL || self->rolling_stock == NULL)
		return;
	g_hash_table_iter_init(&iter, self->trains);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		ClientTrain *t = v;
		guint on = ((guint)t->flags >> 8) & CRAFT_TRAIN_LIGHTS_ALL;
		gboolean back = (t->speed < -0.05);
		guint i;

		for (i = 0; on != 0 && i < t->cars->len; i++)
		{
			const CraftRollingStock *rs = craft_rolling_stock_table_get(self->rolling_stock, g_array_index(t->cars, Car, i).kind);
			gboolean flipped = g_array_index(t->cars, Car, i).flipped;
			gdouble pos[3];
			gdouble at[3];
			gdouble yaw;
			gdouble r;
			gint side;

			if (rs == NULL)
				continue;
			/* (@yaw is the way the train's front looks, whichever way the car is coupled) */
			car_now(t, i, pos, &yaw);
			if (flipped)
				yaw += 180.0;
			r = yaw * G_PI / 180.0;
			if ((on & CRAFT_TRAIN_LIGHTS_HEAD) && i == (back ? t->cars->len - 1 : 0))
			{
				gdouble way = back ? -1.0 : 1.0;

				at[0] = pos[0] - sin(r) * way * (rs->length * 0.5 + 0.2);
				at[1] = pos[1] + RAIL_LIFT + MIN(rs->height * 0.55, 2.2);
				at[2] = pos[2] - cos(r) * way * (rs->length * 0.5 + 0.2);
				func(at, yaw + (back ? 180.0 : 0.0), 3.0, CRAFT_TRAIN_LIGHTS_HEAD, user_data);
			}
			/* two in each car, a quarter of its length from the middle */
			for (side = -1; (on & CRAFT_TRAIN_LIGHTS_INSIDE) && (rs->room || rs->seats > 0) && side <= 1; side += 2)
			{
				at[0] = pos[0] - sin(r) * side * rs->length * 0.25;
				at[1] = pos[1] + RAIL_LIFT + rs->height * 0.6;
				at[2] = pos[2] - cos(r) * side * rs->length * 0.25;
				func(at, 0.0, 90.0, CRAFT_TRAIN_LIGHTS_INSIDE, user_data);
			}
			/* left is half the circle on: a heading of 0 looks to -z, its left is -x */
			for (side = -1; side <= 1; side += 2)
			{
				guint which = (side < 0) ? CRAFT_TRAIN_LIGHTS_LEFT : CRAFT_TRAIN_LIGHTS_RIGHT;
				gdouble out = rs->width * 0.5 + 0.25;

				at[0] = pos[0] + cos(r) * side * out;
				at[1] = pos[1] + RAIL_LIFT + rs->height * 0.8;
				at[2] = pos[2] - sin(r) * side * out;
				if (on & which)
					func(at, yaw - 90.0 * side, 9.0, which, user_data);
				if (on & CRAFT_TRAIN_LIGHTS_OUTSIDE)
				{
					at[1] = pos[1] + RAIL_LIFT + rs->height * 0.62;
					func(at, yaw - 90.0 * side, 60.0, CRAFT_TRAIN_LIGHTS_OUTSIDE, user_data);
				}
			}
		}
	}
}

/* a lamp's housing and its lens, bright: what shines is craft-client-floodlights.c's */
static void
draw_lamp(
	const gdouble *pos,
	gdouble        heading,
	gdouble        tilt,
	guint          which,
	gpointer       user_data
){
	CraftClient *self = user_data;
	gfloat big = (which == CRAFT_TRAIN_LIGHTS_OUTSIDE) ? 0.14f : 0.3f;
	Color lens = (which == CRAFT_TRAIN_LIGHTS_OUTSIDE) ? (Color){ 255, 214, 150, 255 } : (Color){ 244, 250, 255, 255 };

	(void)tilt;
	/* (the lamps inside are blocks; and the driver looks out over the headlight) */
	if (which == CRAFT_TRAIN_LIGHTS_INSIDE || (which == CRAFT_TRAIN_LIGHTS_HEAD && self->train_driving && !craft_client_photo_outside(self)))
		return;
	rlPushMatrix();
	rlTranslatef((gfloat)(pos[0] - self->origin[0]), (gfloat)(pos[1] - self->origin[1]), (gfloat)(pos[2] - self->origin[2]));
	rlRotatef((gfloat)heading, 0.0f, 1.0f, 0.0f);
	craft_client_draw_cube(self, (Vector3){ 0.0f, 0.0f, 0.06f }, big * 1.5f, big * 1.1f, 0.22f, (Color){ 46, 50, 56, 255 }, 0.8f);
	craft_client_draw_cube(self, (Vector3){ 0.0f, 0.0f, -0.07f }, big * 1.2f, big * 0.8f, 0.05f, lens, 1.0f);
	rlPopMatrix();
}

static TrainArt *
art_for(
	CraftClient *self,
	guint16      kind
){
	TrainArt *art = self->train_models;
	const CraftRollingStock *rs;
	g_autofree gchar *path = NULL;
	BoundingBox bb;

	if (art == NULL || kind >= MAX_KINDS || self->rolling_stock == NULL)
		return NULL;
	art += kind;
	if (art->tried)
		return art->loaded ? art : NULL;
	art->tried = TRUE;
	rs = craft_rolling_stock_table_get(self->rolling_stock, kind);
	if (rs == NULL || rs->model == NULL || !IsWindowReady())
		return NULL;
	path = g_build_filename(craft_get_data_dir(), "models", rs->model, NULL);
	if (!g_file_test(path, G_FILE_TEST_IS_REGULAR))
		return NULL;
	art->model = LoadModel(path);
	if (!IsModelValid(art->model))
	{
		g_message("librecraft: %s does not load; drawing a box instead", path);
		return NULL;
	}
	bb = GetModelBoundingBox(art->model);
	art->ext[0] = MAX(bb.max.x - bb.min.x, 1e-3f);
	art->ext[1] = MAX(bb.max.y - bb.min.y, 1e-3f);
	art->ext[2] = MAX(bb.max.z - bb.min.z, 1e-3f);
	art->centre[0] = (bb.min.x + bb.max.x) * 0.5f;
	art->centre[1] = (bb.min.y + bb.max.y) * 0.5f;
	art->centre[2] = (bb.min.z + bb.max.z) * 0.5f;
	art->minimum_y = bb.min.y;
	art->loaded = TRUE;
	return art;
}

/* a seat's place in a car drawn at pos, yaw (the server's seat_pos) */
static void
seat_at(
	const CraftRollingStock *rs,
	guint                    seat,
	const gdouble           *pos,
	gdouble                  yaw,
	gdouble                 *out
){
	gdouble along;

	if (rs->traction != CRAFT_TRACTION_NONE && seat == 0)
		along = rs->cab * rs->length;
	else
		along = (((seat + 0.5) / MAX(rs->seats, 1u)) - 0.5) * rs->length * 0.7;
	out[0] = pos[0] - sin(yaw * G_PI / 180.0) * along;
	out[1] = pos[1] + MIN(1.2, rs->height * 0.25);
	out[2] = pos[2] - cos(yaw * G_PI / 180.0) * along;
}

/* ── drawing ─────────────────────────────────────────────────────────── */

/* a turn of @radians about the X axis (raylib's column-major layout) */
static Matrix
rotate_x(
	gfloat radians
){
	Matrix m;
	gfloat c = cosf(radians);
	gfloat s = sinf(radians);

	memset(&m, 0, sizeof m);
	m.m0 = 1.0f;
	m.m5 = c;
	m.m6 = s;
	m.m9 = -s;
	m.m10 = c;
	m.m15 = 1.0f;
	return m;
}

/**
 * craft_client_trains_draw_track: (skip)
 * @self: a client in its 3D pass
 *
 * The track near the camera, the overhead line above the pieces it
 * feeds, the masts and the signals' lamps.
 */
void
craft_client_trains_draw_track(
	CraftClient *self
){
	gdouble cam[3];
	gdouble dir[3];
	guint i;

	if (self->rail_segs == NULL)
		return;
	craft_client_eye(self, cam, dir);
	for (i = 0; i < self->rail_segs->len; i++)
	{
		RailSeg *s = g_ptr_array_index(self->rail_segs, i);
		gdouble mid[3];
		gfloat l;

		craft_rail_geom_at(&s->geom, s->geom.length * 0.5, mid, NULL);
		if (fabs(mid[0] - cam[0]) > DRAW_RANGE + s->geom.length || fabs(mid[2] - cam[2]) > DRAW_RANGE + s->geom.length)
			continue;
		if (!s->built)
			build_seg(self, s);
		if (!s->built)
			continue;
		l = craft_client_light_at(self, mid[0], mid[1] + 0.5, mid[2], TRUE);
		craft_client_draw_model(self, &s->model, (Vector3){ (gfloat)(s->mid[0] - self->origin[0]), (gfloat)(s->mid[1] - self->origin[1]),
		                                                   (gfloat)(s->mid[2] - self->origin[2]) },
		                        0.0f, (Vector3){ 1.0f, 1.0f, 1.0f }, WHITE, l);
		/* the contact wire, and the catenary wire sagging above it */
		if (s->electrified)
		{
			gdouble t;
			gdouble step = s->geom.arc ? 2.0 : MAX(4.0, s->geom.length / 8.0);

			for (t = 0.0; t < s->geom.length - 1e-6; t += step)
			{
				gdouble a[3];
				gdouble b[3];
				gdouble t2 = MIN(s->geom.length, t + step);

				craft_rail_geom_at(&s->geom, t, a, NULL);
				craft_rail_geom_at(&s->geom, t2, b, NULL);
				DrawLine3D((Vector3){ (gfloat)(a[0] - self->origin[0]), (gfloat)(a[1] + WIRE_HEIGHT - self->origin[1]),
				                      (gfloat)(a[2] - self->origin[2]) },
				           (Vector3){ (gfloat)(b[0] - self->origin[0]), (gfloat)(b[1] + WIRE_HEIGHT - self->origin[1]),
				                      (gfloat)(b[2] - self->origin[2]) }, (Color){ 40, 36, 32, 255 });
				DrawLine3D((Vector3){ (gfloat)(a[0] - self->origin[0]), (gfloat)(a[1] + WIRE_HEIGHT + 0.9 - self->origin[1]),
				                      (gfloat)(a[2] - self->origin[2]) },
				           (Vector3){ (gfloat)(b[0] - self->origin[0]), (gfloat)(b[1] + WIRE_HEIGHT + 0.9 - self->origin[1]),
				                      (gfloat)(b[2] - self->origin[2]) }, (Color){ 60, 56, 50, 255 });
			}
		}
	}

	/* masts: a steel pole up past the wire, an arm out over the track */
	for (i = 0; self->rail_masts != NULL && i < self->rail_masts->len; i++)
	{
		gint *m = &g_array_index(self->rail_masts, gint, i * 3);
		gdouble base[3] = { m[0] + 0.5, m[1] + 1.0, m[2] + 0.5 };
		gdouble best = 30.0 * 30.0;
		gdouble over[3] = { base[0], base[1], base[2] };
		gdouble top;
		guint k;

		if (fabs(base[0] - cam[0]) > DRAW_RANGE || fabs(base[2] - cam[2]) > DRAW_RANGE)
			continue;
		for (k = 0; k < self->rail_segs->len; k++)
		{
			RailSeg *s = g_ptr_array_index(self->rail_segs, k);
			gdouble d;
			gdouble at;
			gdouble p[3];

			if (fabs(s->mid[0] - base[0]) > s->geom.length + 30.0 || fabs(s->mid[2] - base[2]) > s->geom.length + 30.0)
				continue;
			at = craft_rail_geom_project(&s->geom, base, &d);
			if (d * d < best)
			{
				best = d * d;
				craft_rail_geom_at(&s->geom, at, p, NULL);
				memcpy(over, p, sizeof(over));
			}
		}
		top = over[1] + WIRE_HEIGHT + 1.1;
		{
			Vector3 pole = { (gfloat)(base[0] - self->origin[0]), (gfloat)((base[1] + top) * 0.5 - self->origin[1]),
			                 (gfloat)(base[2] - self->origin[2]) };

			craft_client_draw_cube(self, pole, 0.3f, (gfloat)MAX(0.1, top - base[1]), 0.3f, (Color){ 46, 94, 58, 255 }, 1.0f);
			DrawCubeWires(pole, 0.3f, (gfloat)MAX(0.1, top - base[1]), 0.3f, (Color){ 30, 60, 38, 255 });
			DrawLine3D((Vector3){ (gfloat)(base[0] - self->origin[0]), (gfloat)(top - 0.2 - self->origin[1]), (gfloat)(base[2] - self->origin[2]) },
			           (Vector3){ (gfloat)(over[0] - self->origin[0]), (gfloat)(over[1] + WIRE_HEIGHT + 0.9 - self->origin[1]),
			                      (gfloat)(over[2] - self->origin[2]) }, (Color){ 46, 94, 58, 255 });
			DrawLine3D((Vector3){ (gfloat)(base[0] - self->origin[0]), (gfloat)(top - 1.0 - self->origin[1]), (gfloat)(base[2] - self->origin[2]) },
			           (Vector3){ (gfloat)(over[0] - self->origin[0]), (gfloat)(over[1] + WIRE_HEIGHT - self->origin[1]),
			                      (gfloat)(over[2] - self->origin[2]) }, (Color){ 46, 94, 58, 255 });
		}
	}

	/* signals: a lamp on the head's face, red or green */
	for (i = 0; self->rail_signals != NULL && i < self->rail_signals->len; i++)
	{
		static const gfloat facing[4][2] = { { 0.0f, -1.0f }, { 1.0f, 0.0f }, { 0.0f, 1.0f }, { -1.0f, 0.0f } };
		gint *g = &g_array_index(self->rail_signals, gint, i * 5);
		Vector3 lamp = { (gfloat)(g[0] + 0.5 + facing[g[3]][0] * 0.58 - self->origin[0]), (gfloat)(g[1] + 0.82 - self->origin[1]),
		                 (gfloat)(g[2] + 0.5 + facing[g[3]][1] * 0.58 - self->origin[2]) };

		if (fabs(g[0] - cam[0]) > DRAW_RANGE || fabs(g[2] - cam[2]) > DRAW_RANGE)
			continue;
		DrawSphere(lamp, 0.13f, g[4] ? (Color){ 60, 255, 90, 255 } : (Color){ 255, 50, 40, 255 });
	}
}

/*
 * draw_fittings:
 *
 * What an engine or a car is fitted with (0.76), drawn on it plainly in
 * steel: a plough before it, plates along it, a tank and a silencer on its
 * roof, spikes round it.  Each grows with its level.
 */
static void
draw_fittings(
	CraftClient             *self,
	const CraftRollingStock *rs,
	const Car               *c,
	const gdouble           *pos,
	gdouble                  yaw
){
	gfloat l = craft_client_light_at(self, pos[0], pos[1] + 1.5, pos[2], self->model_shader == NULL);
	gfloat hl = (gfloat)rs->length * 0.5f;
	gfloat hw = (gfloat)rs->width * 0.5f;
	gfloat h = (gfloat)rs->height;
	Color steel = (Color){ 96, 104, 112, 255 };
	Color dark = (Color){ 58, 64, 70, 255 };
	Color red = (Color){ 150, 44, 36, 255 };
	guint n[CRAFT_TRAIN_FITS];
	/* a kind's height is its tallest dome: its roof is lower, and how much differs.
	 * What stands on it reaches down into it */
	gfloat roof = h * 0.84f;
	guint i;
	gint side;

	for (i = 0; i < CRAFT_TRAIN_FITS; i++)
		n[i] = (c->fit >> (i * 2)) & 3u;
	rlPushMatrix();
	rlTranslatef((gfloat)(pos[0] - self->origin[0]), (gfloat)(pos[1] + RAIL_LIFT - self->origin[1]), (gfloat)(pos[2] - self->origin[2]));
	/* the car's own frame: its front towards -z */
	rlRotatef((gfloat)yaw, 0.0f, 1.0f, 0.0f);
	/* a plough: slabs narrowing to its point, in front of whichever end leads */
	for (i = 0; n[CRAFT_TRAIN_FIT_PLOUGH] > 0 && i < 4; i++)
	{
		gfloat deep = 0.35f + 0.1f * (gfloat)n[CRAFT_TRAIN_FIT_PLOUGH];
		gfloat high = 0.7f + 0.35f * (gfloat)n[CRAFT_TRAIN_FIT_PLOUGH];

		craft_client_draw_cube(self, (Vector3){ 0.0f, 0.1f + high * 0.5f * (1.0f - 0.18f * (gfloat)i), -hl - deep * ((gfloat)i + 0.5f) },
		         hw * 2.0f * (1.0f - 0.24f * (gfloat)i), high * (1.0f - 0.18f * (gfloat)i), deep, (i & 1) ? dark : steel, l);
	}
	for (side = -1; side <= 1; side += 2)
	{
		/* plates, one row for each level */
		for (i = 0; i < n[CRAFT_TRAIN_FIT_ARMOUR]; i++)
		{
			gint k;

			for (k = -2; k <= 2; k++)
				craft_client_draw_cube(self, (Vector3){ (gfloat)side * (hw + 0.05f), (rs->room ? 1.4f : 0.75f) + 0.95f * (gfloat)i, (gfloat)k * hl * 0.38f },
				         0.1f, 0.85f, hl * 0.34f, ((k + (gint)i) & 1) ? dark : steel, l);
		}
		/* shutters over the windows */
		if (n[CRAFT_TRAIN_FIT_SHUTTERS] > 0)
		{
			gint k;

			for (k = 0; k < 4; k++)
				craft_client_draw_cube(self, (Vector3){ (gfloat)side * (hw + 0.04f), h * 0.6f + 0.22f * (gfloat)k, 0.0f }, 0.07f, 0.13f,
				         hl * (0.9f + 0.3f * (gfloat)n[CRAFT_TRAIN_FIT_SHUTTERS]), steel, l);
		}
		/* spikes */
		for (i = 0; n[CRAFT_TRAIN_FIT_SPIKES] > 0 && i < 4 + 3 * n[CRAFT_TRAIN_FIT_SPIKES]; i++)
		{
			gfloat z = -hl * 0.9f + 1.8f * hl * (gfloat)i / (gfloat)(3 + 3 * n[CRAFT_TRAIN_FIT_SPIKES]);

			DrawCylinderEx((Vector3){ (gfloat)side * hw, 0.5f, z }, (Vector3){ (gfloat)side * (hw + 0.7f), 0.65f, z }, 0.09f, 0.0f, 5, steel);
		}
	}
	if (n[CRAFT_TRAIN_FIT_TANK] > 0)
	{
		gfloat r = 0.22f + 0.08f * (gfloat)n[CRAFT_TRAIN_FIT_TANK];

		DrawCylinderEx((Vector3){ hw * 0.4f, roof + r, hl * 0.2f }, (Vector3){ hw * 0.4f, roof + r, hl * 0.75f }, r, r, 10,
		               craft_client_shade(red, l));
		for (i = 0; i < 2; i++)
			craft_client_draw_cube(self, (Vector3){ hw * 0.4f, roof - 0.1f, hl * (0.3f + 0.35f * (gfloat)i) }, r * 1.6f, 0.6f, 0.15f, dark, l);
	}
	if (n[CRAFT_TRAIN_FIT_QUIET] > 0)
		DrawCylinderEx((Vector3){ -hw * 0.4f, roof + 0.1f, 0.0f }, (Vector3){ -hw * 0.4f, roof + 0.1f, 0.6f + 0.5f * (gfloat)n[CRAFT_TRAIN_FIT_QUIET] },
		               0.2f, 0.2f, 8, craft_client_shade(dark, l));
	/* the engine's own: louvres on its roof for each step up */
	for (i = 0; i < n[CRAFT_TRAIN_FIT_POWER] + n[CRAFT_TRAIN_FIT_SPEED]; i++)
		craft_client_draw_cube(self, (Vector3){ 0.0f, roof, -hl * 0.55f + 0.7f * (gfloat)i }, hw * 0.8f, 0.4f, 0.4f, (i & 1) ? dark : steel, l);
	rlPopMatrix();
}

/**
 * craft_client_trains_draw: (skip)
 * @self: a client in its 3D pass (models lit)
 *
 * Every train near the camera: each car's model fitted to its length,
 * width and height, standing on the rails; a derailed one lies tilted.
 */
void
craft_client_trains_draw(
	CraftClient *self
){
	GHashTableIter iter;
	gpointer v;

	if (self->trains == NULL || self->rolling_stock == NULL)
		return;
	g_hash_table_iter_init(&iter, self->trains);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		ClientTrain *t = v;
		guint i;

		for (i = 0; i < t->cars->len; i++)
		{
			Car *c = &g_array_index(t->cars, Car, i);
			const CraftRollingStock *rs = craft_rolling_stock_table_get(self->rolling_stock, c->kind);
			TrainArt *art = art_for(self, c->kind);
			gdouble pos[3];
			gdouble yaw;
			gfloat l;
			Color tint;
			gboolean inside = FALSE;

			if (rs == NULL)
				continue;
			/* 0.74: from inside a livable car one sees its room */
			if (rs->room && craft_client_rv_has_car(self, t->id, i, &inside) && inside)
				continue;
			car_now(t, i, pos, &yaw);
			/* a closed cab is not drawn around its own driver (a camera sees it) */
			if (!craft_client_photo_outside(self) && t->id == self->train && i == self->train_car && rs->traction != CRAFT_TRACTION_NONE &&
			    rs->traction != CRAFT_TRACTION_HAND && self->train_seat == 0)
				continue;
			if (c->fit != 0)
				draw_fittings(self, rs, c, pos, yaw);
			l = craft_client_light_at(self, pos[0], pos[1] + 1.5, pos[2], self->model_shader == NULL);
			tint = (Color){ (guchar)(rs->paint >> 16), (guchar)(rs->paint >> 8), (guchar)rs->paint, 255 };
			if (art != NULL)
			{
				/* the model is long along x: fitted to the car, its front turned to the car's heading */
				gfloat sx = (gfloat)rs->length / art->ext[0];
				gfloat sy = (gfloat)rs->height / art->ext[1];
				gfloat sz = (gfloat)rs->width / art->ext[2];
				gfloat rot = (gfloat)(yaw + (rs->flip ? 90.0 : 270.0));
				gfloat r = rot * (gfloat)G_PI / 180.0f;
				gfloat cx = art->centre[0] * sx;
				gfloat cz = art->centre[2] * sz;
				gfloat ox = cx * cosf(r) + cz * sinf(r);
				gfloat oz = -cx * sinf(r) + cz * cosf(r);
				Matrix keep = art->model.transform;

				if ((t->flags & 2) != 0)
					art->model.transform = rotate_x(14.0f * (gfloat)G_PI / 180.0f);
				craft_client_model_shader(self, &art->model);
				craft_client_draw_model(self, &art->model,
				            (Vector3){ (gfloat)(pos[0] - self->origin[0]) - ox,
				                       (gfloat)(pos[1] + RAIL_LIFT - self->origin[1]) - art->minimum_y * sy,
				                       (gfloat)(pos[2] - self->origin[2]) - oz },
				            rot, (Vector3){ sx, sy, sz }, tint, l);
				art->model.transform = keep;
			}
			else
			{
				/* no model: a box its size */
				gfloat r = (gfloat)(yaw * G_PI / 180.0);
				gboolean along_x = fabsf(sinf(r)) > 0.7f;
				Vector3 cbox = { (gfloat)(pos[0] - self->origin[0]), (gfloat)(pos[1] + RAIL_LIFT + rs->height * 0.5 - self->origin[1]),
				                 (gfloat)(pos[2] - self->origin[2]) };

				craft_client_draw_cube(self, cbox, along_x ? (gfloat)rs->length : (gfloat)rs->width, (gfloat)rs->height,
				         along_x ? (gfloat)rs->width : (gfloat)rs->length, (Color){ 120, 90, 70, 255 }, l);
			}
		}
	}
	/* (0.127) the lamps that are on */
	craft_client_trains_lamps(self, draw_lamp, self);
}

/* ── aiming at a car ─────────────────────────────────────────────────── */

/**
 * craft_client_trains_aim: (skip)
 * @self: a client
 * @eye: (array fixed-size=3): the eye
 * @dir: (array fixed-size=3): where it looks (unit)
 * @reach: the farthest
 * @train: (out): the train aimed at
 * @car: (out): its car
 *
 * Returns: whether a car is under the crosshair within @reach
 */
gboolean
craft_client_trains_aim(
	CraftClient   *self,
	const gdouble *eye,
	const gdouble *dir,
	gdouble        reach,
	guint         *train,
	guint         *car
){
	GHashTableIter iter;
	gpointer v;
	gdouble best = reach;
	gboolean found = FALSE;

	if (self->trains == NULL || self->rolling_stock == NULL)
		return FALSE;
	g_hash_table_iter_init(&iter, self->trains);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		ClientTrain *t = v;
		guint i;

		for (i = 0; i < t->cars->len; i++)
		{
			const CraftRollingStock *rs = craft_rolling_stock_table_get(self->rolling_stock, g_array_index(t->cars, Car, i).kind);
			gdouble pos[3];
			gdouble yaw;
			gdouble r;
			gdouble f[2];
			gdouble side[2];
			gdouble o[3];
			gdouble d[3];
			gdouble lo[3];
			gdouble hi[3];
			gdouble tmin = 0.0;
			gdouble tmax = best;
			gint a;
			gboolean inside = FALSE;

			/* 0.74: a livable car's blocks are aimed at instead */
			if (rs == NULL || (rs->room && craft_client_rv_has_car(self, t->id, i, &inside)))
				continue;
			car_now(t, i, pos, &yaw);
			r = yaw * G_PI / 180.0;
			f[0] = -sin(r);
			f[1] = -cos(r);
			side[0] = cos(r);
			side[1] = -sin(r);
			/* the ray in the car's own frame: along, up, across */
			o[0] = (eye[0] - pos[0]) * f[0] + (eye[2] - pos[2]) * f[1];
			o[1] = eye[1] - pos[1] - RAIL_LIFT;
			o[2] = (eye[0] - pos[0]) * side[0] + (eye[2] - pos[2]) * side[1];
			d[0] = dir[0] * f[0] + dir[2] * f[1];
			d[1] = dir[1];
			d[2] = dir[0] * side[0] + dir[2] * side[1];
			lo[0] = -rs->length * 0.5;
			hi[0] = rs->length * 0.5;
			lo[1] = 0.0;
			hi[1] = rs->height;
			lo[2] = -rs->width * 0.5;
			hi[2] = rs->width * 0.5;
			for (a = 0; a < 3; a++)
			{
				if (fabs(d[a]) < 1e-9)
				{
					if (o[a] < lo[a] || o[a] > hi[a])
						tmin = G_MAXDOUBLE;
					continue;
				}
				{
					gdouble t1 = (lo[a] - o[a]) / d[a];
					gdouble t2 = (hi[a] - o[a]) / d[a];

					tmin = MAX(tmin, MIN(t1, t2));
					tmax = MIN(tmax, MAX(t1, t2));
				}
			}
			if (tmin <= tmax && tmin < best)
			{
				best = tmin;
				*train = t->id;
				*car = i;
				found = TRUE;
			}
		}
	}
	return found;
}

/**
 * craft_client_horde_hud: (skip)
 * @self: a client
 * @scale: the HUD's scale
 *
 * How close what follows the train is (0.76): a bar at the top, green to
 * red, with how long is left at this rate.
 */
void
craft_client_horde_hud(
	CraftClient *self,
	gint         scale
){
	gint w = 120 * scale;
	gint h = 5 * scale;
	gint x = self->width / 2 - w / 2;
	gint fs = 9 * scale;
	gint y = 8 * scale + fs;
	gdouble c = self->horde_close / 100.0;
	Color bar;
	g_autofree gchar *line = NULL;

	/* a server that stopped telling, or an operator who turned it off */
	if (self->horde_at == 0 || g_get_monotonic_time() - self->horde_at > 5 * G_USEC_PER_SEC)
		return;
	bar = (c < 0.5) ? (Color){ 120, 190, 110, 255 } : (c < 0.75) ? (Color){ 230, 190, 80, 255 } : (Color){ 225, 80, 60, 255 };
	if (self->horde_here)
		line = g_strdup("The horde is here");
	else if (self->horde_left > 0 && self->horde_left < 60)
		line = g_strdup_printf("Horde: %u s away", self->horde_left);
	else if (self->horde_left > 0)
		line = g_strdup_printf("Horde: %u min away", (self->horde_left + 30) / 60);
	else
		line = g_strdup(self->horde_close > 0 ? "Horde: falling behind" : "Horde: out of sight");
	DrawText(line, x + 1, y - fs - 2 * scale + 1, fs, (Color){ 0, 0, 0, 170 });
	DrawText(line, x, y - fs - 2 * scale, fs, bar);
	DrawRectangle(x - 1, y - 1, w + 2, h + 2, (Color){ 0, 0, 0, 170 });
	/* it blinks once they are there */
	if (!self->horde_here || (g_get_monotonic_time() / 400000) % 2 == 0)
		DrawRectangle(x, y, (gint)(w * c), h, bar);
}

/* ── riding and driving ──────────────────────────────────────────────── */

/**
 * craft_client_trains_update: (skip)
 * @self: a client
 * @dt: seconds since the last frame
 *
 * A rider sits in their seat; a driver works the controls and hears the
 * engine.
 *
 * Returns: whether the player rides a train (and so does not walk)
 */
gboolean
craft_client_trains_update(
	CraftClient *self,
	gdouble      dt
){
	ClientTrain *t;
	const CraftRollingStock *rs;
	gint64 now = g_get_monotonic_time();
	gboolean keys = !self->chat_open && !self->inventory_open && !self->paused;
	gdouble pos[3];
	gdouble yaw;
	GHashTableIter iter;
	gpointer v;

	/* rail joints click under nearby moving trains */
	if (self->trains != NULL)
	{
		g_hash_table_iter_init(&iter, self->trains);
		while (g_hash_table_iter_next(&iter, NULL, &v))
		{
			ClientTrain *ct = v;
			gdouble p[3];
			gdouble y2;

			if (fabs(ct->speed) < 1.0 || ct->cars->len == 0)
				continue;
			ct->clack -= dt;
			if (ct->clack > 0.0)
				continue;
			ct->clack = MAX(0.15, 12.0 / fabs(ct->speed));
			car_now(ct, ct->cars->len / 2, p, &y2);
			craft_client_audio_play_named(self, "rail_clack", p, 0.9 + 0.2 * MIN(fabs(ct->speed) / 28.0, 1.0));
		}
	}

	/* and from such a car into the cab: not with a scope to look through, which
	 * a controller has on the same button */
	if (self->train == 0 && self->vehicle == 0 && keys && !self->dead && !(self->holds_scope && craft_pad_pressed(self->pad, CRAFT_KEY_ZOOM)) &&
	    craft_client_key_pressed(self, CRAFT_KEY_GO_INSIDE) &&
	    craft_client_rv_in_car(self))
		craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 1));
	if (self->train == 0 || self->trains == NULL || self->rolling_stock == NULL)
		return FALSE;
	t = g_hash_table_lookup(self->trains, GUINT_TO_POINTER(self->train));
	if (t == NULL || self->train_car >= t->cars->len)
	{
		/* not sent yet: stay put */
		self->on_ground = TRUE;
		memset(self->vel, 0, sizeof(self->vel));
		return TRUE;
	}
	rs = craft_rolling_stock_table_get(self->rolling_stock, g_array_index(t->cars, Car, self->train_car).kind);
	if (rs == NULL)
		return TRUE;
	car_now(t, self->train_car, pos, &yaw);
	seat_at(rs, self->train_seat, pos, yaw, self->pos);
	self->pos[1] += RAIL_LIFT;
	self->on_ground = TRUE;
	memset(self->vel, 0, sizeof(self->vel));

	craft_client_chase_frame(self, dt, keys);
	/* into the car behind, without setting foot on the ground (0.121) */
	if (keys && craft_client_key_pressed(self, CRAFT_KEY_GO_INSIDE) && !self->train_dismount_sent)
	{
		craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 1));
		self->train_dismount_sent = TRUE;
		self->going_in = now;
	}
	/* sneak: out */
	if (keys && craft_client_key_pressed(self, CRAFT_KEY_SNEAK) && !self->train_dismount_sent)
	{
		craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 0));
		self->train_dismount_sent = TRUE;
	}
	if (!self->train_driving)
		return TRUE;
	if (keys)
		switch_lights(self, self->train, g_array_index(t->cars, Car, self->train_car).flipped);

	/* the driver's controls */
	{
		gdouble throttle = self->train_throttle;
		gdouble brake = keys && craft_client_key_down(self, CRAFT_KEY_JUMP) ? 1.0 : 0.0;
		gboolean backwards = self->train_backwards;
		gboolean horn = keys && craft_client_key_down(self, CRAFT_KEY_HORN);

		if (keys && craft_client_key_down(self, CRAFT_KEY_FORWARD))
			throttle = MIN(1.0, throttle + 0.6 * dt);
		if (keys && craft_client_key_down(self, CRAFT_KEY_BACK))
			throttle = MAX(0.0, throttle - 0.9 * dt);
		if (keys && craft_client_key_pressed(self, CRAFT_KEY_TRAIN_REVERSE) && fabs(self->train_dash[0]) < 0.2)
			backwards = !backwards;
		if (throttle != self->train_throttle || brake != self->train_brake || backwards != self->train_backwards ||
		    horn != self->train_horn || now - self->train_sent >= G_USEC_PER_SEC)
		{
			if (now - self->train_sent >= SEND_EVERY || backwards != self->train_backwards || horn != self->train_horn)
			{
				self->train_sent = now;
				craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_TRAIN_CONTROL, "(uddyb)", self->train, throttle,
				                                                brake, (guchar)(backwards ? 1 : 0), horn));
				self->train_horn = horn;
				self->train_backwards = backwards;
			}
		}
		self->train_throttle = throttle;
		self->train_brake = brake;
	}

	/* (0.51) a driven engine hums in the pad */
	if (self->train_throttle > 0.05 && craft_config_get_boolean(self->config, "client.controls.pad.rumble") && now - self->train_sent < SEND_EVERY)
		craft_pad_rumble(self->pad, 0.0, 0.15 + 0.25 * self->train_throttle, 150);
	/* the engine: louder with the throttle, higher with speed */
	if (rs->sound != NULL)
	{
		craft_client_audio_set_engine(self, rs->sound, (gfloat)(0.45 + 0.55 * self->train_throttle),
		                              (gfloat)(0.8 + 0.7 * MIN(fabs(self->train_dash[0]) / MAX(rs->max_speed, 1.0), 1.2)));
		self->train_engine_on = TRUE;
	}
	return TRUE;
}

/* a key's pad button name, "?" without one */
static const gchar *
glyph_or(
	CraftClient *self,
	CraftKey     key
){
	const gchar *g = craft_pad_glyph(self->pad, key);

	return (g != NULL) ? g : "?";
}

/* the lights that are on and what switches them, for the driver (0.127) */
static void
lights_hud(
	CraftClient *self,
	GString     *out,
	gboolean     turned
){
	static const CraftKey keys[4] = { CRAFT_KEY_LIGHT_HEAD, CRAFT_KEY_LIGHT_CARS, CRAFT_KEY_LIGHT_LEFT, CRAFT_KEY_LIGHT_RIGHT };
	static const gchar *const names[4] = { "headlights", "cars", "left", "right" };
	guint on = craft_client_train_lights(self, self->train);
	guint i;

	g_string_append(out, "\nlights:");
	for (i = 0; i < 4; i++)
	{
		guint bit = (i == 0) ? CRAFT_TRAIN_LIGHTS_HEAD : ((i == 2) != turned) ? CRAFT_TRAIN_LIGHTS_LEFT : CRAFT_TRAIN_LIGHTS_RIGHT;
		const gchar *state = (on & bit) ? "on" : "off";
		g_autofree gchar *key = craft_config_get_string(self->config, craft_client_key_option(keys[i]));

		if (i == 1)
			state = (on & CRAFT_TRAIN_LIGHTS_INSIDE) ? ((on & CRAFT_TRAIN_LIGHTS_OUTSIDE) ? "in and out" : "inside")
			        : (on & CRAFT_TRAIN_LIGHTS_OUTSIDE) ? "outside" : "off";
		g_string_append_printf(out, "   %s %s %s", craft_pad_connected(self->pad) ? glyph_or(self, keys[i])
		                       : g_strcmp0(key, "COMMA") == 0 ? "," : g_strcmp0(key, "PERIOD") == 0 ? "." : key, names[i], state);
	}
}

/**
 * craft_client_trains_hud: (skip)
 * @self: a client
 *
 * Returns: (transfer full) (nullable): a rider's dashboard (two lines for
 *   a driver: the gauges, then the controls), %NULL on foot
 */
gchar *
craft_client_trains_hud(
	CraftClient *self
){
	GString *out;
	ClientTrain *t;
	const CraftRollingStock *rs = NULL;

	if (self->train == 0)
		return NULL;
	t = (self->trains != NULL) ? g_hash_table_lookup(self->trains, GUINT_TO_POINTER(self->train)) : NULL;
	if (t != NULL && self->train_car < t->cars->len && self->rolling_stock != NULL)
		rs = craft_rolling_stock_table_get(self->rolling_stock, g_array_index(t->cars, Car, self->train_car).kind);
	out = g_string_new(rs != NULL ? rs->label : "Train");
	g_string_append_printf(out, "  %.1f blocks/s", fabs(self->train_dash[0]));
	if (self->train_driving)
	{
		g_string_append_printf(out, "  throttle %.0f%%  brake %.0f%%  %s", self->train_dash[1] * 100.0, self->train_dash[2] * 100.0,
		                       self->train_backwards ? "backwards" : "forwards");
		if (self->train_dash[3] >= 0.0)
			g_string_append_printf(out, "  %s %.0f%%", (rs != NULL && rs->traction == CRAFT_TRACTION_STEAM) ? "fire" : "fuel",
			                       self->train_dash[3] * 100.0);
		if (self->train_dash[4] >= 0.0)
			g_string_append_printf(out, "  water %.0f%%", self->train_dash[4] * 100.0);
		if (self->train_dash[5] >= 0.0)
			g_string_append_printf(out, "  %s %.0f%%", (rs != NULL && rs->traction == CRAFT_TRACTION_BATTERY) ? "battery" : "line",
			                       self->train_dash[5] * 100.0);
	}
	if (self->train_status != NULL && *self->train_status != '\0')
		g_string_append_printf(out, "  (%s)", self->train_status);
	/* Fix: CWE-125 - the car is the server's word, and a train may come without any */
	if (self->train_driving && t != NULL && self->train_car < t->cars->len)
		lights_hud(self, out, g_array_index(t->cars, Car, self->train_car).flipped);
	if (self->train_driving && craft_pad_connected(self->pad))
		g_string_append_printf(out, "\nleft stick throttle   %s brake   %s direction   %s horn   %s view   %s into the train   %s get out",
		                       glyph_or(self, CRAFT_KEY_JUMP), glyph_or(self, CRAFT_KEY_TRAIN_REVERSE),
		                       glyph_or(self, CRAFT_KEY_HORN), glyph_or(self, CRAFT_KEY_DRIVE_VIEW),
		                       glyph_or(self, CRAFT_KEY_GO_INSIDE), glyph_or(self, CRAFT_KEY_SNEAK));
	else if (self->train_driving)
	{
		/* (their own keys for the two new ones, 0.121) */
		g_autofree gchar *view = craft_config_get_string(self->config, "client.controls.keys.drive_view");
		g_autofree gchar *in = craft_config_get_string(self->config, "client.controls.keys.go_inside");

		g_string_append_printf(out, "\nW/S throttle   Space brake   X direction   H horn   %s view   %s into the train   Shift get out", view, in);
	}
	else
		g_string_append(out, "\nShift get out");
	return g_string_free(out, FALSE);
}
