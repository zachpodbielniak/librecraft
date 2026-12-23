/* craft-load.h - many scripted players at once (0.72)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Header-only, shared by tests/test-load.c and tools/craft-loadtest.c.
 * Unlike craft-test-bot.h's Bot these keep nothing of the world: they
 * count what arrives, walk, build, dig, talk and form parties, and leave
 * the processor to the server. A few threads drive them all.
 */

#ifndef CRAFT_LOAD_H
#define CRAFT_LOAD_H

#include <librecraft.h>

#include <math.h>
#include <string.h>

#define LOAD_THREADS   (4)
#define LOAD_STEP_MS   (50)
#define LOAD_PARTY     (4)     /* players to a party */

typedef struct
{
	CraftConnection *conn;
	guint            index;
	guint            steps;
	gdouble          pos[3];
	gdouble          home[3];
	gdouble          heading;
	gboolean         in;        /* WELCOME came */
	guint            chunks;
	guint            packets;
	guint            changes;   /* blocks changed, its own and others' */
	guint            fluids;    /* cells of BLOCK_STATES packets: fluid that moved */
	guint            players;   /* PLAYER_* and ENTITY_* packets */
	guint            parties;   /* PARTY packets that say it is in one */
	gchar           *kicked;
} LoadBot;

typedef struct
{
	LoadBot  *bots;
	guint     n;
	gdouble   spread;           /* blocks between the groups' homes; 0: all at spawn */
	guint16   block;            /* what they build with */
	gboolean  idle;             /* they stand still and touch nothing */
	gint      running;          /* atomic */
	GThread  *threads[LOAD_THREADS];
} Load;

typedef struct
{
	Load  *load;
	guint  first;
} LoadDriver;

static void
load_send(
	LoadBot     *b,
	CraftPacket *p
){
	craft_connection_send(b->conn, p);
	craft_packet_unref(p);
}

static void
load_chat(
	LoadBot     *b,
	const gchar *line
){
	load_send(b, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
}

static void
load_read(
	Load    *load,
	LoadBot *b
){
	CraftPacket *p;

	while ((p = craft_connection_receive(b->conn, 0)) != NULL)
	{
		GVariant *body = craft_packet_get_body(p);

		b->packets++;
		switch (craft_packet_get_packet_type(p))
		{
		case CRAFT_PACKET_WELCOME:
			g_variant_lookup(body, "spawn", "(ddd)", &b->pos[0], &b->pos[1], &b->pos[2]);
			/* a group shares a home; the groups stand in a square around the spawn */
			{
				guint group = b->index / LOAD_PARTY;
				guint side = (guint)ceil(sqrt((load->n + LOAD_PARTY - 1) / LOAD_PARTY));

				b->home[0] = b->pos[0] + ((gdouble)(group % side) - (side - 1) / 2.0) * load->spread;
				b->home[1] = b->pos[1];
				b->home[2] = b->pos[2] + ((gdouble)(group / side) - (side - 1) / 2.0) * load->spread;
			}
			memcpy(b->pos, b->home, sizeof(b->pos));
			b->heading = b->index * 2.399963;
			b->in = TRUE;
			break;
		case CRAFT_PACKET_CHUNK:
			b->chunks++;
			break;
		case CRAFT_PACKET_BLOCK_CHANGE:
			b->changes++;
			break;
		case CRAFT_PACKET_BLOCK_STATES:
			{
				g_autoptr(GVariant) cells = g_variant_get_child_value(body, 0);

				b->fluids += (guint)g_variant_n_children(cells);
				break;
			}
		case CRAFT_PACKET_ENTITY_ADD:
		case CRAFT_PACKET_ENTITY_MOVE:
		case CRAFT_PACKET_PLAYER_MOVE:
			b->players++;
			break;
		case CRAFT_PACKET_PARTY:
			{
				gboolean in = FALSE;

				g_variant_get_child(body, 0, "b", &in);
				b->parties += in ? 1 : 0;
				break;
			}
		case CRAFT_PACKET_DISCONNECT:
			g_free(b->kicked);
			b->kicked = g_variant_print(body, FALSE);
			break;
		default:
			break;
		}
		craft_packet_unref(p);
	}
}

/* load_step: a twentieth of a second of one player's life */
static void
load_step(
	Load    *load,
	LoadBot *b
){
	guint n = b->steps++;
	gdouble dx;
	gdouble dz;

	/* every few seconds another way; home when far from it */
	if (n % 80 == 79)
		b->heading += 1.7;
	dx = b->home[0] - b->pos[0];
	dz = b->home[2] - b->pos[2];
	if (dx * dx + dz * dz > 40.0 * 40.0)
		b->heading = atan2(dz, dx);
	b->pos[0] += cos(b->heading) * 4.3 * LOAD_STEP_MS / 1000.0;
	b->pos[2] += sin(b->heading) * 4.3 * LOAD_STEP_MS / 1000.0;
	load_send(b, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", b->pos[0], b->pos[1], b->pos[2],
	                                     b->heading * 57.29578, 0.0, TRUE));
	/* a party of each group: the first asks the others, who join */
	if (n == 40 + b->index % LOAD_PARTY * 10 && b->index % LOAD_PARTY != 0)
	{
		LoadBot *leader = &load->bots[b->index - b->index % LOAD_PARTY];
		g_autofree gchar *line = g_strdup_printf("/party invite Load%u", b->index);

		load_chat(leader, line);
	}
	if (n == 90 && b->index % LOAD_PARTY != 0)
		load_chat(b, "/party join");
	/* build something two blocks up and dig it again */
	if (n > 20 && n % 20 == b->index % 20)
	{
		gint x = (gint)floor(b->pos[0]);
		gint y = (gint)floor(b->pos[1]);
		gint z = (gint)floor(b->pos[2]);

		if (n / 20 % 2 == 0)
			load_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x + 2, y, z, load->block));
		else
		{
			load_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG_START, "(iii)", x, y - 1, z));
			load_send(b, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", x, y - 1, z));
		}
	}
	if (n % 400 == 200 + b->index % 200)
		load_chat(b, "hello from the load test");
}

static gpointer
load_main(
	gpointer data
){
	LoadDriver *d = data;
	Load *load = d->load;
	gint64 next = g_get_monotonic_time();
	guint i;

	while (g_atomic_int_get(&load->running))
	{
		gint64 now;

		for (i = d->first; i < load->n; i += LOAD_THREADS)
		{
			LoadBot *b = &load->bots[i];

			load_read(load, b);
			if (b->in && b->kicked == NULL && !load->idle)
				load_step(load, b);
		}
		next += LOAD_STEP_MS * 1000;
		now = g_get_monotonic_time();
		if (next > now)
			g_usleep((gulong)(next - now));
		else
			next = now;
	}
	g_free(d);
	return NULL;
}

static G_GNUC_UNUSED Load *
load_start(
	CraftServer *server,
	guint        n,
	gdouble      spread,
	guint16      block,
	gboolean     idle
){
	Load *load = g_new0(Load, 1);
	guint i;

	load->n = n;
	load->spread = spread;
	load->block = block;
	load->idle = idle;
	load->bots = g_new0(LoadBot, n);
	load->running = 1;
	for (i = 0; i < n; i++)
	{
		CraftConnection *end = NULL;
		g_autofree gchar *name = g_strdup_printf("Load%u", i);

		load->bots[i].index = i;
		craft_local_connection_new_pair(&load->bots[i].conn, &end);
		craft_server_add_connection(server, end);
		g_object_unref(end);
		load_send(&load->bots[i], craft_packet_new_printf(CRAFT_PACKET_HELLO, "(uss)", CRAFT_PROTOCOL_VERSION, name, "load"));
	}
	for (i = 0; i < LOAD_THREADS; i++)
	{
		LoadDriver *d = g_new0(LoadDriver, 1);

		d->load = load;
		d->first = i;
		load->threads[i] = g_thread_new("load", load_main, d);
	}
	return load;
}

/* load_stop: they stand still; their counts can be read now */
static G_GNUC_UNUSED void
load_stop(
	Load *load
){
	guint i;

	g_atomic_int_set(&load->running, 0);
	for (i = 0; i < LOAD_THREADS; i++)
		g_thread_join(load->threads[i]);
	for (i = 0; i < load->n; i++)
		load_read(load, &load->bots[i]);
}

static G_GNUC_UNUSED void
load_free(
	Load *load
){
	guint i;

	for (i = 0; i < load->n; i++)
	{
		if (!craft_connection_is_closed(load->bots[i].conn))
			craft_connection_close(load->bots[i].conn, "bye");
		g_object_unref(load->bots[i].conn);
		g_free(load->bots[i].kicked);
	}
	g_free(load->bots);
	g_free(load);
}

#endif /* CRAFT_LOAD_H */
