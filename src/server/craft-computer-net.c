/* craft-computer-net.c - modems and http for computers
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Both reach beyond one computer's region, so both go through the server:
 *
 * Modems: a computer's transmit is queued (any region thread) and the
 * global tick, while every region is idle, hands it to each other
 * computer within server.computers.modem_range that has the channel
 * open, as a `modem_message` event (channel, reply channel, message,
 * distance).
 *
 * HTTP (opt-in: server.computers.capabilities.http): a request is checked
 * where it is made (scheme, the host allow-list, the per-computer rate)
 * and then runs on one service thread with its own main context.  There
 * the host is resolved, private, loopback, link-local and similar
 * addresses are refused, and the connection is pinned to the address
 * that passed (libsoup's remote-connectable), so a second DNS answer
 * cannot redirect it.  The body is read up to max_response_bytes.  The
 * answer comes back through a queue and the global tick delivers it to
 * the computer by id as `http_success` (id, status, body) or
 * `http_failure` (id, reason).
 *
 * Websockets (opt-in: server.computers.capabilities.websocket) are
 * checked and pinned the same way and then live on the http thread, in
 * self->sockets.  What happens to them (connected, a message, closed)
 * comes back as NetEvents and the global tick hands each to its computer
 * if that computer still has the socket open; a socket nobody knows any
 * more (the computer stopped, or its chunk unloaded) is closed instead.
 */

#include "craft-server-private.h"

#include <libsoup/soup.h>

#define HTTP_TIMEOUT_SECONDS (15)
#define HTTP_CHUNK           (65536)
#define HTTP_DEADLINE_SECONDS (45)
#define MODEM_QUEUE_MAX      (4096)

/*
 * Fix: CWE-770 Allocation of Resources Without Limits - a far end may send
 * messages as fast as the network carries them, each up to
 * http.max_response_bytes, and the http thread queued every one for the
 * global tick, which hands out 4096 a tick: the queue (and the memory
 * behind it) grew without bound.  NET_EVENTS_MAX caps the queued events,
 * NET_MESSAGE_BYTES_MAX the bytes of messages among them (all servers of
 * the process together); a message past either is dropped.
 */
#define NET_EVENTS_MAX         (4096)
#define NET_MESSAGE_BYTES_MAX  (8 * 1024 * 1024)
#define NET_ERROR_MAX          (256)

static gint message_bytes_queued = 0;

/*
 * Fix: CWE-770 Allocation of Resources Without Limits - a computer may call
 * websocket send() as often as its instruction budget allows, and each
 * message (up to max_response_bytes) waited for the http thread with no
 * bound on how many were in flight.  WS_SEND_BYTES_MAX caps the bytes
 * waiting to be sent (all computers of the process together); a send past
 * it fails with "send backlog full" and the program may try again later.
 */
#define WS_SEND_BYTES_MAX (8 * 1024 * 1024)

static gint ws_send_bytes_queued = 0;

typedef struct
{
	guint32  sender;
	gint     pos[3];
	gint     range;      /* how far the sender reaches (its radio's, 0.39) */
	guint    channel;
	guint    reply;
	gchar   *message;
	/* a robot command (0.40) instead of a message: its robot, code, what, arguments */
	guint64  robot;
	gchar    code[16];
	gchar   *command;
	GVariant *args;
} ModemMessage;

/* a robot hears commands this far with its own radio */
#define ROBOT_RADIO (128)
/* robot commands delivered a tick, at most */
#define ROBOT_COMMANDS (64)

/* a place a message goes out from: its sender, or a relay that heard it (0.39) */
typedef struct
{
	gint pos[3];
	gint range;
} Transmitter;

/* relays a message passes through, at most */
#define RELAY_HOPS (4)
/* Fix: CWE-400 - finding the relays that pass a message on looks at every
 * relay for every transmitter: relays considered at all, and transmitters a
 * message may reach, are capped, and messages from the same place share
 * their transmitter list within one delivery pass */
#define RELAYS_MAX        (256)
#define TRANSMITTERS_MAX  (64)

typedef struct
{
	guint32  computer;
	guint    id;
	gboolean ok;
	guint    status;
	GBytes  *body;       /* (nullable) */
	gchar   *error;      /* (nullable) */
} HttpResult;

typedef struct
{
	guint32   computer;
	guint     id;
	GVariant *event;     /* `(sav)` */
	gint      bytes;     /* counted in message_bytes_queued (a websocket message) */
} NetEvent;

typedef struct
{
	CraftServer             *server;
	guint32                  computer;
	guint                    id;
	SoupSession             *session;
	SoupWebsocketConnection *conn;
} WsConn;

typedef struct
{
	CraftServer  *server;
	guint32       computer;
	guint         id;
	gboolean      close_all;   /* every socket of @computer */
	GBytes       *data;        /* (nullable) a message to send; none: close */
	gint          bytes;       /* counted in ws_send_bytes_queued */
} WsCommand;

typedef struct
{
	CraftServer  *server;
	guint32       computer;
	guint         id;
	gboolean      websocket;   /* connect a websocket instead of a GET */
	GUri         *uri;
	gsize         max_bytes;
	gboolean      deny_private;
	SoupSession  *session;
	SoupMessage  *msg;
	GInputStream *stream;
	GByteArray   *body;
	GCancellable *cancel;     /* fires at the overall deadline */
	GSource      *deadline;   /* (nullable) the deadline's timeout */
} HttpRequest;

static void
modem_message_free(
	gpointer data
){
	ModemMessage *m = data;

	g_free(m->message);
	g_free(m->command);
	g_clear_pointer(&m->args, g_variant_unref);
	g_free(m);
}

static void
http_result_free(
	gpointer data
){
	HttpResult *r = data;

	g_clear_pointer(&r->body, g_bytes_unref);
	g_free(r->error);
	g_free(r);
}

static void
net_event_free(
	gpointer data
){
	NetEvent *e = data;

	if (e->bytes > 0)
		g_atomic_int_add(&message_bytes_queued, -e->bytes);
	g_variant_unref(e->event);
	g_free(e);
}

static void
push_event(
	CraftServer *self,
	guint32      computer,
	guint        id,
	GVariant    *event
){
	NetEvent *e = g_new0(NetEvent, 1);

	e->computer = computer;
	e->id = id;
	e->event = g_variant_ref_sink(event);
	g_async_queue_push(self->net_events, e);
}

/*
 * push_message:
 *
 * push_event() for a websocket message, which a far end may send without
 * end: dropped when the queue or its bytes are at their caps (see
 * NET_EVENTS_MAX).  The count includes events other than messages; those
 * are one per socket event and never the flood.
 */
static void
push_message(
	CraftServer *self,
	guint32      computer,
	guint        id,
	GVariant    *event,
	gsize        len
){
	NetEvent *e;
	gint bytes = (gint)MIN(len + 64, (gsize)G_MAXINT / 2);

	g_variant_ref_sink(event);
	if (g_async_queue_length(self->net_events) >= NET_EVENTS_MAX ||
	    g_atomic_int_get(&message_bytes_queued) + bytes > NET_MESSAGE_BYTES_MAX)
	{
		g_variant_unref(event);
		return;
	}
	e = g_new0(NetEvent, 1);
	e->computer = computer;
	e->id = id;
	e->event = event;
	e->bytes = bytes;
	g_atomic_int_add(&message_bytes_queued, bytes);
	g_async_queue_push(self->net_events, e);
}

/*
 * clean_text:
 *
 * A text from the network (a libsoup error naming what the far end sent)
 * made safe to put into an event: valid UTF-8 (a %s of g_variant_new_parsed()
 * criticals on anything else) and short.
 *
 * Fix: CWE-20 Improper Input Validation - the message of a failed request
 * was passed on as it came.
 */
static gchar *
clean_text(
	const gchar *text
){
	const gchar *source = (text != NULL) ? text : "";
	g_autofree gchar *valid = g_utf8_make_valid(source, (gssize)strnlen(source, NET_ERROR_MAX * 4));
	gchar *cut = valid + NET_ERROR_MAX;

	if (strlen(valid) > NET_ERROR_MAX)
	{
		/* back to the start of a character */
		while (cut > valid && ((guchar)*cut & 0xc0) == 0x80)
			cut--;
		*cut = '\0';
	}
	return g_steal_pointer(&valid);
}

static gint64
socket_key(
	guint32 computer,
	guint   id
){
	return (gint64)(((guint64)computer << 32) | (guint64)id);
}

static void
ws_conn_free(
	gpointer data
){
	WsConn *w = data;

	if (w->conn != NULL)
	{
		g_signal_handlers_disconnect_by_data(w->conn, w);
		if (soup_websocket_connection_get_state(w->conn) == SOUP_WEBSOCKET_STATE_OPEN)
			soup_websocket_connection_close(w->conn, SOUP_WEBSOCKET_CLOSE_GOING_AWAY, NULL);
		g_object_unref(w->conn);
	}
	g_clear_object(&w->session);
	g_free(w);
}

static void
http_request_free(
	HttpRequest *req
){
	if (req->deadline != NULL)
	{
		g_source_destroy(req->deadline);
		g_source_unref(req->deadline);
	}
	g_clear_object(&req->cancel);
	g_clear_object(&req->stream);
	g_clear_object(&req->msg);
	g_clear_object(&req->session);
	g_clear_pointer(&req->uri, g_uri_unref);
	if (req->body != NULL)
		g_byte_array_unref(req->body);
	g_free(req);
}

/**
 * craft_computer_net_init: (skip)
 * @self: the server
 */
void
craft_computer_net_init(
	CraftServer *self
){
	self->modem_queue = g_async_queue_new_full(modem_message_free);
	self->http_results = g_async_queue_new_full(http_result_free);
	self->net_events = g_async_queue_new_full(net_event_free);
	self->sockets = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, ws_conn_free);
	self->modem_range = (gint)craft_config_get_int(self->config, "server.computers.modem_range");
	self->radio_mast_range = (gint)craft_config_get_int(self->config, "server.computers.radio_mast_range");
	self->radio_max_range = (gint)craft_config_get_int(self->config, "server.computers.radio_max_range");
	self->pocket_radio_range = (gint)craft_config_get_int(self->config, "server.computers.pocket_radio_range");
}

static gpointer
http_thread_main(
	gpointer data
){
	CraftServer *self = data;

	g_main_context_push_thread_default(self->http_context);
	g_main_loop_run(self->http_loop);
	g_main_context_pop_thread_default(self->http_context);
	return NULL;
}

/**
 * craft_computer_net_clear: (skip)
 * @self: the server
 *
 * Stops the http thread (requests in flight are dropped).
 */
void
craft_computer_net_clear(
	CraftServer *self
){
	if (self->http_thread != NULL)
	{
		g_main_loop_quit(self->http_loop);
		g_thread_join(self->http_thread);
		self->http_thread = NULL;
	}
	/* the thread is gone: its sockets may be dropped from here */
	g_clear_pointer(&self->sockets, g_hash_table_unref);
	g_clear_pointer(&self->http_loop, g_main_loop_unref);
	g_clear_pointer(&self->http_context, g_main_context_unref);
	g_clear_pointer(&self->modem_queue, g_async_queue_unref);
	g_clear_pointer(&self->http_results, g_async_queue_unref);
	g_clear_pointer(&self->net_events, g_async_queue_unref);
}

/* ── modems ──────────────────────────────────────────────────────────── */

/**
 * craft_computer_net_transmit: (skip)
 * @self: the server
 * @sender: the sending computer's id
 * @pos: (array fixed-size=3): where it is
 * @channel: the channel
 * @reply: the channel replies should go to
 * @message: the message
 *
 * Queues a transmission (any thread).
 */
void
craft_computer_net_transmit(
	CraftServer *self,
	guint32      sender,
	const gint  *pos,
	gint         range,
	guint        channel,
	guint        reply,
	const gchar *message
){
	ModemMessage *m;

	/*
	 * Fix: CWE-770 Allocation of Resources Without Limits - delivery drains
	 * 1024 messages a tick, but a program could queue tens of thousands of
	 * 64 KiB messages in one resume; past this the extras are dropped.
	 */
	if (g_async_queue_length(self->modem_queue) >= MODEM_QUEUE_MAX)
		return;
	m = g_new0(ModemMessage, 1);
	m->sender = sender;
	memcpy(m->pos, pos, sizeof(m->pos));
	m->range = MAX(range, self->modem_range);
	m->channel = channel;
	m->reply = reply;
	m->message = g_strdup(message);
	g_async_queue_push(self->modem_queue, m);
}

/**
 * craft_computer_net_robot: (skip)
 * @self: the server
 * @sender: the commanding computer's id
 * @pos: (array fixed-size=3): where it is
 * @range: how far its radio reaches
 * @robot: the robot's lasting id
 * @code: its pairing code (six digits)
 * @command: what to do (see craft_robots_command())
 * @args: (transfer none) (nullable): its arguments
 *
 * Queues a radio command for a robot (any region thread); the global tick
 * delivers it with the messages, and the sender gets `robot_reply`.
 */
void
craft_computer_net_robot(
	CraftServer *self,
	guint32      sender,
	const gint  *pos,
	gint         range,
	guint64      robot,
	const gchar *code,
	const gchar *command,
	GVariant    *args
){
	ModemMessage *m;

	if (g_async_queue_length(self->modem_queue) >= MODEM_QUEUE_MAX)
		return;
	m = g_new0(ModemMessage, 1);
	m->sender = sender;
	memcpy(m->pos, pos, sizeof(m->pos));
	m->range = MAX(range, self->modem_range);
	m->robot = robot;
	g_strlcpy(m->code, code, sizeof(m->code));
	m->command = g_strdup(command);
	m->args = (args != NULL) ? g_variant_ref_sink(args) : NULL;
	m->message = g_strdup("");
	g_async_queue_push(self->modem_queue, m);
}

typedef struct
{
	guint32   computer;
	GVariant *event;    /* (owned) */
} Reply;

static void
deliver_reply(
	CraftComputer *c,
	gpointer       data
){
	Reply *r = data;

	if (r->event != NULL && craft_computer_get_id(c) == r->computer)
		craft_computer_queue_event(c, g_steal_pointer(&r->event));
}

/* every computer of every region, for delivery (regions are idle) */
static void
each_computer(
	CraftServer *self,
	void       (*fn) (CraftComputer *c, gpointer data),
	gpointer     data
){
	guint i;

	for (i = 0; i < self->regions->len; i++)
	{
		CraftTickRegion *r = g_ptr_array_index(self->regions, i);
		GHashTableIter iter;
		gpointer v;
		guint k;

		g_hash_table_iter_init(&iter, r->block_entities);
		while (g_hash_table_iter_next(&iter, NULL, &v))
			if (CRAFT_IS_COMPUTER(v))
				fn(v, data);
		/* the computers its robots carry (0.40) */
		for (k = 0; k < r->entities->len; k++)
		{
			CraftEntity *e = g_ptr_array_index(r->entities, k);

			if (CRAFT_IS_ROBOT(e) && !craft_entity_is_removed(e))
				fn(craft_robot_get_computer(CRAFT_ROBOT(e)), data);
		}
		/* the pocket computers its players carry (0.39) */
		for (k = 0; k < r->sessions->len; k++)
		{
			CraftSession *s = g_ptr_array_index(r->sessions, k);

			if (s->pocket != NULL)
				fn(s->pocket, data);
		}
	}
}

/**
 * craft_computer_net_each: (skip)
 * @self: the server (its global tick: the regions rest)
 * @fn: called for each
 * @data: for @fn
 *
 * Every computer there is: standing, in a robot, in a pocket.
 */
void
craft_computer_net_each(
	CraftServer *self,
	void       (*fn) (CraftComputer *c, gpointer data),
	gpointer     data
){
	each_computer(self, fn, data);
}

typedef struct
{
	ModemMessage *m;
	GArray       *from;   /* (element-type Transmitter) the sender, then the relays that repeat it */
} Delivery;

static gdouble
distance(
	const gint *a,
	const gint *b
){
	return sqrt((gdouble)(a[0] - b[0]) * (a[0] - b[0]) + (gdouble)(a[1] - b[1]) * (a[1] - b[1]) +
	            (gdouble)(a[2] - b[2]) * (a[2] - b[2]));
}

/*
 * deliver_modem:
 *
 * A computer hears a message from the first transmitter (the sender,
 * then relays in the order they repeated it) whose signal reaches it: as
 * far as the transmitter's range, or its own radio's when that is longer
 * (a tall antenna hears far).  The distance it is told is to that
 * transmitter, so gps works out a relay's position, not the sender's.
 */
static void
deliver_modem(
	CraftComputer *c,
	gpointer       data
){
	Delivery *d = data;
	gint at[3];
	gint hears;
	guint i;

	if (craft_computer_get_id(c) == d->m->sender || !craft_computer_modem_is_open(c, d->m->channel))
		return;
	craft_computer_get_position(c, &at[0], &at[1], &at[2]);
	hears = craft_computer_get_radio_range(c);
	for (i = 0; i < d->from->len; i++)
	{
		const Transmitter *t = &g_array_index(d->from, Transmitter, i);
		gdouble dist = distance(at, t->pos);

		/* a satellite in orbit (0.44): radio to radio reaches anywhere in the
		 * same world (both ends need a radio, not just the built-in modem) */
		if (dist > MAX(t->range, hears) &&
		    !(hears > 0 && craft_server_get_default() != NULL && t->range > craft_server_get_default()->modem_range &&
		      craft_progression_satellites(craft_server_get_default()) > 0 &&
		      craft_dimension_at(at[0], at[2]) == craft_dimension_at(t->pos[0], t->pos[2])))
			continue;
		craft_computer_queue_event(c, g_variant_new_parsed("('modem_message', [<%u>, <%u>, <%s>, <%i>])", d->m->channel,
		                                                   d->m->reply, d->m->message, (gint32)floor(dist)));
		return;
	}
}

/* every radio relay of every region (regions are idle) */
static GArray *
all_relays(
	CraftServer *self
){
	GArray *out = g_array_new(FALSE, FALSE, sizeof(Transmitter));
	guint i;

	for (i = 0; i < self->regions->len; i++)
	{
		CraftTickRegion *r = g_ptr_array_index(self->regions, i);
		GHashTableIter iter;
		gpointer v;

		g_hash_table_iter_init(&iter, r->block_entities);
		while (g_hash_table_iter_next(&iter, NULL, &v) && out->len < RELAYS_MAX)
			if (CRAFT_IS_RADIO(v) && craft_radio_is_relay(CRAFT_RADIO(v)))
			{
				Transmitter t;

				craft_block_entity_get_position(CRAFT_BLOCK_ENTITY(v), &t.pos[0], &t.pos[1], &t.pos[2]);
				t.range = craft_radio_get_range(CRAFT_RADIO(v));
				g_array_append_val(out, t);
			}
	}
	return out;
}

/*
 * transmitters:
 *
 * Where @m goes out from: its sender, then every relay one of those
 * reaches (each relay repeats it once, at most RELAY_HOPS deep).
 */
static GArray *
transmitters(
	ModemMessage *m,
	GArray       *relays
){
	GArray *from = g_array_new(FALSE, FALSE, sizeof(Transmitter));
	g_autofree gboolean *used = g_new0(gboolean, relays->len + 1);
	guint level_start = 0;
	guint hop;
	Transmitter first;

	memcpy(first.pos, m->pos, sizeof(first.pos));
	first.range = m->range;
	g_array_append_val(from, first);
	for (hop = 0; hop < RELAY_HOPS; hop++)
	{
		guint level_end = from->len;
		guint i;
		guint j;

		for (i = level_start; i < level_end; i++)
			for (j = 0; j < relays->len; j++)
			{
				const Transmitter *r = &g_array_index(relays, Transmitter, j);
				Transmitter t = g_array_index(from, Transmitter, i);

				if (used[j] || from->len >= TRANSMITTERS_MAX || distance(t.pos, r->pos) > MAX(t.range, r->range))
					continue;
				used[j] = TRUE;
				g_array_append_val(from, *r);
			}
		if (from->len == level_end)
			break;
		level_start = level_end;
	}
	return from;
}

typedef struct
{
	HttpResult *r;
	gboolean    done;
} HttpDelivery;

static void
deliver_http(
	CraftComputer *c,
	gpointer       data
){
	HttpDelivery *d = data;

	if (d->done || craft_computer_get_id(c) != d->r->computer)
		return;
	d->done = TRUE;
	if (d->r->ok)
	{
		gsize len;
		const gchar *bytes = g_bytes_get_data(d->r->body, &len);
		GVariantBuilder args;

		/* built by hand: the body is bytes (any encoding), one variant deep */
		g_variant_builder_init(&args, G_VARIANT_TYPE("av"));
		g_variant_builder_add(&args, "v", g_variant_new_uint32(d->r->id));
		g_variant_builder_add(&args, "v", g_variant_new_uint32(d->r->status));
		g_variant_builder_add(&args, "v", g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, bytes, len, 1));
		craft_computer_queue_event(c, g_variant_new("(sav)", "http_success", &args));
	}
	else
	{
		craft_computer_queue_event(c, g_variant_new_parsed("('http_failure', [<%u>, <%s>])", d->r->id, d->r->error));
	}
}

typedef struct
{
	NetEvent *e;
	gboolean  done;
	gboolean  closed;    /* the event says the socket is gone anyway */
} SocketDelivery;

static void
deliver_socket(
	CraftComputer *c,
	gpointer       data
){
	SocketDelivery *d = data;
	const gchar *name;

	if (d->done || craft_computer_get_id(c) != d->e->computer)
		return;
	g_variant_get_child(d->e->event, 0, "&s", &name);
	d->closed = (g_strcmp0(name, "websocket_closed") == 0 || g_strcmp0(name, "websocket_failure") == 0);
	if (!craft_computer_websocket_is_open(c, d->e->id))
		return;
	d->done = TRUE;
	craft_computer_queue_event(c, d->e->event);
	if (d->closed)
		craft_computer_websocket_forget(c, d->e->id);
}

static void each_computer (CraftServer *self, void (*fn) (CraftComputer *c, gpointer data), gpointer data);

/*
 * deliver_robot:
 *
 * A radio command reaches its robot when the robot is within the
 * sender's range or its own radio's, and the pairing code matches; the
 * sender is answered with `robot_reply` (robot id, ok, answer or why).
 */
static void
deliver_robot(
	CraftServer  *self,
	ModemMessage *m
){
	CraftRobot *r = craft_robots_find(self, m->robot);
	g_autofree gchar *hex = g_strdup_printf("%016" G_GINT64_MODIFIER "x", m->robot);
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) answer = NULL;
	GVariantBuilder args;
	Reply reply;
	gint at[3];
	gboolean ok = FALSE;
	const gchar *why = NULL;

	/* Fix: CWE-204 / CWE-307 - one answer for no robot, too far, a wrong
	 * code or a locked radio: nothing tells a guesser which it was */
	if (r == NULL)
		why = "no such robot in range";
	else
	{
		gdouble dx;
		gdouble dy;
		gdouble dz;

		craft_robot_get_block(r, at);
		dx = at[0] - m->pos[0];
		dy = at[1] - m->pos[1];
		dz = at[2] - m->pos[2];
		if (sqrt(dx * dx + dy * dy + dz * dz) > MAX(m->range, ROBOT_RADIO))
			why = "no such robot in range";
		/* Fix: CWE-287 - only who knows its code commands a robot */
		else if (!craft_robot_check_pairing(r, m->code))
			why = "no such robot in range";
		else
		{
			answer = craft_robots_command(r, NULL, m->command, m->args, &error);
			ok = (error == NULL);
			if (!ok)
				why = error->message;
			/* Fix: CWE-441 - a program that came by radio may be anybody's (0.87) */
			else if (g_strcmp0(m->command, "deploy") == 0)
				craft_internet_touched(self, CRAFT_NET_COMPUTER_ID(m->sender), CRAFT_NET_COMPUTER_ID(craft_computer_get_id(craft_robot_get_computer(r))));
		}
	}
	g_variant_builder_init(&args, G_VARIANT_TYPE("av"));
	g_variant_builder_add(&args, "v", g_variant_new_string(hex));
	g_variant_builder_add(&args, "v", g_variant_new_boolean(ok));
	if (ok && answer != NULL)
		g_variant_builder_add(&args, "v", answer);
	else if (!ok)
		g_variant_builder_add(&args, "v", g_variant_new_string(why));
	reply.computer = m->sender;
	reply.event = g_variant_ref_sink(g_variant_new("(sav)", "robot_reply", &args));
	each_computer(self, deliver_reply, &reply);
	g_clear_pointer(&reply.event, g_variant_unref);
}

/**
 * craft_computer_net_deliver: (skip)
 * @self: the server
 *
 * The global tick's part: hands out queued modem messages and http
 * answers.  Regions are idle, so their computers may be touched.
 */
void
craft_computer_net_deliver(
	CraftServer *self
){
	ModemMessage *m;
	HttpResult *r;
	NetEvent *e;
	guint n;

	g_autoptr(GArray) relays = NULL;
	guint robot_commands = 0;
	g_autoptr(GHashTable) routes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_array_unref);

	for (n = 0; n < 1024 && (m = g_async_queue_try_pop(self->modem_queue)) != NULL; n++)
	{
		g_autofree gchar *key = g_strdup_printf("%d,%d,%d,%d", m->pos[0], m->pos[1], m->pos[2], m->range);
		GArray *from;
		Delivery d;

		/* a robot command (0.40): to the robot, if near enough and the code is
		 * right; Fix: CWE-400 - at most ROBOT_COMMANDS a tick, the rest dropped */
		if (m->robot != 0)
		{
			if (robot_commands++ < ROBOT_COMMANDS)
				deliver_robot(self, m);
			modem_message_free(m);
			continue;
		}
		if (relays == NULL)
			relays = all_relays(self);
		from = g_hash_table_lookup(routes, key);
		if (from == NULL)
		{
			from = transmitters(m, relays);
			g_hash_table_insert(routes, g_steal_pointer(&key), from);
		}
		d.m = m;
		d.from = from;
		each_computer(self, deliver_modem, &d);
		modem_message_free(m);
	}
	while ((r = g_async_queue_try_pop(self->http_results)) != NULL)
	{
		HttpDelivery d = { r, FALSE };

		each_computer(self, deliver_http, &d);
		http_result_free(r);
	}
	for (n = 0; n < 4096 && (e = g_async_queue_try_pop(self->net_events)) != NULL; n++)
	{
		SocketDelivery d = { e, FALSE, FALSE };

		each_computer(self, deliver_socket, &d);
		/* nobody wants it (stopped, unloaded, or closed it itself): close it on the http thread */
		if (!d.done && !d.closed)
			craft_computer_net_websocket_close(self, e->computer, e->id);
		net_event_free(e);
	}
}

/* ── http ────────────────────────────────────────────────────────────── */

static void
finish(
	HttpRequest *req,
	gboolean     ok,
	const gchar *error
){
	HttpResult *r = g_new0(HttpResult, 1);

	r->computer = req->computer;
	r->id = req->id;
	r->ok = ok;
	r->status = (req->msg != NULL) ? soup_message_get_status(req->msg) : 0;
	if (ok)
		r->body = g_byte_array_free_to_bytes(g_steal_pointer(&req->body));
	/* Fix: CWE-20 - the reason goes into a GVariant text format: valid UTF-8 and short */
	r->error = (error != NULL) ? clean_text(error) : NULL;
	g_async_queue_push(req->server->http_results, r);
	http_request_free(req);
}

/*
 * is_private:
 *
 * Addresses a game server's computers must not reach: loopback, link-
 * local, site-local/ULA, multicast, unspecified, and carrier-grade NAT.
 */
static gboolean
is_private_v4(
	const guint8 *b
){
	return b[0] == 0 || b[0] == 10 || b[0] == 127 || (b[0] == 100 && (b[1] & 0xc0) == 64) ||
	       (b[0] == 169 && b[1] == 254) || (b[0] == 172 && (b[1] & 0xf0) == 16) ||
	       (b[0] == 192 && b[1] == 0 && b[2] == 0) || (b[0] == 192 && b[1] == 168) ||
	       (b[0] == 198 && (b[1] & 0xfe) == 18) || b[0] >= 224;
}

static gboolean
is_private(
	GInetAddress *a
){
	const guint8 *b = g_inet_address_to_bytes(a);
	guint i;
	gboolean zeros10 = TRUE;

	if (g_inet_address_get_is_loopback(a) || g_inet_address_get_is_link_local(a) || g_inet_address_get_is_site_local(a) ||
	    g_inet_address_get_is_multicast(a) || g_inet_address_get_is_any(a))
		return TRUE;
	if (g_inet_address_get_family(a) == G_SOCKET_FAMILY_IPV4)
		return is_private_v4(b);

	/* unique local fc00::/7 */
	if ((b[0] & 0xfe) == 0xfc)
		return TRUE;
	/*
	 * Fix: CWE-918 Server-Side Request Forgery - an AAAA record of
	 * ::ffff:127.0.0.1 (or ::ffff:169.254.169.254, 10.x, ...) is none of
	 * loopback, link-local or site-local to GLib's IPv6 tests, yet a
	 * dual-stack socket connects to the IPv4 address inside it.  The same
	 * goes for the other ways of embedding an IPv4 address: the deprecated
	 * IPv4-compatible ::a.b.c.d, NAT64 64:ff9b::/96 and 6to4 2002::/16.
	 * The embedded address is held to the IPv4 rules.
	 */
	for (i = 0; i < 10; i++)
		zeros10 = zeros10 && b[i] == 0;
	if (zeros10 && ((b[10] == 0xff && b[11] == 0xff) || (b[10] == 0 && b[11] == 0)))
		return is_private_v4(b + 12);
	if (b[0] == 0x00 && b[1] == 0x64 && b[2] == 0xff && b[3] == 0x9b)
	{
		gboolean rest = TRUE;

		for (i = 4; i < 12; i++)
			rest = rest && b[i] == 0;
		if (rest)
			return is_private_v4(b + 12);
	}
	if (b[0] == 0x20 && b[1] == 0x02)
		return is_private_v4(b + 2);
	/* Teredo 2001::/32 and documentation 2001:db8::/32 carry no public service */
	return (b[0] == 0x20 && b[1] == 0x01 && ((b[2] == 0x00 && b[3] == 0x00) || (b[2] == 0x0d && b[3] == 0xb8)));
}

static void on_read (GObject *source, GAsyncResult *result, gpointer data);

static void
read_more(
	HttpRequest *req
){
	g_input_stream_read_bytes_async(req->stream, HTTP_CHUNK, G_PRIORITY_DEFAULT, req->cancel, on_read, req);
}

static void
on_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	HttpRequest *req = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) chunk = g_input_stream_read_bytes_finish(G_INPUT_STREAM(source), result, &error);

	if (chunk == NULL)
	{
		finish(req, FALSE, error->message);
		return;
	}
	if (g_bytes_get_size(chunk) == 0)
	{
		finish(req, TRUE, NULL);
		return;
	}
	if (req->body->len + g_bytes_get_size(chunk) > req->max_bytes)
	{
		finish(req, FALSE, "response too large");
		return;
	}
	g_byte_array_append(req->body, g_bytes_get_data(chunk, NULL), (guint)g_bytes_get_size(chunk));
	read_more(req);
}

static void
on_sent(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	HttpRequest *req = data;
	g_autoptr(GError) error = NULL;

	req->stream = soup_session_send_finish(SOUP_SESSION(source), result, &error);
	if (req->stream == NULL)
	{
		finish(req, FALSE, error->message);
		return;
	}
	req->body = g_byte_array_new();
	read_more(req);
}

static void
on_ws_message(
	SoupWebsocketConnection *conn,
	gint                     type,
	GBytes                  *message,
	gpointer                 data
){
	WsConn *w = data;
	gsize len;
	const gchar *bytes = g_bytes_get_data(message, &len);
	GVariantBuilder args;

	(void)conn;
	(void)type;
	/* the bytes as they came (text or binary), one variant deep */
	g_variant_builder_init(&args, G_VARIANT_TYPE("av"));
	g_variant_builder_add(&args, "v", g_variant_new_uint32(w->id));
	g_variant_builder_add(&args, "v", g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, bytes, len, 1));
	push_message(w->server, w->computer, w->id, g_variant_new("(sav)", "websocket_message", &args), len);
}

static void
on_ws_closed(
	SoupWebsocketConnection *conn,
	gpointer                 data
){
	WsConn *w = data;
	gint64 key = socket_key(w->computer, w->id);

	(void)conn;
	push_event(w->server, w->computer, w->id, g_variant_new_parsed("('websocket_closed', [<%u>])", w->id));
	/* frees @w: nothing touches it after this */
	g_hash_table_remove(w->server->sockets, &key);
}

static void
on_ws_connected(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	HttpRequest *req = data;
	g_autoptr(GError) error = NULL;
	SoupWebsocketConnection *conn = soup_session_websocket_connect_finish(SOUP_SESSION(source), result, &error);
	WsConn *w;
	gint64 *key;

	if (conn == NULL)
	{
		g_autofree gchar *reason = clean_text(error->message);

		push_event(req->server, req->computer, req->id,
		           g_variant_new_parsed("('websocket_failure', [<%u>, <%s>])", req->id, reason));
		http_request_free(req);
		return;
	}
	w = g_new0(WsConn, 1);
	w->server = req->server;
	w->computer = req->computer;
	w->id = req->id;
	w->conn = conn;
	w->session = g_steal_pointer(&req->session);
	/* a message larger than a response may be is refused by libsoup (the socket closes) */
	soup_websocket_connection_set_max_incoming_payload_size(conn, req->max_bytes);
	g_signal_connect(conn, "message", G_CALLBACK(on_ws_message), w);
	g_signal_connect(conn, "closed", G_CALLBACK(on_ws_closed), w);
	key = g_new(gint64, 1);
	*key = socket_key(w->computer, w->id);
	g_hash_table_replace(req->server->sockets, key, w);
	push_event(req->server, req->computer, req->id, g_variant_new_parsed("('websocket_success', [<%u>])", req->id));
	/* connected: the deadline was for connecting only */
	http_request_free(req);
}

static void
on_resolved(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	HttpRequest *req = data;
	g_autoptr(GError) error = NULL;
	GList *addresses = g_resolver_lookup_by_name_finish(G_RESOLVER(source), result, &error);
	GInetAddress *pick = NULL;
	GList *l;
	g_autoptr(GSocketAddress) pinned = NULL;

	if (addresses == NULL)
	{
		finish(req, FALSE, error != NULL ? error->message : "cannot resolve the host");
		return;
	}
	/* every address must pass, or a later lookup could pick a bad one */
	for (l = addresses; l != NULL; l = l->next)
	{
		if (req->deny_private && is_private(l->data))
		{
			g_resolver_free_addresses(addresses);
			finish(req, FALSE, "the host resolves to a private address");
			return;
		}
		if (pick == NULL)
			pick = l->data;
	}
	pinned = g_inet_socket_address_new(pick, (guint16)g_uri_get_port(req->uri));
	g_resolver_free_addresses(addresses);

	{
		/* direct: a system proxy would connect somewhere other than the pinned address */
		g_autoptr(GProxyResolver) direct = g_simple_proxy_resolver_new(NULL, NULL);

		req->session = soup_session_new_with_options("remote-connectable", pinned, "proxy-resolver", direct,
		                                             "timeout", HTTP_TIMEOUT_SECONDS,
		                                             "user-agent", "librecraft-computer/" CRAFT_VERSION_STRING, NULL);
	}
	req->msg = soup_message_new_from_uri(SOUP_METHOD_GET, req->uri);
	/* redirects are the program's business (and stay on the pinned address anyway) */
	soup_message_add_flags(req->msg, SOUP_MESSAGE_NO_REDIRECT);
	if (req->websocket)
	{
		soup_session_websocket_connect_async(req->session, req->msg, NULL, NULL, G_PRIORITY_DEFAULT, req->cancel,
		                                     on_ws_connected, req);
		return;
	}
	soup_session_send_async(req->session, req->msg, G_PRIORITY_DEFAULT, req->cancel, on_sent, req);
}

static gboolean
on_deadline(
	gpointer data
){
	HttpRequest *req = data;

	/* whatever is pending ends with G_IO_ERROR_CANCELLED and finish() cleans up */
	g_cancellable_cancel(req->cancel);
	return G_SOURCE_REMOVE;
}

static gboolean
start_request(
	gpointer data
){
	HttpRequest *req = data;
	g_autoptr(GResolver) resolver = g_resolver_get_default();

	/*
	 * Fix: CWE-400 / CWE-770 - libsoup's timeout is per socket operation, so
	 * a server sending one byte every 14 seconds (or a resolver that never
	 * answers) kept the request, its session and its socket alive for hours,
	 * and 60 such requests a minute per computer piled up.  The whole
	 * request now has a deadline.
	 */
	req->deadline = g_timeout_source_new_seconds(HTTP_DEADLINE_SECONDS);
	g_source_set_callback(req->deadline, on_deadline, req, NULL);
	g_source_attach(req->deadline, g_main_context_get_thread_default());
	g_resolver_lookup_by_name_async(resolver, g_uri_get_host(req->uri), req->cancel, on_resolved, req);
	return G_SOURCE_REMOVE;
}

/*
 * start:
 *
 * Checks @url against the policy (the scheme, the host allow-list) and
 * starts the request or connection on the http thread.  Any thread.
 */
static gboolean
start(
	CraftServer  *self,
	guint32       computer,
	guint         id,
	const gchar  *url,
	gboolean      websocket,
	GError      **error
){
	g_autoptr(GUri) uri = NULL;
	g_auto(GStrv) allow = NULL;
	const gchar *scheme;
	const gchar *host;
	const gchar *http_scheme;
	gboolean secure;
	gboolean allowed = FALSE;
	HttpRequest *req;
	guint i;

	/* 1. a well-formed URL of the right kind; a websocket is connected as http(s) */
	uri = g_uri_parse(url, G_URI_FLAGS_ENCODED, NULL);
	scheme = (uri != NULL) ? g_uri_get_scheme(uri) : NULL;
	host = (uri != NULL) ? g_uri_get_host(uri) : NULL;
	secure = (g_strcmp0(scheme, websocket ? "wss" : "https") == 0);
	if (uri == NULL || host == NULL || (!secure && g_strcmp0(scheme, websocket ? "ws" : "http") != 0) ||
	    g_uri_get_userinfo(uri) != NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT,
		            websocket ? "not a ws or wss URL" : "not an http or https URL");
		return FALSE;
	}
	http_scheme = secure ? "https" : "http";
	/* 2. the host is on the allow-list (empty: nothing is) */
	allow = craft_config_get_string_list(self->config, "server.computers.capabilities.http.allow_hosts");
	for (i = 0; allow != NULL && allow[i] != NULL && !allowed; i++)
		allowed = g_pattern_match_simple(allow[i], host);
	if (!allowed)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_DENIED, "%s is not an allowed host", host);
		return FALSE;
	}

	/* 3. start the service thread the first time */
	g_mutex_lock(&self->http_lock);
	if (self->http_thread == NULL)
	{
		self->http_context = g_main_context_new();
		self->http_loop = g_main_loop_new(self->http_context, FALSE);
		self->http_thread = g_thread_new("craft-http", http_thread_main, self);
	}
	g_mutex_unlock(&self->http_lock);

	req = g_new0(HttpRequest, 1);
	req->cancel = g_cancellable_new();
	req->server = self;
	req->computer = computer;
	req->id = id;
	req->websocket = websocket;
	req->max_bytes = (gsize)craft_config_get_int(self->config, "server.computers.capabilities.http.max_response_bytes");
	req->deny_private = craft_config_get_boolean(self->config, "server.computers.capabilities.http.deny_private_ranges");
	/* the port is explicit from here on: the pinned address needs it */
	req->uri = g_uri_build(G_URI_FLAGS_ENCODED, http_scheme, NULL, host,
	                       g_uri_get_port(uri) > 0 ? g_uri_get_port(uri) : (secure ? 443 : 80),
	                       g_uri_get_path(uri), g_uri_get_query(uri), NULL);
	/*
	 * Fix: CWE-362 Race Condition - g_main_context_invoke() runs the
	 * function right here when the service thread has not yet started its
	 * loop (the first request), putting the resolver and libsoup callbacks
	 * on this region thread's default context where nothing dispatches
	 * them.  An idle source always runs on the service thread.
	 */
	{
		g_autoptr(GSource) idle = g_idle_source_new();

		g_source_set_callback(idle, start_request, req, NULL);
		g_source_attach(idle, self->http_context);
	}
	return TRUE;
}

/**
 * craft_computer_net_http_get: (skip)
 * @self: the server
 * @computer: the requesting computer's id
 * @id: the request's id (the computer's)
 * @url: the URL
 * @error: return location for a #GError
 *
 * Checks a request against the policy and starts it on the http thread.
 * Any thread may call it.
 *
 * Returns: %TRUE when the request was started (its answer comes as an
 *   event), %FALSE with @error when it is refused
 */
gboolean
craft_computer_net_http_get(
	CraftServer  *self,
	guint32       computer,
	guint         id,
	const gchar  *url,
	GError      **error
){
	if (!craft_config_get_boolean(self->config, "server.computers.capabilities.http.enabled"))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_DENIED, "http is not enabled on this server");
		return FALSE;
	}
	return start(self, computer, id, url, FALSE, error);
}

/* ── websockets ──────────────────────────────────────────────────────── */

/**
 * craft_computer_net_websocket_open: (skip)
 * @self: the server
 * @computer: the computer's id
 * @id: the socket's id (the computer's)
 * @url: a ws or wss URL
 * @error: return location for a #GError
 *
 * Checks the URL as http does and connects on the http thread.
 *
 * Returns: %TRUE when connecting started
 */
gboolean
craft_computer_net_websocket_open(
	CraftServer  *self,
	guint32       computer,
	guint         id,
	const gchar  *url,
	GError      **error
){
	if (!craft_config_get_boolean(self->config, "server.computers.capabilities.websocket.enabled"))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_DENIED, "websockets are not enabled on this server");
		return FALSE;
	}
	return start(self, computer, id, url, TRUE, error);
}

static void
ws_command_free(
	gpointer data
){
	WsCommand *c = data;

	if (c->bytes > 0)
		g_atomic_int_add(&ws_send_bytes_queued, -c->bytes);
	g_clear_pointer(&c->data, g_bytes_unref);
	g_free(c);
}

/* on the http thread: sends, closes one socket, or closes all of a computer's */
static gboolean
run_ws_command(
	gpointer data
){
	WsCommand *c = data;
	WsConn *w;
	gint64 key = socket_key(c->computer, c->id);

	if (c->close_all)
	{
		g_autoptr(GPtrArray) conns = g_ptr_array_new_with_free_func(g_object_unref);
		GHashTableIter iter;
		gpointer v;
		guint i;

		/* collected first: closing may emit "closed", which removes from the table */
		g_hash_table_iter_init(&iter, c->server->sockets);
		while (g_hash_table_iter_next(&iter, NULL, &v))
		{
			w = v;
			if (w->computer == c->computer)
				g_ptr_array_add(conns, g_object_ref(w->conn));
		}
		for (i = 0; i < conns->len; i++)
			if (soup_websocket_connection_get_state(g_ptr_array_index(conns, i)) == SOUP_WEBSOCKET_STATE_OPEN)
				soup_websocket_connection_close(g_ptr_array_index(conns, i), SOUP_WEBSOCKET_CLOSE_NORMAL, NULL);
		return G_SOURCE_REMOVE;
	}
	w = g_hash_table_lookup(c->server->sockets, &key);
	if (w == NULL || soup_websocket_connection_get_state(w->conn) != SOUP_WEBSOCKET_STATE_OPEN)
		return G_SOURCE_REMOVE;
	/*
	 * Fix: CWE-416 Use After Free - a send or close that fails may emit
	 * "closed" before it returns, and on_ws_closed() frees @w and with it
	 * the last reference to the connection the call is running on.  Hold
	 * the connection for the call.
	 */
	{
		g_autoptr(SoupWebsocketConnection) conn = g_object_ref(w->conn);

		if (c->data == NULL)
		{
			soup_websocket_connection_close(conn, SOUP_WEBSOCKET_CLOSE_NORMAL, NULL);
			return G_SOURCE_REMOVE;
		}
		{
			gsize len;
			const gchar *bytes = g_bytes_get_data(c->data, &len);

			/* text when it is text (what most servers expect), binary otherwise */
			if (memchr(bytes, '\0', len) == NULL && g_utf8_validate(bytes, (gssize)len, NULL))
			{
				g_autofree gchar *text = g_strndup(bytes, len);

				soup_websocket_connection_send_text(conn, text);
			}
			else
			{
				soup_websocket_connection_send_binary(conn, bytes, len);
			}
		}
	}
	return G_SOURCE_REMOVE;
}

static void
post_ws_command(
	CraftServer *self,
	WsCommand   *c
){
	g_autoptr(GSource) idle = NULL;

	/* no thread yet: no socket was ever opened, so there is nothing to do */
	g_mutex_lock(&self->http_lock);
	if (self->http_context == NULL)
	{
		g_mutex_unlock(&self->http_lock);
		ws_command_free(c);
		return;
	}
	idle = g_idle_source_new();
	g_source_set_callback(idle, run_ws_command, c, ws_command_free);
	g_source_attach(idle, self->http_context);
	g_mutex_unlock(&self->http_lock);
}

/**
 * craft_computer_net_websocket_send: (skip)
 * @self: the server
 * @computer: the computer's id
 * @id: its socket
 * @data: (array length=len): the message
 * @len: its length
 * @error: return location for a #GError
 *
 * Returns: %TRUE when queued for the http thread
 */
gboolean
craft_computer_net_websocket_send(
	CraftServer   *self,
	guint32        computer,
	guint          id,
	const guint8  *data,
	gsize          len,
	GError       **error
){
	WsCommand *c;

	if (len > (gsize)craft_config_get_int(self->config, "server.computers.capabilities.http.max_response_bytes"))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "message too large");
		return FALSE;
	}
	/*
	 * Fix: CWE-367 TOCTOU / CWE-770 - the check and the addition were two
	 * steps, so computers on regions ticking in parallel could each pass
	 * the check and together overshoot the cap, and a len past it could
	 * overflow the gint counter.  Reserve the bytes first (len is below the
	 * cap here, so the gint cannot overflow), then give them back when the
	 * total went past the cap.
	 */
	if (len > (gsize)WS_SEND_BYTES_MAX ||
	    (gsize)g_atomic_int_add(&ws_send_bytes_queued, (gint)len) + len > (gsize)WS_SEND_BYTES_MAX)
	{
		if (len <= (gsize)WS_SEND_BYTES_MAX)
			g_atomic_int_add(&ws_send_bytes_queued, -(gint)len);
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "send backlog full");
		return FALSE;
	}
	c = g_new0(WsCommand, 1);
	c->server = self;
	c->computer = computer;
	c->id = id;
	c->data = g_bytes_new(data, len);
	/* counted above: ws_command_free() gives it back exactly once */
	c->bytes = (gint)len;
	post_ws_command(self, c);
	return TRUE;
}

/**
 * craft_computer_net_websocket_close: (skip)
 * @self: the server
 * @computer: the computer's id
 * @id: its socket
 *
 * Closes a socket on the http thread (any thread may ask).
 */
void
craft_computer_net_websocket_close(
	CraftServer *self,
	guint32      computer,
	guint        id
){
	WsCommand *c = g_new0(WsCommand, 1);

	c->server = self;
	c->computer = computer;
	c->id = id;
	post_ws_command(self, c);
}

/**
 * craft_computer_net_websocket_close_all: (skip)
 * @self: the server
 * @computer: the computer's id
 *
 * Closes every socket of a computer (it stopped).
 */
void
craft_computer_net_websocket_close_all(
	CraftServer *self,
	guint32      computer
){
	WsCommand *c = g_new0(WsCommand, 1);

	c->server = self;
	c->computer = computer;
	c->close_all = TRUE;
	post_ws_command(self, c);
}
