#pragma once

#include "containment.hpp"

#include <cstddef>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace neura {

// How a value of a type is stored wherever the program keeps it: a frame
// slot, a parameter, a result, a field, a global, a closure capture or an
// element of an array or list (docs/Backend.md, "Values are words";
// docs/design/Storage030.md, "Inline tuples and payload enums").
//
// Every stage that loads, stores, copies, passes, returns, boxes, compares
// or names a value asks this layout instead of testing the type's kind, so a
// new kind of several-word value is added here and nowhere else.
struct ValueLayout {
    enum class Form {
        // One word: a scalar, a fieldless enum, or a reference.
        Word,
        // A tuple: its elements' words in order, a nested value flattened in
        // place.
        Tuple,
        // A payload enum: a uint32 tag, then its payload words pooled by word
        // type. Each variant uses the first words of each type in payload
        // order; a word that a variant does not use holds zero or nil.
        Enum,
        // Tag, scalar encoding, text, and root reference.
        Any,
    };

    Form form = Form::Word;
    // The type of each word: never a tuple or another several-word value.
    // A pooled word has the type of its first use.
    std::vector<IrType> words;
    // Whether each word holds a `char` in every value that uses it: a char
    // shares the uint32 pool, whose type is its first use's, so `words`
    // does not say (the image's NAME marker, docs/runtime/NVR.md, Names).
    std::vector<bool> characters;
    // The types this value holds directly: a tuple's elements, or every
    // payload of every variant of an enum, in declaration order.
    std::vector<IrType> parts;
    // For a tuple, the positions among `words` of each element's words.
    std::vector<std::vector<std::size_t>> elements;
    // For an enum, its variants in ordinal order, and for each variant the
    // positions among `words` of each payload's words. The tag is word 0.
    std::vector<SymbolId> variants;
    std::vector<std::vector<std::vector<std::size_t>>> payloads;
    // The name of each word after the value's own name: "" for one word,
    // ".0", ".1.0" and so on for a tuple, ".tag" and ".Some.0" for an enum
    // (a pooled word lists each use, as in ".Ok.0|Err.0.tag"). The tag of the
    // library's Optional enum is ".$optional.tag" and the first word of an
    // `any` is ".$any.tag": names for tools (the image's NAME section) that
    // mark where one value of that kind begins.
    std::vector<std::string> suffixes;

    // Stored as its words and boxed where the runtime carries one word. A
    // tuple of one word is inline too: it is boxed at those boundaries.
    bool inline_value() const { return form != Form::Word; }
    std::size_t size() const { return words.size(); }
};

// The layouts of a specialized program's value types. The program must not
// gain or lose symbols while this object is in use.
class ValueLayouts {
public:
    // Each payload that recursive_payloads names (one whose type holds its
    // own enum by value) is one box word, a reference to a heap object that
    // holds the payload's value words, so every enum has a finite layout
    // (docs/lang/Types.md, "Recursive enums").
    explicit ValueLayouts(const IrProgram& program);

    // True when a value of `type` is stored as value words rather than as
    // one word (ValueLayout::inline_value): a tuple or a payload enum.
    bool inline_value(const IrType& type) const;

    // The value words a value of `type` occupies: one for a type that is not
    // inline. The count saturates at 2^32, so a hostile type cannot overflow
    // it.
    std::size_t value_words(const IrType& type);

    // The layout of `type`. A caller checks value_words against the inline
    // limit first; the layout of a larger type is never built. Throws E0802
    // for a tuple without elements.
    const ValueLayout& layout(const IrType& type, const Span& where);

    // The variants of an enum, in ordinal order.
    const std::vector<SymbolId>& variants(SymbolId enumeration) const;

    // True when payload `payload` of `variant` is stored as a box word.
    bool boxed(SymbolId variant, std::size_t payload) const;

    // The pool of a word's type: two words share a pool exactly when they
    // have the same NVR type, except that a collection of inline values of
    // two or more words is pooled by its element type.
    std::string word_key(const IrType& word);

private:
    using Counts = std::vector<std::pair<std::string, std::size_t>>;
    Counts counts(const IrType& type);
    void enter(SymbolId enumeration);
    ValueLayout build(const IrType& type, const Span& where);
    // Whether the enum instance `symbol` is an instance of the library's
    // Optional, by the compiler's own record of its instances.
    bool library_optional(SymbolId symbol);

    const IrProgram& program_;
    IrType any_reference_{TypeKind::Object, "class", no_symbol, {}};
    std::map<SymbolId, std::vector<SymbolId>> variants_;
    std::set<SymbolId> payload_enums_;
    std::optional<std::set<SymbolId>> optional_instances_;
    std::map<SymbolId, Counts> enum_counts_;
    std::map<std::string, ValueLayout> layouts_;
    std::set<SymbolId> active_;
    std::set<RecursivePayload> boxed_;
};

// The word that stands for a boxed payload of type `payload`: a reference to
// the heap object that holds the payload's value words. It is an object type
// with no symbol, named "$box", whose one argument is the payload type, so no
// class type is ever equal to it.
IrType box_word(const IrType& payload);

// The payload type of a box word, or nullptr for any other type.
const IrType* boxed_payload(const IrType& word);

// A key that identifies an IR type exactly.
std::string type_identity(const IrType& type);

// True when a value of `type` is stored as value words; for a caller that
// does not keep a ValueLayouts. It scans the program's symbols for an enum.
bool inline_value(const IrProgram& program, const IrType& type);

} // namespace neura
