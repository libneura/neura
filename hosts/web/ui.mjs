// The browser's neura.ui.* and neura.history.* services (docs/runtime/
// Providers.md, "UI services" and "History services"). The NVM adapter
// (nvm.js) calls these methods with converted arguments; a method returns its
// result, { error } with a host error code, or a promise of either.
import { DomRoot, InvalidBatch, RootFault, domMembers as dom, focusElement } from './dom.mjs';
import { decodeCommit, decodedCommitHandlers, encodeEvents, WireError } from './ui-wire.mjs';

const ERROR = Object.freeze({ notFound: 1, alreadyExists: 3, invalidInput: 4, cancelled: 15, other: 100 });
const COALESCED = new Set(['pointermove', 'scroll']);
const DESCRIPTOR_ENCODING = 1;

// Limits of Apps030.md, "Finite limits".
export const UI_LIMITS = Object.freeze({
    descriptorNodes: 4096, // U-1
    descriptorDepth: 64, // U-2
    descriptorSlots: 1024, // U-3
    queuedEvents: 1024, // U-7
    roots: 16, // U-9
});

function mark(name) {
    try {
        globalThis.performance?.mark?.(name);
    } catch {
        // Marks are measurement aids only.
    }
}

// Checks a template descriptor (Html030.md, "Lowering and artifacts"): its
// encoding version and the limits U-1 to U-3.
function checkDescriptor(text, limits) {
    let descriptor;
    try {
        descriptor = JSON.parse(text);
    } catch {
        return false;
    }
    if (descriptor?.encoding !== DESCRIPTOR_ENCODING || !Array.isArray(descriptor.fragments)) return false;
    let nodes = 0;
    let slots = 0;
    const visit = (list, depth) => {
        if (!Array.isArray(list) || depth > limits.descriptorDepth) return false;
        for (const node of list) {
            if (node === null || typeof node !== 'object') return false;
            nodes += 1;
            if (nodes > limits.descriptorNodes) return false;
            if (node.children !== undefined && !visit(node.children, depth + 1)) return false;
        }
        return true;
    };
    for (const fragment of descriptor.fragments) {
        if (fragment === null || typeof fragment !== 'object' || !visit(fragment.nodes, 1)) return false;
        slots += Array.isArray(fragment.slots) ? fragment.slots.length : 0;
        if (slots > limits.descriptorSlots) return false;
    }
    return true;
}

export class UiHost {
    #document;
    #limits;
    #roots = new Map();
    #templates = new Map();
    // Handles are numbered from 1 for each host and never reused.
    #next = 1n;
    #committed = false;

    #assetBase;

    // `assetBase`, the URL of the bundle's directory, makes bundled media resolve against the bundle rather than
    // the page (dom.mjs); a bundle under history routing needs it.
    constructor({ document = globalThis.document, limits = {}, assetBase } = {}) {
        this.#document = document;
        this.#limits = { ...UI_LIMITS, ...limits };
        this.#assetBase = assetBase;
        decodedCommitHandlers.set(this, {
            method: UiHost.#standardCommit,
            apply: (handle, operations) => {
                const entry = this.#root(handle);
                if (!entry || !operations) return { error: ERROR.invalidInput };
                return this.#applyCommit(entry, operations);
            },
        });
    }

    // Events queued across every root, for the adapter's hasPendingEvents.
    get queued() {
        let count = 0;
        for (const entry of this.#roots.values()) count += entry.queue.length;
        return count;
    }

    #root(handle) {
        return typeof handle === 'bigint' ? this.#roots.get(handle) : undefined;
    }

    openRoot(selector, context = {}) {
        if (this.#roots.size >= this.#limits.roots) return { error: ERROR.other };
        let element;
        try {
            element = dom.querySelector(this.#document, selector);
        } catch {
            return { error: ERROR.invalidInput };
        }
        if (!element) return { error: ERROR.notFound };
        const handle = this.#next++;
        const entry = { handle, element, queue: [], dropped: 0, droppedInputs: new Map(), waiter: null,
                        templates: new Set(), dom: null };
        try {
            const options = { assetBase: this.#assetBase,
                              clickPositions: !Object.hasOwn(context, 'clickPositions') || context.clickPositions !== false };
            entry.dom = new DomRoot(element, record => this.#arrive(entry, record), options);
        } catch (error) {
            if (error instanceof RootFault) return { error: ERROR.alreadyExists };
            throw error;
        }
        this.#roots.set(handle, entry);
        return handle;
    }

    closeRoot(handle) {
        const entry = this.#root(handle);
        if (!entry) return { error: ERROR.invalidInput };
        this.#roots.delete(handle);
        for (const template of entry.templates) this.#templates.delete(template);
        entry.dom.close();
        dom.removeAttribute(entry.element, 'data-neura-overloaded');
        entry.queue.length = 0;
        // A pending event.next answers an empty batch: the root has closed.
        entry.waiter?.resolve([]);
        entry.waiter = null;
        return undefined;
    }

    template(handle, descriptor) {
        const entry = this.#root(handle);
        if (!entry || !checkDescriptor(descriptor, this.#limits)) return { error: ERROR.invalidInput };
        const template = this.#next++;
        entry.templates.add(template);
        this.#templates.set(template, handle);
        return template;
    }

    static #standardCommit = UiHost.prototype.commit;

    commit(handle, bytes, { markPrivate } = {}) {
        const entry = this.#root(handle);
        if (!entry) return { error: ERROR.invalidInput };
        let operations;
        try {
            operations = decodeCommit(bytes);
        } catch (error) {
            if (error instanceof WireError) return { error: ERROR.invalidInput };
            throw error;
        }
        return this.#applyCommit(entry, operations, markPrivate);
    }

    #applyCommit(entry, operations, markPrivate) {
        // Protect the whole trace before any key, input or submit event can expose
        // credentials, including when a login is cancelled or never sent.
        if (markPrivate && operations.some(op => op.op === 'attribute' && (
            (op.name === 'type' && /^password$/i.test(op.value)) ||
            (op.name === 'autocomplete' && /(?:^|\s)(?:current-password|new-password|one-time-code|cc-csc)(?:\s|$)/i
                .test(op.value))))) markPrivate();
        try {
            entry.dom.apply(operations);
        } catch (error) {
            if (error instanceof InvalidBatch) return { error: ERROR.invalidInput };
            if (error instanceof RootFault) return { error: ERROR.other };
            throw error;
        }
        if (!this.#committed) {
            this.#committed = true;
            mark('neura:first-commit');
        }
        mark('neura:commit-end');
        return undefined;
    }

    nextEvents(handle, max, { signal } = {}) {
        const entry = this.#root(handle);
        if (!entry || !Number.isInteger(max) || max < 1 || max > 65536) return { error: ERROR.invalidInput };
        if (entry.waiter) return { error: ERROR.alreadyExists };
        if (signal?.aborted) return { error: ERROR.cancelled };
        // Even a synchronous batch can lose the race with a command before
        // the adapter queues its answer. Restore exactly the records it took.
        const give = records => {
            if (records.length) signal?.addEventListener('abort', () => {
                if (this.#roots.get(entry.handle) !== entry) return;
                entry.queue = records.concat(entry.queue);
                this.#deliver(entry);
            }, { once: true });
            return encodeEvents(records);
        };
        if (entry.queue.length || entry.dropped) return give(this.#take(entry, max));
        return new Promise(resolve => {
            const aborted = () => {
                if (entry.waiter?.resolve !== finish) return;
                entry.waiter = null;
                resolve({ error: ERROR.cancelled });
            };
            const finish = records => {
                signal?.removeEventListener('abort', aborted);
                resolve(give(records));
            };
            entry.waiter = { max, resolve: finish };
            signal?.addEventListener('abort', aborted, { once: true });
        });
    }

    // Moves the keyboard focus to the element of the root whose id is `id` (neura.ui.focus, version 1). Error 1
    // when the root holds no such element.
    focus(handle, id) {
        const entry = this.#root(handle);
        if (!entry || typeof id !== 'string' || id === '') return { error: ERROR.invalidInput };
        // The document or shadow root that holds the root; a detached root has neither, and so no such element.
        let element = null;
        try {
            element = dom.getElementById(dom.getRootNode(entry.element), id);
        } catch {
            element = null;
        }
        if (!element || element === entry.element || !dom.contains(entry.element, element))
            return { error: ERROR.notFound };
        focusElement(element);
        return undefined;
    }

    stats(handle) {
        const entry = this.#root(handle);
        if (!entry) return { error: ERROR.invalidInput };
        const { nodes, listeners } = entry.dom.stats();
        return [BigInt(nodes), BigInt(listeners), BigInt(entry.templates.size), BigInt(entry.queue.length)];
    }

    // Events are queued in arrival order. pointermove and scroll replace the
    // queued record of the same listener in place. A full queue (U-7) drops
    // what it cannot coalesce, keeps the latest input record of each element,
    // and marks the root until the overflow is delivered.
    #arrive(entry, record) {
        if (!this.#roots.has(entry.handle)) return;
        if (COALESCED.has(record.event)) {
            const index = entry.queue.findIndex(queued => queued.event === record.event && queued.node === record.node);
            if (index >= 0) {
                entry.queue[index] = record;
                this.#deliver(entry);
                return;
            }
        }
        if (entry.queue.length >= this.#limits.queuedEvents) {
            entry.dropped += 1;
            if (record.event === 'input') entry.droppedInputs.set(record.node, record);
            dom.setAttribute(entry.element, 'data-neura-overloaded', '');
            return;
        }
        if (entry.dropped) this.#flushOverflow(entry);
        entry.queue.push(record);
        this.#deliver(entry);
    }

    // Takes at most `max` records. Once taking makes room, the overflow record
    // follows the events that were queued before the drop.
    #take(entry, max) {
        const batch = entry.queue.splice(0, max);
        if (entry.dropped && entry.queue.length < this.#limits.queuedEvents) {
            this.#flushOverflow(entry);
            batch.push(...entry.queue.splice(0, max - batch.length));
        }
        return batch;
    }

    #flushOverflow(entry) {
        entry.queue.push({ event: 'overflow', node: 0, handler: 0, dropped: Math.min(entry.dropped, 0xffffffff) });
        for (const record of entry.droppedInputs.values()) entry.queue.push(record);
        entry.dropped = 0;
        entry.droppedInputs.clear();
        dom.removeAttribute(entry.element, 'data-neura-overloaded');
    }

    #deliver(entry) {
        const waiter = entry.waiter;
        if (!waiter || !entry.queue.length) return;
        entry.waiter = null;
        waiter.resolve(this.#take(entry, waiter.max));
    }
}

// Paths are absolute, at most 8 KiB, without control characters. A path that begins with '//' or '/\' would be a
// scheme-relative reference to another site.
function validPath(path) {
    return typeof path === 'string' && path.startsWith('/') && !/^\/[/\\]/u.test(path) && path.length <= 8192 &&
        !/[\u0000-\u001f\u007f]/u.test(path);
}

// Decodes a URL's path text; a malformed escape leaves the text as it is.
function decoded(text) {
    try {
        return decodeURI(text);
    } catch {
        return text;
    }
}

// Hash routing (the default) keeps the path in the fragment, so any static
// host serves it. History routing keeps it in the URL's path below `base`
// (default `/`), and needs the host to serve index.html for unknown paths.
export class HistoryHost {
    #window;
    #mode;
    #base;
    #encoded;
    #changed = false;
    #waiter = null;

    constructor({ window = globalThis, mode = 'hash', base = '/', encoded = false } = {}) {
        if (mode !== 'hash' && mode !== 'history') throw new RangeError('routing is "hash" or "history"');
        if (typeof base !== 'string' || !base.startsWith('/') || !base.endsWith('/')) {
            throw new RangeError('a base path starts and ends with "/"');
        }
        this.#window = window;
        this.#mode = mode;
        this.#base = base;
        // Typed page paths already contain canonical percent-encoded fields.
        // Decode only in the original, plain-text history API.
        this.#encoded = encoded;
        const changed = () => {
            this.#changed = true;
            this.#deliver();
        };
        // An element whose id is "removeEventListener" shadows the window's own (named access).
        dom.addEventListener(window, 'popstate', changed);
        if (mode === 'hash') dom.addEventListener(window, 'hashchange', changed);
        this.close = () => {
            dom.removeEventListener(window, 'popstate', changed);
            dom.removeEventListener(window, 'hashchange', changed);
            this.#waiter?.(this.current());
        };
    }

    get mode() {
        return this.#mode;
    }

    current() {
        const location = this.#window.location;
        if (this.#mode === 'hash') {
            const fragment = location.hash.slice(1);
            const path = this.#encoded ? fragment : decoded(fragment);
            return validPath(path) ? path : '/';
        }
        const full = this.#encoded ? location.pathname + location.search
            : decoded(location.pathname) + decoded(location.search);
        const inside = full.startsWith(this.#base) ? `/${full.slice(this.#base.length)}`
            : `${full}/` === this.#base ? '/' : full;
        return validPath(inside) ? inside : '/';
    }

    #url(path) {
        const url = this.#encoded ? path : encodeURI(path);
        return this.#mode === 'hash' ? `#${url}` : this.#base + url.slice(1);
    }

    push(path) {
        if (!validPath(path)) return { error: ERROR.invalidInput };
        this.#window.history.pushState(null, '', this.#url(path));
        return this.current();
    }

    replace(path) {
        if (!validPath(path)) return { error: ERROR.invalidInput };
        this.#window.history.replaceState(null, '', this.#url(path));
        return this.current();
    }

    // The href of a link to `path` in this page's routing mode (neura.history.link, version 1): `#/parts/7`
    // with hash routing, `/parts/7` below the base with history routing.
    link(path) {
        if (!validPath(path)) return { error: ERROR.invalidInput };
        return this.#url(path);
    }

    // The next navigation the program did not make itself (back, forward, an
    // edited fragment). Navigations while nobody waits coalesce to the latest.
    next({ signal } = {}) {
        if (this.#waiter) return { error: ERROR.alreadyExists };
        if (signal?.aborted) return { error: ERROR.cancelled };
        if (this.#changed) {
            this.#changed = false;
            signal?.addEventListener('abort', () => { this.#changed = true; }, { once: true });
            return this.current();
        }
        return new Promise(resolve => {
            let answered = false;
            // A cancellation that reaches the adapter before the answer was delivered discards it (nvm.js,
            // cancelRequest), so the navigation is kept for the next wait.
            const aborted = () => {
                if (answered) {
                    this.#changed = true;
                    return;
                }
                this.#waiter = null;
                resolve({ error: ERROR.cancelled });
            };
            this.#waiter = path => {
                answered = true;
                this.#waiter = null;
                resolve(path);
            };
            signal?.addEventListener('abort', aborted, { once: true });
        });
    }

    #deliver() {
        if (!this.#waiter) return;
        this.#changed = false;
        this.#waiter(this.current());
    }
}
