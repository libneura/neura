import assert from 'node:assert/strict';
import { BrowserTrace } from '../../../hosts/web/nvm.js';
import { FetchHost } from '../../../hosts/web/fetch.mjs';

const base = process.argv[2];
const http = new FetchHost({ base, origins: [] });
const record = new BrowserTrace();
const body = new TextEncoder().encode('{"amount":12}');
const headers = [['Neura-Version', '1'], ['Authorization', 'Bearer test-secret-token-01'], ['Content-Type', 'application/json']];
const args = ['POST', '/api/parts/1/restock', headers, body, 5_000_000_000n, 1];
const call = 'neura.http.fetch/2';
const reply = await record.invoke(call, args, () => http.fetch({
    method: args[0], url: args[1], headers, body, timeout: args[4], credentials: 1,
}));
assert.equal(reply.status, 200);
assert.equal(new TextDecoder().decode(reply.body), '1');
assert.equal(record.requestIds.length, 1);
const trace = record.snapshot();
assert.equal(trace[0].args[2][1][1], '[redacted]');
assert.equal(headers[1][1], 'Bearer test-secret-token-01');
const replay = new BrowserTrace(trace);
const again = await replay.invoke(call, args, () => assert.fail('replay repeated an action'));
assert.deepEqual(again, reply);
assert.throws(() => new BrowserTrace(trace).invoke(call, [...args, 9]), /differs/);
assert.throws(() => replay.invoke(call, args), /differs/);
console.log(record.requestIds[0]);

const overlap = new BrowserTrace();
let resume;
const first = overlap.invoke('a', [], () => new Promise(resolve => { resume = resolve; }));
await overlap.invoke('b', [], () => Promise.resolve(2n));
resume(1n);
await first;
const ordered = new BrowserTrace(overlap.snapshot());
const values = [];
await Promise.all(['a', 'b'].map(key => ordered.invoke(key, []).then(value => values.push(value))));
assert.deepEqual(values, [2n, 1n]);

const login = new BrowserTrace();
await login.invoke(call, args, () => Promise.resolve({ headers: [['Neura-Session', 'changed']] }));
assert.throws(() => login.snapshot(), /private exchange/);
const sensitive = new BrowserTrace();
sensitive.invoke(call, ['POST', '/login', [['Neura-Sensitive', '1']]], () => ({ error: 15 }));
assert.throws(() => sensitive.snapshot(), /private exchange/);

// No response header arrives when the provider refuses the request. A
// credential in a form, JSON body, URL or desktop payload still blocks export.
const encode = text => new TextEncoder().encode(text);
for (const [service, input] of [
    [call, ['GET', '/api/me?access%5Ftoken=secret', []]],
    [call, ['GET', 'https://me:secret@localhost/', []]],
    [call, ['POST', '/api/login', headers, encode('{"form":{"pass\\u0077ord":"secret"}}')]],
    [call, ['POST', '/api/login', [['content-type', 'application/x-www-form-urlencoded']], encode('OTP=123456')]],
    ['neura.bridge.call/1', ['stock.login', encode('{"session_id":"secret"}')]],
    ['neura.history.push/1', ['#/callback?id_token=secret']],
]) {
    const recorder = new BrowserTrace();
    recorder.invoke(call, args, () => ({ headers: [['neura-request-id', 'old-1']] }));
    assert.equal(recorder.requestIds.length, 1);
    const result = recorder.invoke(service, input, () => ({ error: 15 }));
    assert.equal(result.error, 15);
    assert.deepEqual(recorder.requestIds, []);
    assert.throws(() => recorder.snapshot(), /private exchange/);
}
const returnedToken = new BrowserTrace();
returnedToken.invoke(call, args, () => ({ headers: [], body: encode('{"refreshToken":"secret"}') }));
assert.throws(() => returnedToken.snapshot(), /private exchange/);

// A cancellation records a terminal reply, even if the provider resolves
// much later. Replay serves the cancellation without contacting the provider.
const stop = new AbortController();
const interrupted = new BrowserTrace();
let late;
const inFlight = interrupted.invoke(call, args, () => new Promise(resolve => { late = resolve; }),
    { signal: stop.signal });
stop.abort();
const cancelledTrace = interrupted.snapshot();
assert.deepEqual(cancelledTrace[0].reply, { error: 15 });
late({ status: 200, headers: [], body: encode('1') });
await inFlight;
assert.deepEqual(interrupted.snapshot(), cancelledTrace);
const cancelledReplay = new BrowserTrace(cancelledTrace);
assert.deepEqual(await cancelledReplay.invoke(call, args, () => assert.fail('cancelled call retried')), { error: 15 });

const mixed = new BrowserTrace();
await mixed.invoke('async', [], async () => 1n);
mixed.invoke('sync', [], () => 2n);
const mixedReplay = new BrowserTrace(mixed.snapshot());
const earlier = mixedReplay.invoke('async', []);
assert.equal(mixedReplay.invoke('sync', []), 2n);
assert.equal(await earlier, 1n);

// A private response with unreadable bytes never reaches the adapter as a
// normal HTTP reply. The fetch host marks it as soon as the headers arrive.
const failed = new BrowserTrace();
const oversized = new FetchHost({ base, origins: [], body: 1,
    fetch: () => new Response('too large', { headers: { 'Neura-Sensitive': '1' } }) });
const result = await failed.invoke(call, ['GET', '/', []], () => oversized.fetch({
    method: 'GET', url: '/', headers: [], body: new Uint8Array(), timeout: 0n, credentials: 1,
}, { markPrivate: () => failed.markPrivate() }));
assert.equal(result.error, 16);
assert.throws(() => failed.snapshot(), /private exchange/);
