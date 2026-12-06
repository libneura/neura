// Reserved words used as names (docs/diagnostics/E0284.md). The lexer gives
// a reserved word as an identifier, so a program that names something with
// one parses and lowers with its old meaning; this pass, at the end of
// lowering, reports each such declaration once, as a retired form, so that
// one run lists every site.
//
// A reserved word may name a member that is a value (a field, a method or
// function, a property, a constant or global of a class, record, interface
// or module): as its declared name, after `.` or `?.`, and as a label that
// names a member or a payload field. A declaration that introduces a type or
// a namespace (a class, record, interface, enum, type alias or module) never
// takes one, whatever its owner; nor does anything else a program declares.
// A member so named and reached by its bare name is E0284 at that use:
// `find`, which resolves every name written without a receiver, records it.
//
// The fix renames a local, a parameter, a global or a function that is not
// a member to the word with `_` appended, at the declaration and at every
// use that lowering resolved to it. It is offered only when every node that
// names the declaration is placed and the new name is not already used in
// a file it edits. A type, an import alias, a type parameter or a variant
// is also named where lowering leaves no node (a type position, a pattern),
// so it gets no fix. A bare member use gets the receiver that reaches the
// same member there, when one does: `instance.` in an instance context of
// its class or a class derived from it, the class's name for a static
// member, the module's name for a member of a module, each only when that
// name resolves to the owner at the use.

namespace {

bool name_character(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

// The span of `word` at the start of `at`, if the source there is that word
// as a whole name.
std::optional<Span> word_at_start(const Span& at, std::string_view word) {
    if (at.file.empty() || at.length < word.size()) return std::nullopt;
    const auto file = SourceMap::global().find(at.file);
    if (!file) return std::nullopt;
    const auto& text = file->text();
    const auto offset = at.offset;
    if (offset + word.size() > text.size() || text.compare(offset, word.size(), word) != 0) return std::nullopt;
    if (offset > 0 && name_character(text[offset - 1])) return std::nullopt;
    if (offset + word.size() < text.size() && name_character(text[offset + word.size()])) return std::nullopt;
    return source_span(at.file, offset, word.size());
}

// The span of the first whole occurrence of `word` inside `at`.
std::optional<Span> word_within(const Span& at, std::string_view word) {
    if (at.file.empty()) return std::nullopt;
    const auto file = SourceMap::global().find(at.file);
    if (!file) return std::nullopt;
    const auto& text = file->text();
    const auto end = std::min(text.size(), at.offset + std::max<std::size_t>(at.length, word.size()));
    for (auto from = at.offset; from < end;) {
        const auto found = text.find(word, from);
        if (found == std::string::npos || found + word.size() > end) break;
        const bool before = found > 0 && name_character(text[found - 1]);
        const bool after = found + word.size() < text.size() && name_character(text[found + word.size()]);
        if (!before && !after) return source_span(at.file, found, word.size());
        from = found + 1;
    }
    return std::nullopt;
}

} // namespace

bool Lowering::member_name_allowed(SymbolId id) const {
    const auto& item = symbol(id);
    // Only a value may be a member with a reserved name: a type or a
    // namespace never takes one (an alias is a type alias once declared).
    if (item.kind != SymbolKind::Field && item.kind != SymbolKind::Function && item.kind != SymbolKind::Global)
        return false;
    if (item.owner == no_symbol || item.owner >= program_.symbols.size()) return false;
    const auto owner = symbol(item.owner).kind;
    return owner == SymbolKind::Class || owner == SymbolKind::Interface || owner == SymbolKind::Module;
}

void Lowering::record_bare_member_use(SymbolId id, const Context& context, const Span& span) {
    if (!member_name_allowed(id)) return;
    const auto& name = symbol(id).name;
    const auto at = word_at_start(span, name);
    if (!at) return;
    const auto written = name_span(id);
    if (written.file == at->file && written.offset == at->offset) return;
    const auto key = std::make_pair(at->file, at->offset);
    if (bare_member_uses_.contains(key)) return;
    // The receiver that reaches this member here, if one does.
    std::string receiver;
    try {
        const auto owner = symbol(id).owner;
        const auto resolves = [&](SymbolId target) {
            return find_unrecorded(symbol(target).name, context, *at) == target;
        };
        if (is_static_scope(symbol(owner))) {
            const auto cls = symbol(owner).owner;
            if (cls != no_symbol && resolves(cls)) receiver = symbol(cls).name;
        } else if (class_or_interface(symbol(owner).kind)) {
            // The receiver's class is the owner or reaches it through its
            // bases or the interfaces it implements or extends.
            std::set<SymbolId> seen;
            std::function<bool(SymbolId)> reaches = [&](SymbolId c) {
                if (c == no_symbol || c >= program_.symbols.size() || !seen.insert(c).second) return false;
                if (c == owner) return true;
                if (reaches(symbol(c).base)) return true;
                for (const auto& face : symbol(c).interfaces)
                    if (reaches(face.symbol)) return true;
                return false;
            };
            const bool derived = context.receiver != no_symbol && class_or_interface(symbol(context.receiver).kind) &&
                                 reaches(context.receiver);
            if (derived && find_unrecorded("instance", context, *at) == no_symbol) receiver = "instance";
        } else if (symbol(owner).kind == SymbolKind::Module && resolves(owner)) {
            receiver = symbol(owner).name;
        }
    } catch (const Diagnostic&) {
        receiver.clear();
    }
    bare_member_uses_.emplace(key, BareMemberUse{*at, id, receiver});
}

// `nameof` takes a path, not an expression, so `instance.` cannot reach a
// member there: its owner's name does, for an instance member as for a
// static one, when that name resolves to the owner at the use.
void Lowering::qualify_bare_name_of(SymbolId id, const Context& context, const Span& span) {
    const auto at = word_at_start(span, symbol(id).name);
    if (!at) return;
    const auto found = bare_member_uses_.find({at->file, at->offset});
    if (found == bare_member_uses_.end()) return;
    auto owner = symbol(id).owner;
    if (is_static_scope(symbol(owner))) owner = symbol(owner).owner;
    found->second.receiver.clear();
    try {
        if (owner != no_symbol && find_unrecorded(symbol(owner).name, context, *at) == owner)
            found->second.receiver = symbol(owner).name;
    } catch (const Diagnostic&) {
    }
}

void Lowering::check_reserved_names(SymbolId first) {
    // The declarations to report, keyed by where their name is written, so
    // that the copies lowering makes of a declaration (overload branches,
    // specializations, synchronized copies) are reported once.
    struct Site {
        std::string word;
        Span name;
        std::set<SymbolId> symbols;
        // Whether every place that names it is a node or a label of lowering:
        // a type's or an alias's name in a type position is not, nor is a
        // variant's in a pattern, so those get no fix.
        bool renamable = true;
        // A node that names it at a place this pass cannot locate.
        bool unplaced = false;
        // A binding written `{ label }`, whose name is also the field's.
        bool shorthand = false;
        // A class, record, interface, enum, type alias or module.
        bool type_or_namespace = false;
        // The name an import statement binds.
        bool import_alias = false;
    };
    std::map<std::pair<std::string, std::size_t>, Site> sites;
    std::map<SymbolId, std::pair<std::string, std::size_t>> site_of;
    std::set<SymbolId> members;
    // Where a member's name is written. A record component (or a class
    // header's) declares a field and a parameter of the header constructor
    // with one name: the parameter is the member's, so it is not reported.
    std::set<std::pair<std::string, std::size_t>> member_names;
    for (SymbolId id = first; id < program_.symbols.size(); ++id) {
        if (!reserved_name(symbol(id).name) || !member_name_allowed(id)) continue;
        const auto written = name_span(id);
        member_names.emplace(written.file, written.offset);
    }
    for (SymbolId id = first; id < program_.symbols.size(); ++id) {
        const auto& item = symbol(id);
        if (item.kind == SymbolKind::File || !reserved_name(item.name)) continue;
        if (member_name_allowed(id)) {
            members.insert(id);
            continue;
        }
        const auto written = name_span(id);
        const auto at = word_at_start(written, item.name) ? word_at_start(written, item.name)
                                                          : word_within(written, item.name);
        if (!at) continue;
        const auto key = std::make_pair(at->file, at->offset);
        if (member_names.contains(key) || member_names.contains({written.file, written.offset})) continue;
        auto& site = sites[key];
        site.word = item.name;
        site.name = *at;
        site.symbols.insert(id);
        site.renamable = site.renamable && (item.kind == SymbolKind::Local || item.kind == SymbolKind::Parameter ||
                                            item.kind == SymbolKind::Global || item.kind == SymbolKind::Function);
        site.shorthand = site.shorthand || shorthand_bindings_.contains(id);
        site.type_or_namespace = site.type_or_namespace || class_or_interface(item.kind) ||
                                 item.kind == SymbolKind::Enum || item.kind == SymbolKind::Alias ||
                                 item.kind == SymbolKind::Module;
        site.import_alias = site.import_alias || item.kind == SymbolKind::Import;
        site_of[id] = key;
    }
    // A name that `import { ... } from M;` lists is bound bare, under its
    // own spelling or the one after `as` (Modules.md, Imports). It is no
    // symbol, so it is reported from the statement. An import's alias is a
    // symbol and is among the sites above.
    const std::function<void(const Declaration&)> listed_imports = [&](const Declaration& decl) {
        for (const auto& item : decl.import_items) {
            if (!reserved_name(item.alias)) continue;
            auto error = Diagnostic(item.alias_span, "'" + item.alias + "' is a reserved word").with_code("E0284");
            if (item.alias_span.offset != item.name_span.offset)
                error.label("an import alias is a name").help("a reserved word names only a member; choose another alias");
            else
                error.label("this would bind '" + item.name + "' as a name")
                    .help("bind it under another name, as in '" + item.name +
                          " as name', or reach it through the module's alias");
            report_retired_form(std::move(error));
        }
        for (const auto& member : decl.members) listed_imports(member);
    };
    if (files_)
        for (const auto& file : *files_)
            for (const auto& statement : file.statements)
                if (statement.kind == StmtKind::Binding && statement.declaration) listed_imports(*statement.declaration);
    if (sites.empty() && members.empty()) return;

    // The places that name each declaration: references that lowering
    // resolved to it (a node whose span begins with the name) and the
    // labels and `nameof` operands that name it.
    std::map<std::pair<std::string, std::size_t>, std::map<std::size_t, Span>> uses;
    const auto use = [&](const Span& span, SymbolId id) {
        if (id == no_symbol || id >= program_.symbols.size()) return;
        if (const auto found = site_of.find(id); found != site_of.end()) {
            const auto& declared = sites[found->second].name;
            // A node that encloses the declared name is the declaration's
            // own (`last last = ...` begins with the modifier `last`).
            const bool encloses = span.file == declared.file && span.offset < declared.offset &&
                                  declared.offset < span.offset + span.length;
            if (encloses) return;
            if (const auto at = word_at_start(span, symbol(id).name)) {
                uses[found->second].emplace(at->offset, *at);
            } else if (const auto inside = word_within(span, symbol(id).name)) {
                // The declaration's own node (`let name = ...`) holds the
                // name past its start; any other such node is not placed.
                auto& site = sites[found->second];
                if (inside->file != site.name.file || inside->offset != site.name.offset) site.unplaced = true;
            }
        }
    };
    std::function<void(const IrNode&)> visit = [&](const IrNode& node) {
        use(node.span, node.symbol);
        for (const auto& operand : node.operands) visit(operand);
        for (const auto& child : node.body) visit(child);
        for (const auto& child : node.alternative) visit(child);
    };
    for (const auto& body : program_.bodies)
        for (const auto& node : body.instructions) visit(node);
    for (const auto& [span, id] : program_.name_uses) {
        if (const auto found = site_of.find(id); found != site_of.end()) {
            if (const auto at = word_at_start(span, symbol(id).name)) uses[found->second].emplace(at->offset, *at);
        }
    }

    for (const auto& [key, site] : sites) {
        auto error = Diagnostic(site.name, "'" + site.word + "' is a reserved word").with_code("E0284")
                         .label("a reserved word names only a member");
        std::vector<DiagnosticEdit> edits{{site.name, site.word + "_"}};
        if (const auto found = uses.find(key); found != uses.end())
            for (const auto& [offset, span] : found->second)
                if (offset != site.name.offset || span.file != site.name.file) edits.push_back({span, site.word + "_"});
        // The new name must not be one that a file it edits already uses,
        // or a use could come to mean another declaration.
        bool taken = false;
        for (const auto& edit : edits)
            if (const auto file = SourceMap::global().find(edit.span.file))
                taken = taken || word_within(Span{edit.span.file, 1, 1, 0, file->text().size()}, site.word + "_");
        if (site.shorthand) {
            error.help("'{ " + site.word + " }' binds the field to a local named '" + site.word +
                       "'; write '{ " + site.word + ": name }' to bind it to another name");
            report_retired_form(std::move(error));
            continue;
        }
        if (site.type_or_namespace) {
            error.help("a class, record, interface, enum, type alias or module never takes a reserved word, "
                       "even as a member; choose another name");
            report_retired_form(std::move(error));
            continue;
        }
        if (site.import_alias) {
            error.help("an import alias is a name of the file or module; choose another alias, with 'as'");
            report_retired_form(std::move(error));
            continue;
        }
        if (site.renamable && !site.unplaced && !taken)
            error.suggest("rename it to '" + site.word + "_'", std::move(edits), Applicability::MachineApplicable);
        error.help("a reserved word may name a value member of a class, record, interface or module; "
                   "choose a name that says what the value is");
        report_retired_form(std::move(error));
    }
    for (const auto& [key, use] : bare_member_uses_) {
        if (use.member < first || !members.contains(use.member)) continue;
        const auto& word = symbol(use.member).name;
        const auto owner = symbol(use.member).owner;
        auto error = Diagnostic(use.span, "'" + word + "' is a reserved word").with_code("E0284")
                         .label("a member with this name is reached only through a receiver");
        if (is_static_scope(symbol(owner)))
            error.note("write '" + symbol(symbol(owner).owner).name + "." + word + "'");
        else if (class_or_interface(symbol(owner).kind))
            error.note("in its class, write '" + (use.receiver.empty() ? std::string("instance") : use.receiver) +
                       "." + word + "'");
        if (!use.receiver.empty()) {
            if (const auto before = source_span(use.span.file, use.span.offset, 0))
                error.suggest("reach it through '" + use.receiver + "'", {{*before, use.receiver + "."}},
                              Applicability::MachineApplicable);
        }
        error.help("give the member a name that is not a reserved word");
        report_retired_form(std::move(error));
    }
}
