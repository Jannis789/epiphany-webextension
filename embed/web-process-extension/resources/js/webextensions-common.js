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

const ephy_message = function (fn, args) {
    let callback;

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
    local: {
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
        }
    },
    sync: {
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
        }
    }
};

// Compatibility with Chrome
window.chrome = window.browser;
