#include "names.hpp"

#include <algorithm>
#include <cstdint>
#include <tuple>

namespace neura::nvr {
namespace {

enum NameKind : std::uint8_t { FunctionName = 0, LayoutName = 1, FieldName = 2, GlobalName = 3, SlotName = 4 };

class Reader {
public:
    explicit Reader(const std::vector<std::uint8_t>& bytes) : bytes_(bytes) {}
    bool done() const { return position_ == bytes_.size(); }
    std::optional<std::uint64_t> number(int width) {
        if (bytes_.size() - position_ < static_cast<std::size_t>(width)) {
            return std::nullopt;
        }
        std::uint64_t value = 0;
        for (int i = 0; i < width; ++i) {
            value |= std::uint64_t{bytes_[position_++]} << (8 * i);
        }
        return value;
    }
    std::optional<std::string> text() {
        const auto length = number(4);
        if (!length || bytes_.size() - position_ < *length) {
            return std::nullopt;
        }
        std::string value(bytes_.begin() + static_cast<std::ptrdiff_t>(position_),
                          bytes_.begin() + static_cast<std::ptrdiff_t>(position_ + *length));
        position_ += *length;
        return value;
    }

private:
    const std::vector<std::uint8_t>& bytes_;
    std::size_t position_ = 0;
};

} // namespace

std::optional<Names> decode_names(const Image& image) {
    const auto section = std::find_if(image.other_sections.begin(), image.other_sections.end(),
                                      [](const RawSection& s) { return s.tag == names_tag; });
    if (section == image.other_sections.end()) {
        return std::nullopt;
    }
    Names names;
    Reader in(section->data);
    const auto count = in.number(4);
    if (!count) {
        return std::nullopt;
    }
    // Every record names an entity of this image, so the tables below are
    // never larger than the image's own: a list grows to `index + 1` only
    // for an index below the image's count of that entity.
    const auto place = [](std::vector<std::string>& list, std::uint64_t index, std::string name) {
        if (list.size() <= index) {
            list.resize(index + 1);
        }
        list[index] = std::move(name);
    };
    for (std::uint64_t i = 0; i < *count; ++i) {
        const auto kind = in.number(1);
        const auto index = in.number(4);
        const auto sub = in.number(4);
        const auto name = in.text();
        if (!kind || !index || !sub || !name) {
            return std::nullopt;
        }
        switch (*kind) {
        case FunctionName:
            if (*index >= image.functions.size() || *sub != 0) return std::nullopt;
            place(names.functions, *index, *name);
            break;
        case LayoutName:
            if (*index >= image.layouts.size() || *sub != 0) return std::nullopt;
            place(names.layouts, *index, *name);
            break;
        case GlobalName:
            if (*index >= image.globals.size() || *sub != 0) return std::nullopt;
            place(names.globals, *index, *name);
            break;
        case FieldName:
            if (*index >= image.layouts.size() || *sub >= image.layouts[*index].fields.size()) return std::nullopt;
            if (names.fields.size() <= *index) names.fields.resize(*index + 1);
            place(names.fields[*index], *sub, *name);
            break;
        case SlotName:
            if (*index >= image.functions.size() || *sub >= image.functions[*index].frame_types.size()) {
                return std::nullopt;
            }
            if (names.slots.size() <= *index) names.slots.resize(*index + 1);
            place(names.slots[*index], *sub, *name);
            break;
        default: return std::nullopt;
        }
    }
    if (!in.done()) {
        return std::nullopt;
    }
    return names;
}

std::optional<std::vector<FieldWord>> decode_getter_reads(const Image& image) {
    const auto section = std::find_if(image.other_sections.begin(), image.other_sections.end(),
                                      [](const RawSection& s) { return s.tag == getter_reads_tag; });
    if (section == image.other_sections.end()) return std::nullopt;
    Reader in(section->data);
    const auto version = in.number(4);
    const auto count = in.number(4);
    if (version != getter_reads_version || !count) return std::nullopt;
    std::vector<FieldWord> fields;
    for (std::uint64_t i = 0; i < *count; ++i) {
        const auto layout = in.number(4);
        const auto field = in.number(4);
        if (!layout || !field) return std::nullopt;
        fields.push_back({static_cast<std::uint32_t>(*layout), static_cast<std::uint32_t>(*field)});
    }
    if (!in.done()) return std::nullopt;
    return fields;
}

RawSection encode_getter_reads(const std::vector<FieldWord>& fields) {
    std::vector<std::uint8_t> bytes;
    const auto put = [&](std::uint32_t value) {
        for (int i = 0; i < 4; ++i) bytes.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
    };
    put(getter_reads_version);
    put(static_cast<std::uint32_t>(fields.size()));
    for (const auto& field : fields) {
        put(field.layout);
        put(field.field);
    }
    return {getter_reads_tag, std::move(bytes)};
}

RawSection encode_nullability(const std::vector<Nullability>& records) {
    std::vector<std::uint8_t> bytes;
    const auto put = [&](std::uint32_t value) {
        for (int i = 0; i < 4; ++i) bytes.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
    };
    put(nullability_version);
    put(static_cast<std::uint32_t>(records.size()));
    for (const auto& record : records) {
        bytes.push_back(static_cast<std::uint8_t>(record.kind));
        put(record.index);
        put(record.sub);
        bytes.push_back(record.may_be_nil ? 1 : 0);
    }
    return {nullability_tag, std::move(bytes)};
}

NullabilityTable decode_nullability(const Image& image) {
    NullabilityTable table;
    const auto section = std::find_if(image.other_sections.begin(), image.other_sections.end(),
                                      [](const RawSection& s) { return s.tag == nullability_tag; });
    if (section == image.other_sections.end()) return table;
    Reader in(section->data);
    const auto version = in.number(4);
    if (version && *version != nullability_version) return table;
    table.present = true;
    const auto refuse = [&](std::string problem) {
        table.records.clear();
        table.problem = "OPTN: " + std::move(problem);
        return table;
    };
    const auto count = in.number(4);
    if (!version || !count) return refuse("the section is truncated");
    for (std::uint64_t i = 0; i < *count; ++i) {
        const auto kind = in.number(1);
        const auto index = in.number(4);
        const auto sub = in.number(4);
        const auto nil = in.number(1);
        if (!kind || !index || !sub || !nil) return refuse("the section is truncated");
        if (*kind > static_cast<std::uint8_t>(NullableKind::Global) || *nil > 1)
            return refuse("record " + std::to_string(i) + " has an unknown kind or flag");
        Nullability record{static_cast<NullableKind>(*kind), static_cast<std::uint32_t>(*index),
                           static_cast<std::uint32_t>(*sub), *nil == 1};
        bool names_entity = false;
        switch (record.kind) {
        case NullableKind::Parameter:
            names_entity = record.index < image.functions.size() &&
                           record.sub < image.functions[record.index].parameter_count;
            break;
        case NullableKind::Result:
            names_entity = record.index < image.functions.size() && record.sub == 0;
            break;
        case NullableKind::Field:
            names_entity = record.index < image.layouts.size() && record.sub < image.layouts[record.index].fields.size();
            break;
        case NullableKind::Global:
            names_entity = record.index < image.globals.size() && record.sub == 0;
            break;
        }
        if (!names_entity) return refuse("record " + std::to_string(i) + " names no entity of the image");
        if (!table.records.empty() && std::tie(table.records.back().kind, table.records.back().index,
                                               table.records.back().sub) >= std::tie(record.kind, record.index, record.sub))
            return refuse("the records are not in strictly ascending order");
        table.records.push_back(record);
    }
    if (!in.done()) return refuse("the section has trailing bytes");
    return table;
}

RawSection encode_names(const Names& names) {
    std::vector<std::uint8_t> bytes;
    const auto put = [&](std::uint64_t value, int width) {
        for (int i = 0; i < width; ++i) {
            bytes.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
        }
    };
    std::uint32_t count = 0;
    std::vector<std::uint8_t> body;
    const auto entry = [&](std::uint8_t kind, std::size_t index, std::size_t sub, const std::string& name) {
        if (name.empty()) {
            return;
        }
        ++count;
        std::swap(bytes, body);
        put(kind, 1);
        put(index, 4);
        put(sub, 4);
        put(name.size(), 4);
        bytes.insert(bytes.end(), name.begin(), name.end());
        std::swap(bytes, body);
    };
    for (std::size_t i = 0; i < names.functions.size(); ++i) entry(FunctionName, i, 0, names.functions[i]);
    for (std::size_t i = 0; i < names.layouts.size(); ++i) entry(LayoutName, i, 0, names.layouts[i]);
    for (std::size_t i = 0; i < names.fields.size(); ++i) {
        for (std::size_t j = 0; j < names.fields[i].size(); ++j) entry(FieldName, i, j, names.fields[i][j]);
    }
    for (std::size_t i = 0; i < names.globals.size(); ++i) entry(GlobalName, i, 0, names.globals[i]);
    for (std::size_t i = 0; i < names.slots.size(); ++i) {
        for (std::size_t j = 0; j < names.slots[i].size(); ++j) entry(SlotName, i, j, names.slots[i][j]);
    }
    put(count, 4);
    bytes.insert(bytes.end(), body.begin(), body.end());
    return {names_tag, std::move(bytes)};
}

} // namespace neura::nvr
