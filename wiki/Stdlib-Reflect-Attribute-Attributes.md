# `Std.Reflect.Attribute.Attributes`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Reflect.Attribute.Attributes`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/reflect/attribute/attributes.nra) defines the shipped declarations: tags as runtime attributes. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source. [Section 20 of the standard library specification](Stdlib-Design#22-stdreflect) describes `Std.Reflect` as a whole.

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Attributes** · [`export let Attribute = model.Attribute`](https://github.com/libneura/neura/blob/main/stdlib/std/reflect/attribute/attributes.nra#L13)
  A tag and its arguments. Since 0.3.0.
- **Attributes** · [`export const AttributeTarget = enum (Type, Field, Variant, Method, Parameter)`](https://github.com/libneura/neura/blob/main/stdlib/std/reflect/attribute/attributes.nra#L17)
  The kind of declaration an attribute was written on. Since 0.3.0.
- **Attributes** · [`export let of_type = func(type: model.TypeDescriptor) -> List<Attribute>`](https://github.com/libneura/neura/blob/main/stdlib/std/reflect/attribute/attributes.nra#L21)
  The tags of a type. Since 0.3.0.
- **Attributes** · [`export let of_field = func(field: model.FieldInfo) -> List<Attribute>`](https://github.com/libneura/neura/blob/main/stdlib/std/reflect/attribute/attributes.nra#L25)
  The tags of a field. Since 0.3.0.
- **Attributes** · [`export let find = func(items: List<Attribute>, tag: string) -> Attribute?`](https://github.com/libneura/neura/blob/main/stdlib/std/reflect/attribute/attributes.nra#L29)
  The first attribute named `tag` among `items`, or nil. Since 0.3.0.
- **Attributes** · [`export let has = func(items: List<Attribute>, tag: string) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/reflect/attribute/attributes.nra#L33)
  Whether `items` has an attribute named `tag`. Since 0.3.0.
- **Attributes** · [`export let serial_name = func(field: model.FieldInfo) -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/reflect/attribute/attributes.nra#L37)
  The wire name of a field: its `.SerialName` argument, or its declared name. Since 0.3.0.
- **Attributes** · [`export let skipped = func(field: model.FieldInfo) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/reflect/attribute/attributes.nra#L50)
  Whether a field is tagged `.Skip`: serializers leave it out. Since 0.3.0.
- **Attributes** · [`export let sensitive = func(field: model.FieldInfo) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/reflect/attribute/attributes.nra#L54)
  Whether a field is tagged `.Sensitive`: serializers write a placeholder instead of its value. Since 0.3.0.
- **Attributes** · [`export let variant_serial_name = func(variant: model.VariantInfo) -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/reflect/attribute/attributes.nra#L59)
  The wire name of a variant: its `.SerialName` argument, or its declared name. Since 0.3.0.
- **Attributes** · [`export let type_serial_name = func(type: model.TypeDescriptor) -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/reflect/attribute/attributes.nra#L63)
  The name of a type in a schema: its `.SerialName` argument, or its qualified name. Since 0.3.0.
- **Attributes** · [`export let type_sensitive = func(type: model.TypeDescriptor) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/reflect/attribute/attributes.nra#L67)
  Whether a type is tagged `.Sensitive`: serializers write a placeholder for every value of it. Since 0.3.0.
- **Attributes** · [`export let written = func(field: model.FieldInfo) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/reflect/attribute/attributes.nra#L73)
  Whether serializers write a field at all: it is exported, a Variant can hold its value, and it is not tagged `.Skip`. Since 0.3.0.
- **Attributes** · [`export let required = func(field: model.FieldInfo) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/reflect/attribute/attributes.nra#L83)
  Whether a serializer requires a field's member. When the field feeds a parameter of the constructor that decoding calls (`decoding_constructor`), the member is required exactly when that parameter is not optional and has no default (`ParamInfo.has_default`): the argument replaces a field initializer, so the field's own value at its declaration does not count. Any other written field's member is required when its type is not optional and it has no value at its declaration (`FieldInfo.has_default`: a field initializer or a header component's default). `JsonBridge` fails on a missing required member and `SchemaBuilder` lists it as required; every other member may be missing. Since 0.3.1.
- **Attributes** · [`export let decoding_constructor = func(type: model.TypeDescriptor) -> model.ConstructorInfo?`](https://github.com/libneura/neura/blob/main/stdlib/std/reflect/attribute/attributes.nra#L104)
  The constructor through which decoding builds an object of `type`: the first exported constructor whose parameters are all named after fields of the same types (a record's, a header's, or a written `init`'s that names the fields), or nil when decoding calls a constructor without parameters and sets every member. Since 0.3.1.
<!-- END SOURCE API -->
