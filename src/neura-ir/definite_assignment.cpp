#include "definite_assignment.hpp"
#include "parser/html_template.hpp"

#include "parser/syntax.hpp"

#include <algorithm>
#include <functional>
#include <map>
#include <optional>
#include <string_view>
#include <vector>

namespace neura {
namespace {

using ExprKind = Expr::Kind;
using StmtKind = Statement::Kind;

// The state of one deferred binding on the paths that reach a point. This
// follows the Flow of reference_initialization.cpp, with the assignments and
// a skipping path kept for the diagnostics.
enum class State { Unassigned, Assigned, MaybeAssigned };

// A path on which a binding stays unassigned, for a secondary label.
struct Skip {
    Span span;
    std::string text;
};

struct Slot {
    State state = State::Unassigned;
    // The assignments that ran on some path to this point, in source order.
    std::vector<Span> assignments;
    // When MaybeAssigned: a branch on which the binding is not assigned.
    std::optional<Skip> skip;
};

struct Flow {
    std::vector<Slot> slots;
    bool reachable = true;
    bool breaks = false;
    bool continues = false;
};

Flow fork(const Flow& input) {
    return {input.slots, input.reachable};
}

void add_assignment(std::vector<Span>& assignments, const Span& span) {
    const auto same = [&](const Span& other) { return other.file == span.file && other.offset == span.offset; };
    if (std::ranges::none_of(assignments, same)) assignments.push_back(span);
    // Stable, so that spans at the same offset in different files keep their
    // order whatever the standard library (W13).
    std::ranges::stable_sort(assignments, {}, &Span::offset);
}

// Merges one reachable arm of a branch into `output`. `reason` describes the
// arm for a binding that the arm leaves unassigned.
void merge(Flow& output, Flow arm, const std::optional<Skip>& reason) {
    output.breaks |= arm.breaks;
    output.continues |= arm.continues;
    if (!arm.reachable) return;
    for (auto& slot : arm.slots) {
        if (slot.state == State::Unassigned || (slot.state == State::MaybeAssigned && !slot.skip)) slot.skip = reason;
    }
    if (!output.reachable) {
        output.slots = std::move(arm.slots);
        output.reachable = true;
        return;
    }
    const auto size = std::max(output.slots.size(), arm.slots.size());
    output.slots.resize(size);
    arm.slots.resize(size);
    for (std::size_t i = 0; i < size; ++i) {
        auto& slot = output.slots[i];
        const auto& other = arm.slots[i];
        if (slot.state != other.state) {
            if (slot.state == State::Assigned) slot.skip = other.skip;
            slot.state = State::MaybeAssigned;
        }
        if (!slot.skip) slot.skip = other.skip;
        for (const auto& assignment : other.assignments) add_assignment(slot.assignments, assignment);
    }
}

// After the last arm: only a binding assigned on some paths keeps a skip.
void settle(Flow& flow) {
    for (auto& slot : flow.slots) {
        if (slot.state != State::MaybeAssigned) slot.skip.reset();
    }
}

std::optional<bool> literal_condition(const Expr& expr) {
    return expr.kind == ExprKind::Boolean ? std::optional{expr.text == "true"} : std::nullopt;
}

// The first `length` bytes of `span`, for a keyword or a name that starts it.
Span head(Span span, std::size_t length) {
    span.length = std::min(span.length, length);
    return span;
}

struct Binding {
    std::string name;
    Span declaration;
    bool field;
    // A `last` binding is assigned exactly once; a `let` field at least once.
    bool once = true;
    // The number of loops around the declaration.
    std::size_t loops;
};

struct Loop {
    Span head;
};

class Checker {
public:
    Checker(std::span<const DeferredField> fields, DefiniteAssignmentOptions options) : options_(options) {
        scopes_.emplace_back();
        for (const auto& field : fields) {
            scopes_.back().insert_or_assign(field.name, bindings_.size());
            bindings_.push_back({field.name, field.declaration, true, field.once, 0});
        }
    }

    void initializer(const Expr& expr, std::string_view field, const std::set<std::string, std::less<>>& unready,
                     bool header) {
        // `instance.f`, outside a closure, is the bare read `f`: the same
        // rule on earlier and later fields and on methods applies to it.
        std::set<const Expr*> qualified;
        const std::function<void(const Expr&)> reads = [&](const Expr& found) {
            if (found.kind == ExprKind::Lambda || found.kind == ExprKind::Generator || found.html_factory) return;
            if (found.kind == ExprKind::Member && found.operands.size() == 1 && instance_name(found.operands.front()))
                if (member_named(found.text)) qualified.insert(&found.operands.front());
            for (const auto& operand : found.operands) reads(operand);
            if (found.match) {
                reads(found.match->expressions.front());
                for (const auto& arm : found.match->arms) {
                    begin_arm(arm);
                    if (arm.guard) reads(*arm.guard);
                    reads(*arm.value);
                    scopes_.pop_back();
                }
            }
        };
        reads(expr);
        scan(expr, [&](const Expr& found) {
            std::string what;
            if (qualified.contains(&found)) return;
            if (found.kind == ExprKind::Member && found.operands.size() == 1 && qualified.contains(&found.operands.front())) {
                const auto* member = member_named(found.text);
                if (member->method) what = "uses method '" + member->name + "'";
                else if (unready.contains(member->name)) what = "reads field '" + member->name + "'";
            } else if (instance_name(found) || super_name(found)) {
                what = "uses '" + found.text + "'";
            } else if (const auto* member = bare_member(found)) {
                if (member->method) what = "uses method '" + member->name + "'";
                else if (unready.contains(member->name)) what = "reads field '" + member->name + "'";
            }
            if (what.empty()) return;
            // A header's constructor stores the components, then runs the
            // initializers; a written 'init' runs them before its body.
            throw Diagnostic(found.span, "the initializer of '" + std::string(field) + "' " + what)
                .with_code("E0593")
                .label(header ? "field initializers run in declaration order, after the header's components are "
                                "stored, on a partly constructed 'instance'"
                              : "field initializers run in declaration order, before the body of 'init', on a "
                                "partly constructed 'instance'")
                .help(header ? "an initializer may read the components and an earlier field that has a value"
                             : "an initializer may read an earlier field that has a value; compute this one in "
                               "'init'");
        });
    }

    std::set<const Expr*> run(std::span<const Parameter> parameters, std::span<const Statement> body) {
        scopes_.emplace_back();
        for (const auto& parameter : parameters) scopes_.back().insert_or_assign(parameter.name, std::nullopt);
        Flow flow{std::vector<Slot>(bindings_.size())};
        check_body(body, flow);
        if (options_.constructor) check_exit(flow, *options_.constructor, false);
        return std::move(assignments_);
    }

private:
    DefiniteAssignmentOptions options_;
    std::vector<Binding> bindings_;
    // Each scope maps a name to its tracked binding, or to nothing when the
    // name is an untracked binding that hides an outer one.
    std::vector<std::map<std::string, std::optional<std::size_t>, std::less<>>> scopes_;
    std::vector<Loop> loops_;
    std::set<const Expr*> assignments_;

    std::optional<std::optional<std::size_t>> lookup(std::string_view name) const {
        for (auto scope = scopes_.rbegin(); scope != scopes_.rend(); ++scope) {
            if (const auto found = scope->find(name); found != scope->end()) return found->second;
        }
        return std::nullopt;
    }

    void hide(std::string_view name) { scopes_.back().insert_or_assign(std::string(name), std::nullopt); }

    // The tracked binding `expr` names: a deferred local or field by its
    // name, or a deferred field as `instance.name`.
    std::optional<std::size_t> tracked(const Expr& expr) const {
        if (expr.kind == ExprKind::Name) {
            const auto found = lookup(expr.text);
            return found ? *found : std::nullopt;
        }
        if (expr.kind != ExprKind::Member) return std::nullopt;
        const auto& receiver = expr.operands.front();
        // `$instance` is the receiver written by the constructor shorthand;
        // no name shadows it.
        const bool shorthand = receiver.kind == ExprKind::Name && receiver.text == "$instance";
        if (!shorthand && (!options_.instance_is_receiver || receiver.kind != ExprKind::Name ||
                           receiver.text != "instance" || lookup("instance")))
            return std::nullopt;
        for (std::size_t i = 0; i < bindings_.size() && bindings_[i].field; ++i) {
            if (bindings_[i].name == expr.text) return i;
        }
        return std::nullopt;
    }

    bool instance_name(const Expr& expr) const {
        return expr.kind == ExprKind::Name && expr.text == "instance" && options_.instance_is_receiver &&
               !lookup("instance");
    }

    static bool super_name(const Expr& expr) { return expr.kind == ExprKind::Name && expr.text == "super"; }

    const InstanceMember* member_named(std::string_view name) const {
        for (const auto& member : options_.members)
            if (member.name == name) return &member;
        return nullptr;
    }

    // The instance member a bare name reaches: one that no local, parameter
    // or deferred local hides (a tracked field keeps its member).
    const InstanceMember* bare_member(const Expr& expr) const {
        if (expr.kind != ExprKind::Name || options_.members.empty()) return nullptr;
        if (const auto found = lookup(expr.text); found && !(*found && bindings_[**found].field)) return nullptr;
        return member_named(expr.text);
    }

    // A method of the instance that `expr` names: `m` or `instance.m`.
    const InstanceMember* method_named(const Expr& expr) const {
        if (const auto* member = bare_member(expr); member && member->method) return member;
        if (expr.kind != ExprKind::Member || expr.operands.empty()) return nullptr;
        const auto& receiver = expr.operands.front();
        if (!instance_name(receiver)) return nullptr;
        const auto* member = member_named(expr.text);
        return member && member->method ? member : nullptr;
    }

    // The first field that the paths reaching this point may leave
    // unassigned, while `instance` is partial.
    std::optional<std::size_t> partial(const Flow& flow) const {
        if (!flow.reachable || options_.members.empty()) return std::nullopt;
        for (std::size_t i = 0; i < bindings_.size() && bindings_[i].field; ++i)
            if (slot(flow, i).state != State::Assigned) return i;
        return std::nullopt;
    }

    [[noreturn]] void partial_use(const Span& at, const std::string& what, const std::string& label, std::size_t field,
                                  const Flow& flow) const {
        const auto& state = slot(flow, field);
        auto error = Diagnostic(at, what + " before every field is assigned").with_code("E0593")
            .label(label + (state.state == State::MaybeAssigned ? ", where " + quoted(field) + " may be unassigned"
                                                                 : ", before " + quoted(field) + " is assigned"));
        label_declaration(error, field, "declared here without a value");
        label_skip(error, state, field);
        error.note("until every field is assigned, 'instance' may only assign a field and read one already "
                   "assigned");
        error.help("assign " + quoted(field) + " first; a helper that computes a value can take parameters and "
                   "return it for 'init' to assign");
        throw error;
    }

    static std::string method_text(const InstanceMember& member) { return "method '" + member.name + "'"; }

    // R2 on one expression of a constructor body, before its operands.
    // Returns true when the operands need no further reading.
    bool check_partial(const Expr& expr, const Flow& flow) {
        if (options_.members.empty() || !flow.reachable) return false;
        if (expr.kind == ExprKind::Call && !expr.operands.empty()) {
            if (const auto* member = method_named(expr.operands.front())) {
                if (const auto field = partial(flow))
                    partial_use(expr.span, "'init' calls " + method_text(*member) + " on 'instance'",
                                "the call runs code of the class on a partly constructed 'instance'", *field, flow);
                return false;
            }
        }
        if (instance_name(expr)) {
            if (const auto field = partial(flow))
                partial_use(expr.span, "'init' uses 'instance' as a value",
                            "'instance' is passed, stored or returned here", *field, flow);
            return true;
        }
        if (const auto* member = method_named(expr)) {
            if (const auto field = partial(flow))
                partial_use(expr.span, "'init' takes " + method_text(*member) + " as a value",
                            "the value keeps the partly constructed 'instance'", *field, flow);
            return expr.kind == ExprKind::Member;
        }
        // `instance.f` reads or assigns the field only.
        return expr.kind == ExprKind::Member && !expr.operands.empty() && instance_name(expr.operands.front());
    }

    // The arguments of `super.init(...)` run before the base exists: no
    // member of the class or of its bases, and not `instance`.
    void check_super_arguments(const Expr& call) {
        for (std::size_t i = 1; i < call.operands.size(); ++i) {
            scan(call.operands[i], [&](const Expr& expr) {
                std::string what;
                if (instance_name(expr) || super_name(expr)) what = "'" + expr.text + "'";
                else if (const auto* member = bare_member(expr))
                    what = (member->method ? "method '" : "field '") + member->name + "'";
                if (what.empty()) return;
                throw Diagnostic(expr.span, what + " is used in the arguments of 'super.init'").with_code("E0593")
                    .label("the base is not initialized while these arguments are evaluated")
                    .label(head(call.span, 10), "the base constructor is called here")
                    .help("compute the argument from the constructor's parameters, globals or statics");
            });
        }
    }

    static const Slot& slot(const Flow& flow, std::size_t index) {
        static const Slot unassigned{};
        return index < flow.slots.size() ? flow.slots[index] : unassigned;
    }

    std::string quoted(std::size_t index) const { return "'" + bindings_[index].name + "'"; }

    void label_declaration(Diagnostic& error, std::size_t index, std::string_view text) const {
        if (!bindings_[index].declaration.file.empty()) error.label(bindings_[index].declaration, std::string(text));
    }

    void label_skip(Diagnostic& error, const Slot& state, std::size_t index) const {
        if (state.state == State::MaybeAssigned && state.skip)
            error.label(state.skip->span, quoted(index) + " is " + state.skip->text);
    }

    std::string let_help(std::size_t index) const {
        return bindings_[index].field ? "consider declaring it with 'let' if it should change"
                                      : "consider declaring it with 'let', with an initial value, if it should change";
    }

    void use(std::size_t index, const Span& at, const Flow& flow) const {
        const auto& state = slot(flow, index);
        if (state.state == State::Assigned) return;
        const bool maybe = state.state == State::MaybeAssigned;
        auto error = Diagnostic(at, quoted(index) + (maybe ? " may be used before it is assigned"
                                                           : " is used before it is assigned"))
            .with_code("E0441")
            .label(maybe ? "used here, but " + quoted(index) + " is not assigned on every path to it"
                         : "used here before any assignment");
        label_declaration(error, index, "declared here without a value");
        label_skip(error, state, index);
        error.help(bindings_[index].field ? "assign " + quoted(index) + " in 'init' before reading it"
                                          : "assign " + quoted(index) + " exactly once before this use");
        throw error;
    }

    [[noreturn]] void assigned_twice(std::size_t index, const Span& at, const Slot& state) const {
        const bool maybe = state.state == State::MaybeAssigned;
        auto error = Diagnostic(at, "cannot assign twice to " + quoted(index)).with_code("E0440")
            .label(maybe ? quoted(index) + " may already be assigned here" : "second assignment");
        label_declaration(error, index, "declared here");
        for (const auto& earlier : state.assignments)
            error.label(earlier, maybe ? "assigned here on some paths" : "first assigned here");
        label_skip(error, state, index);
        error.help(let_help(index));
        throw error;
    }

    // An assignment to the tracked binding `index` through the place
    // `target`, which stores the whole value when `plain` ('=').
    void assign(const Expr& target, bool plain, std::size_t index, const Span& at, Flow& flow) {
        if (!flow.reachable) {
            if (plain) assignments_.insert(&target);
            return;
        }
        if (flow.slots.size() <= index) flow.slots.resize(index + 1);
        auto& state = flow.slots[index];
        if (!bindings_[index].once) {
            // A `let` field: any assignment counts, and it may repeat.
            state.state = State::Assigned;
            state.skip.reset();
            add_assignment(state.assignments, at);
            return;
        }
        if (state.state != State::Unassigned) assigned_twice(index, at, state);
        if (bindings_[index].loops < loops_.size()) {
            const auto& loop = loops_[bindings_[index].loops];
            auto error = Diagnostic(at, quoted(index) + " is assigned inside a loop").with_code("E0442")
                .label("this assignment could run more than once")
                .label(loop.head, "the loop that can repeat it");
            label_declaration(error, index, "declared outside the loop here");
            error.help("assign " + quoted(index) + " once, before or after the loop, or declare it with 'let'" +
                       (bindings_[index].field ? "" : ", with an initial value,") + " if it should change");
            throw error;
        }
        state.state = State::Assigned;
        state.skip.reset();
        add_assignment(state.assignments, at);
        assignments_.insert(&target);
    }

    void check_exit(const Flow& flow, const Span& at, bool returns) const {
        if (!flow.reachable) return;
        for (std::size_t i = 0; i < bindings_.size() && bindings_[i].field; ++i) {
            const auto& state = slot(flow, i);
            if (state.state == State::Assigned) continue;
            const bool maybe = state.state == State::MaybeAssigned;
            auto error = Diagnostic(at, std::string(returns ? "'init' may return" : "'init' may end") +
                                        " without assigning " + (bindings_[i].once ? "'last' field " : "field ") +
                                        quoted(i))
                .with_code("E0446")
                .label(returns ? "returns here before " + quoted(i) + " is assigned"
                               : (maybe ? quoted(i) + " is not assigned on every path through this constructor"
                                        : "this constructor never assigns " + quoted(i)));
            label_declaration(error, i, "declared here without a value");
            label_skip(error, state, i);
            error.help(bindings_[i].once ? "assign " + quoted(i) + " exactly once on every path through 'init'"
                                         : "assign " + quoted(i) + " on every path through 'init', or declare it with a "
                                           "value or an optional type");
            throw error;
        }
    }

    // Reads every binding that `expr` evaluates.
    void read(const Expr& expr, const Flow& flow) {
        if (!flow.reachable) return;
        if (const auto index = tracked(expr)) use(*index, expr.span, flow);
        if (check_partial(expr, flow)) return;
        switch (expr.kind) {
        case ExprKind::NameOf:
            // Its operand names a declaration and is not evaluated.
            return;
        case ExprKind::Lambda:
        // A generator captures as a lambda does (docs/design/Lifetime030.md).
        case ExprKind::Generator:
        case ExprKind::HtmlFactory:
            capture(expr, flow);
            return;
        case ExprKind::Conditional: {
            read(expr.operands[0], flow);
            const auto selected = literal_condition(expr.operands[0]);
            if (selected.value_or(true)) read(expr.operands[1], flow);
            if (!selected.value_or(false)) read(expr.operands[2], flow);
            return;
        }
        case ExprKind::Binary:
            if (expr.text == "&&" || expr.text == "||") {
                read(expr.operands[0], flow);
                const auto selected = literal_condition(expr.operands[0]);
                const bool reaches_right = expr.text == "&&" ? selected.value_or(true) : !selected.value_or(false);
                if (reaches_right) read(expr.operands[1], flow);
                return;
            }
            break;
        default:
            break;
        }
        for (const auto& operand : expr.operands) read(operand, flow);
        if ((expr.kind == ExprKind::PrefixUpdate || expr.kind == ExprKind::PostfixUpdate) && !expr.operands.empty()) {
            // The operand was read, so it is assigned; the update is a second assignment.
            if (const auto index = tracked(expr.operands.front()))
                assigned_twice(*index, expr.span, slot(flow, *index));
        }
        if (expr.match) {
            read(expr.match->expressions.front(), flow);
            for (const auto& arm : expr.match->arms) {
                begin_arm(arm);
                if (arm.guard) read(*arm.guard, flow);
                read(*arm.value, flow);
                scopes_.pop_back();
            }
        }
    }

    // A closure copies the locals it captures when it is created, and a
    // closure created in a constructor may run before a field is assigned.
    void capture(const Expr& closure, const Flow& flow) {
        const auto& at = closure.span;
        const auto captured = [&](const Expr& expr) {
            const auto index = tracked(expr);
            if (!index || slot(flow, *index).state == State::Assigned) return;
            const auto& state = slot(flow, *index);
            const bool maybe = state.state == State::MaybeAssigned;
            auto error = Diagnostic(expr.span, "closure captures " + quoted(*index) + " before it is assigned")
                .with_code("E0443").label(quoted(*index) + " is captured here")
                .label(head(at, closure.kind == ExprKind::Generator ? 8 : 4), maybe ? "the closure is created here, where " + quoted(*index) +
                                                " may not be assigned yet"
                                          : "the closure is created here, before " + quoted(*index) +
                                                " is assigned");
            label_declaration(error, *index, "declared here without a value");
            label_skip(error, state, *index);
            error.note(bindings_[*index].field
                           ? "the closure could run before 'init' assigns " + quoted(*index)
                           : "a closure copies the values it captures when it is created");
            error.help("assign " + quoted(*index) + " before creating the closure");
            throw error;
        };
        scan(closure, captured);
        if (const auto field = partial(flow)) {
            scan(closure, [&](const Expr& expr) {
                std::string what;
                if (instance_name(expr) || super_name(expr)) what = "'" + expr.text + "'";
                else if (const auto* member = bare_member(expr))
                    what = (member->method ? "method '" : "field '") + member->name + "'";
                if (!what.empty())
                    partial_use(expr.span, "a closure captures " + what, "captured here, in a closure created while "
                                "'instance' is partial", *field, flow);
            });
        }
    }

    using Visit = std::function<void(const Expr&)>;

    // Visits every name reference in a nested lambda body, with its scopes.
    void scan(const Expr& expr, const Visit& visit) {
        visit(expr);
        if (expr.kind == ExprKind::Lambda || expr.kind == ExprKind::Generator) {
            scopes_.emplace_back();
            for (const auto& parameter : expr.lambda->parameters) hide(parameter.name);
            scan_body(expr.lambda->body, visit);
            scopes_.pop_back();
            return;
        }
        if (expr.html_factory) {
            const auto& factory = *expr.html_factory;
            scopes_.emplace_back();
            for (const auto& parameter : factory.parameters) hide(parameter.name);
            if (const auto* body = std::get_if<TemplateSyntax>(&factory.source))
                scan_template(body->nodes, visit);
            else if (factory.external)
                scan_template(factory.external->body.nodes, visit);
            scopes_.pop_back();
            return;
        }
        for (const auto& operand : expr.operands) scan(operand, visit);
        if (expr.match) {
            scan(expr.match->expressions.front(), visit);
            for (const auto& arm : expr.match->arms) {
                begin_arm(arm);
                if (arm.guard) scan(*arm.guard, visit);
                scan(*arm.value, visit);
                scopes_.pop_back();
            }
        }
    }

    void scan_template(const std::vector<TemplateNode>& nodes, const Visit& visit) {
        for (const auto& node : nodes) {
            if (const auto* hole = std::get_if<TemplateHole>(&node.value)) {
                scan(hole->expression, visit);
            } else if (const auto* element = std::get_if<std::shared_ptr<TemplateElement>>(&node.value)) {
                for (const auto& attr : (*element)->attributes) {
                    if (const auto* expression = std::get_if<Expr>(&attr.value)) scan(*expression, visit);
                }
                scan_template((*element)->children, visit);
            } else if (const auto* choice = std::get_if<std::shared_ptr<TemplateIf>>(&node.value)) {
                for (const auto& branch : (*choice)->branches) {
                    if (branch.condition) scan(*branch.condition, visit);
                    scan_template(branch.children, visit);
                }
            } else if (const auto* loop = std::get_if<std::shared_ptr<TemplateFor>>(&node.value)) {
                scan((*loop)->head.input, visit);
                scopes_.emplace_back();
                hide((*loop)->head.binding.text);
                scan((*loop)->head.key, visit);
                scan_template((*loop)->children, visit);
                scopes_.pop_back();
                if ((*loop)->empty) scan_template(*(*loop)->empty, visit);
            } else if (const auto* match = std::get_if<std::shared_ptr<TemplateMatch>>(&node.value)) {
                scan((*match)->match.expressions.front(), visit);
                std::size_t index = 0;
                for (const auto& arm : (*match)->match.arms) {
                    begin_arm(arm);
                    if (arm.guard) scan(*arm.guard, visit);
                    scan_template((*match)->bodies[index++], visit);
                    scopes_.pop_back();
                }
            }
        }
    }

    void scan_body(std::span<const Statement> statements, const Visit& visit) {
        scopes_.emplace_back();
        for (const auto& stmt : statements) scan_statement(stmt, visit);
        scopes_.pop_back();
    }

    void scan_statement(const Statement& stmt, const Visit& visit) {
        scopes_.emplace_back();
        for (const auto& init : stmt.initializer) scan_statement(init, visit);
        for (const auto& expr : stmt.expressions) scan(expr, visit);
        if (stmt.kind == StmtKind::If && !stmt.initializer.empty()) {
            scan_body(stmt.body, visit);
            scan_body(stmt.alternative, visit);
            scopes_.pop_back();
            return;
        }
        scopes_.pop_back();
        switch (stmt.kind) {
        case StmtKind::Binding:
            if (stmt.declaration->initializer) scan(*stmt.declaration->initializer, visit);
            hide(stmt.declaration->name);
            return;
        case StmtKind::Destructure:
            for (const auto& binding : stmt.bindings) hide(binding.text);
            return;
        case StmtKind::Match:
            for (const auto& arm : stmt.arms) {
                begin_arm(arm);
                if (arm.guard) scan(*arm.guard, visit);
                scan_body(arm.body, visit);
                scopes_.pop_back();
            }
            return;
        case StmtKind::Select:
            for (const auto& arm : stmt.select_arms) {
                if (arm.operation) scan(*arm.operation, visit);
                scopes_.emplace_back();
                if (arm.binding) hide(arm.binding->text);
                scan_body(arm.body, visit);
                scopes_.pop_back();
            }
            return;
        default:
            break;
        }
        // Loop headers, scope handles, and for-each elements are visible in the body.
        scopes_.emplace_back();
        for (const auto& init : stmt.initializer) {
            if (init.kind == StmtKind::Binding) hide(init.declaration->name);
        }
        if (stmt.kind == StmtKind::ForEach) hide(stmt.declaration->name);
        if (stmt.kind == StmtKind::Scope || stmt.kind == StmtKind::Using)
            for (const auto& binding : stmt.bindings) hide(binding.text);
        scan_body(stmt.body, visit);
        for (const auto& step : stmt.step) scan_statement(step, visit);
        scopes_.pop_back();
        scan_body(stmt.alternative, visit);
    }

    void check_body(std::span<const Statement> statements, Flow& flow) {
        scopes_.emplace_back();
        for (const auto& stmt : statements) check_statement(stmt, flow);
        scopes_.pop_back();
    }

    void begin_arm(const MatchArm& arm) {
        scopes_.emplace_back();
        for (const auto& binding : arm.bindings) hide(binding.text);
    }

    void branch(const Statement& stmt, Flow& flow) {
        if (!stmt.initializer.empty()) {
            scopes_.emplace_back();
            check_statement(stmt.initializer.front(), flow);
        }
        const auto& condition = stmt.expressions.front();
        read(condition, flow);
        const auto known = literal_condition(condition);
        auto yes = fork(flow);
        auto no = fork(flow);
        yes.reachable &= known.value_or(true);
        no.reachable &= !known.value_or(false);
        // A narrowing's names hide outer ones in the branch that binds them
        // and, for `is not` whose true branch cannot complete, after the
        // `if` (docs/design/Expressions030.md, Narrowing).
        const auto narrowed = [&](const std::vector<Statement>& body, Flow& path, bool bound) {
            scopes_.emplace_back();
            if (bound)
                for (const auto& binding : stmt.bindings) hide(binding.text);
            check_body(body, path);
            scopes_.pop_back();
        };
        narrowed(stmt.body, yes, !stmt.negated_narrowing);
        narrowed(stmt.alternative, no, stmt.negated_narrowing);
        if (!stmt.initializer.empty()) scopes_.pop_back();
        if (stmt.negated_narrowing && !yes.reachable)
            for (const auto& binding : stmt.bindings) hide(binding.text);
        flow.reachable = false;
        merge(flow, std::move(yes), Skip{condition.span, "not assigned when this condition is true"});
        merge(flow, std::move(no), Skip{condition.span, "not assigned when this condition is false"});
        settle(flow);
    }

    void match(const Statement& stmt, Flow& flow) {
        // Lowering separately checks that the patterns cover the subject.
        const auto before = fork(flow);
        flow.reachable = false;
        for (const auto& arm : stmt.arms) {
            auto selected = fork(before);
            begin_arm(arm);
            if (arm.guard) read(*arm.guard, selected);
            for (const auto& child : arm.body) check_statement(child, selected);
            scopes_.pop_back();
            merge(flow, std::move(selected), Skip{head(arm.span, arm.variant.size()), "not assigned in this arm"});
        }
        settle(flow);
    }

    void select(const Statement& stmt, Flow& flow) {
        for (const auto& arm : stmt.select_arms) {
            if (arm.operation) read(*arm.operation, flow);
        }
        const auto before = fork(flow);
        flow.reachable = false;
        for (const auto& arm : stmt.select_arms) {
            auto selected = fork(before);
            scopes_.emplace_back();
            if (arm.binding) hide(arm.binding->text);
            check_body(arm.body, selected);
            scopes_.pop_back();
            const auto at = arm.operation ? arm.operation->span : head(arm.span, 1);
            merge(flow, std::move(selected), Skip{at, "not assigned in this arm"});
        }
        settle(flow);
    }

    void loop(const Statement& stmt, Flow& flow) {
        scopes_.emplace_back();
        for (const auto& init : stmt.initializer) check_statement(init, flow);

        const auto* condition = stmt.expressions.empty() ? nullptr : &stmt.expressions.front();
        const bool foreach = stmt.kind == StmtKind::ForEach;
        const bool post_test = stmt.kind == StmtKind::Do;
        const auto known = foreach ? std::nullopt : condition ? literal_condition(*condition) : std::optional{true};
        if (condition && !post_test) read(*condition, flow);
        if (foreach) hide(stmt.declaration->name);

        const std::size_t keyword = stmt.kind == StmtKind::While ? 5
                                    : stmt.kind == StmtKind::Do ? (stmt.keyword.length != 0 ? stmt.keyword.length : 2)
                                                                : 3;
        loops_.push_back({head(stmt.span, keyword)});
        auto iteration = fork(flow);
        if (!post_test) iteration.reachable &= known.value_or(true);
        check_body(stmt.body, iteration);
        const bool reaches_test = iteration.reachable || iteration.continues;
        auto next = fork(flow);
        next.reachable = reaches_test;
        for (const auto& step : stmt.step) check_statement(step, next);
        if (condition && post_test) read(*condition, next);
        loops_.pop_back();
        // A loop assigns no binding declared outside it, so the states after
        // it are the states before it.
        if (post_test || known.value_or(false)) {
            flow.reachable = iteration.breaks || (post_test && reaches_test && !known.value_or(false));
        }
        scopes_.pop_back();
    }

    void assignment(const Statement& stmt, Flow& flow) {
        const auto& destination = stmt.expressions[0];
        const auto index = tracked(destination);
        if (!index) {
            read(destination, flow);
            read(stmt.expressions[1], flow);
            return;
        }
        if (destination.kind == ExprKind::Member && !instance_name(destination.operands.front()))
            read(destination.operands.front(), flow);
        if (stmt.assignment_operator != "=") read(destination, flow);
        read(stmt.expressions[1], flow);
        assign(destination, stmt.assignment_operator == "=", *index, destination.span, flow);
    }

    // `a, b = x, y;` (CoreLanguage.md, Multiple assignment): the places'
    // receivers and indices, then the values, then the stores, each in
    // written order. A binding written twice among the places is assigned
    // once here; lowering reports the repetition (E0598).
    void multiple_assignment(const Statement& stmt, Flow& flow) {
        std::vector<std::pair<const Expr*, std::size_t>> stores;
        for (std::size_t i = 0; i < stmt.targets; ++i) {
            const auto& target = stmt.expressions[i];
            if (target.kind == ExprKind::Name && target.text == "_") continue;
            const auto index = tracked(target);
            if (!index) {
                read(target, flow);
                continue;
            }
            if (target.kind == ExprKind::Member && !instance_name(target.operands.front()))
                read(target.operands.front(), flow);
            stores.emplace_back(&target, *index);
        }
        for (auto i = stmt.targets; i < stmt.expressions.size(); ++i) read(stmt.expressions[i], flow);
        std::set<std::size_t> stored;
        for (const auto& [target, index] : stores)
            if (stored.insert(index).second) assign(*target, true, index, target->span, flow);
    }

    // A tracked binding declared without a value, `last name: T;`.
    void declare_deferred(const std::string& name, const Span& at, Flow& flow) {
        const auto index = bindings_.size();
        bindings_.push_back({name, at, false, true, loops_.size()});
        if (flow.slots.size() <= index) flow.slots.resize(index + 1);
        flow.slots[index] = Slot{};
        scopes_.back().insert_or_assign(name, index);
    }

    void check_statement(const Statement& stmt, Flow& flow) {
        if (stmt.comptime && options_.selected) {
            if (stmt.kind == StmtKind::If) {
                check_body(options_.selected(stmt) ? stmt.body : stmt.alternative, flow);
                return;
            }
            if (stmt.kind == StmtKind::Match) {
                const auto& arm = stmt.arms.at(options_.selected(stmt));
                begin_arm(arm);
                check_body(arm.body, flow);
                scopes_.pop_back();
                return;
            }
            if (stmt.kind == StmtKind::ForEach) {
                const auto count = options_.selected(stmt);
                for (std::size_t i = 0; i < count; ++i) {
                    scopes_.emplace_back();
                    hide(stmt.declaration->name);
                    check_body(stmt.body, flow);
                    scopes_.pop_back();
                }
                return;
            }
        }
        switch (stmt.kind) {
        case StmtKind::Assignment:
            assignment(stmt, flow);
            return;
        case StmtKind::MultipleAssignment:
            multiple_assignment(stmt, flow);
            return;
        case StmtKind::While:
        case StmtKind::Do:
        case StmtKind::For:
        case StmtKind::ForEach:
            loop(stmt, flow);
            return;
        case StmtKind::If:
            branch(stmt, flow);
            return;
        case StmtKind::Select:
            select(stmt, flow);
            return;
        default:
            break;
        }
        if (stmt.kind == StmtKind::Expression && !options_.members.empty() && !stmt.expressions.empty()) {
            const auto& expr = stmt.expressions.front();
            if (expr.kind == ExprKind::Call && !expr.operands.empty() && expr.operands.front().kind == ExprKind::Member &&
                expr.operands.front().text == "init" && !expr.operands.front().operands.empty() &&
                super_name(expr.operands.front().operands.front())) {
                check_super_arguments(expr);
                for (std::size_t i = 1; i < expr.operands.size(); ++i) read(expr.operands[i], flow);
                return;
            }
        }
        for (const auto& expr : stmt.expressions) read(expr, flow);
        switch (stmt.kind) {
        case StmtKind::Binding: {
            const auto& declaration = *stmt.declaration;
            if (declaration.initializer) read(*declaration.initializer, flow);
            if (declaration.name == "_") break;
            if (declaration.last && !declaration.initializer && declaration.kind == Declaration::Kind::Binding) {
                declare_deferred(declaration.name, declaration.name_span.value_or(declaration.span), flow);
            } else {
                hide(declaration.name);
            }
            break;
        }
        case StmtKind::Destructure:
            for (const auto& binding : stmt.bindings) {
                if (stmt.last_bindings && stmt.expressions.empty() && binding.text != "_")
                    declare_deferred(binding.text, binding.span, flow);
                else
                    hide(binding.text);
            }
            break;
        case StmtKind::Block:
            check_body(stmt.body, flow);
            break;
        case StmtKind::Scope:
        case StmtKind::Using:
            scopes_.emplace_back();
            for (const auto& binding : stmt.bindings) hide(binding.text);
            check_body(stmt.body, flow);
            scopes_.pop_back();
            break;
        case StmtKind::Match:
            match(stmt, flow);
            break;
        case StmtKind::Return:
            if (options_.constructor) check_exit(flow, head(stmt.span, 6), true);
            flow.reachable = false;
            break;
        case StmtKind::Break:
            flow.breaks |= flow.reachable;
            flow.reachable = false;
            break;
        case StmtKind::Continue:
            flow.continues |= flow.reachable;
            flow.reachable = false;
            break;
        case StmtKind::Expression: {
            const auto& expr = stmt.expressions.front();
            if (options_.trap_is_builtin && !lookup("trap_with_message") && expr.kind == ExprKind::Call) {
                const auto& callee = expr.operands.front();
                if (callee.kind == ExprKind::Name && callee.text == "trap_with_message") flow.reachable = false;
            }
            break;
        }
        default:
            break;
        }
    }
};

} // namespace

std::set<const Expr*> check_definite_assignment(std::span<const Parameter> parameters,
                                                std::span<const Statement> body,
                                                std::span<const DeferredField> fields,
                                                DefiniteAssignmentOptions options) {
    return Checker(fields, options).run(parameters, body);
}

void check_field_initializer(const Expr& initializer, std::string_view field,
                             std::span<const InstanceMember> members, const std::set<std::string, std::less<>>& unready,
                             bool instance_is_receiver, bool header) {
    DefiniteAssignmentOptions options;
    options.instance_is_receiver = instance_is_receiver;
    options.members = members;
    Checker(std::span<const DeferredField>{}, options).initializer(initializer, field, unready, header);
}

} // namespace neura
