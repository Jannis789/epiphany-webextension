/* -*- Mode: C; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/*
 *  Copyright © 2014 Igalia S.L.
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

#include "ephy-web-process-extension.h"

#include <errno.h>
#include <poll.h>
#include <string.h>

#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <glib/gi18n.h>
#include <glib/gprintf.h>
#include <gtk/gtk.h>
#include <jsc/jsc.h>
#include <libsoup/soup.h>
#include <webkit/webkit-web-process-extension.h>

#include "ephy-autofill-field.h"
#include "ephy-debug.h"
#include "ephy-file-helpers.h"
#include "ephy-permissions-manager.h"
#include "ephy-prefs.h"
#include "ephy-settings.h"
#include "ephy-uri-helpers.h"
#include "ephy-web-overview-model.h"
#include "ephy-webextension-common.h"

struct _EphyWebProcessExtension {
  GObject parent_instance;

  WebKitWebProcessExtension *extension;
  gboolean initialized;

  GCancellable *cancellable;

  EphyWebOverviewModel *overview_model;
  EphyPermissionsManager *permissions_manager;

  WebKitScriptWorld *script_world;

  gboolean should_remember_passwords;

  GHashTable *frames_map;
  GHashTable *web_extensions;

  GHashTable *view_contexts;
  JSCContext *background_context;
};

G_DEFINE_FINAL_TYPE (EphyWebProcessExtension, ephy_web_process_extension, G_TYPE_OBJECT)

#define PAGE_IS_EXTENSION(web_page) (webkit_web_page_get_uri (web_page) && g_str_has_prefix (webkit_web_page_get_uri (web_page), "ephy-webextension:"))

/* ================ Private Ephy API ================ */

static void
web_page_will_submit_form (WebKitWebPage *web_page,
                           JSCValue      *js_form,
                           WebKitFrame   *source_frame,
                           WebKitFrame   *target_frame)
{
  g_autoptr (JSCValue) js_ephy = NULL;
  g_autoptr (JSCValue) js_result = NULL;

  js_ephy = jsc_context_get_value (jsc_value_get_context (js_form), "Ephy");
  js_result = jsc_value_object_invoke_method (js_ephy,
                                              "handleFormSubmission",
                                              G_TYPE_UINT64, webkit_web_page_get_id (web_page),
                                              G_TYPE_UINT64, webkit_frame_get_id (source_frame),
                                              JSC_TYPE_VALUE, js_form,
                                              G_TYPE_NONE);
  (void)js_result;
}

static char *
password_form_message_serializer (guint64  page_id,
                                  gboolean is_insecure_action)
{
  GVariant *variant;
  char *message;

  variant = g_variant_new ("(tb)", page_id, is_insecure_action);
  message = g_variant_print (variant, FALSE);
  g_variant_unref (variant);

  return message;
}

static gboolean
remove_if_value_matches_user_data (gpointer key,
                                   gpointer value,
                                   gpointer user_data)
{
  return value == user_data;
}

static void
frame_destroyed_notify (EphyWebProcessExtension *extension,
                        GObject                 *where_the_object_was)
{
  /* This is awkward. We can't just remove the frame from the table
   * directly since we don't have any way to get its ID except by
   * checking every entry in the map....
   */
  g_hash_table_foreach_remove (extension->frames_map,
                               remove_if_value_matches_user_data,
                               where_the_object_was);
}

static void
web_page_form_controls_associated (WebKitWebPage *web_page,
                                   WebKitFrame   *frame,
                                   GPtrArray     *form_controls)
{
  EphyWebProcessExtension *extension;
  g_autoptr (JSCContext) js_context = NULL;
  g_autoptr (JSCValue) js_ephy = NULL;
  g_autoptr (JSCValue) js_serializer = NULL;
  g_autoptr (JSCValue) js_result = NULL;

  extension = ephy_web_process_extension_get ();
  js_context = webkit_frame_get_js_context_for_script_world (frame, extension->script_world);
  js_ephy = jsc_context_get_value (js_context, "Ephy");
  js_serializer = jsc_value_new_function (js_context,
                                          "passwordFormMessageSerializer",
                                          G_CALLBACK (password_form_message_serializer), NULL, NULL,
                                          G_TYPE_STRING, 2,
                                          G_TYPE_UINT64, G_TYPE_BOOLEAN);
  js_result = jsc_value_object_invoke_method (js_ephy,
                                              "formControlsAssociated",
                                              G_TYPE_UINT64, webkit_web_page_get_id (web_page),
                                              G_TYPE_UINT64, webkit_frame_get_id (frame),
                                              G_TYPE_PTR_ARRAY, form_controls,
                                              JSC_TYPE_VALUE, js_serializer,
                                              G_TYPE_NONE);
  (void)js_result;
}

static gboolean
web_page_context_menu (WebKitWebPage          *web_page,
                       WebKitContextMenu      *context_menu,
                       WebKitWebHitTestResult *hit_test_result,
                       gpointer                user_data)
{
  EphyWebProcessExtension *extension;
  g_autofree char *string = NULL;
  g_autofree char *type_str = NULL;
  GVariantBuilder builder;
  g_autoptr (JSCContext) js_context = NULL;
  g_autoptr (JSCValue) js_value = NULL;
  g_autoptr (JSCValue) js_node = NULL;
  g_autoptr (JSCValue) js_ephy = NULL;
  g_autoptr (JSCValue) js_frame_id = NULL;
  g_autoptr (JSCValue) type_val = NULL;
  gboolean is_password = FALSE;
  guint64 frame_id = 0;

  extension = ephy_web_process_extension_get ();

  js_node = webkit_web_hit_test_result_get_js_node (hit_test_result, extension->script_world);
  if (js_node && jsc_value_is_object (js_node)) {
    js_context = g_object_ref (jsc_value_get_context (js_node));
  } else {
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    WebKitFrame *frame = webkit_web_page_get_main_frame (web_page);
    G_GNUC_END_IGNORE_DEPRECATIONS
    if (frame)
      js_context = webkit_frame_get_js_context_for_script_world (frame, extension->script_world);
  }

  if (js_context) {
    js_value = jsc_context_evaluate (js_context, "window.getSelection().toString();", -1);
    if (js_value && !jsc_value_is_null (js_value) && !jsc_value_is_undefined (js_value))
      string = jsc_value_to_string (js_value);

    js_ephy = jsc_context_get_value (js_context, "Ephy");
    if (js_ephy && !jsc_value_is_undefined (js_ephy)) {
      js_frame_id = jsc_value_object_get_property (js_ephy, "frameId");
      if (js_frame_id && jsc_value_is_number (js_frame_id))
        frame_id = (guint64)jsc_value_to_double (js_frame_id);
    }
  }

  if (js_node && jsc_value_is_object (js_node)) {
    type_val = jsc_value_object_get_property (js_node, "type");
    if (type_val && jsc_value_is_string (type_val)) {
      type_str = jsc_value_to_string (type_val);
      if (g_strcmp0 (type_str, "password") == 0)
        is_password = TRUE;
    }
  }

  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&builder, "{sv}", "SelectedText", g_variant_new_string (string ? g_strstrip (string) : ""));
  g_variant_builder_add (&builder, "{sv}", "IsPassword", g_variant_new_boolean (is_password));
  if (is_password)
    g_variant_builder_add (&builder, "{sv}", "FrameID", g_variant_new_uint64 (frame_id));
  webkit_context_menu_set_user_data (context_menu,
                                     g_variant_builder_end (&builder));

  return TRUE;
}

static void
ephy_web_process_extension_user_message_received_cb (EphyWebProcessExtension *extension,
                                                     WebKitUserMessage       *message)
{
  const char *name = webkit_user_message_get_name (message);

  if (g_strcmp0 (name, "History.SetURLs") == 0) {
    if (extension->overview_model) {
      GVariant *parameters;
      GVariantIter iter;
      const char *url;
      const char *title;
      gboolean pinned;
      GList *items = NULL;
      g_autoptr (GVariant) array = NULL;

      parameters = webkit_user_message_get_parameters (message);
      if (!parameters)
        return;

      g_variant_get (parameters, "@a(ssb)", &array);
      g_variant_iter_init (&iter, array);

      while (g_variant_iter_loop (&iter, "(&s&sb)", &url, &title, &pinned)) {
        EphyWebOverviewModelItem *item = ephy_web_overview_model_item_new (url, title);
        item->pinned = pinned;
        items = g_list_prepend (items, item);
      }

      ephy_web_overview_model_set_urls (extension->overview_model, g_list_reverse (items));
    }
  } else if (g_strcmp0 (name, "History.SetURLThumbnail") == 0) {
    if (extension->overview_model) {
      GVariant *parameters;
      const char *url;
      const char *path;

      parameters = webkit_user_message_get_parameters (message);
      if (!parameters)
        return;

      g_variant_get (parameters, "(&s&s)", &url, &path);
      ephy_web_overview_model_set_url_thumbnail (extension->overview_model, url, path, TRUE);
    }
  } else if (g_strcmp0 (name, "History.SetURLTitle") == 0) {
    if (extension->overview_model) {
      GVariant *parameters;
      const char *url;
      const char *title;

      parameters = webkit_user_message_get_parameters (message);
      if (!parameters)
        return;

      g_variant_get (parameters, "(&s&s)", &url, &title);
      ephy_web_overview_model_set_url_title (extension->overview_model, url, title);
    }
  } else if (g_strcmp0 (name, "History.DeleteURL") == 0) {
    if (extension->overview_model) {
      GVariant *parameters;
      const char *url;

      parameters = webkit_user_message_get_parameters (message);
      if (!parameters)
        return;

      g_variant_get (parameters, "&s", &url);
      ephy_web_overview_model_delete_url (extension->overview_model, url);
    }
  } else if (g_strcmp0 (name, "History.DeleteHost") == 0) {
    if (extension->overview_model) {
      GVariant *parameters;
      const char *host;

      parameters = webkit_user_message_get_parameters (message);
      if (!parameters)
        return;

      g_variant_get (parameters, "&s", &host);
      ephy_web_overview_model_delete_host (extension->overview_model, host);
    }
  } else if (g_strcmp0 (name, "History.Clear") == 0) {
    if (extension->overview_model)
      ephy_web_overview_model_clear (extension->overview_model);
  } else if (g_strcmp0 (name, "PasswordManager.SetShouldRememberPasswords") == 0) {
    GVariant *parameters;

    parameters = webkit_user_message_get_parameters (message);
    if (!parameters)
      return;

    g_variant_get (parameters, "b", &extension->should_remember_passwords);
  }
}

static JSCValue *
get_password_manager (EphyWebProcessExtension *self,
                      guint64                  frame_id)
{
  WebKitFrame *frame;
  g_autoptr (JSCContext) js_context = NULL;
  g_autoptr (JSCValue) js_ephy = NULL;

  frame = g_hash_table_lookup (self->frames_map, &frame_id);
  if (!frame)
    return NULL;

  js_context = webkit_frame_get_js_context_for_script_world (frame, self->script_world);
  js_ephy = jsc_context_get_value (js_context, "Ephy");

  return jsc_value_object_get_property (js_ephy, "passwordManager");
}

/* ================ End Private Ephy API ================ */

/* ================ Content Script API ================ */

typedef struct {
  char *manifest;
  JsonObject *translations;
  WebKitScriptWorld *script_world;
  gboolean has_background_page;
  int woc_id;
} WebExtensionData;

static void
on_document_loaded_message_sent_cb (WebKitWebPage *web_page,
                                    GAsyncResult  *result,
                                    gpointer       user_data)
{
  g_autoptr (WebKitUserMessage) msg = NULL;
  g_autoptr (GError) error = NULL;

  msg = webkit_web_page_send_message_to_view_finish (web_page, result, &error);
  if (!msg) {
    if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED) &&
        /* We do not expect the message to be "handled" since it's WebKit's
         * way of saying there was no reply, which is expected for this use case.
         */
        !g_error_matches (error, WEBKIT_USER_MESSAGE_ERROR, WEBKIT_USER_MESSAGE_UNHANDLED_MESSAGE))
      g_warning ("Error sending DocumentLoaded message from web process extension to WebView: %s", error->message);
    return;
  }
}

/* We don't directly have API on the main epiphany side to know when the DOM
 * has finished loading, so just we need to use the API we have on the web process
 * extension's side to make epiphany aware of it
 */
static void
on_document_loaded_cb (WebKitWebPage           *page,
                       EphyWebProcessExtension *extension)
{
  g_autoptr (WebKitUserMessage) msg = NULL;

  if (PAGE_IS_EXTENSION (page))
    return;

  msg = webkit_user_message_new ("DocumentLoaded", NULL);

  webkit_web_page_send_message_to_view (page,
                                        g_steal_pointer (&msg),
                                        extension->cancellable,
                                        (GAsyncReadyCallback)on_document_loaded_message_sent_cb,
                                        NULL);
}

static void
content_script_window_object_cleared_cb (WebKitScriptWorld *world,
                                         WebKitWebPage     *page,
                                         WebKitFrame       *frame,
                                         gpointer           user_data)
{
  WebExtensionData *extension_data = user_data;
  g_autoptr (JSCContext) js_context = NULL;
  g_autoptr (JSCValue) js_browser = NULL;
  g_autoptr (JSCValue) result = NULL;
  g_autoptr (GBytes) bytes = NULL;
  const char *guid;
  const char *data;
  gsize data_size;

  if (PAGE_IS_EXTENSION (page))
    return;

  guid = webkit_script_world_get_name (world);
  js_context = webkit_frame_get_js_context_for_script_world (frame, world);

  js_browser = jsc_context_get_value (js_context, "browser");
  g_assert (!jsc_value_is_object (js_browser));

  bytes = g_resources_lookup_data ("/org/gnome/epiphany-web-process-extension/js/webextensions-common.js", G_RESOURCE_LOOKUP_FLAGS_NONE, NULL);
  data = g_bytes_get_data (bytes, &data_size);
  result = jsc_context_evaluate_with_source_uri (js_context, data, data_size, "resource:///org/gnome/epiphany-web-process-extension/js/webextensions-common.js", 1);
  g_clear_object (&result);

  ephy_webextension_install_common_apis (page,
                                         frame,
                                         js_context,
                                         guid,
                                         extension_data->translations,
                                         extension_data->manifest);
}

static void
web_extension_data_free (WebExtensionData *data)
{
  g_signal_handler_disconnect (data->script_world, data->woc_id);
  g_clear_pointer (&data->manifest, g_free);
  g_clear_pointer (&data->translations, json_object_unref);
  g_clear_object (&data->script_world);
  g_free (data);
}

static WebExtensionData *
create_web_extension_data (const char   *extension_guid,
                           GVariantDict *dict)
{
  WebExtensionData *data = g_new (WebExtensionData, 1);
  const char *translations_json;
  g_autoptr (JsonNode) node = NULL;
  gboolean ret;

  ret = g_variant_dict_lookup (dict, "manifest", "s", &data->manifest);
  g_assert (ret);
  ret = g_variant_dict_lookup (dict, "translations", "&s", &translations_json);
  g_assert (ret);
  ret = g_variant_dict_lookup (dict, "has-background-page", "b", &data->has_background_page);
  g_assert (ret);

  node = json_from_string (translations_json, NULL);
  g_assert (node);
  data->translations = json_object_ref (json_node_get_object (node));

  data->script_world = webkit_script_world_new_with_name (extension_guid);
  data->woc_id = g_signal_connect (data->script_world,
                                   "window-object-cleared",
                                   G_CALLBACK (content_script_window_object_cleared_cb),
                                   data);

  return data;
}

static void
invoke_ephy_string_method_in_frame (EphyWebProcessExtension *extension,
                                    guint64                  frame_id,
                                    const char              *method_name,
                                    const char              *arg)
{
  WebKitFrame *frame;
  g_autoptr (JSCContext) js_context = NULL;
  g_autoptr (JSCValue) js_ephy = NULL;
  g_autoptr (JSCValue) js_result = NULL;

  g_assert (extension->frames_map);

  frame = g_hash_table_lookup (extension->frames_map, &frame_id);
  if (!frame)
    return;

  js_context = webkit_frame_get_js_context_for_script_world (frame, extension->script_world);
  if (!js_context)
    return;

  js_ephy = jsc_context_get_value (js_context, "Ephy");
  if (!js_ephy || jsc_value_is_undefined (js_ephy))
    return;

  js_result = jsc_value_object_invoke_method (js_ephy, method_name,
                                              G_TYPE_STRING, arg,
                                              G_TYPE_NONE);
  (void)js_result;
}

static void
generate_password_in_frame (EphyWebProcessExtension *extension,
                            guint64                  frame_id)
{
  WebKitFrame *frame;
  g_autoptr (JSCContext) js_context = NULL;
  g_autoptr (JSCValue) js_ephy = NULL;
  g_autoptr (JSCValue) js_result = NULL;

  g_assert (extension->frames_map);

  frame = g_hash_table_lookup (extension->frames_map, &frame_id);
  g_assert (frame);

  js_context = webkit_frame_get_js_context_for_script_world (frame, extension->script_world);
  g_assert (js_context);

  js_ephy = jsc_context_get_value (js_context, "Ephy");
  g_assert (js_ephy);
  g_assert (!jsc_value_is_undefined (js_ephy));

  js_result = jsc_value_object_invoke_method (js_ephy, "generateAndFillPassword", G_TYPE_NONE);
  (void)js_result;
}

static void
web_page_autofill (EphyWebProcessExtension *extension,
                   guint64                  frame_id,
                   const char              *selector,
                   gint32                   fill_choice)
{
  WebKitFrame *frame;
  g_autoptr (JSCContext) js_context = NULL;
  g_autoptr (JSCValue) js_ephy_autofill = NULL;
  g_autoptr (JSCValue) js_result = NULL;

  g_assert (extension->frames_map);

  frame = g_hash_table_lookup (extension->frames_map, &frame_id);
  g_assert (frame);

  js_context = webkit_frame_get_js_context_for_script_world (frame, extension->script_world);
  g_assert (js_context);

  js_ephy_autofill = jsc_context_get_value (js_context, "EphyAutofill");
  g_assert (js_ephy_autofill);
  g_assert (!jsc_value_is_undefined (js_ephy_autofill));

  js_result = jsc_value_object_invoke_method (js_ephy_autofill, "fill",
                                              G_TYPE_STRING, selector,
                                              G_TYPE_INT, fill_choice,
                                              G_TYPE_NONE);
  (void)js_result;
}

static gboolean
web_page_received_message (WebKitWebPage     *web_page,
                           WebKitUserMessage *message,
                           gpointer           user_data)
{
  EphyWebProcessExtension *extension = user_data;
  const char *name = webkit_user_message_get_name (message);

  if (g_strcmp0 (name, "WebExtension.Initialize") == 0) {
    GVariant *parameters;
    char *guid;
    g_autoptr (GVariant) variant = NULL;
    g_autoptr (GVariantDict) dict = NULL;

    parameters = webkit_user_message_get_parameters (message);
    if (!parameters)
      return FALSE;

    g_variant_get (parameters, "(sv)", &guid, &variant);
    dict = g_variant_dict_new (variant);

    /* WebExtensionData created using create_web_extension_data is transferred to hash table */
    g_hash_table_replace (extension->web_extensions, guid, create_web_extension_data (guid, dict));
  } else if (g_strcmp0 (name, "PasswordManager.GeneratePassword") == 0) {
    GVariant *params = webkit_user_message_get_parameters (message);
    guint64 frame_id = 0;

    if (params)
      g_variant_get (params, "t", &frame_id);

    generate_password_in_frame (extension, frame_id);
  } else if (g_strcmp0 (name, "PasswordManager.SelectUser") == 0) {
    GVariant *parameters = webkit_user_message_get_parameters (message);
    guint64 frame_id;
    const char *username;

    if (!parameters)
      return FALSE;

    g_variant_get (parameters, "(t&s)", &frame_id, &username);
    invoke_ephy_string_method_in_frame (extension, frame_id, "onPasswordUserSelected", username);
  } else if (g_strcmp0 (name, "PasswordManager.FillGeneratedPassword") == 0) {
    GVariant *parameters = webkit_user_message_get_parameters (message);
    guint64 frame_id;
    const char *password;

    if (!parameters)
      return FALSE;

    g_variant_get (parameters, "(t&s)", &frame_id, &password);
    invoke_ephy_string_method_in_frame (extension, frame_id, "onGeneratedPasswordAccepted", password);
  } else if (g_strcmp0 (name, "EphyAutofill.Fill") == 0) {
    GVariant *parameters;
    guint64 frame_id;
    const char *selector;
    gint32 fill_choice;

    parameters = webkit_user_message_get_parameters (message);
    if (!parameters)
      return FALSE;

    g_variant_get (parameters, "(t&si)", &frame_id, &selector, &fill_choice);
    web_page_autofill (extension, frame_id, selector, fill_choice);
  } else {
    g_warning ("Unhandled page message: %s", name);
    return FALSE;
  }

  return TRUE;
}

/* ================ End Content Script API ================ */


/* ================ WebRequest support (web process side) ================ */

/* Synchronous WebRequest verdict channel.
 *
 * WebKit emits send-request from inside WebCore loaders, where running a
 * nested GLib main loop is fatal: pumping IPC there re-enters WebCore
 * (FrameLoader::checkCompleted) while a ScriptDisallowedScope is active
 * and aborts the web process. Instead each web process connects once to
 * a private Unix socket of the UI process, which hands back a client
 * token. A request is announced with the usual WebKitUserMessage (so the
 * UI process knows the tab and the extension views) and the verdict
 * comes back as a single line on the socket. The web process waits for
 * it with poll()/read() without touching its event loop. */
static GSocketConnection *web_request_connection;
static char *web_request_token;
static guint64 next_web_request_id = 0;
static guint web_request_depth = 0;

static gboolean
read_line_with_timeout (GSocketConnection *connection,
                        int                timeout_ms,
                        char              *buffer,
                        gsize              buffer_size)
{
  GInputStream *input = g_io_stream_get_input_stream (G_IO_STREAM (connection));
  int fd = g_socket_get_fd (g_socket_connection_get_socket (connection));
  gsize offset = 0;

  while (offset + 1 < buffer_size) {
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    int ret;
    char c;
    g_autoptr (GError) error = NULL;
    gssize n;

    do {
      ret = poll (&pfd, 1, timeout_ms);
    } while (ret < 0 && errno == EINTR);

    if (ret <= 0)
      return FALSE;

    n = g_input_stream_read (input, &c, 1, NULL, &error);

    if (n != 1)
      return FALSE;
    if (c == '\n')
      break;
    buffer[offset++] = c;
  }

  buffer[offset] = '\0';
  return TRUE;
}

static void
reset_web_request_connection (void)
{
  g_clear_object (&web_request_connection);
  g_clear_pointer (&web_request_token, g_free);
}

static gboolean
ensure_web_request_connection (void)
{
  char line[256];
  const char *path;
  g_autoptr (GSocket) socket = NULL;
  g_autoptr (GSocketAddress) address = NULL;
  g_autoptr (GError) error = NULL;
  GSocketConnection *connection;

  if (web_request_connection && web_request_token)
    return TRUE;

  /* The UI process advertises its per-instance socket path here. If it
   * is missing we must not fall back to a shared path: another Epiphany
   * instance might own it and never answer our requests. */
  path = g_getenv ("EPHY_WEBREQUEST_SOCKET");
  if (!path || !*path) {
    g_debug ("WebRequest: no socket path exported by UI process, blocking disabled");
    return FALSE;
  }

  address = g_unix_socket_address_new (path);
  socket = g_socket_new (G_SOCKET_FAMILY_UNIX, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT, &error);
  if (!socket || !g_socket_connect (socket, address, NULL, &error)) {
    g_debug ("WebRequest: could not connect to UI process: %s",
             error ? error->message : "unknown error");
    return FALSE;
  }
  connection = g_socket_connection_factory_create_connection (socket);
  if (!connection) {
    g_debug ("WebRequest: could not create connection");
    return FALSE;
  }

  if (!read_line_with_timeout (connection, 3000, line, sizeof (line)) ||
      !g_str_has_prefix (line, "TOKEN ")) {
    g_debug ("WebRequest: handshake with UI process failed");
    g_object_unref (connection);
    return FALSE;
  }

  web_request_connection = connection;
  web_request_token = g_strdup (line + strlen ("TOKEN "));
  return TRUE;
}

static const char *
request_header (SoupMessageHeaders *headers,
                const char         *name)
{
  if (!headers || !name)
    return NULL;

  return soup_message_headers_get_one (headers, name);
}

static const char *
guess_request_type (WebKitWebPage *page,
                    WebKitURIRequest *request)
{
  SoupMessageHeaders *headers = webkit_uri_request_get_http_headers (request);
  const char *uri = webkit_uri_request_get_uri (request);
  const char *dest = request_header (headers, "Sec-Fetch-Dest");
  const char *accept = request_header (headers, "Accept");
  const char *referer = request_header (headers, "Referer");
  gboolean document_loaded = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (page), "ephy-webrequest-document-loaded"));

  if (dest) {
    if (g_strcmp0 (dest, "document") == 0)
      return "main_frame";
    if (g_strcmp0 (dest, "iframe") == 0 || g_strcmp0 (dest, "frame") == 0)
      return "sub_frame";
    if (g_strcmp0 (dest, "script") == 0 || g_strcmp0 (dest, "worker") == 0 ||
        g_strcmp0 (dest, "sharedworker") == 0 || g_strcmp0 (dest, "serviceworker") == 0)
      return "script";
    if (g_strcmp0 (dest, "style") == 0)
      return "stylesheet";
    if (g_strcmp0 (dest, "image") == 0)
      return "image";
    if (g_strcmp0 (dest, "font") == 0)
      return "font";
    if (g_strcmp0 (dest, "audio") == 0 || g_strcmp0 (dest, "video") == 0 ||
        g_strcmp0 (dest, "track") == 0)
      return "media";
    if (g_strcmp0 (dest, "empty") == 0)
      return "xmlhttprequest";
    if (g_strcmp0 (dest, "embed") == 0 || g_strcmp0 (dest, "object") == 0)
      return "object";
  }

  if (accept) {
    if (g_strstr_len (accept, -1, "text/html") || g_strstr_len (accept, -1, "application/xhtml+xml")) {
      if (!referer)
        return "main_frame";
      return "sub_frame";
    }
    if (g_strstr_len (accept, -1, "text/css"))
      return "stylesheet";
    if (g_strstr_len (accept, -1, "image/"))
      return "image";
    if (g_strstr_len (accept, -1, "font/") || g_strstr_len (accept, -1, "application/font"))
      return "font";
    if (g_strstr_len (accept, -1, "javascript"))
      return "script";
    if (g_strstr_len (accept, -1, "audio/") || g_strstr_len (accept, -1, "video/"))
      return "media";
  }

  if (uri) {
    g_autofree char *path = NULL;
    const char *query = strchr (uri, '?');
    path = g_strndup (uri, query ? (gsize)(query - uri) : strlen (uri));
    if (g_str_has_suffix (path, ".css"))
      return "stylesheet";
    if (g_str_has_suffix (path, ".js") || g_str_has_suffix (path, ".mjs"))
      return "script";
    if (g_str_has_suffix (path, ".png") || g_str_has_suffix (path, ".jpg") ||
        g_str_has_suffix (path, ".jpeg") || g_str_has_suffix (path, ".gif") ||
        g_str_has_suffix (path, ".webp") || g_str_has_suffix (path, ".svg") ||
        g_str_has_suffix (path, ".ico"))
      return "image";
    if (g_str_has_suffix (path, ".woff") || g_str_has_suffix (path, ".woff2") ||
        g_str_has_suffix (path, ".ttf") || g_str_has_suffix (path, ".otf"))
      return "font";
    if (g_str_has_suffix (path, ".mp4") || g_str_has_suffix (path, ".webm") ||
        g_str_has_suffix (path, ".mp3") || g_str_has_suffix (path, ".ogg"))
      return "media";
    if (g_str_has_suffix (path, ".html") || g_str_has_suffix (path, ".htm"))
      return document_loaded ? "sub_frame" : "main_frame";
  }

  return "other";
}

static gboolean
web_page_send_request (WebKitWebPage        *web_page,
                       WebKitURIRequest     *request,
                       WebKitURIResponse    *redirected_response,
                       EphyWebProcessExtension *extension)
{
  const char *uri;
  const char *method;
  const char *type;
  const char *document_uri;
  g_autoptr (JsonBuilder) builder = json_builder_new ();
  g_autoptr (JsonNode) root = NULL;
  g_autofree char *details_json = NULL;
  g_autofree char *args_json = NULL;
  g_autofree char *request_id = NULL;
  WebKitUserMessage *message;
  char verdict[4096];
  gboolean cancelled = FALSE;
  char *redirect_url = NULL;

  if (PAGE_IS_EXTENSION (web_page) || !extension)
    return FALSE;

  uri = webkit_uri_request_get_uri (request);
  if (!uri || !*uri)
    return FALSE;

  if (g_str_has_prefix (uri, "data:") || g_str_has_prefix (uri, "blob:") ||
      g_str_has_prefix (uri, "about:") || g_str_has_prefix (uri, "javascript:"))
    return FALSE;

  if (web_request_depth >= 8)
    return FALSE;

  if (!ensure_web_request_connection ())
    return FALSE;

  method = webkit_uri_request_get_http_method (request);
  type = guess_request_type (web_page, request);
  document_uri = webkit_web_page_get_uri (web_page);

  request_id = g_strdup_printf ("%llu", (unsigned long long)++next_web_request_id);

  json_builder_begin_object (builder);
  json_builder_set_member_name (builder, "url");
  json_builder_add_string_value (builder, uri);
  json_builder_set_member_name (builder, "method");
  json_builder_add_string_value (builder, method ? method : "GET");
  json_builder_set_member_name (builder, "type");
  json_builder_add_string_value (builder, type);
  json_builder_set_member_name (builder, "requestId");
  json_builder_add_string_value (builder, request_id);
  json_builder_set_member_name (builder, "frameId");
  json_builder_add_int_value (builder, g_strcmp0 (type, "sub_frame") == 0 ? 1 : 0);
  json_builder_set_member_name (builder, "parentFrameId");
  json_builder_add_int_value (builder, g_strcmp0 (type, "sub_frame") == 0 ? 0 : -1);
  json_builder_set_member_name (builder, "timeStamp");
  json_builder_add_double_value (builder, (double)g_get_real_time () / 1000.0);
  if (document_uri && *document_uri) {
    json_builder_set_member_name (builder, "documentUrl");
    json_builder_add_string_value (builder, document_uri);
    json_builder_set_member_name (builder, "originUrl");
    json_builder_add_string_value (builder, document_uri);
  }
  json_builder_end_object (builder);
  root = json_builder_get_root (builder);
  details_json = json_to_string (root, FALSE);
  args_json = g_strdup_printf ("[%s,\"%s\"]", details_json, web_request_token);

  message = webkit_user_message_new ("WebExtensions.webRequest._beforeRequest",
                                     g_variant_new ("(sts)", "", (guint64)0, args_json));

  web_request_depth++;
  webkit_web_page_send_message_to_view (web_page, message, extension->cancellable,
                                        NULL, NULL);

  if (read_line_with_timeout (web_request_connection, 3000, verdict, sizeof (verdict))) {
    if (g_strcmp0 (verdict, "CANCEL") == 0) {
      cancelled = TRUE;
    } else if (g_str_has_prefix (verdict, "REDIRECT ")) {
      redirect_url = g_strdup (verdict + strlen ("REDIRECT "));
    }
  } else {
    g_debug ("WebRequest: no verdict from UI process");
    reset_web_request_connection ();
  }
  web_request_depth--;

  if (cancelled) {
    g_free (redirect_url);
    return TRUE;
  }
  if (redirect_url) {
    webkit_uri_request_set_uri (request, redirect_url);
    g_free (redirect_url);
  }

  return FALSE;
}

static void
on_web_request_document_loaded (WebKitWebPage *web_page,
                                gpointer       user_data)
{
  g_object_set_data (G_OBJECT (web_page), "ephy-webrequest-document-loaded", GINT_TO_POINTER (1));
}

/* ================ WebExtension API ================ */

static void
ephy_web_extension_page_user_message_received_cb (WebKitWebPage     *page,
                                                  WebKitUserMessage *message)
{
  const char *name = webkit_user_message_get_name (message);
  G_GNUC_BEGIN_IGNORE_DEPRECATIONS
  WebKitFrame *frame = webkit_web_page_get_main_frame (page);
  G_GNUC_END_IGNORE_DEPRECATIONS
  g_autoptr (JSCValue) value = NULL;

  if (!PAGE_IS_EXTENSION (page)) {
    g_warning ("Got user message for non-extension page");
    return;
  }

  if (strcmp (name, "executeScript") == 0) {
    GVariant *parameters;
    const char *guid;
    const char *path;
    const char *code;
    g_autofree char *uri = NULL;
    /* FIXME: This should run in content-script world of the target tab. */
    JSCContext *context = webkit_frame_get_js_context (frame);

    parameters = webkit_user_message_get_parameters (message);
    if (!parameters)
      return;

    g_variant_get (parameters, "(&s&s&s)", &guid, &path, &code);
    uri = g_strdup_printf ("ephy-webextension://%s/%s", guid, path);
    value = jsc_context_evaluate_with_source_uri (context, code, -1, uri, 1);
    g_clear_object (&value);
  } else if (strcmp (name, "sendMessage") == 0) {
    GVariant *parameters;
    const char *script;
    g_autofree char *uri = NULL;
    JSCContext *context = webkit_frame_get_js_context (frame);

    parameters = webkit_user_message_get_parameters (message);
    if (!parameters)
      return;

    g_variant_get (parameters, "(&s)", &script);
    value = jsc_context_evaluate (context, script, -1);
    g_clear_object (&value);
  }
}

static void
ephy_web_process_extension_page_created_cb (EphyWebProcessExtension *extension,
                                            WebKitWebPage           *web_page)
{
  g_autoptr (JSCContext) js_context = NULL;

  if (PAGE_IS_EXTENSION (web_page)) {
    /* Enforce the creation of the script world global context in the main frame */
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
      js_context = webkit_frame_get_js_context_for_script_world (webkit_web_page_get_main_frame (web_page), webkit_script_world_get_default ());
    (void)js_context;
    G_GNUC_END_IGNORE_DEPRECATIONS

    g_signal_connect_swapped (web_page,
                              "user-message-received",
                              G_CALLBACK (ephy_web_extension_page_user_message_received_cb),
                              NULL);
  } else {
    WebKitWebFormManager *form_manager;

    g_signal_connect (web_page, "context-menu",
                      G_CALLBACK (web_page_context_menu),
                      extension);

    form_manager = webkit_web_page_get_form_manager (web_page, extension->script_world);
    g_signal_connect_object (form_manager, "will-send-submit-event",
                             G_CALLBACK (web_page_will_submit_form),
                             web_page, G_CONNECT_SWAPPED);
    g_signal_connect_object (form_manager, "will-submit-form",
                             G_CALLBACK (web_page_will_submit_form),
                             web_page, G_CONNECT_SWAPPED);
    g_signal_connect_object (form_manager, "form-controls-associated",
                             G_CALLBACK (web_page_form_controls_associated),
                             web_page, G_CONNECT_SWAPPED);
    g_signal_connect (web_page, "user-message-received",
                      G_CALLBACK (web_page_received_message),
                      extension);
    g_signal_connect (web_page, "document-loaded",
                      G_CALLBACK (on_document_loaded_cb),
                      extension);
    g_signal_connect (web_page, "document-loaded",
                      G_CALLBACK (on_web_request_document_loaded),
                      NULL);
    g_signal_connect (web_page, "send-request",
                      G_CALLBACK (web_page_send_request),
                      extension);
  }
}

static void
drop_frame_weak_ref (gpointer key,
                     gpointer value,
                     gpointer extension)
{
  g_object_weak_unref (G_OBJECT (value), (GWeakNotify)frame_destroyed_notify, extension);
}

static void
ephy_web_process_extension_dispose (GObject *object)
{
  EphyWebProcessExtension *extension = EPHY_WEB_PROCESS_EXTENSION (object);

  if (extension->cancellable) {
    g_cancellable_cancel (extension->cancellable);
    g_clear_object (&extension->cancellable);
  }

  g_clear_object (&extension->overview_model);
  g_clear_object (&extension->permissions_manager);

  g_clear_object (&extension->script_world);
  g_clear_object (&extension->extension);

  if (extension->frames_map) {
    g_hash_table_foreach (extension->frames_map, drop_frame_weak_ref, extension);
    g_clear_pointer (&extension->frames_map, g_hash_table_unref);
  }

  g_clear_pointer (&extension->web_extensions, g_hash_table_destroy);

  G_OBJECT_CLASS (ephy_web_process_extension_parent_class)->dispose (object);
}

static void
ephy_web_process_extension_class_init (EphyWebProcessExtensionClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = ephy_web_process_extension_dispose;
}

static void
ephy_web_process_extension_init (EphyWebProcessExtension *extension)
{
  extension->cancellable = g_cancellable_new ();
  extension->overview_model = ephy_web_overview_model_new ();
}

static gpointer
ephy_web_process_extension_create_instance (gpointer data)
{
  return g_object_new (EPHY_TYPE_WEB_PROCESS_EXTENSION, NULL);
}

EphyWebProcessExtension *
ephy_web_process_extension_get (void)
{
  static GOnce once_init = G_ONCE_INIT;
  return EPHY_WEB_PROCESS_EXTENSION (g_once (&once_init, ephy_web_process_extension_create_instance, NULL));
}

static void
js_log (const char *message)
{
  LOG ("%s", message);
}

static char *
js_gettext (const char *message)
{
  return g_strdup (g_dgettext (GETTEXT_PACKAGE, message));
}

static void
js_auto_fill (JSCValue   *js_element,
              const char *value)
{
  webkit_web_form_manager_input_element_auto_fill (js_element, value);
}

typedef struct {
  EphyWebProcessExtension *extension;
  guint64 promise_id;
  guint64 frame_id;
} PasswordManagerQueryData;

static void
web_view_query_usernames_ready_cb (WebKitWebPage            *web_page,
                                   GAsyncResult             *result,
                                   PasswordManagerQueryData *data)
{
  WebKitUserMessage *reply;
  GVariant *parameters;
  const char **usernames;
  g_autoptr (JSCValue) password_manager = NULL;
  g_autoptr (GError) error = NULL;

  reply = webkit_web_page_send_message_to_view_finish (web_page, result, &error);
  if (error) {
    if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
      g_warning ("Error getting usernames from WebView: %s", error->message);
    g_free (data);
    return;
  }

  parameters = webkit_user_message_get_parameters (reply);
  if (!parameters) {
    g_free (data);
    return;
  }

  usernames = g_variant_get_strv (parameters, NULL);
  password_manager = get_password_manager (data->extension, data->frame_id);
  if (password_manager) {
    g_autoptr (JSCValue) ret = NULL;

    ret = jsc_value_object_invoke_method (password_manager, "onQueryUsernamesResponse",
                                          G_TYPE_STRV, usernames,
                                          G_TYPE_UINT64, data->promise_id,
                                          G_TYPE_NONE);
    (void)ret;
  }

  g_free (usernames);
  g_free (data);
}

static void
js_query_usernames (const char              *origin,
                    guint64                  promise_id,
                    guint64                  page_id,
                    guint64                  frame_id,
                    EphyWebProcessExtension *extension)
{
  WebKitWebPage *web_page;
  WebKitUserMessage *message;
  PasswordManagerQueryData *data;

  if (!origin)
    return;

  web_page = webkit_web_process_extension_get_page (extension->extension, page_id);
  if (!web_page)
    return;

  data = g_new0 (PasswordManagerQueryData, 1);
  data->extension = extension;
  data->promise_id = promise_id;
  data->frame_id = frame_id;
  message = webkit_user_message_new ("PasswordManager.QueryUsernames",
                                     g_variant_new_string (origin));
  webkit_web_page_send_message_to_view (web_page, message,
                                        extension->cancellable,
                                        (GAsyncReadyCallback)web_view_query_usernames_ready_cb,
                                        data);
}

static void
web_view_query_password_ready_cb (WebKitWebPage            *web_page,
                                  GAsyncResult             *result,
                                  PasswordManagerQueryData *data)
{
  WebKitUserMessage *reply;
  GVariant *parameters;
  const char *username;
  const char *password;
  g_autoptr (JSCValue) password_manager = NULL;
  g_autoptr (GError) error = NULL;

  reply = webkit_web_page_send_message_to_view_finish (web_page, result, &error);
  if (error) {
    if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
      g_warning ("Error getting password from WebView: %s", error->message);
    g_free (data);
    return;
  }

  parameters = webkit_user_message_get_parameters (reply);
  if (!parameters) {
    g_free (data);
    return;
  }

  g_variant_get (parameters, "(m&sm&s)", &username, &password);
  password_manager = get_password_manager (data->extension, data->frame_id);
  if (password_manager) {
    g_autoptr (JSCValue) ret = NULL;

    ret = jsc_value_object_invoke_method (password_manager, "onQueryResponse",
                                          G_TYPE_STRING, username,
                                          G_TYPE_STRING, password,
                                          G_TYPE_UINT64, data->promise_id,
                                          G_TYPE_NONE);
    (void)ret;
  }

  g_free (data);
}

static void
js_query_password (const char              *origin,
                   const char              *target_origin,
                   const char              *username,
                   const char              *username_field,
                   const char              *password_field,
                   guint64                  promise_id,
                   guint64                  page_id,
                   guint64                  frame_id,
                   EphyWebProcessExtension *extension)
{
  WebKitWebPage *web_page;
  WebKitUserMessage *message;
  PasswordManagerQueryData *data;

  if (!origin || !target_origin)
    return;

  web_page = webkit_web_process_extension_get_page (extension->extension, page_id);
  if (!web_page)
    return;

  data = g_new0 (PasswordManagerQueryData, 1);
  data->extension = extension;
  data->promise_id = promise_id;
  data->frame_id = frame_id;
  message = webkit_user_message_new ("PasswordManager.QueryPassword",
                                     g_variant_new ("(ssmsmsms)", origin, target_origin, username, username_field, password_field));
  webkit_web_page_send_message_to_view (web_page, message,
                                        extension->cancellable,
                                        (GAsyncReadyCallback)web_view_query_password_ready_cb,
                                        data);
}

static gboolean
js_is_web_application (void)
{
  return ephy_profile_dir_is_web_application ();
}

static gboolean
js_is_edited (JSCValue *js_element)
{
  return webkit_web_form_manager_input_element_is_user_edited (js_element);
}

static gboolean
js_should_remember_passwords (EphyWebProcessExtension *extension)
{
  g_assert (EPHY_IS_WEB_PROCESS_EXTENSION (extension));

  return extension->should_remember_passwords;
}

static void
js_exception_handler (JSCContext   *context,
                      JSCException *exception)
{
  g_autoptr (JSCValue) js_console = NULL;
  g_autoptr (JSCValue) js_result = NULL;
  g_autofree char *report = NULL;

  js_console = jsc_context_get_value (context, "console");
  js_result = jsc_value_object_invoke_method (js_console, "error", JSC_TYPE_EXCEPTION, exception, G_TYPE_NONE);
  (void)js_result;
  report = jsc_exception_report (exception);
  g_warning ("%s", report);

  jsc_context_throw_exception (context, exception);
}

static JSCValue *
ephy_get_view_objects (gpointer user_data)
{
  EphyWebProcessExtension *extension = EPHY_WEB_PROCESS_EXTENSION (user_data);
  g_autoptr (GPtrArray) window_objects = g_ptr_array_new ();
  GHashTableIter iter;
  JSCContext *context;

  g_hash_table_iter_init (&iter, extension->view_contexts);
  while (g_hash_table_iter_next (&iter, NULL, (gpointer *)&context)) {
    if (context == extension->background_context)
      g_ptr_array_insert (window_objects, 0, jsc_context_get_global_object (context));
    else
      g_ptr_array_add (window_objects, jsc_context_get_global_object (context));
  }

  return jsc_value_new_array_from_garray (jsc_context_get_current (), window_objects);
}

static void
on_frame_destroyed (gpointer  user_data,
                    GObject  *object)
{
  EphyWebProcessExtension *extension = user_data;
  WebKitFrame *frame = WEBKIT_FRAME (object);
  int id = webkit_frame_get_id (frame);

  g_hash_table_remove (extension->view_contexts, &id);
}

static void
default_script_world_window_object_cleared_cb (WebKitScriptWorld       *world,
                                               WebKitWebPage           *page,
                                               WebKitFrame             *frame,
                                               EphyWebProcessExtension *extension)
{
  g_autoptr (JSCContext) js_context = NULL;
  g_autoptr (JSCValue) js_browser = NULL;
  g_autoptr (JSCValue) js_i18n = NULL;
  g_autoptr (JSCValue) js_extension = NULL;
  g_autoptr (JSCValue) js_function = NULL;
  g_autoptr (GBytes) bytes = NULL;
  g_autoptr (JSCValue) result = NULL;
  g_autoptr (GError) error = NULL;
  WebExtensionData *extension_data;
  const char *data;
  const char *guid;
  GUri *parsed_uri;
  gsize data_size;

  if (!PAGE_IS_EXTENSION (page))
    return;

  parsed_uri = g_uri_parse (webkit_web_page_get_uri (page), G_URI_FLAGS_NON_DNS, &error);
  if (!parsed_uri) {
    g_warning ("Failed to parse URI of web page: %s", error->message);
    return;
  }

  guid = g_uri_get_host (parsed_uri);
  extension_data = g_hash_table_lookup (extension->web_extensions, guid);
  if (!extension_data) {
    g_warning ("Failed to find extension by guid: %s", guid);
    return;
  }

  js_context = webkit_frame_get_js_context_for_script_world (frame, world);

  /* The first context made is assumed to be the background page. */
  if (!extension->background_context && extension_data->has_background_page)
    extension->background_context = js_context;

  if (!g_hash_table_contains (extension->view_contexts, GUINT_TO_POINTER (webkit_frame_get_id (frame)))) {
    g_hash_table_insert (extension->view_contexts, GUINT_TO_POINTER (webkit_frame_get_id (frame)), g_object_ref (js_context));
    g_object_weak_ref (G_OBJECT (frame), on_frame_destroyed, extension);
  }

  js_browser = jsc_context_get_value (js_context, "browser");
  g_assert (!jsc_value_is_object (js_browser));

  bytes = g_resources_lookup_data ("/org/gnome/epiphany-web-process-extension/js/webextensions-common.js", G_RESOURCE_LOOKUP_FLAGS_NONE, NULL);
  data = g_bytes_get_data (bytes, &data_size);
  result = jsc_context_evaluate_with_source_uri (js_context, data, data_size, "resource:///org/gnome/epiphany-web-process-extension/js/webextensions-common.js", 1);
  g_clear_pointer (&bytes, g_bytes_unref);
  g_clear_object (&result);

  ephy_webextension_install_common_apis (page,
                                         frame,
                                         js_context,
                                         guid,
                                         extension_data->translations,
                                         extension_data->manifest);

  js_browser = jsc_context_get_value (js_context, "browser");
  js_extension = jsc_value_object_get_property (js_browser, "extension");

  js_function = jsc_value_new_function (js_context,
                                        "ephy_get_view_objects",
                                        G_CALLBACK (ephy_get_view_objects),
                                        extension,
                                        NULL,
                                        JSC_TYPE_VALUE, 0);
  jsc_value_object_set_property (js_extension, "_ephy_get_view_objects", js_function);
  g_clear_object (&js_function);

  bytes = g_resources_lookup_data ("/org/gnome/epiphany-web-process-extension/js/webextensions.js", G_RESOURCE_LOOKUP_FLAGS_NONE, NULL);
  data = g_bytes_get_data (bytes, &data_size);
  result = jsc_context_evaluate_with_source_uri (js_context, data, data_size, "resource:///org/gnome/epiphany-web-process-extension/js/webextensions.js", 1);
  g_clear_object (&result);
}

static void
ephy_autofill_js_change_value (JSCValue   *js_input_element,
                               const char *value)
{
  webkit_web_form_manager_input_element_auto_fill (js_input_element, value);
}

static void
web_view_get_field_value_ready_cb (WebKitWebPage *web_page,
                                   GAsyncResult  *result,
                                   gpointer       user_data)
{
  WebKitUserMessage *reply = NULL;
  g_autoptr (JSCValue) cb = jsc_weak_value_get_value (user_data);
  g_autoptr (GVariant) parameters = NULL;
  g_autoptr (GError) error = NULL;
  g_autoptr (JSCValue) ret = NULL;
  const char *value;

  reply = webkit_web_page_send_message_to_view_finish (web_page, result, &error);
  if (error) {
    if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
      g_warning ("Error getting autofill field value from WebView: %s", error->message);
    return;
  }

  if (!cb)
    return;

  parameters = webkit_user_message_get_parameters (reply);
  if (!parameters)
    return;

  g_variant_get (parameters, "(&s)", &value);

  ret = jsc_value_function_call (cb, G_TYPE_STRING, value, G_TYPE_NONE);
  (void)ret;
}

static void
ephy_autofill_js_get_field_value (EphyAutofillField        field,
                                  guint64                  page_id,
                                  JSCValue                *cb,
                                  EphyWebProcessExtension *extension)
{
  WebKitWebPage *web_page;
  WebKitUserMessage *message;

  web_page = webkit_web_process_extension_get_page (extension->extension, page_id);
  if (!web_page)
    return;

  message = webkit_user_message_new ("EphyAutoFill.GetFieldValue",
                                     g_variant_new ("(i)", field));
  webkit_web_page_send_message_to_view (web_page, message,
                                        extension->cancellable,
                                        (GAsyncReadyCallback)web_view_get_field_value_ready_cb,
                                        jsc_weak_value_new (cb));
}

static void
private_script_world_window_object_cleared_cb (WebKitScriptWorld       *world,
                                               WebKitWebPage           *page,
                                               WebKitFrame             *frame,
                                               EphyWebProcessExtension *extension)
{
  g_autoptr (JSCContext) js_context = NULL;
  g_autoptr (GBytes) bytes = NULL;
  const char *data;
  gsize data_size;
  g_autoptr (JSCValue) js_ephy = NULL;
  g_autoptr (JSCValue) js_ephy_autofill = NULL;
  g_autoptr (JSCValue) js_function = NULL;
  g_autoptr (JSCValue) js_value = NULL;
  g_autoptr (JSCValue) result = NULL;
  guint64 frame_id;
  guint64 *frame_id_copy;

  if (PAGE_IS_EXTENSION (page))
    return;

  js_context = webkit_frame_get_js_context_for_script_world (frame, world);
  jsc_context_push_exception_handler (js_context, (JSCExceptionHandler)js_exception_handler, NULL, NULL);

  frame_id = webkit_frame_get_id (frame);
  if (extension->frames_map && !g_hash_table_contains (extension->frames_map, &frame_id)) {
    frame_id_copy = g_new (guint64, 1);
    *frame_id_copy = frame_id;
    g_hash_table_insert (extension->frames_map, g_steal_pointer (&frame_id_copy), frame);
    g_object_weak_ref (G_OBJECT (frame), (GWeakNotify)frame_destroyed_notify, extension);
  }

  result = jsc_context_get_value (js_context, "Ephy");
  g_assert (jsc_value_is_undefined (result));
  g_clear_object (&result);

  bytes = g_resources_lookup_data ("/org/gnome/epiphany-web-process-extension/js/ephy_autofill.js", G_RESOURCE_LOOKUP_FLAGS_NONE, NULL);
  data = g_bytes_get_data (bytes, &data_size);
  result = jsc_context_evaluate_with_source_uri (js_context, data, data_size, "resource:///org/gnome/epiphany-web-process-extension/js/ephy_autofill.js", 1);
  g_clear_pointer (&bytes, g_bytes_unref);
  g_clear_object (&result);
  js_ephy_autofill = jsc_context_get_value (js_context, "EphyAutofill");

  bytes = g_resources_lookup_data ("/org/gnome/epiphany-web-process-extension/js/ephy.js", G_RESOURCE_LOOKUP_FLAGS_NONE, NULL);
  data = g_bytes_get_data (bytes, &data_size);
  result = jsc_context_evaluate_with_source_uri (js_context, data, data_size, "resource:///org/gnome/epiphany-web-process-extension/js/ephy.js", 1);
  g_clear_pointer (&bytes, g_bytes_unref);
  g_clear_object (&result);
  js_ephy = jsc_context_get_value (js_context, "Ephy");

  js_value = jsc_value_new_number (js_context,
                                   (double)webkit_web_page_get_id (page));
  jsc_value_object_set_property (js_ephy, "pageId", js_value);
  jsc_value_object_set_property (js_ephy_autofill, "pageId", js_value);
  g_clear_object (&js_value);

  js_value = jsc_value_new_number (js_context, (double)frame_id);
  jsc_value_object_set_property (js_ephy, "frameId", js_value);
  jsc_value_object_set_property (js_ephy_autofill, "frameId", js_value);
  g_clear_object (&js_value);

  js_function = jsc_value_new_function (js_context,
                                        "log",
                                        G_CALLBACK (js_log), NULL, NULL,
                                        G_TYPE_NONE, 1,
                                        G_TYPE_STRING);
  jsc_value_object_set_property (js_ephy, "log", js_function);
  jsc_value_object_set_property (js_ephy_autofill, "log", js_function);
  g_clear_object (&js_function);

  js_function = jsc_value_new_function (js_context,
                                        "gettext",
                                        G_CALLBACK (js_gettext), NULL, NULL,
                                        G_TYPE_STRING, 1,
                                        G_TYPE_STRING);
  jsc_value_object_set_property (js_ephy, "_", js_function);
  g_clear_object (&js_function);

  if (g_strcmp0 (webkit_web_page_get_uri (page), "ephy-about:overview") == 0) {
    g_autoptr (JSCValue) js_overview = NULL;
    g_autoptr (JSCValue) js_overview_ctor = NULL;
    g_autoptr (JSCValue) jsc_overview_model = NULL;

    bytes = g_resources_lookup_data ("/org/gnome/epiphany-web-process-extension/js/overview.js", G_RESOURCE_LOOKUP_FLAGS_NONE, NULL);
    data = g_bytes_get_data (bytes, &data_size);
    result = jsc_context_evaluate_with_source_uri (js_context, data, data_size, "resource:///org/gnome/epiphany-web-process-extension/js/overview.js", 1);
    g_clear_pointer (&bytes, g_bytes_unref);
    g_clear_object (&result);

    jsc_overview_model = ephy_web_overview_model_export_to_js_context (extension->overview_model,
                                                                       js_context);

    js_overview_ctor = jsc_value_object_get_property (js_ephy, "Overview");
    js_overview = jsc_value_constructor_call (js_overview_ctor,
                                              JSC_TYPE_VALUE, jsc_overview_model,
                                              G_TYPE_NONE);
    jsc_value_object_set_property (js_ephy, "overview", js_overview);
  }

  ephy_permissions_manager_export_to_js_context (extension->permissions_manager,
                                                 js_context,
                                                 js_ephy);

  if (extension->should_remember_passwords) {
    g_autoptr (JSCValue) js_password_manager_ctor = jsc_value_object_get_property (js_ephy, "PasswordManager");
    g_autoptr (JSCValue) js_password_manager = jsc_value_constructor_call (js_password_manager_ctor,
                                                                           G_TYPE_UINT64, webkit_web_page_get_id (page),
                                                                           G_TYPE_UINT64, webkit_frame_get_id (frame),
                                                                           G_TYPE_NONE);
    g_autoptr (JSCValue) js_serializer = NULL;
    g_autoptr (JSCValue) js_observe_result = NULL;

    jsc_value_object_set_property (js_ephy, "passwordManager", js_password_manager);

    js_function = jsc_value_new_function (js_context,
                                          "autoFill",
                                          G_CALLBACK (js_auto_fill), NULL, NULL,
                                          G_TYPE_NONE, 2,
                                          JSC_TYPE_VALUE, G_TYPE_STRING);
    jsc_value_object_set_property (js_ephy, "autoFill", js_function);
    g_clear_object (&js_function);

    js_function = jsc_value_new_function (js_context,
                                          "queryUsernames",
                                          G_CALLBACK (js_query_usernames),
                                          extension, NULL,
                                          G_TYPE_NONE, 4,
                                          G_TYPE_STRING, G_TYPE_UINT64,
                                          G_TYPE_UINT64, G_TYPE_UINT64);
    jsc_value_object_set_property (js_ephy, "queryUsernames", js_function);
    g_clear_object (&js_function);

    js_function = jsc_value_new_function (js_context,
                                          "queryPassword",
                                          G_CALLBACK (js_query_password),
                                          extension, NULL,
                                          G_TYPE_NONE, 8,
                                          G_TYPE_STRING, G_TYPE_STRING,
                                          G_TYPE_STRING, G_TYPE_STRING,
                                          G_TYPE_STRING, G_TYPE_UINT64,
                                          G_TYPE_UINT64, G_TYPE_UINT64);
    jsc_value_object_set_property (js_ephy, "queryPassword", js_function);
    g_clear_object (&js_function);

    js_serializer = jsc_value_new_function (js_context,
                                            "passwordFormMessageSerializer",
                                            G_CALLBACK (password_form_message_serializer), NULL, NULL,
                                            G_TYPE_STRING, 2,
                                            G_TYPE_UINT64, G_TYPE_BOOLEAN);
    js_observe_result = jsc_value_object_invoke_method (js_ephy,
                                                        "observePasswordFields",
                                                        G_TYPE_UINT64, webkit_web_page_get_id (page),
                                                        G_TYPE_UINT64, webkit_frame_get_id (frame),
                                                        JSC_TYPE_VALUE, js_serializer,
                                                        G_TYPE_NONE);
    (void)js_observe_result;
  }

  js_function = jsc_value_new_function (js_context,
                                        "isWebApplication",
                                        G_CALLBACK (js_is_web_application), NULL, NULL,
                                        G_TYPE_BOOLEAN, 0);
  jsc_value_object_set_property (js_ephy, "isWebApplication", js_function);
  g_clear_object (&js_function);

  js_function = jsc_value_new_function (js_context,
                                        "isEdited",
                                        G_CALLBACK (js_is_edited), NULL, NULL,
                                        G_TYPE_BOOLEAN, 1,
                                        JSC_TYPE_VALUE);
  jsc_value_object_set_property (js_ephy, "isEdited", js_function);
  g_clear_object (&js_function);

  js_function = jsc_value_new_function (js_context,
                                        "shouldRememberPasswords",
                                        G_CALLBACK (js_should_remember_passwords),
                                        g_object_ref (extension), g_object_unref,
                                        G_TYPE_BOOLEAN, 0);
  jsc_value_object_set_property (js_ephy, "shouldRememberPasswords", js_function);
  g_clear_object (&js_function);

  js_function = jsc_value_new_function (js_context,
                                        "getFieldValue",
                                        G_CALLBACK (ephy_autofill_js_get_field_value),
                                        extension,
                                        NULL,
                                        G_TYPE_NONE,
                                        3,
                                        G_TYPE_INT,
                                        G_TYPE_UINT64,
                                        JSC_TYPE_VALUE);
  jsc_value_object_set_property (js_ephy_autofill,
                                 "getFieldValue",
                                 js_function);
  g_clear_object (&js_function);

  js_function = jsc_value_new_function (js_context,
                                        "changeValue",
                                        G_CALLBACK (ephy_autofill_js_change_value),
                                        NULL,
                                        NULL,
                                        G_TYPE_NONE,
                                        2,
                                        JSC_TYPE_VALUE,
                                        G_TYPE_STRING);
  jsc_value_object_set_property (js_ephy_autofill, "changeValue", js_function);
  g_clear_object (&js_function);
}

void
ephy_web_process_extension_initialize (EphyWebProcessExtension   *extension,
                                       WebKitWebProcessExtension *wk_extension,
                                       const char                *guid,
                                       gboolean                   should_remember_passwords,
                                       GVariant                  *web_extensions)

{
  g_assert (EPHY_IS_WEB_PROCESS_EXTENSION (extension));

  if (extension->initialized)
    return;

  extension->initialized = TRUE;

  g_assert (guid && *guid);

  extension->frames_map = g_hash_table_new_full (g_int64_hash, g_int64_equal,
                                                 g_free, NULL);
  extension->view_contexts = g_hash_table_new_full (NULL, NULL, NULL, g_object_unref);
  extension->web_extensions = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
                                                     (GDestroyNotify)web_extension_data_free);

  /* Default script world, used by WebExtensions. */
  g_signal_connect (webkit_script_world_get_default (),
                    "window-object-cleared",
                    G_CALLBACK (default_script_world_window_object_cleared_cb),
                    extension);

  /* Private script world, used by Epiphany on normal web pages. */
  extension->script_world = webkit_script_world_new_with_name (guid);

  g_signal_connect (extension->script_world,
                    "window-object-cleared",
                    G_CALLBACK (private_script_world_window_object_cleared_cb),
                    extension);

  extension->extension = g_object_ref (wk_extension);

  extension->should_remember_passwords = should_remember_passwords;

  extension->permissions_manager = ephy_permissions_manager_new ();

  g_signal_connect_swapped (extension->extension, "user-message-received",
                            G_CALLBACK (ephy_web_process_extension_user_message_received_cb),
                            extension);
  g_signal_connect_swapped (extension->extension, "page-created",
                            G_CALLBACK (ephy_web_process_extension_page_created_cb),
                            extension);

  for (guint i = 0; i < g_variant_n_children (web_extensions); i++) {
    g_autoptr (GVariant) child = g_variant_get_child_value (web_extensions, i);
    g_autoptr (GVariant) variant = NULL;
    g_autoptr (GVariantDict) dict = NULL;
    char *extension_guid;

    g_variant_get (child, "{sv}", &extension_guid, &variant);
    dict = g_variant_dict_new (variant);
    g_hash_table_replace (extension->web_extensions, extension_guid,
                          create_web_extension_data (extension_guid, dict));
  }
}
