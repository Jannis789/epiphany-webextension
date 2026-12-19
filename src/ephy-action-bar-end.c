/* -*- Mode: C; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/*
 *  Copyright © 2018 Purism SPC
 *  Copyright © 2018 Adrien Plazas <kekun.plazas@laposte.net>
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

#include "ephy-action-bar-end.h"

#include "ephy-bookmark-properties.h"
#include "ephy-bookmarks-dialog.h"
#include "ephy-browser-action-row.h"
#include "ephy-browser-action.h"
#include "ephy-desktop-utils.h"
#include "ephy-downloads-paintable.h"
#include "ephy-downloads-popover.h"
#include "ephy-embed-container.h"
#include "ephy-shell.h"
#include "ephy-web-extension-manager.h"
#include "ephy-window.h"

#define NEEDS_ATTENTION_ANIMATION_TIMEOUT 2000 /*ms */

struct _EphyActionBarEnd {
  GtkBox parent_instance;

  GtkWidget *bookmarks_button;
  GtkWidget *page_menu_button;
  GtkWidget *downloads_revealer;
  GtkWidget *downloads_button;
  GtkWidget *downloads_popover;
  GtkWidget *downloads_icon;
  GtkWidget *overview_button;
  GtkWidget *browser_actions_button;
  GtkWidget *browser_actions_popover;
  GtkWidget *browser_actions_scrolled_window;
  GtkWidget *browser_actions_listbox;
  GtkWidget *browser_actions_stack;
  GtkWidget *browser_actions_popup_view_box;
  GtkWidget *browser_actions_popup_view_label;
  GtkWidget *browser_action_popup_web_view;

  GdkPaintable *downloads_paintable;

  guint downloads_button_attention_timeout_id;
};

G_DEFINE_FINAL_TYPE (EphyActionBarEnd, ephy_action_bar_end, GTK_TYPE_BOX)

static void set_browser_actions (EphyActionBarEnd *action_bar_end,
                                 GListStore       *browser_actions);

static void
add_attention_timeout_cb (EphyActionBarEnd *self)
{
  gtk_widget_remove_css_class (self->downloads_icon, "accent");
  self->downloads_button_attention_timeout_id = 0;
}

static void
add_attention (EphyActionBarEnd *self)
{
  g_clear_handle_id (&self->downloads_button_attention_timeout_id, g_source_remove);

  gtk_widget_add_css_class (self->downloads_icon, "accent");
  self->downloads_button_attention_timeout_id = g_timeout_add_once (NEEDS_ATTENTION_ANIMATION_TIMEOUT,
                                                                    (GSourceOnceFunc)add_attention_timeout_cb,
                                                                    self);
}

static void
download_added_cb (EphyDownloadsManager *manager,
                   EphyDownload         *download,
                   EphyActionBarEnd     *action_bar_end)
{
  if (!action_bar_end->downloads_popover) {
    action_bar_end->downloads_popover = ephy_downloads_popover_new ();
    gtk_menu_button_set_popover (GTK_MENU_BUTTON (action_bar_end->downloads_button),
                                 action_bar_end->downloads_popover);
  }

  add_attention (action_bar_end);
  gtk_revealer_set_reveal_child (GTK_REVEALER (action_bar_end->downloads_revealer), TRUE);
}

static void
download_completed_cb (EphyDownloadsManager *manager,
                       EphyDownload         *download,
                       EphyActionBarEnd     *action_bar_end)
{
  ephy_downloads_paintable_animate_done (EPHY_DOWNLOADS_PAINTABLE (action_bar_end->downloads_paintable));
}

static void
download_removed_cb (EphyDownloadsManager *manager,
                     EphyDownload         *download,
                     EphyActionBarEnd     *action_bar_end)
{
  if (!ephy_downloads_manager_get_downloads (manager))
    gtk_revealer_set_reveal_child (GTK_REVEALER (action_bar_end->downloads_revealer), FALSE);
}

static void
downloads_estimated_progress_cb (EphyDownloadsManager *manager,
                                 EphyActionBarEnd     *action_bar_end)
{
  gdouble fraction = ephy_downloads_manager_get_estimated_progress (manager);

  g_object_set (action_bar_end->downloads_paintable, "progress", fraction, NULL);
}

static void
show_downloads_cb (EphyDownloadsManager *manager,
                   EphyActionBarEnd     *action_bar_end)
{
  if (gtk_widget_get_mapped (GTK_WIDGET (action_bar_end)))
    gtk_menu_button_popup (GTK_MENU_BUTTON (action_bar_end->downloads_button));
}

static void
remove_popup_webview (EphyActionBarEnd *action_bar_end)
{
  if (action_bar_end->browser_action_popup_web_view) {
    gtk_box_remove (GTK_BOX (action_bar_end->browser_actions_popup_view_box),
                    action_bar_end->browser_action_popup_web_view);
    action_bar_end->browser_action_popup_web_view = NULL;
  }
}

static void
popup_view_mapped_cb (GtkWidget        *widget,
                      EphyActionBarEnd *action_bar_end)
{
  if (action_bar_end->browser_action_popup_web_view == widget &&
      gtk_widget_get_visible (action_bar_end->browser_actions_popover))
    gtk_widget_grab_focus (widget);
}

static void
show_browser_action_popup (EphyActionBarEnd  *action_bar_end,
                           EphyBrowserAction *action)
{
  EphyWebExtensionManager *manager = ephy_web_extension_manager_get_default ();
  EphyWebExtension *web_extension = ephy_browser_action_get_web_extension (action);
  GtkWidget *popup_view;

  remove_popup_webview (action_bar_end);
  popup_view = ephy_web_extension_manager_create_browser_popup (manager, web_extension);
  g_signal_connect (popup_view, "map", G_CALLBACK (popup_view_mapped_cb), action_bar_end);

  gtk_box_append (GTK_BOX (action_bar_end->browser_actions_popup_view_box), popup_view);
  action_bar_end->browser_action_popup_web_view = popup_view;

  gtk_label_set_text (GTK_LABEL (action_bar_end->browser_actions_popup_view_label),
                      ephy_browser_action_get_title (action));

  gtk_stack_set_visible_child (GTK_STACK (action_bar_end->browser_actions_stack),
                               action_bar_end->browser_actions_popup_view_box);

  if (gtk_widget_get_mapped (popup_view) &&
      gtk_widget_get_visible (action_bar_end->browser_actions_popover))
    gtk_widget_grab_focus (popup_view);
}

static void
browser_actions_popup_view_back_clicked_cb (GtkButton        *button,
                                            EphyActionBarEnd *action_bar_end)
{
  gtk_stack_set_visible_child (GTK_STACK (action_bar_end->browser_actions_stack),
                               action_bar_end->browser_actions_scrolled_window);
  remove_popup_webview (action_bar_end);
  gtk_widget_child_focus (action_bar_end->browser_actions_popover, GTK_DIR_TAB_FORWARD);
}

static void
show_browser_action_cb (EphyWebExtensionManager *manager,
                        EphyBrowserAction       *action,
                        EphyActionBarEnd        *action_bar_end)
{
  GtkWindow *parent_window = GTK_WINDOW (gtk_widget_get_root (GTK_WIDGET (action_bar_end)));
  GtkWindow *active_window = gtk_application_get_active_window (GTK_APPLICATION (g_application_get_default ()));

  /* There may be multiple action bars that exist. We only want to show the popup in the visible bar the active window. */
  if (parent_window != active_window)
    return;
  if (!gtk_widget_is_visible (action_bar_end->browser_actions_button))
    return;

  remove_popup_webview (action_bar_end);
  gtk_menu_button_popdown (GTK_MENU_BUTTON (action_bar_end->browser_actions_button));
  show_browser_action_popup (action_bar_end, action);
}

static void
browser_actions_row_activated_cb (GtkListBox           *listbox,
                                  EphyBrowserActionRow *row,
                                  EphyActionBarEnd     *action_bar_end)
{
  EphyBrowserAction *action = ephy_browser_action_row_get_browser_action (row);

  /* If it was handled we are done, otherwise we have to show a popup. */
  if (ephy_browser_action_activate (action)) {
    gtk_menu_button_popdown (GTK_MENU_BUTTON (action_bar_end->browser_actions_button));
    return;
  }

  show_browser_action_popup (action_bar_end, action);
}

static void
browser_actions_outside_click_cb (GtkGestureClick  *gesture,
                                  int               n_press,
                                  double            x,
                                  double            y,
                                  EphyActionBarEnd *action_bar_end)
{
  GtkWidget *root;
  GtkWidget *picked;
  GdkEvent *event;
  GdkSurface *popover_surface;

  if (!gtk_widget_get_visible (action_bar_end->browser_actions_popover))
    return;

  /* Clicks inside the popup itself are delivered on the popover's own
   * surface; never treat them as outside clicks. */
  event = gtk_event_controller_get_current_event (GTK_EVENT_CONTROLLER (gesture));
  popover_surface = gtk_native_get_surface (GTK_NATIVE (action_bar_end->browser_actions_popover));
  if (event && gdk_event_get_surface (event) == popover_surface)
    return;

  root = GTK_WIDGET (gtk_widget_get_root (GTK_WIDGET (action_bar_end)));
  if (!root)
    return;

  /* Let the menu button toggle the popover itself. */
  picked = gtk_widget_pick (root, x, y, GTK_PICK_DEFAULT);
  if (picked && (picked == action_bar_end->browser_actions_button ||
                 gtk_widget_is_ancestor (picked, action_bar_end->browser_actions_button)))
    return;

  gtk_menu_button_popdown (GTK_MENU_BUTTON (action_bar_end->browser_actions_button));
}

static void
ensure_outside_click_gesture (EphyActionBarEnd *action_bar_end)
{
  GtkWidget *root;
  GtkGesture *gesture;

  root = GTK_WIDGET (gtk_widget_get_root (GTK_WIDGET (action_bar_end)));
  if (!root || g_object_get_data (G_OBJECT (root), "ephy-browser-actions-outside-click"))
    return;

  gesture = gtk_gesture_click_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (gesture), 0);
  gtk_event_controller_set_propagation_phase (GTK_EVENT_CONTROLLER (gesture), GTK_PHASE_CAPTURE);
  g_signal_connect_object (gesture, "pressed",
                           G_CALLBACK (browser_actions_outside_click_cb),
                           action_bar_end, 0);
  gtk_widget_add_controller (root, GTK_EVENT_CONTROLLER (gesture));
  g_object_set_data (G_OBJECT (root), "ephy-browser-actions-outside-click", GINT_TO_POINTER (1));
}

static gboolean
browser_actions_popover_key_pressed_cb (GtkEventControllerKey *controller,
                                        guint                  keyval,
                                        guint                  keycode,
                                        GdkModifierType        state,
                                        EphyActionBarEnd      *action_bar_end)
{
  if (keyval == GDK_KEY_Escape &&
      gtk_widget_get_visible (action_bar_end->browser_actions_popover)) {
    gtk_menu_button_popdown (GTK_MENU_BUTTON (action_bar_end->browser_actions_button));
    return TRUE;
  }

  return FALSE;
}

static void
browser_action_popover_visible_changed_cb (GtkWidget        *popover,
                                           GParamSpec       *pspec,
                                           EphyActionBarEnd *action_bar_end)
{
  if (gtk_widget_get_visible (popover)) {
    ensure_outside_click_gesture (action_bar_end);

    /* The popover is non-modal (see init), so focus its content manually. */
    if (action_bar_end->browser_action_popup_web_view &&
        gtk_stack_get_visible_child (GTK_STACK (action_bar_end->browser_actions_stack)) == action_bar_end->browser_actions_popup_view_box) {
      if (gtk_widget_get_mapped (action_bar_end->browser_action_popup_web_view))
        gtk_widget_grab_focus (action_bar_end->browser_action_popup_web_view);
    } else {
      gtk_widget_child_focus (popover, GTK_DIR_TAB_FORWARD);
    }
  } else {
    GtkStack *stack = GTK_STACK (action_bar_end->browser_actions_stack);

    /* Reset to default state. Keep the popup webview alive for now: if the
     * popover is hidden while a file chooser is still pending (e.g. the
     * compositor dismissed the popup surface), destroying the webview would
     * cancel the WebKitFileChooserRequest and the page would never receive
     * the selected file. It is destroyed on the next show, on the back
     * button, or when the extension list changes. */
    gtk_stack_set_visible_child (stack, action_bar_end->browser_actions_scrolled_window);
  }
}

static void
on_bookmarks_button (GtkButton *button,
                     gpointer   user_data)
{
  GtkWindow *parent_window = GTK_WINDOW (gtk_widget_get_root (GTK_WIDGET (button)));
  ephy_window_toggle_bookmarks (EPHY_WINDOW (parent_window));
}

static void
ephy_action_bar_end_dispose (GObject *object)
{
  EphyActionBarEnd *self = EPHY_ACTION_BAR_END (object);

  g_clear_handle_id (&self->downloads_button_attention_timeout_id, g_source_remove);

  G_OBJECT_CLASS (ephy_action_bar_end_parent_class)->dispose (object);
}

static void
ephy_action_bar_end_class_init (EphyActionBarEndClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

  object_class->dispose = ephy_action_bar_end_dispose;

  gtk_widget_class_set_template_from_resource (widget_class,
                                               "/org/gnome/epiphany/gtk/action-bar-end.ui");

  gtk_widget_class_bind_template_child (widget_class,
                                        EphyActionBarEnd,
                                        bookmarks_button);
  gtk_widget_class_bind_template_child (widget_class,
                                        EphyActionBarEnd,
                                        page_menu_button);
  gtk_widget_class_bind_template_child (widget_class,
                                        EphyActionBarEnd,
                                        downloads_revealer);
  gtk_widget_class_bind_template_child (widget_class,
                                        EphyActionBarEnd,
                                        downloads_button);
  gtk_widget_class_bind_template_child (widget_class,
                                        EphyActionBarEnd,
                                        downloads_icon);
  gtk_widget_class_bind_template_child (widget_class,
                                        EphyActionBarEnd,
                                        overview_button);
  gtk_widget_class_bind_template_child (widget_class,
                                        EphyActionBarEnd,
                                        browser_actions_button);
  gtk_widget_class_bind_template_child (widget_class,
                                        EphyActionBarEnd,
                                        browser_actions_popover);
  gtk_widget_class_bind_template_child (widget_class,
                                        EphyActionBarEnd,
                                        browser_actions_scrolled_window);
  gtk_widget_class_bind_template_child (widget_class,
                                        EphyActionBarEnd,
                                        browser_actions_listbox);
  gtk_widget_class_bind_template_child (widget_class,
                                        EphyActionBarEnd,
                                        browser_actions_stack);
  gtk_widget_class_bind_template_child (widget_class,
                                        EphyActionBarEnd,
                                        browser_actions_popup_view_box);
  gtk_widget_class_bind_template_child (widget_class,
                                        EphyActionBarEnd,
                                        browser_actions_popup_view_label);

  gtk_widget_class_bind_template_callback (widget_class,
                                           browser_actions_popup_view_back_clicked_cb);
  gtk_widget_class_bind_template_callback (widget_class,
                                           browser_actions_row_activated_cb);
  gtk_widget_class_bind_template_callback (widget_class,
                                           on_bookmarks_button);
}

static void
ephy_action_bar_end_init (EphyActionBarEnd *action_bar_end)
{
  GObject *object = G_OBJECT (action_bar_end);
  EphyDownloadsManager *downloads_manager;
  EphyWebExtensionManager *extension_manager;
  EphyEmbedShell *embed_shell;
  GtkEventController *key_controller;

  gtk_widget_init_template (GTK_WIDGET (action_bar_end));

  /* Downloads */
  embed_shell = ephy_embed_shell_get_default ();
  downloads_manager = ephy_embed_shell_get_downloads_manager (embed_shell);

  gtk_revealer_set_reveal_child (GTK_REVEALER (action_bar_end->downloads_revealer),
                                 !!ephy_downloads_manager_get_downloads (downloads_manager));

  if (ephy_downloads_manager_get_downloads (downloads_manager)) {
    action_bar_end->downloads_popover = ephy_downloads_popover_new ();
    gtk_menu_button_set_popover (GTK_MENU_BUTTON (action_bar_end->downloads_button), action_bar_end->downloads_popover);
  }

  action_bar_end->downloads_paintable = ephy_downloads_paintable_new (action_bar_end->downloads_icon);
  gtk_image_set_from_paintable (GTK_IMAGE (action_bar_end->downloads_icon),
                                action_bar_end->downloads_paintable);

  if (is_desktop_pantheon ()) {
    gtk_button_set_icon_name (GTK_BUTTON (action_bar_end->bookmarks_button),
                              "user-bookmarks");
    gtk_button_set_icon_name (GTK_BUTTON (action_bar_end->overview_button),
                              "view-grid");
  }

  gtk_widget_set_visible (action_bar_end->overview_button,
                          ephy_embed_shell_get_mode (embed_shell) != EPHY_EMBED_SHELL_MODE_APPLICATION);

  g_signal_connect_object (downloads_manager, "download-added",
                           G_CALLBACK (download_added_cb),
                           object, G_CONNECT_DEFAULT);
  g_signal_connect_object (downloads_manager, "download-completed",
                           G_CALLBACK (download_completed_cb),
                           object, G_CONNECT_DEFAULT);
  g_signal_connect_object (downloads_manager, "download-removed",
                           G_CALLBACK (download_removed_cb),
                           object, G_CONNECT_DEFAULT);
  g_signal_connect_object (downloads_manager, "estimated-progress-changed",
                           G_CALLBACK (downloads_estimated_progress_cb),
                           object, G_CONNECT_DEFAULT);
  g_signal_connect_object (downloads_manager, "show-downloads",
                           G_CALLBACK (show_downloads_cb),
                           object, G_CONNECT_DEFAULT);

  extension_manager = ephy_web_extension_manager_get_default ();
  g_signal_connect_object (extension_manager, "show-browser-action",
                           G_CALLBACK (show_browser_action_cb),
                           object, G_CONNECT_DEFAULT);

  set_browser_actions (action_bar_end, ephy_web_extension_manager_get_browser_actions (extension_manager));

  /* Extension popups must survive a file chooser stealing focus: a modal
   * (autohide) popover would be dismissed as soon as the chooser window gets
   * activated, so the user could not see the popup while picking a file.
   * Dismiss on outside clicks and Escape manually instead. */
  gtk_popover_set_autohide (GTK_POPOVER (action_bar_end->browser_actions_popover), FALSE);
  key_controller = gtk_event_controller_key_new ();
  gtk_event_controller_set_propagation_phase (key_controller, GTK_PHASE_CAPTURE);
  g_signal_connect_object (key_controller, "key-pressed",
                           G_CALLBACK (browser_actions_popover_key_pressed_cb),
                           action_bar_end, 0);
  gtk_widget_add_controller (action_bar_end->browser_actions_popover, key_controller);

  g_signal_connect (action_bar_end->browser_actions_popover, "notify::visible",
                    G_CALLBACK (browser_action_popover_visible_changed_cb),
                    action_bar_end);
}

void
ephy_action_bar_end_set_show_bookmarks_button (EphyActionBarEnd *action_bar_end,
                                               gboolean          show)
{
  gtk_widget_set_visible (action_bar_end->bookmarks_button, show);
}

void
ephy_action_bar_end_show_downloads (EphyActionBarEnd *action_bar_end)
{
  if (gtk_widget_get_visible (action_bar_end->downloads_button))
    gtk_menu_button_popup (GTK_MENU_BUTTON (action_bar_end->downloads_button));
}

GtkWidget *
ephy_action_bar_end_get_downloads_revealer (EphyActionBarEnd *action_bar_end)
{
  return action_bar_end->downloads_revealer;
}

GtkWidget *
ephy_action_bar_end_get_page_menu_button (EphyActionBarEnd *action_bar_end)
{
  return action_bar_end->page_menu_button;
}

GtkWidget *
create_browser_action_item_widget (EphyBrowserAction *action,
                                   gpointer           user_data)
{
  return ephy_browser_action_row_new (action);
}

static void
browser_actions_items_changed_cb (GListModel       *list,
                                  guint             position,
                                  guint             removed,
                                  guint             added,
                                  EphyActionBarEnd *action_bar_end)
{
  gtk_widget_set_visible (action_bar_end->browser_actions_button, g_list_model_get_n_items (list) != 0);

  /* This handles an edge-case where if an extension is disabled while its popover is open the webview should be destroyed.
   * However in normal usage this shouldn't happen and with the GTK4 port the extension dialog is also modal.
   * So we just always manually close it instead of trying to track which extension popup is open. */
  if (removed) {
    remove_popup_webview (action_bar_end);
    gtk_menu_button_popdown (GTK_MENU_BUTTON (action_bar_end->browser_actions_button));
  }
}

static void
set_browser_actions (EphyActionBarEnd *action_bar_end,
                     GListStore       *browser_actions)
{
  gtk_list_box_bind_model (GTK_LIST_BOX (action_bar_end->browser_actions_listbox),
                           G_LIST_MODEL (browser_actions),
                           (GtkListBoxCreateWidgetFunc)create_browser_action_item_widget,
                           NULL, NULL);

  g_signal_connect_object (browser_actions, "items-changed", G_CALLBACK (browser_actions_items_changed_cb),
                           action_bar_end, G_CONNECT_DEFAULT);

  browser_actions_items_changed_cb (G_LIST_MODEL (browser_actions), 0, 0, 0, action_bar_end);
}
