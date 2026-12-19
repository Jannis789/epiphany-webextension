/* -*- Mode: C; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/*
 *  Copyright © 2026 Jannis
 *
 *  This file is part of Epiphany.
 *
 *  Epiphany is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  Epiphany is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with Epiphany.  If not, see <http://www.gnu.org/licenses/>.
 */


#pragma once

#include <gio/gio.h>
#include <glib.h>

G_BEGIN_DECLS

typedef struct {
  char *installation_mode;
  char *install_url;
} EphyWebExtensionPolicySetting;

/* Reads an enterprise-style policies.json (same shape as Firefox
 * Enterprise Policies: { "ExtensionSettings": { "<id-or-name>": { ... } } })
 * from the given path. Returns NULL when the file does not exist or cannot be
 * parsed. */
GHashTable                     *ephy_web_extension_policy_load                 (const char *path);

/* Reads <config dir>/epiphany/policies.json (~/.config/epiphany/policies.json). */
GHashTable                     *ephy_web_extension_policy_load_default         (void);

EphyWebExtensionPolicySetting  *ephy_web_extension_policy_lookup               (GHashTable *policies,
                                                                                const char *extension_id,
                                                                                const char *extension_name);

gboolean                        ephy_web_extension_policy_is_force_installed   (GHashTable *policies,
                                                                                const char *extension_id,
                                                                                const char *extension_name);

/* Returns a GPtrArray of g_strdup'ed install_url strings for every
 * force_installed extension setting. */
GPtrArray                      *ephy_web_extension_policy_get_forced_install_urls (GHashTable *policies);

G_END_DECLS
