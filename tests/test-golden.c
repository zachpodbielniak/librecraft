/* test-golden.c - released world generators never change their terrain (0.67)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A world stores its generator's kind, and new chunks of an old world are
 * made by that kind for as long as the world lives.  A change to a
 * released kind would therefore leave a cliff where the old chunks end.
 * This suite pins the released kinds: it generates a spread of chunks and
 * compares a checksum of every block and state with the one recorded when
 * the kind was released.
 *
 * A mismatch means the change belongs in a new generator kind.  Do not
 * record a new checksum to make this pass.  The assertion of a kind just
 * added prints the checksum to record.
 */

#include "librecraft.h"

#include <string.h>

typedef struct
{
	const gchar *kind;
	const gchar *sum;
} Golden;

#define MARS_SUM "b228cfb3c37b62258f6f677f0ec19bcd314177673800c75cdd4d07962b0679f5"

static const Golden goldens[] = {
	{ "overworld", "c8225a0edfdf5feccae13f236871e1b92a31d0f596d6a33a3bb42083207674c7" },
	{ "overworld2", "a82875ae26a7954c8b0b390a218d05156c5b20d695ccf1f5ca27455357e68988" },
	{ "city", "0ee39d4a177e62975d2ce63752469d791f1153a90611dde5d4aac2488f5576c4" },
	{ "city2", "fc56dd01a03bf2898c64d45bcb8e207186f6c88d4509a8b121dc293d8ae7e77b" },
	{ "city3", "c67e42e097622fbe6c02ca3cf92e22ee4e89ce92f26e1f172f5ea4ec32838ddb" },
	{ "mainline2", "9c8d6de183f59c3a70a3cb57b39a72cb6b1af06262a5cd7ed8da9bdef8f52f9a" },
	{ "mainline", "04c48143af7f85ef65a12171717ba67eb9fc09e404b4209b80d294978e0276d2" },
	{ "overworld4", "c594ae66ca7da1c72aaea1e1aab968ed3f5f32d42db4dc0a871090c0ec6471bc" },
	{ "city4", "de3b06de490c2d5d2aba382e6205e395919fd2504ef57d4917f59e8e55a8e995" },
	{ "mainline3", "0d42848fc09cc77e6523d693cbcb677d8310041f6b79a9772879e4a8eaba23b9" },
	{ "overworld3", "75cb002c4fa41b44d0483521517eaf32f835db09439081d0a1924de83c78fb78" },
};

/* the chunk columns looked at: the origin town, its edge, a highway, a
 * neighbouring cell's settlement, open country in each direction */
static const gint columns[][2] = {
	{ 0, 0 }, { -1, -1 }, { 2, 1 }, { 4, 4 }, { 12, 0 }, { 32, 0 }, { 0, 32 }, { -33, 1 },
	{ 15, 16 }, { 47, -21 }, { -70, 38 }, { 101, 77 }
};

static gchar *
checksum_kind(
	const gchar *kind
){
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, &error);
	g_autoptr(CraftWorldGenerator) gen = NULL;
	g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
	guint i;

	g_assert_no_error(error);
	gen = craft_world_generator_new(reg, kind, craft_world_seed_from_string("librecraft"), -256, 511, &error);
	g_assert_no_error(error);
	for (i = 0; i < G_N_ELEMENTS(columns); i++)
	{
		gint surface = craft_world_generator_surface_height(gen, columns[i][0] * 32 + 16, columns[i][1] * 32 + 16) >> 5;
		gint cy;

		/* the surface, what stands on it, and one layer of caves and ores */
		for (cy = surface - 1; cy <= surface + 1; cy++)
		{
			g_autoptr(LrgVoxelChunk) c = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(gen), columns[i][0], cy, columns[i][1]);
			g_autofree guint8 *bytes = g_malloc(32 * 32 * 32 * 4);
			gsize n = 0;
			guint x;
			guint y;
			guint z;

			for (x = 0; x < 32; x++)
				for (y = 0; y < 32; y++)
					for (z = 0; z < 32; z++)
					{
						guint id = lrg_voxel_chunk_get(c, x, y, z);
						guint state = lrg_voxel_chunk_get_state(c, x, y, z);

						bytes[n++] = (guint8)(id & 0xffu);
						bytes[n++] = (guint8)(id >> 8);
						bytes[n++] = (guint8)(state & 0xffu);
						bytes[n++] = (guint8)(state >> 8);
					}
			g_checksum_update(sum, bytes, (gssize)n);
		}
	}
	return g_strdup(g_checksum_get_string(sum));
}

static void
test_kind(
	gconstpointer data
){
	const Golden *g = data;
	g_autofree gchar *sum = checksum_kind(g->kind);

	g_assert_cmpstr(sum, ==, g->sum);
}

/* Mars (0.80), its bases, landers and tubes with it: the same under every kind,
 * so once is enough */
static void
test_mars(void)
{
	static const gint spots[][2] = { { 0, 0 }, { 200, 240 }, { 80, 90 }, { 1400, -700 }, { -1086, 1086 }, { 0, 6400 }, { -103, 517 }, { 168, 0 } };
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, &error);
	g_autoptr(CraftWorldGenerator) gen = NULL;
	g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
	guint i;

	g_assert_no_error(error);
	gen = craft_world_generator_new(reg, "flat", 7, -256, 511, &error);
	g_assert_no_error(error);
	for (i = 0; i < G_N_ELEMENTS(spots); i++)
	{
		gint n;

		/* 3 x 3 chunks about each, from the bedrock to over the ground */
		for (n = 0; n < 9 * 5; n++)
		{
			g_autoptr(LrgVoxelChunk) c = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(gen), (spots[i][0] >> 5) + n % 3 - 1, n / 9,
			                                                          ((CRAFT_MARS_ORIGIN_Z + spots[i][1]) >> 5) + (n / 3) % 3 - 1);
			guint k;

			for (k = 0; k < 32 * 32 * 32; k++)
			{
				guint id = lrg_voxel_chunk_get(c, k % 32, (k / 32) % 32, k / 1024);
				guint state = lrg_voxel_chunk_get_state(c, k % 32, (k / 32) % 32, k / 1024);
				guint8 bytes[4];

				bytes[0] = (guint8)(id & 0xffu);
				bytes[1] = (guint8)(id >> 8);
				bytes[2] = (guint8)(state & 0xffu);
				bytes[3] = (guint8)(state >> 8);
				g_checksum_update(sum, bytes, 4);
			}
		}
	}
	g_assert_cmpstr(g_checksum_get_string(sum), ==, MARS_SUM);
}

/* The noise under every kind, also under the Deep, which no kind above
 * reaches: the values of libregnum 0.33, whatever the engine does now. */
static void
test_noise(void)
{
	g_autoptr(GChecksum) c = g_checksum_new(G_CHECKSUM_SHA256);
	gint i;

	for (i = 0; i < 20000; i++)
	{
		gfloat x = (gfloat)(i * 7919 % 200003 - 100000) * 0.013f;
		gfloat y = (gfloat)(i % 700 - 256) * 0.021f;
		gfloat z = (gfloat)((gint)((gint64)i * 104729 % 1000003) - 500000) * 0.0071f;
		gint32 q[2];

		q[0] = GINT32_TO_LE((gint32)(craft_noise_fbm2(x, z, 1 + i % 6, (guint32)i * 31u) * 1e6f));
		q[1] = GINT32_TO_LE((gint32)(craft_noise_fbm3(x, y, z, 1 + i % 6, (guint32)i * 31u) * 1e6f));
		g_checksum_update(c, (const guchar *)q, sizeof(q));
	}
	g_assert_cmpstr(g_checksum_get_string(c), ==, "a3a316408c316aa80e32877ba5b0436f5c91d8ce66b787eb6c47abf6e253c606");
}

/* (0.97) a village of the newest cities has a merchant's stall beside the
 * fuel buyer's; those of the older kinds, whose worlds there are, have not */
static void
test_village_stalls(
	gconstpointer data
){
	const gchar *kind = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgVoxelBlockRegistry) reg = craft_blocks_load(NULL, &error);
	g_autoptr(CraftWorldGenerator) gen = NULL;
	guint16 stall = lrg_voxel_block_registry_lookup(reg, "trade_stall");
	guint traders[3] = { 0, 0, 0 };
	gboolean found = FALSE;
	gint i;
	gint j;

	g_assert_no_error(error);
	gen = craft_world_generator_new(reg, kind, craft_world_seed_from_string("77"), -256, 511, &error);
	g_assert_no_error(error);
	for (i = -6; i <= 6 && !found; i++)
		for (j = -6; j <= 6 && !found; j++)
		{
			gint cx;
			gint cz;
			gint half;
			gint ground;
			gint x;
			gint z;

			if (g_strcmp0(craft_world_generator_settlement(gen, i * 1024 + 512, j * 1024 + 512, &cx, &cz, &half, &ground, NULL), "village") != 0)
				continue;
			found = TRUE;
			g_test_message("%s: a village at %d %d %d", kind, cx, ground, cz);
			/* the middle of it, whole chunks at a time */
			for (x = (cx - 16) >> 5; x <= (cx + 16) >> 5; x++)
				for (z = (cz - 16) >> 5; z <= (cz + 16) >> 5; z++)
				{
					g_autoptr(LrgVoxelChunk) c = lrg_voxel_generator_generate(LRG_VOXEL_GENERATOR(gen), x, (ground + 1) >> 5, z);
					guint k;

					for (k = 0; k < 32 * 32 * 32; k++)
						if (lrg_voxel_chunk_get(c, k % 32, (k / 32) % 32, k / 1024) == stall)
						{
							guint trader = lrg_voxel_chunk_get_state(c, k % 32, (k / 32) % 32, k / 1024) & 0xff;

							g_test_message("trader %u at %d %d", trader, x * 32 + (gint)(k % 32), z * 32 + (gint)(k / 1024));
							g_assert_cmpuint(trader, <, 3);
							traders[trader]++;
						}
				}
		}
	g_assert_true(found);
	g_assert_cmpuint(traders[0], ==, 1);
	g_assert_cmpuint(traders[1], ==, g_strcmp0(kind, "city3") == 0 ? 1 : 0);
}

int
main(
	int    argc,
	char **argv
){
	guint i;

	g_test_init(&argc, &argv, NULL);
	for (i = 0; i < G_N_ELEMENTS(goldens); i++)
	{
		g_autofree gchar *path = g_strdup_printf("/golden/%s", goldens[i].kind);

		g_test_add_data_func(path, &goldens[i], test_kind);
	}
	g_test_add_func("/golden/mars", test_mars);
	g_test_add_func("/golden/noise", test_noise);
	g_test_add_data_func("/golden/stalls/city2", "city2", test_village_stalls);
	g_test_add_data_func("/golden/stalls/city3", "city3", test_village_stalls);
	return g_test_run();
}
