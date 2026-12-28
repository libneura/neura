// Formatting with a constant pattern (docs/IrOptimization.md,
// format-fields).
#include "passes.hpp"

#include <algorithm>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neura::optimization {
namespace {

const IrType void_type{TypeKind::Void, "void", no_symbol, {}};
const IrType string_type{TypeKind::String, "string", no_symbol, {}};
const IrType bool_type{TypeKind::Bool, "bool", no_symbol, {}};
const IrType int_type{TypeKind::Integer, "int32", no_symbol, {}};
const IrType float64_type{TypeKind::Float, "float64", no_symbol, {}};

// Wider fields keep the general formatter, which reports a width no memory
// holds as the language's formatter does.
constexpr int widest_field = 1000;
// The longest text of fill characters a field is given.
constexpr std::size_t longest_fill = 32;

struct Specification {
    char fill = ' ';
    char align = 0;
    char sign = 0;
    bool alternate = false;
    bool zero = false;
    int width = 0;
    int precision = -1;
    char presentation = 0;
};

// A piece of a pattern: literal text, or a field of one argument.
struct Piece {
    std::string text;
    std::optional<std::size_t> argument;
    Specification specification;
};

bool digit(char c) { return c >= '0' && c <= '9'; }
bool alignment(char c) { return c == '<' || c == '>' || c == '^'; }

// A decimal number up to `widest_field`, or nothing.
std::optional<int> number(std::string_view text, std::size_t& at) {
    if (at >= text.size() || !digit(text[at])) return std::nullopt;
    int result = 0;
    for (; at < text.size() && digit(text[at]); ++at) {
        result = result * 10 + (text[at] - '0');
        if (result > widest_field) return std::nullopt;
    }
    return result;
}

// The options of Std.Io.Internal.Formatting's Cursor.read_spec, or nothing
// for a specification that is invalid or that this pass leaves alone: a
// nested field, or a fill outside ASCII.
std::optional<Specification> specification(std::string_view text) {
    Specification result;
    std::size_t at = 0;
    const auto peek = [&](std::size_t ahead = 0) { return at + ahead < text.size() ? text[at + ahead] : '\0'; };
    if (std::ranges::any_of(text, [](char c) { return c == '{' || c == '}' || static_cast<unsigned char>(c) >= 128; }))
        return std::nullopt;
    if (alignment(peek(1))) {
        result.fill = peek();
        result.align = peek(1);
        at += 2;
    } else if (alignment(peek())) {
        result.align = peek();
        ++at;
    }
    if (peek() == '+' || peek() == '-' || peek() == ' ') result.sign = text[at++];
    if (peek() == '#') {
        result.alternate = true;
        ++at;
    }
    if (peek() == '0') {
        result.zero = true;
        ++at;
    }
    if (digit(peek())) {
        const auto width = number(text, at);
        if (!width) return std::nullopt;
        result.width = *width;
    }
    if (peek() == '.') {
        ++at;
        const auto precision = number(text, at);
        if (!precision) return std::nullopt;
        result.precision = *precision;
    }
    if (at < text.size()) {
        // 0 is no presentation here, and an invalid one in a pattern.
        if (text[at] == '\0') return std::nullopt;
        result.presentation = text[at++];
    }
    if (at != text.size()) return std::nullopt;
    return result;
}

// The pieces of a valid pattern whose fields all have constant options and
// name one of `count` arguments, or nothing.
std::optional<std::vector<Piece>> pieces(std::string_view pattern, std::size_t count) {
    std::vector<Piece> result;
    std::string text;
    std::size_t automatic = 0;
    bool explicit_indexes = false;
    for (std::size_t i = 0; i < pattern.size(); ++i) {
        const char c = pattern[i];
        if (c != '{' && c != '}') {
            text += c;
            continue;
        }
        if (i + 1 < pattern.size() && pattern[i + 1] == c) {
            text += c;
            ++i;
            continue;
        }
        if (c == '}') return std::nullopt;
        const auto close = pattern.find('}', i);
        if (close == std::string_view::npos) return std::nullopt;
        const auto field = pattern.substr(i + 1, close - i - 1);
        std::size_t at = 0;
        Piece piece;
        if (!field.empty() && digit(field[0])) {
            if (field[0] == '0' && field.size() > 1 && digit(field[1])) return std::nullopt;
            const auto index = number(field, at);
            if (!index || automatic != 0) return std::nullopt;
            explicit_indexes = true;
            piece.argument = static_cast<std::size_t>(*index);
        } else {
            if (explicit_indexes) return std::nullopt;
            piece.argument = automatic++;
        }
        if (*piece.argument >= count) return std::nullopt;
        if (at < field.size()) {
            if (field[at] != ':') return std::nullopt;
            const auto options = specification(field.substr(at + 1));
            if (!options) return std::nullopt;
            piece.specification = *options;
        }
        if (!text.empty()) result.push_back({std::exchange(text, {}), std::nullopt, {}});
        result.push_back(std::move(piece));
        i = close;
    }
    if (!text.empty()) result.push_back({std::move(text), std::nullopt, {}});
    return result;
}

// The library functions that write one field. They are found by name in
// the installed library's file, which the loader has compared with the
// library's own (E0706, E0707).
class Library {
public:
    explicit Library(const IrProgram& program) : program_(program) {
        for (SymbolId id = 0; id < program.symbols.size(); ++id) {
            const auto& symbol = program.symbols[id];
            if (symbol.kind != SymbolKind::Function || !symbol.has_body) continue;
            const auto owner = symbol.owner;
            if (owner >= program.symbols.size()) continue;
            const auto path = file(id);
            const bool in_module = program.symbols[owner].kind == SymbolKind::Module;
            if (path == "std/io/internal/formatting.nra" && in_module) {
                functions_.emplace(symbol.name, id);
            } else if (path == "std/io/console.nra" && in_module && symbol.name != "vformat" && symbol.name != "format") {
                console_.emplace(symbol.name, id);
            } else if ((path == "std/io/console.nra" && (symbol.name == "vformat" || symbol.name == "format")) ||
                       (path == "std/core/string.nra" &&
                        (symbol.name == "formatted" || symbol.name == "vformatted"))) {
                if (symbol.parameters.size() == 2 && symbol.type == string_type) formatters_.emplace(id, Output{});
            }
        }
        // Each of these formats its arguments, gives the text to a writer
        // and, unless its name starts with try_, checks what that returns.
        const auto check = console("check_written");
        for (const auto& [formatted, writer] : std::initializer_list<std::pair<std::string_view, std::string_view>>{
                 {"print", "try_write"}, {"println", "try_print_line"},
                 {"eprint", "try_write_error"}, {"eprintln", "try_error_line"}}) {
            const auto write = console(writer);
            if (write == no_symbol || check == no_symbol || program.symbols[write].parameters.size() != 1 ||
                program.symbols[check].parameters.size() != 1)
                continue;
            for (const auto id : {console(formatted), console("try_" + std::string(formatted))}) {
                if (id == no_symbol || program.symbols[id].parameters.size() != 2) continue;
                const bool checked = program.symbols[id].type.kind == TypeKind::Void;
                if (checked || program.symbols[id].type == program.symbols[write].type)
                    formatters_.emplace(id, Output{write, checked ? check : no_symbol});
            }
        }
    }

    bool formatter(SymbolId id) const { return formatters_.contains(id); }
    // Where a formatter's text goes: the function that writes it, and the one
    // that checks what that returns. Neither when the text is the result.
    struct Output {
        SymbolId writer = no_symbol;
        SymbolId check = no_symbol;
    };
    const Output& output(SymbolId id) const { return formatters_.at(id); }
    bool any() const { return !formatters_.empty(); }
    SymbolId function(std::string_view name) const {
        const auto found = functions_.find(name);
        return found == functions_.end() ? no_symbol : found->second;
    }
    // The name of the variant of Std.Core.Variadic's Argument that `node`
    // constructs, or an empty name.
    std::string_view argument(const IrNode& node) const {
        if (node.op != IrOp::EnumConstruct || node.symbol >= program_.symbols.size() || node.operands.size() != 1)
            return {};
        const auto& variant = program_.symbols[node.symbol];
        if (variant.kind != SymbolKind::Variant || variant.owner >= program_.symbols.size() ||
            program_.symbols[variant.owner].name != "Argument" || file(node.symbol) != "std/core/variadic.nra")
            return {};
        return variant.name;
    }

private:
    const IrProgram& program_;
    std::map<std::string, SymbolId, std::less<>> functions_;
    std::map<std::string, SymbolId, std::less<>> console_;
    std::map<SymbolId, Output> formatters_;

    SymbolId console(std::string_view name) const {
        const auto found = console_.find(name);
        return found == console_.end() ? no_symbol : found->second;
    }

    std::string_view file(SymbolId id) const {
        std::size_t depth = 0;
        for (auto scope = id; scope < program_.symbols.size() && depth < 64; scope = program_.symbols[scope].owner) {
            if (program_.symbols[scope].kind == SymbolKind::File) return program_.symbols[scope].library_path;
            ++depth;
        }
        return {};
    }
};

// Whether every value of one integer type is one of another.
bool holds(const IrType& type, const IrType& other) {
    const auto bits = [](std::string_view name) {
        const auto at = name.find_first_of("0123456789");
        int result = 0;
        for (auto i = at; i < name.size() && digit(name[i]); ++i) result = result * 10 + (name[i] - '0');
        return result;
    };
    const auto is_unsigned = [](std::string_view name) { return name.starts_with('u'); };
    if (type.kind != TypeKind::Integer || other.kind != TypeKind::Integer) return false;
    const auto wide = bits(type.name), narrow = bits(other.name);
    if (wide == 0 || narrow == 0) return false;
    if (is_unsigned(type.name) == is_unsigned(other.name)) return narrow <= wide;
    return is_unsigned(other.name) && narrow < wide;
}

IrNode make(IrOp op, const IrType& type, const Span& span) {
    return IrNode{op, type, span, no_symbol, {}, {}, {}, {}, {}};
}

IrNode text_constant(std::string text, const Span& span) {
    auto result = make(IrOp::String, string_type, span);
    result.text = std::move(text);
    return result;
}

IrNode integer_constant(int value, const Span& span) {
    auto result = make(IrOp::Integer, int_type, span);
    result.text = std::to_string(value);
    return result;
}

IrNode boolean_constant(bool value, const Span& span) {
    auto node = make(IrOp::Boolean, bool_type, span);
    node.text = value ? "true" : "false";
    return node;
}

class FieldFormatter {
public:
    explicit FieldFormatter(IrProgram& program) : program_(program), library_(program) {}

    std::size_t run();

private:
    // The texts of fill characters of one pattern, by character.
    using Fills = std::map<char, std::string>;
    struct Plan {
        std::vector<Piece> pieces;
        Fills fills;
    };

    IrProgram& program_;
    Library library_;
    // The plan of each pattern text, or nothing where a call that uses the
    // text keeps the general formatter.
    std::map<std::string, std::optional<Plan>> plans_;
    SymbolId owner_ = no_symbol;
    // The functions this pass adds.
    std::vector<IrBody> added_;
    std::size_t count_ = 0;

    // The pattern and the values of a call of a formatter with a constant
    // pattern and an argument array written at the call.
    bool candidate(const IrNode& node) const;
    void survey(const std::vector<IrNode>& nodes, std::map<std::string, std::size_t>& uses);
    std::optional<Plan> plan(const std::string& pattern, const IrNode& values) const;
    bool writes(const Specification& options, std::string_view kind) const;
    void rewrite(std::vector<IrNode>& nodes);
    IrNode replacement(IrNode& call, const Plan& plan);
    IrNode outlined(std::string name, const IrType& type, const Span& span, std::vector<IrNode> arguments,
                    const std::function<IrNode(std::vector<IrNode>&)>& build);
    IrNode field_of(const Plan& plan, const Piece& piece, const std::string& kind, IrNode value);
    std::size_t texts_made(const Plan& plan, const std::vector<std::string>& kinds, const Span& span) const;
    IrNode text_of(const Plan& plan, const std::vector<std::string>& kinds, const Span& span,
                   std::vector<IrNode>& arguments);
    SymbolId add_symbol(SymbolKind kind, std::string name, IrType type, Span span, SymbolId owner);
    SymbolId file_of(SymbolId id) const;

    IrNode call(std::string_view name, std::vector<IrNode> arguments, const Span& span) const;
    IrNode call(SymbolId function, std::vector<IrNode> arguments, const Span& span) const;
    IrNode field(const Specification& options, std::string_view kind, IrNode value, const Fills& fills) const;
};

bool FieldFormatter::candidate(const IrNode& node) const {
    if ((node.op != IrOp::Call && node.op != IrOp::VirtualCall) || !library_.formatter(node.symbol) ||
        node.operands.size() < 2 || node.poll)
        return false;
    const auto& pattern = node.operands[node.operands.size() - 2];
    const auto& values = node.operands.back();
    if (node.operands.size() == 3 && node.operands.front().op != IrOp::Reference) return false;
    // Without arguments the text would be a literal, and a global whose
    // initializer is a literal is set earlier, when the image loads.
    return node.operands.size() <= 3 && pattern.op == IrOp::String && values.op == IrOp::Collection &&
           (!values.operands.empty() || library_.output(node.symbol).writer != no_symbol) &&
           std::ranges::all_of(values.operands, [&](const IrNode& value) { return !library_.argument(value).empty(); });
}

// Whether `field` writes a value of this kind: the options are valid for it
// and are none of those left to the general formatter.
bool FieldFormatter::writes(const Specification& options, std::string_view kind) const {
    const auto presentation = options.presentation;
    if (kind == "Text" || kind == "Object" || kind == "Boolean") {
        return options.sign == 0 && !options.alternate && !options.zero &&
               (presentation == 0 || presentation == 's' || (presentation == '?' && kind != "Boolean"));
    }
    if (kind == "Signed" || kind == "Unsigned") {
        if (options.precision >= 0) return false;
        if (presentation == 0 || presentation == 'd') return true;
        // The octal prefix depends on the value.
        return presentation == 'x' || presentation == 'X' || presentation == 'b' || presentation == 'B' ||
               (presentation == 'o' && !options.alternate);
    }
    if (options.precision > 100) return false;
    if (presentation == 0 && options.precision < 0) return !options.alternate;
    return presentation == 0 || std::string_view("fFeEgG").find(presentation) != std::string_view::npos;
}

std::optional<FieldFormatter::Plan> FieldFormatter::plan(const std::string& pattern, const IrNode& values) const {
    auto parsed = pieces(pattern, values.operands.size());
    if (!parsed) return std::nullopt;
    Plan result{std::move(*parsed), {}};
    // The loader allocates the constants of an image, so the texts this
    // rewrite adds may not take more cells than the pattern it removes: a
    // text takes its bytes and one more. The general formatter, which the
    // image had for this call, has constants of one space, one zero, the
    // signs and the base prefixes, so those are no addition.
    std::size_t cells = pattern.size() + 1;
    std::set<std::string> literals;
    std::vector<std::pair<char, std::size_t>> wanted;
    const auto want = [&](char fill, int width) {
        const auto length = std::min(static_cast<std::size_t>(width), longest_fill);
        const auto found = std::ranges::find(wanted, fill, &std::pair<char, std::size_t>::first);
        if (found == wanted.end()) wanted.emplace_back(fill, length);
        else found->second = std::max(found->second, length);
    };
    for (const auto& piece : result.pieces) {
        if (!piece.argument) {
            literals.insert(piece.text);
            continue;
        }
        const auto& options = piece.specification;
        const auto kind = library_.argument(values.operands[*piece.argument]);
        if (!writes(options, kind)) return std::nullopt;
        if (options.width > 0) want(options.zero && options.align == 0 ? '0' : options.fill, options.width);
    }
    // Those always fit: there is at most one literal more than fields, and a
    // field takes two characters of the pattern, or six with a fill.
    for (const auto& literal : literals) cells -= literal.size() + 1;
    const auto provided = [](char fill) { return fill == ' ' || fill == '0'; };
    for (const auto& [fill, length] : wanted) {
        if (!provided(fill)) cells -= 2;
        result.fills.emplace(fill, std::string(1, fill));
    }
    // What is left buys longer fills, which take fewer steps to use.
    for (const auto& [fill, length] : wanted) {
        const std::size_t paid = provided(fill) ? 0 : 2;
        const auto affordable = cells + paid == 0 ? 0 : std::min(length, cells + paid - 1);
        if (affordable < 2) continue;
        cells -= affordable + 1 - paid;
        result.fills[fill] = std::string(affordable, fill);
    }
    return result;
}

// Counts the uses of every text constant and plans the patterns.
void FieldFormatter::survey(const std::vector<IrNode>& nodes, std::map<std::string, std::size_t>& uses) {
    for (const auto& node : nodes) {
        if (node.op == IrOp::String) ++uses[node.text];
        if (candidate(node)) {
            const auto& pattern = node.operands[node.operands.size() - 2].text;
            auto planned = plan(pattern, node.operands.back());
            const auto [entry, added] = plans_.try_emplace(pattern, planned);
            if (!added && !planned) entry->second.reset();
            // One use of the text is this call's own, which goes away.
            if (planned) --uses[pattern];
        }
        survey(node.operands, uses);
        survey(node.body, uses);
        survey(node.alternative, uses);
    }
}

IrNode FieldFormatter::call(std::string_view name, std::vector<IrNode> arguments, const Span& span) const {
    return call(library_.function(name), std::move(arguments), span);
}

IrNode FieldFormatter::call(SymbolId function, std::vector<IrNode> arguments, const Span& span) const {
    const auto module = program_.symbols[function].owner;
    auto receiver = make(IrOp::Reference, program_.symbols[module].type, span);
    receiver.symbol = module;
    auto result = make(IrOp::VirtualCall, program_.symbols[function].type, span);
    result.symbol = function;
    result.operands.push_back(std::move(receiver));
    for (auto& argument : arguments) result.operands.push_back(std::move(argument));
    return result;
}

IrNode FieldFormatter::field(const Specification& options, std::string_view kind, IrNode value,
                             const Fills& fills) const {
    const auto span = value.span;
    const auto text = [&](std::string constant) { return text_constant(std::move(constant), span); };
    const auto integer = [&](int constant) { return integer_constant(constant, span); };
    const auto apply = [&](std::string_view name, IrNode first, auto... rest) {
        std::vector<IrNode> arguments;
        arguments.push_back(std::move(first));
        (arguments.push_back(std::move(rest)), ...);
        return call(name, std::move(arguments), span);
    };
    const auto value_text = [&](IrNode operand) {
        auto result = make(IrOp::ValueText, string_type, span);
        result.text = format_field_text;
        result.operands.push_back(std::move(operand));
        return result;
    };
    const auto presentation = options.presentation;
    const bool upper = presentation == 'X' || presentation == 'F' || presentation == 'E' || presentation == 'G';
    const bool textual = kind == "Text" || kind == "Object" || kind == "Boolean";
    const bool floating = !textual && kind != "Signed" && kind != "Unsigned";
    int base_length = 0;
    IrNode body = std::move(value);
    if (textual) {
        if (kind == "Object") body = apply("object_text", std::move(body));
        else if (kind == "Boolean") body = value_text(std::move(body));
        if (options.precision >= 0) body = apply("text_clipped", std::move(body), integer(options.precision));
        if (presentation == '?') body = apply("quote", std::move(body));
    } else if ((presentation == 0 && options.precision < 0) || presentation == 'd') {
        // The text of an integer does not depend on the width of its type. A
        // conversion that can fail stays: the program wrote it.
        if (body.op == IrOp::Convert && body.operands.size() == 1 && holds(body.type, body.operands[0].type)) {
            auto narrow = std::move(body.operands[0]);
            body = std::move(narrow);
        }
        body = value_text(std::move(body));
    } else if (floating) {
        if (body.type != float64_type) {
            auto wide = make(IrOp::Convert, float64_type, span);
            wide.operands.push_back(std::move(body));
            body = std::move(wide);
        }
        const auto* name = presentation == 'f' || presentation == 'F'   ? "float_fixed"
                           : presentation == 'e' || presentation == 'E' ? "float_exponential"
                           : presentation == 0                          ? "float_digits"
                                                                        : "float_general";
        body = apply(name, std::move(body), integer(options.precision < 0 ? 6 : options.precision),
                     boolean_constant(options.alternate, span));
    } else {
        const bool hexadecimal = presentation == 'x' || presentation == 'X';
        const int radix = hexadecimal ? 16 : presentation == 'o' ? 8 : 2;
        std::string base;
        if (options.alternate) base = hexadecimal ? "0x" : "0b";
        base_length = static_cast<int>(base.size());
        body = apply(kind == "Signed" ? "radix_signed" : "radix_unsigned", std::move(body), integer(radix),
                     text(std::move(base)));
    }
    if (options.sign == '+' || options.sign == ' ')
        body = apply("number_signed", std::move(body), text(std::string(1, options.sign)));
    // Upper case after the prefix, which it changes as well: "0X".
    if (upper || (presentation == 'B' && options.alternate)) body = apply("text_upper", std::move(body));
    if (options.width == 0) return body;
    if (options.zero && options.align == 0) {
        auto zeros = text(fills.at('0'));
        if (floating) return apply("float_zeros", std::move(body), integer(options.width), std::move(zeros));
        return apply("number_zeros", std::move(body), integer(options.width), integer(base_length), std::move(zeros));
    }
    const char align = options.align != 0 ? options.align : textual ? '<' : '>';
    std::string name = textual ? "text_" : "number_";
    name += align == '<' ? "left" : align == '>' ? "right" : "center";
    return apply(name, std::move(body), integer(options.width), text(fills.at(options.fill)));
}

// The operations of `node` that make a text, at most.
std::size_t operations(const IrNode& node) {
    std::size_t result = node.op == IrOp::VirtualCall || node.op == IrOp::ValueText || node.op == IrOp::ConcatText;
    for (const auto& operand : node.operands) result += operations(operand);
    return result;
}

std::size_t FieldFormatter::texts_made(const Plan& plan, const std::vector<std::string>& kinds, const Span& span) const {
    std::size_t result = plan.pieces.size() > 1;
    for (const auto& piece : plan.pieces) {
        // The type of the argument makes no difference.
        if (piece.argument)
            result += operations(field(piece.specification, kinds[*piece.argument], make(IrOp::Load, float64_type, span),
                                       plan.fills));
    }
    return result;
}

IrNode FieldFormatter::replacement(IrNode& node, const Plan& plan) {
    const auto span = node.span;
    const auto output = library_.output(node.symbol);
    std::vector<std::string> kinds;
    std::vector<IrNode> payloads;
    for (auto& value : node.operands.back().operands) {
        kinds.emplace_back(library_.argument(value));
        auto payload = std::move(value.operands.front());
        payloads.push_back(std::move(payload));
    }
    // The general formatter's frames end with its call, and a frame keeps its
    // locals and the results of its calls until it returns. So fields are
    // written in place only where that makes no text but the result.
    // Otherwise the arguments are those of a function that writes them. With
    // more than one argument they always are, because the call evaluates all
    // of them before it formats the first.
    const auto fields = std::ranges::count_if(plan.pieces, [](const Piece& piece) { return piece.argument.has_value(); });
    const auto made = texts_made(plan, kinds, span);
    const bool alone = payloads.empty() || (fields == 1 && payloads.size() == 1);
    const auto text = [&](std::vector<IrNode> arguments) {
        const auto build = [&](std::vector<IrNode>& from) {
            return text_of(plan, kinds, span, from);
        };
        return alone && made <= 1 ? build(arguments) : outlined("$fields", string_type, span, std::move(arguments), build);
    };
    if (output.writer == no_symbol) return text(std::move(payloads));
    const auto written = [&](std::vector<IrNode>& arguments) {
        auto result = text(std::move(arguments));
        for (const auto function : {output.writer, output.check}) {
            if (function == no_symbol) continue;
            std::vector<IrNode> argument;
            argument.push_back(std::move(result));
            result = call(function, std::move(argument), span);
        }
        return result;
    };
    // The text itself does not outlive the call either, nor do its parts
    // live while it is written, for which the library copies it.
    if (alone && made == 0) return written(payloads);
    return outlined("$print", output.check == no_symbol ? program_.symbols[output.writer].type : void_type, span,
                    std::move(payloads), written);
}

// A call of an added function with these arguments, whose body `build` makes
// from loads of its parameters.
IrNode FieldFormatter::outlined(std::string name, const IrType& type, const Span& span, std::vector<IrNode> arguments,
                                const std::function<IrNode(std::vector<IrNode>&)>& build) {
    const auto function = add_symbol(SymbolKind::Function, std::move(name), type, span, file_of(owner_));
    std::vector<SymbolId> parameters;
    std::vector<IrNode> loads;
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        parameters.push_back(add_symbol(SymbolKind::Parameter, "$field" + std::to_string(i), arguments[i].type,
                                        arguments[i].span, function));
        loads.push_back(make(IrOp::Load, arguments[i].type, arguments[i].span));
        loads.back().symbol = parameters.back();
    }
    program_.symbols[function].parameters = std::move(parameters);
    program_.symbols[function].has_body = true;
    auto statement = make(type.kind == TypeKind::Void ? IrOp::Discard : IrOp::Return, void_type, span);
    statement.operands.push_back(build(loads));
    IrBody body{function, {}};
    body.instructions.push_back(std::move(statement));
    added_.push_back(std::move(body));
    auto result = make(IrOp::Call, type, span);
    result.symbol = function;
    result.operands = std::move(arguments);
    return result;
}

SymbolId FieldFormatter::add_symbol(SymbolKind kind, std::string name, IrType type, Span span, SymbolId owner) {
    IrSymbol symbol{};
    symbol.kind = kind;
    symbol.name = std::move(name);
    symbol.type = std::move(type);
    symbol.span = std::move(span);
    symbol.owner = owner;
    program_.symbols.push_back(std::move(symbol));
    return program_.symbols.size() - 1;
}

SymbolId FieldFormatter::file_of(SymbolId id) const {
    while (program_.symbols[id].kind != SymbolKind::File) id = program_.symbols[id].owner;
    return id;
}

// One field of several pieces. A text that is changed on its way into the
// field may be long, so its earlier forms end with a function of their own.
IrNode FieldFormatter::field_of(const Plan& plan, const Piece& piece, const std::string& kind, IrNode value) {
    const auto span = value.span;
    const auto build = [&](std::vector<IrNode>& from) {
        return field(piece.specification, kind, std::move(from.front()), plan.fills);
    };
    std::vector<IrNode> argument;
    argument.push_back(std::move(value));
    if (kind != "Text" && kind != "Object") return build(argument);
    auto shape = argument;
    if (operations(build(shape)) < 2) return build(argument);
    return outlined("$text", string_type, span, std::move(argument), build);
}

IrNode FieldFormatter::text_of(const Plan& plan, const std::vector<std::string>& kinds, const Span& span,
                               std::vector<IrNode>& arguments) {
    std::vector<IrNode> parts;
    for (const auto& piece : plan.pieces) {
        if (!piece.argument) {
            parts.push_back(text_constant(piece.text, span));
        } else if (const auto index = *piece.argument; plan.pieces.size() == 1) {
            parts.push_back(field(piece.specification, kinds[index], arguments[index], plan.fills));
        } else {
            parts.push_back(field_of(plan, piece, kinds[index], arguments[index]));
        }
    }
    if (parts.empty()) return text_constant({}, span);
    if (parts.size() == 1) return std::move(parts.front());
    auto text = make(IrOp::ConcatText, string_type, span);
    text.operands = std::move(parts);
    return text;
}

void FieldFormatter::rewrite(std::vector<IrNode>& nodes) {
    for (auto& node : nodes) {
        rewrite(node.operands);
        rewrite(node.body);
        rewrite(node.alternative);
        if (!candidate(node)) continue;
        const auto found = plans_.find(node.operands[node.operands.size() - 2].text);
        if (found == plans_.end() || !found->second) continue;
        auto result = replacement(node, *found->second);
        node = std::move(result);
        ++count_;
    }
}

std::size_t FieldFormatter::run() {
    // Every call of a program with tasks is a poll, and this rewrite removes
    // the general formatter's calls, so such programs keep their schedule.
    if (!library_.any() || uses_tasks(program_)) return 0;
    for (const auto* name :
         {"object_text", "text_clipped", "text_upper", "quote", "float_fixed", "float_exponential", "float_general",
          "float_digits", "float_zeros", "radix_signed", "radix_unsigned", "number_signed", "number_zeros",
          "number_left", "number_right", "number_center", "text_left", "text_right", "text_center"}) {
        if (library_.function(name) == no_symbol) return 0;
    }
    std::map<std::string, std::size_t> uses;
    for (const auto& body : program_.bodies) survey(body.instructions, uses);
    // A pattern that something else still uses would stay in the image
    // beside the texts that replace it.
    for (auto& [pattern, plan] : plans_) {
        // A pattern without fields is its own text.
        const bool itself = plan && (pattern.empty() || (plan->pieces.size() == 1 && !plan->pieces[0].argument &&
                                                         plan->pieces[0].text == pattern));
        if (uses[pattern] != 0 && !itself) plan.reset();
    }
    for (auto& body : program_.bodies) {
        owner_ = body.owner;
        rewrite(body.instructions);
    }
    for (auto& body : added_) program_.bodies.push_back(std::move(body));
    return count_;
}

} // namespace

std::size_t format_fields(IrProgram& program) { return FieldFormatter(program).run(); }

} // namespace neura::optimization
