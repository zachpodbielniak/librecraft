/* craft-client-ears.c - what a player's ears let through (0.94): ringing,
 * dullness, ear muffs, electronic ear muffs
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The server says how long ears ring yet (HEARING, craft-ears.c); what is
 * worn is in the client's own inventory.  craft_client_ears_frame() turns both
 * into a few numbers, and CraftEarFilter does it to everything that is played,
 * music and menus too: it is the last thing before the loudspeaker.
 *
 * In this order, as in life:
 *
 *   1. what is worn.  Passive: quieter, and the treble most.  Electronic: a
 *      microphone and a small loudspeaker in each cup, which bring what is
 *      quiet up and let nothing loud through.
 *   2. the ear itself: dull for a while after too much.
 *   3. the ringing, which comes from inside, so nothing worn helps against it.
 *
 * Threads: raylib calls the filter on its audio thread.  The numbers go there
 * as whole numbers set and read atomically; everything else of the filter is
 * the audio thread's alone.  The filter glides, so nothing clicks.
 */

#include "craft-client-private.h"

#include <math.h>
#include <string.h>

#define MILLI        (1000.0)
#define LIMIT        (0.16f)    /* electronic muffs let no more through than this */
#define LIFT         (2.8f)     /* and bring up what is quiet by so much (9 dB) */
#define RING_LEVEL   (0.10f)    /* of full scale, at its loudest */

struct _CraftEarFilter
{
	/* set by the game, read by the audio thread */
	gint     ring;        /* thousandths */
	gint     muffle;      /* thousandths of a decibel */
	gint     guard;       /* thousandths of a decibel */
	gint     electronic;

	/* the audio thread's */
	gdouble  rate;
	gfloat   now_ring;
	gfloat   now_muffle;
	gfloat   now_guard;
	gfloat   now_electric;
	gfloat   low[2][4];   /* the low-passes' memory: two for what is worn, two for the ear */
	gfloat   bass[2];     /* the high-pass of the small loudspeaker */
	gfloat   loud;        /* how loud it is, for the limit */
	gdouble  phase[2][3];
	gdouble  wobble;
};

/**
 * craft_ear_filter_new: (skip)
 * @rate: samples a second
 *
 * Returns: (transfer full): ears that hear everything, for g_free()
 */
CraftEarFilter *
craft_ear_filter_new(
	guint rate
){
	CraftEarFilter *self = g_new0(CraftEarFilter, 1);

	self->rate = CLAMP(rate, 8000u, 192000u);
	return self;
}

/**
 * craft_ear_filter_set: (skip)
 * @self: ears
 * @ring: how loud they ring, 0 to 1
 * @muffle: decibels they are dull by
 * @guard: decibels what is worn keeps off
 * @electronic: it lets quiet things in
 *
 * From the game's thread, any time.
 */
void
craft_ear_filter_set(
	CraftEarFilter *self,
	gdouble         ring,
	gdouble         muffle,
	gdouble         guard,
	gboolean        electronic
){
	g_atomic_int_set(&self->ring, isfinite(ring) ? (gint)(CLAMP(ring, 0.0, 1.0) * MILLI) : 0);
	g_atomic_int_set(&self->muffle, isfinite(muffle) ? (gint)(CLAMP(muffle, 0.0, 60.0) * MILLI) : 0);
	g_atomic_int_set(&self->guard, isfinite(guard) ? (gint)(CLAMP(guard, 0.0, 60.0) * MILLI) : 0);
	g_atomic_int_set(&self->electronic, electronic ? 1 : 0);
}

/* the share of the new sample in a low-pass at @hz */
static gfloat
share(
	const CraftEarFilter *self,
	gdouble               hz
){
	return (gfloat)(1.0 - exp(-2.0 * G_PI * MIN(hz, self->rate * 0.45) / self->rate));
}

/**
 * craft_ear_filter_run: (skip)
 * @self: ears
 * @samples: (array) (inout): @frames times two samples, left and right
 * @frames: how many
 *
 * From the audio thread.  Ears that are well and bare change nothing.
 */
void
craft_ear_filter_run(
	CraftEarFilter *self,
	gfloat         *samples,
	guint           frames
){
	static const gdouble tones[3] = { 5870.0, 6190.0, 8130.0 };
	static const gfloat parts[3] = { 0.55f, 0.32f, 0.13f };
	gfloat ring = (gfloat)(g_atomic_int_get(&self->ring) / MILLI);
	gfloat muffle = (gfloat)(g_atomic_int_get(&self->muffle) / MILLI);
	gfloat guard = (gfloat)(g_atomic_int_get(&self->guard) / MILLI);
	gfloat electric = g_atomic_int_get(&self->electronic) ? 1.0f : 0.0f;
	gfloat glide = share(self, 6.0);
	gfloat worn_low = share(self, 750.0);
	gfloat bass_low = share(self, 180.0);
	gfloat ear_low;
	gfloat ear_gain;
	gfloat worn_gain;
	gfloat attack = share(self, 900.0);
	gfloat release = share(self, 1.6);
	guint i;
	guint c;
	guint k;

	if (ring + muffle + guard <= 0.0f && self->now_ring + self->now_muffle + self->now_guard < 0.01f)
	{
		self->now_ring = self->now_muffle = self->now_guard = 0.0f;
		return;
	}
	/* (these turn slowly: once a block will do) */
	self->now_guard += (guard - self->now_guard) * MIN(1.0f, glide * (gfloat)frames);
	self->now_muffle += (muffle - self->now_muffle) * MIN(1.0f, glide * (gfloat)frames);
	self->now_electric += (electric - self->now_electric) * MIN(1.0f, glide * (gfloat)frames);
	/* half of the decibels off everything, the rest off the treble: ears turn
	 * themselves up in the quiet, a loudspeaker does not */
	worn_gain = powf(10.0f, -self->now_guard * 0.5f / 20.0f);
	ear_gain = powf(10.0f, -self->now_muffle * 0.4f / 20.0f);
	ear_low = share(self, 16000.0 * pow(2.0, -self->now_muffle / 7.0));
	for (i = 0; i < frames; i++)
	{
		gfloat in[2];
		gfloat peak;

		for (c = 0; c < 2; c++)
		{
			in[c] = samples[i * 2 + c];
			if (!isfinite(in[c]))
				in[c] = 0.0f;
		}
		self->now_ring += (ring - self->now_ring) * glide;
		/* 1. what is worn */
		peak = MAX(fabsf(in[0]), fabsf(in[1])) * LIFT;
		self->loud += (peak - self->loud) * (peak > self->loud ? attack : release);
		for (c = 0; c < 2 && self->now_guard > 0.05f; c++)
		{
			gfloat gain = LIFT * ((self->loud > LIMIT) ? LIMIT / self->loud : 1.0f);
			gfloat on = MIN(self->now_guard / 6.0f, 1.0f);
			gfloat dull;
			gfloat clear;

			self->low[c][0] += (in[c] - self->low[c][0]) * worn_low;
			self->low[c][1] += (self->low[c][0] - self->low[c][1]) * worn_low;
			dull = self->low[c][1] * worn_gain;
			self->bass[c] += (in[c] - self->bass[c]) * bass_low;
			clear = CLAMP((in[c] - self->bass[c]) * gain, -LIMIT, LIMIT);
			in[c] += ((dull + (clear - dull) * self->now_electric) - in[c]) * on;
		}
		/* 2. the ear */
		for (c = 0; c < 2 && self->now_muffle > 0.05f; c++)
		{
			self->low[c][2] += (in[c] - self->low[c][2]) * ear_low;
			self->low[c][3] += (self->low[c][2] - self->low[c][3]) * ear_low;
			in[c] = self->low[c][3] * ear_gain;
		}
		/* 3. the ringing: a few tones close together that beat, never quite the
		 * same in both ears */
		if (self->now_ring > 0.0005f)
		{
			self->wobble += 2.0 * G_PI * 0.31 / self->rate;
			for (c = 0; c < 2; c++)
			{
				gfloat tone = 0.0f;

				for (k = 0; k < 3; k++)
				{
					self->phase[c][k] += 2.0 * G_PI * (tones[k] + 9.0 * c) / self->rate;
					if (self->phase[c][k] > 2.0 * G_PI)
						self->phase[c][k] -= 2.0 * G_PI;
					tone += parts[k] * (gfloat)sin(self->phase[c][k]);
				}
				in[c] += tone * self->now_ring * RING_LEVEL * (0.88f + 0.12f * (gfloat)sin(self->wobble + 1.3 * c));
			}
			if (self->wobble > 2.0 * G_PI)
				self->wobble -= 2.0 * G_PI;
		}
		samples[i * 2] = in[0];
		samples[i * 2 + 1] = in[1];
	}
}

/* ── the player's ears ───────────────────────────────────────────────── */

/**
 * craft_client_ears_state: (skip)
 * @self: a client
 * @ringing: seconds they ring yet
 *
 * What HEARING says.
 */
void
craft_client_ears_state(
	CraftClient *self,
	gdouble      ringing
){
	self->ringing = isfinite(ringing) ? CLAMP(ringing, 0.0, 86400.0) : 0.0;
}

/* the best of what is worn: decibels, and whether it is electronic */
static gdouble
worn(
	CraftClient *self,
	gboolean    *electronic
){
	gdouble best = 0.0;
	guint i;

	*electronic = FALSE;
	for (i = 0; self->hearing != NULL && i < CRAFT_ARMOUR_N_SLOTS; i++)
	{
		const CraftEarSpec *e = craft_item_stack_is_empty(&self->armour[i]) ? NULL
		                        : craft_hearing_table_ears(self->hearing, self->armour[i].item);

		if (e != NULL && e->protects > best)
		{
			best = e->protects;
			*electronic = e->electronic;
		}
	}
	return best;
}

/**
 * craft_client_ears_frame: (skip)
 * @self: a client
 * @filter: (nullable): what plays, or %NULL without a loudspeaker
 * @dt: seconds since the last frame
 */
void
craft_client_ears_frame(
	CraftClient    *self,
	CraftEarFilter *filter,
	gdouble         dt
){
	gboolean electronic;
	gdouble guard;

	/* (between two HEARINGs the client counts by itself) */
	if (self->state == CRAFT_CLIENT_PLAYING && !craft_client_world_paused(self))
		self->ringing = MAX(self->ringing - dt, 0.0);
	if (filter == NULL)
		return;
	if (self->state != CRAFT_CLIENT_PLAYING)
	{
		craft_ear_filter_set(filter, 0.0, 0.0, 0.0, FALSE);
		return;
	}
	guard = worn(self, &electronic);
	craft_ear_filter_set(filter,
	                     craft_hearing_ring_strength(self->ringing) * craft_config_get_double(self->config, "client.audio.tinnitus_volume") *
	                     MIN(craft_config_get_double(self->config, "client.audio.master_volume") * 2.0, 1.0),
	                     craft_hearing_ring_muffle(self->ringing), guard, electronic);
}

/**
 * craft_client_ears_hud: (skip)
 * @self: a client
 * @scale: the HUD's
 *
 * An ear with waves above the hotbar's right end while they ring, fainter as
 * they get better, with how long yet: nobody should need sound to know.
 */
void
craft_client_ears_hud(
	CraftClient *self,
	gint         scale
){
	gdouble strength = craft_hearing_ring_strength(self->ringing);
	gfloat u = (gfloat)scale * 1.5f;
	Vector2 c;
	guint8 a;
	gint k;

	if (self->ringing <= 0.0)
		return;
	c.x = (gfloat)self->width - 62.0f * (gfloat)scale;
	c.y = (gfloat)self->height - 62.0f * (gfloat)scale;
	a = (guint8)(130.0 + 125.0 * strength);
	/* a dark ground, so that it is seen on snow too */
	DrawRectangleRounded((Rectangle){ c.x - 9.0f * u, c.y - 9.0f * u, 46.0f * u, 19.0f * u }, 0.35f, 6, (Color){ 10, 12, 16, (guint8)(a / 2) });
	/* the ear: a hook and its lobe */
	DrawRing(c, 3.8f * u, 5.8f * u, 170.0f, 390.0f, 24, (Color){ 240, 214, 190, a });
	DrawRing((Vector2){ c.x - 0.6f * u, c.y + 3.4f * u }, 1.6f * u, 3.6f * u, 20.0f, 200.0f, 18, (Color){ 240, 214, 190, a });
	DrawCircleV((Vector2){ c.x, c.y - 0.3f * u }, 1.5f * u, (Color){ 240, 214, 190, a });
	/* the ringing: one to three arcs that breathe */
	for (k = 0; k < 1 + (gint)(strength * 2.99); k++)
	{
		gfloat r = (8.2f + 3.2f * (gfloat)k) * u;

		DrawRing(c, r, r + 1.3f * u, -36.0f, 36.0f, 14,
		         (Color){ 255, 110, 80, (guint8)(a * (0.65 + 0.35 * sin(GetTime() * 7.0 - 1.1 * k))) });
	}
	{
		g_autofree gchar *text = (self->ringing >= 60.0) ? g_strdup_printf("%d min", (gint)ceil(self->ringing / 60.0))
		                         : g_strdup_printf("%d s", (gint)ceil(self->ringing));

		DrawText(text, (gint)(c.x + 19.0f * u), (gint)(c.y - 3.0f * u), 8 * scale, (Color){ 255, 225, 205, a });
	}
}
