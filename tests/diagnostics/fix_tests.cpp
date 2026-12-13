// Tests of the fix-it machinery that need the compiler's commands: lowering
// going on after a retired form (report_retired_form), and what `neura
// check --fix` does with what it reports. The commands run in this process
// through the same driver as `neura`, so the program finds the standard
// library beside this executable in the build directory.
//
// No language rule is retired yet, so a test probe stands for one
// (set_lowering_probe_for_testing): every use of the name `retired_value`
// is reported as a retired form whose machine-applicable fix writes
// `current_value`, and lowering goes on with the old meaning.
//
// Usage: neura_fix_tests <retired|choose|library|report|options|endings>

#include "cli/commands.hpp"
#include "cli/driver.hpp"
#include "cli/fix.hpp"
#include "cli/source_loader.hpp"
#include "cli/tool.hpp"
#include "neura-ir/ir.hpp"
#include "parser/syntax.hpp"
#include "util/diagnostic.hpp"
#include "util/source_map.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <initializer_list>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

namespace {

int failures = 0;

void check(bool condition, const std::string& what, int line) {
    if (condition) return;
    ++failures;
    std::cout << "FAIL line " << line << ": " << what << '\n';
}

#define CHECK(condition) check((condition), #condition, __LINE__)

constexpr std::string_view retired_message = "retired test form 'retired_value'";

// Lowering lowers a generic body once (specialization is a pass over
// NeuraIR after it), so no construct today reports one site twice with
// different fixes. `varying_value` stands for such a site: each time
// lowering meets it, the probe reports it twice, with two different fixes,
// as a typed fix that depended on an instance's type would be.
// How many times lowering met `retired_value`, kept paths or not.
int visits = 0;

void probe(const neura::Expr& expr) {
    if (expr.kind != neura::Expr::Kind::Name) return;
    if (expr.text == "varying_value") {
        for (const auto* type : {"int", "string"})
            neura::report_retired_form(
                neura::Diagnostic(expr.span, std::string(retired_message)).with_code("E0201")
                    .suggest("write the instance's name", expr.span, std::string("current_") + type,
                             neura::Applicability::MachineApplicable));
        return;
    }
    // `looping_a` and `looping_b` are fixed to each other, so the rounds
    // of --fix never run out of edits.
    if (expr.text == "looping_a" || expr.text == "looping_b") {
        neura::report_retired_form(
            neura::Diagnostic(expr.span, std::string(retired_message)).with_code("E0201")
                .suggest("swap", expr.span, expr.text == "looping_a" ? "looping_b" : "looping_a",
                         neura::Applicability::MachineApplicable));
        return;
    }
    // `touching_value` changes its file on disk while it is checked, as an
    // editor might during check --fix.
    if (expr.text == "touching_value") {
        std::ofstream(expr.span.file, std::ios::binary | std::ios::app) << "// touched\n";
        neura::report_retired_form(
            neura::Diagnostic(expr.span, std::string(retired_message)).with_code("E0201")
                .suggest("write 'current_value'", expr.span, "current_value", neura::Applicability::MachineApplicable));
        return;
    }
    // `breaking_value` is fixed to a name and a line break, as a fix that
    // inserts a line would be.
    if (expr.text == "breaking_value") {
        neura::report_retired_form(
            neura::Diagnostic(expr.span, std::string(retired_message)).with_code("E0201")
                .suggest("write 'current_value' and break the line", expr.span, "current_value\n",
                         neura::Applicability::MachineApplicable));
        return;
    }
    if (expr.text != "retired_value") return;
    ++visits;
    neura::report_retired_form(
        // The code is any code: the probe is not a language rule.
        neura::Diagnostic(expr.span, std::string(retired_message)).with_code("E0201")
            .suggest("write 'current_value'", expr.span, "current_value", neura::Applicability::MachineApplicable));
}

// How many E0288 notes the sink held, at most, when lowering met an
// expression of the file named `arrays_name`, and how many array literals it
// met there. The name alone identifies the file: a span's path is the
// compiler's spelling of it, which on Windows is not the test's.
constexpr std::string_view arrays_name = "bracket-literals-probe.nra";
std::size_t array_notes = 0;
std::size_t array_literals = 0;

void array_probe(const neura::Expr& expr) {
    if (std::filesystem::path(expr.span.file).filename() != arrays_name) return;
    if (expr.kind == neura::Expr::Kind::Collection && !expr.parenthesized_tuple) ++array_literals;
    if (const auto* sink = neura::DiagnosticSink::current()) {
        std::size_t notes = 0;
        for (const auto& entry : sink->entries())
            if (entry.code() == "E0288") ++notes;
        array_notes = std::max(array_notes, notes);
    }
}

// Four uses of `retired_value`: an argument of an overloaded call, an
// argument of a generic call, a closure body passed to an overloaded call,
// and a plain operand. Lowering meets each once: overload ranking lowers
// only literal arguments speculatively, and a closure's body is not used to
// choose (Calls030.md).
constexpr std::string_view program = R"(import Std.Program as program;

const pick = func(a: int) -> int => a
    or func(a: string) -> int => 0;
const identity = func<T>(value: T) -> T => value;
const apply = func(f: func(int) -> int) -> int => f(1)
    or func(f: func(int, int) -> int) -> int => f(1, 2);

let Main = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let retired_value = 2;
        let current_value = 2;
        let a = pick(retired_value);
        let b = identity(retired_value);
        let c = apply(func(x) => x + retired_value);
        if (a + b + c + retired_value == current_value) { return program.ExitCode.Ok; }
        AFTER
        return program.ExitCode.Ok;
    };
);
)";

// A site in a generic body instantiated at two types, written before the
// code that instantiates it. VARY is a site with two different fixes.
constexpr std::string_view generic_program = R"(import Std.Program as program;

const twice = func<T>(value: T) -> int => retired_value;
let retired_value = 1;
let current_value = 1;
let varying_value = 1;

let Main = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let a = twice(1) + twice("s") + retired_value;
        let b = VARY;
        return program.ExitCode.Ok;
    };
);
)";

// A closure whose body fits no candidate of an overloaded call: every path
// is abandoned, and the call's own error is reported.
// `typeof` lowers its operand speculatively and, when that fails, reads it
// as a type; when both fail, the value's error is reported. PLACE is the
// statement under test.
constexpr std::string_view abandoned_program = R"(import Std.Program as program;

let Main = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let retired_value = 2;
        PLACE
        return program.ExitCode.Ok;
    };
);
)";

std::string source(std::string_view after) {
    std::string text(program);
    text.replace(text.find("AFTER"), 5, after);
    return text;
}

struct Result {
    int status;
    std::string err;
    std::string out;
};

// Runs a command as `neura` would, with `input` on standard input.
Result run(std::vector<std::string> arguments, neura::cli::OptionsCommand command, const std::string& input = {}) {
    std::ostringstream captured;
    std::ostringstream printed;
    std::istringstream given(input);
    auto* previous = std::cerr.rdbuf(captured.rdbuf());
    auto* previous_out = std::cout.rdbuf(printed.rdbuf());
    auto* previous_in = std::cin.rdbuf(given.rdbuf());
    arguments.insert(arguments.begin(), "neura");
    const int status = neura::cli::sdk_options_main(std::move(arguments), command, neura::cli::CommandThread::compiler);
    std::cerr.rdbuf(previous);
    std::cout.rdbuf(previous_out);
    std::cin.rdbuf(previous_in);
    neura::SourceMap::global().clear();
    return {status, captured.str(), printed.str()};
}

std::size_t count(const std::string& text, std::string_view what) {
    std::size_t found = 0;
    for (auto at = text.find(what); at != std::string::npos; at = text.find(what, at + what.size())) ++found;
    return found;
}

void write(const fs::path& path, const std::string& text) {
    std::ofstream(path, std::ios::binary) << text;
}

// Whether each of `parts` is found in `text`, after the one before it.
bool in_order(const std::string& text, std::initializer_list<std::string_view> parts) {
    std::size_t at = 0;
    for (const auto part : parts) {
        at = text.find(part, at);
        if (at == std::string::npos) return false;
        at += part.size();
    }
    return true;
}

std::string read(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), {}};
}

int retired_suite(const fs::path& directory, const fs::path& library) {
    neura::set_lowering_probe_for_testing(probe);
    const auto file = directory / "retired.nra";
    write(file, source(""));
    const auto name = file.string();

    // One run reports every site, each once, although the overloaded call
    // and the closure lower their operands more than once.
    visits = 0;
    const auto checked = run({"check", "--color=never", name}, neura::cli::check);
    CHECK(checked.status == 1);
    CHECK(count(checked.err, retired_message) == 4);
    CHECK(visits == 4);
    for (const auto* line : {":13:", ":14:", ":15:", ":16:"}) CHECK(count(checked.err, std::string("retired.nra") + line) == 1);

    // A build with a retired form fails and writes no artifact.
    const auto image = directory / "retired.nvr";
    const auto built = run({"build", name, "-o", image.string()}, neura::cli::build);
    CHECK(built.status == 1 && count(built.err, retired_message) == 4 && !fs::exists(image));
    const auto nir = directory / "retired.nir";
    const auto emitted = run({"emit-ir", name, "-o", nir.string()}, neura::cli::emit_ir);
    CHECK(emitted.status == 1 && count(emitted.err, retired_message) == 4 && !fs::exists(nir));
    const auto native = directory / "retired-native";
    const auto packaged = run({"build", "--native", name, "-o", native.string()}, neura::cli::build);
    CHECK(packaged.status == 1 && count(packaged.err, retired_message) == 4 && !fs::exists(native));

    // Lowering itself throws: no program exists for optimization or
    // conversion to run on.
    {
        neura::DiagnosticSink sink;
        const neura::DiagnosticSinkScope scope(sink);
        bool thrown = false;
        try {
            (void)neura::lower_sources({fs::canonical(file)}, {directory}, library);
        } catch (const neura::Diagnostic& error) {
            thrown = std::string_view(error.what()) == retired_message && error.following().size() == 3;
        }
        CHECK(thrown);
        CHECK(sink.size() == 0);
        neura::SourceMap::global().clear();
    }
    // With no sink installed, the first site stops lowering, as any error.
    {
        bool first_only = false;
        try {
            (void)neura::lower_sources({fs::canonical(file)}, {directory}, library);
        } catch (const neura::Diagnostic& error) {
            first_only = std::string_view(error.what()) == retired_message && error.following().empty();
        }
        CHECK(first_only);
        neura::SourceMap::global().clear();
    }

    // An ordinary error after the retired forms is still reported, once,
    // and so is each retired form. They print in source order, whichever
    // stopped lowering.
    write(file, source("let wrong: int = \"text\";"));
    const auto mixed = run({"check", "--color=never", name}, neura::cli::check);
    CHECK(mixed.status == 1);
    CHECK(count(mixed.err, retired_message) == 4);
    CHECK(count(mixed.err, "retired.nra:17:") == 1);
    CHECK(in_order(mixed.err, {"retired.nra:13:", "retired.nra:14:", "retired.nra:15:", "retired.nra:16:",
                               "retired.nra:17:"}));

    // A site in a generic body instantiated at two types is reported once
    // and fixed once, and a run with only retired forms prints them in
    // source order.
    const auto generic = directory / "generic.nra";
    const auto generic_name = generic.string();
    std::string generic_text(generic_program);
    generic_text.replace(generic_text.find("VARY"), 4, "0");
    write(generic, generic_text);
    const auto instances = run({"check", "--color=never", generic_name}, neura::cli::check);
    CHECK(instances.status == 1);
    CHECK(count(instances.err, retired_message) == 2);
    CHECK(in_order(instances.err, {"generic.nra:3:", "generic.nra:10:"}));
    if (count(instances.err, retired_message) != 2) std::cout << instances.err;
    const auto generic_fixed = run({"check", "--fix", generic_name}, neura::cli::check);
    CHECK(generic_fixed.status == 0);
    CHECK(count(generic_fixed.err, "applied 2 edits to 1 file") == 1);
    CHECK(count(read(generic), "retired_value") == 1);

    // Across files, the order is that of the file paths, as for warnings:
    // The files print in the order the compile read them: the program that
    // was given, then the module it imports, although the module's path
    // sorts first.
    fs::create_directories(directory / "app");
    write(directory / "app" / "tools.nra", "let Tools = module (\n    export let get = func() -> int => retired_value;\n"
                                            "    let retired_value = 1;\n);\n");
    write(directory / "zmain.nra", "import Std.Program as program;\nimport App.Tools as tools;\n"
                                   "let retired_value = 1;\n\nlet Main = module:program.Entry (\n"
                                   "    export override let main = func(args: string[]) -> program.ExitCode {\n"
                                   "        let a = retired_value + tools.get();\n        return program.ExitCode.Ok;\n"
                                   "    };\n);\n");
    const auto files = run({"check", "--color=never", (directory / "zmain.nra").string()}, neura::cli::check);
    CHECK(files.status == 1 && count(files.err, retired_message) == 2);
    CHECK(in_order(files.err, {"zmain.nra:7:17", "tools.nra:2:39"}));
    if (!in_order(files.err, {"zmain.nra:7:17", "tools.nra:2:39"})) std::cout << files.err;

    // A file that changes on disk while it is checked stops the whole
    // write: the other file, whose fix does not touch it, is not written
    // either, and no round wrote anything before.
    const auto tools_before = read(directory / "app" / "tools.nra");
    std::string touching = read(directory / "zmain.nra");
    touching.replace(touching.find("let a = retired_value"), 21, "let a = touching_value");
    touching.replace(touching.find("let retired_value = 1;"), 22, "let retired_value = 1;\nlet touching_value = 1;");
    write(directory / "zmain.nra", touching);
    const auto raced = run({"check", "--fix", (directory / "zmain.nra").string()}, neura::cli::check);
    CHECK(raced.status == 1 && count(raced.err, "it changed while it was being checked") == 1);
    CHECK(count(raced.err, "applied 0 edits to 0 files") == 1);
    CHECK(read(directory / "app" / "tools.nra") == tools_before);
    CHECK(count(read(directory / "zmain.nra"), "let a = touching_value") == 1);

    // The bound on rounds is reported, with status 1, and nothing is written.
    const auto looping = directory / "looping.nra";
    std::string looping_text(generic_program);
    looping_text.replace(looping_text.find("VARY"), 4, "looping_a");
    looping_text.replace(looping_text.find("let varying_value = 1;"), 22, "let looping_a = 1;\nlet looping_b = 1;");
    write(looping, looping_text);
    const auto bounded = run({"check", "--fix", "--dry-run", looping.string()}, neura::cli::check);
    CHECK(bounded.status == 1 && count(bounded.err, "stopped after 200 rounds with edits left") == 1);
    CHECK(count(bounded.out, ", 200 rounds\n") == 1);
    const auto stopped = run({"check", "--fix", looping.string()}, neura::cli::check);
    CHECK(stopped.status == 1 && count(stopped.err, "stopped after 200 rounds with edits left") == 1);
    CHECK(read(looping) == looping_text && count(stopped.err, "applied 0 edits to 0 files") == 1);

    // Two fixes of one code for one span: neither applies, the report lists
    // the site as a conflict with each fix, and the site needs a hand.
    // The site is reported once, with both fixes.
    generic_text = std::string(generic_program);
    generic_text.replace(generic_text.find("VARY"), 4, "varying_value");
    write(generic, generic_text);
    const auto both = run({"check", "--color=never", generic_name}, neura::cli::check);
    CHECK(count(both.err, retired_message) == 3 && count(both.err, "generic.nra:11:") == 1);
    CHECK(count(both.err, "current_int") == 1 && count(both.err, "current_string") == 1);
    const auto planned = run({"check", "--fix", "--dry-run", generic_name}, neura::cli::check);
    CHECK(planned.status == 1);
    CHECK(count(planned.out, "conflict E0201 ") == 2);
    CHECK(count(planned.out, "generic.nra:11:17 ") == 2);
    CHECK(count(planned.out, "1 conflict,") == 1);
    CHECK(count(planned.out, "edit E0201 ") == 2);
    if (count(planned.out, "1 conflict,") != 1) std::cout << planned.out << planned.err;
    const auto conflicted = run({"check", "--fix", generic_name}, neura::cli::check);
    CHECK(conflicted.status == 1);
    CHECK(count(conflicted.err, "its fixes differ") == 2);
    const auto left = read(generic);
    CHECK(count(left, "varying_value") == 2 && count(left, "current_int") == 0 && count(left, "retired_value") == 1);

    // Sites met on a speculative path. Kept: `typeof([retired_value])` reads
    // as a type and as a value; the value lowers and is kept, lowering meets
    // the site twice, and it is reported once. Abandoned with nothing kept:
    // neither reading of the operand works, so the value's error is reported
    // and the site, met once, is not. Abandoned after an error: an operand
    // of a failed operation is lowered again to see whether it is `any`, and
    // the site is still reported once, after the error.
    const auto abandoned = directory / "abandoned.nra";
    const auto with = [&](std::string_view place) {
        std::string text(abandoned_program);
        text.replace(text.find("PLACE"), 5, place);
        write(abandoned, text);
        visits = 0;
        return run({"check", "--color=never", abandoned.string()}, neura::cli::check);
    };
    // A declaration first resolved on a speculative path: `typeof` lowers
    // `Tools.fresh` under SpeculativeDiagnostics, which resolves `fresh` and
    // lowers its initializer; the path is kept. Lowering runs twice here:
    // `typeof` needs Std.Reflect.Core.TypeInfo, which the program has not
    // loaded, so the source loader adds it and lowers again, dropping what
    // the first attempt reported. The site is met twice, reported once, and
    // fixed with one edit.
    const auto declared = directory / "declared.nra";
    const std::string declared_text =
        "import Std.Program as program;\nlet retired_value = 1;\nlet current_value = 1;\n\n"
        "let Main = module:program.Entry (\n"
        "    export override let main = func(args: string[]) -> program.ExitCode {\n"
        "        let t = typeof(Tools.fresh);\n        return program.ExitCode.Ok;\n    };\n);\n\n"
        "let Tools = module (\n    export let fresh = retired_value + 1;\n);\n";
    write(declared, declared_text);
    visits = 0;
    const auto resolved = run({"check", "--color=never", declared.string()}, neura::cli::check);
    CHECK(resolved.status == 1 && visits == 2 && count(resolved.err, retired_message) == 1);
    CHECK(count(resolved.err, "declared.nra:13:24") == 1);
    if (visits != 2 || count(resolved.err, retired_message) != 1) std::cout << visits << '\n' << resolved.err;
    const auto resolved_fix = run({"check", "--fix", declared.string()}, neura::cli::check);
    CHECK(resolved_fix.status == 0 && count(resolved_fix.err, "applied 1 edit to 1 file") == 1);

    // Reports made while a declaration is resolved are pinned when the
    // resolution completes: the declaration is kept and not resolved again,
    // so a speculative reading that asked for it and is abandoned keeps
    // them. `fresh` and `Alias` hold the site in their initializers.
    const auto resolution_case = [&](std::string_view name, const std::string& text, int status,
                                     std::size_t reports, std::string_view also) {
        const auto file = directory / (std::string(name) + ".nra");
        write(file, text);
        visits = 0;
        const auto result = run({"check", "--color=never", file.string()}, neura::cli::check);
        const bool ok = result.status == status && count(result.err, retired_message) == reports &&
                        (also.empty() || result.err.find(also) != std::string::npos);
        CHECK(ok);
        if (!ok) std::cout << name << ": status " << result.status << ", visits " << visits << '\n' << result.err;
    };
    const std::string fresh_head = "import Std.Program as program;\nlet retired_value = 1;\nlet current_value = 1;\n\n"
        "let Main = module:program.Entry (\n    export override let main = func(args: string[]) -> program.ExitCode {\n";
    const std::string fresh_tail = "        return program.ExitCode.Ok;\n    };\n);\n\n"
        "let Tools = module (\n    export let fresh = retired_value + 1;\n);\n";
    const std::string alias_head = "import Std.Program as program;\n\n"
        "let Main = module:program.Entry (\n    export override let main = func(args: string[]) -> program.ExitCode {\n";
    const std::string alias_tail = "        return program.ExitCode.Ok;\n    };\n);\n\n"
        "let Tools = module (\n    export let retired_value = class ();\n    export let Alias = retired_value;\n);\n";
    // One report each. typeof makes the source loader lower again, and its
    // retry drops pinned reports too.
    resolution_case("typeof-value", fresh_head + "        let t = typeof(Tools.fresh);\n" + fresh_tail, 1, 1, "");
    resolution_case("plain-use", fresh_head + "        let t = Tools.fresh;\n" + fresh_tail, 1, 1, "");
    resolution_case("typeof-sum", fresh_head + "        let t = typeof(Tools.fresh + 0);\n" + fresh_tail, 1, 1, "");
    // Another error: the reading that resolved `fresh` is abandoned on the
    // error path, and the pinned site is reported with the error.
    resolution_case("other-error", fresh_head + "        let t = undefined_name + Tools.fresh;\n" + fresh_tail, 1, 1, "E0304");
    resolution_case("unknown-member", fresh_head + "        let t = typeof(Tools.fresh.nothing);\n" + fresh_tail, 1, 1, "E0305");
    // A valid program: typeof's value reading of `[Tools.Alias, int32]`
    // resolves `Alias` and fails; the type reading is kept and finds `Alias`
    // resolved. The site was lost before it was pinned.
    resolution_case("alias-pair", alias_head + "        let t = typeof([Tools.Alias, int32]);\n" + alias_tail, 1, 1, "");
    // typeof does not take an alias as a type yet (E0267); the site in
    // the alias is still reported once.
    resolution_case("typeof-alias", alias_head + "        let t = typeof(Tools.Alias);\n" + alias_tail, 1, 1, "E0267");
    resolution_case("alias-annotation", alias_head + "        let t: Tools.Alias = nil;\n" + alias_tail, 1, 1, "");
    // A resolution that fails under the abandoned value reading pins
    // nothing. The type reading needs `Bad` too and fails, so typeof reports
    // the value reading's error, and the site in the failed initializer is
    // not reported in this run.
    resolution_case("failed-resolution", fresh_head + "        let t = typeof([Tools.Bad, int32]);\n" +
                    "        return program.ExitCode.Ok;\n    };\n);\n\n"
                    "let Tools = module (\n    export let Bad = retired_value + undefined_name;\n);\n", 1, 0, "E0304");
    // A member of a primitive whose companion module is not loaded yet
    // (Std.Core.Int16) stops lowering; the source loader adds the module
    // and lowers again. The site, met in both attempts, is reported once
    // and fixed with one edit.
    const auto wrapper = directory / "wrapper.nra";
    write(wrapper, "import Std.Program as program;\nlet retired_value = 1;\nlet current_value = 1;\n\n"
                   "let Main = module:program.Entry (\n"
                   "    export override let main = func(args: string[]) -> program.ExitCode {\n"
                   "        let a = retired_value;\n        let v: int16 = 3;\n        let w = v.abs();\n"
                   "        return program.ExitCode.Ok;\n    };\n);\n");
    visits = 0;
    const auto retried = run({"check", "--color=never", wrapper.string()}, neura::cli::check);
    CHECK(retried.status == 1 && visits == 2 && count(retried.err, retired_message) == 1);
    if (visits != 2 || count(retried.err, retired_message) != 1) std::cout << visits << '\n' << retried.err;
    const auto retried_fix = run({"check", "--fix", "--dry-run", wrapper.string()}, neura::cli::check);
    CHECK(count(retried_fix.out, "edit E0201 ") == 1 && count(retried_fix.out, "summary: 1 edit in 1 file") == 1);
    const auto retried_write = run({"check", "--fix", wrapper.string()}, neura::cli::check);
    CHECK(retried_write.status == 0 && count(retried_write.err, "applied 1 edit to 1 file") == 1);

    const auto kept = with("let t = typeof([retired_value]);");
    CHECK(kept.status == 1 && visits == 2 && count(kept.err, retired_message) == 1);
    if (visits != 2) std::cout << visits << '\n' << kept.err;
    const auto none_kept = with("let t = typeof([retired_value, missing]);");
    CHECK(none_kept.status == 1 && visits == 1 && count(none_kept.err, retired_message) == 0);
    CHECK(count(none_kept.err, "error[") == 1 && count(none_kept.err, "error[E0304]") == 1);
    if (visits != 1 || count(none_kept.err, retired_message) != 0) std::cout << visits << '\n' << none_kept.err;
    const auto again = with("let t = retired_value + true;");
    CHECK(again.status == 1 && visits == 2 && count(again.err, retired_message) == 1);
    CHECK(in_order(again.err, {std::string(retired_message), "error[E04"}));
    if (visits != 2) std::cout << visits << '\n' << again.err;

    // check --fix applies every site's fix in one round and the result checks.
    write(file, source(""));
    const auto fixed = run({"check", "--fix", name}, neura::cli::check);
    CHECK(fixed.status == 0);
    CHECK(count(fixed.err, "applied 4 edits to 1 file") == 1);
    const auto text = read(file);
    CHECK(count(text, "retired_value") == 1 && count(text, "current_value") == 6);

    // A valid program whose bracket literals are all arrays notes nothing
    // for the retired tuple spelling (E0288): its literals do not pass
    // through the sink, so it pays nothing per literal.
    neura::set_lowering_probe_for_testing(array_probe);
    const auto arrays = directory / arrays_name;
    write(arrays, "const sum = func(xs: int32[]) -> int32 => xs[0] + xs[1];\n"
                  "let grid: int32[][] = [[1, 2], [3]];\n"
                  "let pairs: (int32, int32)[] = [(1, 2), (3, 4)];\n"
                  "const make = func() -> int32[] {\n    return [5, 6];\n};\n"
                  "const run = func() -> int32 {\n    let xs = [7, 8];\n    let ys: int32[] = [9];\n"
                  "    return sum([1, 2]) + sum(xs) + ys[0] + grid[1][0] + pairs[0][0] + make()[0];\n};\n");
    const auto checked_arrays = run({"check", "--color=never", arrays.string()}, neura::cli::check);
    CHECK(checked_arrays.status == 0 && checked_arrays.err.empty());
    CHECK(array_literals == 8 && array_notes == 0);
    if (array_literals != 8 || array_notes != 0) std::cout << array_literals << ' ' << array_notes << '\n';
    neura::set_lowering_probe_for_testing(nullptr);

    // Lowering's notes of how it typed a retired form never outlive it,
    // whatever ends it: here a primitive wrapper that the source loader
    // cannot add without a standard library (E0701). The literal found
    // before it is reported with that error, with its fix.
    const auto typed = directory / "typed.nra";
    write(typed, "let xs: int32[] = [1, 2];\nlet p: (int32, string) = [1, \"a\"];\nlet t = typeof(1);\n");
    {
        neura::DiagnosticSink sink;
        const neura::DiagnosticSinkScope scope(sink);
        bool reported = false;
        try {
            (void)neura::lower_sources({typed}, {}, {});
        } catch (const neura::Diagnostic& error) {
            reported = error.code() == "E0701" && error.following().size() == 1 &&
                       error.following()[0].code() == "E0288" && error.following()[0].data() &&
                       error.following()[0].data()->suggestions.size() == 1;
        }
        CHECK(reported);
        CHECK(std::ranges::none_of(sink.entries(), [](const neura::Diagnostic& entry) {
            return entry.severity() == neura::Severity::Note;
        }));
    }
    return failures;
}


neura::Span at(std::string file, std::size_t offset, std::size_t length) {
    return {std::move(file), 1, offset + 1, offset, length};
}

neura::cli::fix::Candidate candidate(std::string code, std::vector<neura::DiagnosticEdit> edits) {
    return {std::move(code), {"fix", std::move(edits), neura::Applicability::MachineApplicable}};
}

// A round takes whole suggestions that do not conflict, in file and offset
// order, and leaves the rest for the next round.
int choose_suite() {
    using neura::cli::fix::choose;
    using neura::cli::fix::conflicts;
    CHECK(conflicts({at("f", 1, 3), "x"}, {at("f", 2, 3), "y"}));
    CHECK(!conflicts({at("f", 1, 3), "x"}, {at("f", 4, 1), "y"}));
    CHECK(!conflicts({at("f", 1, 3), "x"}, {at("g", 1, 3), "y"}));
    CHECK(!conflicts({at("f", 1, 3), "x"}, {at("f", 1, 3), "x"}));
    CHECK(conflicts({at("f", 2, 0), "x"}, {at("f", 2, 0), "y"}));
    CHECK(!conflicts({at("f", 2, 0), "x"}, {at("f", 2, 0), "x"}));
    CHECK(conflicts({at("f", 2, 0), "x"}, {at("f", 1, 3), "y"}));
    CHECK(!conflicts({at("f", 1, 0), "x"}, {at("f", 1, 3), "y"}));
    CHECK(!conflicts({at("f", 4, 0), "x"}, {at("f", 1, 3), "y"}));

    // The two-edit suggestion B overlaps A at its first edit, so it waits
    // whole: its second edit, which overlaps nothing, does not apply either.
    // C is independent; D repeats C.
    const auto chosen = choose({candidate("E0002", {{at("f", 20, 1), "b"}, {at("f", 6, 1), "b"}}),
                                candidate("E0001", {{at("f", 5, 2), "a"}}),
                                candidate("E0003", {{at("g", 0, 1), "c"}}),
                                candidate("E0003", {{at("g", 0, 1), "c"}})}).chosen;
    CHECK(chosen.size() == 2);
    if (chosen.size() == 2) CHECK(chosen[0].code == "E0001" && chosen[1].code == "E0003");
    // In the opposite order of offsets, B comes first and A waits.
    const auto other = choose({candidate("E0001", {{at("f", 9, 2), "a"}}),
                               candidate("E0002", {{at("f", 8, 0), "b"}, {at("f", 10, 2), "b"}})}).chosen;
    CHECK(other.size() == 1 && other.front().code == "E0002");
    // One code, one span, two texts: neither applies, whatever the order,
    // and a suggestion elsewhere still does. Another code with other text
    // for the same span is no conflict of this kind; it waits for a round.
    const auto differing = choose({candidate("E0201", {{at("f", 3, 2), "x"}}),
                                   candidate("E0201", {{at("g", 1, 1), "z"}}),
                                   candidate("E0201", {{at("f", 3, 2), "y"}}),
                                   candidate("E0201", {{at("f", 3, 2), "x"}})});
    CHECK(differing.chosen.size() == 1 && differing.chosen.front().suggestion.edits.front().span.file == "g");
    CHECK(differing.conflicting.size() == 2);
    const auto codes = choose({candidate("E0201", {{at("f", 3, 2), "x"}}), candidate("E0272", {{at("f", 3, 2), "y"}})});
    CHECK(codes.chosen.size() == 1 && codes.conflicting.empty());
    return failures;
}

// --fix-library only for the stdlib/ of the source tree that holds the
// executable's build directory, run from inside that tree.
int library_suite(const fs::path& directory) {
    using neura::cli::fix::library_refusal;
    const auto tree = directory / "tree";
    fs::create_directories(tree / "build");
    fs::create_directories(tree / "stdlib" / "std");
    fs::create_directories(tree / "src");
    fs::create_directories(directory / "prefix" / "bin");
    fs::create_directories(directory / "prefix" / "share" / "neura" / "stdlib" / "std");
    const auto executable = tree / "build" / "neura";
    CHECK(library_refusal(executable, tree / "stdlib", tree).value_or("").find("not a source checkout") != std::string::npos);
    fs::create_directories(tree / ".git");
    CHECK(!library_refusal(executable, tree / "stdlib", tree));
    CHECK(!library_refusal(executable, tree / "stdlib", tree / "src"));
    fs::remove(tree / ".git");
    write(tree / ".git", "gitdir: elsewhere\n");
    CHECK(!library_refusal(executable, tree / "stdlib", tree / "src"));
    CHECK(library_refusal(executable, tree / "stdlib", directory).value_or("").find("current directory") != std::string::npos);
    CHECK(library_refusal(executable, tree / "stdlib", directory / "treehouse").value_or("").find("current directory") !=
          std::string::npos);
    const auto installed = directory / "prefix" / "share" / "neura" / "stdlib";
    CHECK(library_refusal(directory / "prefix" / "bin" / "neura", installed, directory / "prefix")
              .value_or("").find("installed") != std::string::npos);
    // Another tree's build cannot edit this tree's library.
    CHECK(library_refusal(directory / "other" / "build" / "neura", tree / "stdlib", tree).value_or("").find("installed") !=
          std::string::npos);
    CHECK(library_refusal(executable, {}, tree).has_value());
    return failures;
}

// The --dry-run report is sorted, whatever the order of the records, and
// the reasons name what a site needs.
int report_suite() {
    using neura::cli::fix::Record;
    // Absolute paths of this host, so that the test holds on Windows too.
    const auto root = fs::temp_directory_path();
    const auto current = root / "work";
    const auto inside = [&](std::string_view name) { return (current / name).generic_string(); };
    const auto elsewhere = (root / "elsewhere" / "c.nra").generic_string();
    const std::vector<Record> records{
        {Record::Kind::Refused, {}, inside("stdlib/std/a.nra"), 0, 0, 0, 0, "it is a standard library file", 0},
        {Record::Kind::NoFix, "E0284", inside("b.nra"), 7, 5, 60, 0, "needs a hand: a name", 1},
        {Record::Kind::Edit, "E0272", inside("b.nra"), 3, 1, 20, 1, ".", 1},
        {Record::Kind::Edit, "E0201", inside("b.nra"), 1, 10, 9, 0, ";\n\"", 2},
        {Record::Kind::Edit, "E0272", elsewhere, 1, 1, 0, 1, ".", 1},
        {Record::Kind::Error, "E0101", inside("b.nra"), 2, 1, 15, 0, "invalid source character", 1},
        {Record::Kind::Edit, "E0272", inside("b.nra"), 3, 1, 20, 1, ".", 1},
        {Record::Kind::Conflict, "E0201", inside("b.nra"), 5, 2, 40, 1, "needs a hand: its fixes differ, one is \"y\"", 1},
        {Record::Kind::Conflict, "E0201", inside("b.nra"), 5, 2, 40, 1, "needs a hand: its fixes differ, one is \"x\"", 1},
    };
    const auto text = neura::cli::fix::report(records, 2, current);
    const std::string expected =
        "edit E0272 " + elsewhere + ":1:1 0+1 \".\"\n"
        "edit E0272 b.nra:3:1 20+1 \".\"\n"
        "edit E0201 b.nra:1:10 9+0 \";\\n\\\"\" round=2\n"
        "nofix E0284 b.nra:7:5 needs a hand: a name\n"
        "conflict E0201 b.nra:5:2 needs a hand: its fixes differ, one is \"x\"\n"
        "conflict E0201 b.nra:5:2 needs a hand: its fixes differ, one is \"y\"\n"
        "error E0101 b.nra:2:1 invalid source character\n"
        "refused stdlib/std/a.nra it is a standard library file\n"
        "summary: 3 edits in 2 files, 1 site without a fix, 1 conflict, 1 other error, 1 file refused, 2 rounds\n";
    CHECK(text == expected);
    if (text != expected) std::cout << text;

    auto typed = neura::Diagnostic(at("f", 0, 1), "retired").with_code("E0201").arg("fix", "typed");
    CHECK(neura::cli::fix::reason_without_fix(typed, true) == "needs a typed fix, which --syntax-only cannot make");
    CHECK(neura::cli::fix::reason_without_fix(typed, false).starts_with("no machine-applicable fix"));
    auto judged = neura::Diagnostic(at("f", 0, 1), "reserved").with_code("E0201").arg("no-fix", "choose a name");
    CHECK(neura::cli::fix::reason_without_fix(judged, false) == "needs a hand: choose a name");
    auto maybe = neura::Diagnostic(at("f", 0, 1), "typo").with_code("E0201")
        .suggest("did you mean", at("f", 0, 1), "x", neura::Applicability::MaybeIncorrect);
    CHECK(neura::cli::fix::reason_without_fix(maybe, false) == "its suggestion is MaybeIncorrect: did you mean");
    return failures;
}

// The options of check --fix through the command line: --dry-run writes
// nothing, --fix-only keeps to its codes, --syntax-only fixes a fragment
// from standard input, and --fix-library is refused outside the source
// tree. The lexer's E0101 (a no-break space) and the parser's E0201 (a
// missing ';') are the machine-applicable fixes the language has today.
int options_suite(const fs::path& directory, const fs::path& executable) {
    const auto previous = fs::current_path();
    fs::current_path(directory);
    const std::string broken = "let a = 1\nlet b = 2\nlet c = a  +\xc2\xa0" "b;\n";
    const auto file = directory / "broken.nra";
    write(file, broken);

    const auto dry = run({"check", "--fix", "--dry-run", "broken.nra"}, neura::cli::check);
    CHECK(dry.status == 0);
    CHECK(read(file) == broken);
    CHECK(dry.out == "edit E0101 broken.nra:3:13 32+2 \" \"\n"
                     "edit E0201 broken.nra:1:10 9+0 \";\" round=2\n"
                     "edit E0201 broken.nra:2:10 19+0 \";\" round=2\n"
                     "summary: 3 edits in 1 file, 0 sites without a fix, 0 conflicts, 0 other errors, 0 files refused, 2 rounds\n");
    CHECK(dry.err.empty());

    // The parser's error limit (20) does not bound a round under --fix: 25
    // missing ';' are fixed in one.
    std::string many;
    for (int index = 0; index < 25; ++index) many += "let v" + std::to_string(index) + " = 1\n";
    write(directory / "many.nra", many);
    const auto all = run({"check", "--fix", "--dry-run", "many.nra"}, neura::cli::check);
    CHECK(count(all.out, "summary: 25 edits in 1 file, 0 sites without a fix") == 1 && count(all.out, ", 1 round\n") == 1);

    // E0201 alone: the lexer's error stops the check before the parser, so
    // the report names it as the error that hides the other sites.
    const auto only = run({"check", "--fix", "--dry-run", "--fix-only=E0201", "broken.nra"}, neura::cli::check);
    CHECK(only.status == 1);
    CHECK(only.out == "error E0101 broken.nra:3:13 invalid source character\n"
                      "summary: 0 edits in 0 files, 0 sites without a fix, 0 conflicts, 1 other error, 0 files refused, 0 rounds\n");
    const auto space = run({"check", "--fix", "--fix-only=E0101", "broken.nra"}, neura::cli::check);
    CHECK(space.status == 1);
    CHECK(read(file) == "let a = 1\nlet b = 2\nlet c = a  + b;\n");
    CHECK(count(space.err, "applied 1 edit to 1 file") == 1);
    const auto rest = run({"check", "--fix", "broken.nra"}, neura::cli::check);
    CHECK(rest.status == 0 && read(file) == "let a = 1;\nlet b = 2;\nlet c = a  + b;\n");
    const auto unknown = run({"check", "--fix", "--fix-only=E9999", "broken.nra"}, neura::cli::check);
    CHECK(unknown.status == 1 && count(unknown.err, "'E9999' is not a diagnostic code") == 1);
    const auto alone = run({"check", "--dry-run", "broken.nra"}, neura::cli::check);
    CHECK(alone.status == 1 && count(alone.err, "--dry-run applies only with --fix or --swap-equality") == 1);

    // A fragment: parser fixes only, the result on standard output, and a
    // site without a fix on standard error.
    const auto fragment = run({"check", "--fix", "--syntax-only", "--stdin-filepath", "doc.nra"}, neura::cli::check,
                              "let a = 1\nlet b = ) 2;\n");
    CHECK(fragment.status == 1);
    CHECK(fragment.out == "let a = 1;\nlet b = ) 2;\n");
    CHECK(fragment.err == "neura: doc.nra:2:9: E0204: no machine-applicable fix: expected an expression\n");
    if (fragment.err != "neura: doc.nra:2:9: E0204: no machine-applicable fix: expected an expression\n") std::cout << fragment.err;
    const auto clean = run({"check", "--fix", "--syntax-only", "--stdin-filepath", "doc.nra"}, neura::cli::check,
                           "x.y = 3\n");
    CHECK(clean.status == 0 && clean.out == "x.y = 3;\n" && clean.err.empty());
    const auto listed = run({"check", "--fix", "--syntax-only", "--dry-run", "--stdin-filepath", "doc.nra"},
                            neura::cli::check, "let a = 1\n");
    CHECK(listed.out == "edit E0201 doc.nra:1:10 9+0 \";\"\n"
                        "summary: 1 edit in 1 file, 0 sites without a fix, 0 conflicts, 0 other errors, 0 files refused, 1 round\n");
    const auto file_too = run({"check", "--fix", "--syntax-only", "--stdin-filepath", "doc.nra", "broken.nra"},
                              neura::cli::check, "let a = 1;\n");
    CHECK(file_too.status == 1 && count(file_too.err, "reads its fragment from standard input") == 1);
    // A character literal in a fragment is a `char` (docs/lang/Types.md,
    // Characters): the fragment's other fix applies and the literal stays.
    const auto character = run({"check", "--fix", "--syntax-only", "--stdin-filepath", "doc.nra"}, neura::cli::check,
                               "let a = 1\nlet b: char = '\xC3\xA9';\n");
    CHECK(character.status == 0);
    CHECK(character.out == "let a = 1;\nlet b: char = '\xC3\xA9';\n");
    CHECK(character.err.empty());

    // A fragment whose fix loops (an unterminated html block takes a ';'
    // at its end in every round) is printed as it was read, with status 1.
    const std::string open_block = "let ready = html() {\n    <p>Ready</p>\n";
    const auto looped = run({"check", "--fix", "--syntax-only", "--fix-only=E0201", "--stdin-filepath", "open.nra"},
                            neura::cli::check, open_block);
    CHECK(looped.status == 1 && looped.out == open_block);
    CHECK(count(looped.err, "stopped after 200 rounds with edits left") == 1);

    // --fix-library outside the source tree is refused before anything is
    // checked; inside it, it is accepted.
    const auto outside = run({"check", "--fix", "--fix-library", "broken.nra"}, neura::cli::check);
    CHECK(outside.status == 1 && count(outside.err, "--fix-library: ") == 1);
    const auto tree = neura::cli::standard_library(executable).parent_path();
    if (fs::exists(tree / ".git")) {
        fs::current_path(tree);
        const auto inside = run({"check", "--fix", "--fix-library", "--dry-run", (tree / "stdlib/std/app.nra").string()},
                                neura::cli::check);
        CHECK(inside.status == 0 && count(inside.err, "--fix-library") == 0);
        CHECK(inside.out.ends_with("0 files refused, 0 rounds\n"));
    }
    fs::current_path(previous);
    return failures;
}

// The line endings of a file that check --fix writes (W08): spans count the
// text with each CR LF as one LF, and the edits are applied to the file's own
// bytes, so every byte they do not replace is kept. A replacement that holds a
// line break takes the ending of the line the edit starts in. The fixture bytes
// are written here: a file in the repository would be converted by Git.
int endings_suite(const fs::path& directory) {
    neura::set_lowering_probe_for_testing(probe);
    const auto previous = fs::current_path();
    fs::current_path(directory);
    const std::string bom = "\xEF\xBB\xBF";
    const auto fix = [&](const std::string& name, const std::string& before) {
        write(directory / name, before);
        const auto result = run({"check", "--fix", name}, neura::cli::check);
        return std::pair{result, read(directory / name)};
    };

    // The lexer's E0101 (a no-break space) and the parser's E0201 (a missing ';').
    const auto fixed = [](std::string_view ending) {
        std::string text;
        for (const auto line : {"let a = 1;", "let b = 2;", "let c = a  + b;"}) text += std::string(line) + std::string(ending);
        return text;
    };
    const auto broken = [](std::string_view first, std::string_view second, std::string_view third) {
        return "let a = 1" + std::string(first) + "let b = 2" + std::string(second) +
               "let c = a  +\xc2\xa0" "b;" + std::string(third);
    };
    {
        const auto [crlf, text] = fix("crlf.nra", broken("\r\n", "\r\n", "\r\n"));
        CHECK(crlf.status == 0);
        CHECK(text == fixed("\r\n"));
    }
    {
        // Mixed endings: each line keeps its own, and a last line without one has none.
        const auto [mixed, text] = fix("mixed.nra", broken("\n", "\r\n", ""));
        CHECK(mixed.status == 0);
        CHECK(text == "let a = 1;\nlet b = 2;\r\nlet c = a  + b;");
    }
    {
        // A byte order mark and CR LF.
        const auto [marked, text] = fix("marked.nra", bom + broken("\r\n", "\r\n", "\r\n"));
        CHECK(marked.status == 0);
        CHECK(text == bom + fixed("\r\n"));
    }
    {
        // A lone CR ends a line for the lexer and is a byte like any other for the fix: the fix
        // goes after `y`, and the CR stays where it was.
        const auto [lone, text] = fix("lone.nra", "let a = 1\r\n// x\ry\nlet b = 2;\r\n");
        CHECK(lone.status == 1);
        CHECK(text == "let a = 1;\r\n// x\ry;\nlet b = 2;\r\n");
    }
    {
        // The dry run reports what the LF file would give and writes nothing.
        const auto before = broken("\r\n", "\r\n", "\r\n");
        write(directory / "dry.nra", before);
        const auto crlf = run({"check", "--fix", "--dry-run", "dry.nra"}, neura::cli::check);
        write(directory / "dry-lf.nra", broken("\n", "\n", "\n"));
        const auto lf = run({"check", "--fix", "--dry-run", "dry-lf.nra"}, neura::cli::check);
        CHECK(read(directory / "dry.nra") == before);
        CHECK(crlf.status == 0 && crlf.out.find("edit E0101 dry.nra:3:13 32+2") != std::string::npos);
        CHECK(!lf.out.empty() && count(crlf.out, "edit ") == count(lf.out, "edit "));
    }
    {
        // A replacement with a line break takes the ending of the line it goes after.
        const std::string head = "let current_value = 1;\nlet breaking_value = 1;\r\n";
        const auto [crlf, text] = fix("insert-crlf.nra", head + "let x = breaking_value;\r\nlet y = 1;\r\n");
        CHECK(crlf.status == 0);
        CHECK(text == head + "let x = current_value\r\n;\r\nlet y = 1;\r\n");
        const auto [lf, lf_text] = fix("insert-lf.nra", head + "let x = breaking_value;\nlet y = 1;\r\n");
        CHECK(lf.status == 0);
        CHECK(lf_text == head + "let x = current_value\n;\nlet y = 1;\r\n");
        // An edit that starts a line goes after the line before it.
        const auto [first, first_text] = fix("insert-first.nra", "let current_value = 1;\r\nlet breaking_value = 1;\n"
                                                               "breaking_value;\nlet y = 1;\r\n");
        CHECK(first.status == 0);
        CHECK(first_text == "let current_value = 1;\r\nlet breaking_value = 1;\ncurrent_value\n;\nlet y = 1;\r\n");
        const auto [last, last_text] = fix("insert-last.nra", head + "let x = breaking_value;");
        CHECK(last.status == 0);
        CHECK(last_text == head + "let x = current_value\r\n;");
    }
    {
        // A file with no fix is not written: same bytes, same modification time.
        const std::string clean = bom + "let a = 1;\r\nlet b = 2;\n";
        const auto file = directory / "clean.nra";
        write(file, clean);
        fs::last_write_time(file, fs::file_time_type::clock::now() - std::chrono::hours(48));
        const auto old = fs::last_write_time(file);
        const auto result = run({"check", "--fix", "clean.nra"}, neura::cli::check);
        CHECK(result.status == 0);
        CHECK(read(file) == clean);
        CHECK(fs::last_write_time(file) == old);
        // A file with a fix is, while its neighbour is not.
        write(directory / "other.nra", "let z = 1\r\n");
        const auto both = run({"check", "--fix", "clean.nra", "other.nra"}, neura::cli::check);
        (void)both;
        CHECK(fs::last_write_time(file) == old);
    }
    // A fragment on standard input.
    {
        const auto crlf = run({"check", "--fix", "--syntax-only", "--stdin-filepath", "doc.nra"}, neura::cli::check,
                              bom + "let a = 1\r\nlet b = 2\nlet c = 3\r\n");
        CHECK(crlf.status == 0);
        CHECK(crlf.out == bom + "let a = 1;\r\nlet b = 2;\nlet c = 3;\r\n");
        const auto clean = run({"check", "--fix", "--syntax-only", "--stdin-filepath", "doc.nra"}, neura::cli::check,
                               "let a = 1;\r\n");
        CHECK(clean.out == "let a = 1;\r\n");
    }
    neura::set_lowering_probe_for_testing(nullptr);
    fs::current_path(previous);
    return failures;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: neura_fix_tests <retired|choose|library|report|options|endings>\n";
        return 2;
    }
    const std::string_view suite = argv[1];
    const auto directory = fs::temp_directory_path() / ("neura-fix-tests-" + std::string(suite));
    fs::remove_all(directory);
    fs::create_directories(directory);
    int result;
    const auto library = neura::cli::standard_library(neura::tool::executable_path(argv[0]));
    if (suite == "retired") result = retired_suite(fs::canonical(directory), library);
    else if (suite == "choose") result = choose_suite();
    else if (suite == "library") result = library_suite(fs::canonical(directory));
    else if (suite == "report") result = report_suite();
    else if (suite == "endings") result = endings_suite(fs::canonical(directory));
    else if (suite == "options") result = options_suite(fs::canonical(directory), neura::tool::executable_path(argv[0]));
    else {
        std::cerr << "unknown suite " << suite << '\n';
        return 2;
    }
    fs::remove_all(directory);
    if (result == 0) std::cout << "ok " << suite << '\n';
    return result == 0 ? 0 : 1;
}
