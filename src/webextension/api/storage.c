/* -*- Mode: C; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/*
 *  Copyright © 2019-2020 Jan-Michael Brummer <jan.brummer@tabos.org>
 *  Copyright © 2022 Igalia S.L.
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

#include "storage.h"

#include "ephy-embed-utils.h"
#include "ephy-shell.h"
#include "ephy-web-extension-manager.h"
#include "ephy-window.h"

static const char *
get_area_name (const char *method_name)
{
  if (g_str_has_prefix (method_name, "sync."))
    return "sync";
  if (g_str_has_prefix (method_name, "session."))
    return "session";

  return "local";
}

static JsonNode *
get_storage_for_method (EphyWebExtension *extension,
                        const char       *method_name)
{
  if (g_str_has_prefix (method_name, "sync."))
    return ephy_web_extension_get_sync_storage (extension);
  if (g_str_has_prefix (method_name, "session."))
    return ephy_web_extension_get_session_storage (extension);

  return ephy_web_extension_get_local_storage (extension);
}

static void
save_storage_for_method (EphyWebExtension *extension,
                         const char       *method_name)
{
  if (g_str_has_prefix (method_name, "sync."))
    ephy_web_extension_save_sync_storage (extension);
  else if (g_str_has_prefix (method_name, "session."))
    ; /* Session storage is memory-only. */
  else
    ephy_web_extension_save_local_storage (extension);
}

static void
clear_storage_for_method (EphyWebExtension *extension,
                          const char       *method_name)
{
  if (g_str_has_prefix (method_name, "sync."))
    ephy_web_extension_clear_sync_storage (extension);
  else if (g_str_has_prefix (method_name, "session."))
    ephy_web_extension_clear_session_storage (extension);
  else
    ephy_web_extension_clear_local_storage (extension);
}

/* Dispatch the pending changes object (key -> {oldValue, newValue}) as
 * storage.onChanged(changes, areaName) to all views of the extension. */
static void
emit_storage_changed (EphyWebExtension *extension,
                      const char       *method_name,
                      JsonNode         *changes)
{
  EphyWebExtensionManager *manager = ephy_web_extension_manager_get_default ();
  g_autofree char *changes_json = NULL;
  g_autofree char *json = NULL;
  JsonObject *changes_obj;

  if (!changes || !JSON_NODE_HOLDS_OBJECT (changes))
    return;

  changes_obj = json_node_get_object (changes);
  if (json_object_get_size (changes_obj) == 0)
    return;

  changes_json = json_to_string (changes, FALSE);
  json = g_strdup_printf ("%s, \"%s\"", changes_json, get_area_name (method_name));
  ephy_web_extension_manager_emit_in_extension_views (manager, extension, "storage.onChanged", json);
}

static void
storage_handler_set (EphyWebExtensionSender *sender,
                     const char             *method_name,
                     JsonArray              *args,
                     GTask                  *task)
{
  JsonNode *storage = get_storage_for_method (sender->extension, method_name);
  JsonObject *storage_obj = json_node_get_object (storage);
  JsonObject *keys = ephy_json_array_get_object (args, 0);
  g_autoptr (JsonBuilder) changes_builder = json_builder_new ();
  g_autoptr (JsonNode) changes = NULL;
  GList *members;

  if (!keys) {
    g_task_return_new_error (task, WEB_EXTENSION_ERROR, WEB_EXTENSION_ERROR_INVALID_ARGUMENT, "storage.%s(): Missing keys", method_name);
    return;
  }

  json_builder_begin_object (changes_builder);
  members = json_object_get_members (keys);
  for (GList *l = members; l; l = g_list_next (l)) {
    const char *member_name = l->data;
    JsonNode *new_node = json_object_get_member (keys, member_name);
    JsonNode *old_node = json_object_get_member (storage_obj, member_name);

    if (!new_node)
      continue;
    if (old_node && json_node_equal (old_node, new_node))
      continue;

    json_builder_set_member_name (changes_builder, member_name);
    json_builder_begin_object (changes_builder);
    if (old_node) {
      json_builder_set_member_name (changes_builder, "oldValue");
      json_builder_add_value (changes_builder, json_node_ref (old_node));
    }
    json_builder_set_member_name (changes_builder, "newValue");
    json_builder_add_value (changes_builder, json_node_ref (new_node));
    json_builder_end_object (changes_builder);

    json_object_set_member (storage_obj, member_name, json_node_ref (new_node));
  }
  g_list_free (members);
  json_builder_end_object (changes_builder);
  changes = json_builder_get_root (changes_builder);

  save_storage_for_method (sender->extension, method_name);
  emit_storage_changed (sender->extension, method_name, changes);

  g_task_return_pointer (task, NULL, NULL);
}

static void
storage_return_get_result (JsonObject *storage_obj,
                           JsonArray  *args,
                           GTask      *task)
{
  JsonNode *node = ephy_json_array_get_element (args, 0);
  g_autoptr (JsonBuilder) builder = NULL;

  if (!node) {
    g_autoptr (JsonNode) storage = json_node_init_object (json_node_alloc (), json_object_ref (storage_obj));

    g_task_return_pointer (task, json_to_string (storage, FALSE), g_free);
    return;
  }

  builder = json_builder_new ();
  json_builder_begin_object (builder);

  if (ephy_json_node_to_string (node)) {
    const char *key = ephy_json_node_to_string (node);
    JsonNode *member = json_object_get_member (storage_obj, key);
    if (member) {
      json_builder_set_member_name (builder, key);
      json_builder_add_value (builder, json_node_ref (member));
    }
    goto end_get;
  }

  if (JSON_NODE_HOLDS_ARRAY (node)) {
    JsonArray *array = json_node_get_array (node);
    for (guint i = 0; i < json_array_get_length (array); i++) {
      const char *key = ephy_json_array_get_string (array, i);
      JsonNode *member;

      if (!key)
        continue;

      member = json_object_get_member (storage_obj, key);
      if (member) {
        json_builder_set_member_name (builder, key);
        json_builder_add_value (builder, json_node_ref (member));
      }
    }
    goto end_get;
  }

  if (JSON_NODE_HOLDS_OBJECT (node)) {
    JsonObject *object = json_node_get_object (node);
    GList *members = json_object_get_members (object);
    for (GList *l = members; l; l = g_list_next (l)) {
      const char *member_name = l->data;
      JsonNode *member;

      /* Either we find the member or we return the value we were given, unless it was undefined. */
      if (!json_object_has_member (storage_obj, member_name))
        member = json_object_get_member (object, member_name);
      else
        member = json_object_get_member (storage_obj, member_name);

      if (member) {
        json_builder_set_member_name (builder, member_name);
        json_builder_add_value (builder, json_node_ref (member));
      }
    }
    g_list_free (members);
  }

end_get:
  json_builder_end_object (builder);
  g_task_return_pointer (task, json_to_string (json_builder_get_root (builder), FALSE), g_free);
}

static void
storage_handler_get (EphyWebExtensionSender *sender,
                     const char             *method_name,
                     JsonArray              *args,
                     GTask                  *task)
{
  JsonNode *storage = get_storage_for_method (sender->extension, method_name);

  storage_return_get_result (json_node_get_object (storage), args, task);
}

/* Managed storage is provisioned read-only by the host. */
static void
storage_handler_managed_get (EphyWebExtensionSender *sender,
                             const char             *method_name,
                             JsonArray              *args,
                             GTask                  *task)
{
  storage_return_get_result (ephy_web_extension_get_managed_storage (sender->extension), args, task);
}

static void
storage_handler_managed_read_only (EphyWebExtensionSender *sender,
                                   const char             *method_name,
                                   JsonArray              *args,
                                   GTask                  *task)
{
  g_task_return_new_error (task, WEB_EXTENSION_ERROR, WEB_EXTENSION_ERROR_NOT_IMPLEMENTED,
                           "storage.%s(): Managed storage is read-only", method_name);
}

/* Record the removal of @name from @storage_obj in @changes_builder and
 * actually remove it. */
static void
record_removal (JsonBuilder *changes_builder,
                JsonObject  *storage_obj,
                const char  *name)
{
  JsonNode *old_node = json_object_get_member (storage_obj, name);

  if (!old_node)
    return;

  json_builder_set_member_name (changes_builder, name);
  json_builder_begin_object (changes_builder);
  json_builder_set_member_name (changes_builder, "oldValue");
  json_builder_add_value (changes_builder, json_node_ref (old_node));
  json_builder_end_object (changes_builder);

  json_object_remove_member (storage_obj, name);
}

static void
storage_handler_remove (EphyWebExtensionSender *sender,
                        const char             *method_name,
                        JsonArray              *args,
                        GTask                  *task)
{
  JsonNode *storage = get_storage_for_method (sender->extension, method_name);
  JsonObject *storage_obj = json_node_get_object (storage);
  JsonNode *node = ephy_json_array_get_element (args, 0);
  g_autoptr (JsonBuilder) changes_builder = json_builder_new ();
  g_autoptr (JsonNode) changes = NULL;
  const char *string_value;

  json_builder_begin_object (changes_builder);

  if (node && JSON_NODE_HOLDS_ARRAY (node)) {
    JsonArray *array = json_node_get_array (node);
    for (guint i = 0; i < json_array_get_length (array); i++) {
      const char *name = ephy_json_array_get_string (array, i);
      if (name)
        record_removal (changes_builder, storage_obj, name);
    }
  } else {
    string_value = node ? ephy_json_node_to_string (node) : NULL;
    if (string_value)
      record_removal (changes_builder, storage_obj, string_value);
  }

  json_builder_end_object (changes_builder);
  changes = json_builder_get_root (changes_builder);

  save_storage_for_method (sender->extension, method_name);
  emit_storage_changed (sender->extension, method_name, changes);
  g_task_return_pointer (task, NULL, NULL);
}

static void
storage_handler_clear (EphyWebExtensionSender *sender,
                       const char             *method_name,
                       JsonArray              *args,
                       GTask                  *task)
{
  JsonNode *storage = get_storage_for_method (sender->extension, method_name);
  JsonObject *storage_obj = json_node_get_object (storage);
  g_autoptr (JsonBuilder) changes_builder = json_builder_new ();
  g_autoptr (JsonNode) changes = NULL;
  GList *members;

  json_builder_begin_object (changes_builder);
  members = json_object_get_members (storage_obj);
  for (GList *l = members; l; l = g_list_next (l))
    record_removal (changes_builder, storage_obj, l->data);
  g_list_free (members);
  json_builder_end_object (changes_builder);
  changes = json_builder_get_root (changes_builder);

  clear_storage_for_method (sender->extension, method_name);
  save_storage_for_method (sender->extension, method_name);
  emit_storage_changed (sender->extension, method_name, changes);
  g_task_return_pointer (task, NULL, NULL);
}

static EphyWebExtensionApiHandler storage_handlers[] = {
  {"local.set", storage_handler_set},
  {"local.get", storage_handler_get},
  {"local.remove", storage_handler_remove},
  {"local.clear", storage_handler_clear},
  {"sync.set", storage_handler_set},
  {"sync.get", storage_handler_get},
  {"sync.remove", storage_handler_remove},
  {"sync.clear", storage_handler_clear},
  {"session.set", storage_handler_set},
  {"session.get", storage_handler_get},
  {"session.remove", storage_handler_remove},
  {"session.clear", storage_handler_clear},
  {"managed.get", storage_handler_managed_get},
  {"managed.set", storage_handler_managed_read_only},
  {"managed.remove", storage_handler_managed_read_only},
  {"managed.clear", storage_handler_managed_read_only},
};

void
ephy_web_extension_api_storage_handler (EphyWebExtensionSender *sender,
                                        const char             *method_name,
                                        JsonArray              *args,
                                        GTask                  *task)
{
  if (!ephy_web_extension_has_permission (sender->extension, "storage")) {
    g_warning ("Extension %s tried to use storage without permission.", ephy_web_extension_get_name (sender->extension));
    g_task_return_new_error (task, WEB_EXTENSION_ERROR, WEB_EXTENSION_ERROR_PERMISSION_DENIED, "storage: Permission Denied");
    return;
  }

  for (guint idx = 0; idx < G_N_ELEMENTS (storage_handlers); idx++) {
    EphyWebExtensionApiHandler handler = storage_handlers[idx];

    if (g_strcmp0 (handler.name, method_name) == 0) {
      handler.execute (sender, method_name, args, task);
      return;
    }
  }

  g_task_return_new_error (task, WEB_EXTENSION_ERROR, WEB_EXTENSION_ERROR_NOT_IMPLEMENTED, "storage.%s(): Not Implemented", method_name);
}
