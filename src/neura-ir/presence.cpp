#include "presence.hpp"

#include "parser/syntax.hpp"

#include <algorithm>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neura {
namespace {

using ExprKind = Expr::Kind;
using StmtKind = Statement::Kind;

// Which tracked bindings are present on every path to a point.
using Present = std::vector<bool>;

Present meet(const Present& a, const Present& b) {
    Present result(std::max(a.size(), b.size()), false);
    for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) result[i] = a[i] && b[i];
    return result;
}

// The facts on the paths that reach a point, and those that leave the
// innermost loop by `break` or go to its next test by `continue`.
struct Flow {
    Present present;
    bool reachable = true;
    std::optional<Present> breaks{};
    std::optional<Present> continues{};
};

void join(std::optional<Present>& into, const Present& facts) {
    into = into ? meet(*into, facts) : facts;
}

// Merges a reachable arm into `output`: a binding is present after the
// branch only when it is present at the end of every arm that completes.
void merge(Flow& output, const Flow& arm) {
    if (arm.breaks) join(output.breaks, *arm.breaks);
    if (arm.continues) join(output.continues, *arm.continues);
    if (!arm.reachable) return;
    if (!output.reachable) {
        output.present = arm.present;
        output.reachable = true;
        return;
    }
    output.present = meet(output.present, arm.present);
}

// The facts of a condition when it is true and when it is false.
struct Outcome {
    Present when_true;
    Present when_false;
};

bool is_nil(const Expr& expr) { return expr.kind == ExprKind::Nil; }

// `x == nil`, `x != nil`, `x === nil` or `x !== nil`, either way round.
bool nil_comparison(const Expr& expr) {
    return expr.kind == ExprKind::Binary && expr.operands.size() == 2 &&
           (expr.text == "==" || expr.text == "!=" || expr.text == "===" || expr.text == "!==") &&
           (is_nil(expr.operands[0]) || is_nil(expr.operands[1]));
}

class Analysis {
public:
    explicit Analysis(const PresenceResolver& resolver) : resolver_(resolver) {}

    PresentReads run(std::span<const Parameter> parameters, std::span<const Statement> body) {
        for (const auto& stmt : body) borrowed_in(stmt);
        scopes_.emplace_back();
        Flow flow;
        for (const auto& parameter : parameters) {
            if (parameter.type.reference || borrowed_.contains(parameter.name)) hide(parameter.name);
            else declare(parameter.name, flow, &parameter.type);
        }
        check_body(body, flow);
        return {std::move(present_reads_), std::move(present_paths_)};
    }

    // One expression read with the parameters declared and untested: a
    // law's claim, whose binders are its parameters.
    PresentReads run(std::span<const Parameter> parameters, const Expr& expr) {
        scopes_.emplace_back();
        Flow flow;
        for (const auto& parameter : parameters) declare(parameter.name, flow, &parameter.type);
        read(expr, flow.present);
        return {std::move(present_reads_), std::move(present_paths_)};
    }

private:
    const PresenceResolver& resolver_;
    std::map<const PatternSyntax*, ArmPresence> arm_facts_;
    std::vector<std::map<std::string, std::optional<std::size_t>, std::less<>>> scopes_;
    // What each name bound in an open scope means, innermost last: a lookup
    // does not depend on how many scopes are open.
    std::map<std::string, std::vector<std::optional<std::size_t>>, std::less<>> bindings_;
    std::vector<std::string> names_;
    // The declared type of each binding of the body, by its number, or null.
    std::vector<const TypeSyntax*> declared_types_;
    // Names passed anywhere in the body as a `&` argument.
    std::set<std::string, std::less<>> borrowed_;
    std::set<const Expr*> present_reads_;
    std::map<const Expr*, bool> present_paths_;
    // The places that are not a binding of the body, each step interned
    // once: a root (`#i` for the binding numbered i, `@x` for a bare name
    // that is no binding, `@` for `instance`) or a member of an earlier
    // step. A tested step gets a number after the bindings' in a `Present`.
    struct Step {
        std::size_t parent;
        std::string text;
        bool binding_root;
        std::optional<std::size_t> place{};
    };
    static constexpr std::size_t no_step = static_cast<std::size_t>(-1);
    std::vector<Step> steps_;
    std::map<std::pair<std::size_t, std::string>, std::size_t, std::less<>> step_ids_;
    std::map<const Expr*, std::optional<std::size_t>> step_of_;
    // The numbered paths by root and by each member they go through, so
    // that a write visits only the paths it can change.
    std::map<std::string, std::vector<std::size_t>, std::less<>> by_root_;
    std::map<std::string, std::vector<std::size_t>, std::less<>> by_member_;

    std::optional<std::size_t> lookup(std::string_view name) const {
        const auto found = bindings_.find(name);
        return found == bindings_.end() ? std::nullopt : found->second.back();
    }

    // Binds `name` in the innermost scope, in place of what that scope bound
    // it to before.
    void bind(const std::string& name, std::optional<std::size_t> index) {
        const bool added = scopes_.back().insert_or_assign(name, index).second;
        auto& meanings = bindings_[name];
        if (added) meanings.push_back(index);
        else meanings.back() = index;
    }

    void pop_scope() {
        for (const auto& [name, index] : scopes_.back()) {
            const auto found = bindings_.find(name);
            found->second.pop_back();
            if (found->second.empty()) bindings_.erase(found);
        }
        scopes_.pop_back();
    }

    void hide(std::string_view name) { bind(std::string(name), std::nullopt); }

    void declare(const std::string& name, Flow& flow, const TypeSyntax* type = nullptr) {
        if (borrowed_.contains(name)) {
            hide(name);
            return;
        }
        const auto index = names_.size();
        names_.push_back(name);
        declared_types_.resize(names_.size(), nullptr);
        declared_types_[index] = type;
        bind(name, index);
        if (flow.present.size() <= index) flow.present.resize(index + 1, false);
        flow.present[index] = false;
    }

    std::optional<std::size_t> tracked(const Expr& expr) const {
        return expr.kind == ExprKind::Name ? lookup(expr.text) : std::nullopt;
    }

    bool declared(std::string_view name) const {
        return bindings_.contains(name);
    }

    std::size_t intern(std::size_t parent, std::string text, bool binding_root) {
        auto key = std::make_pair(parent, text);
        if (const auto found = step_ids_.find(key); found != step_ids_.end()) return found->second;
        const auto id = steps_.size();
        steps_.push_back({parent, std::move(text), binding_root});
        step_ids_.emplace(std::move(key), id);
        return id;
    }

    // The step of a path, or nothing for a binding of the body, a hidden
    // name, or an expression that is not a chain of plain member reads.
    // Each expression is resolved once, in the scope where the walk meets it.
    std::optional<std::size_t> path_step(const Expr& expr) {
        if (const auto found = step_of_.find(&expr); found != step_of_.end()) return found->second;
        std::optional<std::size_t> result;
        if (expr.kind == ExprKind::Name) {
            if (!declared(expr.text))
                result = intern(no_step, expr.text == "instance" ? std::string("@") : "@" + expr.text, false);
        } else if (expr.kind == ExprKind::Member && !expr.operands.empty()) {
            const auto& receiver = expr.operands.front();
            std::optional<std::size_t> parent;
            if (receiver.kind == ExprKind::Name && declared(receiver.text)) {
                if (const auto index = lookup(receiver.text))
                    parent = intern(no_step, "#" + std::to_string(*index), true);
            } else {
                parent = path_step(receiver);
            }
            if (parent) result = intern(*parent, expr.text, steps_[*parent].binding_root);
        }
        step_of_.emplace(&expr, result);
        return result;
    }

    // The number of a place: a binding of the body or a path, which a test
    // allocates and a read only looks up.
    std::optional<std::size_t> place(const Expr& expr, bool allocate) {
        if (expr.kind == ExprKind::Name && declared(expr.text)) return lookup(expr.text);
        const auto step = path_step(expr);
        if (!step) return std::nullopt;
        if (steps_[*step].place || !allocate) return steps_[*step].place;
        const auto index = names_.size();
        names_.push_back(steps_[*step].text);
        declared_types_.resize(names_.size(), nullptr);
        steps_[*step].place = index;
        auto at = *step;
        for (; steps_[at].parent != no_step; at = steps_[at].parent) by_member_[steps_[at].text].push_back(index);
        by_root_[steps_[at].text].push_back(index);
        return index;
    }

    // Reads the parts of a tested place that are evaluated before it: the
    // receiver of a member chain.
    void read_receiver(const Expr& expr, const Present& in) {
        if (expr.kind == ExprKind::Member && !expr.operands.empty()) read(expr.operands.front(), in);
    }

    static void clear(Flow& flow, std::span<const std::size_t> indices) {
        for (const auto index : indices)
            if (index < flow.present.size()) flow.present[index] = false;
    }

    // Removes the facts of every path from the root `root` (`#i`, `@x`).
    void kill_root(Flow& flow, std::string_view root) {
        if (const auto found = by_root_.find(root); found != by_root_.end()) clear(flow, found->second);
    }

    // Removes the facts of every path through the member `name`.
    void kill_member(Flow& flow, std::string_view name) {
        if (const auto found = by_member_.find(name); found != by_member_.end()) clear(flow, found->second);
    }

    // The place an assignment or an update writes: a binding of the body
    // and the paths through it, or a path and the paths that go on from it.
    void kill_place(Flow& flow, const Expr& destination) {
        if (destination.kind == ExprKind::Name && declared(destination.text)) {
            kill(flow, destination.text);
            return;
        }
        // A field is written as `x` or as `instance.x`, or through another
        // reference to the same object: every path through it loses its facts.
        if (destination.kind == ExprKind::Member || destination.kind == ExprKind::Name) {
            if (destination.kind == ExprKind::Name) kill(flow, destination.text);
            kill_member(flow, destination.text);
        }
    }

    static bool holds(const Present& present, std::size_t index) {
        return index < present.size() && present[index];
    }

    static Present with(Present present, std::optional<std::size_t> index) {
        if (!index) return present;
        if (present.size() <= *index) present.resize(*index + 1, false);
        present[*index] = true;
        return present;
    }

    void kill(Flow& flow, std::string_view name) {
        const auto index = lookup(name);
        if (index && *index < flow.present.size()) flow.present[*index] = false;
        if (index) kill_root(flow, "#" + std::to_string(*index));
        else if (!declared(name)) kill_root(flow, "@" + std::string(name));
    }

    // ---- the `&` arguments of the whole body, nested bodies included ----

    void borrowed_in(const Expr& expr) {
        if (expr.reference_mark && expr.kind == ExprKind::Name) borrowed_.insert(expr.text);
        for (const auto& operand : expr.operands) borrowed_in(operand);
        if (expr.lambda) for (const auto& stmt : expr.lambda->body) borrowed_in(stmt);
        if (expr.match) borrowed_in(*expr.match);
    }

    void borrowed_in(const Statement& stmt) {
        for (const auto& expr : stmt.expressions) borrowed_in(expr);
        if (stmt.declaration && stmt.declaration->initializer) borrowed_in(*stmt.declaration->initializer);
        for (const auto* list : {&stmt.body, &stmt.alternative, &stmt.initializer, &stmt.step})
            for (const auto& child : *list) borrowed_in(child);
        for (const auto& arm : stmt.arms) {
            if (arm.guard) borrowed_in(*arm.guard);
            if (arm.value) borrowed_in(*arm.value);
            for (const auto& child : arm.body) borrowed_in(child);
        }
        for (const auto& arm : stmt.select_arms) {
            if (arm.operation) borrowed_in(*arm.operation);
            for (const auto& child : arm.body) borrowed_in(child);
        }
    }

    // ---- the names a loop assigns ----

    // A binding by its name, a member by `.name`.
    static void assigned(const Expr& destination, std::set<std::string, std::less<>>& names) {
        if (destination.kind == ExprKind::Name) names.insert(destination.text);
        else if (destination.kind == ExprKind::Member) names.insert("." + destination.text);
    }

    static void assigned_in(const Expr& expr, std::set<std::string, std::less<>>& names) {
        if ((expr.kind == ExprKind::PrefixUpdate || expr.kind == ExprKind::PostfixUpdate) && !expr.operands.empty())
            assigned(expr.operands.front(), names);
        // A nested body cannot assign a binding it captures (E0402).
        if (expr.kind == ExprKind::Lambda || expr.kind == ExprKind::Generator) return;
        for (const auto& operand : expr.operands) assigned_in(operand, names);
        if (expr.match) assigned_in(*expr.match, names);
    }

    static void assigned_in(const Statement& stmt, std::set<std::string, std::less<>>& names) {
        if (stmt.kind == StmtKind::Assignment) assigned(stmt.expressions.front(), names);
        if (stmt.kind == StmtKind::MultipleAssignment)
            for (std::size_t i = 0; i < stmt.targets; ++i) assigned(stmt.expressions[i], names);
        for (const auto& expr : stmt.expressions) assigned_in(expr, names);
        if (stmt.declaration && stmt.declaration->initializer) assigned_in(*stmt.declaration->initializer, names);
        for (const auto* list : {&stmt.body, &stmt.alternative, &stmt.initializer, &stmt.step})
            for (const auto& child : *list) assigned_in(child, names);
        for (const auto& arm : stmt.arms) {
            if (arm.guard) assigned_in(*arm.guard, names);
            if (arm.value) assigned_in(*arm.value, names);
            for (const auto& child : arm.body) assigned_in(child, names);
        }
        for (const auto& arm : stmt.select_arms) {
            if (arm.operation) assigned_in(*arm.operation, names);
            for (const auto& child : arm.body) assigned_in(child, names);
        }
    }

    // ---- expressions ----

    // A condition: its reads under the facts that hold where each part runs,
    // and the facts it proves either way.
    Outcome test(const Expr& expr, const Present& in) {
        switch (expr.kind) {
        case ExprKind::Binary:
            if (expr.text == "&&") {
                const auto left = test(expr.operands[0], in);
                const auto right = test(expr.operands[1], left.when_true);
                return {right.when_true, meet(left.when_false, right.when_false)};
            }
            if (expr.text == "||") {
                const auto left = test(expr.operands[0], in);
                const auto right = test(expr.operands[1], left.when_false);
                return {meet(left.when_true, right.when_true), right.when_false};
            }
            if (nil_comparison(expr)) {
                // The operand compared with nil keeps its optional type.
                const auto& other = is_nil(expr.operands[0]) ? expr.operands[1] : expr.operands[0];
                const auto index = place(other, true);
                if (!index) read(other, in);
                else read_receiver(other, in);
                const auto proved = with(in, index);
                return expr.text == "!=" || expr.text == "!==" ? Outcome{proved, in} : Outcome{in, proved};
            }
            break;
        case ExprKind::Unary:
            if (expr.text == "!") {
                const auto inner = test(expr.operands.front(), in);
                return {inner.when_false, inner.when_true};
            }
            break;
        case ExprKind::Name:
        case ExprKind::Member:
            // A reference as a condition is a presence test.
            if (const auto index = place(expr, true)) {
                read_receiver(expr, in);
                return {with(in, index), in};
            }
            break;
        case ExprKind::TypeTest:
            if (!expr.operands.empty()) {
                const auto& operand = expr.operands.front();
                const auto index = place(operand, true);
                if (!index) read(operand, in);
                else read_receiver(operand, in);
                // `x is T` with a T that cannot be absent is false for an
                // absent x; lowering resolves T, aliases included.
                Outcome outcome{in, in};
                if (expr.type && !resolver_.can_be_absent(*expr.type)) outcome.when_true = with(in, index);
                if (expr.narrowing) {
                    Flow bound;
                    declare(expr.binding, bound);
                }
                return outcome;
            }
            break;
        default:
            break;
        }
        read(expr, in);
        return {in, in};
    }

    void read(const Expr& expr, const Present& in) {
        switch (expr.kind) {
        case ExprKind::Name:
            if (const auto index = tracked(expr); index && holds(in, *index)) present_reads_.insert(&expr);
            else if (const auto path = place(expr, false); path && holds(in, *path)) present_paths_.emplace(&expr, false);
            return;
        case ExprKind::Member:
            if (const auto path = place(expr, false); path && holds(in, *path))
                present_paths_.emplace(&expr, steps_[*path_step(expr)].binding_root);
            break;
        case ExprKind::NameOf:
        // A nested body is analysed with its own parameters and locals.
        case ExprKind::Lambda:
        case ExprKind::Generator:
        case ExprKind::HtmlFactory:
            return;
        case ExprKind::Conditional: {
            const auto condition = test(expr.operands[0], in);
            read(expr.operands[1], condition.when_true);
            read(expr.operands[2], condition.when_false);
            return;
        }
        case ExprKind::Binary:
            if (expr.text == "&&" || expr.text == "||" || nil_comparison(expr)) {
                test(expr, in);
                return;
            }
            break;
        case ExprKind::Unary:
            if (expr.text == "!") {
                test(expr, in);
                return;
            }
            break;
        default:
            break;
        }
        for (const auto& operand : expr.operands) read(operand, in);
        if (expr.match) {
            read(expr.match->expressions.front(), in);
            bool absent_matched = false;
            for (const auto& arm : expr.match->arms) {
                auto facts = arm_facts(expr.match->expressions.front(), arm, in, absent_matched);
                absent_matched = absent_matched || absent_arm(arm, expr.match->expressions.front(), in);
                begin_arm(arm, facts);
                if (arm.guard) facts = test(*arm.guard, facts).when_true;
                if (arm.value) read(*arm.value, facts);
                pop_scope();
            }
        }
    }

    // ---- statements ----

    // An arm's bindings are constants bound once, before its guard: each is
    // a binding of the body, untested, which a test in the guard or the
    // arm narrows as it narrows a `const`.
    void begin_arm(const MatchArm& arm, Present& present) {
        scopes_.emplace_back();
        for (const auto& binding : arm.bindings) {
            if (binding.text == "_") continue;
            Flow flow;
            flow.present = std::move(present);
            declare(binding.text, flow);
            present = std::move(flow.present);
        }
    }

    // The facts of an arm's pattern on `subject`, as lowering resolves it,
    // asked once, with the facts before the match. A subject that is a
    // binding of the body declared with a type, and not already proved
    // present (which reads it as its payload), gives lowering that type.
    const ArmPresence& facts_of(const PatternSyntax& pattern, const Expr& subject, const Present& in) {
        const auto found = arm_facts_.find(&pattern);
        if (found != arm_facts_.end()) return found->second;
        const TypeSyntax* type = nullptr;
        if (const auto index = tracked(subject); index && *index < declared_types_.size() && !holds(in, *index))
            type = declared_types_[*index];
        return arm_facts_.emplace(&pattern, resolver_.arm(pattern, type)).first->second;
    }

    // Whether an arm matches every absent value of the subject: its pattern
    // matches the absent value and it has no guard. The arms after it run
    // only for a present subject.
    bool absent_arm(const MatchArm& arm, const Expr& subject, const Present& in) {
        return arm.pattern && !arm.guard && facts_of(*arm.pattern, subject, in).matches_absent;
    }

    // The facts in an arm whose pattern proves an optional subject present
    // (Types.md, Narrowing), and in any arm after an unguarded arm that
    // matches the absent value. Its guard and result read the subject's
    // place as present.
    Present arm_facts(const Expr& subject, const MatchArm& arm, const Present& in, bool absent_matched) {
        if (!arm.pattern) return in;
        if (!absent_matched && !facts_of(*arm.pattern, subject, in).proves_present) return in;
        return with(in, place(subject, true));
    }

    void check_body(std::span<const Statement> statements, Flow& flow) {
        scopes_.emplace_back();
        for (const auto& stmt : statements) check_statement(stmt, flow);
        pop_scope();
    }

    static Flow fork(const Flow& input, Present present) {
        Flow result;
        result.present = std::move(present);
        result.reachable = input.reachable;
        return result;
    }

    void branch(const Statement& stmt, Flow& flow) {
        if (!stmt.initializer.empty()) {
            scopes_.emplace_back();
            check_statement(stmt.initializer.front(), flow);
        }
        // A name the condition binds (`x is y: T`) is visible in its later
        // conjuncts and in an arm: a constant bound once, untested, which a
        // test there narrows as it narrows a `const`. It is declared where
        // its test is reached (test, TypeTest): an earlier conjunct's test
        // of a name it hides is a test of that other name.
        scopes_.emplace_back();
        for (const auto& binding : stmt.bindings) hide(binding.text);
        const auto condition = test(stmt.expressions.front(), flow.present);
        auto yes = fork(flow, condition.when_true);
        auto no = fork(flow, condition.when_false);
        check_body(stmt.body, yes);
        check_body(stmt.alternative, no);
        pop_scope();
        if (!stmt.initializer.empty()) pop_scope();
        if (stmt.negated_narrowing && !yes.reachable)
            for (const auto& binding : stmt.bindings) declare(binding.text, flow);
        const bool reachable = flow.reachable;
        flow.reachable = false;
        merge(flow, yes);
        merge(flow, no);
        flow.reachable &= reachable;
    }

    void loop(const Statement& stmt, Flow& flow) {
        scopes_.emplace_back();
        for (const auto& init : stmt.initializer) check_statement(init, flow);
        // Every binding the loop assigns may be absent at its next test.
        std::set<std::string, std::less<>> assigned;
        assigned_in(stmt, assigned);
        for (const auto& name : assigned) {
            if (name.starts_with('.')) {
                kill_member(flow, std::string_view(name).substr(1));
            } else {
                kill(flow, name);
                if (!declared(name)) kill_member(flow, name);
            }
        }

        const auto* condition = stmt.expressions.empty() || stmt.kind == StmtKind::ForEach
                                    ? nullptr : &stmt.expressions.front();
        if (stmt.kind == StmtKind::ForEach) read(stmt.expressions.front(), flow.present);
        const bool post_test = stmt.kind == StmtKind::Do;
        const auto outer_breaks = std::exchange(flow.breaks, std::nullopt);
        const auto outer_continues = std::exchange(flow.continues, std::nullopt);

        Outcome head{flow.present, flow.present};
        if (condition && !post_test) head = test(*condition, flow.present);
        auto iteration = fork(flow, head.when_true);
        if (stmt.kind == StmtKind::ForEach) {
            scopes_.emplace_back();
            declare(stmt.declaration->name, iteration);
        }
        check_body(stmt.body, iteration);
        if (stmt.kind == StmtKind::ForEach) pop_scope();
        auto next = fork(flow, iteration.present);
        next.reachable = iteration.reachable;
        if (iteration.continues) {
            next.present = next.reachable ? meet(next.present, *iteration.continues) : *iteration.continues;
            next.reachable = true;
        }
        for (const auto& step : stmt.step) check_statement(step, next);
        Present after_test = head.when_false;
        bool exits_by_test = condition != nullptr || stmt.kind == StmtKind::ForEach;
        if (condition && post_test) {
            const auto tail = test(*condition, next.present);
            after_test = tail.when_false;
            exits_by_test = next.reachable;
        }
        Flow after;
        after.reachable = false;
        if (exits_by_test) {
            after.present = after_test;
            after.reachable = flow.reachable;
        }
        if (iteration.breaks) {
            Flow broken;
            broken.present = *iteration.breaks;
            merge(after, broken);
        }
        flow.present = after.present;
        flow.reachable = after.reachable;
        flow.breaks = outer_breaks;
        flow.continues = outer_continues;
        pop_scope();
    }

    // A match or select statement is taken to complete without running any
    // arm as well, so the code after it keeps only the facts before it.
    void match(const Statement& stmt, Flow& flow) {
        read(stmt.expressions.front(), flow.present);
        const auto before = flow;
        bool absent_matched = false;
        for (const auto& arm : stmt.arms) {
            auto selected = fork(before, arm_facts(stmt.expressions.front(), arm, before.present, absent_matched));
            absent_matched = absent_matched || absent_arm(arm, stmt.expressions.front(), before.present);
            begin_arm(arm, selected.present);
            if (arm.guard) selected.present = test(*arm.guard, selected.present).when_true;
            for (const auto& child : arm.body) check_statement(child, selected);
            pop_scope();
            merge(flow, selected);
        }
        flow.reachable &= before.reachable;
    }

    void select(const Statement& stmt, Flow& flow) {
        for (const auto& arm : stmt.select_arms)
            if (arm.operation) read(*arm.operation, flow.present);
        const auto before = flow;
        for (const auto& arm : stmt.select_arms) {
            auto selected = fork(before, before.present);
            scopes_.emplace_back();
            if (arm.binding) hide(arm.binding->text);
            check_body(arm.body, selected);
            pop_scope();
            merge(flow, selected);
        }
        flow.reachable &= before.reachable;
    }

    void check_statement(const Statement& stmt, Flow& flow) {
        switch (stmt.kind) {
        case StmtKind::Assignment: {
            const auto& destination = stmt.expressions[0];
            // The written place is not read; the places it is reached through are.
            if (destination.kind == ExprKind::Member) read_receiver(destination, flow.present);
            else if (destination.kind != ExprKind::Name) read(destination, flow.present);
            read(stmt.expressions[1], flow.present);
            kill_place(flow, destination);
            return;
        }
        case StmtKind::MultipleAssignment: {
            // `a, b = x, y;` (CoreLanguage.md, Multiple assignment): every
            // place's receivers and indices, then every value, then the
            // stores, each of which forgets what was known of its place.
            const auto places = std::span(stmt.expressions).first(stmt.targets);
            for (const auto& destination : places) {
                if (destination.kind == ExprKind::Member) read_receiver(destination, flow.present);
                else if (destination.kind != ExprKind::Name) read(destination, flow.present);
            }
            for (auto i = stmt.targets; i < stmt.expressions.size(); ++i) read(stmt.expressions[i], flow.present);
            for (const auto& destination : places)
                if (destination.kind != ExprKind::Name || destination.text != "_") kill_place(flow, destination);
            return;
        }
        case StmtKind::While:
        case StmtKind::Do:
        case StmtKind::For:
        case StmtKind::ForEach:
            loop(stmt, flow);
            return;
        case StmtKind::If:
            branch(stmt, flow);
            return;
        case StmtKind::Match:
            match(stmt, flow);
            return;
        case StmtKind::Select:
            select(stmt, flow);
            return;
        case StmtKind::Defer: {
            // The deferred call runs at the scope's exit: nothing is known there.
            for (const auto& expr : stmt.expressions) read(expr, {});
            return;
        }
        default:
            break;
        }
        for (const auto& expr : stmt.expressions) read(expr, flow.present);
        switch (stmt.kind) {
        case StmtKind::Binding: {
            const auto& declaration = *stmt.declaration;
            if (declaration.initializer) read(*declaration.initializer, flow.present);
            if (declaration.name != "_") declare(declaration.name, flow, declaration.type ? &*declaration.type : nullptr);
            break;
        }
        case StmtKind::Destructure:
            for (const auto& binding : stmt.bindings)
                if (binding.text != "_") declare(binding.text, flow);
            break;
        case StmtKind::Block:
            check_body(stmt.body, flow);
            break;
        case StmtKind::Scope:
        case StmtKind::Using:
            scopes_.emplace_back();
            for (const auto& binding : stmt.bindings) hide(binding.text);
            check_body(stmt.body, flow);
            pop_scope();
            break;
        case StmtKind::Return:
            flow.reachable = false;
            break;
        case StmtKind::Break:
            if (flow.reachable) join(flow.breaks, flow.present);
            flow.reachable = false;
            break;
        case StmtKind::Continue:
            if (flow.reachable) join(flow.continues, flow.present);
            flow.reachable = false;
            break;
        case StmtKind::Expression: {
            const auto& expr = stmt.expressions.front();
            if (!lookup("trap_with_message") && expr.kind == ExprKind::Call &&
                expr.operands.front().kind == ExprKind::Name && expr.operands.front().text == "trap_with_message")
                flow.reachable = false;
            break;
        }
        default:
            break;
        }
    }
};

} // namespace

PresentReads proved_present_reads(std::span<const Parameter> parameters, std::span<const Statement> body,
                                  const PresenceResolver& resolver) {
    return Analysis(resolver).run(parameters, body);
}

PresentReads proved_present_reads(std::span<const Parameter> parameters, const Expr& expr,
                                  const PresenceResolver& resolver) {
    return Analysis(resolver).run(parameters, expr);
}

} // namespace neura
