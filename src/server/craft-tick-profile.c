/* craft-tick-profile.c - where a tick's time goes (0.72)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Always on: a handful of clock reads a tick. Each region times its own
 * phases while it ticks (CraftTickRegion.phase_us, the ticking thread's);
 * the global tick adds up those of the idle regions and its own, and keeps
 * the lengths of the last ticks (a minute's worth at 20 a second), from
 * which /tick and craft_server_get_tick_profile() work out percentiles.
 */

#include "librecraft.h"
#include "craft-server-private.h"

#include <string.h>

static const gchar *const phase_names[CRAFT_TICK_N_PHASES] = {
	"packets", "views", "entities", "blocks", "weather", "spawning", "players", "sending",
	"before the regions", "waiting for regions", "after the regions"
};

/**
 * craft_tick_phase_get_name:
 * @phase: a phase
 *
 * Returns: what it is called
 */
const gchar *
craft_tick_phase_get_name(
	CraftTickPhase phase
){
	return (guint)phase < CRAFT_TICK_N_PHASES ? phase_names[phase] : "?";
}

/**
 * craft_tick_profile_region: (skip)
 * @self: the server
 * @region: an idle region
 *
 * Global tick: takes what @region measured since the last time.
 */
void
craft_tick_profile_region(
	CraftServer     *self,
	CraftTickRegion *region
){
	guint i;

	for (i = 0; i < CRAFT_TICK_FIRST_GLOBAL; i++)
	{
		self->profile_sum[i] += region->phase_us[i];
		region->phase_us[i] = 0;
	}
}

/**
 * craft_tick_profile_tick: (skip)
 * @self: the server
 * @us: how long the tick took
 *
 * Global tick, holding stats_lock.
 */
void
craft_tick_profile_tick(
	CraftServer *self,
	gint64       us
){
	guint i;

	self->profile_ring[self->profile_at] = (guint32)CLAMP(us, 0, G_MAXUINT32);
	self->profile_at = (self->profile_at + 1) % CRAFT_TICK_PROFILE_TICKS;
	self->profile_ticks++;
	for (i = 0; i < CRAFT_TICK_N_PHASES; i++)
	{
		self->profile_done[i] += self->profile_sum[i];
		self->profile_sum[i] = 0;
	}
}

static gint
by_size(
	gconstpointer a,
	gconstpointer b
){
	guint32 x = *(const guint32 *)a;
	guint32 y = *(const guint32 *)b;

	return (x > y) - (x < y);
}

/**
 * craft_server_get_tick_profile:
 * @self: a server
 * @out: (out caller-allocates): the profile
 *
 * Any thread. The averages are since the server started or since
 * craft_server_reset_tick_profile(); the percentiles are of the last
 * #CRAFT_TICK_PROFILE_TICKS ticks at most. Region phases are added up over
 * all regions, which tick side by side: their sum can be more than a tick.
 */
void
craft_server_get_tick_profile(
	CraftServer      *self,
	CraftTickProfile *out
){
	guint32 *sorted;
	guint n;
	guint i;

	g_return_if_fail(CRAFT_IS_SERVER(self));
	g_return_if_fail(out != NULL);
	memset(out, 0, sizeof(*out));
	sorted = g_new(guint32, CRAFT_TICK_PROFILE_TICKS);
	g_mutex_lock(&self->stats_lock);
	out->ticks = self->profile_ticks;
	n = (guint)MIN(self->profile_ticks, (guint64)CRAFT_TICK_PROFILE_TICKS);
	memcpy(sorted, self->profile_ring, n * sizeof(guint32));
	for (i = 0; i < CRAFT_TICK_N_PHASES && out->ticks > 0; i++)
		out->phase_ms[i] = self->profile_done[i] / 1000.0 / out->ticks;
	g_mutex_unlock(&self->stats_lock);
	if (n > 0)
	{
		gdouble sum = 0.0;

		qsort(sorted, n, sizeof(guint32), by_size);
		for (i = 0; i < n; i++)
			sum += sorted[i];
		out->mean_ms = sum / n / 1000.0;
		out->p50_ms = sorted[n / 2] / 1000.0;
		out->p95_ms = sorted[MIN(n - 1, n * 95 / 100)] / 1000.0;
		out->p99_ms = sorted[MIN(n - 1, n * 99 / 100)] / 1000.0;
		out->max_ms = sorted[n - 1] / 1000.0;
	}
	g_free(sorted);
}

/**
 * craft_server_reset_tick_profile:
 * @self: a server
 *
 * Any thread: measuring starts again.
 */
void
craft_server_reset_tick_profile(
	CraftServer *self
){
	g_return_if_fail(CRAFT_IS_SERVER(self));
	g_mutex_lock(&self->stats_lock);
	memset(self->profile_done, 0, sizeof(self->profile_done));
	self->profile_ticks = 0;
	self->profile_at = 0;
	g_mutex_unlock(&self->stats_lock);
}

/**
 * craft_server_describe_tick_profile:
 * @self: a server
 *
 * Returns: (transfer full): the profile as the lines /tick prints
 */
gchar *
craft_server_describe_tick_profile(
	CraftServer *self
){
	CraftTickProfile p;
	GString *out = g_string_new(NULL);
	guint i;

	g_return_val_if_fail(CRAFT_IS_SERVER(self), NULL);
	craft_server_get_tick_profile(self, &p);
	g_string_append_printf(out, "%" G_GUINT64_FORMAT " ticks: %.2f ms on average, half under %.2f, 95%% under %.2f, 99%% under %.2f, longest %.2f",
	                       p.ticks, p.mean_ms, p.p50_ms, p.p95_ms, p.p99_ms, p.max_ms);
	for (i = 0; i < CRAFT_TICK_N_PHASES; i++)
		g_string_append_printf(out, "\n  %s%s: %.3f ms", i < CRAFT_TICK_FIRST_GLOBAL ? "regions, " : "", phase_names[i], p.phase_ms[i]);
	return g_string_free(out, FALSE);
}
