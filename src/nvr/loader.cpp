#include "format.hpp"

#include "kernel_binding.hpp"
#include "names.hpp"
#include "records.hpp"

#include "../platform/pages.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <memory_resource>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace neura::nvr {

std::string_view describe(LoadError::Kind kind) {
    switch (kind) {
    case LoadError::Kind::Malformed: return "malformed image";
    case LoadError::Kind::Unsupported: return "unsupported image";
    case LoadError::Kind::LimitExceeded: return "image exceeds a load limit";
    case LoadError::Kind::Invalid: return "invalid image";
    }
    return "invalid image";
}

bool valid_utf8(std::string_view bytes) {
    std::size_t i = 0;
    // Most texts are ASCII, and ASCII is valid: whole words up to the first one
    // with a high bit, then the last bytes as a word that overlaps the one
    // before. The loop below goes on at the word with the high bit.
    const auto ascii = [&]<typename Word>(std::size_t at, Word high) {
        Word word;
        std::memcpy(&word, bytes.data() + at, sizeof word);
        return (word & high) == 0;
    };
    constexpr std::uint64_t high = 0x8080808080808080ULL;
    if (bytes.size() >= sizeof high) {
        const auto last = bytes.size() - sizeof high;
        while (i < last && ascii(i, high)) i += sizeof high;
        if (i >= last && ascii(last, high)) return true;
    } else if (bytes.size() >= sizeof(std::uint32_t)) {
        constexpr std::uint32_t half = 0x80808080U;
        if (ascii(0, half) && ascii(bytes.size() - sizeof half, half)) return true;
    }
    while (i < bytes.size()) {
        const auto lead = static_cast<unsigned char>(bytes[i]);
        if (lead < 0x80) {
            ++i;
            // Skip complete ASCII words without alignment or padding
            // requirements. Locate the first non-ASCII byte in a mixed
            // word so short runs between code points are scanned once.
            while (bytes.size() - i >= sizeof(std::uint64_t)) {
                std::uint64_t word;
                std::memcpy(&word, bytes.data() + i, sizeof word);
                const auto high = word & 0x8080808080808080ULL;
                if (high) {
                    if constexpr (std::endian::native == std::endian::little) i += std::countr_zero(high) / 8;
                    if constexpr (std::endian::native == std::endian::big) i += std::countl_zero(high) / 8;
                    break;
                }
                i += sizeof word;
            }
            continue;
        }
        std::size_t length = 0;
        std::uint32_t code = 0;
        std::uint32_t minimum = 0;
        if ((lead & 0xe0) == 0xc0) {
            length = 2;
            code = lead & 0x1f;
            minimum = 0x80;
        } else if ((lead & 0xf0) == 0xe0) {
            length = 3;
            code = lead & 0x0f;
            minimum = 0x800;
        } else if ((lead & 0xf8) == 0xf0) {
            length = 4;
            code = lead & 0x07;
            minimum = 0x10000;
        } else {
            return false;
        }
        if (bytes.size() - i < length) {
            return false;
        }
        for (std::size_t k = 1; k < length; ++k) {
            const auto next = static_cast<unsigned char>(bytes[i + k]);
            if ((next & 0xc0) != 0x80) {
                return false;
            }
            code = (code << 6) | (next & 0x3f);
        }
        if (code < minimum || code > 0x10ffff || (code >= 0xd800 && code <= 0xdfff)) {
            return false;
        }
        i += length;
    }
    return true;
}

namespace {

using Kind = LoadError::Kind;

[[noreturn]] void fail(Kind kind, std::string message) {
    throw LoadError(kind, std::move(message));
}

std::string tag_name(const std::array<char, 4>& tag) {
    return std::string(tag.begin(), tag.end());
}

template <typename Word>
Word little_endian(const std::uint8_t* bytes) {
    if constexpr (std::endian::native == std::endian::little) {
        Word value;
        std::memcpy(&value, bytes, sizeof value);
        return value;
    } else {
        std::uint64_t value = 0;
        for (std::size_t i = 0; i < sizeof(Word); ++i) value |= std::uint64_t{bytes[i]} << (8 * i);
        return static_cast<Word>(value);
    }
}

// Reads one section. Every count is checked against the bytes that remain,
// using the smallest encoding of one element, before storage is reserved.
class Reader {
public:
    Reader(std::span<const std::uint8_t> data, std::string section, const LoadLimits& limits)
        : data_(data), section_(std::move(section)), limits_(limits) {}

    std::uint8_t u8() { return next<std::uint8_t>(); }
    std::uint16_t u16() { return next<std::uint16_t>(); }
    std::uint32_t u32() { return next<std::uint32_t>(); }
    std::uint64_t u64() { return next<std::uint64_t>(); }
    std::int64_t i64() { return static_cast<std::int64_t>(next<std::uint64_t>()); }

    // The next `n` records of `size` bytes, which the caller decodes.
    const std::uint8_t* records(std::size_t n, std::size_t size) {
        if (n > remaining() / size) {
            fail(Kind::Malformed, section_ + ": truncated record");
        }
        const auto* first = data_.data() + position_;
        position_ += n * size;
        return first;
    }

    std::uint32_t count(std::size_t minimum_element_size, std::string_view what) {
        const auto n = u32();
        if (n == absent) {
            fail(Kind::Malformed, section_ + ": " + std::string(what) + " count uses the reserved index");
        }
        if (n > limits_.max_vector_length) {
            fail(Kind::LimitExceeded, section_ + ": " + std::string(what) + " count " +
                                          std::to_string(n) + " exceeds the limit");
        }
        if (minimum_element_size != 0 && n > remaining() / minimum_element_size) {
            fail(Kind::Malformed, section_ + ": truncated " + std::string(what));
        }
        return n;
    }

    std::vector<std::uint8_t> bytes(std::string_view what) {
        const auto n = count(1, what);
        std::vector<std::uint8_t> result(data_.begin() + static_cast<std::ptrdiff_t>(position_),
                                         data_.begin() + static_cast<std::ptrdiff_t>(position_ + n));
        position_ += n;
        return result;
    }

    std::string text(std::string_view what) {
        const auto n = count(1, what);
        std::string result(reinterpret_cast<const char*>(data_.data() + position_), n);
        position_ += n;
        if (!valid_utf8(result)) {
            fail(Kind::Malformed, section_ + ": " + std::string(what) + " is not valid UTF-8");
        }
        return result;
    }

    std::vector<std::uint32_t> indices(std::string_view what) {
        // count() has checked the entire byte range, including on 32-bit hosts.
        const auto n = count(4, what);
        if constexpr (std::endian::native == std::endian::little) {
            std::vector<std::uint32_t> result(n);
            const auto size = n * sizeof(std::uint32_t);
            if (size != 0) std::memcpy(result.data(), data_.data() + position_, size);
            position_ += size;
            return result;
        }
        std::vector<std::uint32_t> result;
        result.reserve(n);
        for (std::uint32_t i = 0; i < n; ++i) {
            result.push_back(u32());
        }
        return result;
    }

    template <typename Read>
    auto vector(std::size_t minimum_element_size, std::string_view what, Read read) {
        const auto n = count(minimum_element_size, what);
        std::vector<decltype(read(*this))> result;
        result.reserve(n);
        for (std::uint32_t i = 0; i < n; ++i) {
            result.push_back(read(*this));
        }
        return result;
    }

    void finish() const {
        if (position_ != data_.size()) {
            fail(Kind::Malformed, section_ + ": " + std::to_string(data_.size() - position_) +
                                      " unread bytes at the end of the section");
        }
    }

    const std::string& section() const { return section_; }
    const LoadLimits& limits() const { return limits_; }
    std::size_t size() const { return data_.size(); }

private:
    std::size_t remaining() const { return data_.size() - position_; }

    template <typename Word>
    Word next() {
        if (remaining() < sizeof(Word)) {
            fail(Kind::Malformed, section_ + ": truncated record");
        }
        const auto value = little_endian<Word>(data_.data() + position_);
        position_ += sizeof(Word);
        return value;
    }

    std::span<const std::uint8_t> data_;
    std::size_t position_ = 0;
    std::string section_;
    const LoadLimits& limits_;
};

// Minimum encoded sizes, used to bound counts before allocating.
constexpr std::size_t value_size = 9;
constexpr std::size_t assignment_size = 4 + value_size;
// A Return exit of a void function is only its kind and assignment count.
constexpr std::size_t exit_size = 1 + 4;
constexpr std::size_t block_size = 4 + 4 + 4 + 4;
constexpr std::size_t function_size = 4 + 4 + 4 + 4;
constexpr std::size_t node_size = 1 + 8 + 4;
constexpr std::size_t edge_size = 4 + 8;
constexpr std::size_t graph_size = 4 + 4 + 4;
constexpr std::size_t import_size = 4 + 4 + 4 + 4 + 4;
constexpr std::size_t location_size = 4 + 4 + 4 + 4 + 4;

Value read_value(Reader& in) {
    Value result;
    const auto kind = in.u8();
    if (kind > 2) {
        fail(Kind::Malformed, in.section() + ": invalid value descriptor kind " + std::to_string(kind));
    }
    result.kind = static_cast<ValueKind>(kind);
    result.type = in.u32();
    result.index = in.u32();
    return result;
}

std::vector<Value> read_values(Reader& in, std::string_view what) {
    return in.vector(value_size, what, read_value);
}

std::vector<Type> read_types(Reader& in) {
    return in.vector(1, "type table", [](Reader& r) {
        Type type;
        const auto kind = r.u8();
        if (kind > static_cast<std::uint8_t>(TypeKind::Aggregate)) {
            fail(Kind::Malformed, "TYPE: invalid type kind " + std::to_string(kind));
        }
        type.kind = static_cast<TypeKind>(kind);
        switch (type.kind) {
        case TypeKind::Unsigned:
        case TypeKind::Signed:
            type.width = r.u8();
            if (type.width != 8 && type.width != 16 && type.width != 32 && type.width != 64) {
                fail(Kind::Malformed, "TYPE: invalid integer width " + std::to_string(type.width));
            }
            break;
        case TypeKind::Float:
            type.width = r.u8();
            if (type.width != 16 && type.width != 32 && type.width != 64) {
                fail(Kind::Malformed, "TYPE: invalid float width " + std::to_string(type.width));
            }
            break;
        case TypeKind::BFloat:
            type.width = r.u8();
            if (type.width != 16) {
                fail(Kind::Malformed, "TYPE: invalid bfloat width " + std::to_string(type.width));
            }
            break;
        case TypeKind::Object:
        case TypeKind::Aggregate:
        case TypeKind::Array:
        case TypeKind::List:
            type.reference = r.u32();
            break;
        default:
            break;
        }
        return type;
    });
}

// The graph table. `ordered` becomes false when a graph breaks a rule of
// Validator::graphs, which then finds and reports it in its turn: the lists
// are checked here, while they are in the cache.
std::vector<Graph> read_graphs(Reader& in, std::pmr::memory_resource* storage, bool& ordered) {
    return in.vector(graph_size, "graph table", [storage, &ordered](Reader& r) {
        const auto input_lanes = r.u32();
        const auto count = r.count(node_size, "node list");
        // Moves keep the storage; an assignment would copy the lists out.
        std::pmr::vector<Node> nodes(storage);
        nodes.reserve(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto activation = r.u8();
            if (activation > 1) {
                fail(Kind::Malformed, "GRPH: invalid activation " + std::to_string(activation));
            }
            const auto bias = r.i64();
            const auto edges = r.count(edge_size, "edge list");
            auto& node = nodes.emplace_back(Node{static_cast<Activation>(activation), bias, std::pmr::vector<Edge>(storage)});
            node.edges.resize(edges);
            const auto* record = r.records(edges, edge_size);
            const auto own = std::uint64_t{input_lanes} + i;
            std::uint64_t least = 0;
            for (auto& edge : node.edges) {
                edge.source = little_endian<std::uint32_t>(record);
                edge.weight = static_cast<std::int64_t>(little_endian<std::uint64_t>(record + 4));
                record += edge_size;
                ordered &= edge.source >= least && edge.source < own;
                least = std::uint64_t{edge.source} + 1;
            }
        }
        auto outputs = r.indices("graph outputs");
        const auto wires = std::uint64_t{input_lanes} + count;
        ordered &= wires < absent;
        for (const auto output : outputs) ordered &= output < wires;
        return Graph{input_lanes, std::move(nodes), std::move(outputs)};
    });
}

std::vector<Function> read_functions(Reader& in, const std::vector<Type>& types, std::uint16_t minor) {
    return in.vector(function_size, "function table", [&](Reader& r) {
        Function function;
        function.parameter_count = r.u32();
        function.result_type = r.u32();
        if (function.result_type >= types.size()) {
            fail(Kind::Invalid, "FUNC: function result type " + std::to_string(function.result_type) +
                                    " is out of range");
        }
        if (types[function.result_type].kind == TypeKind::Aggregate) {
            fail(Kind::Invalid, "FUNC: an aggregate is not a result type");
        }
        // The extra result words exist only in a 1.7 record; earlier records
        // go straight to the frame list.
        if (minor >= 7) {
            function.more_results = r.indices("result word list");
            if (!function.more_results.empty() && types[function.result_type].kind == TypeKind::Void) {
                fail(Kind::Invalid, "FUNC: a function with several result words has a void first word");
            }
            for (const auto word : function.more_results) {
                if (word >= types.size()) {
                    fail(Kind::Invalid, "FUNC: result word type " + std::to_string(word) + " is out of range");
                }
                if (types[word].kind == TypeKind::Void) {
                    fail(Kind::Invalid, "FUNC: a result word cannot be void");
                }
                if (types[word].kind == TypeKind::Aggregate) {
                    fail(Kind::Invalid, "FUNC: an aggregate is not a result type");
                }
            }
        }
        const std::size_t result_words =
            (types[function.result_type].kind != TypeKind::Void ? 1 : 0) + function.more_results.size();
        function.frame_types = r.indices("frame slot list");
        function.blocks = r.vector(block_size, "block list", [&](Reader& b) {
            Block block;
            block.graph = b.u32();
            block.inputs = read_values(b, "block input list");
            block.selector_start = b.u32();
            block.exits = b.vector(exit_size, "exit list", [&](Reader& e) {
                Exit exit;
                const auto tag = e.u8();
                const auto kind = tag & ~scheduler_poll_bit;
                if (kind > static_cast<std::uint8_t>(ExitKind::Scheduler)) {
                    fail(Kind::Malformed, "FUNC: invalid exit kind " + std::to_string(tag));
                }
                exit.kind = static_cast<ExitKind>(kind);
                exit.poll = (tag & scheduler_poll_bit) != 0;
                if (exit.poll && exit.kind != ExitKind::Continue && exit.kind != ExitKind::Call) {
                    fail(Kind::Malformed, "FUNC: the poll flag is valid only on continue and call exits");
                }
                exit.assignments = e.vector(assignment_size, "assignment list", [](Reader& a) {
                    Assignment assignment;
                    assignment.slot = a.u32();
                    assignment.value = read_value(a);
                    return assignment;
                });
                switch (exit.kind) {
                case ExitKind::Continue:
                    exit.resume = e.u32();
                    break;
                case ExitKind::Call:
                    exit.target = e.u32();
                    exit.arguments = read_values(e, "call argument list");
                    exit.result_slot = e.u32();
                    exit.resume = e.u32();
                    break;
                case ExitKind::Return:
                    for (std::size_t word = 0; word < result_words; ++word) {
                        exit.arguments.push_back(read_value(e));
                    }
                    break;
                case ExitKind::State: {
                    const auto operation = e.u8();
                    if (operation >= state_op_count) {
                        fail(Kind::Malformed, "FUNC: invalid state operation " + std::to_string(operation));
                    }
                    exit.operation = static_cast<StateOp>(operation);
                    exit.immediate = e.u32();
                    exit.arguments = read_values(e, "state operation argument list");
                    exit.result_slot = e.u32();
                    exit.resume = e.u32();
                    break;
                }
                case ExitKind::Host:
                    exit.target = e.u32();
                    exit.arguments = read_values(e, "host call argument list");
                    exit.result_slot = e.u32();
                    exit.resume = e.u32();
                    exit.error_slot = e.u32();
                    exit.error_resume = e.u32();
                    break;
                case ExitKind::Trap:
                    exit.reason = e.u32();
                    break;
                case ExitKind::MessageTrap:
                    exit.arguments = read_values(e, "message trap argument list");
                    break;
                case ExitKind::Scheduler: {
                    const auto operation = e.u8();
                    if (operation >= scheduler_op_count) {
                        fail(Kind::Malformed, "FUNC: invalid scheduler operation " + std::to_string(operation));
                    }
                    exit.scheduler = static_cast<SchedulerOp>(operation);
                    exit.target = e.u32();
                    exit.arguments = read_values(e, "scheduler argument list");
                    exit.result_slot = e.u32();
                    exit.resume = e.u32();
                    break;
                }
                }
                return exit;
            });
            return block;
        });
        return function;
    });
}

struct DirectoryEntry {
    std::array<char, 4> tag;
    std::uint32_t flags;
    std::uint64_t offset;
    std::uint64_t size;
};

struct KnownSection {
    const char* tag;
    // The directory's required flag for the section.
    bool required;
    // Whether every image carries the section. CALB, NATV, STEP and TRNS are
    // required for execution when present.
    bool always = true;
};

constexpr std::array<KnownSection, 15> known_sections{{
    {"CALB", true, false}, {"CONS", true}, {"FUNC", true}, {"GLOB", true}, {"GRPH", true}, {"IMPT", true},
    {"KERN", true, false}, {"LAYO", true}, {"META", true}, {"NATV", true, false}, {"NILP", false, false},
    {"SMAP", false, false}, {"STEP", true, false},
    {"TRNS", true, false}, {"TYPE", true},
}};

const KnownSection* known(const std::array<char, 4>& tag) {
    for (const auto& section : known_sections) {
        if (std::equal(tag.begin(), tag.end(), section.tag)) {
            return &section;
        }
    }
    return nullptr;
}

// A diagnostic path follows the validation call stack. Its labels are
// literals and each child borrows its parent until the check returns.
// Only a failed check needs the text, e.g. "function 2 block 7 exit 0".
struct ValidationSite {
    std::string_view label;
    std::size_t index;
    const ValidationSite* parent = nullptr;

    // A table count can never reach the reserved index.
    static constexpr auto unnumbered = std::string_view::npos;
    ValidationSite child(std::string_view part, std::size_t i = unnumbered) const & {
        return {part, i, this};
    }
    ValidationSite child(std::string_view, std::size_t = unnumbered) const && = delete;

    std::string operator+(std::string_view suffix) const {
        std::string text;
        append_to(text);
        text += suffix;
        return text;
    }

private:
    void append_to(std::string& text) const {
        if (parent) parent->append_to(text);
        text += label;
        if (index != unnumbered) text += std::to_string(index);
    }
};

// Checks the decoded records against each other: references, types,
// graph topology, layouts, continuations, and the entry signature.
class Validator {
public:
    explicit Validator(const Image& image) : image_(image) {}

    // `graphs_ordered`: read_graphs found the graphs to follow their rules.
    void run(bool graphs_ordered);

private:
    [[noreturn]] void invalid(const std::string& message) const { fail(Kind::Invalid, message); }

    const Type& type(std::uint32_t index, const ValidationSite& where) const {
        if (index >= image_.types.size()) {
            invalid(where + ": type " + std::to_string(index) + " is out of range");
        }
        return image_.types[index];
    }

    void value_type(std::uint32_t index, const ValidationSite& where) const {
        const auto kind = type(index, where).kind;
        if (kind == TypeKind::Void) {
            invalid(where + ": void is not a value type");
        }
        // An aggregate is the element of a collection and nothing else.
        if (kind == TypeKind::Aggregate) {
            invalid(where + ": an aggregate is valid only as the element of an array or list");
        }
    }

    // A type that is not void and not an aggregate, as an import or kernel
    // result may be void only where its table says so.
    void not_aggregate(std::uint32_t index, const ValidationSite& where) const {
        if (type(index, where).kind == TypeKind::Aggregate) {
            invalid(where + ": an aggregate is valid only as the element of an array or list");
        }
    }

    bool is_unsigned(std::uint32_t index, unsigned width) const {
        const auto& t = image_.types[index];
        return t.kind == TypeKind::Unsigned && t.width == width;
    }

    void callbacks();
    void native_library();
    void types();
    void layouts();
    void transferable_layouts() const;
    void constants();
    void globals();
    void graphs();
    void imports();
    void kernel_entries();
    bool kernel_type(std::uint32_t type, kernels::Kind kind, bool list_only) const;
    void functions();
    void block(std::uint32_t function, std::uint32_t index);
    void value(const Function& function, const Block& block, const Value& item, const ValidationSite& where) const;
    void assign(std::uint32_t actual, std::uint32_t expected, const ValidationSite& where) const;
    void result(const Function& function, std::uint32_t slot, std::uint32_t produced, const ValidationSite& where) const;
    void call_result(const Function& function, std::uint32_t slot, const Function& callee,
                     const ValidationSite& where) const;
    void state(const Function& function, const Exit& exit, const ValidationSite& where) const;
    void append_run_loop(const Function& function, const Exit& exit, const ValidationSite& where) const;
    void scheduler(const Function& function, const Exit& exit, const ValidationSite& where) const;
    void continuation(const Function& function, std::uint32_t target, const ValidationSite& where) const;
    void entry();
    void source_map();

    const Image& image_;
    std::unique_ptr<TypeSystem> system_;
    // Per function, the slots a region token can be in (NVR 1.7): the result
    // slots of EnterRegion and, by assignment, the slots they are copied to.
    // Flow-insensitive; one byte per slot.
    std::vector<std::vector<std::uint8_t>> token_slots_;
};

void Validator::run(bool graphs_ordered) {
    types();
    layouts();
    transferable_layouts();
    system_ = std::make_unique<TypeSystem>(image_);
    constants();
    globals();
    if (!graphs_ordered) graphs();
    imports();
    kernel_entries();
    functions();
    entry();
    callbacks();
    native_library();
    source_map();
}

void Validator::callbacks() {
    std::set<std::pair<std::string, std::uint32_t>> seen;
    for (std::size_t i = 0; i < image_.callbacks.size(); ++i) {
        const auto& callback = image_.callbacks[i];
        const ValidationSite where{"callback ", i};
        if (callback.name.empty() || callback.interface_version == 0) {
            invalid(where + ": a callback needs a name and a positive version");
        }
        if (!seen.emplace(callback.name, callback.interface_version).second) {
            invalid(where + ": duplicate callback " + callback.name + " version " +
                    std::to_string(callback.interface_version));
        }
        if (callback.function >= image_.functions.size()) {
            invalid(where + ": function " + std::to_string(callback.function) + " is out of range");
        }
        if (callback.function == image_.entry) {
            invalid(where + ": the entry function cannot be a callback");
        }
        if (!image_.functions[callback.function].more_results.empty()) {
            invalid(where + ": a callback cannot return several words");
        }
    }
}

void Validator::native_library() {
    if (!image_.native_library) return;
    const auto& library = *image_.native_library;
    if (library.triple.empty() || library.object.empty()) {
        invalid("native library: a target triple and an object are required");
    }
    for (std::size_t i = 1; i < library.symbols.size(); ++i) {
        if (!(library.symbols[i - 1] < library.symbols[i])) {
            invalid("native library: symbols are not unique and in ascending order");
        }
    }
}

void Validator::transferable_layouts() const {
    if (!image_.transferable_layouts) return;
    const auto& marks = *image_.transferable_layouts;
    if (!std::ranges::is_sorted(marks) || std::ranges::adjacent_find(marks) != marks.end()) {
        invalid("TRNS: layout indices must be in strictly ascending order");
    }
    // A const view may keep a Cell without exposing its mutable handle.
    // The table records backing layouts even when no instance is made (a
    // program can send a nil view). The scheduler checks the actual handle
    // is retained before allowing an object of one of these layouts across.
    const auto& cells = image_.transferable_cell_layouts;
    const auto id = &TransferableCellLayout::cell_layout;
    if (!std::ranges::is_sorted(cells, {}, id) || std::ranges::adjacent_find(cells, {}, id) != cells.end())
        invalid("TRNS: retained Cell layouts must be in strictly ascending order");
    for (const auto& cell : cells) {
        const auto layout = cell.cell_layout;
        if (layout >= image_.layouts.size() || std::ranges::binary_search(marks, layout))
            invalid("TRNS: invalid retained Cell layout " + std::to_string(layout));
        const ValidationSite where{"TRNS: retained Cell layout ", layout};
        const auto& fields = image_.layouts[layout].fields;
        if (cell.box_layout == absent) {
            for (const auto field : fields)
                if (!is_transferable(image_, field)) invalid(where + " has a non-transferable field");
            continue;
        }
        if (cell.box_layout >= image_.layouts.size() || std::ranges::binary_search(marks, cell.box_layout) ||
            fields.size() != 1 || image_.types[fields[0]].kind != TypeKind::Object ||
            image_.types[fields[0]].reference != cell.box_layout)
            invalid(where + " has an invalid primitive borrow box");
        const auto& box = image_.layouts[cell.box_layout];
        if (box.fields.size() != 2) invalid(where + " has a primitive borrow box with the wrong field count");
        const auto payload = image_.types[box.fields[0]].kind;
        if (payload != TypeKind::Bool && payload != TypeKind::Signed && payload != TypeKind::Unsigned &&
            payload != TypeKind::Float && payload != TypeKind::BFloat && payload != TypeKind::Text)
            invalid(where + " has a primitive borrow box with a non-primitive payload");
        const auto& owner = image_.types[box.fields[1]];
        if (owner.kind != TypeKind::Object || image_.layouts[owner.reference].parent != absent ||
            !image_.layouts[owner.reference].fields.empty() || !image_.layouts[owner.reference].interfaces.empty())
            invalid(where + " has a primitive borrow box with an invalid owner word");
    }
    const auto retained_field = [&](std::uint32_t type) {
        const auto& field = image_.types[type];
        return field.kind == TypeKind::Object && std::ranges::binary_search(cells, field.reference, {}, id);
    };
    for (const auto index : marks) {
        if (index >= image_.layouts.size()) invalid("TRNS: layout " + std::to_string(index) + " is out of range");
        const auto& layout = image_.layouts[index];
        const ValidationSite where{"TRNS: layout ", index};
        if (layout.parent != absent && !std::ranges::binary_search(marks, layout.parent)) {
            invalid(where + ": parent layout " + std::to_string(layout.parent) + " is not marked");
        }
        for (std::size_t field = 0; field < layout.fields.size(); ++field) {
            if (!is_transferable(image_, layout.fields[field]) && !retained_field(layout.fields[field])) {
                invalid(where + ": field " + std::to_string(field) + " is not transferable");
            }
        }
    }
}

void Validator::types() {
    // References must name existing layouts and types, and element types
    // must not form a cycle.
    const auto count = image_.types.size();
    std::vector<std::uint8_t> state(count, 0);
    for (std::size_t i = 0; i < count; ++i) {
        const auto& t = image_.types[i];
        const ValidationSite where{"type ", i};
        if ((t.kind == TypeKind::Object || t.kind == TypeKind::Aggregate) && t.reference >= image_.layouts.size()) {
            invalid(where + ": layout " + std::to_string(t.reference) + " is out of range");
        }
        if (t.kind == TypeKind::Array || t.kind == TypeKind::List) {
            // The one place an aggregate may appear.
            if (type(t.reference, where.child(" element")).kind != TypeKind::Aggregate) {
                value_type(t.reference, where.child(" element"));
            }
        }
    }
    for (std::size_t start = 0; start < count; ++start) {
        // Follow the element chain; each type has at most one successor.
        std::vector<std::size_t> path;
        auto current = start;
        while (state[current] == 0) {
            state[current] = 1;
            path.push_back(current);
            const auto& t = image_.types[current];
            if (t.kind != TypeKind::Array && t.kind != TypeKind::List) {
                break;
            }
            current = t.reference;
            if (state[current] == 1) {
                invalid("type " + std::to_string(start) + ": element types form a cycle");
            }
        }
        for (auto index : path) {
            state[index] = 2;
        }
    }
}

void Validator::layouts() {
    const auto count = image_.layouts.size();
    std::vector<std::vector<std::uint32_t>> children(count);
    std::vector<std::size_t> dependencies(count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto& layout = image_.layouts[i];
        const ValidationSite where{"layout ", i};
        if (layout.parent != absent && layout.parent >= count) {
            invalid(where + ": parent " + std::to_string(layout.parent) + " is out of range");
        }
        if (layout.parent != absent) {
            children[layout.parent].push_back(static_cast<std::uint32_t>(i));
            ++dependencies[i];
        }
        std::set<std::uint32_t> seen;
        for (const auto interface : layout.interfaces) {
            if (interface >= count || interface == layout.parent ||
                !image_.layouts[interface].fields.empty() || !seen.insert(interface).second) {
                invalid(where + ": invalid or repeated interface layout");
            }
            children[interface].push_back(static_cast<std::uint32_t>(i));
            ++dependencies[i];
        }
        for (auto field : layout.fields) {
            value_type(field, where.child(" field"));
        }
    }
    // An aggregate's layout lists the words of one element: no parent, no
    // interface, and no object of its own.
    std::vector<std::uint8_t> aggregate_layout(count, 0);
    for (std::size_t i = 0; i < image_.types.size(); ++i) {
        const auto& t = image_.types[i];
        if (t.kind != TypeKind::Aggregate) continue;
        const auto where = "type " + std::to_string(i) + " (aggregate)";
        const auto& layout = image_.layouts[t.reference];
        if (layout.parent != absent || !layout.interfaces.empty()) {
            invalid(where + ": the layout has a parent or interfaces");
        }
        if (layout.fields.size() < 2 || layout.fields.size() > max_aggregate_components) {
            invalid(where + ": an aggregate has 2 to " + std::to_string(max_aggregate_components) +
                    " components, not " + std::to_string(layout.fields.size()));
        }
        aggregate_layout[t.reference] = 1;
    }
    for (std::size_t i = 0; i < count; ++i) {
        const auto& layout = image_.layouts[i];
        if ((layout.parent != absent && aggregate_layout[layout.parent]) ||
            std::ranges::any_of(layout.interfaces, [&](std::uint32_t item) { return aggregate_layout[item] != 0; })) {
            invalid("layout " + std::to_string(i) + ": an aggregate layout cannot be a parent or interface");
        }
    }
    for (std::size_t i = 0; i < image_.types.size(); ++i) {
        const auto& t = image_.types[i];
        if (t.kind == TypeKind::Object && aggregate_layout[t.reference]) {
            invalid("type " + std::to_string(i) + ": an object cannot use an aggregate's layout");
        }
    }
    std::vector<std::uint32_t> ready;
    for (std::uint32_t i = 0; i < count; ++i)
        if (dependencies[i] == 0) ready.push_back(i);
    for (std::size_t i = 0; i < ready.size(); ++i)
        for (const auto child : children[ready[i]])
            if (--dependencies[child] == 0) ready.push_back(child);
    if (ready.size() != count) invalid("layout parent links form a cycle");
    // The type system is needed for structural field comparison; build a
    // temporary one now that types and layouts are well formed.
    const TypeSystem system(image_);
    for (std::size_t i = 0; i < count; ++i) {
        const auto& layout = image_.layouts[i];
        if (layout.parent == absent) {
            continue;
        }
        const auto& inherited = image_.layouts[layout.parent].fields;
        if (inherited.size() > layout.fields.size()) {
            invalid("layout " + std::to_string(i) + ": does not contain its parent's fields");
        }
        for (std::size_t f = 0; f < inherited.size(); ++f) {
            if (!system.same(inherited[f], layout.fields[f])) {
                invalid("layout " + std::to_string(i) + ": inherited field " + std::to_string(f) +
                        " changes type");
            }
        }
    }
}

void Validator::constants() {
    for (std::size_t i = 0; i < image_.constants.size(); ++i) {
        const auto& constant = image_.constants[i];
        const ValidationSite where{"constant ", i};
        const auto& t = type(constant.type, where);
        const auto size = constant.payload.size();
        switch (t.kind) {
        case TypeKind::Bool:
            if (size != 1 || constant.payload[0] > 1) {
                invalid(where + ": a Boolean payload is one byte, zero or one");
            }
            break;
        case TypeKind::Unsigned:
        case TypeKind::Signed:
            if (size != t.width / 8U) {
                invalid(where + ": an integer payload has " + std::to_string(t.width / 8U) + " bytes");
            }
            break;
        case TypeKind::Float:
        case TypeKind::BFloat:
            // Every bit pattern is a value, including NaN payloads.
            if (size != t.width / 8U) {
                invalid(where + ": a floating-point payload has " + std::to_string(t.width / 8U) + " bytes");
            }
            break;
        case TypeKind::Text:
            if (!valid_utf8(std::string(constant.payload.begin(), constant.payload.end()))) {
                invalid(where + ": text payload is not valid UTF-8");
            }
            break;
        case TypeKind::Bytes:
            break;
        case TypeKind::Object:
            if (is_static_object_constant(t, constant)) {
                if (image_.minor_version < 7) invalid(where + ": static object constants require NVR 1.7");
                if (!image_.layouts[t.reference].fields.empty())
                    invalid(where + ": a static object constant requires a fieldless layout");
            } else if (size != 0) {
                invalid(where + ": a nil object constant has no payload");
            }
            break;
        case TypeKind::Array:
        case TypeKind::List:
            // NVR 1.7: the nil collection, the value of a payload enum's word
            // that the enum's variant does not use.
            if (image_.minor_version < 7) invalid(where + ": collection constants require NVR 1.7");
            if (size != 0) invalid(where + ": a nil collection constant has no payload");
            break;
        default:
            invalid(where + ": constants cannot have this type");
        }
    }
}

void Validator::globals() {
    for (std::size_t i = 0; i < image_.globals.size(); ++i) {
        const auto& global = image_.globals[i];
        const ValidationSite where{"global ", i};
        value_type(global.type, where);
        if (global.initializer == absent) {
            continue;
        }
        if (global.initializer >= image_.constants.size()) {
            invalid(where + ": initializer " + std::to_string(global.initializer) + " is out of range");
        }
        if (!system_->same(image_.constants[global.initializer].type, global.type)) {
            invalid(where + ": initializer type does not match the global");
        }
    }
}

void Validator::graphs() {
    for (std::size_t g = 0; g < image_.graphs.size(); ++g) {
        const auto& graph = image_.graphs[g];
        const ValidationSite where{"graph ", g};
        const std::uint64_t wires = std::uint64_t{graph.input_lanes} + graph.nodes.size();
        if (wires >= absent) {
            invalid(where + ": too many wires");
        }
        for (std::size_t n = 0; n < graph.nodes.size(); ++n) {
            const auto& node = graph.nodes[n];
            const std::uint64_t own = std::uint64_t{graph.input_lanes} + n;
            std::uint64_t previous = 0;
            for (std::size_t e = 0; e < node.edges.size(); ++e) {
                const auto source = node.edges[e].source;
                if (source >= own) {
                    invalid(where + " node " + std::to_string(n) + ": edge from wire " +
                            std::to_string(source) + " does not refer to an earlier wire");
                }
                if (e > 0 && source <= previous) {
                    invalid(where + " node " + std::to_string(n) +
                            ": edges are not sorted by unique source");
                }
                previous = source;
            }
        }
        for (auto output : graph.outputs) {
            if (output >= wires) {
                invalid(where + ": output wire " + std::to_string(output) + " is out of range");
            }
        }
    }
}

void Validator::imports() {
    std::set<std::pair<std::string, std::uint32_t>> seen;
    for (std::size_t i = 0; i < image_.imports.size(); ++i) {
        const auto& import = image_.imports[i];
        const ValidationSite where{"import ", i};
        if (!seen.emplace(import.name, import.interface_version).second) {
            invalid(where + ": duplicate import " + import.name + " version " +
                    std::to_string(import.interface_version));
        }
        for (auto parameter : import.parameter_types) {
            value_type(parameter, where.child(" parameter"));
        }
        type(import.success_type, where.child(" success"));
        type(import.error_type, where.child(" error"));
        not_aggregate(import.success_type, where.child(" success"));
        not_aggregate(import.error_type, where.child(" error"));
    }
}

// Whether an image type carries a kernel value of this kind: the scalar of
// the same width, text, or an array or list of the scalar element (a list
// only, when the runtime allocates it).
bool Validator::kernel_type(std::uint32_t index, kernels::Kind kind, bool list_only) const {
    using kernels::Kind;
    const auto& t = image_.types[index];
    if (kind == Kind::Text || kind == Kind::OutText) return t.kind == TypeKind::Text;
    if (kernels::scalar_kind(kind)) {
        if (kind == Kind::Bool) return t.kind == TypeKind::Bool;
        const auto kind_of = kernels::float_kind(kind) ? TypeKind::Float
                             : kernels::signed_kind(kind) ? TypeKind::Signed : TypeKind::Unsigned;
        return t.kind == kind_of && t.width == kernels::scalar_width(kind);
    }
    const auto element = kind == Kind::OutBytes ? Kind::U8 : kernels::element_kind(kind);
    if (t.kind != TypeKind::List && (list_only || t.kind != TypeKind::Array)) return false;
    return kernel_type(t.reference, element, false);
}

// Every KERN entry names a kernel of this runtime's table, at its ABI
// version, with the signature its kinds give (docs/runtime/Kernels.md).
void Validator::kernel_entries() {
    std::set<std::pair<std::string, std::uint32_t>> seen;
    for (std::size_t i = 0; i < image_.kernels.size(); ++i) {
        const auto& entry = image_.kernels[i];
        const ValidationSite where{"KERN: kernel ", i};
        if (!seen.emplace(entry.name, entry.abi_version).second) {
            invalid(where + ": duplicate kernel " + entry.name + " version " + std::to_string(entry.abi_version));
        }
        for (auto parameter : entry.parameter_types) value_type(parameter, where.child(" parameter"));
        type(entry.result_type, where.child(" result"));
        not_aggregate(entry.result_type, where.child(" result"));
        const auto* info = kernels::find_kernel(entry.name, entry.abi_version);
        if (!info) {
            fail(Kind::Unsupported, where + ": this runtime has no kernel " + entry.name + " version " +
                                        std::to_string(entry.abi_version));
        }
        const auto binding = kernels::plan_binding(*info);
        if (binding.problem) {
            fail(Kind::Unsupported, where + ": this runtime cannot bind kernel " + entry.name + ": " +
                                        binding.problem);
        }
        bool matches = entry.parameter_types.size() == binding.arguments.size();
        for (std::size_t p = 0; matches && p < binding.arguments.size(); ++p) {
            matches = kernel_type(entry.parameter_types[p], info->params[binding.arguments[p]], false);
        }
        const auto& result = image_.types[entry.result_type];
        switch (binding.result) {
        case kernels::ResultShape::Void:
            matches = matches && result.kind == TypeKind::Void;
            break;
        case kernels::ResultShape::Scalar:
        case kernels::ResultShape::Text:
        case kernels::ResultShape::Bytes:
            matches = matches && kernel_type(entry.result_type, binding.value_kind, true);
            break;
        case kernels::ResultShape::Outcome: {
            if (!matches || result.kind != TypeKind::Object) {
                matches = false;
                break;
            }
            const auto& fields = image_.layouts[result.reference].fields;
            const std::size_t count = binding.value_kind == kernels::Kind::Status ? 2 : 3;
            matches = fields.size() == count && is_unsigned(fields[0], 32) &&
                      image_.types[fields[1]].kind == TypeKind::Signed && image_.types[fields[1]].width == 64 &&
                      (count == 2 || kernel_type(fields[2], binding.value_kind, true));
            break;
        }
        }
        if (!matches) invalid(where + ": the signature does not match kernel " + entry.name);
    }
}

void Validator::assign(std::uint32_t actual, std::uint32_t expected, const ValidationSite& where) const {
    if (!system_->assignable(actual, expected)) {
        invalid(where + ": type " + std::to_string(actual) + " is not assignable to type " +
                std::to_string(expected));
    }
}

void Validator::value(const Function& function, const Block& block, const Value& item,
                      const ValidationSite& where) const {
    value_type(item.type, where);
    switch (item.kind) {
    case ValueKind::Slot:
        if (item.index >= function.frame_types.size()) {
            invalid(where + ": slot " + std::to_string(item.index) + " is out of range");
        }
        if (!system_->same(item.type, function.frame_types[item.index])) {
            invalid(where + ": descriptor type does not match slot " + std::to_string(item.index));
        }
        break;
    case ValueKind::Constant:
        if (item.index >= image_.constants.size()) {
            invalid(where + ": constant " + std::to_string(item.index) + " is out of range");
        }
        if (!system_->same(item.type, image_.constants[item.index].type)) {
            invalid(where + ": descriptor type does not match constant " + std::to_string(item.index));
        }
        break;
    case ValueKind::Lanes: {
        const auto& graph = image_.graphs[block.graph];
        const std::uint64_t end = std::uint64_t{item.index} + lane_count(image_.types[item.type]);
        if (end > graph.outputs.size()) {
            invalid(where + ": lanes " + std::to_string(item.index) + ".." + std::to_string(end) +
                    " exceed the graph's " + std::to_string(graph.outputs.size()) + " outputs");
        }
        break;
    }
    }
}

void Validator::result(const Function& function, std::uint32_t slot, std::uint32_t produced,
                       const ValidationSite& where) const {
    if (image_.types[produced].kind == TypeKind::Void) {
        if (slot != absent) {
            invalid(where + ": a void result requires an absent slot");
        }
        return;
    }
    if (slot == absent || slot >= function.frame_types.size()) {
        invalid(where + ": a nonvoid result requires a slot in the frame");
    }
    assign(produced, function.frame_types[slot], where.child(" result"));
}

void Validator::call_result(const Function& function, std::uint32_t slot, const Function& callee,
                            const ValidationSite& where) const {
    if (callee.more_results.empty()) {
        result(function, slot, callee.result_type, where);
        return;
    }
    // Several words land in consecutive slots from the result slot; an absent
    // slot discards all of them, which a single word cannot do.
    if (slot == absent) {
        return;
    }
    if (slot >= function.frame_types.size() || callee.more_results.size() >= function.frame_types.size() - slot) {
        invalid(where + ": the result words do not fit the frame from slot " + std::to_string(slot));
    }
    assign(callee.result_type, function.frame_types[slot], where.child(" result word 0"));
    for (std::size_t i = 0; i < callee.more_results.size(); ++i) {
        assign(callee.more_results[i], function.frame_types[slot + 1 + i],
               where.child(" result word ", i + 1));
    }
}

void Validator::continuation(const Function& function, std::uint32_t target, const ValidationSite& where) const {
    if (target >= function.blocks.size()) {
        invalid(where + ": block " + std::to_string(target) + " is out of range");
    }
}

void Validator::scheduler(const Function& function, const Exit& exit, const ValidationSite& where) const {
    const auto arity = [&](std::size_t count) {
        if (exit.arguments.size() != count) invalid(where + ": expects " + std::to_string(count) + " argument(s)");
    };
    const auto task_operand = [&] {
        arity(1);
        if (!is_unsigned(exit.arguments.front().type, 64)) invalid(where + ": task operand must have type uint64");
    };
    const auto require_slot_type = [&](auto predicate, const char* name) {
        if (exit.result_slot >= function.frame_types.size() || !predicate(function.frame_types[exit.result_slot])) {
            invalid(where + ": result slot must have type " + name);
        }
    };
    if (exit.scheduler != SchedulerOp::Spawn && exit.scheduler != SchedulerOp::ChannelOpen &&
        exit.scheduler != SchedulerOp::Select && exit.scheduler != SchedulerOp::ParallelStart &&
        exit.scheduler != SchedulerOp::RequestStart && exit.scheduler != SchedulerOp::RequestTake && exit.target != 0) {
        invalid(where + ": scheduler target must be zero for this operation");
    }
    if (is_request_operation(exit.scheduler) && image_.minor_version < started_request_minor_version) {
        invalid(where + ": started host request operations require NVR 1." +
                std::to_string(started_request_minor_version));
    }
    const auto is_signed64 = [&](std::uint32_t type) {
        return image_.types[type].kind == TypeKind::Signed && image_.types[type].width == 64;
    };
    const auto is_bool = [&](std::uint32_t type) { return image_.types[type].kind == TypeKind::Bool; };
    const auto no_result = [&] {
        if (exit.result_slot != absent) invalid(where + ": a void result requires an absent slot");
    };
    // A scheduler object is any object reference; the scheduler knows
    // which objects it has opened as channels or timers.
    const auto object_operand = [&](std::size_t index) {
        if (index >= exit.arguments.size() || image_.types[exit.arguments[index].type].kind != TypeKind::Object) {
            invalid(where + ": argument " + std::to_string(index) + " must be an object reference");
        }
    };
    const auto typed_operand = [&](std::size_t index, auto predicate, const char* name) {
        if (index >= exit.arguments.size() || !predicate(exit.arguments[index].type)) {
            invalid(where + ": argument " + std::to_string(index) + " must have type " + name);
        }
    };
    const auto unsigned64 = [&](std::uint32_t type) { return is_unsigned(type, 64); };
    const auto unsigned32 = [&](std::uint32_t type) { return is_unsigned(type, 32); };
    const auto sent_value = [&](std::size_t index) {
        if (index >= exit.arguments.size() || !is_transferable(image_, exit.arguments[index].type)) {
            invalid(where + ": argument " + std::to_string(index) + " is not transferable");
        }
    };
    switch (exit.scheduler) {
    case SchedulerOp::ScopeEnter:
        if (!exit.arguments.empty()) {
            if (image_.minor_version < scope_budget_minor_version)
                invalid(where + ": a scope budget requires NVR 1." + std::to_string(scope_budget_minor_version));
            arity(1);
            typed_operand(0, unsigned64, "uint64");
        }
        // With a slot, the identity of the new scope for its handle.
        if (exit.result_slot != absent) require_slot_type(unsigned64, "uint64");
        break;
    case SchedulerOp::ScopeExit:
        arity(0);
        no_result();
        break;
    case SchedulerOp::ScopeCancel:
        arity(1);
        typed_operand(0, unsigned64, "uint64");
        no_result();
        break;
    case SchedulerOp::ScopeIsCancelled:
        arity(1);
        typed_operand(0, unsigned64, "uint64");
        require_slot_type(is_bool, "bool");
        break;
    case SchedulerOp::ScopeSetDeadline:
        arity(2);
        typed_operand(0, unsigned64, "uint64");
        typed_operand(1, is_signed64, "int64");
        no_result();
        break;
    case SchedulerOp::ScopeDeadline:
        arity(1);
        typed_operand(0, unsigned64, "uint64");
        require_slot_type(is_signed64, "int64");
        break;
    case SchedulerOp::TaskCancelled:
        arity(0);
        require_slot_type(is_bool, "bool");
        break;
    case SchedulerOp::TaskDeadline:
        arity(0);
        require_slot_type(is_signed64, "int64");
        break;
    case SchedulerOp::Take:
        // The slot's type is checked against the value when it is taken.
        arity(0);
        if (exit.result_slot >= function.frame_types.size()) invalid(where + ": take needs a result slot");
        break;
    case SchedulerOp::ChannelOpen:
        arity(2);
        object_operand(0);
        typed_operand(1, is_signed64, "int64");
        if (exit.target >= image_.types.size() || image_.types[exit.target].kind == TypeKind::Void ||
            !is_transferable(image_, exit.target)) {
            invalid(where + ": the channel's element type must be a transferable type");
        }
        no_result();
        break;
    case SchedulerOp::ChannelSend:
    case SchedulerOp::ChannelTrySend:
        arity(2);
        object_operand(0);
        sent_value(1);
        require_slot_type(unsigned32, "uint32");
        break;
    case SchedulerOp::ChannelReceive:
    case SchedulerOp::ChannelTryReceive:
    case SchedulerOp::TimerWait:
        arity(1);
        object_operand(0);
        require_slot_type(unsigned32, "uint32");
        break;
    case SchedulerOp::ChannelClose:
        arity(1);
        object_operand(0);
        no_result();
        break;
    case SchedulerOp::TimerOpen:
        arity(2);
        object_operand(0);
        typed_operand(1, is_signed64, "int64");
        no_result();
        break;
    case SchedulerOp::GuardOpen:
        // The guarded value may have any type: it never leaves the guard
        // except to the one task that has entered.
        arity(2);
        object_operand(0);
        no_result();
        break;
    case SchedulerOp::GuardEnter:
        // The slot's type is checked against the guarded value on entry.
        arity(1);
        object_operand(0);
        if (exit.result_slot >= function.frame_types.size()) invalid(where + ": guard-enter needs a result slot");
        break;
    case SchedulerOp::GuardExit:
        arity(1);
        object_operand(0);
        no_result();
        break;
    case SchedulerOp::ParallelStart: {
        // The item runs the target with one transferable argument, under
        // its own step and heap-cell limits, and yields its identity.
        if (exit.target >= image_.functions.size()) {
            invalid(where + ": function " + std::to_string(exit.target) + " is out of range");
        }
        const auto& callee = image_.functions[exit.target];
        if (!callee.more_results.empty()) {
            invalid(where + ": a parallel item cannot return several words");
        }
        arity(3);
        if (callee.parameter_count != 1) invalid(where + ": a parallel item's function takes one argument");
        assign(exit.arguments[0].type, callee.frame_types[0], where.child(" argument 0"));
        if (!is_transferable(image_, exit.arguments[0].type) || !is_transferable(image_, callee.frame_types[0])) {
            invalid(where + ": a parallel item's argument is not transferable");
        }
        if (image_.types[callee.result_type].kind == TypeKind::Void || !is_transferable(image_, callee.result_type)) {
            invalid(where + ": a parallel item's result is not a transferable value");
        }
        typed_operand(1, is_signed64, "int64");
        typed_operand(2, is_signed64, "int64");
        require_slot_type(unsigned64, "uint64");
        break;
    }
    case SchedulerOp::ParallelFinish:
        // A list of item identities in, the array of their results out. Each
        // result is checked against the array's element type as it arrives.
        if (image_.minor_version >= 7 && exit.arguments.size() == 2) {
            typed_operand(1, unsigned64, "a uint64 region token");
        } else {
            arity(1);
        }
        typed_operand(0, [&](std::uint32_t type) {
            return image_.types[type].kind == TypeKind::List && is_unsigned(image_.types[type].reference, 64);
        }, "a list of uint64");
        require_slot_type([&](std::uint32_t type) {
            return image_.types[type].kind == TypeKind::Array && !collection_components(image_, type);
        }, "an array");
        break;
    case SchedulerOp::RequestStart: {
        // A host request that does not park its task (NVR 1.14). The
        // arguments are the import's, as for a host exit; the result is the
        // request's uint64 handle. A wait reports an error as its uint32
        // code, so the import's error type must be uint32.
        if (exit.target >= image_.imports.size()) {
            invalid(where + ": request-start: invalid import " + std::to_string(exit.target));
        }
        const auto& import = image_.imports[exit.target];
        arity(import.parameter_types.size());
        for (std::size_t a = 0; a < exit.arguments.size(); ++a) {
            assign(exit.arguments[a].type, import.parameter_types[a], where.child(" argument ", a));
        }
        if (!is_unsigned(import.error_type, 32)) {
            invalid(where + ": request-start: the import's error type must be uint32");
        }
        require_slot_type(unsigned64, "uint64");
        break;
    }
    case SchedulerOp::RequestWait:
        // The outcome: 0 for success, or 1 | code << 32 for an error.
        arity(1);
        typed_operand(0, unsigned64, "uint64");
        require_slot_type(unsigned64, "uint64");
        break;
    case SchedulerOp::RequestTake:
        // The target is the type of the success value taken; the scheduler
        // checks it against the request's import when it is taken.
        arity(1);
        typed_operand(0, unsigned64, "uint64");
        if (exit.target >= image_.types.size()) {
            invalid(where + ": request-take: type " + std::to_string(exit.target) + " is out of range");
        }
        result(function, exit.result_slot, exit.target, where.child(" request-take"));
        break;
    case SchedulerOp::RequestCancel:
    case SchedulerOp::RequestDrop:
        arity(1);
        typed_operand(0, unsigned64, "uint64");
        no_result();
        break;
    case SchedulerOp::Select: {
        // Flags in the target: bit 0 says a default arm follows the listed
        // ones. Each arm is a uint32 constant kind and its operands.
        if (exit.target > 1) invalid(where + ": select flags must be 0 or 1");
        std::size_t index = 0;
        std::size_t arms = 0;
        while (index < exit.arguments.size()) {
            const auto& kind = exit.arguments[index];
            if (kind.kind != ValueKind::Constant || !is_unsigned(kind.type, 32)) {
                invalid(where + ": a select arm begins with a uint32 constant");
            }
            std::uint32_t code = 0;
            const auto& payload = image_.constants[kind.index].payload;
            for (std::size_t byte = 0; byte < payload.size() && byte < 4; ++byte) {
                code |= static_cast<std::uint32_t>(payload[byte]) << (8 * byte);
            }
            if (code >= select_arm_count) invalid(where + ": invalid select arm kind " + std::to_string(code));
            switch (static_cast<SelectArm>(code)) {
            case SelectArm::Receive:
            case SelectArm::Timer:
                object_operand(index + 1);
                index += 2;
                break;
            case SelectArm::Send:
                object_operand(index + 1);
                sent_value(index + 2);
                index += 3;
                break;
            case SelectArm::Join:
                typed_operand(index + 1, unsigned64, "uint64");
                index += 2;
                break;
            case SelectArm::Request:
                if (image_.minor_version < started_request_minor_version) {
                    invalid(where + ": a request select arm requires NVR 1." +
                            std::to_string(started_request_minor_version));
                }
                typed_operand(index + 1, unsigned64, "uint64");
                index += 2;
                break;
            }
            ++arms;
        }
        if (arms == 0) invalid(where + ": select needs at least one arm");
        require_slot_type(unsigned64, "uint64");
        break;
    }
    case SchedulerOp::Spawn: {
        if (exit.target >= image_.functions.size()) {
            invalid(where + ": function " + std::to_string(exit.target) + " is out of range");
        }
        const auto& callee = image_.functions[exit.target];
        // A task's result crosses the task boundary as one transferable word.
        if (!callee.more_results.empty()) {
            invalid(where + ": a spawned task cannot return several words");
        }
        arity(callee.parameter_count);
        for (std::size_t i = 0; i < exit.arguments.size(); ++i) {
            const auto actual = exit.arguments[i].type;
            const auto expected = callee.frame_types[i];
            const auto argument = where.child(" argument ", i);
            assign(actual, expected, argument);
            if (!is_transferable(image_, actual) || !is_transferable(image_, expected)) {
                invalid(argument + ": spawn argument is not transferable");
            }
        }
        // Without a slot the task has no handle: nothing can join it, and
        // the scheduler releases it when it finishes.
        if (exit.result_slot != absent) {
            require_slot_type([&](std::uint32_t type) { return is_unsigned(type, 64); }, "uint64");
        }
        break;
    }
    case SchedulerOp::Join:
        task_operand();
        if (exit.result_slot != absent && exit.result_slot >= function.frame_types.size()) {
            invalid(where + ": join result slot is out of range");
        }
        break;
    case SchedulerOp::IsFinished:
        task_operand();
        require_slot_type([&](std::uint32_t type) { return image_.types[type].kind == TypeKind::Bool; }, "bool");
        break;
    }
    continuation(function, exit.resume, where);
}

// An append-run batches the iterations of the loop around it, so its index
// and end must be that loop's (docs/runtime/NVR.md, "Managed list runs"; the
// converter emits nothing else). The index is a slot that receives the run's
// result; the end is another slot. The run resumes at the latch, whose first
// exit continues to the loop's head and assigns the index, not the end. The
// head tests exactly the index and the end slots, and its first exit, the
// body, reaches the run's block in at most 16 first exits, none of which
// writes either slot. The kind must match the body's shape (below). Anything
// else would let a batch append iterations the loop never makes, or charge
// them other steps, which the element-wise path (under a block observer, a
// scheduler or a fleet) would not. The graphs' arithmetic (the head's test,
// the latch's increment) is not checked.
void Validator::append_run_loop(const Function& function, const Exit& exit, const ValidationSite& where) const {
    const auto& index = exit.arguments[1];
    const auto& end = exit.arguments[2];
    if (index.kind != ValueKind::Slot || exit.result_slot != index.index) {
        invalid(where + ": append-run index is not the slot that receives its result");
    }
    const auto not_the_loop = [&]() { invalid(where + ": append-run end is not its loop's bound"); };
    if (end.kind != ValueKind::Slot || end.index == index.index) not_the_loop();
    const auto& blocks = function.blocks;
    const auto writes = [&](const Exit& e) {
        if (e.result_slot == index.index || e.result_slot == end.index) return true;
        return std::any_of(e.assignments.begin(), e.assignments.end(),
                           [&](const Assignment& a) { return a.slot == index.index || a.slot == end.index; });
    };
    if (exit.resume >= blocks.size() || blocks[exit.resume].exits.empty()) not_the_loop();
    const auto& latch = blocks[exit.resume].exits.front();
    if (latch.kind != ExitKind::Continue || latch.resume >= blocks.size() ||
        std::any_of(latch.assignments.begin(), latch.assignments.end(), [&](const Assignment& a) { return a.slot == end.index; }) ||
        std::none_of(latch.assignments.begin(), latch.assignments.end(), [&](const Assignment& a) { return a.slot == index.index; })) {
        not_the_loop();
    }
    const auto& head = blocks[latch.resume];
    const auto is_slot = [](const Value& v, std::uint32_t slot) { return v.kind == ValueKind::Slot && v.index == slot; };
    if (head.inputs.size() != 2 ||
        !((is_slot(head.inputs[0], index.index) && is_slot(head.inputs[1], end.index)) ||
          (is_slot(head.inputs[0], end.index) && is_slot(head.inputs[1], index.index))) ||
        head.exits.empty() || head.exits.front().kind != ExitKind::Continue || writes(head.exits.front())) {
        not_the_loop();
    }
    // The body's blocks, from the head's first exit to the run's block.
    std::vector<const Exit*> body;
    std::uint32_t at = head.exits.front().resume;
    for (int hops = 0;; ++hops) {
        if (hops > 16 || at >= blocks.size() || blocks[at].exits.empty()) not_the_loop();
        const auto& exits = blocks[at].exits;
        if (std::any_of(exits.begin(), exits.end(), [&](const Exit& e) { return &e == &exit; })) break;
        const auto& next = exits.front();
        if ((next.kind != ExitKind::Continue && next.kind != ExitKind::State) || writes(next)) not_the_loop();
        body.push_back(&next);
        at = next.resume;
    }
    // The kind fixes the steps a batch charges per iteration, which are the
    // loop's blocks: the head, the body, the run's block and the latch. So
    // its shape must be the kind's: a repeat reads nothing; a byte range
    // reads the element it appends (the run's byte) from the source just
    // before the run; kind 3 first reads the builder's backing-list field;
    // kind 4 appends three bytes of its group before the run's.
    const auto kind = static_cast<AppendRunKind>(exit.immediate);
    const std::size_t steps = kind == AppendRunKind::Repeat ? 3 : kind == AppendRunKind::TextFieldRange ? 5
                            : kind == AppendRunKind::TextQuadRange ? 10 : 4;
    const auto wrong_kind = [&]() { invalid(where + ": append-run kind does not match its loop"); };
    if (body.size() + 3 != steps) wrong_kind();
    const auto is_op = [](const Exit* e, StateOp op) { return e->kind == ExitKind::State && e->operation == op; };
    if (kind != AppendRunKind::Repeat) {
        const auto* read = body.back();
        if (!is_op(read, StateOp::ReadElement) || exit.arguments[3].kind != ValueKind::Slot ||
            read->result_slot != exit.arguments[3].index || read->arguments.empty() ||
            !(read->arguments.front() == exit.arguments[4])) {
            wrong_kind();
        }
    }
    if (kind == AppendRunKind::TextFieldRange && !is_op(body.front(), StateOp::ReadField)) wrong_kind();
    if (kind == AppendRunKind::TextQuadRange &&
        std::count_if(body.begin(), body.end(), [&](const Exit* e) { return is_op(e, StateOp::AppendElement); }) != 3) {
        wrong_kind();
    }
}

void Validator::state(const Function& function, const Exit& exit,
                      const ValidationSite& where) const {
    const auto& args = exit.arguments;
    auto arity = [&](std::size_t expected) {
        if (args.size() != expected) {
            invalid(where + ": expects " + std::to_string(expected) + " argument(s)");
        }
    };
    auto zero_immediate = [&] {
        if (exit.immediate != 0) {
            invalid(where + ": immediate must be zero");
        }
    };
    auto kind_of = [&](std::size_t argument) { return image_.types[args[argument].type].kind; };
    auto require_kind = [&](std::size_t argument, std::initializer_list<TypeKind> kinds) {
        if (std::find(kinds.begin(), kinds.end(), kind_of(argument)) == kinds.end()) {
            invalid(where + ": argument " + std::to_string(argument) + " has the wrong type");
        }
    };
    auto require_index = [&](std::size_t argument) {
        if (!is_unsigned(args[argument].type, 64)) {
            invalid(where + ": argument " + std::to_string(argument) + " must be an unsigned 64-bit index");
        }
    };
    auto require_token = [&](std::size_t argument) {
        // A region token is a uint64 (NVR 1.7); any other operand type is not one.
        if (!is_unsigned(args[argument].type, 64)) {
            invalid(where + ": argument " + std::to_string(argument) + " must be a uint64 region token");
        }
    };
    auto no_result = [&] {
        if (exit.result_slot != absent) {
            invalid(where + ": a void result requires an absent slot");
        }
    };
    auto result_of = [&](std::uint32_t produced) { result(function, exit.result_slot, produced, where); };
    auto require_slot_type = [&](auto predicate, const char* what) {
        if (exit.result_slot == absent || exit.result_slot >= function.frame_types.size() ||
            !predicate(function.frame_types[exit.result_slot])) {
            invalid(where + ": result slot must have type " + what);
        }
    };
    auto field_types = [&](std::size_t argument) -> const std::vector<std::uint32_t>& {
        return image_.layouts[image_.types[args[argument].type].reference].fields;
    };
    auto element_type = [&](std::size_t argument) { return image_.types[args[argument].type].reference; };
    // The component types of the aggregate elements of the collection that
    // argument names, or null for a collection of single words.
    auto components = [&](std::size_t argument) { return collection_components(image_, args[argument].type); };
    auto single_words = [&](std::size_t argument, const char* operation) {
        if (components(argument) != nullptr) {
            invalid(where + ": " + operation + " cannot address an aggregate element; use a component operation");
        }
    };

    const bool extended = extended_reference_state(exit);
    if (extended && image_.minor_version < hooks_minor_version)
        invalid(where + ": reference state operation requires NVR 1.8");
    if (image_.minor_version >= no_hooks_minor_version && (extended || is_hook_operation(exit.operation)))
        invalid(where + ": class hooks were removed in NVR 1." + std::to_string(no_hooks_minor_version) + ": " +
                (exit.operation == StateOp::HookEnter   ? std::string("hook-enter")
                 : exit.operation == StateOp::HookLeave ? std::string("hook-leave")
                 : exit.operation == StateOp::ClassCast ? std::string("a cast that checks a nil's policy")
                 : exit.operation == StateOp::ReadField || exit.operation == StateOp::ReadGlobal
                     ? std::string("a read with a typed fallback")
                     : std::string("a write of a whole destination")));
    switch (exit.operation) {
    case StateOp::ReadComponent:
    case StateOp::WriteComponent: {
        const bool write = exit.operation == StateOp::WriteComponent;
        if (!extended) arity(write ? 3 : 2);
        require_kind(0, {TypeKind::Array, TypeKind::List});
        const auto* words = components(0);
        if (words == nullptr) invalid(where + ": a component operation needs a collection of aggregates");
        if (exit.immediate >= words->size()) {
            invalid(where + ": component " + std::to_string(exit.immediate) + " is out of range");
        }
        require_index(1);
        if (write) {
            if (args.size() - 2 > words->size() - exit.immediate) invalid(where + ": component write exceeds element");
            for (std::size_t i = 2; i < args.size(); ++i)
                assign(args[i].type, (*words)[exit.immediate + i - 2], where.child(" component value"));
            no_result();
        } else {
            result_of((*words)[exit.immediate]);
        }
        break;
    }
    case StateOp::HookEnter:
        if (args.size() == 3) {
            require_kind(2, {TypeKind::Text});
            if (args[2].kind != ValueKind::Constant) invalid(where + ": a policy name must be a text constant");
        } else arity(2);
        if (exit.immediate > 1) invalid(where + ": a class hook event is a get (0) or a set (1)");
        if (!is_unsigned(args[0].type, 32)) invalid(where + ": argument 0 must be a uint32 policy word");
        if (image_.types[args[1].type].kind != TypeKind::Object)
            invalid(where + ": argument 1 must be a class reference");
        no_result();
        break;
    case StateOp::ConcatText:
        if (args.size() < 2) invalid(where + ": a text concatenation takes at least two arguments");
        zero_immediate();
        for (std::size_t i = 0; i < args.size(); ++i) require_kind(i, {TypeKind::Text});
        require_slot_type([&](std::uint32_t slot) { return image_.types[slot].kind == TypeKind::Text; }, "text");
        break;
    case StateOp::HookLeave:
        arity(0);
        zero_immediate();
        no_result();
        break;
    case StateOp::EnterRegion:
        arity(0);
        zero_immediate();
        require_slot_type([&](std::uint32_t slot) { return is_unsigned(slot, 64); }, "uint64");
        break;
    case StateOp::ReleaseRegion:
        arity(1);
        zero_immediate();
        require_token(0);
        no_result();
        break;
    case StateOp::RegionObject:
        arity(1);
        require_token(0);
        if (exit.immediate >= image_.layouts.size()) {
            invalid(where + ": layout " + std::to_string(exit.immediate) + " is out of range");
        }
        require_slot_type([&](std::uint32_t slot) {
            const auto& t = image_.types[slot];
            return t.kind == TypeKind::Object && system_->derives(exit.immediate, t.reference);
        }, "a reference to the allocated layout");
        break;
    case StateOp::RegionCollection:
    case StateOp::RegionRepeat: {
        if (args.empty()) invalid(where + ": expects a region token");
        require_token(0);
        if (exit.immediate >= image_.types.size()) {
            invalid(where + ": type " + std::to_string(exit.immediate) + " is out of range");
        }
        const auto& collection = image_.types[exit.immediate];
        if (collection.kind != TypeKind::Array && collection.kind != TypeKind::List) {
            invalid(where + ": immediate must name an array or list type");
        }
        // The words follow the token, as the operands of the allocation that
        // does not take one.
        const auto* words = collection_components(image_, exit.immediate);
        const std::size_t width = words ? words->size() : 1;
        std::size_t first = 1;
        if (exit.operation == StateOp::RegionRepeat) {
            arity(2 + width);
            require_index(1);
            first = 2;
        } else if ((args.size() - 1) % width != 0) {
            invalid(where + ": " + std::to_string(args.size() - 1) + " words are not a whole number of " +
                    std::to_string(width) + "-component elements");
        }
        for (std::size_t i = first; i < args.size(); ++i) {
            const auto expected = words ? (*words)[(i - first) % width] : collection.reference;
            assign(args[i].type, expected, where.child(" element ", i));
        }
        result_of(exit.immediate);
        break;
    }
    case StateOp::MoveToRegion:
        arity(2);
        if (exit.immediate > 1) invalid(where + ": unknown move-to-region mode");
        if (exit.immediate == 1) require_kind(0, {TypeKind::Array});
        else require_kind(0, {TypeKind::Object, TypeKind::Array, TypeKind::List});
        require_token(1);
        no_result();
        break;
    case StateOp::Kernel: {
        if (exit.immediate >= image_.kernels.size()) {
            invalid(where + ": kernel " + std::to_string(exit.immediate) + " is out of range");
        }
        const auto& kernel = image_.kernels[exit.immediate];
        arity(kernel.parameter_types.size());
        for (std::size_t i = 0; i < args.size(); ++i) {
            assign(args[i].type, kernel.parameter_types[i], where.child(" argument ", i));
        }
        result_of(kernel.result_type);
        break;
    }
    case StateOp::AllocateObject:
        arity(0);
        if (exit.immediate >= image_.layouts.size()) {
            invalid(where + ": layout " + std::to_string(exit.immediate) + " is out of range");
        }
        require_slot_type([&](std::uint32_t slot) {
            const auto& t = image_.types[slot];
            return t.kind == TypeKind::Object && system_->derives(exit.immediate, t.reference);
        }, "a reference to the allocated layout");
        break;
    case StateOp::RetainCellStorage:
        arity(1);
        zero_immediate();
        if (image_.minor_version < pointer_minor_version) invalid(where + ": retaining cell storage requires NVR 1.11");
        require_kind(0, {TypeKind::Object});
        require_slot_type([&](std::uint32_t slot) { return slot == args[0].type; }, "the cell argument type");
        break;
    case StateOp::RegisterSoftCell:
        arity(1);
        zero_immediate();
        if (image_.minor_version < soft_minor_version) invalid(where + ": registering a soft cell requires NVR 1.13");
        require_kind(0, {TypeKind::Object});
        require_slot_type([&](std::uint32_t slot) { return slot == args[0].type; }, "the soft cell argument type");
        {
            // Eviction writes nil to field 0, which only an object reference (a class, an interface,
            // or the one word of an optional of either) holds. A derived layout begins with these
            // fields, and the runtime refuses one that has more.
            const auto& fields = field_types(0);
            if (fields.size() != 3 || image_.types[fields[0]].kind != TypeKind::Object ||
                image_.types[fields[1]].kind != TypeKind::Bool || image_.types[fields[2]].kind != TypeKind::Bool) {
                invalid(where + ": a soft cell is an object of three fields: an object reference and two bools");
            }
        }
        break;
    case StateOp::RetainObjectStorage:
        arity(1);
        zero_immediate();
        if (image_.minor_version < object_storage_minor_version)
            invalid(where + ": retaining object storage requires NVR 1.12");
        require_kind(0, {TypeKind::Object});
        require_slot_type([&](std::uint32_t slot) { return slot == args[0].type; }, "the object argument type");
        break;
    case StateOp::ReadTag:
        arity(1);
        zero_immediate();
        require_kind(0, {TypeKind::Object});
        require_slot_type([&](std::uint32_t slot) { return is_unsigned(slot, 32); }, "uint32");
        break;
    case StateOp::ReadField:
        arity(extended ? 2 : 1);
        require_kind(0, {TypeKind::Object});
        if (exit.immediate >= field_types(0).size()) {
            invalid(where + ": field " + std::to_string(exit.immediate) + " is out of range");
        }
        if (extended) assign(args[1].type, field_types(0)[exit.immediate], where.child(" fallback"));
        result_of(field_types(0)[exit.immediate]);
        break;
    case StateOp::WriteField:
        if (!extended) arity(2);
        require_kind(0, {TypeKind::Object});
        if (exit.immediate >= field_types(0).size()) {
            invalid(where + ": field " + std::to_string(exit.immediate) + " is out of range");
        }
        if (args.size() - 1 > field_types(0).size() - exit.immediate) invalid(where + ": field write exceeds layout");
        for (std::size_t i = 1; i < args.size(); ++i)
            assign(args[i].type, field_types(0)[exit.immediate + i - 1], where.child(" field value"));
        no_result();
        break;
    case StateOp::FreeObject:
        arity(1);
        zero_immediate();
        require_kind(0, {TypeKind::Object});
        no_result();
        break;
    case StateOp::ReadGlobal:
        arity(extended ? 1 : 0);
        if (exit.immediate >= image_.globals.size()) {
            invalid(where + ": global " + std::to_string(exit.immediate) + " is out of range");
        }
        if (extended) assign(args[0].type, image_.globals[exit.immediate].type, where.child(" fallback"));
        result_of(image_.globals[exit.immediate].type);
        break;
    case StateOp::WriteGlobal:
        if (!extended) arity(1);
        if (exit.immediate >= image_.globals.size()) {
            invalid(where + ": global " + std::to_string(exit.immediate) + " is out of range");
        }
        if (args.size() > image_.globals.size() - exit.immediate) invalid(where + ": global write exceeds table");
        for (std::size_t i = 0; i < args.size(); ++i)
            assign(args[i].type, image_.globals[exit.immediate + i].type, where.child(" global value"));
        no_result();
        break;
    case StateOp::RepeatCollection:
    case StateOp::AllocateCollection: {
        if (exit.immediate >= image_.types.size()) {
            invalid(where + ": type " + std::to_string(exit.immediate) + " is out of range");
        }
        const auto& collection = image_.types[exit.immediate];
        if (collection.kind != TypeKind::Array && collection.kind != TypeKind::List) {
            invalid(where + ": immediate must name an array or list type");
        }
        std::size_t first = 0;
        const auto* words = collection_components(image_, exit.immediate);
        const std::size_t width = words ? words->size() : 1;
        if (exit.operation == StateOp::RepeatCollection) {
            if (words) arity(1 + width);
            else arity(2);
            require_index(0);
            first = 1;
        } else if (args.size() % width != 0) {
            invalid(where + ": " + std::to_string(args.size()) + " words are not a whole number of " +
                    std::to_string(width) + "-component elements");
        }
        for (std::size_t i = first; i < args.size(); ++i) {
            const auto expected = words ? (*words)[(i - first) % width] : collection.reference;
            assign(args[i].type, expected, where.child(" element ", i));
        }
        result_of(exit.immediate);
        break;
    }
    case StateOp::ReadLength:
        arity(1);
        zero_immediate();
        require_kind(0, {TypeKind::Array, TypeKind::List, TypeKind::Text, TypeKind::Bytes});
        require_slot_type([&](std::uint32_t slot) { return is_unsigned(slot, 64); }, "uint64");
        break;
    case StateOp::ReadElement:
        arity(2);
        zero_immediate();
        require_kind(0, {TypeKind::Array, TypeKind::List, TypeKind::Text, TypeKind::Bytes});
        single_words(0, "read-element");
        require_index(1);
        if (kind_of(0) == TypeKind::Text || kind_of(0) == TypeKind::Bytes) {
            require_slot_type([&](std::uint32_t slot) { return is_unsigned(slot, 8); }, "uint8");
        } else {
            result_of(element_type(0));
        }
        break;
    case StateOp::WriteElement:
        arity(3);
        zero_immediate();
        require_kind(0, {TypeKind::Array, TypeKind::List});
        single_words(0, "write-element");
        require_index(1);
        assign(args[2].type, element_type(0), where.child(" element value"));
        no_result();
        break;
    case StateOp::AppendElement: {
        zero_immediate();
        if (args.empty()) invalid(where + ": expects 2 argument(s)");
        require_kind(0, {TypeKind::List});
        // An aggregate element is appended as its components, in order.
        if (const auto* words = components(0)) {
            arity(1 + words->size());
            for (std::size_t i = 0; i < words->size(); ++i) {
                assign(args[1 + i].type, (*words)[i], where.child(" component value ", i));
            }
        } else {
            arity(2);
            assign(args[1].type, element_type(0), where.child(" element value"));
        }
        no_result();
        break;
    }
    case StateOp::AppendRun: {
        if (image_.minor_version < append_run_minor_version) invalid(where + ": append-run requires NVR 1.10");
        if (args.size() < 4) invalid(where + ": append-run takes at least four arguments");
        require_kind(0, {TypeKind::List});
        const auto i32 = [&](std::uint32_t index) {
            const auto& type = image_.types[index];
            return type.kind == TypeKind::Signed && type.width == 32;
        };
        if (!i32(args[1].type) || !i32(args[2].type)) invalid(where + ": append-run bounds must be int32");
        require_slot_type(i32, "int32");
        switch (static_cast<AppendRunKind>(exit.immediate)) {
        case AppendRunKind::Repeat:
            if (const auto* words = components(0)) {
                arity(3 + words->size());
                for (std::size_t i = 0; i < words->size(); ++i) {
                    assign(args[3 + i].type, (*words)[i], where.child(" component value ", i));
                }
            } else {
                arity(4);
                assign(args[3].type, element_type(0), where.child(" element value"));
            }
            break;
        case AppendRunKind::ByteRange:
        case AppendRunKind::TextRange:
        case AppendRunKind::TextFieldRange:
        case AppendRunKind::TextQuadRange:
            arity(5);
            if (!is_unsigned(element_type(0), 8) || !is_unsigned(args[3].type, 8))
                invalid(where + ": append-run byte range requires a uint8 list and element");
            if (exit.immediate == static_cast<std::uint32_t>(AppendRunKind::ByteRange)) {
                require_kind(4, {TypeKind::List});
                if (!is_unsigned(element_type(4), 8)) invalid(where + ": append-run source must be a uint8 list");
            } else {
                require_kind(4, {TypeKind::Text});
            }
            break;
        default:
            invalid(where + ": unknown append-run kind");
        }
        append_run_loop(function, exit, where);
        break;
    }
    case StateOp::RemoveElement:
        arity(2);
        zero_immediate();
        require_kind(0, {TypeKind::List});
        require_index(1);
        no_result();
        break;
    case StateOp::ReadVersion:
        arity(1);
        zero_immediate();
        require_kind(0, {TypeKind::List});
        require_slot_type([&](std::uint32_t slot) { return is_unsigned(slot, 64); }, "uint64");
        break;
    case StateOp::ConstructText: {
        arity(1);
        if (exit.immediate >= image_.types.size()) {
            invalid(where + ": type " + std::to_string(exit.immediate) + " is out of range");
        }
        const auto kind = image_.types[exit.immediate].kind;
        if (kind != TypeKind::Text && kind != TypeKind::Bytes) {
            invalid(where + ": immediate must name a text or bytes type");
        }
        require_kind(0, {TypeKind::Array, TypeKind::List});
        if (!is_unsigned(element_type(0), 8)) {
            invalid(where + ": argument must hold uint8 elements");
        }
        result_of(exit.immediate);
        break;
    }
    case StateOp::TextSlice:
        arity(3);
        zero_immediate();
        require_kind(0, {TypeKind::Text});
        require_index(1);
        require_index(2);
        require_slot_type([&](std::uint32_t slot) { return image_.types[slot].kind == TypeKind::Text; }, "text");
        break;
    case StateOp::TextFromUtf8: {
        arity(1);
        require_kind(0, {TypeKind::Array, TypeKind::List});
        if (!is_unsigned(element_type(0), 8)) {
            invalid(where + ": argument must hold uint8 elements");
        }
        if (exit.immediate >= image_.layouts.size()) {
            invalid(where + ": immediate must name a UTF-8 result layout");
        }
        const auto& layout = image_.layouts[exit.immediate];
        if (layout.parent != absent || layout.fields.size() != 2 ||
            image_.types[layout.fields[0]].kind != TypeKind::Bool ||
            image_.types[layout.fields[1]].kind != TypeKind::Text) {
            invalid(where + ": UTF-8 result layout must hold a bool and text");
        }
        require_slot_type([&](std::uint32_t slot) {
            const auto& t = image_.types[slot];
            return t.kind == TypeKind::Object && t.reference == exit.immediate;
        }, "an object with the UTF-8 result layout");
        break;
    }
    case StateOp::TextEqual:
        arity(2);
        zero_immediate();
        require_kind(0, {TypeKind::Text});
        require_kind(1, {TypeKind::Text});
        require_slot_type([&](std::uint32_t slot) { return image_.types[slot].kind == TypeKind::Bool; }, "bool");
        break;
    case StateOp::ScalarText:
        zero_immediate();
        if (args.size() == 1) {
            require_kind(0, {TypeKind::Bool, TypeKind::Unsigned, TypeKind::Signed, TypeKind::Float, TypeKind::BFloat});
        } else {
            if (args.empty()) invalid(where + ": scalar text requires at least one argument");
            require_kind(0, {TypeKind::Unsigned, TypeKind::Signed});
            if (image_.types[args[0].type].width != 32) invalid(where + ": enum ordinal must have width 32");
            for (std::size_t i = 1; i < args.size(); ++i) require_kind(i, {TypeKind::Text});
        }
        require_slot_type([&](std::uint32_t slot) { return image_.types[slot].kind == TypeKind::Text; }, "text");
        break;
    case StateOp::ClassHash:
        arity(1);
        zero_immediate();
        require_kind(0, {TypeKind::Object});
        require_slot_type([&](std::uint32_t slot) {
            return image_.types[slot].kind == TypeKind::Unsigned && image_.types[slot].width == 32;
        }, "uint32");
        break;
    case StateOp::ClassText:
        arity(2);
        zero_immediate();
        require_kind(0, {TypeKind::Object});
        require_kind(1, {TypeKind::Text});
        require_slot_type([&](std::uint32_t slot) { return image_.types[slot].kind == TypeKind::Text; }, "text");
        break;
    case StateOp::ClassIs:
    case StateOp::ClassCast:
        arity(extended ? 2 : 1);
        if (extended && !is_unsigned(args[1].type, 32)) invalid(where + ": cast policy must be uint32");
        require_kind(0, {TypeKind::Object});
        if (exit.immediate >= image_.layouts.size()) invalid(where + ": class layout is out of range");
        require_slot_type([&](std::uint32_t slot) {
            const auto& t = image_.types[slot];
            return exit.operation == StateOp::ClassIs ? t.kind == TypeKind::Bool :
                t.kind == TypeKind::Object && t.reference == exit.immediate;
        }, "the result of a class test or cast");
        break;
    }
}

void Validator::block(std::uint32_t function_index, std::uint32_t index) {
    const auto& function = image_.functions[function_index];
    const auto& item = function.blocks[index];
    const ValidationSite owner{"function ", function_index};
    const auto where = owner.child(" block ", index);
    const auto& tokens = token_slots_[function_index];
    if (item.graph >= image_.graphs.size()) {
        invalid(where + ": graph " + std::to_string(item.graph) + " is out of range");
    }
    const auto& graph = image_.graphs[item.graph];
    std::uint64_t lanes = 0;
    for (std::size_t i = 0; i < item.inputs.size(); ++i) {
        const auto& input = item.inputs[i];
        const auto input_where = where.child(" input ", i);
        if (input.kind == ValueKind::Lanes) {
            invalid(input_where + ": only frame slots and constants may supply graph inputs");
        }
        value(function, item, input, input_where);
        lanes += lane_count(image_.types[input.type]);
    }
    if (lanes != graph.input_lanes) {
        invalid(where + ": inputs supply " + std::to_string(lanes) + " lanes but the graph takes " +
                std::to_string(graph.input_lanes));
    }
    if (item.exits.empty()) {
        invalid(where + ": a block needs at least one exit");
    }
    if (item.exits.size() == 1) {
        if (item.selector_start != 0) {
            invalid(where + ": a block with one exit has selector start zero");
        }
    } else if (std::uint64_t{item.selector_start} + selector_lanes(item.exits.size()) > graph.outputs.size()) {
        invalid(where + ": selector lanes exceed the graph outputs");
    }

    for (std::size_t e = 0; e < item.exits.size(); ++e) {
        const auto& exit = item.exits[e];
        const auto exit_where = where.child(" exit ", e);
        std::set<std::uint32_t> destinations;
        if ((exit.kind == ExitKind::Trap || exit.kind == ExitKind::MessageTrap) && !exit.assignments.empty()) {
            invalid(exit_where + ": a trap exit has no assignments");
        }
        for (const auto& assignment : exit.assignments) {
            if (assignment.slot >= function.frame_types.size()) {
                invalid(exit_where + ": destination slot " + std::to_string(assignment.slot) + " is out of range");
            }
            if (!destinations.insert(assignment.slot).second) {
                invalid(exit_where + ": slot " + std::to_string(assignment.slot) + " is assigned twice");
            }
            const auto destination = exit_where.child(" assignment");
            value(function, item, assignment.value, destination);
            assign(assignment.value.type, function.frame_types[assignment.slot], destination);
        }
        for (std::size_t a = 0; a < exit.arguments.size(); ++a) {
            value(function, item, exit.arguments[a], exit_where.child(" argument ", a));
        }
        if (exit.kind == ExitKind::Scheduler) {
            // A region token belongs to the task that entered the region: it
            // is no task argument, channel value or select operand.
            const auto token = [&](const Value& operand) {
                return operand.kind == ValueKind::Slot && tokens[operand.index] != 0;
            };
            for (std::size_t i = 0; i < exit.arguments.size(); ++i) {
                // Parallel finish uses the token in this task to allocate its result.
                if (exit.scheduler == SchedulerOp::ParallelFinish && i == 1) continue;
                if (token(exit.arguments[i]))
                    invalid(exit_where + ": a region token cannot be a task or channel operand");
            }
        }
        switch (exit.kind) {
        case ExitKind::Continue:
            continuation(function, exit.resume, exit_where);
            break;
        case ExitKind::Call: {
            if (exit.target >= image_.functions.size()) {
                invalid(exit_where + ": function " + std::to_string(exit.target) + " is out of range");
            }
            const auto& callee = image_.functions[exit.target];
            if (exit.arguments.size() != callee.parameter_count) {
                invalid(exit_where + ": expects " + std::to_string(callee.parameter_count) + " argument(s)");
            }
            for (std::size_t a = 0; a < exit.arguments.size(); ++a) {
                assign(exit.arguments[a].type, callee.frame_types[a], exit_where.child(" argument ", a));
            }
            call_result(function, exit.result_slot, callee, exit_where);
            continuation(function, exit.resume, exit_where);
            break;
        }
        case ExitKind::Return:
            // The reader took one value per result word.
            if (!exit.arguments.empty()) {
                assign(exit.arguments.front().type, function.result_type, exit_where.child(" value"));
            }
            for (std::size_t i = 0; i < function.more_results.size(); ++i) {
                assign(exit.arguments[i + 1].type, function.more_results[i],
                       exit_where.child(" value ", i + 1));
            }
            break;
        case ExitKind::State:
            state(function, exit, exit_where);
            continuation(function, exit.resume, exit_where);
            break;
        case ExitKind::Host: {
            if (exit.target >= image_.imports.size()) {
                invalid(exit_where + ": import " + std::to_string(exit.target) + " is out of range");
            }
            const auto& import = image_.imports[exit.target];
            if (exit.arguments.size() != import.parameter_types.size()) {
                invalid(exit_where + ": expects " + std::to_string(import.parameter_types.size()) +
                        " argument(s)");
            }
            for (std::size_t a = 0; a < exit.arguments.size(); ++a) {
                assign(exit.arguments[a].type, import.parameter_types[a],
                       exit_where.child(" argument ", a));
            }
            result(function, exit.result_slot, import.success_type, exit_where.child(" success"));
            result(function, exit.error_slot, import.error_type, exit_where.child(" error"));
            continuation(function, exit.resume, exit_where.child(" success"));
            continuation(function, exit.error_resume, exit_where.child(" error"));
            break;
        }
        case ExitKind::Trap: {
            const auto max_reason = image_.minor_version >= optional_minor_version ? TrapReason::AbsentOptional
                : image_.minor_version >= pointer_minor_version ? TrapReason::StaleCollectionView
                : TrapReason::ModifiedDuringIteration;
            if (exit.reason < 1 || exit.reason > static_cast<std::uint32_t>(max_reason)) {
                invalid(exit_where + ": trap reason " + std::to_string(exit.reason) + " is not defined");
            }
            break;
        }
        case ExitKind::MessageTrap:
            if (exit.arguments.size() != 1 || image_.types[exit.arguments[0].type].kind != TypeKind::Text) {
                invalid(exit_where + ": a message trap requires one text argument");
            }
            break;
        case ExitKind::Scheduler:
            scheduler(function, exit, exit_where);
            break;
        }
    }
}

void Validator::functions() {
    for (std::size_t f = 0; f < image_.functions.size(); ++f) {
        const auto& function = image_.functions[f];
        const ValidationSite where{"function ", f};
        if (function.parameter_count > function.frame_types.size()) {
            invalid(where + ": more parameters than frame slots");
        }
        for (auto slot : function.frame_types) {
            value_type(slot, where.child(" frame slot"));
        }
        if (function.blocks.empty()) {
            invalid(where + ": a function needs an entry block");
        }
    }
    token_slots_.assign(image_.functions.size(), {});
    for (std::size_t f = 0; f < image_.functions.size(); ++f) {
        const auto& function = image_.functions[f];
        auto& tokens = token_slots_[f];
        tokens.assign(function.frame_types.size(), 0);
        bool any = false;
        for (const auto& block : function.blocks) {
            for (const auto& exit : block.exits) {
                if (exit.kind == ExitKind::State && exit.operation == StateOp::EnterRegion &&
                    exit.result_slot < tokens.size()) {
                    tokens[exit.result_slot] = 1;
                    any = true;
                }
            }
        }
        for (bool changed = any; changed;) {
            changed = false;
            for (const auto& block : function.blocks) {
                for (const auto& exit : block.exits) {
                    for (const auto& assignment : exit.assignments) {
                        if (assignment.value.kind == ValueKind::Slot && assignment.value.index < tokens.size() &&
                            tokens[assignment.value.index] != 0 && assignment.slot < tokens.size() &&
                            tokens[assignment.slot] == 0) {
                            tokens[assignment.slot] = 1;
                            changed = true;
                        }
                    }
                }
            }
        }
    }
    for (std::uint32_t f = 0; f < image_.functions.size(); ++f) {
        for (std::uint32_t b = 0; b < image_.functions[f].blocks.size(); ++b) {
            block(f, b);
        }
    }
}

void Validator::entry() {
    if (image_.entry >= image_.functions.size()) {
        invalid("entry function " + std::to_string(image_.entry) + " is out of range");
    }
    const auto& function = image_.functions[image_.entry];
    const auto& result_type = image_.types[function.result_type];
    if (!function.more_results.empty()) {
        invalid("the entry function cannot return several words");
    }
    bool takes_arguments = function.parameter_count == 1;
    if (takes_arguments) {
        const auto& argument = image_.types[function.frame_types[0]];
        takes_arguments = argument.kind == TypeKind::Array &&
                          image_.types[argument.reference].kind == TypeKind::Text;
    }
    if (!takes_arguments || result_type.kind != TypeKind::Signed || result_type.width != 32) {
        invalid("the entry function must take one UTF-8 text array and return int32");
    }
}

void Validator::source_map() {
    if (!image_.source_map) {
        return;
    }
    const auto& entries = *image_.source_map;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto& entry = entries[i];
        const ValidationSite where{"source map entry ", i};
        if (entry.function >= image_.functions.size() ||
            entry.block >= image_.functions[entry.function].blocks.size()) {
            invalid(where + ": block reference is out of range");
        }
        if (entry.line == 0 || entry.column == 0) {
            invalid(where + ": lines and columns start at one");
        }
        if (i > 0 && std::tie(entries[i - 1].function, entries[i - 1].block) >= std::tie(entry.function, entry.block)) {
            invalid(where + ": entries are not sorted and unique by function and block");
        }
    }
}

} // namespace

bool is_transferable(const Image& image, std::uint32_t type) {
    if (type >= image.types.size()) return false;
    const auto& value = image.types[type];
    switch (value.kind) {
    case TypeKind::Void:
    case TypeKind::Array:
    case TypeKind::List:
        return false;
    case TypeKind::Aggregate:
        // An aggregate is the element of a collection, never a value, so it
        // is not a channel, task or item type; and no collection is
        // transferable, so a collection of aggregates follows them.
        return false;
    case TypeKind::Object:
        return image.transferable_layouts && std::ranges::binary_search(*image.transferable_layouts, value.reference);
    case TypeKind::Bool:
    case TypeKind::Signed:
    case TypeKind::Unsigned:
    case TypeKind::Float:
    case TypeKind::BFloat:
    case TypeKind::Text:
    case TypeKind::Bytes:
        return true;
    }
    return false;
}

std::vector<char> proven_transfers(const Image& image) {
    const auto count = image.layouts.size();
    std::vector<char> proven(count, 0);
    if (!image.transferable_layouts) return proven;
    for (const auto& function : image.functions) {
        for (const auto& block : function.blocks) {
            for (const auto& exit : block.exits) {
                if (exit.kind != ExitKind::State) continue;
                switch (exit.operation) {
                case StateOp::FreeObject:
                case StateOp::EnterRegion:
                case StateOp::ReleaseRegion:
                case StateOp::RegionObject:
                case StateOp::RegionCollection:
                case StateOp::RegionRepeat:
                case StateOp::MoveToRegion:
                case StateOp::RetainCellStorage:
                case StateOp::RetainObjectStorage:
                case StateOp::RegisterSoftCell:
                    return proven;
                default:
                    break;
                }
            }
        }
    }
    // Start from the layouts whose own objects fail, and withdraw every
    // static type that can hold one, then every layout with such a field.
    std::ranges::fill(proven, 1);
    std::vector<std::vector<std::uint32_t>> users(count);
    std::vector<char> failed(count, 0);
    std::vector<std::uint32_t> pending;
    const auto fail_layout = [&](std::uint32_t layout) {
        if (failed[layout]) return;
        failed[layout] = 1;
        pending.push_back(layout);
    };
    for (std::uint32_t layout = 0; layout < count; ++layout) {
        if (!std::ranges::binary_search(*image.transferable_layouts, layout)) fail_layout(layout);
        for (const auto field : image.layouts[layout].fields) {
            const auto& type = image.types[field];
            if (type.kind == TypeKind::Object) users[type.reference].push_back(layout);
            else if (!is_transferable(image, field)) fail_layout(layout);
        }
    }
    // A layout that an earlier search withdrew has its ancestors withdrawn
    // too, so each is visited once.
    std::vector<std::uint32_t> above;
    const auto climb = [&](std::uint32_t next) {
        if (next == absent || !proven[next]) return;
        proven[next] = 0;
        above.push_back(next);
    };
    while (!pending.empty()) {
        const auto layout = pending.back();
        pending.pop_back();
        // It and its ancestors, as TypeSystem::derives finds them.
        climb(layout);
        while (!above.empty()) {
            const auto type = above.back();
            above.pop_back();
            for (const auto user : users[type]) fail_layout(user);
            climb(image.layouts[type].parent);
            for (const auto base : image.layouts[type].interfaces) climb(base);
        }
    }
    return proven;
}

TypeSystem::TypeSystem(const Image& image) : image_(&image), canonical_(image.types.size(), absent) {
    std::map<std::tuple<TypeKind, std::uint8_t, std::uint32_t>, std::uint32_t> representatives;
    const auto collection = [](TypeKind kind) { return kind == TypeKind::Array || kind == TypeKind::List; };
    // Element types are acyclic. Resolve each chain from its innermost
    // element outward, without recursion, so a long chain cannot exhaust
    // the stack.
    std::vector<std::uint32_t> chain;
    for (std::uint32_t start = 0; start < image.types.size(); ++start) {
        chain.clear();
        for (auto index = start; canonical_[index] == absent;) {
            chain.push_back(index);
            if (!collection(image.types[index].kind)) {
                break;
            }
            index = image.types[index].reference;
        }
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
            const auto& t = image.types[*it];
            const auto reference = collection(t.kind) ? canonical_[t.reference] : t.reference;
            const auto [representative, inserted] = representatives.emplace(std::make_tuple(t.kind, t.width, reference), *it);
            canonical_[*it] = representative->second;
        }
    }
}

bool TypeSystem::derives(std::uint32_t derived, std::uint32_t base) const {
    std::vector<std::uint32_t> pending;
    for (auto current = derived; current != absent; current = image_->layouts[current].parent) {
        if (current == base) {
            return true;
        }
        const auto& interfaces = image_->layouts[current].interfaces;
        pending.insert(pending.end(), interfaces.begin(), interfaces.end());
    }
    if (pending.empty()) return false;
    std::set<std::uint32_t> seen;
    while (!pending.empty()) {
        const auto current = pending.back();
        pending.pop_back();
        if (current == base) return true;
        if (!seen.insert(current).second) continue;
        const auto& layout = image_->layouts[current];
        pending.insert(pending.end(), layout.interfaces.begin(), layout.interfaces.end());
        if (layout.parent != absent) pending.push_back(layout.parent);
    }
    return false;
}

bool TypeSystem::assignable(std::uint32_t actual, std::uint32_t expected) const {
    if (same(actual, expected)) {
        return true;
    }
    const auto& from = image_->types[actual];
    const auto& to = image_->types[expected];
    return from.kind == TypeKind::Object && to.kind == TypeKind::Object && derives(from.reference, to.reference);
}

Image load(std::span<const std::uint8_t> bytes, const LoadLimits& limits) {
    constexpr std::size_t header_size = 24;
    constexpr std::size_t directory_record_size = 24;
    if (bytes.size() > limits.max_image_bytes) {
        fail(Kind::LimitExceeded, "image of " + std::to_string(bytes.size()) + " bytes exceeds the limit of " +
                                      std::to_string(limits.max_image_bytes));
    }
    Reader header(bytes, "header", limits);
    if (bytes.size() < header_size) {
        fail(Kind::Malformed, "header: truncated header");
    }
    std::array<char, 4> magic{};
    for (auto& c : magic) {
        c = static_cast<char>(header.u8());
    }
    if (tag_name(magic) != "NEUR") {
        fail(Kind::Malformed, "header: not an NVR image");
    }
    const auto major = header.u16();
    const auto minor = header.u16();
    if (major != major_version || minor > minor_version) {
        fail(Kind::Unsupported, "header: format version " + std::to_string(major) + "." + std::to_string(minor) +
                                    " is not supported; this loader accepts 1.0 through 1." +
                                    std::to_string(released_minor_version) + ", 1." +
                                    std::to_string(first_post_030_minor) + " through 1." +
                                    std::to_string(minor_version));
    }
    if (!readable_minor_version(minor)) {
        fail(Kind::Unsupported, "header: format version 1." + std::to_string(minor) +
                                    " was written by a development build of Neura 0.3.1 and is not supported; "
                                    "rebuild the image from source");
    }
    const auto profile = header.u32();
    if (profile != graph_profile) {
        fail(Kind::Unsupported, "header: graph profile " + std::to_string(profile) + " is not supported");
    }
    const auto section_count = header.u32();
    const auto file_size = header.u64();
    if (file_size != bytes.size()) {
        fail(Kind::Malformed, "header: file size field is " + std::to_string(file_size) + " but the image has " +
                                  std::to_string(bytes.size()) + " bytes");
    }
    if (section_count > (bytes.size() - header_size) / directory_record_size) {
        fail(Kind::Malformed, "header: truncated section directory");
    }

    std::vector<DirectoryEntry> directory;
    directory.reserve(std::min<std::uint32_t>(section_count, 256));
    for (std::uint32_t i = 0; i < section_count; ++i) {
        DirectoryEntry entry{};
        for (auto& c : entry.tag) {
            c = static_cast<char>(header.u8());
            if (c < 0x20 || c > 0x7e) {
                fail(Kind::Malformed, "directory: section tag is not printable ASCII");
            }
        }
        entry.flags = header.u32();
        entry.offset = header.u64();
        entry.size = header.u64();
        if ((entry.flags & ~1U) != 0) {
            fail(Kind::Malformed, "directory: section " + tag_name(entry.tag) + " sets reserved flag bits");
        }
        // Tags have to be strictly increasing, so looking at the last
        // accepted entry is sufficient to reject repeats and reordering.
        if (!directory.empty()) {
            const auto& previous = directory.back().tag;
            if (previous == entry.tag) {
                fail(Kind::Malformed, "directory: duplicate section " + tag_name(entry.tag));
            }
            if (previous > entry.tag) {
                fail(Kind::Malformed, "directory: section " + tag_name(entry.tag) + " is out of ascending tag order");
            }
        }
        directory.push_back(entry);
    }

    std::uint64_t expected = header_size + std::uint64_t{directory_record_size} * section_count;
    std::map<std::string, std::span<const std::uint8_t>> sections;
    std::vector<RawSection> other_sections;
    for (const auto& entry : directory) {
        const auto name = tag_name(entry.tag);
        if (entry.offset != expected) {
            fail(Kind::Malformed, "directory: section " + name + " starts at " + std::to_string(entry.offset) +
                                      " instead of " + std::to_string(expected) + " (gap or overlap)");
        }
        if (entry.size > bytes.size() - entry.offset) {
            fail(Kind::Malformed, "directory: section " + name + " extends past the end of the image");
        }
        expected += entry.size;
        const bool required = (entry.flags & 1U) != 0;
        // Optional tags before their defining minor version round-trip as
        // opaque sections.
        const bool opaque = (name == "NILP" && minor < 2) || (name == "TRNS" && minor < 5) ||
                            (name == "KERN" && minor < 6) || (name == "STEP" && minor < step_limits_minor_version);
        const auto* section = opaque && !required ? nullptr : known(entry.tag);
        if (entry.tag == getter_reads_tag && required) {
            fail(Kind::Malformed, "directory: section " + name + " has the wrong required flag");
        }
        if (section == nullptr) {
            if (required) {
                fail(Kind::Unsupported, "directory: unknown required section " + name);
            }
            const auto data = bytes.subspan(static_cast<std::size_t>(entry.offset), static_cast<std::size_t>(entry.size));
            other_sections.push_back({entry.tag, {data.begin(), data.end()}});
            continue;
        }
        if (section->required != required) {
            fail(Kind::Malformed, "directory: section " + name + " has the wrong required flag");
        }
        sections.emplace(name, bytes.subspan(static_cast<std::size_t>(entry.offset),
                                             static_cast<std::size_t>(entry.size)));
    }
    if (expected != bytes.size()) {
        fail(Kind::Malformed, "directory: " + std::to_string(bytes.size() - expected) +
                                  " bytes follow the last section");
    }
    for (const auto& section : known_sections) {
        if (section.required && section.always && !sections.contains(section.tag)) {
            fail(Kind::Malformed, std::string("directory: missing required section ") + section.tag);
        }
    }

    Image image;
    image.minor_version = minor;
    image.other_sections = std::move(other_sections);
    auto section = [&](const char* tag, auto read) {
        Reader in(sections.at(tag), tag, limits);
        read(in);
        in.finish();
    };
    section("TYPE", [&](Reader& in) { image.types = read_types(in); });
    section("LAYO", [&](Reader& in) {
        image.layouts = in.vector(minor >= 2 ? 12 : 8, "layout table", [&](Reader& r) {
            Layout layout;
            layout.parent = r.u32();
            layout.fields = r.indices("field list");
            if (minor >= 2) layout.interfaces = r.indices("interface list");
            return layout;
        });
    });
    section("CONS", [&](Reader& in) {
        image.constants = in.vector(8, "constant table", [](Reader& r) {
            Constant constant;
            constant.type = r.u32();
            constant.payload = r.bytes("constant payload");
            return constant;
        });
    });
    section("GLOB", [&](Reader& in) {
        image.globals = in.vector(8, "global table", [](Reader& r) {
            Global global;
            global.type = r.u32();
            global.initializer = r.u32();
            return global;
        });
    });
    bool graphs_ordered = true;
    section("GRPH", [&](Reader& in) {
        // The lists start in a block of twice the section's size: an edge
        // takes twelve bytes there and sixteen in memory, a node thirteen and
        // forty-eight, and most nodes have several edges.
        auto storage = std::make_shared<std::pmr::monotonic_buffer_resource>(2 * in.size(), platform::pages());
        image.graphs = read_graphs(in, storage.get(), graphs_ordered);
        image.graph_storage.resource = std::move(storage);
        for (const auto& graph : image.graphs) {
            if (std::uint64_t{graph.input_lanes} + graph.nodes.size() > limits.max_graph_wires) {
                fail(Kind::LimitExceeded, "GRPH: a graph exceeds the wire limit");
            }
        }
    });
    section("IMPT", [&](Reader& in) {
        image.imports = in.vector(import_size, "import table", [](Reader& r) {
            Import import;
            import.name = r.text("import name");
            import.interface_version = r.u32();
            import.parameter_types = r.indices("import parameter list");
            import.success_type = r.u32();
            import.error_type = r.u32();
            return import;
        });
    });
    section("FUNC", [&](Reader& in) { image.functions = read_functions(in, image.types, minor); });
    section("META", [&](Reader& in) { image.entry = in.u32(); });
    if (sections.contains("NILP")) {
        try {
            std::vector<std::array<std::uint32_t, 3>> locations;
            section("NILP", [&](Reader& in) {
                locations = in.vector(12, "non-nil receiver hints", [](Reader& r) {
                    return std::array{r.u32(), r.u32(), r.u32()};
                });
            });
            if (locations.empty() || !std::ranges::is_sorted(locations) ||
                std::ranges::adjacent_find(locations) != locations.end()) {
                fail(Kind::Malformed, "NILP: receiver hints must be nonempty and strictly ordered");
            }
            for (const auto& [fi, bi, ei] : locations) {
                if (fi >= image.functions.size() || bi >= image.functions[fi].blocks.size() ||
                    ei >= image.functions[fi].blocks[bi].exits.size()) {
                    fail(Kind::Malformed, "NILP: receiver hint exit is out of range");
                }
                const auto& exit = image.functions[fi].blocks[bi].exits[ei];
                if (exit.kind != ExitKind::State || !has_nil_checked_receiver(exit.operation) ||
                    exit.arguments.empty() || exit.arguments.front().type >= image.types.size() ||
                    image.types[exit.arguments.front().type].kind != TypeKind::Object) {
                    fail(Kind::Malformed, "NILP: receiver hint requires a nil-checked object state operation");
                }
            }
            for (const auto& [fi, bi, ei] : locations) image.functions[fi].blocks[bi].exits[ei].receiver_non_nil = true;
        } catch (const LoadError& error) {
            // A hint section is all-or-nothing. Executable records have
            // the same validation and meaning without it.
            if (error.kind != Kind::Malformed && error.kind != Kind::LimitExceeded) throw;
        }
    }
    if (sections.contains("STEP")) {
        if (minor < step_limits_minor_version) fail(Kind::Malformed, "directory: section STEP requires NVR 1.19");
        section("STEP", [&](Reader& in) {
            const auto count = in.count(12, "function step limits");
            if (!count) fail(Kind::Malformed, "STEP: empty limit table");
            std::uint32_t previous = 0;
            for (std::uint32_t i = 0; i < count; ++i) {
                const auto function = in.u32();
                const auto steps = in.u64();
                if (function >= image.functions.size()) fail(Kind::Invalid, "STEP: function index out of range");
                if (i && function <= previous) fail(Kind::Invalid, "STEP: function indices must increase");
                if (!steps) fail(Kind::Invalid, "STEP: a step limit must be positive");
                image.functions[function].max_steps = steps;
                previous = function;
            }
        });
    }
    if (sections.contains("CALB")) {
        section("CALB", [&](Reader& in) {
            image.callbacks = in.vector(12, "callback table", [](Reader& r) {
                Callback callback;
                callback.name = r.text("callback name");
                callback.interface_version = r.u32();
                callback.function = r.u32();
                return callback;
            });
        });
    }
    if (sections.contains("NATV")) {
        section("NATV", [&](Reader& in) {
            NativeLibrary library;
            library.triple = in.text("native target triple");
            library.object = in.bytes("native object");
            library.symbols = in.vector(4, "native symbol list", [](Reader& r) { return r.text("native symbol"); });
            image.native_library = std::move(library);
        });
    }
    if (sections.contains("TRNS")) {
        section("TRNS", [&](Reader& in) {
            image.transferable_layouts = in.indices("transferable layout list");
            if (minor >= pointer_minor_version) {
                image.transferable_cell_layouts = in.vector(8, "transferable Cell layouts", [](Reader& r) {
                    return TransferableCellLayout{r.u32(), r.u32()};
                });
            }
        });
    }
    if (sections.contains("KERN")) {
        section("KERN", [&](Reader& in) {
            image.kernels = in.vector(16, "kernel table", [](Reader& r) {
                KernelEntry kernel;
                kernel.name = r.text("kernel name");
                kernel.abi_version = r.u32();
                kernel.parameter_types = r.indices("kernel parameter list");
                kernel.result_type = r.u32();
                return kernel;
            });
        });
    }
    if (sections.contains("SMAP")) {
        section("SMAP", [&](Reader& in) {
            image.source_map = in.vector(location_size, "source map", [](Reader& r) {
                SourceLocation location;
                location.function = r.u32();
                location.block = r.u32();
                location.path = r.text("source path");
                location.line = r.u32();
                location.column = r.u32();
                return location;
            });
        });
    }

    // The getter reads are written for tools, but a record that names no
    // field of the image is refused like any other malformed section. A
    // section of another version stays opaque.
    for (const auto& raw : image.other_sections) {
        if (raw.tag != getter_reads_tag) continue;
        Reader in(raw.data, "GETR", limits);
        if (in.u32() != getter_reads_version) continue;
        const auto fields = in.vector(8, "getter reads", [](Reader& r) { return std::array{r.u32(), r.u32()}; });
        in.finish();
        if (fields.empty() || !std::ranges::is_sorted(fields) || std::ranges::adjacent_find(fields) != fields.end()) {
            fail(Kind::Malformed, "GETR: getter reads must be nonempty and strictly ascending");
        }
        for (const auto& [layout, field] : fields) {
            if (layout >= image.layouts.size() || field >= image.layouts[layout].fields.size()) {
                fail(Kind::Malformed, "GETR: a getter read names no field of the image");
            }
        }
    }

    const auto required_minor = required_minor_version(image);
    if (required_minor > minor) {
        fail(Kind::Malformed, "header: the image uses NVR 1." + std::to_string(required_minor) +
                                  " features but declares 1." + std::to_string(minor));
    }
    if (sections.contains("KERN") && minor < 6) {
        fail(Kind::Malformed, "directory: section KERN requires NVR 1.6");
    }
    const bool kernel_exits = std::ranges::any_of(image.functions, [](const Function& function) {
        return std::ranges::any_of(function.blocks, [](const Block& block) {
            return std::ranges::any_of(block.exits, [](const Exit& exit) {
                return exit.kind == ExitKind::State && exit.operation == StateOp::Kernel;
            });
        });
    });
    if (kernel_exits && !sections.contains("KERN")) fail(Kind::Malformed, "directory: missing required section KERN");
    if (concurrent_image(image)) {
        if (!image.transferable_layouts) fail(Kind::Malformed, "directory: missing required section TRNS");
        if (sections.contains("CALB") || sections.contains("NATV") ||
            std::ranges::any_of(image.imports, [](const Import& import) { return import.name.starts_with("neura.ffi."); })) {
            fail(Kind::Malformed, "concurrent images cannot contain CALB, NATV, or neura.ffi.* imports");
        }
    }
    Validator(image).run(graphs_ordered);
    // The record descriptors of an image of 1.17 or later, when it has them,
    // must describe its words; before 1.17 a RECD section is opaque. They are
    // metadata that nothing executes from, so an image without them runs the
    // same and loads.
    if (minor >= record_descriptors_minor_version) {
        std::optional<RecordDescriptors> descriptors;
        try {
            descriptors = decode_record_descriptors(image);
        } catch (const std::exception& error) {
            fail(Kind::Malformed, error.what());
        }
        if (descriptors)
            if (const auto refusal = record_descriptor_refusal(image, *descriptors)) fail(Kind::Invalid, *refusal);
    }
    return image;
}

} // namespace neura::nvr
