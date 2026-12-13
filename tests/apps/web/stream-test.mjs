// The browser host receives one fetch, then local reads. Split an actual
// UTF-8 code point across chunks and leave the connection open between rows.
import assert from 'node:assert/strict';
import { FetchHost, FETCH_ERRORS } from '../../../hosts/web/fetch.mjs';

const encode = text => new TextEncoder().encode(text);
const decode = response => new TextDecoder('utf8', { fatal: true }).decode(response.body);
const request = (action, id = '1') => ({
    method: 'GET', url: '/api/feed', timeout: 2_000_000_000n, body: new Uint8Array(), credentials: 1,
    headers: [['Neura-Stream', action], ['Neura-Stream-Id', id], ['Neura-Version', '2']],
});
let calls = 0;
let controller;
let cancelled = 0;
const host = new FetchHost({
    base: 'https://example.test/', origins: [], body: 8, inFlight: 1,
    fetch: async (url, init) => {
        calls++;
        assert.equal(url, 'https://example.test/api/feed');
        assert.equal(init.headers.has('neura-stream'), false);
        assert.equal(init.headers.has('neura-stream-id'), false);
        assert.equal(init.headers.get('neura-version'), '2');
        return new Response(new ReadableStream({
            start(value) { controller = value; },
            cancel() { cancelled++; },
        }), { headers: { 'Content-Type': 'application/x-ndjson' } });
    },
});
const first = host.fetch(request('open'));
assert.equal(host.active, 1);
assert.equal((await host.fetch(request('open', '2'))).error, FETCH_ERRORS.busy);
assert.equal((await host.fetch(request('next'))).error, FETCH_ERRORS.busy);
const data = encode('"é"\r\n\n2\n3\n');
controller.enqueue(data.subarray(0, 2));
controller.enqueue(data.subarray(2));
assert.equal(decode(await first), '"é"');
assert.equal(decode(await host.fetch(request('next'))), '2');
assert.equal(decode(await host.fetch(request('next'))), '3');
assert.equal(calls, 1);
assert.equal(host.active, 1);
const stop = new AbortController();
const waiting = host.fetch(request('next'), { signal: stop.signal });
stop.abort();
assert.equal((await waiting).error, FETCH_ERRORS.cancelled);
assert.equal(host.active, 0);
assert.equal(cancelled, 1);
assert.equal((await host.fetch(request('close'))).status, 204);

const oversized = host.fetch(request('open'));
controller.enqueue(encode('12345678'));
controller.enqueue(encode('9\n'));
assert.equal((await oversized).error, FETCH_ERRORS.tooLarge);
assert.equal(host.active, 0);
assert.equal(cancelled, 2);

const last = host.fetch(request('open'));
controller.enqueue(encode('345'));
controller.close();
assert.equal(decode(await last), '345');
assert.equal((await host.fetch(request('next'))).status, 204);
assert.equal(host.active, 0);

const stale = host.fetch(request('open'));
await Promise.resolve();
assert.equal((await host.fetch(request('close'))).status, 204);
assert.equal((await stale).error, FETCH_ERRORS.cancelled);
assert.equal(cancelled, 3);
assert.equal(host.active, 0);
assert.equal(calls, 4);

const deadline = host.fetch({ ...request('open'), timeout: 1_000_000n });
assert.equal((await deadline).error, FETCH_ERRORS.timedOut);
assert.equal(host.active, 0);
assert.equal(cancelled, 4);
assert.equal((await host.fetch(request('open', '0'))).error, FETCH_ERRORS.invalidInput);
assert.equal((await host.fetch({ ...request('open'), url: 'https://other.test/' })).error,
             FETCH_ERRORS.capabilityDenied);
assert.equal(calls, 5);

const failure = new FetchHost({ base: 'https://example.test/', fetch: async () =>
    new Response('denied', { status: 403 }) });
assert.equal((await failure.fetch(request('open'))).status, 403);
assert.equal(failure.active, 0);

// Two executions can use one FetchHost and the same local stream number.
// Closing one between pulls must release only its reader and slot.
const readers = [];
const shared = new FetchHost({
    base: 'https://example.test/', inFlight: 2,
    fetch: async (_, init) => {
        assert.equal(init.redirect, 'error');
        const index = readers.length;
        readers.push(false);
        return new Response(new ReadableStream({
            start(controller) { controller.enqueue(encode(index + '\n' + (index + 2) + '\n')); },
            cancel() { readers[index] = true; },
        }));
    },
});
const a = new AbortController();
const b = new AbortController();
assert.equal(decode(await shared.fetch(request('open'), { lifetime: a.signal })), '0');
assert.equal(decode(await shared.fetch(request('open'), { lifetime: b.signal })), '1');
assert.equal(shared.active, 2);
a.abort();
assert.deepEqual(readers, [true, false]);
assert.equal(shared.active, 1);
assert.equal(decode(await shared.fetch(request('next'), { lifetime: b.signal })), '3');
b.abort();
assert.deepEqual(readers, [true, true]);
assert.equal(shared.active, 0);
for (const name of ['Neura-Stream', 'Neura-Stream-Id']) {
    const headers = request('open').headers.filter(([key]) => key !== name);
    assert.equal((await shared.fetch({ ...request('open'), headers })).error, FETCH_ERRORS.invalidInput);
}
assert.equal(readers.length, 2);

// An embedding transport may ignore the signal. Cancellation still releases
// the slot promptly and discards the eventual response without reading it.
let settle;
let discarded = false;
const delayed = new FetchHost({
    base: 'https://example.test/',
    fetch: (_, init) => {
        assert.equal(init.redirect, 'error');
        return new Promise(resolve => { settle = resolve; });
    },
});
const owner = new AbortController();
const action = { ...request('open'), method: 'POST', headers: [['Neura-Version', '1']] };
const sent = delayed.fetch(action, { lifetime: owner.signal });
owner.abort();
assert.equal((await sent).error, FETCH_ERRORS.cancelled);
assert.equal(delayed.active, 0);
settle(new Response(new ReadableStream({ cancel() { discarded = true; } })));
await Promise.resolve();
assert.ok(discarded);
