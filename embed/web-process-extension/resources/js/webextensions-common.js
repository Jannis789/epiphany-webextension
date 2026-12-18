'use strict';

/* WebKitGTK does not implement requestIdleCallback. Some extensions
 * (e.g. uBlock Origin) use it unconditionally, so provide a minimal
 * polyfill that runs callbacks on the next timer tick. */
if (typeof self.requestIdleCallback !== 'function') {
    self.requestIdleCallback = function (callback) {
        return setTimeout(function () {
            callback({didTimeout: false, timeRemaining: function () { return 0; }});
        }, 0);
    };
    self.cancelIdleCallback = function (handle) {
        clearTimeout(handle);
    };
}

/* Firefox content scripts can access the page's main world through
 * self.wrappedJSObject (an XPCOM feature). WebKit's isolated worlds have no
 * such bridge, but they share the DOM with the page, so a synchronous
 * <script> element round-trip through a data attribute can evaluate an
 * expression in the main world and serialize the result back. uBlock
 * Origin's scriptlet injector relies on this to verify that its main-world
 * injection succeeded. */
if (typeof self.wrappedJSObject === 'undefined' &&
    location.protocol !== 'ephy-webextension:') {
    const ephy_wjo_evaluate = function (expression) {
        const marker = 'data-ephy-wjo-' + Math.random ().toString (36).slice (2);
        const root = document.documentElement;
        const script = document.createElement ('script');
        let raw;

        if (!root)
            return undefined;

        try {
            script.textContent = '(function(){' +
                'var d=document.documentElement;' +
                'try{' +
                'var v=(' + expression + ');' +
                'var r;' +
                'if(v===undefined){r="u";}' +
                'else if(v===null){r="n";}' +
                'else{try{r="v"+JSON.stringify(v);}catch(e){r="o";}}' +
                'd.setAttribute(' + JSON.stringify (marker) + ',r);' +
                '}catch(e){d.setAttribute(' + JSON.stringify (marker) + ',"e");}' +
                '})();';
            (document.head || document.documentElement).appendChild (script);
        } catch (e) {
            return undefined;
        }

        if (script.parentNode)
            script.remove ();
        script.textContent = '';

        raw = root.getAttribute (marker);
        root.removeAttribute (marker);
        if (typeof raw !== 'string' || raw.length === 0)
            return undefined;
        switch (raw[0]) {
        case 'n':
            return null;
        case 'v':
            try {
                return JSON.parse (raw.slice (1));
            } catch (e) {
                return undefined;
            }
        default:
            return undefined;
        }
    };

    self.wrappedJSObject = new Proxy (Object.create (null), {
        get: function (target, prop) {
            if (typeof prop !== 'string')
                return undefined;
            return ephy_wjo_evaluate ('self[' + JSON.stringify (prop) + ']');
        },
        set: function (target, prop, value) {
            let json;
            if (typeof prop !== 'string')
                return false;
            try {
                json = JSON.stringify (value);
            } catch (e) {
                return false;
            }
            ephy_wjo_evaluate ('(self[' + JSON.stringify (prop) + ']=' + json + ')');
            return true;
        },
        deleteProperty: function (target, prop) {
            if (typeof prop !== 'string')
                return false;
            ephy_wjo_evaluate ('(delete self[' + JSON.stringify (prop) + '])');
            return true;
        },
        has: function (target, prop) {
            if (typeof prop !== 'string')
                return false;
            return ephy_wjo_evaluate ('(' + JSON.stringify (prop) + ' in self)') === true;
        },
    });
}

window.browser = {};

class EphyEventListener {
    #listeners = [];

    addListener (cb) {
        this.#listeners.push({callback: cb});
    }

    removeListener (cb) {
        this.#listeners = this.#listeners.filter(l => l.callback !== cb);
    }

    hasListener (cb) {
        return !!this.#listeners.find(l => l.callback === cb);
    }

    /* Note: these are intentionally public. The UI process dispatches
     * events by evaluating `window.browser.<event>._emit(...)` in the
     * extension views, which cannot reach private class methods. */
    _emit (...data) {
        for (const listener of this.#listeners)
            listener.callback (...data);
    }

    _emit_with_reply (message, sender, message_guid) {
        let handled = false;
        const reply_callback = function (reply_message) {
            ephy_message ('runtime._sendMessageReply', [message_guid, reply_message]).catch(error_message => {
                console.error(error_message);
            });
        };

        for (const listener of this.#listeners) {
            const ret = listener.callback (message, sender, reply_callback);
            if (typeof ret === 'object' && typeof ret.then === 'function') {
                /* FIXME: I'm very unsure about this behavior. Extensions such as Dark Reader
                 * will have multiple handlers and by listening to extra promises they will
                 * complete the response early. */
                if (handled)
                    continue;
                ret.then(x => { reply_callback(x); }).catch(x => { reply_callback(); });
                handled = true;
            } else if (ret === true) {
                // We expect listener.callback to call `reply_callback`.
                handled = true;
            }
        }

        return handled;
    }
}

/* Match a WebExtension match pattern (https://developer.mozilla.org/en-US/docs/Mozilla/Add-ons/WebExtensions/Match_patterns)
 * against a URL. Only the subset needed by webRequest filters is supported. */
function ephy_match_pattern (pattern, url) {
    if (typeof pattern !== 'string' || typeof url !== 'string')
        return false;
    if (pattern === '<all_urls>')
        return /^(https?|wss?|ftp|file):/i.test (url);

    const match = /^(\*|[a-zA-Z][a-zA-Z0-9+.-]*):\/\/([^/]*)(\/.*)$/.exec (pattern);
    if (!match)
        return false;

    let parsed;
    try {
        parsed = new URL (url);
    } catch (e) {
        return false;
    }

    const patternScheme = match[1];
    const urlScheme = parsed.protocol.replace (/:$/, '');
    if (patternScheme === '*') {
        if (!['http', 'https', 'ws', 'wss'].includes (urlScheme))
            return false;
    } else if (patternScheme !== urlScheme) {
        return false;
    }

    const patternHost = match[2];
    if (patternHost !== '*') {
        const hostname = parsed.hostname;
        if (patternHost.startsWith ('*.')) {
            const base = patternHost.slice (2);
            if (hostname !== base && !hostname.endsWith ('.' + base))
                return false;
        } else if (patternHost.includes ('*')) {
            const re = new RegExp ('^' + patternHost.split ('*').map (s => s.replace (/[.+?^${}()|[\]\\]/g, '\\$&')).join ('[^/]*') + '$');
            if (!re.test (hostname))
                return false;
        } else if (hostname !== patternHost) {
            return false;
        }
    }

    const patternPath = match[3];
    const pathRe = new RegExp ('^' + patternPath.split ('*').map (s => s.replace (/[.+?^${}()|[\]\\]/g, '\\$&')).join ('.*') + '$');
    return pathRe.test (parsed.pathname + parsed.search);
}

/* Event object for browser.webRequest.*. Listeners are registered with a
 * filter ({urls, types}) and an extraInfoSpec (e.g. ['blocking']). */
class EphyWebRequestEvent {
    #listeners = [];
    #name;

    constructor (name) {
        this.#name = name;
    }

    addListener (callback, filter, extraInfoSpec) {
        if (typeof callback !== 'function')
            return;
        this.#listeners.push ({
            callback: callback,
            filter: filter || {},
            extraInfoSpec: Array.isArray (extraInfoSpec) ? extraInfoSpec : [],
        });
    }

    removeListener (callback) {
        this.#listeners = this.#listeners.filter (l => l.callback !== callback);
    }

    hasListener (callback) {
        return !!this.#listeners.find (l => l.callback === callback);
    }

    _matches (listener, details) {
        const filter = listener.filter || {};
        if (Array.isArray (filter.types) && filter.types.length > 0) {
            if (!filter.types.includes (details.type))
                return false;
        }
        if (Array.isArray (filter.urls) && filter.urls.length > 0) {
            if (!filter.urls.some (pattern => ephy_match_pattern (pattern, details.url)))
                return false;
        }
        return true;
    }

    _emit (details) {
        for (const listener of this.#listeners.slice ()) {
            if (this._matches (listener, details))
                listener.callback (details);
        }
    }

    /* Synchronous dispatch used for blocking onBeforeRequest. Returns a
     * JSON string describing the combined verdict, or '' if allowed. */
    _dispatchBlocking (details) {
        let cancel = false;
        let redirectUrl = undefined;
        for (const listener of this.#listeners.slice ()) {
            if (!this._matches (listener, details))
                continue;
            let result;
            try {
                result = listener.callback (details);
            } catch (e) {
                console.error (`webRequest.${this.#name} listener threw:`, e);
                continue;
            }
            if (!result || typeof result !== 'object' || typeof result.then === 'function')
                continue;
            if (result.cancel === true) {
                cancel = true;
            } else if (typeof result.redirectUrl === 'string' && result.redirectUrl.length > 0) {
                redirectUrl = result.redirectUrl;
            }
        }
        if (cancel)
            return JSON.stringify ({cancel: true});
        if (redirectUrl !== undefined)
            return JSON.stringify ({redirectUrl: redirectUrl});
        return '';
    }
}

const ephy_message = function (fn, args) {
    let callback;

    args = args || [];

    // This is a `chrome` callback based API.
    if (args.length > 0 && typeof args[args.length - 1] === 'function')
        callback = args.pop ();

    return new Promise (function (resolve, reject) {
        const resolve_wrapper = function (x) {
            window.browser.extension.lastError = null;
            if (callback !== undefined)
                callback (x);
            resolve (x);
        };
        const reject_wrapper = function (x) {
            if (callback !== undefined) {
                window.browser.extension.lastError = new Error(x);
                callback ();
                return;
            }
            reject(x);
        };

        ephy_send_message (fn, args, resolve_wrapper, reject_wrapper);
    });
};

/* runtime.Port support.
 *
 * `browser.runtime.connect()` creates a long-lived message channel used by
 * extensions for their internal messaging (e.g. uBlock Origin's popup
 * communicates with its background page exclusively over ports). The port
 * id is generated here so that connect() can return the Port synchronously;
 * the UI process routes messages between the two ends of a port. */
const ephy_ports = new Map ();

class EphyPort {
    constructor (descriptor) {
        this._ephy_port_id = descriptor.port_id;
        this._ephy_disconnected = false;
        /* Messages posted before the UI process registered the port. */
        this._ephy_pending = descriptor.pending || null;
        this.name = descriptor.name || '';
        this.sender = descriptor.sender;
        this.onMessage = new EphyEventListener ();
        this.onDisconnect = new EphyEventListener ();
    }

    postMessage (message) {
        if (this._ephy_disconnected)
            return;
        if (this._ephy_pending !== null) {
            this._ephy_pending.push (message);
            return;
        }
        ephy_message ('runtime._portPostMessage', [this._ephy_port_id, message]).catch (() => {});
    }

    disconnect () {
        if (this._ephy_disconnected)
            return;
        this._ephy_disconnected = true;
        ephy_ports.delete (this._ephy_port_id);
        ephy_message ('runtime._portDisconnect', [this._ephy_port_id]).catch (() => {});
        this.onDisconnect._emit (this);
    }
}

window.browser.runtime = {
    getURL: function (args) { return window.browser.extension.getURL(args); },
    getManifest: function () { return window.browser.extension.getManifest(); },
    onMessage: new EphyEventListener (),
    onConnect: new EphyEventListener (),
    /* Lifecycle events. Epiphany never dispatches these, but extensions
     * commonly register listeners for them unconditionally. */
    onStartup: new EphyEventListener (),
    onInstalled: new EphyEventListener (),
    onUpdateAvailable: new EphyEventListener (),
    sendMessage: function (...args) {
        return ephy_message ('runtime.sendMessage', args);
    },
    connect: function (...args) {
        /* Only the {name} property of connectInfo is supported. */
        const connectInfo = (args.length > 0 && args[0] !== null && typeof args[0] === 'object')
            ? args[0] : {};
        const port_id = 'ephy-port-' + Math.random ().toString (36).slice (2) +
            Date.now ().toString (36);
        const port = new EphyPort ({ port_id: port_id, name: connectInfo.name || '', pending: [] });

        ephy_ports.set (port_id, port);
        ephy_message ('runtime.connect', [{ port_id: port_id, name: port.name }]).then (() => {
            const pending = port._ephy_pending;
            port._ephy_pending = null;
            if (!pending || port._ephy_disconnected)
                return;
            for (const message of pending)
                port.postMessage (message);
        }).catch (() => {
            /* No background page to connect to: behave like browsers and
             * disconnect the port. */
            port.disconnect ();
        });

        return port;
    },
    lastError: null,
};


/* Internal port events dispatched by the UI process. */
window.browser.runtime._connectPort = new EphyEventListener ();
window.browser.runtime._portMessage = new EphyEventListener ();
window.browser.runtime._portDisconnect = new EphyEventListener ();

/* The background page receives new ports through this event and exposes
 * them to the extension through the public runtime.onConnect event. */
window.browser.runtime._connectPort.addListener (function (descriptor) {
    const port = new EphyPort (descriptor);
    ephy_ports.set (descriptor.port_id, port);
    window.browser.runtime.onConnect._emit (port);
});

window.browser.runtime._portMessage.addListener (function (port_id, message) {
    const port = ephy_ports.get (port_id);
    if (port && !port._ephy_disconnected)
        port.onMessage._emit (message, port);
});

window.browser.runtime._portDisconnect.addListener (function (port_id) {
    const port = ephy_ports.get (port_id);
    if (!port)
        return;
    ephy_ports.delete (port_id);
    port._ephy_disconnected = true;
    port._ephy_pending = null;
    port.onDisconnect._emit (port);
});

window.browser.storage = {
    onChanged: new EphyEventListener (),
    local: {
        QUOTA_BYTES: 5242880,
        get: function (...args) {
            return ephy_message ('storage.local.get', args);
        },
        set: function (...args) {
            return ephy_message ('storage.local.set', args);
        },
        remove: function (...args) {
            return ephy_message ('storage.local.remove', args);
        },
        clear: function () {
            return ephy_message ('storage.local.clear');
        },
        setAccessLevel: function () {
            return Promise.resolve ();
        }
    },
    sync: {
        QUOTA_BYTES: 102400,
        QUOTA_BYTES_PER_ITEM: 8192,
        MAX_ITEMS: 512,
        get: function (...args) {
            return ephy_message ('storage.sync.get', args);
        },
        set: function (...args) {
            return ephy_message ('storage.sync.set', args);
        },
        remove: function (...args) {
            return ephy_message ('storage.sync.remove', args);
        },
        clear: function () {
            return ephy_message ('storage.sync.clear');
        },
        setAccessLevel: function () {
            return Promise.resolve ();
        }
    },
    /* Session storage lives in memory only and is cleared when Epiphany exits. */
    session: {
        QUOTA_BYTES: 10485760,
        get: function (...args) {
            return ephy_message ('storage.session.get', args);
        },
        set: function (...args) {
            return ephy_message ('storage.session.set', args);
        },
        remove: function (...args) {
            return ephy_message ('storage.session.remove', args);
        },
        clear: function () {
            return ephy_message ('storage.session.clear');
        },
        setAccessLevel: function () {
            return Promise.resolve ();
        }
    },
    /* Managed storage is read-only config provisioned by the host. */
    managed: {
        get: function (...args) {
            return ephy_message ('storage.managed.get', args);
        },
        set: function (...args) {
            return ephy_message ('storage.managed.set', args);
        },
        remove: function (...args) {
            return ephy_message ('storage.managed.remove', args);
        },
        clear: function () {
            return ephy_message ('storage.managed.clear');
        }
    }
};

// Compatibility with Chrome
window.chrome = window.browser;
