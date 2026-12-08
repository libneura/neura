# `Std.Ui.Forms`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Ui.Forms`. Its [source](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Ui.Forms`](#exported-declarations)
- [State and components](https://github.com/Kayyo321/neura/blob/main/docs/apps/Components.md#forms-and-controls)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Forms** · [`export const FieldState = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L15)
  What a field shows: the draft, whether the person has left it or submitted the form (`touched`), and the parse error's message when the draft is not valid. Tagged `.Immutable`.
- **Forms.FieldState** · [`export last draft: string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L16)
- **Forms.FieldState** · [`export last touched: bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L17)
- **Forms.FieldState** · [`export last valid: bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L18)
- **Forms.FieldState** · [`export last message: string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L19)
- **Forms.FieldState** · [`export const init = func(draft: string, touched: bool, valid: bool, message: string)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L22)
- **Forms.FieldState** · [`export const shows_error = func -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L30)
  Reports whether the field shows its error: it is touched and not valid.
- **Forms.FieldState** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L33)
  `FieldState(` the draft, and `touched` and the message when they apply `)`.
- **Forms.FieldState** · [`export override const equals = func(other: class) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L45)
  Another state with equal fields.
- **Forms.FieldState** · [`export override const hash_code = func -> uint32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L53)
  Combines the hashes of the fields.
- **Forms** · [`export let Validated = interface`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L58)
  What a form needs from each of its fields, whatever its value type.
- **Forms** · [`export const Field = class<T> implements Validated`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L71)
  One input: an element `id`, a label, the draft in a `ui.State<FieldState>`, and `parse`, which turns the draft into a `T` or an error whose message the field shows. `parse` runs on every change of the draft and must not keep state. Tagged `.NotThreadSafe`.
- **Forms.Field** · [`export last state: ui.State<FieldState>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L77)
  The field's state, which its control renders.
- **Forms.Field** · [`export const init = func(id: string, label: string, initial: string, parse: func(string) -> result.Result<T>)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L81)
  A field whose element has the `id` `id` (letters, digits, `-` and `_`), labelled `label`, starting with the draft `initial`. `parse` is retained.
- **Forms.Field** · [`export const element_id = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L91)
- **Forms.Field** · [`export const label = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L94)
  The label text.
- **Forms.Field** · [`export const draft = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L97)
  The current draft.
- **Forms.Field** · [`export const set_draft = func(text: string)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L100)
  Replaces the draft, as typing does; the field keeps whether it was touched.
- **Forms.Field** · [`export const touch = func`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L105)
  Marks the field touched, as leaving it does, so that it shows its error.
- **Forms.Field** · [`export const value = func -> result.Result<T>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L112)
  The draft parsed: `Ok` with the value, or the parse error.
- **Forms.Field** · [`export const validate = func -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L117)
- **Forms.Field** · [`export const reset = func`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L122)
- **Forms.Field** · [`export const on_input = func -> func(ui.InputEvent) -> void`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L127)
  A handler for the element's `input` event: it sets the draft to the element's value.
- **Forms.Field** · [`export const on_change = func -> func(ui.ChangeEvent) -> void`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L135)
  A handler for the element's `change` event (a `select`): it sets the draft and touches the field.
- **Forms.Field** · [`export const on_blur = func -> func(ui.FocusEvent) -> void`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L144)
  A handler for the element's `blur` event: it touches the field.
- **Forms.Field** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L164)
  `Field(` the id and the state `)`.
- **Forms** · [`export const FormState = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L170)
  What a form has done: the submits attempted, those that were valid, and the `id` of the first invalid field of the last attempt (empty when it was valid or none was made). Tagged `.Immutable`.
- **Forms.FormState** · [`export last attempts: int32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L171)
- **Forms.FormState** · [`export last submitted: int32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L172)
- **Forms.FormState** · [`export last first_invalid: string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L173)
- **Forms.FormState** · [`export const init = func(attempts: int32, submitted: int32, first_invalid: string)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L176)
- **Forms.FormState** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L183)
  `FormState(` the counts and the first invalid field `)`.
- **Forms.FormState** · [`export override const equals = func(other: class) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L188)
  Another state with equal fields.
- **Forms.FormState** · [`export override const hash_code = func -> uint32`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L196)
  Combines the hashes of the fields.
- **Forms** · [`export const Form = class`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L204)
  Fields that are submitted together. `submit` validates every field, so each shows its error, and either calls the submit action or asks the root of the form's component to focus the first invalid field after the turn's commit. Tagged `.NotThreadSafe`.
- **Forms.Form** · [`export last state: ui.State<FormState> = new ui.State<FormState>(new FormState(0, 0, ""))`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L208)
  What the form has done.
- **Forms.Form** · [`export const add = func(field: Validated)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L211)
  Adds a field, after the ones added before; the first invalid field in this order gets the focus.
- **Forms.Form** · [`export const bind = func(component: ui.Component)`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L216)
  The component whose root moves the focus. `Std.Ui.Controls.form` binds it.
- **Forms.Form** · [`export const submit = func(action: func() -> void) -> bool`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L223)
  Validates every field. When all are valid it records a submit and calls `action`; otherwise it records the first invalid field and asks for the focus to move there. Returns whether the form was valid.
- **Forms.Form** · [`export const on_submit = func(action: func() -> void) -> func(ui.SubmitEvent) -> void`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L247)
  A handler for the form element's `submit` event, bound with `on:submit.prevent_default`. `action` is retained and runs when the form is valid.
- **Forms.Form** · [`export const reset = func`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L255)
  Resets every field and the counts.
- **Forms.Form** · [`export const field_count = func -> int`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L263)
  The number of fields.
- **Forms.Form** · [`export override const to_string = func -> string`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L266)
  `Form(` the number of fields and the state `)`.
- **Forms** · [`export let any_text = func -> func(string) -> result.Result<string>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L271)
  A parser that accepts any text as it is.
- **Forms** · [`export let required_text = func(message: string) -> func(string) -> result.Result<string>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L275)
  A parser that accepts text with something other than spaces, trimmed; otherwise `message`.
- **Forms** · [`export let integer = func(min: int64, max: int64, message: string) -> func(string) -> result.Result<int64>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L286)
  A parser of a whole decimal number from `min` to `max`, with optional spaces around it; otherwise `message`.
- **Forms** · [`export let email = func(message: string) -> func(string) -> result.Result<string>`](https://github.com/Kayyo321/neura/blob/main/stdlib/std/ui/forms.nra#L326)
  A parser of an e-mail address by its shape only: one `@` with text before it, a domain after it with a dot inside, and no spaces; trimmed. Otherwise `message`. Whether the address exists is for the server to find out.
<!-- END SOURCE API -->

## Detailed contracts

- `Field<T>` keeps a draft, whether it is touched, and the parse error's message in a `ui.State<FieldState>`; `Form` validates every field on submit and asks the root to focus the first invalid one.
- The parsers `any_text`, `required_text`, `integer` and `email` are ordinary functions; `email` checks the shape of an address only.
- Task safety: fields and forms belong to the task that made them.
