// The decompiler. `lossless`: the text form represents every valid image
// exactly, and assembling it reproduces the image's bytes (an exact,
// structural check over the corpus). The lifting and behavior suites follow.

#include "fixtures.hpp"

#include "backend/converter.hpp"
#include "decompiler/assembly.hpp"
#include "decompiler/decompile.hpp"
#include "nvm/trace.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <exception>
#include <functional>
#include <optional>
#include <thread>
#include <vector>

namespace neura::testing {
namespace {

void expect_assembly_error(std::string_view text, std::string_view fragment, std::size_t line,
                           std::source_location where = std::source_location::current()) {
    try {
        decompiler::assemble(text);
    } catch (const decompiler::AssemblyError& error) {
        check(std::string(error.what()).find(fragment) != std::string::npos,
              "expected '" + std::string(fragment) + "', got: " + error.what(), where);
        check_equal(error.line, line, "error line", where);
        return;
    }
    fail("expected an assembly error: " + std::string(fragment), where);
}

} // namespace

NEURA_TEST(lossless, every_corpus_image_round_trips) {
    std::size_t images = 0;
    for (const auto& item : image_corpus(environment)) {
        const auto image = nvr::load(item.bytes);
        const auto text = decompiler::disassemble(image);
        const auto assembled = decompiler::assemble(text);
        check(assembled == image, item.label + ": the assembled model differs from the loaded one");
        check(nvr::encode(assembled) == item.bytes, item.label + ": assembling the text changes the bytes");
        check_equal(decompiler::disassemble(assembled), text, item.label + ": disassembly is not stable");
        ++images;
    }
    check(images > 150, "the corpus covers the test programs in four variants");
}

NEURA_TEST(lossless, edited_images_round_trip) {
    // An image whose weights, biases, outputs, and exits were edited is still
    // valid, and the text form keeps every edit.
    for (const auto& item : image_corpus(environment)) {
        if (item.label != "programs/computation.nra") {
            continue;
        }
        auto image = nvr::load(item.bytes);
        std::size_t edited = 0;
        for (auto& graph : image.graphs) {
            for (auto& node : graph.nodes) {
                if (!node.edges.empty() && edited < 50) {
                    node.edges.front().weight += 3;
                    node.bias -= 1;
                    ++edited;
                }
            }
        }
        check(edited == 50, "the program has enough neurons to edit");
        const auto bytes = nvr::encode(image);
        const auto loaded = nvr::load(bytes);
        check(decompiler::assemble(decompiler::disassemble(loaded)) == loaded, "edited weights survive");
        check(nvr::encode(decompiler::assemble(decompiler::disassemble(loaded))) == bytes, "edited bytes survive");
        return;
    }
    fail("the corpus has no computation program");
}

NEURA_TEST(lossless, assembly_errors_name_their_line) {
    expect_assembly_error("type 0 void\n", "must start with an 'nvr' header", 1);
    expect_assembly_error("nvr 1." + std::to_string(nvr::minor_version + 1) + " profile 1\n",
                          "NVR 1." + std::to_string(nvr::minor_version + 1) + " is not supported", 1);
    expect_assembly_error("nvr 1.0 profile 2\n", "only graph profile 1", 1);
    expect_assembly_error("nvr 1.0 profile 1\nentry 0\ntype 1 void\n", "type 1 appears where type 0 belongs", 3);
    expect_assembly_error("nvr 1.0 profile 1\nentry 0\ntype 0 complex\n", "unknown type kind 'complex'", 3);
    expect_assembly_error("nvr 1.0 profile 1\nentry 0\nnode 0 relu 0 [ ]\n", "a node before any graph", 3);
    expect_assembly_error("nvr 1.0 profile 1\nentry 0\ngraph 0 inputs 1 outputs [ 0 ]\n  node 0 relu 0 [ 0x1 ]\n",
                          "expected an edge of the form source*weight, found '0x1'", 4);
    expect_assembly_error("nvr 1.0 profile 1\nentry 0\nconstant 0 type 0 bytes abc\n", "odd number of digits", 3);
    expect_assembly_error("nvr 1.0 profile 1\nentry 0\nimport 0 name version 1\n", "expected a quoted import name", 3);
    expect_assembly_error("nvr 1.0 profile 1\nentry 0\nfunction 0 parameters 0 result 0 frame [ ]\n  block 0 graph 0 "
                          "selector 0 inputs [ ]\n    exit jump resume 1 assign [ ]\n",
                          "unknown exit kind 'jump'", 5);
    expect_assembly_error("nvr 1.0 profile 1\nentry 0\nwhatever\n", "unknown record 'whatever'", 3);
    expect_assembly_error("nvr 1.0 profile 1\n", "no entry", 1);
    expect_assembly_error("nvr 1.0 profile 1\nentry 0\nglobal 0 type 0 initializer - extra\n", "unexpected 'extra'", 3);
    // Syntax is the assembler's job; the image contract is the loader's.
    const auto text = decompiler::disassemble(hello_model());
    auto broken = text;
    const auto at = broken.find("exit trap reason 3");
    broken.replace(at, std::string("exit trap reason 3").size(), "exit trap reason 9");
    const auto image = decompiler::assemble(broken);
    try {
        nvr::load(nvr::encode(image));
        fail("trap reason 9 should not load");
    } catch (const nvr::LoadError& error) {
        check(std::string(error.what()).find("trap reason 9 is not defined") != std::string::npos, error.what());
    }
}

} // namespace neura::testing

// ---------------------------------------------------------------------------
// Lifting: every claim the decompiler makes is re-checked, coverage is
// measured, edited graphs are not lifted on the strength of stale structure,
// and provenance never changes the lifted content.

namespace neura::testing {
namespace {

struct Totals {
    std::size_t graph_blocks = 0;
    std::size_t lifted = 0;
    std::size_t exhaustive = 0;
    std::size_t circuits = 0;
};

// Runs `visit` on every compiled image of the corpus, up to four at a time
// (CMakeLists.txt, PROCESSORS): no image depends on another. The first
// failure in the corpus's order is the one reported.
void each_compiled_image(const std::vector<CorpusImage>& corpus,
                         const std::function<void(std::size_t, const CorpusImage&)>& visit) {
    std::vector<std::exception_ptr> failures(corpus.size());
    std::atomic<std::size_t> next = 0;
    const auto work = [&] {
        for (std::size_t i = next++; i < corpus.size(); i = next++) {
            if (!corpus[i].compiled) continue;
            try {
                visit(i, corpus[i]);
            } catch (...) {
                failures[i] = std::current_exception();
            }
        }
    };
    {
        std::vector<std::jthread> threads;
        for (unsigned t = 1; t < std::min(4U, std::thread::hardware_concurrency()); ++t) threads.emplace_back(work);
        work();
    }
    for (const auto& failure : failures) {
        if (failure) std::rethrow_exception(failure);
    }
}

Totals check_claims(const nvr::Image& image, const decompiler::Decompilation& decompilation,
                    const std::string& label) {
    Totals totals;
    for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
        for (std::uint32_t b = 0; b < image.functions[f].blocks.size(); ++b) {
            const auto& lifted = decompilation.blocks[f][b];
            const auto& block = image.functions[f].blocks[b];
            if (lifted.evidence == decompiler::Evidence::None) {
                continue;
            }
            ++totals.graph_blocks;
            if (lifted.evidence == decompiler::Evidence::Circuit) {
                ++totals.circuits;
                continue;
            }
            if (lifted.evidence == decompiler::Evidence::Exhaustive) {
                ++totals.exhaustive;
                continue;
            }
            ++totals.lifted;
            if (!lifted.dispatch.empty()) {
                continue;
            }
            nvr::Graph graph;
            const auto regenerated = decompiler::regenerate(image, f, b, lifted, graph);
            check(regenerated && *regenerated == block && graph == image.graphs[block.graph],
                  label + ": function " + std::to_string(f) + " block " + std::to_string(b) +
                      " does not regenerate from its lifted operations");
        }
    }
    return totals;
}

nvr::Image without_provenance(nvr::Image image) {
    image.source_map.reset();
    image.other_sections.clear();
    return image;
}

} // namespace

NEURA_TEST(lift, claims_hold_and_coverage_is_reported) {
    Totals all;
    const auto& corpus = image_corpus(environment);
    std::vector<Totals> found(corpus.size());
    each_compiled_image(corpus, [&](std::size_t i, const CorpusImage& item) {
        const auto image = nvr::load(item.bytes);
        const auto decompilation = decompiler::decompile(image);
        found[i] = check_claims(image, decompilation, item.label);
    });
    for (const auto& totals : found) {
        all.graph_blocks += totals.graph_blocks;
        all.lifted += totals.lifted;
        all.exhaustive += totals.exhaustive;
        all.circuits += totals.circuits;
    }
    std::printf("  lifted %zu structurally and %zu exhaustively of %zu blocks with graphs; %zu circuits\n",
                all.lifted, all.exhaustive, all.graph_blocks, all.circuits);
    check(all.lifted * 10 >= all.graph_blocks * 9, "at least 90% of the corpus's graph blocks lift structurally");
}

namespace {

bool same_expression(const decompiler::ExpressionPtr& a, const decompiler::ExpressionPtr& b) {
    if (!a || !b) return !a && !b;
    return a->kind == b->kind && a->type == b->type && a->op == b->op && a->input == b->input && a->bits == b->bits &&
           std::ranges::equal(a->operands, b->operands, same_expression);
}

bool same_lift(const decompiler::LiftedBlock& a, const decompiler::LiftedBlock& b) {
    const auto same = [](const auto& x, const auto& y) {
        return x.first == y.first && same_expression(x.second, y.second);
    };
    return a.evidence == b.evidence && a.lanes_checked == b.lanes_checked &&
           std::ranges::equal(a.values, b.values, same) && std::ranges::equal(a.order, b.order, same) &&
           a.exit_when_true == b.exit_when_true && same_expression(a.condition, b.condition) &&
           std::ranges::equal(a.checks, b.checks, same) && a.dispatch == b.dispatch && a.shared == b.shared &&
           std::ranges::equal(a.schedule, b.schedule, same_expression);
}

} // namespace

NEURA_TEST(lift, a_block_lifted_with_its_image_is_the_block_lifted_alone) {
    // A BlockLifter lifts blocks that are alike once. Each must be what
    // lift_block gives, also where another block of the same graph has a trap
    // exit with another reason or a field that a lifted trap does not have.
    for (const bool optimize : {true, false}) {
        auto image = build_program({program_path(environment, "computation")}, {}, optimize);
        const auto functions = image.functions.size();
        std::size_t edited = 0;
        for (std::size_t f = 0; f < functions; ++f) {
            for (const bool reason : {true, false}) {
                auto copy = image.functions[f];
                for (auto& block : copy.blocks) {
                    for (auto& exit : block.exits) {
                        if (exit.kind != nvr::ExitKind::Trap || block.exits.size() == 1) continue;
                        if (reason)
                            exit.reason = exit.reason == 1 ? 2 : 1;
                        else
                            exit.poll = true;
                        ++edited;
                    }
                }
                image.functions.push_back(std::move(copy));
            }
        }
        check(edited > 0, "the fixture has checks");
        decompiler::BlockLifter lifter(image);
        std::size_t lifted = 0;
        for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
            for (std::uint32_t b = 0; b < image.functions[f].blocks.size(); ++b) {
                const auto& together = lifter.lift(f, b);
                check(same_lift(together, decompiler::lift_block(image, f, b)),
                      "function " + std::to_string(f) + " block " + std::to_string(b) + " differs when lifted alone");
                lifted += together.evidence == decompiler::Evidence::Structural ? 1 : 0;
            }
        }
        check(lifted > 0, "the fixture has lifted blocks");
    }
}

NEURA_TEST(lift, lifted_operations_match_the_source) {
    // Lifted text for known programs names the operations the source wrote.
    const auto image = build_program({backend_dir(environment) / "fixtures" / "shared-multiplier.nra"});
    const auto text = decompiler::decompile(image).text;
    check(text.find(" * ") != std::string::npos, "the shared multiplication is lifted:\n" + text);
    // Built as written: the optimizer inlines `both(true, true)` and folds it,
    // which leaves no conjunction in the image to lift.
    const auto both = build_program({backend_dir(environment) / "fixtures" / "both.nra"}, {}, false);
    const auto both_text = decompiler::decompile(both).text;
    check(both_text.find("&&") != std::string::npos, "the conjunction is lifted:\n" + both_text);
    const auto loops = build_program({program_path(environment, "loops")});
    const auto loops_text = decompiler::decompile(loops).text;
    check(loops_text.find("[reconstructed: loop header") != std::string::npos, "loop headers are reconstructed");
    check(loops_text.find("version(") != std::string::npos, "for-each version reads are decoded");
}

NEURA_TEST(lift, nil_tests_of_references_lift) {
    // A reference compared with nil, as a Boolean value and as a branch, lifts
    // structurally: the graph regenerated from the comparison is the block's.
    const auto image = build_program({backend_dir(environment) / "fixtures" / "nil-tests.nra"}, {}, false);
    const auto decompilation = decompiler::decompile(image);
    const auto totals = check_claims(image, decompilation, "nil-tests");
    check(totals.lifted > 0, "the fixture has structural blocks");
    const auto& text = decompilation.text;
    check(text.find("return (s1 != nil)") != std::string::npos, "the Boolean nil test is lifted:\n" + text);
    check(text.find("if (s1 == nil) then goto") != std::string::npos ||
              text.find("if (s1 != nil) then goto") != std::string::npos,
          "the branch on a nil test is lifted:\n" + text);
    // Two references compared as words are compared by identity, `===` and
    // `!==` in the language; a nil test stays `==` and `!=`.
    check(text.find("return (s0 === s1)") != std::string::npos, "the identity comparison is lifted as ===:\n" + text);
    check(text.find("return (s0 !== s1)") != std::string::npos, "the identity comparison is lifted as !==:\n" + text);
}

NEURA_TEST(lift, selects_on_nil_tests_lift) {
    // The tag of a one-word optional that a match reads is a select of two
    // constants on a nil test, computed in the block's graph. It lifts
    // structurally, sharing the nil test with the block's exit. With it, no
    // block of the fixture stays a circuit: not the match, the Boolean and
    // branching nil tests, or the unwrap's nil test before its trap.
    for (const bool optimize : {false, true}) {
        const auto image =
            build_program({backend_dir(environment) / "fixtures" / "nil-tests.nra"}, {}, optimize);
        const auto decompilation = decompiler::decompile(image);
        const auto totals = check_claims(image, decompilation, "nil-tests");
        const auto& text = decompilation.text;
        check(text.find("((s0 != nil) ? 1 : 0)") != std::string::npos, "the tag select is lifted:\n" + text);
        check(text.find("trap 7 (nil class reference)") != std::string::npos, "the unwrap traps:\n" + text);
        check_equal(totals.circuits, std::size_t{0}, "circuits among the fixture's blocks");
    }
}

namespace {

// The blocks of a built length-tests fixture that branch on a converted
// list length: two normal exits and a trap, reading one uint64 word.
std::vector<std::pair<std::uint32_t, std::uint32_t>> length_branches(const nvr::Image& image) {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> found;
    for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
        for (std::uint32_t b = 0; b < image.functions[f].blocks.size(); ++b) {
            const auto& block = image.functions[f].blocks[b];
            if (block.exits.size() == 3 && block.exits[2].kind == nvr::ExitKind::Trap &&
                block.exits[0].kind != nvr::ExitKind::Trap && block.exits[1].kind != nvr::ExitKind::Trap &&
                block.inputs.size() == 1 && image.graphs.at(block.graph).input_lanes == 64) {
                found.emplace_back(f, b);
            }
        }
    }
    return found;
}

} // namespace

namespace {

// Decompiles the length-tests fixture, checks that every length branch lifts
// structurally with its conversion check, and returns the text.
std::string lifted_length_tests(const Environment& environment, bool optimize) {
    const auto path = backend_dir(environment) / "fixtures" / "length-tests.nra";
    const auto image = build_program({path}, {}, optimize);
    const auto decompilation = decompiler::decompile(image);
    check_claims(image, decompilation, "length-tests");
    const auto branches = length_branches(image);
    check(branches.size() >= 8, "a branch for each of the eight comparisons");
    for (const auto& [f, b] : branches) {
        check(decompilation.blocks[f][b].evidence == decompiler::Evidence::Structural,
              "function " + std::to_string(f) + " block " + std::to_string(b) + " lifts:\n" + decompilation.text);
        check(!decompilation.blocks[f][b].checks.empty(), "the conversion's check is lifted");
    }
    return decompilation.text;
}

void expect_shown(const std::string& text, std::initializer_list<const char*> fragments) {
    for (const auto* shown : fragments) {
        check(text.find(shown) != std::string::npos, std::string("the lifted text shows ") + shown + ":\n" + text);
    }
}

} // namespace

NEURA_TEST(lift, length_comparison_lifts) {
    // `values.length == 2` converts the uint64 length to int32 with a range
    // check, which takes the trap exit, and compares: one block with two ways
    // on and a trap. It lifts structurally, optimized or not, and the lifted
    // text names the comparison and the check.
    for (const bool optimize : {false, true}) {
        expect_shown(lifted_length_tests(environment, optimize),
                     {"as int32) == 2) -> trap 1 (arithmetic failure)", "as int32) == 2) then goto"});
    }
}

NEURA_TEST(lift, length_comparisons_with_other_constants_lift) {
    // The rule is about the graph's shape, not the constant or the operator:
    // zero, one, a constant above 2^16, `!=`, and the ordered comparisons.
    // The recognizer finds `<= 4` for `< 5` and `0 <` for `> 0`.
    for (const bool optimize : {false, true}) {
        expect_shown(lifted_length_tests(environment, optimize),
                     {"as int32) == 0) then goto", "as int32) == 1) then goto", "as int32) == 1000003) then goto",
                      "as int32) != 3) then goto", "as int32) <= 4) then goto", "(0 < (s",
                      "as int32) <= 70000) then goto"});
    }
}

NEURA_TEST(lift, edited_length_branches_stay_circuits) {
    // Near misses of the length branch must not lift: one weight of the
    // range test changed, and the trap exit taking another reason.
    const auto path = backend_dir(environment) / "fixtures" / "length-tests.nra";
    const auto image = build_program({path}, {}, false);
    const auto before = decompiler::decompile(image);
    const auto branches = length_branches(image);
    check(!branches.empty(), "the fixture has length branches");
    const auto [f, b] = branches.front();
    check(before.blocks[f][b].evidence == decompiler::Evidence::Structural, "the unedited branch lifts");

    auto weight = image;
    {
        auto& block = weight.functions[f].blocks[b];
        auto graph = weight.graphs[block.graph];
        // The first neuron tests that no lane above the int32 range is set.
        graph.nodes[0].bias += 1;
        block.graph = static_cast<std::uint32_t>(weight.graphs.size());
        weight.graphs.push_back(graph);
    }
    weight = nvr::load(nvr::encode(weight));
    check(decompiler::decompile(weight).blocks[f][b].evidence == decompiler::Evidence::Circuit,
          "a changed weight is a circuit");

    auto retargeted = image;
    retargeted.functions[f].blocks[b].exits[2].reason = 2;
    retargeted = nvr::load(nvr::encode(retargeted));
    check(decompiler::decompile(retargeted).blocks[f][b].evidence == decompiler::Evidence::Circuit,
          "a trap exit with another reason is a circuit");
}

NEURA_TEST(lift, edited_weights_are_not_lifted_from_stale_structure) {
    // Changing one weight in a lifted comparison's graph changes the graph's
    // function. The decompiler must not show the original comparison for it.
    auto image = build_program({program_path(environment, "computation")});
    const auto before = decompiler::decompile(image);
    std::optional<std::pair<std::uint32_t, std::uint32_t>> target;
    for (std::uint32_t f = 0; f < image.functions.size() && !target; ++f) {
        for (std::uint32_t b = 0; b < image.functions[f].blocks.size() && !target; ++b) {
            const auto& lifted = before.blocks[f][b];
            if (lifted.evidence == decompiler::Evidence::Structural && lifted.condition &&
                image.graphs[image.functions[f].blocks[b].graph].nodes.size() == 1) {
                target = std::make_pair(f, b);
            }
        }
    }
    check(target.has_value(), "computation has a lifted single-neuron comparison");
    // Give the block a graph of its own and change the comparison's bias.
    auto& block = image.functions[target->first].blocks[target->second];
    auto graph = image.graphs[block.graph];
    graph.nodes[0].bias += 1;
    block.graph = static_cast<std::uint32_t>(image.graphs.size());
    image.graphs.push_back(graph);
    image = nvr::load(nvr::encode(image));
    const auto after = decompiler::decompile(image);
    const auto& edited = after.blocks[target->first][target->second];
    check(edited.evidence != decompiler::Evidence::Structural ||
              !(edited.condition && before.blocks[target->first][target->second].condition &&
                decompiler::render(image, *edited.condition, {}) ==
                    decompiler::render(image, *before.blocks[target->first][target->second].condition, {})),
          "the edited block is not lifted as the original comparison");
    if (edited.evidence == decompiler::Evidence::Structural) {
        nvr::Graph regenerated;
        const auto rebuilt = decompiler::regenerate(image, target->first, target->second, edited, regenerated);
        check(rebuilt && regenerated == graph, "an edited block lifted structurally regenerates its edited graph");
    }
    // Every other block keeps its evidence.
    std::size_t same = 0;
    for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
        for (std::uint32_t b = 0; b < image.functions[f].blocks.size(); ++b) {
            if (std::make_pair(f, b) != *target &&
                after.blocks[f][b].evidence == before.blocks[f][b].evidence) {
                ++same;
            }
        }
    }
    std::size_t blocks = 0;
    for (const auto& function : image.functions) {
        blocks += function.blocks.size();
    }
    check_equal(same, blocks - 1, "blocks other than the edited one keep their evidence");
}

NEURA_TEST(lift, provenance_is_optional) {
    // With the source map and NAME section removed, the lifted content is
    // unchanged: only provenance comments disappear.
    for (const auto* name : {"objects", "loops", "generics", "floats"}) {
        const auto image = build_program({program_path(environment, name)});
        decompiler::DecompileOptions plain;
        plain.provenance = false;
        const auto without = decompiler::decompile(image, plain).text;
        const auto stripped = decompiler::decompile(without_provenance(image)).text;
        check_equal(stripped, without, std::string(name) + ": decompiling without provenance");
        check(without.find("provenance:") == std::string::npos, std::string(name) + ": no provenance comments");
        check(decompiler::decompile(image).text.find("provenance:") != std::string::npos,
              std::string(name) + ": provenance comments when metadata is present");
    }
}

namespace {

// The text of each function in a decompilation, by function index.
std::vector<std::string> function_texts(const std::string& text, std::size_t count) {
    std::vector<std::string> functions(count);
    std::size_t start = text.find("\nfunction f");
    while (start != std::string::npos) {
        const auto next = text.find("\nfunction f", start + 1);
        const auto index = std::stoul(text.substr(start + 11));
        if (index < count) {
            functions[index] = text.substr(start + 1, next == std::string::npos ? std::string::npos : next - start - 1);
        }
        start = next;
    }
    return functions;
}

// The functions an exit can start: a call's target, and the function a
// spawn or a parallel item runs (docs/runtime/NVR.md). Every function of an
// image is entered through one of these; dispatch selects among call exits.
std::optional<std::uint32_t> started_function(const nvr::Exit& exit) {
    if (exit.kind == nvr::ExitKind::Call ||
        (exit.kind == nvr::ExitKind::Scheduler &&
         (exit.scheduler == nvr::SchedulerOp::Spawn || exit.scheduler == nvr::SchedulerOp::ParallelStart))) {
        return exit.target;
    }
    return std::nullopt;
}

// Whether the image's call graph has a cycle: a function that can call
// itself, directly or through others.
bool calls_recursively(const nvr::Image& image) {
    enum class Mark { None, Open, Done };
    std::vector<Mark> marks(image.functions.size(), Mark::None);
    std::function<bool(std::uint32_t)> visit = [&](std::uint32_t f) {
        marks[f] = Mark::Open;
        for (const auto& block : image.functions[f].blocks) {
            for (const auto& exit : block.exits) {
                const auto target = started_function(exit);
                if (!target) {
                    continue;
                }
                if (marks[*target] == Mark::Open || (marks[*target] == Mark::None && visit(*target))) {
                    return true;
                }
            }
        }
        marks[f] = Mark::Done;
        return false;
    };
    for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
        if (marks[f] == Mark::None && visit(f)) {
            return true;
        }
    }
    return false;
}

// Whether a function takes a reference to a layout that holds a reference to
// itself: in enum-spine.nra, the box of a recursive enum's payload.
bool takes_a_recursive_layout(const nvr::Image& image, const nvr::Function& function) {
    for (std::uint32_t p = 0; p < function.parameter_count; ++p) {
        const auto& type = image.types[function.frame_types[p]];
        if (type.kind != nvr::TypeKind::Object) {
            continue;
        }
        for (const auto field : image.layouts[type.reference].fields) {
            const auto& held = image.types[field];
            if (held.kind == nvr::TypeKind::Object && held.reference == type.reference) {
                return true;
            }
        }
    }
    return false;
}

} // namespace

NEURA_TEST(lift, a_recursive_enums_members_are_recovered_as_loops_from_the_circuit) {
    // Evidence from the executable tables alone: names and source map are
    // removed before decompiling. The program calls only generated members on
    // its enums, so the functions that take a box are those members.
    const auto image = without_provenance(build_program({backend_dir(environment) / "fixtures" / "enum-spine.nra"}));
    check(!calls_recursively(image), "no function of enum-spine calls itself, directly or through another");
    const auto text = decompiler::decompile(image).text;
    check(text.find("provenance:") == std::string::npos, "no provenance comments without metadata");
    const auto functions = function_texts(text, image.functions.size());
    std::size_t walkers = 0;
    for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
        if (!takes_a_recursive_layout(image, image.functions[f])) {
            continue;
        }
        ++walkers;
        check(functions[f].find("[reconstructed: loop header") != std::string::npos,
              "function " + std::to_string(f) + " walks the box with a loop:\n" + functions[f]);
    }
    // `equals`, `hash_code` and `to_string` of Ints and of Chain.
    check_equal(walkers, std::size_t{6}, "functions that take a recursive enum's box");
    // The control: a payload of the enum's own type that is not the last one
    // is not a spine, and the member walks it with a call. With no recursive
    // user function in that program, the same checks find the cycle and a
    // box-taking function that calls itself.
    const auto control =
        without_provenance(build_program({backend_dir(environment) / "traps" / "value-member-location.nra"}));
    check(calls_recursively(control), "value-member-location's to_string recurses through the first payload");
    bool self_call = false;
    for (std::uint32_t f = 0; f < control.functions.size(); ++f) {
        if (!takes_a_recursive_layout(control, control.functions[f])) {
            continue;
        }
        for (const auto& block : control.functions[f].blocks) {
            for (const auto& exit : block.exits) {
                self_call = self_call || started_function(exit) == f;
            }
        }
    }
    check(self_call, "a function that takes the tree's box calls itself");
}

NEURA_TEST(lift, a_recursive_enums_members_carry_their_names_from_metadata) {
    // Evidence from optional metadata: the NAME section labels the same loops
    // as the generated members. The labels are provenance, not behavior.
    const auto image = build_program({backend_dir(environment) / "fixtures" / "enum-spine.nra"});
    const auto functions = function_texts(decompiler::decompile(image).text, image.functions.size());
    for (const auto* member : {"aggregate equals", "aggregate hash_code", "aggregate to_string"}) {
        std::size_t named = 0;
        for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
            const auto header = functions[f].substr(0, functions[f].find('\n'));
            if (header.find(std::string("// provenance: ") + member) == std::string::npos) {
                continue;
            }
            ++named;
            check(takes_a_recursive_layout(image, image.functions[f]), header + " takes a recursive enum's box");
            check(functions[f].find("[reconstructed: loop header") != std::string::npos,
                  header + " is a loop:\n" + functions[f]);
        }
        check_equal(named, std::size_t{2}, std::string(member) + ": one for Ints and one for Chain");
    }
}

// ---------------------------------------------------------------------------
// Behavior: the image regenerated from the lifted operations runs like the
// original under the same inputs, limits, and host responses.

NEURA_TEST(behavior, resynthesized_images_replay_the_original_trace) {
    std::atomic<std::size_t> compared = 0;
    each_compiled_image(image_corpus(environment), [&](std::size_t, const CorpusImage& item) {
        const auto image = nvr::load(item.bytes);
        const auto decompilation = decompiler::decompile(image);
        const auto rebuilt = nvr::load(nvr::encode(decompiler::resynthesize(image, decompilation)));
        nvm::StringSink sink;
        nvm::ConsoleWriteLine console(sink);
        nvm::HostRegistry registry;
        registry.add(console);
        const auto bindings = nvm::bind(image, registry);
        nvm::RunLimits limits;
        limits.max_steps = 2'000'000;
        for (const auto& arguments : {std::vector<std::string>{}, std::vector<std::string>{"héllo", "two"}}) {
            const auto trace = nvm::record(image, bindings, arguments, limits);
            const auto replayed = nvm::replay(rebuilt, trace, arguments, limits);
            check(replayed.matches, item.label + ": " + replayed.difference);
            ++compared;
        }
    });
    check(compared > 150, "every compiled corpus image was compared");
}

NEURA_TEST(behavior, resynthesized_functions_agree_exhaustively) {
    // Scalar functions of the arithmetic and structures fixtures, called on
    // every 8-bit input in the original and the regenerated image.
    for (const auto* fixture : {"arithmetic", "structures"}) {
        auto program = lower_files({backend_dir(environment) / "fixtures" / (std::string(fixture) + ".nra")});
        backend::ConversionOptions options;
        const auto module = find_symbol(program, fixture == std::string("arithmetic") ? "Arithmetic" : "Structures");
        for (SymbolId id = 0; id < program.symbols.size(); ++id) {
            const auto& symbol = program.symbols[id];
            if (symbol.owner == module && symbol.kind == SymbolKind::Function && symbol.exported &&
                symbol.parameters.size() <= 2) {
                options.extra_functions.push_back(id);
            }
        }
        const auto conversion = backend::convert(program, options);
        const auto image = nvr::load(nvr::encode(conversion.image));
        const auto rebuilt = nvr::load(nvr::encode(decompiler::resynthesize(image, decompiler::decompile(image))));
        for (std::uint32_t f = 0; f < conversion.functions.size(); ++f) {
            const auto& origin = conversion.functions[f];
            if (std::find(options.extra_functions.begin(), options.extra_functions.end(), origin.symbol) ==
                options.extra_functions.end()) {
                continue;
            }
            const auto& function = image.functions[f];
            bool small = true;
            for (std::uint32_t p = 0; p < function.parameter_count; ++p) {
                const auto& t = image.types[function.frame_types[p]];
                small = small && (t.kind == nvr::TypeKind::Bool || t.width <= 8);
            }
            if (!small) {
                continue;
            }
            const auto count = function.parameter_count;
            const std::uint64_t limit = count == 0 ? 1 : (count == 1 ? 256 : 65536);
            std::vector<std::uint64_t> raw(count);
            for (std::uint64_t bits = 0; bits < limit; ++bits) {
                for (std::uint32_t p = 0; p < count; ++p) {
                    const auto& t = image.types[function.frame_types[p]];
                    const auto value = (bits >> (8 * p)) & 0xff;
                    raw[p] = t.kind == nvr::TypeKind::Bool ? value & 1 : value;
                }
                nvm::Execution original(image, f, raw);
                nvm::Execution regenerated(rebuilt, f, raw);
                const auto a = original.advance();
                const auto b = regenerated.advance();
                if (a.kind != b.kind || a.result != b.result ||
                    (a.kind == nvm::Event::Kind::Trapped && (a.trap.kind != b.trap.kind || a.trap.reason != b.trap.reason))) {
                    fail(std::string(fixture) + " function " + std::to_string(f) + " differs on input " + std::to_string(bits));
                }
            }
        }
    }
}

} // namespace neura::testing
