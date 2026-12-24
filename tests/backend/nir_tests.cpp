// The versioned .nir file: exact round trips and rejection of corrupt files.

#include "fixtures.hpp"

#include "ir-optimization/concurrency_support.hpp"
#include "lexer/lexer.hpp"
#include "neura-ir/attributes.hpp"
#include "neura-ir/conformance.hpp"
#include "neura-ir/host_binding.hpp"
#include "neura-ir/linker.hpp"
#include "neura-ir/nir_format.hpp"
#include "neura-ir/reference_storage.hpp"
#include "neura-ir/specialize.hpp"
#include "neura-ir/verifier.hpp"
#include "neura-ir/visibility.hpp"
#include "nvr/format.hpp"
#include "nvr/names.hpp"
#include "nvm/tier1.hpp"
#include "parser/syntax.hpp"
#include "platform/text.hpp"

#include "backend/converter.hpp"
#include "cli/source_loader.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <optional>
#include <tuple>

namespace neura::testing {
namespace {

std::string mismatch;

bool same(const IrType& a, const IrType& b, const std::string& where) {
    if (!(a == b)) {
        mismatch = where + ": type differs";
        return false;
    }
    return true;
}

bool same(const Span& a, const Span& b, const std::string& where) {
    if (a.file != b.file || a.line != b.line || a.column != b.column || a.offset != b.offset ||
        a.length != b.length) {
        mismatch = where + ": span differs";
        return false;
    }
    return true;
}

bool same(const std::vector<IrNode>& a, const std::vector<IrNode>& b, const std::string& where);

bool same(const IrNode& a, const IrNode& b, const std::string& where) {
    if (a.op != b.op || a.symbol != b.symbol || a.text != b.text || a.type_arguments != b.type_arguments ||
        a.poll != b.poll) {
        mismatch = where + ": node differs";
        return false;
    }
    return same(a.type, b.type, where) && same(a.span, b.span, where) &&
           same(a.operands, b.operands, where + "/operands") && same(a.body, b.body, where + "/body") &&
           same(a.alternative, b.alternative, where + "/alternative");
}

bool same(const std::vector<IrNode>& a, const std::vector<IrNode>& b, const std::string& where) {
    if (a.size() != b.size()) {
        mismatch = where + ": region sizes differ";
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (!same(a[i], b[i], where + "[" + std::to_string(i) + "]")) {
            return false;
        }
    }
    return true;
}

// Every field of every symbol and node, including spans.
bool same_program(const IrProgram& a, const IrProgram& b) {
    if (a.symbols.size() != b.symbols.size() || a.bodies.size() != b.bodies.size() ||
        a.static_constants.size() != b.static_constants.size()) {
        mismatch = "table sizes differ";
        return false;
    }
    for (std::size_t i = 0; i < a.symbols.size(); ++i) {
        const auto& x = a.symbols[i];
        const auto& y = b.symbols[i];
        const auto where = "symbol " + std::to_string(i);
        if (x.kind != y.kind || x.name != y.name || x.owner != y.owner || x.base != y.base ||
            x.overrides != y.overrides || x.parameters != y.parameters || x.generics != y.generics ||
            x.bound != y.bound || x.payload_types != y.payload_types ||
            x.exported != y.exported || x.constant != y.constant ||
            x.external != y.external || x.has_body != y.has_body ||
            x.library_path != y.library_path || x.interfaces != y.interfaces ||
            x.additional_bounds != y.additional_bounds || x.overload_group != y.overload_group ||
            x.variadic != y.variadic || x.singleton_instance != y.singleton_instance ||
            x.attributes != y.attributes ||
            x.host_binding.has_value() != y.host_binding.has_value() ||
            (x.host_binding && (x.host_binding->name != y.host_binding->name ||
                                x.host_binding->version != y.host_binding->version ||
                                x.host_binding->started != y.host_binding->started ||
                                !(x.host_binding->success == y.host_binding->success)))) {
            mismatch = where + " differs";
            return false;
        }
        if (!same(x.type, y.type, where) || !same(x.span, y.span, where)) {
            return false;
        }
    }
    for (std::size_t i = 0; i < a.static_constants.size(); ++i) {
        if (a.static_constants[i].field != b.static_constants[i].field ||
            !same(a.static_constants[i].value, b.static_constants[i].value, "static constant")) return false;
    }
    for (std::size_t i = 0; i < a.bodies.size(); ++i) {
        if (a.bodies[i].owner != b.bodies[i].owner ||
            !same(a.bodies[i].instructions, b.bodies[i].instructions, "body " + std::to_string(i))) {
            if (mismatch.empty()) {
                mismatch = "body " + std::to_string(i) + " owner differs";
            }
            return false;
        }
    }
    return true;
}

struct Source {
    std::string label;
    std::vector<fs::path> files;
    std::vector<fs::path> roots;
};

std::vector<Source> sources(const Environment& environment) {
    std::vector<Source> result;
    const auto examples = example_files(environment);
    result.push_back({"all examples", examples,
                      {environment.examples() / "guide", environment.examples() / "modules" / "multi-file"}});
    for (const auto& fixture : fixture_files(environment)) {
        result.push_back({fixture.filename().string(), {fixture}, {}});
    }
    for (const auto& entry : fs::directory_iterator(backend_dir(environment) / "programs")) {
        if (entry.path().extension() == ".nra") {
            result.push_back({entry.path().filename().string(), {entry.path()}, {}});
        }
    }
    // Programs that spawn tasks carry polls, which the round trip must keep.
    for (const auto& fixture : concurrency_fixtures(environment)) {
        result.push_back({"concurrency " + fixture.name, {fixture.path}, {}});
    }
    return result;
}

// Points every span and file symbol of `program` that names `from` at `to`.
void rename_file(IrProgram& program, const std::string& from, const std::string& to) {
    const auto rename = [&](Span& span) {
        if (span.file == from) span.file = to;
    };
    const std::function<void(IrNode&)> node = [&](IrNode& item) {
        rename(item.span);
        for (auto* region : {&item.operands, &item.body, &item.alternative}) {
            for (auto& child : *region) node(child);
        }
    };
    for (auto& symbol : program.symbols) {
        rename(symbol.span);
        if (symbol.kind == SymbolKind::File && symbol.name == from) symbol.name = to;
    }
    for (auto& body : program.bodies) {
        for (auto& instruction : body.instructions) node(instruction);
    }
    for (auto& constant : program.static_constants) node(constant.value);
}

void for_each_node(const IrProgram& program, const std::function<void(const IrNode&)>& visit) {
    const std::function<void(const IrNode&)> walk = [&](const IrNode& item) {
        visit(item);
        for (const auto* region : {&item.operands, &item.body, &item.alternative}) {
            for (const auto& child : *region) walk(child);
        }
    };
    for (const auto& body : program.bodies) {
        for (const auto& instruction : body.instructions) walk(instruction);
    }
}

std::vector<std::uint8_t> read_bytes(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    check(file.good(), "cannot read " + path.string());
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

void expect_nir_error(const std::vector<std::uint8_t>& bytes, std::string_view fragment,
                      std::source_location where = std::source_location::current()) {
    try {
        read_nir(bytes, "test.nir");
    } catch (const NirError& error) {
        check(std::string(error.what()).find(fragment) != std::string::npos,
              "expected '" + std::string(fragment) + "', got: " + error.what(), where);
        return;
    }
    fail("expected the .nir file to be rejected: " + std::string(fragment), where);
}

} // namespace

NEURA_TEST(nir, round_trip_preserves_every_field) {
    for (const auto& source : sources(environment)) {
        const auto program = lower_files(source.files, source.roots);
        const auto bytes = write_nir(program);
        const auto read = read_nir(bytes, source.label);
        mismatch.clear();
        check(same_program(program, read), source.label + ": " + mismatch);
        check(write_nir(read) == bytes, source.label + ": rewriting the read program changes its bytes");
        check(printed(read) == printed(program), source.label + ": listing differs after the round trip");
    }
}

NEURA_TEST(nir, encoding_is_deterministic) {
    for (const auto& source : sources(environment)) {
        check(write_nir(lower_files(source.files, source.roots)) == write_nir(lower_files(source.files, source.roots)),
              source.label + ": two lowerings encode differently");
    }
}

NEURA_TEST(nir, both_build_routes_emit_identical_images) {
    // `neura build x.nra` and `neura build x.nir` share one pipeline after
    // loading, so equal IR must give equal image bytes.
    for (const auto& source : sources(environment)) {
        auto program = lower_files(source.files, source.roots);
        auto from_nir = read_nir(write_nir(program), source.label);
        std::vector<std::uint8_t> direct;
        std::string direct_error;
        try {
            direct = nvr::encode(backend::build(std::move(program)).image);
        } catch (const Diagnostic& error) {
            direct_error = error.what();
        }
        std::vector<std::uint8_t> routed;
        std::string routed_error;
        try {
            routed = nvr::encode(backend::build(std::move(from_nir)).image);
        } catch (const Diagnostic& error) {
            routed_error = error.what();
        }
        check_equal(routed_error, direct_error, source.label + ": diagnostics of the two routes");
        check(routed == direct, source.label + ": the two routes emit different images");
    }
}

NEURA_TEST(nir, corrupt_files_are_rejected) {
    // Keep the exhaustive truncation check independent of the amount of
    // standard library source imported by Hello World.
    const auto bytes = write_nir(lower_files({backend_dir(environment) / "nir-versions" / "loops.nra"}));
    for (std::size_t size = 0; size < bytes.size(); ++size) {
        try {
            read_nir(std::vector<std::uint8_t>(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(size)), "x");
            fail("a " + std::to_string(size) + "-byte prefix was accepted");
        } catch (const NirError&) {
        }
    }
    auto changed = bytes;
    changed[0] = 'X';
    expect_nir_error(changed, "not a NeuraIR file");
    changed = bytes;
    changed[4] = 2;
    expect_nir_error(changed, "NeuraIR format 2." + std::to_string(bytes[6]) + " is not supported");
    changed = bytes;
    changed[6] = static_cast<std::uint8_t>(nir_minor_version + 1);
    expect_nir_error(changed, "NeuraIR format 1." + std::to_string(changed[6]) + " is not supported");
    changed = bytes;
    changed.push_back(0);
    expect_nir_error(changed, "1 unread bytes");

    IrProgram dangling;
    dangling.bodies.push_back({5, {}});
    expect_nir_error(write_nir(dangling), "symbol reference 5 is out of range");

    IrProgram bad_op;
    bad_op.symbols.push_back(IrSymbol{SymbolKind::Function, "f", {}, no_symbol, no_symbol, no_symbol, {}, {}, {}, {},
                                      false, false, false, true});
    IrNode node{};
    node.op = static_cast<IrOp>(200);
    bad_op.bodies.push_back({0, {node}});
    try {
        write_nir(bad_op);
        fail("the writer accepted a nonexistent operation");
    } catch (const NirError& error) {
        check(std::string(error.what()).find("invalid operation tag 200") != std::string::npos, error.what());
    }

    // The writer counts nesting as the reader does and refuses what the
    // reader would (E0811), so every file it writes reads back. Each shape
    // finds its deepest written program, which must read back, and the next
    // one, which the writer must refuse.
    const auto writes = [&](const IrProgram& program) {
        try {
            const auto bytes = write_nir(program);
            (void)read_nir(bytes, "test.nir");
            return true;
        } catch (const Diagnostic& error) {
            check(error.code() == "E0811", std::string("expected E0811, got: ") + error.what());
            return false;
        }
    };
    const auto blocks = [&](std::size_t n, const std::string& text) {
        IrProgram program = bad_op;
        IrNode nested{};
        nested.op = IrOp::Block;
        nested.text = "L";
        for (std::size_t i = 1; i < n; ++i) {
            IrNode outer{};
            outer.op = IrOp::Block;
            outer.text = text;
            outer.body.push_back(std::move(nested));
            nested = std::move(outer);
        }
        program.bodies[0].instructions = {std::move(nested)};
        return program;
    };
    const auto deep_type = [&](std::size_t n) {
        IrProgram program = bad_op;
        IrType type{};
        for (std::size_t i = 0; i < n; ++i) {
            IrType outer{};
            outer.kind = TypeKind::Tuple;
            outer.arguments.push_back(std::move(type));
            type = std::move(outer);
        }
        IrNode node{};
        node.op = IrOp::Block;
        node.type = std::move(type);
        program.bodies[0].instructions = {std::move(node)};
        return program;
    };
    const auto deep_attribute = [&](std::size_t n) {
        IrProgram program = bad_op;
        IrAttributeValue value{};
        value.kind = AttributeValueKind::List;
        for (std::size_t i = 0; i < n; ++i) {
            IrAttributeValue outer{};
            outer.kind = AttributeValueKind::List;
            outer.items.push_back(std::move(value));
            value = std::move(outer);
        }
        program.symbols[0].attributes.push_back({AttributeId::Tag, std::move(value)});
        return program;
    };
    // Nodes: n nested blocks put the innermost block's empty lists at level n.
    check(writes(blocks(1024, "B")), "1,024 nested blocks are written and read back");
    check(!writes(blocks(1025, "B")), "1,025 nested blocks are refused by the writer");
    // Types: a node's type starts at level 1, so 1,023 tuples hold the innermost at level 1,024.
    check(writes(deep_type(1023)), "a type 1,023 tuples deep is written and read back");
    check(!writes(deep_type(1024)), "a type 1,024 tuples deep is refused by the writer");
    // Attribute values: a symbol's attributes start at level 0. The writer refuses before the
    // reader's attribute rules apply, so only the refusal is checked here.
    try {
        (void)write_nir(deep_attribute(1025));
        fail("an attribute value nested past 1,024 levels was written");
    } catch (const Diagnostic& error) {
        check(error.code() == "E0811", std::string("expected E0811, got: ") + error.what());
    }

    // Nodes without spans, as generated code has, are reported at the span of
    // the body's owner, not at the last symbol written before the bodies.
    {
        auto program = blocks(1025, "B");
        program.symbols[0].span = {"owner.nra", 3, 5, 20, 1};
        auto later = program.symbols[0];
        later.name = "g";
        later.span = {"later.nra", 9, 1, 80, 1};
        program.symbols.push_back(later);
        try {
            (void)write_nir(program);
            fail("1,025 nested blocks without spans were written");
        } catch (const Diagnostic& error) {
            check(error.code() == "E0811", std::string("expected E0811, got: ") + error.what());
            check(error.span.file == "owner.nra" && error.span.line == 3,
                  "spanless nodes are reported at their owner, not at " + error.span.file);
        }
        // An owner without a span gives an empty span, not another symbol's.
        program.symbols[0].span = {};
        try {
            (void)write_nir(program);
            fail("1,025 nested blocks without spans were written");
        } catch (const Diagnostic& error) {
            check(error.span.file.empty(), "an owner without a span gives no location, not " + error.span.file);
        }
    }

    // The reader refuses a file nested deeper than the writer writes. It is
    // made by repeating one level of a written chain: a run of identical
    // block prefixes, and the run of zero counts after the innermost block.
    const auto chain = write_nir(blocks(3, "B"));
    const std::string block_text = std::string("\x01\0\0\0B", 5);
    const std::string leaf_text = std::string("\x01\0\0\0L", 5);
    const std::string file(chain.begin(), chain.end());
    const auto first = file.find(block_text);
    const auto second = file.find(block_text, first + 1);
    const auto leaf = file.find(leaf_text);
    check(first != std::string::npos && second != std::string::npos && leaf != std::string::npos,
          "the chain's blocks are found in the file");
    const std::string level = file.substr(first, second - first);
    std::string deeper = file.substr(0, second);
    for (int i = 0; i < 1100; ++i) deeper += level;
    deeper += file.substr(second, leaf + leaf_text.size() - second);
    deeper += std::string(8 * 1100, '\0');
    deeper += file.substr(leaf + leaf_text.size());
    expect_nir_error(std::vector<std::uint8_t>(deeper.begin(), deeper.end()), "nesting exceeds 1024 levels");
}

NEURA_TEST(nir, refuses_a_retired_object_cast) {
    // Bit 2 of a symbol's source linkage marked a 'let.as' cast, which
    // Convertible conformances replace in 0.3.1: no writer sets it, and the
    // reader refuses a file that does, with the reason to rebuild it. The
    // bit is set on a function's linkage byte, found as the one byte that
    // the function's variadic kind changes.
    const auto program = lower_files({backend_dir(environment) / "nir-versions" / "attributes.nra"});
    const auto bytes = write_nir(program);
    check(bytes[6] >= 6, "the fixture's format has source linkage");
    auto marked = program;
    const auto function = std::ranges::find_if(marked.symbols, [](const IrSymbol& item) {
        return item.kind == SymbolKind::Function && item.name == "get_x";
    });
    check(function != marked.symbols.end(), "the fixture declares get_x");
    function->variadic = VariadicKind::Typed;
    const auto changed = write_nir(marked);
    check_equal(changed.size(), bytes.size(), "the variadic kind changes no length");
    const auto [differs, ignored] = std::ranges::mismatch(bytes, changed);
    check(differs != bytes.end() && (*differs ^ changed[differs - bytes.begin()]) == 1,
          "one linkage byte differs, in the variadic bits");
    auto old = bytes;
    old[differs - bytes.begin()] |= 4;
    expect_nir_error(old, "a user-defined object cast ('let.as') is no longer supported; rebuild the library");
    (void)read_nir(bytes, "test.nir");
}

NEURA_TEST(nir, minor_version_follows_the_features_used) {
    // Programs without 1.1 operations or loop latches are written as 1.0,
    // so their files are unchanged; for loops and conversions need 1.1.
    // Hello World imports the standard library, whose matches need 1.2, so
    // the 1.0 check uses a library module of the multi-file example.
    const auto plain = write_nir(lower_files(
        {environment.examples() / "modules" / "multi-file" / "acme" / "greetings" / "punctuation.nra"}));
    check_equal(static_cast<int>(plain[6]), 0, "punctuation.nir is NeuraIR 1.0");
    // Programs that import the standard library use its 1.3 operations, so
    // these checks use import-free modules.
    const auto versions = backend_dir(environment) / "nir-versions";
    const auto loops = write_nir(lower_files({versions / "loops.nra"}));
    check_equal(static_cast<int>(loops[6]), 1, "loops.nir is NeuraIR 1.1");
    auto downgraded = loops;
    downgraded[6] = 0;
    try {
        read_nir(downgraded, "loops.nir");
        fail("a 1.0 header on a file with 1.1 features should be rejected");
    } catch (const NirError& error) {
        const std::string message = error.what();
        check(message.find("invalid operation tag") != std::string::npos ||
                  message.find("a loop latch requires NeuraIR format 1.1") != std::string::npos,
              message);
    }
    // The 1.2 writer check rests on operators.nra, for a 1.2 operation, and
    // on fallback.nra, for a payload enum and a match: a match with a `_`
    // arm still needs only 1.2. aggregates.nra no longer pins 1.2, since its
    // match has no `_` arm: its last arm tests the tag and traps for a value
    // no arm matches, statements in the match's scoped value, a 1.4 form.
    {
        auto current = write_nir(lower_files({versions / "operators.nra"}));
        check_equal(static_cast<int>(current[6]), 2, "operators uses NeuraIR 1.2");
        current[6] = 1;
        expect_nir_error(current, "bitwise operations require NeuraIR format 1.2");
    }
    {
        auto current = write_nir(lower_files({versions / "fallback.nra"}));
        check_equal(static_cast<int>(current[6]), 2, "fallback uses NeuraIR 1.2");
        current[6] = 1;
        expect_nir_error(current, "invalid");
    }
    {
        auto current = write_nir(lower_files({versions / "aggregates.nra"}));
        check_equal(static_cast<int>(current[6]), 4, "aggregates uses NeuraIR 1.4");
        current[6] = 3;
        expect_nir_error(current, "statements in a scoped value require NeuraIR format 1.4");
    }
    auto range = write_nir(lower_files({versions / "range.nra"}));
    check_equal(static_cast<int>(range[6]), 4, "range.nir is NeuraIR 1.4");
    range[6] = 3;
    expect_nir_error(range, "invalid operation tag 59");
    // A class type is never absent from NeuraIR 1.21 on, so a file that names
    // one needs 1.21, which the writer writes as 1.24. A file of
    // a released minor that names one is read as it was written, and
    // whoever links it reads the type as its optional (Revision 1.21). Lazy
    // statics need a class, so the file that shows they need 1.5 is the one
    // an older compiler wrote, at 1.5.
    auto statics = write_nir(lower_files({versions / "statics.nra"}));
    check_equal(static_cast<int>(statics[6]), static_cast<int>(nir_char_minor),
                "a class type is written as NeuraIR 1.24");
    statics[6] = nir_released_minor;
    read_nir(statics, "statics.nir");
    auto old_statics = read_bytes(versions / "before-tasks" / "statics.nir");
    check_equal(static_cast<int>(old_statics[6]), 5, "the older compiler wrote lazy statics as NeuraIR 1.5");
    old_statics[6] = 4;
    expect_nir_error(old_statics, "class initializers require NeuraIR format 1.5");
}

// NeuraIR 1.9 (Concurrency.md section 13): tasks and polls are the only reason
// to write it. The files in nir-versions/before-tasks were written by the
// compiler as it stood before the task operations existed (the parent of the
// commit that added them), from the programs of the same names, with the
// source path in each file replaced by nir-versions/<name>.nra. The current
// writer must reproduce them byte for byte, and the current reader must
// accept them.
NEURA_TEST(nir, programs_without_tasks_keep_the_bytes_of_the_previous_writer) {
    const auto versions = backend_dir(environment) / "nir-versions";
    struct Golden {
        const char* name;
        fs::path source;
        int minor;
    };
    const std::vector<Golden> goldens{
        {"punctuation", environment.examples() / "modules" / "multi-file" / "acme" / "greetings" / "punctuation.nra", 0},
        {"loops", versions / "loops.nra", 1},
        {"operators", versions / "operators.nra", 2},
        {"range", versions / "range.nra", 4},
    };
    // statics.nir names a class, so the current writer writes 1.22 for it;
    // the reader still reads the old file at its own version.
    {
        const auto old = read_bytes(versions / "before-tasks" / "statics.nir");
        check_equal(static_cast<int>(old[6]), 5, "statics: golden minor version");
        std::uint16_t minor = 0;
        read_nir(old, "statics.nir", &minor);
        check_equal(static_cast<int>(minor), 5, "statics: read at its own version");
    }
    // aggregates.nir has an exhaustive match, which the current writer ends
    // with a 1.4 trap; the reader still reads the old file at its own
    // version, and it rewrites to itself.
    {
        const auto old = read_bytes(versions / "before-tasks" / "aggregates.nir");
        check_equal(static_cast<int>(old[6]), 2, "aggregates: golden minor version");
        std::uint16_t minor = 0;
        const auto read = read_nir(old, "aggregates.nir", &minor);
        check_equal(static_cast<int>(minor), 2, "aggregates: read at its own version");
        check(write_nir(read) == old, "aggregates: the old file does not rewrite to itself");
    }
    for (const auto& golden : goldens) {
        const std::string name = golden.name;
        const auto expected = read_bytes(versions / "before-tasks" / (name + ".nir"));
        check_equal(static_cast<int>(expected[6]), golden.minor, name + ": golden minor version");
        auto program = lower_files({golden.source});
        bool polled = false;
        for_each_node(program, [&](const IrNode& item) { polled = polled || item.poll; });
        check(!polled && !has_spawn(program), name + ": a program without tasks has no poll");
        rename_file(program, neura::platform::utf8_path(fs::canonical(golden.source)), "nir-versions/" + name + ".nra");
        const auto written = write_nir(program);
        check(written == expected, name + ": the current writer's bytes differ from the previous writer's (" +
                                       std::to_string(written.size()) + " and " + std::to_string(expected.size()) +
                                       " bytes)");
        // Running the poll pass on it changes nothing, since there is no spawn.
        insert_polls(program);
        check(write_nir(program) == expected, name + ": insert_polls changed a program without tasks");
        std::uint16_t minor = 99;
        const auto read = read_nir(expected, name, &minor);
        check_equal(static_cast<int>(minor), golden.minor, name + ": minor version read");
        check(write_nir(read) == expected, name + ": the old file does not rewrite to itself");
    }
}

// The standard library's declarations carry tags, and a tag is a NeuraIR 1.10
// attribute, so a program that imports the library is written as 1.10. These
// tests are about what tasks alone require, so they drop the attributes.
IrProgram without_attributes(IrProgram program) {
    for (auto& symbol : program.symbols) symbol.attributes.clear();
    return program;
}

// Linked standard library bodies can introduce expressions or nil metadata
// beyond the version of the fixture's own feature.
// Whether `type` names a class, interface or any type, which NeuraIR 1.21
// makes never absent.
bool names_never_absent(const IrType& type) {
    if (type.kind == TypeKind::Any || (type.kind == TypeKind::Object && !type.name.starts_with('&'))) return true;
    return std::ranges::any_of(type.arguments, names_never_absent);
}

// Whether `type` names a record, which NeuraIR 1.23 writes.
bool names_record(const IrType& type) {
    return type.kind == TypeKind::Record || std::ranges::any_of(type.arguments, names_record);
}

int expected_minor(const IrProgram& program, int feature_minor) {
    auto minor = feature_minor;
    const auto typed = [&](const IrType& type) {
        if (names_never_absent(type)) minor = std::max(minor, static_cast<int>(nir_no_hooks_minor));
        if (names_record(type)) minor = std::max(minor, static_cast<int>(nir_value_records_minor));
    };
    for_each_node(program, [&](const IrNode& item) {
        if (item.op == IrOp::ConcatText || item.op == IrOp::TypeOf)
            minor = std::max(minor, static_cast<int>(nir_expressions_minor));
        typed(item.type);
    });
    for (const auto& item : program.symbols) typed(item.type);
    // A minor 0.3.0 did not release is written as the newest one.
    return nir_written_minor(static_cast<std::uint16_t>(minor));
}

NEURA_TEST(nir, programs_with_tasks_are_written_as_1_9_and_keep_their_polls) {
    std::size_t polls = 0;
    std::size_t spawns = 0;
    for (const auto& fixture : concurrency_fixtures(environment)) {
        const auto program = without_attributes(lower_files({fixture.path}));
        check(has_spawn(program), fixture.name + ": the fixture spawns");
        const auto bytes = write_nir(program);
        check_equal(static_cast<int>(bytes[4]) + 256 * static_cast<int>(bytes[5]), 1, fixture.name + " major version");
        check_equal(static_cast<int>(bytes[6]), expected_minor(program, 9), fixture.name + " is NeuraIR 1.9 or newer");
        std::uint16_t minor = 0;
        const auto read = read_nir(bytes, fixture.name, &minor);
        check_equal(static_cast<int>(minor), expected_minor(program, 9), fixture.name + " minor version read");
        std::size_t before = 0;
        std::size_t after = 0;
        for_each_node(program, [&](const IrNode& item) {
            before += item.poll ? 1 : 0;
            spawns += item.op == IrOp::Spawn ? 1 : 0;
        });
        for_each_node(read, [&](const IrNode& item) { after += item.poll ? 1 : 0; });
        check(before > 0, fixture.name + ": lowering placed no poll");
        check_equal(after, before, fixture.name + " polls after the round trip");
        mismatch.clear();
        check(same_program(program, read), fixture.name + ": " + mismatch);
        polls += before;

        // The poll bit is part of the bytes: clearing every poll of a program
        // with a spawn leaves it 1.9 but changes the file.
        auto unpolled = program;
        const std::function<void(IrNode&)> clear = [&](IrNode& item) {
            item.poll = false;
            for (auto* region : {&item.operands, &item.body, &item.alternative}) {
                for (auto& child : *region) clear(child);
            }
        };
        for (auto& body : unpolled.bodies) {
            for (auto& instruction : body.instructions) clear(instruction);
        }
        const auto without = write_nir(unpolled);
        check_equal(static_cast<int>(without[6]), expected_minor(unpolled, 9), fixture.name + " without polls keeps its minor");
        check(without != bytes, fixture.name + ": polls are not part of the bytes");
    }
    std::cout << "  " << polls << " polls and " << spawns << " spawns survived the round trip in 1.9 files\n";
}

// NeuraIR 1.20 (docs/NirFormat.md, "Revision 1.20"): a starting host
// binding sets the high bit of its version word and carries its success
// type, and the request scheduler calls and a select with a request arm
// need 1.20. A program without them keeps its minor version.
NEURA_TEST(nir, started_requests_need_1_20_and_round_trip) {
    const auto source = environment.source_dir / "tests" / "concurrency" / "programs" / "started-requests.nra";
    const auto program = lower_files({source});
    std::size_t started = 0;
    for (const auto& symbol : program.symbols)
        if (symbol.host_binding && symbol.host_binding->started) {
            ++started;
            check(symbol.host_binding->success.kind == TypeKind::Void,
                  symbol.name + ": a started sleep succeeds with Unit, carried as void");
        }
    check(started > 0, "started-requests.nra links a starting host binding");
    std::size_t requests = 0;
    std::size_t request_arms = 0;
    for_each_node(program, [&](const IrNode& node) {
        if (node.op != IrOp::SchedulerCall) return;
        if (node.text.starts_with("request.")) ++requests;
        if (node.text.starts_with("select"))
            for (const auto& operand : node.operands)
                if (operand.op == IrOp::Integer && operand.type.name == "uint32" && operand.text == "4") ++request_arms;
    });
    check(requests > 0 && request_arms > 0, "request operations and request arms were lowered");
    const auto bytes = write_nir(program);
    // A program that needs 1.20 is written as 1.24.
    check_equal(static_cast<int>(bytes[6]), static_cast<int>(nir_char_minor),
                "started requests are written as 1.24");
    std::uint16_t minor = 0;
    const auto read = read_nir(bytes, "started.nir", &minor);
    check_equal(static_cast<int>(minor), static_cast<int>(nir_char_minor), "minor version read");
    check(same_program(program, read), "a 1.20 program round-trips: " + mismatch);
    check(write_nir(read) == bytes, "a 1.20 program is rewritten byte for byte");

    // The same bytes claiming the last released minor are rejected at the
    // first starting binding.
    auto older = bytes;
    older[6] = static_cast<std::uint8_t>(nir_released_minor);
    expect_nir_error(older, "a starting host binding needs NeuraIR format 1.20");

    // Without the starting binding and the request nodes, the file is older.
    const auto plain = lower_files({environment.fixtures() / "concurrency" / "discard.nra"});
    // (A class type in it makes it 1.24, which is not about
    // started requests.)
    const auto plain_minor = write_nir(plain)[6];
    check(plain_minor < nir_started_minor || plain_minor == nir_char_minor,
          "a program without started requests stays below 1.20");

    // A select whose send arm sends the constant 4 is not a request arm.
    IrProgram sends;
    sends.symbols.push_back(IrSymbol{SymbolKind::Function, "f", {}, no_symbol, no_symbol, no_symbol, {}, {}, {}, {},
                                     false, false, false, true});
    IrNode select{};
    select.op = IrOp::SchedulerCall;
    select.text = "select";
    select.type = IrType{TypeKind::Integer, "uint64", no_symbol, {}};
    const IrType uint32{TypeKind::Integer, "uint32", no_symbol, {}};
    for (const auto* digits : {"1", "0", "4"}) {
        IrNode literal{};
        literal.op = IrOp::Integer;
        literal.type = uint32;
        literal.text = digits;
        select.operands.push_back(literal);
    }
    sends.bodies.push_back({0, {select}});
    check(write_nir(sends)[6] < nir_started_minor, "a sent constant 4 does not make a request arm");
    select.operands[0].text = "4";
    sends.bodies.front().instructions.front() = select;
    auto arm_bytes = write_nir(sends);
    check_equal(static_cast<int>(arm_bytes[6]), static_cast<int>(nir_char_minor),
                "a kind 4 arm needs 1.20, written as 1.24");
    arm_bytes[6] = static_cast<std::uint8_t>(nir_released_minor);
    expect_nir_error(arm_bytes, "a started request operation requires NeuraIR format 1.20");
    // A request scheduler call in a file that claims a released minor is
    // rejected too.
    IrNode wait{};
    wait.op = IrOp::SchedulerCall;
    wait.text = "request.wait";
    wait.type = select.type;
    sends.bodies.front().instructions.front() = wait;
    auto wait_bytes = write_nir(sends);
    check_equal(static_cast<int>(wait_bytes[6]), static_cast<int>(nir_char_minor),
                "request.wait needs 1.20, written as 1.24");
    check(read_nir(wait_bytes, "wait").bodies.front().instructions.front().text == "request.wait",
          "it reads in 1.24");
    wait_bytes[6] = static_cast<std::uint8_t>(nir_released_minor);
    expect_nir_error(wait_bytes, "a started request operation requires NeuraIR format 1.20");
}

// The started-request rules hold in the verifier for
// lowered NeuraIR, so a .nir file cannot bypass them. A request scheduler
// call outside the trusted library files and a kind 4 arm whose handle is not
// a Pending's select_handle() are refused; the honest programs pass, and a
// Pending program builds to the same image from source and through .nir.
NEURA_TEST(nir, started_request_rules_hold_for_nir_input) {
    const auto concurrency = environment.source_dir / "tests" / "concurrency";
    const auto honest = lower_files({concurrency / "programs" / "started-requests.nra"});
    check(verify_started_requests(honest).empty(), "an honest started-request program passes");
    const auto reread = read_nir(write_nir(honest), "honest.nir");
    check(verify_started_requests(reread).empty(), "and so does its .nir");
    require_valid_lowered_ir(reread, "before specialization");

    // A join arm's kind 2 edited to 4, so the request arm waits on a Task's id.
    auto joined = lower_files({concurrency / "started-join-arm.nra"});
    bool edited = false;
    for (auto& body : joined.bodies) {
        std::function<void(std::vector<IrNode>&)> walk = [&](std::vector<IrNode>& nodes) {
            for (auto& node : nodes) {
                if (node.op == IrOp::SchedulerCall && node.text == "select" && !node.operands.empty() &&
                    node.operands.front().op == IrOp::Integer && node.operands.front().text == "2") {
                    node.operands.front().text = "4";
                    edited = true;
                }
                walk(node.operands);
                walk(node.body);
                walk(node.alternative);
            }
        };
        walk(body.instructions);
    }
    check(edited, "the join arm was found");
    const auto edited_file = read_nir(write_nir(joined), "joinarm_kind4.nir");
    const auto joined_issues = verify_started_requests(edited_file);
    check(!joined_issues.empty() && joined_issues.front().message ==
              "a request select arm waits on the select_handle() of a Std.Concurrent.Pending",
          "a kind 4 arm on a Task's handle is refused");
    bool thrown = false;
    try {
        require_valid_lowered_ir(edited_file, "before specialization");
    } catch (const Diagnostic& error) {
        thrown = std::string(error.what()).find("a request select arm waits on") != std::string::npos;
    }
    check(thrown, "the build's verification refuses it");
    // The rule is chosen by the function the caller calls, not by its label:
    // require_valid_ir never applies it, require_valid_lowered_ir always does.
    require_valid_ir(edited_file, "before specialization");
    bool any_label = false;
    try {
        require_valid_lowered_ir(edited_file, "at a renamed boundary");
    } catch (const Diagnostic&) {
        any_label = true;
    }
    check(any_label, "a different label does not switch the rule off");
    // `neura build` of source and of a .nir both convert through backend::build.
    bool built = false;
    try {
        backend::build(edited_file);
        built = true;
    } catch (const Diagnostic& error) {
        check(std::string(error.what()).find("a request select arm waits on") != std::string::npos, error.what());
    }
    check(!built, "backend::build refuses the edited .nir");
    check(!backend::build(read_nir(write_nir(lower_files({concurrency / "started-join-arm.nra"})), "honest.nir"))
               .image.functions.empty(),
          "and builds the honest one");

    // A select whose first arm's kind is not an integer literal, followed by a
    // kind 4 arm on a forged handle: refused, not skipped.
    {
        auto forged = lower_files({concurrency / "started-join-arm.nra"});
        bool placed = false;
        for (auto& body : forged.bodies) {
            std::function<void(std::vector<IrNode>&)> walk = [&](std::vector<IrNode>& nodes) {
                for (auto& node : nodes) {
                    if (!placed && node.op == IrOp::SchedulerCall && node.text == "select" &&
                        node.operands.size() == 2) {
                        IrNode load_kind = node.operands[1];
                        load_kind.type = node.operands[0].type;
                        IrNode forged_handle{};
                        forged_handle.op = IrOp::Integer;
                        forged_handle.text = "2";
                        forged_handle.type = IrType{TypeKind::Integer, "uint64", no_symbol, {}};
                        forged_handle.span = node.operands[0].span;
                        IrNode request_kind = node.operands[0];
                        request_kind.text = "4";
                        node.operands = {load_kind, node.operands[1], request_kind, forged_handle};
                        placed = true;
                    }
                    walk(node.operands);
                    walk(node.body);
                    walk(node.alternative);
                }
            };
            walk(body.instructions);
        }
        check(placed, "the select was rewritten");
        const auto issues = verify_started_requests(forged);
        check(!issues.empty() && issues.front().message == "a select arm begins with its kind, a uint32 literal",
              "a non-integer kind is reported, not the end of the check");
        bool refused = false;
        try {
            require_valid_lowered_ir(forged, "before specialization");
        } catch (const Diagnostic&) {
            refused = true;
        }
        check(refused, "the build's verification refuses it");
    }

    // A timer arm whose handle is not a Timer's
    // select_handle() (here, the Timer receiver itself) is refused too.
    auto timed = lower_files({concurrency / "programs" / "select-request-timer.nra"});
    bool retargeted = false;
    for (auto& body : timed.bodies) {
        std::function<void(std::vector<IrNode>&)> walk = [&](std::vector<IrNode>& nodes) {
            for (auto& node : nodes) {
                if (!retargeted && node.op == IrOp::SchedulerCall && node.text.starts_with("select")) {
                    for (std::size_t at = 0; at + 1 < node.operands.size(); at += 2) {
                        if (node.operands[at].op == IrOp::Integer && node.operands[at].text == "3") {
                            auto& handle = node.operands[at + 1];
                            IrNode receiver{};
                            receiver.op = IrOp::Nil;
                            receiver.type = handle.type;
                            receiver.span = handle.span;
                            handle = receiver;
                            retargeted = true;
                            break;
                        }
                    }
                }
                walk(node.operands);
                walk(node.body);
                walk(node.alternative);
            }
        };
        walk(body.instructions);
    }
    check(retargeted, "a timer arm was found");
    const auto timed_issues = verify_started_requests(read_nir(write_nir(timed), "timer.nir"));
    check(!timed_issues.empty() && timed_issues.front().message ==
              "a timer select arm waits on the select_handle() of a Std.Concurrent.Timer",
          "a timer arm on another object is refused");
    check(verify_started_requests(lower_files({concurrency / "programs" / "select-request-timer.nra"})).empty(),
          "an honest timer and request select passes");

    // A request.cancel in program code, as a hand-written .nir could hold.
    auto direct = lower_files({concurrency / "started-join-arm.nra"});
    SymbolId main_body = no_symbol;
    for (std::size_t i = 0; i < direct.bodies.size(); ++i) {
        const auto& owner = direct.symbols[direct.bodies[i].owner];
        if (owner.name == "main" && source_file(direct, direct.bodies[i].owner) != no_symbol &&
            direct.symbols[source_file(direct, direct.bodies[i].owner)].library_path.empty())
            main_body = static_cast<SymbolId>(i);
    }
    check(main_body != no_symbol, "the program's main has a body");
    IrNode cancel{};
    cancel.op = IrOp::SchedulerCall;
    cancel.text = "request.cancel";
    cancel.type = IrType{TypeKind::Void, "void", no_symbol, {}};
    IrNode handle{};
    handle.op = IrOp::Integer;
    handle.text = "2";
    handle.type = IrType{TypeKind::Integer, "uint64", no_symbol, {}};
    cancel.operands.push_back(handle);
    IrNode discard{};
    discard.op = IrOp::Discard;
    discard.operands.push_back(cancel);
    auto& instructions = direct.bodies[main_body].instructions;
    instructions.insert(instructions.begin(), discard);
    const auto direct_issues = verify_started_requests(read_nir(write_nir(direct), "direct.nir"));
    check(!direct_issues.empty() && direct_issues.front().message ==
              "scheduler operation 'request.cancel' is used outside the library files of started requests",
          "a request operation in program code is refused");
}

// The started-request rules trust a file's library path, which a .nir file
// states itself. A .nir whose program file claims std/concurrent/pending.nra
// can therefore hold a request.cancel in its own code and pass the verifier.
// What refuses it is the check that a .nir's library files are the installed
// ones (check_artifact_library, E0706/E0707), which the .nir build route runs
// before verification.
NEURA_TEST(nir, a_nir_claiming_a_started_request_file_needs_the_artifact_check) {
    const auto concurrency = environment.source_dir / "tests" / "concurrency";
    auto forged = lower_files({concurrency / "started-join-arm.nra"});
    std::size_t main_body = forged.bodies.size();
    for (std::size_t i = 0; i < forged.bodies.size(); ++i) {
        const auto owner = forged.bodies[i].owner;
        const auto file = source_file(forged, owner);
        if (forged.symbols[owner].name == "main" && file != no_symbol && forged.symbols[file].library_path.empty())
            main_body = i;
    }
    check(main_body < forged.bodies.size(), "the program's main has a body");
    const auto file = source_file(forged, forged.bodies[main_body].owner);
    forged.symbols[file].library_path = "std/concurrent/pending.nra";
    IrNode cancel{};
    cancel.op = IrOp::SchedulerCall;
    cancel.text = "request.cancel";
    cancel.type = IrType{TypeKind::Void, "void", no_symbol, {}};
    IrNode handle{};
    handle.op = IrOp::Integer;
    handle.text = "2";
    handle.type = IrType{TypeKind::Integer, "uint64", no_symbol, {}};
    cancel.operands.push_back(handle);
    IrNode discard{};
    discard.op = IrOp::Discard;
    discard.operands.push_back(cancel);
    auto& instructions = forged.bodies[main_body].instructions;
    const auto span = instructions.front().span;
    discard.span = discard.operands.front().span = discard.operands.front().operands.front().span = span;
    discard.type = IrType{TypeKind::Void, "void", no_symbol, {}};
    instructions.insert(instructions.begin(), discard);
    const auto bytes = write_nir(forged);
    // The verifier alone trusts the claimed path.
    check(verify_started_requests(read_nir(bytes, "claims-pending.nir")).empty(),
          "the verifier trusts the claimed library path");
    // The artifact check refuses the claim.
    std::string code;
    try {
        check_artifact_library(concurrency / "claims-pending.nir", bytes, environment.source_dir / "stdlib");
    } catch (const Diagnostic& error) {
        code = std::string(error.code()) + ": " + error.what();
    }
    check(code.starts_with("E0706") || code.starts_with("E0707"),
          "the artifact check refuses a program file that claims pending.nra: " + code);
}

// A .nir program body that constructs a Pending with the library's seal:
// lowered in a library copy where a helper module may name the internal
// Started.Seal, then made program code by clearing that file's library path,
// as an edited .nir can be. Every remaining library file is what the
// installed tree lowers to, so the artifact check accepts it; the lowered-IR
// verifier's visibility rule (visibility.hpp) keeps the program body out of
// the library-internal seal and refuses the file with E0899.
NEURA_TEST(nir, a_nir_program_body_constructing_a_pending_is_refused) {
    const auto library = fs::temp_directory_path() / ("neura-nir-seal-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto program_dir = library.string() + "-program";
    fs::remove_all(library);
    fs::remove_all(program_dir);
    fs::create_directories(library / "std" / "zz");
    fs::create_directories(program_dir);
    fs::copy(environment.source_dir / "stdlib" / "std", library / "std",
             fs::copy_options::recursive | fs::copy_options::skip_existing);
    std::ofstream(library / "std" / "zz" / "forge.nra", std::ios::binary) << R"(import Std.Concurrent.Pending as pending;
import Std.Concurrent.Internal.Started as started;
export let Forge = module (
    export let forge = func(handle: uint64) -> pending.Pending<int> =>
        new pending.Pending<int>(started.Seal.Library, handle, func -> int => 0);
);
)";
    const auto main = fs::path(program_dir) / "main.nra";
    std::ofstream(main, std::ios::binary) << R"(import Std.Program as program;
import Std.Zz.Forge as forge;
export let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        forge.forge(2u64).cancel();
        return program.ExitCode.Ok;
    };
);
)";
    IrProgram lowered;
    try {
        lowered = lower_sources({fs::canonical(main)}, {fs::canonical(program_dir)}, library);
    } catch (...) {
        fs::remove_all(library);
        fs::remove_all(program_dir);
        throw;
    }
    fs::remove_all(library);
    fs::remove_all(program_dir);
    bool cleared = false;
    for (auto& item : lowered.symbols) {
        if (item.kind == SymbolKind::File && item.library_path == "std/zz/forge.nra") {
            item.library_path.clear();
            cleared = true;
        }
    }
    check(cleared, "the forging module's file was found");
    const auto read = read_nir(write_nir(lowered), "v2_program.nir");
    std::string code;
    try {
        require_valid_lowered_ir(read, "before specialization");
    } catch (const Diagnostic& error) {
        code = std::string(error.code()) + ": " + error.what();
    }
    check(code.starts_with("E0899") && code.find("outside the standard library") != std::string::npos,
          "the visibility rule refuses a program body that names the seal: " + code);
}

NEURA_TEST(nir, task_files_are_rejected_when_malformed_or_newer) {
    const auto program = without_attributes(lower_files({environment.fixtures() / "concurrency" / "discard.nra"}));
    const auto bytes = write_nir(program);
    check_equal(static_cast<int>(bytes[6]), expected_minor(program, 9), "discard.nir is NeuraIR 1.9 or newer");

    // A poll bit on an operation that is neither a loop nor a call.
    IrProgram misplaced;
    misplaced.symbols.push_back(IrSymbol{SymbolKind::Function, "f", {}, no_symbol, no_symbol, no_symbol, {}, {}, {}, {},
                                         false, false, false, true});
    IrNode literal{};
    literal.op = IrOp::Boolean;
    literal.poll = true;
    misplaced.bodies.push_back({0, {literal}});
    const auto misplaced_bytes = write_nir(misplaced);
    check_equal(static_cast<int>(misplaced_bytes[6]), 9, "a poll makes the file 1.9");
    expect_nir_error(misplaced_bytes, "a poll marks only a loop or a call");
    // A poll bit on a spawn, a scope, or a scheduler call is misplaced as well.
    for (const auto op : {IrOp::Spawn, IrOp::TaskScope, IrOp::SchedulerCall}) {
        auto other = misplaced;
        other.bodies.front().instructions.front().op = op;
        expect_nir_error(write_nir(other), "a poll marks only a loop or a call");
    }
    // The same node without the poll bit is readable.
    auto clean = misplaced;
    clean.bodies.front().instructions.front().poll = false;
    check_equal(read_nir(write_nir(clean), "clean").bodies.size(), std::size_t{1}, "a plain node reads");

    // The minor after the newest is newer than this reader, which accepts
    // the minors 0.3.0 released and its own.
    const auto accepted = "this reader accepts 1.0 through 1." + std::to_string(nir_released_minor) + ", 1.24, 1." +
                          std::to_string(nir_modules_minor) + ", 1." + std::to_string(nir_comptime_minor) + " and 1." +
                          std::to_string(nir_minor_version);
    auto newer = bytes;
    newer[6] = static_cast<std::uint8_t>(nir_minor_version + 1);
    expect_nir_error(newer, "NeuraIR format 1." + std::to_string(nir_minor_version + 1) + " is not supported; " +
                                accepted);
    newer[6] = 200;
    expect_nir_error(newer, accepted);

    // An operation tag above the newest one. Operations after the 1.9 set
    // are those of 1.12 (docs/design/Matching030.md) and, after them, those
    // of nir_lifetime_minor (docs/design/Lifetime030.md).
    IrProgram above;
    above.symbols = misplaced.symbols;
    IrNode tagged{};
    tagged.op = IrOp::AnyPack;
    above.bodies.push_back({0, {tagged}});
    const auto above_bytes = write_nir(above);
    check_equal(static_cast<int>(above_bytes[6]), static_cast<int>(nir_any_minor), "AnyPack requires 1.12");
    above.bodies.front().instructions.front().op = IrOp::AnyTag;
    const auto other = write_nir(above);
    const auto difference = std::mismatch(above_bytes.begin(), above_bytes.end(), other.begin());
    check(difference.first != above_bytes.end() && *difference.first == 66 && *difference.second == 67,
          "the raw tags of AnyPack and AnyTag");
    for (const auto forbidden : {64, 65, 69, 70, 127}) {
        auto invalid = above_bytes;
        invalid[static_cast<std::size_t>(difference.first - above_bytes.begin())] = static_cast<std::uint8_t>(forbidden);
        expect_nir_error(invalid, "invalid operation tag " + std::to_string(forbidden));
    }
    // The lifetime operations (docs/design/Lifetime030.md) follow
    // ConformanceCall and need nir_lifetime_minor: a 1.13 file cannot hold
    // one, and no tag after Yield is valid.
    IrProgram cleanup = above;
    cleanup.bodies.front().instructions.front().op = IrOp::Cleanup;
    auto cleanup_bytes = write_nir(cleanup);
    check_equal(static_cast<int>(cleanup_bytes[6]), static_cast<int>(nir_lifetime_minor),
                "a Cleanup is written as the lifetime minor");
    IrProgram pending = cleanup;
    pending.bodies.front().instructions.front().op = IrOp::Pending;
    const auto pending_bytes = write_nir(pending);
    const auto tags = std::mismatch(cleanup_bytes.begin(), cleanup_bytes.end(), pending_bytes.begin());
    check(tags.first != cleanup_bytes.end() && *tags.first == 70 && *tags.second == 71,
          "the raw tags of Cleanup and Pending");
    const auto cleanup_at = static_cast<std::size_t>(tags.first - cleanup_bytes.begin());
    auto yield_bytes = cleanup_bytes;
    yield_bytes[cleanup_at] = 72;
    check(read_nir(yield_bytes, "yield").bodies.front().instructions.front().op == IrOp::Yield, "Yield reads as 72");
    auto past_yield = cleanup_bytes;
    past_yield[cleanup_at] = 73;
    expect_nir_error(past_yield, "invalid operation tag 73");
    cleanup_bytes[6] = static_cast<std::uint8_t>(nir_records_minor);
    expect_nir_error(cleanup_bytes, "invalid operation tag 70");
    // The newest operation of 1.9 is accepted in 1.9, and the first of
    // 1.12 is not.
    IrProgram newest = above;
    newest.bodies.front().instructions.front().op = IrOp::SchedulerCall;
    const auto newest_bytes = write_nir(newest);
    check_equal(static_cast<int>(newest_bytes[6]), 9, "SchedulerCall is written as 1.9");
    check_equal(read_nir(newest_bytes, "newest").bodies.size(), std::size_t{1}, "SchedulerCall reads");
    IrProgram packed = above;
    packed.bodies.front().instructions.front().op = IrOp::AnyPack;
    auto packed_bytes = write_nir(packed);
    packed_bytes[6] = 9;
    expect_nir_error(packed_bytes, "invalid operation tag " + std::to_string(static_cast<int>(IrOp::AnyPack)));
    // A conformance call (docs/design/Records030.md) needs its own minor
    // version: a file that claims 1.12 cannot hold one.
    IrProgram conformance = above;
    conformance.bodies.front().instructions.front().op = IrOp::ConformanceCall;
    auto conformance_bytes = write_nir(conformance);
    check_equal(static_cast<int>(conformance_bytes[6]), static_cast<int>(nir_records_minor),
                "a conformance call is written under its minor version");
    check_equal(static_cast<int>(conformance_bytes[static_cast<std::size_t>(difference.first - above_bytes.begin())]),
                69, "the serialized ConformanceCall ordinal");
    conformance_bytes[6] = 12;
    expect_nir_error(conformance_bytes,
                     "invalid operation tag " + std::to_string(static_cast<int>(IrOp::ConformanceCall)));
    // The 0.3.0 expression operations (docs/design/Expressions030.md) are
    // written under 1.15, after the lifetime milestone's 1.14 (tags 70-72);
    // a 1.13 file holds neither, and a 1.14 file cannot hold a concat text.
    IrProgram chain = above;
    chain.bodies.front().instructions.front().op = IrOp::ConcatText;
    auto chain_bytes = write_nir(chain);
    const auto at = static_cast<std::size_t>(difference.first - above_bytes.begin());
    check_equal(static_cast<int>(chain_bytes[6]), static_cast<int>(nir_expressions_minor),
                "a concat text is written under 1.15");
    check_equal(static_cast<int>(chain_bytes[at]), 73, "the serialized ConcatText ordinal");
    check(read_nir(chain_bytes, "chain").bodies.front().instructions.front().op == IrOp::ConcatText,
          "a concat text reads back");
    for (const auto lifetime : {70, 71, 72}) {
        auto invalid = chain_bytes;
        invalid[6] = static_cast<std::uint8_t>(nir_records_minor);
        invalid[at] = static_cast<std::uint8_t>(lifetime);
        expect_nir_error(invalid, "invalid operation tag " + std::to_string(lifetime));
    }
    {
        auto older = chain_bytes;
        older[6] = static_cast<std::uint8_t>(nir_lifetime_minor);
        expect_nir_error(older, "invalid operation tag 73");
    }
    IrProgram both = chain;
    both.bodies.front().instructions.push_back(conformance.bodies.front().instructions.front());
    check_equal(static_cast<int>(write_nir(both)[6]), static_cast<int>(nir_expressions_minor),
                "a conformance call beside a concat text keeps 1.15");
    chain_bytes[6] = static_cast<std::uint8_t>(nir_records_minor);
    expect_nir_error(chain_bytes, "invalid operation tag 73");
    IrProgram described = chain;
    described.bodies.front().instructions.front().op = IrOp::TypeOf;
    auto described_bytes = write_nir(described);
    check_equal(static_cast<int>(described_bytes[6]), static_cast<int>(nir_expressions_minor),
                "a type of is written under 1.15");
    check_equal(static_cast<int>(described_bytes[at]), 74, "the serialized TypeOf ordinal");
    check(read_nir(described_bytes, "described").bodies.front().instructions.front().op == IrOp::TypeOf,
          "a type of reads back");
    described_bytes[6] = static_cast<std::uint8_t>(nir_records_minor);
    expect_nir_error(described_bytes, "invalid operation tag 74");
    auto beyond = described_bytes;
    beyond[6] = static_cast<std::uint8_t>(nir_expressions_minor);
    beyond[at] = 75;
    expect_nir_error(beyond, "invalid operation tag 75");

    // A file that claims an older minor cannot use the task operations: 1.8
    // has neither the tags nor the poll bit.
    auto older = bytes;
    older[6] = 8;
    try {
        read_nir(older, "older.nir");
        fail("a 1.8 header on a file with task operations was accepted");
    } catch (const NirError&) {
    }
}

// Tags 64 and 65 were the class hook events, which no file holds: the
// reader refuses them in a file of the current version, as it does in older
// ones, while tag 66 (AnyPack) beside them reads.
NEURA_TEST(nir, the_retired_hook_event_tags_are_refused) {
    IrProgram program;
    program.symbols.push_back(IrSymbol{SymbolKind::Function, "f", {}, no_symbol, no_symbol, no_symbol, {}, {}, {}, {},
                                       false, false, false, true});
    IrNode packed{};
    packed.op = IrOp::AnyPack;
    program.bodies.push_back({0, {packed}});
    auto bytes = write_nir(program);
    IrProgram other = program;
    other.bodies.front().instructions.front().op = IrOp::AnyTag;
    const auto tagged = write_nir(other);
    const auto at = std::mismatch(bytes.begin(), bytes.end(), tagged.begin()).first - bytes.begin();
    check(bytes[static_cast<std::size_t>(at)] == 66, "the raw tag of AnyPack");
    bytes[6] = static_cast<std::uint8_t>(nir_minor_version);
    read_nir(bytes, "current.nir");
    for (const auto retired : {64, 65}) {
        auto invalid = bytes;
        invalid[static_cast<std::size_t>(at)] = static_cast<std::uint8_t>(retired);
        expect_nir_error(invalid, "invalid operation tag " + std::to_string(retired));
    }
}

NEURA_TEST(nir, operation_tags_keep_their_numbers_without_the_hook_events) {
    // The tags as the 0.3.1 pre-release compiler (commit 81ed2a2a3) numbered
    // them. 64 and 65 were the class hook events and stay unused; every
    // other operation keeps its tag, so released files read unchanged.
    const std::vector<std::pair<IrOp, int>> tags{
        {IrOp::Initialize, 0}, {IrOp::Store, 1}, {IrOp::Load, 2}, {IrOp::Reference, 3}, {IrOp::Receiver, 4},
        {IrOp::Field, 5}, {IrOp::Index, 6}, {IrOp::Collection, 7}, {IrOp::Integer, 8}, {IrOp::Float, 9},
        {IrOp::String, 10}, {IrOp::Boolean, 11}, {IrOp::Unary, 12}, {IrOp::Binary, 13}, {IrOp::ShortCircuit, 14},
        {IrOp::Call, 15}, {IrOp::VirtualCall, 16}, {IrOp::ExternalCall, 17}, {IrOp::BaseInitialize, 18},
        {IrOp::Allocate, 19}, {IrOp::Length, 20}, {IrOp::Append, 21}, {IrOp::RemoveAt, 22}, {IrOp::Return, 23},
        {IrOp::Block, 24}, {IrOp::Branch, 25}, {IrOp::Loop, 26}, {IrOp::Break, 27}, {IrOp::Continue, 28},
        {IrOp::Destroy, 29}, {IrOp::Discard, 30}, {IrOp::Convert, 31}, {IrOp::CollectionVersion, 32},
        {IrOp::Fail, 33}, {IrOp::Tuple, 34}, {IrOp::Project, 35}, {IrOp::EnumConstruct, 36}, {IrOp::EnumTag, 37},
        {IrOp::EnumProject, 38}, {IrOp::ComparisonChain, 39}, {IrOp::ScopedValue, 40}, {IrOp::SelectValue, 41},
        {IrOp::MakeClosure, 42}, {IrOp::CallClosure, 43}, {IrOp::TextLength, 44}, {IrOp::TextByteAt, 45},
        {IrOp::TextSlice, 46}, {IrOp::TextFromUtf8, 47}, {IrOp::TextEqual, 48}, {IrOp::ReinterpretFloat, 49},
        {IrOp::TrapMessage, 50}, {IrOp::Nil, 51}, {IrOp::ClassHash, 52}, {IrOp::ClassText, 53}, {IrOp::ClassIs, 54},
        {IrOp::ClassCast, 55}, {IrOp::ValueEquals, 56}, {IrOp::ValueHash, 57}, {IrOp::ValueText, 58},
        {IrOp::RepeatCollection, 59}, {IrOp::ReferencePlace, 60}, {IrOp::TaskScope, 61}, {IrOp::Spawn, 62},
        {IrOp::SchedulerCall, 63}, {IrOp::AnyPack, 66}, {IrOp::AnyTag, 67}, {IrOp::AnyUnpack, 68},
        {IrOp::ConformanceCall, 69}, {IrOp::Cleanup, 70}, {IrOp::Pending, 71}, {IrOp::Yield, 72},
        {IrOp::ConcatText, 73}, {IrOp::TypeOf, 74}, {IrOp::Reflect, 75}, {IrOp::RetainCellStorage, 76},
        {IrOp::RetainObjectStorage, 77}, {IrOp::RegisterSoftCell, 78}};
    for (const auto& [op, tag] : tags)
        check_equal(static_cast<int>(op), tag, "the tag of operation " + std::to_string(tag));
    check_equal(tags.size(), static_cast<std::size_t>(IrOp::RegisterSoftCell) - 1, "every operation is listed");
}

NEURA_TEST(nir, linking_coalesces_shared_definitions_and_preserves_metadata) {
    const auto shared = R"(
        export let Shared = module (
            export let Numeric = class (
                export static const Width: int = 16;
                export let init = func {}
                    or func(value: int) {};
            );
            export let echo = func(x: int) -> int => x
                or func(x: string) -> string => x;
            export let count = func(values: ...int) -> int => values.length;
            export const Counter = singleton ();
        );
    )";
    const auto make_unit = [&](std::string file, std::string_view source) {
        std::vector<ParsedFile> parsed;
        auto main = parse(lex(source, file));
        main.imports.push_back({"Shared", "shared.nra"});
        parsed.push_back(std::move(main));
        parsed.push_back(parse(lex(shared, "shared.nra")));
        return lower(parsed);
    };
    auto first = make_unit("left.nra", "import Shared as shared; let x = new shared.Numeric();");
    auto second = make_unit("right.nra", R"(
        import Shared as shared;
        let Alpha = class ();
        let Beta = class ();
        let y = shared.echo(8);
    )");
    IrProgram merged;
    const Span site{"consumer.nra"};
    const auto left = link_ir(merged, read_nir(write_nir(first), "left.nir"), site);
    const auto right = link_ir(merged, read_nir(write_nir(second), "right.nir"), site);
    require_valid_ir(merged, "after merging test modules");
    const auto find = [](const IrProgram& program, std::string_view name) {
        for (SymbolId id = 0; id < program.symbols.size(); ++id) {
            if (program.symbols[id].name == name) return id;
        }
        return no_symbol;
    };
    for (const auto* name : {"shared.nra", "Shared", "Numeric", "Width", "$class", "Counter", "echo", "count"}) {
        check_equal(left.at(find(first, name)), right.at(find(second, name)), std::string("shared ") + name);
    }
    for (SymbolId id = 0; id < second.symbols.size(); ++id) {
        const auto& before = second.symbols[id];
        const auto& after = merged.symbols[right[id]];
        if (before.overload_group != no_symbol)
            check_equal(after.overload_group, right[before.overload_group], "overload group link");
        if (before.singleton_instance != no_symbol)
            check_equal(after.singleton_instance, right[before.singleton_instance], "singleton instance link");
        check(before.variadic == after.variadic,
              "linking changes function signature metadata");
    }
    check_equal(merged.static_constants.size(), std::size_t{1}, "the shared constant is stored once");
    check_equal(merged.static_constants.front().field, left[find(first, "Width")], "static constant field link");
    check_equal(merged.static_constants.front().value.text, std::string{"16"}, "static constant value");
    check(write_nir(read_nir(write_nir(merged), "merged.nir")) == write_nir(merged),
          "linked metadata must survive a NeuraIR round trip");
}

NEURA_TEST(nir, closure_names_are_local_to_their_lexical_owner) {
    const std::string source = R"(
        let increment: func(int) -> int = func(value: int) -> int => value + 1;
        const calculate = func(seed: int) -> int {
            let outer = func(value: int) -> int {
                let inner = func(delta: int) -> int => seed + value + delta;
                return inner(3);
            };
            return outer(2);
        } or func(seed: string) -> int {
            let length = seed.byte_length;
            let inner = func(value: int) -> int => length + value;
            return inner(5);
        };
    )";
    const std::string prior = R"(
        let double: func(int) -> int = func(value: int) -> int => value * 2;
        const unrelated = func(seed: int) -> int {
            let other = func(value: int) -> int => seed + value;
            return other(1);
        };
    )";
    const auto names = [&](std::string_view text, const char* path) {
        std::vector<ParsedFile> files;
        files.push_back(parse(lex(text, path)));
        auto program = lower(files);
        require_valid_ir(program, "before closure-name serialization");
        program = read_nir(write_nir(program), "closure names");
        std::vector<std::string> result;
        for (const auto& symbol : program.symbols)
            if (symbol.kind == SymbolKind::Class && symbol.name.starts_with(stable_closure_prefix))
                result.push_back(symbol.name);
        return result;
    };
    const auto before = names(source, "/first/closure-fixture.nra");
    const auto after = names(prior + source, "/relocated/subdir/closure-fixture.nra");
    const std::string prefix = "$closure@closure-fixture.nra::";
    const std::vector<std::string> expected{
        prefix + "increment$1", prefix + "calculate$1", prefix + "calculate$1$1", prefix + "calculate#1$1",
    };
    check(before == expected, "overload branches, nested closures and initializers get distinct names");
    check_equal(after.size(), before.size() + 2, "two closures in the preceding owners");
    for (const auto& name : before)
        check(std::ranges::count(after, name) == 1, "preceding owners and source relocation preserve " + name);
    const auto escaped = names(source, "/first/closure fixture %.nra");
    check_equal(escaped.front(), std::string("$closure@closure%20fixture%20%25.nra::increment$1"),
                "source names escape separator bytes");
}

NEURA_TEST(nir, linking_rejects_conflicting_embedded_code) {
    const auto unit = [](std::string_view text, std::string path) {
        std::vector<ParsedFile> files;
        auto source = parse(lex(text, path));
        source.library_path = "std/core/sample.nra";
        files.push_back(std::move(source));
        return lower(files);
    };
    auto trusted = unit("export let Sample = module (export let first = func(values: ...int) -> int => 1;);",
                        "trusted/stdlib/std/core/sample.nra");
    auto embedded = unit("export let Sample = module (export let first = func(values: ...int) -> int => 1;);",
                         "old/stdlib/std/core/sample.nra");
    const Span site{"consumer.nra", 3, 16};
    const auto before = write_nir(trusted);
    link_ir(trusted, embedded, site);
    check(before == write_nir(trusted), "embedded library files must use the installed definitions");
    // A copy without a field the installed file has is another file, whatever
    // the format version of the artifact. (link_ir has no version-dependent
    // leniency to switch on; the strip test below covers the version.)
    for (auto& symbol : embedded.symbols) symbol.variadic = VariadicKind::None;
    try {
        link_ir(trusted, std::move(embedded), site);
        fail("a library function without its variadic parameter was accepted");
    } catch (const Diagnostic& error) {
        check_equal(std::string(error.code()), std::string("E0707"), "a missing variadic marker");
        check(std::string(error.what()).find("the symbol's variadic differs") != std::string::npos, error.what());
        check(before == write_nir(trusted), "failed linkage changed the destination");
    }
    auto conflict = unit("export let Sample = module (export let first = func(values: ...int) -> int => 2;);",
                         "old/stdlib/std/core/sample.nra");
    try {
        link_ir(trusted, std::move(conflict), site);
        fail("the conflicting embedded function was accepted");
    } catch (const Diagnostic& error) {
        check(same(error.span, site, "import site"), "diagnostic should point to the source import");
        check(std::string(error.what()).find("incompatible definitions") != std::string::npos, error.what());
        check(before == write_nir(trusted), "failed linkage changed the destination");
    }
    auto cyclic = unit("export let Sample = module (export let first = func(values: ...int) -> int => 1;);",
                       "old/stdlib/std/core/sample.nra");
    for (SymbolId id = 0; id < cyclic.symbols.size(); ++id) {
        if (cyclic.symbols[id].name == "first") cyclic.symbols[id].overrides = id;
    }
    try {
        link_ir(trusted, std::move(cyclic), site);
        fail("a cyclic override was accepted");
    } catch (const Diagnostic& error) {
        check(std::string(error.what()).find("cyclic owner, base, or override chain") != std::string::npos,
              error.what());
    }
    auto spoofed = unit("let NotStandard = module ();", "trusted/stdlib/std/core/sample.nra");
    spoofed.symbols.front().library_path.clear();
    try {
        link_ir(trusted, std::move(spoofed), site);
        fail("an untrusted file spoofed the installed library path");
    } catch (const Diagnostic& error) {
        check(std::string(error.what()).find("file identity") != std::string::npos, error.what());
    }
}

// ---- NeuraIR 1.10: symbol attributes and deferred initialization ----------
//
// No source construct produces either yet, so these tests attach every
// pre-registered attribute to the declarations of nir-versions/attributes.nra
// and turn two of its locals into deferred `last` bindings, as lowering of
// `last name: T; name = value;` will.

namespace {

SymbolId find_local(const IrProgram& program, SymbolId owner, std::string_view name) {
    for (SymbolId id = 0; id < program.symbols.size(); ++id) {
        const auto& item = program.symbols[id];
        if ((item.kind == SymbolKind::Local || item.kind == SymbolKind::Parameter) && item.owner == owner &&
            item.name == name)
            return id;
    }
    fail("no local or parameter named " + std::string(name));
}

IrNode load_of(const IrProgram& program, SymbolId id, const Span& span) {
    IrNode node{};
    node.op = IrOp::Load;
    node.type = program.symbols[id].type;
    node.span = span;
    node.symbol = id;
    return node;
}

// Rewrites `let name = value;` in `region` to a deferred declaration followed
// by `name = value;`.
bool defer_in(const IrProgram& program, std::vector<IrNode>& region, SymbolId local) {
    for (std::size_t i = 0; i < region.size(); ++i) {
        auto& node = region[i];
        if (node.op == IrOp::Initialize && node.symbol == local && node.operands.size() == 1) {
            IrNode store{};
            store.op = IrOp::Store;
            store.type = node.type;
            store.span = node.span;
            store.operands.push_back(load_of(program, local, node.span));
            store.operands.push_back(std::move(node.operands.front()));
            node.operands.clear();
            region.insert(region.begin() + static_cast<std::ptrdiff_t>(i) + 1, std::move(store));
            return true;
        }
        for (auto* nested : {&node.body, &node.alternative}) {
            if (defer_in(program, *nested, local)) return true;
        }
    }
    return false;
}

// Removes the first store to `local` in `region`, at any depth.
bool remove_store(std::vector<IrNode>& region, SymbolId local) {
    for (auto it = region.begin(); it != region.end(); ++it) {
        if (it->op == IrOp::Store && it->operands.front().op == IrOp::Load && it->operands.front().symbol == local) {
            region.erase(it);
            return true;
        }
        for (auto* nested : {&it->body, &it->alternative}) {
            if (remove_store(*nested, local)) return true;
        }
    }
    return false;
}

struct Attributed {
    IrProgram program;
    SymbolId point, x, get_x, set_x, box, value, peek, checksum, sum_to, main, step, point_local, parameter;
};

const std::string attributed_output = "x = 4\nbox = 7\nsum_to(10) = 55\n";

Attributed attributed_fixture(const Environment& environment, bool attributes = true, bool deferred = true) {
    Attributed a;
    a.program = lower_files({backend_dir(environment) / "nir-versions" / "attributes.nra"});
    auto& p = a.program;
    a.point = find_symbol(p, "Attributes.Point");
    a.x = find_symbol(p, "Attributes.Point.x");
    a.get_x = find_symbol(p, "Attributes.Point.get_x");
    a.set_x = find_symbol(p, "Attributes.Point.set_x");
    a.box = find_symbol(p, "Attributes.Box");
    a.value = find_symbol(p, "Attributes.Box.value");
    a.peek = find_symbol(p, "Attributes.Box.peek");
    a.checksum = find_symbol(p, "Attributes.checksum");
    a.sum_to = find_symbol(p, "Attributes.sum_to");
    a.main = find_symbol(p, "Attributes.main");
    a.step = find_local(p, a.sum_to, "step");
    a.point_local = find_local(p, a.main, "point");
    a.parameter = find_local(p, a.checksum, "value");
    auto& s = p.symbols;
    if (attributes) {
        const Span tag_span{s[a.point].span.file, 7, 5, 120, 11};
        add_attribute(s[a.point], AttributeId::Tag,
                      tag_payload(1, "Deprecated", {{"as_of", attribute_text("0.2.0")}, {"", attribute_bool(true)}},
                                  tag_span));
        add_attribute(s[a.point], AttributeId::Tag,
                      tag_payload(12, "Since", {{"", attribute_unsigned(2)}, {"delta", attribute_signed(-5)}}, tag_span));
        set_attribute(s[a.point], AttributeId::ClassAnonymous,
                      anonymous_class_payload(true, "class(x: int32)", s[a.point].span));
        set_attribute(s[a.point], AttributeId::ClassShareable, attribute_bool(true));
        set_attribute(s[a.x], AttributeId::AccessorGet, attribute_symbol(a.get_x));
        set_attribute(s[a.x], AttributeId::AccessorSet, attribute_symbol(a.set_x));
        set_attribute(s[a.x], AttributeId::BindingLast, attribute_bool(false));
        set_attribute(s[a.get_x], AttributeId::AccessorOf, accessor_of_payload(a.x, AccessorKind::Get));
        set_attribute(s[a.get_x], AttributeId::InlineDirective,
                      attribute_unsigned(static_cast<std::uint64_t>(InlineDirective::Always)));
        set_attribute(s[a.set_x], AttributeId::AccessorOf, accessor_of_payload(a.x, AccessorKind::Set));
        set_attribute(s[a.set_x], AttributeId::Synchronized, attribute_bool(true));
        // peek is never called, so specialization copies it only for the link.
        set_attribute(s[a.value], AttributeId::AccessorGet, attribute_symbol(a.peek));
        set_attribute(s[a.peek], AttributeId::AccessorOf, accessor_of_payload(a.value, AccessorKind::Get));
        set_attribute(s[a.checksum], AttributeId::KernelBinding, kernel_binding_payload("neura.test.checksum", 1));
        set_attribute(s[a.checksum], AttributeId::InlineDirective,
                      attribute_unsigned(static_cast<std::uint64_t>(InlineDirective::Never)));
        add_attribute(s[a.parameter], AttributeId::Tag, tag_payload(3, "Hidden", {}, s[a.parameter].span));
        // A host binding of the linked standard library carries a contract.
        const auto binding = std::ranges::find_if(s, [](const IrSymbol& item) {
            return item.kind == SymbolKind::Function && item.host_binding && !item.has_body &&
                   !has_attribute(item, AttributeId::KernelBinding);
        });
        check(binding != s.end(), "the linked program has a host binding");
        set_attribute(*binding, AttributeId::HostEffects,
                      host_effects_payload({.allocates = true, .traps = true, .scheduler = false, .retains = false}));
        // Defaults (docs/design/Calls030.md): a literal on sum_to's limit, and
        // a variant on the first enum parameter of the linked library whose
        // enum has a variant without payload.
        const auto limit = find_local(p, a.sum_to, "limit");
        set_attribute(s[limit], AttributeId::ParameterDefault,
                      attribute_list({attribute_unsigned(1), attribute_signed(10)}));
        bool variant_default = false;
        for (SymbolId id = 0; id < s.size() && !variant_default; ++id) {
            if (s[id].kind != SymbolKind::Parameter || s[id].type.kind != TypeKind::Enum) continue;
            const auto owner = s[id].owner;
            if (owner == no_symbol || s[owner].kind != SymbolKind::Function || s[owner].variadic != VariadicKind::None)
                continue;
            for (SymbolId variant = 0; variant < s.size(); ++variant) {
                if (s[variant].kind != SymbolKind::Variant || s[variant].owner != s[id].type.symbol ||
                    !s[variant].payload_types.empty())
                    continue;
                set_attribute(s[id], AttributeId::ParameterDefaultVariant, attribute_symbol(variant));
                variant_default = true;
                break;
            }
        }
        check(variant_default, "the linked program has an enum parameter for a variant default");
        set_attribute(s[a.sum_to], AttributeId::FunctionExtension, attribute_bool(true));
        // An HTML factory names the string constant that holds its descriptor.
        set_attribute(s[a.sum_to], AttributeId::UiFactory, attribute_symbol(find_symbol(p, "Attributes.SumLabel")));
    }
    if (deferred) {
        for (const auto local : {a.step, a.point_local}) {
            set_attribute(s[local], AttributeId::BindingLast, attribute_bool(true));
            s[local].constant = true;
        }
        check(defer_in(p, body_of(p, "Attributes.sum_to"), a.step), "step is declared in sum_to");
        check(defer_in(p, body_of(p, "Attributes.main"), a.point_local), "point is declared in main");
    }
    return a;
}

std::vector<std::uint8_t> image_bytes(IrProgram program) {
    return nvr::encode(backend::build(std::move(program)).image);
}

Captured run_program(IrProgram program, bool optimize = true) {
    backend::BuildOptions options;
    options.optimize = optimize;
    return run_captured(nvr::load(nvr::encode(backend::build(std::move(program), options).image)));
}

void expect_issue(const IrProgram& program, std::string_view fragment,
                  std::source_location where = std::source_location::current()) {
    const auto issues = verify_ir(program);
    std::string found;
    for (const auto& issue : issues) {
        if (issue.message.find(fragment) != std::string::npos) return;
        found += "\n  " + issue.message;
    }
    fail("expected a verifier issue containing '" + std::string(fragment) + "', found:" + found, where);
}

// One function symbol and nothing else: the smallest file that can carry
// attributes, for byte-level corruption checks.
IrProgram attributed_function(std::vector<IrAttribute> attributes) {
    IrProgram program;
    program.symbols.push_back(IrSymbol{SymbolKind::Function, "f", {}, no_symbol, no_symbol, no_symbol, {}, {}, {}, {},
                                       false, false, false, false});
    program.symbols.front().attributes = std::move(attributes);
    return program;
}

} // namespace

NEURA_TEST(nir, attribute_registry_matches_its_documentation) {
    struct Row {
        AttributeId id;
        std::uint16_t number;
        std::string_view name;
        std::uint32_t kinds;
        bool repeats;
        std::string_view schema;
    };
    // The table of docs/NirFormat.md, Revision 1.10.
    const std::vector<Row> rows{
        {AttributeId::Tag, 1, "tag", on_declarations, true, "[u65535 t *[t a] p]"},
        {AttributeId::AccessorGet, 2, "accessor.get", on_field, false, "s"},
        {AttributeId::AccessorSet, 3, "accessor.set", on_field, false, "s"},
        {AttributeId::AccessorOf, 4, "accessor.of", on_function, false, "[s u1]"},
        {AttributeId::BindingLast, 5, "binding.last", on_local | on_field, false, "b"},
        {AttributeId::ClassAnonymous, 6, "class.anonymous", on_class, false, "[b t p]"},
        {AttributeId::KernelBinding, 7, "kernel.binding", on_function, false, "[t u4294967295]"},
        {AttributeId::InlineDirective, 8, "inline.directive", on_function, false, "u2"},
        {AttributeId::Synchronized, 9, "synchronized", on_function, false, "b"},
        {AttributeId::ClassShareable, 10, "class.shareable", on_class, false, "b"},
        {AttributeId::HostEffects, 11, "host.effects", on_function, false, "[b b b b]"},
        {AttributeId::ParameterDefault, 12, "parameter.default", on_parameter, false, "[u5 a]"},
        {AttributeId::ParameterDefaultVariant, 13, "parameter.default.variant", on_parameter, false, "s"},
        {AttributeId::FunctionExtension, 14, "function.extension", on_function, false, "b"},
        {AttributeId::HookGet, 15, "hook.get", on_class, false, "s"},
        {AttributeId::HookSet, 16, "hook.set", on_class, false, "s"},
        {AttributeId::HookOf, 17, "hook.of", on_function, false, "[s u1]"},
        // docs/design/Records030.md.
        {AttributeId::ClassRecord, 18, "class.record", on_class, false, "s"},
        {AttributeId::PropertyRequirement, 19, "property.requirement", on_function, false, "[t u1]"},
        {AttributeId::AccessorVirtual, 20, "accessor.virtual", on_function, false, "b"},
        {AttributeId::StaticImplements, 21, "static.implements", on_function, true, "[s y]"},
        {AttributeId::Generated, 22, "generated", on_function | on_class | symbol_kind_bit(SymbolKind::Module), false,
         "[t p]"},
        {AttributeId::GeneratorResume, 23, "generator.resume", on_function, false, "s"},
        {AttributeId::UiFactory, 32, "ui.factory", on_function, false, "s"},
        {AttributeId::FieldDefault, 33, "field.default", on_field, false, "b"},
        // Types.md, Records: a `mut` method's borrow box.
        {AttributeId::FunctionMut, 34, "function.mut", on_function, false, "y"},
        {AttributeId::ModuleRequirement, 35, "module.requirement",
         symbol_kind_bit(SymbolKind::Global) | symbol_kind_bit(SymbolKind::Alias), false, "b"},
        {AttributeId::PublicType, 36, "module.public_type", on_declarations, false, "y"},
        {AttributeId::ComptimeValue, 37, "comptime.value", symbol_kind_bit(SymbolKind::Global), false, "s"},
        {AttributeId::ComptimeOnly, 38, "comptime.only", on_function, false, "b"},
        {AttributeId::ComptimeTemplate, 39, "comptime.template", on_declarations, false, "t"},
        {AttributeId::ComptimeTypes, 40, "comptime.types", on_function, false, "*y"},
        {AttributeId::ComptimeSnapshot, 41, "comptime.snapshot", symbol_kind_bit(SymbolKind::Global), false,
         "*[t y *s *y u]"},
        {AttributeId::ComptimeInstance, 42, "comptime.instance",
         on_class | symbol_kind_bit(SymbolKind::Interface) | symbol_kind_bit(SymbolKind::Enum), false, "[s *[y *s]]"},
        // FullStack.md, The sql island: NeuraIR 1.27.
        {AttributeId::SqlWrite, 43, "sql.write", on_function, false, "p"},
        {AttributeId::SqlSchema, 44, "sql.schema", symbol_kind_bit(SymbolKind::File), true, "[t t]"},
        {AttributeId::Comptime, 50, "module.comptime", symbol_kind_bit(SymbolKind::Global), false, "b"},
        {AttributeId::ContractDigest, 51, "module.digest", symbol_kind_bit(SymbolKind::Module), false, "t"},
        {AttributeId::PublicPayload, 52, "module.public_payload", symbol_kind_bit(SymbolKind::Variant), false, "*y"},
    };
    check_equal(attribute_registry().size(), rows.size(), "registered attributes");
    for (const auto& row : rows) {
        const auto* info = find_attribute_info(row.number);
        check(info != nullptr && info->id == row.id && info->name == row.name && info->kinds == row.kinds &&
                  info->repeats == row.repeats && info->schema == row.schema,
              std::string(row.name) + " differs from the documented registry");
    }
    check(find_attribute_info(0) == nullptr && find_attribute_info(24) == nullptr, "ids 0 and 24 are unregistered");
    check((on_declarations & symbol_kind_bit(SymbolKind::File)) == 0, "files carry no tags");

    // Schemas accept the payloads of the helpers and reject other shapes.
    check(!schema_problem("[u65535 t *[t a] p]", tag_payload(65535, "T", {{"", attribute_signed(-1)}}, {})),
          "a tag payload matches its schema");
    check(!schema_problem("[b t p]", anonymous_class_payload(false, "", {})), "an anonymous class payload matches");
    check(!schema_problem("[t u4294967295]", kernel_binding_payload("k", 4294967295U)), "a kernel payload matches");
    const auto problem = [](std::string_view schema, const IrAttributeValue& value) {
        return schema_problem(schema, value).value_or("");
    };
    check_equal(problem("u2", attribute_unsigned(3)), std::string("the payload is 3, above its maximum 2"), "range");
    check_equal(problem("b", attribute_text("x")), std::string("the payload is a text, expected bool"), "kind");
    check_equal(problem("[s u1]", attribute_list({attribute_symbol(1)})),
                std::string("the payload has 1 item(s), expected more"), "record length");
    check_equal(problem("*[t a]", attribute_list({attribute_list({attribute_text(""), attribute_type({})})})),
                std::string("the payload item 1 item 2 is a type, expected literal"), "nested literal");
    check_equal(problem("s", attribute_symbol(no_symbol)), std::string("the payload is an absent symbol reference"),
                "absent symbol");
    check(problem("q", attribute_bool(true)).starts_with("invalid attribute schema"), "unknown schema letter");
}

NEURA_TEST(nir, records_attributes_and_conformance_calls_round_trip) {
    // docs/design/Records030.md: lowering attaches every attribute of the
    // milestone, a conformance call makes the file nir_records_minor, and the
    // program reads back equal, rewrites to the same bytes, and builds the
    // image of its source.
    const auto source = backend_dir(environment) / "nir-versions" / "records.nra";
    const auto program = lower_files({source});
    const auto issues = verify_ir(program);
    check(issues.empty(), issues.empty() ? "" : issues.front().message);
    for (const auto id : {AttributeId::ClassRecord, AttributeId::PropertyRequirement, AttributeId::AccessorVirtual,
                          AttributeId::StaticImplements, AttributeId::Generated}) {
        check(std::ranges::any_of(program.symbols, [&](const IrSymbol& item) { return has_attribute(item, id); }),
              std::string(attribute_info(id).name) + " is attached by lowering");
    }
    const auto bytes = write_nir(program);
    check_equal(static_cast<int>(bytes[6]), expected_minor(program, nir_records_minor), "a conformance call sets the minor");
    std::uint16_t minor = 0;
    const auto read = read_nir(bytes, "records.nir", &minor);
    check_equal(static_cast<int>(minor), expected_minor(program, nir_records_minor), "minor version read");
    mismatch.clear();
    check(same_program(program, read), mismatch);
    check(write_nir(read) == bytes, "rewriting the read program changes its bytes");
    check(printed(read) == printed(program), "listing differs after the round trip");
    check(image_bytes(read) == image_bytes(program), "the image from the read program differs");
    // Without the conformance call the same attributes need only 1.10.
    auto plain = program;
    for (auto& body : plain.bodies) {
        if (plain.symbols[body.owner].name == "twice") body.instructions.clear();
    }
    check_equal(static_cast<int>(write_nir(plain)[6]), expected_minor(plain, 10), "attributes alone are 1.10");
}

NEURA_TEST(nir, symbol_attributes_and_deferred_initialization_round_trip_in_1_10) {
    const auto fixture = attributed_fixture(environment);
    const auto& program = fixture.program;
    const auto issues = verify_ir(program);
    check(issues.empty(), issues.empty() ? "" : issues.front().message);
    // Later milestones exercise their own attributes: class hooks and
    // records here, and generator.resume, which needs NeuraIR 1.14
    // (docs/design/Lifetime030.md), in the lifetime programs.
    for (const auto& info : attribute_registry()) {
        if (static_cast<std::uint16_t>(info.id) >= static_cast<std::uint16_t>(AttributeId::HookGet)) continue;
        check(std::ranges::any_of(program.symbols, [&](const IrSymbol& item) { return has_attribute(item, info.id); }),
              std::string(info.name) + " is not attached by the fixture");
    }
    const auto bytes = write_nir(program);
    check_equal(static_cast<int>(bytes[6]), expected_minor(program, 10), "an attributed program is NeuraIR 1.10");
    std::uint16_t minor = 0;
    const auto read = read_nir(bytes, "attributes.nir", &minor);
    check_equal(static_cast<int>(minor), expected_minor(program, 10), "minor version read");
    mismatch.clear();
    check(same_program(program, read), mismatch);
    check(write_nir(read) == bytes, "rewriting the read program changes its bytes");
    check(printed(read) == printed(program), "listing differs after the round trip");
    check_equal(find_attributes(read.symbols[fixture.point], AttributeId::Tag).size(), std::size_t{2},
                "repeated tags keep their count");
    check(find_attributes(read.symbols[fixture.point], AttributeId::Tag)[1]->value.items[1].text == "Since",
          "tags keep their order");
    check(deferred_binding(read.symbols[fixture.step]) && last_binding(read.symbols[fixture.x]) == false,
          "binding.last keeps its deferred flag");
    check(inline_directive(read.symbols[fixture.checksum]) == InlineDirective::Never &&
              inline_directive(read.symbols[fixture.sum_to]) == InlineDirective::Auto,
          "inline directives read back");

    // The listing names each attribute and marks the deferred declarations.
    const auto listing = printed(read);
    const auto id = [](SymbolId symbol) { return "%" + std::to_string(symbol); };
    for (const auto& fragment : {
             " @accessor.get(" + id(fixture.get_x) + ") @accessor.set(" + id(fixture.set_x) + ") @binding.last(false)",
             " @accessor.of([" + id(fixture.x) + ", 0u]) @inline.directive(1u)",
             std::string(" @tag([1u, \"Deprecated\", [[\"as_of\", \"0.2.0\"], [\"\", true]], span("),
             std::string("[[\"\", 2u], [\"delta\", -5i]]"),
             std::string(" @kernel.binding([\"neura.test.checksum\", 1u]) @inline.directive(2u)"),
             std::string(" @synchronized(true)"), std::string(" @class.shareable(true)"),
             std::string(" @class.anonymous([true, \"class(x: int32)\", span("),
             "initialize " + id(fixture.step) + " deferred : void"}) {
        check(listing.find(fragment) != std::string::npos, "the listing lacks: " + fragment);
    }

    // Each half alone also needs 1.10.
    {
        const auto attributes_only = attributed_fixture(environment, true, false).program;
        check_equal(static_cast<int>(write_nir(attributes_only)[6]), expected_minor(attributes_only, 10),
                    "attributes alone make a file 1.10");
        const auto deferred_only = attributed_fixture(environment, false, true).program;
        check_equal(static_cast<int>(write_nir(deferred_only)[6]), expected_minor(deferred_only, 10),
                    "deferred initialization alone makes a file 1.10");
    }
    const auto plain = without_attributes(attributed_fixture(environment, false, false).program);
    const auto plain_minor = static_cast<int>(write_nir(plain)[6]);
    const auto unrelated_minor = expected_minor(plain, 0);
    if (unrelated_minor != 0) {
        check_equal(plain_minor, unrelated_minor, "the fixture without either uses only its other features");
    } else {
        check(plain_minor < 10, "the fixture without either keeps an earlier version");
    }
}

NEURA_TEST(nir, attributed_programs_build_the_same_image_from_nir) {
    auto fixture = attributed_fixture(environment);
    const auto direct = image_bytes(fixture.program);
    const auto routed = image_bytes(read_nir(write_nir(fixture.program), "attributes.nir"));
    check(direct == routed, "the source and .nir routes emit different images");
    // Attributes describe declarations. The only one that reaches the image
    // is a getter's, as the optional GETR section that tools read
    // (docs/runtime/NVR.md, Getter reads); no other byte changes.
    auto attributed = backend::build(attributed_fixture(environment, true, false).program).image;
    check(nvr::decode_getter_reads(attributed).has_value(), "the getter's field is recorded for tools");
    std::erase_if(attributed.other_sections,
                  [](const nvr::RawSection& section) { return section.tag == nvr::getter_reads_tag; });
    check(nvr::encode(attributed) == image_bytes(attributed_fixture(environment, false, false).program),
          "attributes changed the image outside the getter reads section");
    // Deferred declarations run like the declarations they replace, with and
    // without optimization.
    for (const bool optimize : {true, false}) {
        const auto run = run_program(attributed_fixture(environment).program, optimize);
        check(run.result.completed, "the deferred program trapped: " + run.result.trap.detail);
        check_equal(run.output, attributed_output, "output with deferred bindings");
    }
}

NEURA_TEST(nir, deferred_bindings_trap_when_read_before_their_store) {
    // The verifier checks structure only. Definite assignment is the
    // frontend's job, and the runtime traps on a read that slips through.
    auto fixture = attributed_fixture(environment, false, true);
    check(remove_store(body_of(fixture.program, "Attributes.sum_to"), fixture.step), "step has a store");
    check(verify_ir(fixture.program).empty(), "the verifier does not track definite assignment");
    for (const bool optimize : {true, false}) {
        const auto run = run_program(fixture.program, optimize);
        check(!run.result.completed && run.result.trap.kind == nvm::TrapKind::UninitializedSlot,
              "expected an uninitialized slot trap, got: " + run.output);
        check_equal(run.output, std::string("x = 4\nbox = 7\n"), "output before the trap");
    }
}

NEURA_TEST(nir, deferred_tuple_locals_trap_on_every_word_read_before_their_store) {
    // A tuple local is one slot for each word, and a deferred declaration only creates them. Reading one word, the
    // other, or the whole tuple before the first store traps, as the one slot of a scalar did.
    const std::array<std::string, 3> functions{"first", "second", "whole"};
    for (std::size_t which = 0; which < functions.size(); ++which) {
        for (const bool optimize : {true, false}) {
            auto program = lower_files({backend_dir(environment) / "nir-versions" / "tuple-deferred.nra"});
            const auto owner = find_symbol(program, "Deferred." + functions[which]);
            const auto pair = find_local(program, owner, "pair");
            set_attribute(program.symbols[pair], AttributeId::BindingLast, attribute_bool(true));
            program.symbols[pair].constant = true;
            check(defer_in(program, body_of(program, "Deferred." + functions[which]), pair), "pair is declared");
            check(remove_store(body_of(program, "Deferred." + functions[which]), pair), "pair has a store");
            check(verify_ir(program).empty(), "the verifier does not track definite assignment");
            backend::BuildOptions options;
            options.optimize = optimize;
            const auto image = nvr::load(nvr::encode(backend::build(std::move(program), options).image));
            const auto run = run_captured(image, {}, std::nullopt, std::vector<std::string>(which, "x"));
            check(!run.result.completed && run.result.trap.kind == nvm::TrapKind::UninitializedSlot,
                  functions[which] + ": expected an uninitialized slot trap, got: " + run.output);
            check_equal(run.output, std::string("start\n"), functions[which] + ": output before the trap");
        }
    }
}

NEURA_TEST(nir, verifier_checks_attributes_and_deferred_initialization) {
    const auto base = attributed_fixture(environment);
    check(verify_ir(base.program).empty(), "the fixture verifies");
    auto program = base.program;
    // A deferred declaration needs binding.last with deferred set.
    remove_attributes(program.symbols[base.step], AttributeId::BindingLast);
    expect_issue(program, "needs binding.last with deferred set");
    program = base.program;
    set_attribute(program.symbols[base.step], AttributeId::BindingLast, attribute_bool(false));
    expect_issue(program, "needs binding.last with deferred set");
    // A deferred binding has no value at its declaration.
    program = attributed_fixture(environment, false, false).program;
    set_attribute(program.symbols[base.step], AttributeId::BindingLast, attribute_bool(true));
    expect_issue(program, "is deferred but initialized with a value");
    // Only a local is declared without a value; a deferred field has no
    // initialization at all.
    program = base.program;
    for (auto& body : program.bodies) {
        if (body.owner != base.point) continue;
        for (auto& instruction : body.instructions)
            if (instruction.op == IrOp::Initialize && instruction.symbol == base.x) instruction.operands.clear();
    }
    set_attribute(program.symbols[base.x], AttributeId::BindingLast, attribute_bool(true));
    expect_issue(program, "a deferred initialization declares only a local");
    // A constant binding without the deferred flag still rejects stores.
    program = attributed_fixture(environment, false, false).program;
    program.symbols[base.step].constant = true;
    check(defer_in(program, body_of(program, "Attributes.sum_to"), base.step), "step is declared in sum_to");
    program.symbols[base.step].attributes = {{AttributeId::BindingLast, attribute_bool(false)}};
    expect_issue(program, "store writes to const");

    // A default's literal is a value of its parameter's type, and belongs
    // to a function without a variadic parameter.
    program = base.program;
    const auto limit = find_local(program, base.sum_to, "limit");
    set_attribute(program.symbols[limit], AttributeId::ParameterDefault,
                  attribute_list({attribute_unsigned(4), attribute_text("ten")}));
    expect_issue(program, "is not a value of int32");
    program = base.program;
    set_attribute(program.symbols[limit], AttributeId::ParameterDefault,
                  attribute_list({attribute_unsigned(1), attribute_signed(std::int64_t{1} << 40)}));
    expect_issue(program, "is not a value of int32");
    program = base.program;
    set_attribute(program.symbols[limit], AttributeId::ParameterDefaultVariant, attribute_symbol(base.point));
    expect_issue(program, "is not a variant without payload of its type");
    program = base.program;
    program.symbols[base.sum_to].variadic = VariadicKind::Typed;
    expect_issue(program, "belongs to a parameter of a function without a variadic parameter");
    // An extension function has a receiver parameter.
    program = base.program;
    set_attribute(program.symbols[base.main], AttributeId::FunctionExtension, attribute_bool(true));
    program.symbols[base.main].parameters.clear();
    expect_issue(program, "an extension function needs a receiver parameter");

    // Registry rules.
    program = base.program;
    set_attribute(program.symbols[base.checksum], AttributeId::BindingLast, attribute_bool(true));
    expect_issue(program, "attribute binding.last is not allowed on this kind of symbol");
    program = base.program;
    add_attribute(program.symbols[base.checksum], AttributeId::InlineDirective, attribute_unsigned(0));
    expect_issue(program, "attribute inline.directive is repeated");
    program = base.program;
    set_attribute(program.symbols[base.checksum], AttributeId::InlineDirective, attribute_text("always"));
    expect_issue(program, "attribute inline.directive: the payload is a text, expected unsigned integer");
    program = base.program;
    program.symbols[base.checksum].attributes.push_back({static_cast<AttributeId>(999), attribute_bool(true)});
    expect_issue(program, "unknown symbol attribute 999");
    program = base.program;
    set_attribute(program.symbols[base.x], AttributeId::AccessorGet, attribute_symbol(program.symbols.size() + 4));
    expect_issue(program, "refers to missing symbol");
    // Links between a field and its accessors.
    program = base.program;
    set_attribute(program.symbols[base.x], AttributeId::AccessorGet, attribute_symbol(base.set_x));
    expect_issue(program, "as an accessor that does not serve it");
    program = base.program;
    remove_attributes(program.symbols[base.x], AttributeId::AccessorSet);
    expect_issue(program, "which does not name it");
    program = base.program;
    set_attribute(program.symbols[base.checksum], AttributeId::Synchronized, attribute_bool(true));
    expect_issue(program, "synchronized marks a method of a class");
    program = base.program;
    set_attribute(program.symbols[base.checksum], AttributeId::KernelBinding, kernel_binding_payload("", 1));
    expect_issue(program, "needs a kernel name");
}

NEURA_TEST(nir, specialization_links_the_accessors_of_generic_instances) {
    auto fixture = attributed_fixture(environment);
    auto& program = fixture.program;
    materialize_reference_storage(program);
    specialize(program);
    const auto issues = verify_ir(program);
    check(issues.empty(), issues.empty() ? "" : issues.front().message);
    const auto instance = std::ranges::find_if(program.symbols, [](const IrSymbol& item) {
        return item.kind == SymbolKind::Class && item.name == "Box<int32>";
    });
    check(instance != program.symbols.end(), "Box<int32> is instantiated");
    const auto instance_id = static_cast<SymbolId>(instance - program.symbols.begin());
    const auto member = [&](std::string_view name) {
        for (SymbolId id = 0; id < program.symbols.size(); ++id)
            if (program.symbols[id].owner == instance_id && program.symbols[id].name == name) return id;
        fail("Box<int32> has no member " + std::string(name));
    };
    const auto value = member("value");
    const auto peek = member("peek");
    const auto* get = find_attribute(program.symbols[value], AttributeId::AccessorGet);
    check(get && get->value.symbol == peek, "the instance field names the instance's accessor");
    const auto* of = find_attribute(program.symbols[peek], AttributeId::AccessorOf);
    check(of && of->value.items[0].symbol == value, "the instance accessor names the instance field");
    check(deferred_binding(program.symbols[fixture.step]), "the local keeps binding.last");
}

NEURA_TEST(nir, linking_remaps_attribute_references) {
    const auto fixture = attributed_fixture(environment);
    // Something first, so that the module's own symbols move.
    IrProgram merged = lower_files({backend_dir(environment) / "nir-versions" / "loops.nra"});
    const Span site{"consumer.nra"};
    const auto mapping = link_ir(merged, read_nir(write_nir(fixture.program), "attributes.nir"), site);
    require_valid_ir(merged, "after linking an attributed module");
    check(mapping[fixture.x] != fixture.x, "the linked module's symbols moved");
    const auto& x = merged.symbols[mapping[fixture.x]];
    check(find_attribute(x, AttributeId::AccessorGet)->value.symbol == mapping[fixture.get_x],
          "accessor.get follows the getter");
    check(find_attribute(merged.symbols[mapping[fixture.set_x]], AttributeId::AccessorOf)->value.items[0].symbol ==
              mapping[fixture.x],
          "accessor.of follows the field");
    // The same module again coalesces, since its attributes are equal. Its
    // library files carry the import lowering generates for a module it
    // reaches by path (`$concurrent`), which is not paired but must not be
    // added a second time.
    check(std::ranges::any_of(fixture.program.symbols, [](const IrSymbol& symbol) {
              return symbol.kind == SymbolKind::Import && symbol.name == "$concurrent";
          }),
          "the fixture has a generated dependency");
    const auto before = write_nir(merged);
    const auto again = link_ir(merged, read_nir(write_nir(fixture.program), "attributes.nir"), site);
    check(again == mapping && write_nir(merged) == before, "linking the module twice adds nothing");
    // A copy whose attributes differ is a conflicting definition.
    auto changed = fixture.program;
    set_attribute(changed.symbols[fixture.checksum], AttributeId::InlineDirective, attribute_unsigned(1));
    try {
        link_ir(merged, std::move(changed), site);
        fail("a definition with different attributes was coalesced");
    } catch (const Diagnostic& error) {
        check(std::string(error.what()).find("incompatible definitions") != std::string::npos, error.what());
    }
}

NEURA_TEST(nir, attribute_files_are_rejected_when_malformed) {
    const auto valid = attributed_function(
        {{AttributeId::KernelBinding, kernel_binding_payload("neura.test", 2)},
         {AttributeId::Tag, tag_payload(4, "Pure", {{"", attribute_signed(-3)}}, {})},
         {AttributeId::InlineDirective, attribute_unsigned(1)}});
    const auto bytes = write_nir(valid);
    check_equal(static_cast<int>(bytes[6]), 10, "an attributed function is NeuraIR 1.10");
    mismatch.clear();
    check(same_program(read_nir(bytes, "valid"), valid), mismatch);
    // A truncated attribute list.
    for (std::size_t size = 0; size < bytes.size(); ++size) {
        try {
            read_nir(std::vector<std::uint8_t>(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(size)), "x");
            fail("a " + std::to_string(size) + "-byte prefix was accepted");
        } catch (const NirError&) {
        }
    }
    // A 1.9 header on a file with attributes.
    auto older = bytes;
    older[6] = 9;
    expect_nir_error(older, "symbol attributes require NeuraIR format 1.10");

    // Registry rules, with the bytes the writer produces.
    expect_nir_error(write_nir(attributed_function({{static_cast<AttributeId>(999), attribute_bool(true)}})),
                     "unknown symbol attribute 999");
    expect_nir_error(write_nir(attributed_function({{AttributeId::InlineDirective, attribute_text("never")}})),
                     "attribute inline.directive: the payload is a text, expected unsigned integer");
    expect_nir_error(write_nir(attributed_function({{AttributeId::InlineDirective, attribute_unsigned(3)}})),
                     "the payload is 3, above its maximum 2");
    expect_nir_error(write_nir(attributed_function({{AttributeId::BindingLast, attribute_bool(true)}})),
                     "attribute binding.last is not allowed on this kind of symbol");
    expect_nir_error(write_nir(attributed_function({{AttributeId::Synchronized, attribute_bool(true)},
                                                    {AttributeId::Synchronized, attribute_bool(true)}})),
                     "attribute synchronized is repeated");
    // A type decodes, then fails the tag's literal schema.
    expect_nir_error(
        write_nir(attributed_function(
            {{AttributeId::Tag, tag_payload(4, "Pure", {{"", attribute_type({TypeKind::Bool, "bool", no_symbol, {}})}}, {})}})),
        "item 3 item 1 item 2 is a type, expected literal");
    // Symbol payloads are references into the table.
    auto field = attributed_function({});
    field.symbols.front().kind = SymbolKind::Field;
    field.symbols.front().attributes = {{AttributeId::AccessorGet, attribute_symbol(no_symbol)}};
    expect_nir_error(write_nir(field), "missing symbol reference");
    field.symbols.front().attributes = {{AttributeId::AccessorGet, attribute_symbol(7)}};
    expect_nir_error(write_nir(field), "symbol reference 7 is out of range");

    // Value bytes: one local with binding.last(true) ends in its value kind
    // and bool, then the empty body and constant vectors and the native flag.
    auto local = attributed_function({{AttributeId::BindingLast, attribute_bool(true)}});
    local.symbols.front().kind = SymbolKind::Local;
    auto value_bytes = write_nir(local);
    const auto bool_byte = value_bytes.size() - 10;
    check_equal(static_cast<int>(value_bytes[bool_byte]), 1, "the bool payload byte");
    check_equal(static_cast<int>(value_bytes[bool_byte - 1]), static_cast<int>(AttributeValueKind::Bool),
                "the value kind byte");
    value_bytes[bool_byte] = 2;
    expect_nir_error(value_bytes, "invalid attribute bool 2");
    value_bytes[bool_byte] = 1;
    value_bytes[bool_byte - 1] = 8;
    expect_nir_error(value_bytes, "invalid attribute value tag 8");
    value_bytes[bool_byte - 1] = static_cast<std::uint8_t>(AttributeValueKind::Unsigned);
    expect_nir_error(value_bytes, "attribute binding.last: the payload is an unsigned integer, expected bool");

    // Deferred initialization is a 1.10 feature too.
    IrProgram deferred;
    deferred.symbols.push_back(IrSymbol{SymbolKind::Function, "f", {}, no_symbol, no_symbol, no_symbol, {}, {}, {},
                                        {}, false, false, false, true});
    IrNode declaration{};
    declaration.op = IrOp::Initialize;
    deferred.bodies.push_back({0, {declaration}});
    auto deferred_bytes = write_nir(deferred);
    check_equal(static_cast<int>(deferred_bytes[6]), 10, "a deferred initialization is NeuraIR 1.10");
    check(is_deferred_initialize(read_nir(deferred_bytes, "deferred").bodies.front().instructions.front()),
          "a deferred initialization reads back");
    deferred_bytes[6] = 9;
    expect_nir_error(deferred_bytes, "deferred initialization requires NeuraIR format 1.10");
}


namespace {

// The first node of `op` in a region, depth first.
IrNode* find_node(std::vector<IrNode>& region, IrOp op) {
    for (auto& node : region) {
        if (node.op == op) return &node;
        for (auto* nested : {&node.operands, &node.body, &node.alternative})
            if (auto* found = find_node(*nested, op)) return found;
    }
    return nullptr;
}

} // namespace

NEURA_TEST(nir, any_round_trips_as_version_1_12_and_its_unpack_needs_a_tag_test) {
    // docs/design/Matching030.md, "Lowering and artifacts" and edge case 66.
    auto program = lower_files({backend_dir(environment) / "nir-versions" / "any.nra"});
    check(verify_ir(program).empty(), "the any fixture verifies");
    const auto bytes = write_nir(program);
    check_equal(static_cast<int>(bytes[6] | (bytes[7] << 8)), expected_minor(program, nir_any_minor),
                "a program with any is written as NeuraIR 1.12");
    check(write_nir(read_nir(bytes, "any")) == bytes, "any round-trips through .nir");
    auto older = bytes;
    older[6] = 10;
    older[7] = 0;
    expect_nir_error(older, "invalid type kind tag " + std::to_string(static_cast<int>(TypeKind::Any)));

    // An unpack outside the region its tag test selects.
    auto outside = program;
    auto& describe = body_of(outside, "Values.describe");
    auto* unpack = find_node(describe, IrOp::AnyUnpack);
    check(unpack != nullptr, "describe unpacks its subject");
    auto copy = *unpack;
    IrNode discard{};
    discard.op = IrOp::Discard;
    discard.span = copy.span;
    discard.operands.push_back(std::move(copy));
    describe.insert(describe.begin() + 1, std::move(discard));
    expect_issue(outside, "is not inside a region selected by a test of its tag");

    // An unpack whose test names another tag.
    auto wrong = program;
    auto& tested = body_of(wrong, "Values.describe");
    auto* found = find_node(tested, IrOp::AnyUnpack);
    found->type = IrType{TypeKind::Float, "float64", no_symbol, {}};
    expect_issue(wrong, "is not inside a region selected by a test of its tag 13");

    // The tested local is a deferred `last` binding. It receives its value
    // by stores, which the verifier does not count, so a store between the
    // test and the unpack could replace the value the test saw (an object
    // tested, then an integer stored, then unpacked as the object): a test
    // of such a local selects nothing. Here the match's copy of its subject
    // becomes one, declared and then stored once.
    auto deferred = program;
    auto& stored = body_of(deferred, "Values.describe");
    const auto* tested_unpack = find_node(stored, IrOp::AnyUnpack);
    check(tested_unpack != nullptr && !tested_unpack->operands.empty(), "describe unpacks a local");
    const auto subject = tested_unpack->operands.front().symbol;
    set_attribute(deferred.symbols[subject], AttributeId::BindingLast, attribute_bool(true));
    std::function<bool(std::vector<IrNode>&)> defer = [&](std::vector<IrNode>& region) {
        for (std::size_t i = 0; i < region.size(); ++i) {
            auto& node = region[i];
            if (node.op == IrOp::Initialize && node.symbol == subject && node.operands.size() == 1) {
                IrNode place{};
                place.op = IrOp::Load;
                place.type = deferred.symbols[subject].type;
                place.span = node.span;
                place.symbol = subject;
                IrNode store{};
                store.op = IrOp::Store;
                store.type = IrType{TypeKind::Void, "void", no_symbol, {}};
                store.span = node.span;
                store.symbol = no_symbol;
                store.operands = {std::move(place), std::move(node.operands.front())};
                node.operands.clear();
                region.insert(region.begin() + static_cast<std::ptrdiff_t>(i) + 1, std::move(store));
                return true;
            }
            for (auto* nested : {&node.operands, &node.body, &node.alternative})
                if (defer(*nested)) return true;
        }
        return false;
    };
    check(defer(stored), "describe initializes the local it unpacks");
    expect_issue(deferred, "is not inside a region selected by a test of its tag");
    for (const auto& issue : verify_ir(deferred))
        check(issue.message.find("is not inside a region selected by a test of its tag") != std::string::npos,
              "the deferred subject is otherwise valid NeuraIR: " + issue.message);

    // A pack of a value an any cannot hold.
    auto packed = program;
    auto* pack = find_node(body_of(packed, "Values.main"), IrOp::AnyPack);
    check(pack != nullptr, "main packs a value");
    pack->operands.front().type = IrType{TypeKind::Array, "", no_symbol, {IrType{TypeKind::Integer, "int32", no_symbol, {}}}};
    expect_issue(packed, "any pack requires a value that an any can hold");
}

// A node whose value comes from a declaration states the type that the
// declaration gives (docs/NirFormat.md): each such node of the records
// fixture and the library it uses, retyped alone.
NEURA_TEST(nir, nodes_state_the_type_their_declaration_gives) {
    const auto program = lower_files({backend_dir(environment) / "nir-versions" / "records.nra"});
    check(verify_ir(program).empty(), "the records fixture verifies");
    const IrType boolean{TypeKind::Bool, "bool", no_symbol, {}};
    const IrType integer{TypeKind::Integer, "int64", no_symbol, {}};
    const auto declared = [&](const IrNode& node, IrOp op) {
        if (node.op != op) return false;
        const auto kind = [&](SymbolKind expected) {
            return node.symbol < program.symbols.size() && program.symbols[node.symbol].kind == expected;
        };
        switch (op) {
        case IrOp::Field: return kind(SymbolKind::Field);
        case IrOp::Call: case IrOp::VirtualCall: case IrOp::ExternalCall: return kind(SymbolKind::Function);
        case IrOp::Load: return kind(SymbolKind::Global);
        default: return true;
        }
    };
    for (const auto op : {IrOp::Field, IrOp::Call, IrOp::VirtualCall, IrOp::ExternalCall, IrOp::ConformanceCall,
                          IrOp::Load, IrOp::Receiver, IrOp::Append, IrOp::RemoveAt}) {
        auto forged = program;
        IrNode* found = nullptr;
        // A base initialization's receiver is typed as the base, not a value.
        std::function<void(std::vector<IrNode>&)> search = [&](std::vector<IrNode>& region) {
            for (auto& node : region) {
                if (found) return;
                if (declared(node, op)) {
                    found = &node;
                    return;
                }
                if (node.op != IrOp::BaseInitialize) search(node.operands);
                search(node.body);
                search(node.alternative);
            }
        };
        for (auto& body : forged.bodies) search(body.instructions);
        const auto name = "operation " + std::to_string(static_cast<int>(op));
        check(found != nullptr, "the fixture has a node of " + name);
        if (!found) continue;
        found->type = found->type == boolean ? integer : boolean;
        expect_issue(forged, " gives ");
    }
}

// A reference unpacks from an `any` as the root class; the class test or
// cast that follows names the class (docs/NirFormat.md).
NEURA_TEST(nir, a_reference_unpacks_from_any_as_the_root_class) {
    auto program = lower_files({backend_dir(environment) / "nir-versions" / "any.nra"});
    check(verify_ir(program).empty(), "the any fixture verifies");
    SymbolId shape = no_symbol;
    for (SymbolId id = 0; id < program.symbols.size(); ++id)
        if (program.symbols[id].name == "Shape" && program.symbols[id].kind == SymbolKind::Class) shape = id;
    check(shape != no_symbol, "the fixture declares Shape");
    std::function<IrNode*(std::vector<IrNode>&)> reference_unpack = [&](std::vector<IrNode>& region) -> IrNode* {
        for (auto& node : region) {
            if (node.op == IrOp::AnyUnpack && node.type.kind == TypeKind::Object) return &node;
            for (auto* nested : {&node.operands, &node.body, &node.alternative})
                if (auto* found = reference_unpack(*nested)) return found;
        }
        return nullptr;
    };
    auto* unpack = reference_unpack(body_of(program, "Values.describe"));
    check(unpack != nullptr, "describe unpacks a reference");
    if (!unpack || shape == no_symbol) return;
    unpack->type = program.symbols[shape].type;
    expect_issue(program, "expected the root class");
}

// Class hooks were removed in 0.3.1. The writer never writes a hook
// attribute. A file of the newest minor, or before 1.11, that holds one is
// malformed; a file of 1.11 to 1.15 that holds one, such as hooks030.nir,
// which the 0.3.0 compiler wrote from a module with a class hook as NeuraIR
// 1.11, is refused as removed, before a linker would read its class types as
// optionals. hooks-prerelease.nir, which a development build of 0.3.1 wrote
// from the same module as 1.16, is refused by its version.
NEURA_TEST(nir, class_hook_attributes_are_refused) {
    auto hooked = lower_files({backend_dir(environment) / "nir-versions" / "range.nra"});
    const auto function = std::ranges::find_if(hooked.symbols, [](const IrSymbol& item) {
        return item.kind == SymbolKind::Function && item.owner != no_symbol;
    });
    check(function != hooked.symbols.end(), "the range program has a function");
    if (function == hooked.symbols.end()) return;
    set_attribute(*function, AttributeId::HookOf,
                  attribute_list({attribute_symbol(function->owner), attribute_unsigned(0)}));
    try {
        write_nir(hooked);
        check(false, "a hook attribute is written");
    } catch (const NirError& error) {
        check(std::string(error.what()).find("class hooks were removed in 0.3.1 and are not written") !=
                  std::string::npos,
              error.what());
    }

    const auto released = read_bytes(backend_dir(environment) / "nir-versions" / "hooks030.nir");
    check_equal(static_cast<int>(released[6]), static_cast<int>(nir_retired_hooks_minor),
                "the 0.3.0 artifact is NeuraIR 1.11");
    const std::string removed = "class hooks were removed in 0.3.1; rebuild the source without them";
    expect_nir_error(released, removed);
    auto last = released;
    last[6] = static_cast<std::uint8_t>(nir_released_minor);
    expect_nir_error(last, removed);
    auto before = released;
    before[6] = static_cast<std::uint8_t>(nir_retired_hooks_minor - 1);
    expect_nir_error(before, "hook attributes do not exist in NeuraIR format 1." +
                                 std::to_string(nir_retired_hooks_minor - 1));
    auto current = released;
    current[6] = static_cast<std::uint8_t>(nir_minor_version);
    expect_nir_error(current, "hook attributes do not exist in NeuraIR format 1." + std::to_string(nir_minor_version));

    const auto prerelease = read_bytes(backend_dir(environment) / "nir-versions" / "hooks-prerelease.nir");
    check_equal(static_cast<int>(prerelease[6]), 16, "the development artifact is NeuraIR 1.16");
    expect_nir_error(prerelease, "NeuraIR format 1.16 was written by a development build of Neura 0.3.1 and is not "
                                 "supported; rebuild the artifact from source");
}

// Where the four bytes of `tag` start in `bytes`, searching back from the
// end, or bytes.size().
std::size_t last_tag(const std::vector<std::uint8_t>& bytes, std::string_view tag) {
    const auto found = std::search(bytes.rbegin(), bytes.rend(), tag.rbegin(), tag.rend());
    return found == bytes.rend() ? bytes.size() : static_cast<std::size_t>(bytes.rend() - found) - tag.size();
}

// The nil summaries (NILS) and nil-narrowing facts (NNIL) of 1.16 to 1.21
// were retired in 0.3.1 (docs/NirFormat.md, Revision 1.22). The writer
// writes neither table. Only development builds of 0.3.1 wrote them, in
// minors the reader refuses by their version; in a file of a minor it reads,
// either table is malformed.
NEURA_TEST(nir, nil_tables_are_refused) {
    // nil-tables-prerelease.nir: a library that a development build of 0.3.1
    // (commit f77360b8d) wrote as 1.16 with both tables, from
    // tests/imports/legacy-classes/old-node.nra as it then was.
    const auto old = read_bytes(backend_dir(environment) / "nir-versions" / "nil-tables-prerelease.nir");
    check_equal(static_cast<int>(old[6]), 16, "nil-tables-prerelease.nir is NeuraIR 1.16");
    const auto summaries = last_tag(old, "NILS");
    const auto facts = last_tag(old, "NNIL");
    check(summaries < facts && facts < old.size(), "nil-tables-prerelease.nir holds NILS, then NNIL");
    if (!(summaries < facts && facts < old.size())) return;
    const std::vector<std::uint8_t> stripped(old.begin(), old.begin() + static_cast<std::ptrdiff_t>(summaries));
    for (std::uint8_t minor = nir_narrowing_minor; minor < nir_no_hooks_minor; ++minor) {
        auto copy = old;
        copy[6] = minor;
        expect_nir_error(copy, "NeuraIR format 1." + std::to_string(minor) +
                                   " was written by a development build of Neura 0.3.1");
    }
    auto before = old;
    before[6] = static_cast<std::uint8_t>(nir_released_minor);
    expect_nir_error(before, "nil summaries require NeuraIR format 1.16");

    // In the newest minor either table is malformed.
    const auto newest = std::to_string(nir_minor_version);
    auto current = old;
    current[6] = static_cast<std::uint8_t>(nir_minor_version);
    expect_nir_error(current, "nil summaries are not part of NeuraIR format 1." + newest);
    auto facts_only = stripped;
    facts_only.insert(facts_only.end(), old.begin() + static_cast<std::ptrdiff_t>(facts), old.end());
    facts_only[6] = static_cast<std::uint8_t>(nir_minor_version);
    expect_nir_error(facts_only, "nil-narrowing facts are not part of NeuraIR format 1." + newest);

    // A class result and a narrowed read, which the retired analysis
    // recorded, are written as 1.24 with neither table.
    const auto program = lower_files({backend_dir(environment) / "nir-versions" / "nil-tables.nra"});
    const auto written = write_nir(program);
    check_equal(static_cast<int>(written[6]), static_cast<int>(nir_char_minor),
                "nil-tables.nra is written as 1.24");
    check(last_tag(written, "NILS") == written.size(), "the writer writes no nil summaries");
    check(last_tag(written, "NNIL") == written.size(), "the writer writes no nil-narrowing facts");
}

// Every type in `program` that NeuraIR 1.21 makes never absent, replaced
// by int64: a forged file that keeps an older feature and names no class.
void erase_class_types(IrType& type) {
    if (type.kind == TypeKind::Any || (type.kind == TypeKind::Object && !type.name.starts_with('&'))) {
        type = IrType{TypeKind::Integer, "int64", no_symbol, {}};
        return;
    }
    for (auto& argument : type.arguments) erase_class_types(argument);
}

void erase_class_types(IrAttributeValue& value) {
    erase_class_types(value.type);
    for (auto& item : value.items) erase_class_types(item);
}

void erase_class_types(std::vector<IrNode>& nodes) {
    for (auto& node : nodes) {
        erase_class_types(node.type);
        for (auto& argument : node.type_arguments) erase_class_types(argument);
        for (auto* region : {&node.operands, &node.body, &node.alternative}) erase_class_types(*region);
    }
}

void erase_class_types(IrProgram& program) {
    for (auto& item : program.symbols) {
        erase_class_types(item.type);
        if (item.bound) erase_class_types(*item.bound);
        for (auto* types : {&item.payload_types, &item.interfaces, &item.additional_bounds})
            for (auto& type : *types) erase_class_types(type);
        if (item.host_binding) erase_class_types(item.host_binding->success);
        for (auto& attribute : item.attributes) erase_class_types(attribute.value);
    }
    for (auto& body : program.bodies) erase_class_types(body.instructions);
    for (auto& instance : program.instances)
        for (auto& argument : instance.arguments) erase_class_types(argument);
    for (auto& constant : program.static_constants) {
        std::vector<IrNode> value{constant.value};
        erase_class_types(value);
        constant.value = value.front();
    }
    for (auto& [_, type] : program.pointer_pointees) erase_class_types(type);
}

// A postfix `?` is a return inside a scoped value, and the library file of
// Optional it links names error classes, so a written program is 1.21. With
// the class types erased and only the program's own bodies kept, the file
// keeps the scoped return and reaches that refusal of an older version.
NEURA_TEST(nir, a_scoped_return_needs_the_any_minor_version_without_class_types) {
    auto program = lower_files({backend_dir(environment) / "nir-versions" / "scoped-return.nra"});
    auto bytes = write_nir(program);
    check_equal(static_cast<int>(bytes[6]), static_cast<int>(nir_char_minor),
                "the linked library makes the file 1.24");
    erase_class_types(program);
    std::erase_if(program.bodies, [&](const IrBody& body) {
        return body.owner >= program.symbols.size() || program.symbols[body.owner].owner != 0;
    });
    auto forged = write_nir(program);
    check(forged[6] >= nir_any_minor && forged[6] <= nir_released_minor,
          "without class types the file keeps the scoped return's version, 1." + std::to_string(forged[6]));
    forged[6] = static_cast<std::uint8_t>(nir_any_minor - 1);
    expect_nir_error(forged, "a return inside a scoped value requires NeuraIR format 1." + std::to_string(nir_any_minor));
}

// A class type is never absent in lowered NeuraIR (Types.md, Optional
// types): an artifact that stores nil of one, as a function's result, into
// a field or a global, or passes it as an argument, is refused as invalid
// (E0706) before it is specialized, so nothing can put nil into a C slot
// or a record of OPTN that says the slot is never nil. Comparing a
// reference with nil by identity stays valid.
NEURA_TEST(nir, nil_of_a_class_type_is_refused_outside_an_identity_comparison) {
    const auto directory = fs::temp_directory_path() / "neura-nir-never-absent-nil";
    fs::create_directories(directory);
    const auto source = directory / "flags.nra";
    std::ofstream(source) << R"(import Std.Io.Console as console;
import Std.Program as program;

let Flag = class (export let on: bool = true;);
let Holder = class (export let flag: Flag = new Flag(););
let current: Flag = new Flag();

const make = func() -> Flag {
    return new Flag();
};
const take = func(flag: Flag) -> bool => flag.on;

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let holder = new Holder();
        holder.flag = make();
        current = make();
        console.print_line(take(current).to_string());
        return program.ExitCode.Ok;
    };
);
)";
    const auto lowered = lower_files({source});
    require_valid_lowered_ir(lowered, "before specialization");
    const auto named = [&](const IrNode& node, std::string_view name) {
        return node.symbol < lowered.symbols.size() && lowered.symbols[node.symbol].name == name;
    };
    const auto flag_type = [&](const IrNode& node) {
        return node.type.kind == TypeKind::Object && node.type.symbol < lowered.symbols.size() &&
               lowered.symbols[node.type.symbol].name == "Flag";
    };
    // Replaces the last operand of type Flag (the value, not the place) of
    // the first node `pick`
    // accepts with nil of type Flag, and expects the artifact refused.
    const auto forge = [&](std::string_view what, const std::function<bool(const IrNode&)>& pick) {
        auto program = read_nir(write_nir(lowered), "flags.nir");
        bool done = false;
        const std::function<void(IrNode&)> visit = [&](IrNode& node) {
            if (done) return;
            if (pick(node)) {
                for (auto it = node.operands.rbegin(); it != node.operands.rend(); ++it) {
                    auto& operand = *it;
                    if (!flag_type(operand)) continue;
                    IrNode nil;
                    nil.op = IrOp::Nil;
                    nil.type = operand.type;
                    nil.span = operand.span;
                    operand = std::move(nil);
                    done = true;
                    return;
                }
            }
            for (auto& child : node.operands) visit(child);
            for (auto& child : node.body) visit(child);
            for (auto& child : node.alternative) visit(child);
        };
        for (auto& body : program.bodies)
            for (auto& node : body.instructions) visit(node);
        check(done, std::string(what) + ": the forge found its node");
        const auto bytes = write_nir(program);
        try {
            require_valid_lowered_ir(read_nir(bytes, "forged.nir"), "before specialization");
            fail(std::string(what) + ": nil of a class type was accepted");
        } catch (const Diagnostic& error) {
            check_equal(std::string(error.code()), std::string("E0706"), std::string(what) + ": " + error.what());
            check(std::string(error.what()).find("never absent") != std::string::npos,
                  std::string(what) + ": " + error.what());
        }
    };
    forge("a function's result", [&](const IrNode& node) { return node.op == IrOp::Return; });
    forge("a field store", [&](const IrNode& node) {
        return (node.op == IrOp::Store || node.op == IrOp::Initialize) && !node.operands.empty() &&
               node.operands.front().op == IrOp::Field && named(node.operands.front(), "flag");
    });
    forge("a global store", [&](const IrNode& node) {
        return (node.op == IrOp::Store || node.op == IrOp::Initialize) &&
               (named(node, "current") || (!node.operands.empty() && named(node.operands.front(), "current")));
    });
    forge("a call argument", [&](const IrNode& node) { return node.op == IrOp::Call && named(node, "take"); });
    fs::remove_all(directory);
}

// A type parameter is never absent either, whatever its bound: an absent T
// is T?'s None. An artifact whose generic function returns nil typed T, or
// compares a T with such a nil, is refused before it is specialized, so no
// instantiation puts nil into a slot of a class type; a bound by a class
// or an interface does not make the nil a class reference.
NEURA_TEST(nir, nil_of_a_type_parameter_is_refused) {
    const auto directory = fs::temp_directory_path() / "neura-nir-type-parameter-nil";
    fs::create_directories(directory);
    const auto source = directory / "pick.nra";
    std::ofstream(source) << R"(import Std.Io.Console as console;
import Std.Program as program;

let Shape = interface (
    let size = func() -> int;
);
let Box = class implements Shape (
    export let size = func() -> int => 7;
);

const by_class = func<T: Box>(x: T) -> T => x;
const by_interface = func<T: Shape>(x: T) -> T => x;
const unbounded = func<T>(x: T) -> T => x;
const same = func<T: Box>(x: T, y: T) -> bool => x.equals(y);

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let box = new Box();
        console.print_line((by_class(box).size() + by_interface(box).size() + unbounded(1)).to_string());
        console.print_line(same(box, box).to_string());
        return program.ExitCode.Ok;
    };
);
)";
    const auto lowered = lower_files({source});
    require_valid_lowered_ir(lowered, "before specialization");
    // The function `function`'s last load of a parameter, replaced with nil
    // of the parameter's type T.
    const auto forge = [&](std::string_view function) {
        auto program = read_nir(write_nir(lowered), "pick.nir");
        IrNode* last = nullptr;
        const std::function<void(IrNode&)> visit = [&](IrNode& node) {
            if (node.op == IrOp::Load && node.type.kind == TypeKind::TypeParameter) last = &node;
            for (auto& child : node.operands) visit(child);
            for (auto& child : node.body) visit(child);
            for (auto& child : node.alternative) visit(child);
        };
        for (auto& body : program.bodies)
            if (body.owner < program.symbols.size() && program.symbols[body.owner].name == function)
                for (auto& node : body.instructions) visit(node);
        check(last != nullptr, std::string(function) + ": the forge found a load of a T");
        if (!last) return;
        IrNode nil;
        nil.op = IrOp::Nil;
        nil.type = last->type;
        nil.span = last->span;
        *last = std::move(nil);
        const auto forged = read_nir(write_nir(program), "forged.nir");
        const auto issues = verify_ir(forged);
        check(std::ranges::any_of(issues, [](const VerificationIssue& issue) {
                  return issue.message.find("nil must have a class or interface type, not T") != std::string::npos;
              }),
              std::string(function) + ": the verifier names the nil of T");
        try {
            require_valid_lowered_ir(forged, "before specialization");
            fail(std::string(function) + ": nil of a type parameter was accepted");
        } catch (const Diagnostic& error) {
            check_equal(std::string(error.code()), std::string("E0899"), std::string(function) + ": " + error.what());
        }
    };
    forge("by_class");
    forge("by_interface");
    forge("unbounded");
    // The argument of `x.equals(y)`: a nil of a class type may be passed,
    // never one of a type parameter.
    forge("same");
    fs::remove_all(directory);
}

// The unwrap of an optional names its failure in NeuraIR (NirFormat.md):
// lowering writes `absent-optional`, and specialization, which makes `C?`
// one word, rewrites the unwrap of such an optional to `absent-reference`,
// the nil reference's trap; any other optional keeps `absent-optional`. The
// converter only emits the reason it is given, and an artifact that holds
// `absent-reference` before specialization is refused (E0706).
NEURA_TEST(nir, specialization_names_the_failure_of_an_unwrap) {
    const auto directory = fs::temp_directory_path() / "neura-nir-unwrap-reason";
    fs::create_directories(directory);
    const auto source = directory / "unwrap.nra";
    std::ofstream(source) << R"(import Std.Io.Console as console;
import Std.Program as program;

let Box = class (export let size: int = 1;);

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let box: Box? = new Box();
        let count: int? = 2;
        console.print_line(((box as Box).size + (count as int)).to_string());
        return program.ExitCode.Ok;
    };
);
)";
    const auto failures = [](const IrProgram& program) {
        std::multiset<std::string> texts;
        const std::function<void(const IrNode&)> visit = [&](const IrNode& node) {
            if (node.op == IrOp::Fail) texts.insert(node.text);
            for (const auto& child : node.operands) visit(child);
            for (const auto& child : node.body) visit(child);
            for (const auto& child : node.alternative) visit(child);
        };
        for (const auto& body : program.bodies)
            if (body.owner < program.symbols.size() && program.symbols[body.owner].name == "main")
                for (const auto& node : body.instructions) visit(node);
        return texts;
    };
    const auto lowered = lower_files({source});
    check(failures(lowered) == std::multiset<std::string>{"absent-optional", "absent-optional"},
          "lowering writes absent-optional for both unwraps");
    auto specialized = lowered;
    specialize(specialized);
    check(failures(specialized) == std::multiset<std::string>{"absent-optional", "absent-reference"},
          "specialization names the one-word unwrap absent-reference");
    auto kept = lowered;
    SpecializationLimits enums;
    enums.one_word_optionals = false;
    specialize(kept, enums);
    check(failures(kept) == std::multiset<std::string>{"absent-optional", "absent-optional"},
          "without one-word optionals both unwraps stay absent-optional");
    auto forged = read_nir(write_nir(lowered), "unwrap.nir");
    const std::function<void(IrNode&)> rename = [&](IrNode& node) {
        if (node.op == IrOp::Fail && node.text == "absent-optional") node.text = "absent-reference";
        for (auto& child : node.operands) rename(child);
        for (auto& child : node.body) rename(child);
        for (auto& child : node.alternative) rename(child);
    };
    for (auto& body : forged.bodies)
        for (auto& node : body.instructions) rename(node);
    try {
        require_valid_lowered_ir(read_nir(write_nir(forged), "forged.nir"), "before specialization");
        fail("an artifact holding absent-reference was accepted");
    } catch (const Diagnostic& error) {
        check_equal(std::string(error.code()), std::string("E0706"), error.what());
    }
    fs::remove_all(directory);
}

// The present reference of a one-word optional is never nil (Types.md,
// Optional types): specialization tests every projection of it that is not
// the unwrap's own trap test, so an artifact whose projection no test guards
// traps there with the nil reference's reason, before the nil reaches a
// never-absent slot. Each forge below moves a guarded projection of the
// parameter `present` to the parameter `absent`, which holds nil; the
// program then never dereferences the value, so without the test it would
// complete with the nil stored.
namespace {

constexpr std::string_view absent_reference_sinks = R"(import Std.Io.Console as console;
import Std.Program as program;
import * from Std.Core.Optional;
import * from Std.Core.Pointer;

let Box = class (
    export let n: int32 = 7;
);

let Holder = class (
    export let b: Box = new Box();
    export let maybe: Box? = new Box();
);

let spare: Box? = new Box();
let spare_holder: Holder = new Holder();

const Slot = enum (Empty, Has(Box));

const keep = func(b: Box) -> int32 => 1;

const sink_result = func(present: Box?, absent: Box?) -> Box {
    if (present == nil) {
        return new Box();
    }
    return present;
};

const sink_field = func(present: Box?, absent: Box?) -> int32 {
    let holder = new Holder();
    if (present != nil) {
        holder.b = present;
    }
    return 1;
};

const sink_argument = func(present: Box?, absent: Box?) -> int32 {
    if (present == nil) {
        return 0;
    }
    return keep(present);
};

const sink_select = func(present: Box?, absent: Box?, other: Box) -> Box {
    if (present == nil) {
        return other;
    }
    let chosen = if (other.n > 0) present else other;
    return chosen;
};

const sink_element = func(present: Box?, absent: Box?) -> int32 {
    if (present == nil) {
        return 0;
    }
    let items: Box[] = [present, present];
    return items.length;
};

const sink_payload = func(present: Box?, absent: Box?) -> Slot {
    if (present == nil) {
        return Slot.Empty;
    }
    return Slot.Has(present);
};

const sink_any = func(present: Box?, absent: Box?) -> any {
    if (present == nil) {
        return 0;
    }
    let value: any = present;
    return value;
};

const sink_capture = func(present: Box?, absent: Box?) -> int32 {
    if (present == nil) {
        return 0;
    }
    let held: Box = present;
    let f = func() -> int32 => keep(held);
    return f();
};

const take = func(owner: UniquePointer<Box>) -> int32 => 1;

const sink_owner = func(present: UniquePointer<Box>?, absent: UniquePointer<Box>?) -> int32 {
    if (present == nil) {
        return 0;
    }
    return take(present);
};

const sink_unwrap = func(present: Box?, absent: Box?) -> int32 {
    let b = present as Box;
    return keep(b);
};

const proof_store = func(present: Box?, absent: Box?) -> int32 {
    let o: Box? = present;
    if (o != nil) {
        return keep(o);
    }
    return 0;
};

const proof_loop = func(present: Box?, absent: Box?) -> int32 {
    let o: Box? = present;
    if (o == nil) {
        return 0;
    }
    let total = 0;
    let i = 0;
    while (i < 2) {
        total += keep(o);
        i += 1;
    }
    return total;
};

const proof_tag = func(present: Box?, absent: Box?) -> int32 {
    match (present) {
        Optional.Some(x) => {
            return keep(x);
        },
        Optional.None => {
            return 0;
        },
    }
};

const proof_spelling = func(present: Box?, absent: Box?) -> int32 {
    let o: Box? = present;
    let t = if (o == nil) 0 else 1;
    if (t == 1) {
        return keep(o as Box);
    }
    return 0;
};

export let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let present: Box? = new Box();
        let absent: Box? = nil;
        let other = new Box();
        let r = sink_result(present, absent);
        console.print_line("after result");
        console.print_line($"{sink_field(present, absent)} after field");
        console.print_line($"{sink_argument(present, absent)} after argument");
        let s = sink_select(present, absent, other);
        console.print_line("after select");
        console.print_line($"{sink_element(present, absent)} after element");
        let p = sink_payload(present, absent);
        console.print_line("after payload");
        let a = sink_any(present, absent);
        console.print_line("after any");
        console.print_line($"{sink_capture(present, absent)} after capture");
        let made: UniquePointer<Box> = new(new Box());
        let owned: UniquePointer<Box>? = made;
        let unowned: UniquePointer<Box>? = nil;
        console.print_line($"{sink_owner(owned, unowned)} after owner");
        console.print_line($"{sink_unwrap(present, absent)} after unwrap");
        console.print_line($"{proof_store(present, absent)} after proof-store");
        console.print_line($"{proof_loop(present, absent)} after proof-loop");
        console.print_line($"{proof_tag(present, absent)} after proof-tag");
        console.print_line($"{proof_spelling(present, absent)} after proof-spelling");
        return program.ExitCode.Ok;
    };
);
)";

// The defect's reproducer: `holder.b = some` after `if (!some) trap`, with
// the projections of `some` moved to `none`.
constexpr std::string_view absent_reference_stored = R"(import Std.Io.Console as console;
import Std.Program as program;

let Box = class (
    export let n: int32 = 7;
);

let Holder = class (
    export let b: Box = new Box();
);

const show = func(b: Box) -> int32 => b.n;

export let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        last none: Box? = nil;
        last some: Box? = new Box();
        if (!some) {
            trap_with_message("absent");
        }
        let holder = new Holder();
        holder.b = some;
        console.print_line("stored");
        console.print_line($"{show(some)}");
        return program.ExitCode.Ok;
    };
);
)";

// The same store in an imported artifact's function.
constexpr std::string_view absent_reference_library = R"(export let Lib = module (
    export let Box = class (
        export let n: int32 = 7;
    );
    export let Holder = class (
        export let b: Box = new Box();
    );
    export let store = func(holder: Holder, some: Box?, none: Box?) -> int32 {
        if (some == nil) {
            return 0;
        }
        holder.b = some;
        return 1;
    };
);
)";

constexpr std::string_view absent_reference_importer = R"(import Std.Io.Console as console;
import Std.Program as program;
import "lib.nir".Lib as lib;

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let holder = new lib.Holder();
        let some: lib.Box? = new lib.Box();
        let none: lib.Box? = nil;
        console.print_line($"{lib.store(holder, some, none)} stored");
        return program.ExitCode.Ok;
    };
);
)";

SymbolId program_function(const IrProgram& program, std::string_view name) {
    for (SymbolId id = 0; id < program.symbols.size(); ++id)
        if (program.symbols[id].kind == SymbolKind::Function && program.symbols[id].name == name &&
            !library_declaration(program, id))
            return id;
    return no_symbol;
}

SymbolId named_local(const IrProgram& program, SymbolId function, std::string_view name) {
    for (SymbolId id = 0; id < program.symbols.size(); ++id) {
        const auto& item = program.symbols[id];
        if (item.owner == function && item.name == name &&
            (item.kind == SymbolKind::Parameter || item.kind == SymbolKind::Local))
            return id;
    }
    return no_symbol;
}

void each_node(IrProgram& program, SymbolId function, const std::function<void(IrNode&)>& visit) {
    const std::function<void(IrNode&)> walk = [&](IrNode& node) {
        visit(node);
        for (auto* region : {&node.operands, &node.body, &node.alternative})
            for (auto& child : *region) walk(child);
    };
    for (auto& body : program.bodies)
        if (body.owner == function)
            for (auto& node : body.instructions) walk(node);
}

// Moves each projection of `from` in `function` to `to`, and returns the
// first line that holds one, or 0 when there is none.
std::uint32_t move_projections(IrProgram& program, std::string_view function, std::string_view from,
                               std::string_view to) {
    const auto owner = program_function(program, function);
    const auto source = named_local(program, owner, from);
    const auto target = named_local(program, owner, to);
    if (owner == no_symbol || source == no_symbol || target == no_symbol) return 0;
    std::uint32_t line = 0;
    each_node(program, owner, [&](IrNode& node) {
        if (node.op != IrOp::EnumProject || node.operands.size() != 1 || node.operands.front().op != IrOp::Load ||
            node.operands.front().symbol != source)
            return;
        node.operands.front().symbol = target;
        if (line == 0 || node.span.line < line) line = static_cast<std::uint32_t>(node.span.line);
    });
    return line;
}

struct AbsentReferenceForge {
    std::string name;
    IrProgram program;
    std::string file;
    // The line of the projection that must trap, and output that must not
    // follow it.
    std::uint32_t line = 0;
    std::string after;
};

IrNode forged_node(IrOp op, const IrType& type, const Span& span, SymbolId symbol = no_symbol) {
    IrNode node{};
    node.op = op;
    node.type = type;
    node.span = span;
    node.symbol = symbol;
    return node;
}

// The unwrap `present as Box` of sink_unwrap, with its value taken from
// `absent`: lowering's own test traps. Each mutation then breaks that test
// in one way, so that it no longer guards the projection, and the projection's
// own test must trap instead.
bool mutate_unwrap(IrProgram& program, std::string_view mutation, std::uint32_t& line) {
    const auto owner = program_function(program, "sink_unwrap");
    const auto present = named_local(program, owner, "present");
    const auto absent = named_local(program, owner, "absent");
    bool done = false;
    each_node(program, owner, [&](IrNode& node) {
        if (done || node.op != IrOp::ScopedValue || node.body.size() != 3 || node.body[0].op != IrOp::Initialize ||
            node.body[1].op != IrOp::Branch || node.body[2].op != IrOp::EnumProject)
            return;
        auto& value = node.body[0].operands.front();
        if (value.op != IrOp::Load || value.symbol != present) return;
        value.symbol = absent;
        line = static_cast<std::uint32_t>(node.body[2].span.line);
        auto& test = node.body[1];
        IrNode empty{};
        empty.op = IrOp::Block;
        empty.type = test.type;
        empty.span = test.span;
        if (mutation == "unwrap-inverted") {
            test.operands.front().text = test.operands.front().text == "==" ? "!=" : "==";
        } else if (mutation == "unwrap-other-local") {
            // The test reads `present`, which is not nil.
            auto& tag = test.operands.front().operands.front();
            tag.operands.front().symbol = present;
            tag.operands.front().type = program.symbols[present].type;
        } else if (mutation == "unwrap-no-trap") {
            test.body.front() = empty;
        } else if (mutation == "unwrap-trap-otherwise") {
            test.alternative.push_back(std::move(test.body.front()));
            test.body.front() = empty;
        } else if (mutation == "unwrap-swapped") {
            // `k == tag(t)`: still the unwrap's own test, which traps.
            std::swap(test.operands.front().operands[0], test.operands.front().operands[1]);
        } else if (mutation == "unwrap-global" || mutation == "unwrap-field") {
            // The test reads a present Box? that is not a local: a global, or
            // a field of a global's object.
            auto& subject = test.operands.front().operands.front().operands.front();
            const auto global = [&](std::string_view name) {
                for (SymbolId id = 0; id < program.symbols.size(); ++id)
                    if (program.symbols[id].kind == SymbolKind::Global && program.symbols[id].name == name) return id;
                return no_symbol;
            };
            if (mutation == "unwrap-global") {
                const auto spare = global("spare");
                if (spare == no_symbol) return;
                subject = forged_node(IrOp::Load, program.symbols[spare].type, subject.span, spare);
            } else {
                const auto holder = global("spare_holder");
                SymbolId maybe = no_symbol;
                for (SymbolId id = 0; id < program.symbols.size(); ++id)
                    if (program.symbols[id].kind == SymbolKind::Field && program.symbols[id].name == "maybe") maybe = id;
                if (holder == no_symbol || maybe == no_symbol) return;
                auto field = forged_node(IrOp::Field, program.symbols[maybe].type, subject.span, maybe);
                field.operands.push_back(forged_node(IrOp::Load, program.symbols[holder].type, subject.span, holder));
                subject = std::move(field);
            }
        }
        done = true;
    });
    return done;
}

bool projects(const IrNode& node, SymbolId local) {
    if (node.op == IrOp::EnumProject && node.operands.size() == 1 && node.operands.front().op == IrOp::Load &&
        node.operands.front().symbol == local)
        return true;
    for (const auto* region : {&node.operands, &node.body, &node.alternative})
        for (const auto& child : *region)
            if (projects(child, local)) return true;
    return false;
}

// The nil proof may remove a projection's test only where nothing writes
// the tested value between the test and the projection. Each forge keeps a
// written test and then writes nil where the proof must see it:
// proof-store stores `absent` into the tested local right before the
// projection, proof-loop does so inside the loop that projects it, and
// proof-tag stores the present variant's tag into the tag a match tested
// an absent value by. Returns the projection's line, or 0.
std::uint32_t forge_proof(IrProgram& program, std::string_view mutation) {
    const auto owner = program_function(program, "proof_" + std::string(mutation.substr(6)));
    const auto absent = named_local(program, owner, "absent");
    if (owner == no_symbol || absent == no_symbol) return 0;
    if (mutation != "proof-tag") {
        const auto local = named_local(program, owner, "o");
        std::uint32_t line = 0;
        const std::function<bool(std::vector<IrNode>&)> region = [&](std::vector<IrNode>& items) {
            for (std::size_t i = 0; i < items.size(); ++i) {
                if (!projects(items[i], local)) continue;
                // Descend into the statement's regions first: the store goes
                // right before the statement that projects.
                for (auto* inner : {&items[i].body, &items[i].alternative})
                    if (region(*inner)) return true;
                // A copy: the insertion below moves the items.
                const auto span = items[i].span;
                auto store = forged_node(IrOp::Store, IrType{TypeKind::Void, "void", no_symbol, {}}, span);
                store.operands.push_back(forged_node(IrOp::Load, program.symbols[local].type, span, local));
                store.operands.push_back(forged_node(IrOp::Load, program.symbols[absent].type, span, absent));
                // Inserting the store invalidates references into items, including span.
                line = static_cast<std::uint32_t>(span.line);
                items.insert(items.begin() + static_cast<std::ptrdiff_t>(i), std::move(store));
                return true;
            }
            return false;
        };
        for (auto& body : program.bodies)
            if (body.owner == owner && region(body.instructions)) return line;
        return 0;
    }
    // The match reads its subject from a local M and its tag into a local T,
    // and runs the Some arm when `T == k`.
    SymbolId subject = no_symbol;
    SymbolId tag = no_symbol;
    std::string present_tag;
    std::uint32_t line = 0;
    each_node(program, owner, [&](IrNode& node) {
        if (node.op == IrOp::Initialize && node.operands.size() == 1 && node.operands.front().op == IrOp::Load &&
            node.operands.front().symbol == named_local(program, owner, "present")) {
            subject = node.symbol;
            node.operands.front().symbol = absent;
        }
        if (node.op == IrOp::Initialize && node.operands.size() == 1 && node.operands.front().op == IrOp::EnumTag)
            tag = node.symbol;
        if (node.op == IrOp::Branch && tag != no_symbol && subject != no_symbol && projects(node, subject) &&
            node.operands.front().op == IrOp::Binary && node.operands.front().operands.size() == 2 &&
            node.operands.front().operands[1].op == IrOp::Integer) {
            present_tag = node.operands.front().operands[1].text;
            for (const auto& item : node.body) line = static_cast<std::uint32_t>(item.span.line);
        }
    });
    if (subject == no_symbol || tag == no_symbol || present_tag.empty()) return 0;
    program.symbols[tag].constant = false;
    bool done = false;
    const std::function<void(std::vector<IrNode>&)> region = [&](std::vector<IrNode>& items) {
        for (std::size_t i = 0; i < items.size() && !done; ++i) {
            if (items[i].op == IrOp::Initialize && items[i].symbol == tag) {
                const auto& span = items[i].span;
                auto store = forged_node(IrOp::Store, IrType{TypeKind::Void, "void", no_symbol, {}}, span);
                store.operands.push_back(forged_node(IrOp::Load, program.symbols[tag].type, span, tag));
                auto value = forged_node(IrOp::Integer, program.symbols[tag].type, span);
                value.text = present_tag;
                store.operands.push_back(std::move(value));
                items.insert(items.begin() + static_cast<std::ptrdiff_t>(i + 1), std::move(store));
                done = true;
                return;
            }
            for (auto* inner : {&items[i].body, &items[i].alternative}) region(*inner);
        }
    };
    for (auto& body : program.bodies)
        if (body.owner == owner) region(body.instructions);
    return done ? line : 0;
}

// proof_spelling writes the tag `(o == nil) ? 0 : 1` and unwraps o where
// the tag is 1. The forge reads o from `absent` and spells the present arm
// and the test's k `00`: equal by value to the absent arm, so the tag proves
// nothing and the unwrap's own test traps. Returns the unwrap's line, or 0.
std::uint32_t forge_spelling(IrProgram& program) {
    const auto owner = program_function(program, "proof_spelling");
    const auto present = named_local(program, owner, "present");
    const auto absent = named_local(program, owner, "absent");
    if (owner == no_symbol || present == no_symbol || absent == no_symbol) return 0;
    std::uint32_t line = 0;
    int spelled = 0;
    each_node(program, owner, [&](IrNode& node) {
        if (node.op == IrOp::Load && node.symbol == present) node.symbol = absent;
        if (node.op == IrOp::SelectValue && node.alternative.size() == 1 && node.alternative.front().op == IrOp::Integer &&
            node.alternative.front().text == "1") {
            node.alternative.front().text = "00";
            ++spelled;
        }
        if (node.op == IrOp::Branch && !node.operands.empty() && node.operands.front().op == IrOp::Binary) {
            for (auto& side : node.operands.front().operands)
                if (side.op == IrOp::Integer && side.text == "1") {
                    side.text = "00";
                    ++spelled;
                }
        }
        if (node.op == IrOp::EnumProject) line = static_cast<std::uint32_t>(node.span.line);
    });
    return spelled == 2 ? line : 0;
}

std::vector<AbsentReferenceForge> absent_reference_forges(const fs::path& directory) {
    const auto write_source = [&](std::string_view name, std::string_view text) {
        const auto path = directory / name;
        std::ofstream(path, std::ios::binary) << text;
        return fs::canonical(path);
    };
    const auto sinks = lower_files({write_source("sinks.nra", absent_reference_sinks)});
    std::vector<AbsentReferenceForge> forges;
    for (const auto sink : {"result", "field", "argument", "select", "element", "payload", "any", "capture", "owner"}) {
        auto program = read_nir(write_nir(sinks), "sinks.nir");
        const auto line = move_projections(program, "sink_" + std::string(sink), "present", "absent");
        forges.push_back({sink, std::move(program), "sinks.nra", line, "after " + std::string(sink)});
    }
    for (const auto mutation : {"unwrap-inverted", "unwrap-other-local", "unwrap-no-trap", "unwrap-trap-otherwise",
                                "unwrap-swapped", "unwrap-global", "unwrap-field"}) {
        auto program = read_nir(write_nir(sinks), "sinks.nir");
        std::uint32_t line = 0;
        if (!mutate_unwrap(program, mutation, line)) line = 0;
        forges.push_back({mutation, std::move(program), "sinks.nra", line, "after unwrap"});
    }
    for (const auto mutation : {"proof-store", "proof-loop", "proof-tag"}) {
        auto program = read_nir(write_nir(sinks), "sinks.nir");
        const auto line = forge_proof(program, mutation);
        forges.push_back({mutation, std::move(program), "sinks.nra", line, "after " + std::string(mutation)});
    }
    {
        auto program = read_nir(write_nir(sinks), "sinks.nir");
        const auto line = forge_spelling(program);
        forges.push_back({"proof-spelling", std::move(program), "sinks.nra", line, "after proof-spelling"});
    }
    auto stored = lower_files({write_source("stored.nra", absent_reference_stored)});
    const auto line = move_projections(stored, "main", "some", "none");
    forges.push_back({"stored", std::move(stored), "stored.nra", line, "stored"});
    return forges;
}

// The line of `holder.b = some` in absent_reference_library.
constexpr std::uint32_t absent_reference_library_line = 12;

// Writes lib.nir, the library above with its projection moved to `none`,
// and main.nra, which imports it.
bool write_absent_reference_artifact(const fs::path& directory) {
    std::ofstream(directory / "lib.nra", std::ios::binary) << absent_reference_library;
    std::ofstream(directory / "main.nra", std::ios::binary) << absent_reference_importer;
    auto library = lower_files({directory / "lib.nra"});
    if (move_projections(library, "store", "some", "none") != absent_reference_library_line) return false;
    const auto bytes = write_nir(library);
    std::ofstream(directory / "lib.nir", std::ios::binary)
        .write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return true;
}

} // namespace

NEURA_TEST(nir, an_unguarded_present_reference_traps_where_it_is_read) {
    const auto directory = fs::temp_directory_path() / "neura-nir-absent-reference";
    fs::remove_all(directory);
    fs::create_directories(directory);
    // The trap is the nil reference's, at the projection: the source map
    // places it at `where`, the file and line of the projection.
    const auto run_forge = [&](const std::string& what, const IrProgram& program, const std::string& where,
                               const std::string& after) {
        require_valid_lowered_ir(read_nir(write_nir(program), "forged.nir"), "before specialization");
        for (const bool optimize : {true, false}) {
            backend::BuildOptions options;
            options.optimize = optimize;
            const auto image = nvr::load(nvr::encode(backend::build(program, options).image));
            const auto label = what + (optimize ? "" : ", unoptimized");
            at_every_tier(image, {}, [&](const nvm::RunLimits& limits, const std::string& tier) {
                const auto run = run_captured(image, limits);
                check(!run.result.completed, label + ", " + tier + ": the nil was not refused: " + run.output);
                const auto trap = describe_trap(run.result, image);
                check(trap.starts_with("nil class reference") && trap.find(" at " + where + ":") != std::string::npos,
                      label + ", " + tier + ": " + trap);
                check(run.output.find(after) == std::string::npos,
                      label + ", " + tier + ": ran past the projection: " + run.output);
            });
        }
    };
    for (const auto& forge : absent_reference_forges(directory)) {
        check(forge.line != 0, forge.name + ": the forge found its projection");
        run_forge(forge.name, forge.program, forge.file + ":" + std::to_string(forge.line), forge.after);
    }
    // The honest program reads each present reference and completes.
    for (const bool optimize : {true, false}) {
        const auto run = run_captured(build_program({directory / "sinks.nra"}, {}, optimize));
        check(run.result.completed, "the honest program completes");
        check(run.output.find("1 after unwrap") != std::string::npos, "the honest program reaches its end");
    }
    // An imported artifact whose function holds the unguarded projection.
    check(write_absent_reference_artifact(directory), "the artifact's forge found its projection");
    run_forge("imported artifact", lower_files({directory / "main.nra"}),
              "lib.nra:" + std::to_string(absent_reference_library_line), "stored");
    fs::remove_all(directory);
}

// The forges the CLI test (tests/tools/absent-reference-forges.py) builds
// and runs at each tier: with NEURA_ABSENT_REFERENCE_FORGE_DIR set, writes
// each forge above as <name>.nir, the imported artifact as lib.nir with
// main.nra, and forges.txt, a line per input: its file, the source file and
// line where it must trap, and the output that must not follow. Without it,
// does nothing.
NEURA_TEST(nir, writes_absent_reference_forges_for_the_cli) {
    const char* target = std::getenv("NEURA_ABSENT_REFERENCE_FORGE_DIR");
    if (!target || !*target) return;
    const fs::path directory(target);
    fs::create_directories(directory);
    std::ofstream list(directory / "forges.txt", std::ios::binary);
    for (const auto& forge : absent_reference_forges(directory)) {
        const auto bytes = write_nir(forge.program);
        std::ofstream(directory / (forge.name + ".nir"), std::ios::binary)
            .write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        list << forge.name << ".nir " << forge.file << ":" << forge.line << " " << forge.after << "\n";
    }
    check(write_absent_reference_artifact(directory), "the artifact's forge found its projection");
    list << "main.nra lib.nra:" << absent_reference_library_line << " stored\n";
}

// NVR 1.13 and NeuraIR 1.19: the runtime writes nil to field 0 of a
// registered soft cell, so the verifier refuses a `.nir` whose registered
// cell class is not three fields, a reference that holds nil and two bools,
// at the file's own boundary, as the NVR loader refuses such an image.
NEURA_TEST(nir, a_soft_cell_is_a_reference_and_two_bools) {
    const auto directory = scratch_path("neura-nir-soft-cell");
    fs::create_directories(directory);
    std::ofstream(directory / "soft.nra", std::ios::binary) << R"(import Std.Io.Console as console;
import Std.Program as program;
import * from Std.Core.Pointer;

let Box = class (
    export let n: int = 1;
);

export let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let strong: SharedPointer<Box> = new(new Box());
        let cache: SoftPointer<Box> = new(strong);
        console.print_line(cache.is_available().to_string());
        return program.ExitCode.Ok;
    };
);
)";
    const auto honest = lower_files({fs::canonical(directory / "soft.nra")});
    SymbolId cell = no_symbol;
    const std::function<void(const IrNode&)> find = [&](const IrNode& node) {
        if (node.op == IrOp::RegisterSoftCell && cell == no_symbol) cell = node.type.symbol;
        for (const auto* region : {&node.operands, &node.body, &node.alternative})
            for (const auto& child : *region) find(child);
    };
    for (const auto& body : honest.bodies)
        for (const auto& node : body.instructions) find(node);
    check(cell != no_symbol, "the program registers a soft cell");
    if (cell == no_symbol) return;
    std::vector<SymbolId> fields;
    for (SymbolId id = 0; id < honest.symbols.size(); ++id)
        if (honest.symbols[id].kind == SymbolKind::Field && honest.symbols[id].owner == cell) fields.push_back(id);
    check_equal(fields.size(), std::size_t{3}, "the cell has three fields");
    if (fields.size() != 3) return;
    constexpr std::string_view refused = "a soft cell is an object of three fields: an object reference and two bools";
    for (const auto& issue : verify_ir(read_nir(write_nir(honest), "soft.nir")))
        check(issue.message.find(refused) == std::string::npos, "the library's cell is accepted: " + issue.message);
    const auto forged = [&](std::string_view what, const std::function<void(IrProgram&)>& change) {
        auto program = honest;
        change(program);
        expect_issue(read_nir(write_nir(program), "soft.nir"), refused);
        (void)what;
    };
    const IrType int64{TypeKind::Integer, "int64", no_symbol, {}};
    forged("a scalar target", [&](IrProgram& m) { m.symbols[fields[0]].type = int64; });
    forged("a text target", [&](IrProgram& m) { m.symbols[fields[0]].type = IrType{TypeKind::String, "string", no_symbol, {}}; });
    forged("a list target", [&](IrProgram& m) { m.symbols[fields[0]].type = IrType{TypeKind::List, "List", no_symbol, {int64}}; });
    forged("an optional of two words", [&](IrProgram& m) {
        auto& target = m.symbols[fields[0]].type;
        check(target.kind == TypeKind::Enum && target.arguments.size() == 1, "the target is an optional");
        target.arguments = {int64};
    });
    // The box class itself, never absent: a `.nir` holds IR as lowered, before
    // the one-word erasure, so field 0 must be written `C?` there.
    forged("a never-absent class", [&](IrProgram& m) {
        auto& target = m.symbols[fields[0]].type;
        check(target.kind == TypeKind::Enum && target.arguments.size() == 1 &&
                  target.arguments.front().kind == TypeKind::Object,
              "the target is an optional of a class");
        target = IrType(target.arguments.front());
    });
    forged("four fields", [&](IrProgram& m) {
        auto extra = m.symbols[fields[2]];
        extra.name = "extra";
        m.symbols.push_back(std::move(extra));
    });
    forged("the bools first", [&](IrProgram& m) { std::swap(m.symbols[fields[0]].type, m.symbols[fields[1]].type); });
    fs::remove_all(directory);
}

// Gap 11 and the check of an artifact's library files (docs/lang/Tooling.md,
// E0707). Lowering attaches static.implements to a primitive's companion
// function only when a program asks whether the primitive conforms to a
// contract, so an artifact can carry what the library file read from source
// does not. The linker accepts that, and only that: a static.implements the
// library file could itself state (the same name and arity in the companion
// module, for a primitive whose type the signature takes), never one that
// makes another function implement the requirement or the function implement
// it for another primitive.
NEURA_TEST(nir, an_artifact_may_add_only_conformance_facts_the_library_could_state) {
    const auto directory = scratch_path("neura-nir-derived-conformance");
    fs::create_directories(directory);
    const auto source = directory / "sum.nra";
    std::ofstream(source) << R"(import Std.Io.Console as console;
import Std.Program as program;
import * from Std.Core.Arithmetic;

const sum = func<T: Additive<T>>(items: T[]) -> T {
    let total = T.zero();
    for (let i = 0; i < items.length; i++) {
        total = T.add(total, items[i]);
    }
    return total;
};

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let items: int8[] = [100, 20, 7];
        console.print_line(sum(items).to_string());
        return program.ExitCode.Ok;
    };
);
)";
    const auto library = environment.source_dir / "stdlib";
    const auto canonical = fs::canonical(source);
    const auto lowered = [&] {
        return lower_sources({canonical}, {canonical.parent_path()}, library);
    };
    const auto build_error = [&](const IrProgram& program) -> std::string {
        try {
            check_artifact_library(canonical.string() + ".nir", write_nir(program), library);
        } catch (const Diagnostic& error) {
            return std::string(error.code()) + ": " + error.what();
        }
        return {};
    };
    const auto library_file = [&](const IrProgram& program, SymbolId id) {
        const auto file = source_file(program, id);
        return file == no_symbol ? std::string() : program.symbols[file].library_path;
    };
    const auto implementing = [&](const IrProgram& program) {
        for (SymbolId id = 0; id < program.symbols.size(); ++id) {
            if (program.symbols[id].kind == SymbolKind::Function &&
                library_file(program, id) == "std/core/int8.nra" &&
                find_attribute(program.symbols[id], AttributeId::StaticImplements))
                return id;
        }
        return no_symbol;
    };

    const auto honest = lowered();
    check_equal(build_error(honest), std::string(), "the honest artifact is accepted");
    const auto victim = implementing(honest);
    check(victim != no_symbol, "the program makes Int8 implement a contract");
    if (victim == no_symbol) return;

    const auto rejected = [&](const IrProgram& program, std::string_view label) {
        const auto message = build_error(program);
        check(message.starts_with("E0707"), std::string(label) + ": expected E0707, got '" + message + "'");
    };

    // The fact on another function of the module, which has another name.
    auto moved = honest;
    SymbolId other = no_symbol;
    for (SymbolId id = 0; id < moved.symbols.size(); ++id) {
        const auto& symbol = moved.symbols[id];
        if (id != victim && symbol.kind == SymbolKind::Function && symbol.has_body && symbol.exported &&
            symbol.name != moved.symbols[victim].name && symbol.owner == moved.symbols[victim].owner &&
            symbol.attributes.size() == moved.symbols[victim].attributes.size() - 1 &&
            symbol.parameters.size() == moved.symbols[victim].parameters.size() &&
            library_file(moved, id) == "std/core/int8.nra") {
            other = id;
            break;
        }
    }
    check(other != no_symbol, "another exported function of Int8 with the same arity and without the fact exists");
    if (other != no_symbol) {
        moved.symbols[other].attributes.push_back(*find_attribute(moved.symbols[victim], AttributeId::StaticImplements));
        rejected(moved, "the fact on a function of another name");
    }

    // The fact for another primitive: the signature takes int8, not int16.
    auto other_primitive = honest;
    for (auto& attribute : other_primitive.symbols[victim].attributes) {
        if (attribute.id != AttributeId::StaticImplements) continue;
        auto& type = attribute.value.items[1].type;
        type.name = "int16";
        type.arguments.clear();
    }
    rejected(other_primitive, "the fact for another primitive");

    // A second fact for the same requirement and primitive: lowering attaches one.
    auto repeated = honest;
    repeated.symbols[victim].attributes.push_back(*find_attribute(repeated.symbols[victim], AttributeId::StaticImplements));
    rejected(repeated, "a second fact for one requirement and primitive");

    // A fact whose requirement is not a requirement: the function itself.
    auto not_a_requirement = honest;
    for (auto& attribute : not_a_requirement.symbols[victim].attributes) {
        if (attribute.id == AttributeId::StaticImplements) attribute.value.items[0].symbol = victim;
    }
    {
        // The verifier refuses this one before the comparison does.
        const auto message = build_error(not_a_requirement);
        check(message.starts_with("E0706"), "the fact naming a function that is no requirement: got '" + message + "'");
    }

    // A function of the same name and signature in another library module: the
    // library gets a module that is not Int16 and has `add(int16, int16) -> int16`,
    // the program uses it, and the fact of Int8.add is copied onto it for int16
    // (nothing implements Additive<int16>.add yet, so only the companion rule can
    // refuse it). Only the companion module of int16 may carry it.
    const auto shadowed = directory / "library";
    fs::remove_all(shadowed);
    fs::copy(library, shadowed, fs::copy_options::recursive);
    std::ofstream(shadowed / "std" / "core" / "shadow.nra")
        << "export let Shadow = module (\n    export let add = func(left: int16, right: int16) -> int16 => left + right;\n);\n";
    const auto shadow_source = directory / "shadow.nra";
    std::ofstream(shadow_source) << R"(import Std.Io.Console as console;
import Std.Program as program;
import Std.Core.Shadow as shadow;
import * from Std.Core.Arithmetic;

const sum = func<T: Additive<T>>(items: T[]) -> T {
    let total = T.zero();
    for (let i = 0; i < items.length; i++) {
        total = T.add(total, items[i]);
    }
    return total;
};

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let items: int8[] = [100, 20, 7];
        let one: int16 = 1;
        console.print_line(sum(items).to_string() + " " + shadow.add(one, one).to_string());
        return program.ExitCode.Ok;
    };
);
)";
    const auto shadow_canonical = fs::canonical(shadow_source);
    auto with_shadow = lower_sources({shadow_canonical}, {shadow_canonical.parent_path()}, fs::canonical(shadowed));
    const auto shadow_error = [&](const IrProgram& program) -> std::string {
        try {
            check_artifact_library(shadow_canonical.string() + ".nir", write_nir(program), fs::canonical(shadowed));
        } catch (const Diagnostic& error) {
            return std::string(error.code()) + ": " + error.what();
        }
        return {};
    };
    check_equal(shadow_error(with_shadow), std::string(), "the artifact using the extra library module is accepted");
    SymbolId fact_holder = no_symbol;
    SymbolId clone = no_symbol;
    for (SymbolId id = 0; id < with_shadow.symbols.size(); ++id) {
        const auto& symbol = with_shadow.symbols[id];
        if (symbol.kind != SymbolKind::Function || symbol.name != "add") continue;
        const auto file = library_file(with_shadow, id);
        if (file == "std/core/int8.nra" && find_attribute(symbol, AttributeId::StaticImplements)) fact_holder = id;
        if (file == "std/core/shadow.nra") clone = id;
    }
    check(fact_holder != no_symbol && clone != no_symbol, "the program holds Int8.add with its fact and Shadow.add");
    if (fact_holder != no_symbol && clone != no_symbol) {
        auto fact = *find_attribute(with_shadow.symbols[fact_holder], AttributeId::StaticImplements);
        fact.value.items[1].type = IrType{TypeKind::Integer, "int16", no_symbol, {}};
        with_shadow.symbols[clone].attributes.push_back(std::move(fact));
        const auto message = shadow_error(with_shadow);
        check(message.starts_with("E0707"),
              "the fact on a same-name, same-signature function of another library module: expected E0707, got '" +
                  message + "'");
    }
    fs::remove_all(directory);
}

// The linker reads which contracts a primitive's companion declares from
// companion_contract_names (conformance.hpp), because a source companion's
// `implements` list is not kept in the IR. This reads the library files and
// fails if that list and what a companion declares ever disagree.
NEURA_TEST(nir, companion_contract_names_match_what_the_library_companions_declare) {
    const std::pair<TypeKind, const char*> primitives[] = {
        {TypeKind::Bool, "bool"},       {TypeKind::String, "string"},   {TypeKind::Integer, "int8"},
        {TypeKind::Integer, "int16"},   {TypeKind::Integer, "int32"},   {TypeKind::Integer, "int64"},
        {TypeKind::Integer, "uint8"},   {TypeKind::Integer, "uint16"},  {TypeKind::Integer, "uint32"},
        {TypeKind::Integer, "uint64"},  {TypeKind::Float, "float16"},   {TypeKind::Float, "bfloat16"},
        {TypeKind::Float, "float32"},   {TypeKind::Float, "float64"},
    };
    for (const auto& [kind, name] : primitives) {
        const IrType primitive{kind, name, no_symbol, {}};
        const auto wrapper = primitive_wrapper(primitive);
        check(wrapper.has_value(), std::string(name) + " has a companion in primitive_wrapper");
        if (!wrapper) continue;
        std::ifstream in(environment.source_dir / "stdlib" / std::string(wrapper->path));
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        check(!text.empty(), std::string(wrapper->path) + " is readable");
        // `export let Int8 = module implements A<int8>, B<int8> (` : the names before each '<'.
        const auto head = "let " + std::string(wrapper->module) + " = module";
        const auto at = text.find(head);
        check(at != std::string::npos, std::string(wrapper->path) + " declares module " + std::string(wrapper->module));
        if (at == std::string::npos) continue;
        const auto open = text.find('(', at);
        const auto declaration = text.substr(at + head.size(), open - at - head.size());
        std::vector<std::string> declared;
        if (const auto word = declaration.find("implements"); word != std::string::npos) {
            std::string current;
            int depth = 0;
            for (const char c : declaration.substr(word + 10)) {
                if (c == '<') ++depth;
                if (c == '>') --depth;
                if (depth == 0 && (c == ',' || c == '>')) {
                    if (!current.empty()) declared.push_back(current);
                    current.clear();
                    continue;
                }
                if (depth == 0 && c != ' ' && c != '\n') current += c;
            }
            if (!current.empty()) declared.push_back(current);
        }
        std::vector<std::string> listed;
        for (const auto contract : companion_contract_names(primitive)) listed.emplace_back(contract);
        std::ranges::sort(declared);
        std::ranges::sort(listed);
        std::string shown_declared, shown_listed;
        for (const auto& item : declared) shown_declared += item + " ";
        for (const auto& item : listed) shown_listed += item + " ";
        check(declared == listed, std::string(wrapper->module) + " declares [" + shown_declared +
                                      "] but companion_contract_names says [" + shown_listed + "]");
    }
}

namespace {

// The identity check's verdict on `program` written as a .nir: empty when it
// is accepted, else the diagnostic's code and message.
std::string identity_verdict(const fs::path& source, const IrProgram& program, const fs::path& library) {
    try {
        check_artifact_library(source.string() + ".nir", write_nir(program), library);
    } catch (const Diagnostic& error) {
        return std::string(error.code()) + ": " + error.what();
    }
    return {};
}

std::string library_file_of(const IrProgram& program, SymbolId id) {
    const auto file = source_file(program, id);
    return file == no_symbol ? std::string() : program.symbols[file].library_path;
}

// Whether `ancestor` is `id` or on its chain of owners.
bool within(const IrProgram& program, SymbolId id, SymbolId ancestor) {
    for (auto cursor = id; cursor < program.symbols.size(); cursor = program.symbols[cursor].owner)
        if (cursor == ancestor) return true;
    return false;
}

// Gives symbol `id` another name, in every type that names it too, as
// lowering would have written it under that name.
void rename_symbol(IrProgram& program, SymbolId id, const std::string& name) {
    const std::function<void(IrType&)> type = [&](IrType& value) {
        if (value.symbol == id) value.name = name;
        for (auto& argument : value.arguments) type(argument);
    };
    const std::function<void(IrNode&)> node = [&](IrNode& value) {
        type(value.type);
        for (auto& argument : value.type_arguments) type(argument);
        for (auto* region : {&value.operands, &value.body, &value.alternative})
            for (auto& child : *region) node(child);
    };
    program.symbols[id].name = name;
    for (auto& symbol : program.symbols) {
        type(symbol.type);
        if (symbol.bound) type(*symbol.bound);
        for (auto* types : {&symbol.payload_types, &symbol.interfaces, &symbol.additional_bounds})
            for (auto& item : *types) type(item);
        for_each_attribute_type(symbol.attributes, type);
    }
    for (auto& body : program.bodies)
        for (auto& instruction : body.instructions) node(instruction);
    for (auto& constant : program.static_constants) node(constant.value);
}

// Gives the first literal of `nodes` (an integer, a boolean or a text) another
// value of its type, or else moves the first node's span: the IR stays valid
// and holds other content. Says which of the two it changed.
std::string change_content(std::vector<IrNode>& nodes) {
    const std::function<IrNode*(std::vector<IrNode>&)> find = [&](std::vector<IrNode>& region) -> IrNode* {
        for (auto& item : region) {
            if (item.op == IrOp::Integer || item.op == IrOp::Boolean || item.op == IrOp::String) return &item;
            for (auto* inner : {&item.operands, &item.body, &item.alternative})
                if (auto* found = find(*inner)) return found;
        }
        return nullptr;
    };
    if (auto* literal = find(nodes)) {
        if (literal->op == IrOp::Integer) literal->text = literal->text == "0" ? "1" : "0";
        else if (literal->op == IrOp::Boolean) literal->text = literal->text == "true" ? "false" : "true";
        else literal->text += " ";
        return "literal";
    }
    if (nodes.empty()) return {};
    nodes.front().span.column += 1;
    return "span";
}

// The image `program` builds, with or without its optional NAME section, or
// the build's message.
std::string built_image(IrProgram program, std::vector<std::uint8_t>& image, bool names = true) {
    try {
        auto built = backend::build(std::move(program)).image;
        if (!names) {
            std::erase_if(built.other_sections,
                          [](const nvr::RawSection& section) { return section.tag == nvr::names_tag; });
        }
        image = nvr::encode(built);
    } catch (const Diagnostic& error) {
        return error.what();
    }
    return {};
}

} // namespace

// The HTML template of a library file (Std.Ui.Routing, Std.Ui.Controls) is
// lowered, and its descriptor added to the file as a global named
// "$ui_descriptor" and the number of symbols the program held at that moment
// (lowering_ui.inc). The number depends on the program, so the same file read
// from source and inside an artifact has the descriptor under two names. The
// linker pairs it by its template and not by its number (a closure's name is
// numbered the same way); the descriptor's content is still compared, and a
// member the library file does not have, or one with other content, is E0707.
NEURA_TEST(nir, a_ui_descriptor_is_paired_by_its_template_and_not_by_its_number) {
    const auto directory = scratch_path("neura-nir-ui-descriptor");
    fs::create_directories(directory);
    const auto source = directory / "page.nra";
    std::ofstream(source) << R"(import Std.Program as program;
import Std.Ui.Routing as routing;
import Std.Ui as ui;

let page_view = html(title: string) {
    <h1>{title}</h1>
};

const page = func(params: routing.Params) -> ui.Component =>
    ui.component<string>(new ui.State<string>("part"), new func(title: string) -> ui.View => page_view(title));

export let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let router = new routing.Router();
        router.add("/parts/{id}", page);
        return program.ExitCode.Ok;
    };
);
)";
    const auto library = environment.source_dir / "stdlib";
    const auto canonical = fs::canonical(source);
    const auto honest = lower_sources({canonical}, {canonical.parent_path()}, library);
    // The descriptors the program holds in library files, and the one of its own file.
    std::vector<SymbolId> descriptors;
    SymbolId own = no_symbol;
    for (SymbolId id = 0; id < honest.symbols.size(); ++id) {
        const auto& symbol = honest.symbols[id];
        if (symbol.kind != SymbolKind::Global || !symbol.name.starts_with("$ui_descriptor")) continue;
        if (!library_file_of(honest, id).empty()) descriptors.push_back(id);
        else own = id;
    }
    check(!descriptors.empty(), "the program holds a template descriptor in a library file");
    check(own != no_symbol, "the program holds a template descriptor in its own file");
    if (descriptors.empty() || own == no_symbol) return;
    const auto descriptor = descriptors.front();
    const auto verdict = [&](const IrProgram& program) { return identity_verdict(canonical, program, library); };
    const auto refused = [&](const IrProgram& program, std::string_view reason, std::string_view label) {
        const auto message = verdict(program);
        check(message.starts_with("E0707") && message.find(reason) != std::string::npos,
              std::string(label) + ": expected E0707 saying '" + std::string(reason) + "', got '" + message + "'");
    };
    check_equal(verdict(honest), std::string(), "the honest artifact is accepted");
    std::vector<std::uint8_t> honest_image;
    check_equal(built_image(honest, honest_image), std::string(), "the honest artifact builds");

    // Another number for the same template: the number is not content, and
    // the artifact builds the honest image.
    auto renumbered = honest;
    rename_symbol(renumbered, descriptor, "$ui_descriptor7");
    check_equal(verdict(renumbered), std::string(), "a descriptor under another number is accepted");
    // The number of the program file's own descriptor, and the other way round:
    // two globals of one name in two files.
    auto taken = honest;
    rename_symbol(taken, descriptor, honest.symbols[own].name);
    check_equal(verdict(taken), std::string(), "a descriptor under the number of another file's is accepted");
    auto taken_back = honest;
    rename_symbol(taken_back, own, honest.symbols[descriptor].name);
    check_equal(verdict(taken_back), std::string(), "a program descriptor under the number of a library one's is accepted");
    for (const auto* program : {&renumbered, &taken, &taken_back}) {
        std::vector<std::uint8_t> image;
        check_equal(built_image(*program, image), std::string(), "a renumbered descriptor builds");
        check(image == honest_image, "a renumbered descriptor builds the honest image");
    }

    // The same template with other content: the initializer of the descriptor,
    // in the body of the library file.
    auto content = honest;
    bool changed = false;
    for (auto& body : content.bodies) {
        for (auto& node : body.instructions) {
            if (node.op == IrOp::Initialize && node.symbol == descriptor && !node.operands.empty() &&
                node.operands.front().op == IrOp::String) {
                node.operands.front().text += " ";
                changed = true;
            }
        }
    }
    check(changed, "the descriptor has an initializer to change");
    refused(content, "the body differs from the library file's", "a descriptor with other content");

    // Another attribute: a tag on the descriptor; the template's function
    // naming another descriptor.
    auto tagged = honest;
    add_attribute(tagged.symbols[descriptor], AttributeId::Tag,
                  tag_payload(7, "Deprecated", {{"as_of", attribute_text("0.2.0")}}, tagged.symbols[descriptor].span));
    refused(tagged, "the symbol's attributes differ", "a descriptor with a tag");
    auto factory = honest;
    bool redirected = false;
    for (auto& symbol : factory.symbols) {
        for (auto& attribute : symbol.attributes) {
            if (attribute.id == AttributeId::UiFactory && attribute.value.symbol == descriptor) {
                attribute.value.symbol = own;
                redirected = true;
            }
        }
    }
    check(redirected, "a library function names the descriptor as its template's");
    refused(factory, "the symbol's attributes differ", "a template function naming another descriptor");

    // Another type, and another constancy: the descriptor an integer, with an
    // integer initializer, so that the IR stays valid.
    auto retyped = honest;
    const IrType integer{TypeKind::Integer, "int64", no_symbol, {}};
    retyped.symbols[descriptor].type = integer;
    for (auto& body : retyped.bodies) {
        for (auto& node : body.instructions) {
            if (node.op == IrOp::Initialize && node.symbol == descriptor && !node.operands.empty()) {
                IrNode value = node.operands.front();
                value.op = IrOp::Integer;
                value.type = integer;
                value.text = "7";
                node.operands.front() = std::move(value);
            }
        }
    }
    {
        // The verifier refuses it first: a template's descriptor is a string constant.
        const auto message = verdict(retyped);
        check(message.starts_with("E0706") && message.find("must be a string constant") != std::string::npos,
              "a descriptor of another type: got '" + message + "'");
    }
    auto variable = honest;
    variable.symbols[descriptor].constant = false;
    {
        const auto message = verdict(variable);
        check(message.starts_with("E0706") && message.find("must be a string constant") != std::string::npos,
              "a descriptor that is not constant: got '" + message + "'");
    }

    // A member of the library file that no template of it produces: a
    // descriptor-named global with a span the file has no template at, added
    // (one member more) or in place of the real one (the same count).
    auto extra = honest;
    auto forged = extra.symbols[descriptor];
    forged.name = "$ui_descriptor9999";
    forged.span.line += 1000;
    forged.span.offset += 100000;
    extra.symbols.push_back(std::move(forged));
    refused(extra, "members of", "a descriptor-named member that no template produces");
    auto moved = honest;
    moved.symbols[descriptor].span.line += 1000;
    moved.symbols[descriptor].span.offset += 100000;
    refused(moved, "a member the library file lacks", "the descriptor at a span the file has no template at");

    // A second member at the span of a template the file has: the file then
    // has one member more; with another member of the file renamed away, the
    // count is the same and the second one has no partner.
    auto twice = honest;
    auto duplicate = twice.symbols[descriptor];
    duplicate.name = "$ui_descriptor9998";
    twice.symbols.push_back(duplicate);
    refused(twice, "members of", "a second descriptor of one template");
    // The same count: a second descriptor of the file moved onto the first
    // one's template, so that the file has two members for one template and
    // none for the other.
    SymbolId other = no_symbol;
    for (const auto id : descriptors)
        if (id != descriptor && honest.symbols[id].owner == honest.symbols[descriptor].owner) other = id;
    check(other != no_symbol, "the descriptor's file has a second template");
    if (other != no_symbol) {
        auto twice_same_count = honest;
        twice_same_count.symbols[other].span = honest.symbols[descriptor].span;
        refused(twice_same_count, "a member the library file lacks", "a second descriptor of one template, the same count");
    }
    fs::remove_all(directory);
}

// A generator written in a library file is a class named "$generator" and a
// counter (lowering_lifetime.inc, generator_count_), which counts the
// generators the program lowered before it, and the hidden locals of a
// `defer` or `using` statement ("$defer<N>_<k>", "$using<N>", "$closed<N>")
// count the program's defer and using statements before it: both numbers
// depend on the program. No file of the installed library has a generator or
// a `using` statement, so this adds a file with both and a `defer` to a copy of
// the library and uses it, as a later release could. The artifact is paired by
// declaration, not by number, and everything under the generator's class, each
// body and each symbol, is compared.
NEURA_TEST(nir, a_generator_in_a_library_file_is_paired_by_its_declaration_and_not_by_its_number) {
    const auto directory = scratch_path("neura-nir-library-generator");
    fs::remove_all(directory);
    fs::create_directories(directory);
    const auto library = directory / "library";
    fs::copy(environment.source_dir / "stdlib", library, fs::copy_options::recursive);
    std::ofstream(library / "std" / "core" / "countdown.nra") <<
        "import Std.Io.Closeable as closeable;\n"
        "import * from Std.Core.Result;\n"
        "import * from Std.Core.Unit;\n"
        "\n"
        "export let Countdown = module (\n"
        "    export let down = iterator(count: int) -> int {\n"
        "        for (let i = 0; i < count; i++) {\n"
        "            yield count - i;\n"
        "        }\n"
        "    };\n"
        "\n"
        "    export let Guard = class implements closeable.Closeable (\n"
        "        export let closes: int = 0;\n"
        "        export let close = func -> Result<Unit> {\n"
        "            closes = closes + 1;\n"
        "            return Result<Unit>.Ok(Unit.Value);\n"
        "        };\n"
        "    );\n"
        "\n"
        "    let keep = func(value: int) -> void {\n"
        "    };\n"
        "\n"
        "    export let guarded = func(value: int) -> Result<int> {\n"
        "        defer keep(value);\n"
        "        using (const guard = new Guard()) {\n"
        "            return Result<int>.Ok(value + guard.closes);\n"
        "        }\n"
        "    };\n"
        ");\n";
    const auto source = directory / "use.nra";
    std::ofstream(source) << R"(import Std.Io.Console as console;
import Std.Program as program;
import Std.Core.Countdown as countdown;
import * from Std.Core.Result;

const local = iterator(count: int) -> int {
    for (let i = 0; i < count; i++) {
        yield i;
    }
};

const show = func(text: string) -> void {
    console.print_line(text);
};

const twice = func(value: int) -> Result<int> {
    defer show("deferred");
    using (const guard = new countdown.Guard()) {
        return Result<int>.Ok(value * 2 + guard.closes);
    }
};

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        for (let value: int in local(2)) {
            console.print_line(value.to_string());
        }
        for (let value: int in countdown.down(3)) {
            console.print_line(value.to_string());
        }
        match (twice(4)) {
            Result.Ok(value) => {
                console.print_line(value.to_string());
            },
            Result.Err(_) => {
                console.print_line("failed");
            },
        }
        match (countdown.guarded(5)) {
            Result.Ok(value) => {
                console.print_line(value.to_string());
            },
            Result.Err(_) => {
                console.print_line("failed");
            },
        }
        return program.ExitCode.Ok;
    };
);
)";
    const auto canonical = fs::canonical(source);
    const auto trusted = fs::canonical(library);
    const auto lowered = lower_sources({canonical}, {canonical.parent_path()}, trusted);
    const auto verdict = [&](const IrProgram& program) { return identity_verdict(canonical, program, trusted); };
    const auto refused = [&](const IrProgram& program, std::string_view reason, const std::string& label) {
        const auto message = verdict(program);
        check(message.starts_with("E0707") && message.find(reason) != std::string::npos,
              label + ": expected E0707 saying '" + std::string(reason) + "', got '" + message + "'");
    };
    check_equal(verdict(lowered), std::string(), "an artifact that holds a generator of a library file is accepted");

    // The library file read alone numbers its generator and its hidden locals
    // from 1; inside the artifact they follow the program's own.
    const auto alone = lower_sources({trusted / "std" / "core" / "countdown.nra"}, {}, trusted);
    const auto names_in_file = [](const IrProgram& program) {
        std::multiset<std::string> names;
        for (SymbolId id = 0; id < program.symbols.size(); ++id) {
            const auto& name = program.symbols[id].name;
            if (library_file_of(program, id) == "std/core/countdown.nra" &&
                (name.starts_with("$generator") || name.starts_with("$defer") || name.starts_with("$using") ||
                 name.starts_with("$closed")))
                names.insert(name);
        }
        return names;
    };
    const auto numbered = names_in_file(lowered);
    for (const auto* prefix : {"$generator", "$defer", "$using", "$closed"}) {
        check(std::ranges::any_of(numbered, [&](const std::string& name) { return name.starts_with(prefix); }),
              std::string("the library file holds a ") + prefix + " name");
    }
    check(numbered != names_in_file(alone), "the artifact numbers the library file's names differently");

    SymbolId generator = no_symbol;
    for (SymbolId id = 0; id < lowered.symbols.size(); ++id) {
        const auto& symbol = lowered.symbols[id];
        if (symbol.kind == SymbolKind::Class && symbol.name.starts_with("$generator") &&
            library_file_of(lowered, id) == "std/core/countdown.nra")
            generator = id;
    }
    check(generator != no_symbol, "the library file holds a generator class");
    if (generator == no_symbol) return;
    std::vector<std::uint8_t> honest_image;
    check_equal(built_image(lowered, honest_image), std::string(), "the honest artifact builds");

    // Another number: accepted, and the same image.
    auto renumbered = lowered;
    rename_symbol(renumbered, generator, "$generator77");
    for (SymbolId id = 0; id < renumbered.symbols.size(); ++id) {
        auto& name = renumbered.symbols[id].name;
        if (library_file_of(renumbered, id) != "std/core/countdown.nra") continue;
        if (name.starts_with("$defer")) name = "$defer77" + name.substr(name.find('_'));
        else if (name.starts_with("$using")) name = "$using77";
        else if (name.starts_with("$closed")) name = "$closed77";
    }
    check_equal(verdict(renumbered), std::string(), "a generator and hidden locals under other numbers are accepted");
    // The image names the generator's functions after its class, so the two
    // images differ in the optional NAME section and in nothing else.
    std::vector<std::uint8_t> renumbered_image;
    check_equal(built_image(renumbered, renumbered_image), std::string(), "the renumbered artifact builds");
    check(renumbered_image != honest_image, "the generator's number reaches the NAME section");
    std::vector<std::uint8_t> honest_unnamed;
    std::vector<std::uint8_t> renumbered_unnamed;
    built_image(lowered, honest_unnamed, false);
    built_image(renumbered, renumbered_unnamed, false);
    check(!honest_unnamed.empty() && renumbered_unnamed == honest_unnamed,
          "without the NAME section the renumbered artifact builds the honest image");

    // Every body under the generator's class, each changed alone.
    std::size_t bodies = 0;
    for (std::size_t i = 0; i < lowered.bodies.size(); ++i) {
        if (!within(lowered, lowered.bodies[i].owner, generator)) continue;
        auto changed = lowered;
        const auto what = change_content(changed.bodies[i].instructions);
        check(!what.empty(), "a body of the generator has content to change");
        refused(changed, "the body differs from the library file's",
                "the body of '" + lowered.symbols[lowered.bodies[i].owner].name + "' with another " + what);
        ++bodies;
    }
    check(bodies >= 2, "the generator's resume function and constructor have bodies");

    // Every symbol under it, and the class, each changed alone.
    std::size_t symbols = 0;
    for (SymbolId id = 0; id < lowered.symbols.size(); ++id) {
        if (!within(lowered, id, generator)) continue;
        auto changed = lowered;
        changed.symbols[id].exported = !changed.symbols[id].exported;
        refused(changed, "the symbol's exported differs", "'" + lowered.symbols[id].name + "' exported or not");
        ++symbols;
    }
    check(symbols >= 8, "the generator's class has its fields, functions and their locals");

    // A member added to the class (one more), and one of its fields under a
    // name the library file's class does not have (the same count).
    SymbolId field = no_symbol;
    for (SymbolId id = 0; id < lowered.symbols.size() && field == no_symbol; ++id)
        if (lowered.symbols[id].owner == generator && lowered.symbols[id].kind == SymbolKind::Field) field = id;
    check(field != no_symbol, "the generator's class has a field");
    if (field == no_symbol) return;
    auto added = lowered;
    auto member = lowered.symbols[field];
    member.name = "$forged";
    added.symbols.push_back(std::move(member));
    refused(added, "members of", "a member added to the generator's class");
    auto renamed = lowered;
    renamed.symbols[field].name = "$forged";
    refused(renamed, "a member the library file lacks", "a generator field under another name");

    // A second generator class in the library file, at a span the file has no
    // generator at (one member more); the generator moved to such a span (the
    // same count).
    auto second = lowered;
    auto copy = lowered.symbols[generator];
    copy.name = "$generator99";
    copy.span.line += 1000;
    copy.span.offset += 100000;
    copy.type.symbol = static_cast<SymbolId>(second.symbols.size());
    copy.type.name = copy.name;
    second.symbols.push_back(std::move(copy));
    refused(second, "members of", "a second generator class in the library file");
    auto moved = lowered;
    moved.symbols[generator].span.line += 1000;
    moved.symbols[generator].span.offset += 100000;
    refused(moved, "a member the library file lacks", "the generator at a span the file has no generator at");

    // A hidden local of the defer or using statement at another span, and one more of them.
    for (SymbolId id = 0; id < lowered.symbols.size(); ++id) {
        const auto& name = lowered.symbols[id].name;
        if (library_file_of(lowered, id) != "std/core/countdown.nra" ||
            !(name.starts_with("$defer") || name.starts_with("$using") || name.starts_with("$closed")))
            continue;
        auto shifted = lowered;
        shifted.symbols[id].span.offset += 1;
        refused(shifted, "a member the library file lacks", "'" + name + "' at another span");
        auto more = lowered;
        auto local = lowered.symbols[id];
        local.span.offset += 1;
        more.symbols.push_back(std::move(local));
        refused(more, "members of", "a second '" + name + "'");
    }
    fs::remove_all(directory);
}

// A library function that lowering specializes at compile time (Comptime.md)
// follows its template: a program may call the instance when source could name
// the template, and names a library-internal declaration when it could not. This
// adds a file with such functions and methods to a copy of the library.
NEURA_TEST(nir, a_library_function_specialized_at_compile_time_is_as_visible_as_its_template) {
    const auto directory = scratch_path("neura-nir-library-template");
    fs::remove_all(directory);
    fs::create_directories(directory);
    const auto library = directory / "library";
    fs::copy(environment.source_dir / "stdlib", library, fs::copy_options::recursive);
    std::ofstream(library / "std" / "core" / "probe.nra") << R"(export let Probe = module (
    export const name = func<H>() -> int {
        comptime match (H) { int => { return 1; }, _ => { return 2; }, }
    };

    const hidden = func<H>() -> int {
        comptime match (H) { int => { return 3; }, _ => { return 4; }, }
    };

    .Internal
    export const marked = func<H>() -> int {
        comptime match (H) { int => { return 5; }, _ => { return 6; }, }
    };

    export const through = func<H>() -> int => hidden<H>() + marked<H>();

    export const Box = class (
        export const kind = func<H>() -> int {
            comptime match (H) { int => { return 1; }, _ => { return 2; }, }
        };

        const secret = func<H>() -> int {
            comptime match (H) { int => { return 3; }, _ => { return 4; }, }
        };

        .Internal
        export const tagged = func<H>() -> int {
            comptime match (H) { int => { return 5; }, _ => { return 6; }, }
        };

        export const reveal = func() -> int => secret<int>() + tagged<int>();
    );

    export const Sized = class<comptime N: int> (
        export const kind = func<H>() -> int {
            comptime match (H) { int => { return N; }, _ => { return 0; }, }
        };
    );
);
)";
    const auto trusted = fs::canonical(library);
    const auto lowered_with = [&](std::string_view text) {
        const auto source = directory / "use.nra";
        std::ofstream(source) << R"(import Std.Io.Console as console;
import Std.Program as program;
import Std.Core.Probe as lib;

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        const box = new lib.Box();
        const sized = new lib.Sized<7>();
        console.print_line($")" << text << R"(");
        return program.ExitCode.Ok;
    };
);
)";
        const auto canonical = fs::canonical(source);
        return lower_sources({canonical}, {canonical.parent_path()}, trusted);
    };

    const auto honest = lowered_with("{lib.name<int>()} {lib.name<string>()} {lib.through<int>()} {lib.through<string>()} "
                                     "{box.kind<int>()} {box.kind<string>()} {box.reveal()} "
                                     "{sized.kind<int>()} {sized.kind<string>()}");
    require_valid_lowered_ir(honest, "before specialization");
    for (const bool optimize : {true, false}) {
        const auto run = run_program(honest, optimize);
        check(run.result.completed, "the program completes");
        check_equal(run.output, std::string("1 2 8 10 1 2 8 7 0\n"), "each call runs its own specialization");
    }

    // Source that names the declarations a program may not.
    for (const auto& [text, code] : {std::pair<std::string_view, std::string_view>{"{lib.hidden<int>()}", "E0305"},
                                     {"{lib.marked<int>()}", "E0911"},
                                     {"{box.secret<int>()}", "E0305"},
                                     {"{box.tagged<int>()}", "E0911"}}) {
        try {
            lowered_with(text);
            fail(std::string(text) + " was accepted");
        } catch (const Diagnostic& error) {
            check_equal(std::string(error.code()), std::string(code), std::string(text) + ": " + error.what());
        }
    }

    // An artifact whose program names one instead: the instance that a body
    // of the library calls, in place of the one that source names.
    const auto instance = [&](std::string_view of) {
        for (SymbolId id = 0; id < honest.symbols.size(); ++id) {
            const auto& symbol = honest.symbols[id];
            if (symbol.kind == SymbolKind::Function && symbol.name.starts_with(std::string(of) + "$") &&
                library_file_of(honest, id) == "std/core/probe.nra")
                return id;
        }
        fail("the library file holds no instance of " + std::string(of));
        return no_symbol;
    };
    const auto forge = [&](std::string_view from, std::string_view to, std::string_view reason) {
        const auto named = instance(from);
        const auto target = instance(to);
        if (named == no_symbol || target == no_symbol) return;
        auto forged = honest;
        bool done = false;
        const std::function<void(IrNode&)> visit = [&](IrNode& node) {
            if (node.symbol == named && (node.op == IrOp::Call || node.op == IrOp::VirtualCall)) {
                node.symbol = target;
                done = true;
            }
            for (auto* region : {&node.operands, &node.body, &node.alternative})
                for (auto& child : *region) visit(child);
        };
        for (auto& body : forged.bodies)
            if (library_file_of(forged, body.owner).empty())
                for (auto& node : body.instructions) visit(node);
        check(done, std::string(from) + ": the forge found its call");
        try {
            require_valid_lowered_ir(forged, "before specialization");
            fail(std::string(to) + ": a program that names its instance was accepted");
        } catch (const Diagnostic& error) {
            check_equal(std::string(error.code()), std::string("E0899"), std::string(to) + ": " + error.what());
            check(std::string(error.what()).find(reason) != std::string::npos, std::string(to) + ": " + error.what());
        }
    };
    forge("name", "hidden", "a program names the library-internal 'Probe.hidden$");
    forge("name", "marked", "a program names the .Internal-tagged 'Probe.marked$");
    forge("kind", "secret", "a member reached through a value is the unexported");
    forge("kind", "tagged", "a member reached through a value is the .Internal-tagged");
    fs::remove_all(directory);
}

// A dependency that lowering adds to a library file (`$primitive`,
// `$concurrent`) is left out of the pairing, so nothing may be declared
// under one: a symbol there would be compared with nothing.
NEURA_TEST(nir, nothing_is_declared_under_a_generated_dependency) {
    const auto canonical = fs::canonical(environment.source_dir / "examples/concurrency/ui-command.nra");
    const auto library = environment.source_dir / "stdlib";
    const auto honest = lower_sources({canonical}, {canonical.parent_path()}, library);
    SymbolId dependency = no_symbol;
    for (SymbolId id = 0; id < honest.symbols.size() && dependency == no_symbol; ++id) {
        const auto& symbol = honest.symbols[id];
        if (symbol.kind == SymbolKind::Import && (symbol.name == "$primitive" || symbol.name == "$concurrent") &&
            !library_file_of(honest, id).empty())
            dependency = id;
    }
    check(dependency != no_symbol, "a library file of the program has a generated dependency");
    if (dependency == no_symbol) return;
    check_equal(identity_verdict(canonical, honest, library), std::string(), "the honest artifact is accepted");
    SymbolId global = no_symbol;
    for (SymbolId id = 0; id < honest.symbols.size() && global == no_symbol; ++id)
        if (honest.symbols[id].kind == SymbolKind::Global && honest.symbols[id].owner != no_symbol) global = id;
    check(global != no_symbol, "the program has a global");
    if (global == no_symbol) return;
    auto forged = honest;
    auto symbol = honest.symbols[global];
    symbol.name = "forged";
    symbol.owner = dependency;
    forged.symbols.push_back(std::move(symbol));
    const auto message = identity_verdict(canonical, forged, library);
    check(message.starts_with("E0707") && message.find("a generated dependency has members") != std::string::npos,
          "a global under a generated dependency: got '" + message + "'");
    // A module lowering adds no dependency for: a library module that is not a
    // primitive's companion, named by a `$primitive` dependency.
    SymbolId stranger = no_symbol;
    for (SymbolId id = 0; id < honest.symbols.size() && stranger == no_symbol; ++id) {
        const auto& symbol = honest.symbols[id];
        const auto file = source_file(honest, id);
        if (symbol.kind == SymbolKind::Module && file != no_symbol && symbol.owner == file &&
            !honest.symbols[file].library_path.empty() &&
            !primitive_companion(honest.symbols[file].library_path, symbol.name) &&
            id != honest.symbols[dependency].type.symbol)
            stranger = id;
    }
    check(stranger != no_symbol, "the program has a library module that is no companion");
    auto retargeted = honest;
    retargeted.symbols[dependency].name = "$primitive";
    retargeted.symbols[dependency].type = honest.symbols[stranger].type;
    const auto retargeted_message = identity_verdict(canonical, retargeted, library);
    check(retargeted_message.starts_with("E0707") &&
              retargeted_message.find("a generated dependency names a module lowering adds none for") !=
                  std::string::npos,
          "a dependency on " + honest.symbols[stranger].name + ": got '" + retargeted_message + "'");
    // Anything of its own beside the module it names.
    auto exported = honest;
    exported.symbols[dependency].exported = true;
    auto tagged = honest;
    for (const auto& symbol : honest.symbols)
        for (const auto& attribute : symbol.attributes)
            if (attribute.id == AttributeId::Tag && tagged.symbols[dependency].attributes.empty())
                tagged.symbols[dependency].attributes.push_back(attribute);
    check(!tagged.symbols[dependency].attributes.empty(), "the program has a tag");
    for (const auto* changed : {&exported, &tagged}) {
        const auto refusal = identity_verdict(canonical, *changed, library);
        check(refusal.starts_with("E0707") &&
                  refusal.find("a generated dependency is not what lowering adds") != std::string::npos,
              "a generated dependency with a field of its own: got '" + refusal + "'");
    }
    // A body, a static constant or a law whose owner is the dependency itself:
    // each is refused before the pairing.
    auto with_body = honest;
    with_body.bodies.push_back({dependency, honest.bodies.front().instructions});
    const auto body_message = identity_verdict(canonical, with_body, library);
    check(body_message.starts_with("E0706") && body_message.find("cannot own a body") != std::string::npos,
          "a body owned by a generated dependency: got '" + body_message + "'");
    auto with_constant = honest;
    IrNode value = honest.bodies.front().instructions.front();
    value.op = IrOp::Integer;
    value.type = IrType{TypeKind::Integer, "int64", no_symbol, {}};
    value.symbol = no_symbol;
    value.text = "7";
    value.operands.clear();
    value.body.clear();
    value.alternative.clear();
    value.type_arguments.clear();
    with_constant.static_constants.push_back({dependency, std::move(value)});
    const auto constant_message = identity_verdict(canonical, with_constant, library);
    check(constant_message.starts_with("E0706") &&
              constant_message.find("invalid prepared static constant") != std::string::npos,
          "a static constant owned by a generated dependency: got '" + constant_message + "'");
    // A law owned by the dependency: the law of examples/laws/boolean.nra,
    // lowered with the program, moved onto it.
    const auto laws = fs::canonical(environment.source_dir / "examples/laws/boolean.nra");
    auto with_law = lower_sources({canonical, laws}, {canonical.parent_path(), laws.parent_path()}, library);
    SymbolId law_dependency = no_symbol;
    for (SymbolId id = 0; id < with_law.symbols.size() && law_dependency == no_symbol; ++id) {
        const auto& symbol = with_law.symbols[id];
        if (symbol.kind == SymbolKind::Import && (symbol.name == "$primitive" || symbol.name == "$concurrent") &&
            !library_file_of(with_law, id).empty())
            law_dependency = id;
    }
    check(law_dependency != no_symbol && !with_law.laws.empty(), "the program has a law and a dependency");
    if (law_dependency == no_symbol || with_law.laws.empty()) return;
    check_equal(identity_verdict(canonical, with_law, library), std::string(), "the honest artifact with a law");
    with_law.laws.front().owner = law_dependency;
    const auto law_message = identity_verdict(canonical, with_law, library);
    // The law check of the artifact refuses it before the pairing.
    check(law_message.starts_with("E1409") && law_message.find("invalid or repeated law record") != std::string::npos,
          "a law owned by a generated dependency: got '" + law_message + "'");
}

// The half of the generated-dependency rule that is open (Tooling.md): whether
// the library file that holds a dependency reaches the module it names is not
// checked, so a .nir can give a library file a dependency on a listed module
// it never uses. That changes only the order in which the program's files
// initialize, and with it the start function's startup sequence. Pinned here
// so that closing the half is a visible change: such a forge is accepted, the
// image differs only in its start function, and the run is the honest run.
NEURA_TEST(nir, an_unused_generated_dependency_changes_only_the_startup_order) {
    const auto canonical = fs::canonical(environment.source_dir / "examples/concurrency/ui-command.nra");
    const auto library = environment.source_dir / "stdlib";
    const auto honest = lower_sources({canonical}, {canonical.parent_path()}, library);
    SymbolId model = no_symbol;
    SymbolId error_file = no_symbol;
    SymbolId console = no_symbol;
    for (SymbolId id = 0; id < honest.symbols.size(); ++id) {
        const auto& symbol = honest.symbols[id];
        if (model == no_symbol && symbol.kind == SymbolKind::Import && symbol.name == "$concurrent") model = id;
        if (symbol.kind == SymbolKind::File && symbol.library_path == "std/core/error.nra") error_file = id;
        if (symbol.kind == SymbolKind::Module && symbol.name == "Console" &&
            library_file_of(honest, id) == "std/io/console.nra")
            console = id;
    }
    check(model != no_symbol && error_file != no_symbol && console != no_symbol,
          "the program has a generated dependency, std/core/error.nra and Console");
    if (model == no_symbol || error_file == no_symbol || console == no_symbol) return;
    for (SymbolId id = 0; id < honest.symbols.size(); ++id)
        check(!(honest.symbols[id].kind == SymbolKind::Import && honest.symbols[id].type.symbol == console &&
                source_file(honest, id) == error_file),
              "std/core/error.nra does not depend on Console");
    auto forged = honest;
    auto dependency = honest.symbols[model];
    dependency.owner = error_file;
    dependency.span = honest.symbols[error_file].span;
    dependency.type = honest.symbols[console].type;
    forged.symbols.push_back(std::move(dependency));
    check_equal(identity_verdict(canonical, forged, library), std::string(), "the forged dependency is accepted");

    std::vector<std::uint8_t> honest_bytes;
    std::vector<std::uint8_t> forged_bytes;
    check_equal(built_image(honest, honest_bytes), std::string(), "the honest artifact builds");
    check_equal(built_image(forged, forged_bytes), std::string(), "the forged artifact builds");
    if (honest_bytes.empty() || forged_bytes.empty()) return;
    const auto honest_image = nvr::load(honest_bytes);
    const auto forged_image = nvr::load(forged_bytes);
    check(honest_bytes != forged_bytes, "the image differs");
    // What differs: the start function runs the startup items in the new
    // order, and the converter numbers types, constants, layouts, globals and
    // functions as it first meets them, starting with that function. So the
    // tables hold the same entries in another numbering: the same counts, the
    // same type shapes and constant payloads, and the same graphs, imports
    // and callbacks.
    check_equal(forged_image.graphs == honest_image.graphs, true, "the same graphs");
    // An import names its types by number, so it is compared through the
    // shapes of those types: the numbering is the converter's, not the import's.
    const auto import_shapes = [](const nvr::Image& image) {
        std::vector<std::tuple<std::string, std::uint32_t, std::vector<std::pair<int, int>>>> result;
        const auto shape = [&](std::uint32_t index) {
            return index < image.types.size()
                       ? std::pair{static_cast<int>(image.types[index].kind), static_cast<int>(image.types[index].width)}
                       : std::pair{-1, static_cast<int>(index)};
        };
        for (const auto& import : image.imports) {
            std::vector<std::pair<int, int>> types;
            for (const auto parameter : import.parameter_types) types.push_back(shape(parameter));
            types.push_back(shape(import.success_type));
            types.push_back(shape(import.error_type));
            result.emplace_back(import.name, import.interface_version, std::move(types));
        }
        return result;
    };
    check_equal(import_shapes(forged_image) == import_shapes(honest_image), true, "the same imports");
    check_equal(forged_image.callbacks == honest_image.callbacks, true, "the same callbacks");
    check_equal(forged_image.types.size(), honest_image.types.size(), "as many types");
    check_equal(forged_image.constants.size(), honest_image.constants.size(), "as many constants");
    check_equal(forged_image.layouts.size(), honest_image.layouts.size(), "as many layouts");
    check_equal(forged_image.globals.size(), honest_image.globals.size(), "as many globals");
    check_equal(forged_image.functions.size(), honest_image.functions.size(), "as many functions");
    const auto shapes = [](const nvr::Image& image) {
        std::multiset<std::pair<int, int>> result;
        for (const auto& type : image.types) result.emplace(static_cast<int>(type.kind), type.width);
        return result;
    };
    const auto payloads = [](const nvr::Image& image) {
        std::vector<std::string> result;
        for (const auto& constant : image.constants) result.emplace_back(constant.payload.begin(), constant.payload.end());
        std::ranges::sort(result);
        return result;
    };
    check(shapes(forged_image) == shapes(honest_image), "the same type shapes");
    check(payloads(forged_image) == payloads(honest_image), "the same constant payloads");

    for (const std::uint8_t tier : {std::uint8_t{0}, std::uint8_t{2}}) {
        const auto run_at = [&](const nvr::Image& image) {
            nvm::TierCache cache(image, {});
            nvm::RunLimits limits;
            limits.tier = tier;
            limits.tier_cache = tier == 0 ? nullptr : &cache;
            return run_captured(image, limits);
        };
        const auto expected = run_at(honest_image);
        const auto actual = run_at(forged_image);
        const auto label = "tier " + std::to_string(tier);
        check(expected.result.completed && expected.result.status == 0, label + ": the honest run completes");
        check_equal(describe_trap(actual.result, forged_image), describe_trap(expected.result, honest_image),
                    label + ": the same outcome");
        check_equal(actual.output, expected.output, label + ": the same output");
    }
}

namespace {

// One kind of metadata that a library file's copy in a .nir carries beside its
// declarations, bodies and constants' values: an attribute (a tag by its name),
// a signature field, payload names, a host binding, a prepared static constant
// or a law. Each kind is removed from the library files' symbols only.
struct MetadataKind {
    std::string name;
    std::function<bool(IrProgram&)> strip;
    // The reason the identity check gives when the kind is gone, besides the
    // verifier's refusal of what the copy then means (E0706).
    std::string reason;
};

std::string attribute_kind(const IrAttribute& attribute) {
    std::string name(attribute_info(attribute.id).name);
    if (attribute.id == AttributeId::Tag && attribute.value.items.size() > 1)
        name += " " + attribute.value.items[1].text;
    return name;
}

std::vector<MetadataKind> metadata_kinds(const IrProgram& program) {
    const auto in_library = [](const IrProgram& item, SymbolId id) { return !library_file_of(item, id).empty(); };
    const auto each_symbol = [in_library](auto change) {
        return [in_library, change](IrProgram& item) {
            bool changed = false;
            for (SymbolId id = 0; id < item.symbols.size(); ++id)
                if (in_library(item, id)) changed = change(item.symbols[id]) || changed;
            return changed;
        };
    };
    std::vector<MetadataKind> kinds;
    std::set<std::string> attributes;
    for (SymbolId id = 0; id < program.symbols.size(); ++id)
        if (in_library(program, id))
            for (const auto& attribute : program.symbols[id].attributes) attributes.insert(attribute_kind(attribute));
    for (const auto& name : attributes)
        kinds.push_back({name, each_symbol([name](IrSymbol& symbol) {
                             return std::erase_if(symbol.attributes, [&](const IrAttribute& attribute) {
                                        return attribute_kind(attribute) == name;
                                    }) != 0;
                         }),
                         "the symbol's attributes differ"});
    const auto field = [&](std::string name, auto member, auto absent, std::string reason) {
        kinds.push_back({std::move(name), each_symbol([member, absent](IrSymbol& symbol) {
                             if (symbol.*member == absent) return false;
                             symbol.*member = absent;
                             return true;
                         }),
                         std::move(reason)});
    };
    field("overload group", &IrSymbol::overload_group, no_symbol, "the symbol's overload_group differs");
    field("variadic", &IrSymbol::variadic, VariadicKind::None, "the symbol's variadic differs");
    field("singleton instance", &IrSymbol::singleton_instance, no_symbol, "the symbol's singleton_instance differs");
    kinds.push_back({"host binding", each_symbol([](IrSymbol& symbol) {
                         const bool bound = symbol.host_binding.has_value();
                         symbol.host_binding.reset();
                         return bound;
                     }),
                     "the symbol's host binding differs"});
    kinds.push_back({"payload names", each_symbol([](IrSymbol& symbol) {
                         const bool named = !symbol.payload_names.empty();
                         symbol.payload_names.clear();
                         return named;
                     }),
                     "the symbol's payload names differ"});
    kinds.push_back({"static constants", [in_library](IrProgram& item) {
                         return std::erase_if(item.static_constants, [&](const auto& entry) {
                                    return in_library(item, entry.field);
                                }) != 0;
                     },
                     "the library file has a static constant the artifact lacks"});
    kinds.push_back({"laws", [in_library](IrProgram& item) {
                         return std::erase_if(item.laws, [&](const IrLawRecord& law) {
                                    return in_library(item, law.owner);
                                }) != 0;
                     },
                     "the library file has a law the artifact lacks"});
    return kinds;
}

std::uint16_t written_minor(const IrProgram& program) {
    std::uint16_t minor = 0;
    read_nir(write_nir(program), "minor", &minor);
    return minor;
}

// A verifier refusal with the program's own names and numbers taken out, so
// that one reason stands for every symbol it is given for. The linker's own
// E0706 refusals of a malformed symbol table count as the verifier's.
std::string verifier_reason(const std::string& message) {
    const std::string_view code = "E0706: ";
    const std::string_view verifier = "invalid imported NeuraIR: ";
    if (!message.starts_with(code)) return {};
    const auto start = message.compare(code.size(), verifier.size(), verifier) == 0 ? code.size() + verifier.size()
                                                                                      : code.size();
    std::string reason;
    bool quoted = false;
    for (std::size_t i = start; i < message.size(); ++i) {
        const char c = message[i];
        if (c == '\'') {
            if (!quoted) reason += "'_'";
            quoted = !quoted;
        } else if (quoted) {
            continue;
        } else if (c >= '0' && c <= '9') {
            if (reason.empty() || reason.back() != 'N') reason += 'N';
        } else {
            reason += c;
        }
    }
    return reason;
}

// The verifier's reasons for a copy without one kind of metadata: what the
// copy then means is not valid NeuraIR (a `last` binding without its marker is
// a const being stored). The whole-library run lists every pair it meets.
const std::map<std::string, std::set<std::string>>& verifier_reasons() {
    static const std::map<std::string, std::set<std::string>> reasons{
        {"binding.last",
         {"store writes to const %N '_'", "a deferred initialization of %N '_' needs binding.last with deferred set",
          "field %N '_' of record %N '_' is not '_'"}},
        {"accessor.get", {"accessor %N '_' serves %N '_', which does not name it"}},
        {"accessor.set", {"accessor %N '_' serves %N '_', which does not name it"}},
        {"accessor.of", {"field %N '_' names %N '_' as an accessor that does not serve it"}},
        // A record keeps the record type kind, which only a class.record has.
        {"class.record", {"invalid type of '_' in .nir"}},
    };
    return reasons;
}

} // namespace

// A .nir's copy of a library file must hold everything the installed file
// has, at any format version: each kind of metadata removed alone, and all of
// them together, is refused with the reason the kind names (E0707), or by the
// verifier when the copy without it means something else (E0706). The copy is
// written at the earliest format version that encodes it, which is the lowest
// one the reader accepts for it. A file that holds none of a kind has nothing
// to remove, and its honest copy is accepted.
//
// The files: library files that, with everything above removed, are written
// below format 1.6 (where an earlier rule admitted the loss), chosen so that
// between them they hold every kind such a copy held there, one that holds
// none, and then one file for each other kind the library holds. The whole
// library runs with NEURA_NIR_STRIP_LIBRARY=1, through
// tests/tools/nir-strip-library.py.
NEURA_TEST(nir, a_library_copy_without_its_metadata_is_refused_at_any_format_version) {
    const auto library = fs::canonical(environment.source_dir / "stdlib");
    std::vector<std::string> relative{
        // Written below 1.6 with everything removed.
        "std/collections/sorting.nra",        // binding.last, kernel.binding, overload group, Pure, ThreadSafe, Since
        "std/digest/crc32.nra",               // Final, NoDiscard
        "std/text/scalars.nra",               // Inline
        "std/ui/internal/host.nra",           // host binding, Internal
        "std/crypto/internal/aes.nra",        // binding.last, whose removal the verifier refuses
        "std/net/internal/sockets.nra",       // nothing to remove: written at 1.3 as it is
        // The kinds that no file written below 1.6 holds. A record is one of
        // them: its generated text member joins strings, which is format 1.15.
        "std/reflect/core/memory-layout.nra", // class.record, generated, parameter.default, Immutable
        "std/concurrent/timer.nra",           // host binding, Hidden
        "std/crypto/asymmetric/x25519.nra",   // static.implements
        "std/net/tcp-listener.nra",           // accessor.get, accessor.set, accessor.of
        "std/collections/frozen.nra",         // variadic, Frozen
        "std/collections/array-list.nra",     // payload names, NotThreadSafe
        "std/desktop.nra",                    // class.shareable, synchronized, Synchronized
        "std/crypto/token/biscuit.nra",       // parameter.default.variant
        "std/ui/controls.nra",                // ui.factory
        "std/crypto/token/jws.nra",           // Sealed
    };
    const std::set<std::string> below_1_6(relative.begin(), relative.begin() + 5);
    const char* variable = std::getenv("NEURA_NIR_STRIP_LIBRARY");
    const bool whole = variable && std::string(variable) == "1";
    if (whole) {
        relative.clear();
        for (const auto& entry : fs::recursive_directory_iterator(library / "std"))
            if (entry.is_regular_file() && entry.path().extension() == ".nra")
                relative.push_back(fs::relative(entry.path(), library).generic_string());
        std::ranges::sort(relative);
    }
    std::set<std::string> covered;
    std::size_t cases = 0;
    std::vector<std::string> failures;
    // A refusal is the kind's own E0707 reason, or one of the verifier's
    // reasons listed for the kind.
    const auto judge = [&](const std::string& label, const std::string& message,
                           const std::vector<const MetadataKind*>& kinds) {
        for (const auto* kind : kinds) {
            if (message.starts_with("E0707") && message.find(kind->reason) != std::string::npos) return;
            const auto listed = verifier_reasons().find(kind->name);
            if (listed != verifier_reasons().end() && listed->second.contains(verifier_reason(message))) return;
        }
        failures.push_back(label + ": got '" + message + "'");
        if (const auto reason = verifier_reason(message); !reason.empty())
            for (const auto* kind : kinds)
                std::cout << "nir strip: unlisted verifier reason for " << kind->name << ": " << reason << "\n";
    };
    for (const auto& name : relative) {
        const auto file = library / name;
        const auto honest = lower_sources({file}, {}, library);
        check_equal(identity_verdict(file, honest, library), std::string(), name + ": the honest copy is accepted");
        auto all = honest;
        const auto kinds = metadata_kinds(honest);
        std::vector<const MetadataKind*> removed;
        for (const auto& kind : kinds) {
            auto stripped = honest;
            if (!kind.strip(stripped)) continue;
            kind.strip(all);
            removed.push_back(&kind);
            covered.insert(kind.name);
            if (whole) std::cout << "nir strip: " << name << ": " << kind.name << "\n";
            ++cases;
            judge(name + " without " + kind.name + " (format 1." + std::to_string(written_minor(stripped)) + ")",
                  identity_verdict(file, stripped, library), {&kind});
        }
        const auto message = identity_verdict(file, all, library);
        if (removed.empty()) {
            check_equal(message, std::string(), name + " has no metadata to remove");
            continue;
        }
        ++cases;
        const auto minor = written_minor(all);
        if (whole) std::cout << "nir strip: " << name << ": written at 1." << minor << " without its metadata\n";
        // A file that names a class type needs 1.21, where it is never
        // absent, and is written as 1.24.
        if (!whole && below_1_6.contains(name))
            check(minor < 6 || minor == nir_char_minor,
                  name + " without any metadata is written at 1." + std::to_string(minor));
        judge(name + " without any metadata (format 1." + std::to_string(minor) + ")", message, removed);
    }
    for (const auto& failure : failures) std::cout << "nir strip: FAILED " << failure << "\n";
    check(failures.empty(), std::to_string(failures.size()) + " copies were not refused as expected" +
                                (failures.empty() ? std::string() : ", first: " + failures.front()));
    if (whole) {
        std::cout << "nir strip: " << relative.size() << " library files, " << cases << " refusals checked\n";
        return;
    }
    // Every kind that a library file lowered alone holds (the whole-library
    // run lists them); singletons, prepared static constants and laws are in
    // none, and the next test removes the first two.
    for (const auto* kind : {"accessor.get", "accessor.of", "accessor.set", "binding.last", "class.record",
                             "class.shareable", "generated", "host binding", "kernel.binding", "overload group",
                             "parameter.default", "parameter.default.variant", "payload names", "static.implements",
                             "synchronized", "tag Final", "tag Frozen", "tag Hidden", "tag Immutable", "tag Inline",
                             "tag Internal", "tag NoDiscard", "tag NotThreadSafe", "tag Pure", "tag Sealed",
                             "tag Since", "tag Synchronized", "tag ThreadSafe", "ui.factory", "variadic"})
        check(covered.contains(kind), std::string("the files hold no ") + kind);
}

// The kinds that no installed library file holds when lowered alone
// (singletons, prepared static constants), in a library file of this
// test's own, linked onto the same file read from source. A law was compared
// at every version before; no library file declares one.
NEURA_TEST(nir, a_library_copy_without_metadata_the_installed_library_lacks_is_refused) {
    const std::string_view text = R"(
        export let Sample = module (
            export let Numeric = class (
                export static const Width: int = 16;
            );
            export let echo = func(x: int) -> int => x
                or func(x: string) -> string => x;
            export let count = func(values: ...int) -> int => values.length;
            export const Counter = singleton ();
            export const Mode = enum (Slow { speed: int }, Fast);
        );
    )";
    const auto unit = [&](std::string path) {
        std::vector<ParsedFile> files;
        auto source = parse(lex(text, path));
        source.library_path = "std/core/sample.nra";
        files.push_back(std::move(source));
        return lower(files);
    };
    const auto installed = unit("trusted/stdlib/std/core/sample.nra");
    const auto copy = read_nir(write_nir(unit("old/stdlib/std/core/sample.nra")), "copy.nir");
    const Span site{"consumer.nra", 1, 1};
    {
        auto destination = installed;
        link_ir(destination, copy, site);
    }
    std::set<std::string> covered;
    for (const auto& kind : metadata_kinds(copy)) {
        auto stripped = copy;
        if (!kind.strip(stripped)) continue;
        covered.insert(kind.name);
        auto destination = installed;
        std::string message;
        try {
            link_ir(destination, read_nir(write_nir(stripped), "copy.nir"), site);
        } catch (const Diagnostic& error) {
            message = std::string(error.code()) + ": " + error.what();
        }
        const auto listed = verifier_reasons().find(kind.name);
        check((message.starts_with("E0707") && message.find(kind.reason) != std::string::npos) ||
                  (listed != verifier_reasons().end() && listed->second.contains(verifier_reason(message))),
              "the sample without " + kind.name + " (format 1." + std::to_string(written_minor(stripped)) +
                  "): expected E0707 saying '" + kind.reason + "', got '" + message + "'");
    }
    for (const auto* kind : {"singleton instance", "static constants", "overload group", "variadic", "payload names"})
        check(covered.contains(kind), std::string("the sample holds no ") + kind);
}

// Payload names that nothing in the program observes are still written when
// the file needs format 1.13 or later for another reason (here a law, 1.16),
// and always for a standard library file, whose names the identity check
// compares with the installed file's.
NEURA_TEST(nir, payload_names_are_written_when_the_version_can_carry_them) {
    const auto library = fs::canonical(environment.source_dir / "stdlib");
    const auto directory = scratch_path("neura-nir-hidden-names");
    fs::remove_all(directory);
    fs::create_directories(directory);
    const auto with_law = directory / "hidden.nra";
    std::ofstream(with_law) << R"(let HiddenNames = module (
    const Mode = enum (Slow { speed: int }, Fast);
    let pick = func(fast: bool) -> Mode => if (fast) Mode.Fast else Mode.Slow { speed: 3 };
    export let DoubleInversion = law (
        for flag: bool;
        claim: { (!(!flag)) == flag : bool };
    );
        | proof: {
            match (flag) {
                false => {==},
                true => {==},
            }
        };
);
)";
    const auto with_library = directory / "breaker.nra";
    std::ofstream(with_library) << R"(import Std.Net.Resilience.CircuitBreaker as breaker;

let HiddenLibraryNames = module (
    let closed = func() -> bool => true;
);
)";
    const auto written = [&](const fs::path& file, std::string_view variant) {
        const auto program = lower_sources({fs::canonical(file)}, {directory}, library);
        std::uint16_t minor = 0;
        const auto reread = read_nir(write_nir(program), file.string() + ".nir", &minor);
        bool found = false;
        for (SymbolId id = 0; id < reread.symbols.size(); ++id) {
            const auto& symbol = reread.symbols[id];
            if (symbol.kind != SymbolKind::Variant || symbol.name != variant) continue;
            found = true;
            check(!symbol.payload_names.empty(),
                  file.filename().string() + ": " + std::string(variant) + " lost its payload names at 1." +
                      std::to_string(minor));
        }
        check(found, file.filename().string() + " declares " + std::string(variant));
        return std::pair{program, minor};
    };
    const auto [law_program, law_minor] = written(with_law, "Slow");
    check(!law_program.laws.empty(), "the program has a law");
    check(law_minor >= nir_laws_minor, "a law needs 1.16, got 1." + std::to_string(law_minor));
    const auto [library_program, library_minor] = written(with_library, "Time");
    check(library_minor >= nir_records_minor, "1." + std::to_string(library_minor));
    std::uint16_t ignored = 0;
    check_equal(identity_verdict(fs::canonical(with_library),
                                 read_nir(write_nir(library_program), "breaker.nir", &ignored), library),
                std::string(), "the library file's names link with the installed file's");
    fs::remove_all(directory);
}

// A library variant whose payloads have no names may not gain them in a
// .nir: names would change how its values print (`Found{value: x}` instead of
// `Found(x)`) and what reflection reports.
NEURA_TEST(nir, a_library_variant_gains_no_payload_names_in_a_nir) {
    const auto library = fs::canonical(environment.source_dir / "stdlib");
    const auto file = library / "std/program.nra";
    const auto honest = lower_sources({file}, {}, library);
    auto named = honest;
    bool found = false;
    for (SymbolId id = 0; id < named.symbols.size(); ++id) {
        auto& symbol = named.symbols[id];
        if (symbol.kind == SymbolKind::Variant && symbol.name == "Found" && symbol.payload_names.empty() &&
            !library_file_of(named, id).empty()) {
            symbol.payload_names = {"value"};
            found = true;
        }
    }
    check(found, "Std.Program.Environment.Lookup.Found has an unnamed payload");
    const auto message = identity_verdict(file, named, library);
    check(message.starts_with("E0707") && message.find("at 'Found'") != std::string::npos &&
              message.find("the symbol's payload names differ") != std::string::npos,
          "payload names added to a library variant: got '" + message + "'");
}

// The visibility rule of lowered NeuraIR (docs/Project.md, NeuraIR and optimization): a body
// outside the standard library's files reaches the library only as source
// could. Each case below edits the lowering of an honest program the way a
// hand-edited .nir could, using only declarations of the installed library
// files, so the identity check of a .nir input passes it; the lowered-IR
// boundary must refuse it.
namespace {

struct VisibilityFixture {
    fs::path directory;
    fs::path library;
    fs::path source;
    IrProgram honest;
    SymbolId main = no_symbol;

    explicit VisibilityFixture(const Environment& environment) {
        directory = scratch_path("neura-nir-library-visibility");
        fs::remove_all(directory);
        fs::create_directories(directory);
        source = directory / "honest.nra";
        std::ofstream(source) << R"(import Std.Io.Console as console;
import Std.Program as program;
import Std.Random.Random as random;
import Std.Collections.StringMap as string_maps;
import Std.Time.Stopwatch as stopwatches;
import Std.Time.Clock as clocks;
import * from Std.Core.Optional;

const work = func(x: int) -> int => x + 1;

// A program enum with a variant named Some, as the library's Optional has.
const Choice = enum<T> (Empty, Some(T));

let Timed = class : stopwatches.Stopwatch (
    export let init = func(clock: clocks.Clock) {
        super.init(clock);
    };
);

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line(random.seeded(1).next_uint64().to_string());
        last maybe = Optional<int32>.Some(3);
        console.print_line((maybe ?? 0).to_string());
        console.print_line(string_maps.create<int32>().size().to_string());
        scope (group) {
            let task = spawn work(41);
            console.print_line(task.join().to_string());
        }
        return program.ExitCode.Ok;
    };
);
)";
        library = fs::canonical(environment.source_dir / "stdlib");
        source = fs::canonical(source);
        honest = lower_sources({source}, {source.parent_path()}, library);
        for (SymbolId id = 0; id < honest.symbols.size(); ++id)
            if (honest.symbols[id].name == "main" && !library_declaration(honest, id)) main = id;
    }
    ~VisibilityFixture() { fs::remove_all(directory); }

    std::string file_of(const IrProgram& program, SymbolId id) const {
        const auto file = source_file(program, id);
        return file == no_symbol ? std::string() : program.symbols[file].library_path;
    }

    // The first node of the library file `path`, or of the program when
    // `path` is empty, that `match` accepts.
    std::optional<IrNode> find(std::string_view path, const std::function<bool(const IrNode&)>& match) const {
        std::optional<IrNode> found;
        std::function<void(const IrNode&)> walk = [&](const IrNode& node) {
            if (!found && match(node)) found = node;
            for (const auto* region : {&node.operands, &node.body, &node.alternative})
                for (const auto& child : *region) walk(child);
        };
        for (const auto& body : honest.bodies)
            if (file_of(honest, body.owner) == path)
                for (const auto& node : body.instructions) walk(node);
        return found;
    }

    SymbolId symbol_named(std::string_view path, std::string_view owner, std::string_view name) const {
        for (SymbolId id = 0; id < honest.symbols.size(); ++id) {
            const auto& item = honest.symbols[id];
            if (item.name == name && item.owner < honest.symbols.size() && honest.symbols[item.owner].name == owner &&
                file_of(honest, id) == path)
                return id;
        }
        return no_symbol;
    }

    // `statement` as the first statement of main.
    IrProgram with_statement(IrNode statement) const {
        auto program = honest;
        IrNode discard{};
        discard.op = IrOp::Discard;
        discard.type = IrType{TypeKind::Void, "void", no_symbol, {}};
        discard.span = statement.span;
        discard.symbol = no_symbol;
        discard.operands.push_back(std::move(statement));
        for (auto& body : program.bodies)
            if (body.owner == main) body.instructions.insert(body.instructions.begin(), std::move(discard));
        return program;
    }

    // A declaration added to the program's module.
    SymbolId add_declaration(IrProgram& program, IrSymbol symbol) const {
        symbol.owner = program.symbols[main].owner;
        symbol.span = program.symbols[main].span;
        program.symbols.push_back(std::move(symbol));
        return program.symbols.size() - 1;
    }
};

bool in_range(const IrProgram& program, SymbolId id) { return id < program.symbols.size(); }

IrNode literal(IrOp op, IrType type, std::string text, const Span& span) {
    IrNode node{};
    node.op = op;
    node.type = std::move(type);
    node.span = span;
    node.symbol = no_symbol;
    node.text = std::move(text);
    return node;
}

// A copy of `node` whose loads of locals are literals of their type.
IrNode with_literals(IrNode node) {
    if (node.op == IrOp::Load && node.operands.empty()) {
        if (node.type.kind == TypeKind::Integer) return literal(IrOp::Integer, node.type, "0", node.span);
        if (node.type.kind == TypeKind::String) return literal(IrOp::String, node.type, "x", node.span);
    }
    for (auto& operand : node.operands) operand = with_literals(std::move(operand));
    return node;
}

IrNode with_discard(IrNode value) {
    IrNode discard{};
    discard.op = IrOp::Discard;
    discard.type = IrType{TypeKind::Void, "void", no_symbol, {}};
    discard.span = value.span;
    discard.symbol = no_symbol;
    discard.operands.push_back(std::move(value));
    return discard;
}

bool scalar_operands(const IrNode& node) {
    return std::ranges::all_of(node.operands, [](const IrNode& operand) {
        return operand.type.kind == TypeKind::Integer || operand.type.kind == TypeKind::String ||
               operand.type.kind == TypeKind::Module;
    });
}

} // namespace

NEURA_TEST(nir, program_bodies_reach_the_library_only_as_source_can) {
    VisibilityFixture fixture(environment);
    const auto& honest = fixture.honest;
    check(fixture.main != no_symbol, "the program has a main function");
    check(verify_ir(honest).empty(), "the honest program is valid NeuraIR");
    check(verify_library_visibility(honest).empty(), "the honest program passes the visibility rule");
    if (fixture.main == no_symbol) return;

    // Each forge must be refused at the lowered-IR boundary, by the rule
    // (`by_rule`) or, where the verifier already refuses the shape, by it.
    // Every case is tried, and the cases that were not refused are listed
    // together.
    std::vector<std::string> problems;
    const auto refused = [&](const IrProgram& program, std::string_view label, std::string_view named,
                             bool by_rule = true) {
        const std::string name(label);
        const auto structural = verify_ir(program);
        if (!by_rule) {
            if (structural.empty()) problems.push_back(name + ": the verifier accepts it");
            return;
        }
        if (!structural.empty()) {
            problems.push_back(name + ": not otherwise valid NeuraIR: " + structural.front().message);
            return;
        }
        const auto visibility = verify_library_visibility(program);
        if (visibility.empty()) {
            problems.push_back(name + ": not refused");
            return;
        }
        if (visibility.front().message.find(named) == std::string::npos)
            problems.push_back(name + ": expected an issue naming " + std::string(named) + ", got '" +
                               visibility.front().message + "'");
        // The same program as a .nir input: the identity check passes it,
        // and the boundary refuses it with E0899.
        const auto bytes = write_nir(program);
        const auto file = (fixture.directory / "forged.nir").string();
        try {
            check_artifact_library(file, bytes, fixture.library);
        } catch (const Diagnostic& error) {
            problems.push_back(name + ": the identity check refused it: " + error.what());
            return;
        }
        try {
            backend::build(read_nir(bytes, file));
            problems.push_back(name + ": the forged .nir was built");
        } catch (const Diagnostic& error) {
            // The build stops on the rule's own first issue.
            if (std::string(error.code()) != "E0899" ||
                std::string(error.what()).find(visibility.front().message) == std::string::npos)
                problems.push_back(name + ": unexpected " + std::string(error.code()) + ": " + error.what());
        }
    };

    const std::string random_file = "std/random/random.nra";
    const auto seal = fixture.symbol_named(random_file, "Random", "Seal");
    check(seal != no_symbol, "random.nra has its Seal");
    const auto seal_type = honest.symbols[seal].type;
    const Span span = honest.symbols[fixture.main].span;

    // 1. The library's own `new(Seal.Token, a, b, c, d)`: a named variant.
    const auto allocation = fixture.find(random_file, [&](const IrNode& node) {
        return node.op == IrOp::Allocate && in_range(honest, node.symbol) &&
               honest.symbols[honest.symbols[node.symbol].owner].name == "Random";
    });
    check(allocation.has_value(), "random.nra allocates a Random");
    if (!allocation) return;
    const auto sealed = with_literals(*allocation);
    refused(fixture.with_statement(sealed), "sealed allocation", "Random.Seal");

    // 2. A call of the unexported `mix`: a named function.
    const auto mix = fixture.find(random_file, [&](const IrNode& node) {
        return (node.op == IrOp::Call || node.op == IrOp::VirtualCall) && in_range(honest, node.symbol) &&
               honest.symbols[node.symbol].name == "mix";
    });
    check(mix.has_value(), "random.nra calls its mix");
    if (mix) {
        // In main, the call names the Random module, as a call through the
        // module from outside it is written; main's own receiver is Main.
        auto call = with_literals(*mix);
        for (auto& operand : call.operands)
            if (operand.op == IrOp::Receiver) operand.op = IrOp::Reference;
        refused(fixture.with_statement(std::move(call)), "private call", "Random.mix");
    }

    // 3. A value of the seal made from nothing: an integer, a nil or a
    // conversion typed as the enum (the verifier refuses each shape), or a
    // nil of an internal class (the rule refuses it).
    {
        auto from_integer = sealed;
        from_integer.operands.front() = literal(IrOp::Integer, seal_type, "0", span);
        refused(fixture.with_statement(from_integer), "seal from an integer", "", false);
        auto converted = sealed;
        IrNode convert = literal(IrOp::Convert, seal_type, "", span);
        convert.operands.push_back(literal(IrOp::Integer, IrType{TypeKind::Integer, "int32", no_symbol, {}}, "0", span));
        converted.operands.front() = std::move(convert);
        refused(fixture.with_statement(converted), "seal from a conversion", "", false);
        auto nil_seal = sealed;
        nil_seal.operands.front() = literal(IrOp::Nil, seal_type, "", span);
        refused(fixture.with_statement(nil_seal), "seal from nil", "", false);
    }
    SymbolId internal_class = no_symbol;
    {
        const LibraryVisibility visibility(honest);
        for (SymbolId id = 0; id < honest.symbols.size() && internal_class == no_symbol; ++id)
            if (honest.symbols[id].kind == SymbolKind::Class && honest.symbols[id].generics.empty() &&
                !honest.symbols[id].name.starts_with('$') && visibility.internal(id))
                internal_class = id;
    }
    check(internal_class != no_symbol, "the program links a library-internal class");
    if (internal_class != no_symbol) {
        refused(fixture.with_statement(literal(IrOp::Nil, honest.symbols[internal_class].type, "", span)),
                "nil of an internal class", honest.symbols[internal_class].name);
    }

    // 4. Collections: a literal whose element is a forged seal, and an array
    // of a repeated forged seal, are refused through their element.
    {
        IrNode list = literal(IrOp::Collection, IrType{TypeKind::List, {}, no_symbol, {seal_type}}, "", span);
        list.operands.push_back(sealed.operands.front());
        refused(fixture.with_statement(list), "collection of a named variant", "Random.Seal");
        IrNode repeat = literal(IrOp::RepeatCollection, IrType{TypeKind::List, {}, no_symbol, {seal_type}}, "", span);
        repeat.operands.push_back(literal(IrOp::Integer, IrType{TypeKind::Integer, "uint64", no_symbol, {}}, "3", span));
        repeat.operands.push_back(sealed.operands.front());
        refused(fixture.with_statement(repeat), "repeated named variant", "Random.Seal");
    }

    // 5. A generic instance with the seal as its argument.
    {
        const auto some = fixture.find("", [&](const IrNode& node) { return node.op == IrOp::EnumConstruct; });
        check(some.has_value(), "the program builds an Optional<int32>");
        if (some) {
            auto forged = *some;
            forged.type.arguments = {seal_type};
            forged.operands = {sealed.operands.front()};
            refused(fixture.with_statement(forged), "Optional<Seal>", "Random.Seal");
        }
    }

    // 6. Declarations of the program: a global or field holding a seal by
    // default, a class whose base is internal, an alias of the seal.
    {
        auto program = honest;
        IrSymbol global{};
        global.kind = SymbolKind::Global;
        global.name = "forged";
        global.type = seal_type;
        fixture.add_declaration(program, std::move(global));
        refused(program, "global of the seal type", "Random.Seal");
    }
    if (internal_class != no_symbol) {
        auto program = honest;
        IrSymbol derived{};
        derived.kind = SymbolKind::Class;
        derived.name = "Derived";
        derived.base = internal_class;
        const auto id = fixture.add_declaration(program, std::move(derived));
        program.symbols[id].type = IrType{TypeKind::Object, "Derived", id, {}};
        refused(program, "class with an internal base", honest.symbols[internal_class].name);
    }
    {
        // An alias in a program file names the seal: it does not make the
        // seal visible, and the alias itself is refused.
        auto program = fixture.with_statement(sealed);
        IrSymbol alias{};
        alias.kind = SymbolKind::Alias;
        alias.name = "Seal";
        alias.exported = true;
        alias.type = seal_type;
        fixture.add_declaration(program, std::move(alias));
        check(LibraryVisibility(program).internal(seal), "a program-file alias does not make the seal visible");
        refused(program, "program-file alias", "Random.Seal");
    }

    // 7. A program function that declares the seal type is accepted, since a
    // value can reach it only from a checked producer; one whose result is
    // made from nothing is refused through that producer.
    {
        auto program = honest;
        IrSymbol parameter{};
        parameter.kind = SymbolKind::Parameter;
        parameter.name = "token";
        parameter.type = seal_type;
        parameter.owner = fixture.main;
        parameter.span = span;
        program.symbols.push_back(std::move(parameter));
        IrSymbol local{};
        local.kind = SymbolKind::Local;
        local.name = "kept";
        local.type = seal_type;
        local.owner = fixture.main;
        local.span = span;
        program.symbols.push_back(std::move(local));
        check(verify_library_visibility(program).empty(), "a parameter or local of the seal type is accepted");
    }

    // 8. A member reached through a value: an unexported field of Random.
    {
        const auto field = fixture.find(random_file, [&](const IrNode& node) {
            return node.op == IrOp::Field && in_range(honest, node.symbol) && !honest.symbols[node.symbol].exported &&
                   honest.symbols[honest.symbols[node.symbol].owner].name == "Random";
        });
        const auto seeded = fixture.find("", [&](const IrNode& node) {
            return (node.op == IrOp::Call || node.op == IrOp::VirtualCall) && in_range(honest, node.symbol) &&
                   honest.symbols[node.symbol].name == "seeded";
        });
        check(field.has_value() && seeded.has_value(), "random.nra reads an unexported field; main calls seeded");
        if (field && seeded) {
            auto read = *field;
            read.operands = {*seeded};
            refused(fixture.with_statement(read), "unexported field through a value",
                    honest.symbols[field->symbol].name);
        }
    }

    // 9. An exported function of a module programs cannot import, called
    // with a value as its first argument: a named reference, not a member.
    {
        const auto call = [&]() -> std::optional<IrNode> {
            for (const auto& body : honest.bodies) {
                if (fixture.file_of(honest, body.owner).empty()) continue;
                const auto found = fixture.find(fixture.file_of(honest, body.owner), [&](const IrNode& node) {
                    if ((node.op != IrOp::Call && node.op != IrOp::VirtualCall) || !in_range(honest, node.symbol) ||
                        node.operands.empty())
                        return false;
                    const auto& target = honest.symbols[node.symbol];
                    const auto path = fixture.file_of(honest, node.symbol);
                    return target.exported && in_range(honest, target.owner) &&
                           honest.symbols[target.owner].kind == SymbolKind::Module &&
                           path.find("/internal/") != std::string::npos && target.generics.empty() &&
                           scalar_operands(node) && std::ranges::any_of(node.operands, [](const IrNode& operand) {
                               return operand.type.kind != TypeKind::Module;
                           });
                });
                if (found) return found;
            }
            return std::nullopt;
        }();
        check(call.has_value(), "the library calls an exported function of an internal module");
        if (call) refused(fixture.with_statement(with_literals(*call)), "internal module function", honest.symbols[call->symbol].name);
    }

    // 10. Task and Scope constructors outside the shapes lowering makes.
    {
        const auto task = fixture.find("", [&](const IrNode& node) {
            return node.op == IrOp::Allocate && in_range(honest, node.symbol) &&
                   fixture.file_of(honest, node.symbol) == "std/concurrent/task.nra";
        });
        const auto scope = fixture.find("", [&](const IrNode& node) {
            return node.op == IrOp::Allocate && in_range(honest, node.symbol) &&
                   fixture.file_of(honest, node.symbol) == "std/concurrent/scope.nra";
        });
        check(task.has_value() && scope.has_value(), "lowering allocates a Task and a Scope");
        const IrType id_type{TypeKind::Integer, "uint64", no_symbol, {}};
        if (task) {
            auto forged = *task;
            forged.operands = {literal(IrOp::Integer, id_type, "1", span)};
            refused(fixture.with_statement(forged), "Task around a chosen identity", "Task.init");
        }
        if (scope) {
            auto forged = *scope;
            forged.operands = {literal(IrOp::Integer, id_type, "1", span)};
            refused(fixture.with_statement(forged), "Scope around a chosen identity", "Scope.init");
        }
    }

    // 11. Values of sealed types without the named seal: a Task<Seal> around
    // a real Spawn, a Random allocated without running a constructor, a
    // program class extending the final Random or the sealed-only StringMap
    // without running their constructors, a write of a fixed library field,
    // a program class with a field of the seal type, an unpack from any to
    // the seal.
    {
        const auto task = fixture.find("", [&](const IrNode& node) {
            return node.op == IrOp::Allocate && in_range(honest, node.symbol) &&
                   fixture.file_of(honest, node.symbol) == "std/concurrent/task.nra";
        });
        if (task) {
            // The program's own `let task = spawn work(41);` in its scope,
            // typed Task<Seal>, and `task.join()` kept as a Seal: the spawned
            // function still returns an int32.
            auto program = honest;
            const auto is_join = [&](const IrNode& node) {
                return (node.op == IrOp::Call || node.op == IrOp::VirtualCall) && in_range(program, node.symbol) &&
                       program.symbols[node.symbol].name == "join";
            };
            std::function<std::optional<IrNode>(const IrNode&)> join_in = [&](const IrNode& node) -> std::optional<IrNode> {
                if (is_join(node)) return node;
                for (const auto* region : {&node.operands, &node.body, &node.alternative})
                    for (const auto& child : *region)
                        if (auto found = join_in(child)) return found;
                return std::nullopt;
            };
            std::function<void(IrNode&)> retype = [&](IrNode& node) {
                if (node.op == IrOp::Allocate && in_range(program, node.symbol) &&
                    fixture.file_of(program, node.symbol) == "std/concurrent/task.nra")
                    node.type.arguments = {seal_type};
                if (node.op == IrOp::Initialize && !node.operands.empty() && node.operands.front().op == IrOp::Allocate &&
                    in_range(program, node.symbol) &&
                    fixture.file_of(program, node.operands.front().symbol) == "std/concurrent/task.nra")
                    program.symbols[node.symbol].type.arguments = {seal_type};
                if (node.op == IrOp::Load && in_range(program, node.symbol) &&
                    program.symbols[node.symbol].type.name.starts_with("Task"))
                    node.type = program.symbols[node.symbol].type;
                if (node.op == IrOp::TaskScope)
                    for (auto& statement : node.body)
                        if (statement.op != IrOp::Initialize)
                            if (auto join = join_in(statement)) {
                                join->type = seal_type;
                                IrNode discard{};
                                discard.op = IrOp::Discard;
                                discard.type = IrType{TypeKind::Void, "void", no_symbol, {}};
                                discard.span = statement.span;
                                discard.symbol = no_symbol;
                                discard.operands.push_back(std::move(*join));
                                statement = std::move(discard);
                            }
                for (auto* region : {&node.operands, &node.body, &node.alternative})
                    for (auto& child : *region) retype(child);
            };
            for (auto& body : program.bodies)
                if (body.owner == fixture.main)
                    for (auto& node : body.instructions) retype(node);
            refused(program, "Task<Seal> around a real spawn", "Random.Seal");
        }
        const auto random_class = fixture.symbol_named(random_file, "Random", "Random");
        auto bare = literal(IrOp::Allocate, honest.symbols[random_class].type, "", span);
        // The verifier refuses it first: Random's only constructor takes
        // arguments.
        refused(fixture.with_statement(bare), "Random without a constructor", "Random", false);
        const auto string_map = fixture.symbol_named("std/collections/string-map.nra", "StringMap", "StringMap");
        for (const auto base : {random_class, string_map}) {
            if (base == no_symbol) continue;
            auto program = honest;
            IrSymbol derived{};
            derived.kind = SymbolKind::Class;
            derived.name = "Derived";
            derived.base = base;
            derived.exported = true;
            const auto id = fixture.add_declaration(program, std::move(derived));
            program.symbols[id].type = IrType{TypeKind::Object, "Derived", id, {}};
            // Allocated, it would run no constructor of the base's: the
            // verifier refuses the allocation, as source refuses `new`.
            IrNode allocation = literal(IrOp::Allocate, program.symbols[id].type, "", span);
            IrNode discard = literal(IrOp::Discard, IrType{TypeKind::Void, "void", no_symbol, {}}, "", span);
            discard.operands.push_back(std::move(allocation));
            for (auto& body : program.bodies)
                if (body.owner == fixture.main) body.instructions.insert(body.instructions.begin(), discard);
            refused(program, "class extending " + honest.symbols[base].name + " without its constructor",
                    honest.symbols[base].name, false);
        }
        SymbolId fixed = no_symbol;
        for (SymbolId id = 0; id < honest.symbols.size() && fixed == no_symbol; ++id) {
            const auto& item = honest.symbols[id];
            if (item.kind == SymbolKind::Field && item.exported && library_declaration(honest, id) &&
                (item.constant || find_attribute(item, AttributeId::BindingLast)) &&
                (item.type.kind == TypeKind::Integer || item.type.kind == TypeKind::String) &&
                in_range(honest, item.owner) && honest.symbols[item.owner].kind == SymbolKind::Class &&
                honest.symbols[item.owner].generics.empty())
                fixed = id;
        }
        check(fixed != no_symbol, "the library has an exported fixed field");
        if (fixed != no_symbol) {
            const auto& field = honest.symbols[fixed];
            IrNode destination = literal(IrOp::Field, field.type, "", span);
            destination.symbol = fixed;
            destination.operands.push_back(literal(IrOp::Nil, honest.symbols[field.owner].type, "", span));
            IrNode store = literal(IrOp::Store, IrType{TypeKind::Void, "void", no_symbol, {}}, "", span);
            store.operands.push_back(std::move(destination));
            store.operands.push_back(field.type.kind == TypeKind::Integer
                                         ? literal(IrOp::Integer, field.type, "0", span)
                                         : literal(IrOp::String, field.type, "x", span));
            auto program = honest;
            for (auto& body : program.bodies)
                if (body.owner == fixture.main) body.instructions.insert(body.instructions.begin(), store);
            // A store to a `last` field outside its class's constructor is
            // invalid NeuraIR wherever it stands, so the verifier refuses it
            // before the rule.
            refused(program, "write of a fixed library field", field.name, false);
        }
        // A write of a `let` field the library does not export, of a value
        // the program holds: valid NeuraIR, refused by the rule itself.
        const auto s0 = fixture.symbol_named(random_file, "Random", "s0");
        const auto seeded = fixture.find("", [&](const IrNode& node) {
            return (node.op == IrOp::Call || node.op == IrOp::VirtualCall) && in_range(honest, node.symbol) &&
                   honest.symbols[node.symbol].name == "seeded";
        });
        check(s0 != no_symbol && !honest.symbols[s0].exported && !honest.symbols[s0].constant &&
                  !find_attribute(honest.symbols[s0], AttributeId::BindingLast) && seeded.has_value(),
              "Random has the unexported let field s0, and main calls seeded");
        if (s0 != no_symbol && seeded) {
            const auto& field = honest.symbols[s0];
            IrNode destination = literal(IrOp::Field, field.type, "", span);
            destination.symbol = s0;
            destination.operands.push_back(*seeded);
            IrNode store = literal(IrOp::Store, IrType{TypeKind::Void, "void", no_symbol, {}}, "", span);
            store.operands.push_back(std::move(destination));
            store.operands.push_back(literal(IrOp::Integer, field.type, "0", span));
            auto program = honest;
            for (auto& body : program.bodies)
                if (body.owner == fixture.main) body.instructions.insert(body.instructions.begin(), store);
            refused(program, "write of an unexported let library field", "s0");
        }
        {
            auto program = honest;
            IrSymbol holder{};
            holder.kind = SymbolKind::Class;
            holder.name = "Holder";
            holder.exported = true;
            const auto id = fixture.add_declaration(program, std::move(holder));
            program.symbols[id].type = IrType{TypeKind::Object, "Holder", id, {}};
            IrSymbol field{};
            field.kind = SymbolKind::Field;
            field.name = "seal";
            field.exported = true;
            field.type = seal_type;
            field.owner = id;
            field.span = span;
            program.symbols.push_back(std::move(field));
            refused(program, "program class field of the seal type", "Random.Seal");
            auto result_field = program;
            const auto result = fixture.find("", [&](const IrNode& node) { return node.op == IrOp::EnumConstruct; });
            if (result) {
                result_field.symbols.back().type = result->type;
                result_field.symbols.back().type.arguments = {seal_type};
                refused(result_field, "program class field of Optional<Seal>", "Random.Seal");
            }
        }
        {
            // The verifier refuses an unpack outside its tag test; the rule
            // refuses the type as a named reference whatever the shape.
            IrNode unpack = literal(IrOp::AnyUnpack, seal_type, "", span);
            unpack.operands.push_back(literal(IrOp::Nil, IrType{TypeKind::Any, "any", no_symbol, {}}, "", span));
            const auto issues = verify_library_visibility(fixture.with_statement(unpack));
            if (issues.empty() || issues.front().message.find("Random.Seal") == std::string::npos)
                problems.push_back("unpack to the seal: not refused by the rule");
        }
    }

    // 12. Stated types of program declarations, projections and base
    // constructors: a program enum whose variant holds
    // the seal, a projection of the seal out of a value of another variant,
    // a type parameter bounded by an internal type, a class implementing an
    // internal interface, and a constructor that does not first run its
    // library base's.
    {
        auto program = honest;
        IrSymbol forge{};
        forge.kind = SymbolKind::Enum;
        forge.name = "Forge";
        const auto forge_id = fixture.add_declaration(program, std::move(forge));
        program.symbols[forge_id].type = IrType{TypeKind::Enum, "Forge", forge_id, {}};
        const auto forge_type = program.symbols[forge_id].type;
        IrSymbol hold{};
        hold.kind = SymbolKind::Variant;
        hold.name = "Hold";
        hold.owner = forge_id;
        hold.span = span;
        hold.exported = true;
        hold.payload_types = {seal_type};
        hold.type = forge_type;
        program.symbols.push_back(std::move(hold));
        const auto hold_id = static_cast<SymbolId>(program.symbols.size() - 1);
        IrSymbol empty{};
        empty.kind = SymbolKind::Variant;
        empty.name = "Empty";
        empty.owner = forge_id;
        empty.span = span;
        empty.exported = true;
        empty.type = forge_type;
        program.symbols.push_back(std::move(empty));
        const auto empty_id = static_cast<SymbolId>(program.symbols.size() - 1);
        IrSymbol box{};
        box.kind = SymbolKind::Local;
        box.name = "box";
        box.owner = fixture.main;
        box.span = span;
        box.constant = true;
        box.type = forge_type;
        program.symbols.push_back(std::move(box));
        const auto box_id = static_cast<SymbolId>(program.symbols.size() - 1);
        IrNode initialize = literal(IrOp::Initialize, IrType{TypeKind::Void, "void", no_symbol, {}}, "", span);
        initialize.symbol = box_id;
        IrNode value = literal(IrOp::EnumConstruct, forge_type, "", span);
        value.symbol = empty_id;
        initialize.operands.push_back(std::move(value));
        IrNode load = literal(IrOp::Load, forge_type, "", span);
        load.symbol = box_id;
        IrNode project = literal(IrOp::EnumProject, seal_type, "0", span);
        project.symbol = hold_id;
        project.operands.push_back(load);
        auto forged = sealed;
        forged.operands.front() = project;
        for (auto& body : program.bodies)
            if (body.owner == fixture.main) {
                body.instructions.insert(body.instructions.begin(), with_discard(forged));
                body.instructions.insert(body.instructions.begin(), initialize);
            }
        refused(program, "program enum with a seal payload", "Random.Seal");
        const auto issues = verify_library_visibility(program);
        const auto said = [&](std::string_view text) {
            return std::ranges::any_of(issues, [&](const VerificationIssue& issue) {
                return issue.message.find(text) != std::string::npos;
            });
        };
        if (!said("payload")) problems.push_back("program enum with a seal payload: the payload is not refused");
        if (!said("projection")) problems.push_back("program enum with a seal payload: the projection is not refused");
        // The same projection under its own test is not refused as a
        // projection (only the payload declaration is).
        auto guarded = program;
        for (auto& body : guarded.bodies) {
            if (body.owner != fixture.main) continue;
            auto statement = std::move(body.instructions[1]);
            IrNode tag = literal(IrOp::EnumTag, IrType{TypeKind::Integer, "uint32", no_symbol, {}}, "", span);
            tag.operands.push_back(load);
            IrNode test = literal(IrOp::Binary, IrType{TypeKind::Bool, "bool", no_symbol, {}}, "==", span);
            test.operands.push_back(std::move(tag));
            test.operands.push_back(literal(IrOp::Integer, IrType{TypeKind::Integer, "uint32", no_symbol, {}}, "0", span));
            IrNode branch = literal(IrOp::Branch, IrType{TypeKind::Void, "void", no_symbol, {}}, "", span);
            branch.operands.push_back(std::move(test));
            branch.body.push_back(std::move(statement));
            body.instructions[1] = std::move(branch);
        }
        const auto guarded_issues = verify_library_visibility(guarded);
        if (std::ranges::any_of(guarded_issues, [](const VerificationIssue& issue) {
                return issue.message.find("projection") != std::string::npos;
            }))
            problems.push_back("a projection under its own test was refused");
        const auto projection_refused = [&](const IrProgram& edited) {
            return std::ranges::any_of(verify_library_visibility(edited), [](const VerificationIssue& issue) {
                return issue.message.find("projection") != std::string::npos;
            });
        };
        // A `match` expression saves the tag in a constant local and tests
        // that: the same guard.
        {
            auto saved = guarded;
            IrSymbol tag_local{};
            tag_local.kind = SymbolKind::Local;
            tag_local.name = "tag";
            tag_local.owner = fixture.main;
            tag_local.span = span;
            tag_local.constant = true;
            tag_local.type = IrType{TypeKind::Integer, "uint32", no_symbol, {}};
            saved.symbols.push_back(tag_local);
            const auto tag_id = static_cast<SymbolId>(saved.symbols.size() - 1);
            for (auto& body : saved.bodies) {
                if (body.owner != fixture.main) continue;
                auto& test = body.instructions[1].operands.front();
                IrNode keep = literal(IrOp::Initialize, IrType{TypeKind::Void, "void", no_symbol, {}}, "", span);
                keep.symbol = tag_id;
                keep.operands.push_back(test.operands.front());
                IrNode read = literal(IrOp::Load, tag_local.type, "", span);
                read.symbol = tag_id;
                test.operands.front() = std::move(read);
                body.instructions.insert(body.instructions.begin() + 1, std::move(keep));
            }
            if (const auto structural = verify_ir(saved); !structural.empty())
                problems.push_back("a saved tag test: not valid NeuraIR: " + structural.front().message);
            else if (projection_refused(saved))
                problems.push_back("a projection under a test of its saved tag was refused");
        }
        // A deferred `last` local is constant but receives its value by
        // stores, which the verifier does not count: a store inside the
        // tested region replaces the variant the test saw, so a test of it
        // guards nothing.
        {
            auto restored = guarded;
            set_attribute(restored.symbols[box_id], AttributeId::BindingLast, attribute_bool(true));
            for (auto& body : restored.bodies) {
                if (body.owner != fixture.main) continue;
                auto& declare = body.instructions[0];
                IrNode store = literal(IrOp::Store, IrType{TypeKind::Void, "void", no_symbol, {}}, "", span);
                store.operands.push_back(load);
                store.operands.push_back(std::move(declare.operands.front()));
                declare.operands.clear();
                body.instructions.insert(body.instructions.begin() + 1, store);
                // The tested region first stores the payload-less variant again.
                body.instructions[2].body.insert(body.instructions[2].body.begin(), store);
            }
            if (const auto structural = verify_ir(restored); !structural.empty())
                problems.push_back("a deferred local stored again: not valid NeuraIR: " + structural.front().message);
            else if (!projection_refused(restored))
                problems.push_back("a projection under a test of a deferred local that is stored again was not refused");
        }
    }
    {
        auto program = honest;
        IrSymbol parameter{};
        parameter.kind = SymbolKind::TypeParameter;
        parameter.name = "T";
        parameter.bound = seal_type;
        parameter.owner = fixture.main;
        parameter.span = span;
        program.symbols.push_back(std::move(parameter));
        refused(program, "type parameter bounded by the seal", "Random.Seal");
    }

    // 13. The unguarded projection of Some that the rule admits is the
    // present value of the library's Optional of a class or interface: it
    // gives nil, never another object. Of an optional of an internal enum it
    // gives the enum's first variant, Seal.Token, which is the capability;
    // and a program enum with a variant named Some is not the library's
    // Optional, whatever its argument. Both projections are refused.
    {
        const auto optional_some = fixture.find("", [&](const IrNode& node) {
            return node.op == IrOp::EnumConstruct && in_range(honest, node.symbol) &&
                   honest.symbols[node.symbol].name == "Some";
        });
        SymbolId choice = no_symbol;
        for (SymbolId id = 0; id < honest.symbols.size() && choice == no_symbol; ++id)
            if (honest.symbols[id].kind == SymbolKind::Enum && honest.symbols[id].name == "Choice" &&
                fixture.file_of(honest, id).empty())
                choice = id;
        const auto variant_of = [&](SymbolId owner, std::string_view name) {
            for (SymbolId id = 0; id < honest.symbols.size(); ++id)
                if (honest.symbols[id].kind == SymbolKind::Variant && honest.symbols[id].owner == owner &&
                    honest.symbols[id].name == name)
                    return id;
            return no_symbol;
        };
        check(optional_some.has_value() && choice != no_symbol, "the program builds an Optional and declares Choice");
        // `held` initialized with the payload-less variant `empty` of `type`,
        // then an unguarded projection of `some` out of it, typed `payload`.
        const auto unguarded = [&](std::string_view label, const IrType& type, SymbolId empty, SymbolId some,
                                   const IrType& payload) {
            auto program = honest;
            IrSymbol held{};
            held.kind = SymbolKind::Local;
            held.name = "held";
            held.owner = fixture.main;
            held.span = span;
            held.constant = true;
            held.type = type;
            program.symbols.push_back(std::move(held));
            const auto held_id = static_cast<SymbolId>(program.symbols.size() - 1);
            IrNode initialize = literal(IrOp::Initialize, IrType{TypeKind::Void, "void", no_symbol, {}}, "", span);
            initialize.symbol = held_id;
            IrNode value = literal(IrOp::EnumConstruct, type, "", span);
            value.symbol = empty;
            initialize.operands.push_back(std::move(value));
            IrNode load = literal(IrOp::Load, type, "", span);
            load.symbol = held_id;
            IrNode project = literal(IrOp::EnumProject, payload, "0", span);
            project.symbol = some;
            project.operands.push_back(std::move(load));
            for (auto& body : program.bodies)
                if (body.owner == fixture.main) {
                    body.instructions.insert(body.instructions.begin(), with_discard(std::move(project)));
                    body.instructions.insert(body.instructions.begin(), std::move(initialize));
                }
            const auto name = std::string(label);
            if (const auto structural = verify_ir(program); !structural.empty()) {
                problems.push_back(name + ": not otherwise valid NeuraIR: " + structural.front().message);
                return;
            }
            const auto issues = verify_library_visibility(program);
            if (std::ranges::none_of(issues, [](const VerificationIssue& issue) {
                    return issue.message.find("projection") != std::string::npos;
                }))
                problems.push_back(name + ": the projection is not refused");
        };
        if (optional_some && choice != no_symbol) {
            const auto optional = optional_some->type.symbol;
            auto sealed_optional = optional_some->type;
            sealed_optional.arguments = {seal_type};
            unguarded("unguarded Some of an optional seal", sealed_optional, variant_of(optional, "None"),
                      optional_some->symbol, seal_type);
            if (internal_class != no_symbol) {
                const auto internal_type = honest.symbols[internal_class].type;
                auto choice_type = honest.symbols[choice].type;
                choice_type.arguments = {internal_type};
                unguarded("unguarded Some of a program enum of an internal class", choice_type,
                          variant_of(choice, "Empty"), variant_of(choice, "Some"), internal_type);
            }
        }
    }
    if (internal_class != no_symbol) {
        // The interfaces a declaration states: an internal type there is
        // refused whatever its kind.
        auto program = honest;
        IrSymbol cls{};
        cls.kind = SymbolKind::Class;
        cls.name = "Implementer";
        cls.interfaces = {honest.symbols[internal_class].type};
        const auto id = fixture.add_declaration(program, std::move(cls));
        program.symbols[id].type = IrType{TypeKind::Object, "Implementer", id, {}};
        const auto issues = verify_library_visibility(program);
        if (issues.empty() || issues.front().message.find("implements") == std::string::npos)
            problems.push_back("class stating an internal interface type: not refused");
    }
    {
        // Timed's constructor runs super.init first; forged, it returns
        // before it, or runs it only under a branch, or not first. The
        // verifier requires the base constructor first of every derived
        // class's constructor.
        SymbolId init = no_symbol;
        for (SymbolId id = 0; id < honest.symbols.size(); ++id)
            if (honest.symbols[id].name == "init" && in_range(honest, honest.symbols[id].owner) &&
                honest.symbols[honest.symbols[id].owner].name == "Timed")
                init = id;
        check(init != no_symbol, "Timed has a constructor");
        const auto edited = [&](const std::function<void(std::vector<IrNode>&)>& edit) {
            auto program = honest;
            for (auto& body : program.bodies)
                if (body.owner == init) edit(body.instructions);
            return program;
        };
        const IrType void_type{TypeKind::Void, "void", no_symbol, {}};
        refused(edited([&](std::vector<IrNode>& code) {
                    code.insert(code.begin(), literal(IrOp::Return, void_type, "", span));
                }),
                "base constructor after a return", "Stopwatch", false);
        refused(edited([&](std::vector<IrNode>& code) {
                    IrNode branch = literal(IrOp::Branch, void_type, "", span);
                    branch.operands.push_back(literal(IrOp::Boolean, IrType{TypeKind::Bool, "bool", no_symbol, {}},
                                                      "false", span));
                    branch.body.push_back(std::move(code.front()));
                    code.front() = std::move(branch);
                }),
                "base constructor under an untaken branch", "Stopwatch", false);
        refused(edited([&](std::vector<IrNode>& code) {
                    IrNode block = literal(IrOp::Block, void_type, "", span);
                    block.body.push_back(std::move(code.front()));
                    code.front() = std::move(block);
                }),
                "base constructor nested in a block", "Stopwatch", false);
        {
            // The base constructor moved into the body of a closure that
            // is never called: another body, which never counts as the
            // constructor's first statement. The verifier refuses a base
            // initialization outside the class's own constructor, and a
            // constructor that does not run one first.
            auto program = honest;
            IrSymbol closure{};
            closure.kind = SymbolKind::Class;
            closure.name = "$closure@honest.nra::init$1";
            const auto cls = fixture.add_declaration(program, std::move(closure));
            program.symbols[cls].type = IrType{TypeKind::Object, program.symbols[cls].name, cls, {}};
            IrSymbol invoke{};
            invoke.kind = SymbolKind::Function;
            invoke.name = "$invoke";
            invoke.owner = cls;
            invoke.span = span;
            invoke.type = void_type;
            program.symbols.push_back(std::move(invoke));
            const auto invoked = program.symbols.size() - 1;
            std::vector<IrNode> moved;
            for (auto& body : program.bodies)
                if (body.owner == init && !body.instructions.empty()) {
                    moved.push_back(std::move(body.instructions.front()));
                    body.instructions.erase(body.instructions.begin());
                    break;
                }
            check(moved.size() == 1, "Timed's constructor has a first statement");
            program.bodies.push_back({invoked, std::move(moved)});
            const auto structural = verify_ir(program);
            if (std::ranges::none_of(structural, [](const VerificationIssue& issue) {
                    return issue.message.find("requires a constructor of the direct base") != std::string::npos;
                }))
                problems.push_back("base constructor in a closure body: the verifier accepts it there");
            if (std::ranges::none_of(structural, [](const VerificationIssue& issue) {
                    return issue.message.find("does not first run a constructor of") != std::string::npos;
                }))
                problems.push_back("base constructor in a closure body: the constructor without it was not refused");
        }
    }

    // 13. The program file claims a library identity: one that is not an
    // installed file, and one that is. The identity check refuses both
    // before the rule runs, so a program body cannot pass as library code.
    // The third claim is an installed file the program does not embed.
    const auto program_file = source_file(honest, fixture.main);
    for (const std::string claim : {"std/zz/forged.nra", "std/random/random.nra", "std/crypto/token/biscuit.nra"}) {
        auto claimed = fixture.with_statement(sealed);
        claimed.symbols[program_file].library_path = claim;
        try {
            check_artifact_library((fixture.directory / "claimed.nir").string(), write_nir(claimed), fixture.library);
            fail("a program file claimed the library identity " + claim);
        } catch (const Diagnostic& error) {
            const std::string code(error.code());
            check(code == "E0706" || code == "E0707", claim + ": expected E0706 or E0707, got " + code + ": " +
                                                          error.what());
        }
    }
    // 14. An exported alias of the seal added to random.nra itself: the
    // visibility rule trusts library files, and this alias would make the
    // seal visible, so the identity check (E0707) is the only defence.
    {
        auto program = honest;
        IrSymbol alias{};
        alias.kind = SymbolKind::Alias;
        alias.name = "OpenSeal";
        alias.exported = true;
        alias.type = seal_type;
        alias.owner = honest.symbols[seal].owner;
        alias.span = honest.symbols[seal].span;
        program.symbols.push_back(std::move(alias));
        check(!LibraryVisibility(program).internal(seal), "a library-file alias would make the seal visible");
        try {
            check_artifact_library((fixture.directory / "aliased.nir").string(), write_nir(program), fixture.library);
            fail("a library file with an added alias passed the identity check");
        } catch (const Diagnostic& error) {
            check_equal(std::string(error.code()), std::string("E0707"), error.what());
        }
    }
    // 15. A scheduler take in a program body, of a value of the type the
    // body states: the library's own binding, as lowering gives it. A type
    // a program can name, so that only this row refuses it.
    if (const auto take = fixture.find("std/concurrent/task.nra", [](const IrNode& node) {
            return node.op == IrOp::SchedulerCall && node.text == "take";
        })) {
        auto taken = *take;
        taken.type = IrType{TypeKind::Integer, "uint32", no_symbol, {}};
        taken.span = span;
        refused(fixture.with_statement(taken), "scheduler take", "scheduler result");
    } else {
        problems.push_back("task.nra has no scheduler take");
    }
    std::string listed;
    for (const auto& problem : problems) listed += "\n  " + problem;
    check(problems.empty(), "forges not refused:" + listed);
}

// The same rule for a .nir imported as an artifact: the artifact's module
// body allocates a Random with the library's private seal; the program that
// imports it is refused at the boundary although every library file the
// artifact embeds is the installed one. Writes lib.nra, lib.nir (forged) and
// main.nra (which imports it) into `directory`.
namespace {

bool write_forged_artifact(const fs::path& directory, const fs::path& library) {
    std::ofstream(directory / "lib.nra") << R"(import Std.Random.Random as random;

export let Lib = module (
    export let make = func -> random.Random => random.seeded(7);
);
)";
    std::ofstream(directory / "main.nra") << R"(import Std.Io.Console as console;
import Std.Program as program;
import "lib.nir".Lib as lib;

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line(lib.make().next_uint64().to_string());
        return program.ExitCode.Ok;
    };
);
)";
    auto artifact = lower_sources({fs::canonical(directory / "lib.nra")}, {directory}, library);
    // `make` returns the library's own `new(Seal.Token, a, b, c, d)` instead.
    std::optional<IrNode> allocation;
    std::function<void(const IrNode&)> find = [&](const IrNode& node) {
        if (!allocation && node.op == IrOp::Allocate && node.symbol < artifact.symbols.size() &&
            artifact.symbols[artifact.symbols[node.symbol].owner].name == "Random")
            allocation = node;
        for (const auto* region : {&node.operands, &node.body, &node.alternative})
            for (const auto& child : *region) find(child);
    };
    for (const auto& body : artifact.bodies)
        for (const auto& node : body.instructions) find(node);
    if (!allocation) return false;
    std::function<IrNode(IrNode)> literals = [&](IrNode node) {
        if (node.op == IrOp::Load && node.operands.empty() && node.type.kind == TypeKind::Integer) {
            node.op = IrOp::Integer;
            node.text = "0";
            node.symbol = no_symbol;
        }
        for (auto& operand : node.operands) operand = literals(std::move(operand));
        return node;
    };
    bool replaced = false;
    for (auto& body : artifact.bodies) {
        if (body.owner >= artifact.symbols.size() || artifact.symbols[body.owner].name != "make") continue;
        for (auto& node : body.instructions)
            if (node.op == IrOp::Return && node.operands.size() == 1) {
                node.operands.front() = literals(*allocation);
                replaced = true;
            }
    }
    if (!replaced || !verify_ir(artifact).empty()) return false;
    std::ofstream output(directory / "lib.nir", std::ios::binary);
    const auto bytes = write_nir(artifact);
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return true;
}

// An Allocate that names no constructor, of the program's class `Timed`,
// whose only constructor takes a clock and runs Stopwatch's.
IrProgram constructorless_timed(const VisibilityFixture& fixture) {
    SymbolId timed = no_symbol;
    for (SymbolId id = 0; id < fixture.honest.symbols.size(); ++id)
        if (fixture.honest.symbols[id].kind == SymbolKind::Class && fixture.honest.symbols[id].name == "Timed" &&
            !library_declaration(fixture.honest, id))
            timed = id;
    check(timed != no_symbol, "the program declares Timed");
    if (timed == no_symbol) return fixture.honest;
    return fixture.with_statement(
        literal(IrOp::Allocate, fixture.honest.symbols[timed].type, "", fixture.honest.symbols[fixture.main].span));
}

// Functions that reach a member of the program's own class Box through
// `box`; a forge gives each of them the library object it takes first as the
// receiver instead.
constexpr const char* member_receiver_library = R"nra(import Std.Random.Random as random;
import Std.Ui as ui;
import Std.Crypto.Core.SecretBytes as secret;

export let Lib = module (
    export let Box = class (
        export let text: string = "";
        export let word: uint64 = 1;
        export let bytes: List<uint8> = new;

        export let peek = func -> string => "box " + word.to_string();
    );

    export let write_url = func(url: ui.Url, box: Box) {
        box.text = "javascript:alert(1)";
    };

    export let write_random = func(generator: random.Random, box: Box) {
        box.word = 0;
    };

    export let read_secret = func(key: secret.SecretBytes, box: Box) -> int => box.bytes.length;

    export let call_peek = func(generator: random.Random, box: Box) -> string => box.peek();
);
)nra";

constexpr const char* member_receiver_main = R"nra(import Std.Io.Console as console;
import Std.Program as program;
import Std.Random.Random as random;
import Std.Ui as ui;
import Std.Crypto.Core.SecretBytes as secret;
import LIB as lib;

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        last box = new lib.Box();
        lib.write_url(ui.url("https://example.org/"), box);
        lib.write_random(random.seeded(1), box);
        console.print_line(lib.read_secret(new secret.SecretBytes(new([1 as uint8, 2, 3])), box).to_string());
        console.print_line(lib.call_peek(random.seeded(1), box));
        console.print_line(box.text + " " + box.word.to_string());
        return program.ExitCode.Ok;
    };
);
)nra";

// In the body of `function`, the receiver `box` of each field access and
// virtual call becomes the function's first parameter. Returns the number of
// receivers replaced.
std::size_t swap_member_receivers(IrProgram& program, std::string_view function) {
    std::size_t replaced = 0;
    for (auto& body : program.bodies) {
        if (body.owner >= program.symbols.size() || program.symbols[body.owner].name != function ||
            library_declaration(program, body.owner) || program.symbols[body.owner].parameters.empty())
            continue;
        const auto first = program.symbols[body.owner].parameters.front();
        std::function<void(IrNode&)> walk = [&](IrNode& node) {
            if ((node.op == IrOp::Field || node.op == IrOp::VirtualCall) && !node.operands.empty() &&
                node.operands.front().op == IrOp::Load && in_range(program, node.operands.front().symbol) &&
                program.symbols[node.operands.front().symbol].name == "box") {
                auto& receiver = node.operands.front();
                receiver.symbol = first;
                receiver.type = program.symbols[first].type;
                ++replaced;
            }
            for (auto* region : {&node.operands, &node.body, &node.alternative})
                for (auto& child : *region) walk(child);
        };
        for (auto& node : body.instructions) walk(node);
    }
    return replaced;
}

void write_bytes(const fs::path& path, const std::vector<std::uint8_t>& bytes) {
    std::ofstream output(path, std::ios::binary);
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

} // namespace

NEURA_TEST(nir, an_imported_artifact_body_reaches_the_library_only_as_source_can) {
    const auto directory = scratch_path("neura-nir-library-visibility-artifact");
    fs::remove_all(directory);
    fs::create_directories(directory);
    const auto library = fs::canonical(environment.source_dir / "stdlib");
    check(write_forged_artifact(directory, library), "the forged artifact is otherwise valid NeuraIR");
    const auto main_source = fs::canonical(directory / "main.nra");
    const auto program = lower_sources({main_source}, {directory}, library);
    try {
        backend::build(program);
        fail("a program importing the edited artifact was built");
    } catch (const Diagnostic& error) {
        check_equal(std::string(error.code()), std::string("E0899"), error.what());
        check(std::string(error.what()).find("Random.Seal") != std::string::npos, error.what());
    }
    fs::remove_all(directory);
}

// An Allocate that names no constructor is what `new D()` gives for a D that
// declares no `init`, and the converter then runs the first constructor
// without parameters up D's chain. It is valid only when the first class up
// the chain that declares an `init` declares one without parameters, for
// program and library classes alike, in a program and in a .nir.
NEURA_TEST(nir, an_allocation_without_a_constructor_needs_a_chain_without_arguments) {
    VisibilityFixture fixture(environment);
    if (fixture.main == no_symbol) return;
    const auto expect_refused = [&](const IrProgram& program, std::string_view label, std::string_view named) {
        const std::string name(label);
        const auto issues = verify_ir(program);
        check(!issues.empty(), name + ": the verifier accepts it");
        if (issues.empty()) return;
        check(issues.front().message.find("an allocation without a constructor reaches") != std::string::npos &&
                  issues.front().message.find(named) != std::string::npos,
              name + ": " + issues.front().message);
        const auto bytes = write_nir(program);
        try {
            backend::build(read_nir(bytes, "forged.nir"));
            fail(name + ": the .nir was built");
        } catch (const Diagnostic& error) {
            check_equal(std::string(error.code()), std::string("E0899"), error.what());
            check(std::string(error.what()).find("an allocation without a constructor reaches") != std::string::npos,
                  error.what());
        }
    };
    // The program's class Timed, whose constructor needs a clock: the
    // allocation would run neither Timed.init nor Stopwatch.init.
    expect_refused(constructorless_timed(fixture), "Timed without its constructor", "Timed");
    // The library's Random, whose constructor needs the seal and a state.
    const auto random_class = fixture.symbol_named("std/random/random.nra", "Random", "Random");
    check(random_class != no_symbol, "random.nra declares Random");
    if (random_class != no_symbol)
        expect_refused(fixture.with_statement(literal(IrOp::Allocate, fixture.honest.symbols[random_class].type, "",
                                                      fixture.honest.symbols[fixture.main].span)),
                       "Random without its constructor", "Random");
    // A program class with no constructor of its own under Timed: the first
    // class up its chain that declares one is Timed.
    {
        auto program = fixture.honest;
        SymbolId timed = no_symbol;
        for (SymbolId id = 0; id < program.symbols.size(); ++id)
            if (program.symbols[id].kind == SymbolKind::Class && program.symbols[id].name == "Timed" &&
                !library_declaration(program, id))
                timed = id;
        IrSymbol derived{};
        derived.kind = SymbolKind::Class;
        derived.name = "Lap";
        derived.base = timed;
        derived.exported = true;
        const auto id = fixture.add_declaration(program, std::move(derived));
        program.symbols[id].type = IrType{TypeKind::Object, "Lap", id, {}};
        IrNode allocation = literal(IrOp::Allocate, program.symbols[id].type, "", program.symbols[fixture.main].span);
        IrNode discard = literal(IrOp::Discard, IrType{TypeKind::Void, "void", no_symbol, {}}, "", allocation.span);
        discard.operands.push_back(std::move(allocation));
        for (auto& body : program.bodies)
            if (body.owner == fixture.main) body.instructions.insert(body.instructions.begin(), std::move(discard));
        expect_refused(program, "a class under Timed without a constructor", "Timed");
    }
}

// A member is reached only through a receiver that has the member's owner
// among its nominal views. The converter reads and writes a field, and
// dispatches a method, by its index in the owner, so a program's own field
// read through a library object reads that object's private or `last` field.
// Each forge is refused in a .nir built directly and in an artifact a
// program imports.
NEURA_TEST(nir, a_member_is_reached_only_through_a_receiver_of_its_owner) {
    const auto directory = scratch_path("neura-nir-member-receiver");
    fs::remove_all(directory);
    fs::create_directories(directory);
    const auto library = fs::canonical(environment.source_dir / "stdlib");
    std::ofstream(directory / "lib.nra") << member_receiver_library;
    const auto with_import = [](std::string_view path) {
        std::string text = member_receiver_main;
        for (auto at = text.find("LIB"); at != std::string::npos; at = text.find("LIB", at + path.size()))
            text.replace(at, 3, path);
        return text;
    };
    std::ofstream(directory / "main.nra") << with_import("Lib");
    std::ofstream(directory / "imports.nra") << with_import("\"lib.nir\".Lib");
    const auto main_source = fs::canonical(directory / "main.nra");
    const auto honest = lower_sources({main_source}, {directory}, library);
    check(verify_ir(honest).empty(), "the honest program is valid NeuraIR");
    const auto honest_artifact = lower_sources({fs::canonical(directory / "lib.nra")}, {directory}, library);
    check(verify_ir(honest_artifact).empty(), "the honest artifact is valid NeuraIR");

    const std::vector<std::pair<std::string, std::string>> forges{
        {"write_url", "field of %"}, {"write_random", "field of %"}, {"read_secret", "field of %"},
        {"call_peek", "virtual call of %"}};
    for (const auto& [function, what] : forges) {
        const auto expect_issue = [&](const std::string& message, const std::string& label) {
            check(message.find(what) != std::string::npos && message.find("has a receiver of type") != std::string::npos &&
                      message.find("which is not a %") != std::string::npos && message.find("'Box'") != std::string::npos,
                  label + ": " + message);
        };
        // A .nir given to the build.
        {
            auto program = honest;
            check(swap_member_receivers(program, function) == 1, function + ": one receiver replaced in the program");
            const auto issues = verify_ir(program);
            check(!issues.empty(), function + ": the verifier accepts the program");
            if (!issues.empty()) expect_issue(issues.front().message, function + " (program)");
            try {
                backend::build(read_nir(write_nir(program), "forged.nir"));
                fail(function + ": the forged .nir was built");
            } catch (const Diagnostic& error) {
                check_equal(std::string(error.code()), std::string("E0899"), error.what());
                expect_issue(error.what(), function + " (program build)");
            }
        }
        // An artifact the program imports.
        {
            auto artifact = honest_artifact;
            check(swap_member_receivers(artifact, function) == 1, function + ": one receiver replaced in the artifact");
            write_bytes(directory / "lib.nir", write_nir(artifact));
            try {
                backend::build(lower_sources({fs::canonical(directory / "imports.nra")}, {directory}, library));
                fail(function + ": a program importing the forged artifact was built");
            } catch (const Diagnostic& error) {
                expect_issue(error.what(), function + " (imported artifact, " + std::string(error.code()) + ")");
            }
        }
    }
    // The receiver of a body names the body's owner: in a function of Lib, a
    // Receiver of Box, which the converter would take as Lib's own object.
    {
        auto program = honest;
        std::size_t replaced = 0;
        for (auto& body : program.bodies) {
            if (body.owner >= program.symbols.size() || program.symbols[body.owner].name != "write_random") continue;
            std::function<void(IrNode&)> walk = [&](IrNode& node) {
                if (node.op == IrOp::Field && node.operands.size() == 1 && node.operands.front().op == IrOp::Load) {
                    auto& receiver = node.operands.front();
                    receiver.op = IrOp::Receiver;
                    receiver.symbol = receiver.type.symbol;
                    ++replaced;
                }
                for (auto* region : {&node.operands, &node.body, &node.alternative})
                    for (auto& child : *region) walk(child);
            };
            for (auto& node : body.instructions) walk(node);
        }
        check(replaced == 1, "one receiver replaced by a Receiver of Box");
        const auto issues = verify_ir(program);
        check(!issues.empty() && issues.front().message.find("'s body names %") != std::string::npos,
              issues.empty() ? std::string("a Receiver of Box in Lib's function is accepted") : issues.front().message);
    }
    // The honest artifact is accepted by the same route.
    write_bytes(directory / "lib.nir", write_nir(honest_artifact));
    try {
        backend::build(lower_sources({fs::canonical(directory / "imports.nra")}, {directory}, library));
    } catch (const Diagnostic& error) {
        fail(std::string("the honest artifact was refused: ") + error.what());
    }
    fs::remove_all(directory);
}

// Every declared constructor of a class whose base is not the root runs its
// base's constructor first, as source requires (E0506): the converter runs
// that first statement as the base's constructor. Down a chain of program
// classes to a library class, a .nir constructor that runs none would leave
// the library object unconstructed. Refused by a .nir built directly and by
// an imported artifact.
NEURA_TEST(nir, a_derived_constructor_runs_its_base_constructor_first) {
    const auto directory = scratch_path("neura-nir-base-first");
    fs::remove_all(directory);
    fs::create_directories(directory);
    const auto library = fs::canonical(environment.source_dir / "stdlib");
    std::ofstream(directory / "lib.nra") << R"nra(import Std.Time.Stopwatch as sw;
import Std.Time.SystemClock as clocks;

export let Lib = module (
    export let M = class : sw.Stopwatch (
        export let init = func(n: int, k: int) {
            super.init(clocks.create());
        };
    );

    export let D = class : M (
        export let tag: int = 5;

        export let init = func(n: int) {
            super.init(k: 0, n: n);
            tag = n;
        };
    );

    export let make = func(n: int) -> D => new D(n);
);
)nra";
    const std::string main_text = R"nra(import Std.Io.Console as console;
import Std.Program as program;
import LIB as lib;

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        last d = lib.make(9);
        console.print_line("tag " + d.tag.to_string());
        d.start();
        console.print_line("running " + d.is_running.to_string());
        return program.ExitCode.Ok;
    };
);
)nra";
    const auto with_import = [&](const std::string& path) {
        auto text = main_text;
        text.replace(text.find("LIB"), 3, path);
        return text;
    };
    std::ofstream(directory / "main.nra") << with_import("Lib");
    std::ofstream(directory / "imports.nra") << with_import("\"lib.nir\".Lib");
    const auto init_of = [](IrProgram& program, std::string_view cls) -> IrBody* {
        for (auto& body : program.bodies) {
            if (body.owner >= program.symbols.size() || program.symbols[body.owner].name != "init" ||
                library_declaration(program, body.owner))
                continue;
            const auto owner = program.symbols[body.owner].owner;
            if (owner < program.symbols.size() && program.symbols[owner].name == cls && !body.instructions.empty())
                return &body;
        }
        return nullptr;
    };
    // D's constructor without its first statement, super.init(k: 0, n: n).
    const auto drop_base = [&](IrProgram& program) {
        auto* body = init_of(program, "D");
        if (!body) return false;
        body->instructions.erase(body->instructions.begin());
        return true;
    };
    struct Forge {
        std::string name;
        std::function<bool(IrProgram&)> apply;
        std::string expected;
    };
    const std::vector<Forge> forges{
        {"D's constructor runs no base constructor", drop_base, "does not first run a constructor of"},
        // M named as the root class: D would then have no base to construct,
        // and the converter would construct neither M nor the Stopwatch.
        {"M named $class",
         [&](IrProgram& program) {
             const auto found = std::ranges::find_if(program.symbols, [&](const IrSymbol& item) {
                 return item.kind == SymbolKind::Class && item.name == "M" &&
                        !library_declaration(program, static_cast<SymbolId>(&item - program.symbols.data()));
             });
             if (found == program.symbols.end() || !drop_base(program)) return false;
             found->name = "$class";
             return true;
         },
         "is named as the root class"},
        // A statement other than an argument's initialization before the base
        // constructor, inside the scoped value of the named arguments.
        {"a store before the base constructor",
         [&](IrProgram& program) {
             auto* body = init_of(program, "D");
             if (!body || body->instructions.size() < 2) return false;
             auto* first = &body->instructions.front();
             if (first->op == IrOp::Discard && first->operands.size() == 1) first = &first->operands.front();
             if (first->op != IrOp::ScopedValue || first->body.empty()) return false;
             first->body.insert(first->body.end() - 1, body->instructions[1]);
             return true;
         },
         "a base initialization is not the first statement"},
    };
    const auto honest = lower_sources({fs::canonical(directory / "main.nra")}, {directory}, library);
    check(verify_ir(honest).empty(), "the honest program is valid NeuraIR");
    const auto honest_artifact = lower_sources({fs::canonical(directory / "lib.nra")}, {directory}, library);
    write_bytes(directory / "lib.nir", write_nir(honest_artifact));
    try {
        backend::build(lower_sources({fs::canonical(directory / "imports.nra")}, {directory}, library));
    } catch (const Diagnostic& error) {
        fail(std::string("the honest artifact was refused: ") + error.what());
    }
    for (const auto& forge : forges) {
        {
            auto program = honest;
            check(forge.apply(program), forge.name + ": forged in the program");
            const auto issues = verify_ir(program);
            check(!issues.empty() && issues.front().message.find(forge.expected) != std::string::npos,
                  forge.name + ": " + (issues.empty() ? std::string("accepted") : issues.front().message));
            try {
                backend::build(read_nir(write_nir(program), "forged.nir"));
                fail(forge.name + ": the forged .nir was built");
            } catch (const Diagnostic& error) {
                check_equal(std::string(error.code()), std::string("E0899"), error.what());
                check(std::string(error.what()).find(forge.expected) != std::string::npos, error.what());
            }
        }
        {
            auto artifact = honest_artifact;
            check(forge.apply(artifact), forge.name + ": forged in the artifact");
            write_bytes(directory / "lib.nir", write_nir(artifact));
            try {
                backend::build(lower_sources({fs::canonical(directory / "imports.nra")}, {directory}, library));
                fail(forge.name + ": a program importing the forged artifact was built");
            } catch (const Diagnostic& error) {
                check(std::string(error.what()).find(forge.expected) != std::string::npos, error.what());
            }
        }
    }
    fs::remove_all(directory);
}

// A function value's body is its class's one `$invoke`. With two, the
// task-safety analysis of a spawn read the later one while specialization
// made the first the body that runs, so a spawned closure could run code that
// is not task-safe. Refused by a .nir built directly and by an imported
// artifact.
NEURA_TEST(nir, a_closure_environment_has_one_invoke) {
    const auto directory = scratch_path("neura-nir-one-invoke");
    fs::remove_all(directory);
    fs::create_directories(directory);
    const auto library = fs::canonical(environment.source_dir / "stdlib");
    std::ofstream(directory / "lib.nra") << R"nra(export let Lib = module (
    export let run = func(k: int) -> int {
        let f = new func() -> int => k + 1;
        scope {
            last task = spawn f();
            return task.join();
        }
    };
);
)nra";
    const std::string main_text = R"nra(import Std.Io.Console as console;
import Std.Program as program;
import LIB as lib;

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line(lib.run(5).to_string());
        return program.ExitCode.Ok;
    };
);
)nra";
    const auto with_import = [&](const std::string& path) {
        auto text = main_text;
        text.replace(text.find("LIB"), 3, path);
        return text;
    };
    std::ofstream(directory / "main.nra") << with_import("Lib");
    std::ofstream(directory / "imports.nra") << with_import("\"lib.nir\".Lib");
    // A second `$invoke`, a later symbol, in each program closure environment.
    const auto second_invoke = [](IrProgram& program) {
        bool added = false;
        const auto count = program.symbols.size();
        for (SymbolId id = 0; id < count; ++id) {
            if (program.symbols[id].kind != SymbolKind::Function || program.symbols[id].name != "$invoke" ||
                library_declaration(program, id) || program.symbols[id].type.kind != TypeKind::Integer)
                continue;
            program.symbols.push_back(program.symbols[id]);
            IrNode one{};
            one.op = IrOp::Integer;
            one.type = program.symbols[id].type;
            one.span = program.symbols[id].span;
            one.text = "1";
            IrNode returned{};
            returned.op = IrOp::Return;
            returned.type = IrType{TypeKind::Void, "void", no_symbol, {}};
            returned.span = one.span;
            returned.operands = {std::move(one)};
            program.bodies.push_back(IrBody{static_cast<SymbolId>(program.symbols.size() - 1), {std::move(returned)}});
            added = true;
        }
        return added;
    };
    const std::string expected = "has a second '$invoke'";
    const auto honest = lower_sources({fs::canonical(directory / "main.nra")}, {directory}, library);
    check(verify_ir(honest).empty(), "the honest program is valid NeuraIR");
    const auto honest_artifact = lower_sources({fs::canonical(directory / "lib.nra")}, {directory}, library);
    try {
        backend::build(read_nir(write_nir(honest), "honest.nir"));
        write_bytes(directory / "lib.nir", write_nir(honest_artifact));
        backend::build(lower_sources({fs::canonical(directory / "imports.nra")}, {directory}, library));
    } catch (const Diagnostic& error) {
        fail(std::string("the honest program was refused: ") + error.what());
    }
    {
        auto program = honest;
        check(second_invoke(program), "forged in the program");
        const auto issues = verify_ir(program);
        check(!issues.empty() && issues.front().message.find(expected) != std::string::npos,
              issues.empty() ? std::string("accepted") : issues.front().message);
        try {
            backend::build(read_nir(write_nir(program), "forged.nir"));
            fail("the forged .nir was built");
        } catch (const Diagnostic& error) {
            check_equal(std::string(error.code()), std::string("E0899"), error.what());
            check(std::string(error.what()).find(expected) != std::string::npos, error.what());
        }
    }
    {
        auto artifact = honest_artifact;
        check(second_invoke(artifact), "forged in the artifact");
        write_bytes(directory / "lib.nir", write_nir(artifact));
        try {
            backend::build(lower_sources({fs::canonical(directory / "imports.nra")}, {directory}, library));
            fail("a program importing the forged artifact was built");
        } catch (const Diagnostic& error) {
            check(std::string(error.what()).find(expected) != std::string::npos, error.what());
        }
    }
    fs::remove_all(directory);
}

// A standard library member tagged `.Internal` itself is not for programs,
// even when it is exported and reached through a value. Forged on the
// installed `Std.Ui.View.descriptor`: a read added
// over a local and over a parameter, a call of `Component.current_view`
// repointed to `render_now`, and a call of `TcpListener.accept` repointed to
// `accept_closed`, a member one library module calls on another. Each is refused by the rule, by a build and
// through an imported artifact. The generated `Std.Ui.Internal.Build` calls
// of an HTML factory are accepted.
NEURA_TEST(nir, a_program_uses_no_member_tagged_internal) {
    const auto directory = scratch_path("neura-nir-internal-tag");
    fs::remove_all(directory);
    fs::create_directories(directory);
    const auto library = fs::canonical(environment.source_dir / "stdlib");
    std::ofstream(directory / "lib.nra") << R"nra(import Std.Core.Result as result;
import Std.Net.TcpListener as listeners;
import Std.Ui as ui;

export let Lib = module (
    export let describe = func(view: ui.View) -> string {
        let shown: string = "plain ";
        return shown + view.to_string();
    };

    export let current = func(top: ui.Component) -> bool => top.current_view() == nil;

    export let first = func(listener: listeners.TcpListener) -> bool => match (listener.accept()) {
        result.Result.Ok(_) => true,
        result.Result.Err(_) => false,
    };
);
)nra";
    const std::string main_text = R"nra(import Std.Io.Console as console;
import Std.Core.Result as result;
import Std.Net.TcpListener as listeners;
import Std.Program as program;
import Std.Ui as ui;
import LIB as lib;

const first = func(listener: listeners.TcpListener) -> bool => match (listener.accept()) {
    result.Result.Ok(_) => true,
    result.Result.Err(_) => false,
};

let labelled = html(label: string) {
    <p title={label}>{label}</p>
};

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let view: ui.View = labelled("n");
        let shown: string = "plain";
        console.print_line(shown);
        console.print_line(lib.describe(view));
        let state = new ui.State<int32>(0);
        let top = ui.component<int32>(state, new func(value: int32) -> ui.View => labelled("n"));
        console.print_line((top.current_view() == nil).to_string() + " " + lib.current(top).to_string());
        return program.ExitCode.Ok;
    };
);
)nra";
    const auto with_import = [&](const std::string& path) {
        auto text = main_text;
        text.replace(text.find("LIB"), 3, path);
        return text;
    };
    std::ofstream(directory / "main.nra") << with_import("Lib");
    std::ofstream(directory / "imports.nra") << with_import("\"lib.nir\".Lib");
    const auto member = [](const IrProgram& program, std::string_view owner, std::string_view name) {
        for (SymbolId id = 0; id < program.symbols.size(); ++id) {
            const auto& item = program.symbols[id];
            if (item.name == name && library_declaration(program, id) && item.owner < program.symbols.size() &&
                program.symbols[item.owner].name == owner)
                return id;
        }
        return no_symbol;
    };
    const auto program_body = [](IrProgram& program, std::string_view name, const auto& edit) {
        bool edited = false;
        for (auto& body : program.bodies) {
            if (library_declaration(program, body.owner) || program.symbols[body.owner].name != name) continue;
            std::function<void(IrNode&)> walk = [&](IrNode& node) {
                for (auto& operand : node.operands) {
                    if (edit(operand)) edited = true;
                    else walk(operand);
                }
                for (auto* region : {&node.body, &node.alternative})
                    for (auto& child : *region) walk(child);
            };
            for (auto& node : body.instructions) walk(node);
        }
        return edited;
    };
    // `shown` becomes `view.descriptor`, in the function `in`, where `view`
    // is a local (main) or a parameter (describe).
    const auto read_descriptor = [&](IrProgram& program, std::string_view in) {
        const auto descriptor = member(program, "View", "descriptor");
        check(descriptor != no_symbol, "View.descriptor is in the program");
        std::optional<IrNode> view;
        program_body(program, in, [&](IrNode& node) {
            if (!view && node.op == IrOp::Load && program.symbols[node.symbol].name == "view") view = node;
            return false;
        });
        check(view.has_value(), "the function reads view");
        return program_body(program, in, [&](IrNode& node) {
            if (node.op != IrOp::Load || program.symbols[node.symbol].name != "shown") return false;
            IrNode read{};
            read.op = IrOp::Field;
            read.symbol = descriptor;
            read.type = program.symbols[descriptor].type;
            read.span = node.span;
            read.operands = {*view};
            node = std::move(read);
            return true;
        });
    };
    const auto render_now = [&](IrProgram& program, std::string_view in) {
        const auto current = member(program, "Component", "current_view");
        const auto render = member(program, "Component", "render_now");
        check(current != no_symbol && render != no_symbol, "the Component methods are in the program");
        // current_view gives `View?` and render_now a `View`: the forged
        // call is lifted into the optional the honest one gave, as lowering
        // lifts a `View` where a `View?` is expected.
        // render_now takes the journal of a commit: the forge passes a new
        // one, built as the library builds it (`new Journal()`).
        std::optional<IrNode> journal;
        const std::function<void(const IrNode&)> find = [&](const IrNode& node) {
            if (!journal && node.op == IrOp::Allocate && node.type.symbol != no_symbol &&
                program.symbols[node.type.symbol].name == "Journal")
                journal = node;
            for (const auto* region : {&node.operands, &node.body, &node.alternative})
                for (const auto& child : *region) find(child);
        };
        for (const auto& body : program.bodies)
            for (const auto& node : body.instructions) find(node);
        check(journal.has_value(), "the library builds a Journal");
        return program_body(program, in, [&](IrNode& node) {
            if (node.symbol != current) return false;
            node.symbol = render;
            if (journal) node.operands.push_back(*journal);
            if (node.type.kind != TypeKind::Enum || node.type.arguments.size() != 1) return true;
            SymbolId some = no_symbol;
            for (SymbolId id = 0; id < program.symbols.size() && some == no_symbol; ++id) {
                const auto& item = program.symbols[id];
                if (item.kind == SymbolKind::Variant && item.owner == node.type.symbol && item.name == "Some") some = id;
            }
            check(some != no_symbol, "the optional result has a Some variant");
            IrNode lifted{};
            lifted.op = IrOp::EnumConstruct;
            lifted.symbol = some;
            lifted.type = node.type;
            lifted.span = node.span;
            node.type = node.type.arguments.front();
            lifted.operands.push_back(std::move(node));
            node = std::move(lifted);
            return true;
        });
    };
    // `listener.accept()` repointed to `accept_closed`, which has the same
    // signature and is .Internal: the library's pending accept calls it.
    const auto accept_closed = [&](IrProgram& program, std::string_view in) {
        const auto accept = member(program, "TcpListener", "accept");
        const auto closed = member(program, "TcpListener", "accept_closed");
        check(accept != no_symbol && closed != no_symbol, "the TcpListener methods are in the program");
        return program_body(program, in, [&](IrNode& node) {
            if (node.symbol != accept) return false;
            node.symbol = closed;
            return true;
        });
    };
    const auto honest = lower_sources({fs::canonical(directory / "main.nra")}, {directory}, library);
    check(verify_ir(honest).empty(), "the honest program is valid NeuraIR");
    check(verify_library_visibility(honest).empty(), "the honest program passes the visibility rule");
    const auto honest_artifact = lower_sources({fs::canonical(directory / "lib.nra")}, {directory}, library);
    try {
        backend::build(read_nir(write_nir(honest), "honest.nir"));
        write_bytes(directory / "lib.nir", write_nir(honest_artifact));
        backend::build(lower_sources({fs::canonical(directory / "imports.nra")}, {directory}, library));
    } catch (const Diagnostic& error) {
        fail(std::string("the honest program was refused: ") + error.what());
    }
    struct Forge {
        std::string name;
        std::string target;
        std::function<bool(IrProgram&)> program;
        std::function<bool(IrProgram&)> artifact;
    };
    const std::vector<Forge> forges{
        {"a read through a local", "'Ui.View.descriptor'", [&](IrProgram& p) { return read_descriptor(p, "main"); },
         [&](IrProgram& p) { return read_descriptor(p, "describe"); }},
        {"a read through a parameter", "'Ui.View.descriptor'",
         [&](IrProgram& p) { return read_descriptor(p, "describe"); },
         [&](IrProgram& p) { return read_descriptor(p, "describe"); }},
        {"a repointed call", "'Ui.Component.render_now'", [&](IrProgram& p) { return render_now(p, "main"); },
         [&](IrProgram& p) { return render_now(p, "current"); }},
        {"a call of a member one library module calls on another", "'TcpListener.TcpListener.accept_closed'",
         [&](IrProgram& p) { return accept_closed(p, "first"); },
         [&](IrProgram& p) { return accept_closed(p, "first"); }},
    };
    const std::string rule = "a member reached through a value is the .Internal-tagged ";
    for (const auto& forge : forges) {
        const auto expected = rule + forge.target;
        {
            auto program = honest;
            check(forge.program(program), forge.name + ": forged in the program");
            check(verify_ir(program).empty(), forge.name + ": the forge is valid NeuraIR");
            const auto issues = verify_library_visibility(program);
            check(!issues.empty() && issues.front().message.find(expected) != std::string::npos,
                  forge.name + ": " + (issues.empty() ? std::string("accepted") : issues.front().message));
            try {
                backend::build(read_nir(write_nir(program), "forged.nir"));
                fail(forge.name + ": the forged .nir was built");
            } catch (const Diagnostic& error) {
                check_equal(std::string(error.code()), std::string("E0899"), error.what());
                check(std::string(error.what()).find(expected) != std::string::npos, error.what());
            }
        }
        if (forge.artifact) {
            auto artifact = honest_artifact;
            check(forge.artifact(artifact), forge.name + ": forged in the artifact");
            write_bytes(directory / "lib.nir", write_nir(artifact));
            try {
                backend::build(lower_sources({fs::canonical(directory / "imports.nra")}, {directory}, library));
                fail(forge.name + ": a program importing the forged artifact was built");
            } catch (const Diagnostic& error) {
                check(std::string(error.what()).find(expected) != std::string::npos, error.what());
            }
        }
    }
    fs::remove_all(directory);
}

// A declaration tagged `.Internal`, or one inside a tagged declaration, is
// library-internal unless a visible library alias names it, and a member
// reached through a value is limited by its own export and its own tag. In a
// copy of the library with tagged declarations, honest programs are forged by
// repointing an untagged twin: a type test, a cast, `new`, `super.init`, an
// `=> set` constructor, a base initialization that names no constructor, a
// class without a constructor over a tagged base constructor (directly and
// with a program class between), a function of a tagged module, a tagged
// base, a parameter's default variant of a tagged enum, and an override of a
// tagged method. Each is refused by the rule with its own message, by a
// build and through an imported artifact. Programs that hold a value of a
// tagged class, construct a library class without a constructor over a
// tagged base constructor, construct a tagged class through a library alias,
// or call an untagged method of a tagged class through a value build by every
// route.
NEURA_TEST(nir, a_program_names_no_type_or_constructor_tagged_internal) {
    const auto stamp = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const auto library = fs::temp_directory_path() / ("neura-nir-tagged-lib-" + stamp);
    const auto directory = fs::temp_directory_path() / ("neura-nir-tagged-" + stamp);
    fs::remove_all(library);
    fs::remove_all(directory);
    fs::create_directories(library / "std" / "zz");
    fs::create_directories(directory);
    fs::copy(environment.source_dir / "stdlib" / "std", library / "std",
             fs::copy_options::recursive | fs::copy_options::skip_existing);
    std::ofstream(library / "std" / "zz" / "kinds.nra", std::ios::binary) << R"nra(export let Kinds = module (
    export let Plain = class (
        export let init = func {};
    );

    .Internal
    export let Secret = class (
        export let init = func {};

        export let count = func -> int => 4;
    );

    export let any_secret = func -> class => new Secret();
    export let make_secret = func -> Secret => new Secret();

    .Internal
    export let Hidden = module (
        export let helper = func -> int => 1;

        export let Thing = class (
            export let init = func {};

            export let count = func -> int => 3;
        );
    );

    export let Shown = module (
        export let helper = func -> int => 1;
    );

    export let Thing = Hidden.Thing;

    export const Shade = enum (Light, Dark);

    .Internal
    export const Tint = enum (Light, Dark);
);
)nra";
    std::ofstream(library / "std" / "zz" / "based.nra", std::ios::binary) << R"nra(export let Based = module (
    export let Base = class (
        let n: int;

        .Internal
        export let init = func(n: int) {
            instance.n = n;
        };

        export let value = func -> int => n;
    );

    export let Open = class (let n: int) (
        export let value = func -> int => n;
    );

    export let Hid0 = class (
        .Internal
        export let init = func {};

        export let value = func -> int => 7;
    );

    export let Pub0 = class (
        export let init = func {};

        export let value = func -> int => 7;
    );

    export let HidMid = class:Hid0 (
        export let more = func -> int => 8;
    );

    export let Hooked = class (
        export let init = func {};

        .Internal
        export let hook = func -> int => 1;

        export let run = func -> int => hook();
    );

    export let Hooks = class (
        export let init = func {};

        export let hook = func -> int => 1;

        export let run = func -> int => hook();
    );
);
)nra";
    using Pairs = std::vector<std::pair<std::string, std::string>>;
    struct Case {
        std::string name;
        std::string declarations;
        std::string run;
        Pairs remap;
        std::string expected;
        std::function<void(IrProgram&)> edit;
    };
    const auto find = [](const IrProgram& program, const std::string& qualified) {
        const auto dot = qualified.find('.');
        for (SymbolId id = 0; id < program.symbols.size(); ++id) {
            const auto& item = program.symbols[id];
            if (item.name == qualified.substr(dot + 1) && library_declaration(program, id) &&
                item.owner < program.symbols.size() && program.symbols[item.owner].name == qualified.substr(0, dot))
                return id;
        }
        return no_symbol;
    };
    const auto each_program_node = [](IrProgram& program, const std::function<void(IrNode&)>& visit) {
        const std::function<void(IrNode&)> walk = [&](IrNode& node) {
            visit(node);
            for (auto* region : {&node.operands, &node.body, &node.alternative})
                for (auto& child : *region) walk(child);
        };
        for (auto& body : program.bodies)
            if (!library_declaration(program, body.owner))
                for (auto& node : body.instructions) walk(node);
    };
    // A base initialization that names no constructor.
    const auto unnamed_base = [&](IrProgram& program) {
        bool cleared = false;
        each_program_node(program, [&](IrNode& node) {
            if (node.op != IrOp::BaseInitialize) return;
            node.symbol = no_symbol;
            cleared = true;
        });
        check(cleared, "the forge cleared a base initialization's constructor");
    };
    const Pairs to_secret{{"Kinds.Plain", "Kinds.Secret"}, {"Plain.init", "Secret.init"}};
    const Pairs to_base{{"Based.Open", "Based.Base"}, {"Open.init", "Base.init"}, {"Open.value", "Base.value"}};
    const Pairs to_hid0{{"Based.Pub0", "Based.Hid0"}, {"Pub0.init", "Hid0.init"}, {"Pub0.value", "Hid0.value"}};
    const Pairs to_hooked{
        {"Based.Hooks", "Based.Hooked"}, {"Hooks.init", "Hooked.init"}, {"Hooks.hook", "Hooked.hook"}, {"Hooks.run", "Hooked.run"}};
    const std::string tagged = " .Internal-tagged ";
    const std::vector<Case> cases{
        {"a type test", "",
         "let v = kinds.any_secret();\n        if (v is kinds.Plain) { return 1; }\n        return 0;", to_secret,
         "a type argument names the" + tagged + "'Kinds.Secret'", {}},
        {"a cast", "", "let v = kinds.any_secret();\n        let p = v as kinds.Plain;\n        return 0;", to_secret,
         "a program names the type" + tagged + "'Kinds.Secret'", {}},
        {"new", "", "return new based.Open(5).value();", to_base, "a program names the" + tagged + "'Based.Base.init'",
         {}},
        {"super.init",
         "export let D = class:based.Open (\n        export let init = func(n: int) {\n            super.init(n);\n"
         "        };\n    );\n",
         "return new D(5).value();", to_base, "a program names the" + tagged + "'Based.Base.init'", {}},
        {"the constructor written for an => set constructor",
         "export let D = class:based.Pub0 (\n        let k: int;\n\n        export let init = func(k: int) {\n"
         "            super.init();\n            instance.k = k;\n        };\n    );\n",
         "return new D(3).value();", to_hid0, "a program names the" + tagged + "'Based.Hid0.init'", {}},
        {"a base initialization that names no constructor",
         "export let D = class:based.Pub0 (\n        export let init = func {\n            super.init();\n"
         "        };\n    );\n",
         "return new D().value();", to_hid0,
         "a base initialization that names no constructor runs the" + tagged + "'Based.Hid0.init'", unnamed_base},
        {"a class without a constructor",
         "export let D = class:based.Pub0 (\n        export let extra = func -> int => 1;\n    );\n",
         "return new D().value();", to_hid0,
         "a program class without a constructor runs the" + tagged + "'Based.Hid0.init'", {}},
        {"a program class between",
         "export let M = class:based.Pub0 (\n        export let extra = func -> int => 1;\n    );\n\n"
         "    export let D = class:M (\n        export let init = func {\n            super.init();\n        };\n"
         "    );\n",
         "return new D().value();", to_hid0,
         "a program class without a constructor runs the" + tagged + "'Based.Hid0.init'", {}},
        {"a function of a tagged module", "", "return kinds.Shown.helper();",
         {{"Kinds.Shown", "Kinds.Hidden"}, {"Shown.helper", "Hidden.helper"}},
         "a program names the" + tagged + "'Kinds.Hidden.helper'", {}},
        {"a tagged base", "export let D = class:kinds.Plain (\n        export let extra = func -> int => 1;\n    );\n",
         "return new D().extra();", to_secret, "a program declaration names the" + tagged + "'Kinds.Secret'", {}},
        {"a parameter's default variant", "export let pick = func(shade: kinds.Shade = kinds.Shade.Light) -> int => 1;\n",
         "return 0;", {{"Kinds.Shade", "Kinds.Tint"}, {"Shade.Light", "Tint.Light"}},
         "a program declaration names the" + tagged + "'Kinds.Tint.Light'", {}},
        {"an override",
         "export let D = class:based.Hooks (\n        export override let hook = func -> int => 2;\n    );\n",
         "return new D().run();", to_hooked,
         "a program declaration overrides the" + tagged + "'Based.Hooked.hook'", {}},
        {"a held value", "export let hold = func<T>(item: T) -> T => item;\n",
         "let secret = kinds.make_secret();\n        let held = hold(secret);\n"
         "        return if (held == secret) 1 else 0;",
         {}, "", {}},
        {"a library class between",
         "export let D = class:based.HidMid (\n        export let init = func {\n            super.init();\n"
         "        };\n    );\n\n    export let E = class:based.HidMid (\n"
         "        export let extra = func -> int => 1;\n    );\n",
         "return new based.HidMid().value() + new D().value() + new E().more();", {}, "", {}},
        {"a tagged class through a library alias", "", "return new kinds.Thing().count();", {}, "", {}},
        {"an untagged member of a tagged class through a value", "", "return kinds.make_secret().count();", {}, "",
         {}},
    };
    const auto module_text = [](const Case& item) {
        return "import Std.Zz.Based as based;\nimport Std.Zz.Kinds as kinds;\n\nexport let Lib = module (\n    " +
               item.declarations + (item.declarations.empty() ? "" : "\n    ") +
               "export let run = func -> int {\n        " + item.run + "\n    };\n);\n";
    };
    const auto program_text = [](const std::string& import) {
        return "import Std.Io.Console as console;\nimport Std.Program as program;\nimport " + import +
               " as lib;\n\nexport let Main = module : program.Entry (\n"
               "    export let main = func(args: string[]) -> program.ExitCode {\n"
               "        console.print_line(lib.run().to_string());\n        return program.ExitCode.Ok;\n    };\n);\n";
    };
    std::ofstream(directory / "main.nra") << program_text("Lib");
    std::ofstream(directory / "imports.nra") << program_text("\"lib.nir\".Lib");
    // Every type, target, base and overridden method of the program's own
    // code that names the first declaration of a pair now names the second.
    const auto repoint = [&](IrProgram& program, const Pairs& pairs) {
        std::map<SymbolId, SymbolId> map;
        for (const auto& [from, to] : pairs) {
            const auto source = find(program, from), target = find(program, to);
            check(source != no_symbol && target != no_symbol, from + " and " + to + " are in the program");
            map[source] = target;
        }
        std::size_t edits = 0;
        const auto moved = [&](SymbolId& id) {
            if (const auto found = map.find(id); found != map.end()) {
                id = found->second;
                ++edits;
            }
        };
        const std::function<void(IrType&)> retype = [&](IrType& type) {
            if (map.contains(type.symbol) && type.name == program.symbols[type.symbol].type.name)
                type.name = program.symbols[map.at(type.symbol)].type.name;
            moved(type.symbol);
            for (auto& argument : type.arguments) retype(argument);
        };
        each_program_node(program, [&](IrNode& node) {
            retype(node.type);
            for (auto& argument : node.type_arguments) retype(argument);
            moved(node.symbol);
        });
        for (SymbolId id = 0; id < program.symbols.size(); ++id) {
            auto& item = program.symbols[id];
            if (library_declaration(program, id)) continue;
            retype(item.type);
            moved(item.base);
            moved(item.overrides);
            for_each_attribute_symbol(item.attributes, [&](SymbolId& target) { moved(target); });
        }
        check(edits > 0, "the forge repointed a type, a target, a base or an override");
    };
    const auto lower = [&](const std::string& file) {
        return lower_sources({fs::canonical(directory / file)}, {directory}, library);
    };
    const auto refused = [&](const std::string& what, const std::string& expected, const auto& action) {
        try {
            action();
            fail(what + " was built");
        } catch (const Diagnostic& error) {
            check_equal(std::string(error.code()), std::string("E0899"), what + ": " + error.what());
            check(std::string(error.what()).find(expected) != std::string::npos, what + ": " + error.what());
        }
    };
    for (const auto& item : cases) {
        std::ofstream(directory / "lib.nra", std::ios::trunc) << module_text(item);
        auto program = lower("main.nra");
        auto artifact = lower("lib.nra");
        check(verify_ir(program).empty(), item.name + ": the untagged program is valid NeuraIR");
        check(verify_library_visibility(program).empty(), item.name + ": the untagged program passes the rule");
        try {
            backend::build(read_nir(write_nir(program), "honest.nir"));
            write_bytes(directory / "lib.nir", write_nir(artifact));
            backend::build(lower("imports.nra"));
        } catch (const Diagnostic& error) {
            fail(item.name + ": the untagged program was refused: " + error.what());
        }
        if (item.expected.empty()) continue;
        for (auto* forged : {&program, &artifact}) {
            if (!item.remap.empty()) repoint(*forged, item.remap);
            if (item.edit) item.edit(*forged);
        }
        const auto structural = verify_ir(program);
        check(structural.empty(),
              item.name + ": the forge is valid NeuraIR" + (structural.empty() ? "" : ": " + structural.front().message));
        const auto issues = verify_library_visibility(program);
        check(!issues.empty() && issues.front().message.find(item.expected) != std::string::npos,
              item.name + ": " + (issues.empty() ? std::string("accepted") : issues.front().message));
        refused(item.name + ": the forged .nir", item.expected,
                [&] { backend::build(read_nir(write_nir(program), "forged.nir")); });
        write_bytes(directory / "lib.nir", write_nir(artifact));
        refused(item.name + ": a program importing the forged artifact", item.expected,
                [&] { backend::build(lower("imports.nra")); });
    }
    fs::remove_all(library);
    fs::remove_all(directory);
}

// Control reaches the base's constructor before it can leave a derived
// constructor: nothing in the statement that runs it, or in the reference
// preparations before it, returns or yields. A forged return in a base
// argument, in a named argument's value, under a branch of an argument, or in
// a preparation made by hand would leave the constructor with the Stopwatch
// further up never constructed. A function value made in an argument has its
// own body, and a loop wholly inside an argument (a range, or a helper with
// an early return that the optimizer inlines) stays inside the statement.
NEURA_TEST(nir, nothing_in_a_derived_constructors_first_statement_leaves_it) {
    const auto directory = scratch_path("neura-nir-base-first-exit");
    fs::remove_all(directory);
    fs::create_directories(directory);
    const auto library = fs::canonical(environment.source_dir / "stdlib");
    std::ofstream(directory / "lib.nra") << R"nra(import Std.Collections.Sequence as sequence;
import Std.Time.Stopwatch as sw;
import Std.Time.SystemClock as clocks;

export let Lib = module (
    let clamp = func(n: int) -> int {
        if (n > 5) {
            return 5;
        }
        return n;
    };

    let apply = func(f: func(int) -> int, n: int) -> int => f(n);

    let sum = func(items: func() -> sequence.Sequence<int>) -> int {
        let total = 0;
        for (let item: int in items()) {
            total = total + item;
        }
        return total;
    };

    let add = func(values: List<int>) -> int {
        let total = 0;
        for (let value: int in values) {
            total = total + value;
        }
        return total;
    };

    export let M = class : sw.Stopwatch (
        export let total: int;

        export let init = func(n: int, k: int) {
            super.init(clocks.create());
            total = n + k;
        };
    );

    export let D = class : M (
        export let tag: int = 5;

        export let init = func(n: int) {
            super.init(k: 0, n: n);
            tag = n;
        };
    );

    export let P = class : M (
        export let init = func(n: int) {
            super.init(n, 1);
        };
    );

    export let R = class : M (
        export let init = func(seed: &int) {
            super.init(seed, 2);
            ++seed;
        };
    );

    export let H = class : M (
        export let init = func(n: int) {
            super.init(
                k: add(new(0 .. clamp(n))) + sum(new iterator() -> int {
                    if (n > 100) {
                        return;
                    }
                    yield n;
                }),
                n: apply(new func(v: int) -> int {
                    if (v > 1) {
                        return v;
                    }
                    return 0;
                }, n));
        };
    );

    export let make = func(n: int) -> M {
        let seed = n;
        let r = new R(&seed);
        if (n == 9) {
            return new D(n);
        }
        if (n == 8) {
            return new H(n);
        }
        if (n == 7) {
            return new P(n);
        }
        return r;
    };
);
)nra";
    const std::string main_text = R"nra(import Std.Io.Console as console;
import Std.Program as program;
import LIB as lib;

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        last d = lib.make(8);
        console.print_line("total " + d.total.to_string());
        d.start();
        console.print_line("running " + d.is_running.to_string());
        return program.ExitCode.Ok;
    };
);
)nra";
    const auto with_import = [&](const std::string& path) {
        auto text = main_text;
        text.replace(text.find("LIB"), 3, path);
        return text;
    };
    std::ofstream(directory / "main.nra") << with_import("Lib");
    std::ofstream(directory / "imports.nra") << with_import("\"lib.nir\".Lib");
    const auto init_of = [](IrProgram& program, std::string_view cls) -> IrBody* {
        for (auto& body : program.bodies) {
            if (body.owner >= program.symbols.size() || program.symbols[body.owner].name != "init" ||
                library_declaration(program, body.owner))
                continue;
            const auto owner = program.symbols[body.owner].owner;
            if (owner < program.symbols.size() && program.symbols[owner].name == cls && !body.instructions.empty())
                return &body;
        }
        return nullptr;
    };
    const auto node = [](IrOp op, IrType type, const Span& span) {
        IrNode result{};
        result.op = op;
        result.type = std::move(type);
        result.span = span;
        return result;
    };
    const IrType void_type{TypeKind::Void, "void", no_symbol, {}};
    const IrType bool_type{TypeKind::Bool, "bool", no_symbol, {}};
    // `value` becomes a scoped value that runs `statement` first.
    const auto before = [&](IrNode& value, IrNode statement) {
        auto scoped = node(IrOp::ScopedValue, value.type, value.span);
        scoped.body = {std::move(statement), value};
        value = std::move(scoped);
    };
    // The first argument of the base initialization of `cls`'s constructor.
    const auto positional = [&](IrProgram& program, std::string_view cls) -> IrNode* {
        auto* body = init_of(program, cls);
        if (!body) return nullptr;
        auto* first = &body->instructions.front();
        if (first->op == IrOp::Discard && first->operands.size() == 1) first = &first->operands.front();
        return first->op == IrOp::BaseInitialize && first->operands.size() >= 2 ? &first->operands[1] : nullptr;
    };
    struct Forge {
        std::string name;
        std::function<bool(IrProgram&)> apply;
    };
    const std::vector<Forge> forges{
        {"a return in a base argument",
         [&](IrProgram& program) {
             auto* value = positional(program, "P");
             if (!value) return false;
             before(*value, node(IrOp::Return, void_type, value->span));
             return true;
         }},
        {"a return in a named argument's value",
         [&](IrProgram& program) {
             auto* body = init_of(program, "D");
             if (!body) return false;
             auto* first = &body->instructions.front();
             if (first->op == IrOp::Discard && first->operands.size() == 1) first = &first->operands.front();
             if (first->op != IrOp::ScopedValue || first->body.front().op != IrOp::Initialize) return false;
             auto& value = first->body.front().operands.back();
             before(value, node(IrOp::Return, void_type, value.span));
             return true;
         }},
        {"a return on one path of a base argument",
         [&](IrProgram& program) {
             auto* value = positional(program, "P");
             if (!value) return false;
             auto nine = node(IrOp::Integer, value->type, value->span);
             nine.text = "9";
             auto equal = node(IrOp::Binary, bool_type, value->span);
             equal.text = "==";
             equal.operands = {*value, nine};
             auto branch = node(IrOp::Branch, void_type, value->span);
             branch.operands = {std::move(equal)};
             branch.body = {node(IrOp::Return, void_type, value->span)};
             before(*value, std::move(branch));
             return true;
         }},
        {"a return in a task scope in a base argument",
         [&](IrProgram& program) {
             auto* value = positional(program, "P");
             if (!value) return false;
             auto scope = node(IrOp::TaskScope, void_type, value->span);
             scope.body = {node(IrOp::Return, void_type, value->span)};
             before(*value, std::move(scope));
             return true;
         }},
        // The converter would refuse a yield in a function its resume chain
        // does not start; the verifier refuses it first.
        {"a yield in a base argument",
         [&](IrProgram& program) {
             auto* value = positional(program, "P");
             auto* body = init_of(program, "P");
             const auto field = std::ranges::find_if(program.symbols, [](const IrSymbol& item) {
                 return item.kind == SymbolKind::Field && item.name == "tag";
             });
             if (!value || field == program.symbols.end()) return false;
             set_attribute(program.symbols[body->owner], AttributeId::GeneratorResume,
                           attribute_symbol(static_cast<SymbolId>(field - program.symbols.begin())));
             auto yield = node(IrOp::Yield, void_type, value->span);
             yield.text = "1";
             before(*value, std::move(yield));
             return true;
         }},
        // A statement shaped as a parameter's reference preparation, which
        // the constructor runs before its base's.
        {"a return in a reference preparation",
         [&](IrProgram& program) {
             auto* body = init_of(program, "R");
             if (!body) return false;
             const auto& function = program.symbols[body->owner];
             const auto reference = program.symbols[function.parameters.front()].type;
             SymbolId constructor = no_symbol;
             IrType value_type{};
             for (SymbolId id = 0; id < program.symbols.size(); ++id) {
                 const auto& item = program.symbols[id];
                 if (item.owner != reference.symbol) continue;
                 if (item.kind == SymbolKind::Function && item.name == "init" && item.parameters.size() == 1)
                     constructor = id;
                 if (item.kind == SymbolKind::Field && item.name == "$value") value_type = item.type;
             }
             if (constructor == no_symbol) return false;
             const auto span = body->instructions.front().span;
             auto value = node(IrOp::Integer, value_type, span);
             value.text = "9";
             before(value, node(IrOp::Return, void_type, span));
             auto allocation = node(IrOp::Allocate, reference, span);
             allocation.symbol = constructor;
             allocation.text = std::string(region_reference);
             allocation.operands = {std::move(value)};
             IrSymbol slot{};
             slot.kind = SymbolKind::Local;
             slot.name = "$reference_seed";
             slot.span = span;
             slot.owner = body->owner;
             slot.type = reference;
             program.symbols.push_back(std::move(slot));
             auto preparation = node(IrOp::Initialize, void_type, span);
             preparation.symbol = static_cast<SymbolId>(program.symbols.size() - 1);
             preparation.text = "$reference_parameter";
             preparation.operands = {std::move(allocation)};
             check(reference_preparation(preparation) == ReferencePreparation::Parameter,
                   "the forged statement is a parameter's reference preparation");
             body->instructions.insert(body->instructions.begin(), std::move(preparation));
             return true;
         }},
    };
    const std::string expected = "can leave before it runs a constructor of";
    const auto honest = lower_sources({fs::canonical(directory / "main.nra")}, {directory}, library);
    check(verify_ir(honest).empty(), "the honest program is valid NeuraIR");
    const auto honest_artifact = lower_sources({fs::canonical(directory / "lib.nra")}, {directory}, library);
    try {
        backend::build(read_nir(write_nir(honest), "honest.nir"));
        write_bytes(directory / "lib.nir", write_nir(honest_artifact));
        backend::build(lower_sources({fs::canonical(directory / "imports.nra")}, {directory}, library));
    } catch (const Diagnostic& error) {
        fail(std::string("the honest program was refused: ") + error.what());
    }
    // A loop with a break wholly inside an argument stays accepted.
    {
        auto program = honest;
        auto* value = positional(program, "P");
        check(value != nullptr, "P's constructor has a base argument");
        auto condition = node(IrOp::Boolean, bool_type, value->span);
        condition.text = "true";
        auto loop = node(IrOp::Loop, void_type, value->span);
        loop.operands = {std::move(condition)};
        loop.body = {node(IrOp::Break, void_type, value->span)};
        before(*value, std::move(loop));
        const auto issues = verify_ir(program);
        check(issues.empty(), issues.empty() ? "" : issues.front().message);
    }
    const auto refused = [&](const std::vector<VerificationIssue>& issues) {
        return std::ranges::any_of(
            issues, [&](const VerificationIssue& issue) { return issue.message.find(expected) != std::string::npos; });
    };
    for (const auto& forge : forges) {
        {
            auto program = honest;
            check(forge.apply(program), forge.name + ": forged in the program");
            const auto issues = verify_ir(program);
            check(refused(issues), forge.name + ": " + (issues.empty() ? std::string("accepted") : issues.front().message));
            try {
                backend::build(read_nir(write_nir(program), "forged.nir"));
                fail(forge.name + ": the forged .nir was built");
            } catch (const Diagnostic& error) {
                check_equal(std::string(error.code()), std::string("E0899"), error.what());
                check(std::string(error.what()).find(expected) != std::string::npos, error.what());
            }
        }
        {
            auto artifact = honest_artifact;
            check(forge.apply(artifact), forge.name + ": forged in the artifact");
            write_bytes(directory / "lib.nir", write_nir(artifact));
            try {
                backend::build(lower_sources({fs::canonical(directory / "imports.nra")}, {directory}, library));
                fail(forge.name + ": a program importing the forged artifact was built");
            } catch (const Diagnostic& error) {
                check(std::string(error.what()).find(expected) != std::string::npos, error.what());
            }
        }
    }
    fs::remove_all(directory);
}

// A .nir holds its own copy of the root class and of each primitive
// reference layout. The loader compares them with the compiler's own for a
// .nir given to a command and for an imported artifact alike, including one
// that names no library file, and with no installed library.
NEURA_TEST(nir, the_root_class_and_reference_layouts_of_a_nir_are_the_compilers_own) {
    const auto directory = scratch_path("neura-nir-root-and-references");
    fs::remove_all(directory);
    fs::create_directories(directory);
    const auto library = fs::canonical(environment.source_dir / "stdlib");
    std::ofstream(directory / "lib.nra") << R"nra(export let Lib = module (
    export let Box = class (
        export let tag: int32 = 3;
    );

    export let same = func(box: Box) -> bool => box.equals(box);

    export let bump = func(value: &int32) {
        value += 1;
    };
);
)nra";
    std::ofstream(directory / "imports.nra") << R"nra(import Std.Io.Console as console;
import Std.Program as program;
import "lib.nir".Lib as lib;

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let count: int32 = 1;
        lib.bump(&count);
        console.print_line(lib.same(new lib.Box()).to_string() + " " + count.to_string());
        return program.ExitCode.Ok;
    };
);
)nra";
    const auto honest = lower_sources({fs::canonical(directory / "lib.nra")}, {directory}, library);
    check(std::ranges::none_of(honest.symbols, [](const IrSymbol& item) {
              return item.kind == SymbolKind::File && !item.library_path.empty();
          }), "the module names no library file");
    const auto root = [](const IrProgram& program) {
        return static_cast<SymbolId>(std::ranges::find_if(program.symbols, [](const IrSymbol& item) {
                   return item.kind == SymbolKind::Class && item.owner == no_symbol && item.name == "$class";
               }) - program.symbols.begin());
    };
    const auto reference = [](const IrProgram& program) {
        return static_cast<SymbolId>(std::ranges::find_if(program.symbols, [](const IrSymbol& item) {
                   return item.kind == SymbolKind::Class && item.type.name == "&int32";
               }) - program.symbols.begin());
    };
    check(root(honest) < honest.symbols.size() && reference(honest) < honest.symbols.size(),
          "the module holds a root class and an &int32 layout");
    const std::vector<std::pair<std::string, std::function<void(IrProgram&)>>> forges{
        {"the root's equals inverted",
         [&](IrProgram& program) {
             const auto cls = root(program);
             for (auto& body : program.bodies) {
                 if (body.owner >= program.symbols.size() || program.symbols[body.owner].owner != cls ||
                     program.symbols[body.owner].name != "equals")
                     continue;
                 std::function<void(IrNode&)> walk = [&](IrNode& node) {
                     if (node.op == IrOp::Binary && node.text == "==") node.text = "!=";
                     for (auto* region : {&node.operands, &node.body, &node.alternative})
                         for (auto& child : *region) walk(child);
                 };
                 for (auto& node : body.instructions) walk(node);
             }
         }},
        {"the reference layout's $value renamed",
         [&](IrProgram& program) {
             for (auto& item : program.symbols)
                 if (item.owner == reference(program) && item.name == "$value") item.name = "$renamed";
         }},
        {"a $owner added to the reference layout",
         [&](IrProgram& program) {
             IrSymbol field{};
             field.kind = SymbolKind::Field;
             field.name = "$owner";
             field.owner = reference(program);
             field.span = program.symbols[field.owner].span;
             field.type = IrType{TypeKind::Integer, "int64", no_symbol, {}};
             program.symbols.push_back(field);
         }},
    };
    const auto file = directory / "lib.nir";
    const auto accepted = [&](const IrProgram& program, const fs::path& with, const std::string& label) {
        try {
            check_artifact_library(file, write_nir(program), with);
        } catch (const Diagnostic& error) {
            fail(label + ": refused: " + error.what());
        }
    };
    accepted(honest, library, "the honest module");
    accepted(honest, {}, "the honest module with no installed library");
    write_bytes(file, write_nir(honest));
    try {
        backend::build(lower_sources({fs::canonical(directory / "imports.nra")}, {directory}, library));
    } catch (const Diagnostic& error) {
        fail(std::string("the honest artifact was refused: ") + error.what());
    }
    for (const auto& [label, forge] : forges) {
        auto program = honest;
        forge(program);
        for (const auto& with : {library, fs::path{}}) {
            try {
                check_artifact_library(file, write_nir(program), with);
                fail(label + ": the .nir was accepted" + (with.empty() ? " with no installed library" : ""));
            } catch (const Diagnostic& error) {
                check_equal(std::string(error.code()), std::string("E0707"), label + ": " + error.what());
            }
        }
        write_bytes(file, write_nir(program));
        try {
            backend::build(lower_sources({fs::canonical(directory / "imports.nra")}, {directory}, library));
            fail(label + ": a program importing it was built");
        } catch (const Diagnostic& error) {
            check_equal(std::string(error.code()), std::string("E0707"), label + " (imported): " + error.what());
        }
    }
    fs::remove_all(directory);
}

// The converter makes a closure of an allocation of a class named as a
// closure environment, and with nothing captured runs no constructor. Only a
// closure construction makes one, and it has no base but its function type's
// class. The forges rename a program class over a fieldless library class
// whose constructor has an effect, and one with no base, by both routes. No
// installed library class has that shape, so the test adds one to a copy of
// the library.
NEURA_TEST(nir, only_a_closure_construction_makes_a_closure_environment) {
    const auto directory = scratch_path("neura-nir-closure-environment");
    fs::remove_all(directory);
    fs::create_directories(directory);
    const auto copied = directory / "library";
    fs::copy(environment.source_dir / "stdlib", copied, fs::copy_options::recursive);
    fs::create_directories(copied / "std" / "zz");
    std::ofstream(copied / "std" / "zz" / "guarded.nra") << R"nra(import Std.Io.Console as console;

export let Guarded = module (
    export let Guard = class (
        export let init = func() {
            console.print_line("guard");
        };
    );
);
)nra";
    const auto library = fs::canonical(copied);
    std::ofstream(directory / "lib.nra") << R"nra(import Std.Zz.Guarded as guarded;
import Std.Io.Console as console;

export let Lib = module (
    export let Mark = class : guarded.Guard (
        export let init = func() {
            super.init();
        };

        export let show = func() -> string => "mark";
    );

    export let Plain = class (
        export let init = func() {
            console.print_line("plain");
        };

        export let show = func() -> string => "plain shown";
    );

    export let Base = class (
        export let show = func() -> string => "base shown";
    );

    export let Sub = class : Base (
    );

    export let mark = func() -> Mark => new Mark();
    export let plain = func() -> Plain => new Plain();
    export let sub = func() -> Base => new Sub();
);
)nra";
    const std::string main_text = R"nra(import Std.Io.Console as console;
import Std.Program as program;
import LIB as lib;

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line(lib.mark().show());
        console.print_line(lib.plain().show());
        console.print_line(lib.sub().show());
        return program.ExitCode.Ok;
    };
);
)nra";
    const auto with_import = [&](const std::string& path) {
        auto text = main_text;
        text.replace(text.find("LIB"), 3, path);
        return text;
    };
    std::ofstream(directory / "main.nra") << with_import("Lib");
    std::ofstream(directory / "imports.nra") << with_import("\"lib.nir\".Lib");
    // Plain and Base also lose their base, the root, as a closure environment
    // has none before specialization: what is left to refuse is Plain's
    // allocation, and Sub, which extends Base.
    const auto rename = [](IrProgram& program, std::string_view from) {
        for (SymbolId id = 0; id < program.symbols.size(); ++id) {
            auto& item = program.symbols[id];
            if (item.kind == SymbolKind::Class && item.name == from && !library_declaration(program, id)) {
                item.name = "$closure" + std::string(from);
                if (from != "Mark") item.base = no_symbol;
                return true;
            }
        }
        return false;
    };
    const std::vector<std::pair<std::string, std::string>> forges{
        {"Mark", "the closure environment %"}, {"Plain", "which only a closure construction makes"},
        {"Base", "extends the closure environment %"}};
    const auto honest = lower_sources({fs::canonical(directory / "main.nra")}, {directory}, library);
    check(verify_ir(honest).empty(), "the honest program is valid NeuraIR");
    const auto honest_artifact = lower_sources({fs::canonical(directory / "lib.nra")}, {directory}, library);
    write_bytes(directory / "lib.nir", write_nir(honest_artifact));
    try {
        backend::build(lower_sources({fs::canonical(directory / "imports.nra")}, {directory}, library));
    } catch (const Diagnostic& error) {
        fail(std::string("the honest artifact was refused: ") + error.what());
    }
    for (const auto& [renamed, expected] : forges) {
        {
            auto program = honest;
            check(rename(program, renamed), renamed + ": renamed in the program");
            const auto issues = verify_ir(program);
            check(!issues.empty() && issues.front().message.find(expected) != std::string::npos,
                  renamed + ": " + (issues.empty() ? std::string("accepted") : issues.front().message));
            try {
                backend::build(read_nir(write_nir(program), "forged.nir"));
                fail(renamed + ": the forged .nir was built");
            } catch (const Diagnostic& error) {
                check_equal(std::string(error.code()), std::string("E0899"), error.what());
            }
        }
        {
            auto artifact = honest_artifact;
            check(rename(artifact, renamed), renamed + ": renamed in the artifact");
            write_bytes(directory / "lib.nir", write_nir(artifact));
            try {
                backend::build(lower_sources({fs::canonical(directory / "imports.nra")}, {directory}, library));
                fail(renamed + ": a program importing the forged artifact was built");
            } catch (const Diagnostic& error) {
                check(std::string(error.what()).find(expected) != std::string::npos, error.what());
            }
        }
    }
    fs::remove_all(directory);
}

// A function-value class's receiver states the function type of the class's
// `$invoke`, which every MakeClosure of the class states too: a body cannot
// state its receiver as a function type of its choice. And a generic class
// whose constructors take arguments is not allocated without one, before or
// after specialization.
NEURA_TEST(nir, closure_receivers_and_generic_allocations_state_what_the_class_records) {
    const auto directory = scratch_path("neura-nir-closure-generic");
    fs::remove_all(directory);
    fs::create_directories(directory);
    const auto library = fs::canonical(environment.source_dir / "stdlib");
    std::ofstream(directory / "main.nra") << R"nra(import Std.Io.Console as console;
import Std.Program as program;

let G = class<T> (
    export let value: T;

    export let init = func(x: T) {
        value = x;
    };
);

export let Main = module : program.Entry (
    let apply = func(f: func(int32) -> string, x: int32) -> string => f(x);

    export let main = func(args: string[]) -> program.ExitCode {
        let prefix = "n=";
        console.print_line(apply(func(x: int32) -> string { return prefix + x.to_string(); }, 4));
        last g = new G<int32>(5);
        console.print_line(g.value.to_string());
        return program.ExitCode.Ok;
    };
);
)nra";
    const auto honest = lower_sources({fs::canonical(directory / "main.nra")}, {directory}, library);
    check(verify_ir(honest).empty(), "the honest program is valid NeuraIR");
    {
        // The closure's receiver stated as func(int32) -> int32.
        auto program = honest;
        std::size_t edits = 0;
        for (auto& body : program.bodies) {
            if (body.owner >= program.symbols.size() || library_declaration(program, body.owner)) continue;
            const auto owner = program.symbols[body.owner].owner;
            if (owner >= program.symbols.size() || !program.symbols[owner].name.starts_with("$closure")) continue;
            std::function<void(IrNode&)> walk = [&](IrNode& node) {
                if (node.op == IrOp::Receiver && is_function_value(node.type) && node.type.arguments.size() == 2) {
                    node.type.arguments.back() = node.type.arguments.front();
                    ++edits;
                }
                for (auto* region : {&node.operands, &node.body, &node.alternative})
                    for (auto& child : *region) walk(child);
            };
            for (auto& node : body.instructions) walk(node);
        }
        check(edits > 0, "the closure has a receiver of function type");
        const auto issues = verify_ir(program);
        check(!issues.empty() && issues.front().message.find("'s body has type func(int32) -> int32") != std::string::npos,
              issues.empty() ? std::string("a closure receiver of another function type is accepted")
                             : issues.front().message);
    }
    const auto generic = std::ranges::find_if(honest.symbols, [&](const IrSymbol& item) {
        return item.kind == SymbolKind::Class && item.name == "G" && !library_declaration(honest, &item - honest.symbols.data());
    });
    check(generic != honest.symbols.end(), "the program declares G");
    if (generic != honest.symbols.end()) {
        const auto g = static_cast<SymbolId>(generic - honest.symbols.begin());
        const auto allocate_in_main = [](IrProgram& program, IrType type) {
            for (auto& body : program.bodies) {
                if (body.owner >= program.symbols.size() || program.symbols[body.owner].name != "main" ||
                    library_declaration(program, body.owner))
                    continue;
                IrNode allocation = literal(IrOp::Allocate, std::move(type), "", program.symbols[body.owner].span);
                IrNode discard =
                    literal(IrOp::Discard, IrType{TypeKind::Void, "void", no_symbol, {}}, "", allocation.span);
                discard.operands.push_back(std::move(allocation));
                body.instructions.insert(body.instructions.begin(), std::move(discard));
                return;
            }
        };
        const auto refused_allocation = [](const IrProgram& program, std::string_view label) {
            const auto issues = verify_ir(program);
            check(!issues.empty() && issues.front().message.find("an allocation without a constructor reaches") !=
                                         std::string::npos,
                  std::string(label) + ": " + (issues.empty() ? std::string("accepted") : issues.front().message));
        };
        // Before specialization: the allocation names the generic G.
        auto before = honest;
        auto type = before.symbols[g].type;
        type.arguments = {IrType{TypeKind::Integer, "int32", no_symbol, {}}};
        allocate_in_main(before, type);
        refused_allocation(before, "G<int32> before specialization");
        // After specialization: the instance owns its copy of G's constructor.
        auto after = honest;
        specialize(after);
        const auto instance = std::ranges::find_if(after.symbols, [](const IrSymbol& item) {
            return item.kind == SymbolKind::Class && item.name == "G<int32>";
        });
        check(instance != after.symbols.end(), "specialization made G<int32>");
        if (instance != after.symbols.end()) {
            allocate_in_main(after, instance->type);
            refused_allocation(after, "G<int32> after specialization");
        }
    }
    fs::remove_all(directory);
}

// The forges the CLI route test (tests/tools/nir-visibility-routes.py) runs
// through every command that accepts NeuraIR: with NEURA_VISIBILITY_FORGE_DIR
// set, writes honest.nir, forged.nir (the sealed allocation in main), and the
// artifact pair of the test above there. Without it, does nothing.
NEURA_TEST(nir, writes_visibility_forges_for_the_cli) {
    const char* target = std::getenv("NEURA_VISIBILITY_FORGE_DIR");
    if (!target || !*target) return;
    const fs::path directory(target);
    fs::create_directories(directory);
    VisibilityFixture fixture(environment);
    write_bytes(directory / "honest.nir", write_nir(fixture.honest));
    const auto allocation = fixture.find("std/random/random.nra", [&](const IrNode& node) {
        return node.op == IrOp::Allocate && in_range(fixture.honest, node.symbol) &&
               fixture.honest.symbols[fixture.honest.symbols[node.symbol].owner].name == "Random";
    });
    check(allocation.has_value(), "random.nra allocates a Random");
    if (allocation) write_bytes(directory / "forged.nir", write_nir(fixture.with_statement(with_literals(*allocation))));
    check(write_forged_artifact(directory, fixture.library), "the forged artifact is otherwise valid NeuraIR");
}

// Reflection and library-internal types that a program reaches only through
// values (docs/design/Reflect030.md, The descriptor model). No module of the
// installed library has these shapes in a form a test can reach, so this adds
// one to a copy of the library: a non-exported class whose base is exported,
// an exported class implementing a non-exported interface, and an exported
// function returning a value of a non-exported enum.
NEURA_TEST(nir, reflection_describes_values_of_library_internal_types_by_what_is_visible) {
    const auto directory = scratch_path("neura-reflect-library-internal");
    fs::remove_all(directory);
    fs::create_directories(directory);
    const auto library = directory / "library";
    fs::copy(environment.source_dir / "stdlib", library, fs::copy_options::recursive);
    fs::create_directories(library / "std" / "zz");
    std::ofstream(library / "std" / "zz" / "probe.nra") << R"(export let Probe = module (
    export let Shown = class (
        export let a: int32 = 1;
    );
    let Hidden = class:Shown (
        export let b: int32 = 2;
    );
    let Secret = interface (
        let tag = func -> int32;
    );
    export let Open = class implements Secret (
        export let tag = func -> int32 => 3;
    );
    const Mode = enum (One, Two);
    export let hidden = func -> Shown => new Hidden();
    export let mode = func -> Mode => Mode.Two;
);
)";
    const auto write = [&](std::string_view name, std::string_view body) {
        const auto path = directory / name;
        std::ofstream(path) << R"(import Std.Io.Console as console;
import Std.Program as program;
import Std.Zz.Probe as probe;
import Std.Reflect.Type.TypeDescriptor as types;
import Std.Reflect.Dynamic.Variant as variants;

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
)" << body << R"(        return program.ExitCode.Ok;
    };
);
)";
        return fs::canonical(path);
    };
    const auto trusted = fs::canonical(library);
    const auto described = write("described.nra",
        "        console.print_line(variants.of(probe.hidden()).descriptor().qualified_name);\n"
        "        console.print_line(types.of<probe.Open>().interfaces.length.to_string());\n");
    const auto image = backend::build(lower_sources({described}, {described.parent_path()}, trusted)).image;
    const auto run = run_captured(nvr::load(nvr::encode(image)));
    check(run.result.completed, "the program runs");
    // The hidden class answers as its nearest visible base, and the
    // non-exported interface is not listed.
    check_equal(run.output, std::string("Probe.Shown\n0\n"), "descriptors of values of internal types");

    const auto packed = write("packed.nra", "        console.print_line(variants.of(probe.mode()).descriptor().name);\n");
    try {
        (void)backend::build(lower_sources({packed}, {packed.parent_path()}, trusted));
        fail("a value of a non-exported enum was packed");
    } catch (const Diagnostic& error) {
        check_equal(std::string(error.code()), std::string("E1301"), error.what());
    }
    fs::remove_all(directory);
}

// A record's layout is derived from its components, not written in .nir:
// a construction or a type that disagrees with the record's components is
// refused by the verifier of a program read from .nir, and by the build.
NEURA_TEST(nir, record_forgeries_are_refused) {
    const auto directory = fs::temp_directory_path() / "neura-nir-record-forgeries";
    fs::create_directories(directory);
    const auto source = directory / "records.nra";
    std::ofstream(source) << R"(const P = record (x: int, y: string);
const Plain = class (export let x: int = 0;);
export const make = func() -> P => P(1, "a");
export const first = func(p: P) -> int => p.x;
)";
    const auto honest = lower_files({source});
    const auto reread = read_nir(write_nir(honest), "records.nir");
    check(verify_ir(reread).empty(), "the honest program verifies after .nir");

    const auto find_symbol = [](const IrProgram& program, std::string_view name, SymbolKind kind) {
        for (SymbolId id = 0; id < program.symbols.size(); ++id)
            if (program.symbols[id].name == name && program.symbols[id].kind == kind) return id;
        return no_symbol;
    };
    // Applies the edit to every node of the program; reports whether any changed.
    const auto edit = [](IrProgram& program, const std::function<bool(IrNode&)>& change) {
        bool changed = false;
        std::function<void(std::vector<IrNode>&)> walk = [&](std::vector<IrNode>& nodes) {
            for (auto& node : nodes) {
                changed = change(node) || changed;
                walk(node.operands);
                walk(node.body);
                walk(node.alternative);
            }
        };
        for (auto& body : program.bodies) walk(body.instructions);
        return changed;
    };
    const auto refused = [&](IrProgram forged, std::string_view label, std::string_view expected) {
        const auto file = read_nir(write_nir(forged), "forged.nir");
        const auto issues = verify_ir(file);
        const bool found = std::ranges::any_of(issues, [&](const VerificationIssue& issue) {
            return issue.message.find(expected) != std::string::npos;
        });
        check(found, std::string(label) + ": the verifier reports '" + std::string(expected) + "'" +
                         (issues.empty() ? std::string(", but it reports nothing") : ", but reports: " + issues.front().message));
        bool built = false;
        try {
            backend::build(file);
            built = true;
        } catch (const Diagnostic&) {
        }
        check(!built, std::string(label) + ": the build refuses it");
    };
    const auto is_construction = [](const IrNode& node) {
        return node.op == IrOp::Allocate && node.type.kind == TypeKind::Record;
    };

    // A construction with a component too few.
    auto short_construction = honest;
    check(edit(short_construction, [&](IrNode& node) {
              if (!is_construction(node) || node.operands.size() != 2) return false;
              node.operands.pop_back();
              return true;
          }),
          "the construction was found");
    refused(short_construction, "a component too few", "has 1 component(s), expected 2");

    // A construction whose second component has the first one's type.
    auto swapped = honest;
    check(edit(swapped, [&](IrNode& node) {
              if (!is_construction(node) || node.operands.size() != 2) return false;
              node.operands[1] = node.operands[0];
              return true;
          }),
          "the construction was found again");
    refused(swapped, "a component of another type", "component");

    // A record type that names a class that is not a record.
    auto renamed = honest;
    const auto plain = find_symbol(renamed, "Plain", SymbolKind::Class);
    check(plain != no_symbol, "the class Plain was found");
    check(edit(renamed, [&](IrNode& node) {
              if (node.type.kind != TypeKind::Record) return false;
              node.type.symbol = plain;
              return true;
          }),
          "a node of a record type was found");
    refused(renamed, "a record type naming a class", "a record type must name a record declaration");

    // A record declaration whose type is not the record kind.
    auto object = honest;
    const auto record = find_symbol(object, "P", SymbolKind::Class);
    check(record != no_symbol, "the record P was found");
    object.symbols[record].type.kind = TypeKind::Object;
    // The reader or, failing that, the verifier refuses it.
    bool refused_kind = false;
    try {
        refused_kind = !verify_ir(read_nir(write_nir(object), "forged.nir")).empty();
    } catch (const Diagnostic&) {
        refused_kind = true;
    }
    check(refused_kind, "a record without the record kind is refused");
    fs::remove_all(directory);
}

// A `mut` method of a record carries `function.mut`, the box through which
// it borrows the caller's place. The attribute survives .nir, the store into
// its receiver verifies only in such a method, and the attribute on a
// function that is not a method of the box's record is refused.
NEURA_TEST(nir, mut_method_forgeries_are_refused) {
    const auto directory = fs::temp_directory_path() / "neura-nir-mut-forgeries";
    fs::create_directories(directory);
    const auto source = directory / "mut.nra";
    std::ofstream(source) << R"(const P = record (let x: int) (
    export mut const bump = func() { x++; };
    export const read = func() -> int => x;
);
export const twice = func(p: &P) { p.bump(); p.bump(); };
export const loose = func() -> int => 1;
)";
    const auto honest = lower_files({source});
    const auto reread = read_nir(write_nir(honest), "mut.nir");
    check(verify_ir(reread).empty(), "the honest program verifies after .nir");
    const auto find_symbol = [](const IrProgram& program, std::string_view name) {
        for (SymbolId id = 0; id < program.symbols.size(); ++id)
            if (program.symbols[id].name == name && program.symbols[id].kind == SymbolKind::Function) return id;
        return no_symbol;
    };
    const auto bump = find_symbol(reread, "bump");
    check(bump != no_symbol && has_attribute(reread.symbols[bump], AttributeId::FunctionMut),
          "function.mut survives .nir");
    const auto refused = [&](IrProgram forged, std::string_view label, std::string_view expected) {
        const auto issues = verify_ir(read_nir(write_nir(forged), "forged.nir"));
        const bool found = std::ranges::any_of(issues, [&](const VerificationIssue& issue) {
            return issue.message.find(expected) != std::string::npos;
        });
        check(found, std::string(label) + ": the verifier reports '" + std::string(expected) + "'" +
                         (issues.empty() ? std::string(", but it reports nothing") : ", but reports: " + issues.front().message));
    };
    // The attribute on a function that is no method of the record.
    auto moved = honest;
    const auto box = find_attribute(moved.symbols[find_symbol(moved, "bump")], AttributeId::FunctionMut)->value;
    set_attribute(moved.symbols[find_symbol(moved, "loose")], AttributeId::FunctionMut, box);
    refused(moved, "function.mut on a free function", "does not name its record's borrow");
    // Without the attribute the method's store into its receiver is no place.
    auto stripped = honest;
    auto& method = stripped.symbols[find_symbol(stripped, "bump")];
    std::erase_if(method.attributes, [](const IrAttribute& item) { return item.id == AttributeId::FunctionMut; });
    refused(stripped, "a receiver store without function.mut", "store destination is not a binding, field, or element");
    fs::remove_all(directory);
}

// A `last` field or record component keeps the value its construction gave
// it (Types.md, Records; ObjectLifecycle.md, Definite initialization), and
// lowering relies on that, as a caller's narrowing does across a `mut` call.
// A .nir can store anything anywhere, so the verifier admits a store to one
// only in the forms lowering emits: in its own class's `init`, through
// `instance`, once, before `instance` escapes; a store into a borrowed record
// only as the rebuild that copies each `last` component from the place; and
// a `mut` call or a borrow only on a place whose components on the way are
// `let`. Each forgery is refused with its reason, and at the .nir build
// route as E0706.
NEURA_TEST(nir, last_store_forgeries_are_refused) {
    const auto directory = fs::temp_directory_path() / "neura-nir-last-forgeries";
    fs::create_directories(directory);
    const auto source = directory / "last.nra";
    std::ofstream(source) << R"(const P = record (c: int?, let k: int) (
    export mut const bump = func() { k++; };
);
const Q = record (let p: P, let n: int);
const D = class (export let r: P) ( );
const none = func() -> int? => nil;
const sink = func(c: C) { };
const C = class (
    export last k: int;
    export let n: int = 0;
    export const init = func(v: int) {
        if (v < 0) {
            k = 0;
            trap_with_message("negative");
        }
        k = v;
        sink(instance);
    };
    export const touch = func() { n = n + 1; };
);
const set = func(p: &P) { p.k = 7; };
const borrow = func(p: &P) { };
export const run = func() -> int {
    const h = func(r: &P) { r.k = 1; };
    let p = P(5, 0);
    let q = Q(P(6, 0), 1);
    let d = new D(P(7, 0));
    set(&p);
    p.bump();
    q.p.bump();
    borrow(&q.p);
    d.r.bump();
    return p.k + new C(1).k;
};
)";
    const auto honest = lower_files({source});
    const auto honest_bytes = write_nir(honest);
    check(verify_ir(read_nir(honest_bytes, "last.nir")).empty(), "the honest program verifies after .nir");
    const auto find = [](const IrProgram& program, std::string_view name, SymbolKind kind, std::string_view owner = {}) {
        for (SymbolId id = 0; id < program.symbols.size(); ++id) {
            const auto& item = program.symbols[id];
            if (item.name != name || item.kind != kind) continue;
            if (!owner.empty() && (item.owner >= program.symbols.size() || program.symbols[item.owner].name != owner))
                continue;
            return id;
        }
        return no_symbol;
    };
    const auto body_of = [](IrProgram& program, SymbolId owner) -> std::vector<IrNode>& {
        for (auto& body : program.bodies)
            if (body.owner == owner) return body.instructions;
        throw std::runtime_error("no body");
    };
    const auto edit = [](std::vector<IrNode>& nodes, const std::function<bool(IrNode&)>& change) {
        bool changed = false;
        std::function<void(std::vector<IrNode>&)> walk = [&](std::vector<IrNode>& items) {
            for (auto& node : items) {
                if (change(node)) changed = true;
                walk(node.operands);
                walk(node.body);
                walk(node.alternative);
            }
        };
        walk(nodes);
        return changed;
    };
    const auto refused = [&](const IrProgram& forged, std::string_view label, std::string_view expected,
                             bool artifact = false) {
        const auto bytes = write_nir(forged);
        const auto issues = verify_ir(read_nir(bytes, "forged.nir"));
        const bool found = std::ranges::any_of(issues, [&](const VerificationIssue& issue) {
            return issue.message.find(expected) != std::string::npos;
        });
        check(found, std::string(label) + ": the verifier reports '" + std::string(expected) + "'" +
                         (issues.empty() ? std::string(", but it reports nothing") : ", but reports: " + issues.front().message));
        if (!artifact) return;
        std::string code;
        try {
            check_artifact_library(directory / "forged.nir", bytes, environment.source_dir / "stdlib");
        } catch (const Diagnostic& error) {
            code = std::string(error.code()) + ": " + error.what();
        }
        check(code.starts_with("E0706") && code.find(expected) != std::string::npos,
              std::string(label) + ": the .nir build route refuses it as E0706, got '" + code + "'");
    };
    const auto P = find(honest, "P", SymbolKind::Class);
    const auto pc = find(honest, "c", SymbolKind::Field, "P");
    const auto none = find(honest, "none", SymbolKind::Function);
    const auto call_none = [&](const IrNode& like) {
        IrNode call{};
        call.op = IrOp::Call;
        call.symbol = none;
        call.type = honest.symbols[pc].type;
        call.span = like.span;
        return call;
    };
    // The rebuild in `function`'s body sets the `last` component c absent.
    const auto absent_c = [&](IrProgram& program, SymbolId function) {
        return edit(body_of(program, function), [&](IrNode& node) {
            if (node.op != IrOp::Allocate || node.type.kind != TypeKind::Record || node.type.symbol != P ||
                node.operands.empty() || node.operands[0].op != IrOp::Field || node.operands[0].symbol != pc ||
                node.operands[0].operands.empty() || node.operands[0].operands[0].op != IrOp::Load)
                return false;
            node.operands[0] = call_none(node.operands[0]);
            return true;
        });
    };

    // Through a `mut` method's receiver: the narrowing a caller keeps across
    // the call would read an absent c as present.
    auto through_mut = honest;
    check(absent_c(through_mut, find(honest, "bump", SymbolKind::Function, "P")), "bump's rebuild was found");
    refused(through_mut, "a mut method rebuilds c", "changes the 'last' component", true);
    // Through an `&P` parameter of a function.
    auto through_borrow = honest;
    check(absent_c(through_borrow, find(honest, "set", SymbolKind::Function)), "set's rebuild was found");
    refused(through_borrow, "an &P function rebuilds c", "changes the 'last' component");
    // Through an `&P` parameter of a lambda.
    auto through_lambda = honest;
    bool lambda = false;
    for (const auto& body : honest.bodies)
        if (honest.symbols[body.owner].name == "$invoke") lambda = absent_c(through_lambda, body.owner) || lambda;
    check(lambda, "the lambda's rebuild was found");
    refused(through_lambda, "a lambda rebuilds c", "changes the 'last' component");
    // A component stored directly through the borrow, not rebuilt.
    auto direct = honest;
    check(edit(body_of(direct, find(honest, "set", SymbolKind::Function)), [&](IrNode& node) {
              if (node.op != IrOp::Store || node.operands[1].op != IrOp::Allocate) return false;
              IrNode component{};
              component.op = IrOp::Field;
              component.symbol = pc;
              component.type = honest.symbols[pc].type;
              component.span = node.span;
              component.operands.push_back(node.operands[0]);
              node.operands = {component, call_none(node)};
              return true;
          }),
          "set's store was found");
    refused(direct, "a component stored outside its record's constructor", "a record's component is stored only");

    // A class's `last` field stored outside its constructor.
    const auto C = find(honest, "C", SymbolKind::Class);
    const auto ck = find(honest, "k", SymbolKind::Field, "C");
    const auto cn = find(honest, "n", SymbolKind::Field, "C");
    auto outside = honest;
    check(edit(body_of(outside, find(honest, "touch", SymbolKind::Function, "C")), [&](IrNode& node) {
              if (node.op != IrOp::Store || node.operands[0].op != IrOp::Field || node.operands[0].symbol != cn)
                  return false;
              node.operands[0].symbol = ck;
              return true;
          }),
          "touch's store was found");
    refused(outside, "a last field stored outside init", "outside a constructor of its class", true);
    // In the constructor: after `instance` escaped, and twice.
    const auto init = find(honest, "init", SymbolKind::Function, "C");
    const auto stores_k = [&](const IrNode& node) {
        return node.op == IrOp::Store && node.operands[0].op == IrOp::Field && node.operands[0].symbol == ck;
    };
    auto escaped = honest;
    {
        auto& instructions = body_of(escaped, init);
        const auto at = std::ranges::find_if(instructions, stores_k);
        check(at != instructions.end() && std::next(at) != instructions.end(), "init's store of k was found");
        std::iter_swap(at, std::next(at));
    }
    refused(escaped, "a last field stored after instance escaped", "after 'instance' is used as a value");
    auto twice = honest;
    {
        auto& instructions = body_of(twice, init);
        const auto at = std::ranges::find_if(instructions, stores_k);
        check(at != instructions.end(), "init's store of k was found again");
        const auto copy = *at;
        instructions.insert(at, copy);
    }
    refused(twice, "a last field stored twice", "more than once");
    (void)C;

    // The constructor called again on a constructed object.
    auto again = honest;
    check(edit(body_of(again, find(honest, "touch", SymbolKind::Function, "C")), [&](IrNode& node) {
              if (node.op != IrOp::Store || node.operands[0].op != IrOp::Field || node.operands[0].symbol != cn)
                  return false;
              IrNode call{};
              call.op = IrOp::VirtualCall;
              call.symbol = init;
              call.type = IrType{TypeKind::Void, "void", no_symbol, {}};
              call.span = node.span;
              call.operands = {node.operands[0].operands[0], node.operands[1]};
              node.op = IrOp::Discard;
              node.operands = {call};
              return true;
          }),
          "touch's store was found again");
    refused(again, "init called on a constructed object", "a constructor runs only on a new object");
    // The borrowed record named through an expression, not a binding, so
    // the saved copy and the store could name two records.
    auto unbound = honest;
    check(edit(body_of(unbound, find(honest, "set", SymbolKind::Function)), [&](IrNode& node) {
              const bool saved = node.op == IrOp::Initialize && !node.operands.empty() &&
                                 node.operands[0].op == IrOp::Field && node.operands[0].type.symbol == P;
              const bool stored = node.op == IrOp::Store && node.operands[1].op == IrOp::Allocate;
              if (!saved && !stored) return false;
              auto& holder = node.operands[0].operands[0];
              IrNode scoped{};
              scoped.op = IrOp::ScopedValue;
              scoped.type = holder.type;
              scoped.span = holder.span;
              scoped.body.push_back(holder);
              holder = scoped;
              return true;
          }),
          "set's place was found");
    refused(unbound, "a borrowed record named by an expression", "is not the rebuild of its place");

    // A borrow through a component made `last`.
    auto last_component = honest;
    auto& qp = last_component.symbols[find(honest, "p", SymbolKind::Field, "Q")];
    qp.constant = true;
    set_attribute(qp, AttributeId::BindingLast, attribute_bool(true));
    refused(last_component, "a borrow of a last component", "through the 'last' component");
    // A `mut` call through a component made `last`, and on a constant field.
    refused(last_component, "a mut call through a last component", "is not a writable place: it is reached through");
    auto constant_field = honest;
    auto& dr = constant_field.symbols[find(honest, "r", SymbolKind::Field, "D")];
    dr.constant = true;
    set_attribute(dr, AttributeId::BindingLast, attribute_bool(true));
    refused(constant_field, "a mut call on a constant field", "cannot be assigned");

    // A `mut` call on a construction, which is no place.
    auto temporary = honest;
    const auto bump = find(honest, "bump", SymbolKind::Function, "P");
    check(edit(body_of(temporary, find(honest, "run", SymbolKind::Function)), [&](IrNode& node) {
              if (node.op != IrOp::VirtualCall || node.symbol != bump || node.operands[0].op != IrOp::Load) return false;
              IrNode one{};
              one.op = IrOp::Integer;
              one.text = "1";
              one.type = honest.symbols[find(honest, "k", SymbolKind::Field, "P")].type;
              one.span = node.span;
              IrNode made{};
              made.op = IrOp::Allocate;
              made.symbol = find(honest, "init", SymbolKind::Function, "P");
              made.type = node.operands[0].type;
              made.span = node.span;
              made.operands = {call_none(node), one};
              node.operands[0] = made;
              return true;
          }),
          "p.bump() was found");
    refused(temporary, "a mut call on a construction", "is not a writable place", true);
}

// `&instance` in a `mut` method passes on the box the method received. In
// .nir it is a borrow of the receiver, which the verifier accepts only in a
// `mut` method of the record with that box.
NEURA_TEST(nir, instance_borrow_forgeries_are_refused) {
    const auto directory = fs::temp_directory_path() / "neura-nir-instance-borrow";
    fs::create_directories(directory);
    const auto source = directory / "instance.nra";
    std::ofstream(source) << R"(const P = record (let x: int) (
    export mut const reset = func() { one(&instance); };
);
const Q = record (let n: int) (
    export mut const touch = func() { n++; };
);
const one = func(p: &P) { p.x = 0; };
)";
    const auto honest = lower_files({source});
    check(verify_ir(read_nir(write_nir(honest), "instance.nir")).empty(), "the honest program verifies after .nir");
    const auto function = [](const IrProgram& program, std::string_view name) {
        for (SymbolId id = 0; id < program.symbols.size(); ++id)
            if (program.symbols[id].name == name && program.symbols[id].kind == SymbolKind::Function) return id;
        return no_symbol;
    };
    const auto refused = [&](IrProgram forged, std::string_view label) {
        const auto issues = verify_ir(read_nir(write_nir(forged), "forged.nir"));
        const bool found = std::ranges::any_of(issues, [](const VerificationIssue& issue) {
            return issue.message.find("a borrow of 'instance' is the box of a 'mut' method's own receiver") !=
                   std::string::npos;
        });
        check(found, std::string(label) + ": the verifier refuses the borrow" +
                         (issues.empty() ? std::string(", but it reports nothing") : ", but reports: " + issues.front().message));
    };
    const auto reset = function(honest, "reset");
    const auto touch = function(honest, "touch");
    check(reset != no_symbol && touch != no_symbol, "the methods were found");
    // The method is not `mut`: its receiver is a copy, which no box holds.
    auto plain = honest;
    std::erase_if(plain.symbols[reset].attributes,
                  [](const IrAttribute& item) { return item.id == AttributeId::FunctionMut; });
    refused(plain, "a borrow of a copied receiver");
    // The method borrows another record's box.
    auto other = honest;
    set_attribute(other.symbols[reset], AttributeId::FunctionMut,
                  find_attribute(other.symbols[touch], AttributeId::FunctionMut)->value);
    refused(other, "a borrow through another record's box");
    fs::remove_all(directory);
}

// A record is borrowed only by a parameter, for one call: a field of a class,
// a record's component or a closure's capture whose type is the borrow box
// would keep the borrow past that call. Source refuses each (E0428); in .nir
// the verifier refuses the field.
NEURA_TEST(nir, record_borrow_field_forgeries_are_refused) {
    const auto directory = fs::temp_directory_path() / "neura-nir-borrow-fields";
    fs::create_directories(directory);
    const auto source = directory / "fields.nra";
    std::ofstream(source) << R"(const P = record (let x: int);
const Q = record (let n: int);
const H = class (export let held: P);
export const f = func(p: &P, n: int) -> int {
    const g = func() -> int => n;
    return g() + p.x;
};
)";
    const auto honest = lower_files({source});
    check(verify_ir(read_nir(write_nir(honest), "fields.nir")).empty(), "the honest program verifies after .nir");
    const auto named = [](const IrProgram& program, std::string_view name, SymbolKind kind) {
        for (SymbolId id = 0; id < program.symbols.size(); ++id)
            if (program.symbols[id].name == name && program.symbols[id].kind == kind) return id;
        return no_symbol;
    };
    const auto parameter = named(honest, "p", SymbolKind::Parameter);
    check(parameter != no_symbol, "the parameter p was found");
    const auto borrow = honest.symbols[parameter].type;
    const auto refused = [&](std::string_view field, std::string_view label) {
        auto forged = honest;
        const auto id = named(forged, field, SymbolKind::Field);
        check(id != no_symbol, std::string(label) + ": the field was found");
        if (id == no_symbol) return;
        forged.symbols[id].type = borrow;
        const auto issues = verify_ir(read_nir(write_nir(forged), "forged.nir"));
        const bool found = std::ranges::any_of(issues, [](const VerificationIssue& issue) {
            return issue.message.find("a record borrow, which only a parameter may have") != std::string::npos;
        });
        check(found, std::string(label) + ": the verifier refuses the field" +
                         (issues.empty() ? std::string(", but it reports nothing") : ", but reports: " + issues.front().message));
    };
    refused("held", "a class's field");
    refused("n", "a record's component");
    refused("$capture0", "a closure's capture");
    fs::remove_all(directory);
}

// The other ways a .nir could change a `last` field or record component of a
// constructed object: a primitive borrow of one, and a constructor run again
// by a route other than a call of it. A class's dispatch is by name
// (dispatch.hpp), so a constructor is reached by a call only if it overrides
// something, something overrides it, an attribute names it, an interface
// requires a function named `init`, or an operation other than an
// allocation, a base initialization or a closure construction names it.
NEURA_TEST(nir, last_reach_forgeries_are_refused) {
    const auto directory = fs::temp_directory_path() / "neura-nir-last-reach";
    fs::create_directories(directory);
    const auto source = directory / "reach.nra";
    std::ofstream(source) << R"(const P = record (j: int, let k: int);
let I = interface (
    export let poke = func(v: int);
);
let Base = class (
    export const init = func() { };
    export let m = func(v: int) { };
);
const C = class : Base implements I (
    export last k: int;
    export last o: int?;
    export let n: int = 0;
    export const init = func(v: int) {
        super.init();
        k = v;
        o = v;
    };
    export const poke = func(v: int) { n = v; };
    export override const m = func(v: int) { n = v; };
);
const setint = func(v: &int) { v = 9; };
export const run = func(i: I, b: Base, c: C, p: P) -> int {
    setint(&c.n);
    i.poke(1);
    b.m(2);
    const f = func() -> int => 1;
    return c.k + p.k + p.j + f();
};
)";
    const auto honest = lower_files({source});
    check(verify_ir(read_nir(write_nir(honest), "reach.nir")).empty(), "the honest program verifies after .nir");
    const auto find = [](const IrProgram& program, std::string_view name, SymbolKind kind, std::string_view owner = {}) {
        for (SymbolId id = 0; id < program.symbols.size(); ++id) {
            const auto& item = program.symbols[id];
            if (item.name != name || item.kind != kind) continue;
            if (!owner.empty() && (item.owner >= program.symbols.size() || program.symbols[item.owner].name != owner))
                continue;
            return id;
        }
        return no_symbol;
    };
    const auto body_of = [](IrProgram& program, SymbolId owner) -> std::vector<IrNode>& {
        for (auto& body : program.bodies)
            if (body.owner == owner) return body.instructions;
        throw std::runtime_error("no body");
    };
    const auto edit = [](std::vector<IrNode>& nodes, const std::function<bool(IrNode&)>& change) {
        bool changed = false;
        std::function<void(std::vector<IrNode>&)> walk = [&](std::vector<IrNode>& items) {
            for (auto& node : items) {
                if (change(node)) changed = true;
                walk(node.operands);
                walk(node.body);
                walk(node.alternative);
            }
        };
        walk(nodes);
        return changed;
    };
    // Every issue is listed when the expected one is missing, and whether
    // the .nir build route takes the module, so that a forge the verifier
    // accepts is told from one it refuses for another reason. Every forge is
    // tried, and the ones not refused are listed together.
    std::vector<std::string> problems;
    const auto refused = [&](const IrProgram& forged, std::string_view label, std::string_view expected) {
        const auto bytes = write_nir(forged);
        const auto issues = verify_ir(read_nir(bytes, "forged.nir"));
        const bool found = std::ranges::any_of(issues, [&](const VerificationIssue& issue) {
            return issue.message.find(expected) != std::string::npos;
        });
        if (found) return;
        std::string reported;
        for (const auto& issue : issues) reported += "\n    " + issue.message;
        std::string route = "the .nir build route takes it";
        try {
            check_artifact_library(directory / "forged.nir", bytes, environment.source_dir / "stdlib");
        } catch (const Diagnostic& error) {
            route = "the .nir build route refuses it: " + std::string(error.code());
        }
        problems.push_back(std::string(label) + ": the verifier reports '" + std::string(expected) + "', but " +
                           (issues.empty() ? std::string("it reports nothing") : "it reports:" + reported) + "; " + route);
    };
    const auto C = find(honest, "C", SymbolKind::Class);
    const auto P = find(honest, "P", SymbolKind::Class);
    const auto ck = find(honest, "k", SymbolKind::Field, "C");
    const auto co = find(honest, "o", SymbolKind::Field, "C");
    const auto cn = find(honest, "n", SymbolKind::Field, "C");
    const auto pj = find(honest, "j", SymbolKind::Field, "P");
    const auto init = find(honest, "init", SymbolKind::Function, "C");
    const auto base_init = find(honest, "init", SymbolKind::Function, "Base");
    const auto base_m = find(honest, "m", SymbolKind::Function, "Base");
    const auto cm = find(honest, "m", SymbolKind::Function, "C");
    const auto poke = find(honest, "poke", SymbolKind::Function, "I");
    const auto run = find(honest, "run", SymbolKind::Function);
    const auto p = find(honest, "p", SymbolKind::Parameter, "run");
    check(C != no_symbol && P != no_symbol && ck != no_symbol && co != no_symbol && cn != no_symbol &&
              pj != no_symbol && init != no_symbol && base_init != no_symbol && base_m != no_symbol &&
              cm != no_symbol && poke != no_symbol && run != no_symbol && p != no_symbol,
          "the declarations were found");
    const auto is_borrow = [&](const IrNode& node) {
        return node.op == IrOp::ReferencePlace && node.symbol == cn;
    };
    const auto is_base_call = [&](const IrNode& node) {
        return node.op == IrOp::VirtualCall && node.symbol == base_m;
    };

    // A1. `&c.n` made a borrow of the `last` k, and of the `last` o: the
    // callee would store through it.
    for (const auto field : {ck, co}) {
        auto forged = honest;
        check(edit(body_of(forged, run), [&](IrNode& node) {
                  if (!is_borrow(node)) return false;
                  node.symbol = field;
                  edit(node.operands, [&](IrNode& place) {
                      if (place.op != IrOp::Field || place.symbol != cn) return false;
                      place.symbol = field;
                      place.type = honest.symbols[field].type;
                      return true;
                  });
                  return true;
              }),
              "the borrow of c.n was found");
        refused(forged, field == ck ? "&int of a last field" : "&int of a last optional field",
                "a primitive reference must bind to matching mutable storage");
    }
    // A1. The same borrow made one of the record's `last` component j.
    {
        auto forged = honest;
        check(edit(body_of(forged, run), [&](IrNode& node) {
                  if (!is_borrow(node)) return false;
                  IrNode holder{};
                  holder.op = IrOp::Load;
                  holder.symbol = p;
                  holder.type = honest.symbols[p].type;
                  holder.span = node.span;
                  IrNode place{};
                  place.op = IrOp::Field;
                  place.symbol = pj;
                  place.type = honest.symbols[pj].type;
                  place.span = node.span;
                  place.operands = {holder};
                  node.symbol = pj;
                  node.operands = {place};
                  return true;
              }),
              "the borrow of c.n was found again");
        // A component borrow names no binding; one of a `last` component
        // without it is refused in component_borrow_forgeries_are_refused.
        refused(forged, "&int of a last component", "an element or component borrow names no binding");
    }

    // A2a. Override links from and to a constructor.
    {
        auto forged = honest;
        forged.symbols[init].overrides = base_m;
        refused(forged, "init overrides a base method", "a constructor runs only on a new object");
    }
    {
        auto forged = honest;
        forged.symbols[cm].overrides = base_init;
        refused(forged, "a method overrides a base constructor", "a constructor runs only on a new object");
    }
    // A2b. The constructor as a field's getter and setter.
    for (const std::uint64_t kind : {0U, 1U}) {
        auto forged = honest;
        set_attribute(forged.symbols[init], AttributeId::AccessorOf,
                      attribute_list({attribute_symbol(cn), attribute_unsigned(kind)}));
        set_attribute(forged.symbols[cn], kind == 0 ? AttributeId::AccessorGet : AttributeId::AccessorSet,
                      attribute_symbol(init));
        refused(forged, kind == 0 ? "init as a getter" : "init as a setter", "a constructor runs only on a new object");
    }
    // A2c. An interface requirement the constructor implements: by the
    // link, and by the name the runtime dispatches on.
    {
        auto forged = honest;
        forged.symbols[init].overrides = poke;
        refused(forged, "init linked to an interface requirement", "a constructor runs only on a new object");
    }
    {
        auto forged = honest;
        forged.symbols[poke].name = "init";
        refused(forged, "an interface requirement named init", "a constructor runs only on a new object");
    }
    // A2d. A closure construction naming the constructor.
    {
        auto forged = honest;
        check(edit(body_of(forged, run), [&](IrNode& node) {
                  if (node.op != IrOp::MakeClosure) return false;
                  node.symbol = init;
                  return true;
              }),
              "the closure construction was found");
        refused(forged, "a closure construction of init", "closure constructor must initialize a closure environment");
    }
    // A2e. Other operations naming the constructor, and attributes on it.
    const auto replace_base_call = [&](IrProgram& forged, IrOp op) {
        return edit(body_of(forged, run), [&](IrNode& node) {
            if (!is_base_call(node)) return false;
            node.op = op;
            node.symbol = init;
            node.operands.erase(node.operands.begin());
            if (op == IrOp::ConformanceCall) node.type_arguments = {honest.symbols[C].type};
            return true;
        });
    };
    {
        auto forged = honest;
        check(replace_base_call(forged, IrOp::Call), "b.m(2) was found");
        refused(forged, "a direct call of init", "a constructor runs only on a new object");
    }
    {
        auto forged = honest;
        check(replace_base_call(forged, IrOp::ExternalCall), "b.m(2) was found again");
        refused(forged, "an external call of init", "external call targets non-external function");
    }
    {
        auto forged = honest;
        check(replace_base_call(forged, IrOp::ConformanceCall), "b.m(2) was found a third time");
        refused(forged, "a conformance call of init", "which is not a static requirement of an interface");
    }
    {
        auto forged = honest;
        add_attribute(forged.symbols[init], AttributeId::StaticImplements,
                      attribute_list({attribute_symbol(poke), attribute_type(honest.symbols[C].type)}));
        refused(forged, "init as a static implementation", "static.implements of");
    }
    // A3. A store whose destination is the pending result holds no field:
    // a field of it is stored outside a constructor.
    {
        auto forged = honest;
        check(edit(body_of(forged, find(honest, "poke", SymbolKind::Function, "C")), [&](IrNode& node) {
                  if (node.op != IrOp::Store || node.operands[0].op != IrOp::Field || node.operands[0].symbol != cn)
                      return false;
                  IrNode pending{};
                  pending.op = IrOp::Pending;
                  pending.type = honest.symbols[C].type;
                  pending.span = node.span;
                  node.operands[0].symbol = ck;
                  node.operands[0].operands = {pending};
                  return true;
              }),
              "poke's store was found");
        refused(forged, "a last field of the pending result", "outside a constructor of its class");
    }
    (void)P;
    std::string listed;
    for (const auto& problem : problems) listed += "\n  " + problem;
    check(problems.empty(), "forges not refused as expected:" + listed);
    fs::remove_all(directory);
}

// A deferred `last` local is stored by its function alone, and only lowering
// counts its stores (definite assignment). Nothing later relies on one
// keeping its value: a closure captures a copy, a borrow of one is refused,
// and the any-tag guard, the record rebuild and the analyses do not trust
// it. So a second store, after a capture and around a call, is valid
// NeuraIR, and every build of it reads the value each store leaves.
NEURA_TEST(nir, deferred_last_locals_stored_again_run_as_stored) {
    const auto directory = fs::temp_directory_path() / "neura-nir-deferred-again";
    fs::create_directories(directory);
    const auto source = directory / "again.nra";
    std::ofstream(source) << R"(import Std.Io.Console as console;
import Std.Program as program;

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        last x: int;
        x = 1;
        const g = func() -> int => x;
        console.print_line(g().to_string() + " " + x.to_string());
        return program.ExitCode.Ok;
    };
);
)";
    auto program = lower_files({source});
    SymbolId x = no_symbol;
    for (SymbolId id = 0; id < program.symbols.size(); ++id)
        if (program.symbols[id].name == "x" && program.symbols[id].kind == SymbolKind::Local &&
            deferred_binding(program.symbols[id]))
            x = id;
    check(x != no_symbol && deferred_binding(program.symbols[x]), "x is a deferred last local");
    bool stored = false;
    for (auto& body : program.bodies) {
        auto& code = body.instructions;
        for (auto at = code.begin(); at != code.end(); ++at) {
            if (at->op != IrOp::Initialize || at->operands.empty() || at->operands.front().op != IrOp::MakeClosure)
                continue;
            // After the closure captured x = 1, before the call of it.
            const auto first = std::ranges::find_if(code, [&](const IrNode& node) {
                return node.op == IrOp::Store && node.operands[0].op == IrOp::Load && node.operands[0].symbol == x;
            });
            if (first == code.end()) break;
            auto again = *first;
            again.operands[1].text = "2";
            code.insert(std::next(at), std::move(again));
            stored = true;
            break;
        }
        if (stored) break;
    }
    check(stored, "a second store of x was placed after the capture");
    check(verify_ir(read_nir(write_nir(program), "again.nir")).empty(), "a second store of a deferred local verifies");
    for (const bool optimize : {true, false}) {
        const auto ran = run_program(program, optimize);
        check(ran.result.completed, "the program completes");
        check_equal(ran.output, std::string("1 2\n"), optimize ? "optimized output" : "unoptimized output");
    }
    fs::remove_all(directory);
}

// A record is borrowed only by a parameter (Types.md, Records), for one
// call: the borrow box `&R` is the type of a parameter, a function value's
// parameter, or a compiler temporary, and no other declaration's type holds
// one, at the top or nested, and no operation's type holds one nested.
NEURA_TEST(nir, record_borrow_types_are_refused_outside_parameters) {
    const auto directory = fs::temp_directory_path() / "neura-nir-borrow-types";
    fs::create_directories(directory);
    const auto source = directory / "types.nra";
    std::ofstream(source) << R"(const P = record (let x: int);
const Q = record (let n: int, o: int?, t: (int, int), l: List<int>);
const H = class (export let held: int, export let ho: int?, export let ht: (int, int), export let hl: List<int>);
const E = enum (V(int));
let g: int = 0;
export const pass = func(p: &P, n: int, spare: int[]) -> int {
    const c = n;
    const k = func() -> int {
        const kept = n;
        return 1;
    };
    return n + k() + p.x;
};
export const give = func(p: &P) -> int => p.x;
)";
    const auto honest = lower_files({source});
    check(verify_ir(read_nir(write_nir(honest), "types.nir")).empty(), "the honest program verifies after .nir");
    const auto named = [](const IrProgram& program, std::string_view name, SymbolKind kind, std::string_view owner = {}) {
        for (SymbolId id = 0; id < program.symbols.size(); ++id) {
            const auto& item = program.symbols[id];
            if (item.name != name || item.kind != kind) continue;
            if (!owner.empty() && (item.owner >= program.symbols.size() || program.symbols[item.owner].name != owner))
                continue;
            return id;
        }
        return no_symbol;
    };
    const auto walk = [](IrProgram& program, const std::function<void(IrNode&)>& visit) {
        std::function<void(std::vector<IrNode>&)> each = [&](std::vector<IrNode>& nodes) {
            for (auto& node : nodes) {
                visit(node);
                each(node.operands);
                each(node.body);
                each(node.alternative);
            }
        };
        for (auto& body : program.bodies) each(body.instructions);
    };
    const auto p = named(honest, "p", SymbolKind::Parameter, "pass");
    check(p != no_symbol, "the parameter p was found");
    if (p == no_symbol) return;
    const auto borrow = honest.symbols[p].type;
    const auto load = [&](SymbolId id, const IrType& type, const Span& span) {
        IrNode node{};
        node.op = IrOp::Load;
        node.symbol = id;
        node.type = type;
        node.span = span;
        return node;
    };
    std::vector<std::string> problems;
    const auto refused = [&](const IrProgram& forged, const std::string& label) {
        const auto issues = verify_ir(read_nir(write_nir(forged), "forged.nir"));
        const bool found = std::ranges::any_of(issues, [](const VerificationIssue& issue) {
            return issue.message.find("which only a parameter may have") != std::string::npos;
        });
        if (found) return;
        std::string reported;
        for (const auto& issue : issues) reported += "\n    " + issue.message;
        problems.push_back(label + ": the borrow's type is not refused; " +
                           (issues.empty() ? std::string("the verifier reports nothing") : "it reports:" + reported));
    };
    // The type `like` with its first type argument made the borrow.
    const auto holding = [&](IrType like) {
        like.arguments.front() = borrow;
        return like;
    };
    const auto type_of = [&](std::string_view name, SymbolKind kind, std::string_view owner) {
        return honest.symbols[named(honest, name, kind, owner)].type;
    };
    const std::vector<std::pair<std::string, IrType>> shapes{
        {"&P", borrow},
        {"&P?", holding(type_of("ho", SymbolKind::Field, "H"))},
        {"(&P, int)", holding(type_of("ht", SymbolKind::Field, "H"))},
        {"List<&P>", holding(type_of("hl", SymbolKind::Field, "H"))},
        {"&P[]", holding(type_of("spare", SymbolKind::Parameter, "pass"))},
    };
    // A value of each shape, made from p.
    const auto value_of = [&](const IrType& type, const Span& span) {
        auto from_p = load(p, borrow, span);
        if (type == borrow) return from_p;
        IrNode node{};
        node.type = type;
        node.span = span;
        if (type.kind == TypeKind::Tuple) {
            node.op = IrOp::Tuple;
            IrNode zero{};
            zero.op = IrOp::Integer;
            zero.text = "0";
            zero.type = type.arguments[1];
            zero.span = span;
            node.operands = {from_p, zero};
        } else if (type.kind == TypeKind::List || type.kind == TypeKind::Array) {
            node.op = IrOp::Collection;
            node.operands = {from_p};
        } else {
            // The optional's variant with a payload.
            node.op = IrOp::EnumConstruct;
            for (SymbolId id = 0; id < honest.symbols.size(); ++id)
                if (honest.symbols[id].kind == SymbolKind::Variant && honest.symbols[id].owner == type.symbol &&
                    !honest.symbols[id].payload_types.empty())
                    node.symbol = id;
            node.operands = {from_p};
        }
        return node;
    };
    // `field` given `type` with what stores and reads it: the constructor
    // parameter it is stored from, the closure construction that captures
    // into it, and a local it is read into.
    const auto retype_field = [&](IrProgram& forged, SymbolId field, const IrType& type) {
        forged.symbols[field].type = type;
        std::set<SymbolId> renamed;
        walk(forged, [&](IrNode& node) {
            if (node.op == IrOp::Field && node.symbol == field) node.type = type;
            if (node.op == IrOp::Store && node.operands[0].op == IrOp::Field && node.operands[0].symbol == field &&
                node.operands[1].op == IrOp::Load)
                renamed.insert(node.operands[1].symbol);
            if (node.op == IrOp::Initialize && node.operands.size() == 1 && node.operands[0].op == IrOp::Field &&
                node.operands[0].symbol == field)
                renamed.insert(node.symbol);
        });
        for (const auto id : renamed) forged.symbols[id].type = type;
        walk(forged, [&](IrNode& node) {
            if (node.op == IrOp::Load && renamed.contains(node.symbol)) node.type = type;
            if (node.op != IrOp::MakeClosure || node.symbol >= forged.symbols.size()) return;
            const auto& parameters = forged.symbols[node.symbol].parameters;
            for (std::size_t i = 0; i < parameters.size() && i < node.operands.size(); ++i)
                if (renamed.contains(parameters[i])) node.operands[i] = value_of(type, node.operands[i].span);
        });
    };
    // Fields of a class and of a record, and a closure's capture.
    for (const auto& [field, owner] :
         std::vector<std::pair<std::string, std::string>>{{"held", "H"}, {"n", "Q"}, {"$capture0", ""}}) {
        for (const auto& [shape, type] : shapes) {
            if (shape == "&P" && owner != "") continue;  // record_borrow_field_forgeries_are_refused
            auto forged = honest;
            const auto id = named(forged, field, SymbolKind::Field, owner);
            check(id != no_symbol, field + " was found");
            if (id == no_symbol) continue;
            retype_field(forged, id, type);
            refused(forged, (owner.empty() ? "a capture" : owner + "." + field) + " typed " + shape);
        }
    }
    // An enum's payload of the borrow.
    {
        auto forged = honest;
        const auto variant = named(forged, "V", SymbolKind::Variant);
        check(variant != no_symbol, "the variant V was found");
        if (variant != no_symbol) {
            forged.symbols[variant].payload_types = {borrow};
            refused(forged, "a payload typed &P");
        }
    }
    // A global of the borrow, which `pass` stores p into.
    {
        auto forged = honest;
        const auto g = named(forged, "g", SymbolKind::Global);
        const auto pass = named(forged, "pass", SymbolKind::Function);
        forged.symbols[g].type = borrow;
        for (auto& body : forged.bodies) {
            std::erase_if(body.instructions,
                          [&](const IrNode& node) { return node.op == IrOp::Initialize && node.symbol == g; });
            if (body.owner != pass) continue;
            IrNode store{};
            store.op = IrOp::Store;
            store.type = IrType{TypeKind::Void, "void", no_symbol, {}};
            store.span = forged.symbols[pass].span;
            store.operands = {load(g, borrow, store.span), load(p, borrow, store.span)};
            body.instructions.insert(body.instructions.begin(), store);
        }
        refused(forged, "a global typed &P");
    }
    // The borrow given to a global of the root class, which its box
    // derives from.
    {
        auto forged = honest;
        const auto g = named(forged, "g", SymbolKind::Global);
        const auto root = named(forged, "$class", SymbolKind::Class);
        const auto pass = named(forged, "pass", SymbolKind::Function);
        check(root != no_symbol, "the root class was found");
        forged.symbols[g].type = forged.symbols[root].type;
        for (auto& body : forged.bodies) {
            std::erase_if(body.instructions,
                          [&](const IrNode& node) { return node.op == IrOp::Initialize && node.symbol == g; });
            if (body.owner != pass) continue;
            IrNode store{};
            store.op = IrOp::Store;
            store.type = IrType{TypeKind::Void, "void", no_symbol, {}};
            store.span = forged.symbols[pass].span;
            store.operands = {load(g, forged.symbols[root].type, store.span), load(p, borrow, store.span)};
            body.instructions.insert(body.instructions.begin(), store);
        }
        refused(forged, "the borrow stored in a global of the root class");
    }
    // A function whose result is the borrow: `give` returns its parameter.
    {
        auto forged = honest;
        const auto give = named(forged, "give", SymbolKind::Function);
        const auto given = named(forged, "p", SymbolKind::Parameter, "give");
        forged.symbols[give].type = borrow;
        bool changed = false;
        for (auto& body : forged.bodies)
            if (body.owner == give)
                for (auto& node : body.instructions)
                    if (node.op == IrOp::Return && node.operands.size() == 1) {
                        node.operands.front() = load(given, borrow, node.operands.front().span);
                        changed = true;
                    }
        check(changed, "give's return was found");
        refused(forged, "a function returning &P");
    }
    // A local of each shape: `const c = n` made one of p.
    for (const auto& [shape, type] : shapes) {
        auto forged = honest;
        const auto c = named(forged, "c", SymbolKind::Local, "pass");
        check(c != no_symbol, "the local c was found");
        forged.symbols[c].type = type;
        walk(forged, [&](IrNode& node) {
            if (node.op == IrOp::Initialize && node.symbol == c && node.operands.size() == 1)
                node.operands.front() = value_of(type, node.operands.front().span);
        });
        refused(forged, "a local typed " + shape);
    }
    // Lowering's own temporary, `$update_place`, holds the function's `&P`
    // parameter; one that holds another local's borrow is refused.
    {
        auto forged = honest;
        const auto c = named(forged, "c", SymbolKind::Local, "pass");
        forged.symbols[c].name = "$update_place";
        forged.symbols[c].type = borrow;
        IrSymbol copy = forged.symbols[c];
        forged.symbols.push_back(copy);
        const auto again = static_cast<SymbolId>(forged.symbols.size() - 1);
        for (auto& body : forged.bodies) {
            auto& code = body.instructions;
            for (auto at = code.begin(); at != code.end(); ++at) {
                if (at->op != IrOp::Initialize || at->symbol != c) continue;
                at->operands.front() = load(p, borrow, at->span);
                auto second = *at;
                second.symbol = again;
                second.operands.front() = load(c, borrow, at->span);
                code.insert(std::next(at), std::move(second));
                break;
            }
        }
        refused(forged, "a temporary holding another local's &P");
        forged.symbols.pop_back();
        for (auto& body : forged.bodies)
            std::erase_if(body.instructions,
                          [&](const IrNode& node) { return node.op == IrOp::Initialize && node.symbol == again; });
        const auto issues = verify_ir(read_nir(write_nir(forged), "temporary.nir"));
        if (!issues.empty()) problems.push_back("the temporary as lowering makes it is refused: " + issues.front().message);
    }
    // A parameter whose type holds the borrow nested.
    for (const auto& [shape, type] : shapes) {
        if (shape == "&P") continue;
        auto forged = honest;
        forged.symbols[named(forged, "spare", SymbolKind::Parameter, "pass")].type = type;
        refused(forged, "a parameter typed " + shape);
    }
    std::string listed;
    for (const auto& problem : problems) listed += "\n  " + problem;
    check(problems.empty(), "forges not refused:" + listed);
    fs::remove_all(directory);
}

// A borrow of an element or of a record's component names its place, not a
// binding. In .nir it is that place under a reference; the version a list's
// borrow compares is taken when the borrow is made, at build, so a forged
// module can change only the place and the borrow's type. The verifier
// refuses each inconsistent one with its reason.
NEURA_TEST(nir, element_borrow_forgeries_are_refused) {
    const auto directory = fs::temp_directory_path() / "neura-nir-view-forgeries";
    fs::create_directories(directory);
    const auto source = directory / "views.nra";
    std::ofstream(source) << R"(const Q = record (let n: int);
const P = record (let x: int, let inner: Q);
const g = func(p: &P) { };
const h = func(q: &Q) { };
const k = func(v: &int) { };
export const f = func(xs: List<P>, flag: bool) {
    let p = P(1, Q(2));
    const fixed = P(3, Q(4));
    let n = 0;
    g(&xs[0]);
    h(&p.inner);
    h(&p.inner);
    k(&n);
    h(&xs[0].inner);
};
)";
    const auto honest = lower_files({source});
    const auto reread = read_nir(write_nir(honest), "views.nir");
    check(verify_ir(reread).empty(), "the honest program verifies after .nir");
    const auto views = [](IrProgram& program) {
        std::vector<IrNode*> found;
        const auto walk = [&](const auto& self, IrNode& node) -> void {
            if (node.op == IrOp::ReferencePlace && node.symbol == no_symbol) found.push_back(&node);
            for (auto* region : {&node.operands, &node.body, &node.alternative})
                for (auto& child : *region) self(self, child);
        };
        for (auto& body : program.bodies)
            for (auto& node : body.instructions) walk(walk, node);
        return found;
    };
    const auto named = [](const IrProgram& program, std::string_view name, SymbolKind kind) {
        for (SymbolId id = 0; id < program.symbols.size(); ++id)
            if (program.symbols[id].name == name && program.symbols[id].kind == kind) return id;
        return no_symbol;
    };
    const auto refused = [&](IrProgram forged, std::string_view label, std::string_view expected) {
        const auto issues = verify_ir(read_nir(write_nir(forged), "forged.nir"));
        const bool found = std::ranges::any_of(issues, [&](const VerificationIssue& issue) {
            return issue.message.find(expected) != std::string::npos;
        });
        check(found, std::string(label) + ": the verifier reports '" + std::string(expected) + "'" +
                         (issues.empty() ? std::string(", but it reports nothing") : ", but reports: " + issues.front().message));
    };
    auto counted = honest;
    check(views(counted).size() == 4, "the program has four element or component borrows");
    const auto unscoped = [](IrNode& node) -> IrNode& {
        auto* place = &node;
        while (place->op == IrOp::ScopedValue && !place->body.empty()) place = &place->body.back();
        return *place;
    };
    {   // The element's index is not an integer.
        auto forged = honest;
        auto& index = unscoped(views(forged)[0]->operands.front()).operands[1];
        index = IrNode{IrOp::Boolean, {TypeKind::Bool, "bool", no_symbol, {}}, index.span, no_symbol, "true", {}, {}, {}, {}};
        refused(forged, "a bool index", "takes an element at an index that is not an integer");
    }
    {   // The container's elements are not the borrowed record.
        auto forged = honest;
        auto other = *views(forged)[1];
        views(forged)[0]->type = other.type;
        unscoped(views(forged)[0]->operands.front()).type = unscoped(other.operands.front()).type;
        refused(forged, "an element of another type", "takes an element whose type is not its container's element type");
    }
    {   // The borrow's type holds another record than its place.
        auto forged = honest;
        views(forged)[0]->type = views(forged)[1]->type;
        refused(forged, "a borrow type of another record", "must hold the type its borrow type names");
    }
    {   // The borrow names a binding as well as its place.
        auto forged = honest;
        views(forged)[1]->symbol = named(forged, "p", SymbolKind::Local);
        refused(forged, "a view that names a binding", "names no binding");
    }
    {   // A component of a constant binding.
        auto forged = honest;
        auto& component = unscoped(views(forged)[2]->operands.front());
        component.operands.front().symbol = named(forged, "fixed", SymbolKind::Local);
        refused(forged, "a component of a constant", "takes a component of a binding that cannot be assigned");
    }
    {   // A scalar borrow of a record element.
        auto forged = honest;
        IrType scalar;
        const auto walk = [&](const auto& self, const IrNode& node) -> void {
            if (node.op == IrOp::ReferencePlace && node.symbol != no_symbol) scalar = node.type;
            for (const auto* region : {&node.operands, &node.body, &node.alternative})
                for (const auto& child : *region) self(self, child);
        };
        for (const auto& body : forged.bodies)
            for (const auto& node : body.instructions) walk(walk, node);
        views(forged)[0]->type = scalar;
        refused(forged, "a scalar borrow of a record element", "must have a record's borrow type");
    }
    {   // An element of something that is not a collection.
        auto forged = honest;
        auto& element = unscoped(views(forged)[0]->operands.front());
        auto flag = IrNode{IrOp::Load, {TypeKind::Bool, "bool", no_symbol, {}}, element.span,
                           named(forged, "flag", SymbolKind::Parameter), {}, {}, {}, {}, {}};
        element.operands.front() = flag;
        refused(forged, "an element of a bool", "takes an element of something that is not an array or a list");
    }
    fs::remove_all(directory);
}

// A borrow of a record's scalar component (Types.md, Exclusivity) is the
// form of a record's component view: a reference with no symbol whose
// place is a Field of a `let` component on a chain of `let` components over
// a writable place, and whose borrow type holds the component's type. The
// verifier admits each form lowering emits and refuses each forged variant
// with its reason.
NEURA_TEST(nir, component_borrow_forgeries_are_refused) {
    const auto directory = fs::temp_directory_path() / "neura-nir-component-forgeries";
    fs::create_directories(directory);
    const auto source = directory / "components.nra";
    std::ofstream(source) << R"(const Q = record (let n: int, m: int);
const P = record (let x: int, y: int, let inner: Q, other: Q, let f: float) (
    export mut const bump = func() {
        k(&x);
        k(&instance.inner.n);
    };
    export const look = func() -> int => x;
);
const B = record<T> (let v: T);
const k = func(v: &int) { };
const kf = func(v: &float) { };
const kt = func<T>(v: &T) { };
const g = func(p: &P) {
    k(&p.x);
    k(&p.inner.n);
};
const gen = func<T>(b: B<T>) {
    let c = b;
    kt(&c.v);
};
let gp: P = P(1, 2, Q(3, 4), Q(5, 6), 1.0);
let C = class (
    export let p: P = P(1, 2, Q(3, 4), Q(5, 6), 1.0);
);
export const f = func(xs: P[], c: C, flag: bool) {
    let p = P(1, 2, Q(3, 4), Q(5, 6), 1.0);
    const fixed = P(1, 2, Q(3, 4), Q(5, 6), 1.0);
    let t = (1, 2);
    k(&p.x);
    k(&p.inner.n);
    k(&xs[0].x);
    k(&xs[0].inner.n);
    k(&gp.x);
    k(&c.p.x);
    kf(&p.f);
    gen(B<int>(1));
};
)";
    const auto honest = lower_files({source});
    check(verify_ir(read_nir(write_nir(honest), "components.nir")).empty(),
          "the honest program verifies after .nir");
    const auto named = [](const IrProgram& program, std::string_view name, SymbolKind kind,
                          std::string_view owner = {}) {
        for (SymbolId id = 0; id < program.symbols.size(); ++id) {
            const auto& item = program.symbols[id];
            if (item.name != name || item.kind != kind) continue;
            if (!owner.empty() && (item.owner >= program.symbols.size() || program.symbols[item.owner].name != owner))
                continue;
            return id;
        }
        return no_symbol;
    };
    const auto unscoped = [](IrNode& node) -> IrNode& {
        auto* place = &node;
        while (place->op == IrOp::ScopedValue && !place->body.empty()) place = &place->body.back();
        return *place;
    };
    // The component borrows of `owner`'s body, in order.
    const auto views = [&](IrProgram& program, SymbolId owner) {
        std::vector<IrNode*> found;
        const auto walk = [&](const auto& self, IrNode& node) -> void {
            if (node.op == IrOp::ReferencePlace && node.symbol == no_symbol && node.operands.size() == 1 &&
                unscoped(node.operands.front()).op == IrOp::Field)
                found.push_back(&node);
            for (auto* region : {&node.operands, &node.body, &node.alternative})
                for (auto& child : *region) self(self, child);
        };
        for (auto& body : program.bodies)
            if (body.owner == owner)
                for (auto& node : body.instructions) walk(walk, node);
        return found;
    };
    const auto f = named(honest, "f", SymbolKind::Function);
    const auto bump = named(honest, "bump", SymbolKind::Function, "P");
    const auto g = named(honest, "g", SymbolKind::Function);
    const auto gen = named(honest, "gen", SymbolKind::Function);
    check(f != no_symbol && bump != no_symbol && g != no_symbol && gen != no_symbol, "the functions were found");
    {
        auto counted = honest;
        check(views(counted, f).size() == 7 && views(counted, bump).size() == 2 && views(counted, g).size() == 2 &&
                  views(counted, gen).size() == 1,
              "the program has the component borrows written");
    }
    std::vector<std::string> problems;
    const auto refused = [&](const IrProgram& forged, std::string_view label, std::string_view expected) {
        const auto issues = verify_ir(read_nir(write_nir(forged), "forged.nir"));
        if (std::ranges::any_of(issues, [&](const VerificationIssue& issue) {
                return issue.message.find(expected) != std::string::npos;
            }))
            return;
        std::string reported;
        for (const auto& issue : issues) reported += "\n    " + issue.message;
        problems.push_back(std::string(label) + ": the verifier reports '" + std::string(expected) + "', but " +
                           (issues.empty() ? std::string("it reports nothing") : "it reports:" + reported));
    };
    const auto y = named(honest, "y", SymbolKind::Field, "P");
    const auto other = named(honest, "other", SymbolKind::Field, "P");
    // A reference to a `last` component: `&p.x` made `&p.y`.
    {
        auto forged = honest;
        auto& place = unscoped(views(forged, f)[0]->operands.front());
        place.symbol = y;
        refused(forged, "a reference to a last component", "it is reached through the 'last' component %");
    }
    // A reference through a `last` component: `&p.inner.n` made
    // `&p.other.n`, and the same in a `mut` method and through an `&P`.
    for (const auto owner : {f, bump, g}) {
        auto forged = honest;
        auto& place = unscoped(views(forged, owner)[1]->operands.front());
        unscoped(place.operands.front()).symbol = other;
        refused(forged, "a reference through a last component", "it is reached through the 'last' component");
    }
    // A reference whose holder is a constructed value: `&p.x` made
    // `&P(...).x`, the record p's initializer constructs.
    {
        auto forged = honest;
        const auto p = named(forged, "p", SymbolKind::Local, "f");
        IrNode constructed{};
        const auto find = [&](const auto& self, const IrNode& node) -> void {
            if (node.op == IrOp::Initialize && node.symbol == p) constructed = node.operands.front();
            for (const auto* region : {&node.operands, &node.body, &node.alternative})
                for (const auto& child : *region) self(self, child);
        };
        for (const auto& body : forged.bodies)
            for (const auto& node : body.instructions) find(find, node);
        check(constructed.op != IrOp::Load, "p's construction was found");
        auto& place = unscoped(views(forged, f)[0]->operands.front());
        place.operands.front() = constructed;
        refused(forged, "a component of a constructed record", "takes a component of a value that is not a place");
    }
    // A component of a constant binding.
    {
        auto forged = honest;
        auto& place = unscoped(views(forged, f)[0]->operands.front());
        unscoped(place.operands.front()).symbol = named(forged, "fixed", SymbolKind::Local, "f");
        refused(forged, "a component of a constant", "takes a component of a binding that cannot be assigned");
    }
    // A component of the receiver of a method that is not `mut`.
    {
        auto forged = honest;
        auto moved = *views(forged, bump)[0];
        const auto look = named(forged, "look", SymbolKind::Function, "P");
        for (auto& body : forged.bodies) {
            if (body.owner != look) continue;
            IrNode call{};
            call.op = IrOp::Call;
            call.symbol = named(forged, "k", SymbolKind::Function);
            call.type = IrType{TypeKind::Void, "void", no_symbol, {}};
            call.span = moved.span;
            call.operands = {moved};
            body.instructions.insert(body.instructions.begin(), std::move(call));
        }
        refused(forged, "a component of an ordinary method's receiver",
                "it is the receiver of a method that is not 'mut'");
    }
    // A scalar borrow of a tuple's element, which no borrow reaches (E0293).
    {
        auto forged = honest;
        const auto t = named(forged, "t", SymbolKind::Local, "f");
        IrNode tuple{};
        tuple.op = IrOp::Load;
        tuple.symbol = t;
        tuple.type = forged.symbols[t].type;
        IrNode element{};
        element.op = IrOp::Project;
        element.text = "0";
        element.type = forged.symbols[t].type.arguments.front();
        element.operands = {tuple};
        auto& view = *views(forged, f)[0];
        tuple.span = element.span = view.span;
        element.operands.front().span = view.span;
        view.operands = {element};
        refused(forged, "a scalar borrow of a tuple's element", "must have a record's borrow type, or a scalar's");
    }
    // An `&int` of a float component.
    {
        auto forged = honest;
        views(forged, f)[6]->type = views(forged, f)[0]->type;
        refused(forged, "an &int of a float component", "must hold the type its borrow type names");
    }
    // A component borrow that names a binding as well as its place.
    {
        auto forged = honest;
        views(forged, f)[0]->symbol = named(forged, "p", SymbolKind::Local, "f");
        refused(forged, "a component borrow that names a binding", "names no binding");
    }
    std::string listed;
    for (const auto& problem : problems) listed += "\n  " + problem;
    check(problems.empty(), "forges not refused as expected:" + listed);
    fs::remove_all(directory);
}

namespace {

// One forge of an element-rooted view: which written borrow (in source
// order) it changes, how, and the verifier's expected message.
struct ElementForge {
    std::string label;
    std::size_t view;
    std::function<void(IrProgram&, IrNode&)> change;
    std::string expected;
};

// A borrow rooted at an element of an array or a list passes the checks of
// any other root on its path from the element: every component
// on the way is `let`, and no tuple's element is on it. Each forge changes
// one honest view of `f` in `source`, which has `views` of them.
std::vector<std::string> element_forges_refused(std::string_view name, std::string_view source, std::size_t views,
                                                const std::vector<ElementForge>& forges) {
    const auto directory = fs::temp_directory_path() / ("neura-nir-" + std::string(name));
    fs::create_directories(directory);
    const auto file = directory / "elements.nra";
    std::ofstream(file) << source;
    const auto honest = lower_files({file});
    std::vector<std::string> problems;
    if (!verify_ir(read_nir(write_nir(honest), "elements.nir")).empty())
        problems.push_back("the honest program does not verify after .nir");
    SymbolId f = no_symbol;
    for (SymbolId id = 0; id < honest.symbols.size(); ++id)
        if (honest.symbols[id].name == "f" && honest.symbols[id].kind == SymbolKind::Function) f = id;
    const auto found = [&](IrProgram& program) {
        std::vector<IrNode*> result;
        const auto walk = [&](const auto& self, IrNode& node) -> void {
            if (node.op == IrOp::ReferencePlace && node.symbol == no_symbol && node.operands.size() == 1)
                result.push_back(&node);
            for (auto* region : {&node.operands, &node.body, &node.alternative})
                for (auto& child : *region) self(self, child);
        };
        for (auto& body : program.bodies)
            if (body.owner == f)
                for (auto& node : body.instructions) walk(walk, node);
        return result;
    };
    {
        auto counted = honest;
        if (found(counted).size() != views)
            problems.push_back("the program has " + std::to_string(found(counted).size()) + " element-rooted borrows, not " +
                               std::to_string(views));
    }
    if (!problems.empty()) return problems;
    for (const auto& forge : forges) {
        auto forged = honest;
        forge.change(forged, *found(forged)[forge.view]);
        const auto issues = verify_ir(read_nir(write_nir(forged), "forged.nir"));
        if (std::ranges::any_of(issues, [&](const VerificationIssue& issue) {
                return issue.message.find(forge.expected) != std::string::npos;
            }))
            continue;
        std::string reported;
        for (const auto& issue : issues) reported += "\n    " + issue.message;
        problems.push_back(forge.label + ": the verifier reports '" + forge.expected + "', but " +
                           (issues.empty() ? std::string("it reports nothing") : "it reports:" + reported));
    }
    fs::remove_all(directory);
    return problems;
}

SymbolId named_symbol(const IrProgram& program, std::string_view name, SymbolKind kind, std::string_view owner) {
    for (SymbolId id = 0; id < program.symbols.size(); ++id) {
        const auto& item = program.symbols[id];
        if (item.name == name && item.kind == kind && item.owner < program.symbols.size() &&
            program.symbols[item.owner].name == owner)
            return id;
    }
    return no_symbol;
}

IrNode& unscoped_place(IrNode& node) {
    auto* place = &node;
    while (place->op == IrOp::ScopedValue && !place->body.empty()) place = &place->body.back();
    return *place;
}

// The view's place, or the component `depth` levels above it, names `field`.
std::function<void(IrProgram&, IrNode&)> rename_component(std::string field, std::string owner, std::size_t depth = 0) {
    return [=](IrProgram& program, IrNode& view) {
        auto* place = &unscoped_place(view.operands.front());
        for (std::size_t i = 0; i < depth; ++i) place = &unscoped_place(place->operands.front());
        place->symbol = named_symbol(program, field, SymbolKind::Field, owner);
    };
}

// The element under the view's place, `depth` components below it, becomes
// the first element of the tuple at the same index of `tuples`, a parameter
// of `f`: `&ts[i][0]...`.
std::function<void(IrProgram&, IrNode&)> through_tuple(std::size_t depth) {
    return [=](IrProgram& program, IrNode& view) {
        auto* above = &view;
        for (std::size_t i = 0; i < depth; ++i) above = &unscoped_place(above->operands.front());
        auto& element = unscoped_place(above->operands.front());
        const auto ts = named_symbol(program, "ts", SymbolKind::Parameter, "f");
        auto container = element.operands.front();
        container.op = IrOp::Load;
        container.operands.clear();
        container.symbol = ts;
        container.type = program.symbols[ts].type;
        IrNode tuple = element;
        tuple.operands = {container, element.operands[1]};
        tuple.type = container.type.arguments.front();
        IrNode project{};
        project.op = IrOp::Project;
        project.text = "0";
        project.type = tuple.type.arguments.front();
        project.span = element.span;
        project.operands = {tuple};
        above->operands.front() = project;
    };
}

} // namespace

// Element-rooted views of an array: the record view `&R` and
// the scalar view `&int` alike.
NEURA_TEST(nir, element_rooted_view_forgeries_are_refused) {
    const std::string last = "reached through the 'last' component";
    const auto problems = element_forges_refused("element-rooted", R"(const Q = record (let n: int, m: int);
const P = record (let x: int, z: int, let q: Q, ql: Q);
const k = func(v: &int) { };
const h = func(q: &Q) { };
const g = func(p: &P) { };
export const f = func(ar: P[], ts: (P, int)[]) {
    k(&ar[0].x);
    k(&ar[0].q.n);
    h(&ar[0].q);
    g(&ar[0]);
};
)", 4, {
        {"&ar[0].z: a 'last' component", 0, rename_component("z", "P"), last},
        {"&ar[0].ql.n: through a 'last' component", 1, rename_component("ql", "P", 1), last},
        {"&ar[0].ql, an &Q: through a 'last' component", 2, rename_component("ql", "P"), last},
        {"&ar[0].q.m: a 'last' component of a component", 1, rename_component("m", "Q"), last},
        {"&ts[0][0].x: a tuple's element under an element", 0, through_tuple(1),
         "takes a place whose record cannot be changed"},
        {"&ts[0][0].q, an &Q: a tuple's element under an element", 2, through_tuple(1),
         "takes a place whose record cannot be changed"},
        {"&ts[0][0], an &P: a tuple's element", 3, through_tuple(0),
         "takes a place whose record cannot be changed"},
    });
    std::string listed;
    for (const auto& problem : problems) listed += "\n  " + problem;
    check(problems.empty(), "forges not refused as expected:" + listed);
}

// Port to the collections of 0.3.1 (List<P>): element-rooted views of a
// list, a nested element, and an element of a `const` list binding, which
// is borrowed: a list is a reference.
NEURA_TEST(nir, element_rooted_view_forgeries_are_refused_list) {
    const std::string last = "reached through the 'last' component";
    const auto problems = element_forges_refused("element-rooted-list", R"(const Q = record (let n: int, m: int);
const R = record (let w: int, v: int);
const P = record (let x: int, z: int, let q: Q, ql: Q, let rs: List<R>);
const k = func(v: &int) { };
const h = func(q: &Q) { };
export const f = func(xs: List<P>, ts: List<(P, int)>) {
    const cs = xs;
    k(&xs[0].x);
    k(&xs[0].q.n);
    h(&xs[0].q);
    k(&xs[0].rs[1].w);
    k(&cs[0].x);
};
)", 5, {
        {"&xs[0].z: a 'last' component", 0, rename_component("z", "P"), last},
        {"&xs[0].ql.n: through a 'last' component", 1, rename_component("ql", "P", 1), last},
        {"&xs[0].ql, an &Q: through a 'last' component", 2, rename_component("ql", "P"), last},
        {"&xs[0].rs[1].v: a 'last' component under a nested element", 3, rename_component("v", "R"), last},
        {"&cs[0].z: a 'last' component under a const list's element", 4, rename_component("z", "P"), last},
        {"&ts[0][0].x: a tuple's element under an element", 0, through_tuple(1),
         "takes a place whose record cannot be changed"},
    });
    std::string listed;
    for (const auto& problem : problems) listed += "\n  " + problem;
    check(problems.empty(), "forges not refused as expected:" + listed);
}

// The forms in which a record is declared and built, forged: lowering
// builds a record only by its header constructor (Allocate of the record
// type, naming its `init`), and specialization erases records into tuples
// (value_record.hpp), after which a record is built as a tuple and its
// components are read by projection. A class's `last` field is stored once
// in its constructor, never in a loop. Each forgery is refused with its
// reason: those of declared programs after a .nir round trip, those of
// erased programs (which no .nir carries) in process after specialize.
NEURA_TEST(nir, record_construction_forgeries_are_refused) {
    const auto directory = fs::temp_directory_path() / "neura-nir-record-construction";
    fs::create_directories(directory);
    const auto source = directory / "construction.nra";
    std::ofstream(source) << R"(const P = record (x: int, let y: int);
const C = class (
    export last k: int;
    export const init = func(v: int) {
        k = v;
    };
);
export const run = func() -> int {
    let p = P(1, 2);
    let c = new C(3);
    let t = (4, 5);
    return p.x + p.y + c.k + t[0];
};
)";
    const auto honest = lower_files({source});
    check(verify_ir(read_nir(write_nir(honest), "construction.nir")).empty(), "the honest program verifies after .nir");
    const auto find = [](const IrProgram& program, std::string_view name, SymbolKind kind, std::string_view owner = {}) {
        for (SymbolId id = 0; id < program.symbols.size(); ++id) {
            const auto& item = program.symbols[id];
            if (item.name != name || item.kind != kind) continue;
            if (!owner.empty() && (item.owner >= program.symbols.size() || program.symbols[item.owner].name != owner))
                continue;
            return id;
        }
        return no_symbol;
    };
    // Changes the first node, in any body, that `change` accepts.
    const auto edit = [](IrProgram& program, const std::function<bool(IrNode&)>& change) {
        bool changed = false;
        std::function<void(std::vector<IrNode>&)> walk = [&](std::vector<IrNode>& items) {
            for (auto& node : items) {
                if (changed) return;
                if (change(node)) {
                    changed = true;
                    return;
                }
                walk(node.operands);
                walk(node.body);
                walk(node.alternative);
            }
        };
        for (auto& body : program.bodies) walk(body.instructions);
        return changed;
    };
    const auto reports = [](const std::vector<VerificationIssue>& issues, std::string_view label,
                            std::string_view expected) {
        const bool found = std::ranges::any_of(issues, [&](const VerificationIssue& issue) {
            return issue.message.find(expected) != std::string::npos;
        });
        check(found, std::string(label) + ": the verifier reports '" + std::string(expected) + "'" +
                         (issues.empty() ? std::string(", but it reports nothing") : ", but reports: " + issues.front().message));
    };
    const auto refused = [&](const IrProgram& forged, std::string_view label, std::string_view expected) {
        reports(verify_ir(read_nir(write_nir(forged), "forged.nir")), label, expected);
    };
    const auto P = find(honest, "P", SymbolKind::Class);
    const auto C = find(honest, "C", SymbolKind::Class);
    const auto px = find(honest, "x", SymbolKind::Field, "P");
    const auto ck = find(honest, "k", SymbolKind::Field, "C");
    const auto c_init = find(honest, "init", SymbolKind::Function, "C");
    check(P != no_symbol && C != no_symbol && px != no_symbol && ck != no_symbol && c_init != no_symbol,
          "the program's declarations were found");
    const auto builds_p = [&](const IrNode& node) {
        return node.op == IrOp::Allocate && node.type.kind == TypeKind::Record && node.type.symbol == P;
    };

    {   // A record declared with another type kind than Record.
        auto forged = honest;
        forged.symbols[P].type.kind = TypeKind::Object;
        refused(forged, "a record of the class kind", "does not have the record type kind");
    }
    {   // A class's `last` field stored inside a loop of its constructor.
        auto forged = honest;
        check(edit(forged, [&](IrNode& node) {
                  if (node.op != IrOp::Store || node.operands[0].op != IrOp::Field || node.operands[0].symbol != ck)
                      return false;
                  IrNode loop{};
                  loop.op = IrOp::Loop;
                  loop.span = node.span;
                  IrNode condition{};
                  condition.op = IrOp::Boolean;
                  condition.type = {TypeKind::Bool, "bool", no_symbol, {}};
                  condition.text = "false";
                  condition.span = node.span;
                  loop.operands.push_back(std::move(condition));
                  loop.body.push_back(std::move(node));
                  node = std::move(loop);
                  return true;
              }),
              "C's store of k was found");
        refused(forged, "a last field stored in a loop", "is stored inside a loop");
    }
    {   // A construction whose type names a class, not a record.
        auto forged = honest;
        check(edit(forged, [&](IrNode& node) {
                  if (!builds_p(node)) return false;
                  node.type.symbol = C;
                  return true;
              }),
              "P's construction was found");
        refused(forged, "a construction of a class as a record", "which is not a record");
    }
    {   // A record's construction that names another constructor.
        auto forged = honest;
        check(edit(forged, [&](IrNode& node) {
                  if (!builds_p(node)) return false;
                  node.symbol = c_init;
                  return true;
              }),
              "P's construction was found");
        refused(forged, "a record built by another constructor", "names its record's constructor");
    }
    {   // A tuple construction of a type that is no tuple.
        auto forged = honest;
        check(edit(forged, [&](IrNode& node) {
                  if (node.op != IrOp::Tuple || node.type.kind != TypeKind::Tuple) return false;
                  node.type = {TypeKind::Integer, "int32", no_symbol, {}};
                  return true;
              }),
              "the tuple's construction was found");
        refused(forged, "a tuple built as an int32", "tuple construction needs a tuple type");
    }

    // After specialization, in process.
    auto erased = honest;
    specialize(erased);
    check(erased.records_erased, "specialization erases the records");
    check(verify_ir(erased).empty(), "the erased program verifies");
    const auto builds_erased_p = [&](const IrNode& node) {
        return node.op == IrOp::Tuple && node.type.kind == TypeKind::Record && node.type.symbol == P;
    };
    {   // A component read by field, not by projection.
        auto forged = erased;
        check(edit(forged, [&](IrNode& node) {
                  if (node.op != IrOp::Project || node.operands.size() != 1 ||
                      node.operands.front().type.kind != TypeKind::Record || node.operands.front().type.symbol != P)
                      return false;
                  node.op = IrOp::Field;
                  node.symbol = px;
                  node.text.clear();
                  return true;
              }),
              "a projection of p was found");
        reports(verify_ir(forged), "a component read by field once erased", "is read by projection once records are erased");
    }
    {   // A record's tuple construction whose type names a class.
        auto forged = erased;
        check(edit(forged, [&](IrNode& node) {
                  if (!builds_erased_p(node)) return false;
                  node.type.symbol = C;
                  return true;
              }),
              "P's tuple construction was found");
        reports(verify_ir(forged), "a record tuple naming a class", "tuple construction of a record type that names no record");
    }
    {   // A record built by its constructor once erased.
        auto forged = erased;
        const auto p_init = find(erased, "init", SymbolKind::Function, "P");
        check(edit(forged, [&](IrNode& node) {
                  if (!builds_erased_p(node)) return false;
                  node.op = IrOp::Allocate;
                  node.symbol = p_init;
                  return true;
              }),
              "P's tuple construction was found");
        reports(verify_ir(forged), "a record allocated once erased", "a record is built as a tuple once records are erased");
    }
    fs::remove_all(directory);
}

// The formats that add records (1.23) and `char` (1.24), forged: a file
// stamped with a released minor (1.15 at most) that holds a record type, a
// record's construction or a `mut` method (function.mut), or the char type,
// is refused as it is read, with the format it requires, never read with the
// newer parts ignored. Such a program is written as the newest minor.
NEURA_TEST(nir, record_and_char_formats_are_refused_under_older_minors) {
    const auto directory = fs::temp_directory_path() / "neura-nir-record-versions";
    fs::create_directories(directory);
    const auto minor_of = [](const std::vector<std::uint8_t>& bytes) { return bytes[6] | (bytes[7] << 8); };
    const auto stamped = [](std::vector<std::uint8_t> bytes, std::uint16_t minor) {
        bytes[6] = static_cast<std::uint8_t>(minor);
        bytes[7] = static_cast<std::uint8_t>(minor >> 8);
        return bytes;
    };
    {   // A record type and a record's construction under the last released minor.
        const auto source = directory / "records.nra";
        std::ofstream(source) << "const P = record (x: int, y: int);\nexport const run = func() -> int => P(1, 2).x;\n";
        const auto bytes = write_nir(lower_files({source}));
        check_equal(minor_of(bytes), static_cast<int>(nir_char_minor), "a program with a record is 1.24");
        expect_nir_error(stamped(bytes, nir_released_minor),
                         "a record type requires NeuraIR format 1." + std::to_string(nir_value_records_minor));
    }
    {   // A `mut` method's function.mut under the last released minor, on a
        // record-free program.
        const auto source = directory / "plain.nra";
        std::ofstream(source) << "export const run = func() -> int => 1;\n";
        auto program = lower_files({source});
        bool marked = false;
        for (auto& item : program.symbols)
            if (!marked && item.kind == SymbolKind::Function && item.name == "run") {
                set_attribute(item, AttributeId::FunctionMut, attribute_type(item.type));
                marked = true;
            }
        check(marked, "run was found");
        auto bytes = write_nir(program);
        if (minor_of(bytes) > nir_released_minor) bytes = stamped(bytes, nir_released_minor);
        expect_nir_error(bytes, "function.mut requires NeuraIR format 1." + std::to_string(nir_value_records_minor));
    }
    {   // The char type under the last released minor, in a program without records.
        const auto source = directory / "chars.nra";
        std::ofstream(source) << "export const run = func() -> char => 'a';\n";
        const auto bytes = write_nir(lower_files({source}));
        check_equal(minor_of(bytes), static_cast<int>(nir_char_minor), "a program with char is 1.24");
        expect_nir_error(stamped(bytes, nir_released_minor),
                         "the char type requires NeuraIR format 1." + std::to_string(nir_char_minor));
    }
    {   // A structural `==` (ValueEquals "==") without a record: a float in a
        // tuple, and a type parameter. `.equals()` and a tuple of integers
        // keep the older version.
        for (const auto* body : {"(0.5, 1) == (0.5, 1);\n",
                                 "same(1, 1);\nconst same = func<T>(a: T, b: T) -> bool => a == b;\n"}) {
            const auto source = directory / "structural.nra";
            std::ofstream(source) << "export const run = func() -> bool => " << body;
            const auto bytes = write_nir(lower_files({source}));
            check_equal(minor_of(bytes), static_cast<int>(nir_char_minor),
                        std::string(body) + " is 1.24");
            expect_nir_error(stamped(bytes, nir_released_minor),
                             "a structural '==' requires NeuraIR format 1." + std::to_string(nir_value_records_minor));
        }
        {   // A record with a char component: its `==` is a structural
            // ValueEquals over a char, so the file is 1.24; the node and its
            // text survive a round trip, and a released stamp is refused.
            const auto source = directory / "letters.nra";
            std::ofstream(source) << "const Letter = record (c: char, n: int);\n"
                                  << "export const run = func() -> bool => Letter('a', 1) == Letter('a', 1);\n";
            const auto bytes = write_nir(lower_files({source}));
            check_equal(minor_of(bytes), static_cast<int>(nir_char_minor), "a record-with-char == is 1.24");
            const auto back = read_nir(bytes, "letters.nir");
            std::size_t structural = 0;
            const std::function<void(const IrNode&)> count = [&](const IrNode& node) {
                if (node.op == IrOp::ValueEquals && node.text == "==" && !node.operands.empty() &&
                    node.operands.front().type.kind == TypeKind::Record)
                    ++structural;
                for (const auto& child : node.operands) count(child);
                for (const auto& child : node.body) count(child);
                for (const auto& child : node.alternative) count(child);
            };
            for (const auto& body : back.bodies)
                for (const auto& node : body.instructions) count(node);
            check(structural >= 1, "the record's structural == reads back");
            check(write_nir(back) == bytes, "the record-with-char == rewrites to the same bytes");
            expect_nir_error(stamped(bytes, nir_released_minor),
                             "a record type requires NeuraIR format 1." + std::to_string(nir_value_records_minor));
        }
        // Neither writes a structural `==`, the node 1.23 adds. The first
        // links a class, so it needs 1.21 for that alone and is written as
        // the newest minor; the second keeps a released minor.
        for (const auto* body : {"(0.5, 1).equals((0.5, 1))", "(2, 1) == (2, 1)"}) {
            const auto source = directory / "member.nra";
            std::ofstream(source) << "export const run = func() -> bool => " << body << ";\n";
            const auto program = lower_files({source});
            std::size_t structural = 0;
            for_each_node(program, [&](const IrNode& node) {
                if (node.op == IrOp::ValueEquals && node.text == "==") ++structural;
            });
            check_equal(structural, std::size_t{0}, std::string(body) + " writes no structural ==");
        }
        {
            const auto source = directory / "member.nra";
            std::ofstream(source) << "export const run = func() -> bool => (2, 1) == (2, 1);\n";
            check(minor_of(write_nir(lower_files({source}))) <= nir_released_minor,
                  "(2, 1) == (2, 1) keeps a released minor");
        }
    }
    fs::remove_all(directory);
}

// A structural `==` (ValueEquals "==") read from a .nir compares only the
// parts `==` compares (Types.md, Equality): the verifier refuses one whose
// operand holds a list, an array, `any` or a function value, at any depth of
// tuples, records, enums and optionals, or whose operands' types differ, in
// generic and non-generic code alike, before specialization. A type
// parameter operand is checked where specialization gives it its argument.
NEURA_TEST(nir, structural_equality_of_uncompared_parts_is_refused) {
    const auto directory = fs::temp_directory_path() / "neura-nir-structural-equality";
    fs::create_directories(directory);
    const auto source = directory / "structural.nra";
    std::ofstream(source) << R"(const Bag = record (items: List<int>, n: int);
const Wrapped = enum ( Some(List<int>), Empty );
export const shapes = func(l: List<int>, a: int[], x: any, f: func(int) -> int, r: Bag, t: (int, List<int>),
                           e: Wrapped, o: List<int>?, n: (int, (float64, any)), d: (int, int)) -> int => 0;
export const plain = func(a: (int, float64), b: (int, float64)) -> bool => a == b;
const same = func<T>(a: T, b: T) -> bool => a == b;
export const generic = func() -> bool => same(1, 2);
)";
    const auto honest = read_nir(write_nir(lower_files({source})), "structural.nir");
    check(verify_ir(honest).empty(), "the honest program is valid NeuraIR");
    // The parameter types of `shapes`, by name.
    std::map<std::string, IrType> types;
    SymbolId shapes = no_symbol;
    for (SymbolId id = 0; id < honest.symbols.size(); ++id)
        if (honest.symbols[id].kind == SymbolKind::Function && honest.symbols[id].name == "shapes") shapes = id;
    for (const auto& item : honest.symbols)
        if (item.kind == SymbolKind::Parameter && item.owner == shapes) types.emplace(item.name, item.type);
    check_equal(types.size(), std::size_t{10}, "the parameters of shapes");
    // The first structural `==` in the body of the function named `owner`.
    const auto structural = [](IrProgram& program, const std::string& owner) -> IrNode* {
        IrNode* found = nullptr;
        const std::function<void(IrNode&)> visit = [&](IrNode& node) {
            if (found) return;
            if (node.op == IrOp::ValueEquals && node.text == "==") {
                found = &node;
                return;
            }
            for (auto* part : {&node.operands, &node.body, &node.alternative})
                for (auto& child : *part) visit(child);
        };
        for (auto& body : program.bodies)
            if (body.owner < program.symbols.size() && program.symbols[body.owner].name == owner)
                for (auto& node : body.instructions) visit(node);
        return found;
    };
    for (const auto* owner : {"plain", "same"}) {
        for (const auto& name : {"l", "a", "x", "f", "r", "t", "e", "o", "n"}) {
            auto forged = honest;
            auto* node = structural(forged, owner);
            check(node != nullptr, std::string(owner) + " has a structural ==");
            if (!node || types.find(name) == types.end()) continue;
            for (auto& operand : node->operands) operand.type = types.at(name);
            // Through the file format, as a forged .nir arrives.
            const auto read = read_nir(write_nir(forged), "forged.nir");
            const auto issues = verify_ir(read);
            const bool refused = std::ranges::any_of(issues, [](const VerificationIssue& issue) {
                return issue.message.find("a structural '==' compares") != std::string::npos &&
                       issue.message.find("that '==' does not compare") != std::string::npos;
            });
            check(refused, std::string(owner) + ": a structural == on parameter " + name + " is refused" +
                               (issues.empty() ? std::string(": accepted") : ": " + issues.front().message));
        }
        // Operands of two types.
        auto forged = honest;
        auto* node = structural(forged, owner);
        if (!node) continue;
        node->operands[0].type = types.at("d");
        node->operands[1].type = types.at("r");
        const auto issues = verify_ir(read_nir(write_nir(forged), "forged.nir"));
        check(!issues.empty(), std::string(owner) + ": a structural == of two types is refused");
    }
    // A tuple of integers is a part '==' compares.
    {
        auto forged = honest;
        auto* node = structural(forged, "plain");
        if (node) {
            for (auto& operand : node->operands) operand.type = types.at("d");
            const auto issues = verify_ir(read_nir(write_nir(forged), "forged.nir"));
            check(std::ranges::none_of(issues, [](const VerificationIssue& issue) {
                      return issue.message.find("a structural '==' compares") != std::string::npos;
                  }),
                  "a structural == of a tuple of integers is not refused for its parts");
        }
    }
    fs::remove_all(directory);
}

// A record's Convertible<T> conformances (docs/lang/Types.md, Conversions):
// specialization calls the record's own `convert` alternative for T, which
// it selects by the call's result type, so a .nir whose record conforms to
// Convertible<T> without an alternative that returns T is refused by the
// verifier instead of reaching specialization.
NEURA_TEST(nir, record_conversion_forgeries_are_refused) {
    const auto directory = fs::temp_directory_path() / "neura-nir-record-conversion";
    fs::create_directories(directory);
    const auto source = directory / "conversion.nra";
    std::ofstream(source) << R"(import { Convertible } from Std.Core.Convertible;

const R = record (n: int64) implements Convertible<int64>, Convertible<string> (
    export const convert = func -> int64 => n
        or func -> string => n.to_string();
);

const label = func<T: Convertible<string>>(item: T) -> string => item as string;

export const run = func() -> int64 {
    const r = R(3);
    return (r as int64) + label(r).byte_length as int64;
};
)";
    const auto honest = lower_files({source});
    check(verify_ir(read_nir(write_nir(honest), "conversion.nir")).empty(), "the honest program verifies after .nir");
    auto specialized = honest;
    specialize(specialized);
    check(verify_ir(specialized).empty(), "the specialized program verifies");
    SymbolId alternative = no_symbol;
    for (SymbolId id = 0; id < honest.symbols.size(); ++id) {
        const auto& item = honest.symbols[id];
        if (item.kind == SymbolKind::Function && item.type.kind == TypeKind::String && item.owner < honest.symbols.size() &&
            honest.symbols[item.owner].name == "R" && item.overload_group != no_symbol)
            alternative = id;
    }
    check(alternative != no_symbol, "R's alternative that returns string was found");
    auto forged = honest;
    forged.symbols[alternative].type = {TypeKind::Bool, "bool", no_symbol, {}};
    const auto issues = verify_ir(read_nir(write_nir(forged), "forged.nir"));
    check(std::ranges::any_of(issues, [](const VerificationIssue& issue) {
              return issue.message.find("conforms to Convertible<string> but has no 'convert' alternative that returns it") !=
                     std::string::npos;
          }),
          "a record without its string alternative is refused: " +
              (issues.empty() ? std::string("nothing reported") : issues.front().message));
    fs::remove_all(directory);
}

// An index of a projection is spelled as the writer spells it: decimal
// digits without a sign, spaces or a leading zero, in range of the
// aggregate (aggregate_index). A borrow's path through a record's components
// exists only after specialization has erased the records into tuples,
// which no .nir file carries, so its projections are respelled in process
// between specialization and reference storage; a tuple's projection is
// respelled in a .nir round trip. Every other spelling, `01` among them, is
// refused by the verifier, so reference storage never reads one.
NEURA_TEST(nir, record_borrow_paths_take_canonical_indices) {
    const auto directory = fs::temp_directory_path() / "neura-nir-borrow-paths";
    fs::create_directories(directory);
    const auto source = directory / "paths.nra";
    std::ofstream(source) << R"(import Std.Io.Console as console;
import Std.Program as program;

const In = record (let a: int, let b: int);
const Out = record (let x: int, let inner: In);

const bump = func(v: &In) {
    v.b = v.b + 10;
};

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let o = Out(1, In(2, 3));
        bump(&o.inner);
        let xs: List<Out> = new;
        xs.append(Out(4, In(5, 6)));
        bump(&xs[0].inner);
        const t = (7, 8);
        console.print_line(o.x.to_string() + " " + o.inner.a.to_string() + " " + o.inner.b.to_string() + " " +
            xs[0].x.to_string() + " " + xs[0].inner.a.to_string() + " " + xs[0].inner.b.to_string() + " " +
            t[1].to_string());
        return program.ExitCode.Ok;
    };
);
)";
    const auto lowered = lower_files({source});
    check(verify_ir(read_nir(write_nir(lowered), "paths.nir")).empty(), "the honest program verifies after .nir");
    auto honest = lowered;
    specialize(honest);
    check(verify_ir(honest).empty(), "the specialized program verifies");
    // The projections `1` of a program: in a borrow's path (`borrows`) or
    // of a tuple outside any borrow.
    const auto projections = [](IrProgram& program, bool borrows) {
        std::vector<IrNode*> found;
        const auto under = [&](const auto& self, IrNode& node) -> void {
            if (node.op == IrOp::Project && node.text == "1" && node.operands.size() == 1) found.push_back(&node);
            for (auto& child : node.operands) self(self, child);
            for (auto& child : node.body) self(self, child);
        };
        const auto walk = [&](const auto& self, IrNode& node) -> void {
            if (node.op == IrOp::ReferencePlace && node.symbol == no_symbol) {
                if (borrows) under(under, node);
                return;
            }
            if (!borrows && node.op == IrOp::Project && node.text == "1" && node.operands.size() == 1 &&
                node.operands.front().type.kind == TypeKind::Tuple)
                found.push_back(&node);
            for (auto* region : {&node.operands, &node.body, &node.alternative})
                for (auto& child : *region) self(self, child);
        };
        for (auto& body : program.bodies)
            for (auto& node : body.instructions) walk(walk, node);
        return found;
    };
    auto counted = honest;
    check_equal(projections(counted, true).size(), std::size_t{2}, "two borrows go through the component 'inner'");
    auto lowered_count = lowered;
    check(!projections(lowered_count, false).empty(), "the lowered program projects the tuple");
    const auto reports_index = [](const std::vector<VerificationIssue>& issues) {
        return std::ranges::any_of(issues, [](const VerificationIssue& issue) {
            return issue.message.find("projection index or result type does not match the aggregate field") !=
                   std::string::npos;
        });
    };
    // `2` is the component count of In and the element count of the tuple.
    const std::vector<std::string> spellings{"01", "1x", "-1", "+1", " 1", "1 ", "", std::string(25, '9'), "2"};
    for (const auto& spelling : spellings) {
        for (std::size_t which = 0; which < 2; ++which) {
            auto forged = honest;
            projections(forged, true)[which]->text = spelling;
            check(reports_index(verify_ir(forged)), "borrow " + std::to_string(which) + " with its index spelled '" +
                                                        spelling + "' is refused by the verifier");
        }
        auto forged = lowered;
        projections(forged, false).front()->text = spelling;
        check(reports_index(verify_ir(read_nir(write_nir(forged), "forged.nir"))),
              "a .nir whose tuple index is spelled '" + spelling + "' is refused by the verifier");
    }
    for (const bool optimize : {true, false}) {
        const auto ran = run_program(lower_files({source}), optimize);
        check(ran.result.completed, "the program completes");
        check_equal(ran.output, std::string("1 2 13 4 5 16 8\n"), optimize ? "optimized output" : "unoptimized output");
    }
    fs::remove_all(directory);
}

} // namespace neura::testing
