// The containment analysis of value types (src/neura-ir/containment.hpp,
// docs/design/Representation030.md "Finite aggregates") and the payloads that
// recursive-enum boxing stores on the heap (docs/lang/Types.md, "Recursive
// enums"). Each case lowers and specializes a program from
// tests/ir-optimization/containment and checks the cycles it closes, the
// payloads that break them, and the value layouts with those payloads boxed.
#include "neura-ir/aggregate.hpp"
#include "neura-ir/containment.hpp"
#include "neura-ir/inline_limit.hpp"
#include "neura-ir/specialize.hpp"
#include "neura-ir/value_layout.hpp"
#include "support.hpp"

#include <algorithm>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace neura::testing {
namespace {

IrProgram specialized(const Environment& environment, std::string_view file) {
    auto program = lower_files({environment.source_dir / "tests" / "ir-optimization" / "containment" / file});
    specialize(program);
    return program;
}

std::vector<std::string> paths(const IrProgram& program) {
    std::vector<std::string> result;
    for (const auto& cycle : find_containment_cycles(program)) {
        result.push_back(describe_containment_cycle(program, cycle));
    }
    return result;
}

std::string joined(const std::vector<std::string>& items) {
    std::string text;
    for (const auto& item : items) text += (text.empty() ? "" : " | ") + item;
    return text;
}

void expect_paths(const Environment& environment, std::string_view file, std::vector<std::string> expected) {
    const auto program = specialized(environment, file);
    check_equal(joined(paths(program)), joined(expected), std::string(file));
}

NEURA_TEST(structure, containment_accepts_references_and_separate_storage) {
    const auto program = specialized(environment, "accepted.nra");
    // The nested instance exists, so the case checks it.
    check(std::ranges::any_of(program.symbols, [](const IrSymbol& item) { return item.name == "Box<Box<int32>>"; }),
          "Box<Box<int32>> is instantiated");
    check(find_containment_cycles(program).empty(), "accepted.nra closes no cycle: " + joined(paths(program)));
}

NEURA_TEST(structure, containment_finds_a_direct_cycle) {
    // The first payload that closes the cycle names it; the second is the
    // same cycle and is not listed again.
    expect_paths(environment, "self.nra", {"Tree -> Tree.Branch.0: Tree"});
    const auto program = specialized(environment, "self.nra");
    check_equal(find_containment_cycles(program).size(), std::size_t{1}, "one cycle");
}

NEURA_TEST(structure, containment_finds_a_mutual_cycle_once) {
    expect_paths(environment, "mutual.nra",
                 {"Expression -> Expression.Group.0: Statement -> Statement.Value.1: Expression"});
}

NEURA_TEST(structure, containment_walks_tuple_elements) {
    expect_paths(environment, "tuple.nra", {"Pair -> Pair.Two.1.1: Pair"});
}

NEURA_TEST(structure, containment_checks_each_generic_instance) {
    expect_paths(environment, "instance.nra", {"Chain<int32> -> Chain<int32>.Link.1: Chain<int32>"});
}

NEURA_TEST(structure, containment_follows_a_generic_instance) {
    expect_paths(environment, "through-generic.nra",
                 {"Tree -> Tree.Branch.1: Optional<Tree> -> Optional<Tree>.Some.0: Tree"});
}

// The boxed payloads of a program, each as Enum.Variant.position, sorted.
std::string plan(const IrProgram& program) {
    std::vector<std::string> names;
    for (const auto& item : recursive_payloads(program)) {
        const auto& variant = program.symbols[item.variant];
        names.push_back(program.symbols[variant.owner].name + "." + variant.name + "." + std::to_string(item.payload));
    }
    std::ranges::sort(names);
    return joined(names);
}

const IrType& enum_type(const IrProgram& program, std::string_view name) {
    for (const auto& item : program.symbols) {
        if (item.kind == SymbolKind::Enum && item.name == name) return item.type;
    }
    fail("no enum named " + std::string(name));
}

void expect_plan(const Environment& environment, std::string_view file, std::string_view expected) {
    check_equal(plan(specialized(environment, file)), std::string(expected), std::string(file));
}

NEURA_TEST(structure, recursive_payloads_are_the_payloads_that_hold_their_enum) {
    // Every payload whose type holds its own enum by value, and no other: both
    // subtrees of Branch, each side of a mutual pair, a tuple payload as a
    // whole, each instance of a generic enum, and both sides of a cycle
    // through a generic instance.
    expect_plan(environment, "self.nra", "Tree.Branch.0 | Tree.Branch.1");
    expect_plan(environment, "mutual.nra", "Expression.Group.0 | Statement.Value.1");
    expect_plan(environment, "tuple.nra", "Pair.Two.1");
    expect_plan(environment, "instance.nra", "Chain<int32>.Link.1");
    expect_plan(environment, "through-generic.nra", "Optional<Tree>.Some.0 | Tree.Branch.1");
    // References and separate storage break no cycle, so nothing is boxed.
    expect_plan(environment, "accepted.nra", "");
    expect_plan(environment, "standard-library.nra", "");
}

NEURA_TEST(structure, recursive_payloads_do_not_depend_on_declaration_order) {
    // The two enums of mutual.nra in the other order: their symbols are
    // numbered the other way, and the boxed payloads are the same.
    const auto first = specialized(environment, "mutual.nra");
    const auto second = specialized(environment, "reordered.nra");
    check(enum_type(first, "Expression").symbol < enum_type(first, "Statement").symbol, "mutual.nra numbers Expression first");
    check(enum_type(second, "Statement").symbol < enum_type(second, "Expression").symbol,
          "reordered.nra numbers Statement first");
    check_equal(plan(second), plan(first), "the same payloads are boxed");
}

std::string words_of(ValueLayouts& layouts, const IrType& type) {
    std::string text;
    for (const auto& suffix : layouts.layout(type, Span{}).suffixes) text += (text.empty() ? "" : " ") + suffix;
    return text;
}

NEURA_TEST(structure, a_boxed_payload_is_one_word) {
    {
        const auto program = specialized(environment, "self.nra");
        const auto& tree = enum_type(program, "Tree");
        // Each subtree is one word: a tag, the Leaf's int32, and two box
        // words that hold Tree.
        ValueLayouts layouts(program);
        check_equal(layouts.value_words(tree), std::size_t{4}, "Tree words");
        check_equal(words_of(layouts, tree), std::string(".tag .Leaf.0 .Branch.0 .Branch.1"), "Tree word names");
        const auto& layout = layouts.layout(tree, Span{});
        for (const std::size_t word : {std::size_t{2}, std::size_t{3}}) {
            const auto* payload = boxed_payload(layout.words[word]);
            check(payload != nullptr && payload->kind == TypeKind::Enum && payload->symbol == tree.symbol,
                  "word " + std::to_string(word) + " is a box of Tree");
        }
        check(boxed_payload(layout.words[1]) == nullptr, "the int32 word is not a box");
        check(layouts.boxed(layout.variants[2], 0) && layouts.boxed(layout.variants[2], 1), "Branch is boxed");
        check(!layouts.boxed(layout.variants[1], 0), "Leaf is not boxed");
        // `parts` keeps the declared payload types.
        check_equal(layout.parts.size(), std::size_t{3}, "Tree parts");
        check(layout.parts[1].kind == TypeKind::Enum && layout.parts[1].symbol == tree.symbol, "a part is Tree");
    }
    {
        // A tuple payload that holds the enum is one box, whatever it holds.
        const auto program = specialized(environment, "tuple.nra");
        ValueLayouts layouts(program);
        check_equal(words_of(layouts, enum_type(program, "Pair")), std::string(".tag .One.0|Two.0 .Two.1"), "Pair words");
    }
    {
        const auto program = specialized(environment, "mutual.nra");
        ValueLayouts layouts(program);
        check_equal(words_of(layouts, enum_type(program, "Expression")), std::string(".tag .Number.0 .Group.0"),
                    "Expression words");
        check_equal(words_of(layouts, enum_type(program, "Statement")), std::string(".tag .Value.0 .Value.1"),
                    "Statement words");
    }
    {
        const auto program = specialized(environment, "through-generic.nra");
        ValueLayouts layouts(program);
        check_equal(words_of(layouts, enum_type(program, "Tree")), std::string(".tag .Leaf.0|Branch.0 .Branch.1"),
                    "Tree words");
        check_equal(words_of(layouts, enum_type(program, "Optional<Tree>")), std::string(".tag .Some.0"),
                    "Optional<Tree> words");
    }
    {
        // A program without a recursive enum has no box word: its layouts
        // are those of an inline enum.
        const auto program = specialized(environment, "accepted.nra");
        ValueLayouts layouts(program);
        for (const auto& item : program.symbols) {
            if (item.kind != SymbolKind::Enum || !item.generics.empty() || !layouts.inline_value(item.type)) continue;
            for (const auto& word : layouts.layout(item.type, Span{}).words)
                check(boxed_payload(word) == nullptr, item.name + " has no box word");
        }
    }
}

NEURA_TEST(structure, the_inline_limit_walks_a_recursive_enum_once) {
    // Wide holds itself through Next, which is boxed, and a Row tuple over the
    // limit. The check names the tuple and finishes.
    const auto program = specialized(environment, "wide-recursive.nra");
    std::string code;
    std::string message;
    try {
        check_inline_limit(program);
    } catch (const Diagnostic& error) {
        code = error.code();
        message = error.what();
    }
    check_equal(code, std::string("E0449"), "code");
    check(message.find("(int32 x 70)") != std::string::npos, "the tuple is named: " + message);
}

NEURA_TEST(structure, containment_of_the_standard_library) {
    // Error and PortableError hold their cause through a link class, and the
    // regular expression parser's Node holds its Repeat and Group items
    // through NodeLink, so no enum contains itself. Result<int> contains Error
    // and closes no cycle.
    const auto program = specialized(environment, "standard-library.nra");
    std::set<std::string> starts;
    for (const auto& cycle : find_containment_cycles(program)) {
        starts.insert(program.symbols[cycle.steps.front().from].name);
    }
    std::string found;
    for (const auto& name : starts) found += (found.empty() ? "" : ", ") + name;
    check_equal(found, std::string(), "standard library cycles");
}

NEURA_TEST(structure, containment_of_the_backend_programs) {
    // Every program in tests/backend/programs, each lowered on its own. Only
    // the recursive-enum programs declare an enum that contains itself, and
    // boxing breaks each of their cycles. The Tree of aggregates.nra holds its
    // subtrees through TreeLink, and Tree in generic-enums.nra recurses
    // through a list.
    std::vector<fs::path> files;
    for (const auto& entry : fs::directory_iterator(environment.source_dir / "tests" / "backend" / "programs")) {
        if (entry.is_regular_file() && entry.path().extension() == ".nra") files.push_back(entry.path());
    }
    std::ranges::sort(files);
    check(files.size() > 20, "the backend programs are found");
    std::set<std::string> found;
    for (const auto& file : files) {
        auto program = lower_files({file});
        specialize(program);
        const auto name = file.filename().string();
        const bool cycles = !find_containment_cycles(program).empty();
        check(cycles == !plan(program).empty(), name + ": a payload is boxed exactly when an enum contains itself");
        if (cycles) found.insert(name);
    }
    check_equal(joined({found.begin(), found.end()}),
                std::string("recursive-enum-layers.nra | recursive-enum.nra | recursive-enums-deep.nra | "
                            "recursive-enums-tasks.nra | recursive-enums.nra"),
                "the programs that declare an enum that contains itself");
}

// supports_value_members as it was before it decided each enum once
// (e25b7073): it follows every simple path, so it is exponential in a large
// group of enums, but its answers are the reference the new function must
// keep. Test-only.
bool exhaustive_supports_value_members(const IrProgram& program, const IrType& type) {
    using Bindings = std::map<SymbolId, bool>;
    std::set<std::pair<SymbolId, std::vector<bool>>> seen;
    const auto supports = [&](const auto& self, const IrType& item, const Bindings& bindings) -> bool {
        switch (item.kind) {
        case TypeKind::Void:
        case TypeKind::Module:
        case TypeKind::Callable:
        case TypeKind::Any:
            return false;
        case TypeKind::TypeParameter: {
            const auto found = bindings.find(item.symbol);
            return found == bindings.end() || found->second;
        }
        case TypeKind::Enum: {
            if (item.symbol >= program.symbols.size()) return false;
            const auto& parameters = program.symbols[item.symbol].generics;
            Bindings inner;
            std::vector<bool> capabilities;
            for (std::size_t i = 0; i < parameters.size() && i < item.arguments.size(); ++i) {
                const bool available = self(self, item.arguments[i], bindings);
                inner.emplace(parameters[i], available);
                capabilities.push_back(available);
            }
            const auto [entry, inserted] = seen.emplace(item.symbol, capabilities);
            if (!inserted) return true;
            for (const auto& variant : program.symbols) {
                if (variant.kind != SymbolKind::Variant || variant.owner != item.symbol) continue;
                for (const auto& payload : variant.payload_types)
                    if (!self(self, payload, inner)) {
                        seen.erase(entry);
                        return false;
                    }
            }
            seen.erase(entry);
            return true;
        }
        case TypeKind::Array:
        case TypeKind::List:
        case TypeKind::Tuple:
            return std::ranges::all_of(item.arguments, [&](const IrType& part) { return self(self, part, bindings); });
        default:
            return true;
        }
    };
    return supports(supports, type, {});
}

SymbolId enum_named(const IrProgram& program, std::string_view name) {
    SymbolId found = no_symbol;
    for (SymbolId id = 0; id < program.symbols.size(); ++id)
        if (program.symbols[id].kind == SymbolKind::Enum && program.symbols[id].name == name) {
            check(found == no_symbol, "one enum is named " + std::string(name));
            found = id;
        }
    check(found != no_symbol, "an enum is named " + std::string(name));
    return found;
}

// Deciding the argument J numbers K and P; K becomes provisional
// and leaves the stack, and M, decided next, must not take K's number and be
// decided true for good. M holds P, which holds K, which holds J, which holds
// a function value.
NEURA_TEST(structure, value_members_do_not_reuse_an_open_declaration_number) {
    const auto program = lower_files({environment.source_dir / "tests" / "ir-optimization" / "containment" /
                                      "stale-position.nra"});
    const auto of = [&](std::string_view name, std::vector<IrType> arguments = {}) {
        return IrType{TypeKind::Enum, std::string(name), enum_named(program, name), std::move(arguments)};
    };
    const auto question = of("H", {of("J"), of("M")});
    check(!exhaustive_supports_value_members(program, question), "the exhaustive walk rejects H<J, M>");
    check(!supports_value_members(program, question), "H<J, M> supports no value members");
    for (const auto* name : {"J", "K", "P", "M"})
        check(!supports_value_members(program, of(name)), std::string(name) + " supports no value members");
    check(supports_value_members(program, of("Plain")), "Plain, recursive without a function value, supports them");
    check(supports_value_members(program, of("H", {of("J"), of("Plain")})), "H<J, Plain> does: X is unused");
}

// A random program of up to eight enums, some generic (a parameter may be
// unused), whose payloads are scalars, function values, type parameters,
// other enums with type arguments, lists, arrays and tuples.
struct RandomPrograms {
    std::mt19937 random;

    std::size_t below(std::size_t n) { return std::uniform_int_distribution<std::size_t>(0, n - 1)(random); }

    // In a dense program most payloads are other enums, so groups of enums
    // that hold one another are common, with an occasional function value.
    bool dense = false;

    IrType make(IrProgram& program, const std::vector<SymbolId>& enums, const std::vector<SymbolId>& parameters,
                int depth) {
        if (dense && depth > 0) {
            const auto roll = below(20);
            if (roll == 0) return {TypeKind::Callable, "func", no_symbol, {}};
            if (roll == 1) return {TypeKind::Integer, "int32", no_symbol, {}};
            const auto target = enums[below(enums.size())];
            IrType result{TypeKind::Enum, program.symbols[target].name, target, {}};
            for (std::size_t i = 0; i < program.symbols[target].generics.size(); ++i)
                result.arguments.push_back(make(program, enums, parameters, 0));
            return result;
        }
        const auto choice = below(depth > 0 ? 10 : 4);
        switch (choice) {
        case 0: return {TypeKind::Integer, "int32", no_symbol, {}};
        case 1: return below(4) == 0 ? IrType{TypeKind::Callable, "func", no_symbol, {}}
                                     : IrType{TypeKind::String, "string", no_symbol, {}};
        case 2:
        case 3:
            if (!parameters.empty()) {
                const auto parameter = parameters[below(parameters.size())];
                return {TypeKind::TypeParameter, program.symbols[parameter].name, parameter, {}};
            }
            return {TypeKind::Integer, "int32", no_symbol, {}};
        case 4:
        case 5:
        case 6: {
            const auto target = enums[below(enums.size())];
            IrType result{TypeKind::Enum, program.symbols[target].name, target, {}};
            for (std::size_t i = 0; i < program.symbols[target].generics.size(); ++i)
                result.arguments.push_back(make(program, enums, parameters, depth - 1));
            return result;
        }
        case 7: return {TypeKind::List, "list", no_symbol, {make(program, enums, parameters, depth - 1)}};
        case 8: return {TypeKind::Array, "array", no_symbol, {make(program, enums, parameters, depth - 1)}};
        default:
            return {TypeKind::Tuple, "tuple", no_symbol,
                    {make(program, enums, parameters, depth - 1), make(program, enums, parameters, depth - 1)}};
        }
    }

    // The program, and the questions to ask about it.
    std::pair<IrProgram, std::vector<IrType>> next() {
        IrProgram program;
        std::vector<SymbolId> enums;
        dense = below(2) == 0;
        const auto count = 1 + below(8);
        for (std::size_t i = 0; i < count; ++i) {
            IrSymbol item{};
            item.kind = SymbolKind::Enum;
            item.name = "E" + std::to_string(i);
            program.symbols.push_back(item);
            const auto id = program.symbols.size() - 1;
            enums.push_back(id);
            const auto generics = below(3) == 0 ? 1 + below(2) : 0;
            for (std::size_t g = 0; g < generics; ++g) {
                IrSymbol parameter{};
                parameter.kind = SymbolKind::TypeParameter;
                parameter.name = "T" + std::to_string(g);
                parameter.owner = id;
                program.symbols.push_back(parameter);
                program.symbols[id].generics.push_back(program.symbols.size() - 1);
            }
        }
        for (const auto id : enums) {
            const auto parameters = program.symbols[id].generics;
            const auto variants = 1 + below(3);
            for (std::size_t v = 0; v < variants; ++v) {
                IrSymbol variant{};
                variant.kind = SymbolKind::Variant;
                variant.name = "V" + std::to_string(v);
                variant.owner = id;
                const auto payloads = below(4);
                for (std::size_t p = 0; p < payloads; ++p)
                    variant.payload_types.push_back(make(program, enums, parameters, 2));
                program.symbols.push_back(variant);
            }
        }
        std::vector<IrType> questions;
        for (std::size_t q = 0; q < 4; ++q) questions.push_back(make(program, enums, {}, 3));
        // Q<X, Y, Z> = enum (V(Z)): one question decides several enums in
        // turn, so an enum decided while deciding an earlier argument is met
        // again (the shape of H<J, M> in the earlier test of this file).
        IrSymbol asker{};
        asker.kind = SymbolKind::Enum;
        asker.name = "Q";
        program.symbols.push_back(asker);
        const auto q_id = program.symbols.size() - 1;
        for (const auto* name : {"X", "Y", "Z"}) {
            IrSymbol parameter{};
            parameter.kind = SymbolKind::TypeParameter;
            parameter.name = name;
            parameter.owner = q_id;
            program.symbols.push_back(parameter);
            program.symbols[q_id].generics.push_back(program.symbols.size() - 1);
        }
        IrSymbol carried{};
        carried.kind = SymbolKind::Variant;
        carried.name = "V";
        carried.owner = q_id;
        carried.payload_types.push_back({TypeKind::TypeParameter, "Z", program.symbols[q_id].generics.back(), {}});
        program.symbols.push_back(carried);
        for (std::size_t q = 0; q < 6; ++q) {
            IrType question{TypeKind::Enum, "Q", q_id, {}};
            for (std::size_t i = 0; i < 3; ++i) {
                const auto target = enums[below(enums.size())];
                question.arguments.push_back(program.symbols[target].generics.empty()
                                                 ? IrType{TypeKind::Enum, program.symbols[target].name, target, {}}
                                                 : make(program, enums, {}, 1));
            }
            questions.push_back(question);
        }
        for (const auto id : enums) {
            IrType question{TypeKind::Enum, program.symbols[id].name, id, {}};
            for (std::size_t i = 0; i < program.symbols[id].generics.size(); ++i)
                question.arguments.push_back(make(program, enums, {}, 1));
            questions.push_back(question);
        }
        return {std::move(program), std::move(questions)};
    }
};

// The new supports_value_members against the exhaustive walk on seeded
// random programs: every answer must agree.
NEURA_TEST(structure, value_members_agree_with_the_exhaustive_walk) {
    std::size_t asked = 0;
    std::size_t supported = 0;
    for (const unsigned seed : {1u, 2u, 3u, 4u}) {
        RandomPrograms programs{std::mt19937(seed)};
        for (int round = 0; round < 10000; ++round) {
            const auto [program, questions] = programs.next();
            for (const auto& question : questions) {
                const auto expected = exhaustive_supports_value_members(program, question);
                if (supports_value_members(program, question) != expected)
                    fail("seed " + std::to_string(seed) + " round " + std::to_string(round) +
                         ": the answers differ for a question whose exhaustive answer is " +
                         (expected ? "true" : "false"));
                ++asked;
                supported += expected;
            }
        }
    }
    check(asked > 10000, "the comparison asks enough questions");
    check(supported > asked / 10 && supported < asked - asked / 10, "both answers occur often");
}

} // namespace
} // namespace neura::testing
