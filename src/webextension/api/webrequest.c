/* -*- Mode: C; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* Copyright © 2026 Jan-Michael Brummer <jan.brummer@tabos.org> */

#include "config.h"

#include "webrequest.h"

#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <unistd.h>

#include "ephy-embed-utils.h"
#include "ephy-json-utils.h"
#include "ephy-web-extension-manager.h"
#include "ephy-web-view.h"

/* Web processes wait for the blocking verdict over this private Unix
 * socket instead of pumping their own main loop while inside WebCore's
 * send-request signal (see ephy-web-process-extension.c). Each web
 * process receives a token on connect; the request message carries the
 * token so the reply can be written back to the right connection. */
static GSocketListener *webrequest_listener;
static char *webrequest_socket_path;
static GHashTable *webrequest_clients;
static guint next_client_token_id;

typedef struct {
  WebKitUserMessage *message;
  char *client_token;
  guint pending;
  gboolean cancel;
  char *redirect_url;
} PageRequestQuery;

static void
page_request_query_free (PageRequestQuery *query)
{
  g_clear_object (&query->message);
  g_clear_pointer (&query->client_token, g_free);
  g_clear_pointer (&query->redirect_url, g_free);
  g_free (query);
}

static void
on_webrequest_client_connected (GObject      *source_object,
                                GAsyncResult *result,
                                gpointer      user_data)
{
  GSocketListener *listener = G_SOCKET_LISTENER (source_object);
  g_autoptr (GError) error = NULL;
  GSocketConnection *connection;
  g_autofree char *token = NULL;
  g_autofree char *line = NULL;
  GOutputStream *output;
  gsize written;

  connection = g_socket_listener_accept_finish (listener, result, NULL, &error);
  if (connection) {
    token = g_strdup_printf ("%u-%u", (guint)getpid (), ++next_client_token_id);
    line = g_strdup_printf ("TOKEN %s\n", token);
    output = g_io_stream_get_output_stream (G_IO_STREAM (connection));

    if (g_output_stream_write_all (output, line, strlen (line), &written, NULL, &error)) {
      g_hash_table_replace (webrequest_clients, g_strdup (token), connection);
    } else {
      g_debug ("WebRequest: failed to greet client: %s", error ? error->message : "unknown error");
      g_object_unref (connection);
    }
  } else if (error && !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
    g_debug ("WebRequest: accept failed: %s", error->message);
  }

  if (listener == webrequest_listener)
    g_socket_listener_accept_async (listener, NULL, on_webrequest_client_connected, NULL);
}

void
ephy_web_extension_api_webrequest_init (void)
{
  g_autofree char *path = NULL;
  g_autoptr (GSocketAddress) address = NULL;
  g_autoptr (GError) error = NULL;

  if (webrequest_listener)
    return;

  /* The WebKit sandbox hides XDG_RUNTIME_DIR, but bind-mounts the
   * user cache dir read-write, so both sides can reach this socket.
   * The path must be unique per UI process: multiple Epiphany
   * instances (e.g. the browser plus an incognito window) share the
   * same cache dir, and child processes inherit our environment, so
   * a fixed name would let one instance steal another's listener. */
  path = g_strdup_printf ("%s/epiphany-webrequest-%d.sock",
                          g_get_user_cache_dir (), (int)getpid ());
  g_unlink (path);

  webrequest_listener = g_socket_listener_new ();
  address = g_unix_socket_address_new (path);
  if (!g_socket_listener_add_address (webrequest_listener, address,
                                      G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT,
                                      NULL, NULL, &error)) {
    g_warning ("WebRequest: cannot listen on %s: %s", path, error->message);
    g_clear_object (&webrequest_listener);
    return;
  }

  webrequest_socket_path = g_steal_pointer (&path);
  g_setenv ("EPHY_WEBREQUEST_SOCKET", webrequest_socket_path, TRUE);
  webrequest_clients = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_object_unref);
  g_socket_listener_accept_async (webrequest_listener, NULL, on_webrequest_client_connected, NULL);
}

void
ephy_web_extension_api_webrequest_shutdown (void)
{
  if (webrequest_listener) {
    g_socket_listener_close (webrequest_listener);
    g_clear_object (&webrequest_listener);
  }

  g_clear_pointer (&webrequest_clients, g_hash_table_destroy);

  if (webrequest_socket_path) {
    g_unlink (webrequest_socket_path);
    g_clear_pointer (&webrequest_socket_path, g_free);
  }
}

static void
send_before_request_reply (PageRequestQuery *query,
                           gboolean          cancel,
                           const char         *redirect_url)
{
  g_autofree char *result = NULL;
  WebKitUserMessage *reply;

  /* Deliver the verdict to the blocked web process over its synchronous channel. */
  if (query->client_token && webrequest_clients) {
    GSocketConnection *connection = g_hash_table_lookup (webrequest_clients, query->client_token);

    if (connection) {
      g_autofree char *line = NULL;
      g_autoptr (GError) error = NULL;
      GOutputStream *output = g_io_stream_get_output_stream (G_IO_STREAM (connection));
      gsize written;

      if (cancel)
        line = g_strdup ("CANCEL\n");
      else if (redirect_url && *redirect_url)
        line = g_strdup_printf ("REDIRECT %s\n", redirect_url);
      else
        line = g_strdup ("ALLOW\n");

      if (!g_output_stream_write_all (output, line, strlen (line), &written, NULL, &error)) {
        g_debug ("WebRequest: failed to send verdict: %s", error ? error->message : "unknown error");
        g_hash_table_remove (webrequest_clients, query->client_token);
      }
    }
  }

  /* Also complete the WebKit user message so WebKit can release it. */
  if (cancel)
    result = g_strdup ("{\"cancel\":true}");
  else if (redirect_url && *redirect_url) {
    g_autofree char *escaped = g_strescape (redirect_url, NULL);
    result = g_strdup_printf ("{\"redirectUrl\":\"%s\"}", escaped);
  } else
    result = g_strdup ("");

  reply = webkit_user_message_new ("", g_variant_new_string (result));
  webkit_user_message_send_reply (query->message, reply);
}

static void
on_background_request_dispatch (GObject      *source,
                                GAsyncResult *result,
                                gpointer      user_data)
{
  PageRequestQuery *query = user_data;
  g_autoptr (GError) error = NULL;
  g_autoptr (JSCValue) value = NULL;

  value = webkit_web_view_evaluate_javascript_finish (WEBKIT_WEB_VIEW (source), result, &error);
  if (!error && value && jsc_value_is_string (value)) {
    g_autofree char *json = jsc_value_to_string (value);

    if (json && *json) {
      g_autoptr (JsonNode) node = json_from_string (json, NULL);

      if (node && JSON_NODE_HOLDS_OBJECT (node)) {
        JsonObject *object = json_node_get_object (node);
        if (ephy_json_object_get_boolean (object, "cancel", FALSE))
          query->cancel = TRUE;
        else {
          const char *redirect_url = ephy_json_object_get_string (object, "redirectUrl");
          if (redirect_url && *redirect_url && !query->redirect_url)
            query->redirect_url = g_strdup (redirect_url);
        }
      }
    }
  }

  if (g_atomic_int_dec_and_test ((gint *)&query->pending)) {
    send_before_request_reply (query, query->cancel, query->redirect_url);
    page_request_query_free (query);
  }
}

gboolean
ephy_web_extension_api_webrequest_handle_message (WebKitWebView     *web_view,
                                                  WebKitUserMessage *message)
{
  const char *name = webkit_user_message_get_name (message);
  const char *action;
  const char *extension_guid;
  const char *json_string;
  guint64 frame_id;
  GVariant *parameters;
  g_autoptr (GError) error = NULL;
  g_autoptr (JsonNode) json = NULL;
  JsonArray *json_args;

  if (!name || !g_str_has_prefix (name, "WebExtensions."))
    return FALSE;

  action = name + strlen ("WebExtensions.");
  if (strcmp (action, "webRequest._beforeRequest") != 0)
    return FALSE;

  parameters = webkit_user_message_get_parameters (message);
  g_assert (parameters && g_variant_is_of_type (parameters, G_VARIANT_TYPE ("(sts)")));
  g_variant_get (parameters, "(&st&s)", &extension_guid, &frame_id, &json_string);
  json = json_from_string (json_string, &error);
  if (!json || !JSON_NODE_HOLDS_ARRAY (json)) {
    WebKitUserMessage *reply = webkit_user_message_new ("error", g_variant_new_string ("Invalid function arguments"));
    webkit_user_message_send_reply (message, reply);
    return TRUE;
  }
  json_args = json_node_get_array (json);
  json_array_seal (json_args);

  return ephy_web_extension_api_webrequest_page_message (web_view, message, action, json_args);
}

gboolean
ephy_web_extension_api_webrequest_page_message (WebKitWebView     *web_view,
                                                WebKitUserMessage *message,
                                                const char        *action,
                                                JsonArray         *args)
{
  EphyWebExtensionManager *manager = ephy_web_extension_manager_get_default ();
  GPtrArray *extensions;
  JsonObject *details;
  PageRequestQuery *query;
  g_autoptr (JsonNode) updated = NULL;
  g_autofree char *details_json = NULL;
  g_autofree char *script = NULL;
  gint64 tab_id = -1;
  const char *tab_uri;

  if (g_strcmp0 (action, "webRequest._beforeRequest") != 0)
    return FALSE;

  ephy_web_extension_api_webrequest_init ();

  query = g_new0 (PageRequestQuery, 1);
  query->message = g_object_ref (message);

  if (json_array_get_length (args) > 1) {
    JsonNode *token_node = json_array_get_element (args, 1);
    if (token_node && JSON_NODE_HOLDS_VALUE (token_node) &&
        json_node_get_value_type (token_node) == G_TYPE_STRING)
      query->client_token = g_strdup (json_node_get_string (token_node));
  }

  details = ephy_json_array_get_object (args, 0);
  if (!details) {
    send_before_request_reply (query, FALSE, NULL);
    page_request_query_free (query);
    return TRUE;
  }

  if (EPHY_IS_WEB_VIEW (web_view))
    tab_id = (gint64)ephy_web_view_get_uid (EPHY_WEB_VIEW (web_view));
  tab_uri = webkit_web_view_get_uri (web_view);

  /* Add the tabId and documentUrl known only to the UI process. */
  json_object_set_int_member (details, "tabId", tab_id);
  if (tab_uri && *tab_uri && !ephy_json_object_get_string (details, "documentUrl"))
    json_object_set_string_member (details, "documentUrl", tab_uri);

  updated = json_node_copy (ephy_json_array_get_element (args, 0));
  details_json = json_to_string (updated, FALSE);
  script = g_strdup_printf ("(function(){try{var f=window.browser&&window.browser.webRequest&&window.browser.webRequest.onBeforeRequest;"
                            "if(!f||typeof f._dispatchBlocking!=='function')return '';"
                            "return f._dispatchBlocking(%s);}catch(e){console.error(e);return '';}})()",
                            details_json);

  query->pending = 0;

  extensions = ephy_web_extension_manager_get_web_extensions (manager);
  for (guint i = 0; i < extensions->len; i++) {
    EphyWebExtension *extension = g_ptr_array_index (extensions, i);
    WebKitWebView *background_view;

    if (!ephy_web_extension_manager_is_active (manager, extension))
      continue;
    if (!ephy_web_extension_has_permission (extension, "webRequest"))
      continue;
    background_view = ephy_web_extension_manager_get_background_web_view (manager, extension);
    if (!background_view)
      continue;

    query->pending++;
    webkit_web_view_evaluate_javascript (background_view,
                                         script, -1,
                                         NULL, NULL, NULL,
                                         on_background_request_dispatch,
                                         query);
  }

  if (query->pending == 0) {
    send_before_request_reply (query, FALSE, NULL);
    page_request_query_free (query);
  }

  return TRUE;
}

void
ephy_web_extension_api_webrequest_handler (EphyWebExtensionSender *sender,
                                           const char             *method_name,
                                           JsonArray              *args,
                                           GTask                  *task)
{
  if (g_strcmp0 (method_name, "handlerBehaviorChanged") == 0) {
    /* Filters are matched on every request, no cache invalidation needed. */
    g_task_return_pointer (task, NULL, NULL);
    return;
  }

  g_warning ("%s(): '%s' not implemented by Epiphany!", __FUNCTION__, method_name);
  g_task_return_new_error (task, WEB_EXTENSION_ERROR, WEB_EXTENSION_ERROR_NOT_IMPLEMENTED, "Not Implemented");
}
