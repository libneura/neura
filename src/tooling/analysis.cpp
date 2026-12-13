#include "analysis.hpp"

#include "cli/source_loader.hpp"
#include "lexer/modifier_words.hpp"
#include "cli/module_path.hpp"
#include "neura-ir/attributes.hpp"
#include "neura-ir/conversion.hpp"
#include "neura-ir/float.hpp"
#include "neura-ir/nominal.hpp"
#include "neura-ir/tags.hpp"
#include "neura-ir/value_record.hpp"
#include "parser/html_template.hpp"
#include "util/line_endings.hpp"
#include "util/work_counts.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cctype>
#include <fstream>
#include <deque>
#include <functional>
#include <iterator>
#include <limits>
#include <sstream>
#include <tuple>

namespace neura::tooling {
namespace fs = std::filesystem;
namespace {
constexpr std::size_t none = static_cast<std::size_t>(-1);
// The words that may stand before a declaration's `let`, `const` or `last`
// (lexer/modifier_words.hpp).
using neura::modifier_word;

// Whether `words` ends with `override`, perhaps among other modifiers, and then
// `let` or `const`: the place of an overriding member's name.
template<class Words> bool after_override_modifier(const Words &words) {
    if (words.empty() || (words.back() != "let" && words.back() != "const")) return false;
    for (std::size_t i = words.size() - 1; i-- > 0;) {
        if (words[i] == "override") return true;
        if (!modifier_word(words[i])) return false;
    }
    return false;
}

template<class Words> bool after_module_export(const Words &words) {
    return words.size() >= 2 && words[words.size() - 2] == "export" &&
           (words.back() == "let" || words.back() == "const" || words.back() == "comptime");
}

bool contains(const Span &span, std::size_t offset) {
    return offset >= span.offset && offset <= span.offset + span.length;
}
Span initializer_scope(const Statement &statement, const Span &enclosing) {
    if (statement.kind != Statement::Kind::If || statement.initializer.empty())
        return enclosing;
    // The names are visible from the condition through the end of the
    // else chain. The initializer still reads the enclosing bindings.
    const auto &init = statement.initializer.front().span;
    const auto start = init.offset + init.length;
    auto scope = statement.span;
    scope.length -= start - scope.offset;
    scope.offset = start;
    return scope;
}
Span initialized_branch_scope(const Statement &statement, const std::vector<Statement> &branch,
                              const std::vector<Token> &tokens, const Span &enclosing) {
    if (statement.kind != Statement::Kind::If || statement.initializer.empty() || branch.empty())
        return enclosing;
    auto scope = branch.front().span;
    auto end = branch.back().span.offset + branch.back().span.length;
    const auto after = std::lower_bound(tokens.begin(), tokens.end(), end,
        [](const Token &token, std::size_t offset) { return token.span.offset < offset; });
    if (after != tokens.end() && after->text == "}")
        end = std::min(after->span.offset, statement.span.offset + statement.span.length);
    scope.length = end - scope.offset;
    return scope;
}
unsigned modifier(std::string_view name) {
    const auto found = std::find(semantic_modifiers.begin(), semantic_modifiers.end(), name);
    return found == semantic_modifiers.end() ? 0u : 1u << static_cast<unsigned>(found - semantic_modifiers.begin());
}
std::string read_text(const fs::path &path) {
    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw std::runtime_error("cannot read " + path.string());
    return {std::istreambuf_iterator<char>{input}, {}};
}
// The first line ending of `text`: "\r\n", "\r" or "\n", and "\n" when it
// has none.
std::string first_line_ending(std::string_view text) {
    const auto first = text.find_first_of("\r\n");
    return first == std::string_view::npos || text[first] == '\n' ? "\n"
           : first + 1 < text.size() && text[first + 1] == '\n'   ? "\r\n"
                                                                  : "\r";
}
// The first line ending of the file at `path`, read up to its first LF, and
// "\n" when it cannot be read. The compiler's text of a file has its CR LF
// as LF (W08), so a document built from that text takes from here the line
// ending of the edits it sends.
std::string file_line_ending(const fs::path &path) {
    std::ifstream input(path, std::ios::binary);
    std::string line;
    if (!input || !std::getline(input, line, '\n'))
        return "\n";
    if (!input.eof())
        line += '\n';
    return first_line_ending(line);
}
std::string type_text(const IrType &type) {
    if (type.kind == TypeKind::Array || type.kind == TypeKind::List)
        return type.kind == TypeKind::Array
                   ? (type.arguments.empty() ? "?" : type_text(type.arguments.front())) + "[]"
                   : "List<" + (type.arguments.empty() ? "?" : type_text(type.arguments.front())) + ">";
    // A tuple as it is written (Types.md, Tuples): `(A, B)`, or `(A,)`.
    if (type.kind == TypeKind::Tuple && !type.arguments.empty()) {
        std::string text = "(";
        for (std::size_t i = 0; i < type.arguments.size(); ++i)
            text += (i ? ", " : "") + type_text(type.arguments[i]);
        return text + (type.arguments.size() == 1 ? ",)" : ")");
    }
    // An anonymous record as it is written: `record (x: A, y: B)`.
    if (type.kind == TypeKind::Record && anonymous_record_name(type.name)) {
        std::vector<std::string> arguments;
        for (const auto &argument : type.arguments)
            arguments.push_back(type_text(argument));
        return anonymous_record_text(type.name, arguments);
    }
    std::string name = type.name;
    if (name.empty())
        switch (type.kind) {
        case TypeKind::Void:
            name = "void";
            break;
        case TypeKind::Bool:
            name = "bool";
            break;
        case TypeKind::String:
            name = "string";
            break;
        case TypeKind::Callable:
            name = "func";
            break;
        case TypeKind::Tuple:
            name = "tuple";
            break;
        case TypeKind::Any:
            name = "any";
            break;
        default:
            name = "?";
        }
    if (!type.arguments.empty()) {
        name += '<';
        for (std::size_t i = 0; i < type.arguments.size(); ++i) {
            if (i)
                name += ", ";
            name += type_text(type.arguments[i]);
        }
        name += '>';
    }
    return name;
}
std::string syntax_type(const TypeSyntax &type) {
    std::string name = type.reference ? "&" : "";
    if (type.record_fields) {
        // An anonymous record as it is written (Types.md, Anonymous records).
        name += "record (";
        for (std::size_t i = 0; i < type.record_fields->size() && i < type.arguments.size(); ++i)
            name += (i ? ", " : "") + (*type.record_fields)[i].name + ": " + syntax_type(type.arguments[i]);
        name += ')';
        for (auto suffix : type.suffixes)
            name += suffix_text(suffix);
        return name;
    }
    if (type.name == "[tuple]") {
        // A tuple as it is written (Types.md, Tuples): `(A, B)`, or `(A,)`.
        name += '(';
        for (std::size_t i = 0; i < type.arguments.size(); ++i)
            name += (i ? ", " : "") + syntax_type(type.arguments[i]);
        name += type.arguments.size() == 1 ? ",)" : ")";
        return with_suffixes(type, std::move(name));
    }
    name += type.name;
    if (!type.arguments.empty()) {
        name += '<';
        for (std::size_t i = 0; i < type.arguments.size(); ++i) {
            if (i)
                name += ", ";
            name += syntax_type(type.arguments[i]);
        }
        name += '>';
    }
    return with_suffixes(type, std::move(name));
}
// The documentation index keeps the original Doxygen text. Editor prose is
// Markdown, so render its commands rather than displaying their source syntax.
std::string documentation_markdown(std::string_view text) {
    std::string result;
    bool code = false, fence = false;
    while (!text.empty()) {
        const auto newline = text.find('\n');
        auto line = text.substr(0, newline);
        text = newline == std::string_view::npos ? std::string_view{} : text.substr(newline + 1);
        const auto first = line.find_first_not_of(" \t");
        auto trimmed = first == std::string_view::npos ? std::string_view{} : line.substr(first);
        if (trimmed.starts_with("```"))
            fence = !fence;
        if (!fence && !trimmed.empty() && (trimmed.front() == '@' || trimmed.front() == '\\')) {
            const auto end = trimmed.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ", 1);
            const auto command = trimmed.substr(1, end == std::string_view::npos ? end : end - 1);
            auto body = end == std::string_view::npos ? std::string_view{} : trimmed.substr(end);
            const auto content = body.find_first_not_of(" \t");
            body = content == std::string_view::npos ? std::string_view{} : body.substr(content);
            if (command == "endcode" || command == "endverbatim") {
                line = "```";
                code = false;
            } else if (!code && (command == "code" || command == "verbatim")) {
                line = "```";
                code = true;
            } else if (!code && (command == "brief" || command == "details"))
                line = body;
            else if (!code) {
                std::string rendered;
                if (command == "param" || command == "tparam" || command == "retval") {
                    if (command == "param" && body.starts_with('[')) {
                        const auto close = body.find(']');
                        if (close != std::string_view::npos) {
                            body.remove_prefix(close + 1);
                            const auto at = body.find_first_not_of(" \t");
                            body = at == std::string_view::npos ? std::string_view{} : body.substr(at);
                        }
                    }
                    const auto space = body.find_first_of(" \t");
                    rendered = "\n**" + std::string(command == "tparam" ? "Type parameter" : command == "retval" ? "Return value" : "Parameter") +
                               " `" + std::string(body.substr(0, space)) + "`**";
                    if (space != std::string_view::npos)
                        rendered += " — " + std::string(body.substr(space + 1));
                } else {
                    std::string title = command == "return" || command == "returns" ? "Returns" : std::string(command);
                    if (!title.empty()) title.front() = static_cast<char>(std::toupper(static_cast<unsigned char>(title.front())));
                    rendered = "\n**" + title + "** " + std::string(body);
                }
                result += rendered;
                result += '\n';
                continue;
            }
        }
        result += line;
        result += '\n';
    }
    while (!result.empty() && result.back() == '\n') result.pop_back();
    if (code) result += "\n```";
    return result;
}
std::string signature(const Declaration &d, std::string_view source = {}) {
    if (d.kind == Declaration::Kind::Law && d.law) {
        const auto& close = d.law->close;
        const auto end = close.offset + close.length;
        if (d.span.offset < end && end <= source.size())
            return std::string(source.substr(d.span.offset, end - d.span.offset)) + ";";
        return "law " + d.name;
    }
    std::string text = d.exported ? "export " : "";
    if (d.static_member)
        text += "static ";
    if (d.kind == Declaration::Kind::Function) {
        if (d.mut_word)
            text += "mut ";
        text += d.name + "(";
        for (std::size_t i = 0; i < d.parameters.size(); ++i) {
            if (i)
                text += ", ";
            text += d.parameters[i].name + ": " + syntax_type(d.parameters[i].type);
            if (d.parameters[i].variadic)
                text += "...";
        }
        text += ")";
        if (d.type)
            text += " -> " + syntax_type(*d.type);
        else
            text += " -> void";
    } else if (d.record) {
        // A record by its components (docs/design/Records030.md, Language server).
        text += "record " + d.name + " (";
        bool first = true;
        for (const auto &member : d.members) {
            if (member.kind != Declaration::Kind::Binding || member.static_member)
                continue;
            text += (first ? "" : ", ") + member.name + ": " + (member.type ? syntax_type(*member.type) : "");
            first = false;
        }
        text += ")";
    } else {
        switch (d.kind) {
        case Declaration::Kind::Class:
            text += "class ";
            break;
        case Declaration::Kind::Module:
            text += "module ";
            break;
        case Declaration::Kind::Interface:
            text += "interface ";
            break;
        case Declaration::Kind::Enum:
            text += "enum ";
            break;
        default:
            text += d.last ? "last " : d.constant ? "const " : "let ";
        }
        text += d.name;
        if (d.type)
            text += ": " + syntax_type(*d.type);
        // A factory or stylesheet (Html030.md): its kind and parameters, never its body.
        if (!d.type && d.initializer && d.initializer->html_factory) {
            const auto &factory = *d.initializer->html_factory;
            text += factory.retained ? " = new html(" : " = html(";
            for (std::size_t i = 0; i < factory.parameters.size(); ++i) {
                if (i)
                    text += ", ";
                text += factory.parameters[i].name + ": " + syntax_type(factory.parameters[i].type);
            }
            text += ") -> ui.View";
            if (const auto *path = std::get_if<Token>(&factory.source))
                text += " from " + path->text;
        } else if (!d.type && d.initializer && d.initializer->stylesheet) {
            const auto &sheet = *d.initializer->stylesheet;
            if (sheet.module) text = ".Scoped " + text;
            text += " = css";
            if (sheet.source.kind != TokenKind::CssIsland)
                text += " from " + sheet.source.text;
        }
    }
    if (!d.accessors.empty()) {
        text += " { ";
        for (const auto &a : d.accessors)
            text += a.setter ? "set; " : "get; ";
        text += '}';
    }
    return text;
}
Span named_span(const EditorDocument &doc, const Span &span, std::string_view name, bool last = false) {
    Span result = span;
    result.length = name.size();
    const auto first = std::lower_bound(doc.tokens.begin(), doc.tokens.end(), span.offset,
                                        [](const Token &token, std::size_t offset) { return token.span.offset < offset; });
    for (auto it = first; it != doc.tokens.end(); ++it) {
        const auto &token = *it;
        if (token.span.offset > span.offset + span.length)
            break;
        if (token.text == name) {
            result = token.span;
            if (!last)
                break;
        }
    }
    return result;
}
int symbol_kind(SymbolKind kind) {
    switch (kind) {
    case SymbolKind::Module:
        return 2;
    case SymbolKind::Class:
        return 5;
    case SymbolKind::Interface:
        return 11;
    case SymbolKind::Enum:
        return 10;
    case SymbolKind::Variant:
        return 22;
    case SymbolKind::Field:
        return 8;
    case SymbolKind::Function:
        return 12;
    case SymbolKind::TypeParameter:
        return 26;
    case SymbolKind::Law:
        return 14; // LSP Constant
    case SymbolKind::Alias:
        return 5;
    default:
        return 13;
    }
}
int symbol_token(SymbolKind kind) {
    switch (kind) {
    case SymbolKind::Module:
        return 27;
    case SymbolKind::Class:
        return 2;
    case SymbolKind::Interface:
        return 4;
    case SymbolKind::Enum:
        return 3;
    case SymbolKind::Variant:
        return 9;
    case SymbolKind::Field:
        return 8;
    case SymbolKind::Function:
        return 11;
    case SymbolKind::Parameter:
        return 6;
    case SymbolKind::TypeParameter:
        return 5;
    case SymbolKind::Alias:
        return 1;
    default:
        return 7;
    }
}
// The tokens of a document with the tokens of the holes of its interpolated
// strings (docs/design/Calls030.md), in source order. A hole's expression is
// ordinary code: navigation, rename and highlighting reach into it.
void append_hole_tokens(const std::vector<InterpolationPart> &parts, std::vector<Token> &out) {
    for (const auto &part : parts) {
        if (part.kind != InterpolationPart::Kind::Hole)
            continue;
        for (const auto &token : part.tokens) {
            if (token.kind == TokenKind::End)
                continue;
            out.push_back(token);
            if (token.parts)
                append_hole_tokens(*token.parts, out);
        }
        append_hole_tokens(part.specification, out);
    }
}

std::vector<Token> with_hole_tokens(const std::vector<Token> &tokens) {
    std::vector<Token> result;
    for (const auto &token : tokens) {
        result.push_back(token);
        if (token.parts)
            append_hole_tokens(*token.parts, result);
    }
    std::stable_sort(result.begin(), result.end(),
                     [](const Token &a, const Token &b) { return a.span.offset < b.span.offset; });
    return result;
}

// The text of a parameter's default as a caller sees it, from its attribute.
std::string default_text(const IrProgram &program, const IrSymbol &parameter) {
    if (const auto *variant = find_attribute(parameter, AttributeId::ParameterDefaultVariant)) {
        const auto &item = program.symbols[variant->value.symbol];
        return (item.owner != no_symbol ? program.symbols[item.owner].name + "." : std::string{}) + item.name;
    }
    const auto *recorded = find_attribute(parameter, AttributeId::ParameterDefault);
    if (!recorded || recorded->value.items.size() != 2)
        return {};
    const auto &literal = recorded->value.items[1];
    switch (recorded->value.items[0].integer) {
    case 0:
        return literal.integer ? "true" : "false";
    case 1:
        return std::to_string(attribute_signed_value(literal));
    case 2:
        return std::to_string(literal.integer);
    case 3: {
        // The literal is the value's encoding at the parameter's width, or
        // at its payload's when the parameter is optional.
        auto format = float_format(parameter.type);
        if (!format && parameter.type.kind == TypeKind::Enum && parameter.type.arguments.size() == 1)
            format = float_format(parameter.type.arguments.front());
        if (!format)
            return {};
        const auto bits = literal.integer;
        const auto fraction = bits & ((std::uint64_t{1} << format->fraction_bits) - 1);
        const auto exponent = (bits >> format->fraction_bits) & ((std::uint64_t{1} << format->exponent_bits) - 1);
        const auto bias = static_cast<int>(format->bias());
        const auto width = static_cast<int>(format->fraction_bits);
        double value = exponent == 0
            ? std::ldexp(static_cast<double>(fraction), 1 - bias - width)
            : std::ldexp(static_cast<double>(fraction | (std::uint64_t{1} << format->fraction_bits)),
                         static_cast<int>(exponent) - bias - width);
        if ((bits >> (format->width() - 1)) & 1)
            value = -value;
        std::array<char, 64> buffer{};
        const auto [end, error] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
        std::string text(buffer.data(), error == std::errc{} ? end : buffer.data());
        if (text.find_first_of(".e") == std::string::npos)
            text += ".0";
        return text;
    }
    case 4: {
        std::string text = "\"";
        for (const char c : literal.text) {
            if (c == '\n') text += "\\n";
            else if (c == '\t') text += "\\t";
            else if (c == '\r') text += "\\r";
            else if (c == '"' || c == '\\') { text += '\\'; text += c; }
            else text += c;
        }
        return text + "\"";
    }
    default:
        return "nil";
    }
}

} // namespace

std::string path_uri(std::string_view path) {
    constexpr char digits[] = "0123456789ABCDEF";
    std::string uri = "file://";
#ifdef _WIN32
    // The generic form: C:/a is file:///C:/a, and the UNC path //server/a is
    // file://server/a, whose authority is the server.
    std::string generic(path);
    std::replace(generic.begin(), generic.end(), '\\', '/');
    path = generic;
    if (path.starts_with("//"))
        path.remove_prefix(2);
    else if (path.empty() || path.front() != '/')
        uri += '/';
#else
    if (path.empty() || path.front() != '/')
        uri += '/';
#endif
    for (unsigned char c : path) {
        if (std::isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~' || c == ':')
            uri += static_cast<char>(c);
        else {
            uri += '%';
            uri += digits[c >> 4];
            uri += digits[c & 15];
        }
    }
    return uri;
}
std::string uri_path(std::string_view uri) {
    if (!uri.starts_with("file://"))
        return {};
    uri.remove_prefix(7);
#ifdef _WIN32
    bool share = false;
#endif
    if (!uri.empty() && uri.front() != '/') {
        if (uri.starts_with("localhost/"))
            uri.remove_prefix(9);
#ifdef _WIN32
        // Another host is the server of a UNC path: file://server/a is
        // //server/a.
        else
            share = true;
#else
        else
            return {};
#endif
    }
    std::string path;
    const auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return c - 'a' + 10;
        if (c >= 'A' && c <= 'F')
            return c - 'A' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < uri.size(); ++i) {
        if (uri[i] == '%' && i + 2 < uri.size()) {
            int a = hex(uri[i + 1]), b = hex(uri[i + 2]);
            if (a < 0 || b < 0)
                return {};
            char c = static_cast<char>(a * 16 + b);
            if (!c)
                return {};
            path += c;
            i += 2;
        } else
            path += uri[i];
    }
#ifdef _WIN32
    if (share)
        path.insert(0, "//");
    else if (path.size() > 2 && path[0] == '/' && path[2] == ':')
        path.erase(0, 1);
    // Documents are keyed with one drive-letter case, the uppercase that a
    // canonical path and so the compiler's file names have; editors send
    // file:///c%3A/a for C:/a.
    auto key = fs::weakly_canonical(fs::absolute(path)).generic_string();
    if (key.size() >= 2 && key[1] == ':' && key[0] >= 'a' && key[0] <= 'z')
        key[0] = static_cast<char>(key[0] - 'a' + 'A');
    return key;
#else
    return fs::weakly_canonical(fs::absolute(path)).generic_string();
#endif
}
Json source_position(std::string_view source, std::size_t offset) {
    offset = std::min(offset, source.size());
    std::size_t line = 0, column = 0;
    for (std::size_t i = 0; i < offset;) {
        const unsigned char c = static_cast<unsigned char>(source[i]);
        if (c == '\r' || c == '\n') {
            if (c == '\r' && i + 1 < offset && source[i + 1] == '\n')
                ++i;
            ++line;
            column = 0;
            ++i;
            continue;
        }
        std::size_t bytes = (c & 0x80) == 0      ? 1
                            : (c & 0xe0) == 0xc0 ? 2
                            : (c & 0xf0) == 0xe0 ? 3
                            : (c & 0xf8) == 0xf0 ? 4
                                                 : 1;
        column += bytes == 4 ? 2 : 1;
        i += std::min(bytes, offset - i);
    }
    return Json{{"line", line}, {"character", column}};
}
std::size_t source_offset(std::string_view source, const Json &position) {
    const auto wanted_line = std::max<std::int64_t>(0, position["line"].integer()),
               wanted_column = std::max<std::int64_t>(0, position["character"].integer());
    std::int64_t line = 0, column = 0;
    std::size_t i = 0;
    for (; i < source.size();) {
        unsigned char c = static_cast<unsigned char>(source[i]);
        if (line == wanted_line && column >= wanted_column)
            return i;
        if (c == '\r' || c == '\n') {
            if (line == wanted_line)
                return i;
            if (c == '\r' && i + 1 < source.size() && source[i + 1] == '\n')
                ++i;
            ++line;
            column = 0;
            ++i;
            continue;
        }
        std::size_t bytes = (c & 0x80) == 0      ? 1
                            : (c & 0xe0) == 0xc0 ? 2
                            : (c & 0xf0) == 0xe0 ? 3
                            : (c & 0xf8) == 0xf0 ? 4
                                                 : 1;
        column += bytes == 4 ? 2 : 1;
        i += std::min(bytes, source.size() - i);
    }
    return i;
}
Json source_range(std::string_view source, const Span &span) {
    return Json{{"start", source_position(source, span.offset)},
                {"end", source_position(source, span.offset + span.length)}};
}

Json EditorDocument::position(std::size_t offset) const {
    offset = std::min(offset, source.size());
    if (line_starts.empty())
        return source_position(source, offset);
    const auto after = std::upper_bound(line_starts.begin(), line_starts.end(), offset);
    const auto line = static_cast<std::size_t>(after - line_starts.begin() - 1);
    const auto start = line_starts[line];
    auto result = source_position(std::string_view(source).substr(start, offset - start), offset - start);
    result["line"] = line + static_cast<std::size_t>(result["line"].integer());
    return result;
}
Json EditorDocument::range(const Span &span) const {
    return Json{{"start", position(span.offset)}, {"end", position(span.offset + span.length)}};
}
void EditorDocument::set_text(std::string text, bool keep_editor_source) {
    newline = first_line_ending(text);
    source = util::normalize_crlf(text);
    if (keep_editor_source && source.size() != text.size())
        editor_source = std::move(text);
    else
        editor_source.clear();
}
std::string EditorDocument::editor_text(std::string_view text) const {
    if (newline != "\r\n")
        return std::string(text);
    std::string result;
    result.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\n' && (i == 0 || text[i - 1] != '\r'))
            result += '\r';
        result += text[i];
    }
    return result;
}

void AnalysisSession::parse_document(EditorDocument &document) {
    work::add(work::Count::DocumentsParsed);
    document.line_starts.assign(1, 0);
    for (std::size_t i = 0; i < document.source.size(); ++i) {
        if (document.source[i] == '\r') {
            if (i + 1 < document.source.size() && document.source[i + 1] == '\n')
                ++i;
            document.line_starts.push_back(i + 1);
        } else if (document.source[i] == '\n')
            document.line_starts.push_back(i + 1);
    }
    document.syntax_diagnostics.clear();
    document.tokens = lex_recovering(document.source, document.path, document.syntax_diagnostics);
    document.tag_sigils.clear();
    document.syntax = parse_recovering(document.tokens, document.syntax_diagnostics, &document.tag_sigils);
    std::sort(document.tag_sigils.begin(), document.tag_sigils.end());
}
EditorDocument &AnalysisSession::open(std::string uri, std::string source, std::int64_t version) {
    const auto path = uri_path(uri);
    if (path.empty())
        throw std::runtime_error("Neura language services require a file URI");
    auto &document = documents[path];
    document.uri = std::move(uri);
    document.path = path;
    document.set_text(std::move(source), true);
    document.version = version;
    document.open = true;
    parse_document(document);
    invalidate();
    return document;
}
EditorDocument *AnalysisSession::document(std::string_view uri) {
    const auto path = uri_path(uri);
    if (path.empty())
        return nullptr;
    auto found = documents.find(path);
    if (found != documents.end())
        return &found->second;
    if (!fs::is_regular_file(path))
        return nullptr;
    EditorDocument doc;
    doc.uri = path_uri(path);
    doc.path = path;
    doc.set_text(read_text(path), false);
    parse_document(doc);
    return &documents.emplace(path, std::move(doc)).first->second;
}
void AnalysisSession::close(std::string_view uri) {
    const auto path = uri_path(uri);
    documents.erase(path);
    invalidate();
}
void AnalysisSession::change(const Json &params) {
    auto *doc = document(params["textDocument"]["uri"].string());
    if (!doc)
        return;
    const auto version = params["textDocument"]["version"].integer(doc->version + 1);
    if (version <= doc->version)
        return;
    // The changes apply to the editor's text, in its coordinates, and the
    // result is normalized again.
    auto text = doc->editor_source.empty() ? doc->source : doc->editor_source;
    for (const auto &change : params["contentChanges"].items()) {
        if (change["range"].is_object()) {
            auto begin = source_offset(text, change["range"]["start"]),
                 end = source_offset(text, change["range"]["end"]);
            if (end < begin)
                throw std::runtime_error("invalid change range");
            text.replace(begin, end - begin, change["text"].string());
        } else
            text = change["text"].string();
    }
    doc->set_text(std::move(text), true);
    doc->version = version;
    parse_document(*doc);
    invalidate();
}
void AnalysisSession::index_workspace() {
    if (workspace_indexed_)
        return;
    workspace_indexed_ = true;
    workspace_truncated = false;
    std::error_code error;
    std::size_t count = 0;
    const auto options = fs::directory_options::skip_permission_denied;
    // The library, when it lies inside the workspace, as the repository's
    // own `stdlib` does, is not workspace source: analysis reads the files
    // of it that a program imports, as library files.
    std::error_code library_error;
    const auto library_root = library.empty() ? fs::path{} : fs::weakly_canonical(library, library_error);
    for (fs::recursive_directory_iterator it(root, options, error), end; !error && it != end; it.increment(error)) {
        const auto name = it->path().filename().string();
        std::error_code same_error;
        if (!library_root.empty() && !library_error && it->is_directory(error) &&
            fs::equivalent(it->path(), library_root, same_error)) {
            it.disable_recursion_pending();
            continue;
        }
        if (it->is_directory(error) && (name == ".git" || name == ".claude" || name == ".codex" ||
                                        name == ".worktrees" || name == "worktrees" || name == "out" ||
                                        name == "node_modules" || name == "build" || name.starts_with("build-") ||
                                        name.starts_with("cmake-build-") || name == "dist" || name == ".neura" ||
                                        name == ".neura-vscode" || name == "third_party")) {
            it.disable_recursion_pending();
            continue;
        }
        if (it->is_regular_file(error) && it->path().extension() == ".nra") {
            if (++count > 5000) {
                workspace_truncated = true;
                break;
            }
            try {
                document(path_uri(fs::weakly_canonical(it->path()).generic_string()));
            } catch (const std::exception &) {
            }
        }
    }
    // A directory that could not be read ends the walk early.
    if (error) workspace_truncated = true;
}
bool AnalysisSession::in_library(const std::string &path) const {
    if (library.empty()) return false;
    std::error_code error;
    const auto base = fs::weakly_canonical(library, error).generic_string();
    if (error || base.empty()) return false;
    return path.size() > base.size() && path.starts_with(base) && path[base.size()] == '/';
}
const std::map<std::string, std::string, std::less<>> &AnalysisSession::library_sources() {
    if (library_sources_)
        return *library_sources_;
    library_sources_.emplace();
    if (library.empty())
        return *library_sources_;
    std::error_code error;
    const auto options = fs::directory_options::skip_permission_denied;
    for (fs::recursive_directory_iterator it(library, options, error), end; !error && it != end; it.increment(error)) {
        if (!it->is_regular_file(error) || it->path().extension() != ".nra")
            continue;
        try {
            const auto path = fs::weakly_canonical(it->path()).generic_string();
            library_sources_->emplace(path, read_text(path));
        } catch (const std::exception &) {
        }
    }
    return *library_sources_;
}
// The uses of a library declaration in the library file `path`, read from
// that file's syntax alone, without lowering anything: a bare name that
// resolves to the declaration in its own file, or to a name an
// `import { ... }` of the declaring module lists, or that no binding takes
// where the file writes `import * from` that module; and a name after `.`
// whose qualifier is an import of the declaring module, the module's own
// path, or, in the declaring file, the declaration's owner. A member
// reached through a value is not found, since that needs its type.
std::vector<Span> AnalysisSession::library_uses(const std::string &path, std::string_view name,
                                                const std::string &target_file, std::size_t target_offset) {
    std::vector<Span> uses;
    auto *found = document(path_uri(path));
    if (!found)
        return uses;
    auto &doc = *found;
    doc.library = true;
    // The file's own symbols, indexed alone; the session's are put back.
    struct Restore {
        AnalysisSession &session;
        std::vector<EditorSymbol> symbols;
        std::map<std::pair<std::string, std::string>, std::vector<std::size_t>> names;
        ~Restore() {
            session.symbols = std::move(symbols);
            session.symbol_names_ = std::move(names);
        }
    } restore{*this, std::move(symbols), std::move(symbol_names_)};
    symbols.clear();
    symbol_names_.clear();
    index_syntax(doc);
    rebuild_symbol_index();
    const auto names_target = [&](std::string_view module) {
        if (!module.starts_with("Std."))
            return false;
        std::error_code error;
        return fs::weakly_canonical(library / module_path(module), error).generic_string() == target_file;
    };
    std::set<std::string, std::less<>> aliases, listed;
    bool everything = false;
    for (const auto &statement : doc.syntax.statements) {
        const auto *declaration = statement.declaration ? &*statement.declaration : nullptr;
        if (!declaration || !declaration->initializer || !names_target(declaration->initializer->text))
            continue;
        switch (declaration->import_form) {
        case Declaration::ImportForm::Module:
        case Declaration::ImportForm::Path:
            aliases.insert(declaration->name);
            break;
        case Declaration::ImportForm::All:
            everything = true;
            break;
        case Declaration::ImportForm::Items:
            for (const auto &item : declaration->import_items)
                if (item.name == name) {
                    listed.insert(item.alias);
                    uses.push_back(item.name_span);
                }
            break;
        default:
            break;
        }
    }
    std::optional<std::size_t> target, owner;
    if (doc.path == target_file)
        for (std::size_t i = 0; i < symbols.size(); ++i)
            if (symbols[i].file == doc.path && symbols[i].selection.offset == target_offset) {
                target = i;
                if (symbols[i].parent < symbols.size())
                    owner = symbols[i].parent;
                break;
            }
    const auto &tokens = doc.tokens;
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        const auto &token = tokens[i];
        if (token.kind != TokenKind::Identifier || token.text != name)
            continue;
        if (doc.path == target_file && token.span.offset == target_offset)
            continue;
        if (i >= 2 && (tokens[i - 1].text == "." || tokens[i - 1].text == "?.")) {
            const auto &qualifier = tokens[i - 2];
            if (qualifier.kind != TokenKind::Identifier)
                continue;
            const auto bound = resolve_name(doc, qualifier.text, qualifier.span.offset);
            bool match = false;
            if (bound && aliases.contains(symbols[*bound].name) && symbols[*bound].declaration &&
                symbols[*bound].declaration->import_form != Declaration::ImportForm::None)
                match = true;
            if (bound && owner && *bound == *owner)
                match = true;
            if (!match && !bound) {
                // `Std.Time.Duration.of_seconds`: the path before the name.
                std::string written(qualifier.text);
                for (std::size_t j = i - 2;
                     j >= 2 && tokens[j - 1].text == "." && tokens[j - 2].kind == TokenKind::Identifier; j -= 2)
                    written = std::string(tokens[j - 2].text) + "." + written;
                match = names_target(written);
            }
            if (match)
                uses.push_back(token.span);
            continue;
        }
        const auto bound = resolve_name(doc, name, token.span.offset);
        if ((bound && target && *bound == *target) ||
            (bound && symbols[*bound].import_item && listed.contains(symbols[*bound].name)) ||
            (!bound && everything))
            uses.push_back(token.span);
    }
    return uses;
}
void AnalysisSession::analyze(std::string_view uri) {
    auto *active = document(uri);
    if (!active)
        return;
    if (analyzed_ == active->path)
        return;
    analyzed_ = active->path;
    diagnostics.clear();
    symbols.clear();
    symbol_names_.clear();
    references.clear();
    program.reset();
    sources.clear();
    const SourceMapScope source_scope(sources);
    std::map<std::string, std::string, std::less<>> overlays;
    for (const auto &[path, doc] : documents)
        if (doc.open)
            overlays[path] = doc.source;
    const SourceOverlayScope overlay_scope(overlays, trusted, hidden.empty() ? nullptr : &hidden);
    DiagnosticSink warnings;
    const DiagnosticSinkScope warning_scope(warnings);
    try {
        work::add(work::Count::AnalysesRun);
        program = lower_sources({active->path}, source_roots, library);
    } catch (const Diagnostic &error) {
        diagnostics.push_back(error);
        for (const auto &next : error.following())
            diagnostics.push_back(next);
    } catch (const std::exception &error) {
        diagnostics.emplace_back(Span{active->path}, error.what());
    }
    diagnostics.insert(diagnostics.end(), warnings.entries().begin(), warnings.entries().end());
    for (const auto &file : sources.files()) {
        auto found = documents.find(file->name());
        if (found == documents.end()) {
            EditorDocument doc;
            doc.path = file->name();
            doc.uri = path_uri(doc.path);
            doc.source = file->text();
            doc.library = file->kind() != SourceKind::User;
            // Edits to a user file the editor has not opened, such as a
            // rename's, keep the file's line ending.
            if (!doc.library)
                doc.newline = file_line_ending(doc.path);
            parse_document(doc);
            documents.emplace(doc.path, std::move(doc));
        } else {
            auto &doc = found->second;
            doc.library = file->kind() != SourceKind::User;
            // A user file the editor has not opened is read again by each
            // analysis; its diagnostics are placed in the text just read.
            if (!doc.open && !doc.library && doc.source != file->text()) {
                doc.source = file->text();
                parse_document(doc);
            }
        }
    }
    for (auto &[path, doc] : documents)
        index_syntax(doc);
    rebuild_symbol_index();
    if (program)
        index_compiler();
    // Lexically resolved references remain useful in an incomplete function.
    // Successful compiler references always take precedence at the same token.
    std::set<std::pair<std::string, std::size_t>> occupied;
    for (const auto &ref : references)
        occupied.emplace(ref.span.file, ref.span.offset);
    for (const auto &symbol : symbols) {
        occupied.emplace(symbol.file, symbol.selection.offset);
        // A listed name of `import { A as B } from M;` names an export of M,
        // never a binding of this file.
        if (symbol.declaration)
            for (const auto &item : symbol.declaration->import_items)
                occupied.emplace(symbol.file, item.name_span.offset);
    }
    for (const auto &[path, doc] : documents)
        for (const auto &token : doc.tokens) {
            if (token.kind != TokenKind::Identifier || occupied.contains({path, token.span.offset}))
                continue;
            const auto previous = token.span.offset
                                      ? doc.source.find_last_not_of(" \t\r\n", token.span.offset - 1)
                                      : std::string::npos;
            if (previous != std::string::npos && doc.source[previous] == '.')
                continue;
            if (auto id = resolve_name(doc, token.text, token.span.offset))
                references.push_back({token.span, *id, false, -1});
        }
}

void AnalysisSession::index_syntax(EditorDocument &doc) {
    const Span file_scope{doc.path, 1, 1, 0, doc.source.size()};
    std::function<void(const Declaration &, std::size_t, const Span &, bool)> declaration;
    std::function<void(const Statement &, std::size_t, const Span &)> statement;
    std::function<void(const Expr &, std::size_t, const Span &)> expression;
    const auto add = [&](std::string name, const Span &selected, const Span &body, const Span &scope,
                         std::size_t parent, int kind, int type, unsigned mods, std::string detail = {},
                         std::string type_name = {}, const Declaration *decl = nullptr) {
        EditorSymbol symbol;
        symbol.name = std::move(name);
        symbol.file = doc.path;
        symbol.selection = selected;
        symbol.span = body;
        symbol.scope = scope;
        symbol.parent = parent;
        symbol.kind = kind;
        symbol.token_type = type;
        symbol.modifiers = mods | (doc.library ? modifier("defaultLibrary") : 0);
        symbol.detail = std::move(detail);
        symbol.type_name = std::move(type_name);
        symbol.declaration = decl;
        symbol.qualified = parent == none ? symbol.name : symbols[parent].qualified + "." + symbol.name;
        if (decl && decl->documentation)
            symbol.documentation = documentation_markdown(decl->documentation->text);
        symbols.push_back(std::move(symbol));
        return symbols.size() - 1;
    };
    expression = [&](const Expr &e, std::size_t parent, const Span &scope) {
        if (e.lambda)
            declaration(*e.lambda, parent, scope, false);
        if (e.match)
            statement(*e.match, parent, scope);
        for (const auto &operand : e.operands)
            expression(operand, parent, scope);
    };
    statement = [&](const Statement &s, std::size_t parent, const Span &scope) {
        const Span next_scope = s.kind == Statement::Kind::Block ? s.span : scope;
        if (s.declaration)
            declaration(*s.declaration, parent, next_scope, false);
        for (const auto &token : s.bindings)
            add(token.text, token.span, token.span, next_scope, parent, 13, 7,
                s.constant_bindings ? modifier("readonly") : 0);
        for (const auto &e : s.expressions)
            expression(e, parent, next_scope);
        const auto init_scope = initializer_scope(s, next_scope);
        for (const auto &child : s.initializer)
            statement(child, parent, init_scope);
        for (const auto *branch : {&s.body, &s.alternative}) {
            const auto branch_scope = initialized_branch_scope(s, *branch, doc.tokens, next_scope);
            for (const auto &child : *branch)
                statement(child, parent, branch_scope);
        }
        for (const auto &child : s.step)
            statement(child, parent, next_scope);
        for (const auto &arm : s.arms) {
            for (const auto &token : arm.bindings)
                add(token.text, token.span, token.span, arm.span, parent, 13, 7, modifier("readonly"));
            if (arm.guard)
                expression(*arm.guard, parent, arm.span);
            for (const auto &child : arm.body)
                statement(child, parent, arm.span);
            if (arm.value)
                expression(*arm.value, parent, arm.span);
        }
        for (const auto &arm : s.select_arms) {
            if (arm.binding)
                add(arm.binding->text, arm.binding->span, arm.binding->span, arm.span, parent, 13, 7,
                    arm.constant_binding ? modifier("readonly") : 0);
            for (const auto &child : arm.body)
                statement(child, parent, arm.span);
            if (arm.operation)
                expression(*arm.operation, parent, arm.span);
        }
    };
    declaration = [&](const Declaration &d, std::size_t parent, const Span &scope, bool variant) {
        if (d.kind == Declaration::Kind::LawProof) return;
        int kind = 13, type = 7;
        switch (d.kind) {
        case Declaration::Kind::Class:
            kind = 5;
            type = 2;
            break;
        case Declaration::Kind::Module:
            kind = 2;
            type = 27;
            break;
        case Declaration::Kind::Enum:
            kind = 10;
            type = 3;
            break;
        case Declaration::Kind::Interface:
            kind = 11;
            type = 4;
            break;
        case Declaration::Kind::Law:
            kind = 14;
            break;
        case Declaration::Kind::Function:
            kind = parent != none && symbols[parent].kind == 5 ? 6 : 12;
            type = kind == 6 ? 12 : 11;
            break;
        default:
            if (parent != none && (symbols[parent].kind == 5 || symbols[parent].kind == 11)) {
                kind = d.accessors.empty() ? 8 : 7;
                type = d.accessors.empty() ? 26 : 8;
            }
        }
        if (variant) {
            kind = 22;
            type = 9;
        }
        if (d.name == "init" && kind == 6) {
            kind = 9;
            type = 28;
        } else if (d.name == "destroy" && kind == 6)
            type = 29;
        unsigned mods = modifier("declaration") | (d.has_body ? modifier("definition") : 0) |
                        (d.constant ? modifier("readonly") : 0) | (d.exported ? modifier("exported") : 0) |
                        (d.static_member ? modifier("static") : 0) | (d.override_member ? modifier("override") : 0) |
                        (d.last && !d.initializer ? modifier("deferred") : 0);
        if (d.kind == Declaration::Kind::Law) {
            mods |= modifier("readonly");
            if (d.law && !d.law->invariant && !d.law->proof && !d.law->axiom && !d.law->todo) mods |= modifier("abstract");
        }
        for (const auto &tag : d.tags) {
            if (tag.name == "Deprecated")
                mods |= modifier("deprecated");
            if (tag.name == "Synchronized")
                mods |= modifier("synchronized");
            if (tag.name == "Immutable")
                mods |= modifier("readonly");
        }
        auto selected = d.name_span ? *d.name_span : named_span(doc, d.span, d.name);
        // An overload after `or` (`let f = func(...) or func(...)`) writes no
        // name: it is selected as an empty span where it begins, so that a
        // rename of the group edits only the name its first declaration
        // writes.
        if (doc.source.compare(selected.offset, selected.length, d.name) != 0) {
            selected = Span{doc.path, d.span.line, d.span.column, d.span.offset, 0};
        }
        // An import statement that binds no name writes none: its `_` is
        // selected as an empty span at the keyword, which is not a token.
        if (d.import_form == Declaration::ImportForm::All || d.import_form == Declaration::ImportForm::Items ||
            d.import_form == Declaration::ImportForm::Extensions)
            selected.length = 0;
        const auto id = add(d.name, selected, d.span, scope, parent, kind, type, mods, signature(d, doc.source),
                            d.type ? syntax_type(*d.type) : "", &d);
        // `import { B as C } from M;` binds C, in the scope of the
        // statement; a name listed without `as` binds none of its own: it
        // is a reference to the export (index_compiler).
        for (const auto &item : d.import_items) {
            if (item.alias_span.offset == item.name_span.offset) continue;
            add(item.alias, item.alias_span, item.alias_span, scope, parent, 13, 7,
                modifier("declaration") | modifier("readonly"), item.alias);
            symbols.back().import_item = &item;
        }
        for (const auto &generic : d.generics)
            add(generic.name, named_span(doc, generic.span, generic.name), generic.span, d.span, id, 26, 5,
                modifier("declaration"));
        for (const auto &parameter : d.parameters)
            add(parameter.name, named_span(doc, parameter.span, parameter.name), parameter.span, d.span, id, 13, 6,
                modifier("declaration"), parameter.name + ": " + syntax_type(parameter.type),
                syntax_type(parameter.type));
        if (d.kind == Declaration::Kind::Law && d.law) {
            for (const auto& item : d.law->items) {
                for (const auto& parameter : item.parameters)
                    add(parameter.name, named_span(doc, parameter.span, parameter.name), parameter.span,
                        d.span, id, 13, 6, modifier("declaration") | modifier("readonly"),
                        parameter.name + ": " + syntax_type(parameter.type), syntax_type(parameter.type));
                if (item.binding) {
                    const auto& name = *item.binding;
                    add(name.text, name.span, name.span, d.span, id, 13, 7,
                        modifier("declaration") | modifier("readonly"),
                        item.type ? name.text + ": " + syntax_type(*item.type) : name.text,
                        item.type ? syntax_type(*item.type) : "");
                }
            }
        }
        for (const auto &member : d.members)
            declaration(member, id, d.span, d.kind == Declaration::Kind::Enum);
        for (const auto &overload : d.overloads)
            declaration(overload, parent, scope, false);
        for (const auto &s : d.body)
            statement(s, id, d.span);
        for (const auto &s : d.startup_blocks)
            statement(s, id, d.span);
        for (const auto &accessor : d.accessors) {
            if (accessor.setter)
                add("value", accessor.keyword, accessor.span, accessor.span, id, 13, 6, 0,
                    "value: " + (d.type ? syntax_type(*d.type) : "?"), d.type ? syntax_type(*d.type) : "");
            for (const auto &s : accessor.body)
                statement(s, id, accessor.span);
            if (accessor.expression)
                expression(*accessor.expression, id, accessor.span);
        }
        if (d.initializer)
            expression(*d.initializer, parent, scope);
    };
    for (const auto &s : doc.syntax.statements)
        statement(s, none, file_scope);
}

std::optional<std::size_t> AnalysisSession::resolve_name(const EditorDocument &doc, std::string_view name,
                                                         std::size_t offset) const {
    std::optional<std::size_t> result;
    std::size_t length = std::numeric_limits<std::size_t>::max();
    const auto candidates = symbol_names_.find({doc.path, std::string(name)});
    if (candidates == symbol_names_.end())
        return result;
    for (const auto i : candidates->second) {
        const auto &s = symbols[i];
        if (s.file != doc.path || s.name != name || !contains(s.scope, offset))
            continue;
        if (s.kind == 13 && s.token_type != 6 && s.selection.offset > offset)
            continue;
        if (s.scope.length < length ||
            (s.scope.length == length && (!result || s.selection.offset > symbols[*result].selection.offset))) {
            result = i;
            length = s.scope.length;
        }
    }
    return result;
}

void AnalysisSession::rebuild_symbol_index() {
    symbol_names_.clear();
    for (std::size_t i = 0; i < symbols.size(); ++i)
        symbol_names_[{symbols[i].file, symbols[i].name}].push_back(i);
    for (auto &[key, candidates] : symbol_names_)
        std::sort(candidates.begin(), candidates.end(), [&](auto a, auto b) {
            return std::tie(symbols[a].selection.offset, a) < std::tie(symbols[b].selection.offset, b);
        });
}

void AnalysisSession::index_compiler() {
    if (!program)
        return;
    std::map<SymbolId, std::size_t> ids;
    for (SymbolId id = 0; id < program->symbols.size(); ++id) {
        const auto &original = program->symbols[id];
        if (original.name.empty() || original.name.starts_with('$') || original.kind == SymbolKind::File)
            continue;
        // An overload after `or` is lowered under a generated name, such as
        // `write$12$2`; the source writes it under its group's name.
        std::string name = original.name;
        if (original.kind == SymbolKind::Function && original.overload_group < program->symbols.size() &&
            original.overload_group != id)
            name = program->symbols[original.overload_group].name;
        std::optional<std::size_t> best;
        std::size_t distance = std::numeric_limits<std::size_t>::max();
        const auto candidates = symbol_names_.find({original.span.file, name});
        const auto consider = [&](std::size_t i) {
            const auto &s = symbols[i];
            // An import alias has no compiler symbol of its own.
            if (s.import_item) return;
            const auto delta = s.selection.offset > original.span.offset ? s.selection.offset - original.span.offset
                                                                         : original.span.offset - s.selection.offset;
            if (delta < distance || (delta == distance && (!best || i < *best))) {
                best = i;
                distance = delta;
            }
        };
        if (candidates != symbol_names_.end()) {
            const auto &indices = candidates->second;
            const auto next = std::lower_bound(indices.begin(), indices.end(), original.span.offset,
                [&](std::size_t i, std::size_t at) { return symbols[i].selection.offset < at; });
            if (next != indices.end())
                consider(*next);
            if (next != indices.begin()) {
                const auto previous_offset = symbols[*std::prev(next)].selection.offset;
                const auto previous = std::lower_bound(indices.begin(), next, previous_offset,
                    [&](std::size_t i, std::size_t at) { return symbols[i].selection.offset < at; });
                consider(*previous);
            }
        }
        if (!best) {
            // The generated members of a hidden class, such as a generator's
            // `init`, `has_next` and `next` (docs/design/Lifetime030.md), have
            // no declaration of their own in the source.
            if (original.owner != no_symbol && original.owner < program->symbols.size() &&
                program->symbols[original.owner].name.starts_with('$'))
                continue;
            auto doc = documents.find(original.span.file);
            if (doc == documents.end())
                continue;
            EditorSymbol symbol;
            symbol.name = name;
            symbol.qualified = name;
            symbol.file = original.span.file;
            symbol.span = original.span;
            symbol.selection = named_span(doc->second, original.span, name);
            symbol.scope = Span{original.span.file, 1, 1, 0, doc->second.source.size()};
            symbol.kind = symbol_kind(original.kind);
            symbol.token_type = symbol_token(original.kind);
            // A member the compiler declares for its owner, such as the
            // constructor of a class header, is listed under that owner.
            if (const auto owner = ids.find(original.owner); owner != ids.end()) {
                symbol.parent = owner->second;
                if (symbol.kind == 12 && (symbols[owner->second].kind == 5 || symbols[owner->second].kind == 11))
                    symbol.kind = 6;
            }
            symbols.push_back(std::move(symbol));
            best = symbols.size() - 1;
            auto &indices = symbol_names_[{original.span.file, name}];
            const auto next = std::lower_bound(indices.begin(), indices.end(), symbols[*best].selection.offset,
                [&](std::size_t i, std::size_t at) { return symbols[i].selection.offset < at; });
            indices.insert(next, *best);
        }
        ids[id] = *best;
        auto &s = symbols[*best];
        s.compiler_id = id;
        s.type_name = type_text(original.type);
        if (original.constant)
            s.modifiers |= modifier("readonly");
        if (original.exported)
            s.modifiers |= modifier("exported");
        if (deferred_binding(original))
            s.modifiers |= modifier("deferred");
        if (has_tag(original, TagId::Deprecated))
            s.modifiers |= modifier("deprecated");
        if (original.kind == SymbolKind::Function) {
            std::string detail = (s.declaration && s.declaration->mut_word ? "mut " : "") + s.name + "(";
            for (std::size_t p = 0; p < original.parameters.size(); ++p) {
                if (p)
                    detail += ", ";
                const auto &param = program->symbols[original.parameters[p]];
                detail += param.name + ": " + type_text(param.type);
                if (const auto value = default_text(*program, param); !value.empty())
                    detail += " = " + value;
            }
            s.detail = detail + ") -> " + type_text(original.type);
        } else if (s.detail.empty() || original.kind == SymbolKind::Local || original.kind == SymbolKind::Parameter)
            s.detail = s.name + ": " + type_text(original.type);
    }
    // `export let.override name: T;` declares no field: its clauses lower to
    // the hidden accessors `$get_name` and `$set_name`, which override the
    // base's virtual ones (docs/design/Records030.md, Virtual accessors).
    // The declaration's name stands for its first clause, so that rename and
    // references reach the property through it.
    for (SymbolId id = 0; id < program->symbols.size(); ++id) {
        const auto &original = program->symbols[id];
        if (original.kind != SymbolKind::Function || original.overrides == no_symbol ||
            !(original.name.starts_with("$get_") || original.name.starts_with("$set_")) ||
            !find_attribute(original, AttributeId::AccessorOf))
            continue;
        const auto found = symbol_names_.find({original.span.file, original.name.substr(5)});
        if (found == symbol_names_.end()) continue;
        std::optional<std::size_t> declaration;
        for (const auto i : found->second)
            if (symbols[i].selection.offset <= original.span.offset) declaration = i;
        if (!declaration || symbols[*declaration].compiler_id != no_symbol) continue;
        symbols[*declaration].compiler_id = id;
        ids.emplace(id, *declaration);
    }
    // `import { A, B as C } from M;` (Modules.md, Imports): each listed name
    // is a reference to the export it names, found as lowering finds it, as
    // an exported member of a module that a `$import` of the statement
    // names, or of that module's bases. An alias stands for that export:
    // it shows the export's kind, signature and documentation.
    std::set<std::pair<std::string, std::string>> alias_names;
    {
        std::vector<std::size_t> listed;
        std::map<const Declaration::ImportItem *, std::size_t> aliases;
        for (std::size_t i = 0; i < symbols.size(); ++i) {
            if (symbols[i].declaration && symbols[i].declaration->import_form == Declaration::ImportForm::Items)
                listed.push_back(i);
            if (symbols[i].import_item) {
                aliases.emplace(symbols[i].import_item, i);
                alias_names.emplace(symbols[i].file, symbols[i].name);
            }
        }
        std::map<std::pair<std::string, std::size_t>, std::vector<SymbolId>> modules;
        std::map<std::pair<SymbolId, std::string>, SymbolId> exports;
        if (!listed.empty())
            for (SymbolId id = 0; id < program->symbols.size(); ++id) {
                const auto &item = program->symbols[id];
                if (item.kind == SymbolKind::Import && item.name == "$import" && item.type.symbol != no_symbol)
                    modules[{item.span.file, item.span.offset}].push_back(item.type.symbol);
                if (item.owner != no_symbol && item.exported)
                    exports.try_emplace({item.owner, item.name}, id);
            }
        for (const auto i : listed) {
            const auto &d = *symbols[i].declaration;
            const auto found = modules.find({symbols[i].file, d.span.offset});
            if (found == modules.end()) continue;
            for (const auto &item : d.import_items) {
                std::set<std::size_t> targets;
                for (const auto module : found->second) {
                    unsigned depth = 0;
                    for (auto scope = module; scope < program->symbols.size() && depth++ < 64;
                         scope = program->symbols[scope].base) {
                        const auto e = exports.find({scope, item.name});
                        if (e == exports.end()) continue;
                        if (const auto editor = ids.find(e->second); editor != ids.end()) targets.insert(editor->second);
                        break;
                    }
                }
                // A name two modules give is ambiguous, as lowering says at
                // its use (E0307): it refers to neither.
                if (targets.size() != 1) continue;
                const auto target = *targets.begin();
                references.push_back({item.name_span, target, false, symbols[target].token_type});
                const auto alias = aliases.find(&item);
                if (alias == aliases.end()) continue;
                auto &bound = symbols[alias->second];
                const auto &named = symbols[target];
                bound.imported = target;
                bound.kind = named.kind;
                bound.token_type = named.token_type;
                bound.modifiers |= named.modifiers & modifier("deprecated");
                bound.detail = named.detail;
                bound.type_name = named.type_name;
                bound.documentation = "`" + bound.name + "` is `" + named.name + "`, imported from `" +
                                      (d.initializer ? d.initializer->text : std::string{}) + "`." +
                                      (named.documentation.empty() ? "" : "\n\n" + named.documentation);
            }
        }
    }
    // The import alias that the name written at `offset` resolves to, when
    // the name is not a member after `.`: such a name refers to the alias,
    // also where it spells the export's own name, as the `hello` of
    // `import { hello as hello } from M;` does.
    const auto written_alias = [&](const EditorDocument &doc, std::string_view name,
                                   std::size_t offset) -> std::optional<std::size_t> {
        if (!alias_names.contains({doc.path, std::string(name)}))
            return std::nullopt;
        const auto previous = offset ? doc.source.find_last_not_of(" \t\r\n", offset - 1) : std::string::npos;
        if (previous != std::string::npos && doc.source[previous] == '.')
            return std::nullopt;
        if (const auto alias = resolve_name(doc, name, offset); alias && symbols[*alias].import_item)
            return alias;
        return std::nullopt;
    };
    // Type references disappear during lowering unless the editor records
    // them alongside the resolved declaration types. Pair syntax with those
    // compiler types instead of guessing qualified names by spelling.
    std::function<void(const TypeSyntax &, const IrType &)> type_references;
    type_references = [&](const TypeSyntax &syntax, const IrType &original) {
        const IrType *type = &original;
        // Each suffix wraps the type before it: an array, a list or an
        // Optional enum, whose first argument is the type written before.
        for (std::size_t count = 0; count < syntax.suffixes.size(); ++count)
            if ((type->kind == TypeKind::Array || type->kind == TypeKind::List || type->kind == TypeKind::Enum) &&
                !type->arguments.empty())
                type = &type->arguments.front();
        const auto found = ids.find(type->symbol);
        const auto doc = documents.find(syntax.span.file);
        if (found != ids.end() && doc != documents.end()) {
            auto name = syntax.name;
            if (const auto separator = name.find_last_of('.'); separator != std::string::npos)
                name.erase(0, separator + 1);
            const auto span = named_span(doc->second, syntax.span, name, true);
            // A type written with the name an import alias binds refers to
            // the alias, which stands for the export in every position; a
            // type written with another name than its declaration's is left
            // to the lexical resolution below.
            if (span.length == name.size() && doc->second.source.substr(span.offset, span.length) == name) {
                if (const auto alias = written_alias(doc->second, name, span.offset))
                    references.push_back({span, *alias, false, -1});
                else if (name == symbols[found->second].name)
                    references.push_back({span, found->second, false, symbols[found->second].token_type});
            }
        }
        for (std::size_t i = 0; i < syntax.arguments.size() && i < type->arguments.size(); ++i)
            type_references(syntax.arguments[i], type->arguments[i]);
    };
    for (const auto &item : symbols) {
        if (item.compiler_id == no_symbol)
            continue;
        const auto &resolved = program->symbols[item.compiler_id];
        if (item.declaration) {
            const auto &declaration = *item.declaration;
            if (declaration.type)
                type_references(*declaration.type, resolved.type);
            if (declaration.base && resolved.base != no_symbol)
                type_references(*declaration.base, program->symbols[resolved.base].type);
            for (std::size_t i = 0; i < declaration.interfaces.size() && i < resolved.interfaces.size(); ++i)
                type_references(declaration.interfaces[i], resolved.interfaces[i]);
            if (declaration.initializer && declaration.initializer->kind == Expr::Kind::Import &&
                resolved.type.symbol != no_symbol) {
                const auto target = ids.find(resolved.type.symbol);
                const auto doc = documents.find(item.file);
                if (target != ids.end() && doc != documents.end()) {
                    const auto &imported = program->symbols[resolved.type.symbol];
                    const auto selected = named_span(doc->second, declaration.initializer->span, imported.name, true);
                    if (doc->second.source.substr(selected.offset, selected.length) == imported.name)
                        references.push_back({selected, target->second, false, 27});
                }
            }
        } else if (item.token_type == 6 && item.parent != none && symbols[item.parent].declaration) {
            for (const auto &parameter : symbols[item.parent].declaration->parameters)
                if (parameter.name == item.name)
                    type_references(parameter.type, resolved.type);
        } else if (item.token_type == 5 && item.parent != none && symbols[item.parent].declaration) {
            for (const auto &generic : symbols[item.parent].declaration->generics)
                if (generic.name == item.name) {
                    if (resolved.bound && !generic.bounds.empty())
                        type_references(generic.bounds.front(), *resolved.bound);
                    for (std::size_t i = 1; i < generic.bounds.size() && i - 1 < resolved.additional_bounds.size(); ++i)
                        type_references(generic.bounds[i], resolved.additional_bounds[i - 1]);
                }
        }
    }
    std::map<std::string, std::vector<Token>, std::less<>> flat_tokens;
    const auto reference = [&](const IrNode &node, bool write) {
        SymbolId symbol = node.symbol;
        int type = -1;
        // `new C(...)` refers to the class C; its node's symbol is the
        // constructor it chose, whose name is not written.
        const bool allocation = node.op == IrOp::Allocate && node.type.symbol < program->symbols.size();
        if (allocation)
            symbol = node.type.symbol;
        if (symbol == no_symbol || symbol >= program->symbols.size())
            return;
        if (const auto *a = find_attribute(program->symbols[symbol], AttributeId::AccessorOf);
            a && a->value.items.size() >= 2) {
            symbol = a->value.items[0].symbol;
            type = a->value.items[1].integer ? 25 : 24;
        }
        const auto found = ids.find(symbol);
        if (found == ids.end())
            return;
        const auto &s = symbols[found->second];
        auto doc = documents.find(node.span.file);
        if (doc == documents.end())
            return;
        bool hit = false;
        Span selection;
        auto cached = flat_tokens.find(doc->first);
        if (cached == flat_tokens.end())
            cached = flat_tokens.emplace(doc->first, with_hole_tokens(doc->second.tokens)).first;
        const auto &tokens = cached->second;
        const auto first = std::lower_bound(tokens.begin(), tokens.end(), node.span.offset,
            [](const Token &token, std::size_t at) { return token.span.offset < at; });
        for (auto it = first; it != tokens.end(); ++it) {
            const auto &token = *it;
            if (token.span.offset + token.span.length > node.span.offset + node.span.length)
                break;
            if (token.text == s.name) {
                selection = token.span;
                hit = true;
                if (allocation)
                    break;
                if (program->symbols[symbol].kind == SymbolKind::Function) {
                    const auto after =
                        doc->second.source.find_first_not_of(" \t\r\n", token.span.offset + token.span.length);
                    if (after != std::string::npos &&
                        (doc->second.source[after] == '(' || doc->second.source[after] == '<'))
                        break;
                }
            }
        }
        // `value as T` calls the `convert` alternative of the conformance it
        // uses (Types.md, Conversions) without writing its name: the `as`
        // of the cast, the last one its span holds, refers to it.
        if (!hit && (node.op == IrOp::VirtualCall || node.op == IrOp::Call) &&
            conversion_member(*program, symbol))
            for (auto it = first; it != tokens.end(); ++it) {
                if (it->span.offset + it->span.length > node.span.offset + node.span.length)
                    break;
                if (it->text == "as") {
                    selection = it->span;
                    hit = true;
                    type = 14; // The `as` stays a keyword.
                }
            }
        if (!hit)
            return;
        if (selection.file == s.file && selection.offset == s.selection.offset)
            return;
        // A use of a name that an import alias binds, such as the `hello`
        // of `import { hello as hello } from M;`, refers to the alias.
        if (const auto alias = written_alias(doc->second, s.name, selection.offset)) {
            references.push_back({selection, *alias, write, -1});
            return;
        }
        if (type < 0 && program->symbols[symbol].kind == SymbolKind::Field)
            type = find_attribute(program->symbols[symbol], AttributeId::AccessorGet) ||
                           find_attribute(program->symbols[symbol], AttributeId::AccessorSet)
                       ? 26
                       : s.token_type;
        references.push_back({selection, found->second, write, type});
    };
    std::function<void(const IrNode &, bool)> visit = [&](const IrNode &node, bool write) {
        reference(node, write);
        for (std::size_t i = 0; i < node.operands.size(); ++i)
            visit(node.operands[i], (node.op == IrOp::Store && i == 0) || write);
        for (const auto &child : node.body)
            visit(child, false);
        for (const auto &child : node.alternative)
            visit(child, false);
    };
    for (const auto &body : program->bodies)
        for (const auto &node : body.instructions)
            visit(node, false);
    // Argument labels and nameof operands name a declaration without a node.
    for (const auto &[span, symbol] : program->name_uses) {
        IrNode use{IrOp::Reference, {}, span, symbol, {}, {}, {}, {}, {}};
        reference(use, false);
    }
    // A named payload field has no compiler symbol (docs/design/Records030.md,
    // Tooling). The name of a field in `Enum.Variant { name: value }`, in a
    // braced pattern and in a derivation's `field Enum.Variant.name` refers
    // to the field that the variant those words name declares, so it is a
    // reference to that field's editor symbol, found through the reference
    // to the variant.
    {
        std::map<std::pair<std::string, std::size_t>, std::size_t, std::less<>> variant_at;
        for (const auto &r : references)
            if (symbols[r.symbol].kind == 22)
                variant_at[{r.span.file, r.span.offset}] = r.symbol;
        const auto field_of = [&](std::size_t variant, const std::string &name) -> std::optional<std::size_t> {
            for (std::size_t i = 0; i < symbols.size(); ++i)
                if (symbols[i].parent == variant && symbols[i].name == name && symbols[i].kind == 13)
                    return i;
            return std::nullopt;
        };
        // The variant named by the identifier `last` inside `span`.
        const auto variant_in = [&](const EditorDocument &doc, const Span &span,
                                    std::string_view last) -> std::optional<std::size_t> {
            const auto first = std::lower_bound(doc.tokens.begin(), doc.tokens.end(), span.offset,
                [](const Token &token, std::size_t at) { return token.span.offset < at; });
            for (auto it = first; it != doc.tokens.end() && it->span.offset < span.offset + span.length; ++it)
                if (it->text == last)
                    if (const auto found = variant_at.find({doc.path, it->span.offset}); found != variant_at.end())
                        return found->second;
            return std::nullopt;
        };
        // The variant a qualified name such as `Mode.Slow` declares, through
        // the editor's scopes: a pattern's variant has no reference of its
        // own.
        const auto variant_named = [&](const EditorDocument &doc, const std::string &name,
                                       std::size_t at) -> std::optional<std::size_t> {
            std::size_t begin = 0;
            auto end = name.find('.');
            auto current = resolve_name(doc, name.substr(0, end), at);
            while (current && end != std::string::npos) {
                begin = end + 1;
                end = name.find('.', begin);
                const auto part = name.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
                std::optional<std::size_t> child;
                for (std::size_t i = 0; i < symbols.size() && !child; ++i)
                    if (symbols[i].parent == *current && symbols[i].name == part) child = i;
                current = child;
            }
            if (current && symbols[*current].kind == 22) return current;
            return std::nullopt;
        };
        std::vector<EditorReference> payload_references;
        const auto fields = [&](std::optional<std::size_t> variant, const std::vector<std::string> &names,
                                const std::vector<Span> &spans) {
            if (!variant) return;
            for (std::size_t i = 0; i < names.size() && i < spans.size(); ++i)
                if (const auto field = field_of(*variant, names[i]))
                    payload_references.push_back({spans[i], *field, false, symbols[*field].token_type});
        };
        for (const auto &[path, doc] : documents) {
            // A library's payload fields are not renamed from the workspace.
            if (doc.library) continue;
            std::function<void(const Declaration &)> declaration;
            std::function<void(const Statement &)> statement;
            std::function<void(const Expr &)> expression;
            std::function<void(const PatternSyntax &)> pattern = [&](const PatternSyntax &p) {
                if (p.kind == PatternSyntax::Kind::Variant && p.named) {
                    const auto dot = p.name.rfind('.');
                    auto variant = variant_in(doc, p.span, dot == std::string::npos ? p.name : p.name.substr(dot + 1));
                    if (!variant) variant = variant_named(doc, p.name, p.span.offset);
                    fields(variant, p.fields, p.field_spans);
                }
                for (const auto &element : p.elements) pattern(element);
            };
            expression = [&](const Expr &e) {
                if (e.kind == Expr::Kind::NamedVariant && !e.operands.empty())
                    fields(variant_in(doc, e.operands.front().span, e.operands.front().text), e.field_names,
                           e.field_spans);
                if (e.lambda) declaration(*e.lambda);
                if (e.match) statement(*e.match);
                for (const auto &operand : e.operands) expression(operand);
            };
            statement = [&](const Statement &s) {
                if (s.declaration) declaration(*s.declaration);
                for (const auto &e : s.expressions) expression(e);
                for (const auto *body : {&s.body, &s.alternative, &s.initializer, &s.step})
                    for (const auto &child : *body) statement(child);
                for (const auto &arm : s.arms) {
                    if (arm.pattern) pattern(*arm.pattern);
                    if (arm.guard) expression(*arm.guard);
                    for (const auto &child : arm.body) statement(child);
                    if (arm.value) expression(*arm.value);
                }
                for (const auto &arm : s.select_arms) {
                    for (const auto &child : arm.body) statement(child);
                    if (arm.operation) expression(*arm.operation);
                }
            };
            declaration = [&](const Declaration &d) {
                if (d.initializer) expression(*d.initializer);
                for (const auto &parameter : d.parameters)
                    if (parameter.default_value) expression(*parameter.default_value);
                for (const auto *body : {&d.body, &d.startup_blocks})
                    for (const auto &s : *body) statement(s);
                for (const auto &member : d.members) declaration(member);
                for (const auto &overload : d.overloads) declaration(overload);
                for (const auto &accessor : d.accessors) {
                    for (const auto &s : accessor.body) statement(s);
                    if (accessor.expression) expression(*accessor.expression);
                }
                if (d.derive)
                    for (const auto &mapping : d.derive->mappings) {
                        const auto n = mapping.part_spans.size();
                        if (mapping.variant || n < 3 || mapping.parts.size() != n) continue;
                        if (const auto variant = variant_at.find({doc.path, mapping.part_spans[n - 2].offset});
                            variant != variant_at.end())
                            fields(variant->second, {mapping.parts.back()}, {mapping.part_spans.back()});
                    }
            };
            for (const auto &s : doc.syntax.statements) statement(s);
        }
        references.insert(references.end(), payload_references.begin(), payload_references.end());
    }
    std::sort(references.begin(), references.end(), [](const auto &a, const auto &b) {
        return std::tie(a.span.file, a.span.offset, a.symbol) < std::tie(b.span.file, b.span.offset, b.symbol);
    });
    references.erase(std::unique(references.begin(), references.end(),
                                 [](const auto &a, const auto &b) {
                                     return a.span.file == b.span.file && a.span.offset == b.span.offset &&
                                            a.symbol == b.symbol && a.token_type == b.token_type;
                                 }),
                     references.end());
}

std::optional<std::size_t> AnalysisSession::symbol_index_at(const EditorDocument &doc, std::size_t offset) const {
    for (std::size_t i = 0; i < symbols.size(); ++i)
        if (symbols[i].file == doc.path && contains(symbols[i].selection, offset))
            return i;
    for (const auto &r : references)
        if (r.span.file == doc.path && contains(r.span, offset))
            return r.symbol;
    return std::nullopt;
}
const EditorSymbol *AnalysisSession::symbol_at(const EditorDocument &doc, std::size_t offset) const {
    const auto id = symbol_index_at(doc, offset);
    return id ? &symbols[*id] : nullptr;
}
Json AnalysisSession::location(const Span &span) const {
    const auto found = documents.find(span.file);
    if (found == documents.end())
        return Json{};
    return Json{{"uri", found->second.uri}, {"range", found->second.range(span)}};
}
Json AnalysisSession::diagnostics_for(const EditorDocument &doc) const {
    Json::Array result;
    // The file's diagnostics in the order of their spans, as `neura check`
    // prints them; the session keeps the order the compiler found them in.
    std::vector<const Diagnostic *> ordered;
    for (const auto &d : diagnostics)
        if (d.span.file == doc.path)
            ordered.push_back(&d);
    std::ranges::stable_sort(ordered, [](const Diagnostic *a, const Diagnostic *b) { return a->span.offset < b->span.offset; });
    for (const auto *shown : ordered) {
        const auto &d = *shown;
        Json::Array related;
        for (const auto &label : d.labels()) {
            if (label.primary)
                continue;
            auto loc = location(label.span);
            if (!loc.is_null())
                related.emplace_back(
                    Json{{"location", loc}, {"message", label.text.empty() ? "Related location" : label.text}});
        }
        std::string message = d.what();
        if (const auto *data = d.data()) {
            for (const auto &note : data->notes)
                message += "\n\n" + note;
            for (const auto &help : data->helps)
                message += "\n\nHelp: " + help;
        }
        Json item{{"range", doc.range(d.span)},
                  {"severity", d.severity() == Severity::Warning ? 2 : 1},
                  {"source", "neura"},
                  {"message", message},
                  {"relatedInformation", related}};
        if (!d.code().empty()) {
            item["code"] = std::string(d.code());
            item["codeDescription"] =
                Json{{"href", "https://libneura.github.io/neura/docs/diagnostics/" + std::string(d.code()) + ".html"}};
        }
        if (d.code() == "W0001")
            item["tags"] = Json::Array{2};
        result.push_back(std::move(item));
    }
    return result;
}

Json AnalysisSession::semantic_tokens(const EditorDocument &doc) const {
    struct Mark {
        Span span;
        int type;
        unsigned mods;
        int priority;
    };
    std::map<std::size_t, Mark> marks;
    const auto put = [&](Span span, int type, unsigned mods, int priority) {
        if (span.length == 0 || span.offset >= doc.source.size())
            return;
        auto old = marks.find(span.offset);
        if (old == marks.end() || old->second.priority <= priority)
            marks.insert_or_assign(span.offset, Mark{std::move(span), type, mods, priority});
    };
    // An interpolated string is marked piece by piece: its quotes and text as
    // a string, and the tokens of its holes as code.
    std::function<void(const Token &)> classify;
    std::function<void(const std::vector<InterpolationPart> &)> holes;
    holes = [&](const std::vector<InterpolationPart> &parts) {
        for (const auto &part : parts) {
            if (part.kind == InterpolationPart::Kind::Text) {
                put(part.span, 17, 0, 0);
                continue;
            }
            for (const auto &token : part.tokens)
                if (token.kind != TokenKind::End)
                    classify(token);
            holes(part.specification);
        }
    };
    const auto interpolated = [&](const Token &t) {
        put(Span{t.span.file, t.span.line, t.span.column, t.span.offset, 2}, 17, 0, 0);
        put(Span{t.span.file, t.span.line, t.span.column, t.span.offset + t.span.length - 1, 1}, 17, 0, 0);
        holes(*t.parts);
    };
    classify = [&](const Token &t) {
        if (t.parts) {
            interpolated(t);
            return;
        }
        int type = -1;
        if (t.kind == TokenKind::Keyword) type = 14;
        // A character literal is a `char`, its own token type (30).
        else if (is_character_literal(t)) type = 30;
        else if (t.kind == TokenKind::Integer || t.kind == TokenKind::Float) type = 18;
        else if (t.kind == TokenKind::String) type = 17;
        if (type >= 0)
            put(t.span, type, 0, 0);
    };
    for (const auto &t : doc.tokens) {
        if (t.parts) {
            interpolated(t);
            continue;
        }
        int type = -1;
        switch (t.kind) {
        case TokenKind::Keyword:
            type = 14;
            break;
        case TokenKind::Integer:
        case TokenKind::Float:
            type = is_character_literal(t) ? 30 : 18;
            break;
        case TokenKind::String:
            type = 17;
            break;
        case TokenKind::Symbol:
            if (t.text != "(" && t.text != ")" && t.text != "{" && t.text != "}" && t.text != "[" && t.text != "]" &&
                t.text != ";" && t.text != ",")
                type = 20;
            break;
        default:
            break;
        }
        if (type >= 0)
            put(t.span, type, 0, 0);
    }
    // The words of an import statement (Modules.md, Imports): `from`, and
    // `extensions` and `c` where they begin its source.
    std::function<void(const Declaration &)> import_words = [&](const Declaration &d) {
        for (const auto &member : d.members) import_words(member);
        if (d.import_form == Declaration::ImportForm::None) return;
        const auto end = d.span.offset + d.span.length;
        for (auto it = std::lower_bound(doc.tokens.begin(), doc.tokens.end(), d.span.offset,
                                        [](const Token &token, std::size_t offset) { return token.span.offset < offset; });
             it != doc.tokens.end() && it->span.offset < end; ++it) {
            if (it->kind != TokenKind::Identifier) continue;
            const auto next = std::next(it);
            // `from` is the word only after `*`, `}` or `extensions`; in a
            // list or after `as` it is a name.
            const auto before = it == doc.tokens.begin() ? std::string_view{} : std::string_view(std::prev(it)->text);
            const bool word = (it->text == "from" && (before == "*" || before == "}" || before == "extensions") &&
                               d.import_form != Declaration::ImportForm::Module) ||
                              (it->text == "extensions" && d.import_form == Declaration::ImportForm::Extensions &&
                               next != doc.tokens.end() && next->text == "from") ||
                              (it->text == "c" && d.import_form == Declaration::ImportForm::Header &&
                               next != doc.tokens.end() && next->text == "(");
            if (word) {
                put(it->span, 14, 0, 0);
                if (it->text != "from") break;
            }
        }
    };
    for (const auto &statement : doc.syntax.statements)
        if (statement.declaration) import_words(*statement.declaration);
    for (const auto &s : symbols)
        if (s.file == doc.path) {
            if (s.name == "value" && s.declaration == nullptr && s.selection.length != s.name.size())
                continue;
            put(s.selection, s.token_type, s.modifiers, 3);
        }
    for (const auto &r : references)
        if (r.span.file == doc.path && r.token_type == 14)
            put(r.span, 14, 0, 4);
        else if (r.span.file == doc.path)
            put(r.span, r.token_type >= 0 ? r.token_type : symbols[r.symbol].token_type,
                (symbols[r.symbol].modifiers & ~(modifier("declaration") | modifier("definition"))) |
                    (r.write ? modifier("modification") : 0),
                4);
    std::function<void(const Declaration &)> declaration;
    std::function<void(const Statement &)> statement;
    std::function<void(const Expr &)> expression;
    std::function<void(const TypeSyntax &)> type;
    type = [&](const TypeSyntax &t) {
        const auto first = std::lower_bound(doc.tokens.begin(), doc.tokens.end(), t.span.offset,
            [](const Token &token, std::size_t at) { return token.span.offset < at; });
        for (auto it = first; it != doc.tokens.end() && it->span.offset < t.span.offset + t.span.length; ++it) {
            const auto &token = *it;
            if (token.kind == TokenKind::Identifier) {
                int kind = 1;
                if (auto id = resolve_name(doc, token.text, token.span.offset)) {
                    const auto &target = symbols[*id];
                    if (target.kind == 5 || target.kind == 10 || target.kind == 11 || target.kind == 26)
                        kind = target.token_type;
                }
                put(token.span, kind, 0, 1);
            }
        }
        for (const auto &a : t.arguments)
            type(a);
        if (t.anonymous)
            declaration(*t.anonymous);
    };
    expression = [&](const Expr &e) {
        if (e.type)
            type(*e.type);
        for (const auto &t : e.type_arguments)
            type(t);
        if (e.kind == Expr::Kind::Spawn) {
            auto span = e.span;
            span.length = 5;
            put(span, 14, 0, 2);
        }
        // A copy's `with` (its first label span) and the `!` of `!is`, which
        // is one operator with its `is`, are keywords.
        if (e.kind == Expr::Kind::Copy && !e.label_spans.empty())
            put(e.label_spans.front(), 14, 0, 2);
        if (e.kind == Expr::Kind::Unary && e.is_not && !e.spelled_not && e.operator_span) {
            auto bang = *e.operator_span;
            bang.length = 1;
            put(bang, 14, 0, 2);
        }
        if (e.lambda)
            declaration(*e.lambda);
        for (const auto &operand : e.operands)
            expression(operand);
        if (e.match)
            statement(*e.match);
    };
    statement = [&](const Statement &s) {
        if (s.declaration)
            declaration(*s.declaration);
        if (s.kind == Statement::Kind::Scope || s.kind == Statement::Kind::Select ||
            s.kind == Statement::Kind::Defer || s.kind == Statement::Kind::Using ||
            s.kind == Statement::Kind::Yield || (s.kind == Statement::Kind::Do && s.keyword.length != 0) ||
            (s.kind == Statement::Kind::If && s.keyword.length != 0))
            put(s.keyword, 14, 0, 2);
        if (s.binding_type)
            type(*s.binding_type);
        // A multiple declaration's group shares one written type, copied to
        // each of its names: highlighted once.
        for (std::size_t i = 0; i < s.binding_types.size(); ++i)
            if (s.binding_types[i] && (i == 0 || !s.binding_types[i - 1] ||
                                       s.binding_types[i - 1]->span.offset != s.binding_types[i]->span.offset))
                type(*s.binding_types[i]);
        for (const auto &e : s.expressions)
            expression(e);
        for (const auto *body : {&s.body, &s.alternative, &s.initializer, &s.step})
            for (const auto &child : *body)
                statement(child);
        for (const auto &arm : s.arms) {
            if (arm.guard)
                expression(*arm.guard);
            for (const auto &child : arm.body)
                statement(child);
            if (arm.value)
                expression(*arm.value);
        }
        for (const auto &arm : s.select_arms) {
            for (const auto &child : arm.body)
                statement(child);
            if (arm.operation)
                expression(*arm.operation);
        }
    };
    declaration = [&](const Declaration &d) {
        if (d.generator && d.generator_keyword)
            put(*d.generator_keyword, 14, 0, 2);
        if (d.type)
            type(d.generator && !d.type->arguments.empty() ? d.type->arguments.front() : *d.type);
        if (d.base)
            type(*d.base);
        for (const auto &t : d.interfaces)
            type(t);
        for (const auto &g : d.generics)
            for (const auto &bound : g.bounds)
                type(bound);
        for (const auto &p : d.parameters)
            type(p.type);
        for (const auto &tag : d.tags) {
            put(tag.name_span, 21, 0, 3);
            for (const auto &argument : tag.arguments)
                if (argument.name_span)
                    put(*argument.name_span, 6, 0, 2);
        }
        for (const auto &a : d.accessors) {
            put(a.keyword, a.setter ? 23 : 22, modifier("declaration"), 5);
            for (const auto &s : a.body)
                statement(s);
            if (a.expression)
                expression(*a.expression);
        }
        for (const auto &child : d.members)
            declaration(child);
        for (const auto &child : d.overloads)
            declaration(child);
        for (const auto &s : d.body)
            statement(s);
        for (const auto &s : d.startup_blocks)
            statement(s);
        if (d.initializer)
            expression(*d.initializer);
    };
    for (const auto &s : doc.syntax.statements)
        statement(s);
    // Comments are trivia, so walk gaps between compiler tokens. String
    // contents cannot be mistaken for comments by this scan.
    std::size_t cursor = 0;
    for (const auto &token : doc.tokens) {
        const auto end = std::min(token.span.offset, doc.source.size());
        while (cursor < end) {
            if (cursor + 1 < end && doc.source[cursor] == '/' && doc.source[cursor + 1] == '/') {
                const auto begin = cursor;
                while (cursor < end && doc.source[cursor] != '\n' && doc.source[cursor] != '\r')
                    ++cursor;
                const bool documentation = begin + 2 < doc.source.size() && doc.source[begin + 2] == '/';
                Span span{doc.path, 1, 1, begin, cursor - begin};
                put(span, 16, documentation ? modifier("documentation") : 0, 0);
            } else
                ++cursor;
        }
        cursor = std::max(cursor, token.span.offset + token.span.length);
    }
    Json::Array data;
    std::int64_t previous_line = 0, previous_start = 0;
    std::size_t consumed = 0;
    for (const auto &[offset, mark] : marks) {
        if (offset < consumed)
            continue;
        const auto start = doc.position(offset),
                   end = doc.position(offset + mark.span.length);
        if (start["line"].integer() != end["line"].integer())
            continue;
        const auto line = start["line"].integer(), character = start["character"].integer(),
                   length = end["character"].integer() - character;
        if (length <= 0)
            continue;
        data.emplace_back(line - previous_line);
        data.emplace_back(line == previous_line ? character - previous_start : character);
        data.emplace_back(length);
        data.emplace_back(mark.type);
        data.emplace_back(mark.mods);
        previous_line = line;
        previous_start = character;
        consumed = offset + mark.span.length;
    }
    return Json{{"data", data}};
}

// The language words that may be written where a word is being completed,
// read from the tokens before it (docs/lang/Tooling.md, Editor tooling). A
// word is offered only where the compiler accepts a form that begins with
// it, whatever type the place expects: a declaration's modifiers where they
// apply and combine, statements at the start of a statement, `spawn` in a
// `scope` block, `break` and `continue` in a loop and `yield` in a generator,
// each of the same function, values where an expression begins, the kinds of
// declaration that the declaring word allows in an initializer outside a
// function, `derive` in a file or module and `law` in a module, the words of
// a component in a class's header, `unless` directly after `return`, `else`
// after an `if` that has none yet, and `true` and `false` in a tag's
// arguments. A list whose items are not statements or values, such as
// parameters, enum variants, a `match` or `select` body or a `with` body,
// gets no words.
// `broken` says that a string left open, which the lexer ends at the line's
// end, stands before the word: the word begins a new statement.
static std::vector<std::string_view> completion_words(const std::vector<const Token *> &preceding, bool broken,
                                                      std::string_view following,
                                                      const std::vector<const Token *> &after) {
    const auto text = [&](std::size_t index) -> std::string_view {
        work::add(work::Count::CompletionTokensRead);
        return preceding[index]->text;
    };
    const auto opener = [](std::string_view t) { return t == "(" || t == "[" || t == "{"; };
    const auto closer = [](std::string_view t) { return t == ")" || t == "]" || t == "}"; };
    // The index of the opener that the closer at `index` closes, or npos.
    const auto matching = [&](std::size_t index) {
        std::size_t depth = 0;
        for (std::size_t i = index + 1; i-- > 0;) {
            if (closer(text(i))) ++depth;
            else if (opener(text(i)) && --depth == 0) return i;
        }
        return std::string_view::npos;
    };
    // The innermost opener left open before `end`, or npos.
    const auto open_before = [&](std::size_t end) {
        std::size_t depth = 0;
        for (std::size_t i = end; i-- > 0;) {
            if (closer(text(i))) ++depth;
            else if (opener(text(i))) {
                if (depth == 0) return i;
                --depth;
            }
        }
        return std::string_view::npos;
    };
    // The word before a parenthesis at `index`, past a list `<...>` of type
    // parameters, as `class<T> (` and `func<T>(` write it.
    const auto word_before = [&](std::size_t index) -> std::string_view {
        if (index == 0) return {};
        std::size_t i = index - 1;
        if (text(i) == ">") {
            std::size_t depth = 0;
            for (std::size_t j = i + 1; j-- > 0;) {
                if (text(j) == ">") ++depth;
                else if (text(j) == "<" && --depth == 0) {
                    if (j == 0) return {};
                    i = j - 1;
                    break;
                }
            }
        }
        return text(i);
    };
    // The kind word of a declaration whose parenthesis is at `index`, past
    // a base list: `class: Shape (` and `module:Base (` are a class and a
    // module.
    const auto declaration_word = [&](std::size_t index) -> std::string_view {
        std::size_t i = index;
        while (i-- > 0) {
            const auto t = text(i);
            if (t == ">") {
                std::size_t depth = 0;
                for (std::size_t j = i + 1; j-- > 0;) {
                    if (text(j) == ">") ++depth;
                    else if (text(j) == "<" && --depth == 0) {
                        i = j;
                        break;
                    }
                }
                continue;
            }
            if (t == ":") return word_before(i);
            if (t != "." && t != "," && preceding[i]->kind != TokenKind::Identifier) break;
        }
        return word_before(index);
    };
    // Whether the `.` or `#` at `index` begins a tag: it stands where a
    // declaration may begin, perhaps after other tags.
    const auto tag_start = [&](auto &self, std::size_t index) -> bool {
        if (text(index) == "#" || index == 0) return true;
        const auto before = text(index - 1);
        if (before == ";" || before == "{" || before == "}" || before == "(") return true;
        std::size_t name = index - 1;
        if (before == ")") {
            const auto open = matching(index - 1);
            if (open == std::string_view::npos || open == 0) return false;
            name = open - 1;
        }
        if (preceding[name]->kind != TokenKind::Identifier || name == 0) return false;
        const auto mark = text(name - 1);
        return (mark == "." || mark == "#") && self(self, name - 1);
    };
    // Whether the parenthesis at `index` holds a tag's arguments, as in
    // `.Note(` or `#[A, B(`.
    const auto tag_arguments = [&](std::size_t index) {
        if (index < 2 || preceding[index - 1]->kind != TokenKind::Identifier) return false;
        const auto mark = text(index - 2);
        if (mark == "." || mark == "#") return tag_start(tag_start, index - 2);
        const auto list = open_before(index);
        return list != std::string_view::npos && list > 0 && text(list) == "[" && text(list - 1) == "#";
    };
    enum class Block { None, Statements, Loop, Function, Generator };
    // What the brace at `index` opens.
    const auto block = [&](std::size_t index) {
        if (index == 0) return Block::None;
        const auto head = text(index - 1);
        if (head == "loop" || head == "do") return Block::Loop;
        if (head == "else" || head == "scope" || head == "=>") return Block::Statements;
        // `func {` and `iterator {`: a body without parameters or result.
        if (head == "func") return Block::Function;
        if (head == "iterator") return Block::Generator;
        std::size_t close = index - 1;
        if (head != ")") {
            // `-> T {`: the result type of a function or a generator.
            close = std::string_view::npos;
            std::size_t depth = 0;
            for (std::size_t i = index; i-- > 0 && index - i < 64;) {
                const auto t = text(i);
                if (t == ">" || t == "]" || t == ")") ++depth;
                else if (t == "<" || t == "[" || t == "(") {
                    if (depth == 0) break;
                    --depth;
                } else if (depth == 0 && (t == ";" || t == "{" || t == "}" || t == "=")) break;
                if (depth == 0 && t == "->") {
                    if (i > 0 && text(i - 1) == ")") close = i - 1;
                    // `func -> T {` and `iterator -> T {`.
                    else if (i > 0 && text(i - 1) == "func") return Block::Function;
                    else if (i > 0 && text(i - 1) == "iterator") return Block::Generator;
                    break;
                }
            }
            if (close == std::string_view::npos) return Block::None;
        }
        const auto open = matching(close);
        if (open == std::string_view::npos) return Block::None;
        const auto word = word_before(open);
        if (word == "func") return Block::Function;
        if (word == "iterator") return Block::Generator;
        if (head != ")") return Block::None;
        if (word == "while" || word == "for") return Block::Loop;
        if (word == "if" || word == "scope" || word == "using" || word == "unless") return Block::Statements;
        return Block::None;
    };
    const std::size_t count = preceding.size();
    const auto container = open_before(count);
    const bool file_level = container == std::string_view::npos;
    const auto container_word = file_level ? std::string_view{} : text(container);
    auto head = file_level || container_word != "(" ? std::string_view{} : declaration_word(container);
    // The body of a class with a header, `class (x: int) (§`, holds members
    // as the body of any class does.
    if (head == ")" && container > 0) {
        const auto header_open = matching(container - 1);
        if (header_open != std::string_view::npos && declaration_word(header_open) == "class") head = "class";
    }
    // A class's first parentheses are its header when other parentheses,
    // its body, follow them: `class (§) ( )`. A header holds components,
    // written `name: T` after `export` or `let` or neither (E0202).
    bool header = false;
    if (head == "class" && container > 0 && text(container - 1) != ")") {
        std::size_t depth = 0;
        for (std::size_t i = 0; i < after.size(); ++i) {
            const auto t = after[i]->text;
            if (opener(t)) ++depth;
            else if (closer(t)) {
                if (depth == 0) {
                    header = t == ")" && i + 1 < after.size() && after[i + 1]->text == "(";
                    break;
                }
                --depth;
            }
        }
    }
    const bool members = !header && container_word == "(" &&
                         (head == "class" || head == "module" || head == "interface" || head == "singleton");
    // The function bodies and loops around the word, innermost first, up to
    // the nearest function or generator.
    bool in_loop = false, in_generator = false, in_body = false, in_scope = false, module_level = file_level;
    // Whether the function's result is a `Result`, which a `using` needs to
    // return a failed close (E0473): the type after its `->`.
    bool returns_result = false;
    const auto result_type = [&](std::size_t brace) {
        std::size_t depth = 0;
        for (std::size_t i = brace; i-- > 0 && brace - i < 64;) {
            const auto t = text(i);
            if (t == ">" || t == "]" || t == ")") ++depth;
            else if (t == "<" || t == "[" || t == "(") {
                if (depth == 0) break;
                --depth;
            } else if (depth == 0 && (t == ";" || t == "{" || t == "}" || t == "=")) break;
            if (depth == 0 && t == "->") {
                std::size_t name = i + 1;
                while (name + 2 < brace && text(name + 1) == ".") name += 2;
                return name < brace ? text(name) : std::string_view{};
            }
        }
        return std::string_view{};
    };
    if (container_word == "(" && head == "module") module_level = true;
    for (auto at = container; at != std::string_view::npos; at = open_before(at)) {
        if (text(at) != "{") continue;
        const auto kind = block(at);
        if (kind == Block::Loop) in_loop = true;
        // `spawn` starts a task in a `scope` block of the same function (E0603).
        if (at > 0 && text(at - 1) == "scope") in_scope = true;
        if (kind == Block::Function || kind == Block::Generator) {
            in_body = true;
            in_generator = kind == Block::Generator;
            returns_result = kind == Block::Function && result_type(at) == "Result";
            break;
        }
    }
    const auto statements = container_word == "{" ? block(container) : Block::None;
    const auto previous = count ? text(count - 1) : std::string_view{};
    const auto previous_kind = count ? preceding[count - 1]->kind : TokenKind::End;
    std::vector<std::string_view> words;
    // After a function's parameter list only `->`, `{` or `=>` follows: an
    // operator there, as the `-` of a `->` being typed, takes no value.
    if (count >= 2 && previous_kind == TokenKind::Symbol && previous != "{" && previous != "=>" && previous != "->" &&
        text(count - 2) == ")") {
        const auto open = matching(count - 2);
        const auto word = open == std::string_view::npos ? std::string_view{} : word_before(open);
        if (word == "func" || word == "iterator") return words;
    }
    const auto add = [&](auto... list) { (words.emplace_back(list), ...); };
    const auto add_all = [&](const auto &list) { words.insert(words.end(), list.begin(), list.end()); };
    static constexpr std::array<std::string_view, 11> values{
        "if", "match", "new", "with", "typeof", "nameof", "func", "iterator", "nil", "true", "false"};
    static constexpr std::array<std::string_view, 13> statement_words{
        "let", "const", "last", "if", "while", "loop", "do", "for", "match", "new", "with", "typeof", "nameof"};
    // Statements of a function body only (E0607, E0606, E0472).
    static constexpr std::array<std::string_view, 4> body_words{"scope", "select", "defer", "return"};
    // After a value: `else` when an `if` before it, in the same statement,
    // has none yet.
    bool after_value = !broken && ((previous_kind == TokenKind::Identifier && previous != "yield") ||
                                         previous_kind == TokenKind::Integer || previous_kind == TokenKind::Float ||
                                         previous_kind == TokenKind::String || previous == ")" || previous == "]" ||
                                         previous == "}" || previous == "true" || previous == "false" ||
                                         previous == "nil");
    // The `)` of a condition, as in `if (c)`, ends no value: an arm begins.
    if (after_value && previous == ")") {
        const auto open = matching(count - 1);
        const auto word = open == std::string_view::npos || open == 0 ? std::string_view{} : text(open - 1);
        if (word == "if" || word == "unless") {
            after_value = false;
            // An `if` statement goes on with its block; an `if` value with
            // its arm, where a value begins.
            const auto before = open > 1 ? text(open - 2) : std::string_view{};
            const bool else_block = before == "else" && open > 2 && text(open - 3) == "}";
            if (open < 2 || before == ";" || before == "{" || before == "}" || else_block) return words;
        }
    }
    // A function body in a value, as in `let g = func() { }`, ends a value
    // that its statement goes on after: no statement begins.
    bool closes_value = false;
    if (after_value && previous == "}") {
        const auto open = matching(count - 1);
        const auto kind = open == std::string_view::npos ? Block::None : block(open);
        closes_value = kind == Block::Function || kind == Block::Generator;
    }
    if (after_value) {
        std::size_t ifs = 0, elses = 0;
        for (std::size_t i = count; i-- > 0;) {
            const auto t = text(i);
            if (closer(t)) {
                i = matching(i);
                if (i == std::string_view::npos) break;
                continue;
            }
            if (opener(t) || t == ";" || t == "," || t == "=" || t == "=>" || t == "return" || t == "while" ||
                t == "for" || t == "loop" || t == "do" || t == "match" || t == "let" || t == "const")
                break;
            if (t == "if") ++ifs;
            if (t == "else") ++elses;
        }
        if (ifs > elses) add("else");
        if (previous != "}" || closes_value || (!file_level && statements == Block::None && !members)) return words;
    }
    // `import { a, b }` goes on with `from`.
    if (!broken && previous == "}") {
        const auto open = matching(count - 1);
        if (open != std::string_view::npos && open > 0 && text(open - 1) == "import") return words;
    }
    if (header) {
        if (previous == "(" || previous == ",") add("export", "let");
        else if (previous == "export") add("let");
        if (previous == "(" || previous == "," || previous == "export" || previous == "let") return words;
    }
    const bool start = broken || !count || previous == ";" || previous == "}" || (previous == "{" && statements != Block::None) ||
                       (previous == "(" && members) || (previous == "{" && file_level);
    // Where each declaration modifier is accepted (docs/lang/CoreLanguage.md,
    // Modifiers), and which modifiers already written it combines with.
    const bool in_module = head == "module", in_class = head == "class" || head == "singleton";
    const bool in_interface = head == "interface";
    std::vector<std::string_view> written;
    for (std::size_t i = count; i-- > 0 && modifier_word(text(i));) written.push_back(text(i));
    const auto conflicts = [](std::string_view a, std::string_view b) {
        const auto pair = [&](std::string_view x, std::string_view y) {
            return (a == x && b == y) || (a == y && b == x);
        };
        return a == b || pair("static", "override") || pair("static", "extension") ||
               pair("static", "synchronized") || pair("override", "extension") || pair("override", "sealed") ||
               ((a == "proof") != (b == "proof") && a != "export" && b != "export");
    };
    const auto modifier_here = [&](std::string_view word) {
        if (word == "mut") return false;
        if (std::ranges::any_of(written, [&](std::string_view w) { return conflicts(w, word); })) return false;
        if (word == "static") return head == "class" || in_interface;
        if (word == "override") return in_class || in_module;
        if (word == "sealed" || word == "synchronized") return !in_interface;
        if (word == "extension") return file_level || in_module;
        if (word == "proof") return in_module;
        return true;
    };
    const auto introducers = [&] {
        add("let");
        if (std::ranges::none_of(written, [](std::string_view w) { return w == "extension" || w == "proof"; })) {
            add("const");
            // An interface declares no `last` member (E0573).
            if (std::ranges::find(written, "override") == written.end() && !in_interface) add("last");
        }
    };
    if (start) {
        if (file_level || members) {
            introducers();
            // An import stands in a file or a module (E0704).
            if (file_level || in_module) add("import");
            for (const auto word : modifier_words)
                if (modifier_here(word)) words.push_back(word);
            if (file_level) add_all(statement_words);
        } else if (statements != Block::None) {
            add_all(statement_words);
            if (in_body) add_all(body_words);
            if (returns_result) add("using");
            if (in_scope) add("spawn");
            if (in_loop) add("break", "continue");
            if (in_generator) add("yield");
        }
        return words;
    }
    // After a modifier: the other modifiers and the words of a declaration.
    if (modifier_word(previous)) {
        if (file_level || members) {
            introducers();
            for (const auto word : modifier_words)
                if (modifier_here(word)) words.push_back(word);
        }
        return words;
    }
    // Where an expression begins. After `else` that follows a block, only
    // `if` continues the statement.
    if (previous == "else" && count > 1 && text(count - 2) == "}") {
        add("if");
        return words;
    }
    // After `.` or `?.` comes a member, and after `#` a tag's name.
    const bool member_access = previous == "." || previous == "?." || previous == "#";
    // A type argument closed by the `>` or `,` after the place, as in
    // `open<§>(1)`, begins a type: of the words only `func`, a function
    // type. Before anything else a `<` may compare, which no word here
    // is offered for.
    // The `>` that closes the type parameters of a definition, as in
    // `class<T>` or `func<T>`, is followed by its `(` or `:`, not a value.
    if (previous == ">") {
        std::size_t depth = 0;
        for (std::size_t i = count; i-- > 0;) {
            const auto t = text(i);
            if (t == ">") ++depth;
            else if (t == "<" && --depth == 0) {
                const auto word = i ? text(i - 1) : std::string_view{};
                if (word == "class" || word == "interface" || word == "record" || word == "enum" ||
                    word == "module" || word == "singleton" || word == "func" || word == "iterator")
                    return words;
                break;
            } else if (t == ";" || t == "{" || t == "}" || t == "=") break;
        }
    }
    if (previous == "<") {
        if (count >= 2 && preceding[count - 2]->kind == TokenKind::Identifier && (following == ">" || following == ","))
            add("func");
        return words;
    }
    // The iterable of `for (let x in §)` is a value.
    const bool iterable = previous == "in" && container_word == "(" && head == "for";
    // The value of a match arm, `pattern => §`, in the braces of a `match`.
    const auto match_body = [&](std::size_t brace) {
        if (brace == 0 || text(brace - 1) != ")") return false;
        const auto open = matching(brace - 1);
        return open != std::string_view::npos && open > 0 && text(open - 1) == "match";
    };
    const bool arm_value = previous == "=>" && container_word == "{" && match_body(container);
    if (!iterable && (member_access || after_value || previous == ":" || previous == "->" ||
                      (previous_kind == TokenKind::Keyword && previous != "return" && previous != "else")))
        return words;
    if (!iterable && container_word == "(" &&
        (head == "func" || head == "iterator" || head == "enum" || head == "record" || head == "law" ||
         (members && previous == "(") || head == "for" || head == "using"))
        return words;
    if (!arm_value && container_word == "{" && statements == Block::None) return words;
    // A tag's arguments are literals and names (E0910): of the words, only
    // `true` and `false`.
    if (container_word == "(" && tag_arguments(container)) {
        add("true", "false");
        return words;
    }
    // A declaration's initializer: `let name = ` or `let name: T = `, and the
    // word that declares it.
    std::string_view introducer;
    bool is_static = false;
    // A definition takes no type annotation (E0208): `let a: T = ` begins
    // a value of `T`.
    bool annotated = false;
    if (previous == "=") {
        std::size_t i = count - 1;
        while (i > 0 && !(text(i - 1) == ";" || opener(text(i - 1)) || closer(text(i - 1)))) --i;
        for (std::size_t j = i; j + 1 < count; ++j) {
            if (introducer.empty() && (text(j) == "let" || text(j) == "const" || text(j) == "last"))
                introducer = text(j);
            is_static = is_static || text(j) == "static";
            annotated = annotated || text(j) == ":";
        }
    }
    // Outside a function body, a definition's declaring word is part of its
    // kind (E0582, E0583): a `let` declares what stays open (a class, an
    // interface, a module, or a method or function in a module or class),
    // a `const` what is closed (no interface), and a `last` none of them.
    // A function or generator at file level or a static one is never
    // overridden and needs `const`.
    const bool member = !in_body && !introducer.empty();
    const bool file_function = (file_level && !in_module) || is_static;
    for (const auto word : values) {
        if ((word == "func" || word == "iterator") && member &&
            (introducer == "last" || (introducer == "let" && file_function)))
            continue;
        words.push_back(word);
    }
    if (in_scope) add("spawn");
    if (previous == "return") add("unless");
    // A codec is derived by a member of a file or module (E0579).
    // Only instance members can declare an invariant law.
    if (member && introducer != "last" && !annotated) {
        const bool open = introducer == "let";
        if (module_level) add("derive");
        add("class");
        // A module is not a static member of a class (E0501).
        if (!is_static) add("module");
        if (open) add("interface");
        else add("enum", "record");
        // A singleton is a member of a file or module, or a static class
        // member (E0511), and it is closed.
        if (!open && (module_level || is_static)) add("singleton");
    }
    if (member && !annotated && in_module) add("law");
    if (member && !annotated && !is_static && in_class) add("invariant");
    return words;
}

Json AnalysisSession::completion(const EditorDocument &doc, std::size_t offset, bool override_only) const {
    offset = std::min(offset, doc.source.size());
    Json::Array items;
    std::set<std::string> seen;
    if (override_only) {
        std::vector<std::string_view> words;
        for (const auto &token : doc.tokens)
            if (token.kind != TokenKind::End && token.span.offset + token.span.length <= offset)
                words.push_back(token.text);
        if (!after_override_modifier(words) && !after_module_export(words))
            return Json{{"isIncomplete", false}, {"items", items}};
    }
    const auto identifier = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
    };
    std::size_t start = offset;
    while (start && identifier(doc.source[start - 1])) --start;
    const auto prefix = doc.source.substr(start, offset - start);
    const auto replacement_range = doc.range(Span{doc.path, 1, 1, start, offset - start});
    const auto before = start ? doc.source.find_last_not_of(" \t\r\n", start - 1) : std::string::npos;
    const auto add = [&](std::string name, int kind, std::string detail = {}, std::string documentation = {}) {
        if (name.empty() || name == "_" || name.starts_with('$') || !name.starts_with(prefix) ||
            !seen.insert(name + detail).second) return;
        items.emplace_back(Json{{"label", name}, {"kind", kind}, {"detail", detail},
                                {"documentation", Json{{"kind", "markdown"}, {"value", documentation}}},
                                {"textEdit", Json{{"range", replacement_range}, {"newText", name}}}});
    };
    // Do not offer language words inside comment trivia or string literals.
    for (const auto &token : doc.tokens) {
        if (token.kind == TokenKind::String && offset > token.span.offset &&
            offset < token.span.offset + token.span.length)
            return Json{{"isIncomplete", false}, {"items", items}};
    }
    // The recovering lexer drops an unfinished string token. E0103 still
    // records its opening quote and the point where scanning reached the line
    // end (or EOF), including a trailing escape. Use that scanned interval;
    // the next line is ordinary code, since literals cannot cross newlines.
    for (const auto &diagnostic : doc.syntax_diagnostics) {
        if (diagnostic.code() != "E0103" || diagnostic.span.file != doc.path) continue;
        auto end = diagnostic.span.offset + diagnostic.span.length;
        for (const auto &label : diagnostic.labels())
            if (label.span.file == doc.path) end = std::max(end, label.span.offset + label.span.length);
        if (offset > diagnostic.span.offset && offset <= end)
            return Json{{"isIncomplete", false}, {"items", items}};
    }
    const auto line_start = doc.source.find_last_of("\r\n", offset ? offset - 1 : 0);
    auto comment = doc.source.find("//", line_start == std::string::npos ? 0 : line_start + 1);
    while (comment != std::string::npos && comment < offset) {
        bool in_string = false;
        for (const auto &token : doc.tokens)
            if (token.kind == TokenKind::String && comment >= token.span.offset &&
                comment < token.span.offset + token.span.length) in_string = true;
        if (!in_string) return Json{{"isIncomplete", false}, {"items", items}};
        comment = doc.source.find("//", comment + 2);
    }
    // After a leading '|' of an accessor clause, offer the clause words;
    // `||` is an operator.
    if (before != std::string::npos && doc.source[before] == '|' && (before == 0 || doc.source[before - 1] != '|')) {
        // In an interface the clause is a property requirement's bodyless
        // `| get;` or `| set;` (docs/design/Records030.md, edge case 143):
        // the innermost open '(' belongs to `interface` or `interface<T>`.
        bool requirement = false;
        int depth = 0;
        for (std::size_t i = doc.tokens.size(); i > 0;) {
            const auto &t = doc.tokens[--i];
            if (t.kind == TokenKind::End || t.span.offset >= before) continue;
            if (t.text == ")") ++depth;
            else if (t.text == "(" && depth-- == 0) {
                for (std::size_t j = i; j > 0;) {
                    const auto &word = doc.tokens[--j];
                    if (word.text == "interface") requirement = true;
                    if (requirement || word.text == "=" || word.text == ";" || word.text == "(" || word.text == ")")
                        break;
                }
                break;
            }
        }
        if (requirement) {
            add("get;", 14, "property requirement", "`| get;` requires a readable property.");
            add("set;", 14, "property requirement", "`| set;` requires an assignable property.");
        } else {
            // A clause after a member is an accessor clause; before the
            // first member there is none (class hooks were removed).
            bool accessor = false;
            int nesting = 0;
            for (std::size_t i = doc.tokens.size(); i > 0 && !accessor;) {
                const auto &t = doc.tokens[--i];
                if (t.kind == TokenKind::End || t.span.offset >= before) continue;
                if (t.text == ")" || t.text == "}" || t.text == "]") ++nesting;
                else if (t.text == "(" || t.text == "{" || t.text == "[") {
                    if (nesting-- == 0) break;
                } else if (nesting == 0 && (t.text == "let" || t.text == "const" || t.text == "last")) {
                    accessor = true;
                }
            }
            if (accessor) {
                add("get", 14, "accessor clause", "`| get: field;` runs when the field is read.");
                add("set", 14, "accessor clause", "`| set: field = value;` runs when the field is assigned.");
                add("virtual", 14, "accessor clause", "`| virtual get:` lets a subclass override the accessor.");
                add("override", 14, "accessor clause", "`| override get:` replaces the inherited one.");
            }
        }
        return Json{{"isIncomplete", false}, {"items", items}};
    }
    // After `| override` or `| virtual`, the clause's word.
    {
        std::vector<const Token *> clause;
        for (const auto &token : doc.tokens)
            if (token.kind != TokenKind::End && token.span.offset + token.span.length <= start)
                clause.push_back(&token);
        std::size_t words = 0;
        while (words < clause.size() && (clause[clause.size() - 1 - words]->text == "override" ||
                                         clause[clause.size() - 1 - words]->text == "virtual"))
            ++words;
        if (words > 0 && words < clause.size() && clause[clause.size() - 1 - words]->text == "|") {
            add("get", 14, "accessor clause", "`| " + std::string(clause.back()->text) + " get:` reads the property.");
            add("set", 14, "accessor clause", "`| " + std::string(clause.back()->text) + " set:` assigns it.");
            return Json{{"isIncomplete", false}, {"items", items}};
        }
    }
    const auto tag_open = before != std::string::npos && before > 0 && doc.source[before] == '['
                              ? doc.source.find_last_not_of(" \t\r\n", before - 1) : before;
    // Tags are completed after the '.' sigil only. The parser also records
    // the retired '#' sigil, which is E0272 and is offered no tag name.
    if (tag_open != std::string::npos && doc.source[tag_open] == '.' &&
        std::binary_search(doc.tag_sigils.begin(), doc.tag_sigils.end(), tag_open)) {
        for (const auto &tag : tag_registry()) {
            if (tag.status == TagStatus::Reserved) continue;
            add(std::string(tag.name), 14, tag_signature(tag) + " — " + std::string(tag_status_name(tag.status)),
                std::string(tag.meaning));
        }
        return Json{{"isIncomplete", false}, {"items", items}};
    }

    // Incomplete imports cannot be lowered. Enumerate actual source modules
    // using the compiler's filename convention, including unopened stdlib files.
    std::size_t qualified_start = start;
    while (qualified_start && (identifier(doc.source[qualified_start - 1]) || doc.source[qualified_start - 1] == '.'))
        --qualified_start;
    const auto qualified = doc.source.substr(qualified_start, offset - qualified_start);
    auto import_at = qualified_start ? doc.source.find_last_not_of(" \t\r\n", qualified_start - 1) : std::string::npos;
    bool importing = false;
    // The word that ends at `end` (exclusive), if it is `word` as a whole.
    const auto word_before = [&](std::size_t end, std::string_view word) {
        return end >= word.size() && doc.source.substr(end - word.size(), word.size()) == word &&
               (end == word.size() || !identifier(doc.source[end - word.size() - 1]));
    };
    if (import_at != std::string::npos && import_at + 1 < qualified_start) {
        // An import statement: the path after `import`, or after `from` in
        // `import * from`, `import { ... } from` and `import extensions from`
        // (Modules.md, Imports).
        if (word_before(import_at + 1, "import")) {
            importing = true;
        } else if (word_before(import_at + 1, "from")) {
            auto before = doc.source.find_last_not_of(" \t\r\n", import_at - 4);
            if (before != std::string::npos && doc.source[before] == '}') {
                const auto open = doc.source.rfind('{', before);
                before = open == std::string::npos || open == 0 ? std::string::npos
                                                                : doc.source.find_last_not_of(" \t\r\n", open - 1);
                importing = before != std::string::npos && word_before(before + 1, "import");
            } else if (before != std::string::npos && doc.source[before] == '*') {
                const auto keyword = before == 0 ? std::string::npos
                                                 : doc.source.find_last_not_of(" \t\r\n", before - 1);
                importing = keyword != std::string::npos && word_before(keyword + 1, "import");
            } else if (before != std::string::npos && word_before(before + 1, "extensions")) {
                const auto keyword = before < 10 ? std::string::npos
                                                 : doc.source.find_last_not_of(" \t\r\n", before - 10);
                importing = keyword != std::string::npos && word_before(keyword + 1, "import");
            }
        }
    }
    const auto pascal = [](std::string_view text) {
        std::string name;
        bool upper = true;
        for (const char c : text) {
            if (c == '-') { upper = true; continue; }
            name += upper ? static_cast<char>(std::toupper(static_cast<unsigned char>(c))) : c;
            upper = false;
        }
        return name;
    };
    if (importing) {
        const auto dot = qualified.find_last_of('.');
        const auto parent = dot == std::string::npos ? std::string{} : qualified.substr(0, dot + 1);
        std::set<std::string> modules;
        if (std::string_view("Std").starts_with(qualified)) modules.insert("Std");
        const auto enumerate = [&](const fs::path &directory, bool standard) {
            std::error_code error;
            if (!fs::is_directory(directory, error)) return;
            for (fs::recursive_directory_iterator it(directory, fs::directory_options::skip_permission_denied, error), end;
                 !error && it != end; it.increment(error)) {
                const auto filename = it->path().filename().string();
                if (it->is_directory(error) && (filename.starts_with('.') || filename == "node_modules" ||
                    filename == "third_party" || filename == "dist" || filename == "out" ||
                    filename == "worktrees" || filename == "build" ||
                    filename.starts_with("build-") || filename.starts_with("cmake-build-"))) {
                    it.disable_recursion_pending();
                    continue;
                }
                if (!it->is_regular_file(error) || it->path().extension() != ".nra") continue;
                const auto relative = it->path().lexically_relative(directory);
                std::string name = standard ? "Std" : "";
                for (auto part = relative.begin(); part != relative.end(); ++part)
                    name += (name.empty() ? "" : ".") + pascal(std::next(part) == relative.end()
                                                                 ? part->stem().string() : part->string());
                if ((name == "Std" || name.starts_with("Std.")) != standard) continue;
                if (!doc.library && (name.ends_with(".Internal") || name.find(".Internal.") != std::string::npos)) continue;
                if (module_path(name) != (standard ? fs::path("std") / relative : relative)) continue;
                modules.insert(std::move(name));
            }
        };
        if (qualified.empty() || qualified == "Std" || qualified.starts_with("Std."))
            enumerate(library / "std", true);
        if (!qualified.starts_with("Std.")) {
            enumerate(fs::path(doc.path).parent_path(), false);
            for (const auto &directory : source_roots) enumerate(directory, false);
            for (const auto &[path, open_doc] : documents) {
                if (!open_doc.open || open_doc.library) continue;
                for (const auto &statement : open_doc.syntax.statements)
                    if (statement.declaration && statement.declaration->kind == Declaration::Kind::Module)
                        modules.insert(statement.declaration->name);
            }
        }
        for (const auto &name : modules) {
            if (!name.starts_with(qualified)) continue;
            auto component = name.substr(parent.size());
            component = component.substr(0, component.find('.'));
            add(component, 9, "module " + parent + component);
        }
        return Json{{"isIncomplete", false}, {"items", items}};
    }

    struct Target {
        const Declaration *declaration{};
        const EditorDocument *document{};
        const Declaration *owner{};
        const TypeSyntax *annotation{};
        bool instance{};
    };
    const auto exported = [](Target target) {
        return target.declaration->exported || (target.owner &&
               (target.owner->kind == Declaration::Kind::Interface || target.owner->kind == Declaration::Kind::Enum));
    };
    std::map<std::string, EditorDocument> loaded;
    const auto find_declaration = [&](const EditorDocument &context, std::string_view name, std::size_t at) {
        Target result;
        std::size_t scope_size = std::numeric_limits<std::size_t>::max();
        std::function<void(const std::vector<Statement> &, const Span &)> statements;
        std::function<void(const Declaration &, const Span &)> declaration;
        declaration = [&](const Declaration &candidate, const Span &scope) {
            if (candidate.name == name && contains(scope, at) && scope.length <= scope_size &&
                (candidate.kind != Declaration::Kind::Binding || !candidate.name_span || candidate.name_span->offset <= at)) {
                result = {&candidate, &context};
                scope_size = scope.length;
            }
            if (!contains(candidate.span, at)) return;
            for (const auto &parameter : candidate.parameters)
                if (parameter.name == name && candidate.span.length <= scope_size) {
                    result = {nullptr, &context, &candidate, &parameter.type, true};
                    scope_size = candidate.span.length;
                }
            for (const auto &member : candidate.members) declaration(member, candidate.span);
            statements(candidate.body, candidate.span);
        };
        // docs/design/Expressions030.md, Narrowing: `x is name: T` in an `if`
        // condition binds `name` as a constant of type T within the `if`.
        std::function<void(const Expr &, const Span &)> narrowings;
        narrowings = [&](const Expr &value, const Span &scope) {
            if (value.kind == Expr::Kind::TypeTest && value.binding == name && value.narrowing && value.type &&
                contains(scope, at) && value.narrowing->offset <= at && scope.length <= scope_size) {
                result = {nullptr, &context, nullptr, &*value.type, false};
                scope_size = scope.length;
            }
            for (const auto &operand : value.operands) narrowings(operand, scope);
        };
        statements = [&](const std::vector<Statement> &body, const Span &scope) {
            for (const auto &statement : body) {
                if (statement.kind == Statement::Kind::If && statement.constant_bindings)
                    for (const auto &condition : statement.expressions) narrowings(condition, statement.span);
                if (statement.declaration) declaration(*statement.declaration, scope);
                const auto nested = statement.kind == Statement::Kind::Block ? statement.span : scope;
                if (statement.kind == Statement::Kind::If)
                    statements(statement.initializer, initializer_scope(statement, nested));
                statements(statement.body, initialized_branch_scope(statement, statement.body, context.tokens, nested));
                statements(statement.alternative,
                           initialized_branch_scope(statement, statement.alternative, context.tokens, nested));
            }
        };
        statements(context.syntax.statements, Span{context.path, 1, 1, 0, context.source.size()});
        return result;
    };
    const auto imported = [&](std::string_view name, const EditorDocument &context) {
        Target result;
        if (name.ends_with(".*")) return result;
        if (!context.library && (name.ends_with(".Internal") || name.find(".Internal.") != std::string::npos)) return result;
        std::vector<fs::path> paths;
        if (name.starts_with("Std.")) paths.push_back(library / module_path(name));
        else {
            paths.push_back(fs::path(context.path).parent_path() / module_path(name));
            for (const auto &directory : source_roots) paths.push_back(directory / module_path(name));
        }
        for (auto path : paths) {
            std::error_code error;
            path = fs::weakly_canonical(path, error);
            if (error) continue;
            const auto key = path.generic_string();
            const EditorDocument *source = nullptr;
            if (const auto found = documents.find(key); found != documents.end()) source = &found->second;
            else if (const auto found = loaded.find(key); found != loaded.end()) source = &found->second;
            else if (fs::is_regular_file(path, error)) {
                try {
                    EditorDocument next;
                    next.path = key;
                    next.set_text(read_text(path), false);
                    next.library = name.starts_with("Std.");
                    next.tokens = lex_recovering(next.source, key, next.syntax_diagnostics);
                    next.syntax = parse_recovering(next.tokens, next.syntax_diagnostics);
                    source = &loaded.emplace(key, std::move(next)).first->second;
                } catch (const std::exception &) { continue; }
            }
            if (!source) continue;
            const auto separator = name.find_last_of('.');
            const auto component = name.substr(separator == std::string_view::npos ? 0 : separator + 1);
            for (const auto &statement : source->syntax.statements)
                if (statement.declaration && statement.declaration->kind == Declaration::Kind::Module &&
                    statement.declaration->name == component)
                    return Target{statement.declaration.get(), source};
        }
        return result;
    };
    // The modules an import statement's path names: one, or each under a
    // `.*` prefix.
    const auto modules_of = [&](const std::string &name) {
        std::vector<Target> modules;
        if (name.ends_with(".*")) {
            const auto prefix_name = name.substr(0, name.size() - 2);
            auto relative = module_path(prefix_name);
            relative.replace_extension();
            std::vector<fs::path> directories;
            if (name.starts_with("Std.")) directories.push_back(library / relative);
            else {
                directories.push_back(fs::path(doc.path).parent_path() / relative);
                for (const auto &directory : source_roots) directories.push_back(directory / relative);
            }
            std::set<std::string> names;
            for (const auto &directory : directories) {
                std::error_code error;
                for (fs::directory_iterator it(directory, error), end; !error && it != end; it.increment(error))
                    if (it->is_regular_file(error) && it->path().extension() == ".nra") {
                        const auto module = prefix_name + "." + pascal(it->path().stem().string());
                        if (module_path(module) == relative / it->path().filename()) names.insert(module);
                    }
            }
            for (const auto &module : names) modules.push_back(imported(module, doc));
        } else modules.push_back(imported(name, doc));
        return modules;
    };
    std::function<Target(Target, unsigned)> nominal;
    std::function<Target(const EditorDocument &, std::string_view, std::size_t, unsigned)> resolve;
    // An anonymous record type, `record (x: int)`, has its fields as members.
    std::deque<Declaration> anonymous_records;
    const auto anonymous_record = [&](const TypeSyntax &type, const EditorDocument *document) {
        auto &record = anonymous_records.emplace_back();
        record.kind = Declaration::Kind::Class;
        record.span = type.span;
        record.exported = true;
        for (std::size_t i = 0; i < type.record_fields->size() && i < type.arguments.size(); ++i) {
            const auto &field = (*type.record_fields)[i];
            Declaration member{};
            member.kind = Declaration::Kind::Binding;
            member.span = field.name_span;
            member.name_span = field.name_span;
            member.name = field.name;
            member.exported = true;
            member.constant = member.last = true;
            member.type = type.arguments[i];
            record.members.push_back(std::move(member));
        }
        return Target{&record, document, nullptr, nullptr, true};
    };
    std::function<std::vector<Target>(Target, unsigned)> members;
    members = [&](Target target, unsigned depth) {
        std::vector<Target> result;
        if (!target.declaration || depth > 32) return result;
        for (const auto &member : target.declaration->members)
            result.push_back({&member, target.document, target.declaration});
        const auto inherit = [&](const TypeSyntax &type) {
            auto base = resolve(*target.document, type.name, type.span.offset, depth + 1);
            auto inherited = members(base, depth + 1);
            for (const auto &item : inherited)
                if (exported(item) && !(item.declaration->static_member && item.owner &&
                    item.owner->kind == Declaration::Kind::Interface) &&
                    std::none_of(result.begin(), result.end(), [&](const Target &own) {
                    return own.declaration->name == item.declaration->name;
                })) result.push_back(item);
        };
        if (target.declaration->base) inherit(*target.declaration->base);
        for (const auto &interface : target.declaration->interfaces) inherit(interface);
        return result;
    };
    resolve = [&](const EditorDocument &context, std::string_view name, std::size_t at, unsigned depth) -> Target {
        if (depth > 32 || name.empty()) return {};
        const auto dot = name.find('.');
        auto target = nominal(find_declaration(context, name.substr(0, dot), at), depth + 1);
        if (dot == std::string_view::npos) return target;
        name.remove_prefix(dot + 1);
        while (target.declaration && !name.empty()) {
            const auto end = name.find('.');
            const auto component = name.substr(0, end);
            const auto children = members(target, depth + 1);
            const auto found = std::find_if(children.begin(), children.end(), [&](const Target &item) {
                return item.declaration->name == component && (exported(item) ||
                    (target.document->path == context.path && contains(target.declaration->span, at)));
            });
            if (found == children.end()) return {};
            target = nominal(*found, depth + 1);
            if (end == std::string_view::npos) return target;
            name.remove_prefix(end + 1);
        }
        return target;
    };
    nominal = [&](Target target, unsigned depth) -> Target {
        if (depth > 32) return {};
        if (target.annotation) {
            if (target.annotation->anonymous)
                return Target{target.annotation->anonymous.get(), target.document, nullptr, nullptr, true};
            if (target.annotation->record_fields) return anonymous_record(*target.annotation, target.document);
            auto type = resolve(*target.document, target.annotation->name, target.annotation->span.offset, depth + 1);
            type.instance = true;
            return type;
        }
        if (!target.declaration) return {};
        const auto &declaration = *target.declaration;
        if (declaration.kind != Declaration::Kind::Binding) return target;
        if (declaration.initializer && declaration.initializer->kind == Expr::Kind::Import)
            return imported(declaration.initializer->text, *target.document);
        if (declaration.type) {
            if (declaration.type->anonymous)
                return Target{declaration.type->anonymous.get(), target.document, nullptr, nullptr, true};
            if (declaration.type->record_fields) return anonymous_record(*declaration.type, target.document);
            auto type = resolve(*target.document, declaration.type->name, declaration.type->span.offset, depth + 1);
            type.instance = true;
            return type;
        }
        if (declaration.initializer) {
            const auto &value = *declaration.initializer;
            if (value.kind == Expr::Kind::Name)
                return resolve(*target.document, value.text, value.span.offset, depth + 1);
            if (value.kind == Expr::Kind::New && value.type) {
                auto type = resolve(*target.document, value.type->name, value.type->span.offset, depth + 1);
                type.instance = true;
                return type;
            }
        }
        return target;
    };
    Target enclosing;
    for (const auto &symbol : symbols)
        if (symbol.file == doc.path && symbol.declaration && contains(symbol.span, offset) &&
            (symbol.kind == 2 || symbol.kind == 5 || symbol.kind == 11) &&
            (!enclosing.declaration || symbol.span.length < enclosing.declaration->span.length))
            enclosing = {symbol.declaration, &doc};
    // Token context distinguishes declaration modifiers from ordinary members.
    std::vector<const Token *> preceding;
    for (const auto &token : doc.tokens)
        if (token.kind != TokenKind::End && token.span.offset + token.span.length <= start)
            preceding.push_back(&token);
    const auto text_before = [&](std::size_t reverse) -> std::string_view {
        return preceding.size() > reverse ? preceding[preceding.size() - 1 - reverse]->text : std::string_view{};
    };
    const bool modifier_context = text_before(0) == "." && (text_before(1) == "let" || text_before(1) == "const");
    if (modifier_context) return Json{{"isIncomplete", false}, {"items", items}};
    std::vector<std::string_view> head;
    for (const auto *token : preceding) head.push_back(token->text);
    const bool overriding = after_override_modifier(head);
    const bool fulfilling = !overriding && after_module_export(head) && enclosing.declaration &&
        enclosing.declaration->kind == Declaration::Kind::Module && enclosing.declaration->base;
    if (override_only && !overriding && !fulfilling) return Json{{"isIncomplete", false}, {"items", items}};
    // `label` is the name the declaration has here, when an import gives it
    // another.
    const auto add_declaration = [&](Target target, std::string label = {}) {
        const auto &declaration = *target.declaration;
        if (!doc.library && target.document->library && std::any_of(declaration.tags.begin(), declaration.tags.end(),
            [](const TagSyntax &tag) { return tag.name == "Internal"; })) return;
        const auto kind = declaration.kind == Declaration::Kind::Function ? 3 :
                          declaration.kind == Declaration::Kind::Class ? 7 :
                          declaration.kind == Declaration::Kind::Interface ? 8 :
                          declaration.kind == Declaration::Kind::Module ? 9 :
                          declaration.kind == Declaration::Kind::Enum ? 13 : 6;
        add(label.empty() ? declaration.name : std::move(label), kind, signature(declaration),
            declaration.documentation ? documentation_markdown(declaration.documentation->text) : "");
    };
    // In the braces of `import { A, B as C } from M;` (Modules.md, Imports),
    // the exports of M that the list does not name yet; after `as`, a new
    // name, so nothing. Without the path after the braces, nothing either.
    {
        std::size_t open = preceding.size();
        while (open > 0 && (preceding[open - 1]->kind == TokenKind::Identifier || preceding[open - 1]->text == "," ||
                            preceding[open - 1]->text == "as"))
            --open;
        if (open > 1 && preceding[open - 1]->text == "{" && preceding[open - 2]->text == "import") {
            if (text_before(0) == "as") return Json{{"isIncomplete", false}, {"items", items}};
            std::set<std::string> listed;
            const auto list = [&](const Token &token, const Token *previous) {
                if (token.kind == TokenKind::Identifier && (!previous || previous->text != "as"))
                    listed.insert(token.text);
            };
            for (std::size_t i = open; i < preceding.size(); ++i)
                list(*preceding[i], i > open ? preceding[i - 1] : nullptr);
            auto next = std::lower_bound(doc.tokens.begin(), doc.tokens.end(), offset,
                [](const Token &token, std::size_t at) { return token.span.offset + token.span.length <= at; });
            const Token *previous = preceding.size() > open ? preceding.back() : nullptr;
            // The word being written is not yet a listed name.
            if (next != doc.tokens.end() && next->span.offset < offset) previous = &*next++;
            for (; next != doc.tokens.end() && (next->kind == TokenKind::Identifier || next->text == "," ||
                                                 next->text == "as"); ++next) {
                list(*next, previous);
                previous = &*next;
            }
            std::string path;
            if (next != doc.tokens.end() && next->text == "}" && ++next != doc.tokens.end() && next->text == "from")
                for (++next; next != doc.tokens.end() && (next->kind == TokenKind::Identifier || next->text == "." ||
                                                          next->text == "*"); ++next)
                    path += next->text;
            if (!path.empty() && !path.ends_with('.'))
                for (const auto &module : modules_of(path))
                    for (const auto &candidate : members(module, 0))
                        if (exported(candidate) && !listed.contains(candidate.declaration->name))
                            add_declaration(candidate);
            return Json{{"isIncomplete", false}, {"items", items}};
        }
    }
    if (overriding || fulfilling) {
        if (enclosing.declaration) {
            const auto &container = *enclosing.declaration;
            auto inherited = members(enclosing, 0);
            for (const auto &target : inherited) {
                const auto &candidate = *target.declaration;
                // A new nominal definition has a new type identity, so it
                // cannot replace its inherited namesake. Binding aliases can
                // preserve that identity and remain valid override candidates.
                if ((candidate.kind != Declaration::Kind::Binding && candidate.kind != Declaration::Kind::Function) ||
                    !exported(target) || candidate.static_member || !candidate.generics.empty() ||
                    !candidate.overloads.empty() || candidate.name == "init" || candidate.name == "deinit" ||
                    std::any_of(container.members.begin(), container.members.end(), [&](const Declaration &own) {
                        return own.name == candidate.name;
                    })) continue;
                const bool function = candidate.kind == Declaration::Kind::Function;
                if (container.kind == Declaration::Kind::Module) {
                    // A requirement is fulfilled by a plain export. Only an
                    // inherited implementation declared with let is replaceable.
                    const bool required = function ? !candidate.has_body && !candidate.host_binding &&
                        !candidate.kernel_binding && !candidate.scheduler_binding :
                        candidate.constant && !candidate.last && !candidate.initializer;
                    if (fulfilling != required || (overriding && candidate.constant)) continue;
                    if (fulfilling && (candidate.comptime != (head.back() == "comptime") ||
                                       (!function && head.back() == "let"))) continue;
                } else if (function && candidate.constant && !candidate.last) continue;
                // An interface's requirement is implemented without
                // `override`, in a class, a module or an extending interface
                // alike: the word on it is E0591 (docs/lang/Polymorphism.md,
                // Interfaces).
                if (target.owner && target.owner->kind == Declaration::Kind::Interface) continue;
                // In a class, a field is overridden only through a virtual
                // accessor (docs/design/Records030.md, Virtual accessors).
                if (container.kind == Declaration::Kind::Class && candidate.kind != Declaration::Kind::Function &&
                    !(target.owner && target.owner->kind == Declaration::Kind::Class &&
                      std::ranges::any_of(candidate.accessors, [](const AccessorClause &clause) {
                          return std::ranges::any_of(clause.dispatch_words, [](const auto &word) {
                              return word.first == "virtual" || word.first == "override";
                          });
                      }))) continue;
                add_declaration(target);
            }
            if (container.kind == Declaration::Kind::Class)
                for (const auto &[name, detail] : {
                    std::pair{"equals", "equals(other: class) -> bool"},
                    std::pair{"hash_code", "hash_code() -> uint32"},
                    std::pair{"to_string", "to_string() -> string"}}) {
                    if (std::none_of(inherited.begin(), inherited.end(), [&](const Target &candidate) {
                        return candidate.declaration->name == name;
                    })) add(name, 3, detail);
                }
        }
        return Json{{"isIncomplete", false}, {"items", items}};
    }
    const bool member = before != std::string::npos && doc.source[before] == '.';
    // After `?.` (docs/design/Matching030.md) the receiver ends before the '?'.
    const auto receiver_end = [&](std::size_t dot) {
        if (dot && doc.source[dot - 1] == '?') --dot;
        while (dot && std::isspace(static_cast<unsigned char>(doc.source[dot - 1]))) --dot;
        return dot;
    };
    // The extension functions this file enables whose receiver parameter
    // takes the value's type, with the set that enables them
    // (docs/design/Calls030.md, Extension sets).
    const auto add_extensions = [&] {
        if (!member || !program) return;
        std::size_t begin = receiver_end(before);
        while (begin && identifier(doc.source[begin - 1])) --begin;
        const auto *receiver = symbol_at(doc, begin);
        const auto value_kind = receiver && receiver->compiler_id != no_symbol
            ? program->symbols[receiver->compiler_id].kind : SymbolKind::File;
        if (value_kind == SymbolKind::Local || value_kind == SymbolKind::Parameter || value_kind == SymbolKind::Field ||
            value_kind == SymbolKind::Global) {
            const auto &type = program->symbols[receiver->compiler_id].type;
            std::map<SymbolId, std::string> sets;
            for (const auto &item : symbols)
                if (item.file == doc.path && item.declaration && item.declaration->extension_set &&
                    item.compiler_id != no_symbol)
                    sets.emplace(program->symbols[item.compiler_id].type.symbol, "set '" + item.name + "'");
            for (SymbolId id = 0; id < program->symbols.size(); ++id) {
                const auto &function = program->symbols[id];
                if (function.kind != SymbolKind::Function || function.parameters.empty() ||
                    !has_attribute(function, AttributeId::FunctionExtension))
                    continue;
                auto set = sets.find(function.owner);
                const bool own = function.span.file == doc.path;
                if (set == sets.end() && !own)
                    continue;
                if (!own && !function.exported)
                    continue;
                auto first = program->symbols[function.parameters.front()].type;
                const bool accepts = first == type || (first.kind == TypeKind::Object && type.kind == TypeKind::Object &&
                    std::ranges::any_of(nominal_views(*program, type),
                                        [&](const IrType &view) { return view.symbol == first.symbol; })) ||
                    (first.kind == type.kind && first.symbol == type.symbol && !first.arguments.empty());
                if (!accepts)
                    continue;
                std::string detail = function.name + "(";
                for (std::size_t p = 1; p < function.parameters.size(); ++p) {
                    const auto &parameter = program->symbols[function.parameters[p]];
                    detail += (p > 1 ? ", " : "") + parameter.name + ": " + type_text(parameter.type);
                }
                add(function.name, 2, detail + ") -> " + type_text(function.type) + " — extension, " +
                                          (own ? std::string("declared in this file") : set->second));
            }
        }
    };
    // At the start of an argument, the parameters a label may name, before
    // the values (docs/design/Calls030.md, Named arguments).
    if (!member && before != std::string::npos && (doc.source[before] == '(' || doc.source[before] == ',')) {
        int depth = 0;
        std::optional<std::size_t> open;
        std::set<std::string> named;
        for (std::size_t i = doc.tokens.size(); i > 0;) {
            --i;
            const auto &t = doc.tokens[i];
            if (t.span.offset >= start)
                continue;
            if (t.text == ")" || t.text == "]" || t.text == "}")
                ++depth;
            else if (t.text == "(" || t.text == "[" || t.text == "{") {
                if (depth) {
                    --depth;
                    continue;
                }
                if (t.text == "(")
                    open = i;
                break;
            } else if (!depth && t.text == ":" && i > 0 && doc.tokens[i - 1].kind == TokenKind::Identifier &&
                       (i < 2 || doc.tokens[i - 2].text == "," || doc.tokens[i - 2].text == "(")) {
                named.insert(doc.tokens[i - 1].text);
            }
        }
        if (open && *open > 0 && doc.tokens[*open - 1].kind == TokenKind::Identifier) {
            if (const auto *callee = symbol_at(doc, doc.tokens[*open - 1].span.offset);
                callee && callee->declaration && callee->declaration->kind == Declaration::Kind::Function &&
                std::none_of(callee->declaration->parameters.begin(), callee->declaration->parameters.end(),
                             [](const Parameter &p) { return p.variadic; })) {
                for (const auto &parameter : callee->declaration->parameters) {
                    if (named.contains(parameter.name) || !parameter.name.starts_with(prefix))
                        continue;
                    const auto label = parameter.name + ":";
                    if (!seen.insert(label).second)
                        continue;
                    items.emplace_back(Json{{"label", label}, {"kind", 5},
                                            {"detail", parameter.name + ": " + syntax_type(parameter.type)},
                                            {"sortText", "0" + parameter.name},
                                            {"textEdit", Json{{"range", replacement_range},
                                                              {"newText", parameter.name + ": "}}}});
                }
            }
        }
    }
    // Inside the braces of a copy, `with(source) { `, the fields of the
    // source's record that are not replaced yet, also while the copy is
    // unfinished (docs/design/Records030.md, Language server; edge case 57).
    if (!member && before != std::string::npos && (doc.source[before] == '{' || doc.source[before] == ',')) {
        int depth = 0;
        std::optional<std::size_t> brace;
        std::set<std::string> written;
        for (std::size_t i = doc.tokens.size(); i > 0;) {
            const auto &t = doc.tokens[--i];
            if (t.kind == TokenKind::End || t.span.offset >= start)
                continue;
            if (t.text == ")" || t.text == "]" || t.text == "}")
                ++depth;
            else if (t.text == "(" || t.text == "[" || t.text == "{") {
                if (depth) {
                    --depth;
                    continue;
                }
                if (t.text == "{")
                    brace = i;
                break;
            } else if (!depth && t.text == ":" && i > 1 && doc.tokens[i - 1].kind == TokenKind::Identifier &&
                       (doc.tokens[i - 2].text == "," || doc.tokens[i - 2].text == "{"))
                written.insert(doc.tokens[i - 1].text);
        }
        // The '(' that matches the ')' before the brace, after `with`.
        std::optional<std::size_t> open;
        if (brace && *brace > 0 && doc.tokens[*brace - 1].text == ")") {
            int nested = 0;
            for (std::size_t j = *brace - 1; j > 0;) {
                const auto &t = doc.tokens[--j];
                if (t.text == ")")
                    ++nested;
                else if (t.text == "(" && nested-- == 0) {
                    if (j >= 1 && doc.tokens[j - 1].text == "with")
                        open = j;
                    break;
                }
            }
        }
        std::string record_name;
        if (open && *open + 3 == *brace && doc.tokens[*open + 1].kind == TokenKind::Identifier) {
            // A name: its declared or inferred type, else the type written
            // after it in a parameter or binding of the buffer.
            const auto &name = doc.tokens[*open + 1];
            if (const auto *source = symbol_at(doc, name.span.offset)) {
                if (program && source->compiler_id != no_symbol) {
                    const auto &type = program->symbols[source->compiler_id].type;
                    if ((type.kind == TypeKind::Object || type.kind == TypeKind::Record) && type.symbol != no_symbol)
                        record_name = program->symbols[type.symbol].name;
                }
                if (record_name.empty())
                    record_name = source->type_name;
            }
            for (std::size_t j = 0; record_name.empty() && j + 2 < *open; ++j) {
                if (doc.tokens[j].text == name.text && doc.tokens[j + 1].text == ":" &&
                    doc.tokens[j + 2].kind == TokenKind::Identifier)
                    record_name = doc.tokens[j + 2].text;
            }
        } else if (open && *open + 3 < *brace && doc.tokens[*open + 1].text == "new" &&
                   doc.tokens[*open + 2].kind == TokenKind::Identifier) {
            record_name = doc.tokens[*open + 2].text;
        }
        if (const auto dot = record_name.rfind('.'); dot != std::string::npos)
            record_name.erase(0, dot + 1);
        if (open && !record_name.empty()) {
            for (const auto &candidate : symbols) {
                if (candidate.name != record_name || !candidate.declaration || !candidate.declaration->record)
                    continue;
                for (const auto &field : candidate.declaration->members) {
                    if (field.kind != Declaration::Kind::Binding || field.static_member || written.contains(field.name) ||
                        !field.name.starts_with(prefix) || !seen.insert(field.name + ":").second)
                        continue;
                    items.emplace_back(Json{{"label", field.name + ":"}, {"kind", 5},
                                            {"detail", field.name + ": " + (field.type ? syntax_type(*field.type) : "")},
                                            {"sortText", "0" + field.name},
                                            {"textEdit", Json{{"range", replacement_range},
                                                              {"newText", field.name + ": "}}}});
                }
                break;
            }
            return Json{{"isIncomplete", false}, {"items", items}};
        }
    }
    if (member) {
        std::size_t end = receiver_end(before);
        std::size_t begin = end;
        while (begin && (identifier(doc.source[begin - 1]) || doc.source[begin - 1] == '.')) --begin;
        const auto receiver_name = std::string_view(doc.source).substr(begin, end - begin);
        const auto canonical = [](std::string name) {
            if (name == "int") return std::string("int32");
            if (name == "byte") return std::string("uint8");
            if (name == "float") return std::string("float32");
            return name;
        };
        // These are the primitive_wrapper contracts in lowering.cpp. Source
        // declarations supply the available functions and their documentation;
        // a value consumes the first parameter as its receiver.
        const std::map<std::string, std::string> wrappers{
            {"bool", "Bool"}, {"string", "String"}, {"int8", "Int8"}, {"int16", "Int16"},
            {"int32", "Int32"}, {"int64", "Int64"}, {"uint8", "UInt8"}, {"uint16", "UInt16"},
            {"uint32", "UInt32"}, {"uint64", "UInt64"}, {"float16", "Float16"},
            {"bfloat16", "BFloat16"}, {"float32", "Float32"}, {"float64", "Float64"},
            {"char", "Character"}};
        struct ValueType { TypeSyntax syntax; bool value{true}; };
        std::function<std::optional<ValueType>(const Expr &, const EditorDocument &, unsigned)> expression_type;
        std::function<std::optional<ValueType>(Target, unsigned)> declared_type;
        declared_type = [&](Target candidate, unsigned depth) -> std::optional<ValueType> {
            if (depth > 32) return {};
            if (candidate.annotation) return ValueType{*candidate.annotation};
            if (!candidate.declaration) return {};
            if (candidate.declaration->kind != Declaration::Kind::Binding) return {};
            if (candidate.declaration->type) return ValueType{*candidate.declaration->type};
            if (candidate.declaration->initializer)
                return expression_type(*candidate.declaration->initializer, *candidate.document, depth + 1);
            return {};
        };
        expression_type = [&](const Expr &value, const EditorDocument &context, unsigned depth) -> std::optional<ValueType> {
            if (depth > 32) return {};
            if (value.kind == Expr::Kind::Name) {
                const auto candidate = find_declaration(context, value.text, value.span.offset);
                if (!candidate.declaration && !candidate.annotation && wrappers.contains(canonical(value.text))) {
                    TypeSyntax type;
                    type.name = canonical(value.text);
                    return ValueType{std::move(type), false};
                }
                return declared_type(candidate, depth + 1);
            }
            if (value.kind == Expr::Kind::Cast && value.type) return ValueType{*value.type};
            if (value.kind == Expr::Kind::Unary && value.operands.size() == 1)
                return expression_type(value.operands.front(), context, depth + 1);
            TypeSyntax type;
            switch (value.kind) {
            case Expr::Kind::Integer:
                type.name = value.literal_type.empty() ? (value.character ? "char" : "int32") : value.literal_type;
                break;
            case Expr::Kind::Float:
                type.name = value.literal_type.empty() ? "float64" : value.literal_type;
                break;
            case Expr::Kind::String: type.name = "string"; break;
            case Expr::Kind::Boolean: type.name = "bool"; break;
            case Expr::Kind::Collection: {
                if (value.operands.empty()) return {};
                if (value.parenthesized_tuple) {
                    // `(a, b)` is a tuple (Types.md, Tuples).
                    type.name = "[tuple]";
                    for (const auto &item : value.operands) {
                        auto part = expression_type(item, context, depth + 1);
                        if (!part) return {};
                        type.arguments.push_back(std::move(part->syntax));
                    }
                    break;
                }
                auto element = expression_type(value.operands.front(), context, depth + 1);
                if (!element) return {};
                for (const auto &item : value.operands) {
                    const auto next = expression_type(item, context, depth + 1);
                    if (!next || syntax_type(next->syntax) != syntax_type(element->syntax)) return {};
                }
                element->syntax.suffixes.push_back(TypeSuffix::Array);
                return element;
            }
            default: return {};
            }
            return ValueType{std::move(type)};
        };
        // The path of a mapping in a derivation's braces,
        // `derive G<T> { field Q.| }` or `{ variant E.| }`: the fields of a
        // record, the variants of an enum, or the named payload fields of a
        // variant (docs/design/Records030.md, Derivation).
        {
            std::optional<std::size_t> head;
            for (std::size_t i = doc.tokens.size(); i > 0;) {
                const auto &t = doc.tokens[--i];
                if (t.kind == TokenKind::End || t.span.offset >= begin) continue;
                head = i;
                break;
            }
            const auto word = head ? doc.tokens[*head].text : std::string_view{};
            bool deriving = false;
            if (word == "field" || word == "variant") {
                int depth = 0;
                for (std::size_t i = *head; i > 0;) {
                    const auto &t = doc.tokens[--i];
                    if (t.text == "}" || t.text == ")") ++depth;
                    else if (t.text == "(") --depth;
                    else if (t.text == "{") {
                        if (depth-- > 0) continue;
                        // The braces belong to `derive G<...>`.
                        for (std::size_t j = i; j > 0;) {
                            const auto &before_brace = doc.tokens[--j];
                            if (before_brace.text == "derive") { deriving = true; break; }
                            if (before_brace.text == ";" || before_brace.text == "{" || before_brace.text == "}" ||
                                before_brace.text == "(" || before_brace.text == ")") break;
                        }
                        break;
                    }
                }
            }
            if (deriving) {
                const auto dot = receiver_name.rfind('.');
                auto shape = resolve(doc, receiver_name, begin, 0);
                const Declaration *variant = nullptr;
                if (!shape.declaration && dot != std::string_view::npos) {
                    // `Enum.Variant.`: the variant is a member of the enum.
                    const auto owner = resolve(doc, receiver_name.substr(0, dot), begin, 0);
                    if (owner.declaration && owner.declaration->kind == Declaration::Kind::Enum)
                        for (const auto &item : owner.declaration->members)
                            if (item.name == receiver_name.substr(dot + 1)) variant = &item;
                } else if (shape.declaration && shape.owner && shape.owner->kind == Declaration::Kind::Enum) {
                    variant = shape.declaration;
                }
                if (variant) {
                    if (word == "field" && variant->named_payload)
                        for (const auto &parameter : variant->parameters)
                            add(parameter.name, 5, parameter.name + ": " + syntax_type(parameter.type));
                } else if (shape.declaration && shape.declaration->kind == Declaration::Kind::Enum) {
                    for (const auto &item : shape.declaration->members)
                        if (word == "variant" || item.named_payload) add(item.name, 20, "variant " + item.name);
                } else if (shape.declaration && shape.declaration->kind == Declaration::Kind::Class && word == "field") {
                    for (const auto &item : shape.declaration->members)
                        if (item.kind == Declaration::Kind::Binding && !item.static_member)
                            add(item.name, 5, item.name + (item.type ? ": " + syntax_type(*item.type) : std::string()));
                }
                return Json{{"isIncomplete", false}, {"items", items}};
            }
        }
        // `T.` for a type parameter `T` in scope: the static requirements of
        // its bounds (docs/design/Records030.md, Static interface requirements).
        if (!receiver_name.empty() && receiver_name.find('.') == std::string_view::npos) {
            const GenericParameter *generic = nullptr;
            const EditorDocument *generic_document = &doc;
            std::size_t narrowest = std::numeric_limits<std::size_t>::max();
            std::function<void(const std::vector<Statement> &)> walk;
            std::function<void(const Declaration &)> visit = [&](const Declaration &candidate) {
                if (!contains(candidate.span, begin)) return;
                for (const auto &parameter : candidate.generics)
                    if (parameter.name == receiver_name && candidate.span.length <= narrowest) {
                        generic = &parameter;
                        narrowest = candidate.span.length;
                    }
                for (const auto &item : candidate.members) visit(item);
                walk(candidate.body);
            };
            walk = [&](const std::vector<Statement> &body) {
                for (const auto &statement : body) {
                    if (statement.declaration) visit(*statement.declaration);
                    walk(statement.body);
                    walk(statement.alternative);
                }
            };
            walk(doc.syntax.statements);
            if (generic) {
                for (const auto &bound : generic->bounds) {
                    const auto interface = resolve(*generic_document, bound.name, bound.span.offset, 0);
                    if (!interface.declaration || interface.declaration->kind != Declaration::Kind::Interface) continue;
                    for (const auto &candidate : members(interface, 0))
                        if (candidate.declaration->static_member) add_declaration(candidate);
                }
                return Json{{"isIncomplete", false}, {"items", items}};
            }
        }
        auto type = declared_type(find_declaration(doc, receiver_name, begin), 0);
        if (!type && wrappers.contains(canonical(std::string(receiver_name)))) {
            TypeSyntax syntax;
            syntax.name = canonical(std::string(receiver_name));
            type = ValueType{std::move(syntax), false};
        }
        // A member of an optional is read through `?.` or after a test, not
        // offered on the optional itself.
        if (type && (type->syntax.suffixes.empty() || type->syntax.suffixes.back() != TypeSuffix::Optional)) {
            const auto name = canonical(type->syntax.name);
            const bool collection = !type->syntax.suffixes.empty();
            const auto wrapper = wrappers.find(name);
            if (collection || wrapper != wrappers.end()) {
                // Composite intrinsic operations are available only when the
                // element itself supports value members (aggregate.hpp).
                bool value_members = wrapper != wrappers.end();
                if (collection && !value_members) {
                    const auto element = resolve(doc, type->syntax.name, begin, 0);
                    value_members = element.declaration && (element.declaration->kind == Declaration::Kind::Class ||
                        element.declaration->kind == Declaration::Kind::Interface ||
                        (element.declaration->kind == Declaration::Kind::Enum && std::none_of(
                            element.declaration->members.begin(), element.declaration->members.end(),
                            [](const Declaration &variant) { return !variant.parameters.empty(); })));
                }
                if (type->value && value_members) {
                    add("equals", 3, "equals(other: " + syntax_type(type->syntax) + ") -> bool");
                    add("hash_code", 3, "hash_code() -> uint32");
                    add("to_string", 3, "to_string() -> string");
                }
                if (collection) {
                    add("length", 10, "length: int32");
                    if (type->syntax.suffixes.back() == TypeSuffix::List) {
                        auto element = type->syntax;
                        element.suffixes.pop_back();
                        if (!element.suffix_spans.empty()) element.suffix_spans.pop_back();
                        add("version", 10, "version: uint64");
                        add("append", 3, "append(value: " + syntax_type(element) + ") -> void");
                        add("remove_at", 3, "remove_at(index: int32) -> void");
                    }
                } else {
                    if (type->value && name == "string") {
                        add("byte_length", 10, "byte_length: int32");
                        add("byte_at", 3, "byte_at(index: int32) -> uint8");
                        add("slice", 3, "slice(start: int32, end: int32) -> string");
                    }
                    if (type->value && (name.starts_with("float") || name == "bfloat16"))
                        add("to_bits", 3, "to_bits() -> uint" + std::string(name == "bfloat16" ? "16" : name.substr(5)));
                    const auto companion = imported("Std.Core." + wrapper->second, doc);
                    for (const auto &candidate : members(companion, 0)) {
                        if (!exported(candidate) || candidate.declaration->kind != Declaration::Kind::Function) continue;
                        // A member is the signature of an `or func` group whose first
                        // parameter is the receiver's type, which need not be the first.
                        const Declaration *chosen = candidate.declaration;
                        if (type->value)
                            for (const auto &overload : candidate.declaration->overloads)
                                if (!overload.parameters.empty() && overload.parameters.front().type.suffixes.empty() &&
                                    canonical(overload.parameters.front().type.name) == name &&
                                    (chosen->parameters.empty() ||
                                     canonical(chosen->parameters.front().type.name) != name)) chosen = &overload;
                        const auto &method = *chosen;
                        const auto &member = candidate.declaration->name;
                        const auto &documentation = method.documentation ? method.documentation
                            : candidate.declaration->documentation;
                        if (type->value && (method.parameters.empty() || !method.parameters.front().type.suffixes.empty() ||
                            canonical(method.parameters.front().type.name) != name || method.parameters.front().variadic ||
                            member == "equals" || member == "hash_code" || member == "to_string" ||
                            member == "to_bits" || member == "byte_at" || member == "slice")) continue;
                        Declaration signature_source{};
                        signature_source.kind = Declaration::Kind::Function;
                        signature_source.name = member;
                        signature_source.exported = candidate.declaration->exported;
                        signature_source.type = method.type;
                        signature_source.parameters = method.parameters;
                        if (type->value) signature_source.parameters.erase(signature_source.parameters.begin());
                        add(member, 3, signature(signature_source), documentation
                            ? documentation_markdown(documentation->text) : "");
                    }
                }
                add_extensions();
                return Json{{"isIncomplete", false}, {"items", items}};
            }
        }
        const auto target = resolve(doc, receiver_name, begin, 0);
        if (target.declaration && target.declaration->kind != Declaration::Kind::Binding) {
            const auto children = members(target, 0);
            for (const auto &candidate : children)
                if ((target.declaration->kind != Declaration::Kind::Class ||
                    (candidate.declaration->name != "init" && candidate.declaration->name != "deinit" &&
                     (target.instance || target.declaration->singleton || candidate.declaration->static_member))) &&
                    (target.declaration->kind != Declaration::Kind::Interface ||
                     candidate.declaration->static_member != target.instance) &&
                    (exported(candidate) || (candidate.document->path == doc.path &&
                    contains(target.declaration->span, offset)))) add_declaration(candidate);
            if (target.declaration->kind == Declaration::Kind::Class && (target.instance || target.declaration->singleton))
                for (const auto &[name, detail] : {
                    std::pair{"equals", "equals(other: class) -> bool"},
                    std::pair{"hash_code", "hash_code() -> uint32"},
                    std::pair{"to_string", "to_string() -> string"}}) {
                    if (std::none_of(children.begin(), children.end(), [&](const Target &candidate) {
                        return candidate.declaration->name == name;
                    })) add(name, 3, detail);
                }
            return Json{{"isIncomplete", false}, {"items", items}};
        }
    }
    std::optional<SymbolId> owner;
    if (member && program) {
        std::size_t begin = receiver_end(before);
        while (begin && identifier(doc.source[begin - 1])) --begin;
        if (const auto *receiver = symbol_at(doc, begin); receiver && receiver->compiler_id != no_symbol) {
            const auto &target = program->symbols[receiver->compiler_id];
            if (target.kind == SymbolKind::Module || target.kind == SymbolKind::Class ||
                target.kind == SymbolKind::Interface || target.kind == SymbolKind::Enum) owner = receiver->compiler_id;
            else if (target.type.symbol != no_symbol) owner = target.type.symbol;
            else if (target.base != no_symbol) owner = target.base;
        }
    }
    for (const auto &symbol : symbols) {
        if (member) {
            if (!owner || !program || symbol.compiler_id == no_symbol) continue;
            const auto &candidate = program->symbols[symbol.compiler_id];
            bool owned = candidate.owner == *owner;
            if (!owned && candidate.owner != no_symbol && is_static_scope(program->symbols[candidate.owner]))
                owned = program->symbols[candidate.owner].owner == *owner;
            if (!owned || !candidate.exported) continue;
        } else if (symbol.file != doc.path || !contains(symbol.scope, offset) ||
                   (symbol.kind == 13 && symbol.token_type != 6 && symbol.selection.offset > offset)) continue;
        add(symbol.name, symbol.kind == 12 || symbol.kind == 6 ? 3 : symbol.kind == 5 ? 7 :
                         symbol.kind == 11 ? 8 : symbol.kind == 2 ? 9 : symbol.kind == 10 ? 13 :
                         symbol.kind == 22 ? 20 : symbol.kind == 7 || symbol.kind == 8 ? 10 : 6,
            symbol.detail, symbol.documentation);
        if (!items.empty() && items.back()["label"].string() == symbol.name &&
            (symbol.modifiers & modifier("deprecated"))) items.back()["tags"] = Json::Array{1};
    }
    add_extensions();
    if (!member) {
        // Promoted imports contribute unqualified names. Local declarations win;
        // ambiguous exports from two modules do not form usable suggestions.
        std::map<std::string, std::pair<std::size_t, std::vector<Target>>> promoted;
        for (const auto &symbol : symbols) {
            if (symbol.file != doc.path || !symbol.declaration ||
                (!symbol.declaration->promote_import &&
                 symbol.declaration->import_form != Declaration::ImportForm::Items) ||
                !contains(symbol.scope, offset) || !symbol.declaration->initializer) continue;
            const auto &listed = symbol.declaration->import_items;
            const auto modules = modules_of(symbol.declaration->initializer->text);
            for (const auto &module : modules)
                for (const auto &candidate : members(module, 0)) {
                    if (!exported(candidate)) continue;
                    // `import { A, B as C } from M;` binds the names it
                    // lists, C for B; an alias is a symbol of this file too.
                    std::vector<std::string> names;
                    if (symbol.declaration->promote_import) names.push_back(candidate.declaration->name);
                    for (const auto &item : listed)
                        if (item.name == candidate.declaration->name) names.push_back(item.alias);
                    for (const auto &name : names) {
                    auto [entry, inserted] = promoted.try_emplace(name,
                                                                symbol.scope.length, std::vector<Target>{});
                    if (symbol.scope.length < entry->second.first) entry->second = {symbol.scope.length, {}};
                    auto &candidates = entry->second.second;
                    if (symbol.scope.length == entry->second.first && std::none_of(candidates.begin(), candidates.end(),
                        [&](const Target &old) { return old.declaration == candidate.declaration; }))
                        candidates.push_back(candidate);
                    }
                }
        }
        for (const auto &[name, entry] : promoted) {
            const auto &candidates = entry.second;
            if (candidates.size() != 1 || resolve_name(doc, name, offset)) continue;
            add_declaration(candidates.front(), name);
        }
        // The words that may be written here (completion_words). Retired
        // words, such as `not` and `promote`, are never offered: they are
        // E0277 and E0275.
        // A string left open is no token: the lexer reports it and reads on
        // at the next line. A quote between the last token and the word,
        // outside a line comment, is one.
        bool broken = false;
        {
            const auto from = preceding.empty() ? 0 : preceding.back()->span.offset + preceding.back()->span.length;
            bool comment = false;
            for (auto at = from; at < start && !broken; ++at) {
                const char c = doc.source[at];
                if (c == '\n' || c == '\r') comment = false;
                else if (!comment && c == '/' && at + 1 < start && doc.source[at + 1] == '/') comment = true;
                else if (!comment && c == '"') broken = true;
            }
        }
        // Inside an operator, as between the `-` and `>` of `->`, no word
        // begins.
        const bool inside = std::ranges::any_of(doc.tokens, [&](const Token &token) {
            return token.kind != TokenKind::End && token.kind != TokenKind::Identifier && token.span.offset < start &&
                   token.span.offset + token.span.length > start;
        });
        if (!inside)
        {
            // The tokens after the place, past the word being typed.
            std::vector<const Token *> after;
            for (const auto &token : doc.tokens)
                if (token.kind != TokenKind::End && token.span.offset >= offset &&
                    !(token.span.offset == start && token.kind == TokenKind::Identifier))
                    after.push_back(&token);
            const std::string_view following = after.empty() ? std::string_view{} : after.front()->text;
            for (const auto word : completion_words(preceding, broken, following, after)) add(std::string(word), 14);
        }
    }
    return Json{{"isIncomplete", false}, {"items", items}};
}

Json AnalysisSession::document_symbols(const EditorDocument &doc) const {
    std::map<std::size_t, std::vector<std::size_t>> children;
    const auto visible = [&](const EditorSymbol &symbol) {
        return symbol.file == doc.path && !symbol.name.empty() && !symbol.name.starts_with('$') &&
               !(symbol.name == "value" && symbol.selection.length != 5) &&
               !(symbol.name == "instance" && symbol.selection.length != 8);
    };
    for (std::size_t i = 0; i < symbols.size(); ++i) {
        const auto &s = symbols[i];
        if (!visible(s)) continue;
        auto parent = s.parent;
        // Anonymous functions have no outline name, but their named locals
        // still belong under the nearest named declaration.
        while (parent != none && !visible(symbols[parent])) parent = symbols[parent].parent;
        children[parent].push_back(i);
    }
    // Startup blocks (Modules.md, Startup blocks) have no symbol of their
    // own: the outline lists each as `static scope`, under its module or at
    // the top of the file, in source order with the declarations.
    std::map<std::size_t, std::vector<const Statement *>> startup;
    for (const auto &statement : doc.syntax.statements)
        if (statement.startup)
            startup[none].push_back(&statement);
    for (std::size_t i = 0; i < symbols.size(); ++i)
        if (symbols[i].file == doc.path && symbols[i].declaration)
            for (const auto &block : symbols[i].declaration->startup_blocks)
                startup[i].push_back(&block);
    const auto startup_item = [&](const Statement &block) {
        return Json{{"name", "static scope"},
                    {"detail", ""},
                    {"kind", 12},
                    {"range", doc.range(block.span)},
                    {"selectionRange", doc.range(block.keyword)}};
    };
    const auto with_startup = [&](std::size_t parent, std::vector<std::pair<std::size_t, Json>> entries) {
        for (const auto *block : startup[parent])
            entries.emplace_back(block->span.offset, startup_item(*block));
        std::stable_sort(entries.begin(), entries.end(),
                         [](const auto &a, const auto &b) { return a.first < b.first; });
        Json::Array result;
        for (auto &entry : entries)
            result.push_back(std::move(entry.second));
        return result;
    };
    std::function<Json(std::size_t)> item = [&](std::size_t index) {
        const auto &s = symbols[index];
        std::vector<std::pair<std::size_t, Json>> entries;
        for (auto child : children[index])
            entries.emplace_back(std::min(symbols[child].span.offset, symbols[child].selection.offset), item(child));
        auto nested = with_startup(index, std::move(entries));
        auto full = s.span;
        const auto begin = std::min(full.offset, s.selection.offset);
        const auto end = std::max(full.offset + full.length, s.selection.offset + s.selection.length);
        full.offset = begin;
        full.length = end - begin;
        Json result{{"name", s.name},
                    {"detail", s.detail},
                    {"kind", s.kind},
                    {"range", doc.range(full)},
                    {"selectionRange", doc.range(s.selection)}};
        if (!nested.empty())
            result["children"] = nested;
        if (s.modifiers & modifier("deprecated"))
            result["tags"] = Json::Array{1};
        return result;
    };
    std::vector<std::pair<std::size_t, Json>> entries;
    for (auto index : children[none])
        entries.emplace_back(std::min(symbols[index].span.offset, symbols[index].selection.offset), item(index));
    return with_startup(none, std::move(entries));
}
Json AnalysisSession::entries() const {
    Json::Array result;
    if (!program)
        return result;
    std::set<SymbolId> requirements;
    for (SymbolId i = 0; i < program->symbols.size(); ++i) {
        const auto &s = program->symbols[i];
        if (s.kind != SymbolKind::Function || s.name != "main" || s.owner == no_symbol)
            continue;
        const auto &owner = program->symbols[s.owner];
        if (owner.kind != SymbolKind::Module || owner.name != "Entry" || owner.owner == no_symbol)
            continue;
        const auto &parent = program->symbols[owner.owner];
        if (parent.name == "Program" && parent.owner != no_symbol &&
            program->symbols[parent.owner].library_path == "std/program.nra")
            requirements.insert(i);
    }
    for (const auto &symbol : symbols) {
        if (symbol.compiler_id == no_symbol)
            continue;
        const auto &s = program->symbols[symbol.compiler_id];
        if (s.kind != SymbolKind::Function || !s.has_body)
            continue;
        bool entry = false;
        std::set<SymbolId> visited;
        for (auto base = s.overrides; base != no_symbol && visited.insert(base).second;
             base = program->symbols[base].overrides)
            if (requirements.contains(base)) {
                entry = true;
                break;
            }
        if (entry)
            result.emplace_back(Json{{"name", symbol.qualified},
                                     {"uri", location(symbol.selection)["uri"]},
                                     {"range", location(symbol.selection)["range"]},
                                     {"kind", "application"}});
    }
    return result;
}
Json AnalysisSession::code_lenses(const EditorDocument &doc) const {
    Json::Array result;
    const auto discovered = entries();
    for (const auto &entry : discovered.items())
        if (entry["uri"].string() == doc.uri)
            for (const auto &[title, command] :
                 {std::pair{"Run", "neura.run"}, {"Build", "neura.build"}, {"Debug", "neura.debug"}})
                result.emplace_back(Json{
                    {"range", entry["range"]},
                    {"command", Json{{"title", title}, {"command", command}, {"arguments", Json::Array{doc.uri}}}}});
    bool test = false;
    for (const auto &s : symbols) {
        const auto *d = s.declaration;
        if (s.file != doc.path || !d || d->kind != Declaration::Kind::Function || !d->exported ||
            !d->name.starts_with("test_") || !d->parameters.empty() || !d->generics.empty() || !d->has_body ||
            (d->type && d->type->name != "void"))
            continue;
        if (s.parent == none || symbols[s.parent].kind != 2 || !symbols[s.parent].declaration ||
            !symbols[s.parent].declaration->generics.empty())
            continue;
        test = true;
    }
    if (test)
        result.emplace_back(
            Json{{"range",
                  Json{{"start", Json{{"line", 0}, {"character", 0}}}, {"end", Json{{"line", 0}, {"character", 0}}}}},
                 {"command",
                  Json{{"title", "Run Tests"}, {"command", "neura.testFile"}, {"arguments", Json::Array{doc.uri}}}}});
    return result;
}
Json AnalysisSession::inlay_hints(const EditorDocument &doc, const Json &range, InlayOptions options) const {
    Json::Array result;
    const auto begin = source_offset(doc.source, range["start"]), end = source_offset(doc.source, range["end"]);
    for (const auto &s : symbols) {
        if (!options.types || s.file != doc.path || s.selection.offset < begin || s.selection.offset > end ||
            !s.declaration || s.declaration->kind != Declaration::Kind::Binding || s.declaration->type ||
            s.compiler_id == no_symbol || s.type_name.empty() || s.type_name == "?" || s.type_name == "void")
            continue;
        const auto &type = program->symbols[s.compiler_id].type;
        if (type.kind == TypeKind::Callable || type.kind == TypeKind::Module)
            continue;
        result.emplace_back(Json{{"position", doc.position(s.selection.offset + s.selection.length)},
                                 {"label", ": " + s.type_name},
                                 {"kind", 1},
                                 {"paddingLeft", false},
                                 {"tooltip", "Inferred by the Neura compiler"}});
    }
    if (options.accessors) {
        std::map<std::size_t, unsigned> roles;
        for (const auto &reference : references)
            if (reference.span.file == doc.path && reference.span.offset >= begin && reference.span.offset <= end &&
                (reference.token_type == 24 || reference.token_type == 25))
                roles[reference.span.offset + reference.span.length] |= reference.token_type == 24 ? 1u : 2u;
        for (const auto &[offset, role] : roles)
            result.emplace_back(
                Json{{"position", doc.position(offset)},
                     {"label", role == 3   ? " (get, set)"
                               : role == 1 ? " (get)"
                                           : " (set)"},
                     {"kind", 1},
                     {"tooltip",
                      "Compiler-resolved accessor invocation; direct backing storage access has no accessor hint."}});
    }
    if (options.parameter_names && program) {
        std::vector<const Expr *> calls;
        std::function<void(const Expr &)> expression;
        std::function<void(const Statement &)> statement;
        std::function<void(const Declaration &)> declaration;
        expression = [&](const Expr &item) {
            if (item.kind == Expr::Kind::Call)
                calls.push_back(&item);
            for (const auto &child : item.operands)
                expression(child);
            if (item.lambda)
                declaration(*item.lambda);
            if (item.match)
                statement(*item.match);
        };
        statement = [&](const Statement &item) {
            if (item.declaration)
                declaration(*item.declaration);
            for (const auto &child : item.expressions)
                expression(child);
            for (const auto *body : {&item.body, &item.alternative, &item.initializer, &item.step})
                for (const auto &child : *body)
                    statement(child);
            for (const auto &arm : item.arms) {
                if (arm.guard)
                    expression(*arm.guard);
                for (const auto &child : arm.body)
                    statement(child);
                if (arm.value)
                    expression(*arm.value);
            }
            for (const auto &arm : item.select_arms) {
                for (const auto &child : arm.body)
                    statement(child);
                if (arm.operation)
                    expression(*arm.operation);
            }
        };
        declaration = [&](const Declaration &item) {
            for (const auto &child : item.members)
                declaration(child);
            for (const auto &child : item.overloads)
                declaration(child);
            for (const auto &child : item.body)
                statement(child);
            for (const auto &child : item.startup_blocks)
                statement(child);
            for (const auto &accessor : item.accessors) {
                for (const auto &child : accessor.body)
                    statement(child);
                if (accessor.expression)
                    expression(*accessor.expression);
            }
            if (item.initializer)
                expression(*item.initializer);
        };
        for (const auto &item : doc.syntax.statements)
            statement(item);
        for (const auto *call : calls) {
            if (call->operands.empty() || !call->open)
                continue;
            const EditorSymbol *callee = nullptr;
            std::size_t best = 0;
            for (const auto &reference : references) {
                if (reference.span.file != doc.path || reference.span.offset < call->span.offset ||
                    reference.span.offset >= call->open->offset)
                    continue;
                // An import alias calls the export it names.
                const auto &candidate = symbols[reference.symbol].imported < symbols.size()
                    ? symbols[symbols[reference.symbol].imported] : symbols[reference.symbol];
                if (candidate.compiler_id != no_symbol &&
                    program->symbols[candidate.compiler_id].kind == SymbolKind::Function &&
                    (!callee || reference.span.offset >= best)) {
                    callee = &candidate;
                    best = reference.span.offset;
                }
            }
            if (!callee)
                continue;
            const auto &function = program->symbols[callee->compiler_id];
            const auto count = call->operands.size() - 1;
            // A receiver passed as the first argument (a primitive companion or
            // an extension call) fills a parameter that the call does not
            // write. With defaults or labels the count does not tell, so only
            // an extension call skips it (docs/design/Calls030.md).
            const bool defaults = std::any_of(function.parameters.begin(), function.parameters.end(), [&](SymbolId p) {
                return has_attribute(program->symbols[p], AttributeId::ParameterDefault) ||
                       has_attribute(program->symbols[p], AttributeId::ParameterDefaultVariant);
            });
            const auto skip = defaults || !call->labels.empty()
                ? (has_attribute(function, AttributeId::FunctionExtension) &&
                   call->operands.front().kind == Expr::Kind::Member ? 1U : 0U)
                : function.parameters.size() > count ? function.parameters.size() - count : 0;
            for (std::size_t i = 0; i < count && i + skip < function.parameters.size(); ++i) {
                const auto &argument = call->operands[i + 1];
                const auto &parameter = program->symbols[function.parameters[i + skip]];
                if (!call->labels.empty() && !call->labels[i + 1].empty())
                    break;
                if (argument.span.offset < begin || argument.span.offset > end || parameter.name.empty() ||
                    parameter.name.starts_with('$') ||
                    (argument.kind == Expr::Kind::Name && argument.text == parameter.name))
                    continue;
                result.emplace_back(Json{{"position", doc.position(argument.span.offset)},
                                         {"label", parameter.name + ":"},
                                         {"kind", 2},
                                         {"paddingRight", true},
                                         {"tooltip", callee->detail}});
            }
        }
    }
    if (options.captures && program) {
        std::function<void(const IrNode &)> visit = [&](const IrNode &node) {
            if (node.op == IrOp::MakeClosure && node.span.file == doc.path && node.span.offset >= begin &&
                node.span.offset <= end && !node.operands.empty()) {
                std::set<std::string> names;
                std::function<void(const IrNode &)> capture = [&](const IrNode &item) {
                    if (item.symbol < program->symbols.size()) {
                        const auto &name = program->symbols[item.symbol].name;
                        if (!name.empty() && !name.starts_with('$'))
                            names.insert(name);
                    }
                    for (const auto &child : item.operands)
                        capture(child);
                };
                for (const auto &input : node.operands)
                    capture(input);
                if (!names.empty()) {
                    std::string label = " captures: ";
                    for (const auto &name : names) {
                        if (label != " captures: ")
                            label += ", ";
                        label += name;
                    }
                    result.emplace_back(Json{{"position", doc.position(node.span.offset)},
                                             {"label", label + " "},
                                             {"kind", 1},
                                             {"tooltip", "Values captured by this closure, resolved by the compiler"}});
                }
            }
            for (const auto *body : {&node.operands, &node.body, &node.alternative})
                for (const auto &child : *body)
                    visit(child);
        };
        for (const auto &body : program->bodies)
            for (const auto &node : body.instructions)
                visit(node);
    }
    return result;
}
Json AnalysisSession::signature_help(const EditorDocument &doc, std::size_t offset) const {
    int depth = 0, argument = 0;
    std::optional<std::size_t> open;
    // The token that begins the argument at the cursor, after its comma.
    std::optional<std::size_t> argument_start;
    for (std::size_t i = doc.tokens.size(); i > 0;) {
        --i;
        const auto &t = doc.tokens[i];
        if (t.span.offset >= offset)
            continue;
        if (t.text == ")" || t.text == "]" || t.text == "}")
            ++depth;
        else if (t.text == "(" || t.text == "[" || t.text == "{") {
            if (depth)
                --depth;
            else if (t.text == "(") {
                open = i;
                break;
            } else
                return Json{};
        } else if (t.text == "," && !depth) {
            ++argument;
            if (!argument_start)
                argument_start = i + 1;
        }
    }
    if (!open || !*open)
        return Json{};
    // A named argument, `label: value`, marks the parameter of its label
    // (docs/design/Calls030.md); one being written marks it too.
    std::optional<std::string> label;
    if (const auto start = argument_start.value_or(*open + 1);
        start + 1 < doc.tokens.size() && doc.tokens[start].kind == TokenKind::Identifier &&
        doc.tokens[start + 1].text == ":" && doc.tokens[start + 1].span.offset < offset)
        label = doc.tokens[start].text;
    std::size_t callee = *open - 1;
    if (doc.tokens[callee].text == ">") {
        int generic = 1;
        while (callee && generic) {
            --callee;
            if (doc.tokens[callee].text == ">")
                ++generic;
            else if (doc.tokens[callee].text == "<")
                --generic;
        }
        if (callee)
            --callee;
    }
    const auto *selected = symbol_at(doc, doc.tokens[callee].span.offset);
    if (!selected)
        return Json{};
    // An import alias calls the export it names.
    if (selected->imported < symbols.size())
        selected = &symbols[selected->imported];
    Json::Array signatures;
    for (const auto &s : symbols) {
        if (s.name != selected->name || s.parent != selected->parent || !s.declaration ||
            s.declaration->kind != Declaration::Kind::Function)
            continue;
        Json::Array params;
        int active = std::min(argument, static_cast<int>(s.declaration->parameters.size()
                                                             ? s.declaration->parameters.size() - 1 : 0));
        const IrSymbol *compiled = program && s.compiler_id != no_symbol && s.compiler_id < program->symbols.size()
            ? &program->symbols[s.compiler_id] : nullptr;
        for (std::size_t i = 0; i < s.declaration->parameters.size(); ++i) {
            const auto &p = s.declaration->parameters[i];
            auto text = p.name + ": " + syntax_type(p.type);
            if (compiled && i < compiled->parameters.size())
                if (const auto value = default_text(*program, program->symbols[compiled->parameters[i]]); !value.empty())
                    text += " = " + value;
            params.emplace_back(Json{{"label", text}});
            if (label && p.name == *label)
                active = static_cast<int>(i);
        }
        signatures.emplace_back(
            Json{{"label", s.detail},
                 {"documentation", Json{{"kind", "markdown"}, {"value", s.documentation}}},
                 {"parameters", params},
                 {"activeParameter", active}});
    }
    if (signatures.empty())
        return Json{};
    const int active = signatures.front()["activeParameter"].is_null() ? argument
        : static_cast<int>(signatures.front()["activeParameter"].number());
    return Json{{"signatures", signatures}, {"activeSignature", 0}, {"activeParameter", active}};
}
Json AnalysisSession::workspace_edit(const std::vector<DiagnosticEdit> &edits) const {
    std::map<std::string, Json::Array> by_file;
    for (const auto &edit : edits) {
        auto doc = documents.find(edit.span.file);
        if (doc == documents.end() || doc->second.library)
            continue;
        by_file[edit.span.file].emplace_back(
            Json{{"range", doc->second.range(edit.span)}, {"newText", doc->second.editor_text(edit.replacement)}});
    }
    Json::Array changes;
    for (const auto &[path, file_edits] : by_file) {
        const auto &doc = documents.at(path);
        Json version = doc.open ? Json{doc.version} : Json{};
        changes.emplace_back(
            Json{{"textDocument", Json{{"uri", doc.uri}, {"version", version}}}, {"edits", file_edits}});
    }
    return Json{{"documentChanges", changes}};
}
Json AnalysisSession::code_actions(const EditorDocument &doc, const Json &params) const {
    Json::Array result;
    const auto begin = source_offset(doc.source, params["range"]["start"]),
               end = source_offset(doc.source, params["range"]["end"]);
    std::vector<DiagnosticEdit> all;
    for (const auto &d : diagnostics) {
        if (d.span.file != doc.path || !d.data())
            continue;
        if (!d.code().empty() && d.span.offset <= end && d.span.offset + d.span.length >= begin) {
            const auto title = "Explain " + std::string(d.code());
            result.emplace_back(Json{{"title", title}, {"kind", "quickfix"},
                                     {"command", Json{{"title", title}, {"command", "neura.explainDiagnostic"},
                                                       {"arguments", Json::Array{std::string(d.code())}}}}});
        }
        for (const auto &suggestion : d.data()->suggestions) {
            bool applicable = true;
            for (const auto &edit : suggestion.edits) {
                auto target = documents.find(edit.span.file);
                if (target == documents.end() || target->second.library)
                    applicable = false;
            }
            if (!applicable)
                continue;
            if (d.span.offset <= end && d.span.offset + d.span.length >= begin)
                result.emplace_back(Json{{"title", suggestion.message},
                                         {"kind", "quickfix"},
                                         {"isPreferred", suggestion.applicability == Applicability::MachineApplicable},
                                         {"edit", workspace_edit(suggestion.edits)}});
            if (suggestion.applicability == Applicability::MachineApplicable)
                all.insert(all.end(), suggestion.edits.begin(), suggestion.edits.end());
        }
    }
    if (!all.empty()) {
        std::sort(all.begin(), all.end(), [](const auto &a, const auto &b) {
            return std::tie(a.span.file, a.span.offset) < std::tie(b.span.file, b.span.offset);
        });
        bool overlap = false;
        for (std::size_t i = 1; i < all.size(); ++i)
            if (all[i - 1].span.file == all[i].span.file &&
                all[i - 1].span.offset + all[i - 1].span.length > all[i].span.offset)
                overlap = true;
        if (!overlap)
            result.emplace_back(Json{{"title", "Fix all automatically applicable Neura diagnostics"},
                                     {"kind", "source.fixAll.neura"},
                                     {"edit", workspace_edit(all)}});
    }
    const auto *symbol = symbol_at(doc, begin);
    if (symbol && symbol->declaration && !symbol->declaration->documentation) {
        const auto &d = *symbol->declaration;
        std::string comment = "/// @brief " + d.name + ".\n";
        for (const auto &g : d.generics)
            comment += "/// @tparam " + g.name + " \n";
        for (const auto &p : d.parameters)
            comment += "/// @param " + p.name + " \n";
        if (d.kind == Declaration::Kind::Function && d.type && d.type->name != "void")
            comment += "/// @return \n";
        auto insertion = d.span;
        for (const auto &tag : d.tags)
            if (tag.span.offset < insertion.offset)
                insertion = tag.span;
        insertion.length = 0;
        auto line_start = insertion.offset;
        while (line_start && doc.source[line_start - 1] != '\n' && doc.source[line_start - 1] != '\r')
            --line_start;
        const auto prefix = doc.source.substr(line_start, insertion.offset - line_start);
        const bool inline_declaration = prefix.find_first_not_of(" \t") != std::string::npos;
        const auto first_code = prefix.find_first_not_of(" \t");
        auto indent = inline_declaration ? prefix.substr(0, first_code) : prefix;
        if (inline_declaration && symbol->parent != none)
            indent += "    ";
        if (!inline_declaration)
            insertion.offset = line_start;
        const auto newline_at = doc.source.find_first_of("\r\n");
        const std::string newline =
            newline_at != std::string::npos && doc.source[newline_at] == '\r'
                ? newline_at + 1 < doc.source.size() && doc.source[newline_at + 1] == '\n' ? "\r\n" : "\r"
                : "\n";
        std::string indented = inline_declaration ? newline : std::string{};
        std::istringstream lines(comment);
        for (std::string line; std::getline(lines, line);)
            indented += indent + line + newline;
        if (inline_declaration)
            indented += indent;
        result.emplace_back(Json{{"title", "Generate Neura documentation comment"},
                                 {"kind", "refactor.rewrite"},
                                 {"edit", workspace_edit({{insertion, indented}})}});
    }
    return result;
}
} // namespace neura::tooling
