# Browser host

This directory holds the browser host of Neura web applications: the NVM adapter `nvm.js`, the UI and history services `ui.mjs` and their encodings `ui-wire.mjs`, the DOM adapter `dom.mjs`, the HTTP client `fetch.mjs`, and the bundle's start module `boot.mjs`. [Application host providers](../../docs/runtime/Providers.md) owns their contracts.

## DOM adapter

`dom.mjs` applies a decoded commit to a browser element owned by a `DomRoot`. The caller supplies operation order and identity decisions. The root keeps its managed elements, text nodes, and installed listeners between commits.

`new DomRoot(element, queueEvent, options)` opens a root. `queueEvent` receives an immutable event snapshot with the decoded node and handler IDs. Modifier handling occurs during native dispatch, before event delivery. Call `close()` to release the root and detach its listeners.

A template names each bundled media file `assets/<digest>.<extension>`, relative to the bundle. `options.assetBase`, the URL of the bundle's directory, makes such a value resolve against the bundle rather than the page: the adapter rewrites a `src` (of `img`, `source`, `video`, `audio` or `track`), a `poster`, each URL of a `srcset`, and the `href` of an SVG `use`, when the value begins with `assets/`, to an absolute URL. A link's `href` and every other attribute are written as committed. Without the option nothing is rewritten, which suits hash routing, where the page is the bundle's `index.html`; under history routing, a deep link such as `/parts/7` needs it.

### Taking over a server-rendered page

For a server-rendered target, `early.js` captures input before the browser parses the mount.
The bundle loads it with subresource integrity and the normal script policy.
`boot.mjs` verifies the page's opaque
[continuation](../../docs/apps/Projects.md#server-rendering) against the bundle and history location.
The adapter opens a fresh UI host and registers the original templates in order. The saved commit
passes through the normal decoder. The DOM adapter adopts a complete match, preserves edits and
replays queued events to the adopted targets. A mismatch rebuilds the tree. A missing or rejected
continuation starts the client at its entry point. `data-neura-hydration` on the document element
reports `resumed` or `client`.

### Decoded operations

Use node ID 0 for the container when an operation names its parent. Insertion uses a sibling ID in `before` or `null` to append. A subtree removal releases all its descendant IDs. Each following phase consumes the node IDs that the earlier phases leave.

| Phase | Operation | Fields after `op` |
| --- | --- | --- |
| Remove | `remove` | `id` |
| Create or move | `element` | `id`, `name`, Boolean `svg`, `parent`, `before` |
| Create or move | `text` | `id`, `value`, `parent`, `before` |
| Create or move | `move` | `id`, `parent`, `before` |
| Content | `setText` | `id`, `value` |
| Content | `attribute` | `id`, `name`, string `value` or `null` to remove |
| Content | `variable` | `id`, `name`, `value` with `number` and `unit`, or `null` to remove |
| Handler | `handler` | `id`, `event`, `handler` or `null` to detach, Boolean `preventDefault` and `stopPropagation`, optional Booleans `capture`, `passive` and `once` |
| Property | `property` | `id`, `name`, string or Boolean `value` |

A [server-rendered page](../../docs/apps/Projects.md#server-rendering) marks its mount with
`data-neura-ssr`. The adapter validates the first batch, checks the server DOM against it and adopts matching
nodes. The commit supplies every node id and listener. An incompatible tree is replaced once. Subsequent
commits follow the normal update path.

`apply(operations)` validates the whole batch before changing the DOM. It throws `InvalidBatch` for a bad batch and accepts a subsequent valid one. A batch is bad when it asks for an element templates do not offer; an attribute name other than those the checker allows on the element, `aria-*` and `data-*`, written in lowercase except `viewBox` and `pathLength` on SVG elements; a URL attribute (`href`, `src`, `poster`, `cite`, `action`, `formaction`) whose value is neither a relative reference nor an `http`, `https`, `mailto` or `tel` URL, or that holds a space, a control character or a backslash; a `srcset` with a URL, split as HTML parses a `srcset`, that is not relative, `http` or `https` by the same rule; an SVG presentation attribute whose value holds a quote, a backslash, or a function other than those the checker lists (colour, transform, filter and math functions, and `url(#name)`), with no `var(...)`; or an event or DOM property the element does not offer. The checker refuses these too. Templates have no `form` attribute. The adapter does not check what it cannot see in one operation: the type of a value, whether a value was written in the template or bound, the rules for static values only (a bare boolean attribute, a static `srcset`, SVG content other than the root's `class`, `aria-*` and `var:`), the id that `<label for>` must name, unique ids, element nesting, and a local media file's presence.

A root is not mounted inside a form, since the template's controls would join that form. The adapter checks this when the root opens and at each batch: `new DomRoot` throws `RootFault`, and `UiHost.openRoot` answers error 3, for a form or an element inside one, and `apply` throws `InvalidBatch` for every batch while the root has a form ancestor. A page that moves a live root into a form therefore has its next batch and every later one refused, and the adapter takes back nothing already applied. An id is document-wide, so a template's `<label for>` can name a control of the page that has the same id and comes first: the adapter cancels every click on a label inside the root whose `for` resolves to a control outside it, so that label is inert, a click on its children included, and a control it wraps does not toggle. A template sees exactly this when the page has the same id earlier in the document, even if the template has a control with that id of its own. A label of a control inside the root works as usual. `list`, `headers`, `<output for>` and the `aria-*` references cause no action, and the adapter leaves them. An embedder whose page has ids of its own mounts the root in a shadow tree, where a template's ids do not reach the page's: `new UiHost({ document: shadowRoot })` opens roots by selector inside that shadow root, and the browser tests open one there, commit to it, take an event from it, move the focus in it, and check that its label does not reach a page element with the same id.

`tests/apps/ui-ops/host-rules.py` (CTest `app-ui-host-rules`) reads the source of both sides and fails when the adapter's tables of these rules and the checker's differ, when a piece of code that holds one of them changes on either side other than in its comments and messages, or when the text of `write()` no longer contains its calls of the name and value checks; it does not run the adapter. The shared cases in `tests/apps/ui-ops/attribute-cases.json` test the rules themselves: `attribute-cases.py` (CTest `app-ui-attribute-cases`) runs them through `neura check`, and `host-node-test.mjs` (CTest `app-ui-host-node`, registered wherever Node is found) runs them, with the adapter's own checks of values, operation copies and a root inside a form, through `validateBatch`, the validation `apply` makes, in Node without a DOM. The browser tests run them through `apply`. If a browser operation fails while applying a valid batch, the root throws `RootFault` and suppresses event delivery. Earlier mutations stay in place. `reset()` empties the root, detaches its listeners, and clears the fault so the caller can commit a fresh tree.

Property writes skip equal values and clamp the existing selection when a focused text input or textarea gets shorter. During composition, the adapter retains the latest requested value until `compositionend`. A listener raised while applying a commit queues its snapshot for delivery after the commit.

A template's `id` and `name` values are document-wide names, as in any HTML page: a form or image named `createElement` shadows `document.createElement`, a control named `insertBefore` shadows its form's `insertBefore`, and an element with an `id` shadows the window's `addEventListener`. The adapter does not refuse such names, since a valid program may name an input `title`. Instead `dom.mjs`, `ui.mjs` and `boot.mjs` call every DOM member they use through the interface that defines it, captured when `dom.mjs` loads, so a page's names cannot break them. The page's own scripts still see the shadowed members.

The provider's binary encoding, service handles, and event queue sit outside this decoded API. The [operation corpus](../../tests/apps/ui-ops/batches.json) can be read by another host independently of browser event fixtures. Its entries marked with a `source` are generated by `tests/apps/ui-ops/reconcile.py` from the reconciler's own commits; each commit also lists the node identities (`ids`, an id and the child path that holds it) and the handlers (`events`) that must survive, and the custom properties (`vars`) and DOM properties (`props`) of each node.

### Verification

Run `python3 tests/apps/ui-ops/browser.py`, which uses local Chromium and Firefox; `--browser` names other browsers, by name on `PATH` or by path, and `--require-all-browsers` fails the run, instead of leaving a browser out, when one is not found. CTest runs it as `app-ui-dom-browser` when `NEURA_TEST_BROWSERS` names the browsers. The tests exercise native DOM mutation, user-facing selection state, event modifiers, listener identity, rejected batches, the attribute and URL rules, a root inside a page's form and one the page moves into a form, labels of page controls, the values that make a browser fetch, fault and reset behavior, and injected composition events. That `apply` writes what validation accepted, rather than some other DOM change, is checked only by these browser tests, which CI runs in Edge and Chrome on the Tier 1 Windows shards and in Chrome and Firefox in the Tier 1 Linux x86-64 job. Physical IME behavior requires a manual platform run.

## NVM execution

Configure the `wasm-runtime` preset with `-DNEURA_WASM_HOST=ON`. The `neura_wasm` target produces `nvm.mjs` and `nvm.wasm` in the preset's build directory. Instantiate the generated module, then pass it and the NVR bytes to `new NvmExecution(module, image, { args, host, tier, maxSteps })` from `nvm.js`. `maxSteps` is a `BigInt` step limit for the whole run; `0n`, the default, keeps the runtime's limit of 100,000,000 steps, and a bundle's boot module passes the largest value, since an application runs as long as its page. The constructor checks the [browser adapter interface](../../docs/runtime/Providers.md#browser-adapter-interface) version, verifies the image, and binds every import before execution starts. Each instance owns its frames, heap, scheduler, and proof queue. Call `close()` when finished.

The members of `host` grant [the browser services](../../docs/runtime/Providers.md#browser-services). A service the host does not grant still binds and answers error 14. `browserHost({ output, ui, history, http })` returns the defaults of a page: console lines on `console.log`, the page's clocks, timers for sleeps, `crypto.getRandomValues` for entropy, the UI and history services when given a `UiHost` and a `HistoryHost` from `ui.mjs`, and [`neura.http.fetch`](../../docs/runtime/Providers.md#http-fetch) when given a `FetchHost` from `fetch.mjs`.

| Member | Called as | Answer |
| --- | --- | --- |
| `console` | `console(line, context)`; the line includes its LF | `false` for a failed write, or `true` or `undefined` |
| `consoleWrite` | `consoleWrite(stream, bytes, context)`; stream 1 is stdout and 2 stderr | The number of bytes written |
| `clockWall` | `clockWall(context)` | `{ seconds, nanos }` with `seconds` a signed 64-bit `BigInt` and `nanos` an integer in `[0, 1000000000)` |
| `clockMonotonic` | `clockMonotonic(context)` | A signed 64-bit `BigInt` in nanoseconds |
| `sleep` | `sleep(nanos, context)` | `undefined` when the time has passed |
| `entropy` | `entropy(count, context)` | A `Uint8Array` of `count` bytes |
| `ui` | A `UiHost`: `openRoot`, `closeRoot`, `template`, `commit`, `nextEvents`, `stats`, `focus` | As [UI services](../../docs/runtime/Providers.md#ui-services) |
| `history` | A `HistoryHost`: `current`, `push`, `replace`, `next`, `link` | As [History services](../../docs/runtime/Providers.md#history-services) |

Every answer may instead be `{ error }` with a positive uint32 host error code, or a promise of either. `context.sequence` is the request's `BigInt` sequence number, from zero in each execution. A cancellable request also has `context.signal`, an `AbortSignal`. A service that throws, or whose promise rejects, closes the execution.

`run()` drives the execution until it completes or traps, as [Scheduling](../../docs/runtime/Providers.md#scheduling) describes: it answers requests, delivers overlapping answers at scheduling points, gives the task clock to timers, and waits for an answer or a timer without polling. It checks the browser's work budget after each 4,096-step slice or intervening event. It defaults to 8 ms with a configurable ceiling of 50 ms. A charged kernel or a parallel join runs atomically, so that operation can pass the next step sample. An idle callback may attempt one queued proof after the page has had an event turn, and while the run waits. Pass `hasPendingEvents` when a host has queued events of its own; a `UiHost` reports its count as `queued`. `onProof` receives the duration of an idle attempt in milliseconds. Embedders can also drive the instance through `advanceSlice()`, `serveRequest()`, `cancelRequest()`, `deliverReady()`, `advanceClock()` and `proveOneIdle()`.

## UI services

The [root opening service](../../docs/runtime/Providers.md#ui-services)
passes `clickPositions: false` to `UiHost.openRoot` for version 2. On
these roots `DomRoot` can dispatch a click without asking the browser
for the element's bounding rectangle. Direct users of either class get
the usual coordinates by default. Pointer events always include positions.

For a mounted `ui.use_live` endpoint, `FetchHost` intercepts the pair of private request headers `Neura-Stream` (`open`, `next` or `close`) and `Neura-Stream-Id` before sending any request. The initial call starts a fetch. Each read returns one complete newline-delimited JSON record as bytes, or status 204 at end of stream. A reader counts toward W-4 until it closes. W-3 bounds one record. Cancellation or an explicit close aborts the reader and releases its slot. Each execution supplies its own lifetime signal. Closing an execution also releases readers between pulls, without affecting another execution that uses the same provider and stream number. Requests carrying `Neura-Version` reject redirects so that a redirect cannot replay a write.

`ui.mjs` serves the UI and history groups over `DomRoot`, and `ui-wire.mjs` decodes [commits](../../docs/runtime/Providers.md#commit-encoding) and encodes [events](../../docs/runtime/Providers.md#event-encoding). Each root queues its events, coalesces `pointermove` and `scroll`, and reports overflow at the limit U-7. A commit marks `neura:first-commit` once and `neura:commit-end` after each, for the browser budgets. `new UiHost({ assetBase })` passes `assetBase` to each root's `DomRoot`; the boot module of a bundle sets it to the bundle's directory. `new HistoryHost({ mode, base })` keeps the path in the fragment (`hash`, the default) or in the URL below `base` (`history`). A cancelled `nextEvents` or `next` whose answer the adapter discarded returns what it took to the queue, so `Std.Web` can race them against each other and against command completions without losing an event.

## Runtime checks

Run `python3 tests/wasm/check-host.py --neura /path/to/neura --browser chromium --browser firefox` after building `neura_wasm`. The check builds the fixtures once, records native tier-0 output and counters, and compares the same images under Node and the selected local browsers.

Run `python3 tests/apps/web/check.py --neura /path/to/neura --browser chromium --browser firefox` for the services. It round-trips the operation corpus and every operation and event kind through the encodings, runs sleeping and cancelled tasks against native output, sends the corpus through `neura.ui.commit`, checks the event queue, and runs a counter image that mounts a button, receives injected clicks and commits a new label for each.

Run `python3 tests/apps/web/bundle-check.py --neura /path/to/neura` to assemble a [web bundle](../../docs/runtime/Providers.md#web-bundles) with `scripts/build-web-bundle.py` and load it from a static file host in headless Chromium: under its content-security policy, from a deep path, with `nvm.wasm` served as `application/wasm` and as `application/octet-stream`, and with a changed image, which must not start.

Run `python3 tests/wasm/bench.py --neura /path/to/neura --browser chromium` to time the bench-wall programs in `nvm.wasm` against the native runner, with function programs and with regions, and to report the longest idle proof.
