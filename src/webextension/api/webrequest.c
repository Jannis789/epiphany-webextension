/* -*- Mode: C; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* Copyright © 2026 Jan-Michael Brummer <jan.brummer@tabos.org> */

#include "config.h"

#include "webrequest.h"

#include "ephy-embed-utils.h"
#include "ephy-json-utils.h"
#include "ephy-web-extension-manager.h"
#include "ephy-web-view.h"

typedef struct {
  WebKitUserMessage *message;
  guint pending;
  gboolean cancel;
  char *redirect_url;
} PageRequestQuery;

static void
page_request_query_free (PageRequestQuery *query)
{
  g_clear_object (&query->message);
  g_clear_pointer (&query->redirect_url, g_free);
  g_free (query);
}

static void
send_before_request_reply (WebKitUserMessage *message,
                           gboolean           cancel,
                           const char        *redirect_url)
{
  g_autofree char *result = NULL;
  WebKitUserMessage *reply;

  if (cancel)
    result = g_strdup ("{\"cancel\":true}");
  else if (redirect_url && *redirect_url) {
    g_autofree char *escaped = g_strescape (redirect_url, NULL);
    result = g_strdup_printf ("{\"redirectUrl\":\"%s\"}", escaped);
  } else
    result = g_strdup ("");

  reply = webkit_user_message_new ("", g_variant_new_string (result));
  webkit_user_message_send_reply (message, reply);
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
    send_before_request_reply (query->message, query->cancel, query->redirect_url);
    page_request_query_free (query);
  }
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

  details = ephy_json_array_get_object (args, 0);
  if (!details) {
    send_before_request_reply (message, FALSE, NULL);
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

  query = g_new0 (PageRequestQuery, 1);
  query->message = g_object_ref (message);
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
    send_before_request_reply (message, FALSE, NULL);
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
