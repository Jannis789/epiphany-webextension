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

#include "config.h"

#include <json-glib/json-glib.h>

#include "ephy-file-helpers.h"
#include "ephy-json-utils.h"
#include "ephy-web-extension-policy.h"

static void
policy_setting_free (gpointer data)
{
  EphyWebExtensionPolicySetting *setting = data;

  g_free (setting->installation_mode);
  g_free (setting->install_url);
  g_free (setting);
}

GHashTable *
ephy_web_extension_policy_load (const char *path)
{
  g_autofree char *contents = NULL;
  g_autoptr (JsonParser) parser = NULL;
  g_autoptr (GError) local_error = NULL;
  GHashTable *policies;
  JsonNode *root;
  JsonObject *root_object;
  JsonObject *settings;
  GList *members;

  if (!path || !g_file_get_contents (path, &contents, NULL, &local_error)) {
    if (local_error && !g_error_matches (local_error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
      g_warning ("Failed to read extension policies %s: %s", path, local_error->message);
    return NULL;
  }

  parser = json_parser_new ();
  if (!json_parser_load_from_data (parser, contents, -1, &local_error)) {
    g_warning ("Failed to parse extension policies %s: %s", path, local_error->message);
    return NULL;
  }

  root = json_parser_get_root (parser);
  if (!root || !JSON_NODE_HOLDS_OBJECT (root))
    return NULL;

  root_object = json_node_get_object (root);
  settings = ephy_json_object_get_object (root_object, "ExtensionSettings");
  if (!settings)
    return NULL;

  policies = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, policy_setting_free);

  members = json_object_get_members (settings);
  for (GList *l = members; l; l = l->next) {
    const char *key = l->data;
    JsonObject *entry = ephy_json_object_get_object (settings, key);
    EphyWebExtensionPolicySetting *setting;
    const char *installation_mode;

    if (!entry)
      continue;

    installation_mode = ephy_json_object_get_string (entry, "installation_mode");
    if (!installation_mode)
      continue;

    setting = g_new0 (EphyWebExtensionPolicySetting, 1);
    setting->installation_mode = g_strdup (installation_mode);
    setting->install_url = g_strdup (ephy_json_object_get_string (entry, "install_url"));
    g_hash_table_insert (policies, g_strdup (key), setting);
  }
  g_list_free (members);

  return policies;
}

GHashTable *
ephy_web_extension_policy_load_default (void)
{
  g_autofree char *path = g_build_filename (ephy_config_dir (), "policies.json", NULL);

  /* In incognito and other private-profile modes ephy_config_dir() points to
   * a throwaway temporary directory, but policies.json is administrator
   * configuration that must still apply. Fall back to the default config
   * directory when the profile's own config has no policy file. */
  if (!g_file_test (path, G_FILE_TEST_EXISTS)) {
    g_autofree char *default_path = g_build_filename (ephy_default_config_dir (), "policies.json", NULL);

    if (g_file_test (default_path, G_FILE_TEST_EXISTS))
      return ephy_web_extension_policy_load (g_steal_pointer (&default_path));
  }

  return ephy_web_extension_policy_load (path);
}

EphyWebExtensionPolicySetting *
ephy_web_extension_policy_lookup (GHashTable *policies,
                                  const char *extension_id,
                                  const char *extension_name)
{
  EphyWebExtensionPolicySetting *setting;

  if (!policies)
    return NULL;

  if (extension_id) {
    setting = g_hash_table_lookup (policies, extension_id);
    if (setting)
      return setting;
  }

  if (extension_name) {
    setting = g_hash_table_lookup (policies, extension_name);
    if (setting)
      return setting;
  }

  return NULL;
}

gboolean
ephy_web_extension_policy_is_force_installed (GHashTable *policies,
                                              const char *extension_id,
                                              const char *extension_name)
{
  EphyWebExtensionPolicySetting *setting = ephy_web_extension_policy_lookup (policies, extension_id, extension_name);

  return setting && g_strcmp0 (setting->installation_mode, "force_installed") == 0;
}

GPtrArray *
ephy_web_extension_policy_get_forced_install_urls (GHashTable *policies)
{
  GPtrArray *urls = g_ptr_array_new_with_free_func (g_free);
  GHashTableIter iter;
  gpointer value;

  if (!policies)
    return urls;

  g_hash_table_iter_init (&iter, policies);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    EphyWebExtensionPolicySetting *setting = value;

    if (g_strcmp0 (setting->installation_mode, "force_installed") == 0 &&
        setting->install_url && *setting->install_url)
      g_ptr_array_add (urls, g_strdup (setting->install_url));
  }

  return urls;
}
