// Starts a web bundle's image in its page (docs/runtime/Providers.md, "Web bundles"). index.html holds the
// configuration as a JSON data block, which a content-security policy without inline scripts allows.
import createNvm from './nvm.mjs';
import { NvmExecution, browserHost } from './nvm.js';
import { FetchHost } from './fetch.mjs';
import { HistoryHost, UiHost } from './ui.mjs';
import { domMembers as dom, captureInitial } from './dom.mjs';

const page = globalThis.document;
// A program's named forms shadow the document's own members (dom.mjs), so the page is read through them.
const element = id => dom.getElementById(page, id);
const state = () => dom.documentElement(page).dataset;

function fail(message) {
    globalThis[Symbol.for('neura.capture')]?.();
    const banner = element('neura-failure');
    if (banner) {
        banner.textContent = message;
        banner.hidden = false;
    }
    state().neuraState = 'failed';
}

// The adapter needs WebAssembly exception handling and 64-bit integers as BigInt (Apps030.md, "Browsers").
function supported() {
    return typeof WebAssembly === 'object' && typeof WebAssembly.Tag === 'function' && typeof BigInt === 'function' &&
        typeof BigInt64Array === 'function';
}

async function fetchVerified(path, digest) {
    const integrity = `sha256-${btoa(String.fromCharCode(...digest.match(/../g).map(hex => parseInt(hex, 16))))}`;
    // Relative to this module, which lies in the bundle's directory: under history routing the page's own URL
    // may be a deep application path such as /parts/7.
    const response = await fetch(new URL(path, import.meta.url), { integrity, cache: 'force-cache' });
    if (!response.ok) throw new Error(`${path}: HTTP ${response.status}`);
    return response;
}

// A data block is never interpreted as source. Reject stale navigation,
// image or runtime, corrupt lengths and incompatible checkpoints before
// touching the DOM. The server and the page share the same trust origin.
async function continuation(config, history) {
    const script = element('neura-resume');
    if (!script || dom.localName(script) !== 'script' || !globalThis.crypto?.subtle) return null;
    // Only a page the server rendered resumes: its mount carries the marker and follows the block at once
    // (page_render.cpp). A resume block planted elsewhere on a page the client renders is ignored.
    const app = element('app');
    if (!app || dom.getAttribute(app, 'data-neura-ssr') === null || dom.nextSibling(script) !== app) return null;
    try {
        const data = script.textContent;
        if (data.length > 5592408 || data.length % 4) return null;
        const raw = atob(data);
        if (btoa(raw) !== data) return null;
        const bytes = new Uint8Array(raw.length);
        for (let i = 0; i < raw.length; ++i) bytes[i] = raw.charCodeAt(i);
        const digest = new Uint8Array(await crypto.subtle.digest('SHA-256', bytes));
        if (Array.from(digest, b => b.toString(16).padStart(2, '0')).join('') !== script.dataset.digest) return null;
        const view = new DataView(bytes.buffer);
        const decoder = new TextDecoder('utf-8', { fatal: true, ignoreBOM: true });
        let at = 0;
        function field() {
            const size = view.getUint32(at, true);
            at += 4;
            if (size > bytes.length - at) throw new Error('truncated UI continuation');
            const value = bytes.subarray(at, at + size);
            at += size;
            return value;
        }
        const text = () => decoder.decode(field());
        if (text() !== 'neura-ui/1' || text() !== config.image.digest || text() !== config.wasm.digest ||
            text() !== history.current()) return null;
        const templates = [];
        for (let value; (value = text());) {
            if (templates.length >= 4096) return null;
            templates.push(value);
        }
        const commit = field();
        const resume = field();
        return at === bytes.length ? { templates, commit, resume } : null;
    } catch {
        return null;
    } finally {
        script.remove();
    }
}

async function start() {
    captureInitial(element('app'));
    const config = JSON.parse(element('neura-boot').textContent);
    if (!supported()) {
        globalThis[Symbol.for('neura.capture')]?.();
        element('neura-unsupported').hidden = false;
        state().neuraState = 'unsupported';
        return;
    }
    const [image, module] = await Promise.all([
        fetchVerified(config.image.path, config.image.digest).then(response => response.arrayBuffer()),
        createNvm({
            // Streaming when the host sends application/wasm, from bytes otherwise (Projects030.md, "Bundles").
            instantiateWasm(imports, done) {
                const fetched = fetchVerified(config.wasm.path, config.wasm.digest);
                const fromBytes = () => fetched.then(response => response.clone().arrayBuffer())
                    .then(bytes => WebAssembly.instantiate(bytes, imports));
                fetched.then(response => (response.headers.get('Content-Type') === 'application/wasm'
                    ? WebAssembly.instantiateStreaming(response.clone(), imports).catch(fromBytes) : fromBytes()))
                    .then(result => done(result.instance, result.module), error => fail(String(error)));
                return {};
            },
        }),
    ]);
    // Bundled media resolve against the bundle's directory, whatever the page's path.
    const history = new HistoryHost({ mode: config.routing, base: config.base ?? '/',
                                      encoded: config.encodedRoutes === true });
    // The http_client group, when the bundle lists it: the page's origin and the bundle's connect origins.
    const http = config.http ? new FetchHost({ origins: config.http.origins }) : undefined;
    // An application's event loop lasts as long as the page, so its run has no step limit of its own (the largest
    // limit); the runtime's default of 100,000,000 steps would stop a busy page after a number of interactions.
    const createUi = () => new UiHost({ assetBase: new URL('./', import.meta.url).href });
    let ui = createUi();
    const open = resume => new NvmExecution(module, new Uint8Array(image), {
        host: browserHost({ ui, history, http, bridge: config.bridge ? globalThis.neuraDesktop : undefined }),
        maxSteps: 2n ** 64n - 1n, resume,
    });
    let execution;
    const saved = await continuation(config, history);
    if (saved) {
        try {
            execution = open(saved.resume);
            const handle = ui.openRoot('#app');
            if (handle !== 1n || saved.templates.some((value, i) => ui.template(handle, value) !== BigInt(i + 2)) ||
                ui.commit(handle, saved.commit) !== undefined) throw new Error('incompatible first commit');
            state().neuraHydration = 'resumed';
        } catch {
            execution?.close();
            execution = undefined;
            ui.closeRoot(1n);
            ui = createUi();
        }
    }
    if (!execution) {
        state().neuraHydration = 'client';
        execution = open();
    }
    state().neuraState = 'running';
    try {
        const event = await execution.run({ hasPendingEvents: () => ui.queued > 0 });
        state().neuraStatus = String(event.status);
        if (event.kind === 'trapped') {
            // A trap ends the execution; no component can catch it (Html030.md, "Commit").
            fail(`The application stopped: ${event.diagnostic}`);
        } else {
            state().neuraState = 'completed';
        }
    } finally {
        execution.close();
        history.close();
    }
}

start().catch(error => fail(`The application could not start: ${error.message}`));
