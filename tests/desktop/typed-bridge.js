'use strict';

// Exercise the generated Dispatcher over the actual desktop pipe protocol,
// including bytes a conversion through a JavaScript number would change.
const assert = require('node:assert/strict');
const { FrameQueue, NativeChildChannel, NativeFrameKind: Kind, parseRegistry } = require('../../hosts/desktop/main');

function word(value) {
    const result = Buffer.alloc(4);
    result.writeUInt32LE(value);
    return result;
}

function text(value) {
    const bytes = Buffer.from(value);
    return Buffer.concat([word(bytes.length), bytes]);
}

async function exercise() {
    const registry = parseRegistry(Buffer.from('{"operations":["stock.add"],"schema":1}'));
    let queue;
    let open;
    const opened = new Promise(resolve => { open = resolve; });
    const pending = new Map();
    const channel = new NativeChildChannel({
        executable: process.argv[2], args: ['run', process.argv[3]], registryDigest: registry.digest,
    }, {
        onFrame: async ({ kind, body }) => {
            if (kind === Kind.HostCall) {
                assert.equal(body.toString('utf8', 8, 8 + body.readUInt32LE(4)), 'neura.desktop.window.open');
                await queue.send(Kind.HostReturn, Buffer.concat([body.subarray(0, 4), word(0), word(1)]));
                open();
            } else {
                assert.equal(kind, Kind.Return);
                const id = body.readUInt32LE(0);
                assert.ok(pending.has(id));
                pending.get(id)(body);
                pending.delete(id);
            }
        },
        onStderr: data => process.stderr.write(data),
    });
    queue = new FrameQueue(channel);
    try {
        await channel.ready;
        await opened;
        const timeout = Buffer.alloc(8);
        timeout.writeBigInt64LE(30_000_000_000n);
        const call = async (id, json) => {
            const returned = new Promise(resolve => pending.set(id, resolve));
            await queue.send(Kind.Call, Buffer.concat([word(id), word(1), timeout, text('stock.add'), Buffer.from(json)]));
            return returned;
        };
        const [reply, ...invalid] = await Promise.all([
            call(1, '{"id":9223372036854775806,"amount":1}'),
            call(2, '{"id":4,"amount":1,"extra":"ignored"}'),
            call(3, '{"id":1,"id":2}'),
            call(4, '{"id":1}'),
            call(5, '[1,2]'),
            call(6, Buffer.from([0xff])),
        ]);
        assert.equal(reply.readUInt32LE(4), 0);
        assert.equal(reply.subarray(8).toString(), '9223372036854775807');
        for (const failure of invalid) assert.notEqual(failure.readUInt32LE(4), 0);
        const recovered = await call(7, '{"amount":-1,"id":0}');
        assert.equal(recovered.readUInt32LE(4), 0);
        assert.equal(recovered.subarray(8).toString(), '-1');
        await queue.send(Kind.Event, Buffer.concat([word(0), word(1), Buffer.alloc(16), text('')]));
    } finally {
        assert.equal((await channel.close()).code, 0);
    }
}

exercise().catch(error => {
    console.error(error);
    process.exitCode = 1;
});
