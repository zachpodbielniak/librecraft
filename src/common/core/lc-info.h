/* lc-info.h - version, license and data locations
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_INFO_H
#define LC_INFO_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib.h>

G_BEGIN_DECLS

/**
 * LC_DEFAULT_PORT:
 *
 * The TCP port a server listens on and clients use when an address has no
 * port and no `_librecraft._tcp` SRV record.
 */
#define LC_DEFAULT_PORT (26565)

/**
 * LC_SRV_SERVICE:
 *
 * The SRV service name: records are `_librecraft._tcp.<domain>`.
 */
#define LC_SRV_SERVICE "librecraft"

const gchar *
lc_get_version(void);

const gchar *
lc_get_license_text(void);

const gchar *
lc_get_data_dir(void);

gchar *
lc_get_user_data_dir(void);

G_END_DECLS

#endif /* LC_INFO_H */
