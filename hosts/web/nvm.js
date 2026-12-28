// The browser adapter of nvm.wasm (docs/runtime/Providers.md, "Browser
// adapter interface"). It loads and binds an image, runs it in slices,
// serves its host requests, and drives its scheduler's waits and timers.
import { decodeCommit, decodedCommitHandlers, WireError } from './ui-wire.mjs';

export const ADAPTER_INTERFACE = 1;
const driven = Symbol('driven execution');

const signals = ['yield', 'completed', 'trapped', 'host', 'poll', 'waiting', 'cancel'];
const maxI64 = (1n << 63n) - 1n;
const maxU64 = (1n << 64n) - 1n;
const sliceSteps = 4096;
const reportSize = 88;
const decoder = new TextDecoder('utf-8', { ignoreBOM: true });
const strictText = new TextDecoder('utf-8', { fatal: true, ignoreBOM: true });
const encoder = new TextEncoder();
const empty = new Uint8Array(0);

export const HOST_ERRORS = Object.freeze({
    notFound: 1, alreadyExists: 3, invalidInput: 4, timedOut: 12, unsupported: 13, capabilityDenied: 14,
    cancelled: 15, other: 100,
});

const monotonicNanos = () => BigInt(Math.round(performance.now() * 1e6));

function int64(value) {
    if (typeof value !== 'bigint' || value < -maxI64 - 1n || value > maxI64) {
        throw new TypeError('a 64-bit host value must be a signed 64-bit BigInt');
    }
    return value;
}

// Host values on the wire (Providers.md, "Value wire"): 64 bits, a byte
// count and bytes, an element count and elements, little-endian.
function valueSize(value) {
    let size = 16 + (value.bytes?.length ?? 0);
    if (value.elements) {
        for (const element of value.elements) size += valueSize(element);
    }
    return size;
}

function encodeValue(out, view, at, value) {
    const bytes = value.bytes ?? empty;
    view.setBigUint64(at, value.bits ?? 0n, true);
    view.setUint32(at + 8, bytes.length, true);
    at += 12;
    if (bytes.length) {
        out.set(bytes, at);
        at += bytes.length;
    }
    view.setUint32(at, value.elements?.length ?? 0, true);
    at += 4;
    if (value.elements) {
        for (const element of value.elements) at = encodeValue(out, view, at, element);
    }
    return at;
}

function encodeCompletion(success, value) {
    // A queued completion owns its bytes, even when the host reuses a
    // response buffer before the VM resumes.
    const out = new Uint8Array(1 + valueSize(value));
    out[0] = success ? 1 : 0;
    encodeValue(out, new DataView(out.buffer), 1, value);
    return out;
}

function decodeValues(bytes) {
    const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
    let at = 0;
    const value = () => {
        const bits = view.getBigUint64(at, true);
        const size = view.getUint32(at + 8, true);
        const data = bytes.slice(at + 12, at + 12 + size);
        at += 12 + size;
        const count = view.getUint32(at, true);
        at += 4;
        const elements = [];
        for (let i = 0; i < count; ++i) elements.push(value());
        return { bits, bytes: data, elements };
    };
    const values = [];
    while (at < bytes.length) values.push(value());
    return values;
}

// Argument and result conversions by host type.
const argument = {
    text: value => {
        try {
            return strictText.decode(value.bytes);
        } catch {
            throw new TypeError('the NVM passed text that is not UTF-8');
        }
    },
    int32: value => Number(BigInt.asIntN(32, value.bits)),
    int64: value => BigInt.asIntN(64, value.bits),
    uint32: value => Number(BigInt.asUintN(32, value.bits)),
    bytes: value => value.bytes,
    // A text list of alternating header names and values, as [name, value] pairs.
    pairs: value => {
        if (value.elements.length % 2) throw new TypeError('header names and values must alternate');
        const pairs = [];
        for (let i = 0; i < value.elements.length; i += 2) {
            pairs.push([argument.text(value.elements[i]), argument.text(value.elements[i + 1])]);
        }
        return pairs;
    },
};

const result = {
    void: () => ({}),
    text: value => {
        if (typeof value !== 'string') throw new TypeError('a text result must be a string');
        return { bytes: encoder.encode(value) };
    },
    int64: value => ({ bits: BigInt.asUintN(64, int64(value)) }),
    int32: value => {
        if (!Number.isInteger(value) || value < -(2 ** 31) || value >= 2 ** 31) {
            throw new TypeError('an int32 result must be an integer in range');
        }
        return { bits: BigInt.asUintN(32, BigInt(value)) };
    },
    bytes: value => {
        if (!(value instanceof Uint8Array)) throw new TypeError('a byte list result must be a Uint8Array');
        return { bytes: value };
    },
    wall: value => {
        if (!value || !Number.isInteger(value.nanos) || value.nanos < 0 || value.nanos >= 1e9) {
            throw new TypeError('a wall clock must return integral nanos within a second');
        }
        return { elements: [{ bits: BigInt.asUintN(64, int64(value.seconds)) }, { bits: BigInt(value.nanos) }] };
    },
    // neura.http.fetch: [uint32 status, text list of alternating header names and values, List<uint8> body].
    response: value => {
        if (!value || !Number.isInteger(value.status) || value.status < 0 || value.status > 0xffffffff ||
            !Array.isArray(value.headers) || !(value.body instanceof Uint8Array)) {
            throw new TypeError('a fetch result is { status, headers, body }');
        }
        const headers = value.headers.flatMap(pair => {
            if (!Array.isArray(pair) || pair.length !== 2) throw new TypeError('a header is a [name, value] pair');
            return pair.map(text => result.text(text));
        });
        return { elements: [{ bits: BigInt(value.status) }, { elements: headers }, { bytes: value.body }] };
    },
    responseWithOrigin: value => {
        const reply = result.response(value);
        reply.elements.push(result.text(''));
        return reply;
    },
    stats: value => {
        if (!Array.isArray(value) || value.length !== 4) throw new TypeError('UI stats are four counts');
        return { elements: value.map(count => ({ bits: BigInt.asUintN(64, int64(BigInt(count))) })) };
    },
};

// The services the adapter can serve, by name and interface version. `group`
// is the host key that grants them; `call` receives the host, the converted
// arguments and the request context.
const services = new Map();
function service(key, group, parameters, success, call) {
    services.set(key, { group, parameters: parameters.map(type => argument[type]), success: result[success], call });
}
service('neura.console.write_line/1', 'console', ['text'], 'void', (host, [line], context) => {
    const written = host.console(`${line}\n`, context);
    const failed = reply => (reply === false ? { error: 1 } : reply === undefined || reply === true ? undefined : reply);
    if (written && typeof written.then === 'function') return written.then(failed);
    if (written !== undefined && typeof written !== 'boolean') {
        throw new TypeError('the console service must return a Boolean or undefined');
    }
    return failed(written);
});
service('neura.console.write/1', 'consoleWrite', ['int32', 'bytes'], 'int32',
    (host, [stream, bytes], context) => host.consoleWrite(stream, bytes, context));
service('neura.clock.wall/1', 'clockWall', [], 'wall', (host, _, context) => host.clockWall(context));
service('neura.clock.monotonic/1', 'clockMonotonic', [], 'int64', (host, _, context) => host.clockMonotonic(context));
service('neura.clock.sleep/1', 'sleep', ['int64'], 'void', (host, [nanos], context) => host.sleep(nanos, context));
service('neura.clock.sleep/2', 'sleep', ['int64'], 'void', (host, [nanos], context) => host.sleep(nanos, context));
service('neura.entropy.fill/1', 'entropy', ['int32'], 'bytes', (host, [count], context) => host.entropy(count, context));
service('neura.ui.root.open/1', 'ui', ['text'], 'int64', (host, [selector], c) => host.ui.openRoot(selector, c));
service('neura.ui.root.open/2', 'ui', ['text'], 'int64',
    (host, [selector], c) => host.ui.openRoot(selector, { ...c, clickPositions: false }));
service('neura.ui.root.close/1', 'ui', ['int64'], 'void', (host, [root], c) => host.ui.closeRoot(root, c));
service('neura.ui.template/1', 'ui', ['int64', 'text'], 'int64', (host, [root, text], c) => host.ui.template(root, text, c));
service('neura.ui.commit/1', 'ui', ['int64', 'bytes'], 'void', (host, [root, bytes], c) => host.ui.commit(root, bytes, c));
service('neura.ui.event.next/1', 'ui', ['int64', 'int32'], 'bytes', (host, [root, max], c) => host.ui.nextEvents(root, max, c));
service('neura.ui.stats/1', 'ui', ['int64'], 'stats', (host, [root], c) => host.ui.stats(root, c));
service('neura.ui.focus/1', 'ui', ['int64', 'text'], 'void', (host, [root, id], c) => host.ui.focus(root, id, c));
service('neura.history.current/1', 'history', [], 'text', (host, _, c) => host.history.current(c));
service('neura.history.push/1', 'history', ['text'], 'text', (host, [path], c) => host.history.push(path, c));
service('neura.history.replace/1', 'history', ['text'], 'text', (host, [path], c) => host.history.replace(path, c));
service('neura.history.next/1', 'history', [], 'text', (host, _, c) => host.history.next(c));
service('neura.history.link/1', 'history', ['text'], 'text', (host, [path], c) => host.history.link(path, c));
service('neura.bridge.call/1', 'bridge', ['text', 'bytes'], 'bytes', async (host, [name, bytes], { signal }) => {
    let stop;
    try {
        const reply = await host.bridge.call(name, bytes, cancel => {
            stop = () => cancel();
            if (signal?.aborted) stop();
            else signal?.addEventListener('abort', stop, { once: true });
        });
        return reply.status === 0 ? reply.bytes : { error: reply.status };
    } catch {
        return { error: 100 };
    } finally {
        if (stop) signal?.removeEventListener('abort', stop);
    }
});
const fetch = (host, [method, url, headers, body, timeout, credentials], context) =>
    host.http.fetch({ method, url, headers, body, timeout, credentials }, context);
const fetchParameters = ['text', 'text', 'pairs', 'bytes', 'int64', 'uint32'];
service('neura.http.fetch/1', 'http', fetchParameters, 'response', fetch);
service('neura.http.fetch/2', 'http', fetchParameters, 'responseWithOrigin', fetch);

function completionFor(adapter, value) {
    if (value && typeof value === 'object' && 'error' in value && Object.keys(value).length === 1) {
        if (!Number.isInteger(value.error) || value.error < 1 || value.error > 0xffffffff) {
            throw new TypeError('a host error must be a positive uint32');
        }
        return encodeCompletion(false, { bits: BigInt(value.error) });
    }
    return encodeCompletion(true, adapter.success(value));
}

const isThenable = value => value !== null && typeof value === 'object' && typeof value.then === 'function';

function wasmError(module) {
    return new Error(module.UTF8ToString(module._neura_wasm_error()));
}

function withMemory(module, size, use) {
    const pointer = module._malloc(Math.max(size, 1));
    if (!pointer) throw new Error('the WebAssembly allocator could not grow');
    try {
        return use(pointer >>> 0);
    } finally {
        module._free(pointer);
    }
}

function withBytes(module, bytes, use) {
    return withMemory(module, bytes.length, pointer => {
        module.HEAPU8.set(bytes, pointer);
        return use(pointer, bytes.length);
    });
}

function withArguments(module, args, use) {
    const texts = args.map(arg => {
        if (typeof arg !== 'string') throw new TypeError('program arguments must be text');
        return encoder.encode(arg);
    });
    const tableSize = texts.length * 8;
    const totalSize = texts.reduce((sum, text) => sum + text.length, tableSize);
    if (totalSize > 0xffffffff) throw new RangeError('arguments exceed wasm32 memory');
    return withMemory(module, totalSize, table => {
        const view = new DataView(module.HEAPU8.buffer, table, tableSize);
        let offset = table + tableSize;
        for (const [index, text] of texts.entries()) {
            view.setUint32(index * 8, offset, true);
            view.setUint32(index * 8 + 4, text.length, true);
            module.HEAPU8.set(text, offset);
            offset += text.length;
        }
        return use(table, texts.length);
    });
}

// Reads the report before anything else calls into the module: memory growth
// detaches earlier views of HEAPU8.
function readReport(module, pointer, applyCommit) {
    const memory = module.HEAPU8;
    const view = new DataView(memory.buffer, pointer >>> 0, reportSize);
    const kind = signals[view.getUint32(40, true)];
    const flags = view.getUint32(44, true);
    const report = {
        kind,
        steps: view.getBigUint64(0, true),
        peakHeapCells: view.getBigUint64(8, true),
        peakStackCells: view.getBigUint64(16, true),
    };
    const bytes = offset => {
        const start = view.getUint32(offset, true);
        const length = view.getUint32(offset + 4, true);
        // Decode directly from linear memory. decodeValues copies each
        // payload before any callback can grow memory or retain its bytes.
        return memory.subarray(start, start + length);
    };
    if (kind === 'completed' || kind === 'trapped') report.status = view.getInt32(56, true);
    if (kind === 'trapped') {
        report.reason = view.getUint32(60, true);
        report.function = view.getUint32(64, true);
        report.block = view.getUint32(68, true);
        report.diagnostic = decoder.decode(bytes(48));
    }
    if (kind === 'host') {
        report.service = `${decoder.decode(bytes(72))}/${view.getUint32(80, true)}`;
        report.sequence = view.getBigUint64(24, true);
        report.overlapping = (flags & 1) !== 0;
        report.cancellable = (flags & 2) !== 0;
        if (flags & 8) {
            if (!applyCommit || flags !== 8 || report.service !== 'neura.ui.commit/1') {
                throw new Error('unexpected compact UI report');
            }
            // Decode before calling out. Only owned values leave the reader,
            // including when DOM callbacks grow or re-enter the module.
            const root = view.getBigInt64(32, true);
            let operations;
            try {
                operations = decodeCommit(bytes(48));
            } catch (error) {
                if (!(error instanceof WireError)) throw error;
            }
            report.commit = () => applyCommit(root, operations);
        } else report.arguments = decodeValues(bytes(48));
    }
    if (kind === 'poll' || kind === 'waiting') {
        report.timer = (flags & 4) !== 0;
        const deadline = view.getBigInt64(32, true);
        report.deadline = report.timer && deadline !== maxI64 ? deadline : null;
    }
    if (kind === 'cancel') report.sequence = view.getBigUint64(24, true);
    return Object.freeze(report);
}

// Nested zero-delay timers are clamped by browsers. Yield to a fresh
// browser task without accumulating timer delays through a long render.
const browserYield = () => {
    if (globalThis.scheduler?.yield) return globalThis.scheduler.yield();
    if (!globalThis.document || typeof MessageChannel !== 'function') return new Promise(r => setTimeout(r, 0));
    return new Promise(resolve => {
        const { port1, port2 } = new MessageChannel();
        port1.onmessage = () => {
            port1.close();
            port2.close();
            resolve();
        };
        port2.postMessage(null);
    });
};

// A timed-out idle callback leaves the proof queued. Waiting for the next
// idle opportunity must not keep runnable Neura work blocked indefinitely.
function browserIdle(work) {
    if (typeof globalThis.requestIdleCallback !== 'function') return Promise.resolve();
    return new Promise((resolve, reject) => {
        globalThis.requestIdleCallback(deadline => {
            try {
                if (!deadline.didTimeout && deadline.timeRemaining() > 0) work(deadline);
                resolve();
            } catch (error) {
                reject(error);
            }
        }, { timeout: 8 });
    });
}

// setTimeout takes at most 2^31 - 1 milliseconds; longer waits are chained.
function delay(milliseconds, signal) {
    return new Promise(resolve => {
        let timer;
        const finish = value => {
            clearTimeout(timer);
            signal?.removeEventListener('abort', aborted);
            resolve(value);
        };
        const aborted = () => finish(false);
        const step = remaining => {
            const now = Math.min(remaining, 0x7fffffff);
            timer = setTimeout(() => (remaining > now ? step(remaining - now) : finish(true)), now);
        };
        if (signal?.aborted) return resolve(false);
        signal?.addEventListener('abort', aborted, { once: true });
        step(Math.max(0, milliseconds));
    });
}

// The default services of a browser page. `ui` and `history` are optional
// UiHost and HistoryHost instances (ui.mjs), `http` a FetchHost (fetch.mjs).
export function browserHost({ output = globalThis.console, ui, history, http, bridge } = {}) {
    // Bytes of neura.console.write wait for their LF, per stream, as the page's console takes whole lines.
    const pending = [null, [], []];
    const stdout = new TextDecoder('utf-8');
    const stderr = new TextDecoder('utf-8');
    const host = {
        // A line write finishes the partial stdout line before it, as on a terminal.
        console(line) {
            const text = pending[1].join('') + stdout.decode() + line;
            pending[1] = [];
            output.log(text.endsWith('\n') ? text.slice(0, -1) : text);
        },
        consoleWrite(stream, bytes) {
            if (stream !== 1 && stream !== 2) return { error: HOST_ERRORS.invalidInput };
            const text = (stream === 1 ? stdout : stderr).decode(bytes, { stream: true });
            const lines = (pending[stream].join('') + text).split('\n');
            pending[stream] = [lines.pop()];
            for (const line of lines) (stream === 1 ? output.log : output.error).call(output, line);
            return bytes.length;
        },
        clockWall() {
            const nanos = BigInt(Math.round((performance.timeOrigin + performance.now()) * 1e6));
            return { seconds: nanos / 1_000_000_000n, nanos: Number(nanos % 1_000_000_000n) };
        },
        clockMonotonic: monotonicNanos,
        async sleep(nanos, { signal } = {}) {
            if (nanos < 0n) return { error: HOST_ERRORS.invalidInput };
            if (nanos === 0n) return undefined;
            // A timer may fire a little before the monotonic clock reaches its
            // deadline; the sleep ends only once the clock has.
            const deadline = monotonicNanos() + nanos;
            for (let now = monotonicNanos(); now < deadline; now = monotonicNanos()) {
                if (!await delay(Math.ceil(Number(deadline - now) / 1e6), signal)) return { error: HOST_ERRORS.cancelled };
            }
            return undefined;
        },
        entropy(count) {
            if (count < 0 || count > 1 << 20) return { error: HOST_ERRORS.invalidInput };
            const bytes = new Uint8Array(count);
            for (let at = 0; at < count; at += 65536) globalThis.crypto.getRandomValues(bytes.subarray(at, at + 65536));
            return bytes;
        },
    };
    if (ui) host.ui = ui;
    if (history) host.history = history;
    if (http) host.http = http;
    if (bridge) host.bridge = bridge;
    return host;
}

// Credential bytes never belong in an exported trace. Keep header names
// and order, and compare the same projection during replay. Never modify
// the arguments delivered to the adapter or the response given to Neura.
function traceHeaders(headers) {
    return headers.map(([name, value]) => [
        name, /^(authorization|proxy-authorization|cookie|set-cookie|x-api-key|x-auth-token|x-csrf-token)$/i.test(name)
            ? '[redacted]' : value,
    ]);
}

// These checks are additional safeguards for a recorder that is explicitly enabled.
// Custom protocols and application-specific credentials still need a sensitivity marker.
const credentialFields = new Set([
    'password', 'passwd', 'passphrase', 'newpassword', 'currentpassword', 'onetimecode', 'otp',
    'apikey', 'token', 'accesstoken', 'refreshtoken', 'idtoken', 'clientsecret', 'secret',
    'privatekey', 'sessionid', 'authorization',
]);
function credentialField(name) {
    return credentialFields.has(name.toLowerCase().replace(/[_-]/g, ''));
}

function privateUrl(value) {
    try {
        const url = new URL(value, 'https://trace.invalid/');
        if (url.username || url.password) return true;
        const fragment = url.hash.slice(1);
        return [url.searchParams, new URLSearchParams(fragment.slice(fragment.indexOf('?') + 1))]
            .some(fields => [...fields.keys()].some(credentialField));
    } catch {
        return true;
    }
}

function privatePayload(bytes, headers = []) {
    if (!(bytes instanceof Uint8Array) || !bytes.length) return false;
    const type = headers.find(([name]) => /^content-type$/i.test(name))?.[1] ?? '';
    if (/^application\/x-www-form-urlencoded/i.test(type))
        return [...new URLSearchParams(new TextDecoder().decode(bytes)).keys()].some(credentialField);
    if (!/json/i.test(type) && bytes[0] !== 123 && bytes[0] !== 91) return false;
    try {
        // Inspect names without changing the recorded bytes (notably 64-bit JSON numbers).
        let found = false;
        JSON.parse(new TextDecoder('utf-8', { fatal: true }).decode(bytes), (name, value) => {
            if (credentialField(name)) found = true;
            return value;
        });
        return found;
    } catch {
        // A malformed or excessively nested JSON payload is unsafe to classify.
        return true;
    }
}

// A recording belongs to one image and one execution. Nothing is recorded
// or exported without an explicit BrowserTrace from the embedder.
// Use structuredClone (or IndexedDB) to preserve byte arrays and BigInts.
export class BrowserTrace {
    #entries = [];
    #private = false;
    #reading = false;
    #next = 0;
    #finished = 0;
    #waiting = new Map();

    constructor(recording) {
        if (recording !== undefined) {
            if (!Array.isArray(recording)) throw new TypeError('expected a browser trace');
            this.#entries = structuredClone(recording);
            this.#reading = true;
            const order = new Set();
            for (const item of this.#entries) {
                if (!Number.isSafeInteger(item.order) || item.order < 0 ||
                    item.order >= recording.length || order.has(item.order)) {
                    throw new Error('incomplete browser trace');
                }
                order.add(item.order);
            }
        }
    }

    markPrivate() {
        if (this.#reading) throw new Error('cannot replay a private exchange');
        this.#private = true;
        // Earlier entries may already contain a form value submitted by this request.
        this.#entries.length = 0;
    }

    snapshot() {
        if (this.#private) throw new Error('a private exchange cannot be exported in a browser trace');
        if (this.#finished !== this.#entries.length) throw new Error('pending browser trace requests');
        return structuredClone(this.#entries);
    }

    // Successful endpoint responses carry the id of the server trace,
    // including the SQL host requests issued by that worker.
    get requestIds() {
        return this.#entries.flatMap(item => {
            if (!item.service.startsWith('neura.http.fetch/')) return [];
            const header = item.reply?.headers?.find(([name]) => name.toLowerCase() === 'neura-request-id');
            return header && /^[a-zA-Z0-9-]+$/.test(header[1]) ? [header[1]] : [];
        });
    }

    invoke(service, args, run, { signal } = {}) {
        const http = service.startsWith('neura.http.fetch/');
        const bridge = service.startsWith('neura.bridge.call/');
        const history = service.startsWith('neura.history.');
        if (!this.#private && ((http && (args[2].some(([name]) => /^neura-sensitive$/i.test(name)) ||
            privateUrl(args[1]) || privatePayload(args[3], args[2]))) ||
            (bridge && privatePayload(args[1])) || (history && args.length && privateUrl(args[0])))) {
            this.markPrivate();
        }
        if (this.#private) return run();
        if (http) {
            args = [...args];
            args[2] = traceHeaders(args[2]);
        }
        if (!this.#reading) {
            const item = { service, args: structuredClone(args) };
            this.#entries.push(item);
            const cancel = () => finish({ error: HOST_ERRORS.cancelled });
            const finish = value => {
                signal?.removeEventListener('abort', cancel);
                if (this.#private || item.order !== undefined) return value;
                if ((http && (value?.headers?.some(([name]) => /^(neura-session|neura-sensitive)$/i.test(name)) ||
                    privatePayload(value?.body, value?.headers))) || (bridge && privatePayload(value)) ||
                    (history && typeof value === 'string' && privateUrl(value))) {
                    this.markPrivate();
                    return value;
                }
                item.reply = structuredClone(value);
                if (http && item.reply?.headers) item.reply.headers = traceHeaders(item.reply.headers);
                item.order = this.#finished++;
                return value;
            };
            const answer = run();
            item.async = isThenable(answer);
            if (!item.async) return finish(answer);
            if (signal?.aborted) cancel();
            else signal?.addEventListener('abort', cancel, { once: true });
            return Promise.resolve(answer).then(finish);
        }
        const entry = this.#entries[this.#next++];
        // Converted host arguments are primitives, arrays and byte lists.
        const equal = (a, b) => {
            if (a === b) return true;
            if (a instanceof Uint8Array)
                return b instanceof Uint8Array && a.length === b.length && a.every((v, i) => v === b[i]);
            return Array.isArray(a) && Array.isArray(b) && a.length === b.length && a.every((v, i) => equal(v, b[i]));
        };
        if (!entry || entry.service !== service || !equal(entry.args, args))
            throw new Error('browser trace differs at request ' + this.#next + ' (' + service + ')');
        // A later request can finish first. Release overlapping replies in
        // completion order, without reissuing a fetch or a bridge call.
        const flush = () => {
            while (this.#waiting.has(this.#finished)) {
                const done = this.#waiting.get(this.#finished);
                this.#waiting.delete(this.#finished++);
                done();
            }
        };
        if (entry.async) return new Promise(resolve => {
            this.#waiting.set(entry.order, () => resolve(structuredClone(entry.reply)));
            queueMicrotask(flush);
        });
        flush();
        if (entry.order !== this.#finished) throw new Error('browser trace completion order differs');
        this.#finished++;
        flush();
        return structuredClone(entry.reply);
    }
}

export class NvmExecution {
    #trace;
    #httpLifetime;
    #module;
    #handle;
    #host;
    #event;
    #serving = false;
    #running = false;
    // Overlapping requests the host has not answered, by sequence.
    #pending = new Map();
    // Answers waiting for the next scheduling point, in the order they came.
    #ready = [];
    #wake = null;
    #failure = null;
    #compactUi;

    // `regions: true` forms tier 2 regions instead of function programs; it
    // exists to measure the two (Apps030.md, "Execution in the browser").
    constructor(module, image, { args = [], host = {}, trace, tier = 2, maxSteps = 0n, regions = false, resume } = {}) {
        if (typeof module._neura_wasm_interface !== 'function' || module._neura_wasm_interface() !== ADAPTER_INTERFACE) {
            throw new Error(`nvm.wasm does not provide browser adapter interface ${ADAPTER_INTERFACE}`);
        }
        if (!(image instanceof Uint8Array) || image.byteLength > 256 * 1024 * 1024) {
            throw new TypeError('an NVR image must be a Uint8Array within the loader limit');
        }
        if (!Number.isInteger(tier) || tier < 0 || tier > 2) throw new RangeError('invalid NVM tier');
        if (typeof maxSteps !== 'bigint' || maxSteps < 0n || maxSteps > maxU64) {
            throw new RangeError('maxSteps must be an unsigned 64-bit BigInt');
        }
        this.#module = module;
        this.#host = host;
        this.#trace = trace;
        const granted = [];
        for (const [key, adapter] of services) {
            const provider = host[adapter.group];
            if (provider === undefined) continue;
            if (typeof provider !== 'function' && (typeof provider !== 'object' || provider === null)) {
                throw new TypeError(`${adapter.group} must be a function or an object`);
            }
            if (key === 'neura.ui.commit/1' && decodedCommitHandlers.has(provider)) this.#compactUi = provider;
            granted.push(key);
        }
        this.#handle = withArguments(module, args, (argv, argc) => withBytes(module, encoder.encode(granted.join('\n')),
            (grants, grantsSize) => withBytes(module, image, (data, size) =>
                module._neura_wasm_open(data, size, argv, argc, grants, grantsSize, tier | (regions ? 0x100 : 0),
                    maxSteps))));
        if (!this.#handle) throw wasmError(module);
        if (resume !== undefined) {
            try {
                if (!(resume instanceof Uint8Array) || resume.length > 4 * 1024 * 1024 || args.length || trace ||
                    !withBytes(module, resume, (data, size) => module._neura_wasm_resume(this.#handle, data, size))) {
                    throw new Error('invalid UI continuation');
                }
            } catch (error) {
                this.close();
                throw error;
            }
        }
    }

    #liveHandle() {
        if (!this.#handle) throw new Error('the NVM execution is closed');
        if (this.#serving) throw new Error('a service cannot reenter its NVM execution');
        return this.#handle;
    }

    #abandon() {
        // An NDJSON stream can own a reader between host requests.
        this.#httpLifetime?.abort();
        for (const entry of this.#pending.values()) entry.controller?.abort();
        this.#pending.clear();
        this.#ready.length = 0;
    }

    close() {
        if (!this.#handle) return;
        this.#abandon();
        this.#module._neura_wasm_close(this.#liveHandle());
        this.#handle = 0;
        this.#wake?.();
    }

    #fail(error) {
        // A provider may already have produced an external effect. Closing
        // the run prevents the same request from being issued again.
        if (this.#handle) {
            this.#abandon();
            this.#module._neura_wasm_close(this.#handle);
            this.#handle = 0;
        }
        this.#failure ??= error;
        this.#wake?.();
        throw error;
    }

    advanceSlice(budget = sliceSteps, mode) {
        if (!Number.isInteger(budget) || budget < 1 || budget > sliceSteps) {
            throw new RangeError(`a slice requires 1 to ${sliceSteps} steps`);
        }
        // Custom hosts, traces and manual stepping keep the public value
        // wire. Never expose a view of the module's memory to user code.
        let applyCommit;
        const ui = this.#compactUi;
        if (mode === driven && ui && !this.#trace && this.#module._neura_wasm_advance_ui && this.#host.ui === ui) {
            const handler = decodedCommitHandlers.get(ui);
            if (handler && ui.commit === handler.method) applyCommit = handler.apply;
        }
        const advance = applyCommit ? this.#module._neura_wasm_advance_ui : this.#module._neura_wasm_advance;
        const output = advance(this.#liveHandle(), budget);
        if (!output) throw wasmError(this.#module);
        this.#event = readReport(this.#module, output, applyCommit);
        return this.#event;
    }

    #respond(adapter, value) {
        const handle = this.#liveHandle();
        try {
            const reply = completionFor(adapter, value);
            withBytes(this.#module, reply, (pointer, size) => {
                if (!this.#module._neura_wasm_respond(handle, pointer, size)) throw wasmError(this.#module);
            });
            this.#event = undefined;
        } catch (error) {
            this.#fail(error);
        }
    }

    #settle(sequence, adapter, value) {
        const entry = this.#pending.get(sequence);
        if (!entry) return;
        this.#pending.delete(sequence);
        try {
            this.#ready.push([sequence, completionFor(adapter, value)]);
        } catch (error) {
            this.#failure ??= error;
        }
        this.#wake?.();
    }

    // Serves the pending host request. A synchronous answer is given at once.
    // Returns a promise when the host answers a request that does not
    // overlap later; the run stays suspended until it settles. An
    // overlapping request is started and answered at a scheduling point.
    serveRequest() {
        const handle = this.#liveHandle();
        const request = this.#event;
        if (request?.kind !== 'host') throw new Error('there is no pending host request');
        const adapter = services.get(request.service);
        if (!adapter) this.#fail(new Error(`no browser service ${request.service}`));
        const context = { sequence: request.sequence };
        if (adapter.group === 'http') context.lifetime = (this.#httpLifetime ??= new AbortController()).signal;
        let controller;
        if (request.cancellable) {
            controller = new AbortController();
            context.signal = controller.signal;
        }
        let value;
        this.#serving = true;
        try {
            if (Object.hasOwn(request, 'commit')) {
                value = request.commit();
            } else {
                const args = adapter.parameters.map((convert, index) => convert(request.arguments[index]));
                if (this.#trace) {
                    context.markPrivate = () => this.#trace.markPrivate();
                    value = this.#trace.invoke(request.service, args, () => adapter.call(this.#host, args, context), context);
                } else value = adapter.call(this.#host, args, context);
            }
        } catch (error) {
            this.#serving = false;
            this.#fail(error);
        } finally {
            this.#serving = false;
        }
        if (request.overlapping) {
            this.#event = undefined;
            this.#pending.set(request.sequence, { controller });
            Promise.resolve(value).then(answer => this.#settle(request.sequence, adapter, answer), error => {
                if (!this.#pending.delete(request.sequence)) return;
                this.#failure ??= error;
                this.#wake?.();
            });
            return undefined;
        }
        if (isThenable(value)) {
            return value.then(answer => {
                if (this.#handle === handle) this.#respond(adapter, answer);
            }, error => this.#fail(error));
        }
        this.#respond(adapter, value);
        return undefined;
    }

    // A cancelled request answers error 15 unless its answer is already
    // queued, and never answers twice.
    cancelRequest(sequence) {
        const entry = this.#pending.get(sequence);
        if (!entry) return;
        this.#pending.delete(sequence);
        entry.controller?.abort();
        this.#ready.push([sequence, encodeCompletion(false, { bits: BigInt(HOST_ERRORS.cancelled) })]);
    }

    // Delivers queued answers; valid after a poll or wait.
    deliverReady() {
        const handle = this.#liveHandle();
        const ready = this.#ready.splice(0);
        for (const [sequence, reply] of ready) {
            withBytes(this.#module, reply, (pointer, size) => {
                if (!this.#module._neura_wasm_deliver(handle, sequence, pointer, size)) throw wasmError(this.#module);
            });
        }
        return ready.length;
    }

    get pendingRequests() {
        return this.#pending.size;
    }

    // Returns how many timers and deadlines expired.
    advanceClock(now) {
        if (this.#event?.kind !== 'poll' && this.#event?.kind !== 'waiting') {
            throw new Error('the task clock requires a poll or wait event');
        }
        const expired = this.#module._neura_wasm_clock(this.#liveHandle(), int64(now));
        if (expired < 0) throw wasmError(this.#module);
        return expired;
    }

    // Explicit diagnostic only. Traces roots without changing the next
    // collection, step budget, handle identities or execution state.
    get reachable() {
        const handle = this.#liveHandle();
        const module = this.#module;
        const pointer = module._malloc(24);
        if (!pointer) throw new Error('cannot allocate heap counters');
        try {
            if (!module._neura_wasm_reachable(handle, pointer)) throw wasmError(module);
            const view = new DataView(module.HEAPU8.buffer, pointer, 24);
            return { handles: view.getBigUint64(0, true), cells: view.getBigUint64(8, true),
                     textBytes: view.getBigUint64(16, true) };
        } finally {
            module._free(pointer);
        }
    }

    get proofPending() {
        return Boolean(this.#module._neura_wasm_has_proof(this.#liveHandle()));
    }

    // The tier statistics as `neura run --tier-stats` prints them, for measurements.
    get tierStatistics() {
        return this.#module.UTF8ToString(this.#module._neura_wasm_tier_stats(this.#liveHandle()));
    }

    // The function and block of the last idle proof, for measurements.
    get lastProof() {
        const packed = BigInt.asUintN(64, BigInt(this.#module._neura_wasm_last_proof(this.#liveHandle())));
        return { function: Number(packed >> 32n), block: Number(packed & 0xffffffffn) };
    }

    proveOneIdle() {
        const elapsed = this.#module._neura_wasm_prove_idle(this.#liveHandle());
        if (elapsed === -2) throw wasmError(this.#module);
        return elapsed < 0 ? null : elapsed;
    }

    #checkFailure() {
        if (this.#failure) this.#fail(this.#failure);
    }

    // Resolves when an answer is queued, the clock reaches `deadline`, or the
    // run fails or closes. It never polls.
    #sleepUntil(deadline, clock, idle, hasPendingEvents, onProof) {
        if (this.#ready.length || this.#failure || !this.#handle) return Promise.resolve();
        return new Promise((resolve, reject) => {
            let timer, callback;
            const done = () => {
                clearTimeout(timer);
                if (callback !== undefined) globalThis.cancelIdleCallback?.(callback);
                this.#wake = null;
                resolve();
            };
            if (deadline !== null) {
                const nanos = deadline - clock();
                timer = setTimeout(done, nanos <= 0n ? 0 : Math.min(Math.ceil(Number(nanos) / 1e6), 0x7fffffff));
            }
            this.#wake = done;
            // The deadline and wake handler are armed before asking for idle
            // time. Never make input wait for the browser to grant it. An
            // idle callback belongs to this wait only, even after a close.
            if (idle !== browserIdle || typeof globalThis.requestIdleCallback !== 'function') return;
            const available = () => this.#wake === done && !this.#ready.length &&
                (deadline === null || clock() < deadline) && !hasPendingEvents();
            const work = budget => {
                callback = undefined;
                try {
                    if (budget && available() && !budget.didTimeout && budget.timeRemaining() > 0) {
                        this.#proveBatch(budget, available, onProof);
                    }
                    if (available() && this.proofPending) callback = globalThis.requestIdleCallback(work);
                } catch (error) {
                    reject(error);
                    done();
                }
            };
            work(null);
        });
    }

    #proveBatch(budget, available, onProof) {
        const stop = performance.now() + 2;
        do {
            const elapsed = this.proveOneIdle();
            if (elapsed === null) break;
            onProof(elapsed);
        } while (budget && performance.now() < stop && budget.timeRemaining() > 1 &&
                 available() && this.proofPending);
    }

    async #attemptProof(idle, hasPendingEvents, onProof) {
        if (hasPendingEvents() || !this.proofPending) return;
        let available = true;
        try {
            await idle(deadline => {
                if (!available || !this.#handle || hasPendingEvents()) return;
                available = false;
                this.#proveBatch(idle === browserIdle ? deadline : null,
                    () => this.#handle && !this.#ready.length && !hasPendingEvents(), onProof);
            });
        } finally {
            available = false;
        }
    }

    async run({ yieldTask = browserYield, idle = browserIdle, hasPendingEvents = () => false,
                sliceMilliseconds = 8, now = () => performance.now(), onProof = () => {},
                clock = monotonicNanos } = {}) {
        if (this.#running) throw new Error('the NVM is already running');
        if (!Number.isFinite(sliceMilliseconds) || sliceMilliseconds <= 0 || sliceMilliseconds > 50) {
            throw new RangeError('sliceMilliseconds must be greater than zero and at most 50');
        }
        this.#running = true;
        try {
            let started = now();
            for (;;) {
                this.#checkFailure();
                const event = this.advanceSlice(sliceSteps, driven);
                switch (event.kind) {
                case 'completed':
                case 'trapped':
                    this.#abandon();
                    return event;
                case 'host': {
                    const answer = this.serveRequest();
                    if (answer) {
                        await answer;
                        this.#checkFailure();
                        started = now();
                    }
                    break;
                }
                case 'cancel':
                    this.cancelRequest(event.sequence);
                    break;
                case 'poll':
                    this.deliverReady();
                    if (event.timer) this.advanceClock(clock());
                    break;
                case 'waiting': {
                    if (!this.#pending.size && !this.#ready.length && !event.timer) {
                        this.#fail(new Error('the run waits for a host request that was never started'));
                    }
                    for (;;) {
                        if (idle !== browserIdle && !this.#ready.length) {
                            await this.#attemptProof(idle, hasPendingEvents, onProof);
                        }
                        await this.#sleepUntil(event.deadline, clock, idle, hasPendingEvents, onProof);
                        this.#checkFailure();
                        const delivered = this.deliverReady();
                        const expired = event.timer && clock() >= event.deadline ? this.advanceClock(clock()) : 0;
                        if (delivered || expired) break;
                    }
                    started = now();
                    continue;
                }
                }
                if (now() - started < sliceMilliseconds && !hasPendingEvents()) continue;
                await yieldTask();
                await this.#attemptProof(idle, hasPendingEvents, onProof);
                started = now();
            }
        } finally {
            this.#running = false;
        }
    }
}
