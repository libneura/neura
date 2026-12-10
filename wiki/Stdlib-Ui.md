# `Std.Ui`

[Standard library index](Stdlib) · [HTML factories](HtmlFactories) · [Language status](Status)

Import this module as `Std.Ui`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra) defines view, URL, custom property, and event types.

## Detailed contracts

An HTML factory returns a task-local `View` carrying its descriptor and evaluated values. See [HTML factories](HtmlFactories) for template syntax, binding types, and evaluation order.

`url(text)` checks a relative reference or an allowed `http`, `https`, `mailto`, or `tel` scheme. ASCII control characters, spaces, and backslashes cause a trap. `length` takes a finite number and one of `px`, `em`, `rem`, `ch`, `vw`, `vh`, `cm`, `mm`, `in`, `pt`, or `pc`. `color` takes a 24-bit RGB value. `number` and `percent` take finite numbers.

## Exported declarations

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Ui** · [`export let View = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L15)
  One rendered fragment and its evaluated slot values. Tagged `.Final`, `.NotThreadSafe`.
- **Ui.View** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L34)
  "View": the template's fragment number is internal to the library.
- **Ui** · [`export let Url = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L39)
  A URL checked for use in a template attribute. Tagged `.Final`, `.Immutable`.
- **Ui.Url** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L47)
  Equal when every component is equal.
- **Ui.Url** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L55)
  Combines every component into a hash that agrees with equals.
- **Ui.Url** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L61)
  Formats the component values.
- **Ui** · [`export let CssValue = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L69)
  A numeric CSS custom property value and its unit. Tagged `.Final`, `.Immutable`.
- **Ui.CssValue** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L79)
  Equal when every component is equal.
- **Ui.CssValue** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L88)
  Combines every component into a hash that agrees with equals.
- **Ui.CssValue** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L95)
  Formats the component values.
- **Ui** · [`export let Stylesheet = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L108)
  A stylesheet that the build wrote beside the image, named by the SHA-256 of its text. The text is not in the image. The bundle links the file from `index.html`; holding the value keeps nothing alive and registers nothing at run time. Tagged `.Final`, `.Immutable`. Since 0.3.0.
- **Ui.Stylesheet** · [`export last digest: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L110)
  The lowercase hexadecimal SHA-256 of the written file.
- **Ui.Stylesheet** · [`export let path = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L116)
  The bundle path of the file, `styles/<digest>.css`.
- **Ui.Stylesheet** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L118)
- **Ui.Stylesheet** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L120)
- **Ui.Stylesheet** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L127)
- **Ui** · [`export let StyleModule = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L135)
  A CSS module the build wrote beside the image, with its class and keyframes names scoped. Use the constant's `class_name("name")` and `keyframes_name("name")`, which the compiler replaces with the scoped names; their argument is a string literal naming a declared export. Tagged `.Final`, `.Immutable`. Since 0.3.0.
- **Ui.StyleModule** · [`export last digest: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L137)
  The lowercase hexadecimal SHA-256 of the written file.
- **Ui.StyleModule** · [`export let path = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L143)
  The bundle path of the file, `styles/<digest>.css`.
- **Ui.StyleModule** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L145)
- **Ui.StyleModule** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L147)
- **Ui.StyleModule** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L154)
- **Ui** · [`export let DiagnosticKind = enum (  ViewReused,  DuplicateKey,  LimitExceeded )`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L159)
  Why a commit was refused before anything changed. Since 0.3.0.
- **Ui** · [`export let Diagnostic = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L171)
  A refused commit: what, which slot, and for a keyed item its position and key. Tagged `.Final`, `.Immutable`. Since 0.3.0.
- **Ui.Diagnostic** · [`export last kind: DiagnosticKind`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L172)
- **Ui.Diagnostic** · [`export last message: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L173)
- **Ui.Diagnostic** · [`export last slot: uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L175)
  The slot of the template whose value was refused.
- **Ui.Diagnostic** · [`export last index: int64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L177)
  The item's position in its `@for`, or -1.
- **Ui.Diagnostic** · [`export last key: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L179)
  The item's key as text, or empty.
- **Ui.Diagnostic** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L185)
  The message, which names the refused rule.
- **Ui.Diagnostic** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L188)
  Another diagnostic with equal fields.
- **Ui.Diagnostic** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L197)
  Combines the hashes of the fields.
- **Ui** · [`export let RenderOutcome = enum (  Committed,  Invalid(Diagnostic) )`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L203)
  The outcome of a commit that did not fail in the host. Since 0.3.0.
- **Ui** · [`export let url = func(text: string) -> Url`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L211)
  Returns a URL after checking that it is a reference or uses an allowed scheme.
- **Ui** · [`export let length = func(value: float64, unit: string) -> CssValue`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L242)
  A CSS length with a supported unit.
- **Ui** · [`export let color = func(rgb: uint32) -> CssValue`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L251)
  A CSS color from a 24-bit RGB value.
- **Ui** · [`export let number = func(value: float64) -> CssValue`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L259)
  A unitless CSS number.
- **Ui** · [`export let percent = func(value: float64) -> CssValue`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L262)
  A CSS percentage.
- **Ui** · [`export let PointerKind = enum (Mouse, Pen, Touch, Other)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L265)
  The device that supplied a pointer event.
- **Ui** · [`export let Modifiers = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L268)
  Tagged `.Final`, `.Immutable`.
- **Ui.Modifiers** · [`export last alt: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L269)
- **Ui.Modifiers** · [`export last ctrl: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L270)
- **Ui.Modifiers** · [`export last meta: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L271)
- **Ui.Modifiers** · [`export last shift: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L272)
- **Ui.Modifiers** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L278)
  Equal when every component is equal.
- **Ui.Modifiers** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L289)
  Combines every component into a hash that agrees with equals.
- **Ui.Modifiers** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L298)
  Formats the component values.
- **Ui** · [`export let ClickEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L311)
  Tagged `.Final`, `.Immutable`.
- **Ui.ClickEvent** · [`export last button: uint8`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L312)
- **Ui.ClickEvent** · [`export last x: float64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L313)
- **Ui.ClickEvent** · [`export last y: float64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L314)
- **Ui.ClickEvent** · [`export last modifiers: Modifiers`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L315)
- **Ui.ClickEvent** · [`export last detail: int32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L316)
- **Ui.ClickEvent** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L322)
  Equal when every component is equal.
- **Ui.ClickEvent** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L334)
  Combines every component into a hash that agrees with equals.
- **Ui.ClickEvent** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L344)
  Formats the component values.
- **Ui** · [`export let InputEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L359)
  Tagged `.Final`, `.Immutable`.
- **Ui.InputEvent** · [`export last value: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L360)
- **Ui.InputEvent** · [`export last checked: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L361)
- **Ui.InputEvent** · [`export last composing: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L362)
- **Ui.InputEvent** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L368)
  Equal when every component is equal.
- **Ui.InputEvent** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L378)
  Combines every component into a hash that agrees with equals.
- **Ui.InputEvent** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L386)
  Formats the component values.
- **Ui** · [`export let ChangeEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L397)
  Tagged `.Final`, `.Immutable`.
- **Ui.ChangeEvent** · [`export last value: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L398)
- **Ui.ChangeEvent** · [`export last checked: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L399)
- **Ui.ChangeEvent** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L405)
  Equal when every component is equal.
- **Ui.ChangeEvent** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L414)
  Combines every component into a hash that agrees with equals.
- **Ui.ChangeEvent** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L421)
  Formats the component values.
- **Ui** · [`export let SubmitEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L430)
  Tagged `.Final`, `.Immutable`.
- **Ui.SubmitEvent** · [`export last submitter: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L431)
- **Ui.SubmitEvent** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L437)
  Equal when every component is equal.
- **Ui.SubmitEvent** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L445)
  Combines every component into a hash that agrees with equals.
- **Ui.SubmitEvent** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L451)
  Formats the component values.
- **Ui** · [`export let KeyEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L458)
  Tagged `.Final`, `.Immutable`.
- **Ui.KeyEvent** · [`export last key: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L459)
- **Ui.KeyEvent** · [`export last code: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L460)
- **Ui.KeyEvent** · [`export last modifiers: Modifiers`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L461)
- **Ui.KeyEvent** · [`export last repeat: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L462)
- **Ui.KeyEvent** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L468)
  Equal when every component is equal.
- **Ui.KeyEvent** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L479)
  Combines every component into a hash that agrees with equals.
- **Ui.KeyEvent** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L489)
  Formats the component values.
- **Ui** · [`export let FocusEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L502)
  Tagged `.Final`, `.Immutable`.
- **Ui.FocusEvent** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L504)
  Every focus event is equal: it carries no data.
- **Ui.FocusEvent** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L507)
  A constant, as every focus event is equal.
- **Ui.FocusEvent** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L510)
  Names the event.
- **Ui** · [`export let PointerEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L514)
  Tagged `.Final`, `.Immutable`.
- **Ui.PointerEvent** · [`export last x: float64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L515)
- **Ui.PointerEvent** · [`export last y: float64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L516)
- **Ui.PointerEvent** · [`export last button: uint8`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L517)
- **Ui.PointerEvent** · [`export last kind: PointerKind`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L518)
- **Ui.PointerEvent** · [`export last modifiers: Modifiers`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L519)
- **Ui.PointerEvent** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L525)
  Equal when every component is equal.
- **Ui.PointerEvent** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L537)
  Combines every component into a hash that agrees with equals.
- **Ui.PointerEvent** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L547)
  Formats the component values.
- **Ui** · [`export let ScrollEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L562)
  Tagged `.Final`, `.Immutable`.
- **Ui.ScrollEvent** · [`export last top: float64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L563)
- **Ui.ScrollEvent** · [`export last left: float64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L564)
- **Ui.ScrollEvent** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L570)
  Equal when every component is equal.
- **Ui.ScrollEvent** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L579)
  Combines every component into a hash that agrees with equals.
- **Ui.ScrollEvent** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L586)
  Formats the component values.
- **Ui** · [`export let ToggleEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L595)
  Tagged `.Final`, `.Immutable`.
- **Ui.ToggleEvent** · [`export last open: bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L596)
- **Ui.ToggleEvent** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L602)
  Equal when every component is equal.
- **Ui.ToggleEvent** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L610)
  Combines every component into a hash that agrees with equals.
- **Ui.ToggleEvent** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L616)
  Formats the component values.
- **Ui** · [`export let CloseEvent = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L623)
  Tagged `.Final`, `.Immutable`.
- **Ui.CloseEvent** · [`export last return_value: string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L624)
- **Ui.CloseEvent** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L630)
  Equal when every component is equal.
- **Ui.CloseEvent** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L638)
  Combines every component into a hash that agrees with equals.
- **Ui.CloseEvent** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L644)
  Formats the component values.
- **Ui** · [`export let Subscription = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L654)
  Stops one subscriber of a `State`. `close()` may be called any number of times. Tagged `.Final`, `.NotThreadSafe`.
- **Ui.Subscription** · [`export let close = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L658)
  Stops the notifications. Later calls do nothing.
- **Ui.Subscription** · [`export let is_open = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L663)
  Reports whether the subscriber is still notified.
- **Ui.Subscription** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L666)
  `Subscription(open)` or `Subscription(closed)`.
- **Ui** · [`export let State = class<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L694)
  One value of a deeply immutable type, observed by subscribers in one task. `T` must be deeply immutable (E0580). Each accepted `set` or `update` replaces the value at once and notifies every open subscriber once, in subscription order, with the new value, even when it equals the old one, unless the state was built with an `equal` function that reports the two equal. A `set` made while the state is notifying replaces the value and queues its notification, which runs when the current round ends; more than 100 rounds in one notification traps with `state update loop`. Tagged `.Final`, `.NotThreadSafe`.
- **Ui.State** · [`export let init = func(initial: T)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L703)
  A state holding `initial` that notifies on every accepted update.
- **Ui.State** · [`export let get = func -> T`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L709)
  Returns the current value.
- **Ui.State** · [`export let set = func(next: T)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L712)
  Replaces the value and notifies, unless the `equal` function given to `with_equality` reports the old and new values equal.
- **Ui.State** · [`export let update = func(change: func(T) -> T)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L740)
  Calls `change` once with the current value and sets its result. `change` is not retained.
- **Ui.State** · [`export let subscribe = func(listener: func(T) -> void) -> Subscription`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L745)
  Adds a subscriber that is notified after each accepted update until its subscription is closed.
- **Ui.State** · [`export let subscriber_count = func -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L752)
  The number of subscribers whose subscription is open.
- **Ui.State** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L789)
  `State(` and the value's text `)`.
- **Ui** · [`export let with_equality = func<T>(initial: T, same: func(T, T) -> bool) -> State<T>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L793)
  A state holding `initial` whose updates notify only when `same(old, new)` is false. `same` is retained.
- **Ui** · [`export let Component = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L803)
  A state and the function that renders a view of its value, mounted at most once at a time. Build one with `component`. It renders when it is mounted and after each turn in which its state notified; unmounting closes its subscription and raises its generation. Tagged `.Final`, `.NotThreadSafe`.
- **Ui.Component** · [`export let generation = func -> uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L838)
  Raised by each unmount; a completion or event that carries an older generation is discarded.
- **Ui.Component** · [`export let is_mounted = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L841)
  Reports whether the component is part of a root.
- **Ui.Component** · [`export let render_count = func -> int64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L844)
  The number of times the component has rendered.
- **Ui.Component** · [`export let current_view = func -> View?`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L847)
  The view of the last render, or nil before the first.
- **Ui.Component** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L903)
  `Component(generation N, mounted)` or `Component(generation N)`.
- **Ui** · [`export let component = func<T>(state: State<T>, render: func(T) -> View) -> Component`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L914)
  A component that renders `state`'s value with `render`. `render` is retained, so a capturing function is written `new func`. Rendering should only read and allocate; the compiler does not check that yet.
- **Ui** · [`export let slot = func(child: Component) -> View`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L923)
  A view that embeds `child`. The child renders by itself when its own state changes; the parent's render does not run again for it.
- **Ui** · [`export let RenderFailure = enum (Invalid(Diagnostic), Fault(Error))`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L927)
  A failed commit, as given to a root's render-failure handler. `Fault` means the host failed while applying: the root stops taking events until `reset`.
- **Ui** · [`export let RootEvent = enum (InputOverflow(uint32))`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L930)
  A root-level event: events were dropped while the root was overloaded.
- **Ui** · [`export let Rendered = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L934)
  One component and the view it rendered in a turn. Tagged `.Final`, `.NotThreadSafe`.
- **Ui.Rendered** · [`export last component: Component`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L935)
- **Ui.Rendered** · [`export last view: View`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L936)
- **Ui.Rendered** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L942)
  `Rendered(` the component `)`.
- **Ui** · [`export let Commit = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L948)
  The renders of one turn, parents before children, sent to the host as one request. A host that reconciles builds the root's tree from `top`: the components that did not render keep their views. Tagged `.Final`, `.NotThreadSafe`.
- **Ui.Commit** · [`export last sequence: uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L949)
- **Ui.Commit** · [`export last rendered: Rendered[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L950)
- **Ui.Commit** · [`export last top: Component`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L952)
  The component the root was mounted with.
- **Ui.Commit** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L958)
  `Commit(` the sequence number and the number of renders `)`.
- **Ui** · [`export let Host = interface`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L964)
  The services a root needs from the document or window that shows it. The web, desktop and model hosts implement it; `mount` takes one.
- **Ui** · [`export let HostStats = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L984)
  What a host holds for one root (budget B-W9): its nodes (the container excluded), installed listeners, registered templates and queued events. A host that keeps no document reports zeros. Tagged `.Final`, `.Immutable`.
- **Ui.HostStats** · [`export last nodes: int64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L985)
- **Ui.HostStats** · [`export last listeners: int64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L986)
- **Ui.HostStats** · [`export last templates: int64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L987)
- **Ui.HostStats** · [`export last queued: int64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L988)
- **Ui.HostStats** · [`export let init = func(nodes: int64, listeners: int64, templates: int64, queued: int64)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L990)
- **Ui.HostStats** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L993)
  Every count, by name.
- **Ui.HostStats** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L998)
  Other stats with equal counts.
- **Ui.HostStats** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1007)
  Combines the hashes of the counts.
- **Ui** · [`export let RootStats = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1122)
  Counts that show what a root holds and has done. Tagged `.Final`, `.Immutable`.
- **Ui.RootStats** · [`export last components: int32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1123)
- **Ui.RootStats** · [`export last subscriptions: int32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1124)
- **Ui.RootStats** · [`export last queued: int32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1125)
- **Ui.RootStats** · [`export last turns: uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1126)
- **Ui.RootStats** · [`export last renders: uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1127)
- **Ui.RootStats** · [`export last commits: uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1128)
- **Ui.RootStats** · [`export last dropped: uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1129)
- **Ui.RootStats** · [`export last discarded: uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1130)
- **Ui.RootStats** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1137)
  Every count, by name.
- **Ui.RootStats** · [`export override let equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1143)
  Other stats with equal counts.
- **Ui.RootStats** · [`export override let hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1151)
  The hash of the counts' text.
- **Ui** · [`export let Root = class`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1158)
  A mounted component tree and its event loop. One turn takes the next event, calls its handler, renders each component whose state notified, once, parents before children, and commits the renders as one host request. Tagged `.Final`, `.NotThreadSafe`.
- **Ui.Root** · [`export let on_render_failure = func(handler: func(RenderFailure) -> void)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1207)
  Replaces the handler of failed commits. The default prints the failure and keeps the previous view.
- **Ui.Root** · [`export let on_overflow = func(handler: func(RootEvent) -> void)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1212)
  Sets the handler of `RootEvent.InputOverflow`, delivered before the first event accepted after an overflow.
- **Ui.Root** · [`export let set_queue_limit = func(limit: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1218)
  Sets the number of queued events at which the root is overloaded (U-7, default 1,024; at most 65,536).
- **Ui.Root** · [`export let component = func -> Component`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1230)
  The component the root was mounted with.
- **Ui.Root** · [`export let is_faulted = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1233)
  Reports whether the root stopped after a host failure.
- **Ui.Root** · [`export let is_closed = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1236)
  Reports whether the root was closed.
- **Ui.Root** · [`export let is_overloaded = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1239)
  Reports whether events are being dropped because the queue is full.
- **Ui.Root** · [`export let post = func(listener: uint64, target: Component?, coalesce: bool, deliver: func() -> void) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1245)
  Queues an event for `listener` of `target`, called by a host. A coalesced event replaces the queued one of the same listener and keeps its place. Over the queue limit an event that cannot be coalesced is dropped and counted, and false is returned. An event whose component unmounted before its turn is discarded.
- **Ui.Root** · [`export let host_stats = func -> HostStats`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1289)
  The host's counts for this root: nodes, listeners, templates and queued events.
- **Ui.Root** · [`export let turn = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1292)
  Runs one turn. Returns false when the root is closed or faulted, or the host has no more events.
- **Ui.Root** · [`export let run = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1338)
  Runs turns until the root is closed or faulted, or the host has no more events. A root whose components run commands is run by `Std.Ui.Commands.run` instead: a command started under `run` traps with `a command needs Std.Ui.Commands.run(root)`.
- **Ui.Root** · [`export let set_command_limit = func(limit: int)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1415)
  Sets the number of commands in flight at which `Std.Ui.Commands.Command.run` is rejected (U-10, default 32; at most 1,024).
- **Ui.Root** · [`export let commands_in_flight = func -> int32`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1423)
  The number of command runs started and not yet finished, the stopped ones included.
- **Ui.Root** · [`export let stale_completions = func -> uint64`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1426)
  How many command completions were discarded because their generation was old.
- **Ui.Root** · [`export let history = func -> HistoryHost?`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1429)
  The host as a `HistoryHost`, or nil when it keeps no history.
- **Ui.Root** · [`export let on_navigation = func(listener: func(string) -> void) -> Subscription`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1438)
  Adds a listener for navigations the program did not make (back, forward, an edited address), which the host reports with `post_navigation`.
- **Ui.Root** · [`export let post_navigation = func(path: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1446)
  Queues a navigation to `path`, called by a host. A queued navigation is replaced by a later one, and navigations are never dropped by the queue limit.
- **Ui.Root** · [`export let request_focus = func(element_id: string)`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1496)
  Asks the host to focus the element whose `id` is `element_id` once the current turn has committed. A later request in the same turn replaces it; a host that is not a `FocusHost` ignores it.
- **Ui.Root** · [`export let reset = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1583)
  Clears a fault: the host empties the root, every component renders again and the root takes events.
- **Ui.Root** · [`export let close = func`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1594)
  Unmounts the component tree and closes the root on the host.
- **Ui.Root** · [`export let stats = func -> RootStats`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1605)
  The root's counts.
- **Ui.Root** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1761)
  `Root(open)`, `Root(faulted)` or `Root(closed)`.
- **Ui** · [`export let Wake = enum (  Events,  Completed(uint64),   Idle )`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1804)
  What a root's `TaskHost.wait_with` saw first.
- **Ui** · [`export let TaskHost = interface`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1821)
  A host that can wait for its own events and for command completions together. A root run by `Std.Ui.Commands.run`, with commands in flight and no event queued, calls `wait_with` instead of `wait`. The host returns `Events` after posting events, or `Completed` with a ticket it received from `completions`, whichever comes first; or `Idle` when it will post nothing until a command completes. A host may open a scope of its own for the wait, for example to race a cancellable host request against the channel, as long as every task it starts has finished when `wait_with` returns.
- **Ui** · [`export let HistoryHost = interface`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1828)
  A host that keeps the history of a document: the router reads and changes the location through it. Paths are absolute (`/parts/7`). The host reports a navigation the program did not make with `root.post_navigation(path)`.
- **Ui** · [`export let FocusHost = interface`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1840)
  A host that can move the keyboard focus to an element of a root, named by its `id`.
- **Ui** · [`export let mount = func(host: Host, target: string, top: Component) -> result.Result<Root>`](https://github.com/libneura/neura/blob/main/stdlib/std/ui.nra#L1847)
  Opens a root on `target` of `host`, renders `top` and commits it. `Err` when the host refuses the target (a second root on one element, more than U-9 roots) or `top` is mounted.
<!-- END SOURCE API -->
