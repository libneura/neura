// Records (docs/design/Records030.md, Grammar and Records).
//
// Included by parser.cpp inside the Parser class: these are members of
// Parser. `record` is a contextual word. It begins a record only as the first
// token of the initializer of an unannotated `let`, `const` or `last` declaration,
// and only when the tokens after it are `implements`, or `(` followed by any
// tags and then a name and ':', a declaration keyword, or `last` and a name.
// None of those begins an argument list, except a named first argument, which
// the note gives to the record.

// The offset just past the delimited group that opens `offset` tokens ahead,
// or the offset of the end of the file when it is not closed.
std::size_t skip_group_ahead(std::size_t offset) const {
    std::size_t depth = 0;
    while (cursor_ + offset < tokens_.size()) {
        const auto& token = tokens_[cursor_ + offset];
        if (token.kind == TokenKind::End) return offset;
        if (token.kind == TokenKind::Symbol) {
            if (token.text == "(" || token.text == "[" || token.text == "{") {
                ++depth;
            } else if (token.text == ")" || token.text == "]" || token.text == "}") {
                if (depth <= 1) return offset + 1;
                --depth;
            }
        }
        ++offset;
    }
    return offset;
}

// The offset after the tags that start `offset` tokens ahead.
std::size_t skip_tags_ahead(std::size_t offset) const {
    while (at_tag_sigil(offset)) {
        ++offset;
        if (next_is(offset, "[")) {
            offset = skip_group_ahead(offset);
            continue;
        }
        if (cursor_ + offset >= tokens_.size() || tokens_[cursor_ + offset].kind != TokenKind::Identifier)
            return offset;
        ++offset;
        if (next_is(offset, "(")) offset = skip_group_ahead(offset);
    }
    return offset;
}

// Whether the group that opens at the current '(' holds a ';' at its top
// level, by the '(' of each group: one scan over the tokens answers for
// every bracket it passes, so a nested class does not rescan its outer
// group. Islands and interpolated strings are one token each, so a ';'
// inside them is not seen; a ';' inside a nested lambda's block is below
// the top level.
mutable std::map<std::size_t, bool> semicolon_in_group_{};

bool semicolon_in_group() const {
    if (const auto found = semicolon_in_group_.find(cursor_); found != semicolon_in_group_.end())
        return found->second;
    std::vector<std::pair<std::size_t, bool>> open{{cursor_, false}};
    for (auto index = cursor_ + 1; index < tokens_.size() && tokens_[index].kind != TokenKind::End; ++index) {
        const auto& token = tokens_[index];
        if (token.kind != TokenKind::Symbol) continue;
        if (token.text == "(" || token.text == "[" || token.text == "{") {
            open.emplace_back(index, false);
        } else if (token.text == ")" || token.text == "]" || token.text == "}") {
            semicolon_in_group_[open.back().first] = open.back().second;
            open.pop_back();
            if (open.empty()) break;
        } else if (token.text == ";") {
            open.back().second = true;
        }
    }
    // A group left open at the end of the input answers with what it has
    // seen.
    for (const auto& [at, semicolon] : open) semicolon_in_group_.try_emplace(at, semicolon);
    return semicolon_in_group_.at(cursor_);
}

// The words a header component begins with, after its tags, `offset`
// tokens ahead: an optional `export`, then an optional `let`. Returns the
// offset just past them. The header's parser and the test for a header
// both read a component's start here, so they cannot disagree.
std::size_t component_words_ahead(std::size_t offset) const {
    if (next_keyword(offset, "export")) ++offset;
    if (next_keyword(offset, "let")) ++offset;
    return offset;
}

// Whether a header component begins `offset` tokens ahead: its tags, its
// words, then its name. A component with a word no component takes
// (`const`, `static`, `last` and the like) is one too when its name and
// ':' follow, so that it is reported as a component's word (E0202); a group
// that begins with such a word and no ':' after the name, such as an
// unfinished `override let f = func => 1`, is a body.
bool at_header_component(std::size_t offset) const {
    offset = component_words_ahead(skip_tags_ahead(offset));
    const auto words = offset;
    while (at_declaration(offset) || modifier_word(offset)) ++offset;
    if (cursor_ + offset >= tokens_.size()) return false;
    // A keyword where the name goes, followed by ':', is a component's
    // name that is reported (E0311).
    if (tokens_[cursor_ + offset].kind == TokenKind::Keyword) return next_is(offset + 1, ":");
    if (tokens_[cursor_ + offset].kind != TokenKind::Identifier) return false;
    return offset == words || next_is(offset + 1, ":");
}

// After `class` and its generics, at '(': the group is a header exactly
// when it begins as a header component does and has no ';' at its top
// level (Types.md, Class headers). A body's members all end with ';', so
// no body that parses is read as a header; an empty group, a hook clause, a
// startup block, or an unfinished member that begins with a word no
// component takes (`override`, `const`, `static`, `let.` and the like) is
// read as a body and reported as one.
bool header_group() const {
    return at("(") && at_header_component(1) && !semicolon_in_group();
}

// `class (components)`: each component declares a field and a parameter of
// the class's one constructor, in order. The fields come first among the
// members, marked `component`, and the components are kept as the
// constructor's parameters; lowering declares the constructor, and reports
// a second `init` (Types.md, Class headers).
//   component := {tag | doc-comment} ['export'] ['let'] name ':' type ['=' expression]
void class_header(Declaration& result, bool keep_unfinished = false) {
    const auto open = advance().span;
    while (!at_end() && !at(")")) {
        const nesting::Level level(current().span);
        const auto tags_start = cursor_;
        auto tags = tag_list();
        const auto tags_documentation = tag_documentation(tags_start);
        const auto component_start = cursor_;
        const auto documentation = current().documentation ? current().documentation : tags_documentation;
        Declaration field{};
        field.kind = Declaration::Kind::Binding;
        field.component = true;
        field.constant = field.last = true;
        std::optional<Span> let_word;
        for (const auto words = component_words_ahead(0); cursor_ < component_start + words;) {
            const auto& word = advance();
            if (word.text == "export") {
                field.exported = true;
            } else {
                let_word = word.span;
                field.constant = field.last = false;
            }
        }
        while (at_declaration() || modifier_word(0)) {
            // The component is read on as if the word were not written.
            const auto& word = advance();
            record(Diagnostic(word.span, "a header component takes no '" + word.text + "'").with_code("E0202")
                       .label("not a component's word")
                       .help("a component is 'name: Type', 'let name: Type' for one that can be assigned, and "
                             "'export' before either to export its field"));
        }
        if (current().kind == TokenKind::Keyword && next_is(1, ":")) {
            // The component is read on with the keyword as its name.
            record(Diagnostic(current().span, "a header component cannot be named '" + current().text + "'")
                       .with_code("E0311")
                       .label("'" + current().text + "' is a keyword")
                       .help("rename the component"));
        }
        const auto& name = current().kind == TokenKind::Keyword && next_is(1, ":") ? advance() : declared_name();
        // `last` is a word no component is written with, `init` the
        // constructor that the header declares, and `instance` the receiver,
        // which the constructor's parameter of that name would hide.
        if (name.text == "last" || name.text == "init" || name.text == "instance")
            record(Diagnostic(name.span, "a header component cannot be named '" + name.text + "'").with_code("E0311")
                       .label(name.text == "last" ? "'last' is a declaration's word"
                              : name.text == "init" ? "'init' is the constructor that the header declares"
                                                    : "the constructor's parameter 'instance' would hide the receiver")
                       .help("rename the component"));
        if (!at(":")) {
            throw Diagnostic(current().kind == TokenKind::End ? after_previous() : current().span,
                             "expected ':' and a type after the component name")
                .with_code("E0202")
                .label(current().kind == TokenKind::End ? "expected ':' before the end of the file"
                                                        : "expected ':', " + found_text(current()))
                .help("a header's components are not grouped: write each as 'name: Type'");
        }
        advance();
        auto component_type = type();
        Parameter parameter{};
        if (at("=")) {
            const auto equals = cursor_;
            advance();
            parameter.default_value = std::make_shared<Expr>(expression());
            parameter.default_span = span_from(equals);
        }
        field.name = name.text;
        field.name_span = name.span;
        field.introducer = let_word.value_or(name.span);
        field.type = component_type;
        field.tags = std::move(tags);
        field.documentation = documentation;
        field.span = span_from(component_start);
        parameter.span = name.span;
        parameter.name = name.text;
        parameter.type = std::move(component_type);
        result.components.push_back(std::move(parameter));
        result.members.push_back(std::move(field));
        if (!match(",")) break;
    }
    result.header_open = open;
    result.header_close = current().span;
    if (keep_unfinished && at_end() && !result.components.empty()) {
        // `const P = record (id: int64,` at the end of the buffer: the one
        // error is the unclosed '('; the record keeps the components read
        // so far, so that the editor knows it.
        try {
            expected("')'", ")");
        } catch (const Diagnostic& error) {
            record(error);
        }
        unfinished_at_end_ = true;
        return;
    }
    expect(")");
}

// Where a class's parts stand, as token indices, for the fix of E0296: the
// word `class`, the token after its generics (where a header goes), and
// the '(' and ')' of its body. An anonymous class has only the first.
struct ShorthandPlace {
    std::size_t keyword;
    std::optional<std::size_t> header;
    std::optional<std::size_t> open;
    std::optional<std::size_t> close;
};

// A span over bytes [from, to) of `file`.
static Span text_span(const SourceFile& file, const std::string& name, std::size_t from, std::size_t to) {
    const auto line = file.line_of(from);
    return Span{name, line + 1, from - file.line_start(line) + 1, from, to - from};
}

// The lines a member's text fills, from the start of the line of its first
// documentation comment or tag to the end of the line of its ';' with its
// line terminator, when it fills them alone: blanks only before it, blanks
// only after it, and no comment but documentation inside. Otherwise empty.
static std::optional<std::pair<std::size_t, std::size_t>> member_lines(const SourceFile& file,
                                                                       const Declaration& member) {
    const auto& text = file.text();
    auto from = member.span.offset;
    if (member.documentation) from = std::min(from, member.documentation->span.offset);
    for (const auto& tag : member.tags) from = std::min(from, tag.span.offset);
    // A tag's sigil, and a group's '.['.
    while (from > 0 && (text[from - 1] == '.' || text[from - 1] == '[')) --from;
    auto to = member.span.offset + member.span.length;
    if (to > text.size() || from > to) return std::nullopt;
    auto start = from;
    while (start > 0 && (text[start - 1] == ' ' || text[start - 1] == '\t')) --start;
    if (start > 0 && text[start - 1] != '\n') return std::nullopt;
    auto end = to;
    while (end < text.size() && (text[end] == ' ' || text[end] == '\t' || text[end] == '\r')) ++end;
    if (end < text.size() && text[end] != '\n') return std::nullopt;
    if (end < text.size()) ++end;
    // Comments inside the text that are not documentation would be lost.
    for (auto i = start; i + 1 < to; ++i) {
        if (text[i] == '/' && text[i + 1] == '*') return std::nullopt;
        if (text[i] == '/' && text[i + 1] == '/' && !(i + 2 < text.size() && text[i + 2] == '/') &&
            (i == 0 || text[i - 1] != '/'))
            return std::nullopt;
    }
    return std::pair{start, end};
}

static std::string_view file_text(const SourceFile& file, const Span& span) {
    return std::string_view(file.text()).substr(span.offset, span.length);
}

// The retired constructor shorthand `init = func(...) => set;` (E0296). The
// fix writes the class header that declares the same fields and the same
// constructor, or, where a header cannot keep the class exactly as it is,
// the explicit `init` with one assignment per parameter, which is what the
// shorthand stood for.
void retired_set_shorthands(const Declaration& owner, const ShorthandPlace& place) {
    for (const auto& member : owner.members) {
        retired_set_shorthand(owner, member, place);
        for (const auto& branch : member.overloads) retired_set_shorthand(owner, branch, place, true);
    }
}

static bool written_shorthand(const Declaration& constructor) {
    if (constructor.kind != Declaration::Kind::Function || constructor.name != "init" || constructor.generated ||
        constructor.static_member || !constructor.expression_body ||
        constructor.body.size() != 1)
        return false;
    const auto& only = constructor.body.front();
    return only.kind == Statement::Kind::Expression && only.expressions.size() == 1 &&
           only.expressions.front().kind == Expr::Kind::Name && only.expressions.front().text == "set";
}

void retired_set_shorthand(const Declaration& owner, const Declaration& constructor, const ShorthandPlace& place,
                           bool branch = false) {
    if (!written_shorthand(constructor)) return;
    const auto keyword = constructor.body.front().expressions.front().span;
    auto error = Diagnostic(keyword, "the constructor shorthand '=> set' is retired").with_code("E0296")
                     .label("retired shorthand")
                     .note("a class header declares the fields and the constructor that stores them: "
                           "'let Point = class (x: int, y: int) ( ... );'");
    const auto file = SourceMap::global().find(keyword.file);
    if (!file) {
        record(error);
        return;
    }
    const auto& text = file->text();
    // The fields the shorthand stores, as the class declares them.
    std::vector<const Declaration*> fields;
    for (const auto& parameter : constructor.parameters) {
        const auto found = std::ranges::find_if(owner.members, [&](const Declaration& member) {
            return member.kind == Declaration::Kind::Binding && member.name == parameter.name && !member.static_member;
        });
        if (found == owner.members.end()) {
            error.note("no fix: '" + parameter.name + "' is not an instance field that the class declares");
            record(error);
            return;
        }
        fields.push_back(&*found);
    }
    // A parameter named `instance` hides the receiver in the constructor's
    // block, so no assignment written there reaches the field.
    const auto receiver = [](const auto& parameter) { return parameter.name == "instance"; };
    if (std::ranges::any_of(constructor.parameters, receiver)) {
        error.note("no fix: the parameter 'instance' hides the receiver, so no assignment can reach the field");
        record(error);
        return;
    }
    // The explicit `init`: `=> set` becomes a block of one assignment per
    // parameter, after `super.init()` in a class with a base.
    auto arrow = keyword.offset;
    while (arrow > 0 && std::isspace(static_cast<unsigned char>(text[arrow - 1]))) --arrow;
    if (arrow < 2 || text.compare(arrow - 2, 2, "=>") != 0) {
        record(error);
        return;
    }
    arrow -= 2;
    // A constructor that other text precedes on its line, as in a class
    // written on one line, gets its block on that line.
    auto starts = constructor.span.offset;
    if (constructor.documentation) starts = std::min(starts, constructor.documentation->span.offset);
    for (const auto& tag : constructor.tags) starts = std::min(starts, tag.span.offset);
    while (starts > 0 && (text[starts - 1] == '.' || text[starts - 1] == '[')) --starts;
    const auto line = file->line_of(starts);
    auto indent = std::string(file->line_text(line));
    indent = indent.substr(0, indent.find_first_not_of(" \t"));
    const bool own_lines = file->line_start(line) + indent.size() == starts;
    std::vector<std::string> statements;
    if (owner.base) statements.emplace_back("super.init();");
    for (const auto& parameter : constructor.parameters)
        statements.push_back("instance." + parameter.name + " = " + parameter.name + ";");
    std::string block = "{";
    for (const auto& statement : statements) block += own_lines ? "\n" + indent + "    " + statement : " " + statement;
    block += own_lines && !statements.empty() ? "\n" + indent + "}" : statements.empty() ? "}" : " }";
    const std::vector<DiagnosticEdit> explicit_init{
        {text_span(*file, keyword.file, arrow, keyword.offset + keyword.length), block}};

    // `why` says, in the fix's own text, why no header is offered.
    const auto fallback = [&](const std::string& reason, const std::string& why = "") {
        error.note("the explicit 'init' keeps the class as it is: " + reason);
        record(error.suggest(why.empty() ? std::string("write the constructor's assignments")
                                         : why + ", so no header is offered: write the constructor's assignments",
                             explicit_init, Applicability::MachineApplicable));
    };
    if (branch || !constructor.overloads.empty()) return fallback("a header declares one constructor");
    // With no parameters the shorthand stores nothing: it is the constructor
    // a class without `init` has, so the fix removes it and writes no
    // header, where nothing but the constructor's lines go.
    if (constructor.parameters.empty()) {
        if (!constructor.exported)
            return fallback("the constructor is not exported, and the constructor of a class without 'init' is");
        if (!constructor.tags.empty() || constructor.documentation || !constructor.generics.empty())
            return fallback("the constructor carries a tag, documentation or type parameters");
        if (!place.open || !place.close) return fallback("a class written as a type keeps its members' text");
        const auto lines = member_lines(*file, constructor);
        if (!lines) return fallback("a comment or other text shares the constructor's lines");
        const auto open = tokens_[*place.open].span.offset;
        const auto close = tokens_[*place.close].span.offset;
        bool empty = true;
        for (auto i = open + 1; i < close; ++i)
            if ((i < lines->first || i >= lines->second) && !std::isspace(static_cast<unsigned char>(text[i])))
                empty = false;
        std::vector<DiagnosticEdit> edits;
        if (empty) edits.push_back({text_span(*file, keyword.file, open, close + 1), "()"});
        else {
            // A blank line after the constructor goes with it where one is
            // before it, or where the body's '(' is, so no run of blank lines
            // is left.
            auto to = lines->second;
            // The line before the constructor's ends at lines->first - 1.
            auto end_before = lines->first - 1;
            while (end_before > open + 1 && (text[end_before - 1] == ' ' || text[end_before - 1] == '\t' ||
                                             text[end_before - 1] == '\r'))
                --end_before;
            const bool blank_before = end_before == open + 1 || text[end_before - 1] == '\n';
            const auto blank_line_at = [&](std::size_t at) {
                while (at < close && (text[at] == ' ' || text[at] == '\t' || text[at] == '\r')) ++at;
                return at < close && text[at] == '\n' ? at + 1 : std::size_t{0};
            };
            if (blank_before) {
                if (const auto end = blank_line_at(to)) to = end;
            }
            edits.push_back({text_span(*file, keyword.file, lines->first, to), ""});
        }
        record(error.suggest("remove the constructor: a class without 'init' has this one", std::move(edits),
                             Applicability::MachineApplicable));
        return;
    }
    if (!place.header || !place.open || !place.close) return fallback("a class written as a type takes no header");
    if (owner.base)
        return fallback("a header has no place for the base constructor's arguments", "the class has a base");
    if (!constructor.exported)
        return fallback("the constructor is not exported, and a header's constructor can be called wherever the "
                        "class can be named");
    if (!constructor.tags.empty())
        return fallback("a tag before 'class' is the class's and a component's is its field's, so a header has no "
                        "place for the constructor's tags",
                        "the constructor is tagged");
    if (std::ranges::any_of(constructor.parameters, [](const Parameter& parameter) {
            return !parameter.tags.empty() || parameter.variadic;
        }))
        return fallback("a parameter carries a tag or is variadic, which a component cannot",
                        "a parameter is tagged or variadic");
    if (!constructor.generics.empty()) return fallback("the constructor has type parameters");
    if (constructor.documentation) return fallback("a header has no place for the constructor's documentation");
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const auto& field = *fields[i];
        const auto& parameter = constructor.parameters[i];
        if (field.initializer || !field.accessors.empty() || (field.constant && !field.last) || !field.type ||
            field.kind != Declaration::Kind::Binding)
            return fallback("the field '" + field.name + "' has an initializer, an accessor or no type of its own");
        if (file_text(*file, field.type->span) != file_text(*file, parameter.type.span))
            return fallback("the field '" + field.name + "' and its parameter are written with different types");
    }
    // A header puts its fields first and its constructor right after them:
    // the class's instance fields must start with the stored ones, in the
    // parameters' order, and no function may come before the constructor.
    {
        std::size_t next = 0;
        bool before_constructor = true;
        for (const auto& member : owner.members) {
            if (&member == &constructor) {
                before_constructor = false;
                continue;
            }
            if (member.kind == Declaration::Kind::Binding && !member.static_member) {
                if (next < fields.size() && &member == fields[next]) {
                    ++next;
                    continue;
                }
                if (next < fields.size()) return fallback("a header would change the order of the fields");
            } else if (before_constructor) {
                return fallback("a header would put the constructor before a member written before it");
            }
        }
        if (next != fields.size()) return fallback("a header would change the order of the fields");
    }
    if (!owner.startup_blocks.empty()) return fallback("the class has startup blocks");
    // The removed lines: the stored fields and the constructor.
    std::vector<std::pair<std::size_t, std::size_t>> removed;
    for (const auto* field : fields) {
        const auto lines = member_lines(*file, *field);
        if (!lines) return fallback("a comment or other text shares the lines of the field '" + field->name + "'");
        removed.push_back(*lines);
    }
    const auto constructor_lines = member_lines(*file, constructor);
    if (!constructor_lines) return fallback("a comment or other text shares the constructor's lines");
    removed.push_back(*constructor_lines);
    // A comment between the removed lines would be left where the fields
    // were, away from them.
    std::sort(removed.begin(), removed.end());
    for (std::size_t r = 0; r + 1 < removed.size(); ++r) {
        const auto between = std::string_view(text).substr(removed[r].second, removed[r + 1].first - removed[r].second);
        if (between.find("//") != std::string_view::npos || between.find("/*") != std::string_view::npos)
            return fallback("a comment stands between the members that the header replaces");
    }
    // The components, in the fields' order, with their documentation and
    // tags; on several lines when one has documentation.
    bool multiline = false;
    std::vector<std::string> components;
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const auto& field = *fields[i];
        const auto& parameter = constructor.parameters[i];
        std::string component;
        if (field.documentation) {
            multiline = true;
            const auto& doc = field.documentation->span;
            component += std::string(file_text(*file, doc));
            component += "\n";
        }
        if (!field.tags.empty()) {
            // The tags as written, from the first sigil to the declaration,
            // on one line.
            auto from = field.tags.front().span.offset;
            for (const auto& tag : field.tags) from = std::min(from, tag.span.offset);
            while (from > 0 && (text[from - 1] == '.' || text[from - 1] == '[')) --from;
            const auto written = text.substr(from, field.span.offset - from);
            if (written.find("//") != std::string::npos || written.find("/*") != std::string::npos)
                return fallback("a comment stands among the tags of the field '" + field.name + "'");
            std::string tags;
            for (const char c : written) {
                if (std::isspace(static_cast<unsigned char>(c))) {
                    if (!tags.empty() && tags.back() != ' ') tags += ' ';
                } else {
                    tags += c;
                }
            }
            component += tags;
            if (!tags.empty() && tags.back() != ' ') component += ' ';
        }
        if (field.exported) component += "export ";
        if (!field.last) component += "let ";
        component += field.name + ": " + std::string(file_text(*file, parameter.type.span));
        if (parameter.default_span) component += " " + std::string(file_text(*file, *parameter.default_span));
        components.push_back(std::move(component));
    }
    const auto class_line = file->line_of(tokens_[place.keyword].span.offset);
    auto class_indent = std::string(file->line_text(class_line));
    class_indent = class_indent.substr(0, class_indent.find_first_not_of(" \t"));
    std::string header = "(";
    for (std::size_t i = 0; i < components.size(); ++i) {
        if (multiline) {
            header += "\n";
            std::string component = components[i];
            std::string indented;
            std::size_t start = 0;
            while (start <= component.size()) {
                const auto end = component.find('\n', start);
                auto piece = component.substr(start, end == std::string::npos ? std::string::npos : end - start);
                piece.erase(0, piece.find_first_not_of(" \t"));
                indented += class_indent + "    " + piece;
                if (end == std::string::npos) break;
                indented += "\n";
                start = end + 1;
            }
            header += indented + ",";
        } else {
            header += (i ? ", " : "") + components[i];
        }
    }
    if (multiline) header += "\n" + class_indent;
    header += ")";
    // The body is gone when nothing but blanks remains in it.
    const auto open = tokens_[*place.open].span.offset;
    const auto close = tokens_[*place.close].span.offset;
    std::sort(removed.begin(), removed.end());
    bool empty_body = true;
    {
        auto at = open + 1;
        for (const auto& [from, to] : removed) {
            if (from < at || to > close) return fallback("the class's text is not laid out one member to a line");
            for (auto i = at; i < from; ++i)
                if (!std::isspace(static_cast<unsigned char>(text[i]))) empty_body = false;
            at = to;
        }
        for (auto i = at; i < close; ++i)
            if (!std::isspace(static_cast<unsigned char>(text[i]))) empty_body = false;
    }
    std::vector<DiagnosticEdit> edits;
    const auto header_at = tokens_[*place.header].span.offset;
    if (empty_body && *place.header == *place.open) {
        edits.push_back({text_span(*file, keyword.file, open, close + 1), header});
    } else {
        edits.push_back({text_span(*file, keyword.file, header_at, header_at), header + " "});
        if (empty_body) {
            auto from = open;
            while (from > 0 && (text[from - 1] == ' ' || text[from - 1] == '\t')) --from;
            edits.push_back({text_span(*file, keyword.file, from, close + 1), ""});
        } else {
            // Removed lines that only blank lines separate go as one, and
            // the blank lines after them go too where they would follow the
            // body's '(' or another blank line: the members left keep their
            // spacing, without a run of blank lines where the fields were.
            const auto blank_from = [&](std::size_t at) {
                auto end = at;
                while (end < close) {
                    auto line_end = end;
                    while (line_end < close && (text[line_end] == ' ' || text[line_end] == '\t' ||
                                                text[line_end] == '\r'))
                        ++line_end;
                    if (line_end >= close || text[line_end] != '\n') break;
                    end = line_end + 1;
                }
                return end;
            };
            std::vector<std::pair<std::size_t, std::size_t>> merged;
            for (const auto& range : removed) {
                if (!merged.empty() && blank_from(merged.back().second) >= range.first)
                    merged.back().second = range.second;
                else
                    merged.push_back(range);
            }
            for (auto [from, to] : merged) {
                auto before = from;
                while (before > open + 1 && std::isspace(static_cast<unsigned char>(text[before - 1]))) --before;
                const bool after_open = before == open + 1;
                // The line before `from` holds only blanks.
                bool after_blank = false;
                if (from > 0 && text[from - 1] == '\n') {
                    auto i = from - 1;
                    while (i > 0 && (text[i - 1] == ' ' || text[i - 1] == '\t' || text[i - 1] == '\r')) --i;
                    after_blank = i > 0 && text[i - 1] == '\n';
                }
                if (after_open || after_blank) to = std::max(to, blank_from(to));
                edits.push_back({text_span(*file, keyword.file, from, to), ""});
            }
        }
    }
    record(error.suggest("declare the fields and the constructor in a class header", std::move(edits),
                         Applicability::MachineApplicable));
}

// Whether the components of a record begin `offset` tokens ahead, just
// after its '('.
bool at_record_component(std::size_t offset) const {
    offset = skip_tags_ahead(offset);
    if (cursor_ + offset + 1 < tokens_.size() && tokens_[cursor_ + offset].kind == TokenKind::Identifier &&
        next_is(offset + 1, ":"))
        return true;
    return at_declaration(offset);
}

bool at_record() const {
    if (!at_contextual("record")) return false;
    if (next_keyword(1, "implements")) return true;
    // `record () implements I` and `record () (...)`: a record without
    // components, which the declaration refuses by name.
    if (next_is(1, "(") && next_is(2, ")") && (next_keyword(3, "implements") || next_is(3, "("))) return true;
    return next_is(1, "(") && at_record_component(2);
}

// A ';' at the top level of a record's header, which a member written
// among the components would have: the header holds components only.
void check_record_header_members() const {
    std::size_t depth = 0;
    for (std::size_t offset = 0; cursor_ + offset < tokens_.size(); ++offset) {
        const auto& token = tokens_[cursor_ + offset];
        if (token.kind == TokenKind::End) return;
        if (next_is(offset, "(") || next_is(offset, "[") || next_is(offset, "{")) ++depth;
        if (next_is(offset, ")") || next_is(offset, "]") || next_is(offset, "}")) {
            if (--depth == 0) return;
        }
        if (depth == 1 && next_is(offset, ";"))
            throw Diagnostic(token.span, "expected ',' or ')' after a record component").with_code("E0202")
                .label("a record's components are separated by ','")
                .help("write methods and static members in a body after the header, as in "
                      "'record (x: int) ( export const f = func() -> int => x; )'");
    }
}

// The initializer of an unannotated declaration, when it is a record or a
// near miss of one. Returns false when the tokens are an expression.
bool record_initializer(Declaration& result) {
    if (!at_contextual("record")) return false;
    if (next_is(1, "<")) {
        // `record<T> (x: T)`: a generic record when its generics close
        // before a '(' that begins a component; otherwise an expression.
        std::size_t offset = 2;
        std::size_t depth = 1;
        while (cursor_ + offset < tokens_.size() && depth > 0) {
            const auto& token = tokens_[cursor_ + offset];
            if (token.kind == TokenKind::End || next_is(offset, ";") || next_is(offset, "(")) break;
            if (next_is(offset, "<")) ++depth;
            if (next_is(offset, ">")) --depth;
            ++offset;
        }
        if (depth != 0 || !next_is(offset, "(") || !at_record_component(offset + 1)) return false;
        record_declaration(result);
        return true;
    }
    if (!at_record()) return false;
    record_declaration(result);
    return true;
}

// After an initializer that is the bare name `record`: `record: Base (...)`.
void check_record_expression(const Declaration& result) {
    if (result.type || !result.initializer || result.initializer->kind != Expr::Kind::Name ||
        result.initializer->text != "record" || !at(":"))
        return;
    throw Diagnostic(current().span, "expected ';'").with_code("E0201")
        .label("the initializer ends after the name 'record'")
        .help("a record has no base class");
}

// `let p: record (x: int) = q;`: a record is not written in a type position.
void check_record_type(const Declaration& result) {
    if (!result.type || result.type->name != "record" || !result.type->arguments.empty() || !at("(")) return;
    throw Diagnostic(current().span, "unexpected '(' after the type 'record'").with_code("E0202")
        .label("a type ends before this")
        .help("a record is declared as 'const Name = record (...);' and named by that name in a type");
}

// `record [generics] (components) [implements I, ...] [( members )]`
// (Types.md, Records). The components are a header, as a class's are
// (class_header): each declares a field and a parameter of the record's
// one constructor, in order, `last` unless written `let`, and the record
// exports every component. The body holds methods, `mut` methods, static
// members and nested helpers; lowering refuses an instance field there.
void record_declaration(Declaration& result) {
    progress::report(progress::Stage::Parse, "Record", result.name, &current().span, progress::Kind::Declaration);
    const auto& word = advance();
    auto syntax = std::make_shared<RecordSyntax>();
    syntax->keyword = word.span;
    result.kind = Declaration::Kind::Class;
    result.generics = generic_parameters();
    if (at("implements")) {
        // The 0.3.0 order, `record implements I (...)`: read on, so that
        // the rest of the record is known.
        const auto implements = advance().span;
        syntax->problems.emplace_back(implements, "'implements' follows a record's components");
        if (at_end())
            throw Diagnostic(after_previous(), "expected an interface after 'implements'").with_code("E0206")
                .label("the file ends before the interfaces of the record")
                .help("name an interface, as in 'record (name: string) implements Named'");
        do {
            result.interfaces.push_back(type());
        } while (match(","));
    }
    if (at("(") && next_is(1, ")")) {
        syntax->problems.emplace_back(current().span, "a record needs at least one component");
        advance();
        syntax->close = current().span;
        advance();
    } else {
        if (!at("(")) expected("'('", "(");
        check_record_header_members();
        class_header(result, true);
        syntax->close = *result.header_close;
    }
    // Every component of a record is exported.
    for (auto& member : result.members)
        if (member.component) member.exported = true;
    if (match("implements")) {
        if (at_end())
            throw Diagnostic(after_previous(), "expected an interface after 'implements'").with_code("E0206")
                .label("the file ends before the interfaces of the record")
                .help("name an interface, as in 'record (name: string) implements Named'");
        do {
            result.interfaces.push_back(type());
        } while (match(","));
    }
    if (at("(")) declaration_body(result, "a record");
    result.record = std::move(syntax);
}

// `with(source) { name: value, ... }` (Types.md, Records), also
// written `new with(...)`; `start` is the first token. A copy begins at
// `with (`. The source is one expression in
// parentheses; the braces are required and may be empty.
Expr copy_expression(std::size_t start) {
    advance(); // with
    expect("(");
    if (at(")"))
        throw Diagnostic(current().span, "expected the record to copy").with_code("E0202")
            .label("expected an expression, found ')'")
            .help("write the record to copy in the parentheses: 'with(source) { }'");
    auto source = expression();
    if (!at(")"))
        throw Diagnostic(current().kind == TokenKind::End ? after_previous() : current().span,
                         "expected ')' after the record to copy").with_code("E0202")
            .label(current().kind == TokenKind::End ? "expected ')' before the end of the file"
                                                    : "expected ')', " + found_text(current()))
            .help("a copy has one source: 'with(source) { field: value }'");
    advance();
    if (!at("{")) {
        throw Diagnostic(current().kind == TokenKind::End ? after_previous() : current().span,
                         "expected '{' after 'with(...)'")
            .with_code("E0202")
            .label(current().kind == TokenKind::End ? "expected '{' before the end of the file"
                                                    : "expected '{', " + found_text(current()))
            .help("a copy lists its replacements in braces, which may be empty: 'with(source) { }'");
    }
    advance();
    auto result = make_expression(Expr::Kind::Copy, tokens_[start].span);
    result.operands.push_back(std::move(source));
    result.labels.emplace_back();
    result.label_spans.push_back(tokens_[start].span);
    while (!at("}")) {
        if (current().kind != TokenKind::Identifier) {
            if (current().kind == TokenKind::End) expected("'}'", "}");
            throw Diagnostic(current().span, "expected a field name").with_code("E0202")
                .label("expected a field name, " + found_text(current()))
                .help("a replacement is written 'field: value'");
        }
        const auto& name = advance();
        if (!at(":")) {
            throw Diagnostic(current().kind == TokenKind::End ? after_previous() : current().span,
                             "expected ':' after the field name").with_code("E0202")
                .label(current().kind == TokenKind::End ? "expected ':' before the end of the file"
                                                        : "expected ':', " + found_text(current()))
                .help("a replacement is written 'field: value', and names a field of the record itself");
        }
        advance();
        result.labels.push_back(name.text);
        result.label_spans.push_back(name.span);
        result.operands.push_back(expression());
        if (!match(",")) break;
    }
    expect("}");
    result.span = span_from(start);
    return result;
}

// After the word of an accessor clause (Records030.md, Interface properties
// and Virtual accessors): the dispatch words `.virtual` and `.override`, which
// may be separated by spaces or comments, and the bodyless form `| get;` of
// an interface property. Returns true when the clause ended with its ';'.
bool accessor_clause_form(AccessorClause& clause, Declaration::Kind owner) {
    const auto written_before = clause.dispatch_words.size();
    std::vector<Span> dots;
    while (at(".")) {
        dots.push_back(current().span);
        advance();
        // `override` is a keyword and `virtual` a contextual word.
        if (!(current().kind == TokenKind::Identifier && current().text == "virtual") && !at("override")) {
            throw Diagnostic(current().kind == TokenKind::End ? after_previous() : current().span,
                             "expected 'virtual' or 'override' after '.'").with_code("E0202")
                .label(current().kind == TokenKind::End ? "expected 'virtual' or 'override' before the end of the file"
                                                        : "expected 'virtual' or 'override', " + found_text(current()))
                .help("an accessor clause is '| get:', '| virtual get:' or '| override get:'");
        }
        const auto& word = advance();
        // A word written before the keyword and again after the dot.
        const auto first = std::find_if(clause.dispatch_words.begin(), clause.dispatch_words.end(),
                                        [&](const auto& written) { return written.first == word.text; });
        if (first != clause.dispatch_words.end()) {
            record(Diagnostic(word.span, "the modifier '" + word.text + "' is written twice").with_code("E0274")
                       .label("written again here").label(first->second, "first written here"));
            dots.pop_back();
            continue;
        }
        clause.dispatch_words.emplace_back(word.text, word.span);
        if (clause.dispatch == AccessorClause::Dispatch::None)
            clause.dispatch = word.text == "virtual" ? AccessorClause::Dispatch::Virtual
                                                     : AccessorClause::Dispatch::Override;
    }
    // `get.virtual` and `get.override` are retired for `virtual get` and
    // `override get` (E0273); a stacked form becomes `override virtual get`.
    if (clause.dispatch_words.size() > written_before) {
        const auto keyword = clause.setter ? std::string("set") : std::string("get");
        std::string form = keyword;
        bool has_override = false;
        bool has_virtual = false;
        for (auto i = written_before; i < clause.dispatch_words.size(); ++i) {
            form += "." + clause.dispatch_words[i].first;
            has_override = has_override || clause.dispatch_words[i].first == "override";
            has_virtual = has_virtual || clause.dispatch_words[i].first == "virtual";
        }
        const auto inserted = std::string(has_override ? "override" : "") +
                              (has_override && has_virtual ? " " : "") + (has_virtual ? "virtual" : "");
        std::vector<Span> deleted;
        for (auto i = written_before; i < clause.dispatch_words.size(); ++i) {
            deleted.push_back(dots[i - written_before]);
            deleted.push_back(clause.dispatch_words[i].second);
        }
        record(retired_dot_form(clause.keyword, deleted, form,
                                inserted + " " + keyword, inserted, clause.keyword,
                                "a dispatch word stands before 'get' or 'set'"));
    }
    if (!at(";")) return false;
    if (owner != Declaration::Kind::Interface) {
        throw Diagnostic(current().span, "expected ':' after '" + std::string(clause.setter ? "set" : "get") + "'")
            .with_code("E0202")
            .label("expected ':' and a body, found ';'")
            .help("a clause without a body, '| get;', declares an interface property; in a class write "
                  "'| get: <expression>;'");
    }
    clause.bodyless = true;
    advance();
    return true;
}

// Anonymous records (Types.md, Anonymous records). `record` begins an
// anonymous record type in a type position when '(' follows it; a '{' there
// is the value syntax written where a type goes, which is reported. Lowering
// checks the fields (E0570): the parser reads a `let` word, a default value
// and tags so that each is reported where it is written.
//   type  := 'record' '(' field {',' field} [','] ')'
//   field := {tag} ['let'] name ':' type ['=' expression]
bool at_anonymous_record_type() const {
    return at_contextual("record") && (next_is(1, "(") || next_is(1, "{"));
}

TypeSyntax anonymous_record_type() {
    advance(); // record
    if (at("{"))
        throw Diagnostic(current().span, "an anonymous record type lists its fields in parentheses").with_code("E0202")
            .label("'{' begins a record value, not a type")
            .help("write the type as 'record (x: int, y: int)'; 'record { x: 1, y: 2 }' is a value of it");
    expect("(");
    auto fields = std::make_shared<std::vector<RecordTypeField>>();
    TypeSyntax result{};
    while (!at_end() && !at(")")) {
        const nesting::Level level(current().span);
        RecordTypeField field{};
        field.tags = tag_list();
        if (next_keyword(0, "let")) field.let_word = advance().span;
        const auto& name = declared_name();
        field.name = name.text;
        field.name_span = name.span;
        if (!at(":")) {
            throw Diagnostic(current().kind == TokenKind::End ? after_previous() : current().span,
                             "expected ':' and a type after the field name")
                .with_code("E0202")
                .label(current().kind == TokenKind::End ? "expected ':' before the end of the file"
                                                        : "expected ':', " + found_text(current()))
                .help("an anonymous record's fields are written 'name: Type', as in 'record (x: int, y: int)'");
        }
        advance();
        result.arguments.push_back(type());
        if (at("=")) {
            const auto equals = cursor_;
            advance();
            (void)expression();
            field.default_value = span_from(equals);
        }
        fields->push_back(std::move(field));
        if (!match(",")) break;
    }
    expect(")");
    result.name = "[record]";
    result.record_fields = std::move(fields);
    return result;
}

// At `record` in an expression: a record value follows when '{' does, and
// then '}' or a field name and ':'. `record` stays a name anywhere else.
bool at_record_value() const {
    if (!at_contextual("record") || !next_is(1, "{")) return false;
    if (next_is(2, "}")) return true;
    return cursor_ + 3 < tokens_.size() && tokens_[cursor_ + 2].kind == TokenKind::Identifier && next_is(3, ":");
}

// `record { name: value, ... }`: the values in written order.
Expr record_value(std::size_t start) {
    advance(); // record
    advance(); // {
    auto result = make_expression(Expr::Kind::RecordValue, tokens_[start].span);
    while (!at("}")) {
        if (current().kind != TokenKind::Identifier) {
            if (current().kind == TokenKind::End) expected("'}'", "}");
            throw Diagnostic(current().span, "expected a field name").with_code("E0202")
                .label("expected a field name, " + found_text(current()))
                .help("a record value lists its fields as 'name: value'");
        }
        const auto& name = advance();
        if (!at(":")) {
            throw Diagnostic(current().kind == TokenKind::End ? after_previous() : current().span,
                             "expected ':' after the field name").with_code("E0202")
                .label(current().kind == TokenKind::End ? "expected ':' before the end of the file"
                                                        : "expected ':', " + found_text(current()))
                .help("a record value lists its fields as 'name: value'");
        }
        advance();
        result.field_names.push_back(name.text);
        result.field_spans.push_back(name.span);
        result.operands.push_back(expression());
        if (!match(",")) break;
    }
    expect("}");
    result.span = span_from(start);
    return result;
}

// Whether an anonymous class body holds only exported, typed `let` instance
// fields: the body an anonymous record replaces (E0298).
static bool fields_only_body(const Declaration& body) {
    if (body.base || !body.interfaces.empty() || body.members.empty()) return false;
    return std::ranges::all_of(body.members, [](const Declaration& member) {
        return member.kind == Declaration::Kind::Binding && !member.static_member && !member.override_member &&
               !member.constant && !member.last && member.exported && member.type && member.accessors.empty() &&
               member.tags.empty() && !member.promote_import && member.overloads.empty() &&
               !member.component && member.name != "_" &&
               !(member.initializer && member.initializer->kind == Expr::Kind::Import);
    });
}

// Whether `tokens` hold a comparison that could have a value of an anonymous
// class as an operand: `==`, `!=`, `===` or `!==` with no literal beside it
// (both operands have one type, so a literal operand makes it a scalar,
// string or boolean comparison). The anonymous record the fix writes compares
// its fields, where the class compared by identity.
static bool may_compare_instances(const std::vector<Token>& tokens) {
    const auto literal = [](const Token& token) {
        return token.kind == TokenKind::Integer || token.kind == TokenKind::Float ||
               (token.kind == TokenKind::String && !token.parts) ||
               (token.kind == TokenKind::Keyword && (token.text == "true" || token.text == "false"));
    };
    for (std::size_t index = 0; index < tokens.size(); ++index) {
        const auto& token = tokens[index];
        if (token.kind == TokenKind::String && token.parts) {
            for (const auto& part : *token.parts) {
                if (part.kind == InterpolationPart::Kind::Hole && may_compare_instances(part.tokens)) return true;
            }
        }
        if (token.kind != TokenKind::Symbol ||
            (token.text != "==" && token.text != "!=" && token.text != "===" && token.text != "!==")) {
            continue;
        }
        const bool before = index > 0 && literal(tokens[index - 1]);
        const bool after = index + 1 < tokens.size() && literal(tokens[index + 1]);
        if (!before && !after) return true;
    }
    return false;
}

// The anonymous class is retired (E0298). `start` and `close` are the
// tokens of `class` and of the ')' that ends the body. A fields-only body is
// an anonymous record: the fix writes its type where no field has an
// initializer; where every field has one and the class is constructed right
// here, by `new class (...)()` or as the annotation of `= new`, it writes the
// record value with the initializers, in written order, and the type. Any
// other body has no fix: a named class, a record or a closure is the author's
// choice. Nor is there a fix where the file compares values that could be of
// the class: `==` on the class is identity and on the record it is
// structural, a change the author makes by hand.
void retired_anonymous_class(const Declaration& body, std::size_t start, std::size_t close) {
    const auto& keyword = tokens_[start].span;
    auto error = Diagnostic(keyword, "the anonymous class is retired").with_code("E0298")
                     .label("an anonymous class");
    const auto file = SourceMap::global().find(keyword.file);
    if (!fields_only_body(body) || !file) {
        error.note("an anonymous class with methods, accessors, tags, a base, interfaces or fields that are not "
                   "exported 'let' fields is a class of its own")
            .help("declare a named class, a record or a closure in its place");
        record(error);
        return;
    }
    error.note("a body of exported 'let' fields is an anonymous record: 'record (x: int)' is its type and "
               "'record { x: 1 }' a value of it, whose fields are 'last'");
    const auto text = [&](const Span& span) { return std::string(file_text(*file, span)); };
    std::string type_text = "record (";
    std::string value_text = "record { ";
    std::size_t initialized = 0;
    for (const auto& member : body.members) {
        const bool first = &member == &body.members.front();
        type_text += (first ? "" : ", ") + member.name + ": " + text(member.type->span);
        value_text += (first ? "" : ", ") + member.name + ": " +
                      (member.initializer ? text(member.initializer->span) : std::string("..."));
        if (member.initializer) ++initialized;
    }
    type_text += ")";
    value_text += " }";
    const auto through = [&](std::size_t from, std::size_t to) {
        auto span = tokens_[from].span;
        span.length = tokens_[to].span.offset + tokens_[to].span.length - span.offset;
        return span;
    };
    const bool all = initialized == body.members.size();
    if (may_compare_instances(tokens_)) {
        error.help("this file compares values with '==', '!=', '===' or '!==', and an anonymous record compares its "
                   "fields where the class compares identity, so the fix is not offered: write the type as '" +
                   type_text + "' and construct each value with every field, as in '" + value_text +
                   "', then check each comparison");
        record(error);
        return;
    }
    const bool constructed = start > 0 && tokens_[start - 1].kind == TokenKind::Keyword &&
                             tokens_[start - 1].text == "new" && close + 2 < tokens_.size() &&
                             tokens_[close + 1].text == "(" && tokens_[close + 2].text == ")";
    const auto after_new = [&](std::size_t index) {
        if (index >= tokens_.size()) return false;
        const auto& token = tokens_[index];
        return token.kind == TokenKind::End ||
               (token.kind == TokenKind::Symbol &&
                (token.text == ";" || token.text == "," || token.text == ")" || token.text == "]" ||
                 token.text == "}"));
    };
    const bool annotation = close + 3 < tokens_.size() && tokens_[close + 1].text == "=" &&
                            tokens_[close + 2].kind == TokenKind::Keyword && tokens_[close + 2].text == "new" &&
                            after_new(close + 3);
    if (constructed && all) {
        error.suggest("construct the anonymous record", {{through(start - 1, close + 2), value_text}},
                      Applicability::MachineApplicable);
    } else if (annotation && all) {
        error.suggest("write the anonymous record type and a value of it",
                      {{through(start, close), type_text}, {tokens_[close + 2].span, value_text}},
                      Applicability::MachineApplicable);
    } else if (initialized == 0 && !constructed && !annotation) {
        error.suggest("write the anonymous record type", through(start, close), type_text,
                      Applicability::MachineApplicable);
    } else {
        error.help("write the type as '" + type_text + "', and construct each value with every field, as in '" +
                   value_text + "'");
    }
    record(error);
}
