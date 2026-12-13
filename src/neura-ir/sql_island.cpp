// The checked SQL subset. A statement which cannot be described exactly
// enough to type its holes and output is refused, never run to infer a type.
#include "sql_island.hpp"

#include "lexer/island.hpp"
#include "parser/island_positions.hpp"
#include "project/files.hpp"
#include "project/resolve.hpp"
#include "sql/migration_files.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string_view>

namespace neura {
namespace {

namespace fs = std::filesystem;
using project::detail::path_from_text;
using project::detail::path_text;
using Schema = SqlCatalog::Schema;
using Columns = std::vector<SqlColumn>;

[[noreturn]] void invalid(const Span& site, const std::string& problem) {
    throw Diagnostic(site, "invalid SQL island: " + problem).with_code("E1045");
}

bool letter(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
bool digit(char c) { return c >= '0' && c <= '9'; }

std::string lower(std::string_view name) {
    std::string result(name);
    for (auto& c : result) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return result;
}

enum class Kind { Word, Quoted, String, Integer, Float, Symbol, Hole, End };

struct Lexeme {
    Kind kind;
    std::string text;
    Span span;
    std::size_t hole{};
    bool is(std::string_view word) const {
        return (kind == Kind::Word || kind == Kind::Symbol) && text == word;
    }
};

std::vector<Lexeme> tokenize(std::string_view source, const Span& origin, bool sqlite,
                             const std::vector<Span>& holes = {}) {
    IslandPositions positions(source, origin);
    if (const auto nul = source.find('\0'); nul != std::string_view::npos)
        invalid(positions.span(nul, nul + 1), "NUL byte in SQL");
    std::vector<Lexeme> tokens;
    std::size_t hole = 0;
    for (std::size_t i = 0; i < source.size();) {
        const auto start = i;
        const auto c = source[i];
        const auto tail = source.substr(i);
        const auto end = island::skip_sql(source, i);
        if (end == std::string_view::npos) invalid(positions.span(i, i + 1), "unterminated SQL quote or comment");
        if (end != i) {
            i = end;
            if (sqlite && tail.starts_with("/*") &&
                source.substr(start + 2, i - start - 4).find("/*") != std::string_view::npos)
                invalid(positions.span(start, i), "nested SQL comments are not supported by SQLite");
            if (tail.starts_with("--") || tail.starts_with("/*")) continue;
            if (sqlite && (c == '$' || c == 'E' || c == 'e'))
                invalid(positions.span(start, i), "PostgreSQL string syntax is not supported by SQLite");
            if (c == '"' || c == '`') {
                if (!sqlite && c == '`') invalid(positions.span(start, i), "PostgreSQL identifiers require double quotes");
                const auto raw = source.substr(start + 1, end - start - 2);
                auto name = sqlite ? lower(raw) : std::string(raw);
                if (name.empty() || name.find(c) != std::string::npos)
                    invalid(positions.span(start, i), "unsupported quoted identifier");
                tokens.push_back({Kind::Quoted, std::move(name), positions.span(start, i)});
            } else tokens.push_back({Kind::String, "string", positions.span(start, i)});
        } else if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f') ++i;
        else if (c == '{' && hole < holes.size() && holes[hole].offset == origin.offset + i) {
            i += holes[hole].length;
            if ((start && (letter(source[start - 1]) || digit(source[start - 1]))) ||
                (i < source.size() && (letter(source[i]) || digit(source[i]))))
                invalid(holes[hole], "a hole is a value, not part of a name or number");
            tokens.push_back({Kind::Hole, "$" + std::to_string(hole + 1), holes[hole], hole});
            ++hole;
        } else if (letter(c)) {
            while (i < source.size() && (letter(source[i]) || digit(source[i]))) ++i;
            tokens.push_back({Kind::Word, lower(source.substr(start, i - start)), positions.span(start, i)});
        } else if (digit(c)) {
            while (i < source.size() && digit(source[i])) ++i;
            auto kind = Kind::Integer;
            if (i < source.size() && source[i] == '.') {
                kind = Kind::Float;
                ++i;
                while (i < source.size() && digit(source[i])) ++i;
            }
            tokens.push_back({kind, std::string(source.substr(start, i - start)), positions.span(start, i)});
        } else {
            if (c == '$' || c == '?' || c == '@' || c == ':')
                invalid(positions.span(i, i + 1), "use a {value} hole instead of a raw parameter or unsupported operator");
            const auto pair = tail.substr(0, 2);
            i += pair == "<=" || pair == ">=" || pair == "!=" || pair == "<>" || pair == "||" ? 2 : 1;
            tokens.push_back({Kind::Symbol, std::string(source.substr(start, i - start)), positions.span(start, i)});
        }
    }
    if (hole != holes.size()) invalid(holes[hole], "misplaced hole");
    tokens.push_back({Kind::End, "end of SQL", positions.span(source.size(), source.size())});
    return tokens;
}

std::vector<Lexeme> tokens_of(const SqlSyntax& sql, bool sqlite) {
    auto origin = sql.body.span;
    ++origin.offset;
    ++origin.column;
    return tokenize(sql.body.text, origin, sqlite, sql.holes);
}

class Reader {
public:
    explicit Reader(std::vector<Lexeme> tokens) : tokens_(std::move(tokens)) {}

protected:
    std::vector<Lexeme> tokens_;
    std::size_t at_ = 0;
    const Lexeme& current() const { return tokens_[at_]; }
    bool end() const { return current().kind == Kind::End; }
    bool at(std::string_view word) const { return current().is(word); }
    bool take(std::string_view word) {
        if (!at(word)) return false;
        ++at_;
        return true;
    }
    [[noreturn]] void unsupported(std::string_view what = "construct") const {
        if (current().kind == Kind::Hole)
            invalid(current().span, "a hole can supply only a value, never a name or keyword");
        invalid(current().span, "unsupported or unexpected SQL " + std::string(what) + " '" + current().text + "'");
    }
    void need(std::string_view word) {
        if (!take(word)) {
            if (current().kind == Kind::Hole) unsupported();
            invalid(current().span, "expected '" + std::string(word) + "', found '" + current().text + "'");
        }
    }
    Lexeme name() {
        if (current().kind != Kind::Word && current().kind != Kind::Quoted) unsupported("identifier");
        return tokens_[at_++];
    }
    static const SqlColumn& field(const Columns& columns, const Lexeme& token) {
        const auto found = std::ranges::find(columns, token.text, &SqlColumn::name);
        if (found == columns.end()) invalid(token.span, "unknown column '" + token.text + "'");
        return *found;
    }
    static Columns& table(Schema& schema, const Lexeme& token) {
        const auto found = schema.tables.find(token.text);
        if (found == schema.tables.end()) invalid(token.span, "unknown table '" + token.text + "'");
        return found->second;
    }
};

class MigrationReader : Reader {
public:
    MigrationReader(Schema& schema, const sql::Migration& file, const fs::path& root)
        : Reader(tokenize(file.sql, Span{path_text(root / file.file)}, schema.sqlite)), schema_(schema) {}

    void apply() {
        while (!end()) {
            if (take(";")) continue;
            if (take("create")) {
                if (take("table")) create();
                else {
                    take("unique");
                    if (!take("index")) unsupported("migration construct");
                    skip_statement(); // No change to column names, types or nullability.
                }
            } else if (take("alter")) alter();
            else if (take("drop")) {
                if (take("index")) skip_statement();
                else {
                    need("table");
                    const bool optional = take("if");
                    if (optional) need("exists");
                    const auto target = name();
                    if (!schema_.tables.erase(target.text) && !optional)
                        invalid(target.span, "unknown table '" + target.text + "'");
                }
            } else if (take("insert") || take("update") || take("delete")) skip_statement();
            else unsupported("migration construct");
            if (!end() && !take(";")) unsupported("migration clause");
        }
    }

private:
    Schema& schema_;

    void skip_statement() {
        while (!end() && !at(";")) ++at_;
    }

    void group() {
        need("(");
        std::size_t depth = 1;
        while (depth > 0) {
            if (end() || at(";")) invalid(current().span, "unterminated parenthesized SQL");
            if (take("(")) ++depth;
            else if (take(")")) --depth;
            else ++at_;
        }
    }

    bool column(Columns& columns) {
        const auto key = name();
        if (std::ranges::find(columns, key.text, &SqlColumn::name) != columns.end())
            invalid(key.span, "duplicate column '" + key.text + "'");
        const auto type = name();
        const auto& word = type.text;
        SqlColumn result{key.text, {}, true, key.span};
        if (word == "bigint" || word == "int8" || (!schema_.sqlite && word == "bigserial")) result.type = "int64";
        else if (word == "integer" || word == "int" || word == "int4" || word == "smallint" ||
                 word == "int2" || (!schema_.sqlite && word == "serial")) result.type = "int32";
        else if (word == "text" || word == "varchar" || word == "char" || word == "character" || word == "uuid") {
            result.type = "string";
            if (word == "character") take("varying");
            if (at("(")) group();
        } else if (word == "boolean" || word == "bool") result.type = "bool";
        else if (word == "real" || word == "float8" || word == "double" || word == "float") {
            result.type = "float64";
            if (word == "double") take("precision");
        } else if (word == "blob" || word == "bytea") result.type = "List<uint8>";
        else invalid(type.span, "unsupported migration column type '" + word + "'");
        if (word == "bigserial" || word == "serial") {
            result.nullable = false;
            result.has_default = true;
        }
        while (!end() && !at(")") && !at(",") && !at(";")) {
            if (take("not")) {
                need("null");
                result.nullable = false;
            } else if (take("primary")) {
                need("key");
                primary_key(result, word == "integer");
            } else if (take("constraint") || take("collate")) name();
            else if (take("generated")) {
                if (take("by")) need("default");
                else need("always");
                need("as");
                need("identity");
                result.nullable = false;
                result.has_default = true;
                if (at("(")) group();
            } else if (take("default")) {
                result.has_default = true;
                if (at("(")) group();
                else {
                    take("-");
                    if (end() || at(")") || at(",") || at(";")) unsupported("default");
                    ++at_;
                    if (at("(")) group();
                }
            } else if (take("references")) {
                name();
                if (at("(")) group();
                while (take("on")) {
                    if (!take("update")) need("delete");
                    if (take("no")) need("action");
                    else if (take("set")) { if (!take("null")) need("default"); }
                    else if (!take("cascade")) need("restrict");
                }
            } else if (take("check")) group();
            else if (!take("null") && !take("unique") && !take("autoincrement")) unsupported("column constraint");
        }
        columns.push_back(std::move(result));
        return word == "integer";
    }

    void primary_key(SqlColumn& field, bool integer) const {
        // In a normal SQLite table only INTEGER PRIMARY KEY aliases the
        // rowid. Other primary keys can still be NULL absent NOT NULL.
        if (!schema_.sqlite) field.nullable = false;
        else if (integer) {
            field.nullable = false;
            field.has_default = true;
            field.type = "int64";
        }
    }

    void create() {
        const bool conditional = take("if");
        if (conditional) { need("not"); need("exists"); }
        const auto key = name();
        need("(");
        Columns columns;
        std::set<std::string> integers;
        std::vector<Lexeme> primary;
        do {
            if (take("constraint")) name();
            if (take("primary")) {
                need("key");
                need("(");
                do { primary.push_back(name()); } while (take(","));
                need(")");
            } else if (take("check") || take("unique")) group();
            else if (take("foreign")) {
                need("key");
                group();
                need("references");
                name();
                if (at("(")) group();
            } else if (column(columns)) integers.insert(columns.back().name);
        } while (take(","));
        need(")");
        for (const auto& column_name : primary) {
            field(columns, column_name);
            auto& found = *std::ranges::find(columns, column_name.text, &SqlColumn::name);
            primary_key(found, primary.size() == 1 && integers.contains(column_name.text));
        }
        if (!schema_.tables.emplace(key.text, std::move(columns)).second && !conditional)
            invalid(key.span, "duplicate table '" + key.text + "'");
    }

    void alter() {
        need("table");
        const auto key = name();
        auto& columns = table(schema_, key);
        if (take("add")) {
            take("column");
            column(columns);
        } else if (take("drop")) {
            take("column");
            const auto target = name();
            field(columns, target);
            std::erase_if(columns, [&](const auto& item) { return item.name == target.text; });
        } else if (take("rename")) {
            if (take("to")) {
                const auto replacement = name();
                if (schema_.tables.contains(replacement.text)) invalid(replacement.span, "duplicate table '" + replacement.text + "'");
                schema_.tables.emplace(replacement.text, std::move(columns));
                schema_.tables.erase(key.text);
            } else {
                take("column");
                const auto original = name();
                need("to");
                const auto replacement = name();
                field(columns, original);
                if (std::ranges::find(columns, replacement.text, &SqlColumn::name) != columns.end())
                    invalid(replacement.span, "duplicate column '" + replacement.text + "'");
                std::ranges::find(columns, original.text, &SqlColumn::name)->name = replacement.text;
            }
        } else if (take("alter")) {
            take("column");
            const auto target = name();
            field(columns, target);
            const bool drop = take("drop");
            if (!drop) need("set");
            need("not");
            need("null");
            std::ranges::find(columns, target.text, &SqlColumn::name)->nullable = drop;
        } else unsupported("alter table clause");
    }
};

bool integer_type(std::string_view type) {
    return type == "int32" || type == "int64" || type == "integer";
}

// A parsed operand keeps the indices of untyped holes until an enclosing
// expression or assignment gives them a concrete SQL type.
struct Operand {
    SqlColumn column;
    std::vector<std::size_t> holes{};
};

class StatementReader : Reader {
public:
    StatementReader(Schema& schema, const SqlSyntax& syntax, SqlQuery& query)
        : Reader(tokens_of(syntax, schema.sqlite)), schema_(schema), query_(query) {
        query.parameters.resize(syntax.holes.size());
    }

    void check() {
        query_.writes = !at("select");
        if (take("select")) select();
        else {
            if (take("insert")) insert();
            else if (take("update")) update();
            else if (take("delete")) {
                need("from");
                source();
                where();
            } else unsupported("statement");
            if (take("returning")) projection();
        }
        take(";");
        if (!end()) {
            if (at("select") || at("insert") || at("update") || at("delete") || at(";"))
                invalid(current().span, "an island runs one statement");
            unsupported();
        }
    }

private:
    Schema& schema_;
    SqlQuery& query_;
    std::vector<std::pair<std::string, Columns>> sources_;

    bool unsupported_join() const {
        return at("right") || at("full") || at("cross") || at("natural");
    }

    void source(bool nullable = false) {
        const auto token = name();
        auto fields = table(schema_, token);
        if (nullable) for (auto& field : fields) field.nullable = true;
        auto alias = token;
        if (take("as")) alias = name();
        else if (current().kind == Kind::Quoted ||
                 (current().kind == Kind::Word && !at("where") && !at("order") && !at("group") &&
                  !at("limit") && !at("offset") && !at("join") && !at("inner") && !at("left") &&
                  !unsupported_join() &&
                  !at("on") && !at("set") && !at("returning") && !at("values") && !at("having")))
            alias = name();
        if (std::ranges::any_of(sources_, [&](const auto& source) { return source.first == alias.text; }))
            invalid(alias.span, "duplicate table alias '" + alias.text + "'");
        sources_.emplace_back(alias.text, std::move(fields));
    }

    SqlColumn column(const Lexeme& token) {
        if (take(".")) {
            for (const auto& [alias, fields] : sources_) if (alias == token.text) return field(fields, name());
            invalid(token.span, "unknown table or alias '" + token.text + "'");
        }
        const SqlColumn* result = nullptr;
        for (const auto& [alias, fields] : sources_) {
            const auto it = std::ranges::find(fields, token.text, &SqlColumn::name);
            if (it == fields.end()) continue;
            if (result) invalid(token.span, "ambiguous column '" + token.text + "'");
            result = &*it;
        }
        if (!result) invalid(token.span, "unknown column '" + token.text + "'");
        return *result;
    }

    void constrain(Operand& value, const SqlColumn& target, bool assignment = false) {
        if (target.type.empty()) return;
        const auto& type = value.column.type;
        if (!type.empty() && type != target.type && !(integer_type(type) && integer_type(target.type)))
            invalid(value.column.span, "expected " + target.type + ", found " + type);
        if (assignment && value.column.nullable && !target.nullable)
            invalid(value.column.span, "nullable value for non-null column '" + target.name + "'");
        for (const auto hole : value.holes) {
            auto& parameter = query_.parameters.at(hole);
            parameter = target;
            if (parameter.type == "integer") parameter.type = "int64";
            if (!assignment) parameter.nullable = false;
        }
        value.holes.clear();
        if (type.empty() || type == "integer") value.column.type = target.type;
    }

    static int precedence(const Lexeme& op) {
        if (op.is("or")) return 1;
        if (op.is("and")) return 2;
        if (op.is("=") || op.is("<>") || op.is("!=") || op.is("<") || op.is(">") ||
            op.is(">=") || op.is("<=") || op.is("is") || op.is("like") || op.is("in")) return 3;
        if (op.is("+") || op.is("-") || op.is("||")) return 4;
        if (op.is("*") || op.is("/") || op.is("%")) return 5;
        return 0;
    }

    Operand atom(unsigned depth) {
        const auto token = current();
        if (depth > 128) invalid(token.span, "SQL expression nesting exceeds 128");
        const auto literal = [&](std::string type, bool nullable = false) -> Operand {
            return {{"", std::move(type), nullable, token.span}};
        };
        if (take("(")) {
            auto result = expression(1, depth + 1);
            need(")");
            return result;
        }
        if (take("not")) {
            auto test = expression(3, depth + 1);
            constrain(test, {"", "bool", false, token.span});
            return literal("bool", test.column.nullable);
        }
        if (take("-") || take("+")) {
            auto result = atom(depth + 1);
            if (!result.column.type.empty() && !integer_type(result.column.type) && result.column.type != "float64")
                invalid(token.span, "expected a numeric operand");
            result.column.name.clear();
            return result;
        }
        if (take("null")) return literal("", true);
        if (take("true") || take("false")) return literal("bool");
        if (token.kind == Kind::Hole) {
            ++at_;
            return {{"", "", false, token.span}, {token.hole}};
        }
        if (token.kind == Kind::String || token.kind == Kind::Integer || token.kind == Kind::Float) {
            ++at_;
            return literal(token.kind == Kind::String ? "string" : token.kind == Kind::Integer ? "integer" : "float64");
        }
        const auto identifier = name();
        if (!take("(")) {
            auto result = column(identifier);
            result.span = identifier.span;
            return {std::move(result)};
        }
        if (token.is("count") && take("*")) {
            need(")");
            return literal("int64");
        }
        if (!token.is("count") && !token.is("sum") && !token.is("min") && !token.is("max") &&
            !token.is("length") && !token.is("lower") && !token.is("upper") && !token.is("coalesce"))
            invalid(token.span, "unsupported SQL function '" + token.text + "'");
        auto arg = expression(1, depth + 1);
        if (token.is("coalesce")) {
            need(",");
            do {
                auto alternative = expression(1, depth + 1);
                constrain(arg, alternative.column);
                constrain(alternative, arg.column);
                arg.column.nullable &= alternative.column.nullable;
                arg.holes.insert(arg.holes.end(), alternative.holes.begin(), alternative.holes.end());
            } while (take(","));
        }
        need(")");
        if (token.is("count")) return literal("int64");
        if (token.is("lower") || token.is("upper") || token.is("length")) {
            constrain(arg, {"", "string", false, token.span});
            return literal(token.is("length") ? "int32" : "string", arg.column.nullable);
        }
        if (token.is("sum")) {
            // Each engine's result type (docs/runtime/Sql.md, Checked types):
            // SQLite sums integers as a 64-bit integer, PostgreSQL sums int4
            // as int8 but int8 as numeric, which arrives as text.
            if (arg.column.type == "int32") return literal("int64", true);
            if (arg.column.type == "int64" && schema_.sqlite) return literal("int64", true);
            if (arg.column.type == "float64") return literal("float64", true);
            if (arg.column.type == "int64") return literal("string", true);
            invalid(token.span, "unsupported SQL sum operand '" + arg.column.type + "'");
        }
        arg.column.span = token.span;
        arg.column.name.clear();
        if (!token.is("coalesce")) arg.column.nullable = true;
        return arg;
    }

    Operand expression(int minimum = 1, unsigned depth = 0) {
        auto left = atom(depth);
        while (precedence(current()) >= minimum) {
            const auto op = tokens_[at_++];
            const int rank = precedence(op);
            auto& result = left.column;
            if (op.is("is")) {
                take("not");
                need("null");
                left.holes.clear(); // The result is boolean, the operand is still unconstrained.
                result = {"", "bool", false, op.span};
                continue;
            }
            if (op.is("in")) {
                need("(");
                do {
                    auto item = expression(1, depth + 1);
                    constrain(left, item.column);
                    constrain(item, result);
                    result.nullable |= item.column.nullable;
                } while (take(","));
                need(")");
                left.holes.clear();
                result = {"", "bool", result.nullable, op.span};
                continue;
            }
            const auto start = at_;
            auto right = expression(rank + 1, depth + 1);
            if (rank <= 2 || op.is("||") || op.is("like")) {
                const SqlColumn expected{"", rank <= 2 ? "bool" : "string", false, op.span};
                constrain(left, expected);
                constrain(right, expected);
            } else {
                constrain(left, right.column);
                constrain(right, result);
                if (rank > 3 && !result.type.empty() && !integer_type(result.type) && result.type != "float64")
                    invalid(op.span, "arithmetic requires numeric operands");
            }
            result.name.clear();
            result.nullable |= right.column.nullable;
            // SQLite returns NULL on division or remainder by zero, even
            // when neither operand is nullable. Remainder also converts
            // the divisor to an integer first.
            if (schema_.sqlite && (op.is("/") || op.is("%"))) {
                const bool nonzero = at_ == start + 1 && tokens_[start].kind == Kind::Integer &&
                                     tokens_[start].text.find_first_not_of('0') != std::string::npos;
                result.nullable |= !nonzero;
                result.span = op.span;
            }
            if (rank <= 3) {
                result.type = "bool";
                left.holes.clear();
                right.holes.clear();
            }
            else if (right.column.type == "int64") result.type = "int64";
            left.holes.insert(left.holes.end(), right.holes.begin(), right.holes.end());
        }
        return left;
    }

    void predicate() {
        auto value = expression();
        constrain(value, {"", "bool", false, value.column.span});
    }

    void where() { if (take("where")) predicate(); }

    void projection() {
        std::set<std::string> names;
        const auto add = [&](SqlColumn value) {
            if (!value.name.empty() && !names.insert(value.name).second)
                invalid(value.span, "duplicate result column '" + value.name + "'");
            if (value.type == "integer") value.type = "int64";
            if (value.type.empty() && !value.projected_parameter)
                invalid(value.span, "result type cannot be inferred offline");
            query_.columns.push_back(std::move(value));
        };
        do {
            if (take("*")) {
                if (sources_.empty()) invalid(current().span, "'*' requires a source table");
                for (const auto& [alias, columns] : sources_) for (const auto& col : columns) add(col);
            } else {
                const auto start = at_;
                auto value = expression();
                if (at_ == start + 1 && tokens_[start].kind == Kind::Hole)
                    value.column.projected_parameter = tokens_[start].hole + 1;
                if (take("as")) {
                    const auto alias = name();
                    value.column.name = alias.text;
                    value.column.span = alias.span;
                }
                add(std::move(value.column));
            }
        } while (take(","));
    }

    void select() {
        take("distinct");
        // Resolve FROM before its projection. No subqueries are accepted.
        const auto begin = at_;
        while (!end() && !at(";") && !at("from")) ++at_;
        if (take("from")) {
            const auto boundary = at_ - 1;
            source();
            while (at("join") || at("inner") || at("left")) {
                const bool left = take("left");
                if (left) take("outer");
                else take("inner");
                need("join");
                source(left);
                need("on");
                predicate();
            }
            if (unsupported_join()) unsupported("join");
            const auto after = at_;
            at_ = begin;
            projection();
            if (at_ != boundary) unsupported("projection");
            at_ = after;
        } else {
            at_ = begin;
            projection();
        }
        where();
        if (take("group")) {
            need("by");
            do { expression(); } while (take(","));
        }
        if (take("having")) predicate();
        if (take("order")) {
            need("by");
            do {
                if (current().kind == Kind::Hole)
                    invalid(current().span, "a hole cannot name a sort column");
                expression();
                if (!take("asc")) take("desc");
            } while (take(","));
        }
        for (const auto* word : {"limit", "offset"}) if (take(word)) {
            auto count = expression();
            constrain(count, {"", "int32", false, count.column.span});
        }
    }

    void insert() {
        need("into");
        source();
        const auto& columns = sources_.front().second;
        Columns target;
        if (take("(")) {
            std::set<std::string> seen;
            do {
                const auto key = name();
                if (!seen.insert(key.text).second) invalid(key.span, "duplicate insert column '" + key.text + "'");
                target.push_back(field(columns, key));
            } while (take(","));
            need(")");
            for (const auto& col : columns) {
                if (!col.nullable && !col.has_default && !seen.contains(col.name))
                    invalid(current().span, "missing required insert column '" + col.name + "'");
            }
        } else target = columns;
        auto inserted = std::move(sources_.front());
        sources_.clear(); // VALUES cannot read the row being inserted.
        need("values");
        do {
            need("(");
            for (std::size_t i = 0; i < target.size(); ++i) {
                if (i) need(",");
                auto value = expression();
                constrain(value, target[i], true);
            }
            need(")");
        } while (take(","));
        sources_.push_back(std::move(inserted));
    }

    void update() {
        source();
        need("set");
        std::set<std::string> seen;
        do {
            const auto key = name();
            if (!seen.insert(key.text).second) invalid(key.span, "duplicate assignment to '" + key.text + "'");
            const auto& target = field(sources_.front().second, key);
            need("=");
            auto value = expression();
            constrain(value, target, true);
        } while (take(","));
        where();
    }
};

// A project build names its root, and only its manifest counts. A loose
// source file looks in its directory and the ones above it, but not past
// the root of the repository that holds it (a directory with .git), so an
// unrelated neura.toml higher up never supplies a schema.
fs::path manifest_of(const Span& site, const std::string& project_root) {
    std::error_code error;
    if (!project_root.empty()) {
        const auto file = fs::absolute(path_from_text(project_root)) / "neura.toml";
        if (fs::is_regular_file(file, error)) return file;
        invalid(site, "a checked query needs SQL migrations in the project's neura.toml");
    }
    auto directory = fs::absolute(path_from_text(site.file)).parent_path();
    for (;;) {
        const auto file = directory / "neura.toml";
        if (fs::is_regular_file(file, error)) return file;
        if (directory == directory.root_path() || fs::exists(directory / ".git", error)) break;
        directory = directory.parent_path();
    }
    invalid(site, "a checked query needs a project with SQL migrations in neura.toml");
}

SqlCatalog::Project read_project(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) invalid(Span{path_text(path)}, "cannot read neura.toml");
    const std::string text(std::istreambuf_iterator<char>(file), {});
    const auto manifest = project::parse_manifest(text, path_text(path));
    const auto resolved = project::resolve_project(manifest, path);
    SqlCatalog::Project result;
    for (const auto& [name, target] : manifest.targets) {
        const auto& migrations = resolved.targets.at(name).migrations;
        const auto add = [&](const auto& pools) {
            for (const auto& [key, settings] : pools) {
                if (settings.provider.value != "sqlite" && settings.provider.value != "postgresql")
                    invalid(settings.provider.span, "unsupported SQL provider '" + settings.provider.value + "'");
                const auto directory = migrations.contains(key) ? path_text(migrations.at(key).value) : std::string{};
                const std::pair value{directory, settings.provider.value == "sqlite"};
                const auto [it, fresh] = result.pools.emplace(key, value);
                if (!fresh && it->second != value)
                    invalid(settings.provider.span, "pool '" + key + "' has conflicting schemas across targets");
            }
        };
        if (const auto* server = std::get_if<project::ServerSettings>(&target.settings)) add(server->sql);
        if (const auto* desktop = std::get_if<project::DesktopSettings>(&target.settings)) add(desktop->sql);
    }
    return result;
}

} // namespace

SqlQuery SqlCatalog::check(const SqlSyntax& syntax, std::string pool) {
    const auto& span = syntax.body.span;
    const auto manifest = manifest_of(span, project_root);
    const auto path = path_text(manifest);
    if (!projects.contains(path)) projects.emplace(path, read_project(manifest));
    auto& project = projects.at(path);
    if (pool.empty()) {
        if (project.pools.empty()) invalid(span, "no SQL pool is configured in neura.toml");
        if (project.pools.size() != 1) invalid(span, "several SQL pools are configured; specify pool: \"name\"");
        pool = project.pools.begin()->first;
    }
    if (!project.pools.contains(pool)) invalid(span, "unknown SQL pool '" + pool + "'");
    if (!project.schemas.contains(pool)) {
        const auto& [directory, sqlite] = project.pools.at(pool);
        if (directory.empty()) invalid(span, "pool '" + pool + "' has no migrations");
        const auto root = path_from_text(directory);
        std::vector<sql::Migration> migrations;
        if (const auto problem = sql::read_migrations(root, migrations))
            throw Diagnostic(span, *problem).with_code("E1044");
        Schema schema{sql::migration_digest(migrations, sqlite), {}, sqlite};
        for (const auto& migration : migrations) MigrationReader(schema, migration, root).apply();
        project.schemas.emplace(pool, std::move(schema));
    }
    auto& schema = project.schemas.at(pool);
    SqlQuery result{pool, schema.digest, false, {}, {}};
    StatementReader(schema, syntax, result).check();
    return result;
}

} // namespace neura
