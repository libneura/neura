import createNvm from './nvm.mjs';
import { NvmExecution, browserHost } from './nvm.js';
import { UiHost, HistoryHost } from './ui.mjs';
const read = async file => new Uint8Array(await (await fetch(file)).arrayBuffer());
const module = await createNvm({ wasmBinary: await read('nvm.wasm') });
const ui = new UiHost();
const history = new HistoryHost();
const execution = new NvmExecution(module, await read('client.nvr'), {
    host: browserHost({ ui, history, bridge: globalThis.neuraDesktop }),
});
execution.run({ hasPendingEvents: () => ui.queued > 0 }).then(report => console.log(JSON.stringify(report)));
