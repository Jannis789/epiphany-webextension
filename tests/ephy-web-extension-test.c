/* -*- Mode: C; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/*
 *  Copyright © 2024 Roland Chamuel (pxrb).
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

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <gdk-pixbuf/gdk-pixbuf.h>

#include "ephy-file-helpers.h"
#include "ephy-web-extension-policy.h"
#include "ephy-web-extension.h"
#include "ephy-webextension-utils.h"

static const struct {
  const char *before;
  const char *after;
} parse_command_tests[] = {
  { "Alt+Shift+Space", "<Alt><Shift>space" },
  { "Command+Period", "<Ctrl>period" },
  { "MacCtrl+Shift+Comma", "<Ctrl><Shift>comma" },
  { "Ctrl+Alt+PageUp", "<Ctrl><Alt>Page_Up" },
  { "Alt+Shift+PageDown", "<Alt><Shift>Page_Down" },
  { "Command+F5", "<Ctrl>F5" },
  { "Alt+7", "<Alt>7" },
  { "MacCtrl+G", "<Ctrl>G" },
  { "Ctrl+Shift+Z", "<Ctrl><Shift>Z" },
  { "Ctrl+Home", "<Ctrl>Home" },
  { "MediaNextTrack", "XF86AudioNext" },
  { "MediaPlayPause", "XF86AudioPlay" },
  { "MediaPrevTrack", "XF86AudioPrev" },
  { "MediaStop", "XF86AudioStop" }
};

static void
test_ephy_invalid_command_parse (void)
{
  for (gulong i = 0; i < G_N_ELEMENTS (parse_command_tests); i++) {
    g_autofree char *result = ephy_web_extension_parse_command_key (parse_command_tests[i].before);
    g_assert_cmpstr (result, ==, parse_command_tests[i].after);
  }
}

typedef struct {
  GMainLoop *loop;
  const char *expected_csp;
  const char *expected_name;
  const char *expected_version;
  const char *expected_browser_popup;
  gboolean expect_managed_storage;
  const char *expected_managed_app_key;
  const char *expected_managed_remote_path;
  gboolean expect_icon;
  const char *redirect_path;
  const char *expected_redirect_url;
  gboolean failed;
} LoadTest;

static void
load_cb (GObject      *source_object,
         GAsyncResult *result,
         gpointer      user_data)
{
  LoadTest *test = user_data;
  g_autoptr (GError) error = NULL;
  g_autoptr (EphyWebExtension) web_extension = ephy_web_extension_load_finished (source_object, result, &error);

  if (!web_extension) {
    g_warning ("Failed to load test extension: %s", error ? error->message : "unknown error");
    test->failed = TRUE;
  } else {
    if (test->expected_csp)
      g_assert_cmpstr (ephy_web_extension_get_content_security_policy (web_extension), ==, test->expected_csp);
    if (test->expected_name)
      g_assert_cmpstr (ephy_web_extension_get_name (web_extension), ==, test->expected_name);
    if (test->expected_version)
      g_assert_cmpstr (ephy_web_extension_get_version (web_extension), ==, test->expected_version);
    if (test->expected_browser_popup) {
      g_assert_true (ephy_web_extension_has_browser_action (web_extension));
      g_assert_cmpstr (ephy_web_extension_get_browser_popup (web_extension), ==, test->expected_browser_popup);
    }
    if (test->expect_managed_storage) {
      JsonObject *managed = ephy_web_extension_get_managed_storage (web_extension);

      g_assert_nonnull (managed);
      g_assert_cmpint (g_strcmp0 (json_object_get_string_member_with_default (managed, "appKey", NULL),
                                  test->expected_managed_app_key), ==, 0);
      g_assert_cmpint (g_strcmp0 (json_object_get_string_member_with_default (managed, "remotePath", NULL),
                                  test->expected_managed_remote_path), ==, 0);
    }
    if (test->expect_icon) {
      g_autoptr (GdkPixbuf) icon = ephy_web_extension_get_icon (web_extension, 32);

      g_assert_nonnull (icon);
    }
    if (test->expected_redirect_url) {
      g_autofree char *redirect_url = ephy_web_extension_get_redirect_url (web_extension, test->redirect_path);

      g_assert_cmpstr (redirect_url, ==, test->expected_redirect_url);
    }
  }

  g_main_loop_quit (test->loop);
}

static gboolean
load_timeout_cb (gpointer user_data)
{
  LoadTest *test = user_data;

  test->failed = TRUE;
  g_main_loop_quit (test->loop);
  return G_SOURCE_REMOVE;
}

/* A 1x1 transparent PNG used as test icon. */
static const char *test_icon_png_base64 = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNkYPhfDwAChwGA60e6kgAAAABJRU5ErkJggg==";

static void
test_load_extension (const char *manifest,
                     LoadTest    test)
{
  g_autofree char *extension_dir = NULL;
  g_autofree char *manifest_path = NULL;
  g_autofree char *icon_path = NULL;
  g_autofree guchar *icon_data = NULL;
  gsize icon_data_length;
  g_autoptr (GFile) target = NULL;
  g_autoptr (GFileInfo) info = NULL;
  g_autoptr (GMainLoop) loop = NULL;

  extension_dir = g_dir_make_tmp ("ephy-web-extension-test-XXXXXX", NULL);
  g_assert_nonnull (extension_dir);

  manifest_path = g_build_filename (extension_dir, "manifest.json", NULL);
  g_assert_true (g_file_set_contents (manifest_path, manifest, -1, NULL));

  icon_path = g_build_filename (extension_dir, "icon.png", NULL);
  icon_data = g_base64_decode (test_icon_png_base64, &icon_data_length);
  g_assert_true (g_file_set_contents (icon_path, (const char *)icon_data, icon_data_length, NULL));

  target = g_file_new_for_path (extension_dir);
  info = g_file_info_new ();
  g_file_info_set_file_type (info, G_FILE_TYPE_DIRECTORY);

  loop = g_main_loop_new (NULL, FALSE);
  test.loop = loop;

  g_timeout_add_seconds (5, load_timeout_cb, &test);

  ephy_web_extension_load_async (target, info, NULL, load_cb, &test);
  g_main_loop_run (loop);

  g_assert_false (test.failed);
}

static void
test_content_security_policy (const char *manifest,
                              const char *expected_csp)
{
  test_load_extension (manifest, (LoadTest) { .expected_csp = expected_csp });
}

static void
test_ephy_csp_mv3_object (void)
{
  /* Manifest V3: content_security_policy is an object; the extension pages
   * policy must be taken from its extension_pages key. */
  test_content_security_policy (
      "{"
      "\"manifest_version\": 3,"
      "\"name\": \"csp-mv3\","
      "\"version\": \"1.0\","
      "\"content_security_policy\": {"
      "  \"extension_pages\": \"script-src 'self' 'wasm-unsafe-eval'; object-src 'self';\","
      "  \"content_scripts\": \"script-src 'self';\""
      "}"
      "}",
      "script-src 'self' 'wasm-unsafe-eval'; object-src 'self';");
}

static void
test_ephy_csp_mv2_string (void)
{
  /* Manifest V2: content_security_policy is a plain string. */
  test_content_security_policy (
      "{"
      "\"manifest_version\": 2,"
      "\"name\": \"csp-mv2\","
      "\"version\": \"1.0\","
      "\"content_security_policy\": \"script-src 'self'; object-src 'self';\""
      "}",
      "script-src 'self'; object-src 'self';");
}

static void
test_ephy_csp_default (void)
{
  /* No content_security_policy at all: the default policy must be used. */
  test_content_security_policy (
      "{"
      "\"manifest_version\": 3,"
      "\"name\": \"csp-none\","
      "\"version\": \"1.0\""
      "}",
      "script-src 'self'; object-src 'self';");
}

static void
test_ephy_manifest_metadata (void)
{
  /* Metadata must be available even when WebKitGTK provides no
   * WebExtension engine and webkit_web_extension_new() returns NULL. */
  test_load_extension (
      "{"
      "\"manifest_version\": 2,"
      "\"name\": \"metadata-test\","
      "\"version\": \"1.2.3\","
      "\"description\": \"Metadata test extension\","
      "\"icons\": { \"32\": \"icon.png\" }"
      "}",
      (LoadTest) { .expected_name = "metadata-test",
                   .expected_version = "1.2.3",
                   .expect_icon = TRUE,
                   });
}

static void
test_ephy_browser_action_mv2 (void)
{
  /* Manifest V2: the toolbar button is declared as browser_action. */
  test_load_extension (
      "{"
      "\"manifest_version\": 2,"
      "\"name\": \"mv2-action\","
      "\"version\": \"1.0\","
      "\"browser_action\": {"
      "  \"default_title\": \"MV2\","
      "  \"default_popup\": \"popup.html\""
      "}"
      "}",
      (LoadTest) { .expected_browser_popup = "popup.html" });
}

static void
test_ephy_action_mv3 (void)
{
  /* Manifest V3: browser_action was renamed to action; same popup keys. */
  test_load_extension (
      "{"
      "\"manifest_version\": 3,"
      "\"name\": \"mv3-action\","
      "\"version\": \"1.0\","
      "\"action\": {"
      "  \"default_title\": \"MV3\","
      "  \"default_popup\": \"popup/index.html\""
      "}"
      "}",
      (LoadTest) { .expected_browser_popup = "popup/index.html" });
}

static void
test_ephy_managed_storage (void)
{
  /* Host deploy: <config>/managed-storage/<extension-id>.json in the same
   * native manifest shape Firefox uses; only the data object is exposed. */
  g_autofree char *dir = g_build_filename (ephy_config_dir (), "managed-storage", NULL);
  g_autofree char *path = g_build_filename (dir, "managed-test@example.com.json", NULL);

  g_assert_cmpint (g_mkdir_with_parents (dir, 0755), ==, 0);
  g_assert_true (g_file_set_contents (path,
                                      "{"
                                      "\"name\": \"managed-test@example.com\","
                                      "\"description\": \"test deploy\","
                                      "\"type\": \"storage\","
                                      "\"data\": { \"appKey\": \"abc123\", \"remotePath\": \"/kdbx/test.kdbx\" }"
                                      "}",
                                      -1, NULL));

  test_load_extension (
      "{"
      "\"manifest_version\": 3,"
      "\"name\": \"managed-test\","
      "\"version\": \"1.0\","
      "\"browser_specific_settings\": { \"gecko\": { \"id\": \"managed-test@example.com\" } }"
      "}",
      (LoadTest) { .expect_managed_storage = TRUE,
                   .expected_managed_app_key = "abc123",
                   .expected_managed_remote_path = "/kdbx/test.kdbx",
                   });

  g_assert_cmpint (g_remove (path), ==, 0);
}

static void
test_ephy_managed_storage_missing (void)
{
  /* No host deploy file: managed storage is empty, not an error. */
  test_load_extension (
      "{"
      "\"manifest_version\": 3,"
      "\"name\": \"managed-missing\","
      "\"version\": \"1.0\","
      "\"browser_specific_settings\": { \"gecko\": { \"id\": \"managed-missing@example.com\" } }"
      "}",
      (LoadTest) { .expect_managed_storage = TRUE });
}

static void
test_ephy_identity_redirect_url (void)
{
  /* Firefox-compatible redirect URL derived from the pinned gecko id. */
  test_load_extension (
      "{"
      "\"manifest_version\": 3,"
      "\"name\": \"redirect-url\","
      "\"version\": \"1.0\","
      "\"browser_specific_settings\": { \"gecko\": { \"id\": \"kdbx-keychain@nix-dev.link\" } }"
      "}",
      (LoadTest) { .redirect_path = "dropbox",
                   .expected_redirect_url = "https://4f24281bc0d1f998f9bc7aaf194f1b6713c641df.extensions.allizom.org/dropbox" });
}

static void
test_ephy_identity_redirect_url_empty_path (void)
{
  test_load_extension (
      "{"
      "\"manifest_version\": 3,"
      "\"name\": \"redirect-url-empty\","
      "\"version\": \"1.0\","
      "\"browser_specific_settings\": { \"gecko\": { \"id\": \"kdbx-keychain@nix-dev.link\" } }"
      "}",
      (LoadTest) { .redirect_path = NULL,
                   .expected_redirect_url = "https://4f24281bc0d1f998f9bc7aaf194f1b6713c641df.extensions.allizom.org/" });
}

static void
test_ephy_identity_redirect_url_leading_slash (void)
{
  test_load_extension (
      "{"
      "\"manifest_version\": 3,"
      "\"name\": \"redirect-url-slash\","
      "\"version\": \"1.0\","
      "\"browser_specific_settings\": { \"gecko\": { \"id\": \"kdbx-keychain@nix-dev.link\" } }"
      "}",
      (LoadTest) { .redirect_path = "/dropbox",
                   .expected_redirect_url = "https://4f24281bc0d1f998f9bc7aaf194f1b6713c641df.extensions.allizom.org/dropbox" });
}

static void
test_ephy_identity_redirect_url_fallback (void)
{
  /* Without gecko id the hash is derived from the extension name so the URL
   * stays stable across restarts. */
  test_load_extension (
      "{"
      "\"manifest_version\": 3,"
      "\"name\": \"identity-no-id\","
      "\"version\": \"1.0\""
      "}",
      (LoadTest) { .redirect_path = "dropbox",
                   .expected_redirect_url = "https://0e8eeaf3f2c9eb3af87d4fbd693b950be012091a.extensions.allizom.org/dropbox" });
}

static void
test_ephy_identity_redirect_url_applications (void)
{
  /* Manifest V2 uses the legacy applications.gecko.id key. */
  test_load_extension (
      "{"
      "\"manifest_version\": 2,"
      "\"name\": \"redirect-url-mv2\","
      "\"version\": \"1.0\","
      "\"applications\": { \"gecko\": { \"id\": \"kdbx-keychain@nix-dev.link\" } }"
      "}",
      (LoadTest) { .redirect_path = "dropbox",
                   .expected_redirect_url = "https://4f24281bc0d1f998f9bc7aaf194f1b6713c641df.extensions.allizom.org/dropbox" });
}

static void
test_ephy_rule_matches_uri (void)
{
  g_autoptr (GUri) uri = NULL;
  g_autoptr (GUri) bare_domain = NULL;
  g_autoptr (GUri) lookalike_domain = NULL;
  GUriFlags flags = G_URI_FLAGS_PARSE_RELAXED | G_URI_FLAGS_ENCODED_PATH | G_URI_FLAGS_ENCODED_QUERY | G_URI_FLAGS_SCHEME_NORMALIZE;

  uri = g_uri_parse ("https://www.youtube.com/watch?v=xyz", flags, NULL);
  g_assert_nonnull (uri);
  g_assert_true (ephy_web_extension_rule_matches_uri ("*://*/*", uri));
  g_assert_true (ephy_web_extension_rule_matches_uri ("https://*/*", uri));
  g_assert_true (ephy_web_extension_rule_matches_uri ("https://*.youtube.com/*", uri));
  g_assert_true (ephy_web_extension_rule_matches_uri ("https://www.youtube.com/watch*", uri));
  g_assert_true (ephy_web_extension_rule_matches_uri ("<all_urls>", uri));
  g_assert_false (ephy_web_extension_rule_matches_uri ("http://*/*", uri));
  g_assert_false (ephy_web_extension_rule_matches_uri ("https://example.com/*", uri));
  g_assert_false (ephy_web_extension_rule_matches_uri ("https://*/*.png", uri));

  /* A '*.' host pattern matches the domain itself ... */
  bare_domain = g_uri_parse ("https://youtube.com/", flags, NULL);
  g_assert_nonnull (bare_domain);
  g_assert_true (ephy_web_extension_rule_matches_uri ("https://*.youtube.com/*", bare_domain));

  /* ... but not lookalike domains that merely end with the same string. */
  lookalike_domain = g_uri_parse ("https://notyoutube.com/", flags, NULL);
  g_assert_nonnull (lookalike_domain);
  g_assert_false (ephy_web_extension_rule_matches_uri ("https://*.youtube.com/*", lookalike_domain));
}

static void
test_ephy_policy_force_installed (void)
{
  g_autofree char *dir = g_dir_make_tmp ("ephy-policy-test-XXXXXX", NULL);
  g_autofree char *path = g_build_filename (dir, "policies.json", NULL);
  g_autoptr (GHashTable) policies = NULL;
  g_autoptr (GPtrArray) urls = NULL;
  EphyWebExtensionPolicySetting *setting;

  g_assert_nonnull (dir);
  g_assert_true (g_file_set_contents (path,
                                      "{"
                                      "\"ExtensionSettings\": {"
                                      "  \"kdbx-keychain@nix-dev.link\": {"
                                      "    \"installation_mode\": \"force_installed\","
                                      "    \"install_url\": \"file:///tmp/kdbx.xpi\""
                                      "  },"
                                      "  \"uBlock Origin\": {"
                                      "    \"installation_mode\": \"force_installed\","
                                      "    \"install_url\": \"file:///tmp/ubo.xpi\""
                                      "  },"
                                      "  \"blocked@example.com\": {"
                                      "    \"installation_mode\": \"blocked\""
                                      "  }"
                                      "}"
                                      "}",
                                      -1, NULL));

  policies = ephy_web_extension_policy_load (path);
  g_assert_nonnull (policies);

  /* Matched by extension id ... */
  g_assert_true (ephy_web_extension_policy_is_force_installed (policies,
                                                               "kdbx-keychain@nix-dev.link",
                                                               "KDBX Keychain"));
  setting = ephy_web_extension_policy_lookup (policies, "kdbx-keychain@nix-dev.link", NULL);
  g_assert_nonnull (setting);
  g_assert_cmpstr (setting->install_url, ==, "file:///tmp/kdbx.xpi");

  /* ... or by manifest name when the id has no entry (uBlock Origin). */
  g_assert_true (ephy_web_extension_policy_is_force_installed (policies,
                                                               "uBlock0@raymondhill.net",
                                                               "uBlock Origin"));
  setting = ephy_web_extension_policy_lookup (policies, NULL, "uBlock Origin");
  g_assert_nonnull (setting);
  g_assert_cmpstr (setting->install_url, ==, "file:///tmp/ubo.xpi");

  /* Unknown and non-forced extensions are not force installed. */
  g_assert_false (ephy_web_extension_policy_is_force_installed (policies, "other@example.com", "Other"));
  g_assert_false (ephy_web_extension_policy_is_force_installed (policies, "blocked@example.com", "Blocked"));

  urls = ephy_web_extension_policy_get_forced_install_urls (policies);
  g_assert_cmpuint (urls->len, ==, 2);
  g_assert_true (g_ptr_array_find_with_equal_func (urls, "file:///tmp/kdbx.xpi", (GEqualFunc)g_str_equal, NULL));
  g_assert_true (g_ptr_array_find_with_equal_func (urls, "file:///tmp/ubo.xpi", (GEqualFunc)g_str_equal, NULL));
  g_assert_false (g_ptr_array_find_with_equal_func (urls, "file:///tmp/blocked.xpi", (GEqualFunc)g_str_equal, NULL));

  g_assert_cmpint (g_remove (path), ==, 0);
  g_assert_cmpint (g_rmdir (dir), ==, 0);
}

static void
test_ephy_policy_missing_file (void)
{
  g_autoptr (GHashTable) policies = NULL;
  g_autoptr (GPtrArray) urls = NULL;

  policies = ephy_web_extension_policy_load ("/nonexistent/ephy-policy-test/policies.json");
  g_assert_null (policies);
  g_assert_false (ephy_web_extension_policy_is_force_installed (NULL, "any@example.com", "Any"));
  g_assert_null (ephy_web_extension_policy_lookup (NULL, "any@example.com", "Any"));

  urls = ephy_web_extension_policy_get_forced_install_urls (NULL);
  g_assert_nonnull (urls);
  g_assert_cmpuint (urls->len, ==, 0);
}

static void
test_ephy_policy_invalid_json (void)
{
  g_autofree char *dir = g_dir_make_tmp ("ephy-policy-test-XXXXXX", NULL);
  g_autofree char *path = g_build_filename (dir, "policies.json", NULL);
  g_autoptr (GHashTable) policies = NULL;

  g_assert_nonnull (dir);
  g_assert_true (g_file_set_contents (path, "{ not json", -1, NULL));

  g_test_expect_message ("epiphany", G_LOG_LEVEL_WARNING, "*Failed to parse extension policies*");
  policies = ephy_web_extension_policy_load (path);
  g_assert_null (policies);
  g_test_assert_expected_messages ();

  g_assert_cmpint (g_remove (path), ==, 0);
  g_assert_cmpint (g_rmdir (dir), ==, 0);
}

static void
test_ephy_identity_manifest_identity_base (void)
{
  g_autofree char *base = NULL;

  base = ephy_webextension_manifest_get_identity_base (
    "{\"name\": \"fallback-name\", \"browser_specific_settings\": {\"gecko\": {\"id\": \"kdbx-keychain@nix-dev.link\"}}}",
    "guid");
  g_assert_cmpstr (base, ==, "kdbx-keychain@nix-dev.link");

  g_free (base);
  base = ephy_webextension_manifest_get_identity_base (
    "{\"name\": \"fallback-name\", \"applications\": {\"gecko\": {\"id\": \"mv2@example.org\"}}}",
    "guid");
  g_assert_cmpstr (base, ==, "mv2@example.org");

  g_free (base);
  base = ephy_webextension_manifest_get_identity_base (
    "{\"name\": \"fallback-name\"}", "guid");
  g_assert_cmpstr (base, ==, "fallback-name");

  g_free (base);
  base = ephy_webextension_manifest_get_identity_base ("not json", "guid");
  g_assert_cmpstr (base, ==, "guid");

  g_free (base);
  base = ephy_webextension_manifest_get_identity_base (NULL, "guid");
  g_assert_cmpstr (base, ==, "guid");
}

static void
test_ephy_identity_redirect_url_utils (void)
{
  g_autofree char *url = NULL;

  url = ephy_webextension_get_redirect_url ("kdbx-keychain@nix-dev.link", "dropbox");
  g_assert_cmpstr (url, ==, "https://4f24281bc0d1f998f9bc7aaf194f1b6713c641df.extensions.allizom.org/dropbox");
  g_clear_pointer (&url, g_free);

  url = ephy_webextension_get_redirect_url ("kdbx-keychain@nix-dev.link", "/dropbox");
  g_assert_cmpstr (url, ==, "https://4f24281bc0d1f998f9bc7aaf194f1b6713c641df.extensions.allizom.org/dropbox");
  g_clear_pointer (&url, g_free);

  url = ephy_webextension_get_redirect_url ("kdbx-keychain@nix-dev.link", NULL);
  g_assert_cmpstr (url, ==, "https://4f24281bc0d1f998f9bc7aaf194f1b6713c641df.extensions.allizom.org/");
}

int
main (int   argc,
      char *argv[])
{
  gboolean ret;

  g_test_init (&argc, &argv, NULL);

  if (!ephy_file_helpers_init (NULL, EPHY_FILE_HELPERS_TESTING_MODE | EPHY_FILE_HELPERS_ENSURE_EXISTS, NULL)) {
    g_debug ("Something wrong happened with ephy_file_helpers_init()");
    return -1;
  }

  g_test_add_func ("/lib/ephy-web-extension/invalid_command_parse", test_ephy_invalid_command_parse);
  g_test_add_func ("/lib/ephy-web-extension/csp/mv3-object", test_ephy_csp_mv3_object);
  g_test_add_func ("/lib/ephy-web-extension/csp/mv2-string", test_ephy_csp_mv2_string);
  g_test_add_func ("/lib/ephy-web-extension/csp/default", test_ephy_csp_default);
  g_test_add_func ("/lib/ephy-web-extension/manifest/metadata", test_ephy_manifest_metadata);
  g_test_add_func ("/lib/ephy-web-extension/manifest/browser-action-mv2", test_ephy_browser_action_mv2);
  g_test_add_func ("/lib/ephy-web-extension/manifest/action-mv3", test_ephy_action_mv3);
  g_test_add_func ("/lib/ephy-web-extension/manifest/managed-storage", test_ephy_managed_storage);
  g_test_add_func ("/lib/ephy-web-extension/manifest/managed-storage-missing", test_ephy_managed_storage_missing);
  g_test_add_func ("/lib/ephy-web-extension/identity/redirect-url", test_ephy_identity_redirect_url);
  g_test_add_func ("/lib/ephy-web-extension/identity/redirect-url-empty-path", test_ephy_identity_redirect_url_empty_path);
  g_test_add_func ("/lib/ephy-web-extension/identity/redirect-url-leading-slash", test_ephy_identity_redirect_url_leading_slash);
  g_test_add_func ("/lib/ephy-web-extension/identity/redirect-url-fallback", test_ephy_identity_redirect_url_fallback);
  g_test_add_func ("/lib/ephy-web-extension/identity/redirect-url-applications", test_ephy_identity_redirect_url_applications);
  g_test_add_func ("/lib/ephy-web-extension/identity/manifest-identity-base", test_ephy_identity_manifest_identity_base);
  g_test_add_func ("/lib/ephy-web-extension/identity/redirect-url-utils", test_ephy_identity_redirect_url_utils);
  g_test_add_func ("/lib/ephy-web-extension/rule_matches_uri", test_ephy_rule_matches_uri);
  g_test_add_func ("/lib/ephy-web-extension/policy/force-installed", test_ephy_policy_force_installed);
  g_test_add_func ("/lib/ephy-web-extension/policy/missing-file", test_ephy_policy_missing_file);
  g_test_add_func ("/lib/ephy-web-extension/policy/invalid-json", test_ephy_policy_invalid_json);

  ret = g_test_run ();

  return ret;
}
