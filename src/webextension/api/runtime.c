/* -*- Mode: C; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/*
 *  Copyright © 2019-2020 Jan-Michael Brummer <jan.brummer@tabos.org>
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

#include "runtime.h"

#include "ephy-embed-utils.h"
#include "ephy-shell.h"
#include "ephy-web-extension-manager.h"
#include "ephy-web-view.h"

static void
runtime_handler_get_browser_info (EphyWebExtensionSender *sender,
                                  const char             *method_name,
                                  JsonArray              *args,
                                  GTask                  *task)
{
  g_autoptr (JsonBuilder) builder = json_builder_new ();
  g_autoptr (JsonNode) root = NULL;

  json_builder_begin_object (builder);
  json_builder_set_member_name (builder, "name");
  json_builder_add_string_value (builder, "Epiphany");
  json_builder_set_member_name (builder, "version");
  json_builder_add_string_value (builder, EPHY_VERSION);
  json_builder_set_member_name (builder, "vendor");
  json_builder_add_string_value (builder, "GNOME");
  json_builder_end_object (builder);

  root = json_builder_get_root (builder);

  g_task_return_pointer (task, json_to_string (root, FALSE), g_free);
}

static const char *
get_arch (void)
{
  /* https://developer.mozilla.org/en-US/docs/Mozilla/Add-ons/WebExtensions/API/runtime/PlatformArch */
#if defined (__x86_64__) || defined(_M_X64)
  return "x86-64";
#elif defined(__i386__) || defined(_M_IX86)
  return "x86-32";
#elif defined(__aarch64__) || defined(__arm__) || defined(_M_ARM64) || defined(_M_ARM)
  return "arm";
#else
  #warning "Unknown architecture"
  return "unknown";
#endif
}

static void
runtime_handler_get_platform_info (EphyWebExtensionSender *sender,
                                   const char             *method_name,
                                   JsonArray              *args,
                                   GTask                  *task)
{
  g_autoptr (JsonBuilder) builder = json_builder_new ();
  g_autoptr (JsonNode) root = NULL;

  json_builder_begin_object (builder);
  json_builder_set_member_name (builder, "os");
  /* Epiphany doesn't support Windows or macOS and separating out BSDs is most likely
   * to be used improperly anyway. */
  json_builder_add_string_value (builder, "linux");
  json_builder_set_member_name (builder, "arch");
  json_builder_add_string_value (builder, get_arch ());
  json_builder_set_member_name (builder, "nacl_arch");
  json_builder_add_string_value (builder, get_arch ());
  json_builder_end_object (builder);

  root = json_builder_get_root (builder);

  g_task_return_pointer (task, json_to_string (root, FALSE), g_free);
}

static gboolean
is_empty_object (JsonNode *node)
{
  g_assert (node);

  if (!JSON_NODE_HOLDS_OBJECT (node))
    return FALSE;

  return (json_object_get_size (json_node_get_object (node)) == 0);
}

static void
runtime_handler_send_message (EphyWebExtensionSender *sender,
                              const char             *method_name,
                              JsonArray              *args,
                              GTask                  *task)
{
  EphyWebExtensionManager *manager = ephy_web_extension_manager_get_default ();
  g_autofree char *json = NULL;
  JsonNode *last_arg;
  JsonNode *message;

  /* The arguments of this are so terrible Mozilla dedicates this to describing how to parse it:
   * https://developer.mozilla.org/en-US/docs/Mozilla/Add-ons/WebExtensions/API/runtime/sendMessage#parameters */

  /* If 3 args were passed the first arg was an extensionId. */
  if (ephy_json_array_get_element (args, 2)) {
    /* We don't actually support sending to external extensions yet. */
    g_task_return_new_error (task, WEB_EXTENSION_ERROR, WEB_EXTENSION_ERROR_NOT_IMPLEMENTED, "extensionId is not supported");
    return;
  }

  last_arg = ephy_json_array_get_element (args, 1);
  if (!last_arg || json_node_is_null (last_arg) || is_empty_object (last_arg))
    message = ephy_json_array_get_element (args, 0);
  else {
    g_task_return_new_error (task, WEB_EXTENSION_ERROR, WEB_EXTENSION_ERROR_NOT_IMPLEMENTED, "extensionId is not supported");
    return;
  }

  json = message ? json_to_string (message, FALSE) : g_strdup ("undefined");
  ephy_web_extension_manager_emit_in_extension_views_with_reply (manager, sender->extension,
                                                                 sender,
                                                                 "runtime.onMessage",
                                                                 json,
                                                                 task);

  return;
}

/*
 * runtime.Port support.
 *
 * `browser.runtime.connect()` creates a long-lived message channel between
 * the calling context (popup, options page or content script) and the
 * extension's background page. The port id is generated by the caller so
 * that connect() can return the Port object synchronously; this side only
 * routes messages between the two ends.
 */

typedef struct {
  char *id;
  char *name;
  EphyWebExtension *extension;
  WebKitWebView *owner_view;            /* weak reference */
  gboolean owner_is_content_script;
} EphyWebExtensionPort;

static GHashTable *ephy_web_extension_ports;

static void on_port_owner_view_destroyed (gpointer data,
                                          GObject *where_the_object_was);

static void
ephy_web_extension_port_free (gpointer data)
{
  EphyWebExtensionPort *port = data;

  if (port->owner_view)
    g_object_weak_unref (G_OBJECT (port->owner_view), on_port_owner_view_destroyed, port);

  g_free (port->id);
  g_free (port->name);
  g_free (port);
}

static void
on_port_owner_view_destroyed (gpointer data,
                              GObject *where_the_object_was)
{
  EphyWebExtensionPort *port = data;
  EphyWebExtensionManager *manager = ephy_web_extension_manager_get_default ();
  g_autofree char *script = NULL;
  WebKitWebView *background_view;

  /* The weak reference died with the object, so don't try to remove it
   * again in ephy_web_extension_port_free(). */
  port->owner_view = NULL;

  if (!ephy_web_extension_ports || !g_hash_table_contains (ephy_web_extension_ports, port->id))
    return;

  /* Notify the other end that the port is gone, like browsers do when the
   * view owning a port goes away. */
  background_view = ephy_web_extension_manager_get_background_web_view (manager, port->extension);
  if (background_view) {
    script = g_strdup_printf ("window.browser.runtime._portDisconnect._emit('%s');", port->id);
    webkit_web_view_evaluate_javascript (background_view, script, -1,
                                         NULL, NULL, NULL,
                                         NULL, NULL);
  }

  g_hash_table_remove (ephy_web_extension_ports, port->id);
}

static gboolean
port_id_is_safe (const char *port_id)
{
  if (!port_id || !*port_id)
    return FALSE;

  /* The id is embedded in evaluated JavaScript, so restrict it to a safe
   * alphabet instead of escaping it. */
  for (const char *p = port_id; *p; p++) {
    if (!g_ascii_isalnum (*p) && *p != '-' && *p != '_')
      return FALSE;
  }

  return TRUE;
}

static EphyWebExtensionPort *
find_port (const char             *port_id,
           EphyWebExtensionSender *sender)
{
  EphyWebExtensionPort *port;

  if (!ephy_web_extension_ports)
    return NULL;

  port = g_hash_table_lookup (ephy_web_extension_ports, port_id);

  /* Ports are private to the extension that created them. */
  if (!port || port->extension != sender->extension)
    return NULL;

  return port;
}

/* Evaluate @script in the view owning @port, taking care of evaluating in
 * the extension's content script world when needed. */
static void
emit_port_event_in_owner (EphyWebExtensionPort *port,
                          const char           *script)
{
  if (!port->owner_view)
    return;

  webkit_web_view_evaluate_javascript (port->owner_view, script, -1,
                                       port->owner_is_content_script ? ephy_web_extension_get_guid (port->extension) : NULL,
                                       NULL, NULL,
                                       NULL, NULL);
}

static void
runtime_handler_connect (EphyWebExtensionSender *sender,
                         const char             *method_name,
                         JsonArray              *args,
                         GTask                  *task)
{
  EphyWebExtensionManager *manager = ephy_web_extension_manager_get_default ();
  g_autoptr (JsonNode) descriptor_node = NULL;
  g_autoptr (JsonNode) sender_node = NULL;
  g_autofree char *descriptor_json = NULL;
  g_autofree char *sender_json = NULL;
  g_autofree char *script = NULL;
  WebKitWebView *background_view;
  EphyWebExtensionPort *port;
  JsonObject *connect_info = NULL;
  JsonObject *descriptor;
  JsonNode *arg;
  JsonNode *member;
  const char *port_id = NULL;
  const char *name = "";

  arg = ephy_json_array_get_element (args, 0);
  if (arg && JSON_NODE_HOLDS_OBJECT (arg))
    connect_info = json_node_get_object (arg);

  if (connect_info && json_object_has_member (connect_info, "port_id")) {
    member = json_object_get_member (connect_info, "port_id");
    if (JSON_NODE_HOLDS_VALUE (member) && json_node_get_value_type (member) == G_TYPE_STRING)
      port_id = json_node_get_string (member);
  }

  if (!port_id_is_safe (port_id)) {
    g_task_return_new_error (task, WEB_EXTENSION_ERROR, WEB_EXTENSION_ERROR_INVALID_ARGUMENT, "Invalid port id");
    return;
  }

  if (connect_info && json_object_has_member (connect_info, "name")) {
    member = json_object_get_member (connect_info, "name");
    if (JSON_NODE_HOLDS_VALUE (member) && json_node_get_value_type (member) == G_TYPE_STRING)
      name = json_node_get_string (member);
  }

  background_view = ephy_web_extension_manager_get_background_web_view (manager, sender->extension);
  if (!background_view) {
    g_task_return_new_error (task, WEB_EXTENSION_ERROR, WEB_EXTENSION_ERROR_NOT_IMPLEMENTED, "Extension has no background page");
    return;
  }

  if (!ephy_web_extension_ports)
    ephy_web_extension_ports = g_hash_table_new_full (g_str_hash, g_str_equal, NULL, ephy_web_extension_port_free);

  if (g_hash_table_contains (ephy_web_extension_ports, port_id)) {
    g_task_return_new_error (task, WEB_EXTENSION_ERROR, WEB_EXTENSION_ERROR_INVALID_ARGUMENT, "Port id already in use");
    return;
  }

  port = g_new0 (EphyWebExtensionPort, 1);
  port->id = g_strdup (port_id);
  port->name = g_strdup (name);
  port->extension = sender->extension;
  port->owner_view = sender->view;
  port->owner_is_content_script = EPHY_IS_WEB_VIEW (sender->view);
  g_hash_table_insert (ephy_web_extension_ports, port->id, port);
  g_object_weak_ref (G_OBJECT (sender->view), on_port_owner_view_destroyed, port);

  /* Hand the other end of the port to the background page. */
  sender_json = ephy_web_extension_create_sender_object (sender);
  sender_node = json_from_string (sender_json, NULL);

  descriptor = json_object_new ();
  json_object_set_string_member (descriptor, "port_id", port->id);
  json_object_set_string_member (descriptor, "name", port->name);
  if (sender_node)
    json_object_set_member (descriptor, "sender", g_steal_pointer (&sender_node));
  descriptor_node = json_node_init_object (json_node_alloc (), descriptor);
  descriptor_json = json_to_string (descriptor_node, FALSE);

  script = g_strdup_printf ("window.browser.runtime._connectPort._emit(%s);", descriptor_json);
  webkit_web_view_evaluate_javascript (background_view, script, -1,
                                       NULL, NULL, NULL,
                                       NULL, NULL);

  g_task_return_pointer (task, NULL, NULL);
}

static void
runtime_handler_port_post_message (EphyWebExtensionSender *sender,
                                   const char             *method_name,
                                   JsonArray              *args,
                                   GTask                  *task)
{
  EphyWebExtensionManager *manager = ephy_web_extension_manager_get_default ();
  g_autofree char *message_json = NULL;
  g_autofree char *script = NULL;
  WebKitWebView *background_view;
  EphyWebExtensionPort *port;
  const char *port_id;
  JsonNode *arg;
  JsonNode *message;

  arg = ephy_json_array_get_element (args, 0);
  if (!arg || !JSON_NODE_HOLDS_VALUE (arg) || json_node_get_value_type (arg) != G_TYPE_STRING) {
    g_task_return_new_error (task, WEB_EXTENSION_ERROR, WEB_EXTENSION_ERROR_INVALID_ARGUMENT, "Invalid port id");
    return;
  }
  port_id = json_node_get_string (arg);

  port = find_port (port_id, sender);
  if (!port) {
    /* The port is gone; dropping the message matches browser behavior. */
    g_task_return_pointer (task, NULL, NULL);
    return;
  }

  message = ephy_json_array_get_element (args, 1);
  message_json = message ? json_to_string (message, FALSE) : g_strdup ("null");
  script = g_strdup_printf ("window.browser.runtime._portMessage._emit('%s', %s);", port_id, message_json);

  background_view = ephy_web_extension_manager_get_background_web_view (manager, sender->extension);
  if (background_view && sender->view == background_view)
    emit_port_event_in_owner (port, script);
  else if (background_view)
    webkit_web_view_evaluate_javascript (background_view, script, -1,
                                         NULL, NULL, NULL,
                                         NULL, NULL);

  g_task_return_pointer (task, NULL, NULL);
}

static void
runtime_handler_port_disconnect (EphyWebExtensionSender *sender,
                                 const char             *method_name,
                                 JsonArray              *args,
                                 GTask                  *task)
{
  EphyWebExtensionManager *manager = ephy_web_extension_manager_get_default ();
  g_autofree char *script = NULL;
  WebKitWebView *background_view;
  EphyWebExtensionPort *port;
  const char *port_id;
  JsonNode *arg;

  arg = ephy_json_array_get_element (args, 0);
  if (!arg || !JSON_NODE_HOLDS_VALUE (arg) || json_node_get_value_type (arg) != G_TYPE_STRING) {
    g_task_return_new_error (task, WEB_EXTENSION_ERROR, WEB_EXTENSION_ERROR_INVALID_ARGUMENT, "Invalid port id");
    return;
  }
  port_id = json_node_get_string (arg);

  port = find_port (port_id, sender);
  if (!port) {
    g_task_return_pointer (task, NULL, NULL);
    return;
  }

  script = g_strdup_printf ("window.browser.runtime._portDisconnect._emit('%s');", port_id);

  background_view = ephy_web_extension_manager_get_background_web_view (manager, sender->extension);
  if (background_view && sender->view == background_view)
    emit_port_event_in_owner (port, script);
  else if (background_view)
    webkit_web_view_evaluate_javascript (background_view, script, -1,
                                         NULL, NULL, NULL,
                                         NULL, NULL);

  g_hash_table_remove (ephy_web_extension_ports, port_id);

  g_task_return_pointer (task, NULL, NULL);
}

static void
runtime_handler_open_options_page (EphyWebExtensionSender *sender,
                                   const char             *method_name,
                                   JsonArray              *args,
                                   GTask                  *task)
{
  const char *options_ui = ephy_web_extension_get_option_ui_page (sender->extension);
  EphyShell *shell = ephy_shell_get_default ();
  g_autofree char *title = NULL;
  g_autofree char *options_uri = NULL;
  GtkWidget *new_web_view;
  GtkWindow *new_window;

  if (!options_ui) {
    g_task_return_new_error (task, WEB_EXTENSION_ERROR, WEB_EXTENSION_ERROR_INVALID_ARGUMENT, "Extension does not have an options page");
    return;
  }

  title = g_strdup_printf (_("Options for %s"), ephy_web_extension_get_name (sender->extension));
  options_uri = g_strdup_printf ("ephy-webextension://%s/%s", ephy_web_extension_get_guid (sender->extension), options_ui);

  new_window = GTK_WINDOW (gtk_window_new ());
  gtk_window_set_transient_for (new_window, gtk_application_get_active_window (GTK_APPLICATION (shell)));
  gtk_window_set_destroy_with_parent (new_window, TRUE);
  gtk_window_set_title (new_window, title);

  new_web_view = ephy_web_extensions_manager_create_web_extensions_webview (sender->extension);
  gtk_window_set_child (GTK_WINDOW (new_window), new_web_view);

  webkit_web_view_load_uri (WEBKIT_WEB_VIEW (new_web_view), options_uri);

  gtk_window_present (new_window);

  g_task_return_pointer (task, NULL, NULL);
}

static EphyWebExtensionApiHandler runtime_async_handlers[] = {
  {"getBrowserInfo", runtime_handler_get_browser_info},
  {"getPlatformInfo", runtime_handler_get_platform_info},
  {"openOptionsPage", runtime_handler_open_options_page},
  {"sendMessage", runtime_handler_send_message},
  {"connect", runtime_handler_connect},
  {"_portPostMessage", runtime_handler_port_post_message},
  {"_portDisconnect", runtime_handler_port_disconnect},
};

void
ephy_web_extension_api_runtime_handler (EphyWebExtensionSender *sender,
                                        const char             *method_name,
                                        JsonArray              *args,
                                        GTask                  *task)
{
  for (guint idx = 0; idx < G_N_ELEMENTS (runtime_async_handlers); idx++) {
    EphyWebExtensionApiHandler handler = runtime_async_handlers[idx];

    if (g_strcmp0 (handler.name, method_name) == 0) {
      handler.execute (sender, method_name, args, task);
      return;
    }
  }

  g_task_return_new_error (task, WEB_EXTENSION_ERROR, WEB_EXTENSION_ERROR_NOT_IMPLEMENTED, "Not Implemented");
}
