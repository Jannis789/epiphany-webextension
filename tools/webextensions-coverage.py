#!/usr/bin/env python3
"""Estimate how much of the WebExtensions API surface this Epiphany fork covers.

The denominator is the machine-readable API inventory shipped in
`@mdn/browser-compat-data` (data.json, key `webextensions.api`). Every
namespace contributes its callable / listenable / observable members
(functions, events and properties, descending into the nested namespaces
`storage.{local,sync,session,managed}`, `devtools.*` and `privacy.*`).
Type definitions, enum constants and parameter sub-keys of functions are
ignored. Manifest V2 and Manifest V3 spellings that BCD lists separately
(`browserAction` / `action`, `userScripts_legacy` / `userScripts`) are kept
as separate members because BCD counts them separately.

The status of every member is taken from this repository's source code,
never from BCD: BCD describes what Chrome and Firefox support.

  implemented  a C handler or real JavaScript implementation exists
  stub         the member is declared in JavaScript, but either the call
               fails with `Not Implemented` (no C handler), the C handler is
               an explicit no-op, or the event is registered but never
               dispatched
  missing      not present in the fork at all

Usage:
    python3 tools/webextensions-coverage.py /path/to/bcd/data.json
"""
import json
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, "src", "webextension")
JS_DIR = os.path.join(ROOT, "embed", "web-process-extension")
JS_FILES = [
    os.path.join(JS_DIR, "resources", "js", "webextensions.js"),
    os.path.join(JS_DIR, "resources", "js", "webextensions-common.js"),
    os.path.join(JS_DIR, "ephy-webextension-common.c"),
]

# C API files whose `EphyWebExtensionApiHandler <table>[]` entries are routed
# through `api_handlers[]` in ephy-web-extension-manager.c.
API_FILE_TO_NAMESPACE = {
    "alarms.c": "alarms",
    "browseraction.c": "browserAction",
    "commands.c": "commands",
    "cookies.c": "cookies",
    "downloads.c": "downloads",
    "identity.c": "identity",
    "menus.c": "menus",
    "notifications.c": "notifications",
    "pageaction.c": "pageAction",
    "runtime.c": "runtime",
    "storage.c": "storage",
    "tabs.c": "tabs",
    "windows.c": "windows",
}

# ---------------------------------------------------------------------------
# Status annotations. Each entry is a member as spelled in BCD.
# ---------------------------------------------------------------------------

# Handlers backed by a real C implementation (verified against the handler
# tables parsed from src/webextension/api/*.c, or the special cases below).
REAL_HANDLERS = {
    "alarms": ["clear", "clearAll", "create", "get", "getAll"],
    "browserAction": ["setBadgeText", "setBadgeBackgroundColor"],
    "action": ["setBadgeText", "setBadgeBackgroundColor"],
    "commands": ["getAll", "reset", "update"],
    "cookies": ["get", "getAll", "getAllCookieStores", "remove", "set"],
    "downloads": ["download", "removeFile", "cancel", "open", "show",
                  "showDefaultFolder", "search", "erase"],
    "identity": ["launchWebAuthFlow"],
    "menus": ["create", "remove", "removeAll"],
    "notifications": ["create", "clear", "getAll", "update"],
    "pageAction": ["setIcon", "setTitle", "getTitle", "show", "hide"],
    "runtime": ["getBrowserInfo", "getPlatformInfo", "openOptionsPage",
                "sendMessage", "connect"],
    "storage": ["local.set", "local.get", "local.remove", "local.clear",
                "sync.set", "sync.get", "sync.remove", "sync.clear",
                "session.set", "session.get", "session.remove", "session.clear",
                "managed.get", "managed.set", "managed.remove", "managed.clear"],
    "tabs": ["executeScript", "sendMessage", "create", "query", "insertCSS",
             "remove", "removeCSS", "get", "getZoom", "setZoom", "update",
             "reload"],
    "windows": ["get", "getCurrent", "getLastFocused", "getAll", "create",
                "remove"],
}

# Handlers that exist in C but are explicit no-ops
# (`browseraction_handler_unsupported`).
NOOP_HANDLERS = {
    "browserAction": ["setBadgeTextColor", "setIcon", "setTitle"],
    "action": ["setBadgeTextColor", "setIcon", "setTitle"],
}

# Real JavaScript / common-API implementations that do not go through a
# handler table in api/*.c (verified by identifier in JS_FILES).
REAL_JS_APIS = {
    "extension": ["getURL", "getViews", "getBackgroundPage", "lastError"],
    "identity": ["getRedirectURL"],
    "i18n": ["getMessage", "getUILanguage"],
    "runtime": ["getURL", "getManifest", "getBackgroundPage", "lastError",
                "onMessage", "onConnect"],
}

# Events dispatched from C (verified by the quoted event name in the C
# sources under src/webextension/).
REAL_EVENTS = {
    "alarms": ["onAlarm"],
    "browserAction": ["onClicked"],
    "action": ["onClicked"],
    "commands": ["onCommand"],
    "downloads": ["onCreated", "onChanged", "onErased"],
    "menus": ["onClicked"],
    "notifications": ["onClicked", "onButtonClicked"],
    "pageAction": ["onClicked"],
    "storage": ["onChanged"],
    "tabs": ["onActivated", "onCreated", "onRemoved", "onUpdated"],
    "webNavigation": ["onCommitted"],
    "webRequest": ["onBeforeRequest"],
    "windows": ["onCreated", "onRemoved"],
}

# Members routed to a special handler outside the table parser
# (`webRequest.handlerBehaviorChanged` in api/webrequest.c).
REAL_SPECIAL = {"webRequest.handlerBehaviorChanged"}

# JS wrappers that exist but fail with `Not Implemented` (no C handler), or
# getCurrent() returning undefined.
STUB_FUNCTIONS = {
    "downloads": ["pause", "resume", "getFileIcon"],
    "menus": ["update"],
    "permissions": ["contains", "getAll", "remove", "request"],
    "runtime": ["connectNative", "sendNativeMessage", "setUninstallURL"],
    "storage": ["session.setAccessLevel"],
    "tabs": ["getCurrent"],
    "windows": ["update"],
}

# Events registered in JS but never dispatched.
STUB_EVENTS = {
    "cookies": ["onChanged"],
    "notifications": ["onClosed", "onShown"],
    "permissions": ["onAdded", "onRemoved"],
    "runtime": ["onStartup", "onInstalled", "onUpdateAvailable",
                "onMessageExternal"],
    "tabs": ["onAttached", "onDetached", "onHighlighted", "onMoved",
             "onZoomChange", "onReplaced"],
    "webNavigation": ["onBeforeNavigate", "onDOMContentLoaded", "onCompleted",
                      "onErrorOccurred", "onCreatedNavigationTarget",
                      "onReferenceFragmentUpdated", "onHistoryStateUpdated"],
    "webRequest": ["onBeforeSendHeaders", "onSendHeaders", "onHeadersReceived",
                   "onAuthRequired", "onBeforeRedirect", "onResponseStarted",
                   "onCompleted", "onErrorOccurred"],
    "windows": ["onFocusChanged"],
}


def load_inventory(path):
    with open(path, encoding="utf-8") as fh:
        data = json.load(fh)
    api = data["webextensions"]["api"]
    sub = {
        "devtools": {"inspectedWindow", "network", "panels"},
        "privacy": {"network", "services", "websites"},
        "storage": {"local", "sync", "session", "managed"},
    }

    def members(obj, prefix, parent):
        out = []
        for key, value in sorted(obj.items()):
            if key == "__compat" or not isinstance(value, dict):
                continue
            if not key[0].islower():
                continue  # types and enum constants
            if parent in sub and key in sub[parent]:
                out += members(value, prefix + key + ".", parent)
            else:
                out.append(prefix + key)
        return out

    return {ns: members(api[ns], ns + ".", ns) for ns in sorted(api)}


def parse_c_handlers():
    tables = {}
    for filename, ns in API_FILE_TO_NAMESPACE.items():
        path = os.path.join(SRC, "api", filename)
        text = open(path, encoding="utf-8").read()
        handlers = {}
        for match in re.finditer(
                r"EphyWebExtensionApiHandler\s+\w+\[\]\s*=\s*\{(.*?)\n\};",
                text, re.S):
            for name, func in re.findall(
                    r'\{\s*"([^"]+)"\s*,\s*(\w+)\s*\}', match.group(1)):
                handlers[name] = func
        tables[ns] = handlers
    return tables


def c_sources():
    out = []
    for dirpath, _dirs, files in os.walk(SRC):
        for name in files:
            if name.endswith(".c"):
                out.append(open(os.path.join(dirpath, name), encoding="utf-8").read())
    return "\n".join(out)


def js_sources():
    return "\n".join(open(path, encoding="utf-8").read() for path in JS_FILES)


def expand(grouped):
    out = set()
    for ns, members in grouped.items():
        for member in members:
            out.add(f"{ns}.{member}")
    return out


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    inventory = load_inventory(sys.argv[1])
    tables = parse_c_handlers()
    c_text = c_sources()
    js_text = js_sources()

    real = expand(REAL_HANDLERS) | expand(REAL_JS_APIS) | expand(REAL_EVENTS) | REAL_SPECIAL
    stub = expand(NOOP_HANDLERS) | expand(STUB_FUNCTIONS) | expand(STUB_EVENTS)

    all_members = {m for members in inventory.values() for m in members}
    errors = []
    for member in sorted(real | stub):
        if member not in all_members:
            errors.append(f"annotation is not in BCD inventory: {member}")
    for member in sorted(real & stub):
        errors.append(f"annotated both implemented and stub: {member}")

    # The MV3 `action` namespace is a JavaScript alias of `browserAction`
    # (see the comment in webextensions.js) and is dispatched through the
    # same C handlers and events.
    def source_ns(ns):
        return "browserAction" if ns == "action" else ns

    # Cross-check the annotations against the source.
    for ns, members in REAL_HANDLERS.items():
        for member in members:
            if tables.get(source_ns(ns), {}).get(member) is None:
                errors.append(f"real handler not found in C table: {ns}.{member}")
    for ns, members in NOOP_HANDLERS.items():
        for member in members:
            func = tables.get(source_ns(ns), {}).get(member, "")
            if "unsupported" not in func:
                errors.append(f"no-op handler not found in C table: {ns}.{member}")
    for ns, members in STUB_FUNCTIONS.items():
        for member in members:
            if tables.get(ns, {}).get(member) is not None and ns != "storage":
                errors.append(f"stub function has a C handler: {ns}.{member}")
            if member.split(".")[-1] not in js_text:
                errors.append(f"stub function not declared in JS: {ns}.{member}")
    for member in sorted(expand(REAL_JS_APIS)):
        leaf = member.split(".")[-1]
        if leaf not in js_text and leaf not in c_text:
            errors.append(f"JS/global implementation not found: {member}")
    # Event names appear as quoted strings (emit sites) or inside injected
    # JavaScript / `._emit` calls, so a substring check is intentional.
    for ns, members in REAL_EVENTS.items():
        for member in members:
            if f"{source_ns(ns)}.{member}" not in c_text:
                errors.append(f"real event not dispatched in C: {ns}.{member}")
    for ns, members in STUB_EVENTS.items():
        for member in members:
            if f"{ns}.{member}" in c_text:
                errors.append(f"stub event is dispatched in C: {ns}.{member}")
            if member not in js_text:
                errors.append(f"stub event not declared in JS: {ns}.{member}")
    if errors:
        for error in errors:
            print("ERROR:", error, file=sys.stderr)
        sys.exit(1)

    missing = all_members - real - stub
    total = len(all_members)
    implemented_ns = sorted({m.split(".")[0] for m in real})
    print(f"BCD namespaces: {len(inventory)}")
    print(f"BCD members:    {total}")
    print(f"implemented:    {len(real)} ({100 * len(real) / total:.1f}%)")
    print(f"stub:           {len(stub)} ({100 * len(stub) / total:.1f}%)")
    print(f"missing:        {len(missing)} ({100 * len(missing) / total:.1f}%)")
    print(f"namespaces with at least one implemented member: "
          f"{len(implemented_ns)}/{len(inventory)} "
          f"({100 * len(implemented_ns) / len(inventory):.1f}%)")
    print()
    print(f"{'namespace':26s} {'members':>7s} {'impl':>5s} {'stub':>5s} {'miss':>5s}")
    for ns in sorted(inventory):
        members = inventory[ns]
        r = sum(1 for m in members if m in real)
        s = sum(1 for m in members if m in stub)
        if r or s:
            miss = len(members) - r - s
            print(f"{ns:26s} {len(members):7d} {r:5d} {s:5d} {miss:5d}")


if __name__ == "__main__":
    main()
