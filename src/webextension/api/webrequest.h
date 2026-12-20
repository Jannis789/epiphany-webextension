/* -*- Mode: C; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* Copyright © 2026 Jan-Michael Brummer <jan.brummer@tabos.org> */
#pragma once

#include <webkit/webkit.h>

#include "ephy-web-extension.h"

G_BEGIN_DECLS

void ephy_web_extension_api_webrequest_init (void);
void ephy_web_extension_api_webrequest_shutdown (void);

void ephy_web_extension_api_webrequest_handler (EphyWebExtensionSender *sender,
                                                const char             *method_name,
                                                JsonArray              *args,
                                                GTask                  *task);

gboolean ephy_web_extension_api_webrequest_handle_message (WebKitWebView     *web_view,
                                                           WebKitUserMessage *message);

gboolean ephy_web_extension_api_webrequest_page_message (WebKitWebView     *web_view,
                                                         WebKitUserMessage *message,
                                                         const char        *action,
                                                         JsonArray         *args);

G_END_DECLS
