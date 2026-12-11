#pragma once

#include "ir.hpp"

namespace neura {

// A concrete, acyclic JSON schema. A slot refers to another shape by its
// index, including when the same record occurs in several members.
struct CodecSlot {
    SymbolId symbol = no_symbol;
    std::string name;
    std::string wire;
    std::size_t shape{};
    // A record field of type T? (one layer) or T?? (two), whose shape is
    // T's (Types.md, JSON codecs).
    bool optional{};
    bool twice{};
    // A record component with a default (field.default): a missing member
    // takes the default as construction evaluates it (Types.md, Deriving a
    // JSON codec).
    bool defaulted{};
    // An optional component whose default is not nil: an absent value is
    // written as null, which decodes to nil, since a missing member would
    // decode to the default.
    bool null_when_absent{};
};

struct CodecVariant {
    SymbolId symbol = no_symbol;
    std::string name;
    std::string wire;
    bool named{};
    std::vector<CodecSlot> slots;
};

struct CodecShape {
    IrType type;
    std::string spelling;
    std::vector<CodecSlot> slots;
    std::vector<CodecVariant> variants;
};

// Ordinary Neura declarations. The lowering pass binds the type/module
// names in these declarations to the symbols that produced the schema.
std::string json_codec_declaration(std::string_view module, const std::vector<CodecShape>& shapes);

}
