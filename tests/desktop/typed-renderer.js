'use strict';

// A generated web client and a generated desktop dispatcher share one real
// bridge. The pipe uses neura run so this test needs no native launcher.
const assert = require('node:assert/strict');
const path = require('node:path');
const { setTimeout: delay } = require('node:timers/promises');
const { app } = require('electron');
const { registerDesktopScheme, runDesktopApplication } = require('../../hosts/desktop/main.js');

const scratch = process.env.NEURA_DESKTOP_TEST_SCRATCH;
app.setPath('userData', path.join(scratch, 'profile'));
if (process.platform === 'darwin') app.setActivationPolicy('prohibited');
registerDesktopScheme();
app.on('browser-window-created', (_, window) => {
    // The IPC fixture runs without showing a window on the developer's desktop.
    window.show = () => {};
    window.webContents.on('console-message', event => console.log(event.message));
});

async function until(test, label) {
    const deadline = Date.now() + 10000;
    while (!await test()) {
        if (Date.now() >= deadline) throw new Error('timeout waiting for ' + label);
        await delay(20);
    }
}

async function test() {
    assert.equal(process.versions.electron, '45.3.3');
    const running = await runDesktopApplication({
        applicationId: 'example.neura.hooks',
        directory: path.join(scratch, 'web'),
        manifestDigest: process.env.NEURA_DESKTOP_TEST_DIGEST,
        registry: Buffer.from('{"operations":["stock.add","stock.slow"],"schema":1}'),
        supportedRequirements: { browserAdapter: 1 },
        nativeChild: { executable: process.env.NEURA_DESKTOP_TEST_NEURA, args: ['run', path.join(scratch, 'desktop.nvr')] },
    }, {
        onNativeFailure: error => console.error(error),
        nativeIO: { onStderr: data => process.stderr.write(data) },
    });
    await until(() => running.windows().length === 1, 'window');
    const { window } = running.windows()[0];
    const evaluate = script => window.webContents.executeJavaScript(script);
    await until(() => evaluate('!!document.getElementById("slow")'), 'mounted renderer');
    assert.equal(window.isVisible(), false);
    const preferences = window.webContents.getLastWebPreferences();
    assert.ok(preferences.sandbox && preferences.contextIsolation && !preferences.nodeIntegration);
    await evaluate('document.getElementById("slow").click()');
    await until(() => running.inFlight(1) === 1, 'slow request');
    await evaluate('document.getElementById("add").click()');
    await until(() => evaluate('document.getElementById("value").textContent === "9223372036854775807"'),
                'exact concurrent reply');
    assert.equal(running.inFlight(1), 1);
    await evaluate('document.getElementById("stop").click()');
    await until(() => evaluate('document.getElementById("state").textContent === "cancelled"'), 'cancelled state');
    await until(() => running.inFlight(1) === 0, 'bridge cancellation');
    console.log('Verified typed desktop renderer, overlapping operations, signed int64 and cancellation');
    window.close();
}

test().catch(error => {
    console.error(error);
    app.exit(1);
});
