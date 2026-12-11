#include "records.hpp"

#include "format.hpp"

#include <algorithm>
#include <set>
#include <stdexcept>
#include <tuple>

namespace neura::nvr {
namespace {

// A record never holds more words than an image can address in one place.
constexpr std::size_t max_record_words = std::size_t{1} << 20;

class Reader {
public:
    explicit Reader(const std::vector<std::uint8_t>& bytes) : bytes_(bytes) {}
    bool done() const { return position_ == bytes_.size(); }
    std::size_t remaining() const { return bytes_.size() - position_; }
    std::uint8_t u8() {
        if (remaining() < 1) throw std::invalid_argument("RECD: the section ends early");
        return bytes_[position_++];
    }
    std::uint32_t u32() {
        if (remaining() < 4) throw std::invalid_argument("RECD: the section ends early");
        std::uint32_t value = 0;
        for (int i = 0; i < 4; ++i) value |= std::uint32_t{bytes_[position_++]} << (8 * i);
        return value;
    }
    // A count of items of at least `size` bytes each.
    std::uint32_t count(std::size_t size) {
        const auto value = u32();
        if (std::uint64_t{value} * size > remaining()) throw std::invalid_argument("RECD: a count runs past the section");
        return value;
    }
    std::vector<std::uint32_t> words() {
        const auto length = count(4);
        std::vector<std::uint32_t> result;
        result.reserve(length);
        for (std::uint32_t i = 0; i < length; ++i) result.push_back(u32());
        return result;
    }
    std::string text() {
        const auto length = count(1);
        std::string result(bytes_.begin() + static_cast<std::ptrdiff_t>(position_),
                           bytes_.begin() + static_cast<std::ptrdiff_t>(position_ + length));
        position_ += length;
        return result;
    }

private:
    const std::vector<std::uint8_t>& bytes_;
    std::size_t position_ = 0;
};

void put(std::vector<std::uint8_t>& bytes, std::uint32_t value) {
    for (int i = 0; i < 4; ++i) bytes.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
}

void put(std::vector<std::uint8_t>& bytes, const std::vector<std::uint32_t>& words) {
    put(bytes, static_cast<std::uint32_t>(words.size()));
    for (const auto word : words) put(bytes, word);
}

void put(std::vector<std::uint8_t>& bytes, const std::string& text) {
    put(bytes, static_cast<std::uint32_t>(text.size()));
    bytes.insert(bytes.end(), text.begin(), text.end());
}

bool tag_word(const Image& image, std::uint32_t type) {
    return type < image.types.size() && image.types[type].kind == TypeKind::Unsigned && image.types[type].width == 32;
}

} // namespace

RawSection encode_record_descriptors(const RecordDescriptors& descriptors) {
    std::vector<std::uint8_t> bytes;
    put(bytes, record_descriptors_version);
    put(bytes, static_cast<std::uint32_t>(descriptors.records.size()));
    for (const auto& record : descriptors.records) {
        put(bytes, record.name);
        put(bytes, static_cast<std::uint32_t>(record.components.size()));
        for (const auto& component : record.components) {
            put(bytes, component.name);
            bytes.push_back(static_cast<std::uint8_t>(component.kind));
            switch (component.kind) {
            case RecordComponentKind::Words:
                put(bytes, static_cast<std::uint32_t>(component.types.size()));
                for (const auto type : component.types) put(bytes, type);
                break;
            case RecordComponentKind::Record: put(bytes, component.record); break;
            case RecordComponentKind::OptionalRecord:
                put(bytes, component.types.empty() ? 0 : component.types.front());
                put(bytes, component.record);
                put(bytes, component.words);
                break;
            }
        }
    }
    put(bytes, static_cast<std::uint32_t>(descriptors.placements.size()));
    for (const auto& placement : descriptors.placements) {
        bytes.push_back(static_cast<std::uint8_t>(placement.place));
        put(bytes, placement.owner);
        put(bytes, placement.record);
        bytes.push_back(placement.optional ? 1 : 0);
        put(bytes, placement.words);
    }
    return {record_descriptors_tag, std::move(bytes)};
}

std::optional<RecordDescriptors> decode_record_descriptors(const Image& image) {
    const RawSection* section = nullptr;
    for (const auto& raw : image.other_sections)
        if (raw.tag == record_descriptors_tag) section = &raw;
    if (section == nullptr) return std::nullopt;
    Reader in(section->data);
    if (in.u32() != record_descriptors_version) throw std::invalid_argument("RECD: unsupported section version");
    RecordDescriptors result;
    const auto records = in.count(8);
    for (std::uint32_t r = 0; r < records; ++r) {
        RecordDescriptor record;
        record.name = in.text();
        const auto components = in.count(6);
        for (std::uint32_t c = 0; c < components; ++c) {
            RecordComponent component;
            component.name = in.text();
            const auto kind = in.u8();
            if (kind > static_cast<std::uint8_t>(RecordComponentKind::OptionalRecord))
                throw std::invalid_argument("RECD: unknown component kind");
            component.kind = static_cast<RecordComponentKind>(kind);
            switch (component.kind) {
            case RecordComponentKind::Words: component.types = in.words(); break;
            case RecordComponentKind::Record: component.record = in.u32(); break;
            case RecordComponentKind::OptionalRecord:
                component.types.push_back(in.u32());
                component.record = in.u32();
                component.words = in.words();
                break;
            }
            record.components.push_back(std::move(component));
        }
        result.records.push_back(std::move(record));
    }
    const auto placements = in.count(14);
    for (std::uint32_t p = 0; p < placements; ++p) {
        RecordPlacement placement;
        const auto place = in.u8();
        if (place > static_cast<std::uint8_t>(RecordPlace::Global)) throw std::invalid_argument("RECD: unknown place");
        placement.place = static_cast<RecordPlace>(place);
        placement.owner = in.u32();
        placement.record = in.u32();
        const auto optional = in.u8();
        if (optional > 1) throw std::invalid_argument("RECD: an optional flag is neither 0 nor 1");
        placement.optional = optional == 1;
        placement.words = in.words();
        result.placements.push_back(placement);
    }
    if (!in.done()) throw std::invalid_argument("RECD: bytes after the last placement");
    return result;
}

std::vector<std::uint32_t> record_word_types(const RecordDescriptors& descriptors, std::uint32_t record) {
    std::vector<std::uint32_t> words;
    for (const auto& component : descriptors.records.at(record).components) {
        if (component.kind == RecordComponentKind::Words) {
            words.insert(words.end(), component.types.begin(), component.types.end());
        } else if (component.kind == RecordComponentKind::Record) {
            const auto nested = record_word_types(descriptors, component.record);
            words.insert(words.end(), nested.begin(), nested.end());
        } else {
            // The tag and the record's words, each at its listed position.
            const auto nested = record_word_types(descriptors, component.record);
            std::vector<std::uint32_t> own(nested.size() + 1);
            own.at(component.words.at(0)) = component.types.front();
            for (std::size_t k = 0; k < nested.size(); ++k) own.at(component.words.at(k + 1)) = nested[k];
            words.insert(words.end(), own.begin(), own.end());
        }
        if (words.size() > max_record_words) throw std::length_error("RECD: a record is too large");
    }
    return words;
}

std::optional<std::string> record_descriptor_refusal(const Image& image, const RecordDescriptors& descriptors) {
    const std::string lacks = "RECD: a record descriptor names a type the image lacks";
    const std::string count = "RECD: a record's word list differs in length from its record";
    const std::string past = "RECD: a record word index is past its slot, field or element";
    const std::string twice = "RECD: a record's word list names one word twice";
    // Each record's words, built from the records before it: a component
    // names only an earlier record, so no record holds itself.
    std::vector<std::vector<std::uint32_t>> words(descriptors.records.size());
    for (std::uint32_t r = 0; r < descriptors.records.size(); ++r) {
        const auto& record = descriptors.records[r];
        // Names are text, which a refusal and the decompiler show; every
        // record the language has holds at least one component.
        if (!valid_utf8(record.name) ||
            std::ranges::any_of(record.components, [](const auto& component) { return !valid_utf8(component.name); }))
            return "RECD: a record or component name is not UTF-8";
        if (record.components.empty()) return "RECD: record " + record.name + " has no components";
        std::set<std::string> names;
        for (const auto& component : record.components) {
            if (!names.insert(component.name).second)
                return "RECD: record " + record.name + " has two components named " + component.name;
            if (component.kind != RecordComponentKind::Words && component.record >= r) return lacks;
            for (const auto type : component.types)
                if (type >= image.types.size()) return lacks;
            std::vector<std::uint32_t> own;
            if (component.kind == RecordComponentKind::Words) {
                own = component.types;
            } else if (component.kind == RecordComponentKind::Record) {
                own = words[component.record];
            } else {
                if (!tag_word(image, component.types.front())) return "RECD: an optional record has no tag word";
                const auto& nested = words[component.record];
                if (component.words.size() != nested.size() + 1) return count;
                // The positions are a permutation of the component's words.
                own.assign(nested.size() + 1, 0);
                std::vector<bool> used(own.size(), false);
                for (std::size_t k = 0; k < component.words.size(); ++k) {
                    const auto at = component.words[k];
                    if (at >= own.size()) return past;
                    if (used[at]) return twice;
                    used[at] = true;
                    own[at] = k == 0 ? component.types.front() : nested[k - 1];
                }
            }
            if (words[r].size() + own.size() > max_record_words) return "RECD: a record has too many words";
            words[r].insert(words[r].end(), own.begin(), own.end());
        }
    }
    const RecordPlacement* previous = nullptr;
    // The words of the current place and owner that a placement names.
    std::set<std::uint32_t> taken;
    for (const auto& placement : descriptors.placements) {
        if (placement.record >= descriptors.records.size()) return lacks;
        const std::vector<std::uint32_t>* place = nullptr;
        std::vector<std::uint32_t> single;
        std::vector<std::uint32_t> globals;
        switch (placement.place) {
        case RecordPlace::Slot:
            if (placement.owner >= image.functions.size()) return lacks;
            place = &image.functions[placement.owner].frame_types;
            break;
        case RecordPlace::Field:
            if (placement.owner >= image.layouts.size()) return lacks;
            place = &image.layouts[placement.owner].fields;
            break;
        case RecordPlace::Element: {
            if (placement.owner >= image.types.size()) return lacks;
            const auto& type = image.types[placement.owner];
            // A record is held inline, never behind a reference.
            if (type.kind == TypeKind::Object) return "RECD: a record descriptor is on a class-reference word";
            if (type.kind == TypeKind::Aggregate) {
                if (type.reference >= image.layouts.size()) return lacks;
                place = &image.layouts[type.reference].fields;
            } else {
                single.push_back(placement.owner);
                place = &single;
            }
            break;
        }
        case RecordPlace::Global:
            if (placement.owner != 0) return lacks;
            for (const auto& global : image.globals) globals.push_back(global.type);
            place = &globals;
            break;
        }
        const auto& expected = words[placement.record];
        const std::size_t offset = placement.optional ? 1 : 0;
        if (placement.words.size() != expected.size() + offset) return count;
        std::set<std::uint32_t> own;
        for (const auto at : placement.words) {
            if (at >= place->size()) return past;
            if (!own.insert(at).second) return twice;
        }
        const bool same = previous != nullptr && placement.place == previous->place && placement.owner == previous->owner;
        if (previous != nullptr &&
            std::tie(placement.place, placement.owner, placement.words) <=
                std::tie(previous->place, previous->owner, previous->words))
            return "RECD: record placements are out of order";
        if (!same) taken.clear();
        for (const auto at : own)
            if (!taken.insert(at).second) return "RECD: two record placements name one word";
        previous = &placement;
        if (placement.optional && !tag_word(image, (*place)[placement.words.front()]))
            return "RECD: an optional record has no tag word";
        for (std::size_t k = 0; k < expected.size(); ++k)
            if ((*place)[placement.words[k + offset]] != expected[k])
                return "RECD: a component's type differs from its word's type";
    }
    return std::nullopt;
}

} // namespace neura::nvr
