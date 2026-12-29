// The bytes that the browser host writes for the engine, in Node and without nvm.wasm: event batches
// (encodeEvents) and the answers to host requests. The expected bytes come from the plain encoder below, which
// follows docs/runtime/Providers.md ("UI event encoding" and "Value wire") one field at a time. A stand-in for the
// engine makes one host request and keeps the bytes of the answer.
//
// Usage: node wire-node-test.mjs

import assert from 'node:assert/strict';
import { encodeEvents, decodeEvents } from '../../../hosts/web/ui-wire.mjs';
import { NvmExecution } from '../../../hosts/web/nvm.js';

const utf8 = text => new TextEncoder().encode(text);

// Little-endian bytes of an unsigned integer, and of a double.
function integer(value, size) {
    return Array.from({ length: size }, (_, index) => Number(BigInt(value) >> BigInt(8 * index) & 255n));
}
const double = value => [...new Uint8Array(new Float64Array([value]).buffer)];
const text = value => [...integer(utf8(value).length, 4), ...utf8(value)];

function same(actual, expected, label) {
    assert.equal(Buffer.compare(Buffer.from(actual), Buffer.from(expected)), 0, label);
}

// Events. Text of every length near the sizes of the encoder's buffers moves the next field across a boundary.
const HANDLER = (1n << 63n) + 5n;
const modifiers = { alt: false, ctrl: true, meta: false, shift: true };
const input = value => [
    { event: 'input', node: 5, handler: HANDLER, fields: { value, checked: true, composing: false } },
    [3, ...integer(5, 4), ...integer(HANDLER, 8), ...text(value), 1, 0],
];
const click = [
    { event: 'click', node: 9, handler: 7n, fields: { button: 0, x: 2.5, y: -4, modifiers, detail: 1 } },
    [1, ...integer(9, 4), ...integer(7, 8), 0, ...double(2.5), ...double(-4), 10, ...integer(1, 4)],
];

function checkEvents(pairs, label) {
    const encoded = encodeEvents(pairs.map(pair => pair[0]));
    same(encoded, [1, ...integer(pairs.length, 4), ...pairs.flatMap(pair => pair[1])], label);
    assert.equal(encoded.buffer.byteLength, encoded.length, `${label}: the buffer holds only the batch`);
    assert.deepEqual(decodeEvents(encoded), pairs.map(pair => pair[0]), `${label}: decoded`);
}

checkEvents([], 'no events');
checkEvents([click], 'one click');
for (let length = 0; length <= 100; ++length) {
    checkEvents([input('a'.repeat(length)), click], `text of ${length} bytes`);
    checkEvents([click, input('é'.repeat(length)), input(''), click], `two-byte text of ${length} characters`);
}
for (const size of [160, 320, 640, 1280, 2560, 5120, 8192, 16384]) {
    for (let length = size - 45; length <= size + 5; ++length) {
        checkEvents([input('b'.repeat(length)), click, click], `text of ${length} bytes`);
    }
}
checkEvents([...Array(700).fill(click), input('é界🎈'.repeat(4000)), ...Array(700).fill(click)], 'a long batch');

// Answers.
const plain = ({ bits = 0n, bytes = [], elements = [] }) =>
    [...integer(bits, 8), ...integer(bytes.length, 4), ...bytes, ...integer(elements.length, 4),
     ...elements.flatMap(plain)];

// The engine's side of one host request. `reply` holds a copy of the answer's bytes.
class Engine {
    HEAPU8 = new Uint8Array(1 << 20);
    top = 64;
    reply = null;

    constructor(name, version, values, overlapping) {
        const place = bytes => {
            const pointer = this._malloc(bytes.length);
            this.HEAPU8.set(bytes, pointer);
            return pointer;
        };
        const report = new DataView(new ArrayBuffer(88));
        const request = values.flatMap(plain);
        report.setBigUint64(24, 11n, true);
        report.setUint32(40, 3, true);
        report.setUint32(44, overlapping ? 1 : 0, true);
        report.setUint32(48, place(request), true);
        report.setUint32(52, request.length, true);
        report.setUint32(72, place(utf8(name)), true);
        report.setUint32(76, utf8(name).length, true);
        report.setUint32(80, version, true);
        this.report = place(new Uint8Array(report.buffer));
    }

    _malloc = size => {
        const pointer = this.top;
        this.top += (size + 7) & ~7;
        return pointer;
    };
    _free = () => {};
    _neura_wasm_interface = () => 1;
    _neura_wasm_open = () => 1;
    _neura_wasm_close = () => {};
    _neura_wasm_advance = () => this.report;
    _neura_wasm_respond = (handle, pointer, size) => {
        this.reply = this.HEAPU8.slice(pointer, pointer + size);
        return 1;
    };
    _neura_wasm_deliver = (handle, sequence, pointer, size) => {
        assert.equal(sequence, 11n);
        return this._neura_wasm_respond(handle, pointer, size);
    };
}

async function answer(name, version, values, host, { overlapping = false, before } = {}) {
    const engine = new Engine(name, version, values, overlapping);
    const execution = new NvmExecution(engine, new Uint8Array(1), { host });
    execution.advanceSlice();
    await execution.serveRequest();
    if (overlapping) {
        await new Promise(resolve => setImmediate(resolve));
        before?.();
        assert.equal(execution.deliverReady(), 1);
    }
    execution.close();
    return engine.reply;
}

const success = value => [1, ...plain(value)];
const failure = code => [0, ...plain({ bits: BigInt(code) })];

same(await answer('neura.clock.monotonic', 1, [], { clockMonotonic: () => -2n }),
     success({ bits: (1n << 64n) - 2n }), 'a negative integer');
same(await answer('neura.clock.wall', 1, [], { clockWall: () => ({ seconds: 12n, nanos: 34 }) }),
     success({ elements: [{ bits: 12n }, { bits: 34n }] }), 'a tuple');
same(await answer('neura.console.write_line', 1, [{ bytes: utf8('hi') }], { console: () => true }),
     success({}), 'no value');
same(await answer('neura.console.write_line', 1, [{ bytes: utf8('hi') }], { console: () => false }),
     failure(1), 'an error');
for (const size of [0, 1, 255, 70000]) {
    const bytes = Uint8Array.from({ length: size }, (_, index) => index % 251);
    same(await answer('neura.entropy.fill', 1, [{ bits: BigInt(size) }], { entropy: () => bytes }),
         success({ bytes }), `${size} bytes`);
}

// A fetch answer nests a list of texts. Its body is a view into a larger buffer, which the host changes after the
// answer is ready and before the engine takes it.
const buffer = Uint8Array.from({ length: 64 }, (_, index) => index);
const body = buffer.subarray(8, 40);
const headers = [['content-type', 'text/plain'], ['x-é', ''], ['x-界', '🎈'.repeat(50)]];
const expected = success({ elements: [
    { bits: 200n }, { elements: headers.flat().map(value => ({ bytes: utf8(value) })) },
    { bytes: [...body] }, { bytes: [] },
] });
const fetchArguments = [
    { bytes: utf8('GET') }, { bytes: utf8('/a') }, { elements: [] }, {}, { bits: 1000n }, { bits: 1n },
];
same(await answer('neura.http.fetch', 2, fetchArguments, { http: { fetch: async () => ({ status: 200, headers, body }) } },
                  { overlapping: true, before: () => buffer.fill(255) }), expected, 'a queued fetch answer');

console.log('The events and answers of the browser host have the documented bytes.');
