# `Std.Desktop`

[Standard library index](Stdlib) · [Shared contracts and implementation decisions](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Desktop`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Desktop`](#exported-declarations)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Implementation decisions and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Desktop** · [`export const MaxWindows: int = 8`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L46)
  The most windows open at once (D-1). `open_window` answers Busy beyond it. The window host refuses a package that raises D-1 or D-3, because this child keeps the defaults.
- **Desktop** · [`export const Registry = class`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L64)
  The operation identifiers a desktop target's bridge serves, as `registry.json` lists them. An identifier has 1 to 128 bytes of lowercase ASCII letters, digits, `.`, `_` and `-`. The canonical text is `{"operations":[...],"schema":1}` with the identifiers in ascending byte order and no spaces; the host and the child compare the SHA-256 of exactly that text.
- **Desktop.Registry** · [`export last operations: string[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L66)
  The identifiers in ascending byte order.
- **Desktop.Registry** · [`export const init = func(ids: string[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L70)
  A registry of `ids`, which must be valid, distinct, and in ascending byte order. Traps with "invalid argument: registry operation" otherwise.
- **Desktop.Registry** · [`export const contains = func(id: string) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L83)
  Whether `id` is listed.
- **Desktop.Registry** · [`export const json = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L93)
  The canonical text of `registry.json`.
- **Desktop.Registry** · [`export const digest = func -> uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L105)
  The 32-byte SHA-256 of the canonical text.
- **Desktop.Registry** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L107)
- **Desktop.Registry** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L109)
- **Desktop.Registry** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L116)
- **Desktop** · [`export synchronized const Host = class`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L159)
  The services of the window host, usable from any task. Each request waits for its answer while the reader task runs; a request of a cancelled task answers Cancelled. Requests made through one `Host` take turns; `Context.host()` and `Call.host()` give every call its own.
- **Desktop.Host** · [`export const init = func(frames: Writer, requests: atomics.AtomicInt64, registrations: channels.Sender<Waiter>, status: atomics.AtomicInt64, windows: atomics.AtomicInt64)`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L172)
  Built by `run_application` and `Context`; shares the connection's handles.
- **Desktop.Host** · [`export const fork = func -> Host`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L182)
  Another Host on the same connection, for another task.
- **Desktop.Host** · [`export const window = func(handle: uint32) -> Window`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L185)
  The window with `handle`, open or not; a request for a closed one answers InvalidInput.
- **Desktop.Host** · [`export const open_window = func(title: string, width: int, height: int) -> Result<Window>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L189)
  Opens a window of `width` by `height` pixels that shows the bundle's start route. Busy when D-1 windows are open.
- **Desktop.Host** · [`export const open_window_at = func(title: string, width: int, height: int, min_width: int, min_height: int, route: string) -> Result<Window>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L194)
  Opens a window with a minimum size and the bundle route it starts on. Sizes are 0 to 65,535; a route starts with `/`. Busy when D-1 windows are open.
- **Desktop.Host** · [`export const data_directory = func -> Result<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L229)
  The application's own data directory (`$XDG_DATA_HOME/<id>` on Linux, `%LOCALAPPDATA%/<id>` on Windows).
- **Desktop.Host** · [`export const notify = func(title: string, body: string) -> Result<NotifyOutcome>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L239)
  Shows a system notification: Shown, Denied (notifications turned off), or Unsupported (no notification service).
- **Desktop.Host** · [`export const clipboard_write = func(text: string) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L267)
  Replaces the clipboard's text. CapabilityDenied unless the package grants `desktop.clipboard_write`.
- **Desktop.Host** · [`export const clipboard_read = func -> Result<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L277)
  The clipboard's text. CapabilityDenied unless the package grants `desktop.clipboard_read`.
- **Desktop.Host** · [`export const set_menu = func(items: MenuItem[list]) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L289)
  Replaces the application menu with `items`; an empty list removes it. Activating a `Native` item is a `MenuActivated` event for the child; a `Window` item goes to the focused window's page. InvalidInput for a menu the host refuses: an item identifier used twice, more than four levels, or more than 512 entries.
- **Desktop.Host** · [`export const open_file_dialog = func(window: Window, filters: FileFilter[list]) -> Result<DialogOutcome<GrantedFile>>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L300)
  Asks the user for a file to read, over `window`: Chosen with a read grant, or Cancelled. The child learns the file's name, never its directory.
- **Desktop.Host** · [`export const save_file_dialog = func(window: Window, suggested_name: string, filters: FileFilter[list]) -> Result<DialogOutcome<GrantedFile>>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L305)
  Asks the user where to save, over `window`, suggesting the file name `suggested_name`: Chosen with a write grant, or Cancelled. Choosing an existing file asks the system's own confirmation first.
- **Desktop.Host** · [`export const quit = func(status: int) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L350)
  Ends the application with `status` (0 to 255). The host closes every window and the channel, so the calls in flight are cancelled and the process ends with `status`. Returns once the channel has ended; code after it in a bridge operation may not run.
- **Desktop.Host** · [`export const exit_status = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L422)
  The status given to `quit`, or 0.
- **Desktop.Host** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L427)
- **Desktop** · [`export synchronized const Window = class`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L433)
  A window of this application, identified by the host's handle. Usable from any task. Made by `open_window`, `open_window_at` and `window` of `Context` and of `Host`, and by `Call.window`; its constructor is internal.
- **Desktop.Window** · [`export last handle: uint32 { get }`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L435)
  The host's handle; never reused while the application runs.
- **Desktop.Window** · [`export const close = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L449)
  Closes the window. Its renderer and state end; a call in flight from it is cancelled.
- **Desktop.Window** · [`export const focus = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L452)
  Gives the window the input focus.
- **Desktop.Window** · [`export const set_title = func(title: string) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L455)
  Replaces the window's title.
- **Desktop.Window** · [`export const host = func -> Host`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L459)
  The services this window uses.
- **Desktop.Window** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L461)
- **Desktop.Window** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L463)
- **Desktop.Window** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L470)
- **Desktop** · [`export const Event = enum ( Closed(Window), Focused(Window), Blurred(Window), Resized(Window, int, int), MenuActivated(string, Window) )`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L474)
  A window event in the order the host observed it.
- **Desktop** · [`export const NotifyOutcome = enum (Shown, Denied, Unsupported)`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L483)
  What became of a notification.
- **Desktop** · [`export const DialogOutcome = enum<T> (Chosen(T), Cancelled)`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L486)
  What the user did with a dialog: chose something, or cancelled it.
- **Desktop** · [`export const MenuTarget = enum (Native, Window)`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L490)
  Where activating a menu item goes: a `MenuActivated` event for the child, or the focused window's page through `next_host_event()`.
- **Desktop** · [`export const FileFilter = class`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L494)
  A group of file types a dialog offers, such as "Images" with `png` and `jpg`. An extension is 1 to 16 ASCII letters and digits, or `*` for every file.
- **Desktop.FileFilter** · [`export last label: string`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L496)
  The text the dialog shows for the group.
- **Desktop.FileFilter** · [`export last extensions: string[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L498)
  The extensions, without the dot.
- **Desktop.FileFilter** · [`export const init = func(name: string, types: string[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L501)
  The group `name` of the files with `types`.
- **Desktop.FileFilter** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L507)
  Filters are equal when the label and the extensions, in order, are.
- **Desktop.FileFilter** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L521)
  Combines the label and the extensions into a hash that agrees with equals.
- **Desktop.FileFilter** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L529)
- **Desktop** · [`export const MenuItem = class`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L535)
  One entry of an application menu: an item, a separator, or a submenu. Immutable; the `with_` functions answer a changed copy. Roles (`copy`, `paste`, `cut`, `undo`, `redo`, `select_all`, `quit`, `about`) are performed by the system, and their items never reach the child or the page.
- **Desktop.MenuItem** · [`export last kind: string`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L537)
  "item", "separator" or "submenu".
- **Desktop.MenuItem** · [`export last id: string`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L539)
  The item's identifier, unique in the menu: 1 to 128 of `a`-`z`, `0`-`9`, `.`, `_`, `-`.
- **Desktop.MenuItem** · [`export last label: string`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L541)
  The text shown.
- **Desktop.MenuItem** · [`export last accelerator: string`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L543)
  The keyboard shortcut, such as "CmdOrCtrl+S", or "".
- **Desktop.MenuItem** · [`export last role: string`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L545)
  The system role, or "".
- **Desktop.MenuItem** · [`export last enabled: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L547)
  Whether the item can be activated.
- **Desktop.MenuItem** · [`export last target: MenuTarget`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L549)
  Where activation goes.
- **Desktop.MenuItem** · [`export last items: MenuItem[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L551)
  A submenu's entries.
- **Desktop.MenuItem** · [`export const init = func(entry_kind: string, entry_id: string, text: string, shortcut: string, system_role: string, active: bool, destination: MenuTarget, entries: MenuItem[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L554)
  Use `action`, `role_item`, `separator` or `submenu`.
- **Desktop.MenuItem** · [`export const with_accelerator = func(shortcut: string) -> MenuItem`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L567)
  The same entry with the keyboard shortcut `shortcut`.
- **Desktop.MenuItem** · [`export const with_enabled = func(active: bool) -> MenuItem`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L571)
  The same entry, enabled or not.
- **Desktop.MenuItem** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L575)
  Entries are equal when every component, and every submenu entry in order, is.
- **Desktop.MenuItem** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L591)
  Combines every component and submenu entry into a hash that agrees with equals.
- **Desktop.MenuItem** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L605)
- **Desktop** · [`export let action = func(id: string, label: string, target: MenuTarget) -> MenuItem`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L609)
  An item whose activation goes to `target`.
- **Desktop** · [`export let role_item = func(id: string, label: string, role: string) -> MenuItem`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L618)
  An item the system performs: `copy`, `paste`, `cut`, `undo`, `redo`, `select_all`, `quit` or `about`. Traps with "invalid argument: menu role" for any other.
- **Desktop** · [`export let separator = func -> MenuItem`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L630)
  A separator line.
- **Desktop** · [`export let submenu = func(label: string, items: MenuItem[list]) -> MenuItem`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L634)
  A submenu labelled `label` holding `items`.
- **Desktop** · [`export synchronized const GrantedFile = class implements closeable.Closeable`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L643)
  The capability to read or to write the one file the user chose in a dialog. It names the file and never its directory. The window host performs the reads and writes; the child needs no `fs` capability. A read grant only reads and a write grant only writes (PermissionDenied otherwise); the file is replaced at the first write. `close` revokes the grant, after which every use is InvalidInput and another `close` does nothing. Made by `open_file_dialog` and `save_file_dialog` of `Context` and of `Host`; its constructor is internal.
- **Desktop.GrantedFile** · [`export last name: string { get }`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L650)
  The chosen file's name, without its directory.
- **Desktop.GrantedFile** · [`export last writable: bool { get }`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L654)
  Whether this is a write grant.
- **Desktop.GrantedFile** · [`export const read = func(max: int) -> Result<uint8[list]>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L672)
  Up to `max` bytes (1 or more), fewer when they are all there is; empty at the end of the file.
- **Desktop.GrantedFile** · [`export const write = func(data: uint8[list]) -> Result<int64>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L686)
  Writes every byte of `data` after the bytes written before; answers the count.
- **Desktop.GrantedFile** · [`export const close = func -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L710)
  Revokes the grant. Closing again does nothing and answers Ok.
- **Desktop.GrantedFile** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L723)
- **Desktop** · [`export synchronized const Call = class`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L728)
  One bridge call from a window. It carries nothing of the page: no URL, no script, no path. A call is handed to the task that runs its operation.
- **Desktop.Call** · [`export last id: uint32 { get }`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L730)
  The host's request identifier.
- **Desktop.Call** · [`export last operation: string { get }`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L734)
  The registry operation identifier.
- **Desktop.Call** · [`export last deadline_nanos: int64 { get }`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L738)
  Nanoseconds the caller still waited when the host forwarded the call (at most D-4).
- **Desktop.Call** · [`export const init = func(call_id: uint32, from: Window, operation_id: string, body: uint8[list], nanos: int64)`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L749)
  A call of `operation_id` from `from` carrying `body`. Built by `Context.run` from a Call frame.
- **Desktop.Call** · [`export const request = func -> uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L759)
  The request: the JSON bytes of the contract operation.
- **Desktop.Call** · [`export const text = func -> Optional<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L762)
  The request as text, when it is UTF-8.
- **Desktop.Call** · [`export const window = func -> Window`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L770)
  The window whose main frame made the call.
- **Desktop.Call** · [`export const host = func -> Host`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L774)
  The window host's services for this call. Requests through it answer Cancelled once the call is cancelled.
- **Desktop.Call** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L776)
- **Desktop** · [`export const Dispatcher = class`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L799)
  Maps each operation of a registry to its implementation. An operation without one answers the caller with error 13 (Unsupported). Each implementation runs as its own task: it must be task-safe and capture only transferable values (docs/lang/Concurrency.md section 5).
- **Desktop.Dispatcher** · [`export last registry: Registry`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L801)
  The operations this dispatcher serves.
- **Desktop.Dispatcher** · [`export const init = func(served: Registry)`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L808)
  A dispatcher for `served`, with no implementation yet.
- **Desktop.Dispatcher** · [`export const add = func(operation: string, handler: func(Call) -> Result<uint8[list]>) -> Dispatcher`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L814)
  Adds the implementation of `operation`, which must be in the registry and not yet added. Traps with "invalid argument: dispatcher operation" otherwise.
- **Desktop.Dispatcher** · [`export const on_event = func(handler: func(Event) -> void) -> Dispatcher`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L825)
  Has `Context.run` call `handler` with every window event, in the order the host observed them, after its own handling (a Closed window is no longer open). The handler runs on the task that called `run`, between calls, so it may use the context. Replaces an earlier handler.
- **Desktop.Dispatcher** · [`export const dispatch = func(call: Call) -> (uint32, uint8[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L848)
  Runs `call` on the calling task: the status and reply bytes, 0 and the reply, or an error code and the UTF-8 message. `Context.run` runs each call as a task instead.
- **Desktop.Dispatcher** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L866)
- **Desktop** · [`export const Context = class`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L888)
  The connection of the native child to its window host, used by the task that runs `start`. Tagged `.NotThreadSafe`.
- **Desktop.Context** · [`export last registry: Registry`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L890)
  The registry sent in Hello.
- **Desktop.Context** · [`export const init = func(served: Registry)`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L917)
  Use `run_application`.
- **Desktop.Context** · [`export const host = func -> Host`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L933)
  The services of the window host for this task. Pass `context.host().fork()` to another task.
- **Desktop.Context** · [`export const window = func(handle: uint32) -> Window`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L936)
  The window with `handle`, open or not.
- **Desktop.Context** · [`export const open_window = func(title: string, width: int, height: int) -> Result<Window>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L940)
  Opens a window of `width` by `height` pixels that shows the bundle's start route. Busy when D-1 windows are open.
- **Desktop.Context** · [`export const open_window_at = func(title: string, width: int, height: int, min_width: int, min_height: int, route: string) -> Result<Window>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L945)
  Opens a window with a minimum size and the bundle route it starts on. Sizes are 0 to 65,535; a route starts with `/`. Busy when D-1 windows are open.
- **Desktop.Context** · [`export const open_windows = func -> Window[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L961)
  The windows this context opened that it has not seen close, in the order they opened. Windows a bridge operation opened through its own `Host` are not listed.
- **Desktop.Context** · [`export const data_directory = func -> Result<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L965)
  The application's own data directory (`$XDG_DATA_HOME/<id>` on Linux, `%LOCALAPPDATA%/<id>` on Windows).
- **Desktop.Context** · [`export const notify = func(title: string, body: string) -> Result<NotifyOutcome>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L969)
  Shows a system notification: Shown, Denied (notifications turned off), or Unsupported (no notification service).
- **Desktop.Context** · [`export const clipboard_write = func(text: string) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L973)
  Replaces the clipboard's text. CapabilityDenied unless the package grants `desktop.clipboard_write`.
- **Desktop.Context** · [`export const clipboard_read = func -> Result<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L976)
  The clipboard's text. CapabilityDenied unless the package grants `desktop.clipboard_read`.
- **Desktop.Context** · [`export const set_menu = func(items: MenuItem[list]) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L979)
  Replaces the application menu (see `Host.set_menu`).
- **Desktop.Context** · [`export const open_file_dialog = func(window: Window, filters: FileFilter[list]) -> Result<DialogOutcome<GrantedFile>>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L982)
  Asks the user for a file to read (see `Host.open_file_dialog`).
- **Desktop.Context** · [`export const save_file_dialog = func(window: Window, suggested_name: string, filters: FileFilter[list]) -> Result<DialogOutcome<GrantedFile>>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L986)
  Asks the user where to save (see `Host.save_file_dialog`).
- **Desktop.Context** · [`export const next_event = func -> Result<Event>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L991)
  The next window event, waiting for one. Bridge calls that arrive first wait for `run`. UnexpectedEnd once the host has closed the channel.
- **Desktop.Context** · [`export const run = func(dispatcher: Dispatcher) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L1018)
  Answers bridge calls with `dispatcher` and consumes events until the host ends the channel: after the last window closes, after `quit`, or when the host itself ends. Each call runs as its own task. A Closed event forgets its window; then every event goes to the dispatcher's `on_event` handler on this task. When the channel ends, every call that has not reported finishing (a cancelled call included) is abandoned and the process ends at once with the application's status; when none is left, `run` returns. A dispatcher for another registry is InvalidInput.
- **Desktop.Context** · [`export const quit = func(status: int) -> Result<Unit>`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L1082)
  Ends the application with `status` (0 to 255). The host closes every window and the channel; `quit` returns when the channel has ended, `run` then returns, and the process ends with `status`. Calls and events still in flight are dropped.
- **Desktop.Context** · [`export const exit_status = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L1085)
  The process status the application ends with: the status given to `quit`, or 0.
- **Desktop.Context** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L1214)
- **Desktop** · [`export let run_application = func(registry: Registry, start: func(Context) -> Result<Unit>) -> program.ExitCode`](https://github.com/libneura/neura/blob/main/stdlib/std/desktop.nra#L1221)
  Connects to the window host, runs `start`, and ends the process with the application's status: the status given to `quit`, 0 when `start` returns Ok, and 1 when it returns an error or the handshake fails. The error goes to standard error. It returns only if ending the process fails.
<!-- END SOURCE API -->

## Detailed contracts

The following section is the module's part of the standard-library design. The source and current [language status](Status) identify shipped behavior.

### 11.5 `Std.Desktop`

*Since 0.3.0; Linux x86-64 qualified under Xvfb.* The native child of a desktop application ([Desktop applications](Apps-Desktop), [Desktop design](https://github.com/libneura/neura/blob/main/docs/design/Desktop030.md)). The child speaks to its window host over standard input and output with the framed protocol of the design, so a desktop child writes its log to standard error and never to standard output. It needs no capability group: the window host performs windows, notifications and the clipboard, and `neura build --native --deny-all --max-steps 18446744073709551615` is the intended build of a child. The child lives as long as the application, so its policy must not keep the default step limit of `neura run` (100,000,000 steps over the whole run), which a long-lived application reaches.

- **`Registry(operations: string[list])`** lists the bridge operations, each 1 to 128 bytes of `a`–`z`, `0`–`9`, `.`, `_` and `-`, distinct and in ascending byte order (otherwise it traps with `invalid argument: registry operation ...`). `json()` is the canonical text of `registry.json`, `{"operations":[...],"schema":1}`, and `digest()` its SHA-256. The child sends this digest in its Hello; a host whose `registry.json` hashes differently ends the application before any operation runs.
- **`Dispatcher(registry)`** with `add(operation, handler: func(Call) -> Result<uint8[list]>)` maps operations to implementations; adding an operation outside the registry, or twice, traps. `on_event(handler: func(Event) -> void)` has `run` pass it every window event, in order, on the task that called `run`. `dispatch(call)` runs one call on the calling task, for tests.
- **Calls run as tasks.** `run` spawns each call as its own task ([Concurrency](Concurrency)), so a slow operation holds up no other and replies come back in the order operations finish. An implementation is therefore a spawned call: task-safe, with only transferable captures. It reaches the window host through `call.host()` and `call.window()`; capturing the `Context` is `E0602` at the program's call of `run`. A call whose caller stopped waiting (past D-4, its window closed, or its page ended) is cancelled: a parked timer, channel or host request answers `Cancelled`, and a computing operation sees `Std.Concurrent.Cancellation.requested()`. Nothing interrupts an operation that never parks and never asks. A desktop child cannot use `Std.DynamicForeign` or `import c(...)`, which tasks exclude.
- **`Call`** (a monitor): `id`, `operation`, `deadline_nanos`, `request()` (the JSON bytes of the contract operation), `text()` (`Some` when they are UTF-8), `window()` and `host()`, and nothing of the page.
- **`Host`** (a monitor, usable from any task): `open_window(title, width, height)` and `open_window_at(title, width, height, min_width, min_height, route)` answer `Result<Window>` (Busy past the 8 windows of D-1; the child keeps the default D-1 and D-3, and the window host refuses a package that raises them); `window(handle)`; `quit(status)`; `data_directory()`; `notify(title, body) -> Result<NotifyOutcome>` (`Shown`, `Denied`, `Unsupported`); `clipboard_write(text)` and `clipboard_read()`, which answer `CapabilityDenied` unless the package grants `desktop.clipboard_write` or `desktop.clipboard_read`; `fork()` gives another task its own `Host`. A request whose channel has ended answers `UnexpectedEnd`.
- **Menus**: `Host.set_menu(items: MenuItem[list])` replaces the application menu (an empty list removes it). `action(id, label, target)` with `MenuTarget.Native` (a `MenuActivated` event) or `MenuTarget.Window` (the focused page's `next_host_event()`), `role_item(id, label, role)` for `copy`, `paste`, `cut`, `undo`, `redo`, `select_all`, `quit` and `about`, which the system performs, `separator()` and `submenu(label, items)`; `with_accelerator(shortcut)` and `with_enabled(flag)` answer changed copies. A menu the host refuses (an identifier twice, more than four levels or 512 entries) is `InvalidInput`.
- **Dialogs and granted files**: `Host.open_file_dialog(window, filters)` and `save_file_dialog(window, suggested_name, filters)` answer `Result<DialogOutcome<GrantedFile>>`, `Chosen(file)` or `Cancelled`, with `FileFilter(label, extensions)`. A `GrantedFile` (a monitor implementing `Closeable`) has `name` (never the directory), `writable`, `read(max)` (empty at the end), `write(data) -> Result<int64>` and `close()`. A read grant only reads and a write grant only writes (`PermissionDenied`); the file is replaced at the first write; after `close` every use is `InvalidInput` and another `close` does nothing.
- **`run_application(registry, start: func(Context) -> Result<Unit>) -> ExitCode`** connects, calls `start`, and ends the process with 0, the status given to `quit`, or 1 when the handshake or `start` fails.
- **`Context`** (the task that runs `start`): the `Host` services above, menus and dialogs included, delegated to its own `host()`; `open_windows()` (the windows it opened and has not seen close); `next_event() -> Result<Event>` with `Event` = `Closed(Window)`, `Focused(Window)`, `Blurred(Window)`, `Resized(Window, int, int)`, `MenuActivated(string, Window)`; `run(dispatcher)` serves calls and passes events to the dispatcher's `on_event` handler until the host ends the channel, then, if a call has not reported finishing (a cancelled one included), ends the process at once, abandoning it; otherwise it returns.
- **`Window`** (a monitor, usable from any task): `handle`, `close()`, `focus()`, `set_title(title)`, `host()`; windows are equal by handle.
- A handler's `Err` reaches the page as status 100 with the error's message; an operation without an implementation as status 13; a reply larger than D-3 as status 16 with no body. A trap in the child ends the application.

The design's named-argument form `open_window(title:, width:, ...)` waits for named arguments; the entry form `start: func(desktop.Context)` called by a desktop target waits for project targets ([Projects](https://github.com/libneura/neura/blob/main/docs/design/Projects030.md)). Until then a program's `main` returns `run_application(registry, start)`.
