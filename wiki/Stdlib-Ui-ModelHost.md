# `Std.Ui.ModelHost`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Ui.ModelHost`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Ui.ModelHost`](#exported-declarations)
- [State and components](https://github.com/libneura/neura/blob/main/docs/apps/Components.md)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **ModelHost** · [`export let modifiers = func(alt: bool, ctrl: bool, meta: bool, shift: bool) -> ui.Modifiers`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L55)
  The modifier keys held during a scripted event: a test passes them to `click`, `pointer_move` and `key`, which give events without one no key held. Since 0.3.1.
- **ModelHost** · [`export const Host = class implements ui.Host, ui.TaskHost, ui.HistoryHost, ui.FocusHost`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L68)
  A host whose document is memory and whose events are scripted. Tagged `.NotThreadSafe`.
- **ModelHost.Host** · [`export let focused: string = ""`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L86)
  The `id` of the element last focused through `focus`, or empty.
- **ModelHost.Host** · [`export last log: List<string> = new`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L88)
  One line per host request, in order.
- **ModelHost.Host** · [`export let refused: int = 0`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L92)
  How many events `post` refused.
- **ModelHost.Host** · [`export const reconcile_commits = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L96)
  Reconciles the commits of the roots opened after this call as the browser host does, and logs their operations, one line each.
- **ModelHost.Host** · [`export const set_root_limit = func(limit: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L113)
  Sets the number of live roots (U-9, default 16).
- **ModelHost.Host** · [`export const click = func(listener: uint64, target: ui.Component, handler: func(ui.ClickEvent) -> void, button: uint8 = 0, x: float64 = 1.0, y: float64 = 2.0, keys: ui.Modifiers? = nil, detail: int32 = 1)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L119)
  Adds a click on `target`'s listener `listener` to the batch being scripted: by default button 0 at (1.0, 2.0), no key held, detail 1.
- **ModelHost.Host** · [`export const pointer_down = func(listener: uint64, target: ui.Component, handler: func(ui.PointerEvent) -> void, x: float64, y: float64, keys: ui.Modifiers? = nil, button: uint8 = 0, kind: ui.PointerKind = ui.PointerKind.Mouse)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L129)
  Adds a pointer press to the batch being scripted: by default button 0 of a mouse, no key held. Since 0.3.1.
- **ModelHost.Host** · [`export const pointer_up = func(listener: uint64, target: ui.Component, handler: func(ui.PointerEvent) -> void, x: float64, y: float64, keys: ui.Modifiers? = nil, button: uint8 = 0, kind: ui.PointerKind = ui.PointerKind.Mouse)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L140)
  Adds a pointer release to the batch being scripted: by default button 0 of a mouse, no key held. Since 0.3.1.
- **ModelHost.Host** · [`export const pointer_move = func(listener: uint64, target: ui.Component, handler: func(ui.PointerEvent) -> void, x: float64, y: float64, keys: ui.Modifiers? = nil, button: uint8 = 0, kind: ui.PointerKind = ui.PointerKind.Mouse)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L153)
  Adds a pointer move to the batch being scripted: by default button 0 of a mouse, no key held (a browser gives a move button 255, no button changed). A root coalesces moves per listener, keeping the later, and a listener is one element's registration for one event, so a test gives each scripted listener its own number.
- **ModelHost.Host** · [`export const input = func(listener: uint64, target: ui.Component, handler: func(ui.InputEvent) -> void, value: string, checked: bool = false, composing: bool = false)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L164)
  Adds an input event with `value` to the batch being scripted: by default not `checked` and not `composing` (text an input method is still composing).
- **ModelHost.Host** · [`export const change = func(listener: uint64, target: ui.Component, handler: func(ui.ChangeEvent) -> void, value: string, checked: bool)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L173)
  Adds a change event with `value` and `checked` to the batch being scripted.
- **ModelHost.Host** · [`export const submit = func(listener: uint64, target: ui.Component, handler: func(ui.SubmitEvent) -> void, submitter: string = "")`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L183)
  Adds a submit event to the batch being scripted, by the element whose `id` is `submitter` (by default none), as a browser gives it.
- **ModelHost.Host** · [`export const key = func(listener: uint64, target: ui.Component, handler: func(ui.KeyEvent) -> void, key: string, code: string, keys: ui.Modifiers? = nil, repeat: bool = false)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L195)
  Adds a key event with the key's value `key` and physical `code` (as the browser names them, such as "a" and "KeyA") to the batch being scripted; by default no modifier key is held and it is not a repeat. Since 0.3.1.
- **ModelHost.Host** · [`export const scroll = func(listener: uint64, target: ui.Component, handler: func(ui.ScrollEvent) -> void, top: float64, left: float64)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L207)
  Adds a scroll to the offsets `top` and `left` to the batch being scripted. A root coalesces scrolls per listener, keeping the later, and a listener is one element's registration for one event, so a test gives each scripted listener its own number. Since 0.3.1.
- **ModelHost.Host** · [`export const focus_in = func(listener: uint64, target: ui.Component, handler: func(ui.FocusEvent) -> void)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L218)
  Adds a focus event, an element gaining focus, to the batch being scripted. (`focus` is the `ui.FocusHost` request that moves the focus.) Since 0.3.1.
- **ModelHost.Host** · [`export const blur = func(listener: uint64, target: ui.Component, handler: func(ui.FocusEvent) -> void)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L226)
  Adds a blur event to the batch being scripted.
- **ModelHost.Host** · [`export const toggle = func(listener: uint64, target: ui.Component, handler: func(ui.ToggleEvent) -> void, open: bool)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L236)
  Adds a toggle event, a `details` or `dialog` element opening (`open`) or closing, to the batch being scripted. Since 0.3.1.
- **ModelHost.Host** · [`export const close_dialog = func(listener: uint64, target: ui.Component, handler: func(ui.CloseEvent) -> void, return_value: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L246)
  Adds a close event of a `dialog` with its `return_value` to the batch being scripted. Since 0.3.1.
- **ModelHost.Host** · [`export const input_on_resynchronize = func(listener: uint64, target: ui.Component, handler: func(ui.InputEvent) -> void, value: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L255)
  Adds an input event that the host posts when a root resynchronizes after an overflow.
- **ModelHost.Host** · [`export const end_batch = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L264)
  Ends the batch being scripted; the next `wait` of a root posts it.
- **ModelHost.Host** · [`export const await_completion = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L271)
  Ends the batch being scripted, if it has steps, and adds a barrier: a root running commands waits there until one completes, before it takes the next batch.
- **ModelHost.Host** · [`export const start_at = func(path: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L281)
  Starts the history at `path`, as a page loaded at that address (a deep link).
- **ModelHost.Host** · [`export const use_history_routing = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L290)
  Makes links use history routing (`/parts/7`) instead of hash routing (`#/parts/7`).
- **ModelHost.Host** · [`export const back = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L295)
  Adds a press of the browser's back button to the batch being scripted.
- **ModelHost.Host** · [`export const forward = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L300)
  Adds a press of the browser's forward button to the batch being scripted.
- **ModelHost.Host** · [`export const navigate_externally = func(path: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L305)
  Adds a navigation the program did not make, such as an edited address, to the batch being scripted.
- **ModelHost.Host** · [`export const history_text = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L310)
  The history entries, oldest first, with the current one in brackets.
- **ModelHost.Host** · [`export const location = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L368)
- **ModelHost.Host** · [`export const push_location = func(path: string) -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L373)
- **ModelHost.Host** · [`export const replace_location = func(path: string) -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L380)
- **ModelHost.Host** · [`export const link = func(path: string) -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L387)
- **ModelHost.Host** · [`export const focus = func(root: uint64, element_id: string) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L391)
- **ModelHost.Host** · [`export const wait_with = func(root: ui.Root, completions: channels.Receiver<uint64>) -> ui.Wake`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L397)
- **ModelHost.Host** · [`export const stop_logging = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L414)
  Stops recording the lines of opens, commits that the host neither refuses nor reconciles, and closes, which a long measurement such as budget B-W9 does not read: building each line copies text byte by byte and dominated the cost of a turn. Other requests are still recorded.
- **ModelHost.Host** · [`export const clear_log = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L419)
  Forgets the recorded lines.
- **ModelHost.Host** · [`export const fail_next_commit = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L426)
  Makes the next commit fail as a host failure while applying.
- **ModelHost.Host** · [`export const refuse_next_commit = func(kind: ui.DiagnosticKind)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L431)
  Makes the next commit be refused with a diagnostic of `kind`.
- **ModelHost.Host** · [`export const open = func(target: string) -> result.Result<uint64>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L436)
- **ModelHost.Host** · [`export const commit = func(root: uint64, batch: ui.Commit) -> result.Result<ui.RenderOutcome>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L476)
- **ModelHost.Host** · [`export const dispatch_click = func(root: ui.Root, handler: uint64, event: ui.ClickEvent) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L506)
  Delivers `event` to the listener `handler` of the reconciled tree of `root`, through the root's queue, as the browser host does. False when no mounted listener has that handler.
- **ModelHost.Host** · [`export const dispatch_input = func(root: ui.Root, handler: uint64, value: string, checked: bool = false, composing: bool = false) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L518)
  Queues the input event of an edited control on a reconciled root.
- **ModelHost.Host** · [`export const dispatch_change = func(root: ui.Root, handler: uint64, value: string, checked: bool) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L531)
  Queues the change event of a reconciled control.
- **ModelHost.Host** · [`export const stats = func(root: uint64) -> ui.HostStats`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L542)
- **ModelHost.Host** · [`export const wait = func(root: ui.Root) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L552)
- **ModelHost.Host** · [`export const resynchronize = func(root: ui.Root)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L562)
- **ModelHost.Host** · [`export const reset = func(root: uint64)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L569)
- **ModelHost.Host** · [`export const close = func(root: uint64)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L576)
- **ModelHost.Host** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui/model-host.nra#L599)
  `ModelHost(` the number of roots opened `)`.
<!-- END SOURCE API -->

## Detailed contracts

- An in-memory `ui.Host` for tests. Each `wait` posts the next scripted batch of events; a root's `run` returns when the script is exhausted.
- Every host request is a line of `log`. `fail_next_commit` and `refuse_next_commit` make the next commit a host failure or a refusal.
- It does not interpret views or reconcile them against a document.
