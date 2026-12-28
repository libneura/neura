// The patterns of `match` (docs/lang/CoreLanguage.md, Match): guards,
// literals, variants, tuples, records, type patterns, `nil` and nesting. Included by lowering.cpp after the class
// definition; every function here is a member of Lowering.
//
// A match whose arms are all in the form of 0.2 keeps lower_match. Any
// other match lowers in two phases inside one ScopedValue or Block: the
// head saves the subject in `$match`, declares each binding of each arm as
// a deferred `last` local, and sets the hidden local `$arm` to the number of
// arms. Phase one visits the arms in written order; each one runs while
// `$arm` is unset, projects, tests and binds in written order as nested
// Branch nodes, evaluates its guard, and stores its index in `$arm`. Phase
// two is the chain of 0.2 on `$arm`.

namespace {

const IrType arm_index_type{TypeKind::Integer, "uint32", no_symbol, {}};

IrNode arm_index(std::size_t value, const Span& span) {
    auto result = node(IrOp::Integer, span, arm_index_type);
    result.text = std::to_string(value);
    return result;
}

IrNode load_local(SymbolId local, const IrType& type, const Span& span) {
    auto result = node(IrOp::Load, span, type);
    result.symbol = local;
    return result;
}

IrNode equals(IrNode left, IrNode right, const Span& span) {
    auto result = node(IrOp::Binary, span, bool_type);
    result.text = "==";
    result.operands.push_back(std::move(left));
    result.operands.push_back(std::move(right));
    return result;
}

IrNode store_local(SymbolId local, const IrType& type, IrNode value, const Span& span) {
    auto result = node(IrOp::Store, span);
    result.operands.push_back(load_local(local, type, span));
    result.operands.push_back(std::move(value));
    return result;
}

// "a Shape", "an int64".
std::string article(const std::string& text) {
    const bool vowel = !text.empty() && std::string_view("aeioAEIO").find(text.front()) != std::string_view::npos;
    return (vowel ? "an " : "a ") + text;
}

// Whether a statement region holds a yield, where lower_generator_body looks
// for one: in the bodies and alternatives of its statements.
bool holds_yield(std::span<const IrNode> nodes) {
    return std::ranges::any_of(nodes, [](const IrNode& item) {
        return item.op == IrOp::Yield || holds_yield(item.body) || holds_yield(item.alternative);
    });
}

// Whether `nodes` unpack the any that `local` holds.
bool unpacks(std::span<const IrNode> nodes, SymbolId local) {
    return std::ranges::any_of(nodes, [&](const IrNode& item) {
        return (item.op == IrOp::AnyUnpack && !item.operands.empty() && item.operands.front().op == IrOp::Load &&
                item.operands.front().symbol == local) ||
               unpacks(item.operands, local) || unpacks(item.body, local) || unpacks(item.alternative, local);
    });
}

// The saved subject of a type test of an any, which the arms' tests and
// unpacks read, in a block of its own when an arm yields: a generator keeps
// a local whose scope holds a yield in its state, and an unpack reads only a
// constant local. `body` is the statement's: `save` and the tests that read
// the subject from `first`, then what follows from `rest`; each caller
// passes the index at which it pushed the save. Only a subject
// that is unpacked and followed by a yield is moved, so a statement that
// built before builds to the same image.
void scope_any_subject(std::vector<IrNode>& body, std::size_t save, std::size_t first, std::size_t rest) {
    const auto local = body[save].symbol;
    const std::span<const IrNode> all(body);
    if (body[save].op != IrOp::Initialize || body[save].operands.empty() ||
        body[save].operands.front().type.kind != TypeKind::Any || !unpacks(all.subspan(first, rest - first), local) ||
        !holds_yield(all.subspan(rest)))
        return;
    auto scoped = node(IrOp::Block, body[save].span);
    scoped.body.push_back(std::move(body[save]));
    for (auto i = first; i < rest; ++i) scoped.body.push_back(std::move(body[i]));
    std::vector<IrNode> result;
    for (std::size_t i = 0; i < first; ++i)
        if (i != save) result.push_back(std::move(body[i]));
    result.push_back(std::move(scoped));
    for (auto i = rest; i < body.size(); ++i) result.push_back(std::move(body[i]));
    body = std::move(result);
}

} // namespace

// The steps of one arm's phase one, in written order: a statement, or a
// test that the rest of the arm runs under.
struct Lowering::PatternStep {
    std::optional<IrNode> test;
    std::optional<IrNode> statement;
};

// A pattern as coverage sees it (docs/lang/CoreLanguage.md, Match):
// - a wildcard, which matches every value of its column;
// - a constructor with its arguments: a variant of an enum (Optional's
//   `None` and `Some` included), the one constructor of a tuple
//   (`no_symbol`) or of a record (the record's class);
// - a literal, by its canonical text: an integer, a string or a Boolean;
// - a type test that does not match every value of its column, by its type;
// - an opaque test, which coverage treats as matching no value for
//   exhaustiveness and as covered only by a wildcard;
// - alternatives, any of which matches (`v: D?` on a `C?`: `nil`, or a `D`).
struct Lowering::CoverPattern {
    enum class Kind { Wildcard, Constructor, Literal, Type, Opaque, Or };
    Kind kind = Kind::Wildcard;
    SymbolId constructor = no_symbol;
    std::vector<CoverPattern> arguments{};
    std::string literal{};
    IrType type{};

    static CoverPattern of(SymbolId constructor, std::vector<CoverPattern> arguments = {}) {
        CoverPattern result{};
        result.kind = Kind::Constructor;
        result.constructor = constructor;
        result.arguments = std::move(arguments);
        return result;
    }
    static CoverPattern of_literal(std::string text) {
        CoverPattern result{};
        result.kind = Kind::Literal;
        result.literal = std::move(text);
        return result;
    }
    static CoverPattern of_type(IrType type) {
        CoverPattern result{};
        result.kind = Kind::Type;
        result.type = std::move(type);
        return result;
    }
    // The wildcard that every row can name.
    static const CoverPattern& any() {
        static const CoverPattern pattern{};
        return pattern;
    }
};

// The columns of a row that coverage checks, from the left, and the type of
// each column. They refer to patterns and types that an outer call or the
// match keeps, and rows share the columns to their right: a step into a
// pattern adds its arguments in front and copies nothing else.
struct Lowering::CoverRow {
    const CoverPattern* pattern;
    const CoverRow* rest;
};
struct Lowering::CoverTypes {
    const IrType* type;
    const CoverTypes* rest;
};

namespace {

// The number of bits of an integer type whose every value a match can
// list, 8, or 0: the 65,536 arms of a 16-bit type would lower past the
// nesting limit (E0810).
// The steps that coverage takes on one match at most (E0810), about a
// second's work: each call of `useful` counts one, and one more for each
// pattern of the matrix it is given. A match of 6,144 literal arms, the
// most that lowering nests, takes about 19 million.
constexpr std::size_t coverage_step_limit = 60'000'000;

std::string grouped(std::size_t value) {
    auto text = std::to_string(value);
    for (auto at = text.size(); at > 3; at -= 3) text.insert(at - 3, ",");
    return text;
}

// The key and the shown form of a character literal pattern: the
// character itself when it is printable ASCII other than a quote or a
// backslash, else its code point as `'\u{H}'`.
std::string character_key(std::uint32_t code_point) {
    if (code_point >= 0x20 && code_point < 0x7F && code_point != '\'' && code_point != '\\')
        return std::string("'") + static_cast<char>(code_point) + "'";
    char text[16];
    std::snprintf(text, sizeof text, "'\\u{%X}'", static_cast<unsigned>(code_point));
    return text;
}

unsigned listable_bits(const IrType& type) {
    if (type.kind != TypeKind::Integer) return 0;
    return type.name == "int8" || type.name == "uint8" ? 8 : 0;
}

} // namespace

const std::vector<SymbolId>& Lowering::enum_variants(SymbolId enumeration) {
    auto found = variants_.find(enumeration);
    if (found != variants_.end()) return found->second;
    std::vector<SymbolId> result;
    for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
        const auto& item = symbol(id);
        if (item.kind == SymbolKind::Variant && item.owner == enumeration) result.push_back(id);
    }
    return variants_.emplace(enumeration, std::move(result)).first->second;
}

// The components of a record, in the order of its header: the parameters
// of its generated constructor. The constructor's parameters exist once it
// is resolved, which record_pattern ensures (resolved_record_components)
// before anything reads them: a record declared in another file, or later
// in the same file, is otherwise resolved only by a call of its constructor.
std::vector<SymbolId> Lowering::record_components(SymbolId record) const {
    std::vector<SymbolId> result;
    // An anonymous record's generic is lowered after the bodies that name
    // it (pending_anonymous_): its components are its fields' names.
    if (anonymous_record_name(symbol(record).name)) {
        for (const auto& name : anonymous_record_fields(symbol(record).name)) result.push_back(own_member(record, name));
        return result;
    }
    const auto& attribute = *find_attribute(symbol(record), AttributeId::ClassRecord);
    for (const auto parameter : symbol(attribute.value.symbol).parameters) {
        const auto field = own_member(record, symbol(parameter).name);
        result.push_back(field);
    }
    return result;
}

// The components of a record whose pattern is being lowered, with its
// constructor and each component resolved, so that the coverage of the
// match sees their names, order and types wherever the record is declared.
// An anonymous record's components are its fields' names, declared with it.
std::vector<SymbolId> Lowering::resolved_record_components(SymbolId record) {
    if (anonymous_record_name(symbol(record).name)) return record_components(record);
    resolve(find_attribute(symbol(record), AttributeId::ClassRecord)->value.symbol);
    auto result = record_components(record);
    for (const auto component : result) resolve(component);
    return result;
}

std::vector<IrType> Lowering::constructor_arguments(const IrType& type, SymbolId constructor) const {
    if (type.kind == TypeKind::Tuple) return type.arguments;
    if (type.kind == TypeKind::Object || type.kind == TypeKind::Record) {
        std::vector<IrType> fields;
        const auto replacements = receiver_arguments(type, constructor);
        for (const auto field : record_components(constructor))
            fields.push_back(substitute(symbol(field).type, replacements));
        return fields;
    }
    auto fields = symbol(constructor).payload_types;
    const auto replacements = enum_arguments(type);
    for (auto& field : fields) field = substitute(std::move(field), replacements);
    return fields;
}

// Whether a type pattern of `earlier` matches every value that one of
// `later` matches: a class or interface by subtyping, any other type only
// by being the same type (an `any` holding an int32 is never an int64).
bool Lowering::type_covers(const IrType& earlier, const IrType& later) const {
    if (class_reference(earlier) && class_reference(later)) return assignable(later, earlier);
    return earlier == later;
}

// A value of an integer or string column that none of `present` lists,
// as its canonical text: the least such integer from zero, or a short
// string. Empty when the type lists no value outside them.
std::string Lowering::unlisted_literal(const IrType& type, const std::set<std::string>& present) const {
    if (type.kind == TypeKind::String) {
        if (!present.contains("\"\"")) return "\"\"";
        for (std::size_t n = 0;; ++n) {
            auto text = "\"" + std::string(1, static_cast<char>('a' + n % 26)) +
                        (n >= 26 ? std::to_string(n / 26) : std::string{}) + "\"";
            if (!present.contains(text)) return text;
        }
    }
    if (type.kind == TypeKind::Char) {
        // The least code point the column does not list; surrogates are no
        // `char`.
        for (std::uint32_t n = 0; n <= 0x10FFFF; ++n) {
            if (n >= 0xD800 && n <= 0xDFFF) continue;
            if (auto text = character_key(n); !present.contains(text)) return text;
        }
        return {};
    }
    if (type.kind != TypeKind::Integer) return {};
    const bool is_signed = type.name.rfind("int", 0) == 0;
    const auto bits = listable_bits(type);
    for (std::size_t n = 0; n <= present.size(); ++n) {
        const auto text = std::to_string(n);
        if (bits && n >= (std::size_t{1} << (bits - (is_signed ? 1 : 0)))) break;
        if (!present.contains(text)) return text;
    }
    if (is_signed)
        for (std::size_t n = 1; n <= present.size() + 1; ++n)
            if (const auto text = "-" + std::to_string(n); !present.contains(text)) return text;
    return {};
}

// Whether every value that `specific` matches, `general` matches too, as
// far as the patterns show it without the column's type.
bool Lowering::subsumes(const CoverPattern& general, const CoverPattern& specific) const {
    using Kind = CoverPattern::Kind;
    if (general.kind == Kind::Wildcard) return true;
    if (specific.kind == Kind::Or)
        return std::ranges::all_of(specific.arguments, [&](const CoverPattern& item) { return subsumes(general, item); });
    if (general.kind == Kind::Or)
        return std::ranges::any_of(general.arguments, [&](const CoverPattern& item) { return subsumes(item, specific); });
    if (general.kind != specific.kind) return false;
    switch (general.kind) {
    case Kind::Constructor: {
        if (general.constructor != specific.constructor) return false;
        const auto count = std::max(general.arguments.size(), specific.arguments.size());
        for (std::size_t i = 0; i < count; ++i) {
            const auto& left = i < general.arguments.size() ? general.arguments[i] : CoverPattern::any();
            const auto& right = i < specific.arguments.size() ? specific.arguments[i] : CoverPattern::any();
            if (!subsumes(left, right)) return false;
        }
        return true;
    }
    case Kind::Literal: return general.literal == specific.literal;
    case Kind::Type: return type_covers(general.type, specific.type);
    default: return false;
    }
}

// Whether `row` is useful after the rows of `matrix`, all of `columns`
// columns of the types `types`: some value matches `row` and no row of the
// matrix. The witness is such a value, as a pattern for each column from the
// right, when the result is true.
bool Lowering::useful(const std::vector<const CoverRow*>& matrix, const CoverRow* row, const CoverTypes* types,
                      std::size_t columns, std::vector<CoverPattern>& witness) {
    // Coverage can take time exponential in the columns of a match (deciding
    // it is NP-hard), so the engine counts its steps and stops at a limit
    // that is the same on every machine.
    coverage_steps_ += 1 + matrix.size() * std::max<std::size_t>(columns, 1);
    if (coverage_steps_ > coverage_step_limit && coverage_match_)
        throw Diagnostic(coverage_match_->span, "checking the coverage of this match takes more than " +
                                                    grouped(coverage_step_limit) + " steps")
            .with_code("E0810").label("the arms of this match are too many and too entangled to check")
            .help("split it into nested matches on fewer values at a time");
    if (columns == 0) {
        witness.clear();
        return matrix.empty();
    }
    // A row of the matrix that matches every value the row matches leaves
    // it useless: no search needed. This keeps repeated and covered rows,
    // and a final `_`, linear in the columns.
    for (const auto* line : matrix) {
        const auto* left = line;
        const auto* right = row;
        while (right && subsumes(*left->pattern, *right->pattern)) {
            left = left->rest;
            right = right->rest;
        }
        if (!right) return false;
    }
    // Alternatives in the row: useful when one of them is.
    const auto& head = *row->pattern;
    if (head.kind == CoverPattern::Kind::Or) {
        for (const auto& alternative : head.arguments) {
            const CoverRow line{&alternative, row->rest};
            if (useful(matrix, &line, types, columns, witness)) return true;
        }
        return false;
    }
    // Alternatives in the matrix: one row each.
    if (std::ranges::any_of(matrix, [](const auto* line) { return line->pattern->kind == CoverPattern::Kind::Or; })) {
        std::deque<CoverRow> rows;
        std::vector<const CoverRow*> expanded;
        const std::function<void(const CoverRow*)> expand = [&](const CoverRow* line) {
            if (line->pattern->kind != CoverPattern::Kind::Or) {
                expanded.push_back(line);
                return;
            }
            for (const auto& alternative : line->pattern->arguments)
                expand(&rows.emplace_back(CoverRow{&alternative, line->rest}));
        };
        for (const auto* line : matrix) expand(line);
        return useful(expanded, row, types, columns, witness);
    }
    const auto& type = *types->type;
    const auto try_constructor = [&](SymbolId constructor) {
        const auto arguments = constructor_arguments(type, constructor);
        const auto arity = arguments.size();
        std::deque<CoverTypes> inner;
        const auto* inner_types = types->rest;
        for (auto i = arity; i-- > 0;) inner_types = &inner.emplace_back(CoverTypes{&arguments[i], inner_types});
        // A row with its head's arguments in front, or none when the head
        // matches no value of the constructor.
        std::deque<CoverRow> rows;
        const auto specialize = [&](const CoverRow* line, const CoverRow*& out) {
            const auto& item = *line->pattern;
            const bool wildcard = item.kind == CoverPattern::Kind::Wildcard;
            if (!wildcard && (item.kind != CoverPattern::Kind::Constructor || item.constructor != constructor))
                return false;
            out = line->rest;
            for (auto i = arity; i-- > 0;)
                out = &rows.emplace_back(CoverRow{wildcard ? &CoverPattern::any() : &item.arguments[i], out});
            return true;
        };
        std::vector<const CoverRow*> specialized;
        const CoverRow* line = nullptr;
        for (const auto* item : matrix)
            if (specialize(item, line)) specialized.push_back(line);
        if (!specialize(row, line)) return false;
        if (!useful(specialized, line, inner_types, columns - 1 + arity, witness)) return false;
        auto found = CoverPattern::of(constructor);
        found.arguments.reserve(arity);
        for (std::size_t i = 0; i < arity; ++i) {
            found.arguments.push_back(std::move(witness.back()));
            witness.pop_back();
        }
        witness.push_back(std::move(found));
        return true;
    };
    // The rows that a head `kept` keeps, without their heads, and the
    // query's own tail.
    const auto narrowed = [&](const std::function<bool(const CoverPattern&)>& kept) {
        std::vector<const CoverRow*> specialized;
        for (const auto* item : matrix)
            if (item->pattern->kind == CoverPattern::Kind::Wildcard || kept(*item->pattern))
                specialized.push_back(item->rest);
        if (!useful(specialized, row->rest, types->rest, columns - 1, witness)) return false;
        witness.push_back(head);
        return true;
    };
    switch (head.kind) {
    case CoverPattern::Kind::Constructor:
        return try_constructor(head.constructor);
    case CoverPattern::Kind::Literal:
        return narrowed([&](const CoverPattern& item) {
            return item.kind == CoverPattern::Kind::Literal && item.literal == head.literal;
        });
    case CoverPattern::Kind::Type:
        return narrowed([&](const CoverPattern& item) {
            return item.kind == CoverPattern::Kind::Type && type_covers(item.type, head.type);
        });
    case CoverPattern::Kind::Opaque:
        return narrowed([](const CoverPattern&) { return false; });
    case CoverPattern::Kind::Wildcard: case CoverPattern::Kind::Or:
        break;
    }
    // A wildcard: try every constructor when the column lists them all,
    // otherwise the rows that match every value of the column.
    std::vector<SymbolId> constructors;
    std::vector<std::string> literals;
    if (type.kind == TypeKind::Tuple) constructors.push_back(no_symbol);
    else if (type.kind == TypeKind::Enum) constructors = enum_variants(type.symbol);
    else if (type.kind == TypeKind::Bool) literals = {"true", "false"};
    std::set<SymbolId> present;
    std::set<std::string> listed;
    for (const auto* item : matrix) {
        if (item->pattern->kind == CoverPattern::Kind::Constructor) present.insert(item->pattern->constructor);
        if (item->pattern->kind == CoverPattern::Kind::Literal) listed.insert(item->pattern->literal);
    }
    // A record column has the one constructor its rows name.
    if ((type.kind == TypeKind::Object || type.kind == TypeKind::Record) && present.size() == 1 &&
        record_class(*present.begin()))
        constructors.push_back(*present.begin());
    if (const auto bits = listable_bits(type); bits && listed.size() == (std::size_t{1} << bits))
        literals.assign(listed.begin(), listed.end());
    if (!constructors.empty() && present.size() == constructors.size()) {
        for (const auto constructor : constructors)
            if (try_constructor(constructor)) return true;
        return false;
    }
    if (!literals.empty() && std::ranges::all_of(literals, [&](const auto& item) { return listed.contains(item); })) {
        for (const auto& literal : literals) {
            const auto known = CoverPattern::of_literal(literal);
            const CoverRow query{&known, row->rest};
            if (useful(matrix, &query, types, columns, witness)) return true;
        }
        return false;
    }
    std::vector<const CoverRow*> rest;
    for (const auto* item : matrix)
        if (item->pattern->kind == CoverPattern::Kind::Wildcard) rest.push_back(item->rest);
    if (!useful(rest, row->rest, types->rest, columns - 1, witness)) return false;
    // A missing constructor or literal, or `_` when the column names none.
    CoverPattern missing{};
    for (const auto constructor : present.empty() ? std::vector<SymbolId>{} : constructors) {
        if (present.contains(constructor)) continue;
        missing = CoverPattern::of(constructor);
        missing.arguments.resize(constructor_arguments(type, constructor).size());
        break;
    }
    if (missing.kind == CoverPattern::Kind::Wildcard && !listed.empty()) {
        for (const auto& literal : literals)
            if (!listed.contains(literal)) {
                missing = CoverPattern::of_literal(literal);
                break;
            }
        if (missing.kind == CoverPattern::Kind::Wildcard)
            if (auto text = unlisted_literal(type, listed); !text.empty()) missing = CoverPattern::of_literal(std::move(text));
    }
    witness.push_back(std::move(missing));
    return true;
}

// `scope` is where the match is written: a record component that it
// cannot name (an `.Internal` component outside its library) is never
// named, so such a record is shown in the positional form, with `_` there.
std::string Lowering::cover_text(const CoverPattern& pattern, const IrType& type, SymbolId scope) const {
    switch (pattern.kind) {
    case CoverPattern::Kind::Wildcard: case CoverPattern::Kind::Opaque: case CoverPattern::Kind::Or:
        return "_";
    case CoverPattern::Kind::Literal:
        return pattern.literal;
    case CoverPattern::Kind::Type:
        return "_: " + describe(pattern.type);
    case CoverPattern::Kind::Constructor:
        break;
    }
    const auto arguments = constructor_arguments(type, pattern.constructor);
    std::string result;
    if (type.kind == TypeKind::Tuple) {
        // Types.md, Tuples: `(p, q)`, or `(p,)` for one element.
        result = "(";
        for (std::size_t i = 0; i < arguments.size(); ++i)
            result += (i ? ", " : "") + cover_text(pattern.arguments[i], arguments[i], scope);
        return result + (arguments.size() == 1 ? ",)" : ")");
    }
    if (type.kind == TypeKind::Object || type.kind == TypeKind::Record) {
        const auto components = record_components(pattern.constructor);
        const bool hidden = scope != no_symbol && std::ranges::any_of(components, [&](SymbolId component) {
            return has_tag(symbol(component), TagId::Internal) && !inside_library_of(program_, component, scope);
        });
        if (hidden) {
            result = symbol(pattern.constructor).name + "(";
            for (std::size_t i = 0; i < arguments.size(); ++i)
                result += (i ? ", " : "") + cover_text(pattern.arguments[i], arguments[i], scope);
            return result + ")";
        }
        result = (anonymous_record_name(symbol(pattern.constructor).name) ? std::string("record")
                                                                           : symbol(pattern.constructor).name) + " { ";
        for (std::size_t i = 0; i < arguments.size(); ++i)
            result += (i ? ", " : "") + symbol(components[i]).name + ": " +
                      cover_text(pattern.arguments[i], arguments[i], scope);
        return result + " }";
    }
    if (optional_payload(type) && arguments.empty()) return "nil";
    result = symbol(type.symbol).name + "." + symbol(pattern.constructor).name;
    if (arguments.empty()) return result;
    const auto& names = symbol(pattern.constructor).payload_names;
    const bool named = !names.empty();
    result += named ? " { " : "(";
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        result += i ? ", " : "";
        if (named) result += names[i] + ": ";
        result += cover_text(pattern.arguments[i], arguments[i], scope);
    }
    return result + (named ? " }" : ")");
}

// The fix for E0410 in a general match: a final `_` arm, inserted before
// the closing brace when it is on a line of its own after a complete arm,
// as lower_match's fix inserts the missing variants.
void Lowering::wildcard_fix(Diagnostic& error, const Statement& stmt, bool produces_value) const {
    const auto close = source_span(stmt.span.file, stmt.span.offset + stmt.span.length - 1, 1);
    const auto file = SourceMap::global().find(stmt.span.file);
    if (!close || !file || !user_source(stmt.span.file) || source_text(*close) != "}" || stmt.arms.empty()) return;
    const auto& text = file->text();
    const auto line_start = file->line_start(close->line - 1);
    const auto indent = text.substr(line_start, close->offset - line_start);
    if (indent.find_first_not_of(" \t") != std::string::npos) return;
    auto before = line_start;
    while (before > 0 && std::string_view(" \t\r\n").find(text[before - 1]) != std::string_view::npos) --before;
    if (before == 0 || (text[before - 1] != ',' && text[before - 1] != '{')) return;
    const auto arm_indent = std::string(stmt.arms.front().span.column - 1, ' ');
    error.suggest("insert the '_' arm before the closing brace", *source_span(stmt.span.file, line_start, 0),
                  arm_indent + (produces_value ? "_ => <value>,\n" : "_ => {},\n"), Applicability::HasPlaceholders);
}

// The variant a pattern names. A whole pattern names a variant qualified
// by its enum; an unqualified name that names nothing is E0412, with the
// qualified spelling when the enum has such a variant.
SymbolId Lowering::arm_variant(const std::string& name, const Span& span, const Context& context, const IrType& type) {
    if (name.find('.') != std::string::npos) return qualified(name, span, context);
    try {
        return qualified(name, span, context);
    } catch (const Diagnostic&) {
        auto error = Diagnostic(span, "match arm must name a variant of " + describe(type)).with_code("E0412")
            .label("'" + name + "' names no variant here");
        if (type.kind == TypeKind::Enum) {
            const auto& variants = enum_variants(type.symbol);
            if (std::ranges::any_of(variants, [&](SymbolId id) { return symbol(id).name == name; }))
                error.help("qualify the variant with its enum: '" + symbol(type.symbol).name + "." + name + "'");
        }
        throw error;
    }
}

// The variant of the enum `type` that `name` names, or no_symbol.
SymbolId Lowering::variant_of(const std::string& name, const Span& span, const Context& context, const IrType& type) {
    if (type.kind != TypeKind::Enum) return no_symbol;
    SymbolId found = no_symbol;
    try {
        found = qualified(name, span, context);
    } catch (const Diagnostic&) {
        return no_symbol;
    }
    if (found == no_symbol || symbol(found).kind != SymbolKind::Variant || symbol(found).owner != type.symbol)
        return no_symbol;
    return found;
}

// The type that a pattern's name names, when it names one.
std::optional<IrType> Lowering::named_type(const std::string& name, const Span& span, const Context& context) {
    TypeSyntax syntax{};
    syntax.span = span;
    syntax.name = name;
    if (name.find('.') == std::string::npos && !primitive(name)) {
        const auto found = find_unrecorded(name, context, span);
        if (found == no_symbol) return std::nullopt;
        const auto kind = symbol(found).kind;
        if (!class_or_interface(kind) && kind != SymbolKind::Enum && kind != SymbolKind::Alias) return std::nullopt;
    }
    try {
        return type(syntax, context);
    } catch (const Diagnostic&) {
        return std::nullopt;
    }
}

// What a pattern says about an optional subject, on the pattern as lowering
// resolves it (Types.md, Narrowing and Match): whether it matches the absent
// value, and whether every value it matches is present. The narrowing
// analysis asks it before the body is lowered, and lowering checks each arm
// of a match on an optional against it (check_arm_presence), so the two can
// never decide differently. A name is resolved, never compared by its
// spelling: a variant is library Optional's `None` only when it resolves to
// it, whatever enum or alias names it, and a type can be absent when it
// resolves to an optional, also through an alias. A pattern that does not
// resolve says nothing; lowering reports it.
ArmPresence Lowering::arm_presence(const PatternSyntax& pattern, const IrType* subject, Context& context) {
    using Kind = PatternSyntax::Kind;
    SpeculativeDiagnostics speculative;
    const auto typed = [&](const IrType& type) {
        if (!optional_payload(type)) return ArmPresence{false, true};
        // `x: P?` on a `P??` matches the present layer (is_pattern); on any
        // other optional subject it matches the absent value. Without the
        // subject's type it is taken to do neither, which narrows nothing.
        if (!subject) return ArmPresence{};
        if (const auto* payload = optional_payload(*subject); payload && *payload == type && type != *subject)
            return ArmPresence{false, true};
        return ArmPresence{true, false};
    };
    try {
        switch (pattern.kind) {
        case Kind::Nil:
        case Kind::Wildcard:
            return {true, false};
        case Kind::Binding:
            if (!pattern.type) return {true, false};
            return typed(type(*pattern.type, context));
        case Kind::Type:
            return typed(type(*pattern.type, context));
        case Kind::Literal:
        case Kind::Tuple:
            return {false, true};
        case Kind::Variant:
            break;
        }
        SymbolId variant = no_symbol;
        try {
            variant = qualified(pattern.name, pattern.span, context);
        } catch (const Diagnostic&) {
            variant = no_symbol;
        }
        if (variant != no_symbol && symbol(variant).kind == SymbolKind::Variant) {
            const auto owner = symbol(variant).owner;
            const bool optional = library_enum_type(symbol(owner).type, "std/core/optional.nra", "Optional");
            if (optional && variant == library_variant(owner, "None", pattern.span))
                return {!pattern.payload, false};
            // Optional's `Some`, or a variant of another enum, which on an
            // optional subject tests the present value.
            return {false, true};
        }
        if (const auto named = named_type(pattern.name, pattern.span, context)) {
            if (pattern.payload) return {false, true};
            return typed(*named);
        }
    } catch (const Diagnostic&) {
    }
    return {};
}

PresenceResolver Lowering::presence_resolver(Context& context) {
    return {[this, &context](const PatternSyntax& pattern, const TypeSyntax* subject) {
                std::optional<IrType> resolved;
                if (subject) {
                    SpeculativeDiagnostics speculative;
                    try {
                        resolved = type(*subject, context);
                    } catch (const Diagnostic&) {
                        // An unresolved type is reported where it is lowered.
                    }
                }
                const auto facts = arm_presence(pattern, resolved ? &*resolved : nullptr, context);
                presence_used_[&pattern].push_back(facts);
                return facts;
            },
            [this, &context](const TypeSyntax& syntax) {
                SpeculativeDiagnostics speculative;
                try {
                    return optional_payload(type(syntax, context)) != nullptr;
                } catch (const Diagnostic&) {
                    // An unresolved type is reported where it is lowered;
                    // until then it narrows nothing.
                    return true;
                }
            }};
}

// The arm's facts that the narrowing analysis used (each answer the
// resolver gave it for this pattern, or, when it asked none, the facts on
// the lowered subject), checked against what its lowered pattern covers on
// an optional subject: an arm the analysis read as matching the absent value
// covers it, and one it read as proving presence covers only present
// values. A difference is a defect in arm_presence, never a program's.
void Lowering::check_arm_presence(const PatternSyntax& pattern, const IrType& subject, bool covers_absent,
                                  bool only_present, Context& context) {
    if (!optional_payload(subject)) return;
    std::vector<ArmPresence> used;
    if (const auto found = presence_used_.find(&pattern); found != presence_used_.end()) used = found->second;
    else used.push_back(arm_presence(pattern, &subject, context));
    for (const auto& facts : used)
        if ((facts.matches_absent && !covers_absent) || (facts.proves_present && !only_present))
            throw std::logic_error("the narrowing facts of a match arm disagree with its pattern at " +
                                   pattern.span.file + ":" + std::to_string(pattern.span.line));
}

// A local bound by a pattern, constant and assigned once, declared ahead of
// the arms and stored where the pattern matches.
SymbolId Lowering::pattern_binding(const PatternSyntax& pattern, const IrType& type, std::vector<IrNode>& declarations,
                                   Context& context, SymbolId owner) {
    auto& names = context.scopes.back();
    if (names.contains(pattern.name))
        throw duplicate_local(pattern.name_span, "duplicate match binding '" + pattern.name + "'",
                              names.find(pattern.name)->second);
    const auto local = add(SymbolKind::Local, pattern.name, pattern.name_span, owner);
    if (pattern.shorthand) shorthand_bindings_.insert(local);
    names.emplace(pattern.name, local);
    symbol(local).type = type;
    symbol(local).constant = true;
    set_attribute(symbol(local), AttributeId::BindingLast, attribute_bool(true));
    auto declare = node(IrOp::Initialize, pattern.span);
    declare.symbol = local;
    declarations.push_back(std::move(declare));
    return local;
}

// Lowers one pattern of an arm against `value`, an expression that reads
// the matched value and may be repeated. Tests and stores are appended to
// `steps` in written order, bindings declared in `declarations` and in the
// innermost scope, and the pattern as coverage sees it is returned.
Lowering::CoverPattern Lowering::lower_pattern(const PatternSyntax& pattern, const IrNode& value,
                                               std::vector<PatternStep>& steps,
                                               std::vector<IrNode>& declarations, Context& context,
                                               SymbolId owner) {
    const Nest nest(*this, pattern.span);
    using Kind = PatternSyntax::Kind;
    const auto& type = value.type;
    switch (pattern.kind) {
    case Kind::Wildcard:
        return {};
    case Kind::Binding: {
        if (pattern.type) return is_pattern(pattern, value, steps, declarations, context, owner);
        // A name in a sub-position binds; one that names a type would read
        // as a type test and is not taken as a binding (E0499).
        if (variant_of(pattern.name, pattern.name_span, context, type) == no_symbol)
            if (const auto named = named_type(pattern.name, pattern.name_span, context)) {
                auto error = Diagnostic(pattern.name_span, "'" + pattern.name + "' names a type, not a new binding")
                    .with_code("E0499").label("a name in a pattern binds the value; this one names the type " +
                                              describe(*named))
                    .help("write '_: " + pattern.name + "' to test the type, or bind it with a name that is not " +
                          "used in the pattern, as 'name: " + pattern.name + "'");
                // The fix writes the type test, and is offered only where
                // that test is one the subject's type admits, so the fixed
                // file checks.
                const auto& subject = optional_payload(type) ? *optional_payload(type) : type;
                const bool admitted = *named == subject ||
                    (class_reference(*named) && class_reference(subject) && !optional_payload(*named) &&
                     (assignable(*named, receiver_type(subject)) || assignable(receiver_type(subject), *named)));
                if (admitted && user_source(pattern.name_span.file))
                    if (const auto written = source_text(pattern.name_span); written && *written == pattern.name)
                        error.suggest("test the type, binding nothing", pattern.name_span, "_: " + pattern.name,
                                      Applicability::MachineApplicable);
                throw error;
            }
        if (type.kind == TypeKind::Void)
            throw Diagnostic(pattern.span, "a pattern cannot bind a value of type void").with_code("E0416");
        const auto local = pattern_binding(pattern, type, declarations, context, owner);
        steps.push_back({std::nullopt, store_local(local, type, value, pattern.span)});
        return {};
    }
    case Kind::Type:
        return is_pattern(pattern, value, steps, declarations, context, owner);
    case Kind::Nil: {
        // The absent value of the outermost layer: Optional's None.
        if (!optional_payload(type))
            throw Diagnostic(pattern.span, "nil requires an optional type").with_code("E0425")
                .label("the matched value has type " + describe(type) + ", which is never absent");
        steps.push_back({presence_test(value, pattern.span, true), std::nullopt});
        return CoverPattern::of(library_variant(type.symbol, "None", pattern.span));
    }
    case Kind::Literal:
        if (optional_payload(type)) return present_pattern(pattern, value, steps, declarations, context, owner);
        return literal_pattern(pattern, value, steps, context);
    case Kind::Tuple: {
        if (type.kind != TypeKind::Tuple && optional_payload(type) && optional_payload(type)->kind == TypeKind::Tuple)
            return present_pattern(pattern, value, steps, declarations, context, owner);
        // On a value that is not a tuple, such as an `any`, a tuple of
        // types is the type pattern of that tuple type, as in 0.3.0.
        if (type.kind != TypeKind::Tuple && !pattern.elements.empty() &&
            std::ranges::all_of(pattern.elements, [&](const PatternSyntax& element) {
                return (element.kind == Kind::Type && element.name.empty() && element.type) ||
                       (((element.kind == Kind::Variant && !element.payload) ||
                         (element.kind == Kind::Binding && !element.type)) &&
                        named_type(element.name, element.span, context).has_value());
            })) {
            auto as_type = pattern;
            as_type.kind = Kind::Type;
            TypeSyntax tuple{};
            tuple.span = pattern.span;
            tuple.name = "[tuple]";
            for (const auto& element : pattern.elements) {
                if (element.kind == Kind::Type) {
                    tuple.arguments.push_back(*element.type);
                } else {
                    TypeSyntax named{};
                    named.span = element.span;
                    named.name = element.name;
                    tuple.arguments.push_back(std::move(named));
                }
            }
            as_type.type = std::move(tuple);
            return is_pattern(as_type, value, steps, declarations, context, owner);
        }
        if (type.kind != TypeKind::Tuple)
            throw Diagnostic(pattern.span, "a tuple pattern cannot match a value of type " + describe(type))
                .with_code("E0412").label("the value has type " + describe(type));
        if (pattern.elements.size() != type.arguments.size())
            throw Diagnostic(pattern.span, "a tuple pattern must have one sub-pattern per element")
                .with_code("E0426").label("expected " + plural(type.arguments.size(), "element") + ", found " +
                                          std::to_string(pattern.elements.size()));
        auto result = CoverPattern::of(no_symbol);
        for (std::size_t i = 0; i < pattern.elements.size(); ++i) {
            auto project = node(IrOp::Project, pattern.elements[i].span, type.arguments[i]);
            project.text = std::to_string(i);
            project.operands.push_back(value);
            result.arguments.push_back(
                element_pattern(pattern.elements[i], std::move(project), steps, declarations, context, owner));
        }
        return result;
    }
    case Kind::Variant:
        break;
    }
    // `record { name: p }`: the anonymous record the value is, or holds
    // when it is optional.
    if (pattern.anonymous_record) {
        if (optional_payload(type)) return present_pattern(pattern, value, steps, declarations, context, owner);
        if (type.kind != TypeKind::Record || type.symbol >= program_.symbols.size() ||
            !anonymous_record_name(symbol(type.symbol).name))
            throw Diagnostic(pattern.span, "a value of type " + describe(type) + " is never an anonymous record")
                .with_code("E0490").label("the matched value has type " + describe(type));
        return record_pattern(pattern, type, value, steps, declarations, context, owner);
    }
    // A name, with or without a payload: a variant of the matched enum
    // first, then a type (a record's destructuring with a payload).
    // A name of one of the enum's variants is read as that variant, also
    // where a type has the name: unqualified, it is E0412 with the
    // qualified spelling.
    if (type.kind == TypeKind::Enum &&
        (variant_of(pattern.name, pattern.span, context, type) != no_symbol ||
         std::ranges::any_of(enum_variants(type.symbol), [&](SymbolId id) { return symbol(id).name == pattern.name; })))
        return variant_pattern(pattern, value, steps, declarations, context, owner);
    // A generic record's bare name destructures each of its instances.
    if (pattern.payload) {
        const auto* matched = optional_payload(type) ? optional_payload(type) : &type;
        if (matched->kind == TypeKind::Record && !matched->arguments.empty() && record_class(matched->symbol)) {
            SymbolId named = no_symbol;
            try {
                named = qualified(pattern.name, pattern.span, context);
            } catch (const Diagnostic&) {
            }
            if (named == matched->symbol) {
                if (matched != &type) return present_pattern(pattern, value, steps, declarations, context, owner);
                return record_pattern(pattern, type, value, steps, declarations, context, owner);
            }
        }
    }
    if (const auto named = named_type(pattern.name, pattern.span, context)) {
        if (!pattern.payload) {
            auto as_type = pattern;
            as_type.kind = Kind::Type;
            TypeSyntax syntax{};
            syntax.span = pattern.span;
            syntax.name = pattern.name;
            as_type.type = syntax;
            return is_pattern(as_type, value, steps, declarations, context, owner);
        }
        if (optional_payload(type) && !(named->kind == TypeKind::Enum && optional_payload(*named)))
            return present_pattern(pattern, value, steps, declarations, context, owner);
        if ((named->kind == TypeKind::Record || named->kind == TypeKind::Object) && record_class(named->symbol))
            return record_pattern(pattern, *named, value, steps, declarations, context, owner);
        throw Diagnostic(pattern.span, "a type pattern takes no payload").with_code("E0412")
            .label(describe(*named) + " is not a record")
            .help("write '_: " + pattern.name + "' to test the type, or name a variant with its enum");
    }
    if (const auto* payload = optional_payload(type);
        payload && payload->kind == TypeKind::Enum && variant_of(pattern.name, pattern.span, context, *payload) != no_symbol)
        return present_pattern(pattern, value, steps, declarations, context, owner);
    if (type.kind != TypeKind::Enum) {
        if (pattern.name.find('.') == std::string::npos && !pattern.payload)
            throw Diagnostic(pattern.span, "'" + pattern.name + "' names no variant or type").with_code("E0412")
                .label("the matched value has type " + describe(type))
                .help("a name alone is a variant of the matched enum or a type; bind the value inside a "
                      "tuple, a payload or as 'name: Type'");
        throw Diagnostic(pattern.span, "a variant pattern cannot match a value of type " + describe(type))
            .with_code("E0412").label("the value has type " + describe(type));
    }
    return variant_pattern(pattern, value, steps, declarations, context, owner);
}

// A variant pattern on an enum value: the test on its tag (or on a
// fieldless enum's value), then each payload in written order.
Lowering::CoverPattern Lowering::variant_pattern(const PatternSyntax& pattern, const IrNode& value,
                                                 std::vector<PatternStep>& steps, std::vector<IrNode>& declarations,
                                                 Context& context, SymbolId owner) {
    const auto& type = value.type;
    const auto variant = arm_variant(pattern.name, pattern.span, context, type);
    if (symbol(variant).kind != SymbolKind::Variant || symbol(variant).owner != type.symbol) {
        auto error = Diagnostic(pattern.span, "match arm must name a variant of " + describe(type)).with_code("E0412");
        // An unqualified name of one of the enum's variants that another
        // declaration also has is still the variant, written with its enum.
        if (pattern.name.find('.') == std::string::npos && type.kind == TypeKind::Enum &&
            std::ranges::any_of(enum_variants(type.symbol), [&](SymbolId id) { return symbol(id).name == pattern.name; }))
            error.label("'" + pattern.name + "' names a variant of " + describe(type) + " here, not the " +
                        std::string(class_or_interface(symbol(variant).kind) ? "class" : "declaration") + " of that name")
                .help("qualify the variant with its enum: '" + symbol(type.symbol).name + "." + pattern.name + "'");
        throw error;
    }
    if (const auto separator = pattern.name.rfind('.'); separator != std::string::npos) {
        const auto qualifier = qualified(pattern.name.substr(0, separator), pattern.span, context);
        if (symbol(qualifier).kind == SymbolKind::Alias && symbol(qualifier).type != type)
            throw Diagnostic(pattern.span, "match arm must use an overlay of " + describe(type)).with_code("E0412");
    }
    const auto fields = constructor_arguments(type, variant);
    const auto names = symbol(variant).payload_names;
    if (pattern.elements.size() != fields.size() || (pattern.payload && pattern.named != !names.empty()))
        throw Diagnostic(pattern.span, "match pattern must bind each payload field, using _ to ignore a field")
            .with_code("E0412");
    // The test, on a payload enum's tag or a fieldless enum's value.
    IrNode test;
    if (has_enum_payload(program_, type.symbol)) {
        auto tag = node(IrOp::EnumTag, pattern.span, arm_index_type);
        tag.operands.push_back(value);
        auto ordinal = node(IrOp::Integer, pattern.span, arm_index_type);
        ordinal.text = std::to_string(variant_ordinal(variant));
        test = equals(std::move(tag), std::move(ordinal), pattern.span);
    } else {
        auto constant = node(IrOp::Reference, pattern.span, type);
        constant.symbol = variant;
        test = equals(value, std::move(constant), pattern.span);
    }
    steps.push_back({std::move(test), std::nullopt});
    auto result = CoverPattern::of(variant, std::vector<CoverPattern>(fields.size()));
    std::set<std::string> seen;
    for (std::size_t i = 0; i < pattern.elements.size(); ++i) {
        auto field = i;
        if (pattern.named) {
            const auto& name = pattern.fields[i];
            const auto found = std::ranges::find(names, name);
            if (found == names.end() || !seen.insert(name).second)
                throw Diagnostic(pattern.field_spans[i], "unknown or repeated enum payload field '" + name + "'")
                    .with_code("E0427");
            field = static_cast<std::size_t>(found - names.begin());
        }
        auto project = node(IrOp::EnumProject, pattern.elements[i].span, fields[field]);
        project.symbol = variant;
        project.text = std::to_string(field);
        project.operands.push_back(value);
        result.arguments[field] =
            element_pattern(pattern.elements[i], std::move(project), steps, declarations, context, owner);
    }
    return result;
}

// A pattern of the payload type on an optional value (Types.md, Optional
// types): the value is present, and its payload matches the pattern.
Lowering::CoverPattern Lowering::present_pattern(const PatternSyntax& pattern, const IrNode& value,
                                                 std::vector<PatternStep>& steps, std::vector<IrNode>& declarations,
                                                 Context& context, SymbolId owner) {
    const auto& type = value.type;
    steps.push_back({presence_test(value, pattern.span, false), std::nullopt});
    const auto some = library_variant(type.symbol, "Some", value.span);
    auto present = node(IrOp::EnumProject, value.span, *optional_payload(type));
    present.symbol = some;
    present.text = "0";
    present.operands.push_back(value);
    std::vector<CoverPattern> inner;
    inner.push_back(element_pattern(pattern, std::move(present), steps, declarations, context, owner));
    return CoverPattern::of(some, std::move(inner));
}

// A literal on a value of its type, compared with the built-in equality of
// that type: integers and characters by value, strings by their bytes,
// Booleans. No
// `equals` or user-defined operator takes part. The literal is typed by the
// matched value, as an initializer is by its declared type. Another type
// with literal constants and built-in equality is one more kind here.
Lowering::CoverPattern Lowering::literal_pattern(const PatternSyntax& pattern, const IrNode& value,
                                                 std::vector<PatternStep>& steps, Context& context) {
    const auto& type = value.type;
    const auto& written = *pattern.literal;
    const auto shown = source_text(written.span).value_or("");
    const bool comparable = type.kind == TypeKind::Integer || type.kind == TypeKind::String ||
                            type.kind == TypeKind::Bool || type.kind == TypeKind::Char;
    if (!comparable)
        throw Diagnostic(pattern.span, "a value of type " + describe(type) + " is never " +
                                       (shown.empty() ? std::string("this literal") : "'" + shown + "'"))
            .with_code("E0490").label("the matched value has type " + describe(type))
            .help("a literal pattern matches an integer, a character, a string or a Boolean");
    const auto& spelled = written.kind == ExprKind::Unary ? written.operands.front() : written;
    const auto literal_kind = spelled.kind == ExprKind::String ? TypeKind::String
                            : spelled.kind == ExprKind::Boolean ? TypeKind::Bool
                            : spelled.character               ? TypeKind::Char : TypeKind::Integer;
    if (literal_kind != type.kind)
        throw Diagnostic(pattern.span, "a value of type " + describe(type) + " is never " +
                                       (literal_kind == TypeKind::String ? "a string" :
                                        literal_kind == TypeKind::Bool ? "a Boolean" :
                                        literal_kind == TypeKind::Char ? "a character" : "an integer"))
            .with_code("E0490").label("the matched value has type " + describe(type));
    // A literal whose suffix names another type than the value's is E0403
    // here, as an initializer of that type would be: no widening or
    // narrowing between integer types is assignable.
    auto literal = this->value(written, context, &type);
    const auto key = literal_key(literal);
    if (!key)
        throw Diagnostic(pattern.span, "a literal pattern must be a constant").with_code("E0231")
            .label("not a literal pattern");
    // Text compares by its bytes (TextEqual), as `==` on two strings does.
    auto test = equals(value, std::move(literal), pattern.span);
    if (type.kind == TypeKind::String) test.op = IrOp::TextEqual;
    steps.push_back({std::move(test), std::nullopt});
    return CoverPattern::of_literal(*key);
}

// The canonical text of a lowered literal, by which coverage compares two
// literal patterns: equal values have one text whatever their spelling. It
// is built from the literal's value, never from its source text: an
// integer's value, a string's decoded bytes (escapes decoded, no Unicode
// normalisation: two strings are one key when their UTF-8 bytes are equal,
// as `==` compares them), a Boolean's value.
std::optional<std::string> Lowering::literal_key(const IrNode& literal) const {
    switch (literal.op) {
    case IrOp::Boolean:
        return literal.text;
    case IrOp::String: {
        std::string text = "\"";
        for (const unsigned char c : literal.text) {
            if (c == '"' || c == '\\') text += std::string("\\") + static_cast<char>(c);
            else if (c == '\n') text += "\\n";
            else if (c == '\t') text += "\\t";
            else if (c < 0x20 || c == 0x7f) {
                char escaped[8];
                std::snprintf(escaped, sizeof escaped, "\\x%02X", c);
                text += escaped;
            } else {
                text += static_cast<char>(c);
            }
        }
        return text + "\"";
    }
    // An integer's key is its value, in decimal without leading zeros:
    // `10`, `010`, `1'0` and `10s8` are one key, and `-0` is `0`.
    case IrOp::Integer:
    case IrOp::Unary: {
        // A character's key is its code point, written as the literal of
        // that code point: `'b'`, `'\u{62}'` and `'\x62'` are one key.
        if (literal.op == IrOp::Integer && literal.type.kind == TypeKind::Char) {
            const auto parsed = parse_integer_literal(literal.text);
            if (!parsed || parsed->negative || parsed->magnitude > 0x10FFFF) return std::nullopt;
            return character_key(static_cast<std::uint32_t>(parsed->magnitude));
        }
        const bool negated = literal.op == IrOp::Unary;
        if (negated && (literal.text != "-" || literal.operands.size() != 1 ||
                        literal.operands.front().op != IrOp::Integer))
            return std::nullopt;
        const auto parsed = parse_integer_literal(negated ? literal.operands.front().text : literal.text);
        if (!parsed) return std::nullopt;
        const bool negative = parsed->negative != negated && parsed->magnitude != 0;
        return (negative ? "-" : "") + std::to_string(parsed->magnitude);
    }
    default:
        return std::nullopt;
    }
}

// A record's destructuring, `R { field: p, label }` or `R(p, q)` in the
// order of its header: the value is an `R` (tested when its type is wider),
// and each component, read as `value.field` is read anywhere, matches its
// sub-pattern in written order.
Lowering::CoverPattern Lowering::record_pattern(const PatternSyntax& pattern, const IrType& record, const IrNode& value,
                                                std::vector<PatternStep>& steps, std::vector<IrNode>& declarations,
                                                Context& context, SymbolId owner) {
    const auto& type = value.type;
    // A value record is matched only as itself: no other type holds one
    // but its optional, which present_pattern unwraps first. A generic
    // record's name matches each of its instances.
    const bool value_record = record.kind == TypeKind::Record;
    const bool exact = type == record || (value_record && type.kind == TypeKind::Record && type.symbol == record.symbol);
    if (!exact && value_record)
        throw Diagnostic(pattern.span, "a value of type " + describe(type) + " is never " + article(describe(record)))
            .with_code("E0490").label("the matched value has type " + describe(type));
    if (!exact) {
        if (!class_reference(type) || !(assignable(record, type) || symbol(receiver_type(type).symbol).kind == SymbolKind::Interface))
            throw Diagnostic(pattern.span, "a value of type " + describe(type) + " is never " + article(describe(record)))
                .with_code("E0490").label("the matched value has type " + describe(type));
        auto test = node(IrOp::ClassIs, pattern.span, bool_type);
        test.type_arguments.push_back(record);
        test.operands.push_back(value);
        steps.push_back({std::move(test), std::nullopt});
    }
    // The record, in a hidden constant that the reads name.
    const auto saved = add(SymbolKind::Local, "$record", pattern.span, owner);
    symbol(saved).type = exact ? type : record;
    symbol(saved).constant = true;
    auto save = node(IrOp::Initialize, pattern.span);
    save.symbol = saved;
    if (exact) {
        save.operands.push_back(value);
    } else {
        auto cast = node(IrOp::ClassCast, pattern.span, record);
        cast.operands.push_back(value);
        save.operands.push_back(std::move(cast));
    }
    steps.push_back({std::nullopt, std::move(save)});
    const auto hidden = "$record" + std::to_string(saved);
    context.scopes.back().emplace(hidden, saved);
    const auto components = resolved_record_components(record.symbol);
    if (pattern.named ? pattern.elements.size() > components.size() : pattern.elements.size() != components.size())
        throw Diagnostic(pattern.span, "a record pattern names each component it matches, or lists all of them in order")
            .with_code("E0426").label(describe(record) + " has " + plural(components.size(), "component"));
    auto result = CoverPattern::of(record.symbol, std::vector<CoverPattern>(components.size()));
    std::set<std::string> seen;
    for (std::size_t i = 0; i < pattern.elements.size(); ++i) {
        auto index = i;
        const auto& at = pattern.named ? pattern.field_spans[i] : pattern.elements[i].span;
        if (pattern.named) {
            const auto found = std::ranges::find_if(components, [&](SymbolId id) { return symbol(id).name == pattern.fields[i]; });
            if (found == components.end() || !seen.insert(pattern.fields[i]).second)
                throw Diagnostic(at, "unknown or repeated record component '" + pattern.fields[i] + "'").with_code("E0427")
                    .label(describe(record) + " has no other component of this name");
            index = static_cast<std::size_t>(found - components.begin());
        }
        if (pattern.elements[i].kind == PatternSyntax::Kind::Wildcard) {
            // A braced pattern names the component even when it reads
            // nothing, so its tags apply (`.Internal` is E0911); a `_` in a
            // position of the positional form names nothing. Any other
            // sub-pattern reads the component, which checks them.
            if (pattern.named) check_tagged_use(program_, components[index], at, lexical_owner(context));
            continue;
        }
        Expr receiver{ExprKind::Name, at, hidden, {}, {}, {}};
        Expr read{ExprKind::Member, at, symbol(components[index]).name, {std::move(receiver)}, {}, {}};
        auto field = this->value(read, context);
        result.arguments[index] =
            element_pattern(pattern.elements[i], std::move(field), steps, declarations, context, owner);
    }
    if (!exact) return result.arguments.empty() || std::ranges::all_of(result.arguments, [](const CoverPattern& item) {
               return item.kind == CoverPattern::Kind::Wildcard;
           }) ? CoverPattern::of_type(record) : CoverPattern{CoverPattern::Kind::Opaque};
    return result;
}

// A payload or element: bound directly, or saved in a hidden constant and
// matched when it is any other pattern. `_` projects nothing.
Lowering::CoverPattern Lowering::element_pattern(const PatternSyntax& pattern, IrNode projection,
                                                 std::vector<PatternStep>& steps, std::vector<IrNode>& declarations,
                                                 Context& context, SymbolId owner) {
    using Kind = PatternSyntax::Kind;
    if (pattern.kind == Kind::Wildcard) return {};
    if (pattern.kind == Kind::Binding && !pattern.type)
        return lower_pattern(pattern, projection, steps, declarations, context, owner);
    const auto saved = add(SymbolKind::Local, "$pattern", pattern.span, owner);
    symbol(saved).type = projection.type;
    symbol(saved).constant = true;
    const auto type = projection.type;
    auto save = node(IrOp::Initialize, pattern.span);
    save.symbol = saved;
    save.operands.push_back(std::move(projection));
    steps.push_back({std::nullopt, std::move(save)});
    return lower_pattern(pattern, load_local(saved, type, pattern.span), steps, declarations, context, owner);
}

// The subject of a type test in a narrowing `if` (docs/design/
// Expressions030.md, Narrowing): a class or interface reference, `class`,
// `any`, an optional of one of them, a two-layer optional, or a scalar or
// string.
void Lowering::is_subject(const IrNode& subject) const {
    const auto& type = subject.type;
    // An optional class or interface reference, or `any?`: `nil` matches
    // its absence.
    if (const auto* payload = optional_payload(type);
        payload && (class_reference(*payload) || payload->kind == TypeKind::Any))
        return;
    // A two-layer optional `P??`: `x is n: P?` tests the outer layer, as the
    // arm `n: P?` does (Types.md, Match), and `nil` its absence.
    if (const auto* payload = optional_payload(type); payload && optional_payload(*payload)) return;
    if (class_reference(type) || type.kind == TypeKind::Any || scalar_subject(type)) return;
    auto error = Diagnostic(subject.span, "a type test cannot test a value of type " + describe(type)).with_code("E0411")
        .label("the subject has type " + describe(type));
    if (type.kind == TypeKind::TypeParameter)
        error.help("convert it with 'as any' to test the type of its value");
    else if (type.kind == TypeKind::Enum || type.kind == TypeKind::Tuple)
        error.help("use 'match' for " + std::string(type.kind == TypeKind::Enum ? "an enum" : "a tuple"));
    else
        error.note("a type test's subject is a class or interface reference, 'class', 'any', a scalar or a string");
    throw error;
}

bool Lowering::scalar_subject(const IrType& type) const {
    return type.kind == TypeKind::Bool || type.kind == TypeKind::Integer || type.kind == TypeKind::Float ||
           type.kind == TypeKind::String || type.kind == TypeKind::Char;
}

// A type pattern, `Type`, `_: Type` or `name: Type`: its tests and
// binding, and what it covers. A pattern that cannot match the value's type
// is E0490. A type pattern matches every value of the value's static type
// when its type is that type or a base of it, and covers it.
Lowering::CoverPattern Lowering::is_pattern(const PatternSyntax& pattern, const IrNode& value,
                                            std::vector<PatternStep>& steps, std::vector<IrNode>& declarations,
                                            Context& context, SymbolId owner) {
    using Kind = PatternSyntax::Kind;
    const auto& subject = value.type;
    const auto never = [&](const std::string& what) {
        return Diagnostic(pattern.span, "a value of type " + describe(subject) + " is never " + what)
            .with_code("E0490").label("the subject has type " + describe(subject));
    };
    if (subject.kind == TypeKind::Any) return any_pattern(pattern, value, steps, declarations, context, owner);
    if (const auto* payload = optional_payload(subject)) {
        // An optional: a type pattern tests the present value (docs/lang/
        // Types.md, Casts and optionals); the later steps run only once it
        // is present.
        if (const auto tested = type(*pattern.type, context); optional_payload(tested)) {
            // `x: P?` on a `P??`: the present layer, as `x: T` on a `T?` is
            // (Types.md, Match); `x` is bound to it, which may be absent.
            if (tested == *payload && tested != subject) {
                steps.push_back({presence_test(value, pattern.span, false), std::nullopt});
                const auto some = library_variant(subject.symbol, "Some", value.span);
                if (pattern.kind == Kind::Binding) {
                    auto present = node(IrOp::EnumProject, value.span, *payload);
                    present.symbol = some;
                    present.text = "0";
                    present.operands.push_back(value);
                    const auto local = pattern_binding(pattern, tested, declarations, context, owner);
                    steps.push_back({std::nullopt, store_local(local, tested, std::move(present), pattern.span)});
                }
                return CoverPattern::of(some, {CoverPattern{}});
            }
            if (payload->kind == TypeKind::Any && tested != subject)
                throw Diagnostic(pattern.type->span, "an optional type pattern on a value of type any?")
                    .with_code("E0490").label("the subject has type any?")
                    .help("match absence with a 'nil' arm and the type with a pattern of " +
                          describe(*optional_payload(tested)));
            return optional_pattern(pattern, value, tested, steps, declarations, context, owner);
        }
        steps.push_back({presence_test(value, pattern.span, false), std::nullopt});
        const auto some = library_variant(subject.symbol, "Some", value.span);
        auto present = node(IrOp::EnumProject, value.span, *payload);
        present.symbol = some;
        present.text = "0";
        present.operands.push_back(value);
        // The patterns of an `any` read its snapshot from a constant local.
        if (payload->kind == TypeKind::Any) {
            const auto saved = add(SymbolKind::Local, "$present", pattern.span, owner);
            symbol(saved).type = *payload;
            symbol(saved).constant = true;
            auto save = node(IrOp::Initialize, pattern.span);
            save.symbol = saved;
            save.operands.push_back(std::move(present));
            steps.push_back({std::nullopt, std::move(save)});
            return CoverPattern::of(some, {any_pattern(pattern, load_local(saved, *payload, pattern.span), steps,
                                                        declarations, context, owner)});
        }
        return CoverPattern::of(some, {is_pattern(pattern, present, steps, declarations, context, owner)});
    }
    const auto retired_sites = retired_character_sites_.size();
    auto tested = type(*pattern.type, context);
    if (const auto site = retired_character_since(retired_sites);
        site && tested.kind == TypeKind::Char && class_reference(subject))
        decline_retired_character(*site, class_test_reason);
    if (is_primitive_reference(tested))
        throw Diagnostic(pattern.type->span, "a primitive reference is not a type pattern").with_code("E0490");
    if (optional_payload(tested)) {
        // `x is v: D?` on an `x` that is never absent: the `?` adds nothing.
        auto error = Diagnostic(pattern.type->span, "an optional type tested on a value that is never absent")
            .with_code("E0415").label(describe(subject) + " is never absent");
        const auto& written = pattern.type->span;
        if (const auto mark = source_span(written.file, written.offset + written.length - 1, 1);
            mark && source_text(*mark) == "?")
            error.suggest("test for the type itself", *mark, "", Applicability::MachineApplicable);
        throw error;
    }
    const auto bind = [&](IrNode bound) {
        if (pattern.kind != Kind::Binding) return;
        // A binding that forgets a scope-bound subject is E0605.
        reject_erasure(subject, tested, pattern.span);
        const auto local = pattern_binding(pattern, tested, declarations, context, owner);
        steps.push_back({std::nullopt, store_local(local, tested, std::move(bound), pattern.span)});
    };
    // A value that is not a class reference, a scalar or a string matches a
    // pattern of its own type only, which tests nothing; a type parameter
    // without a class bound, `x: T`, is one of these.
    if (!class_reference(subject) && !scalar_subject(subject)) {
        if (tested != subject) {
            if (subject.kind == TypeKind::TypeParameter)
                throw Diagnostic(value.span, "match cannot test the type of a value of type " + describe(subject))
                    .with_code("E0411").label("the subject has type " + describe(subject))
                    .help("convert it with 'as any' to test the type of its value");
            throw never(article(describe(tested)));
        }
        bind(value);
        return {};
    }
    reject_owner_test(subject, pattern.span);
    reject_owner_target(subject, tested, pattern.span);
    // A type parameter with a class bound matches a pattern of its own type,
    // `x: T`, with every value, as one without a bound does: the pattern
    // tests nothing and covers the column.
    if (subject.kind == TypeKind::TypeParameter && tested == subject) {
        bind(value);
        return {};
    }
    const bool reference = class_reference(tested) && tested.kind == TypeKind::Object;
    if (scalar_subject(subject)) {
        if (tested != subject) throw never(article(describe(tested)));
        bind(value);
        return {};
    }
    if (!reference) throw never(article(describe(tested)));
    const auto subject_class = receiver_type(subject);
    const bool related = assignable(tested, subject_class) || assignable(subject_class, tested) ||
                         symbol(tested.symbol).kind == SymbolKind::Interface ||
                         symbol(subject_class.symbol).kind == SymbolKind::Interface;
    if (!related) throw never(article(describe(tested)));
    // Every value of the static type is a `tested` when it is that type or
    // a base: the pattern tests nothing and covers the column.
    if (assignable(subject, tested)) {
        auto cast = node(IrOp::ClassCast, pattern.span, tested);
        cast.operands.push_back(value);
        bind(std::move(cast));
        return {};
    }
    auto test = node(IrOp::ClassIs, pattern.span, bool_type);
    test.type_arguments.push_back(tested);
    test.operands.push_back(value);
    steps.push_back({std::move(test), std::nullopt});
    auto cast = node(IrOp::ClassCast, pattern.span, tested);
    cast.operands.push_back(value);
    bind(std::move(cast));
    return CoverPattern::of_type(tested);
}

// `v: D?` on a subject of type `C?`: absent or a `D`, as `x is D?` is;
// `v` is bound to the subject as a `D?`. It covers `nil`, and the present
// values that are a `D`.
Lowering::CoverPattern Lowering::optional_pattern(const PatternSyntax& pattern, const IrNode& value,
                                                  const IrType& tested, std::vector<PatternStep>& steps,
                                                  std::vector<IrNode>& declarations, Context& context, SymbolId owner) {
    const auto& subject = value.type;
    // The subject's own optional type matches every value, absent or not,
    // whatever its payload (`V?`, `any?`, `T??`): it tests nothing.
    if (tested == subject) {
        if (pattern.kind == PatternSyntax::Kind::Binding) {
            const auto local = pattern_binding(pattern, tested, declarations, context, owner);
            steps.push_back({std::nullopt, store_local(local, tested, value, pattern.span)});
        }
        return {};
    }
    const auto& payload = *optional_payload(subject);
    const auto& wanted = *optional_payload(tested);
    if (!class_reference(wanted) || optional_payload(wanted) ||
        !(assignable(wanted, receiver_type(payload)) || assignable(receiver_type(payload), wanted) ||
          symbol(wanted.symbol).kind == SymbolKind::Interface ||
          symbol(receiver_type(payload).symbol).kind == SymbolKind::Interface))
        throw Diagnostic(pattern.span, "a value of type " + describe(subject) + " is never " + article(describe(tested)))
            .with_code("E0490").label("the subject has type " + describe(subject));
    const auto some = library_variant(subject.symbol, "Some", value.span);
    const auto project = [&] {
        auto present = node(IrOp::EnumProject, value.span, payload);
        present.symbol = some;
        present.text = "0";
        present.operands.push_back(value);
        return present;
    };
    auto is = node(IrOp::ClassIs, pattern.span, bool_type);
    is.type_arguments.push_back(wanted);
    is.operands.push_back(project());
    auto either = node(IrOp::ShortCircuit, pattern.span, bool_type);
    either.text = "||";
    either.operands.push_back(presence_test(value, pattern.span, true));
    either.body.push_back(std::move(is));
    steps.push_back({std::move(either), std::nullopt});
    if (pattern.kind == PatternSyntax::Kind::Binding) {
        const auto local = pattern_binding(pattern, tested, declarations, context, owner);
        auto cast = node(IrOp::ClassCast, pattern.span, wanted);
        cast.operands.push_back(project());
        auto bound = node(IrOp::SelectValue, pattern.span, tested);
        bound.operands.push_back(presence_test(value, pattern.span, true));
        bound.body.push_back(absent_value(tested, pattern.span));
        bound.alternative.push_back(lift(std::move(cast), tested, pattern.span));
        steps.push_back({std::nullopt, store_local(local, tested, std::move(bound), pattern.span)});
    }
    CoverPattern result{};
    result.kind = CoverPattern::Kind::Or;
    result.arguments.push_back(CoverPattern::of(library_variant(subject.symbol, "None", value.span)));
    result.arguments.push_back(CoverPattern::of(some, {assignable(payload, wanted) ? CoverPattern{} : CoverPattern::of_type(wanted)}));
    return result;
}

// A type pattern on an `any` subject, whose snapshot is a constant local:
// the tag test, and for a class pattern the ClassIs of the unpacked
// reference; a binding is the unpacked value, or the ClassCast of the
// unpacked reference. No type pattern covers every `any`.
Lowering::CoverPattern Lowering::any_pattern(const PatternSyntax& pattern, const IrNode& value,
                                             std::vector<PatternStep>& steps, std::vector<IrNode>& declarations,
                                             Context& context, SymbolId owner) {
    using Kind = PatternSyntax::Kind;
    const auto local = value.symbol;
    auto tested = type(*pattern.type, context);
    // `a: any` matches every value an `any` holds: it tests nothing.
    if (tested.kind == TypeKind::Any) {
        if (pattern.kind == Kind::Binding) {
            const auto bound_local = pattern_binding(pattern, tested, declarations, context, owner);
            steps.push_back({std::nullopt, store_local(bound_local, tested, value, pattern.span)});
        }
        return {};
    }
    const auto tag = any_tag(tested);
    if (!tag)
        throw Diagnostic(pattern.span, "a value of type any is never " + article(shown(tested))).with_code("E0490")
            .label("an any never holds a value of type " + shown(tested));
    steps.push_back({any_tag_is(local, *tag, pattern.span), std::nullopt});
    const bool reference = tested.kind == TypeKind::Object;
    if (reference) {
        auto test = node(IrOp::ClassIs, pattern.span, bool_type);
        test.type_arguments.push_back(tested);
        test.operands.push_back(any_unpack(local, tested, pattern.span));
        steps.push_back({std::move(test), std::nullopt});
    }
    if (pattern.kind == Kind::Binding) {
        const auto bound_local = pattern_binding(pattern, tested, declarations, context, owner);
        auto bound = any_unpack(local, tested, pattern.span);
        if (reference) {
            auto cast = node(IrOp::ClassCast, pattern.span, tested);
            cast.operands.push_back(std::move(bound));
            bound = std::move(cast);
        }
        steps.push_back({std::nullopt, store_local(bound_local, tested, std::move(bound), pattern.span)});
    }
    return CoverPattern::of_type(tested);
}

// Whether an unguarded `_` arm is a plain fallback: its result is a
// literal, `nil` or a name (possibly qualified), or its block is empty or
// holds one `return` of nothing or of such a value, one `break` or one
// `continue`, and its text holds no comment. Removing such an arm, once
// the arms before it cover every value, changes nothing a program does and
// loses nothing a reader wrote.
bool Lowering::plain_fallback(const MatchArm& arm) const {
    if (!arm.pattern || arm.pattern->kind != PatternSyntax::Kind::Wildcard || arm.guard) return false;
    const std::function<bool(const Expr&)> plain = [&](const Expr& value) {
        switch (value.kind) {
        case ExprKind::Integer: case ExprKind::Float: case ExprKind::String: case ExprKind::Boolean:
        case ExprKind::Nil: case ExprKind::Name:
            return true;
        case ExprKind::Member:
            return plain(value.operands.front()) && value.operands.front().kind != ExprKind::Call;
        case ExprKind::Unary:
            return value.text == "-" && (value.operands.front().kind == ExprKind::Integer ||
                                         value.operands.front().kind == ExprKind::Float);
        default:
            return false;
        }
    };
    if (arm.value) {
        if (!plain(*arm.value)) return false;
    } else if (arm.body.size() > 1) {
        return false;
    } else if (arm.body.size() == 1) {
        const auto& only = arm.body.front();
        const bool simple = only.kind == StmtKind::Break || only.kind == StmtKind::Continue ||
            (only.kind == StmtKind::Return && (only.expressions.empty() || plain(only.expressions.front())));
        if (!simple) return false;
    }
    const auto text = source_text(arm.span);
    return text && text->find("//") == std::string::npos && text->find("/*") == std::string::npos;
}

// The fix for E0491 at a plain fallback `_` arm: remove it, with its comma
// (the comma before it when it is the last arm and has none), and its whole
// line, with a line comment that ends the line, when it is alone on the line.
// The fix declines where a line comment follows an arm that shares its line,
// since the comment would move to another arm. Whether the fix was attached.
bool Lowering::fallback_fix(Diagnostic& error, const MatchArm& arm) const {
    const auto file = SourceMap::global().find(arm.span.file);
    if (!file || !user_source(arm.span.file) || !plain_fallback(arm)) return false;
    const auto& text = file->text();
    const auto blank = [&](std::size_t at) { return at < text.size() && (text[at] == ' ' || text[at] == '\t'); };
    const auto begin = arm.span.offset;
    const auto arm_end = begin + arm.span.length;
    // After the arm: its comma, blanks, then a line comment, the end of the
    // line or other text.
    auto after = arm_end;
    while (blank(after)) ++after;
    const bool comma = after < text.size() && text[after] == ',';
    const auto end = comma ? after + 1 : arm_end;
    auto next = end;
    while (blank(next)) ++next;
    const bool comment = text.compare(next, 2, "//") == 0;
    auto line_end = next;  // The '\n' that ends the line, or the end of the file.
    if (comment) {
        while (line_end < text.size() && text[line_end] != '\n') ++line_end;
    } else if (line_end < text.size() && text[line_end] == '\r') {
        ++line_end;
    }
    const bool at_end = comment || line_end >= text.size() || text[line_end] == '\n';
    auto line_start = begin;
    while (line_start > 0 && blank(line_start - 1)) --line_start;
    const bool alone = at_end && (line_start == 0 || text[line_start - 1] == '\n');
    if (comment && !alone) return false;
    auto from = begin;
    auto to = next;
    if (alone) {
        from = line_start;
        to = std::min(text.size(), line_end + 1);
    } else if (at_end) {
        from = line_start;
        to = end;
    }
    std::string kept;
    if (!comma) {
        // The last arm without a comma: the comma before it goes instead,
        // and the blanks and line breaks between that comma and the arm's
        // line stay when the arm's line goes.
        auto before = begin;
        while (before > 0 && std::string_view(" \t\r\n").find(text[before - 1]) != std::string_view::npos) --before;
        if (before == 0 || text[before - 1] != ',') return false;
        if (alone) kept = text.substr(before, from - before);
        else to = arm_end;
        from = before - 1;
    }
    const auto removed = source_span(arm.span.file, from, to - from);
    if (!removed) return false;
    error.suggest("remove the arm: the arms before it cover every value", *removed, kept,
                  Applicability::MachineApplicable);
    return true;
}

// E0410 for a general match: one value that no unguarded arm covers, as a
// pattern, or the type of the value when coverage names none.
Diagnostic Lowering::non_exhaustive_match(const Statement& stmt, const IrType& subject, const CoverPattern& witness,
                                          bool produces_value, SymbolId scope) const {
    const Span keyword{stmt.span.file, stmt.span.line, stmt.span.column, stmt.span.offset, 5};
    const auto missing = cover_text(witness, subject, scope);
    // A character or string literal carries its own quotes, and is shown as
    // written; any other pattern is quoted as a diagnostic quotes code.
    const auto shown = missing.starts_with('\'') || missing.starts_with('"') ? missing : "'" + missing + "'";
    Diagnostic error = missing == "_"
        ? Diagnostic(keyword, "non-exhaustive match on a value of type " + describe(subject)).with_code("E0410")
              .label("a value may match no arm")
        : Diagnostic(keyword, "non-exhaustive match, " + shown + " is not covered").with_code("E0410")
              .label(shown + " is not covered");
    error.note("a guarded arm covers no value; a match without a '_' arm needs an unguarded arm for every value");
    if (missing == "_")
        error.note("a type pattern covers every value only when it names the value's type or a base of it");
    error.help(missing == "_" ? std::string("add a final '_' arm") : "add an arm for " + shown + ", or a '_' arm");
    wildcard_fix(error, stmt, produces_value);
    return error;
}

IrNode Lowering::general_match(const Statement& stmt, Context& context, bool produces_value, const IrType* expected,
                               bool call_argument, ValueUse use, std::optional<IrNode> lowered_subject,
                               std::vector<Names>* bindings, const ArmRenderer& render) {
    // A collection literal matched by tuple patterns is a tuple, as it is
    // where a tuple is expected.
    const auto& written = stmt.expressions.front();
    const bool tuple_literal = written.kind == ExprKind::Collection &&
        std::ranges::any_of(stmt.arms, [](const MatchArm& arm) {
            return arm.pattern && arm.pattern->kind == PatternSyntax::Kind::Tuple;
        });
    if (tuple_literal && !lowered_subject) note_bracket_literal(written);
    auto subject = lowered_subject ? std::move(*lowered_subject)
                 : tuple_literal ? tuple(written, context, nullptr) : value(written, context);
    const auto subject_type = subject.type;
    if (subject_type.kind == TypeKind::Void)
        throw Diagnostic(subject.span, "match requires a value").with_code("E0411")
            .label("the subject has type void");
    if (stmt.arms.empty())
        throw Diagnostic(stmt.span, "match requires at least one arm").with_code("E0411");
    auto owner = context.owner;
    if (symbol(owner).kind == SymbolKind::Global || symbol(owner).kind == SymbolKind::Field)
        owner = symbol(owner).owner;
    const auto temporary = add(SymbolKind::Local, "$match", subject.span, owner);
    symbol(temporary).type = subject_type;
    symbol(temporary).constant = true;
    const auto selected = add(SymbolKind::Local, "$arm", stmt.span, owner);
    symbol(selected).type = arm_index_type;

    auto result = node(produces_value ? IrOp::ScopedValue : IrOp::Block, stmt.span);
    auto save = node(IrOp::Initialize, subject.span);
    save.symbol = temporary;
    save.operands.push_back(std::move(subject));
    const auto saved_at = result.body.size();
    result.body.push_back(std::move(save));
    auto unset = node(IrOp::Initialize, stmt.span);
    unset.symbol = selected;
    unset.operands.push_back(arm_index(stmt.arms.size(), stmt.span));
    result.body.push_back(std::move(unset));

    // Phase one, with coverage: an arm that the earlier unguarded arms
    // cover is unreachable, and the unguarded arms must cover every value.
    // A match in a guard is checked with its own count of steps.
    struct CoverageScope {
        Lowering& lowering;
        std::size_t steps;
        const Statement* match;
        ~CoverageScope() {
            lowering.coverage_steps_ = steps;
            lowering.coverage_match_ = match;
        }
    } coverage_scope{*this, coverage_steps_, coverage_match_};
    coverage_steps_ = 0;
    coverage_match_ = &stmt;
    std::vector<IrNode> declarations;
    std::vector<IrNode> tests;
    std::vector<Names> arm_scopes;
    // The patterns of the unguarded arms, at addresses that stay, and each as
    // a row of one column.
    std::deque<CoverPattern> covering;
    std::deque<CoverRow> covering_rows;
    std::vector<const CoverRow*> covered;
    std::vector<std::size_t> covering_arms;
    const CoverTypes column{&subject_type, nullptr};
    bool last_unconditional = false;
    for (std::size_t index = 0; index < stmt.arms.size(); ++index) {
        const auto& arm = stmt.arms[index];
        context.scopes.emplace_back();
        std::vector<PatternStep> steps;
        const auto subject_value = load_local(temporary, subject_type, arm.pattern->span);
        std::optional<std::size_t> by;
        auto cover = lower_pattern(*arm.pattern, subject_value, steps, declarations, context, owner);
        if (optional_payload(subject_type)) {
            const auto none = library_variant(subject_type.symbol, "None", arm.pattern->span);
            const auto some = library_variant(subject_type.symbol, "Some", arm.pattern->span);
            using CoverKind = CoverPattern::Kind;
            const auto is_none = [&](const CoverPattern& item) {
                return item.kind == CoverKind::Constructor && item.constructor == none;
            };
            check_arm_presence(*arm.pattern, subject_type,
                               cover.kind == CoverKind::Wildcard || is_none(cover) ||
                                   (cover.kind == CoverKind::Or && std::ranges::any_of(cover.arguments, is_none)),
                               cover.kind == CoverKind::Constructor && cover.constructor == some, context);
        }
        std::vector<CoverPattern> witness;
        const CoverRow query{&cover, nullptr};
        const bool reachable = useful(covered, &query, &column, 1, witness);
        for (std::size_t i = 0; !reachable && i < covered.size() && !by; ++i)
            if (std::vector<CoverPattern> unused; !useful({covered[i]}, &query, &column, 1, unused)) by = i;
        if (!reachable) {
            auto error = Diagnostic(arm.pattern->span, "unreachable match arm").with_code("E0491")
                .label("no value reaches this arm");
            if (by) error.label(stmt.arms[covering_arms[*by]].pattern->span, "this earlier arm covers every value it matches");
            else if (!covering_arms.empty())
                error.label(stmt.arms[covering_arms.front()].pattern->span, "the arms from here on cover every value it matches");
            error.help("remove the arm, or move it before the arms that cover it");
            // A plain fallback that its fix removes is reported, and
            // lowering goes on without it, so that one `--fix` removes every
            // such arm of a file.
            if (render || !fallback_fix(error, arm)) throw error;
            report_retired_form(std::move(error));
            arm_scopes.push_back(std::move(context.scopes.back()));
            context.scopes.pop_back();
            continue;
        }
        last_unconditional = !arm.guard && std::ranges::none_of(steps, [](const PatternStep& step) {
            return step.test.has_value();
        });
        IrNode finish = store_local(selected, arm_index_type, arm_index(index, arm.span), arm.span);
        if (arm.guard) {
            auto guard = value(*arm.guard, context, &bool_type);
            auto branch = node(IrOp::Branch, arm.guard->span);
            branch.operands.push_back(std::move(guard));
            branch.body.push_back(std::move(finish));
            finish = std::move(branch);
        } else {
            const auto& kept = covering.emplace_back(std::move(cover));
            covered.push_back(&covering_rows.emplace_back(CoverRow{&kept, nullptr}));
            covering_arms.push_back(index);
        }
        std::vector<IrNode> region{std::move(finish)};
        for (auto step = steps.rbegin(); step != steps.rend(); ++step) {
            if (step->statement) {
                region.insert(region.begin(), std::move(*step->statement));
                continue;
            }
            auto branch = node(IrOp::Branch, step->test->span);
            branch.operands.push_back(std::move(*step->test));
            branch.body = std::move(region);
            region.clear();
            region.push_back(std::move(branch));
        }
        if (index == 0) {
            for (auto& item : region) tests.push_back(std::move(item));
        } else {
            auto pending = node(IrOp::Branch, arm.span);
            pending.operands.push_back(equals(load_local(selected, arm_index_type, arm.span),
                                              arm_index(stmt.arms.size(), arm.span), arm.span));
            pending.body = std::move(region);
            tests.push_back(std::move(pending));
        }
        arm_scopes.push_back(std::move(context.scopes.back()));
        context.scopes.pop_back();
    }
    const CoverRow anything{&CoverPattern::any(), nullptr};
    if (std::vector<CoverPattern> witness; useful(covered, &anything, &column, 1, witness))
        throw non_exhaustive_match(stmt, subject_type, witness.front(), produces_value, lexical_owner(context));
    for (auto& item : declarations) result.body.push_back(std::move(item));
    const auto tests_at = result.body.size();
    for (auto& item : tests) result.body.push_back(std::move(item));
    // A match whose last arm tests the value is exhaustive by its
    // patterns, not by a final arm that always matches: an artifact that
    // brings a value the patterns exclude traps here, by name, instead of
    // running the last arm with its bindings unset.
    if (!last_unconditional) {
        auto none = node(IrOp::Branch, stmt.span);
        none.operands.push_back(equals(load_local(selected, arm_index_type, stmt.span),
                                       arm_index(stmt.arms.size(), stmt.span), stmt.span));
        auto trap = node(IrOp::TrapMessage, stmt.span);
        auto message = node(IrOp::String, stmt.span, string_type);
        message.text = std::string(unmatched_trap_reason);
        trap.operands.push_back(std::move(message));
        none.body.push_back(std::move(trap));
        result.body.push_back(std::move(none));
    }
    const auto tests_end = result.body.size();

    // Phase two: the selected arm's result.
    if (bindings) *bindings = arm_scopes;
    std::optional<IrType> match_type;
    if (expected && use == ValueUse::Ordinary) match_type = *expected;
    std::vector<IrNode> regions;
    for (std::size_t index = 0; index < stmt.arms.size(); ++index) {
        const auto& arm = stmt.arms[index];
        auto region = node(produces_value ? IrOp::ScopedValue : IrOp::Block, arm.span);
        context.scopes.push_back(std::move(arm_scopes[index]));
        if (produces_value) {
            auto returned = value(*arm.value, context, match_type ? &*match_type : expected,
                                  call_argument && expected, match_type ? ValueUse::Ordinary : use);
            if (!match_type) match_type = returned.type;
            region.type = *match_type;
            region.body.push_back(std::move(returned));
        } else if (render) {
            render(index, region.body);
        } else {
            for (const auto& child : arm.body) append_statement(region.body, child, context);
        }
        context.scopes.pop_back();
        regions.push_back(std::move(region));
    }
    if (match_type) result.type = *match_type;
    auto remaining = std::move(regions.back());
    regions.pop_back();
    for (auto index = regions.size(); index-- > 0;) {
        const auto span = regions[index].span;
        auto branch = node(produces_value ? IrOp::SelectValue : IrOp::Branch, span, result.type);
        branch.operands.push_back(equals(load_local(selected, arm_index_type, span), arm_index(index, span), span));
        branch.body.push_back(std::move(regions[index]));
        branch.alternative.push_back(std::move(remaining));
        remaining = std::move(branch);
    }
    result.body.push_back(std::move(remaining));
    scope_any_subject(result.body, saved_at, tests_at, tests_end);
    return result;
}

// A narrowing `if` (docs/design/Expressions030.md, Narrowing). The steps are
// those general_match builds for a statement `match.is`, so that
// `if (x is y: T && rest) A else B` lowers as
// `match.is (x) { y: T if rest => A, _ => B }` and builds the same image:
// the subject in a constant `$match`, the arm index `$arm`, the deferred
// binding, the tests and the binding as nested branches, the guard storing
// arm 0, the `_` arm storing arm 1, and a branch on `$arm` between the two
// bodies. Conjuncts before a narrowing are tests that enclose its steps, a
// later narrowing saves its subject inside them, and the conjuncts after the
// last narrowing form the guard. `x is not y: T` swaps the bodies, so `y`
// is bound in the `else` branch. A scalar or string subject has no class
// test, as in `match.is`, and the `_` arm is kept without the coverage
// check that would reject it there. When `after` is given, the bindings'
// scope is moved to it instead of being dropped, for the binding of a
// negated narrowing after the `if`.
IrNode Lowering::narrowing_if(const Statement& stmt, Context& context, std::vector<IrNode>* hoisted, Names* after) {
    std::vector<const Expr*> conjuncts;
    const Expr* chain = &stmt.expressions.front();
    while (chain->kind == ExprKind::Binary && chain->text == "&&") {
        conjuncts.push_back(&chain->operands[1]);
        chain = &chain->operands[0];
    }
    conjuncts.push_back(chain);
    std::reverse(conjuncts.begin(), conjuncts.end());
    const auto narrowing = [](const Expr* conjunct) -> const Expr* {
        if (conjunct->kind == ExprKind::TypeTest && conjunct->narrowing) return conjunct;
        if (conjunct->kind == ExprKind::Unary && conjunct->is_not && conjunct->operands.front().narrowing)
            return &conjunct->operands.front();
        return nullptr;
    };
    std::size_t last = 0;
    for (std::size_t i = 0; i < conjuncts.size(); ++i)
        if (narrowing(conjuncts[i])) last = i;

    auto owner = context.owner;
    if (symbol(owner).kind == SymbolKind::Global || symbol(owner).kind == SymbolKind::Field)
        owner = symbol(owner).owner;
    constexpr std::size_t arms = 2;
    auto result = node(IrOp::Block, stmt.span);
    SymbolId selected = no_symbol;
    const auto select = [&] {
        if (selected != no_symbol) return;
        selected = add(SymbolKind::Local, "$arm", stmt.span, owner);
        symbol(selected).type = arm_index_type;
    };
    std::vector<IrNode> head;
    std::vector<IrNode> declarations;
    std::vector<PatternStep> steps;
    context.scopes.emplace_back();
    for (std::size_t i = 0; i <= last; ++i) {
        const auto* test = narrowing(conjuncts[i]);
        if (!test) {
            select();
            steps.push_back({value(*conjuncts[i], context, &bool_type), std::nullopt});
            continue;
        }
        auto subject = value(test->operands.front(), context);
        is_subject(subject);
        const auto subject_type = subject.type;
        const auto temporary = add(SymbolKind::Local, "$match", subject.span, owner);
        symbol(temporary).type = subject_type;
        symbol(temporary).constant = true;
        auto save = node(IrOp::Initialize, subject.span);
        save.symbol = temporary;
        save.operands.push_back(std::move(subject));
        if (i == 0) head.push_back(std::move(save));
        else steps.push_back({std::nullopt, std::move(save)});
        select();
        if (const auto& names = context.scopes.back(); names.contains(test->binding))
            throw duplicate_local(*test->narrowing, "duplicate local binding '" + test->binding + "'",
                                  names.find(test->binding)->second);
        PatternSyntax pattern{};
        pattern.kind = PatternSyntax::Kind::Binding;
        pattern.span = Span{test->narrowing->file, test->narrowing->line, test->narrowing->column,
                            test->narrowing->offset, test->span.offset + test->span.length - test->narrowing->offset};
        pattern.name = test->binding;
        pattern.name_span = *test->narrowing;
        pattern.type = test->type;
        is_pattern(pattern, load_local(temporary, subject_type, pattern.span), steps, declarations, context, owner);
    }
    // The guard: the conjuncts after the last narrowing, as `&&` joins them.
    std::optional<IrNode> guard;
    for (std::size_t i = last + 1; i < conjuncts.size(); ++i) {
        auto operand = value(*conjuncts[i], context, &bool_type);
        if (!guard) {
            guard = std::move(operand);
            continue;
        }
        auto span = guard->span;
        span.length = operand.span.offset + operand.span.length - span.offset;
        auto joined = node(IrOp::ShortCircuit, span, bool_type);
        joined.text = "&&";
        joined.operands.push_back(std::move(*guard));
        joined.body.push_back(std::move(operand));
        guard = std::move(joined);
    }
    const auto& condition = stmt.expressions.front();
    IrNode finish = store_local(selected, arm_index_type, arm_index(0, condition.span), condition.span);
    if (guard) {
        auto branch = node(IrOp::Branch, guard->span);
        branch.operands.push_back(std::move(*guard));
        branch.body.push_back(std::move(finish));
        finish = std::move(branch);
    }
    std::vector<IrNode> region{std::move(finish)};
    for (auto step = steps.rbegin(); step != steps.rend(); ++step) {
        if (step->statement) {
            region.insert(region.begin(), std::move(*step->statement));
            continue;
        }
        auto branch = node(IrOp::Branch, step->test->span);
        branch.operands.push_back(std::move(*step->test));
        branch.body = std::move(region);
        region.clear();
        region.push_back(std::move(branch));
    }
    const auto saved_at = result.body.size();
    for (auto& item : head) result.body.push_back(std::move(item));
    auto unset = node(IrOp::Initialize, stmt.span);
    unset.symbol = selected;
    unset.operands.push_back(arm_index(arms, stmt.span));
    result.body.push_back(std::move(unset));
    const auto declared_at = result.body.size();
    const bool head_saved = !head.empty();
    const auto region_size = region.size();
    const auto declared = declarations.size();
    for (auto& item : region) result.body.push_back(std::move(item));
    // The `_` arm.
    auto pending = node(IrOp::Branch, stmt.span);
    pending.operands.push_back(equals(load_local(selected, arm_index_type, stmt.span), arm_index(arms, stmt.span),
                                      stmt.span));
    pending.body.push_back(store_local(selected, arm_index_type, arm_index(1, stmt.span), stmt.span));
    result.body.push_back(std::move(pending));

    // The bodies: the bound branch in the bindings' scope, the other without.
    auto bindings = std::move(context.scopes.back());
    context.scopes.pop_back();
    const auto& bound = stmt.negated_narrowing ? stmt.alternative : stmt.body;
    const auto& unbound = stmt.negated_narrowing ? stmt.body : stmt.alternative;
    auto matched = node(IrOp::Block, stmt.span);
    context.scopes.push_back(std::move(bindings));
    context.scopes.emplace_back();
    for (const auto& child : bound) append_statement(matched.body, child, context);
    context.scopes.pop_back();
    bindings = std::move(context.scopes.back());
    context.scopes.pop_back();
    auto other = node(IrOp::Block, stmt.span);
    context.scopes.emplace_back();
    for (const auto& child : unbound) append_statement(other.body, child, context);
    context.scopes.pop_back();
    auto branch = node(IrOp::Branch, stmt.span);
    branch.operands.push_back(equals(load_local(selected, arm_index_type, stmt.span), arm_index(0, stmt.span),
                                     stmt.span));
    branch.body.push_back(std::move(matched));
    branch.alternative.push_back(std::move(other));
    result.body.push_back(std::move(branch));
    // The binding of a negated narrowing whose true branch cannot complete
    // is declared before the `if` and stays in scope after it; otherwise
    // the declarations open the block, as in general_match.
    const bool escapes = after && stmt.negated_narrowing &&
                         std::ranges::any_of(result.body.back().alternative.front().body, never_completes);
    if (escapes) {
        for (auto& item : declarations) hoisted->push_back(std::move(item));
        *after = std::move(bindings);
    } else {
        result.body.insert(result.body.begin() + static_cast<std::ptrdiff_t>(declared_at),
                           std::make_move_iterator(declarations.begin()), std::make_move_iterator(declarations.end()));
    }
    // A first narrowing's subject is saved ahead of the steps; the steps end
    // before the `_` arm's branch.
    if (head_saved) {
        const auto steps_at = escapes ? declared_at : declared_at + declared;
        scope_any_subject(result.body, saved_at, steps_at, steps_at + region_size);
    }
    return result;
}
