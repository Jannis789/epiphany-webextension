/* -*- Mode: C; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/*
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

#include "config.h"

#include "ephy-webextension-utils.h"

#include "ephy-json-utils.h"

/* Firefox-compatible identity: MV3 uses browser_specific_settings, MV2 uses
 * the legacy applications key. Returns %NULL if no gecko id is present. */
const char *
ephy_webextension_manifest_get_gecko_id (JsonObject *root_object)
{
  static const char * const settings_keys[] = {
    "browser_specific_settings",
    "applications",
  };

  if (!root_object)
    return NULL;

  for (guint i = 0; i < G_N_ELEMENTS (settings_keys); i++) {
    JsonObject *settings = ephy_json_object_get_object (root_object, settings_keys[i]);
    JsonObject *gecko;
    const char *id;

    if (!settings)
      continue;

    gecko = ephy_json_object_get_object (settings, "gecko");
    if (!gecko)
      continue;

    id = ephy_json_object_get_string (gecko, "id");
    if (id)
      return id;
  }

  return NULL;
}

/* The SHA-1 hashed into the redirect URL must match between the UI process
 * and the web process. Without a gecko id, fall back to the extension name
 * (or the provided fallback, e.g. the extension GUID in the web process). */
char *
ephy_webextension_manifest_get_identity_base (const char *manifest,
                                              const char *fallback)
{
  g_autoptr (JsonParser) parser = NULL;
  JsonNode *root_node;
  JsonObject *root_object;
  const char *id;
  const char *name;

  if (manifest) {
    parser = json_parser_new ();
    if (json_parser_load_from_data (parser, manifest, -1, NULL)) {
      root_node = json_parser_get_root (parser);
      if (root_node && JSON_NODE_HOLDS_OBJECT (root_node)) {
        root_object = json_node_get_object (root_node);

        id = ephy_webextension_manifest_get_gecko_id (root_object);
        if (id)
          return g_strdup (id);

        name = ephy_json_object_get_string (root_object, "name");
        if (name)
          return g_strdup (name);
      }
    }
  }

  return g_strdup (fallback ? fallback : "");
}

char *
ephy_webextension_get_redirect_url (const char *identity_base,
                                    const char *path)
{
  g_autofree char *hash = NULL;
  const char *relative_path = path ? path : "";

  g_assert (identity_base);

  hash = g_compute_checksum_for_string (G_CHECKSUM_SHA1, identity_base, -1);

  while (*relative_path == '/')
    relative_path++;

  return g_strdup_printf ("https://%s.extensions.allizom.org/%s", hash, relative_path);
}
