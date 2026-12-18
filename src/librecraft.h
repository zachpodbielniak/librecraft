/* librecraft.h - the librecraft library: everything a server, client or mod needs
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Include only this header.  Internal headers refuse direct inclusion
 * unless LIBRECRAFT_COMPILATION is defined (the library's own build).
 * Client-only API (rendering, input) is in <librecraft-client.h>.
 */

#ifndef LIBRECRAFT_H
#define LIBRECRAFT_H

#define LIBRECRAFT_INSIDE

#include <glib-object.h>
#include <gio/gio.h>
#include <libregnum.h>

#include "lc-version.h"

#include "common/core/lc-error.h"
#include "common/core/lc-info.h"
#include "common/core/lc-types.h"
#include "common/net/lc-packet.h"
#include "common/net/lc-connection.h"
#include "common/net/lc-local-connection.h"
#include "common/net/lc-socket-connection.h"
#include "common/net/lc-server-address.h"
#include "common/world/lc-blocks.h"
#include "common/world/lc-world-generator.h"
#include "common/world/lc-level-info.h"
#include "common/world/lc-world-lock.h"
#include "common/world/lc-world-edit.h"
#include "server/lc-server.h"
#include "common/config/lc-config-schema.h"
#include "common/config/lc-config.h"

#undef LIBRECRAFT_INSIDE

#endif /* LIBRECRAFT_H */
