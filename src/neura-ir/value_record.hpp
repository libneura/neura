#pragma once

#include "ir.hpp"
#include "attributes.hpp"
#include "nominal.hpp"

#include <string>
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

// The parts of an inline aggregate: a tuple's elements, a record's
// components; nothing for any other type.
inline std::vector<IrType> aggregate_parts(const IrProgram& program, const IrType& type) {
    if (type.kind == TypeKind::Tuple) return type.arguments;
    if (type.kind == TypeKind::Record) return record_component_types(program, type);
    return {};
}

inline bool is_aggregate(const IrType& type) {
    return type.kind == TypeKind::Tuple || type.kind == TypeKind::Record;
}

// The record's qualified name, as the runtime writes a class's: the names
// of its enclosing modules and classes, then its own, joined by '.'.
std::string record_qualified_name(const IrProgram& program, SymbolId record);

// specialize(), once the optional instances are known: a record that holds
// itself inline, through its components, tuples and optionals (`T?` is
// never boxed) with no payload enum between, has no finite layout (E0448).
// The containment graph is that of the specialized program, so each
// instance of a generic record is checked on its own.
void check_record_containment(const IrProgram& program);

// specialize(): after typeof and reflection are expanded, a record's
// construction becomes a Tuple of the record type, a component read a
// Project of its position, and each record method a static function of the
// record whose first parameter, `$instance`, is the record, called
// directly. Runs once; a second run changes nothing.
void erase_value_records(IrProgram& program);

} // namespace neura
