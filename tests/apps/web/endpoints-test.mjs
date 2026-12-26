// Run the generated clients in the real web NVM. Controlled fetch responses let the test
// hold concurrent requests open and resolve them in a deliberately different order.
import createNvm from './nvm.mjs';
import { BrowserTrace, NvmExecution, browserHost } from './nvm.js';
import { encodeCommit, decodeEvents } from './ui-wire.mjs';
import { HistoryHost, UiHost } from './ui.mjs';
import { FetchHost } from './fetch.mjs';

const one = id => document.getElementById(id);
const text = id => one(id)?.textContent;
const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));
const read = async file => new Uint8Array(await (await fetch(file)).arrayBuffer());
const requests = [];
const calls = [];
const bridge = {
    call(name, bytes, registerCancel) {
        const item = { name, body: new TextDecoder().decode(bytes) };
        calls.push(item);
        return new Promise(resolve => {
            item.reply = value => resolve({ status: 0, bytes: new TextEncoder().encode(value) });
            registerCancel(() => {
                item.cancelled = true;
                resolve({ status: 15 });
            });
        });
    },
};

function transport(url, init) {
    const item = { path: new URL(url).pathname, url, init, revision: init.headers.get('Neura-Revision') };
    requests.push(item);
    return new Promise((resolve, reject) => {
        item.reply = (data, options = {}) => resolve(new Response(data, options));
        item.drop = () => reject(new TypeError('network error'));
        init.signal.addEventListener('abort', () => reject(new DOMException('cancelled', 'AbortError')), { once: true });
    });
}

// A command may complete while the root is accepting an already queued
// event. The cancellation must not silently consume that event.
function queuedEvents() {
    const target = document.createElement('div');
    target.id = 'test-race';
    document.body.append(target);
    const ui = new UiHost();
    const history = new HistoryHost();
    const root = ui.openRoot('#test-race');
    try {
        ui.commit(root, encodeCommit([
            { op: 'element', id: 1, parent: 0, name: 'button' },
            { op: 'handler', id: 1, event: 'click', handler: 1n },
        ]));
        target.firstChild.click();
        const stop = new AbortController();
        const batch = ui.nextEvents(root, 1, { signal: stop.signal });
        window.dispatchEvent(new PopStateEvent('popstate'));
        const path = history.next({ signal: stop.signal });
        stop.abort();
        if (ui.queued !== 1 || ui.nextEvents(root, 1, { signal: stop.signal }).error !== 15 ||
            decodeEvents(batch).length !== 1 || decodeEvents(ui.nextEvents(root, 1)).length !== 1 ||
            ui.queued !== 0 || history.next({ signal: stop.signal }).error !== 15 || history.next() !== path)
            throw new Error('cancelled queued event or navigation disappeared');

        const trace = new BrowserTrace();
        const bytes = encodeCommit([
            { op: 'element', id: 2, parent: 0, name: 'input' },
            { op: 'attribute', id: 2, name: 'type', value: 'password' },
        ]);
        const commit = trace.invoke('neura.ui.commit/1', [root, bytes],
            () => ui.commit(root, bytes, { markPrivate: () => trace.markPrivate() }));
        if (commit !== undefined) throw new Error('credential field did not render');
        try {
            trace.snapshot();
            throw new Error('credential form trace exported');
        } catch (error) {
            if (!/private exchange/.test(error.message)) throw error;
        }
    } finally {
        history.close();
        ui.closeRoot(root);
        target.remove();
    }
}

async function journey(http, lines) {
    const steps = [];
    const items = '/api/items/9223372036854775807';
    const wrapped = '/api/items/2';
    const list = path => requests.filter(r => r.path === path);
    const check = (ok, label) => {
        if (!ok) throw new Error(label + ' DOM ' + one('app').innerHTML + ', requests ' +
            JSON.stringify(requests.map(r => [r.path, r.revision, r.init.signal.aborted])) + ', output ' + lines);
    };
    const until = async (test, label) => {
        const start = performance.now();
        while (!test()) {
            check(performance.now() - start < 8000, label);
            await sleep(5);
        }
        steps.push({ name: label });
    };
    await until(() => requests.length === 4, 'concurrent query, captured lambda and stream');
    check(list(items)[0].url.endsWith('?filter=%C3%BC'), 'encoded query');
    check(list(wrapped)[0].url.endsWith('?filter=hidden'), 'closure binding');
    check(requests.every(r => r.init.headers.get('Neura-Version') === '1'), 'missing versions');
    let stream;
    let stopped = false;
    list('/api/feed/7')[0].reply(new ReadableStream({
        start(controller) { stream = controller; },
        cancel() { stopped = true; },
    }), { headers: { 'Content-Type': 'application/x-ndjson' } });
    stream.enqueue(new TextEncoder().encode('42\n'));
    list(wrapped)[0].reply('11');
    list('/api/total')[0].reply('', { status: 503, headers: { 'Retry-After': '0' } });
    await until(() => list('/api/total').length === 2, 'retry transient query');
    list('/api/total')[1].reply('14');
    await until(() => text('wrapped') === '11' && text('feed') === '42' && text('total') === '14',
                'other responses publish while one query waits');
    one('add').click();
    await until(() => calls.length === 1, 'desktop action starts while an HTTP query waits');
    check(calls[0].name === 'stock.add' && calls[0].body === '{"id":9223372036854775807}', 'desktop encoding');
    one('refresh').click();
    await until(() => list(items).length === 2 && list(items)[0].init.signal.aborted, 'refresh cancels previous request');
    calls[0].reply('9223372036854775807');
    await until(() => text('stock') === '9223372036854775807', 'exact desktop reply');
    one('cancel').click();
    await until(() => list(items)[1].init.signal.aborted && text('items') === 'cancelled', 'cancel publishes cancellation');
    one('refresh').click();
    await until(() => list(items).length === 3, 'refresh after cancel');
    list(items)[2].reply('9223372036854775807');
    await until(() => text('items') === '9223372036854775807', 'exact int64 result');
    one('first').click();
    one('second').click();
    await until(() => list('/api/set').length === 2, 'overlapping actions');
    const [first, second] = list('/api/set');
    check(new TextDecoder().decode(first.init.body) === '{"id":1}' &&
          new TextDecoder().decode(second.init.body) === '{"id":2}', 'bound action values');
    second.reply('2');
    await until(() => text('change') === '2' && list(items).length === 4 && list(wrapped).length === 2,
                'successful action invalidates both observers');
    first.reply('1');
    await until(() => list(items).length === 5 && list(wrapped).length === 3 && list(items)[3].init.signal.aborted,
                'older action also invalidates and cancels stale reads');
    check(text('change') === '2', 'stale completion replaced newer state');
    check(list(items)[3].revision === '1' && list(items)[4].revision === '2', 'cache invalidation revision');
    list(items)[4].reply('19');
    list(wrapped)[2].reply('not a number');
    await until(() => text('items') === '19' && text('wrapped') === 'failed', 'malformed response does not retry');
    one('two').click();
    one('three').click();
    await until(() => list('/api/edit').length === 1 && list('/api/send').length === 1, 'two and three arguments');
    check([first, second, ...list('/api/edit'), ...list('/api/send')].every(r => r.init.redirect === 'error'),
          'an action can be replayed by a redirect');
    list('/api/edit')[0].drop();
    list('/api/send')[0].reply('', { status: 503 });
    await until(() => text('edit') === 'failed' && text('send') === 'failed', 'action failures');
    one('create').click();
    await until(() => list('/api/create').length === 1, 'zero-argument action');
    list('/api/create')[0].reply('1', { headers: { 'Neura-Session': 'changed' } });
    await until(() => list('/api/total').length === 3 && list(items).length === 6 && list(wrapped).length === 4,
                'session invalidates all queries');
    check([list(items)[5], list('/api/total')[2], list(wrapped)[3]].every(r => r.revision.startsWith('1-')),
          'session revision');
    list('/api/total')[2].reply('', { status: 503, headers: { 'Retry-After': '5' } });
    list(wrapped)[3].reply('', { status: 503, headers: { 'Retry-After': '60' } });
    await until(() => text('wrapped') === 'failed', 'long retry delay requires manual refresh');
    one('two').click();
    await until(() => list('/api/edit').length === 2, 'in-flight action');
    one('add').click();
    await until(() => calls.length === 2 && text('stock') === 'loading', 'desktop work in flight');
    one('toggle').click();
    await until(() => !one('items') && http.active === 0 && stopped && calls[1].cancelled, 'unmount aborts all transport and closes reader');
    check(list('/api/edit')[1].init.signal.aborted && list(items)[5].init.signal.aborted, 'unmount cancellation');
    await sleep(200);
    check(list('/api/send').length === 1 && list('/api/edit').length === 2, 'actions were retried');
    for (let i = 0; i < 5; i++) {
        one('toggle').click();
        await until(() => text('items') === 'loading' && http.active === 4, 'remount ' + i);
        one('toggle').click();
        await until(() => !one('items') && http.active === 0, 'released ' + i);
    }
    one('toggle').click();
    await until(() => http.active === 4, 'fresh stream');
    list('/api/feed/7').at(-1).reply('1\n2\n');
    await until(() => text('feed') === '2' && http.active === 3, 'last record survives normal EOF');
    const before = list(items).length;
    one('first').click();
    await until(() => list('/api/set').length === 3, 'write with an unknown outcome');
    list('/api/set')[2].drop();
    await until(() => text('change') === 'failed' && list(items).length === before + 1 &&
        list(items)[before - 1].init.signal.aborted, 'lost action reply invalidates stale queries');
    one('first').click();
    one('second').click();
    await until(() => list('/api/set').length === 5, 'second pair of overlapping actions');
    list('/api/set')[4].reply('2');
    await until(() => text('change') === '2', 'latest write finished first');
    one('stop').click();
    await until(() => list('/api/set')[3].init.signal.aborted, 'stop earlier write');
    check(text('change') === '2', 'cancelling older work replaced the latest answer');
    one('toggle').click();
    await until(() => !one('items') && http.active === 0, 'close after EOF');
    check(list('/api/set').length === 5, 'unknown write was retried');
    return { steps };
}

async function main() {
    queuedEvents();
    const module = await createNvm({ wasmBinary: await read('nvm.wasm') });
    const lines = [];
    const ui = new UiHost();
    const history = new HistoryHost();
    const http = new FetchHost({ fetch: transport });
    const execution = new NvmExecution(module, await read('app.nvr'), {
        host: { ...browserHost({ ui, history, http, bridge }), console: line => void lines.push(line) },
    });
    try {
        return await Promise.race([
            journey(http, lines),
            execution.run({ hasPendingEvents: () => ui.queued > 0 }).then(outcome => {
                throw new Error('unexpected NVM exit ' + outcome.kind + ' ' + outcome.diagnostic + ' ' + lines);
            }),
        ]);
    } finally {
        history.close();
        execution.close();
    }
}

const report = await main().catch(error => ({ error: error.stack + ' ' + error.message }));
await fetch('/result' + location.search, { method: 'POST', body: JSON.stringify(report) });
