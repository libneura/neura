// A real browser session. Only the test identity provider supplies an assertion.
// All cookie storage, attachment and expiration are the browser's own.
import createNvm from './nvm.mjs';
import { NvmExecution, browserHost } from './nvm.js';
import { FetchHost } from './fetch.mjs';

const read = async file => new Uint8Array(await (await fetch(file)).arrayBuffer());
async function check() {
    const who = async () => (await fetch('/api/who', { headers: { 'Neura-Version': '1' } })).status;
    if (await who() !== 401) throw new Error('anonymous visit was authorized');
    const principals = [];
    const assertions = ['a', 'b'];
    let changes = 0;
    const http = new FetchHost({
        async fetch(url, init) {
            if (new URL(url).pathname === '/api/login')
                init.headers.set('Authorization', 'Test assertion-' + assertions.shift());
            const response = await fetch(url, init);
            if (response.headers.get('Neura-Session') === 'changed') ++changes;
            if (document.cookie.includes('neura_session') || response.headers.has('Set-Cookie'))
                throw new Error('session exposed to JavaScript');
            return response;
        },
    });
    const module = await createNvm({ wasmBinary: await read('nvm.wasm') });
    const execution = new NvmExecution(module, await read('web.nvr'), {
        host: { ...browserHost({ http }), console: line => void principals.push(line.trim()) },
    });
    try {
        const outcome = await execution.run();
        if (outcome.kind !== 'completed' || outcome.status !== 0)
            throw new Error('session calls failed ' + outcome.kind + ' ' + outcome.diagnostic);
    } finally {
        execution.close();
    }
    if (await who() !== 401) throw new Error('logout left an authenticated session');
    return { principals, changes };
}

const report = await check().catch(error => ({ error: error.stack + ' ' + error.message }));
await fetch('/result' + location.search, { method: 'POST', body: JSON.stringify(report) });
