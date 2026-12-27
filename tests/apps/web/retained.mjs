// Apps030 B-W9. Sample the exact same suspension point in both runs.
// A real DOM click drives each next turn. The host cannot poll for work.
import createNvm from './nvm.mjs';
import { NvmExecution, browserHost } from './nvm.js';
import { HistoryHost, UiHost } from './ui.mjs';

async function read(path) {
    const response = await fetch(new URL(path, import.meta.url));
    if (!response.ok) throw new Error(path);
    return new Uint8Array(await response.arrayBuffer());
}

async function measure() {
    const module = await createNvm({ wasmBinary: await read('nvm.wasm') });
    const history = new HistoryHost();
    const { port1, port2 } = new MessageChannel();
    const samples = [];
    let mounts = 0, closed = 0, clicks = 0, subscribers;
    class MeasuredUi extends UiHost {
        openRoot(selector, context) {
            mounts++;
            return super.openRoot(selector, context);
        }
        closeRoot(handle) {
            closed++;
            return super.closeRoot(handle);
        }
        nextEvents(handle, ...args) {
            const events = super.nextEvents(handle, ...args);
            port2.postMessage(handle);
            return events;
        }
    }
    const ui = new MeasuredUi();
    const run = new NvmExecution(module, await read('app.nvr'), {
        maxSteps: 2n ** 64n - 1n,
        host: { ...browserHost({ ui, history }), console: line => { subscribers = line.trim(); } },
    });
    const finished = new Promise((resolve, reject) => {
        port1.onmessage = ({ data: handle }) => {
            try {
                const button = document.getElementById('add');
                if (button?.textContent !== String(clicks) || subscribers !== 'mounted, subscribers 1' ||
                    mounts !== closed + 1) throw new Error('missed update or retained subscription');
                if (closed === 10000) return resolve({ samples, clicks, closed });
                if (clicks < mounts * 10) {
                    clicks++;
                    button.click();
                    return;
                }
                if (mounts === 100 || mounts === 10000) {
                    const [nodes, listeners, templates, queued] = ui.stats(handle).map(Number);
                    const { handles, cells, textBytes } = run.reachable;
                    samples.push({ mounts, nodes, listeners, templates, queued, subscribers, open: mounts - closed,
                                   handles: Number(handles), cells: Number(cells), textBytes: Number(textBytes),
                                   wasmBytes: module.HEAPU8.byteLength });
                }
                document.getElementById('close').click();
            } catch (error) {
                reject(error);
            }
        };
    });
    try {
        return await Promise.race([finished, run.run().then(outcome => {
            throw new Error(outcome.diagnostic || 'unexpected program exit');
        })]);
    } finally {
        run.close();
        history.close();
        port1.close();
        port2.close();
    }
}

const result = await measure().catch(error => ({ error: error.stack || String(error) }));
await fetch('/result' + location.search, { method: 'POST', body: JSON.stringify(result) });
