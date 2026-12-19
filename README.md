# GNOME Web (Epiphany) — WebExtensions fork

This repository is a fork of [GNOME Web (Epiphany)](https://gitlab.gnome.org/GNOME/epiphany),
the GNOME browser built on [WebKitGTK](https://webkitgtk.org/). It is based on
upstream commit
[`5496b77897c8415030d7cf5951b0ee2c94fe9419`](https://gitlab.gnome.org/GNOME/epiphany/-/commit/5496b77897c8415030d7cf5951b0ee2c94fe9419)
(2026-12-15) and carries a set of patches that extend upstream's experimental
WebExtensions implementation.

The fork exists for one practical purpose: running two specific browser
extensions in Epiphany.

* **[uBlock Origin](https://github.com/gorhill/uBlock)** — content blocker.
  It relies on blocking `webRequest.onBeforeRequest`, `storage`, `tabs`,
  `menus`, `notifications` and `runtime` message passing.
* **[KDBX Keychain](https://github.com/Jannis789/kdbx-keychain-extension)** —
  KeePass (KDBX) password manager extension. It additionally relies on
  `chrome.identity` (Dropbox OAuth), native messaging (keyfile retrieval) and
  `chrome.scripting` (some of which are still missing, see
  [Known gaps](#known-gaps-in-webextensions-support)).

The fork is maintained for a private NixOS setup and is **not** an official
GNOME project. Please report Epiphany bugs upstream; do not expect the GNOME
project to support this fork.

## Project status and provenance

This fork is a work in progress. Large parts of it were written with AI
assistance and reviewed and tested only to a limited extent — it is, in the
blunt words of the original author, a somewhat sloppy "vibe-coded" patch set
with the rough edges that implies. Treat the WebExtensions support as
experimental and do not rely on it for security-sensitive browsing or for
extension isolation.

Upstream Epiphany describes its own WebExtensions implementation in equally
clear terms:

> This is an experimental implementation of WebExtensions. […] It is a work in
> progress and should be assumed insecure, incomplete, and full of issues for
> now.

— [`src/webextension/README.md`, upstream](https://gitlab.gnome.org/GNOME/epiphany/-/blob/5496b77897c8415030d7cf5951b0ee2c94fe9419/src/webextension/README.md)

## What this fork adds

Relative to the upstream commit above, the fork adds (see `git log` for the
individual, mostly one-feature-per-commit changes):

* **Blocking `webRequest.onBeforeRequest`** — interception and blocking
  verdicts via a Unix socket, which is what uBlock Origin needs to block
  requests.
* **`runtime.connect()` and Port messaging** — including `runtime.Port`,
  background/extension-view routing, and lifecycle events
  (`runtime.onStartup`, `runtime.onInstalled`).
* **Manifest V3 `action`** — the fork accepts the MV3 `action` manifest key
  (previously only MV2 `browser_action` was parsed) and exposes
  `browser.action` / `chrome.action` as an alias of `browserAction`.
* **`storage.session` and `storage.onChanged`**.
* **Read-only `storage.managed`** — loaded from
  `<config dir>/managed-storage/<browser_specific_settings.gecko.id>.json`
  (for example `~/.config/epiphany/managed-storage/kdbx-keychain@nix-dev.link.json`).
  Missing or invalid files yield an empty storage area. Writes fail with
  "Managed storage is read-only".
* **Tab/navigation events** — `tabs.onCreated`, `tabs.onRemoved`,
  `tabs.onActivated`, `tabs.onUpdated` and `webNavigation.onCommitted`
  (main frame), plus various smaller content-script and manifest fixes.

## Known gaps in WebExtensions support

The gap list below is derived from direct inspection of the source code —
the only source that is guaranteed to reflect what is actually implemented.
Prose documentation and issue trackers are used only as supplementary context
and are explicitly marked where they are stale.

1. **This fork's source tree** (primary evidence), at commit
   [`bf74e26ea05f0f6420574d901ec3146185d29bff`](https://github.com/Jannis789/epiphany-webextension/commit/bf74e26ea05f0f6420574d901ec3146185d29bff),
   compared against its upstream base commit
   [`5496b77897c8415030d7cf5951b0ee2c94fe9419`](https://gitlab.gnome.org/GNOME/epiphany/-/commit/5496b77897c8415030d7cf5951b0ee2c94fe9419):
   * `src/webextension/ephy-web-extension-manager.c` — `api_handlers[]` is the
     exhaustive list of API namespaces routed to C handlers; messages for
     unknown namespaces are answered with `Not Implemented`, and
     `content_scripts_handle_user_message()` defines the content-script
     allowlist.
   * `src/webextension/api/*.c` — per-API handler tables; a method absent from
     these tables fails with `Not Implemented`.
   * `embed/web-process-extension/resources/js/webextensions.js` and
     `webextensions-common.js` — the JavaScript API surface injected into
     extension pages and content scripts.
   * `src/webextension/ephy-web-extension.c` — manifest parsing (including
     `background` handling and the fork's `action`/`managed-storage` changes).
   * `src/webextension/api/browseraction.c` — implemented badge handlers and
     the explicit `browseraction_handler_unsupported` no-ops.

   The key statements can be reproduced directly in the checkout, e.g.
   `grep -n 'api_handlers\[\]' -A15 src/webextension/ephy-web-extension-manager.c`,
   `grep -n 'runtime_async_handlers\[\]' -A10 src/webextension/api/runtime.c`,
   or
   `grep -rn 'identity\|scripting' src/webextension embed/web-process-extension/resources/js`.
2. **KDBX Keychain source** (the extension this fork targets), at commit
   [`2698c7d142c6367a6c3e61b73806948ae001a92d`](https://github.com/Jannis789/kdbx-keychain-extension/commit/2698c7d142c6367a6c3e61b73806948ae001a92d):
   * `packages/extension/dist/firefox/manifest.json` — declares permissions
     `identity`, `nativeMessaging`, `scripting`, `storage`, `alarms`, etc.
   * `packages/extension/src/features/sync/oauth.ts` — calls
     `chrome.identity.getRedirectURL()` and
     `chrome.identity.launchWebAuthFlow()`.
   * `packages/extension/src/features/unlock/native-keyfile.ts` — calls
     `chrome.runtime.connectNative('kdbx_keychain_keyfile')` and expects a
     synchronous Port with `onMessage`, `onDisconnect` and `postMessage`.
   * `packages/extension/src/platform/tabs.ts` — calls
     `chrome.scripting.executeScript()` guarded by a `typeof` check.
3. **API contract reference: MDN WebExtensions API** —
   <https://developer.mozilla.org/en-US/docs/Mozilla/Add-ons/WebExtensions/API>.
   MDN is Mozilla's documentation of the WebExtensions API (and is the
   reference upstream Epiphany itself links to in
   `src/webextension/README.md`). It is documentation, not a formal
   specification; there is no complete W3C standard for WebExtensions, so MDN
   plus the concrete behaviour of Chrome/Firefox is the de facto contract for
   the method signatures cited below.
4. **Upstream Epiphany documentation and tracker — context only, partly
   stale**:
   * [`src/webextension/README.md`](https://gitlab.gnome.org/GNOME/epiphany/-/blob/5496b77897c8415030d7cf5951b0ee2c94fe9419/src/webextension/README.md) —
     upstream's own statement that the implementation is experimental,
     insecure and incomplete. Its per-API lists already lag behind upstream's
     own code (for example it lists `browserAction` as having only
     `onClicked`, although `api/browseraction.c` implements `setBadgeText` and
     `setBadgeBackgroundColor`, and it says sync storage is not implemented,
     although `api/storage.c` has `sync.*` handlers).
   * [#1795 "WebExtensions: Tracker for JavaScript APIs"](https://gitlab.gnome.org/GNOME/epiphany/-/work_items/1795) —
     per-API status table (❌ / ⭕ / ✅). Last updated 2024-07-25, well before
     the base commit, so it is kept only as historical context and not as
     evidence for any current gap.
   * [#2559 "Support web extensions with manifest_version 3"](https://gitlab.gnome.org/GNOME/epiphany/-/work_items/2559) —
     upstream's MV3 tracking issue.

### Gaps relevant to the two target extensions

- [ ] **`chrome.identity` — `getRedirectURL()`, `launchWebAuthFlow()`** —
  **Not implemented.** No `api/identity.c`, no `browser.identity` object in JS,
  no `identity` entry in `api_handlers[]`. KDBX Keychain cannot start Dropbox
  OAuth or re-authorize; reading `chrome.identity.getRedirectURL('dropbox')`
  throws.
  *Sources:* fork source (no `api/identity.c`, no `identity` entry in
  `api_handlers[]`, no `browser.identity` in the JS files); KDBX Keychain
  `manifest.json` permission `identity` and `oauth.ts`
  (`dropboxRedirectUri`, `launchWebAuthFlow`); MDN
  [`identity`](https://developer.mozilla.org/en-US/docs/Mozilla/Add-ons/WebExtensions/API/identity),
  [`identity.getRedirectURL()`](https://developer.mozilla.org/en-US/docs/Mozilla/Add-ons/WebExtensions/API/identity/getRedirectURL),
  [`identity.launchWebAuthFlow()`](https://developer.mozilla.org/en-US/docs/Mozilla/Add-ons/WebExtensions/API/identity/launchWebAuthFlow).
- [ ] **Native messaging — `runtime.connectNative()`, `runtime.sendNativeMessage()`** —
  **Not implemented.** JS wrappers exist (`webextensions.js`), but they call
  `ephy_message()` and have no handler in `runtime_async_handlers[]`
  (`api/runtime.c`), so calls fail with `Not Implemented`. There is no
  native-host manifest lookup, no stdio framing, and the stub returns a Promise
  instead of the synchronous `Port` that `connectNative()` must return. KDBX
  Keychain cannot query its `kdbx_keychain_keyfile` native host;
  keyfile-based unlock fails (the extension's 3000 ms timeout expires).
  *Sources:* fork source (`webextensions.js` wrappers;
  `runtime_async_handlers[]` in `api/runtime.c` lacks both methods); KDBX
  Keychain `manifest.json` permission `nativeMessaging` and
  `native-keyfile.ts` (`fetchKeyfileViaNative`); MDN
  [`runtime.connectNative()`](https://developer.mozilla.org/en-US/docs/Mozilla/Add-ons/WebExtensions/API/runtime/connectNative),
  [`runtime.sendNativeMessage()`](https://developer.mozilla.org/en-US/docs/Mozilla/Add-ons/WebExtensions/API/runtime/sendNativeMessage).
- [ ] **`chrome.scripting` — `executeScript()`** — **Not implemented.** No
  `api/scripting.c`, no `browser.scripting` object. Only the Manifest V2
  `tabs.executeScript` exists (`api/tabs.c`). KDBX Keychain feature-detects
  `chrome.scripting.executeScript` and silently skips injecting `content.js`
  into an existing tab; the following `tabs.sendMessage` then fails.
  *Sources:* fork source (no `api/scripting.c`, no `browser.scripting` in
  the JS files; only `tabs.executeScript` in `api/tabs.c`); KDBX Keychain
  `manifest.json` permission `scripting` and `tabs.ts`
  (`ensureContentScript`); MDN
  [`scripting`](https://developer.mozilla.org/en-US/docs/Mozilla/Add-ons/WebExtensions/API/scripting),
  [`scripting.executeScript()`](https://developer.mozilla.org/en-US/docs/Mozilla/Add-ons/WebExtensions/API/scripting/executeScript).
- [ ] **`action` / `browserAction` icon, title and badge colour** —
  **Partially implemented.** The fork adds the MV3 `action` alias;
  `setBadgeText()` and `setBadgeBackgroundColor()` change the badge.
  `setIcon()`, `setTitle()` and `setBadgeTextColor()` are explicit no-ops that
  return success without rendering anything; values are global, not per-tab.
  Extensions that change their toolbar icon, tooltip or badge text colour see
  no visual effect.
  *Sources:* fork `api/browseraction.c`
  (`browseraction_handler_unsupported`, and the comment noting per-tab
  values are not tracked); MDN
  [`action`](https://developer.mozilla.org/en-US/docs/Mozilla/Add-ons/WebExtensions/API/action),
  [`action.setIcon()`](https://developer.mozilla.org/en-US/docs/Mozilla/Add-ons/WebExtensions/API/action/setIcon),
  [`action.setTitle()`](https://developer.mozilla.org/en-US/docs/Mozilla/Add-ons/WebExtensions/API/action/setTitle).

### General WebExtensions gaps

- [ ] **API namespaces without any C handler.** `api_handlers[]` dispatches only
  13 namespaces: `alarms`, `browserAction` (plus the fork's `action` alias),
  `commands`, `cookies`, `downloads`, `menus`, `notifications`, `pageAction`,
  `runtime`, `storage`, `tabs`, `webRequest` and `windows`. Calls to any other
  namespace implemented on MDN — e.g. `bookmarks`, `history`, `identity`,
  `permissions`, `scripting`, `sessions`, `declarativeNetRequest` — return
  `Not Implemented`. The stale upstream tracker also marks most of them ❌.
- [ ] **Declared in JavaScript but missing in C.** `permissions.*` (the whole
  namespace), `downloads.pause()`, `downloads.resume()`,
  `downloads.getFileIcon()`, `menus.update()`, `windows.update()` and
  `runtime.setUninstallURL()` have JS wrappers in `webextensions.js` but no
  handler in the corresponding C table, so they fail with `Not Implemented`.
- [ ] **Events are incomplete.** `webNavigation` only dispatches `onCommitted`
  for the main frame; the other `webNavigation` events are placeholder
  listeners. `tabs` dispatches only `onCreated`, `onRemoved`, `onActivated` and
  `onUpdated`; the remaining tab events are placeholders. `webRequest` only
  wires `onBeforeRequest` (this fork's addition); the other `webRequest` events
  accept listeners but are not dispatched, and `filterResponseData` is
  intentionally not defined.
- [ ] **Content scripts have a restricted API allowlist.**
  `content_scripts_handle_user_message()` in
  `src/webextension/ephy-web-extension-manager.c` only permits
  `runtime.sendMessage`, `runtime._sendMessageReply`, the runtime Port
  methods and `storage.*` from content-script worlds. Every other call from a
  content script (for example `tabs.*`) is rejected with `Permission Denied`.
- [ ] **Manifest V3 is only partially handled.** Manifests with
  `manifest_version: 3` load, but background service workers
  (`background.service_worker`) are not parsed — only `background.page` and
  `background.scripts` work. Upstream's tracking issue for MV3 is
  [#2559](https://gitlab.gnome.org/GNOME/epiphany/-/work_items/2559).
- [ ] **Everything else upstream marks as incomplete** still applies, including
  Epiphany's single cookie store, non-persistent download IDs, menus not shown
  in extension views and limited i18n support (see upstream
  `src/webextension/README.md`).

## Building from source

A Nix development shell is included (`shell.nix`, added by this fork):

```sh
nix-shell shell.nix
meson setup build
ninja -C build
ninja -C build test
```

The full upstream build and install instructions are in the
[upstream README](https://gitlab.gnome.org/GNOME/epiphany/-/blob/main/README.md);
the upstream project also publishes Flatpak builds.

## License and upstream

This fork remains licensed under the GNU General Public License, version 3 or
later, like upstream GNOME Web (see `COPYING`). GNOME Web, Epiphany and the
GNOME project are trademarks and projects of the GNOME Foundation; this fork is
independent of them.
