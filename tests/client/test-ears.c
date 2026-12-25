/* test-ears.c - what is heard, in numbers (0.94): sounds in rooms and behind
 * walls, and what ears that ring or are covered make of them
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Nothing is played: the place renders into memory, and the filter is run on
 * it.  With CRAFT_EARS_DIR set the pictures of sound are kept as .wav files.
 */

#include <librecraft.h>
#include <librecraft-client.h>
#include "client/craft-client-private.h"

#include <math.h>
#include <string.h>

#define RATE  (48000u)
#define BLOCK (480u)

static LrgVoxelBlockRegistry *blocks;

/* ── measuring ───────────────────────────────────────────────────────── */

typedef struct
{
	gdouble all;      /* root mean square */
	gdouble treble;   /* above some 2 kHz */
	gdouble left;
	gdouble right;
	gdouble tail;     /* from 0.35 s on */
} Heard;

static Heard
measure(
	const gfloat *s,
	guint         frames
){
	Heard h;
	gdouble low = 0.0;
	guint tail = 0;
	guint i;

	memset(&h, 0, sizeof(h));
	for (i = 0; i < frames; i++)
	{
		gdouble l = s[i * 2];
		gdouble r = s[i * 2 + 1];
		gdouble m = 0.5 * (l + r);
		gdouble high;

		g_assert_true(isfinite(l) && isfinite(r));
		low += (m - low) * (1.0 - exp(-2.0 * G_PI * 2000.0 / RATE));
		high = m - low;
		h.all += m * m;
		h.treble += high * high;
		h.left += l * l;
		h.right += r * r;
		if (i > RATE * 35 / 100)
		{
			h.tail += m * m;
			tail++;
		}
	}
	h.all = sqrt(h.all / frames);
	h.treble = sqrt(h.treble / frames);
	h.left = sqrt(h.left / frames);
	h.right = sqrt(h.right / frames);
	h.tail = sqrt(h.tail / MAX(tail, 1u));
	return h;
}

static gdouble
db(
	gdouble a,
	gdouble b
){
	return 20.0 * log10(MAX(a, 1.0e-9) / MAX(b, 1.0e-9));
}

static void
keep(
	const gchar  *name,
	const gfloat *s,
	guint         frames
){
	const gchar *dir = g_getenv("CRAFT_EARS_DIR");
	g_autofree gchar *path = NULL;
	Wave w;

	if (dir == NULL)
		return;
	path = g_strdup_printf("%s/%s.wav", dir, name);
	w.frameCount = frames;
	w.sampleRate = RATE;
	w.sampleSize = 32;
	w.channels = 2;
	w.data = (void *)s;
	(void)ExportWave(w, path);
}

/* ── places ──────────────────────────────────────────────────────────── */

static void
fill(
	LrgVoxelWorld *w,
	gint           x0,
	gint           y0,
	gint           z0,
	gint           x1,
	gint           y1,
	gint           z1,
	const gchar   *block
){
	guint16 id = (g_strcmp0(block, "air") == 0) ? LRG_VOXEL_AIR : lrg_voxel_block_registry_lookup(blocks, block);
	gint x;
	gint y;
	gint z;

	for (y = y0; y <= y1; y++)
		for (z = z0; z <= z1; z++)
			for (x = x0; x <= x1; x++)
				lrg_voxel_world_set_voxel(w, x, y, z, id);
}

/* flat ground at @x, @z; with a house of 7 x 4 x 7 inside there, a doorway to +z */
static LrgVoxelWorld *
place(
	gint     x,
	gint     z,
	gboolean house
){
	LrgVoxelWorld *w = lrg_voxel_world_new();

	g_object_set(w, "registry", blocks, NULL);
	fill(w, x - 34, 60, z - 34, x + 34, 64, z + 34, "stone");
	if (house)
	{
		fill(w, x - 4, 65, z - 4, x + 4, 69, z + 4, "stone_bricks");
		fill(w, x - 3, 65, z - 3, x + 3, 68, z + 3, "air");
		fill(w, x, 65, z + 4, x, 66, z + 4, "air");
	}
	return w;
}

/* @seconds of @name played at @from, heard at @ear looking to -z */
static gfloat *
listen(
	CraftSoundSpace *space,
	const gchar     *name,
	const gdouble   *from,
	const gdouble   *ear,
	gdouble          under,
	guint            frames
){
	g_autofree gchar *file = g_strconcat(name, ".ogg", NULL);
	g_autofree gchar *path = g_build_filename(craft_get_data_dir(), "sounds", file, NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgWaveData) wave = lrg_wave_data_new_from_file(path, &error);
	gfloat *out = g_new0(gfloat, 2u * frames);
	guint i;

	g_assert_no_error(error);
	craft_sound_space_update(space, ear, 0.0, 0.0, under);
	g_assert_true(craft_sound_space_ready(space));
	g_assert_cmpuint(craft_sound_space_play(space, wave, craft_sound_space_level(name), from, FALSE), !=, 0);
	for (i = 0; i + BLOCK <= frames; i += BLOCK)
	{
		craft_sound_space_update(space, ear, 0.0, 0.0, under);
		craft_sound_space_render(space, out + 2u * i, BLOCK, RATE);
	}
	return out;
}

/* a stone broken in the house (a shot is held down by the loudspeaker's end,
 * which hides differences): before its door, round it, with the door walled up, in
 * the same room; and in the open */
static void
test_rooms(void)
{
	const guint frames = RATE * 3 / 2;
	const gdouble in[3] = { -2.0, 66.6, -2.0 };
	const gdouble room[3] = { 2.5, 66.6, 2.5 };
	const gdouble door[3] = { 0.5, 66.6, 12.5 };
	const gdouble behind[3] = { -2.0, 66.6, -11.0 };
	const gdouble away[3] = { -2.0, 66.6, 12.65 };   /* as far as `door` is, in the open */
	g_autoptr(LrgVoxelWorld) house = place(0, 0, TRUE);
	g_autoptr(LrgVoxelWorld) field = place(0, 0, FALSE);
	CraftSoundSpace *a = craft_sound_space_new(house, RATE, TRUE);
	CraftSoundSpace *b = craft_sound_space_new(field, RATE, TRUE);
	g_autofree gfloat *s_room = listen(a, "dig_stone", in, room, 0.0, frames);
	g_autofree gfloat *s_door = NULL;
	g_autofree gfloat *s_behind = NULL;
	g_autofree gfloat *s_shut = NULL;
	g_autofree gfloat *s_open = listen(b, "dig_stone", in, away, 0.0, frames);
	g_autofree gfloat *s_near = NULL;
	Heard h_room;
	Heard h_door;
	Heard h_behind;
	Heard h_shut;
	Heard h_open;
	Heard h_near;

	craft_sound_space_reset(b);
	{
		const gdouble near[3] = { 2.5, 66.6, 2.5 };

		s_near = listen(b, "dig_stone", in, near, 0.0, frames);
	}
	craft_sound_space_reset(a);
	s_door = listen(a, "dig_stone", in, door, 0.0, frames);
	craft_sound_space_reset(a);
	s_behind = listen(a, "dig_stone", in, behind, 0.0, frames);
	/* the doorway walled up while the place is in use */
	fill(house, 0, 65, 4, 0, 66, 4, "stone_bricks");
	/* (the world tells: nobody else has to) */
	s_shut = listen(a, "dig_stone", in, door, 0.0, frames);
	h_room = measure(s_room, frames);
	h_door = measure(s_door, frames);
	h_behind = measure(s_behind, frames);
	h_shut = measure(s_shut, frames);
	h_open = measure(s_open, frames);
	h_near = measure(s_near, frames);
	keep("room", s_room, frames);
	keep("door", s_door, frames);
	keep("behind", s_behind, frames);
	keep("walled-up", s_shut, frames);
	keep("open", s_open, frames);
	g_test_message("against the open: at the door %.1f dB (treble %.1f), behind %.1f (%.1f), walled up %.1f (%.1f)",
	               db(h_door.all, h_open.all), db(h_door.treble, h_open.treble), db(h_behind.all, h_open.all), db(h_behind.treble, h_open.treble),
	               db(h_shut.all, h_open.all), db(h_shut.treble, h_open.treble));
	g_test_message("in the room against as near in a field: %.1f dB, its tail %.1f dB", db(h_room.all, h_near.all), db(h_room.tail, h_near.tail));
	/* round the doorway: quieter, and duller than quieter */
	g_assert_cmpfloat(db(h_door.all, h_open.all), <, -2.0);
	g_assert_cmpfloat(db(h_door.treble, h_open.treble), <, db(h_door.all, h_open.all) + 0.5);
	g_assert_cmpfloat(db(h_behind.treble, h_open.treble), <, db(h_behind.all, h_open.all) - 0.5);
	/* behind the house less, walled up least of all */
	g_assert_cmpfloat(h_behind.all, <, h_door.all);
	g_assert_cmpfloat(db(h_shut.all, h_door.all), <, -10.0);
	/* a room throws it back, and rings on */
	g_assert_cmpfloat(h_room.all, >, h_near.all);
	g_assert_cmpfloat(db(h_room.tail, h_near.tail), >, 3.0);
	craft_sound_space_free(a);
	craft_sound_space_free(b);
}

/* left is left; far off is quieter; far from the world's middle all is the same */
static void
test_place(void)
{
	const guint frames = RATE / 2;
	static const gint at[2][2] = { { 0, 0 }, { 5000, 1600000 } };
	gdouble loud[2];
	guint i;

	for (i = 0; i < 2; i++)
	{
		gdouble x = at[i][0];
		gdouble z = at[i][1];
		gdouble ear[3];
		gdouble left[3];
		gdouble far[3];
		g_autoptr(LrgVoxelWorld) w = place(at[i][0], at[i][1], FALSE);
		CraftSoundSpace *space = craft_sound_space_new(w, RATE, TRUE);
		g_autofree gfloat *a = NULL;
		g_autofree gfloat *b = NULL;
		Heard h;
		Heard f;

		ear[0] = x + 0.5;
		ear[1] = 66.6;
		ear[2] = z + 0.5;
		memcpy(left, ear, sizeof(left));
		left[0] -= 4.0;
		memcpy(far, ear, sizeof(far));
		far[0] -= 20.0;
		a = listen(space, "dig_stone", left, ear, 0.0, frames);
		craft_sound_space_reset(space);
		b = listen(space, "dig_stone", far, ear, 0.0, frames);
		h = measure(a, frames);
		f = measure(b, frames);
		g_test_message("at %d %d: left %.4f, right %.4f; from 20 m %.1f dB", at[i][0], at[i][1], h.left, h.right, db(f.all, h.all));
		g_assert_cmpfloat(h.left, >, h.right * 1.15);
		g_assert_cmpfloat(db(f.all, h.all), <, -9.0);
		loud[i] = h.all;
		craft_sound_space_free(space);
	}
	g_assert_cmpfloat(fabs(db(loud[1], loud[0])), <, 1.0);
}

/* under water it is dull, and nonsense plays nothing */
static void
test_under(void)
{
	const guint frames = RATE / 2;
	const gdouble ear[3] = { 0.5, 66.6, 0.5 };
	const gdouble from[3] = { 3.5, 66.6, -2.5 };
	const gdouble nowhere[3] = { NAN, 66.6, 0.0 };
	g_autoptr(LrgVoxelWorld) w = place(0, 0, FALSE);
	CraftSoundSpace *space = craft_sound_space_new(w, RATE, TRUE);
	g_autofree gfloat *dry = listen(space, "dig_stone", from, ear, 0.0, frames);
	g_autofree gfloat *wet = NULL;
	Heard d;
	Heard u;

	craft_sound_space_reset(space);
	wet = listen(space, "dig_stone", from, ear, 1.0, frames);
	d = measure(dry, frames);
	u = measure(wet, frames);
	g_test_message("under water %.1f dB, treble %.1f dB", db(u.all, d.all), db(u.treble, d.treble));
	g_assert_cmpfloat(db(u.all, d.all), <, -6.0);
	g_assert_cmpfloat(db(u.treble, d.treble), <, db(u.all, d.all) - 4.0);
	g_assert_cmpuint(craft_sound_space_play(space, NULL, 100.0, from, FALSE), ==, 0);
	craft_sound_space_update(space, nowhere, 0.0, 0.0, 0.0);
	craft_sound_space_move(space, 77, nowhere, 1.0);
	craft_sound_space_free(space);
}

/* ── ears ────────────────────────────────────────────────────────────── */

/* a tone of @hz at @level through ears set so, after they have settled */
static Heard
through(
	gdouble  hz,
	gdouble  level,
	gdouble  ring,
	gdouble  muffle,
	gdouble  guard,
	gboolean electronic
){
	const guint frames = RATE;
	g_autofree CraftEarFilter *f = craft_ear_filter_new(RATE);
	g_autofree gfloat *s = g_new0(gfloat, 2u * frames);
	guint round;
	guint i;

	craft_ear_filter_set(f, ring, muffle, guard, electronic);
	for (round = 0; round < 3; round++)
	{
		for (i = 0; i < frames; i++)
			s[i * 2] = s[i * 2 + 1] = (gfloat)(level * sin(2.0 * G_PI * hz * i / RATE));
		for (i = 0; i + BLOCK <= frames; i += BLOCK)
			craft_ear_filter_run(f, s + 2u * i, BLOCK);
	}
	return measure(s, frames);
}

static void
test_filter(void)
{
	const gdouble full = 0.5 / sqrt(2.0);
	Heard well = through(1000.0, 0.5, 0.0, 0.0, 0.0, FALSE);
	gdouble muffs_low = through(150.0, 0.5, 0.0, 0.0, 27.0, FALSE).all;
	gdouble muffs_high = through(3000.0, 0.5, 0.0, 0.0, 27.0, FALSE).all;
	gdouble quiet_in = 0.01 / sqrt(2.0);
	gdouble quiet_bare = through(1000.0, 0.01, 0.0, 0.0, 27.0, FALSE).all;
	gdouble quiet_electric = through(1000.0, 0.01, 0.0, 0.0, 26.0, TRUE).all;
	gdouble loud_electric = through(1000.0, 1.0, 0.0, 0.0, 26.0, TRUE).all;
	gdouble dull_low = through(150.0, 0.5, 0.0, 25.0, 0.0, FALSE).all;
	gdouble dull_high = through(4000.0, 0.5, 0.0, 25.0, 0.0, FALSE).all;
	Heard rings = through(1000.0, 0.0, 1.0, 0.0, 0.0, FALSE);
	gdouble rings_half = through(1000.0, 0.0, 0.5, 0.0, 0.0, FALSE).all;
	gdouble rings_muffed = through(1000.0, 0.0, 1.0, 0.0, 27.0, FALSE).all;

	/* well and bare: not a hair is changed */
	g_assert_cmpfloat_with_epsilon(well.all, full, 1.0e-4);
	/* muffs: all quieter, the treble most */
	g_test_message("muffs: 150 Hz %.1f dB, 3 kHz %.1f dB", db(muffs_low, full), db(muffs_high, full));
	g_assert_cmpfloat(db(muffs_low, full), <, -10.0);
	g_assert_cmpfloat(db(muffs_high, full), <, -28.0);
	/* electronic: footsteps louder than bare, a shot no louder than allowed */
	g_test_message("electronic: quiet %+.1f dB, loud %+.1f dB", db(quiet_electric, quiet_in), db(loud_electric, 1.0 / sqrt(2.0)));
	g_assert_cmpfloat(db(quiet_electric, quiet_in), >, 6.0);
	g_assert_cmpfloat(quiet_electric, >, quiet_bare * 8.0);
	g_assert_cmpfloat(loud_electric, <, 0.17);
	/* dull ears: the treble goes */
	g_test_message("dull: 150 Hz %.1f dB, 4 kHz %.1f dB", db(dull_low, full), db(dull_high, full));
	g_assert_cmpfloat(db(dull_high, dull_low), <, -18.0);
	/* the ringing: high, wanes, and nothing worn helps against it */
	g_assert_cmpfloat(rings.treble, >, rings.all * 0.6);
	g_assert_cmpfloat(rings.all, <, 0.1);
	g_assert_cmpfloat(rings.all, >, 0.02);
	g_assert_cmpfloat_with_epsilon(rings_half / rings.all, 0.5, 0.05);
	g_assert_cmpfloat_with_epsilon(rings_muffed, rings.all, 0.002);
}

/* a shot through electronic muffs: its very first moment is held down too */
static void
test_attack(void)
{
	const guint frames = RATE / 4;
	g_autofree CraftEarFilter *f = craft_ear_filter_new(RATE);
	g_autofree gfloat *s = g_new0(gfloat, 2u * frames);
	gfloat most = 0.0f;
	guint i;

	craft_ear_filter_set(f, 0.0, 0.0, 26.0, TRUE);
	for (i = 0; i < 8; i++)
	{
		memset(s, 0, sizeof(gfloat) * 2u * frames);
		craft_ear_filter_run(f, s, frames);
	}
	for (i = 0; i < 2u * frames; i++)
		s[i] = ((i / 2u) % 40u < 20u) ? 1.0f : -1.0f;
	s[10] = NAN;
	craft_ear_filter_run(f, s, frames);
	for (i = 0; i < 2u * frames; i++)
	{
		g_assert_true(isfinite(s[i]));
		most = MAX(most, fabsf(s[i]));
	}
	g_test_message("a wall of sound comes through at %.3f", most);
	g_assert_cmpfloat(most, <, 0.25f);
}

/* a tour to listen to, kept as tour.wav with CRAFT_EARS_DIR set; without it the
 * same is made and only looked at: each part a shot, then steps */
static void
test_tour(void)
{
	static const struct { gboolean house; gboolean outside; gdouble ringing; gdouble guard; gboolean electronic; } parts[] = {
		{ FALSE, FALSE, 0.0, 0.0, FALSE },     /* in a field */
		{ TRUE, FALSE, 0.0, 0.0, FALSE },      /* in the house; ears ring from the shot on */
		{ TRUE, FALSE, 0.0, 27.0, FALSE },     /* the same with ear muffs */
		{ TRUE, FALSE, 0.0, 26.0, TRUE },      /* with electronic ones */
		{ TRUE, TRUE, 0.0, 0.0, FALSE }        /* somebody else shoots in there, heard behind the house */
	};
	const guint each = RATE * 4;
	const gdouble ear[3] = { 0.5, 66.6, 0.5 };
	const gdouble behind[3] = { -2.0, 66.6, -11.0 };
	const gdouble muzzle[3] = { 0.5, 66.5, -0.5 };
	const gdouble feet[3] = { 2.0, 65.1, -1.5 };
	g_autofree gfloat *all = g_new0(gfloat, 2u * each * G_N_ELEMENTS(parts));
	g_autoptr(LrgWaveData) shot = NULL;
	g_autoptr(LrgWaveData) step = NULL;
	gdouble rms[G_N_ELEMENTS(parts)];
	guint k;

	{
		g_autofree gchar *a = g_build_filename(craft_get_data_dir(), "sounds", "shot_pistol.ogg", NULL);
		g_autofree gchar *b = g_build_filename(craft_get_data_dir(), "sounds", "step_stone.ogg", NULL);

		shot = lrg_wave_data_new_from_file(a, NULL);
		step = lrg_wave_data_new_from_file(b, NULL);
		g_assert_nonnull(shot);
		g_assert_nonnull(step);
	}
	for (k = 0; k < G_N_ELEMENTS(parts); k++)
	{
		g_autoptr(LrgVoxelWorld) w = place(0, 0, parts[k].house);
		CraftSoundSpace *space = craft_sound_space_new(w, RATE, TRUE);
		g_autofree CraftEarFilter *ears = craft_ear_filter_new(RATE);
		const gdouble *at = parts[k].outside ? behind : ear;
		gfloat *out = all + 2u * each * k;
		guint i;

		craft_ear_filter_set(ears, 0.0, 0.0, parts[k].guard, parts[k].electronic);
		for (i = 0; i + BLOCK <= each; i += BLOCK)
		{
			gboolean hurt = parts[k].house && !parts[k].outside && parts[k].guard <= 0.0;

			craft_sound_space_update(space, at, 0.0, 0.0, 0.0);
			if (i == RATE / 2)
				craft_sound_space_play(space, shot, craft_sound_space_level("shot_pistol"), muzzle, FALSE);
			if (i >= RATE * 2 && (i - RATE * 2) % (RATE / 2) == 0)
				craft_sound_space_play(space, step, craft_sound_space_level("step_stone"), feet, FALSE);
			if (hurt && i > RATE * 6 / 10)
				craft_ear_filter_set(ears, 0.5 * craft_hearing_ring_strength(350.0), craft_hearing_ring_muffle(350.0), 0.0, FALSE);
			craft_sound_space_render(space, out + 2u * i, BLOCK, RATE);
			craft_ear_filter_run(ears, out + 2u * i, BLOCK);
		}
		/* the steps at the end */
		rms[k] = measure(out + 2u * (RATE * 3), RATE - BLOCK).all;
		craft_sound_space_free(space);
	}
	keep("tour", all, each * G_N_ELEMENTS(parts));
	g_test_message("steps: in the house with muffs %.4f, electronic %.4f", rms[2], rms[3]);
	/* electronic muffs let steps in that others keep out */
	g_assert_cmpfloat(rms[3], >, rms[2] * 3.0);
}

int
main(
	int    argc,
	char **argv
){
	g_autoptr(GError) error = NULL;
	int r;

	g_test_init(&argc, &argv, NULL);
	blocks = craft_blocks_load(NULL, &error);
	g_assert_no_error(error);
	g_test_add_func("/ears/rooms", test_rooms);
	g_test_add_func("/ears/place", test_place);
	g_test_add_func("/ears/under", test_under);
	g_test_add_func("/ears/filter", test_filter);
	g_test_add_func("/ears/attack", test_attack);
	g_test_add_func("/ears/tour", test_tour);
	r = g_test_run();
	g_clear_object(&blocks);
	return r;
}
