# `Std.Ui`

[Standard library index](Stdlib) · [HTML factories](HtmlFactories) · [Language status](Status)

Import this module as `Std.Ui`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra) defines view, URL, custom property, and event types.

## Detailed contracts

An HTML factory returns a task-local `View` carrying its descriptor and evaluated values. See [HTML factories](HtmlFactories) for template syntax, binding types, and evaluation order.

`url(text)` checks a relative reference or an allowed `http`, `https`, `mailto`, or `tel` scheme. ASCII control characters, spaces, and backslashes cause a trap. `length` takes a finite number and one of `px`, `em`, `rem`, `ch`, `vw`, `vh`, `cm`, `mm`, `in`, `pt`, or `pc`. `color` takes a 24-bit RGB value. `number` and `percent` take finite numbers.

## Exported declarations

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Ui** · [`export const View = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L15)
  One rendered fragment and its evaluated slot values. Tagged `.NotThreadSafe`.
- **Ui.View** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L38)
  "View": the template's fragment number is internal to the library.
- **Ui** · [`export const Url = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L43)
  A URL checked for use in a template attribute. Tagged `.Immutable`.
- **Ui.Url** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L53)
  Equal when every component is equal.
- **Ui.Url** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L61)
  Combines every component into a hash that agrees with equals.
- **Ui.Url** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L67)
  Formats the component values.
- **Ui** · [`export const CssValue = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L75)
  A numeric CSS custom property value and its unit. Tagged `.Immutable`.
- **Ui.CssValue** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L88)
  Equal when every component is equal.
- **Ui.CssValue** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L97)
  Combines every component into a hash that agrees with equals.
- **Ui.CssValue** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L104)
  Formats the component values.
- **Ui** · [`export const Stylesheet = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L117)
  A stylesheet that the build wrote beside the image, named by the SHA-256 of its text. The text is not in the image. The bundle links the file from `index.html`; holding the value keeps nothing alive and registers nothing at run time. Tagged `.Immutable`. Since 0.3.0.
- **Ui.Stylesheet** · [`export last digest: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L119)
  The lowercase hexadecimal SHA-256 of the written file.
- **Ui.Stylesheet** · [`export const path = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L127)
  The bundle path of the file, `styles/<digest>.css`.
- **Ui.Stylesheet** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L129)
- **Ui.Stylesheet** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L131)
- **Ui.Stylesheet** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L138)
- **Ui** · [`export const StyleModule = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L146)
  A CSS module the build wrote beside the image, with its class and keyframes names scoped. Use the constant's `class_name("name")` and `keyframes_name("name")`, which the compiler replaces with the scoped names; their argument is a string literal naming a declared export. Tagged `.Immutable`. Since 0.3.0.
- **Ui.StyleModule** · [`export last digest: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L148)
  The lowercase hexadecimal SHA-256 of the written file.
- **Ui.StyleModule** · [`export const path = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L156)
  The bundle path of the file, `styles/<digest>.css`.
- **Ui.StyleModule** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L158)
- **Ui.StyleModule** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L160)
- **Ui.StyleModule** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L167)
- **Ui** · [`export const DiagnosticKind = enum (  ViewReused,  DuplicateKey,  LimitExceeded )`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L172)
  Why a commit was refused before anything changed. Since 0.3.0.
- **Ui** · [`export const Diagnostic = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L184)
  A refused commit: what, which slot, and for a keyed item its position and key. Tagged `.Immutable`. Since 0.3.0.
- **Ui.Diagnostic** · [`export last kind: DiagnosticKind`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L185)
- **Ui.Diagnostic** · [`export last message: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L186)
- **Ui.Diagnostic** · [`export last slot: uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L188)
  The slot of the template whose value was refused.
- **Ui.Diagnostic** · [`export last index: int64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L190)
  The item's position in its `@for`, or -1.
- **Ui.Diagnostic** · [`export last key: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L192)
  The item's key as text, or empty.
- **Ui.Diagnostic** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L204)
  The message, which names the refused rule.
- **Ui.Diagnostic** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L207)
  Another diagnostic with equal fields.
- **Ui.Diagnostic** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L216)
  Combines the hashes of the fields.
- **Ui** · [`export const RenderOutcome = enum (  Committed,  Invalid(Diagnostic) )`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L222)
  The outcome of a commit that did not fail in the host. Since 0.3.0.
- **Ui** · [`export let url = func(text: string) -> Url`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L230)
  Returns a URL after checking that it is a reference or uses an allowed scheme.
- **Ui** · [`export let length = func(value: float64, unit: string) -> CssValue`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L261)
  A CSS length with a supported unit.
- **Ui** · [`export let color = func(rgb: uint32) -> CssValue`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L270)
  A CSS color from a 24-bit RGB value.
- **Ui** · [`export let number = func(value: float64) -> CssValue`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L278)
  A unitless CSS number.
- **Ui** · [`export let percent = func(value: float64) -> CssValue`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L281)
  A CSS percentage.
- **Ui** · [`export const PointerKind = enum (Mouse, Pen, Touch, Other)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L284)
  The device that supplied a pointer event.
- **Ui** · [`export const Modifiers = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L287)
  Tagged `.Immutable`.
- **Ui.Modifiers** · [`export last alt: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L288)
- **Ui.Modifiers** · [`export last ctrl: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L289)
- **Ui.Modifiers** · [`export last meta: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L290)
- **Ui.Modifiers** · [`export last shift: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L291)
- **Ui.Modifiers** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L302)
  Equal when every component is equal.
- **Ui.Modifiers** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L313)
  Combines every component into a hash that agrees with equals.
- **Ui.Modifiers** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L322)
  Formats the component values.
- **Ui** · [`export const ClickEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L335)
  Tagged `.Immutable`.
- **Ui.ClickEvent** · [`export last button: uint8`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L336)
- **Ui.ClickEvent** · [`export last x: float64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L337)
- **Ui.ClickEvent** · [`export last y: float64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L338)
- **Ui.ClickEvent** · [`export last modifiers: Modifiers`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L339)
- **Ui.ClickEvent** · [`export last detail: int32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L340)
- **Ui.ClickEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L352)
  Equal when every component is equal.
- **Ui.ClickEvent** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L364)
  Combines every component into a hash that agrees with equals.
- **Ui.ClickEvent** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L374)
  Formats the component values.
- **Ui** · [`export const InputEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L389)
  Tagged `.Immutable`.
- **Ui.InputEvent** · [`export last value: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L390)
- **Ui.InputEvent** · [`export last checked: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L391)
- **Ui.InputEvent** · [`export last composing: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L392)
- **Ui.InputEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L402)
  Equal when every component is equal.
- **Ui.InputEvent** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L412)
  Combines every component into a hash that agrees with equals.
- **Ui.InputEvent** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L420)
  Formats the component values.
- **Ui** · [`export const ChangeEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L431)
  Tagged `.Immutable`.
- **Ui.ChangeEvent** · [`export last value: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L432)
- **Ui.ChangeEvent** · [`export last checked: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L433)
- **Ui.ChangeEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L442)
  Equal when every component is equal.
- **Ui.ChangeEvent** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L451)
  Combines every component into a hash that agrees with equals.
- **Ui.ChangeEvent** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L458)
  Formats the component values.
- **Ui** · [`export const SubmitEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L467)
  Tagged `.Immutable`.
- **Ui.SubmitEvent** · [`export last submitter: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L468)
- **Ui.SubmitEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L476)
  Equal when every component is equal.
- **Ui.SubmitEvent** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L484)
  Combines every component into a hash that agrees with equals.
- **Ui.SubmitEvent** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L490)
  Formats the component values.
- **Ui** · [`export const KeyEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L497)
  Tagged `.Immutable`.
- **Ui.KeyEvent** · [`export last key: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L498)
- **Ui.KeyEvent** · [`export last code: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L499)
- **Ui.KeyEvent** · [`export last modifiers: Modifiers`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L500)
- **Ui.KeyEvent** · [`export last repeat: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L501)
- **Ui.KeyEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L512)
  Equal when every component is equal.
- **Ui.KeyEvent** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L523)
  Combines every component into a hash that agrees with equals.
- **Ui.KeyEvent** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L533)
  Formats the component values.
- **Ui** · [`export const FocusEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L546)
  Tagged `.Immutable`.
- **Ui.FocusEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L548)
  Every focus event is equal: it carries no data.
- **Ui.FocusEvent** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L551)
  A constant, as every focus event is equal.
- **Ui.FocusEvent** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L554)
  Names the event.
- **Ui** · [`export const PointerEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L558)
  Tagged `.Immutable`.
- **Ui.PointerEvent** · [`export last x: float64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L559)
- **Ui.PointerEvent** · [`export last y: float64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L560)
- **Ui.PointerEvent** · [`export last button: uint8`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L561)
- **Ui.PointerEvent** · [`export last kind: PointerKind`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L562)
- **Ui.PointerEvent** · [`export last modifiers: Modifiers`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L563)
- **Ui.PointerEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L575)
  Equal when every component is equal.
- **Ui.PointerEvent** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L587)
  Combines every component into a hash that agrees with equals.
- **Ui.PointerEvent** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L597)
  Formats the component values.
- **Ui** · [`export const ScrollEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L612)
  Tagged `.Immutable`.
- **Ui.ScrollEvent** · [`export last top: float64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L613)
- **Ui.ScrollEvent** · [`export last left: float64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L614)
- **Ui.ScrollEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L623)
  Equal when every component is equal.
- **Ui.ScrollEvent** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L632)
  Combines every component into a hash that agrees with equals.
- **Ui.ScrollEvent** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L639)
  Formats the component values.
- **Ui** · [`export const ToggleEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L648)
  Tagged `.Immutable`.
- **Ui.ToggleEvent** · [`export last open: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L649)
- **Ui.ToggleEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L657)
  Equal when every component is equal.
- **Ui.ToggleEvent** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L665)
  Combines every component into a hash that agrees with equals.
- **Ui.ToggleEvent** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L671)
  Formats the component values.
- **Ui** · [`export const CloseEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L678)
  Tagged `.Immutable`.
- **Ui.CloseEvent** · [`export last return_value: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L679)
- **Ui.CloseEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L687)
  Equal when every component is equal.
- **Ui.CloseEvent** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L695)
  Combines every component into a hash that agrees with equals.
- **Ui.CloseEvent** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L701)
  Formats the component values.
- **Ui** · [`export const Subscription = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L711)
  Stops one subscriber of a `State`. `close()` may be called any number of times. Tagged `.NotThreadSafe`.
- **Ui.Subscription** · [`export const close = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L715)
  Stops the notifications. Later calls do nothing.
- **Ui.Subscription** · [`export const is_open = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L720)
  Reports whether the subscriber is still notified.
- **Ui.Subscription** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L723)
  `Subscription(open)` or `Subscription(closed)`.
- **Ui** · [`export const State = class<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L746)
  One value of a deeply immutable type, observed by subscribers in one task. `T` must be deeply immutable (E0580). Each accepted `set` or `update` replaces the value at once and notifies every open subscriber once, in subscription order, with the new value, even when it equals the old one, unless the state was built with an `equal` function that reports the two equal. A `set` made while the state is notifying replaces the value and queues its notification, which runs when the current round ends; more than 100 rounds in one notification traps with `state update loop`. Tagged `.NotThreadSafe`.
- **Ui.State** · [`export const init = func(initial: T)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L755)
  A state holding `initial` that notifies on every accepted update.
- **Ui.State** · [`export const get = func -> T`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L761)
  Returns the current value.
- **Ui.State** · [`export const set = func(next: T)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L764)
  Replaces the value and notifies, unless the `equal` function given to `with_equality` reports the old and new values equal.
- **Ui.State** · [`export const update = func(change: func(T) -> T)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L792)
  Calls `change` once with the current value and sets its result. `change` is not retained.
- **Ui.State** · [`export const subscribe = func(listener: func(T) -> void) -> Subscription`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L797)
  Adds a subscriber that is notified after each accepted update until its subscription is closed.
- **Ui.State** · [`export const subscriber_count = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L804)
  The number of subscribers whose subscription is open.
- **Ui.State** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L841)
  `State(` and the value's text `)`.
- **Ui** · [`export let with_equality = func<T>(initial: T, same: func(T, T) -> bool) -> State<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L845)
  A state holding `initial` whose updates notify only when `same(old, new)` is false. `same` is retained.
- **Ui** · [`export const Component = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L855)
  A state and the function that renders a view of its value, mounted at most once at a time. Build one with `component`. It renders when it is mounted and after each turn in which its state notified; unmounting closes its subscription and raises its generation. Tagged `.NotThreadSafe`.
- **Ui.Component** · [`export const generation = func -> uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L893)
  Raised by each unmount; a completion or event that carries an older generation is discarded.
- **Ui.Component** · [`export const is_mounted = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L896)
  Reports whether the component is part of a root.
- **Ui.Component** · [`export const render_count = func -> int64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L899)
  The number of times the component has rendered.
- **Ui.Component** · [`export const current_view = func -> View?`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L902)
  The view of the last render, or nil before the first.
- **Ui.Component** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L958)
  `Component(generation N, mounted)` or `Component(generation N)`.
- **Ui** · [`export let component = func<T>(state: State<T>, render: func(T) -> View) -> Component`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L969)
  A component that renders `state`'s value with `render`. `render` is retained, so a capturing function is written `new func`. Rendering should only read and allocate; the compiler does not check that yet.
- **Ui** · [`export let slot = func(child: Component) -> View`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L978)
  A view that embeds `child`. The child renders by itself when its own state changes; the parent's render does not run again for it.
- **Ui** · [`export const RenderFailure = enum (Invalid(Diagnostic), Fault(Error))`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L982)
  A failed commit, as given to a root's render-failure handler. `Fault` means the host failed while applying: the root stops taking events until `reset`.
- **Ui** · [`export const RootEvent = enum (InputOverflow(uint32))`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L985)
  A root-level event: events were dropped while the root was overloaded.
- **Ui** · [`export const Rendered = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L989)
  One component and the view it rendered in a turn. Tagged `.NotThreadSafe`.
- **Ui.Rendered** · [`export last component: Component`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L990)
- **Ui.Rendered** · [`export last view: View`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L991)
- **Ui.Rendered** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1000)
  `Rendered(` the component `)`.
- **Ui** · [`export const Commit = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1006)
  The renders of one turn, parents before children, sent to the host as one request. A host that reconciles builds the root's tree from `top`: the components that did not render keep their views. Tagged `.NotThreadSafe`.
- **Ui.Commit** · [`export last sequence: uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1007)
- **Ui.Commit** · [`export last rendered: List<Rendered>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1008)
- **Ui.Commit** · [`export last top: Component`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1010)
  The component the root was mounted with.
- **Ui.Commit** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1020)
  `Commit(` the sequence number and the number of renders `)`.
- **Ui** · [`export let Host = interface`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1026)
  The services a root needs from the document or window that shows it. The web, desktop and model hosts implement it; `mount` takes one.
- **Ui** · [`export const HostStats = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1046)
  What a host holds for one root (budget B-W9): its nodes (the container excluded), installed listeners, registered templates and queued events. A host that keeps no document reports zeros. Tagged `.Immutable`.
- **Ui.HostStats** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1048)
  Every count, by name.
- **Ui.HostStats** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1053)
  Other stats with equal counts.
- **Ui.HostStats** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1062)
  Combines the hashes of the counts.
- **Ui** · [`export const RootStats = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1173)
  Counts that show what a root holds and has done. Tagged `.Immutable`.
- **Ui.RootStats** · [`export last components: int32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1174)
- **Ui.RootStats** · [`export last subscriptions: int32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1175)
- **Ui.RootStats** · [`export last queued: int32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1176)
- **Ui.RootStats** · [`export last turns: uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1177)
- **Ui.RootStats** · [`export last renders: uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1178)
- **Ui.RootStats** · [`export last commits: uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1179)
- **Ui.RootStats** · [`export last dropped: uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1180)
- **Ui.RootStats** · [`export last discarded: uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1181)
- **Ui.RootStats** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1197)
  Every count, by name.
- **Ui.RootStats** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1203)
  Other stats with equal counts.
- **Ui.RootStats** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1211)
  The hash of the counts' text.
- **Ui** · [`export const Root = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1218)
  A mounted component tree and its event loop. One turn takes the next event, calls its handler, renders each component whose state notified, once, parents before children, and commits the renders as one host request. Tagged `.NotThreadSafe`.
- **Ui.Root** · [`export const on_render_failure = func(handler: func(RenderFailure) -> void)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1267)
  Replaces the handler of failed commits. The default prints the failure and keeps the previous view.
- **Ui.Root** · [`export const on_overflow = func(handler: func(RootEvent) -> void)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1272)
  Sets the handler of `RootEvent.InputOverflow`, delivered before the first event accepted after an overflow.
- **Ui.Root** · [`export const set_queue_limit = func(limit: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1278)
  Sets the number of queued events at which the root is overloaded (U-7, default 1,024; at most 65,536).
- **Ui.Root** · [`export const component = func -> Component`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1290)
  The component the root was mounted with.
- **Ui.Root** · [`export const is_faulted = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1293)
  Reports whether the root stopped after a host failure.
- **Ui.Root** · [`export const is_closed = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1296)
  Reports whether the root was closed.
- **Ui.Root** · [`export const is_overloaded = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1299)
  Reports whether events are being dropped because the queue is full.
- **Ui.Root** · [`export const post = func(listener: uint64, target: Component?, coalesce: bool, deliver: func() -> void) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1305)
  Queues an event for `listener` of `target`, called by a host. A coalesced event replaces the queued one of the same listener and keeps its place. Over the queue limit an event that cannot be coalesced is dropped and counted, and false is returned. An event whose component unmounted before its turn is discarded.
- **Ui.Root** · [`export const host_stats = func -> HostStats`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1349)
  The host's counts for this root: nodes, listeners, templates and queued events.
- **Ui.Root** · [`export const turn = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1352)
  Runs one turn. Returns false when the root is closed or faulted, or the host has no more events.
- **Ui.Root** · [`export const run = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1398)
  Runs turns until the root is closed or faulted, or the host has no more events. A root whose components run commands is run by `Std.Ui.Commands.run` instead: a command started under `run` traps with `a command needs Std.Ui.Commands.run(root)`.
- **Ui.Root** · [`export const set_command_limit = func(limit: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1475)
  Sets the number of commands in flight at which `Std.Ui.Commands.Command.run` is rejected (U-10, default 32; at most 1,024).
- **Ui.Root** · [`export const commands_in_flight = func -> int32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1483)
  The number of command runs started and not yet finished, the stopped ones included.
- **Ui.Root** · [`export const stale_completions = func -> uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1486)
  How many command completions were discarded because their generation was old.
- **Ui.Root** · [`export const history = func -> HistoryHost?`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1489)
  The host as a `HistoryHost`, or nil when it keeps no history.
- **Ui.Root** · [`export const on_navigation = func(listener: func(string) -> void) -> Subscription`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1498)
  Adds a listener for navigations the program did not make (back, forward, an edited address), which the host reports with `post_navigation`.
- **Ui.Root** · [`export const post_navigation = func(path: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1506)
  Queues a navigation to `path`, called by a host. A queued navigation is replaced by a later one, and navigations are never dropped by the queue limit.
- **Ui.Root** · [`export const request_focus = func(element_id: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1556)
  Asks the host to focus the element whose `id` is `element_id` once the current turn has committed. A later request in the same turn replaces it; a host that is not a `FocusHost` ignores it.
- **Ui.Root** · [`export const reset = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1643)
  Clears a fault: the host empties the root, every component renders again and the root takes events.
- **Ui.Root** · [`export const close = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1654)
  Unmounts the component tree and closes the root on the host.
- **Ui.Root** · [`export const stats = func -> RootStats`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1665)
  The root's counts.
- **Ui.Root** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1821)
  `Root(open)`, `Root(faulted)` or `Root(closed)`.
- **Ui** · [`export const Wake = enum (  Events,  Completed(uint64),   Idle )`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1864)
  What a root's `TaskHost.wait_with` saw first.
- **Ui** · [`export let TaskHost = interface`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1881)
  A host that can wait for its own events and for command completions together. A root run by `Std.Ui.Commands.run`, with commands in flight and no event queued, calls `wait_with` instead of `wait`. The host returns `Events` after posting events, or `Completed` with a ticket it received from `completions`, whichever comes first; or `Idle` when it will post nothing until a command completes. A host may open a scope of its own for the wait, for example to race a cancellable host request against the channel, as long as every task it starts has finished when `wait_with` returns.
- **Ui** · [`export let HistoryHost = interface`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1888)
  A host that keeps the history of a document: the router reads and changes the location through it. Paths are absolute (`/parts/7`). The host reports a navigation the program did not make with `root.post_navigation(path)`.
- **Ui** · [`export let FocusHost = interface`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1900)
  A host that can move the keyboard focus to an element of a root, named by its `id`.
- **Ui** · [`export let mount = func(host: Host, target: string, top: Component) -> result.Result<Root>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1907)
  Opens a root on `target` of `host`, renders `top` and commits it. `Err` when the host refuses the target (a second root on one element, more than U-9 roots) or `top` is mounted.
<!-- END SOURCE API -->
