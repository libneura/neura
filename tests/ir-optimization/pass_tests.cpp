// Structural assertions for the passes over the values of locals and for
// inlining: where each rewrite applies, where it must not, and what inlining
// records. Behavior is compared in behavior_tests.cpp.
#include "ir-optimization/optimizer.hpp"
#include "neura-ir/attributes.hpp"
#include "neura-ir/module_dispatch.hpp"
#include "neura-ir/purity.hpp"
#include "neura-ir/reference_storage.hpp"
#include "neura-ir/specialize.hpp"
#include "support.hpp"

#include "concurrency_support.hpp"

namespace neura::testing {
namespace {

struct Expectation {
    std::string_view function;
    std::string_view shape;
};

IrProgram prepared(const Environment& environment, std::string_view file) {
    auto program = lower_fixture(environment, file);
    materialize_reference_storage(program);
    specialize(program);
    return program;
}

OptimizationReport only(IrProgram& program, std::string_view pass) {
    OptimizationOptions options;
    options.passes = {std::string(pass)};
    return optimize(program, options);
}

// Runs `pass` alone on the lowered `file` and compares the listed bodies.
void expect_pass(const Environment& environment, std::string_view file, std::string_view pass,
                 std::initializer_list<Expectation> rewritten, std::initializer_list<std::string_view> unchanged) {
    const auto original = lower_fixture(environment, file);
    auto program = original;
    only(program, pass);
    for (const auto& expectation : rewritten) {
        check_equal(shape(program, body_of(program, expectation.function)), expectation.shape,
                    std::string(pass) + " on " + std::string(expectation.function));
    }
    for (const auto function : unchanged) {
        check_equal(shape(program, body_of(program, function)), shape(original, body_of(original, function)),
                    std::string(pass) + " must leave " + std::string(function));
    }
}

} // namespace

NEURA_TEST(structure, propagates_copies_of_unchanged_values) {
    expect_pass(environment, "dataflow.nra", "propagate-copies",
                {{"Dataflow.propagate_constant", "(return (binary + (load value) (integer 3)))"},
                 {"Dataflow.propagate_chain", "(return (binary * (load value) (integer 2)))"},
                 {"Dataflow.propagate_into_loop",
                  "(initialize total (integer 0)) (initialize index (integer 0)) (loop (binary < (load index) (load "
                  "limit)) {(initialize current (load index)) (store (load total) (binary + (load total) (load "
                  "current))) (store (load index) (binary + (load index) (integer 1)))}) (return (load total))"},
                 {"Dataflow.propagate_wide", "(return (binary + (load value) (integer 18446744073709551615)))"}},
                {"Dataflow.keep_stored_local", "Dataflow.keep_copy_of_changed_source",
                 "Dataflow.keep_copy_of_changed_parameter"});
}

NEURA_TEST(structure, reuses_values_whose_operands_are_unchanged) {
    expect_pass(environment, "dataflow.nra", "eliminate-common-subexpressions",
                {{"Dataflow.reuse_across_call",
                  "(initialize product (binary * (load left) (load right))) (discard (virtual_call mark (receiver "
                  "Dataflow) (integer 1))) (initialize again (load product)) (return (binary - (load again) (load "
                  "product)))"},
                 {"Dataflow.reuse_nested",
                  "(initialize sum (binary + (load left) (load right))) (branch (binary < (load left) (load right)) "
                  "{(return (binary / (load sum) (integer 2)))}) (return (binary - (binary + (convert (virtual_call "
                  "mark (receiver Dataflow) (integer 1))) (load sum)) (load sum)))"},
                 {"Dataflow.reuse_in_loop",
                  "(initialize difference (binary - (load left) (load right))) (initialize total (integer 0)) "
                  "(initialize index (integer 0)) (loop (binary < (load index) (integer 3)) {(store (load total) "
                  "(binary + (load total) (load difference))) (store (load index) (binary + (load index) (integer "
                  "1)))}) (return (binary - (load total) (load difference)))"},
                 {"Dataflow.reuse_unsigned_difference",
                  "(initialize difference (binary - (load left) (load right))) (return (binary + (binary / (load "
                  "difference) (integer 2)) (binary / (load difference) (integer 2))))"}},
                {"Dataflow.keep_after_operand_write", "Dataflow.keep_after_local_write",
                 "Dataflow.keep_after_global_write", "Dataflow.keep_after_element_write"});
}

NEURA_TEST(structure, hoists_only_pure_and_total_invariants) {
    expect_pass(environment, "dataflow.nra", "hoist-loop-invariants",
                {{"Dataflow.hoist_invariant",
                  "(initialize total (integer 0)) (initialize index (integer 0)) (initialize small (binary < (load "
                  "base) (integer 10))) (loop (binary < (load index) (load limit)) {(branch (load small) {(store "
                  "(load total) (binary + (load total) (integer 1)))}) (store (load index) (binary + (load index) "
                  "(integer 1)))}) (return (load total))"}},
                {"Dataflow.keep_trapping_invariant", "Dataflow.keep_variant", "Dataflow.keep_zero_trip_trap"});
}

// A kernel that sorts a list in place writes that list (neura-ir/purity.hpp):
// a method that passes it a list it did not allocate is impure, so its calls
// are neither reused nor removed, and a read of the list after the kernel is
// not replaced by one before it. A function that sorts only a list of its own,
// or calls that method only on an object of its own, is pure.
NEURA_TEST(structure, kernel_writes_block_reuse_and_removal) {
    expect_pass(environment, "purity.nra", "eliminate-common-subexpressions", {},
                {"Purity.keep_kernel_writer_calls", "Purity.reread_after_kernel_write"});
    expect_pass(environment, "purity.nra", "remove-pure-discards", {}, {"Purity.keep_unused_kernel_writer"});
    for (const bool specialized : {false, true}) {
        const auto program = specialized ? prepared(environment, "purity.nra") : lower_fixture(environment, "purity.nra");
        const PurityAnalysis purity(program);
        check(!purity.pure(find_symbol(program, "Purity.Bag.first_then_sort")), "first_then_sort writes its receiver's list");
        check(purity.pure(find_symbol(program, "Purity.smaller")), "smaller writes only a list it allocated");
        // It calls the impure method only on a bag it allocated.
        check(purity.pure(find_symbol(program, "Purity.keep_kernel_writer_calls")),
              "keep_kernel_writer_calls writes only a bag it allocated");
    }
}

// A call that names a private method runs that method (neura-ir/dispatch.hpp).
// A module call of a private function, through a module that declares a
// namesake, is bound to the private function, and a call of an exported
// namesake is bound to the exported function and inlined. On classes, which
// no pass rewrites by target, the only target of a private method's call is
// the method, so a pure private method keeps its caller pure although a
// subclass declares an impure namesake, and a call of an exported namesake
// never counts the base's private method.
NEURA_TEST(structure, private_calls_bind_to_the_declared_method) {
    const auto original = prepared(environment, "private-members.nra");
    auto program = original;
    only(program, "inline-calls");
    check_equal(shape(program, body_of(program, "PrivateMembers.louder_step")),
                std::string("(return (binary + (scoped_value {(integer 3)}) (load x)))"),
                "inline-calls on PrivateMembers.louder_step");
    // Steps's call of step with MoreSteps as its receiver, the shape it would
    // take if run were inlined into a call through MoreSteps (run is not
    // inlinable, since it calls): its target is Steps's step.
    {
        const ModuleDispatch modules(original);
        auto call = body_of(original, "PrivateMembers.Steps.run").front().operands.front();
        check(call.op == IrOp::VirtualCall && call.operands.size() == 1, "run calls step");
        const auto more = find_symbol(original, "PrivateMembers.MoreSteps");
        call.operands.front().op = IrOp::Reference;
        call.operands.front().symbol = more;
        call.operands.front().type = original.symbols[more].type;
        check_equal(modules.target(call), find_symbol(original, "PrivateMembers.Steps.step"),
                    "the target of Steps's step through MoreSteps");
    }
    for (const bool specialized : {false, true}) {
        const auto lowered =
            specialized ? prepared(environment, "private-members.nra") : lower_fixture(environment, "private-members.nra");
        const PurityAnalysis purity(lowered);
        const auto base_step = find_symbol(lowered, "PrivateMembers.Base.step");
        const auto exported_step = find_symbol(lowered, "PrivateMembers.Exported.step");
        const auto further_step = find_symbol(lowered, "PrivateMembers.Further.step");
        check(purity.pure(find_symbol(lowered, "PrivateMembers.Base.twice")), "Base.twice calls only Base's pure step");
        std::vector<std::vector<SymbolId>> found;
        const auto visit = [&](const auto& self, const IrNode& node) -> void {
            if (node.op == IrOp::VirtualCall && node.symbol < lowered.symbols.size() &&
                lowered.symbols[node.symbol].name == "step")
                found.push_back(purity.targets(node));
            for (const auto& child : node.operands) self(self, child);
            for (const auto& child : node.body) self(self, child);
            for (const auto& child : node.alternative) self(self, child);
        };
        for (const auto& node : body_of(lowered, "PrivateMembers.Base.twice")) visit(visit, node);
        check_equal(found.size(), std::size_t{2}, "calls of step in Base.twice");
        for (const auto& targets : found)
            check(targets == std::vector<SymbolId>{base_step}, "a call of Base's private step runs only it");
        found.clear();
        for (const auto& node : body_of(lowered, "PrivateMembers.exported_call")) visit(visit, node);
        check_equal(found.size(), std::size_t{1}, "calls of step in exported_call");
        check(found.front() == std::vector<SymbolId>{std::min(exported_step, further_step),
                                                     std::max(exported_step, further_step)},
              "a call of Exported's step runs Exported's or Further's, never Base's");
    }
}

NEURA_TEST(structure, removes_dead_stores_to_value_locals) {
    expect_pass(environment, "dataflow.nra", "remove-dead-stores",
                {{"Dataflow.drop_overwritten",
                  "(initialize result (integer 0)) (discard (binary + (load value) (integer 1))) (store (load "
                  "result) (load value)) (return (load result))"},
                 {"Dataflow.drop_unread",
                  "(discard (virtual_call mark (receiver Dataflow) (load value))) (return (load value))"},
                 {"Dataflow.keep_dead_wide_product",
                  "(discard (binary * (load left) (load right))) (return (load left))"}},
                {"Dataflow.keep_read_between", "Dataflow.keep_store_before_break", "Dataflow.keep_reference_store",
                 "Dataflow.keep_text_store"});
}

NEURA_TEST(structure, writes_constant_format_fields_without_the_general_formatter) {
    const auto original = prepared(environment, "../programs/formatting.nra");
    auto program = original;
    const auto report = only(program, "format-fields");
    check(report.rewrites("format-fields") > 0, "no pattern was rewritten");
    const auto occurrences = [](const IrProgram& of, std::string_view function, std::string_view callee) {
        const auto text = shape(of, body_of(of, function));
        std::size_t count = 0;
        for (auto at = text.find(callee); at != std::string::npos; at = text.find(callee, at + 1)) ++count;
        return count;
    };
    const auto calls = [&](std::string_view function, std::string_view callee) {
        return occurrences(program, function, callee);
    };
    // One argument is written in place of the call where that makes no text
    // but the result.
    check_equal(calls("App.name", "$fields"), std::size_t{0}, "App.name calls no added function");
    check_equal(calls("App.name", "text_right"), std::size_t{1}, "App.name writes its field");
    // Others are arguments of an added function, whose frame ends with the
    // text: the caller gets no local and no field's text.
    check_equal(calls("App.one", "$fields"), std::size_t{1}, "App.one calls its function");
    check_equal(calls("App.one", "number_right"), std::size_t{0}, "App.one writes no field itself");
    check_equal(calls("App.later", "$fields"), std::size_t{1}, "App.later calls its function");
    check_equal(calls("App.later", "number_right"), std::size_t{0}, "App.later writes no field itself");
    check_equal(calls("App.dropped", "(initialize "), occurrences(original, "App.dropped", "(initialize "),
                "App.dropped has no new local");
    // A pattern stays with the general formatter when a width is computed
    // or over 1000, when it is invalid, and for a character.
    check_equal(calls("App.widths", "(virtual_call vformat"), std::size_t{1}, "the nested width");
    check_equal(calls("App.widths", "(virtual_call format"), std::size_t{1}, "the width over 1000");
    check_equal(calls("App.main", "(virtual_call format"), std::size_t{4}, "the invalid patterns and the character");
    // The added functions take each value once and only return the text.
    std::size_t added = 0;
    for (const auto& body : program.bodies) {
        const auto& name = program.symbols[body.owner].name;
        if (name != "$fields" && name != "$text") continue;
        ++added;
        check(body.instructions.size() == 1 && body.instructions.front().op == IrOp::Return, "the body of " + name);
    }
    check(added > 0 && program.bodies.size() == original.bodies.size() + added, "the added functions");
    check_equal(only(program, "format-fields").rewrites("format-fields"), std::size_t{0}, "a second run");
}

NEURA_TEST(structure, writes_console_output_without_the_general_formatter) {
    auto program = prepared(environment, "../programs/formatting-output.nra");
    only(program, "format-fields");
    const auto count = [&](std::string_view function, std::string_view callee) {
        const auto text = shape(program, body_of(program, function));
        std::size_t found = 0;
        for (auto at = text.find(callee); at != std::string::npos; at = text.find(callee, at + 1)) ++found;
        return found;
    };
    for (const auto* formatted : {"println", "print", "eprintln", "eprint"}) {
        const auto call = std::string("(virtual_call ") + formatted + " ";
        check_equal(count("App.plain", call), std::size_t{0}, "App.plain: " + call);
        check_equal(count("App.fields", call), std::size_t{0}, "App.fields: " + call);
    }
    check_equal(count("App.plain", "(virtual_call check_written"), std::size_t{8}, "App.plain checks each write");
    check_equal(count("App.plain", "(virtual_call try_print_line"), std::size_t{4}, "App.plain writes four lines");
    // The try_ forms return the writer's result.
    check_equal(count("App.results", "(virtual_call check_written"), std::size_t{0}, "App.results checks none");
    check_equal(count("App.results", "(virtual_call try_println"), std::size_t{1}, "the invalid pattern");
    check_equal(count("App.main", "(virtual_call println"), std::size_t{1}, "the pattern without a value");
}

NEURA_TEST(structure, constant_format_fields_leave_tasks_alone) {
    auto program = prepared(environment, "../programs/formatting-tasks.nra");
    // Each of the two signs of a task is enough: a poll at a call, and an
    // operation of a task anywhere in the program.
    const auto poll = [](IrProgram& of, bool polls) {
        const auto mark = [&](const auto& self, std::vector<IrNode>& nodes) -> void {
            for (auto& node : nodes) {
                if (node.op == IrOp::Call || node.op == IrOp::VirtualCall) node.poll = polls;
                self(self, node.operands);
                self(self, node.body);
                self(self, node.alternative);
            }
        };
        for (auto& body : of.bodies) mark(mark, body.instructions);
    };
    auto unpolled = program;
    poll(unpolled, false);
    check(uses_tasks(unpolled), "the program uses tasks");
    check_equal(only(unpolled, "format-fields").rewrites("format-fields"), std::size_t{0}, "rewrites with tasks and no poll");
    auto polled = prepared(environment, "../programs/formatting.nra");
    check(!uses_tasks(polled), "the program uses no task");
    poll(polled, true);
    check_equal(only(polled, "format-fields").rewrites("format-fields"), std::size_t{0}, "rewrites of calls that poll");
    check_equal(only(program, "format-fields").rewrites("format-fields"), std::size_t{0}, "rewrites with tasks");
}

NEURA_TEST(structure, sorts_numbers_by_their_own_order_with_kernels) {
    auto program = prepared(environment, "../programs/number-sorts.nra");
    const auto original = program;
    // One per element type and the two of App.same_comparator. A function of
    // the pass's table that is renamed or takes other parameters is missing here.
    const auto report = only(program, "sort-with-kernels");
    check_equal(report.rewrites("sort-with-kernels"), std::size_t{7}, "the rewritten sorts");
    check_equal(program.symbols.size(), original.symbols.size(), "the pass adds no symbol");
    const auto text = [&](std::string_view function) { return shape(program, body_of(program, function)); };
    for (const auto* list : {"App.int64_list", "App.uint64_list", "App.float64_list"}) {
        check(text(list).find("(virtual_call sort_ascending") != std::string::npos, std::string(list) + ": " + text(list));
    }
    for (const auto* list : {"App.int32_list", "App.uint32_list", "App.same_comparator"}) {
        check(text(list).find("(virtual_call sort_natural") != std::string::npos, std::string(list) + ": " + text(list));
        check(text(list).find("(virtual_call sort<") == std::string::npos, std::string(list) + ": " + text(list));
    }
    // The call names the overload for the element.
    for (const auto& body : program.bodies) {
        const auto check_call = [&](const auto& self, const std::vector<IrNode>& nodes) -> void {
            for (const auto& node : nodes) {
                self(self, node.operands);
                self(self, node.body);
                self(self, node.alternative);
                if (node.op != IrOp::VirtualCall) continue;
                const auto& function = program.symbols[node.symbol];
                if (!function.name.starts_with("sort_ascending") && !function.name.starts_with("sort_natural")) continue;
                check(node.operands.size() == 2 && function.parameters.size() == 1, "the arguments of " + function.name);
                check(program.symbols[function.parameters[0]].type == node.operands[1].type,
                      "the overload that " + program.symbols[body.owner].name + " calls");
            }
        };
        check_call(check_call, body.instructions);
    }
    // Every other comparator, a module of the program with the library's
    // name, and sort_range stay.
    for (const auto* kept : {"App.own_comparator", "App.own_module", "App.own_sort", "App.captured", "App.passed_on", "App.part"}) {
        check_equal(text(kept), shape(original, body_of(original, kept)), kept);
    }
    check_equal(only(program, "sort-with-kernels").rewrites("sort-with-kernels"), std::size_t{0}, "a second run");

    // Each of the two signs of a task is enough, as for format-fields.
    auto tasks = prepared(environment, "../programs/number-sorts-tasks.nra");
    const auto poll = [](IrProgram& of, bool polls) {
        const auto mark = [&](const auto& self, std::vector<IrNode>& nodes) -> void {
            for (auto& node : nodes) {
                if (node.op == IrOp::Call || node.op == IrOp::VirtualCall) node.poll = polls;
                self(self, node.operands);
                self(self, node.body);
                self(self, node.alternative);
            }
        };
        for (auto& body : of.bodies) mark(mark, body.instructions);
    };
    poll(tasks, false);
    check(uses_tasks(tasks), "the program uses tasks");
    check_equal(only(tasks, "sort-with-kernels").rewrites("sort-with-kernels"), std::size_t{0}, "rewrites with tasks");
    auto polled = original;
    poll(polled, true);
    check_equal(only(polled, "sort-with-kernels").rewrites("sort-with-kernels"), std::size_t{0}, "rewrites of calls that poll");
}

NEURA_TEST(structure, inlines_calls_that_cannot_trap_call_or_allocate) {
    const auto original = prepared(environment, "inlining.nra");
    auto program = original;
    const auto report = only(program, "inline-calls");
    check(report.rewrites("inline-calls") > 0, "nothing was inlined");
    const std::initializer_list<Expectation> rewritten{
        // A returned call: the callee's returns return from the caller.
        {"Inlining.maximum",
         "(block {(initialize $inline.larger.left (load left)) (initialize $inline.larger.right (load right)) "
         "(branch (binary > (load $inline.larger.left) (load $inline.larger.right)) {(return (load "
         "$inline.larger.left))}) (return (load $inline.larger.right))})"},
        // Early returns in an expression: the body runs once in a loop.
        {"Inlining.maximum_in_expression",
         "(return (binary == (scoped_value {(initialize $inline.larger.left (load left)) (initialize "
         "$inline.larger.right (load right)) (initialize $inline.larger.result (integer 0)) (loop (boolean true) "
         "{(branch (binary > (load $inline.larger.left) (load $inline.larger.right)) {(store (load "
         "$inline.larger.result) (load $inline.larger.left)) (break)}) (store (load $inline.larger.result) (load "
         "$inline.larger.right)) (break)}) (load $inline.larger.result)}) (load left)))"},
        // Arguments initialize the parameters once, left to right.
        {"Inlining.argument_order",
         "(block {(initialize $inline.pick.flag (binary > (load left) (load right))) (initialize "
         "$inline.pick.left (virtual_call mark (receiver Inlining) (load left))) (initialize $inline.pick.right "
         "(virtual_call mark (receiver Inlining) (load right))) (branch (load $inline.pick.flag) {(return (load "
         "$inline.pick.left))} else {(return (load $inline.pick.right))})})"},
        // A discarded void call whose body names the module's receiver.
        {"Inlining.remember_discarded",
         "(block {(initialize $inline.remember.flag (load flag)) (branch (load $inline.remember.flag) {(store "
         "(load seen (reference Inlining)) (boolean true))})}) (block {(initialize $inline.pick.flag (load flag)) "
         "(initialize $inline.pick.left (integer 1)) (initialize $inline.pick.right (integer 2)) (loop (boolean "
         "true) {(branch (load $inline.pick.flag) {(discard (load $inline.pick.left)) (break)} else {(discard "
         "(load $inline.pick.right)) (break)})})}) (return (load seen (receiver Inlining)))"},
    };
    for (const auto& expectation : rewritten) {
        check_equal(shape(program, body_of(program, expectation.function)), expectation.shape,
                    std::string(expectation.function));
    }
    // A callee that may trap, is recursive, requests an effect, returns a
    // reference, or exceeds the size budget stays a call.
    for (const auto* function : {"Inlining.keep_trapping_callee", "Inlining.keep_recursive_callee",
                                 "Inlining.keep_effectful_callee", "Inlining.keep_reference_result",
                                 "Inlining.ranges"}) {
        check_equal(shape(program, body_of(program, function)), shape(original, body_of(original, function)),
                    std::string(function) + " must keep its call");
    }
    // Only calls are inlined; callees keep their bodies.
    check_equal(shape(program, body_of(program, "Inlining.larger")),
                shape(original, body_of(original, "Inlining.larger")), "the callee's own body");
}

NEURA_TEST(structure, inlining_records_sites_and_keeps_spans) {
    const auto original = prepared(environment, "inlining.nra");
    auto program = original;
    only(program, "inline-calls");
    const auto caller = find_symbol(program, "Inlining.maximum");
    const auto callee = find_symbol(program, "Inlining.larger");
    const auto& before = body_of(original, "Inlining.maximum").front().operands.front();
    const auto& block = body_of(program, "Inlining.maximum").front();
    check(block.inline_site != 0 && block.inline_site <= program.inline_sites.size(), "the block has no site");
    const auto& site = program.inline_sites[block.inline_site - 1];
    check(site.callee == callee && site.caller == caller && site.parent == 0, "the site names the call");
    check(same_span(site.call, before.span), "the site keeps the call's span");
    check(same_span(block.span, before.span), "the block takes the call's span");
    // The inlined branch keeps the callee's span and records the site.
    const auto& branch = block.body.at(2);
    const auto& original_branch = body_of(original, "Inlining.larger").front();
    check(branch.op == IrOp::Branch && same_span(branch.span, original_branch.span),
          "the inlined branch keeps the callee's span: " + describe(branch.span));
    check(branch.inline_site == block.inline_site, "the inlined branch records the site");
    // Each inlined local is a new local of the caller.
    const auto local = branch.operands.front().operands.front().symbol;
    check(local >= original.symbols.size() && program.symbols[local].owner == caller &&
              program.symbols[local].kind == SymbolKind::Local,
          "the inlined parameter is a new local of the caller");
    // Nothing is recorded without inlining.
    check(original.inline_sites.empty(), "sites before optimization");
}

NEURA_TEST(structure, inline_directives_override_the_budget) {
    const auto original = prepared(environment, "inlining.nra");
    {
        auto program = original;
        set_attribute(program.symbols[find_symbol(program, "Inlining.is_digit")], AttributeId::InlineDirective,
                      attribute_unsigned(static_cast<std::uint64_t>(InlineDirective::Never)));
        only(program, "inline-calls");
        check_equal(shape(program, body_of(program, "Inlining.digits")),
                    shape(original, body_of(original, "Inlining.digits")), "Never keeps the calls");
    }
    {
        auto program = original;
        set_attribute(program.symbols[find_symbol(program, "Inlining.in_ranges")], AttributeId::InlineDirective,
                      attribute_unsigned(static_cast<std::uint64_t>(InlineDirective::Always)));
        only(program, "inline-calls");
        check(body_of(program, "Inlining.ranges").front().op == IrOp::Block, "Always inlines past the budget");
    }
    {
        // Always does not lift the other conditions.
        auto program = original;
        set_attribute(program.symbols[find_symbol(program, "Inlining.add")], AttributeId::InlineDirective,
                      attribute_unsigned(static_cast<std::uint64_t>(InlineDirective::Always)));
        only(program, "inline-calls");
        check_equal(shape(program, body_of(program, "Inlining.keep_trapping_callee")),
                    shape(original, body_of(original, "Inlining.keep_trapping_callee")),
                    "Always keeps a callee that may trap");
    }
}

// Every call in a program with tasks is a poll, which inlining would remove.
NEURA_TEST(structure, programs_with_tasks_are_not_inlined) {
    std::size_t programs = 0;
    for (const auto& fixture : concurrency_fixtures(environment)) {
        auto program = prepare_concurrent(fixture.path);
        if (!uses_tasks(program)) continue;
        const auto report = only(program, "inline-calls");
        check_equal(report.rewrites("inline-calls"), std::size_t{0}, fixture.name);
        ++programs;
    }
    check(programs > 0, "no concurrent fixtures");
}

} // namespace neura::testing

namespace neura::testing {

// docs/design/Lifetime030.md, "Optimization and tiers": a Cleanup is never
// removed, duplicated, merged or moved, and nothing moves across one. The
// passes leave a body that holds one as lowering wrote it, each alone and
// all together, and inline no call into it.
NEURA_TEST(structure, passes_leave_bodies_with_cleanups) {
    const auto original = lower_fixture(environment, "lifetime.nra");
    const std::initializer_list<std::string_view> functions{"Lifetime.saved_argument", "Lifetime.held_return",
                                                            "Lifetime.loop_exits"};
    for (const auto& pass : optimization_passes()) {
        auto program = original;
        only(program, pass.name);
        for (const auto function : functions)
            check_equal(shape(program, body_of(program, function)), shape(original, body_of(original, function)),
                        std::string(pass.name) + " must leave " + std::string(function));
    }
    auto program = original;
    optimize(program, {});
    for (const auto function : functions) {
        const auto& body = body_of(program, function);
        check_equal(shape(program, body), shape(original, body_of(original, function)),
                    "the optimizer must leave " + std::string(function));
        check(shape(program, body).find("(cleanup") != std::string::npos, std::string(function) + " keeps its cleanup");
    }
}

} // namespace neura::testing
