# `Std.Ui`

[Standard library index](Stdlib) · [HTML factories](HtmlFactories) · [Language status](Status)

Import this module as `Std.Ui`. Its [source](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra) defines view, URL, custom property, and event types.

## Detailed contracts

An HTML factory returns a task-local `View` carrying its descriptor and evaluated values. See [HTML factories](HtmlFactories) for template syntax, binding types, and evaluation order.

`url(text)` checks a relative reference or an allowed `http`, `https`, `mailto`, or `tel` scheme. ASCII control characters, spaces, and backslashes cause a trap. `length` takes a finite number and one of `px`, `em`, `rem`, `ch`, `vw`, `vh`, `cm`, `mm`, `in`, `pt`, or `pc`. `color` takes a 24-bit RGB value. `number` and `percent` take finite numbers.

## Exported declarations

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Ui** · [`export const View = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L15)
  One rendered fragment and its evaluated slot values. Tagged `.NotThreadSafe`.
- **Ui.View** · [`export last descriptor: string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L17)
- **Ui.View** · [`export last fragment: uint32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L19)
- **Ui.View** · [`export last last_slot: storage.Slot`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L23)
  The slot evaluated last; each slot's `next` is the one evaluated before it. Walk the slots in evaluation order with `Std.Ui.Internal.Build.slots_in_order`. Nil when there are no slots.
- **Ui.View** · [`export let owner: class = nil`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L26)
  The reconciler that last placed this view in a tree, and in which pass.
- **Ui.View** · [`export let pass: uint64 = 0`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L28)
- **Ui.View** · [`export const init = func(descriptor: string, fragment: uint32, last_slot: storage.Slot = nil)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L31)
- **Ui.View** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L37)
- **Ui** · [`export const Url = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L42)
  A URL checked for use in a template attribute. Tagged `.Immutable`.
- **Ui.Url** · [`export last text: string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L44)
- **Ui.Url** · [`export const init = func(text: string)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L47)
- **Ui.Url** · [`export override const equals = func(other: class) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L52)
  Equal when every component is equal.
- **Ui.Url** · [`export override const hash_code = func -> uint32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L60)
  Combines every component into a hash that agrees with equals.
- **Ui.Url** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L66)
  Formats the component values.
- **Ui** · [`export const CssValue = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L74)
  A numeric CSS custom property value and its unit. Tagged `.Immutable`.
- **Ui.CssValue** · [`export last value: float64`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L76)
- **Ui.CssValue** · [`export last unit: string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L78)
- **Ui.CssValue** · [`export const init = func(value: float64, unit: string)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L81)
- **Ui.CssValue** · [`export override const equals = func(other: class) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L87)
  Equal when every component is equal.
- **Ui.CssValue** · [`export override const hash_code = func -> uint32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L96)
  Combines every component into a hash that agrees with equals.
- **Ui.CssValue** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L103)
  Formats the component values.
- **Ui** · [`export const Stylesheet = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L116)
  A stylesheet that the build wrote beside the image, named by the SHA-256 of its text. The text is not in the image. The bundle links the file from `index.html`; holding the value keeps nothing alive and registers nothing at run time. Tagged `.Immutable`. Since 0.3.0.
- **Ui.Stylesheet** · [`export last digest: string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L118)
  The lowercase hexadecimal SHA-256 of the written file.
- **Ui.Stylesheet** · [`export const init = func(digest: string)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L121)
- **Ui.Stylesheet** · [`export const path = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L126)
  The bundle path of the file, `styles/<digest>.css`.
- **Ui.Stylesheet** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L128)
- **Ui.Stylesheet** · [`export override const equals = func(other: class) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L130)
- **Ui.Stylesheet** · [`export override const hash_code = func -> uint32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L137)
- **Ui** · [`export const StyleModule = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L145)
  A CSS module the build wrote beside the image, with its class and keyframes names scoped. Use the constant's `class_name("name")` and `keyframes_name("name")`, which the compiler replaces with the scoped names; their argument is a string literal naming a declared export. Tagged `.Immutable`. Since 0.3.0.
- **Ui.StyleModule** · [`export last digest: string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L147)
  The lowercase hexadecimal SHA-256 of the written file.
- **Ui.StyleModule** · [`export const init = func(digest: string)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L150)
- **Ui.StyleModule** · [`export const path = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L155)
  The bundle path of the file, `styles/<digest>.css`.
- **Ui.StyleModule** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L157)
- **Ui.StyleModule** · [`export override const equals = func(other: class) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L159)
- **Ui.StyleModule** · [`export override const hash_code = func -> uint32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L166)
- **Ui** · [`export const DiagnosticKind = enum (  ViewReused,  DuplicateKey,  LimitExceeded )`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L171)
  Why a commit was refused before anything changed. Since 0.3.0.
- **Ui** · [`export const Diagnostic = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L183)
  A refused commit: what, which slot, and for a keyed item its position and key. Tagged `.Immutable`. Since 0.3.0.
- **Ui.Diagnostic** · [`export last kind: DiagnosticKind`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L184)
- **Ui.Diagnostic** · [`export last message: string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L185)
- **Ui.Diagnostic** · [`export last slot: uint32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L187)
  The slot of the template whose value was refused.
- **Ui.Diagnostic** · [`export last index: int64`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L189)
  The item's position in its `@for`, or -1.
- **Ui.Diagnostic** · [`export last key: string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L191)
  The item's key as text, or empty.
- **Ui.Diagnostic** · [`export const init = func(kind: DiagnosticKind, message: string, slot: uint32, index: int64, key: string)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L194)
- **Ui.Diagnostic** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L203)
  The message, which names the refused rule.
- **Ui.Diagnostic** · [`export override const equals = func(other: class) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L206)
  Another diagnostic with equal fields.
- **Ui.Diagnostic** · [`export override const hash_code = func -> uint32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L215)
  Combines the hashes of the fields.
- **Ui** · [`export const RenderOutcome = enum (  Committed,  Invalid(Diagnostic) )`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L221)
  The outcome of a commit that did not fail in the host. Since 0.3.0.
- **Ui** · [`export let url = func(text: string) -> Url`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L229)
  Returns a URL after checking that it is a reference or uses an allowed scheme.
- **Ui** · [`export let length = func(value: float64, unit: string) -> CssValue`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L260)
  A CSS length with a supported unit.
- **Ui** · [`export let color = func(rgb: uint32) -> CssValue`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L269)
  A CSS color from a 24-bit RGB value.
- **Ui** · [`export let number = func(value: float64) -> CssValue`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L277)
  A unitless CSS number.
- **Ui** · [`export let percent = func(value: float64) -> CssValue`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L280)
  A CSS percentage.
- **Ui** · [`export const PointerKind = enum (Mouse, Pen, Touch, Other)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L283)
  The device that supplied a pointer event.
- **Ui** · [`export const Modifiers = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L286)
  Tagged `.Immutable`.
- **Ui.Modifiers** · [`export last alt: bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L287)
- **Ui.Modifiers** · [`export last ctrl: bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L288)
- **Ui.Modifiers** · [`export last meta: bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L289)
- **Ui.Modifiers** · [`export last shift: bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L290)
- **Ui.Modifiers** · [`export const init = func(alt: bool, ctrl: bool, meta: bool, shift: bool)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L293)
- **Ui.Modifiers** · [`export override const equals = func(other: class) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L301)
  Equal when every component is equal.
- **Ui.Modifiers** · [`export override const hash_code = func -> uint32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L312)
  Combines every component into a hash that agrees with equals.
- **Ui.Modifiers** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L321)
  Formats the component values.
- **Ui** · [`export const ClickEvent = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L334)
  Tagged `.Immutable`.
- **Ui.ClickEvent** · [`export last button: uint8`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L335)
- **Ui.ClickEvent** · [`export last x: float64`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L336)
- **Ui.ClickEvent** · [`export last y: float64`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L337)
- **Ui.ClickEvent** · [`export last modifiers: Modifiers`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L338)
- **Ui.ClickEvent** · [`export last detail: int32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L339)
- **Ui.ClickEvent** · [`export const init = func(button: uint8, x: float64, y: float64, modifiers: Modifiers, detail: int32)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L342)
- **Ui.ClickEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L351)
  Equal when every component is equal.
- **Ui.ClickEvent** · [`export override const hash_code = func -> uint32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L363)
  Combines every component into a hash that agrees with equals.
- **Ui.ClickEvent** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L373)
  Formats the component values.
- **Ui** · [`export const InputEvent = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L388)
  Tagged `.Immutable`.
- **Ui.InputEvent** · [`export last value: string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L389)
- **Ui.InputEvent** · [`export last checked: bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L390)
- **Ui.InputEvent** · [`export last composing: bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L391)
- **Ui.InputEvent** · [`export const init = func(value: string, checked: bool, composing: bool)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L394)
- **Ui.InputEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L401)
  Equal when every component is equal.
- **Ui.InputEvent** · [`export override const hash_code = func -> uint32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L411)
  Combines every component into a hash that agrees with equals.
- **Ui.InputEvent** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L419)
  Formats the component values.
- **Ui** · [`export const ChangeEvent = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L430)
  Tagged `.Immutable`.
- **Ui.ChangeEvent** · [`export last value: string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L431)
- **Ui.ChangeEvent** · [`export last checked: bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L432)
- **Ui.ChangeEvent** · [`export const init = func(value: string, checked: bool)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L435)
- **Ui.ChangeEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L441)
  Equal when every component is equal.
- **Ui.ChangeEvent** · [`export override const hash_code = func -> uint32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L450)
  Combines every component into a hash that agrees with equals.
- **Ui.ChangeEvent** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L457)
  Formats the component values.
- **Ui** · [`export const SubmitEvent = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L466)
  Tagged `.Immutable`.
- **Ui.SubmitEvent** · [`export last submitter: string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L467)
- **Ui.SubmitEvent** · [`export const init = func(submitter: string)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L470)
- **Ui.SubmitEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L475)
  Equal when every component is equal.
- **Ui.SubmitEvent** · [`export override const hash_code = func -> uint32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L483)
  Combines every component into a hash that agrees with equals.
- **Ui.SubmitEvent** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L489)
  Formats the component values.
- **Ui** · [`export const KeyEvent = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L496)
  Tagged `.Immutable`.
- **Ui.KeyEvent** · [`export last key: string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L497)
- **Ui.KeyEvent** · [`export last code: string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L498)
- **Ui.KeyEvent** · [`export last modifiers: Modifiers`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L499)
- **Ui.KeyEvent** · [`export last repeat: bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L500)
- **Ui.KeyEvent** · [`export const init = func(key: string, code: string, modifiers: Modifiers, repeat: bool)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L503)
- **Ui.KeyEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L511)
  Equal when every component is equal.
- **Ui.KeyEvent** · [`export override const hash_code = func -> uint32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L522)
  Combines every component into a hash that agrees with equals.
- **Ui.KeyEvent** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L532)
  Formats the component values.
- **Ui** · [`export const FocusEvent = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L545)
  Tagged `.Immutable`.
- **Ui.FocusEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L547)
  Every focus event is equal: it carries no data.
- **Ui.FocusEvent** · [`export override const hash_code = func -> uint32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L550)
  A constant, as every focus event is equal.
- **Ui.FocusEvent** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L553)
  Names the event.
- **Ui** · [`export const PointerEvent = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L557)
  Tagged `.Immutable`.
- **Ui.PointerEvent** · [`export last x: float64`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L558)
- **Ui.PointerEvent** · [`export last y: float64`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L559)
- **Ui.PointerEvent** · [`export last button: uint8`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L560)
- **Ui.PointerEvent** · [`export last kind: PointerKind`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L561)
- **Ui.PointerEvent** · [`export last modifiers: Modifiers`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L562)
- **Ui.PointerEvent** · [`export const init = func(x: float64, y: float64, button: uint8, kind: PointerKind, modifiers: Modifiers)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L565)
- **Ui.PointerEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L574)
  Equal when every component is equal.
- **Ui.PointerEvent** · [`export override const hash_code = func -> uint32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L586)
  Combines every component into a hash that agrees with equals.
- **Ui.PointerEvent** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L596)
  Formats the component values.
- **Ui** · [`export const ScrollEvent = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L611)
  Tagged `.Immutable`.
- **Ui.ScrollEvent** · [`export last top: float64`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L612)
- **Ui.ScrollEvent** · [`export last left: float64`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L613)
- **Ui.ScrollEvent** · [`export const init = func(top: float64, left: float64)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L616)
- **Ui.ScrollEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L622)
  Equal when every component is equal.
- **Ui.ScrollEvent** · [`export override const hash_code = func -> uint32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L631)
  Combines every component into a hash that agrees with equals.
- **Ui.ScrollEvent** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L638)
  Formats the component values.
- **Ui** · [`export const ToggleEvent = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L647)
  Tagged `.Immutable`.
- **Ui.ToggleEvent** · [`export last open: bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L648)
- **Ui.ToggleEvent** · [`export const init = func(open: bool)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L651)
- **Ui.ToggleEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L656)
  Equal when every component is equal.
- **Ui.ToggleEvent** · [`export override const hash_code = func -> uint32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L664)
  Combines every component into a hash that agrees with equals.
- **Ui.ToggleEvent** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L670)
  Formats the component values.
- **Ui** · [`export const CloseEvent = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L677)
  Tagged `.Immutable`.
- **Ui.CloseEvent** · [`export last return_value: string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L678)
- **Ui.CloseEvent** · [`export const init = func(return_value: string)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L681)
- **Ui.CloseEvent** · [`export override const equals = func(other: class) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L686)
  Equal when every component is equal.
- **Ui.CloseEvent** · [`export override const hash_code = func -> uint32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L694)
  Combines every component into a hash that agrees with equals.
- **Ui.CloseEvent** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L700)
  Formats the component values.
- **Ui** · [`export const Subscription = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L710)
  Stops one subscriber of a `State`. `close()` may be called any number of times. Tagged `.NotThreadSafe`.
- **Ui.Subscription** · [`export const close = func`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L714)
  Stops the notifications. Later calls do nothing.
- **Ui.Subscription** · [`export const is_open = func -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L719)
  Reports whether the subscriber is still notified.
- **Ui.Subscription** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L722)
  `Subscription(open)` or `Subscription(closed)`.
- **Ui** · [`export const State = class<T>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L745)
  One value of a deeply immutable type, observed by subscribers in one task. `T` must be deeply immutable (E0580). Each accepted `set` or `update` replaces the value at once and notifies every open subscriber once, in subscription order, with the new value, even when it equals the old one, unless the state was built with an `equal` function that reports the two equal. A `set` made while the state is notifying replaces the value and queues its notification, which runs when the current round ends; more than 100 rounds in one notification traps with `state update loop`. Tagged `.NotThreadSafe`.
- **Ui.State** · [`export const init = func(initial: T)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L754)
  A state holding `initial` that notifies on every accepted update.
- **Ui.State** · [`export const get = func -> T`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L760)
  Returns the current value.
- **Ui.State** · [`export const set = func(next: T)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L763)
  Replaces the value and notifies, unless the `equal` function given to `with_equality` reports the old and new values equal.
- **Ui.State** · [`export const update = func(change: func(T) -> T)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L791)
  Calls `change` once with the current value and sets its result. `change` is not retained.
- **Ui.State** · [`export const subscribe = func(listener: func(T) -> void) -> Subscription`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L796)
  Adds a subscriber that is notified after each accepted update until its subscription is closed.
- **Ui.State** · [`export const subscriber_count = func -> int`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L803)
  The number of subscribers whose subscription is open.
- **Ui.State** · [`export const use_equality = func(same: func(T, T) -> bool)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L815)
  Suppresses the notification of an update whose value `same` reports equal to the current one. `same` is retained.
- **Ui.State** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L840)
  `State(` and the value's text `)`.
- **Ui** · [`export let with_equality = func<T>(initial: T, same: func(T, T) -> bool) -> State<T>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L844)
  A state holding `initial` whose updates notify only when `same(old, new)` is false. `same` is retained.
- **Ui** · [`export const Component = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L854)
  A state and the function that renders a view of its value, mounted at most once at a time. Build one with `component`. It renders when it is mounted and after each turn in which its state notified; unmounting closes its subscription and raises its generation. Tagged `.NotThreadSafe`.
- **Ui.Component** · [`export let subscription: Subscription = nil`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L858)
- **Ui.Component** · [`export let children: Component[list] = new`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L860)
- **Ui.Component** · [`export let owner: Root = nil`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L862)
- **Ui.Component** · [`export let dirty: bool = false`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L864)
- **Ui.Component** · [`export let view: View = nil`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L866)
- **Ui.Component** · [`export let reconciled: class = nil`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L870)
  What the root's reconciler keeps of the component's mounted nodes, so that a commit in which neither the component nor a component below it rendered reuses them (`Std.Ui.Internal.Reconcile`).
- **Ui.Component** · [`export let rendered_by: class = nil`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L873)
  The reconciler and pass of the last commit for which the component rendered.
- **Ui.Component** · [`export let rendered_pass: uint64 = 0`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L875)
- **Ui.Component** · [`export let mount_actions: (func(Root) -> void)[list] = new`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L880)
  Called with the root each time the component is mounted, after it subscribes.
- **Ui.Component** · [`export let unmount_actions: (func() -> void)[list] = new`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L883)
  Called each time the component is unmounted, after its children and before its generation rises.
- **Ui.Component** · [`export const init = func(render_view: func() -> View, attach: func(Component) -> Subscription)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L886)
- **Ui.Component** · [`export const generation = func -> uint64`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L892)
  Raised by each unmount; a completion or event that carries an older generation is discarded.
- **Ui.Component** · [`export const is_mounted = func -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L895)
  Reports whether the component is part of a root.
- **Ui.Component** · [`export const render_count = func -> int64`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L898)
  The number of times the component has rendered.
- **Ui.Component** · [`export const current_view = func -> View`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L901)
  The view of the last render, or nil before the first.
- **Ui.Component** · [`export const invalidate = func`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L905)
  Marks the component for rendering at the end of the turn, when it is mounted.
- **Ui.Component** · [`export const render_now = func -> View`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L913)
- **Ui.Component** · [`export const attach_to = func(root: Root)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L923)
- **Ui.Component** · [`export const detach = func`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L935)
- **Ui.Component** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L957)
  `Component(generation N, mounted)` or `Component(generation N)`.
- **Ui** · [`export let component = func<T>(state: State<T>, render: func(T) -> View) -> Component`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L968)
  A component that renders `state`'s value with `render`. `render` is retained, so a capturing function is written `new func`. Rendering should only read and allocate; the compiler does not check that yet.
- **Ui** · [`export let slot = func(child: Component) -> View`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L977)
  A view that embeds `child`. The child renders by itself when its own state changes; the parent's render does not run again for it.
- **Ui** · [`export const RenderFailure = enum (Invalid(Diagnostic), Fault(Error))`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L981)
  A failed commit, as given to a root's render-failure handler. `Fault` means the host failed while applying: the root stops taking events until `reset`.
- **Ui** · [`export const RootEvent = enum (InputOverflow(uint32))`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L984)
  A root-level event: events were dropped while the root was overloaded.
- **Ui** · [`export const Rendered = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L988)
  One component and the view it rendered in a turn. Tagged `.NotThreadSafe`.
- **Ui.Rendered** · [`export last component: Component`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L989)
- **Ui.Rendered** · [`export last view: View`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L990)
- **Ui.Rendered** · [`export const init = func(component: Component, view: View)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L993)
- **Ui.Rendered** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L999)
  `Rendered(` the component `)`.
- **Ui** · [`export const Commit = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1005)
  The renders of one turn, parents before children, sent to the host as one request. A host that reconciles builds the root's tree from `top`: the components that did not render keep their views. Tagged `.NotThreadSafe`.
- **Ui.Commit** · [`export last sequence: uint64`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1006)
- **Ui.Commit** · [`export last rendered: Rendered[list]`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1007)
- **Ui.Commit** · [`export last top: Component`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1009)
  The component the root was mounted with.
- **Ui.Commit** · [`export const init = func(sequence: uint64, rendered: Rendered[list], top: Component)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1012)
- **Ui.Commit** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1019)
  `Commit(` the sequence number and the number of renders `)`.
- **Ui** · [`export let Host = interface`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1025)
  The services a root needs from the document or window that shows it. The web, desktop and model hosts implement it; `mount` takes one.
- **Ui** · [`export const HostStats = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1045)
  What a host holds for one root (budget B-W9): its nodes (the container excluded), installed listeners, registered templates and queued events. A host that keeps no document reports zeros. Tagged `.Immutable`.
- **Ui.HostStats** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1047)
  Every count, by name.
- **Ui.HostStats** · [`export override const equals = func(other: class) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1052)
  Other stats with equal counts.
- **Ui.HostStats** · [`export override const hash_code = func -> uint32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1061)
  Combines the hashes of the counts.
- **Ui** · [`export const Launch = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1100)
  Starts one command run; its only use is to give a run's start function a type of its own. Tagged `.Immutable`.
- **Ui.Launch** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1102)
  `Launch(` the ticket `)`.
- **Ui** · [`export const Ticket = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1108)
  One command run registered with a root. Tagged `.NotThreadSafe`.
- **Ui.Ticket** · [`export let stopped: bool = false`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1109)
- **Ui.Ticket** · [`export const stop = func`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1112)
  Asks the run to cancel, once.
- **Ui.Ticket** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1121)
  `Ticket(` the id `)`.
- **Ui** · [`export const RootStats = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1172)
  Counts that show what a root holds and has done. Tagged `.Immutable`.
- **Ui.RootStats** · [`export last components: int32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1173)
- **Ui.RootStats** · [`export last subscriptions: int32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1174)
- **Ui.RootStats** · [`export last queued: int32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1175)
- **Ui.RootStats** · [`export last turns: uint64`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1176)
- **Ui.RootStats** · [`export last renders: uint64`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1177)
- **Ui.RootStats** · [`export last commits: uint64`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1178)
- **Ui.RootStats** · [`export last dropped: uint64`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1179)
- **Ui.RootStats** · [`export last discarded: uint64`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1180)
- **Ui.RootStats** · [`export const init = func(components: int32, subscriptions: int32, queued: int32, turns: uint64, renders: uint64, commits: uint64, dropped: uint64, discarded: uint64)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1183)
- **Ui.RootStats** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1196)
  Every count, by name.
- **Ui.RootStats** · [`export override const equals = func(other: class) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1202)
  Other stats with equal counts.
- **Ui.RootStats** · [`export override const hash_code = func -> uint32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1210)
  The hash of the counts' text.
- **Ui** · [`export const Root = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1217)
  A mounted component tree and its event loop. One turn takes the next event, calls its handler, renders each component whose state notified, once, parents before children, and commits the renders as one host request. Tagged `.NotThreadSafe`.
- **Ui.Root** · [`export const init = func(host: Host, handle: uint64, top: Component)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1255)
- **Ui.Root** · [`export const on_render_failure = func(handler: func(RenderFailure) -> void)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1266)
  Replaces the handler of failed commits. The default prints the failure and keeps the previous view.
- **Ui.Root** · [`export const on_overflow = func(handler: func(RootEvent) -> void)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1271)
  Sets the handler of `RootEvent.InputOverflow`, delivered before the first event accepted after an overflow.
- **Ui.Root** · [`export const set_queue_limit = func(limit: int)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1277)
  Sets the number of queued events at which the root is overloaded (U-7, default 1,024; at most 65,536).
- **Ui.Root** · [`export const host_handle = func -> uint64`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1285)
  The host's handle of this root.
- **Ui.Root** · [`export const component = func -> Component`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1288)
  The component the root was mounted with.
- **Ui.Root** · [`export const is_faulted = func -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1291)
  Reports whether the root stopped after a host failure.
- **Ui.Root** · [`export const is_closed = func -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1294)
  Reports whether the root was closed.
- **Ui.Root** · [`export const is_overloaded = func -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1297)
  Reports whether events are being dropped because the queue is full.
- **Ui.Root** · [`export const post = func(listener: uint64, target: Component, coalesce: bool, deliver: func() -> void) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1303)
  Queues an event for `listener` of `target`, called by a host. A coalesced event replaces the queued one of the same listener and keeps its place. Over the queue limit an event that cannot be coalesced is dropped and counted, and false is returned. An event whose component unmounted before its turn is discarded.
- **Ui.Root** · [`export const post_overflow = func(dropped: uint32)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1338)
  Queues the notice that the host dropped `dropped` events while the root was overloaded. It is delivered to `on_overflow` before the events posted after it. Called by a host that queues events itself.
- **Ui.Root** · [`export const host_stats = func -> HostStats`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1347)
  The host's counts for this root: nodes, listeners, templates and queued events.
- **Ui.Root** · [`export const turn = func -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1350)
  Runs one turn. Returns false when the root is closed or faulted, or the host has no more events.
- **Ui.Root** · [`export const run = func`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1396)
  Runs turns until the root is closed or faulted, or the host has no more events. A root whose components run commands is run by `Std.Ui.Commands.run` instead: a command started under `run` traps with `a command needs Std.Ui.Commands.run(root)`.
- **Ui.Root** · [`export const begin_commands = func -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1409)
  Marks the root as running commands; false when it already is.
- **Ui.Root** · [`export const next_launch = func -> Ticket`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1419)
  The next run to start under `Std.Ui.Commands.run`, taken off the list, or nil.
- **Ui.Root** · [`export const is_stopped = func -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1430)
  Reports whether the loop of `Std.Ui.Commands.run` should stop: the root is closed or faulted.
- **Ui.Root** · [`export const has_queued = func -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1434)
  Reports whether an event is queued.
- **Ui.Root** · [`export const wait_for_events = func -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1438)
  Waits for host events with `wait`, or with `TaskHost.wait_with` when the host is one.
- **Ui.Root** · [`export const task_host = func -> TaskHost`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1442)
  The host as a `TaskHost`, or nil.
- **Ui.Root** · [`export const stop_commands = func`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1451)
  Asks every run in flight to cancel and forgets the runs not started.
- **Ui.Root** · [`export const end_commands = func`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1460)
  After every command task has finished: applies what the remaining runs reported, outside any turn.
- **Ui.Root** · [`export const set_command_limit = func(limit: int)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1473)
  Sets the number of commands in flight at which `Std.Ui.Commands.Command.run` is rejected (U-10, default 32; at most 1,024).
- **Ui.Root** · [`export const commands_in_flight = func -> int32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1481)
  The number of command runs started and not yet finished, the stopped ones included.
- **Ui.Root** · [`export const stale_completions = func -> uint64`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1484)
  How many command completions were discarded because their generation was old.
- **Ui.Root** · [`export const history = func -> HistoryHost`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1487)
  The host as a `HistoryHost`, or nil when it keeps no history.
- **Ui.Root** · [`export const on_navigation = func(listener: func(string) -> void) -> Subscription`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1496)
  Adds a listener for navigations the program did not make (back, forward, an edited address), which the host reports with `post_navigation`.
- **Ui.Root** · [`export const post_navigation = func(path: string)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1504)
  Queues a navigation to `path`, called by a host. A queued navigation is replaced by a later one, and navigations are never dropped by the queue limit.
- **Ui.Root** · [`export const listens_for_navigation = func -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1524)
  Reports whether a listener added with `on_navigation` is still open, so that a host waits for the document's navigations only for a root that uses them.
- **Ui.Root** · [`export const invalidated = func`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1535)
  Called by `Component.invalidate`.
- **Ui.Root** · [`export const render_all_again = func`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1545)
  Renders every component again, as after a reset. Called during a render, the components render again before the turn commits, so the page never shows the first renders. The router calls it when it learns, as it mounts, that links rendered earlier in the turn used another routing form.
- **Ui.Root** · [`export const request_focus = func(element_id: string)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1554)
  Asks the host to focus the element whose `id` is `element_id` once the current turn has committed. A later request in the same turn replaces it; a host that is not a `FocusHost` ignores it.
- **Ui.Root** · [`export const navigated = func(path: string)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1559)
- **Ui.Root** · [`export const can_launch = func -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1580)
  Reports whether another command may start: fewer than the limit are in flight.
- **Ui.Root** · [`export const launch = func(start: func(Launch, channels.Sender<uint64>) -> void, finish: func(uint64) -> bool, stop: func() -> void) -> uint64`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1585)
  Registers a command run; `launch` starts its task under `Std.Ui.Commands.run`, `finish` applies its completion in a turn, and `stop` asks it to cancel.
- **Ui.Root** · [`export const stop_ticket = func(id: uint64) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1597)
  Asks the run `id` to cancel. A run not started yet is dropped, never completes, and true is returned.
- **Ui.Root** · [`export const complete = func(id: uint64)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1627)
  One turn: the completion of the run `id`.
- **Ui.Root** · [`export const reset = func`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1641)
  Clears a fault: the host empties the root, every component renders again and the root takes events.
- **Ui.Root** · [`export const close = func`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1652)
  Unmounts the component tree and closes the root on the host.
- **Ui.Root** · [`export const stats = func -> RootStats`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1663)
  The root's counts.
- **Ui.Root** · [`export const start = func`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1671)
- **Ui.Root** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1819)
  `Root(handle N)` with its state.
- **Ui** · [`export const Wake = enum (  Events,  Completed(uint64),   Idle )`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1866)
  What a root's `TaskHost.wait_with` saw first.
- **Ui** · [`export let TaskHost = interface`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1883)
  A host that can wait for its own events and for command completions together. A root run by `Std.Ui.Commands.run`, with commands in flight and no event queued, calls `wait_with` instead of `wait`. The host returns `Events` after posting events, or `Completed` with a ticket it received from `completions`, whichever comes first; or `Idle` when it will post nothing until a command completes. A host may open a scope of its own for the wait, for example to race a cancellable host request against the channel, as long as every task it starts has finished when `wait_with` returns.
- **Ui** · [`export let HistoryHost = interface`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1890)
  A host that keeps the history of a document: the router reads and changes the location through it. Paths are absolute (`/parts/7`). The host reports a navigation the program did not make with `root.post_navigation(path)`.
- **Ui** · [`export let FocusHost = interface`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1902)
  A host that can move the keyboard focus to an element of a root, named by its `id`.
- **Ui** · [`export let mount = func(host: Host, target: string, top: Component) -> result.Result<Root>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui.nra#L1909)
  Opens a root on `target` of `host`, renders `top` and commits it. `Err` when the host refuses the target (a second root on one element, more than U-9 roots) or `top` is mounted.
<!-- END SOURCE API -->
