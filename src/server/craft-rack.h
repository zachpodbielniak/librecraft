/* craft-rack.h - racks, their coolers and datacenters, private to the server
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#pragma once

#include "librecraft.h"

G_BEGIN_DECLS

/* what one rack does this second, told to the compute service */
typedef struct
{
	gint64       key;                          /* its block */
	const gchar *owner;                        /* (nullable) */
	const gchar *name;                         /* (nullable) */
	gdouble      cpu[CRAFT_RACK_N_JOBS];       /* TF running, by what its servers are kept for */
	gdouble      gpu[CRAFT_RACK_N_JOBS];
	gdouble      cpu_done[CRAFT_RACK_N_JOBS];  /* TF-seconds worked since the last time */
	gdouble      gpu_done[CRAFT_RACK_N_JOBS];
	gdouble      storage;                      /* GB */
	gdouble      watts;
	gdouble      temperature;
	guint        servers;
	guint        running;
	guint        alarms;                       /* CRAFT_RACK_ALARM_* */
} CraftRackReport;

/* how busy the service wants them, 0 to 1 */
typedef struct
{
	gdouble cpu[CRAFT_RACK_N_JOBS];
	gdouble gpu[CRAFT_RACK_N_JOBS];
} CraftRackLoads;

#define CRAFT_RACK_ALARM_POWER   (1u << 0)   /* not enough electricity */
#define CRAFT_RACK_ALARM_HOT     (1u << 1)   /* over CRAFT_COMPUTE_HOT: it runs slower */
#define CRAFT_RACK_ALARM_TRIPPED (1u << 2)   /* its emergency shutoff opened */
#define CRAFT_RACK_ALARM_LIMIT   (1u << 3)   /* its servers would draw more than it may */
#define CRAFT_RACK_ALARM_BATTERY (1u << 4)   /* on battery */
#define CRAFT_RACK_ALARM_WORN    (1u << 5)   /* a server is worn out (0.92) */
#define CRAFT_RACK_ALARM_LOCKED  (1u << 6)   /* somebody broke in: it stands still (0.92) */

/* how worn a server can get: its stack's damage */
#define CRAFT_SERVER_WORN        (1000u)

#define CRAFT_TYPE_RACK (craft_rack_get_type())
G_DECLARE_FINAL_TYPE(CraftRack, craft_rack, CRAFT, RACK, CraftBlockEntity)

#define CRAFT_TYPE_COOLER (craft_cooler_get_type())
G_DECLARE_FINAL_TYPE(CraftCooler, craft_cooler, CRAFT, COOLER, CraftBlockEntity)

#define CRAFT_TYPE_SITE_CONTROLLER (craft_site_controller_get_type())
G_DECLARE_FINAL_TYPE(CraftSiteController, craft_site_controller, CRAFT, SITE_CONTROLLER, CraftBlockEntity)

CraftBlockEntity *craft_rack_new_for_block       (const gchar        *block,
                                                  CraftItemRegistry  *items);
void              craft_rack_set_table           (CraftComputeTable  *table);
CraftComputeTable *craft_rack_get_table          (void);
gdouble           craft_rack_get_temperature     (CraftRack          *self);
void              craft_rack_set_temperature     (CraftRack          *self,
                                                  gdouble             degrees);
gboolean          craft_rack_use                 (CraftServer        *self,
                                                  struct _CraftTickRegion *region,
                                                  struct _CraftSession *s,
                                                  gint                x,
                                                  gint                y,
                                                  gint                z,
                                                  guint               unit,
                                                  gboolean            pull);
void              craft_rack_vacate              (CraftServer        *server,
                                                  CraftRack          *self);
gboolean          craft_rack_is_tenant           (CraftRack          *self,
                                                  const gchar        *who,
                                                  guint               unit);
gchar            *craft_rack_bay_command         (CraftServer        *server,
                                                  struct _CraftSession *s,
                                                  CraftRack          *self,
                                                  gint                argc,
                                                  gchar             **argv);
void              craft_cooling_region_tick      (CraftServer        *self,
                                                  struct _CraftTickRegion *region);
gboolean          craft_cooling_room_closed      (struct _CraftTickRegion *region,
                                                  gint                x,
                                                  gint                y,
                                                  gint                z,
                                                  guint              *volume);

/* ── the compute service (craft-datacenter.c): any thread ────────────── */

typedef struct _CraftCompute CraftCompute;

void     craft_compute_init          (CraftServer           *self);
void     craft_compute_free          (CraftServer           *self);
void     craft_compute_save          (CraftServer           *self);
gboolean craft_compute_load          (CraftServer           *self,
                                      GError               **error);
guint32  craft_compute_new_serial    (CraftServer           *self);
void     craft_compute_report        (CraftServer           *self,
                                      const CraftRackReport *report,
                                      CraftRackLoads        *loads);
gdouble  craft_compute_reach         (CraftServer           *self,
                                      guint64                from,
                                      const gchar           *owner,
                                      GArray                *racks);
gboolean craft_rack_put_out          (CraftRack             *self);
gboolean craft_rack_mend             (CraftRack             *self,
                                      guint                  unit);
gboolean craft_rack_steal            (CraftRack             *self,
                                      CraftItemStack        *out);
void     craft_rack_give_back        (CraftRack             *self,
                                      const CraftItemStack  *what);
gdouble  craft_compute_storage       (CraftServer           *self,
                                      const gchar           *owner);
gdouble  craft_compute_serves        (CraftServer           *self,
                                      const gchar           *renter,
                                      const gchar           *owner);
void     craft_compute_forget        (CraftServer           *self,
                                      gint64                 key);
void     craft_compute_controller    (CraftServer           *self,
                                      gint64                 key,
                                      const gchar           *owner,
                                      const gchar           *name,
                                      gboolean               running);
void     craft_compute_global_tick   (CraftServer           *self);
void     craft_compute_sites_wanted  (CraftServer           *self,
                                      GHashTable            *wanted,
                                      gint64                 now);
void     craft_compute_site_placed   (CraftServer           *self,
                                      gint64                 key,
                                      const gchar           *owner,
                                      gboolean               unlimited);
guint    craft_compute_owner_sites   (CraftServer           *self,
                                      const gchar           *owner);
gdouble  craft_compute_bonus         (CraftServer           *self,
                                      const gchar           *owner,
                                      const gchar           *project);
guint    craft_compute_level         (CraftServer           *self,
                                      const gchar           *owner,
                                      const gchar           *project);
void     craft_compute_command       (CraftServer           *self,
                                      struct _CraftSession  *from,
                                      gboolean               op,
                                      gint                   argc,
                                      gchar                **argv);
gboolean craft_compute_start_project (CraftServer           *self,
                                      const gchar           *owner,
                                      const gchar           *id,
                                      const gchar          **why);
void     craft_compute_describe      (CraftServer           *self,
                                      const gchar           *owner,
                                      GVariantDict          *props);

/* what a player's datacenters come to */
typedef struct
{
	guint   racks;
	guint   servers;
	guint   running;
	guint   alarms;
	gdouble lettable;     /* TF of GPU that may work for others (0.90) */
	gdouble for_rent;     /* of those, kept for them alone */
	gdouble for_ai;       /* kept for the owner's own AI */
	gdouble cpu;
	gdouble gpu;
	gdouble storage;
	gdouble watts;
	gdouble hottest;
} CraftComputeTotals;

void     craft_compute_totals        (CraftServer           *self,
                                      const gchar           *owner,
                                      CraftComputeTotals    *out);

G_END_DECLS
