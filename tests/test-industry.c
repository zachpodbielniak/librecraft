/* test-industry.c - the oil chain of 0.26: tables, the distillation
 * column, the cracker, the chemical plant, the disposal well, shale plays
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Plants are driven without a world (no tick context): they take fluid
 * through CraftFluidHandler, get power through craft_power_device_settle()
 * as a region's solver would give it, and tick.  Pushing into pipes, the
 * trays' check and fracking (which needs the world's shale) are covered by
 * test-survival's /survival/fracking.
 */

#include <librecraft.h>

#include <glib/gstdio.h>
#include <string.h>

typedef struct
{
	LrgVoxelBlockRegistry *blocks;
	CraftItemRegistry     *items;
	CraftIndustryTable    *table;
} Fixture;

static void
setup(
	Fixture       *f,
	gconstpointer  data
){
	(void)data;
	f->blocks = craft_blocks_load(NULL, NULL);
	f->items = craft_item_registry_load(f->blocks, NULL, NULL);
	f->table = craft_industry_table_get_default();
	g_assert_nonnull(f->table);
}

static void
teardown(
	Fixture       *f,
	gconstpointer  data
){
	(void)data;
	g_object_unref(f->items);
	g_object_unref(f->blocks);
}

static CraftBlockEntity *
plant(
	Fixture     *f,
	const gchar *block
){
	CraftBlockEntity *e = craft_plant_new_for_block(block, f->items);

	g_assert_nonnull(e);
	return e;
}

/* one tick as a region gives it: the solver asks what it wants and gives it all (or @share of it) */
static void
tick(
	CraftBlockEntity *e,
	gdouble           share
){
	CraftPowerFlow flow;

	memset(&flow, 0, sizeof(flow));
	flow.voltage = 480.0;
	flow.given = craft_power_device_want(CRAFT_POWER_DEVICE(e), 0, 0.05) * share;
	craft_power_device_settle(CRAFT_POWER_DEVICE(e), 0, &flow, 0.05);
	craft_block_entity_tick(e, NULL);
}

static guint
fill(
	CraftBlockEntity *e,
	const gchar      *fluid,
	guint             mb
){
	return craft_fluid_handler_fill(CRAFT_FLUID_HANDLER(e), g_intern_string(fluid), mb, FALSE);
}

static void
give(
	Fixture          *f,
	CraftBlockEntity *e,
	guint             slot,
	const gchar      *item,
	guint             count
){
	CraftItemStack st = { craft_item_registry_lookup(f->items, item), (guint16)count, 0, 0 };

	g_assert_cmpuint(st.item, !=, 0);
	craft_inventory_set(craft_block_entity_get_inventory(e), slot, &st);
}

static const CraftItemStack *
slot(
	CraftBlockEntity *e,
	guint             i
){
	return craft_inventory_get(craft_block_entity_get_inventory(e), i);
}

/* the tables: every yield adds up to its batch, the trays, recipes; broken files refused */
static void
test_tables(
	Fixture       *f,
	gconstpointer  data
){
	static const gchar *const crudes[] = { "sweet_crude", "sour_crude", "heavy_crude" };
	g_autofree gchar *dir = g_dir_make_tmp("craft-industry-XXXXXX", NULL);
	g_autofree gchar *bad = g_build_filename(dir, "bad.yaml", NULL);
	g_autofree gchar *chem = g_build_filename(craft_get_data_dir(), "chemistry.yaml", NULL);
	guint i;

	(void)data;
	for (i = 0; i < G_N_ELEMENTS(crudes); i++)
	{
		GHashTable *y = craft_industry_table_column_yields(f->table, crudes[i]);
		GHashTableIter iter;
		gpointer v;
		guint sum = 0;

		g_assert_nonnull(y);
		g_hash_table_iter_init(&iter, y);
		while (g_hash_table_iter_next(&iter, NULL, &v))
			sum += GPOINTER_TO_UINT(v);
		g_assert_cmpuint(sum, ==, 200);   /* the batch: nothing made from nothing */
	}
	g_assert_null(craft_industry_table_column_yields(f->table, "water"));
	g_assert_cmpstr(craft_industry_table_get_tray(f->table, 0), ==, "heavy_oil");
	g_assert_cmpstr(craft_industry_table_get_tray(f->table, CRAFT_COLUMN_TRAYS - 1), ==, "natural_gas");
	g_assert_null(craft_industry_table_get_tray(f->table, CRAFT_COLUMN_TRAYS));
	g_assert_nonnull(craft_industry_table_cracking_yields(f->table, "heavy_oil"));
	g_assert_null(craft_industry_table_cracking_yields(f->table, "gasoline"));
	g_assert_cmpuint(craft_industry_table_get_n_recipes(f->table), ==, 3);

	/* a refining file without a column, or with the wrong number of trays */
	{
		static const gchar *const texts[] = {
			"batch: 100\n",
			"column: { trays: [a, b, c] }\n",
			"not: [a mapping\n",
		};

		for (i = 0; i < G_N_ELEMENTS(texts); i++)
		{
			g_autoptr(GError) error = NULL;
			g_autoptr(CraftIndustryTable) t = NULL;

			g_assert_true(g_file_set_contents(bad, texts[i], -1, NULL));
			t = craft_industry_table_load(bad, chem, &error);
			g_assert_null(t);
			g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY);
		}
	}
	/* a chemistry recipe without a result */
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(CraftIndustryTable) t = NULL;
		g_autofree gchar *refining = g_build_filename(craft_get_data_dir(), "refining.yaml", NULL);

		g_assert_true(g_file_set_contents(bad, "recipes:\n  - { fluid: ethylene, mb: 10 }\n", -1, NULL));
		t = craft_industry_table_load(refining, bad, &error);
		g_assert_null(t);
		g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY);
	}
	g_unlink(bad);
	g_rmdir(dir);
}

/* a column splits crude into its fractions batch by batch, only when powered; residue leaves as bitumen */
static void
test_column(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftBlockEntity) col = plant(f, "distillation_column");
	guint i;

	(void)data;
	g_assert_cmpint(craft_plant_get_kind(CRAFT_PLANT(col)), ==, CRAFT_PLANT_COLUMN);
	g_assert_cmpuint(fill(col, "water", 100), ==, 0);
	g_assert_cmpuint(fill(col, "sweet_crude", 8000), ==, 8000);
	g_assert_cmpuint(fill(col, "sour_crude", 100), ==, 0);   /* one crude at a time */
	g_assert_cmpfloat(craft_power_device_want(CRAFT_POWER_DEVICE(col), 0, 0.05), ==, 20000.0);

	/* unpowered (half its watts is not enough): nothing */
	for (i = 0; i < 20; i++)
		tick(col, 0.5);
	g_assert_cmpuint(craft_plant_get_amount(CRAFT_PLANT(col), "gasoline"), ==, 0);

	/* powered: a batch every ten ticks; sweet crude is 30 % gasoline */
	for (i = 0; i < 10; i++)
		tick(col, 1.0);
	g_assert_cmpuint(craft_plant_get_amount(CRAFT_PLANT(col), "gasoline"), ==, 60);
	g_assert_cmpuint(craft_plant_get_amount(CRAFT_PLANT(col), "natural_gas"), ==, 20);
	g_assert_cmpuint(craft_plant_get_amount(CRAFT_PLANT(col), "sweet_crude"), ==, 7800);
	g_assert_cmpuint(CRAFT_BLOCK_ENTITY_GET_CLASS(col)->block_state(col), ==, CRAFT_MACHINE_STATE_RUNNING);

	/* 50 batches of 20 mB residue is a bitumen; its products stop at their tank (nothing pushes them) */
	for (i = 0; i < 600; i++)
	{
		if (i % 100 == 0)
			fill(col, "sweet_crude", 8000);
		tick(col, 1.0);
	}
	g_assert_cmpuint(slot(col, 0)->item, ==, craft_item_registry_lookup(f->items, "bitumen"));
	g_assert_cmpuint(slot(col, 0)->count, >=, 1);
	g_assert_cmpuint(craft_plant_get_amount(CRAFT_PLANT(col), "gasoline"), <=, 4000);
	/* nothing goes in through its bitumen slot */
	g_assert_false(craft_block_entity_accepts(col, 0, craft_item_registry_lookup(f->items, "bitumen")));
}

/* the cracker turns heavy oil into gasoline and ethylene */
static void
test_cracker(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftBlockEntity) ck = plant(f, "cracker");
	guint i;

	(void)data;
	g_assert_cmpuint(fill(ck, "gasoline", 100), ==, 0);
	g_assert_cmpuint(fill(ck, "heavy_oil", 1000), ==, 1000);
	for (i = 0; i < 10; i++)
		tick(ck, 1.0);
	g_assert_cmpuint(craft_plant_get_amount(CRAFT_PLANT(ck), "gasoline"), ==, 45);
	g_assert_cmpuint(craft_plant_get_amount(CRAFT_PLANT(ck), "ethylene"), ==, 25);
	g_assert_cmpuint(craft_plant_get_amount(CRAFT_PLANT(ck), "heavy_oil"), ==, 900);
}

/* what a machine's window says it waits for, and what it is called (0.117) */
static gboolean
says(
	CraftBlockEntity *be,
	const gchar      *what
){
	g_autoptr(GVariant) props = g_variant_ref_sink(craft_block_entity_describe(be));
	g_autofree gchar *text = g_variant_print(props, FALSE);

	return strstr(text, what) != NULL;
}

static void
test_windows(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftBlockEntity) ck = plant(f, "cracker");
	g_autoptr(CraftBlockEntity) cp = plant(f, "chemical_plant");
	guint i;

	(void)data;
	/* two machines, two names */
	g_assert_true(says(ck, "'Cracker'"));
	g_assert_true(says(cp, "'Chemical plant'"));
	tick(ck, 1.0);
	g_assert_true(says(ck, "heavy oil or diesel, by pipe"));
	tick(cp, 1.0);
	g_assert_true(says(cp, "ethylene, by pipe from a cracker"));
	/* one generator of the two it takes: that is what it says, and with both it
	 * says nothing any more */
	g_assert_cmpuint(fill(ck, "diesel", 1000), ==, 1000);
	tick(ck, 0.67);
	g_assert_true(says(ck, "enough power"));
	tick(ck, 1.0);
	g_assert_false(says(ck, "Waiting"));
	/* plastic in its way */
	g_assert_cmpuint(fill(cp, "ethylene", 400), ==, 400);
	for (i = 0; i < 40; i++)
		tick(cp, 1.0);
	give(f, cp, 2, "rubber", 64);
	tick(cp, 1.0);
	g_assert_true(says(cp, "what it made to be taken out"));
}

/* the chemical plant: ethylene to plastic, ethylene and sulfur to rubber, plastic and glass to fibreglass */
static void
test_chemical(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftBlockEntity) cp = plant(f, "chemical_plant");
	guint i;

	(void)data;
	/* nothing to make: it wants no power */
	g_assert_cmpfloat(craft_power_device_want(CRAFT_POWER_DEVICE(cp), 0, 0.05), ==, 0.0);
	g_assert_cmpuint(fill(cp, "ethylene", 400), ==, 400);
	for (i = 0; i < 40; i++)
		tick(cp, 1.0);
	g_assert_cmpuint(slot(cp, 2)->item, ==, craft_item_registry_lookup(f->items, "plastic"));
	g_assert_cmpuint(slot(cp, 2)->count, ==, 1);

	/* sulfur in a slot: rubber comes first in the list, but the output holds plastic now */
	give(f, cp, 0, "sulfur", 1);
	for (i = 0; i < 40; i++)
		tick(cp, 1.0);
	g_assert_cmpuint(slot(cp, 2)->item, ==, craft_item_registry_lookup(f->items, "plastic"));
	g_assert_cmpuint(slot(cp, 2)->count, ==, 2);
	g_assert_cmpuint(craft_plant_get_amount(CRAFT_PLANT(cp), "ethylene"), ==, 0);

	/* take the plastic, add glass: fibreglass */
	give(f, cp, 0, "plastic", 1);
	give(f, cp, 1, "glass", 1);
	craft_inventory_set(craft_block_entity_get_inventory(cp), 2, NULL);
	for (i = 0; i < 60; i++)
		tick(cp, 1.0);
	g_assert_cmpuint(slot(cp, 2)->item, ==, craft_item_registry_lookup(f->items, "fiberglass"));
	g_assert_cmpuint(slot(cp, 2)->count, ==, 2);
	g_assert_true(craft_item_stack_is_empty(slot(cp, 0)));
	g_assert_true(craft_item_stack_is_empty(slot(cp, 1)));
}

/* a disposal well takes flowback down, and nothing else */
static void
test_disposal(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftBlockEntity) dw = plant(f, "disposal_well");
	guint i;

	(void)data;
	g_assert_cmpuint(fill(dw, "sweet_crude", 100), ==, 0);
	g_assert_cmpuint(fill(dw, "flowback", 1000), ==, 1000);
	for (i = 0; i < 5; i++)
		tick(dw, 1.0);
	g_assert_cmpuint(craft_plant_get_amount(CRAFT_PLANT(dw), "flowback"), ==, 500);
	for (i = 0; i < 5; i++)
		tick(dw, 0.0);
	g_assert_cmpuint(craft_plant_get_amount(CRAFT_PLANT(dw), "flowback"), ==, 500);
}

/* a rig with no world finds no shale and asks for nothing; frac sand only goes in its slot */
static void
test_frack_idle(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftBlockEntity) rig = plant(f, "frack_rig");

	(void)data;
	g_assert_cmpint(craft_plant_get_phase(CRAFT_PLANT(rig)), ==, CRAFT_FRACK_IDLE);
	g_assert_cmpfloat(craft_power_device_want(CRAFT_POWER_DEVICE(rig), 0, 0.05), ==, 0.0);
	g_assert_true(craft_block_entity_accepts(rig, 0, craft_item_registry_lookup(f->items, "frac_sand")));
	g_assert_false(craft_block_entity_accepts(rig, 0, craft_item_registry_lookup(f->items, "sand")));
	g_assert_cmpuint(fill(rig, "water", 9000), ==, 8000);
	g_assert_cmpuint(fill(rig, "sweet_crude", 10), ==, 0);
}

/* a plant keeps its fluids and phase through a save; bad numbers are cleaned */
static void
test_save_load(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftBlockEntity) ck = plant(f, "cracker");
	g_autoptr(CraftBlockEntity) copy = plant(f, "cracker");
	g_autoptr(CraftBlockEntity) rig = plant(f, "frack_rig");
	g_autoptr(GVariant) saved = NULL;
	g_autoptr(GVariant) evil = NULL;
	GVariantDict d;
	guint i;

	(void)data;
	g_assert_cmpuint(fill(ck, "heavy_oil", 1000), ==, 1000);
	for (i = 0; i < 10; i++)
		tick(ck, 1.0);
	saved = g_variant_ref_sink(craft_block_entity_save(ck));
	craft_block_entity_load(copy, saved);
	g_assert_cmpuint(craft_plant_get_amount(CRAFT_PLANT(copy), "heavy_oil"), ==, 900);
	g_assert_cmpuint(craft_plant_get_amount(CRAFT_PLANT(copy), "gasoline"), ==, 45);

	g_variant_dict_init(&d, NULL);
	g_variant_dict_insert(&d, "feed", "s", "lava");
	g_variant_dict_insert(&d, "feed-mb", "u", 99999999u);
	g_variant_dict_insert(&d, "phase", "u", 77u);
	g_variant_dict_insert(&d, "phase-ticks", "u", 99999999u);
	evil = g_variant_ref_sink(g_variant_dict_end(&d));
	craft_block_entity_load(rig, evil);
	g_assert_cmpint(craft_plant_get_phase(CRAFT_PLANT(rig)), ==, CRAFT_FRACK_IDLE);
	g_assert_cmpuint(craft_plant_get_amount(CRAFT_PLANT(rig), "lava"), ==, 0);
	g_assert_cmpuint(craft_plant_get_amount(CRAFT_PLANT(rig), "water"), ==, 0);

	/* the window says what it waits for */
	{
		g_autoptr(GVariant) props = NULL;
		g_autofree gchar *text = NULL;

		craft_block_entity_tick(rig, NULL);
		props = g_variant_ref_sink(craft_block_entity_describe(rig));
		text = g_variant_print(props, FALSE);
		g_assert_nonnull(strstr(text, "no shale"));
	}
}

/* shale plays are a pure function of the seed and the cell, inside their numbers */
static void
test_shale(
	Fixture       *f,
	gconstpointer  data
){
	guint found = 0;
	gint cx;
	gint cz;

	(void)f;
	(void)data;
	for (cx = -10; cx < 10; cx++)
	{
		for (cz = -10; cz < 10; cz++)
		{
			CraftShalePlay a;
			CraftShalePlay b;
			CraftShalePlay under;

			/* compared byte for byte below: no stray padding */
			memset(&a, 0, sizeof(a));
			memset(&b, 0, sizeof(b));
			if (!craft_shale_play_in_cell(7, cx, cz, -256, &a))
				continue;
			found++;
			g_assert_true(craft_shale_play_in_cell(7, cx, cz, -256, &b));
			g_assert_cmpmem(&a, sizeof(a), &b, sizeof(b));
			g_assert_cmpint(a.radius, >=, 40);
			g_assert_cmpint(a.radius, <=, 60);
			g_assert_cmpint(a.thickness, >=, 4);
			g_assert_cmpint(a.thickness, <=, 9);
			g_assert_cmpint(a.center[1], <=, 64 - 90);
			g_assert_cmpfloat(a.richness, >=, 2.0);
			g_assert_cmpfloat(a.gas_ratio, <=, 2.0);
			/* the middle is over it, and the play's corner of its cell is not */
			g_assert_true(craft_shale_play_under(7, a.center[0], a.center[2], -256, &under));
			g_assert_false(craft_shale_play_under(7, cx * CRAFT_OIL_CELL, cz * CRAFT_OIL_CELL, -256, &under));
			g_assert_cmpuint(craft_shale_play_sector_volume(&a), ==,
			                 (guint64)((gdouble)CRAFT_SHALE_SECTOR * CRAFT_SHALE_SECTOR * a.thickness * a.richness));
		}
	}
	/* about a third of cells */
	g_assert_cmpuint(found, >, 80);
	g_assert_cmpuint(found, <, 200);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/industry/tables", Fixture, NULL, setup, test_tables, teardown);
	g_test_add("/industry/column", Fixture, NULL, setup, test_column, teardown);
	g_test_add("/industry/cracker", Fixture, NULL, setup, test_cracker, teardown);
	g_test_add("/industry/windows", Fixture, NULL, setup, test_windows, teardown);
	g_test_add("/industry/chemical", Fixture, NULL, setup, test_chemical, teardown);
	g_test_add("/industry/disposal", Fixture, NULL, setup, test_disposal, teardown);
	g_test_add("/industry/frack-idle", Fixture, NULL, setup, test_frack_idle, teardown);
	g_test_add("/industry/save-load", Fixture, NULL, setup, test_save_load, teardown);
	g_test_add("/industry/shale", Fixture, NULL, setup, test_shale, teardown);
	return g_test_run();
}
