// Loads a page in headless Chromium (DevTools protocol) or Firefox (WebDriver BiDi), waits until a condition
// holds in it, and prints {"value": <the condition's last value>, "html": <the document>} as JSON. bundle-check.py
// uses it to load web bundles under load: the wait is real time with a deadline, not a virtual-time budget, and a
// browser that does not come up is started again with a back-off.
//
//   node load-page.mjs <browser> <url> <seconds> '<expression>'
//
// The expression is evaluated in the page every 200 ms; the wait ends when it returns something other than null,
// undefined or false, or at the deadline, which is not an error: the value is then the last one seen.
import { spawn, spawnSync } from 'node:child_process';
import { mkdtemp, rm } from 'node:fs/promises';
import { createServer } from 'node:net';
import { tmpdir } from 'node:os';
import { basename, join } from 'node:path';

const [browser, url, seconds = '60', expression = 'document.documentElement.dataset.neuraState'] =
    process.argv.slice(2);
const firefox = basename(browser).includes('firefox');
const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));

function freePort() {
    return new Promise((resolve, reject) => {
        const server = createServer();
        server.listen(0, '127.0.0.1', () => {
            const { port } = server.address();
            server.close(() => resolve(port));
        });
        server.on('error', reject);
    });
}

// One JSON-message session over a WebSocket: send() resolves with the reply to its id.
function session(socket, onEvent = () => {}) {
    let next = 0;
    const waiting = new Map();
    socket.addEventListener('message', event => {
        const message = JSON.parse(event.data);
        if (message.id === undefined) onEvent(message);
        const entry = waiting.get(message.id);
        if (!entry) return;
        waiting.delete(message.id);
        if (message.error) entry.reject(new Error(`${message.error.message ?? message.error}`));
        else entry.resolve(message.result);
    });
    return (method, params = {}, extra = {}) => new Promise((resolve, reject) => {
        const id = ++next;
        waiting.set(id, { resolve, reject });
        socket.send(JSON.stringify({ id, method, params, ...extra }));
    });
}

function open(address) {
    return new Promise((resolve, reject) => {
        const socket = new WebSocket(address);
        socket.addEventListener('open', () => resolve(socket), { once: true });
        socket.addEventListener('error', () => reject(new Error(`cannot connect to ${address}`)), { once: true });
    });
}

async function connect(port, deadline) {
    for (;;) {
        try {
            if (firefox) return await open(`ws://127.0.0.1:${port}/session`);
            const pages = await (await fetch(`http://127.0.0.1:${port}/json/list`)).json();
            const page = pages.find(target => target.type === 'page');
            if (page) return await open(page.webSocketDebuggerUrl);
        } catch {
            // The browser is still starting.
        }
        if (Date.now() > deadline) throw new Error('the browser did not open its remote protocol');
        await sleep(200);
    }
}

async function attempt(budget) {
    const profile = await mkdtemp(join(tmpdir(), 'neura-load-page-'));
    const port = await freePort();
    const flags = firefox
        ? ['--headless', '--no-remote', '--profile', profile, `--remote-debugging-port=${port}`, 'about:blank']
        : ['--headless', '--disable-gpu', '--no-first-run', '--disable-background-networking', '--disable-sync',
           `--user-data-dir=${profile}`, `--remote-debugging-port=${port}`, 'about:blank'];
    const child = spawn(browser, flags, { stdio: 'ignore', detached: true });
    const started = Date.now();
    try {
        const socket = await connect(port, started + Math.min(budget, 60_000));
        // What a page that never reaches its condition leaves behind (Chromium and Edge only): script
        // exceptions, console errors, and requests that failed or were not answered with success, with the
        // media type each was served as. Printed to standard error when the wait ends at the deadline.
        const seen = [];
        const requests = new Map();
        const send = session(socket, message => {
            const { method, params } = message;
            if (method === 'Runtime.exceptionThrown') {
                seen.push(`exception: ${params.exceptionDetails.exception?.description ?? params.exceptionDetails.text}`);
            } else if (method === 'Log.entryAdded' && params.entry.level !== 'info') {
                seen.push(`${params.entry.level}: ${params.entry.text} ${params.entry.url ?? ''}`.trim());
            } else if (method === 'Network.responseReceived') {
                const { url: address, status, mimeType } = params.response;
                requests.set(params.requestId, address);
                seen.push(`response ${status} ${mimeType}: ${address}`);
            } else if (method === 'Network.loadingFailed') {
                seen.push(`request failed: ${requests.get(params.requestId) ?? params.requestId}: ${params.errorText}` +
                          `${params.blockedReason ? ` (blocked: ${params.blockedReason})` : ''}`);
            }
        });
        let evaluate;
        if (firefox) {
            await send('session.new', { capabilities: {} });
            const { contexts } = await send('browsingContext.getTree', {});
            const context = contexts[0].context;
            await send('browsingContext.navigate', { context, url, wait: 'none' });
            evaluate = async text => (await send('script.evaluate', {
                expression: `JSON.stringify(${text})`, target: { context }, awaitPromise: false,
            })).result?.value;
        } else {
            for (const domain of ['Runtime', 'Log', 'Network']) await send(`${domain}.enable`);
            if (process.env.NEURA_PAGE_CPU === '4') await send('Emulation.setCPUThrottlingRate', { rate: 4 });
            await send('Page.navigate', { url });
            evaluate = async text => (await send('Runtime.evaluate', {
                expression: `JSON.stringify(${text})`, returnByValue: true,
            })).result?.value;
        }
        let value = null;
        let progress;
        while (Date.now() - started < budget) {
            try {
                const text = await evaluate(`(() => { try { return ${expression}; } catch { return null; } })()`);
                value = text === undefined ? null : JSON.parse(text);
            } catch {
                // A navigation in progress replaces the context.
            }
            // A live-reload test can coordinate edits with observed browser
            // state without relying on sleeps between rebuilds.
            if (process.env.NEURA_PAGE_PROGRESS === '1' && typeof value?.progress === 'string') {
                if (progress !== value.progress) console.error(`progress: ${value.progress}`);
                progress = value.progress;
                value = null;
            }
            if (value !== null && value !== undefined && value !== false) break;
            await sleep(200);
        }
        const html = JSON.parse(await evaluate('document.documentElement.outerHTML') ?? '""');
        if (!(value !== null && value !== undefined && value !== false) && seen.length) {
            console.error(`load-page: ${url} did not reach its condition; the page's own record:\n  ${seen.join('\n  ')}`);
        }
        socket.close();
        return { value, html };
    } finally {
        try {
            // Windows has no process groups to signal; taskkill /T ends the browser's process tree.
            if (process.platform === 'win32') spawnSync('taskkill', ['/T', '/F', '/PID', String(child.pid)]);
            else process.kill(-child.pid, 'SIGKILL');
        } catch {
            // Already gone.
        }
        await rm(profile, { recursive: true, force: true }).catch(() => {});
    }
}

const budget = Number(seconds) * 1000;
let failure;
for (let tries = 0; tries < 3; ++tries) {
    try {
        // An SSR snapshot can exceed the pipe buffer. process.exit() would
        // otherwise truncate the JSON before the parent can read it.
        const output = JSON.stringify(await attempt(budget)) + '\n';
        await new Promise(resolve => process.stdout.write(output, resolve));
        process.exit(0);
    } catch (error) {
        failure = error;
        await sleep(2000 * 2 ** tries);
    }
}
console.error(`load-page: ${failure?.message}`);
process.exit(1);
