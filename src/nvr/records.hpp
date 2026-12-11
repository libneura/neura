#pragma once

#include "image.hpp"

#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace neura::nvr {

// The RECD section (NVR 1.17, docs/runtime/NVR.md, Record descriptors): the
// records of the image, each with its components, and the places that hold
// one: a set of frame slots, layout fields, aggregate components or
// globals, named word by word. A record is stored as the words of its
// components, so the section is the only part of an image that says which
// words form one record. It is metadata: nothing executes from it, and an
// image runs the same without it. When an image of minor version 1.17 has
// the section, the loader checks it against the words it describes and
// refuses an image whose descriptors do not match.
inline constexpr std::array<char, 4> record_descriptors_tag{'R', 'E', 'C', 'D'};
inline constexpr std::uint32_t record_descriptors_version = 1;

enum class RecordComponentKind : std::uint8_t {
    // Words of the listed types: a scalar, a reference, a tuple or an enum.
    Words = 0,
    // A record held inline: the words of record `record`.
    Record = 1,
    // A `T?` of a record: a tag word of type `types[0]` and the record's
    // words, at the positions `words` lists among the component's own.
    OptionalRecord = 2,
};

struct RecordComponent {
    std::string name;
    RecordComponentKind kind = RecordComponentKind::Words;
    std::vector<std::uint32_t> types;
    std::uint32_t record = 0;
    // For OptionalRecord: the position of the tag word, then of each of the
    // record's words in its order, among the component's words.
    std::vector<std::uint32_t> words;

    bool operator==(const RecordComponent&) const = default;
};

struct RecordDescriptor {
    std::string name;
    std::vector<RecordComponent> components;

    bool operator==(const RecordDescriptor&) const = default;
};

enum class RecordPlace : std::uint8_t { Slot = 0, Field = 1, Element = 2, Global = 3 };

// `owner` is a function for a slot, a layout for a field, the element type
// of an array or list for an element, and zero for a global; `words` are the
// indices of the words that hold the record, in the record's word order,
// after the tag word's index for an optional placement.
struct RecordPlacement {
    RecordPlace place = RecordPlace::Slot;
    std::uint32_t owner = 0;
    std::vector<std::uint32_t> words;
    std::uint32_t record = 0;
    bool optional = false;

    auto operator<=>(const RecordPlacement&) const = default;
};

struct RecordDescriptors {
    std::vector<RecordDescriptor> records;
    // In ascending order of place, owner and word indices.
    std::vector<RecordPlacement> placements;

    bool operator==(const RecordDescriptors&) const = default;
};

RawSection encode_record_descriptors(const RecordDescriptors& descriptors);
// The descriptors of the image's RECD section, or nothing when it has none.
// Throws std::invalid_argument when the section's bytes are malformed.
std::optional<RecordDescriptors> decode_record_descriptors(const Image& image);
// Why the descriptors do not describe the image's words, or nothing when
// they do. Each reason is one of the loader's named refusals.
std::optional<std::string> record_descriptor_refusal(const Image& image, const RecordDescriptors& descriptors);
// The word types of record `record` in its word order, nested records and
// tags included. Requires descriptors that record_descriptor_refusal accepts.
std::vector<std::uint32_t> record_word_types(const RecordDescriptors& descriptors, std::uint32_t record);

} // namespace neura::nvr
