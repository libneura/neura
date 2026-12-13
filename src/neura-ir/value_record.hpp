#pragma once

#include "ir.hpp"
#include "attributes.hpp"
#include "nominal.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace neura {

// Value records (docs/lang/Types.md, Records). A record is declared as a
// class symbol that carries the class.record attribute, so that its
// components (fields), methods, static members and interfaces are found as
// a class's are; its values have the type kind Record, never Object. A
// record value is its components' words, wherever it is held, laid out as
// the tuple of its component types (value_layout.hpp); its type stays
// nominal to the end, since a record may name itself through a reference
// (a list of itself, a function taking itself) and no tuple type could be
// written for it.

inline bool is_record_type(const IrType& type) { return type.kind == TypeKind::Record; }

// Whether `symbol` declares a value record.
inline bool record_declaration(const IrProgram& program, SymbolId symbol) {
    return symbol < program.symbols.size() && program.symbols[symbol].kind == SymbolKind::Class &&
           has_attribute(program.symbols[symbol], AttributeId::ClassRecord);
}

// The component fields of record `record`, in declaration order: its
// instance fields. A record has no instance field outside its header.
inline std::vector<SymbolId> record_fields(const IrProgram& program, SymbolId record) {
    std::vector<SymbolId> result;
    for (SymbolId id = 0; id < program.symbols.size(); ++id) {
        const auto& item = program.symbols[id];
        if (item.kind == SymbolKind::Field && item.owner == record) result.push_back(id);
    }
    return result;
}

// The types of the components of the record type `type`, in declaration
// order, with its type arguments substituted.
inline std::vector<IrType> record_component_types(const IrProgram& program, const IrType& type) {
    std::vector<IrType> result;
    if (type.symbol >= program.symbols.size()) return result;
    const auto& generics = program.symbols[type.symbol].generics;
    for (const auto field : record_fields(program, type.symbol))
        result.push_back(substitute_type(program.symbols[field].type, generics, type.arguments));
    return result;
}

// The position of component field `field` among its record's components.
inline std::size_t record_component_index(const IrProgram& program, SymbolId field) {
    const auto fields = record_fields(program, program.symbols[field].owner);
    return static_cast<std::size_t>(std::ranges::find(fields, field) - fields.begin());
}

// The key type fixes the number of entries. A table stores only values,
// including when a key is a variant with payloads.
inline std::size_t table_size(const IrProgram& program, const IrType& key) {
    if (key.kind == TypeKind::Bool) return 2;
    if (key.kind != TypeKind::Enum || key.symbol >= program.symbols.size()) return 0;
    return static_cast<std::size_t>(std::ranges::count_if(program.symbols, [&](const IrSymbol& item) {
        return item.owner == key.symbol && item.kind == SymbolKind::Variant;
    }));
}

// The parts of an inline aggregate: a tuple's elements, a record's
// components or a table's entries; nothing for any other type.
inline std::vector<IrType> aggregate_parts(const IrProgram& program, const IrType& type) {
    if (type.kind == TypeKind::Tuple) return type.arguments;
    if (type.kind == TypeKind::Record) return record_component_types(program, type);
    if (type.kind == TypeKind::Table && type.arguments.size() == 2)
        return std::vector<IrType>(table_size(program, type.arguments[0]), type.arguments[1]);
    return {};
}

inline bool is_aggregate(const IrType& type) {
    return type.kind == TypeKind::Tuple || type.kind == TypeKind::Record || type.kind == TypeKind::Table;
}

// Anonymous records (Types.md, Anonymous records). `record (x: A, y: B)` is
// the instance at <A, B> of one generic record per set of field names,
// declared in a file of its own: `record (x, y)`, whose components `x: $x`
// and `y: $y` are in canonical order, by name. Its name, its file and
// everything in them depend on the names only, so every compilation that
// writes the same names declares the same file, and linking pairs them.
inline constexpr std::string_view anonymous_record_prefix = "record (";
inline constexpr std::string_view anonymous_record_file_prefix = "<anonymous record ";

// Whether `name` is the name of an anonymous record's generic record,
// `record (x, y)`, as against an instance's text `record (x: A, y: B)`.
bool anonymous_record_name(std::string_view name);

// The field names of the generic record `record (x, y)`, in canonical order.
std::vector<std::string> anonymous_record_fields(std::string_view name);

// The text of the anonymous record type whose generic record is `name` and
// whose type arguments are spelled `arguments`: `record (x: A, y: B)`, the
// type syntax with the fields in canonical order (Types.md, Anonymous
// records). A message, typeof, a default to_string and reflection name an
// anonymous record type by it.
std::string anonymous_record_text(std::string_view name, const std::vector<std::string>& arguments);

// The record's qualified name, as the runtime writes a class's: the names
// of its enclosing modules and classes, then its own, joined by '.'.
std::string record_qualified_name(const IrProgram& program, SymbolId record);

// specialize(), once the optional instances are known: a record that holds
// itself inline, through its components, tuples and optionals (`T?` is
// never boxed) with no payload enum between, has no finite layout (E0448).
// The containment graph is that of the specialized program, so each
// instance of a generic record is checked on its own.
void check_record_containment(const IrProgram& program);

// specialize(), before any instance is made: a generic record that holds
// itself inline whatever its type arguments, through the types its
// declaration writes, is E0448 at its declaration, used or not. A type
// parameter holds nothing here; a cycle that its argument closes passes
// through a record that writes it, whose declaration or instance this or
// check_record_containment reports.
void check_generic_record_containment(const IrProgram& program);

// specialize(): after typeof and reflection are expanded, a record's
// construction becomes a Tuple of the record type, a component read a
// Project of its position, and each record method a static function of the
// record whose first parameter, `$instance`, is the record, called
// directly. Runs once; a second run changes nothing.
void erase_value_records(IrProgram& program);

} // namespace neura
