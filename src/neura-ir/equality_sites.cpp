#include "equality_sites.hpp"

#include "aggregate.hpp"
#include "optional_layout.hpp"
#include "ownership.hpp"
#include "reference_storage.hpp"
#include "lexer/lexer.hpp"
#include "util/source_map.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <map>
#include <mutex>
#include <set>
#include <tuple>
#include <vector>

namespace neura {

namespace {

std::mutex sites_mutex;
bool recording = false;
std::vector<EqualitySite> sites;
std::atomic<bool> as_030 = false;
std::map<std::string, bool> files_030;

std::string json(const std::string& text) {
    std::string out = "\"";
    for (const unsigned char c : text) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c < 0x20) {
            static constexpr char digits[] = "0123456789abcdef";
            out += "\\u00";
            out += digits[c >> 4];
            out += digits[c & 15];
        } else {
            out += static_cast<char>(c);
        }
    }
    return out + "\"";
}

std::string span_json(const Span& span) {
    return "{\"file\":" + json(span.file) + ",\"line\":" + std::to_string(span.line) + ",\"column\":" +
           std::to_string(span.column) + ",\"offset\":" + std::to_string(span.offset) + ",\"length\":" +
           std::to_string(span.length) + "}";
}

using Key = std::tuple<std::string, std::size_t, std::size_t>;

Key key(const Span& span) { return {span.file, span.offset, span.length}; }

bool mentions_type_parameter(const IrType& type) {
    if (type.kind == TypeKind::TypeParameter) return true;
    for (const auto& argument : type.arguments)
        if (mentions_type_parameter(argument)) return true;
    return false;
}

// The comparisons an instance makes at a generic site: the node that
// compares, as lowering built it for the template and specialization
// copied it with concrete types.
void observe(const IrProgram& program, const IrNode& node, const std::set<Key>& generic, const std::string& owner,
             std::set<std::string>& lines) {
    const bool compares =
        ((node.op == IrOp::Binary || node.op == IrOp::TextEqual) && (node.text == "==" || node.text == "!=")) ||
        node.op == IrOp::ValueEquals ||
        ((node.op == IrOp::Call || node.op == IrOp::VirtualCall) && node.symbol < program.symbols.size() &&
         program.symbols[node.symbol].name == "equals");
    if (compares && !node.operands.empty() && generic.contains(key(node.span)) &&
        !mentions_type_parameter(node.operands.front().type)) {
        const auto operation = node.op == IrOp::Binary ? "binary" : node.op == IrOp::TextEqual ? "text"
                              : node.op == IrOp::ValueEquals ? "value_equals" : "call_equals";
        lines.insert("{\"kind\":\"instance\",\"expr\":" + span_json(node.span) + ",\"operation\":\"" + operation +
                     "\",\"operand\":" + json(describe_equality_type(program, node.operands.front().type)) +
                     ",\"in\":" + json(owner) + "}");
    }
    for (const auto* part : {&node.operands, &node.body, &node.alternative})
        for (const auto& child : *part) observe(program, child, generic, owner, lines);
}

bool equality_token(const Token& token) {
    return token.kind == TokenKind::Symbol &&
           (token.text == "==" || token.text == "!=" || token.text == "===" || token.text == "!==");
}

void collect_tokens(const std::vector<Token>& tokens, std::vector<Span>& found);

void collect_parts(const std::vector<InterpolationPart>& parts, std::vector<Span>& found) {
    for (const auto& part : parts) {
        collect_tokens(part.tokens, found);
        collect_parts(part.specification, found);
    }
}

void collect_tokens(const std::vector<Token>& tokens, std::vector<Span>& found) {
    for (const auto& token : tokens) {
        if (equality_token(token)) found.push_back(token.span);
        if (token.parts) collect_parts(*token.parts, found);
    }
}

} // namespace

void record_equality_sites(bool on) {
    const std::lock_guard lock(sites_mutex);
    recording = on;
}

bool recording_equality_sites() {
    const std::lock_guard lock(sites_mutex);
    return recording;
}

void type_equality_as_030(bool on) {
    const std::lock_guard lock(sites_mutex);
    as_030 = on;
    files_030.clear();
}

EqualityMarker equality_marker_of(std::string_view text) {
    if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
    const auto blank = [](char c) { return c == ' ' || c == '\t'; };
    const auto trim = [&](std::string_view line) {
        while (!line.empty() && blank(line.front())) line.remove_prefix(1);
        while (!line.empty() && (blank(line.back()) || line.back() == '\r')) line.remove_suffix(1);
        return line;
    };
    const auto lower = [](std::string_view line) {
        std::string out(line);
        for (auto& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return out;
    };
    std::size_t start = 0;
    for (std::size_t number = 1; start <= text.size(); ++number) {
        const auto end = std::min(text.find('\n', start), text.size());
        const auto raw = text.substr(start, end - start);
        // Trailing spaces and tabs, and the CR of a CR LF, are allowed.
        auto line = raw;
        if (line.ends_with('\r')) line.remove_suffix(1);
        while (!line.empty() && blank(line.back())) line.remove_suffix(1);
        if (number == 1 && line == equality_marker) return {EqualityMarker::Kind::Marked, 0, {}};
        const auto content = trim(raw);
        // The leading comments end at the first line of code.
        if (!content.empty() && !content.starts_with("//")) break;
        if (content.starts_with("//")) {
            const auto words = lower(trim(content.substr(2)));
            if (words.starts_with("neura") && words.find("equality") != std::string::npos) {
                const auto reason = line != content && content == equality_marker
                                        ? "it is indented; the marker starts its line"
                                    : content == equality_marker && line == content
                                        ? "the marker is the file's first line"
                                        : "it is not exactly '" + std::string(equality_marker) + "'";
                return {EqualityMarker::Kind::Malformed, number, reason};
            }
        }
        if (end == text.size()) break;
        start = end + 1;
    }
    return {};
}

bool equality_as_030(const std::string& file) {
    if (!as_030) return false;
    const std::lock_guard lock(sites_mutex);
    if (const auto found = files_030.find(file); found != files_030.end()) return found->second;
    const auto source = SourceMap::global().find(file);
    bool old = false;
    if (source && source->kind() == SourceKind::User)
        old = equality_marker_of(source->text()).kind != EqualityMarker::Kind::Marked;
    files_030.emplace(file, old);
    return old;
}

void add_equality_site(EqualitySite site) {
    const std::lock_guard lock(sites_mutex);
    if (recording) sites.push_back(std::move(site));
}

std::vector<EqualitySite> recorded_equality_sites() {
    const std::lock_guard lock(sites_mutex);
    return sites;
}

std::string describe_equality_type(const IrProgram& program, const IrType& type) {
    // Names are quoted, so that a reader can skip them whatever they hold.
    const auto quote = [](const std::string& text) { return "'" + text + "'"; };
    const auto name = [&]() -> std::string {
        if (type.symbol < program.symbols.size()) return quote(program.symbols[type.symbol].name);
        return quote(type.name);
    };
    const auto list = [&](const std::vector<IrType>& types) {
        std::string out;
        for (std::size_t i = 0; i < types.size(); ++i)
            out += (i ? "," : "") + describe_equality_type(program, types[i]);
        return out;
    };
    switch (type.kind) {
    case TypeKind::Void: return "void";
    case TypeKind::Bool: return "bool";
    case TypeKind::String: return "string";
    case TypeKind::Char: return "char";
    case TypeKind::Integer: return "int:" + quote(type.name);
    case TypeKind::Float: return "float:" + quote(type.name);
    case TypeKind::Array: return "array";
    case TypeKind::List: return "list";
    case TypeKind::Module: return "module";
    case TypeKind::ModuleHandle: return "module_handle:" + name();
    case TypeKind::Callable: return "callable";
    case TypeKind::Any: return "any";
    case TypeKind::Tuple: return "tuple(" + list(type.arguments) + ")";
    case TypeKind::Table: return "table(" + list(type.arguments) + ")";
    case TypeKind::TypeParameter: {
        std::string out = "tparam:" + quote(type.name);
        if (type.symbol < program.symbols.size()) {
            const auto& parameter = program.symbols[type.symbol];
            if (parameter.bound) out += "<:" + describe_equality_type(program, *parameter.bound);
            for (const auto& bound : parameter.additional_bounds) out += "&" + describe_equality_type(program, bound);
        }
        return out;
    }
    case TypeKind::Enum: {
        if (type.symbol < program.symbols.size()) {
            if (is_library_optional(program, type.symbol) && type.arguments.size() == 1)
                return "opt(" + describe_equality_type(program, type.arguments.front()) + ")";
            if (type.arguments.empty())
                if (const auto payload = library_optional_payload(program, type.symbol))
                    return "opt(" + describe_equality_type(program, *payload) + ")";
            const auto args = type.arguments.empty() ? std::string() : "<" + list(type.arguments) + ">";
            return (has_enum_payload(program, type.symbol) ? "penum:" : "enum:") + name() + args;
        }
        return "unknown:enum";
    }
    case TypeKind::Record: {
        // A value record (Types.md, Records): a value, compared by its
        // components.
        const auto args = type.arguments.empty() ? std::string() : "<" + list(type.arguments) + ">";
        return "record:" + name() + args;
    }
    case TypeKind::Object: {
        if (is_primitive_reference(type)) return "ref:" + quote(type.name);
        if (name().starts_with("'$signature")) return "function:" + name();
        if (unique_owner_type(program, type)) return "owner:" + name();
        if (type.symbol < program.symbols.size() && program.symbols[type.symbol].kind == SymbolKind::Interface)
            return "interface:" + name();
        if (type.symbol < program.symbols.size() && program.symbols[type.symbol].kind == SymbolKind::Class)
            return "class:" + name();
        return "unknown:object:" + quote(type.name);
    }
    }
    return "unknown:" + std::to_string(static_cast<int>(type.kind));
}

void print_equality_sites(std::ostream& out, const IrProgram* program, const std::string& status, bool library) {
    std::vector<EqualitySite> recorded;
    {
        const std::lock_guard lock(sites_mutex);
        recorded = sites;
    }
    out << "{\"kind\":\"status\",\"status\":" << json(status) << "}\n";
    // Every equality operator the lexer finds in each file the compilation
    // read, so that a reader can tell a site lowering never reached from one
    // it typed. HTML and CSS islands are not lexed here.
    for (const auto& file : SourceMap::global().files()) {
        if (!library && file->kind() != SourceKind::User) continue;
        std::vector<Span> found;
        try {
            collect_tokens(lex(file->text(), file->name()), found);
        } catch (...) {
            out << "{\"kind\":\"unlexed\",\"file\":" << json(file->name()) << "}\n";
            continue;
        }
        out << "{\"kind\":\"file\",\"file\":" << json(file->name()) << "}\n";
        for (const auto& span : found) out << "{\"kind\":\"token\",\"op\":" << span_json(span) << "}\n";
    }
    std::set<Key> generic;
    std::set<std::pair<Key, Key>> seen;
    for (const auto& site : recorded) {
        // A site is lowered once; an operand lowered again (a retried
        // overload) records it again with the same answer. Comparisons the
        // compiler writes may share one span of the declaration that asks
        // for them, so the expression is part of the key.
        if (!seen.insert({key(site.op), key(site.expr)}).second) continue;
        if (site.generic) generic.insert(key(site.expr));
        if (!library && !user_source(site.op.file)) continue;
        out << "{\"kind\":\"site\",\"op\":" << span_json(site.op) << ",\"expr\":" << span_json(site.expr)
            << ",\"path\":" << json(site.path) << ",\"left\":" << json(site.left) << ",\"right\":"
            << json(site.right) << ",\"generic\":" << (site.generic ? "true" : "false") << "}\n";
    }
    if (!program || generic.empty()) return;
    std::set<std::string> lines;
    for (const auto& body : program->bodies) {
        const auto owner = body.owner < program->symbols.size() ? program->symbols[body.owner].name : std::string();
        for (const auto& node : body.instructions) observe(*program, node, generic, owner, lines);
    }
    for (const auto& line : lines) out << line << "\n";
}

} // namespace neura
