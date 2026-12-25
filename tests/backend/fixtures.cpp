#include "fixtures.hpp"

#include "assembler.hpp"
#include "backend/converter.hpp"
#include "decompiler/assembly.hpp"
#include "lift/hints.hpp"
#include "nvm/tier1.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <iostream>
#include <thread>
#include <utility>

#if defined(__unix__) || defined(__APPLE__)
#include <pthread.h>
#elif defined(_WIN32)
#include "platform/windows.hpp"

#include <process.h>
#endif

namespace neura::testing {

using namespace nvr;
using nvr::TypeKind;

fs::path backend_dir(const Environment& environment) {
    return environment.source_dir / "tests" / "backend";
}

fs::path program_path(const Environment& environment, std::string_view name) {
    return backend_dir(environment) / "programs" / (std::string(name) + ".nra");
}

namespace {

Exit return_exit(Value value) {
    Exit exit;
    exit.kind = ExitKind::Return;
    exit.arguments = {value};
    return exit;
}

Exit trap_exit(std::uint32_t reason) {
    Exit exit;
    exit.kind = ExitKind::Trap;
    exit.reason = reason;
    return exit;
}

Exit state_exit(StateOp operation, std::uint32_t immediate, std::vector<Value> arguments, std::uint32_t result,
                std::uint32_t resume) {
    Exit exit;
    exit.kind = ExitKind::State;
    exit.operation = operation;
    exit.immediate = immediate;
    exit.arguments = std::move(arguments);
    exit.result_slot = result;
    exit.resume = resume;
    return exit;
}

Block block(std::vector<Exit> exits, std::uint32_t graph = 0, std::vector<Value> inputs = {},
            std::uint32_t selector = 0) {
    Block result;
    result.graph = graph;
    result.inputs = std::move(inputs);
    result.selector_start = selector;
    result.exits = std::move(exits);
    return result;
}

} // namespace

Image hello_model() {
    Image image;
    image.types = {{TypeKind::Void}, {TypeKind::Bool}, {TypeKind::Signed, 32},
                   {TypeKind::Text}, {TypeKind::Array, 0, 3}, {TypeKind::Unsigned, 32}};
    image.constants = {{2, {0, 0, 0, 0}}, {3, {'h', 'i'}}};
    image.graphs = {Graph{}};
    image.imports = {{"neura.console.write_line", 1, {3}, 0, 5}};
    Exit host;
    host.kind = ExitKind::Host;
    host.target = 0;
    host.arguments = {{ValueKind::Constant, 3, 1}};
    host.result_slot = absent;
    host.resume = 1;
    host.error_slot = 1;
    host.error_resume = 2;
    Function function;
    function.parameter_count = 1;
    function.result_type = 2;
    function.frame_types = {4, 5};
    function.blocks = {block({host}), block({return_exit({ValueKind::Constant, 2, 0})}), block({trap_exit(3)})};
    image.functions = {function};
    image.entry = 0;
    return image;
}

// Types: 0 void, 1 bool, 2 int32, 3 text, 4 text[], 5 object of layout 0.
// Constants: 0 bool true, 1 int32 7. Global 0: int32 initialized to 7.
// Graph 0 is empty. Graph 1 is the ReLU conjunction of two lanes. Graph 2
// passes its single input lane through as the selector.
// Function 1 returns the conjunction of its two Boolean parameters.
// Function 0 calls it with true, true; traps with reason 3 when the result
// is false; then allocates an object, copies the global into its field,
// reads the field back, and returns it.
Image logic_model() {
    Image image;
    image.types = {{TypeKind::Void}, {TypeKind::Bool}, {TypeKind::Signed, 32},
                   {TypeKind::Text}, {TypeKind::Array, 0, 3}, {TypeKind::Object, 0, 0}};
    image.constants = {{1, {1}}, {2, {7, 0, 0, 0}}};
    image.layouts = {{absent, {2}}};
    image.globals = {{2, 1}};
    Graph conjunction;
    conjunction.input_lanes = 2;
    conjunction.nodes = {{Activation::Relu, -1, {{0, 1}, {1, 1}}}};
    conjunction.outputs = {2};
    Graph pass;
    pass.input_lanes = 1;
    pass.outputs = {0};
    image.graphs = {Graph{}, conjunction, pass};

    Function both;
    both.parameter_count = 2;
    both.result_type = 1;
    both.frame_types = {1, 1};
    both.blocks = {block({return_exit({ValueKind::Lanes, 1, 0})}, 1,
                         {{ValueKind::Slot, 1, 0}, {ValueKind::Slot, 1, 1}})};

    Function entry;
    entry.parameter_count = 1;
    entry.result_type = 2;
    entry.frame_types = {4, 1, 5, 2};
    Exit call;
    call.kind = ExitKind::Call;
    call.target = 1;
    call.arguments = {{ValueKind::Constant, 1, 0}, {ValueKind::Constant, 1, 0}};
    call.result_slot = 1;
    call.resume = 1;
    Exit go_on;
    go_on.kind = ExitKind::Continue;
    go_on.resume = 2;
    entry.blocks = {
        block({call}),
        block({trap_exit(3), go_on}, 2, {{ValueKind::Slot, 1, 1}}, 0),
        block({state_exit(StateOp::AllocateObject, 0, {}, 2, 3)}),
        block({state_exit(StateOp::ReadGlobal, 0, {}, 3, 4)}),
        block({state_exit(StateOp::WriteField, 0, {{ValueKind::Slot, 5, 2}, {ValueKind::Slot, 2, 3}}, absent, 5)}),
        block({state_exit(StateOp::ReadField, 0, {{ValueKind::Slot, 5, 2}}, 3, 6)}),
        block({return_exit({ValueKind::Slot, 2, 3})}),
    };
    image.functions = {entry, both};
    image.entry = 0;
    image.source_map = std::vector<SourceLocation>{{0, 0, "fixture.nra", 1, 1}, {0, 6, "fixture.nra", 7, 3}};
    return image;
}

// Types: 0 void, 1 bool, 2 int32, 3 text, 4 text[], 5 List<int32>, 6 uint64.
Image version_model() {
    Image image;
    image.minor_version = 1;
    image.types = {{TypeKind::Void}, {TypeKind::Bool}, {TypeKind::Signed, 32}, {TypeKind::Text},
                   {TypeKind::Array, 0, 3}, {TypeKind::List, 0, 2}, {TypeKind::Unsigned, 64}};
    image.graphs = {Graph{}};
    Function entry;
    entry.parameter_count = 1;
    entry.result_type = 2;
    entry.frame_types = {4, 5, 6};
    entry.blocks = {
        block({state_exit(StateOp::AllocateCollection, 5, {}, 1, 1)}),
        block({state_exit(StateOp::ReadVersion, 0, {{ValueKind::Slot, 5, 1}}, 2, 2)}),
        block({trap_exit(5)}),
    };
    image.functions = {entry};
    return image;
}

std::vector<std::uint8_t> version_bytes(std::uint16_t minor) {
    using namespace nvr_bytes;
    Out functions;
    functions.u32(1);
    functions.u32(1).u32(2);
    functions.u32(3).u32(4).u32(5).u32(6);
    functions.u32(3);
    // Block 0: allocate an int32 list (type 5) into slot 1, resume 1.
    functions.u32(0).u32(0).u32(0).u32(1);
    functions.u8(3).u32(0).u8(7).u32(5).u32(0).u32(1).u32(1);
    // Block 1: read the version of slot 1 into slot 2, resume 2.
    functions.u32(0).u32(0).u32(0).u32(1);
    functions.u8(3).u32(0).u8(14).u32(0).raw(vector_of({nvr_bytes::value(0, 5, 1)})).u32(2).u32(2);
    // Block 2: trap with reason 5.
    functions.u32(0).u32(0).u32(0).u32(1);
    functions.u8(5).u32(0).u32(5);

    Out graphs;
    graphs.u32(1).u32(0).u32(0).u32(0);
    Out types;
    types.u32(7).u8(0).u8(1).u8(3).u8(32).u8(4).u8(7).u32(3).u8(8).u32(2).u8(2).u8(64);
    Header header;
    header.minor = minor;
    return assemble({
        {"CONS", 1, Out().u32(0).bytes}, {"FUNC", 1, functions.bytes}, {"GLOB", 1, Out().u32(0).bytes},
        {"GRPH", 1, graphs.bytes},       {"IMPT", 1, Out().u32(0).bytes}, {"LAYO", 1, Out().u32(0).bytes},
        {"META", 1, Out().u32(0).bytes}, {"TYPE", 1, types.bytes},
    }, header);
}

std::vector<std::uint8_t> logic_bytes() {
    using namespace nvr_bytes;
    constexpr std::uint32_t none = 0xffffffffU;
    auto value = [](std::uint8_t kind, std::uint32_t type, std::uint32_t index) {
        return nvr_bytes::value(kind, type, index);
    };

    Out constants;
    constants.u32(2);
    constants.u32(1).u32(1).u8(1);
    constants.u32(2).u32(4).u8(7).u8(0).u8(0).u8(0);

    Out functions;
    functions.u32(2);
    // Function 0.
    functions.u32(1).u32(2);
    functions.u32(4).u32(4).u32(1).u32(5).u32(2);
    functions.u32(7);
    // Block 0: call function 1 with true, true into slot 1, resume 1.
    functions.u32(0).u32(0).u32(0).u32(1);
    functions.u8(1).u32(0).u32(1).raw(vector_of({value(1, 1, 0), value(1, 1, 0)})).u32(1).u32(1);
    // Block 1: graph 2 reads slot 1; exit 0 traps, exit 1 continues to 2.
    functions.u32(2).raw(vector_of({value(0, 1, 1)})).u32(0).u32(2);
    functions.u8(5).u32(0).u32(3);
    functions.u8(0).u32(0).u32(2);
    // Block 2: allocate layout 0 into slot 2.
    functions.u32(0).u32(0).u32(0).u32(1);
    functions.u8(3).u32(0).u8(0).u32(0).u32(0).u32(2).u32(3);
    // Block 3: read global 0 into slot 3.
    functions.u32(0).u32(0).u32(0).u32(1);
    functions.u8(3).u32(0).u8(5).u32(0).u32(0).u32(3).u32(4);
    // Block 4: write field 0 of slot 2 from slot 3.
    functions.u32(0).u32(0).u32(0).u32(1);
    functions.u8(3).u32(0).u8(3).u32(0).raw(vector_of({value(0, 5, 2), value(0, 2, 3)})).u32(none).u32(5);
    // Block 5: read field 0 of slot 2 into slot 3.
    functions.u32(0).u32(0).u32(0).u32(1);
    functions.u8(3).u32(0).u8(2).u32(0).raw(vector_of({value(0, 5, 2)})).u32(3).u32(6);
    // Block 6: return slot 3.
    functions.u32(0).u32(0).u32(0).u32(1);
    functions.u8(2).u32(0).raw(value(0, 2, 3));
    // Function 1: both(bool, bool) -> bool.
    functions.u32(2).u32(1);
    functions.u32(2).u32(1).u32(1);
    functions.u32(1);
    functions.u32(1).raw(vector_of({value(0, 1, 0), value(0, 1, 1)})).u32(0).u32(1);
    functions.u8(2).u32(0).raw(value(2, 1, 0));

    Out globals;
    globals.u32(1).u32(2).u32(1);

    Out graphs;
    graphs.u32(3);
    graphs.u32(0).u32(0).u32(0);
    graphs.u32(2).u32(1).u8(1).i64(-1).u32(2).u32(0).i64(1).u32(1).i64(1).u32(1).u32(2);
    graphs.u32(1).u32(0).u32(1).u32(0);

    Out imports;
    imports.u32(0);

    Out layouts;
    layouts.u32(1).u32(none).u32(1).u32(2);

    Out meta;
    meta.u32(0);

    Out source_map;
    source_map.u32(2);
    source_map.u32(0).u32(0).text("fixture.nra").u32(1).u32(1);
    source_map.u32(0).u32(6).text("fixture.nra").u32(7).u32(3);

    Out types;
    types.u32(6).u8(0).u8(1).u8(3).u8(32).u8(4).u8(7).u32(3).u8(6).u32(0);

    return assemble({
        {"CONS", 1, constants.bytes}, {"FUNC", 1, functions.bytes}, {"GLOB", 1, globals.bytes},
        {"GRPH", 1, graphs.bytes},    {"IMPT", 1, imports.bytes},   {"LAYO", 1, layouts.bytes},
        {"META", 1, meta.bytes},      {"SMAP", 0, source_map.bytes}, {"TYPE", 1, types.bytes},
    });
}

namespace {

// Assembles tests/backend/tier/<name>.nvra and attaches the lift hints of its
// compare, increment and add graphs.
nvr::Image hinted_image(const Environment& environment, const char* name) {
    std::ifstream file(backend_dir(environment) / "tier" / name);
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    auto image = decompiler::assemble(text);
    // The blocks with graphs would stay on tier 0 without LIFT hints (a search
    // for checked 64-bit arithmetic is out of reach of a test's thresholds),
    // and then tiers 2 and 3 would never see the multi-word calls. The
    // hand-written graphs are the compiler's graphs for add, compare and
    // increment, so a program compiled from the same operations supplies the
    // forms, re-keyed to this image's blocks by the graph each block uses.
    const auto twin = nvr::load(nvr::encode(backend::build(
        lower_files({backend_dir(environment) / "tier" / "multi-result-forms.nra"},
                    {backend_dir(environment) / "tier"}),
        backend::BuildOptions{.optimize = false}).image));
    const auto forms = lift::decode_hints(twin);
    std::vector<lift::BlockHint> hints;
    for (const auto& [key, form] : forms) {
        const auto& source = twin.graphs[twin.functions[key.first].blocks[key.second].graph];
        for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
            for (std::uint32_t b = 0; b < image.functions[f].blocks.size(); ++b) {
                const auto& graph = image.graphs[image.functions[f].blocks[b].graph];
                if (!graph.nodes.empty() && graph == source) hints.push_back({f, b, *form});
            }
        }
    }
    image.other_sections.push_back(lift::encode_hints(std::move(hints)));
    return image;
}

} // namespace

nvr::Image multi_result_image(const Environment& environment) {
    return hinted_image(environment, "multi-result.nvra");
}

nvr::Image aggregate_image(const Environment& environment) {
    return hinted_image(environment, "aggregates.nvra");
}

nvr::Image region_image(const Environment& environment) {
    return hinted_image(environment, "region-storage.nvra");
}

nvr::Image region_tiers_image(const Environment& environment) {
    return hinted_image(environment, "region-tiers.nvra");
}

nvr::Image region_tasks_image(const Environment& environment, bool token_variant) {
    std::ifstream file(backend_dir(environment) / "tier" / (token_variant ? "region-tasks-token.nvra" : "region-tasks.nvra"));
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    return decompiler::assemble(text);
}

nvr::Image aggregate_cells_image(const Environment& environment) {
    std::ifstream file(backend_dir(environment) / "tier" / "aggregate-cells.nvra");
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    return decompiler::assemble(text);
}

nvr::Image uninitialized_field_image(const Environment& environment) {
    std::ifstream file(backend_dir(environment) / "traps" / "uninitialized-field.nvra");
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    return decompiler::assemble(text);
}

namespace {

// The numbers of one each_at_once call, taken in turn by its threads.
struct Shared {
    std::size_t count;
    const std::function<void(std::size_t)>& work;
    std::vector<std::exception_ptr> failures;
    std::atomic<std::size_t> next = 0;

    void run() {
        for (auto i = next++; i < count; i = next++) {
            try {
                work(i);
            } catch (...) {
                failures[i] = std::current_exception();
            }
        }
    }
};

} // namespace

void each_at_once(std::size_t count, const std::function<void(std::size_t)>& work) {
    Shared shared{count, work, std::vector<std::exception_ptr>(count)};
    const auto helpers = std::min<std::size_t>({3, count, std::max(1U, std::thread::hardware_concurrency()) - 1});
    // The size main.cpp gives the suite's own thread: reserved, not committed.
    constexpr std::size_t stack_bytes = std::size_t{1} << 30;
#if defined(__unix__) || defined(__APPLE__)
    std::vector<pthread_t> threads;
    pthread_attr_t attributes;
    if (pthread_attr_init(&attributes) == 0) {
        pthread_attr_setstacksize(&attributes, stack_bytes);
        for (std::size_t i = 0; i < helpers; ++i) {
            pthread_t thread;
            const auto run = [](void* raw) -> void* {
                static_cast<Shared*>(raw)->run();
                return nullptr;
            };
            if (pthread_create(&thread, &attributes, run, &shared) == 0) threads.push_back(thread);
        }
        pthread_attr_destroy(&attributes);
    }
    shared.run();
    for (const auto thread : threads) pthread_join(thread, nullptr);
#elif defined(_WIN32)
    std::vector<HANDLE> threads;
    for (std::size_t i = 0; i < helpers; ++i) {
        const auto run = [](void* raw) -> unsigned {
            static_cast<Shared*>(raw)->run();
            return 0;
        };
        const auto thread = _beginthreadex(nullptr, static_cast<unsigned>(stack_bytes), run, &shared,
                                           STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        if (thread != 0) threads.push_back(reinterpret_cast<HANDLE>(thread));
    }
    shared.run();
    for (const auto thread : threads) {
        WaitForSingleObject(thread, INFINITE);
        CloseHandle(thread);
    }
#else
    shared.run();
#endif
    for (const auto& failure : shared.failures) {
        if (failure) std::rethrow_exception(failure);
    }
}

const std::vector<CorpusImage>& image_corpus(const Environment& environment) {
    static std::vector<CorpusImage> corpus;
    if (!corpus.empty()) {
        return corpus;
    }
    using Clock = std::chrono::steady_clock;
    const bool profile = std::getenv("NEURA_DECOMPILER_CORPUS_PROFILE") != nullptr;
    const auto now = [profile] { return profile ? Clock::now() : Clock::time_point{}; };
    const auto started = now();
    std::atomic<Clock::rep> lowering = 0;
    struct Program {
        std::string label;
        std::vector<fs::path> files;
        std::vector<fs::path> roots;
    };
    std::vector<Program> programs;
    const auto backend = backend_dir(environment);
    for (const auto* directory : {"programs", "traps", "arguments"}) {
        for (const auto& entry : fs::directory_iterator(backend / directory)) {
            if (entry.path().extension() == ".nra") {
                programs.push_back({std::string(directory) + "/" + entry.path().filename().string(), {entry.path()}, {}});
            }
        }
    }
    for (const auto* fixture : {"arithmetic", "both", "shared-multiplier", "structures", "floats", "generics",
                                 "enum-spine"}) {
        programs.push_back({std::string("fixtures/") + fixture, {backend / "fixtures" / (std::string(fixture) + ".nra")}, {}});
    }
    programs.push_back({"initialization", {backend / "initialization" / "main.nra"}, {}});
    const auto examples = environment.examples();
    const std::vector<fs::path> roots{examples / "guide", examples / "types", examples / "testing"};
    for (const auto* driver : {"core", "overlay", "classes", "collections", "polymorphism"}) {
        programs.push_back({std::string("examples/") + driver, {backend / "examples" / (std::string(driver) + "-driver.nra")}, roots});
    }
    programs.push_back({"examples/hello-world", {examples / "hello-world" / "hello-world.nra"}, {}});
    programs.push_back({"examples/module-interface", {examples / "modules" / "module-interface.nra"}, {}});
    programs.push_back({"examples/multi-file", {examples / "modules" / "multi-file" / "main.nra"},
                        {examples / "modules" / "multi-file"}});
    std::sort(programs.begin(), programs.end(), [](const Program& a, const Program& b) { return a.label < b.label; });
    std::vector<std::array<CorpusImage, 4>> built(programs.size());
    each_at_once(programs.size(), [&](std::size_t index) {
        const auto& program = programs[index];
        auto roots = program.roots;
        for (const auto& file : program.files) {
            roots.push_back(file.parent_path());
        }
        const auto lower_started = now();
        auto lowered = lower_files(program.files, roots);
        lowering += (now() - lower_started).count();
        auto image = built[index].begin();
        for (const bool optimize : {true, false}) {
            backend::BuildOptions options;
            options.optimize = optimize;
            // Preparation changes the program, so the first variant takes a
            // copy. With and without a source map only the conversion differs.
            auto prepared = optimize ? lowered : std::move(lowered);
            backend::prepare_for_conversion(prepared, options);
            for (const bool source_map : {true, false}) {
                options.source_map = source_map;
                const auto conversion = backend::convert_prepared(prepared, options);
                *image++ = {program.label + (optimize ? "" : " unoptimized") + (source_map ? "" : " no-map"),
                            nvr::encode(conversion.image), true, optimize, source_map};
            }
        }
    });
    for (auto& images : built) {
        for (auto& image : images) corpus.push_back(std::move(image));
    }
    corpus.push_back({"fixture hello", nvr_bytes::assemble(nvr_bytes::hello_sections()), false, false, false});
    corpus.push_back({"fixture logic", logic_bytes(), false, false, true});
    corpus.push_back({"fixture version", version_bytes(1), false, false, false});
    auto extra = nvr_bytes::hello_sections();
    extra.push_back({"XTRA", 0, {1, 2, 3}});
    corpus.push_back({"fixture with an unknown optional section", nvr_bytes::assemble(extra), false, false, false});
    if (profile) {
        const auto ms = [](Clock::duration elapsed) {
            return std::chrono::duration<double, std::milli>(elapsed).count();
        };
        std::cout << "  image-corpus programs=" << programs.size() << " images=" << corpus.size()
                  << " lowering_ms=" << ms(Clock::duration(lowering)) << " preparation_ms=" << ms(now() - started) << '\n';
    }
    return corpus;
}

std::size_t corpus_stride() {
    const char* setting = std::getenv("NEURA_TEST_CORPUS_STRIDE");
    if (!setting) {
        return 1;
    }
    const auto stride = static_cast<std::size_t>(std::strtoull(setting, nullptr, 10));
    check(stride >= 1 && stride <= 16, "NEURA_TEST_CORPUS_STRIDE must be a number from 1 to 16");
    return stride;
}

const std::vector<CorpusImage>& sampled_image_corpus(const Environment& environment) {
    const auto& corpus = image_corpus(environment);
    const auto stride = corpus_stride();
    if (stride == 1) {
        return corpus;
    }
    static std::vector<CorpusImage> sampled;
    if (sampled.empty()) {
        std::size_t compiled = 0;
        for (const auto& item : corpus) {
            if (!item.compiled || compiled++ % stride == 0) {
                sampled.push_back(item);
            }
        }
    }
    return sampled;
}

CapturingConsole::CapturingConsole(std::optional<std::size_t> capacity)
    : sink_(capacity ? nvm::StringSink(*capacity) : nvm::StringSink()), console_(sink_) {}

const nvm::HostSignature& CapturingConsole::signature() const { return console_.signature(); }

nvm::HostCompletion CapturingConsole::invoke(const nvm::HostRequest& request) {
    requests.push_back(request);
    requests.back().callbacks = nullptr;
    return console_.invoke(request);
}

Captured run_captured(const nvr::Image& image, nvm::RunLimits limits, std::optional<std::size_t> capacity,
                      const std::vector<std::string>& arguments) {
    CapturingConsole console(capacity);
    nvm::HostRegistry registry;
    registry.add(console);
    const auto bindings = nvm::bind(image, registry);
    Captured captured;
    captured.result = nvm::run(image, bindings, arguments, limits);
    captured.output = console.output();
    captured.requests = std::move(console.requests);
    return captured;
}

nvr::Image build_program(const std::vector<fs::path>& files, const std::vector<fs::path>& roots, bool optimize) {
    backend::BuildOptions options;
    options.optimize = optimize;
    auto image = backend::build(lower_files(files, roots), options).image;
    // Every image a test runs goes through the encoder and the loader first.
    return nvr::load(nvr::encode(image));
}

void at_every_tier(const nvr::Image& image, nvm::RunLimits limits,
                   const std::function<void(const nvm::RunLimits&, const std::string&)>& run) {
    limits.tier = 0;
    limits.tier_cache = nullptr;
    run(limits, "tier 0");
    for (const std::uint8_t tier : {std::uint8_t{1}, std::uint8_t{2}}) {
        nvm::TierCache cache(image, {});
        limits.tier = tier;
        limits.tier_cache = &cache;
        run(limits, "tier " + std::to_string(tier));
    }
    nvm::TierOptions options;
    options.hint_after = options.search_after = options.region_after = options.native_after = 1;
    options.programs = nvm::TierOptions::Programs::On;
    options.tier3 = nvm::TierOptions::Tier3::Native;
    nvm::TierCache cache(image, options);
    limits.tier = 2;
    limits.tier_cache = &cache;
    run(limits, "tier 3 machine code");
}

std::string describe_trap(const nvm::RunResult& result, const nvr::Image& image) {
    return result.completed ? "completed with status " + std::to_string(result.status)
                            : nvm::describe(result.trap, image);
}

} // namespace neura::testing
