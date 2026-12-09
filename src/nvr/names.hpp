#pragma once

#include "image.hpp"

#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace neura::nvr {

// The optional NAME section (docs/runtime/NVR.md, Names): source names of
// functions, layouts, fields, globals, and frame slots, for tools. Like the
// source map it is provenance only: runtimes ignore it, and nothing about an
// image's behavior may be inferred from it.
struct Names {
    std::vector<std::string> functions;
    std::vector<std::string> layouts;
    // By layout, then field.
    std::vector<std::vector<std::string>> fields;
    std::vector<std::string> globals;
    // By function, then slot.
    std::vector<std::vector<std::string>> slots;
};

inline constexpr std::array<char, 4> names_tag{'N', 'A', 'M', 'E'};
// The suffix of the name of a word that holds a `char`, a code point
// (NVR 1.15, char_names_minor_version).
inline constexpr std::string_view char_name_marker = ".$char";
// The suffix of the name of a word that holds an array or list whose
// elements, through any nesting of arrays and lists, are `char`, or are
// tuples with `char` words: `.$chars`, or `.$chars@0,2` naming those words
// of the tuple (NVR 1.15).
inline constexpr std::string_view char_elements_marker = ".$chars";

RawSection encode_names(const Names& names);

// A code point as a character literal for tools, `'a'`, with the escape
// of a literal for a control, a bidi or format character, a combining mark
// and the like, `'\u{202E}'`, so that the text cannot reorder or hide what
// is around it. A value that is not a scalar value gives nothing.
std::optional<std::string> character_literal(std::uint32_t code);
// Whether a name marks a word that holds a `char` (from NVR 1.15).
bool marks_character(const Image& image, std::string_view name);
// The name without a char marker of either kind.
std::string_view unmarked_name(std::string_view name);
// The names of an image that has a well-formed NAME section.
std::optional<Names> decode_names(const Image& image);

// The optional GETR section (docs/runtime/NVR.md, Getter reads): the fields
// that a program reads through a getter, each as a layout and the index of
// the field's first word. Like NAME it is written for tools only; execution
// never reads it. The loader validates a version-1 section and keeps any
// other version as opaque bytes.
inline constexpr std::array<char, 4> getter_reads_tag{'G', 'E', 'T', 'R'};
inline constexpr std::uint32_t getter_reads_version = 1;

struct FieldWord {
    std::uint32_t layout = 0;
    std::uint32_t field = 0;
    auto operator<=>(const FieldWord&) const = default;
};

// `fields` must be nonempty, strictly ascending and name fields of the image.
RawSection encode_getter_reads(const std::vector<FieldWord>& fields);
// The fields of the image's version-1 GETR section, or nothing when the
// image has no such section.
std::optional<std::vector<FieldWord>> decode_getter_reads(const Image& image);

} // namespace neura::nvr
