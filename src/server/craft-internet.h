/* craft-internet.h - the game's own internet, private to the server
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#pragma once

#include "librecraft.h"

G_BEGIN_DECLS

typedef struct _CraftInternet CraftInternet;

typedef enum
{
	CRAFT_NET_HOST_COMPUTER,
	CRAFT_NET_HOST_POCKET,
	CRAFT_NET_HOST_ROBOT,
	CRAFT_NET_HOST_RACK,
	CRAFT_NET_HOST_CONTROLLER
} CraftNetHostKind;

/* what a device says of itself, once a second */
typedef struct
{
	CraftNetHostKind  kind;
	guint64           id;        /* lasting: craft_net_computer_id(), or its block's key */
	gint              at[3];
	gboolean          wireless;  /* carried: it reaches the net through wireless points */
	const gchar      *owner;     /* (nullable) */
	const gchar      *name;      /* (nullable): what to call it when it has no name yet */
	guint32           computer;  /* a computer's id, else 0 */
	gboolean          router;    /* a rack with a router in it */
	gboolean          powered;   /* ... which runs */
	gboolean          made;      /* a computer on for the first time: no program was ever on it */
	gboolean          fast;      /* a rack with a switch in it */
	guint             firewall;  /* firewalls in it (0.89: break-ins) */
	gboolean          guest;     /* a tenant's servers in somebody's rack (0.93): that rack's router is not theirs */
} CraftNetHostReport;

/* what joins networks */
typedef enum
{
	CRAFT_NET_ROUTER,
	CRAFT_NET_GATEWAY,
	CRAFT_NET_UPLINK,       /* (0.90) to a satellite */
	CRAFT_NET_DISH          /* (0.90) to other worlds */
} CraftNetRouterKind;

#define CRAFT_NET_COMPUTER_ID(cid) (((guint64)1 << 62) | (guint64)(cid))

/* the longest message, and how many a computer may have open */
#define CRAFT_NET_MESSAGE_MAX  (32768)
#define CRAFT_NET_PORTS_MAX    (32)

void       craft_internet_init          (CraftServer               *self);
void       craft_internet_free          (CraftServer               *self);
void       craft_internet_save          (CraftServer               *self);
gboolean   craft_internet_load          (CraftServer               *self,
                                         GError                   **error);
void       craft_internet_block_changed (CraftServer               *self,
                                         gint                       x,
                                         gint                       y,
                                         gint                       z,
                                         guint16                    old_id,
                                         guint16                    new_id);
void       craft_internet_chunk_arrived (CraftServer               *self,
                                         LrgVoxelChunk             *chunk,
                                         gint                       cx,
                                         gint                       cy,
                                         gint                       cz);
void craft_internet_host_gone (CraftServer *self, guint64 id);
void       craft_internet_host          (CraftServer               *self,
                                         const CraftNetHostReport  *report);
void       craft_internet_router        (CraftServer               *self,
                                         gint64                     key,
                                         const gchar               *owner,
                                         CraftNetRouterKind         kind,
                                         gboolean                   powered,
                                         gboolean                   covered);
void       craft_internet_stopped       (CraftServer               *self,
                                         guint64                    id);
GVariant  *craft_internet_call          (CraftServer               *self,
                                         guint64                    id,
                                         const gchar               *op,
                                         GVariant                  *args,
                                         GError                   **error);
void       craft_internet_global_tick   (CraftServer               *self);
void       craft_internet_command       (CraftServer               *self,
                                         struct _CraftSession      *from,
                                         gboolean                   op,
                                         gint                       argc,
                                         gchar                    **argv);
gboolean   craft_internet_asker         (CraftServer               *self,
                                         guint64                    id,
                                         gchar                    **owner,
                                         gchar                    **why);
gboolean   craft_internet_reaches_for   (CraftServer               *self,
                                         guint64                    from,
                                         guint64                    to,
                                         gboolean                   leased,
                                         gdouble                   *ms,
                                         gdouble                   *mbit,
                                         gchar                    **why);
guint      craft_internet_computers_of  (CraftServer               *self,
                                         const gchar               *owner,
                                         guint32                   *out,
                                         guint                      most);
guint      craft_internet_firewalls     (CraftServer               *self,
                                         const gchar               *owner);
gboolean   craft_internet_is_public     (CraftServer               *self,
                                         const gchar               *owner);
void       craft_internet_leased_reach  (CraftServer               *self,
                                         const gchar               *owner,
                                         const guint64             *to,
                                         guint                      n_to,
                                         gboolean                  *reached);
guint32    craft_internet_own_computer  (CraftServer               *self,
                                         guint64                    from,
                                         const gchar               *name,
                                         gchar                    **why);
void       craft_internet_list_computers (CraftServer              *self,
                                         guint64                    from,
                                         GString                   *out);
void       craft_internet_typed         (CraftServer               *self,
                                         guint64                    id,
                                         const gchar               *who);
void       craft_computer_typed_by      (CraftComputer             *self,
                                         CraftServer               *server,
                                         const gchar               *who);
void       craft_internet_touched       (CraftServer               *self,
                                         guint64                    from,
                                         guint64                    id);
gchar     *craft_internet_describe      (CraftServer               *self,
                                         gint64                     key);
GVariant  *craft_internet_window        (CraftServer               *self,
                                         gint64                     key,
                                         const gchar               *who,
                                         gboolean                   op);
void       craft_internet_window_action (CraftServer               *self,
                                         struct _CraftSession      *s,
                                         gint64                     key,
                                         const gchar               *id);
gboolean   craft_internet_reaches       (CraftServer               *self,
                                         guint64                    from,
                                         guint64                    to,
                                         gdouble                   *ms,
                                         gdouble                   *mbit,
                                         gchar                    **why);
gchar     *craft_internet_html          (CraftServer               *self,
                                         const gchar               *owner,
                                         gboolean                   admin);

#define CRAFT_TYPE_NET_DEVICE (craft_net_device_get_type())
G_DECLARE_FINAL_TYPE(CraftNetDevice, craft_net_device, CRAFT, NET_DEVICE, CraftBlockEntity)

CraftBlockEntity *craft_net_device_new_for_block (const gchar *block);

G_END_DECLS
