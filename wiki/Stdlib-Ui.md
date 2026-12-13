# `Std.Ui`

[Standard library index](Stdlib) · [HTML factories](HtmlFactories) · [Language status](Status)

Import this module as `Std.Ui`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra) defines views, components, state, event types and endpoint hooks.

## Detailed contracts

An HTML factory returns a task-local `View` carrying its descriptor and evaluated values. See [HTML factories](HtmlFactories) for template syntax, binding types, and evaluation order.

Pass an endpoint to `use_query` to read a result, `use_action` to submit a change or `use_live` to follow a stream. The component's command loop owns [prepared requests](Stdlib-Net-EndpointTasks) and [live reads](Stdlib-Net-EndpointStreams). See [endpoint hooks](https://github.com/libneura/neura/blob/main/docs/lang/FullStack.md#endpoint-hooks) for argument binding and cancellation.

`url(text)` checks a relative reference or an allowed `http`, `https`, `mailto`, or `tel` scheme. ASCII control characters, spaces, and backslashes cause a trap. `length` takes a finite number and one of `px`, `em`, `rem`, `ch`, `vw`, `vh`, `cm`, `mm`, `in`, `pt`, or `pc`. `color` takes a 24-bit RGB value. `number` and `percent` take finite numbers.

## Exported declarations

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Ui** · [`export const View = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L16)
  One rendered fragment and its evaluated slot values. Tagged `.NotThreadSafe`.
- **Ui.View** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L42)
  "View": the template's fragment number is internal to the library.
- **Ui** · [`export const Url = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L47)
  A URL checked for use in a template attribute. Tagged `.Immutable`.
- **Ui.Url** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L57)
  Equal when every component is equal.
- **Ui.Url** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L65)
  Combines every component into a hash that agrees with equals.
- **Ui.Url** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L71)
  Formats the component values.
- **Ui** · [`export const CssValue = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L79)
  A numeric CSS custom property value and its unit. Tagged `.Immutable`.
- **Ui.CssValue** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L92)
  Equal when every component is equal.
- **Ui.CssValue** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L101)
  Combines every component into a hash that agrees with equals.
- **Ui.CssValue** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L108)
  Formats the component values.
- **Ui** · [`export const Stylesheet = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L121)
  A stylesheet that the build wrote beside the image, named by the SHA-256 of its text. The text is not in the image. The bundle links the file from `index.html`; holding the value keeps nothing alive and registers nothing at run time. Tagged `.Immutable`. Since 0.3.0.
- **Ui.Stylesheet** · [`export last digest: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L123)
  The lowercase hexadecimal SHA-256 of the written file.
- **Ui.Stylesheet** · [`export const path = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L131)
  The bundle path of the file, `styles/<digest>.css`.
- **Ui.Stylesheet** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L133)
- **Ui.Stylesheet** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L135)
- **Ui.Stylesheet** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L142)
- **Ui** · [`export const StyleModule = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L150)
  A CSS module the build wrote beside the image, with its class and keyframes names scoped. Use the constant's `class_name("name")` and `keyframes_name("name")`, which the compiler replaces with the scoped names; their argument is a string literal naming a declared export. Tagged `.Immutable`. Since 0.3.0.
- **Ui.StyleModule** · [`export last digest: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L152)
  The lowercase hexadecimal SHA-256 of the written file.
- **Ui.StyleModule** · [`export const path = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L160)
  The bundle path of the file, `styles/<digest>.css`.
- **Ui.StyleModule** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L162)
- **Ui.StyleModule** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L164)
- **Ui.StyleModule** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L171)
- **Ui** · [`export const DiagnosticKind = enum (  ViewReused,  DuplicateKey,  LimitExceeded )`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L176)
  Why a commit was refused before anything changed. Since 0.3.0.
- **Ui** · [`export const Diagnostic = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L188)
  A refused commit: what, which slot, and for a keyed item its position and key. Tagged `.Immutable`. Since 0.3.0.
- **Ui.Diagnostic** · [`export last kind: DiagnosticKind`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L189)
- **Ui.Diagnostic** · [`export last message: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L190)
- **Ui.Diagnostic** · [`export last slot: uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L192)
  The slot of the template whose value was refused.
- **Ui.Diagnostic** · [`export last index: int64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L194)
  The item's position in its `@for`, or -1.
- **Ui.Diagnostic** · [`export last key: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L196)
  The item's key as text, or empty.
- **Ui.Diagnostic** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L208)
  The message, which names the refused rule.
- **Ui.Diagnostic** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L211)
  Another diagnostic with equal fields.
- **Ui.Diagnostic** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L220)
  Combines the hashes of the fields.
- **Ui** · [`export const RenderOutcome = enum (  Committed,  Invalid(Diagnostic) )`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L226)
  The outcome of a commit that did not fail in the host. Since 0.3.0.
- **Ui** · [`export let url = func(text: string) -> Url`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L234)
  Returns a URL after checking that it is a reference or uses an allowed scheme.
- **Ui** · [`export let length = func(value: float64, unit: string) -> CssValue`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L265)
  A CSS length with a supported unit.
- **Ui** · [`export let color = func(rgb: uint32) -> CssValue`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L274)
  A CSS color from a 24-bit RGB value.
- **Ui** · [`export let number = func(value: float64) -> CssValue`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L282)
  A unitless CSS number.
- **Ui** · [`export let percent = func(value: float64) -> CssValue`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L285)
  A CSS percentage.
- **Ui** · [`export const PointerKind = enum (Mouse, Pen, Touch, Other)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L288)
  The device that supplied a pointer event.
- **Ui** · [`export const Modifiers = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L291)
  Tagged `.Immutable`.
- **Ui.Modifiers** · [`export last alt: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L292)
- **Ui.Modifiers** · [`export last ctrl: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L293)
- **Ui.Modifiers** · [`export last meta: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L294)
- **Ui.Modifiers** · [`export last shift: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L295)
- **Ui.Modifiers** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L306)
  Equal when every component is equal.
- **Ui.Modifiers** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L317)
  Combines every component into a hash that agrees with equals.
- **Ui.Modifiers** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L326)
  Formats the component values.
- **Ui** · [`export const ClickEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L339)
  Tagged `.Immutable`.
- **Ui.ClickEvent** · [`export last button: uint8`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L340)
- **Ui.ClickEvent** · [`export last x: float64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L341)
- **Ui.ClickEvent** · [`export last y: float64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L342)
- **Ui.ClickEvent** · [`export last modifiers: Modifiers`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L343)
- **Ui.ClickEvent** · [`export last detail: int32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L344)
- **Ui.ClickEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L356)
  Equal when every component is equal.
- **Ui.ClickEvent** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L368)
  Combines every component into a hash that agrees with equals.
- **Ui.ClickEvent** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L378)
  Formats the component values.
- **Ui** · [`export const InputEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L393)
  Tagged `.Immutable`.
- **Ui.InputEvent** · [`export last value: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L394)
- **Ui.InputEvent** · [`export last checked: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L395)
- **Ui.InputEvent** · [`export last composing: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L396)
- **Ui.InputEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L406)
  Equal when every component is equal.
- **Ui.InputEvent** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L416)
  Combines every component into a hash that agrees with equals.
- **Ui.InputEvent** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L424)
  Formats the component values.
- **Ui** · [`export const ChangeEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L435)
  Tagged `.Immutable`.
- **Ui.ChangeEvent** · [`export last value: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L436)
- **Ui.ChangeEvent** · [`export last checked: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L437)
- **Ui.ChangeEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L446)
  Equal when every component is equal.
- **Ui.ChangeEvent** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L455)
  Combines every component into a hash that agrees with equals.
- **Ui.ChangeEvent** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L462)
  Formats the component values.
- **Ui** · [`export const SubmitEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L471)
  Tagged `.Immutable`.
- **Ui.SubmitEvent** · [`export last submitter: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L472)
- **Ui.SubmitEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L480)
  Equal when every component is equal.
- **Ui.SubmitEvent** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L488)
  Combines every component into a hash that agrees with equals.
- **Ui.SubmitEvent** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L494)
  Formats the component values.
- **Ui** · [`export const KeyEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L501)
  Tagged `.Immutable`.
- **Ui.KeyEvent** · [`export last key: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L502)
- **Ui.KeyEvent** · [`export last code: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L503)
- **Ui.KeyEvent** · [`export last modifiers: Modifiers`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L504)
- **Ui.KeyEvent** · [`export last repeat: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L505)
- **Ui.KeyEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L516)
  Equal when every component is equal.
- **Ui.KeyEvent** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L527)
  Combines every component into a hash that agrees with equals.
- **Ui.KeyEvent** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L537)
  Formats the component values.
- **Ui** · [`export const FocusEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L550)
  Tagged `.Immutable`.
- **Ui.FocusEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L552)
  Every focus event is equal: it carries no data.
- **Ui.FocusEvent** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L555)
  A constant, as every focus event is equal.
- **Ui.FocusEvent** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L558)
  Names the event.
- **Ui** · [`export const PointerEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L562)
  Tagged `.Immutable`.
- **Ui.PointerEvent** · [`export last x: float64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L563)
- **Ui.PointerEvent** · [`export last y: float64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L564)
- **Ui.PointerEvent** · [`export last button: uint8`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L565)
- **Ui.PointerEvent** · [`export last kind: PointerKind`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L566)
- **Ui.PointerEvent** · [`export last modifiers: Modifiers`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L567)
- **Ui.PointerEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L579)
  Equal when every component is equal.
- **Ui.PointerEvent** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L591)
  Combines every component into a hash that agrees with equals.
- **Ui.PointerEvent** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L601)
  Formats the component values.
- **Ui** · [`export const ScrollEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L616)
  Tagged `.Immutable`.
- **Ui.ScrollEvent** · [`export last top: float64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L617)
- **Ui.ScrollEvent** · [`export last left: float64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L618)
- **Ui.ScrollEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L627)
  Equal when every component is equal.
- **Ui.ScrollEvent** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L636)
  Combines every component into a hash that agrees with equals.
- **Ui.ScrollEvent** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L643)
  Formats the component values.
- **Ui** · [`export const ToggleEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L652)
  Tagged `.Immutable`.
- **Ui.ToggleEvent** · [`export last open: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L653)
- **Ui.ToggleEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L661)
  Equal when every component is equal.
- **Ui.ToggleEvent** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L669)
  Combines every component into a hash that agrees with equals.
- **Ui.ToggleEvent** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L675)
  Formats the component values.
- **Ui** · [`export const CloseEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L682)
  Tagged `.Immutable`.
- **Ui.CloseEvent** · [`export last return_value: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L683)
- **Ui.CloseEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L691)
  Equal when every component is equal.
- **Ui.CloseEvent** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L699)
  Combines every component into a hash that agrees with equals.
- **Ui.CloseEvent** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L705)
  Formats the component values.
- **Ui** · [`export const Subscription = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L715)
  Stops one subscriber of a `State`. `close()` may be called any number of times. Tagged `.NotThreadSafe`.
- **Ui.Subscription** · [`export const close = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L721)
  Stops the notifications. Later calls do nothing.
- **Ui.Subscription** · [`export const is_open = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L730)
  Reports whether the subscriber is still notified.
- **Ui.Subscription** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L733)
  `Subscription(open)` or `Subscription(closed)`.
- **Ui** · [`export const State = class<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L759)
  One value of a deeply immutable type, observed by subscribers in one task. `T` must be deeply immutable (E0580). Each accepted `set` or `update` replaces the value at once and notifies every open subscriber once, in subscription order, with the new value, even when it equals the old one, unless the state was built with an `equal` function that reports the two equal. A `set` made while the state is notifying replaces the value and queues its notification, which runs when the current round ends; more than 100 rounds in one notification traps with `state update loop`. Tagged `.NotThreadSafe`.
- **Ui.State** · [`export const init = func(initial: T)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L771)
  A state holding `initial` that notifies on every accepted update.
- **Ui.State** · [`export const get = func -> T`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L777)
  Returns the current value.
- **Ui.State** · [`export const set = func(next: T)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L780)
  Replaces the value and notifies, unless the `equal` function given to `with_equality` reports the old and new values equal.
- **Ui.State** · [`export const update = func(change: func(T) -> T)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L808)
  Calls `change` once with the current value and sets its result. `change` is not retained.
- **Ui.State** · [`export const subscribe = func(listener: func(T) -> void) -> Subscription`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L813)
  Adds a subscriber until its subscription closes or its owner unmounts.
- **Ui.State** · [`export const subscriber_count = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L865)
  The number of subscribers whose subscription is open.
- **Ui.State** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L896)
  `State(` and the value's text `)`.
- **Ui** · [`export let with_equality = func<T>(initial: T, same: func(T, T) -> bool) -> State<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L900)
  A state holding `initial` whose updates notify only when `same(old, new)` is false. `same` is retained.
- **Ui** · [`export const Observer = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L968)
  A tracked computation. Closing it also closes its nested computations. Tagged `.NotThreadSafe`.
- **Ui.Observer** · [`export const close = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1152)
  Stops observing, including when called more than once.
- **Ui.Observer** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1160)
  Names this computation.
- **Ui** · [`export const Signal = class<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1175)
  A signal keeps State's update queue and subscription order. The dependency channel carries no copy of T, only notifications. Tagged `.NotThreadSafe`.
- **Ui.Signal** · [`export const init = func(initial: T)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1180)
- **Ui.Signal** · [`export const get = func -> T`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1195)
  Returns the value and records the read in the current observation.
- **Ui.Signal** · [`export const set = func(next: T)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1203)
  Replaces the value and notifies subscribers.
- **Ui.Signal** · [`export const update = func(change: func(T) -> T)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1210)
  Sets the result of calling change once.
- **Ui.Signal** · [`export const subscribe = func(listener: func(T) -> void) -> Subscription`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1217)
  Subscribes in notification order until the returned handle is closed.
- **Ui.Signal** · [`export const subscriber_count = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1227)
  Counts external subscribers and active observations.
- **Ui.Signal** · [`export const close = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1231)
  Disconnects subscribers and retains the last value for reads.
- **Ui.Signal** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1240)
  Shows the current value.
- **Ui** · [`export let signal = func<T>(initial: T) -> Signal<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1244)
  A writable, task-local signal initialized to initial.
- **Ui** · [`export let effect = func(body: func() -> void) -> Observer`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1270)
  Runs a computation immediately and again when a signal it read changes.
- **Ui** · [`export const Computed = class<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1274)
  A derived value, read like a signal and writable only by the computation. Tagged `.NotThreadSafe`.
- **Ui.Computed** · [`export const get = func -> T`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1299)
  The current result of the computation.
- **Ui.Computed** · [`export const close = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1307)
  Stops updating the result.
- **Ui.Computed** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1316)
  Names the computed value.
- **Ui** · [`export let computed = func<T>(read: func() -> T) -> Computed<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1320)
  A value recomputed from the signals that read observes.
- **Ui** · [`export const RemoteState = enum<T> (Loading, Ready(T), Failed(error.PortableError))`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1323)
  The latest result of a request. A failure is a transferable copy of the library error.
- **Ui** · [`export const Prepared = class<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1333)
  A typed request. Only the transport runs in another task. Decoding and publication run in the turn of the owner, so even a FrozenList never has to cross a task boundary. Tagged `.NotThreadSafe`.
- **Ui.Prepared** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1347)
- **Ui** · [`export const RemoteJob = class<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1358)
  Owns one hook's submissions. A superseded query stops. Earlier actions may still finish and invalidate their dependencies, but cannot replace a newer invocation's state. Tagged `.NotThreadSafe`.
- **Ui.RemoteJob** · [`export last state: Signal<RemoteState<T>> = new(RemoteState<T>.Loading)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1359)
- **Ui.RemoteJob** · [`export const init = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1366)
- **Ui.RemoteJob** · [`export const run = func(prepare: func() -> result.Result<Prepared<T>>)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1391)
  Starts a prepared request, or calls it directly outside a mount.
- **Ui.RemoteJob** · [`export const cancel = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1459)
  Cancels every outstanding submission. A later invocation may start again.
- **Ui.RemoteJob** · [`export const close = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1471)
  Stops outstanding submissions and disables old handlers.
- **Ui.RemoteJob** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1478)
- **Ui** · [`export const Query = class<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1483)
  A query with invalidation scoped to one owner and one mount. Tagged `.NotThreadSafe`.
- **Ui.Query** · [`export last state: Signal<RemoteState<T>>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1484)
- **Ui.Query** · [`export const refresh = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1510)
  Loads the latest result unless the query has closed.
- **Ui.Query** · [`export const cancel = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1551)
  Cancels a queued or running refresh. The next refresh can run normally.
- **Ui.Query** · [`export const close = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1562)
  Cancels pending refreshes and stops listening for invalidations.
- **Ui.Query** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1575)
- **Ui** · [`export let use_prepared_query = func<T>(work: func() -> result.Result<Prepared<T>>) -> Query<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1579)
  Starts a prepared query on the next turn, after the loading view is committed.
- **Ui** · [`export let use_query = func<T>(work: func() -> result.Result<T>) -> Query<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1586)
  Starts a query on the next turn. Local functions execute on the owning task.
- **Ui** · [`export const Action = class<A, B, T>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1592)
  A two-argument action bound to a mount. Each invocation sends exactly one request. Tagged `.NotThreadSafe`.
- **Ui.Action** · [`export last state: Signal<RemoteState<T>>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1593)
- **Ui.Action** · [`export const run = func(first: A, second: B)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1603)
- **Ui.Action** · [`export const handler = func(first: A, second: B) -> func(ClickEvent) -> void`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1609)
  Binds the arguments for a future click.
- **Ui.Action** · [`export const cancel = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1616)
- **Ui.Action** · [`export const close = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1618)
- **Ui.Action** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1620)
- **Ui** · [`export let use_prepared_action = func<A, B, T>(work: func(A, B) -> result.Result<Prepared<T>>) -> Action<A, B, T>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1624)
  Binds a prepared action endpoint without calling it.
- **Ui** · [`export let use_action = func<A, B, T>(work: func(A, B) -> result.Result<T>) -> Action<A, B, T>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1628)
  Binds an action without calling it.
- **Ui** · [`export const Live = class<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1649)
  A stream that publishes the latest item on each poll. Tagged `.NotThreadSafe`.
- **Ui.Live** · [`export last state: Signal<RemoteState<T>> = new(RemoteState<T>.Loading)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1650)
- **Ui.Live** · [`export const poll = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1671)
  Delivers one buffered item without blocking the event loop.
- **Ui.Live** · [`export const is_closed = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1696)
  True after the stream ends, fails or closes.
- **Ui.Live** · [`export const cancel = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1699)
  Cancels an active stream and publishes the cancellation.
- **Ui.Live** · [`export const close = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1707)
  Stops polling and cancels a pending endpoint read.
- **Ui.Live** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1716)
  Names the stream.
- **Ui** · [`export let use_live = func<T>(work: func() -> channels.Receiver<T>) -> Live<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1720)
  Opens a stream and publishes its first buffered item, if present.
- **Ui** · [`export const Component = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1746)
  A state and the function that renders a view of its value, mounted at most once at a time. Build one with `component`. It renders when it is mounted and after each turn in which its state notified; unmounting closes its subscription and raises its generation. Tagged `.NotThreadSafe`.
- **Ui.Component** · [`export const generation = func -> uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1806)
  Raised by each unmount; a completion or event that carries an older generation is discarded.
- **Ui.Component** · [`export const is_mounted = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1809)
  Reports whether the component is part of a root.
- **Ui.Component** · [`export const render_count = func -> int64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1812)
  The number of times the component has rendered.
- **Ui.Component** · [`export const current_view = func -> View?`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1815)
  The view of the last render, or nil before the first.
- **Ui.Component** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1938)
  `Component(generation N, mounted)` or `Component(generation N)`.
- **Ui** · [`export let component = func<T>(state: State<T>, render: func(T) -> View) -> Component`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1949)
  A component that renders `state`'s value with `render`. `render` is retained, so a capturing function is written `new func`. Rendering should only read and allocate; the compiler does not check that yet.
- **Ui** · [`export let slot = func(child: Component) -> View`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1966)
  A view that embeds `child`. The child renders by itself when its own state changes; the parent's render does not run again for it.
- **Ui** · [`export const RenderFailure = enum (Invalid(Diagnostic), Fault(Error))`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1970)
  A failed commit, as given to a root's render-failure handler. `Fault` means the host failed while applying: the root stops taking events until `reset`.
- **Ui** · [`export const RootEvent = enum (InputOverflow(uint32))`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1973)
  A root-level event: events were dropped while the root was overloaded.
- **Ui** · [`export const Rendered = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1977)
  One component and the view it rendered in a turn. Tagged `.NotThreadSafe`.
- **Ui.Rendered** · [`export last component: Component`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1978)
- **Ui.Rendered** · [`export last view: View`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1979)
- **Ui.Rendered** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1988)
  `Rendered(` the component `)`.
- **Ui** · [`export const Commit = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1994)
  The renders of one turn, parents before children, sent to the host as one request. A host that reconciles builds the root's tree from `top`: the components that did not render keep their views. Tagged `.NotThreadSafe`.
- **Ui.Commit** · [`export last sequence: uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1995)
- **Ui.Commit** · [`export last rendered: List<Rendered>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1996)
- **Ui.Commit** · [`export last top: Component`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1998)
  The component the root was mounted with.
- **Ui.Commit** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2008)
  `Commit(` the sequence number and the number of renders `)`.
- **Ui** · [`export let Host = interface`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2014)
  The services a root needs from the document or window that shows it. The web, desktop and model hosts implement it; `mount` takes one.
- **Ui** · [`export const HostStats = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2034)
  What a host holds for one root (budget B-W9): its nodes (the container excluded), installed listeners, registered templates and queued events. A host that keeps no document reports zeros. Tagged `.Immutable`.
- **Ui.HostStats** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2036)
  Every count, by name.
- **Ui.HostStats** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2041)
  Other stats with equal counts.
- **Ui.HostStats** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2050)
  Combines the hashes of the counts.
- **Ui** · [`export const RootStats = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2187)
  Counts that show what a root holds and has done. Tagged `.Immutable`.
- **Ui.RootStats** · [`export last components: int32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2188)
- **Ui.RootStats** · [`export last subscriptions: int32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2189)
- **Ui.RootStats** · [`export last queued: int32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2190)
- **Ui.RootStats** · [`export last turns: uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2191)
- **Ui.RootStats** · [`export last renders: uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2192)
- **Ui.RootStats** · [`export last commits: uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2193)
- **Ui.RootStats** · [`export last dropped: uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2194)
- **Ui.RootStats** · [`export last discarded: uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2195)
- **Ui.RootStats** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2211)
  Every count, by name.
- **Ui.RootStats** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2217)
  Other stats with equal counts.
- **Ui.RootStats** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2225)
  The hash of the counts' text.
- **Ui** · [`export const Root = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2232)
  A mounted component tree and its event loop. One turn takes the next event, calls its handler, renders each component whose state notified, once, parents before children, and commits the renders as one host request. Tagged `.NotThreadSafe`.
- **Ui.Root** · [`export const on_render_failure = func(handler: func(RenderFailure) -> void)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2283)
  Replaces the handler of failed commits. The default prints the failure and keeps the previous view.
- **Ui.Root** · [`export const on_overflow = func(handler: func(RootEvent) -> void)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2288)
  Sets the handler of `RootEvent.InputOverflow`, delivered before the first event accepted after an overflow.
- **Ui.Root** · [`export const set_queue_limit = func(limit: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2294)
  Sets the number of queued events at which the root is overloaded (U-7, default 1,024; at most 65,536).
- **Ui.Root** · [`export const component = func -> Component`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2306)
  The component the root was mounted with.
- **Ui.Root** · [`export const is_faulted = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2309)
  Reports whether the root stopped after a host failure.
- **Ui.Root** · [`export const is_closed = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2312)
  Reports whether the root was closed.
- **Ui.Root** · [`export const is_overloaded = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2315)
  Reports whether events are being dropped because the queue is full.
- **Ui.Root** · [`export const post = func(listener: uint64, target: Component?, coalesce: bool, deliver: func() -> void) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2321)
  Queues an event for `listener` of `target`, called by a host. A coalesced event replaces the queued one of the same listener and keeps its place. Over the queue limit an event that cannot be coalesced is dropped and counted, and false is returned. An event whose component unmounted before its turn is discarded.
- **Ui.Root** · [`export const host_stats = func -> HostStats`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2365)
  The host's counts for this root: nodes, listeners, templates and queued events.
- **Ui.Root** · [`export const turn = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2368)
  Runs one turn. Returns false when the root is closed or faulted, or the host has no more events.
- **Ui.Root** · [`export const run = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2414)
  Runs turns until the root is closed or faulted, or the host has no more events. A root whose components run commands is run by `Std.Ui.Commands.run` instead: a command started under `run` traps with `a command needs Std.Ui.Commands.run(root)`.
- **Ui.Root** · [`export const set_command_limit = func(limit: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2495)
  Sets the number of commands in flight at which `Std.Ui.Commands.Command.run` is rejected (U-10, default 32; at most 1,024).
- **Ui.Root** · [`export const commands_in_flight = func -> int32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2503)
  The number of command runs started and not yet finished, the stopped ones included.
- **Ui.Root** · [`export const stale_completions = func -> uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2506)
  How many command completions were discarded because their generation was old.
- **Ui.Root** · [`export const history = func -> HistoryHost?`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2509)
  The host as a `HistoryHost`, or nil when it keeps no history.
- **Ui.Root** · [`export const on_navigation = func(listener: func(string) -> void) -> Subscription`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2518)
  Adds a listener for navigations the program did not make (back, forward, an edited address), which the host reports with `post_navigation`.
- **Ui.Root** · [`export const post_navigation = func(path: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2532)
  Queues a navigation to `path`, called by a host. A queued navigation is replaced by a later one, and navigations are never dropped by the queue limit.
- **Ui.Root** · [`export const request_focus = func(element_id: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2578)
  Asks the host to focus the element whose `id` is `element_id` once the current turn has committed. A later request in the same turn replaces it; a host that is not a `FocusHost` ignores it.
- **Ui.Root** · [`export const reset = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2652)
  Clears a fault: the host empties the root, every component renders again and the root takes events.
- **Ui.Root** · [`export const close = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2663)
  Unmounts the component tree and closes the root on the host.
- **Ui.Root** · [`export const stats = func -> RootStats`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2678)
  The root's counts.
- **Ui.Root** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2872)
  `Root(open)`, `Root(faulted)` or `Root(closed)`.
- **Ui** · [`export const Wake = enum (  Events,  Completed(uint64),   Idle )`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2936)
  What a root's `TaskHost.wait_with` saw first.
- **Ui** · [`export let TaskHost = interface`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2953)
  A host that can wait for its own events and for command completions together. A root run by `Std.Ui.Commands.run`, with commands in flight and no event queued, calls `wait_with` instead of `wait`. The host returns `Events` after posting events, or `Completed` with a ticket it received from `completions`, whichever comes first; or `Idle` when it will post nothing until a command completes. A host may open a scope of its own for the wait, for example to race a cancellable host request against the channel, as long as every task it starts has finished when `wait_with` returns.
- **Ui** · [`export let HistoryHost = interface`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2960)
  A host that keeps the history of a document: the router reads and changes the location through it. Paths are absolute (`/parts/7`). The host reports a navigation the program did not make with `root.post_navigation(path)`.
- **Ui** · [`export let FocusHost = interface`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2972)
  A host that can move the keyboard focus to an element of a root, named by its `id`.
- **Ui** · [`export let mount = func(host: Host, target: string, top: Component) -> result.Result<Root>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L2979)
  Opens a root on `target` of `host`, renders `top` and commits it. `Err` when the host refuses the target (a second root on one element, more than U-9 roots) or `top` is mounted.
<!-- END SOURCE API -->
