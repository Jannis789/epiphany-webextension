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

#include "identity.h"

#include "api-utils.h"
#include "ephy-embed-prefs.h"
#include "ephy-embed-shell.h"
#include "ephy-shell.h"
#include "ephy-web-extension.h"
#include <stdarg.h>
#include <stdio.h>
#include <unistd.h>

static void
auth_debug_log (const char *format,
                ...) G_GNUC_PRINTF (1, 2);

static void
auth_debug_log (const char *format,
                ...)
{
  va_list args;
  g_autofree char *message = NULL;
  g_autofree char *timestamp = NULL;
  g_autoptr (GDateTime) now = NULL;
  FILE *file;

  va_start (args, format);
  message = g_strdup_vprintf (format, args);
  va_end (args);

  now = g_date_time_new_now_local ();
  timestamp = g_date_time_format (now, "%H:%M:%S.%f");

  file = fopen ("/tmp/ephy-auth-debug.log", "a");
  if (!file)
    return;
  fprintf (file, "%s [%d] %s\n", timestamp, (int)getpid (), message);
  fclose (file);
}

typedef struct {
  GTask *task;
  GtkWindow *window;
  GSList *popup_windows;
  char *redirect_prefix;
  gboolean interactive;
  gboolean finished;
  gint ref_count;
} IdentityAuthFlow;

static IdentityAuthFlow *
identity_auth_flow_ref (IdentityAuthFlow *flow)
{
  g_atomic_int_inc (&flow->ref_count);
  return flow;
}

static void
identity_auth_flow_unref (IdentityAuthFlow *flow)
{
  if (!g_atomic_int_dec_and_test (&flow->ref_count))
    return;

  g_clear_object (&flow->task);
  g_slist_free (flow->popup_windows);
  g_free (flow->redirect_prefix);
  g_free (flow);
}

static void
identity_auth_flow_attach (IdentityAuthFlow *flow,
                           GObject          *object)
{
  g_object_set_data_full (object, "ephy-identity-auth-flow",
                          identity_auth_flow_ref (flow),
                          (GDestroyNotify)identity_auth_flow_unref);
}

static void
identity_auth_flow_complete (IdentityAuthFlow *flow,
                             const char       *result_uri,
                             const char       *error_message)
{
  if (flow->finished)
    return;
  flow->finished = TRUE;

  if (error_message) {
    g_task_return_new_error (flow->task, WEB_EXTENSION_ERROR,
                             WEB_EXTENSION_ERROR_INVALID_ARGUMENT,
                             "%s", error_message);
  } else {
    JsonNode *node = json_node_new (JSON_NODE_VALUE);
    json_node_set_string (node, result_uri);
    g_task_return_pointer (flow->task, json_to_string (node, FALSE), g_free);
    json_node_free (node);
  }

  g_clear_object (&flow->task);

  auth_debug_log ("COMPLETE result=%s error=%s", result_uri ? result_uri : "(null)",
                  error_message ? error_message : "(null)");

  while (flow->popup_windows) {
    GtkWindow *popup = flow->popup_windows->data;
    flow->popup_windows = g_slist_remove (flow->popup_windows, popup);
    gtk_window_destroy (popup);
  }

  if (flow->window) {
    GtkWindow *window = g_steal_pointer (&flow->window);
    gtk_window_destroy (window);
  }
}

static void
on_auth_window_destroy (GtkWidget *widget,
                        gpointer   user_data)
{
  IdentityAuthFlow *flow = user_data;

  flow->window = NULL;
  identity_auth_flow_complete (flow, NULL, "The user did not approve access.");
}

static gboolean
on_auth_window_close_request (GtkWindow *window,
                              gpointer   user_data)
{
  IdentityAuthFlow *flow = user_data;

  auth_debug_log ("WINDOW CLOSE REQUEST flow=%p", flow);
  /* The window is already being closed; don't destroy it again. */
  flow->window = NULL;
  identity_auth_flow_complete (flow, NULL, "The user did not approve access.");
  return FALSE;
}

static gboolean
on_auth_view_decide_policy (WebKitWebView            *web_view,
                            WebKitPolicyDecision     *decision,
                            WebKitPolicyDecisionType  decision_type,
                            gpointer                  user_data)
{
  IdentityAuthFlow *flow = user_data;
  WebKitNavigationPolicyDecision *navigation_decision;
  WebKitNavigationAction *navigation_action;
  WebKitURIRequest *request;
  const char *uri;

  if (flow->finished)
    return FALSE;

  if (decision_type != WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION &&
      decision_type != WEBKIT_POLICY_DECISION_TYPE_NEW_WINDOW_ACTION)
    return FALSE;

  navigation_decision = WEBKIT_NAVIGATION_POLICY_DECISION (decision);
  navigation_action = webkit_navigation_policy_decision_get_navigation_action (navigation_decision);
  request = webkit_navigation_action_get_request (navigation_action);
  uri = webkit_uri_request_get_uri (request);

  {
    GtkWidget *main_child = flow->window ? gtk_window_get_child (flow->window) : NULL;
    const char *kind = (main_child && GTK_WIDGET (web_view) == main_child) ? "main" : "popup";
    auth_debug_log ("DECIDE %s:%p type=%d uri=%s", kind, web_view, decision_type,
                    uri ? uri : "(null)");
  }

  if (uri && g_str_has_prefix (uri, flow->redirect_prefix)) {
    g_autofree char *result_uri = g_strdup (uri);
    webkit_policy_decision_ignore (decision);
    identity_auth_flow_complete (flow, result_uri, NULL);
    return TRUE;
  }

  if (uri) {
    const char *scheme = g_uri_peek_scheme (uri);

    if (scheme &&
        (g_strcmp0 (scheme, "https") == 0 ||
         g_strcmp0 (scheme, "http") == 0 ||
         g_strcmp0 (scheme, "about") == 0 ||
         g_strcmp0 (scheme, "data") == 0 ||
         g_strcmp0 (scheme, "blob") == 0))
      return FALSE;
  }

  webkit_policy_decision_ignore (decision);
  return TRUE;
}

static void
on_auth_popup_destroy (GtkWidget *widget,
                       gpointer   user_data)
{
  IdentityAuthFlow *flow = user_data;

  flow->popup_windows = g_slist_remove (flow->popup_windows, widget);
}

static gboolean
on_auth_popup_close (WebKitWebView *web_view,
                     gpointer       user_data)
{
  GtkWindow *popup = user_data;

  auth_debug_log ("POPUP CLOSE view:%p", web_view);
  gtk_window_destroy (popup);
  return TRUE;
}

typedef struct {
  WebKitWebView *view;
  char *label;
} AuthDump;

static void
auth_dump_done (GObject      *source_object,
                GAsyncResult *result,
                gpointer      user_data)
{
  AuthDump *dump = user_data;
  g_autoptr (GError) error = NULL;
  g_autoptr (JSCValue) value = webkit_web_view_evaluate_javascript_finish (WEBKIT_WEB_VIEW (source_object), result, &error);

  if (!value)
    auth_debug_log ("DUMP %s failed: %s", dump->label, error ? error->message : "?");
  else {
    g_autofree char *str = jsc_value_to_string (value);
    auth_debug_log ("DUMP %s %s", dump->label, str);
  }
  g_free (dump->label);
  g_object_unref (dump->view);
  g_free (dump);
}

static gboolean
auth_dump_cb (gpointer data)
{
  AuthDump *dump = data;

  webkit_web_view_evaluate_javascript (dump->view,
    "JSON.stringify({href: location.href, title: document.title,"
    " opener: !!window.opener,"
    " openerHref: (() => { try { return window.opener ? window.opener.location.href : 'none'; } catch (e) { return 'cross-origin'; } })(),"
    " body: (document.body ? document.body.innerText.replace(/\\s+/g, ' ').slice(0, 400) : '')})",
    -1, NULL, NULL, NULL, auth_dump_done, dump);
  return G_SOURCE_REMOVE;
}

static void
auth_schedule_dump (IdentityAuthFlow *flow,
                    WebKitWebView    *web_view)
{
  GtkWidget *main_child = flow->window ? gtk_window_get_child (flow->window) : NULL;
  const char *kind = (main_child && GTK_WIDGET (web_view) == main_child) ? "main" : "popup";
  AuthDump *dump = g_new0 (AuthDump, 1);

  dump->view = g_object_ref (web_view);
  dump->label = g_strdup_printf ("%s:%p", kind, web_view);
  g_timeout_add (700, auth_dump_cb, dump);
}

static void
on_auth_view_load_changed (WebKitWebView   *web_view,
                           WebKitLoadEvent  load_event,
                           gpointer         user_data);

static WebKitWebView *
on_auth_view_create (WebKitWebView          *web_view,
                     WebKitNavigationAction *navigation_action,
                     gpointer                user_data)
{
  IdentityAuthFlow *flow = user_data;
  WebKitWebView *popup_view;
  GtkWindow *popup;
  WebKitURIRequest *request;
  const char *requested_uri;
  GtkWidget *main_child;
  const char *kind;

  if (flow->finished)
    return NULL;

  main_child = flow->window ? gtk_window_get_child (flow->window) : NULL;
  kind = (main_child && GTK_WIDGET (web_view) == main_child) ? "main" : "popup";

  request = webkit_navigation_action_get_request (navigation_action);
  requested_uri = request ? webkit_uri_request_get_uri (request) : NULL;
  auth_debug_log ("CREATE from %s:%p uri=%s", kind, web_view,
                  requested_uri ? requested_uri : "(null)");

  popup_view = WEBKIT_WEB_VIEW (g_object_new (WEBKIT_TYPE_WEB_VIEW,
                                              "related-view", web_view,
                                              "settings", ephy_embed_prefs_get_settings (),
                                              NULL));

  popup = GTK_WINDOW (gtk_window_new ());
  gtk_window_set_transient_for (popup, flow->window);
  gtk_window_set_destroy_with_parent (popup, TRUE);
  gtk_window_set_title (popup, _("Sign in"));
  gtk_window_set_default_size (popup, 600, 720);
  gtk_window_set_child (popup, GTK_WIDGET (popup_view));

  flow->popup_windows = g_slist_prepend (flow->popup_windows, popup);
  identity_auth_flow_attach (flow, G_OBJECT (popup));
  identity_auth_flow_attach (flow, G_OBJECT (popup_view));
  g_signal_connect (popup, "destroy", G_CALLBACK (on_auth_popup_destroy), flow);
  g_signal_connect (popup_view, "close", G_CALLBACK (on_auth_popup_close), popup);
  g_signal_connect (popup_view, "create", G_CALLBACK (on_auth_view_create), flow);
  g_signal_connect (popup_view, "decide-policy", G_CALLBACK (on_auth_view_decide_policy), flow);
  g_signal_connect (popup_view, "load-changed", G_CALLBACK (on_auth_view_load_changed), flow);

  gtk_window_present (popup);

  return popup_view;
}

static void
on_auth_view_load_changed (WebKitWebView   *web_view,
                           WebKitLoadEvent  load_event,
                           gpointer         user_data)
{
  IdentityAuthFlow *flow = user_data;
  const char *uri;

  if (flow->finished)
    return;

  uri = webkit_web_view_get_uri (web_view);
  {
    GtkWidget *main_child = flow->window ? gtk_window_get_child (flow->window) : NULL;
    const char *kind = (main_child && GTK_WIDGET (web_view) == main_child) ? "main" : "popup";
    auth_debug_log ("LOAD %s:%p event=%d uri=%s", kind, web_view, load_event,
                    uri ? uri : "(null)");
  }

  if (uri && g_str_has_prefix (uri, flow->redirect_prefix)) {
    g_autofree char *result_uri = g_strdup (uri);
    identity_auth_flow_complete (flow, result_uri, NULL);
    return;
  }

  if (load_event == WEBKIT_LOAD_FINISHED)
    auth_schedule_dump (flow, web_view);

  if (flow->interactive || load_event != WEBKIT_LOAD_FINISHED)
    return;

  /* Non-interactive flow reached a page that needs user interaction
   * (e.g. a login form) instead of redirecting back to the extension. */
  identity_auth_flow_complete (flow, NULL, "User interaction required");
}

static void
identity_handler_launch_web_auth_flow (EphyWebExtensionSender *sender,
                                       const char             *method_name,
                                       JsonArray              *args,
                                       GTask                  *task)
{
  JsonObject *options;
  const char *url;
  const char *scheme;
  g_autofree char *redirect_prefix = NULL;
  gboolean interactive;
  IdentityAuthFlow *flow;
  EphyShell *shell = ephy_shell_get_default ();
  GtkWindow *parent;
  GtkWindow *window;
  GtkWidget *web_view;

  options = ephy_json_array_get_object (args, 0);
  if (!options) {
    g_task_return_new_error (task, WEB_EXTENSION_ERROR,
                             WEB_EXTENSION_ERROR_INVALID_ARGUMENT,
                             "identity.launchWebAuthFlow(): Missing options");
    return;
  }

  url = ephy_json_object_get_string (options, "url");
  if (!url) {
    g_task_return_new_error (task, WEB_EXTENSION_ERROR,
                             WEB_EXTENSION_ERROR_INVALID_ARGUMENT,
                             "identity.launchWebAuthFlow(): Missing url");
    return;
  }

  scheme = g_uri_peek_scheme (url);
  if (g_strcmp0 (scheme, "https") != 0 && g_strcmp0 (scheme, "http") != 0) {
    g_task_return_new_error (task, WEB_EXTENSION_ERROR,
                             WEB_EXTENSION_ERROR_INVALID_ARGUMENT,
                             "identity.launchWebAuthFlow(): Invalid url");
    return;
  }

  interactive = ephy_json_object_get_boolean (options, "interactive", FALSE);
  redirect_prefix = ephy_web_extension_get_redirect_url (sender->extension, NULL);

  flow = g_new0 (IdentityAuthFlow, 1);
  flow->ref_count = 1;
  flow->task = g_object_ref (task);
  flow->redirect_prefix = g_steal_pointer (&redirect_prefix);
  flow->interactive = interactive;

  auth_debug_log ("START url=%s interactive=%d redirect_prefix=%s",
                  url, interactive, flow->redirect_prefix);

  window = GTK_WINDOW (gtk_window_new ());
  flow->window = window;
  parent = gtk_application_get_active_window (GTK_APPLICATION (shell));
  if (parent)
    gtk_window_set_transient_for (window, parent);
  gtk_window_set_destroy_with_parent (window, TRUE);
  gtk_window_set_title (window, _("Sign in"));
  gtk_window_set_default_size (window, 600, 720);

  /* Use a dedicated web context and ephemeral network session, like the
   * Firefox Sync dialog: the embed shell's web context carries Epiphany's
   * web process extensions, and sharing it leaves this plain view stuck on a
   * blank page once the main resource has committed. */
  {
    EphyEmbedShell *embed_shell = ephy_embed_shell_get_default ();
    WebKitWebContext *embed_context = ephy_embed_shell_get_web_context (embed_shell);
    WebKitWebContext *auth_context = webkit_web_context_new ();
    WebKitNetworkSession *auth_session = webkit_network_session_new_ephemeral ();

    webkit_web_context_set_preferred_languages (auth_context,
                                                g_object_get_data (G_OBJECT (embed_context), "preferred-languages"));
    web_view = g_object_new (WEBKIT_TYPE_WEB_VIEW,
                             "web-context", auth_context,
                             "network-session", auth_session,
                             "settings", ephy_embed_prefs_get_settings (),
                             NULL);
    g_object_unref (auth_session);
    g_object_unref (auth_context);
  }
  gtk_window_set_child (window, web_view);

  identity_auth_flow_attach (flow, G_OBJECT (window));
  identity_auth_flow_attach (flow, G_OBJECT (web_view));
  g_signal_connect (window, "destroy", G_CALLBACK (on_auth_window_destroy), flow);
  g_signal_connect (window, "close-request", G_CALLBACK (on_auth_window_close_request), flow);
  g_signal_connect (web_view, "create", G_CALLBACK (on_auth_view_create), flow);
  g_signal_connect (web_view, "decide-policy", G_CALLBACK (on_auth_view_decide_policy), flow);
  g_signal_connect (web_view, "load-changed", G_CALLBACK (on_auth_view_load_changed), flow);

  if (interactive)
    gtk_window_present (window);

  webkit_web_view_load_uri (WEBKIT_WEB_VIEW (web_view), url);
  identity_auth_flow_unref (flow);
}

static EphyWebExtensionApiHandler identity_async_handlers[] = {
  {"launchWebAuthFlow", identity_handler_launch_web_auth_flow},
};

void
ephy_web_extension_api_identity_handler (EphyWebExtensionSender *sender,
                                         const char             *method_name,
                                         JsonArray              *args,
                                         GTask                  *task)
{
  if (!ephy_web_extension_has_permission (sender->extension, "identity")) {
    g_task_return_new_error (task, WEB_EXTENSION_ERROR,
                             WEB_EXTENSION_ERROR_PERMISSION_DENIED,
                             "identity: Permission Denied");
    return;
  }

  for (guint idx = 0; idx < G_N_ELEMENTS (identity_async_handlers); idx++) {
    EphyWebExtensionApiHandler handler = identity_async_handlers[idx];

    if (g_strcmp0 (handler.name, method_name) == 0) {
      handler.execute (sender, method_name, args, task);
      return;
    }
  }

  g_warning ("%s(): '%s' not implemented by Epiphany!", __FUNCTION__, method_name);
  g_task_return_new_error (task, WEB_EXTENSION_ERROR,
                           WEB_EXTENSION_ERROR_NOT_IMPLEMENTED,
                           "Not Implemented");
}
