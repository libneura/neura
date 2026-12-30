// The kernels native code calls directly (Op::PureKernel; docs/runtime/NVM.md,
// "Tier 3's direct kernel calls"), on machine code and on the IR interpreter,
// against tier 0: every kernel the table admits with edge arguments, from an
// image built by hand; tests/backend/tier3/kernels.nra with texts of the
// lengths where the step charges and the kernels change, one text passed
// twice, more live values than registers and a kernel that traps, at every
// step limit and heap limit, with tasks, a request clock, slices and each
// variant of the code; and the corruptions of the IR that the verifier
// rejects. Part of the `tier3` suite (backend-tier3).
#include "graph_test_support.hpp"

#include "jit/tier3_native.hpp"
#include "lift/lowered_block.hpp"
#include "nvm/tier1.hpp"
#include "nvm/tier2.hpp"
#include "nvm/tier3.hpp"
#include "nvm/tier3_kernels.hpp"
#include "nvm/tier3_passes.hpp"
#include "nvm/trace.hpp"
#include "nvm/trace_file.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cfenv>
#include <compare>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>

namespace neura::testing {
namespace {

namespace t3 = nvm::tier3;
using Tier3 = nvm::TierOptions::Tier3;
using Arguments = std::vector<std::string>;
using Adjust = std::function<void(nvm::RunLimits&)>;
using nvr::ValueKind;

nvm::TierOptions kernel_options(Tier3 mode) {
    nvm::TierOptions options;
    options.hint_after = 1;
    options.search_after = 1;
    options.minimum_proof_work = std::uint64_t{1} << 30;
    options.region_after = 1;
    options.programs = nvm::TierOptions::Programs::On;
    options.tier3 = mode;
    options.native_after = 1;
    options.record_statistics = true;
    return options;
}

// For a cache that keeps the programs of every case of one part of every_kernel().
nvm::TierOptions every_kernel_options(Tier3 mode) {
    auto options = kernel_options(mode);
    options.native_code_bytes = std::uint64_t{256} << 20;
    return options;
}

nvm::RunLimits kernel_limits(nvm::TierCache* cache) {
    nvm::RunLimits limits;
    limits.max_steps = 20'000'000;
    limits.tier = cache ? 2 : 0;
    limits.tier_cache = cache;
    return limits;
}

// Whether a run stays in machine code: not under the region check, which
// looks at every activation's end, or beside the shadow oracle.
bool machine_code_runs() {
    return nvm::tier_ceiling() >= 2 && jit::native::supported() && !nvm::tier_check_enabled() &&
           !nvm::tier_shadow_enabled();
}

std::string named(const Arguments& arguments) {
    std::string label;
    for (const auto& argument : arguments) {
        label += (label.empty() ? "" : " ") + (argument.size() <= 24 ? argument : std::to_string(argument.size()) + " bytes");
    }
    return label;
}

// One image with a cache for the machine code and one for the interpreter.
struct Kernels {
    const nvr::Image& image;
    nvm::TierCache machine{image, kernel_options(Tier3::Native)};
    nvm::TierCache interpreter{image, kernel_options(Tier3::Interp)};

    Captured compare(const std::string& label, const Arguments& arguments, const Adjust& adjust = {}) {
        const auto run = [&](nvm::TierCache* cache) {
            auto limits = kernel_limits(cache);
            if (adjust) adjust(limits);
            return run_captured(image, limits, std::nullopt, arguments);
        };
        auto expected = run(nullptr);
        for (auto* cache : {&machine, &interpreter}) {
            const auto name = label + (cache == &machine ? ", machine code" : ", IR interpreter");
            const auto actual = run(cache);
            check_same_run(actual.result, expected.result, name);
            check_equal(describe_trap(actual.result, image), describe_trap(expected.result, image), name + ": the ending");
            check_equal(actual.result.peak_heap_cells, expected.result.peak_heap_cells, name + ": peak cells");
            check_equal(actual.output, expected.output, name + ": output");
        }
        return expected;
    }
};

nvr::Image kernels_image(const Environment& environment) {
    return build_program({backend_dir(environment) / "tier3" / "kernels.nra"});
}

// A text of `length` bytes that does not repeat within 26.
std::string letters(std::size_t length, char last = 0) {
    std::string text;
    for (std::size_t i = 0; i < length; ++i) text += static_cast<char>('a' + (i * 7 + i / 26) % 26);
    if (last != 0 && !text.empty()) text.back() = last;
    return text;
}

// Texts where a charge steps (each 16 or 64 bytes), where a kernel goes from
// bytes to vectors, and with bytes above 0x7f, which order as unsigned.
std::vector<Arguments> text_pairs() {
    std::vector<Arguments> pairs{{"", ""}, {"", "a"}, {"a", ""}, {"a", "a"}, {"a", "b"}, {"ab", "abc"}, {"caf\xc3\xa9", "caf\x7f"}};
    for (const std::size_t length : {7, 8, 15, 16, 17, 63, 64, 65, 128}) {
        pairs.push_back({letters(length), letters(length)});
        pairs.push_back({letters(length), letters(length, '~')});
        pairs.push_back({letters(length + 3), letters(length)});
        pairs.push_back({letters(length), letters(length).substr(length / 2)});
    }
    pairs.push_back({letters(5000), letters(5000, '~')});
    pairs.push_back({letters(5000), letters(5000).substr(4900)});
    return pairs;
}

// --- Every kernel, from an image built by hand -------------------------------

// The kernels native code calls directly. A kernel joins or leaves this list
// by its row in the kernel table: docs/runtime/NVM.md names them.
const std::set<std::string> admitted{
    "neura.encoding.utf8_scalar_count", "neura.hash.string", "neura.hash.combine", "neura.hash.spread",
    "neura.hash.i64", "neura.hash.u64", "neura.hash.f64", "neura.integer.parse_i64", "neura.integer.parse_u64", "neura.math.sqrt", "neura.math.cbrt", "neura.math.hypot",
    "neura.math.exp", "neura.math.expm1", "neura.math.log", "neura.math.log1p", "neura.math.log10", "neura.math.log2",
    "neura.math.pow", "neura.math.sin", "neura.math.cos", "neura.math.tan", "neura.math.asin", "neura.math.acos",
    "neura.math.atan", "neura.math.atan2", "neura.math.sinh", "neura.math.cosh", "neura.math.tanh",
    "neura.math.to_radians", "neura.math.to_degrees", "neura.text.index_of", "neura.text.last_index_of",
    "neura.text.contains", "neura.text.starts_with", "neura.text.ends_with", "neura.text.compare", "neura.text.count",
    "neura.text.space_prefix_length", "neura.text.space_suffix_start", "neura.text.blank_prefix_length",
    "neura.text.blank_suffix_start"};

// The types of the hand-built image: a kernel's kinds, in this order, after void.
constexpr kernels::Kind scalar_kinds[] = {kernels::Kind::Text, kernels::Kind::I32, kernels::Kind::U32, kernels::Kind::I64,
                                          kernels::Kind::U64, kernels::Kind::F64, kernels::Kind::Bool};

std::uint32_t type_of(kernels::Kind kind) {
    for (std::uint32_t i = 0; i < std::size(scalar_kinds); ++i) {
        if (scalar_kinds[i] == kind) return i + 1;
    }
    check(false, "a kind the hand-built image has a type for");
    return 0;
}

std::vector<std::uint8_t> le_bytes(std::uint64_t bits, unsigned bytes) {
    std::vector<std::uint8_t> out;
    for (unsigned i = 0; i < bytes; ++i) out.push_back(static_cast<std::uint8_t>(bits >> (8 * i)));
    return out;
}

// The constants a parameter of `kind` is given.
std::vector<std::vector<std::uint8_t>> values_of(kernels::Kind kind) {
    std::vector<std::vector<std::uint8_t>> values;
    const auto text = [&](const std::string& s) { values.emplace_back(s.begin(), s.end()); };
    using Signed = std::numeric_limits<std::int64_t>;
    using Real = std::numeric_limits<double>;
    switch (kind) {
    case kernels::Kind::Text:
        for (const auto* s : {"", "a", " \t x \n", "ba", "caf\xc3\xa9"}) text(s);
        text(letters(63));
        text(letters(64) + "a");
        text(std::string(70, ' '));
        // Integers: signs alone, the ends of both ranges and the numbers
        // beside them, digits of every radix, and digits before others.
        for (const auto* s : {"+", "-", "7", "-0", "+42", "1f", "zZ", "12\xc3\xa9", "9223372036854775807", "9223372036854775808",
                              "-9223372036854775808", "-9223372036854775809", "18446744073709551615", "18446744073709551616"}) {
            text(s);
        }
        text(std::string(47, '0') + "5");
        text(std::string(48, '0') + "5");
        break;
    case kernels::Kind::U32:
        for (const std::uint64_t v : {0ULL, 1ULL, 0x7fffffffULL, 0x80000000ULL, 0xffffffffULL}) values.push_back(le_bytes(v, 4));
        break;
    case kernels::Kind::I64:
        for (const std::int64_t v : {std::int64_t{0}, std::int64_t{1}, std::int64_t{2}, std::int64_t{10}, std::int64_t{36}, std::int64_t{37},
                                     std::int64_t{64}, std::int64_t{-1}, Signed::min(), Signed::max()}) {
            values.push_back(le_bytes(static_cast<std::uint64_t>(v), 8));
        }
        break;
    case kernels::Kind::U64:
        for (const std::uint64_t v : {0ULL, 1ULL, 0x8000000000000000ULL, ~0ULL, 0x0123456789abcdefULL}) values.push_back(le_bytes(v, 8));
        break;
    case kernels::Kind::F64:
        for (const double v : {0.0, -0.0, 1.0, -1.5, 0.3, 1e300, -1e-300, Real::infinity(), -Real::infinity(), Real::quiet_NaN(), Real::denorm_min(),
                               std::bit_cast<double>(0x7FF8000000001234ULL), std::bit_cast<double>(0xFFF0000000000001ULL)}) {
            values.push_back(le_bytes(std::bit_cast<std::uint64_t>(v), 8));
        }
        break;
    default: check(false, "a parameter kind with values");
    }
    return values;
}

struct KernelCase {
    std::uint32_t caller = 0;
    std::uint32_t callee = 0;
    std::string label;
};

struct KernelImage {
    nvr::Image image;
    std::vector<KernelCase> cases;
};

// For every admitted kernel and arguments: a function that calls the kernel
// with constants and returns its result, and one that calls that function
// three times or in turn with another, whose first calls make the programs. Of a kernel with an
// outcome, one such pair for each field of the object, read in one of the ways
// of `Use` below.
//
// The cases are divided into parts, and each is in one of them. A kernel with an
// outcome has a part of its own, since its cases use each other's functions. The
// cases of the other kernels are dealt out in turn over the parts after those.
// Without a part it is the whole.
constexpr std::size_t kernel_parts = 6;
KernelImage every_kernel(std::optional<std::size_t> part = std::nullopt) {
    using Kind = nvr::TypeKind;
    KernelImage built;
    auto& image = built.image;
    // 0 void, then scalar_kinds, 8 text[], then the outcomes
    image.types = {{Kind::Void},         {Kind::Text},      {Kind::Signed, 32}, {Kind::Unsigned, 32}, {Kind::Signed, 64},
                   {Kind::Unsigned, 64}, {Kind::Float, 64}, {Kind::Bool},       {Kind::Array, 0, 1}};
    image.graphs = {nvr::Graph{}};
    std::map<kernels::Kind, std::pair<std::uint32_t, std::uint32_t>> pools;  // first constant, count
    for (const auto kind : {kernels::Kind::Text, kernels::Kind::U32, kernels::Kind::I64, kernels::Kind::U64, kernels::Kind::F64}) {
        const auto values = values_of(kind);
        pools[kind] = {static_cast<std::uint32_t>(image.constants.size()), static_cast<std::uint32_t>(values.size())};
        for (const auto& bytes : values) image.constants.push_back({type_of(kind), bytes});
    }
    const auto one_exit = [](nvr::Exit exit) {
        nvr::Block block;
        block.exits.push_back(std::move(exit));
        return block;
    };
    const auto leave = [&](nvr::Value value) {
        nvr::Exit exit;
        exit.kind = nvr::ExitKind::Return;
        exit.arguments = {value};
        return one_exit(std::move(exit));
    };
    const auto with_outcome = static_cast<std::size_t>(std::ranges::count_if(kernels::kKernels, [](const auto& info) {
        return t3::detail::pure_kernel(info) && t3::detail::kernel_outcome(info);
    }));
    check(with_outcome < kernel_parts, "parts remain for the kernels without an outcome");
    std::size_t outcomes = 0, dealt = 0;
    for (const auto& info : kernels::kKernels) {
        if (!t3::detail::pure_kernel(info)) continue;
        if (part && t3::detail::kernel_outcome(info) && outcomes++ != *part) continue;
        const auto parameters = t3::detail::pure_kernel_arguments(info);
        const bool outcome = t3::detail::kernel_outcome(info);
        const auto status = type_of(t3::detail::pure_kernel_result(info));
        const auto returned = outcome ? static_cast<std::uint32_t>(image.types.size()) : status;
        std::vector<std::uint32_t> fields;
        if (outcome) {
            fields = {status, type_of(kernels::Kind::I64), type_of(kernels::element_kind(info.params[info.param_count - 2]))};
            image.types.push_back({Kind::Object, 0, static_cast<std::uint32_t>(image.layouts.size())});
            image.layouts.push_back({nvr::absent, fields});
        }
        nvr::KernelEntry entry{info.name, info.version, {}, returned};
        std::size_t combinations = 1;
        for (std::size_t p = 0; p < parameters; ++p) {
            entry.parameter_types.push_back(type_of(info.params[p]));
            combinations *= pools.at(info.params[p]).second;
        }
        const auto kernel = static_cast<std::uint32_t>(image.kernels.size());
        image.kernels.push_back(entry);
        // Of many combinations, a sample at a step that shares no factor with
        // the pools' sizes.
        const std::size_t step = combinations > 400 ? 17 : 1;
        // The last function that ended without a trap, by its field and use:
        // its outcome comes between those of the next one, so that a word it
        // left behind would show.
        std::map<std::size_t, std::uint32_t> others;
        for (std::size_t c = 0; c < combinations; c += step) for (std::size_t field = 0; field < std::max<std::size_t>(fields.size(), 1); ++field) {
            if (part && !outcome && with_outcome + dealt++ % (kernel_parts - with_outcome) != *part) continue;
            const auto result = outcome ? fields[field] : returned;
            nvr::Exit call;
            call.kind = nvr::ExitKind::State;
            call.operation = nvr::StateOp::Kernel;
            call.immediate = kernel;
            call.resume = 1;
            call.result_slot = 0;
            auto rest = c;
            for (std::size_t p = 0; p < parameters; ++p) {
                const auto [first, count] = pools.at(info.params[p]);
                call.arguments.push_back({ValueKind::Constant, type_of(info.params[p]), first + static_cast<std::uint32_t>(rest % count)});
                rest /= count;
            }
            KernelCase one;
            one.label = std::string(info.name) + " with arguments " + std::to_string(c);
            const auto state = [](nvr::StateOp operation, std::uint32_t resume, std::vector<nvr::Value> arguments) {
                nvr::Exit exit;
                exit.kind = nvr::ExitKind::State;
                exit.operation = operation;
                exit.arguments = std::move(arguments);
                exit.resume = resume;
                return exit;
            };
            const nvr::Value object{ValueKind::Slot, returned, 0};
            const auto read = [&](std::uint32_t resume) {
                auto exit = state(nvr::StateOp::ReadField, resume, {object});
                exit.immediate = static_cast<std::uint32_t>(field);
                exit.result_slot = 1;
                return one_exit(std::move(exit));
            };
            // What happens to an outcome: its field is read, or written and
            // read, or it is freed and read, or its caller reads it.
            enum class Use { Read, Written, Freed, Escaped };
            const auto use = outcome ? static_cast<Use>((c + field) % 4) : Use::Escaped;
            if (outcome) one.label += " field " + std::to_string(field) + " use " + std::to_string(static_cast<int>(use));
            nvr::Function callee;
            callee.result_type = use == Use::Escaped ? returned : result;
            callee.frame_types = {returned, result};
            callee.blocks = {one_exit(std::move(call))};
            if (use == Use::Written) {
                const auto kind = field == 0 ? kernels::Kind::U32 : field == 1 ? kernels::Kind::I64
                                                                                : kernels::element_kind(info.params[info.param_count - 2]);
                auto write = state(nvr::StateOp::WriteField, 2, {object, {ValueKind::Constant, result, pools.at(kind).first + 2}});
                write.immediate = static_cast<std::uint32_t>(field);
                callee.blocks.push_back(one_exit(std::move(write)));
            } else if (use == Use::Freed) {
                callee.blocks.push_back(one_exit(state(nvr::StateOp::FreeObject, 2, {object})));
            }
            if (use == Use::Escaped) {
                callee.blocks.push_back(leave(object));
            } else {
                callee.blocks.push_back(read(static_cast<std::uint32_t>(callee.blocks.size()) + 1));
                callee.blocks.push_back(leave({ValueKind::Slot, result, 1}));
            }
            one.callee = static_cast<std::uint32_t>(image.functions.size());
            const auto given = callee.result_type;
            image.functions.push_back(std::move(callee));
            nvr::Function caller;
            caller.result_type = result;
            caller.frame_types = {given, result};
            std::vector<std::uint32_t> called(3, one.callee);
            if (outcome) {
                const auto same = field * 4 + static_cast<std::size_t>(use);
                if (const auto other = others.find(same); other != others.end()) {
                    called = {other->second, one.callee, other->second, one.callee};
                }
                // Radix 2, 10 and 36. An offset comes between when it is of a
                // text refused after its first digit: a success after it must
                // not keep that offset.
                const auto texts = pools.at(info.params[0]);
                const auto radix = c / texts.second;
                const std::vector<std::uint8_t> refused{'1', '2', 0xc3, 0xa9};
                const auto& text = image.constants[texts.first + c % texts.second].payload;
                if (radix >= 2 && radix <= 4 && (field != 1 || text == refused)) others[same] = one.callee;
            }
            for (const auto target : called) {
                nvr::Exit next;
                next.kind = nvr::ExitKind::Call;
                next.target = target;
                next.result_slot = 0;
                next.resume = static_cast<std::uint32_t>(caller.blocks.size()) + 1;
                caller.blocks.push_back(one_exit(std::move(next)));
            }
            if (outcome && use == Use::Escaped) {
                caller.blocks.push_back(read(static_cast<std::uint32_t>(caller.blocks.size()) + 1));
                caller.blocks.push_back(leave({ValueKind::Slot, result, 1}));
            } else {
                caller.blocks.push_back(leave({ValueKind::Slot, result, 0}));
            }
            one.caller = static_cast<std::uint32_t>(image.functions.size());
            image.functions.push_back(std::move(caller));
            built.cases.push_back(std::move(one));
        }
    }
    nvr::Function entry;
    entry.parameter_count = 1;
    entry.result_type = type_of(kernels::Kind::I32);
    entry.frame_types = {8};
    entry.blocks = {leave({ValueKind::Constant, entry.result_type, static_cast<std::uint32_t>(image.constants.size())})};
    image.constants.push_back({entry.result_type, {0, 0, 0, 0}});
    image.entry = static_cast<std::uint32_t>(image.functions.size());
    image.functions.push_back(std::move(entry));
    built.image = nvr::load(nvr::encode(image));
    return built;
}

// How a run from `function` ends, with everything that counts.
std::string ending(const nvr::Image& image, std::uint32_t function, nvm::TierCache* cache, std::uint64_t max_steps,
                   std::uint64_t max_cells = 0) {
    auto limits = kernel_limits(cache);
    limits.max_steps = max_steps;
    if (max_cells != 0) limits.max_heap_cells = max_cells;
    nvm::Execution execution(image, function, std::span<const std::uint64_t>{}, limits);
    const auto event = execution.advance();
    std::string text = std::to_string(static_cast<int>(event.kind)) + " result " + std::to_string(event.result) + " steps " +
                       std::to_string(execution.steps()) + " cells " + std::to_string(execution.peak_heap_cells());
    if (event.kind == nvm::Event::Kind::Trapped) {
        text += " trap " + std::to_string(static_cast<int>(event.trap.kind)) + ' ' + event.trap.detail + " at " +
                std::to_string(event.trap.function) + ' ' + std::to_string(event.trap.block);
    }
    return text;
}

// --- The IR --------------------------------------------------------------------

struct KernelIr {
    nvr::Image image;
    std::vector<std::unique_ptr<t3::Program>> programs;
    std::vector<std::shared_ptr<const nvm::tier2::Region>> regions;  // the programs' own
};

// The IR of every function of `image` that `admits`, once it ran with each of
// `runs`.
KernelIr ir_of(nvr::Image image, t3::Variant variant, const std::vector<Arguments>& runs,
               const std::function<bool(const t3::Function&)>& admits) {
    KernelIr all;
    all.image = std::move(image);
    nvm::TierCache cache(all.image, kernel_options(Tier3::Native));
    for (const auto& arguments : runs) run_captured(all.image, kernel_limits(&cache), std::nullopt, arguments);
    for (std::uint32_t function = 0; function < all.image.functions.size(); ++function) {
        const auto formation = nvm::tier2::form_program(
            all.image, function,
            [&](std::uint32_t block) {
                nvm::tier2::BlockForm form;
                const auto& decoded = all.image.functions[function].blocks[block];
                const auto& graph = all.image.graphs[decoded.graph];
                if (graph.nodes.empty()) {
                    if (!graph.outputs.empty()) form.kind = nvm::tier2::BlockForm::Kind::Wired;
                    else if (decoded.exits.size() == 1) form.kind = nvm::tier2::BlockForm::Kind::Empty;
                    return form;
                }
                const auto settled = cache.lookup(function, block);
                if (!settled.settled) form.pending = true;
                else if (settled.block) {
                    form.kind = nvm::tier2::BlockForm::Kind::Lifted;
                    form.lifted = settled.block;
                }
                return form;
            },
            false);
        if (!formation.region) continue;
        auto result = t3::build(all.image, *formation.region, true, variant);
        if (result.program && admits(result.program->ir)) {
            all.programs.push_back(std::move(result.program));
            all.regions.push_back(formation.region);
        }
    }
    return all;
}

// The IR of every function of kernels.nra that has a direct call.
KernelIr kernel_ir(const Environment& environment, t3::Variant variant) {
    return ir_of(kernels_image(environment), variant,
                 {{"texts", "3", "abc", "b"}, {"offsets", "1", "hello", "l"}, {"parsed", "3", "-12", "10"},
                  {"crowded", "3", "abc", "b"}, {"floats", "3"}, {"made", "3"}},
                 [](const t3::Function& ir) { return ir.pass_counts.contains("build.pure_kernel"); });
}

// The first direct call of `kernel` in `ir`.
std::uint32_t find_call(const t3::Function& ir, const std::string& kernel) {
    for (const auto& block : ir.blocks) {
        for (const auto id : block.insts) {
            const auto& in = ir.insts[id];
            if (in.op == t3::Op::PureKernel && kernels::kKernels[in.imm].name == kernel) return id;
        }
    }
    return t3::none;
}

std::uint64_t kernel_index(const std::string& name) {
    for (std::size_t i = 0; i < kernels::kKernelCount; ++i) {
        if (kernels::kKernels[i].name == name) return i;
    }
    check(false, "the kernel table has " + name);
    return 0;
}

} // namespace

NEURA_TEST(tier3, the_kernels_native_code_calls_directly_are_the_listed_ones) {
    std::set<std::string> found;
    for (const auto& info : kernels::kKernels) {
        if (t3::detail::pure_kernel(info)) found.insert(info.name);
        // What makes a kernel unfit is in its row alone.
        if (info.buffer_count != 0) check(!t3::detail::pure_kernel(info), info.name + std::string(" writes a buffer"));
    }
    check(found == admitted, "the kernels native code calls directly are the listed ones");
}

static void check_kernels_give_what_their_helper_does(std::size_t part) {
    const auto built = every_kernel(part);
    nvm::TierCache machine(built.image, every_kernel_options(Tier3::Native));
    nvm::TierCache interpreter(built.image, every_kernel_options(Tier3::Interp));
    std::size_t traps = 0;
    for (const auto& c : built.cases) {
        const auto whole = ending(built.image, c.caller, nullptr, 20'000'000);
        if (whole.find(" trap ") != std::string::npos) ++traps;
        nvm::Execution execution(built.image, c.caller, std::span<const std::uint64_t>{}, kernel_limits(nullptr));
        execution.advance();
        const auto steps = execution.steps();
        // An outcome is allocated: where that is refused, native code stops
        // with the steps the reference has.
        const auto cells = execution.peak_heap_cells();
        for (auto* cache : {&machine, &interpreter}) {
            const auto name = c.label + (cache == &machine ? ", machine code" : ", IR interpreter");
            const bool native = cache == &machine && machine_code_runs();
            const auto entered = native ? cache->statistics().native.entered : 0;
            check_equal(ending(built.image, c.caller, cache, 20'000'000), whole, name);
            if (native) check(cache->statistics().native.entered > entered, name + ": the case runs its own program");
            for (std::uint64_t limit = steps > 12 ? steps - 12 : 1; limit <= steps + 1; ++limit) {
                check_equal(ending(built.image, c.caller, cache, limit), ending(built.image, c.caller, nullptr, limit),
                            name + " with " + std::to_string(limit) + " steps");
            }
            if (c.label.find(" field ") == std::string::npos) continue;
            for (std::uint64_t limit = 1; limit <= cells + 1; ++limit) {
                check_equal(ending(built.image, c.caller, cache, 20'000'000, limit),
                            ending(built.image, c.caller, nullptr, 20'000'000, limit), name + " with " + std::to_string(limit) + " cells");
            }
        }
    }
    check(traps > 0, "some arguments make a kernel trap");
    if (nvm::tier_ceiling() >= 2) check(interpreter.statistics().native.steps > 0, "the interpreter ran the calls");
    if (machine_code_runs()) {
        const auto statistics = machine.statistics();
        const auto& native = statistics.native;
        check(native.steps > 0, "machine code ran the calls");
        check_equal(statistics.native_failed, std::uint64_t{0}, "every function program got machine code");
        check_equal(native.kernel_helpers, std::uint64_t{0}, "no kernel ran through the helper");
    }
}

// Together these are every kernel native code calls directly.
NEURA_TEST(tier3, kernels_give_what_their_helper_does_part_1) { check_kernels_give_what_their_helper_does(0); }
NEURA_TEST(tier3, kernels_give_what_their_helper_does_part_2) { check_kernels_give_what_their_helper_does(1); }
NEURA_TEST(tier3, kernels_give_what_their_helper_does_part_3) { check_kernels_give_what_their_helper_does(2); }
NEURA_TEST(tier3, kernels_give_what_their_helper_does_part_4) { check_kernels_give_what_their_helper_does(3); }
NEURA_TEST(tier3, kernels_give_what_their_helper_does_part_5) { check_kernels_give_what_their_helper_does(4); }
NEURA_TEST(tier3, kernels_give_what_their_helper_does_part_6) { check_kernels_give_what_their_helper_does(5); }
static_assert(kernel_parts == 6, "each part has its test");

NEURA_TEST(tier3, the_kernel_parts_hold_every_case_once) {
    const auto labels = [](const KernelImage& built) {
        std::vector<std::string> all;
        for (const auto& c : built.cases) all.push_back(c.label);
        return all;
    };
    auto whole = labels(every_kernel());
    std::vector<std::string> parts;
    for (std::size_t part = 0; part < kernel_parts; ++part) {
        const auto some = labels(every_kernel(part));
        check(!some.empty(), "part " + std::to_string(part + 1) + " has cases");
        parts.insert(parts.end(), some.begin(), some.end());
    }
    std::ranges::sort(whole);
    std::ranges::sort(parts);
    check(std::ranges::adjacent_find(whole) == whole.end(), "every case has a label of its own");
    check(parts == whole, "the parts together are the whole");
}

// Code with float operations of its own is refused when the host has set
// another rounding mode; code that only calls a float kernel is not, and
// calls it in the mode that the helper would.
static bool check_kernels_keep_the_rounding_mode(std::size_t part) {
    const auto built = every_kernel(part);
    nvm::TierCache machine(built.image, every_kernel_options(Tier3::Native));
    nvm::TierCache interpreter(built.image, every_kernel_options(Tier3::Interp));
    std::vector<bool> refused, entered;  // by and in machine code, for each case
    const auto endings = [&](nvm::TierCache* cache) {
        std::vector<std::string> texts;
        for (const auto& c : built.cases) {
            const auto before = machine.statistics().native;
            texts.push_back(ending(built.image, c.caller, cache, 20'000'000));
            if (cache != &machine) continue;
            const auto after = machine.statistics().native;
            refused.push_back(after.refused != before.refused);
            entered.push_back(after.entered != before.entered);
        }
        return texts;
    };
    const auto nearest = endings(nullptr);
    const auto saved = std::fegetround();
    std::vector<std::string> upward, on_machine, on_interpreter;
    bool kept = true;
    std::fesetround(FE_UPWARD);
    try {
        upward = endings(nullptr);
        on_machine = endings(&machine);
        const auto upward_still = [] { return std::fegetround() == FE_UPWARD && !lift::float_environment_is_default(); };
        kept = upward_still();
        on_interpreter = endings(&interpreter);
        kept = kept && upward_still();
    } catch (...) {
        std::fesetround(saved);
        throw;
    }
    std::fesetround(saved);
    check(kept, "the kernels leave the rounding mode alone");
    for (std::size_t i = 0; i < built.cases.size(); ++i) {
        check_equal(on_machine[i], upward[i], built.cases[i].label + ", machine code, rounding upward");
        check_equal(on_interpreter[i], upward[i], built.cases[i].label + ", IR interpreter, rounding upward");
    }
    if (machine_code_runs()) {
        for (std::size_t i = 0; i < built.cases.size(); ++i) {
            const auto& label = built.cases[i].label;
            check_equal(refused[i], label.starts_with("neura.math.sqrt "), label + ": only the inline square root is refused");
            check(entered[i] || refused[i], label + ": the case runs its own program");
        }
        check_equal(machine.statistics().native_failed, std::uint64_t{0}, "every function program got machine code");
        check(machine.statistics().native.steps > 0, "machine code ran the calls when rounding upward");
        check_equal(machine.statistics().native.kernel_helpers, std::uint64_t{0}, "no kernel ran through the helper");
    }
    return upward != nearest;
}

NEURA_TEST(tier3, direct_kernel_calls_keep_the_hosts_rounding_mode) {
    bool shown = false;
    for (std::size_t part = 0; part < kernel_parts; ++part) shown = check_kernels_keep_the_rounding_mode(part) || shown;
    check(shown, "some kernel's result shows the rounding mode");
}

static void check_direct_kernel_calls_match_tier_0_for_texts_of_every_shape(const nvr::Image& image) {
    Kernels subject{image};
    for (const auto& pair : text_pairs()) {
        for (const auto* mode : {"texts", "crowded", "tasks"}) {
            const Arguments arguments{mode, "9", pair[0], pair[1]};
            subject.compare(named(arguments), arguments);
        }
        if (pair[0].size() <= 128) {
            // Offsets inside a character trap, as an offset past the end does.
            const Arguments arguments{"offsets", "2", pair[0], pair[1]};
            subject.compare(named(arguments), arguments);
            const Arguments past{"past", "2", pair[0], pair[1]};
            const auto run = subject.compare(named(past), past);
            check(describe_trap(run.result, image).find("invalid argument") != std::string::npos, named(past) + ": the kernel traps");
        }
    }
    for (const auto* mode : {"floats", "made"}) subject.compare(mode, {mode, "300"});
    for (const auto* mode : {"parsed", "parsing"}) {
        for (const auto& number : {std::string{}, std::string("-"), std::string("+7"), std::string("-9223372036854775808"),
                                   std::string("18446744073709551616"), std::string("12caf\xc3\xa9 34"), std::string(63, '0') + "81"}) {
            for (const auto* radix : {"2", "10", "36"}) {
                const Arguments arguments{mode, "4", number, radix};
                subject.compare(named(arguments), arguments);
            }
        }
        for (const auto* radix : {"0", "1", "37"}) {
            const Arguments arguments{mode, "1", "12", radix};
            const auto run = subject.compare(named(arguments), arguments);
            // "parsing" starts tasks, and only an image with tasks can.
            if (std::string_view(mode) == "parsing" && !image.transferable_layouts) continue;
            check(describe_trap(run.result, image).find("radix outside 2 through 36") != std::string::npos, named(arguments) + ": the kernel traps");
        }
    }
    check_native_form(image, subject.machine, "machine code");
    check_native_form(image, subject.interpreter, "IR interpreter");
    if (!machine_code_runs()) return;
    const auto native = subject.machine.statistics().native;
    check(native.steps > 0, "machine code ran");
    // Only a trap's kernel runs again, at tier 1; none of these goes through
    // the helper of native code.
    check_equal(native.kernel_helpers, std::uint64_t{0}, "no kernel ran through the helper");
}

NEURA_TEST(tier3, direct_kernel_calls_match_tier_0_for_texts_of_every_shape) {
    check_direct_kernel_calls_match_tier_0_for_texts_of_every_shape(kernels_image(environment));
}

NEURA_TEST(tier3, direct_kernel_calls_match_tier_0_for_texts_of_every_shape_without_tasks) {
    check_direct_kernel_calls_match_tier_0_for_texts_of_every_shape(
        without_tasks(kernels_image(environment)));
}

static void check_direct_kernel_calls_stop_where_tier_0_does_at_every_limit(const nvr::Image& image) {
    for (const auto& arguments : std::vector<Arguments>{{"texts", "3", letters(65), letters(65, '~')},
                                                        {"offsets", "1", letters(40), "zz"},
                                                        {"past", "1", "hello", "l"},
                                                        {"crowded", "3", letters(130), "none"},
                                                        {"floats", "3"},
                                                        {"made", "12"},
                                                        {"parsed", "3", "-12x", "16"},
                                                        {"parsed", "2", std::string(40, '0') + "9", "10"},
                                                        {"parsed", "1", "5", "1"},
                                                        {"parsing", "2", "123", "10"},
                                                        {"tasks", "3", letters(130), letters(66)}}) {
        Kernels subject{image};
        const auto label = named(arguments);
        subject.compare(label, arguments);
        const auto whole = subject.compare(label + " again", arguments).result;
        for (std::uint64_t steps = 1; steps <= whole.steps + 1; ++steps) {
            subject.compare(label + " with " + std::to_string(steps) + " steps", arguments,
                            [&](nvm::RunLimits& limits) { limits.max_steps = steps; });
        }
        for (std::uint64_t cells = whole.peak_heap_cells > 60 ? whole.peak_heap_cells - 60 : 1; cells <= whole.peak_heap_cells + 1; ++cells) {
            subject.compare(label + " with " + std::to_string(cells) + " cells", arguments,
                            [&](nvm::RunLimits& limits) { limits.max_heap_cells = cells; });
        }
        for (const std::uint64_t quantum : {1ULL, 2ULL, 3ULL, 7ULL, 64ULL, 1'024ULL}) {
            subject.compare(label + " with quantum " + std::to_string(quantum), arguments,
                            [&](nvm::RunLimits& limits) { limits.task_quantum = quantum; });
        }
        // The other variants of the code.
        subject.compare(label + " profiled", arguments, [](nvm::RunLimits& limits) { limits.profile = true; });
        for (int i = 0; i < 2; ++i) {
            subject.compare(label + " with concurrent collections", arguments,
                            [](nvm::RunLimits& limits) { limits.gc = nvm::GCMode::Concurrent; });
        }
        check_native_form(image, subject.machine, label + ", machine code");
    }
}

NEURA_TEST(tier3, direct_kernel_calls_stop_where_tier_0_does_at_every_limit) {
    check_direct_kernel_calls_stop_where_tier_0_does_at_every_limit(kernels_image(environment));
}

NEURA_TEST(tier3, direct_kernel_calls_stop_where_tier_0_does_at_every_limit_without_tasks) {
    check_direct_kernel_calls_stop_where_tier_0_does_at_every_limit(
        without_tasks(kernels_image(environment)));
}

// With tasks, native code counts steps and polls in one word. A kernel whose
// steps would carry into the polls runs outside it.
NEURA_TEST(tier3, a_direct_kernel_calls_steps_do_not_carry_into_the_polls) {
    const auto room = [](nvm::RunLimits& limits) {
        limits.max_steps = std::uint64_t{1} << 32;
        limits.max_heap_cells = std::uint64_t{1} << 28;
    };
    for (const auto* program : {"kernel-long-tasks", "text-kernel-long-tasks"}) {
        Kernels subject{build_program({backend_dir(environment) / "tier3" / (std::string(program) + ".nra")})};
        for (const Arguments& arguments : std::vector<Arguments>{{"6", "0"}, {"16", "0"}, {"20", "17"}, {"20", "0"}}) {
            const auto label = std::string(program) + " doubled " + arguments[0] + " times less " + arguments[1];
            const auto whole = subject.compare(label, arguments, room);
            check(whole.result.completed, label + " completes");
            subject.compare(label + ", again", arguments, room);
        }
    }
}

// The rule for a step charge that the IR computes, on rows the table does not
// have: a division is by a power of two and no sum can wrap.
NEURA_TEST(tier3, a_charge_that_can_wrap_or_divides_otherwise_keeps_a_kernel_out) {
    using kernels::Kind;
    using kernels::Op;
    const Kind params[] = {Kind::I64, Kind::I64, Kind::Text};
    const auto admits = [&](const std::vector<kernels::Step>& steps) {
        kernels::KernelInfo info{};
        info.name = "test";
        info.cost = {"", steps.data(), steps.size()};
        info.params = params;
        info.param_count = 3;
        info.result = Kind::I64;
        return t3::detail::pure_kernel(info);
    };
    const kernels::Step first{Op::Arg, 0}, second{Op::Arg, 1}, text{Op::Arg, 2};
    const auto number = [](std::uint64_t value) { return kernels::Step{Op::Const, value}; };
    const kernels::Step add{Op::Add, 0}, divide{Op::Div, 0};
    check(admits({number(1), text, number(16), divide, add}), "a division by a power of two");
    for (const std::uint64_t by : {0ULL, 3ULL, 12ULL, 17ULL}) {
        check(!admits({number(1), text, number(by), divide, add}), "a division by " + std::to_string(by));
    }
    check(!admits({text, text, divide}), "a division by an argument");
    // Each integer argument is at most 2^63 once the IR has taken its size.
    check(admits({first, number((std::uint64_t{1} << 63) - 1), add}), "a sum that just fits");
    check(!admits({first, second, add}), "a sum of two integers that wraps");
    check(!admits({first, number(std::uint64_t{1} << 63), add}), "a sum with a constant that wraps");
    check(admits({first, number(2), divide, second, number(2), divide, add}), "a sum of two halves");
}

// The steps between the readings of a request's clock, with a deadline and
// without one: no more than tier 0's interval and `most`, the steps of the
// longest operation that charges more than its block. A deadline stops the run
// there.
void check_clock_interval(const nvr::Image& image, nvm::TierCache* cache, std::uint32_t tier, std::uint64_t most, const std::string& name) {
    for (const std::int64_t deadline : {std::int64_t{30'000}, std::numeric_limits<std::int64_t>::max()}) {
        std::vector<std::uint64_t> reads;
        std::atomic<bool> cancelled{false};
        const nvm::Execution* running = nullptr;
        const std::function<std::int64_t()> clock = [&] {
            reads.push_back(running ? running->steps() : 0);
            return static_cast<std::int64_t>(reads.back());
        };
        auto limits = kernel_limits(cache);
        limits.tier = tier;
        limits.request_cancelled = &cancelled;
        limits.request_deadline = deadline;
        limits.request_clock = &clock;
        nvm::Execution execution(image, {}, limits);
        running = &execution;
        std::string error;
        try {
            while (execution.advance().kind == nvm::Event::Kind::HostRequest) execution.complete(nvm::HostCompletion::ok());
        } catch (const std::exception& thrown) {
            error = thrown.what();
        }
        const auto label = name + ", deadline " + std::to_string(deadline);
        check_equal(error, std::string(deadline == std::numeric_limits<std::int64_t>::max() ? "" : "request deadline passed"),
                    label + ": how the run ends");
        std::uint64_t gap = 0;
        for (std::size_t i = 1; i < reads.size(); ++i) gap = std::max(gap, reads[i] - reads[i - 1]);
        check(reads.size() > 2 && gap <= t3::clock_interval + most,
              label + ": the clock is read within an interval and an operation, not after " + std::to_string(gap));
        if (!error.empty()) {
            check(execution.steps() <= static_cast<std::uint64_t>(deadline) + t3::clock_interval + most,
                  label + ": the run stops within an interval and an operation, not at " + std::to_string(execution.steps()));
        }
    }
}

std::string mode_name(Tier3 mode) {
    return mode == Tier3::Native ? ", machine code" : mode == Tier3::Interp ? ", IR interpreter" : ", tier 2";
}

// A kernel that native code reaches through a helper charges its steps to the
// interval between two readings of a request's clock: no tier lets more pass
// than tier 0's interval and the kernel that crosses it, and a deadline stops
// the run there. Beside a scheduler too, whose clock is read ahead, and beside
// kernels that native code calls itself.
NEURA_TEST(tier3, the_steps_of_a_helpers_kernel_count_towards_a_requests_clock) {
    struct Program {
        std::string name;
        // The longest sort or search of the program charges fewer steps.
        std::uint64_t kernel;
    };
    for (const auto& program : {Program{"kernel-clock", 420}, Program{"kernel-clock-tasks", 420}, Program{"kernel-clock-mixed", 420},
                                Program{"kernel-clock-mixed-tasks", 420}, Program{"kernel-clock-loop", 350}, Program{"text-kernel-clock", 120},
                                Program{"text-kernel-clock-tasks", 120}}) {
        const auto image = build_program({backend_dir(environment) / "tier3" / (program.name + ".nra")});
        for (const auto mode : {Tier3::Native, Tier3::Interp, Tier3::Off}) {
            nvm::TierCache cache(image, kernel_options(mode));
            for (int warm = 0; warm < 2; ++warm) run_captured(image, kernel_limits(&cache), std::nullopt, {});
            check_clock_interval(image, &cache, 2, program.kernel, program.name + mode_name(mode));
        }
    }
}

// An append run charges the steps of all its turns. It stops where a request's
// clock is due inside it, reads it and goes on, in every tier, and appends what
// the loop does one element at a time.
NEURA_TEST(tier3, an_append_run_reads_a_requests_clock_on_its_way) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "append-run-clock.nra"});
    struct Limits {
        std::uint64_t steps = 20'000'000;
        std::uint64_t cells = std::uint64_t{1} << 28;
        auto operator<=>(const Limits&) const = default;
    };
    std::atomic<bool> calm{false};
    const std::function<std::int64_t()> still = [] { return std::int64_t{0}; };
    const auto limited = [&](nvm::TierCache* cache, std::uint32_t tier, const Limits& at, bool request, bool element_wise) {
        auto limits = kernel_limits(cache);
        limits.tier = tier;
        limits.max_steps = at.steps;
        limits.max_heap_cells = at.cells;
        if (request) {
            limits.request_cancelled = &calm;
            limits.request_deadline = std::numeric_limits<std::int64_t>::max();
            limits.request_clock = &still;
        }
        // What the loops do one element at a time.
        if (element_wise) limits.block_observer = [](std::uint32_t, std::uint32_t) {};
        return limits;
    };
    const auto run = [&](nvm::TierCache* cache, std::uint32_t tier, const Limits& at, bool request, bool element_wise) {
        return run_captured(image, limited(cache, tier, at, request, element_wise));
    };
    const auto record = [&](const nvm::RunLimits& limits) {
        CapturingConsole console;
        nvm::HostRegistry registry;
        registry.add(console);
        return nvm::record(image, nvm::bind(image, registry), {}, limits);
    };
    const auto whole = run(nullptr, 0, {}, false, true);
    check(whole.result.completed, "the program completes");
    const auto heap_of = [&](const nvm::RunLimits& limits) {
        nvm::Execution execution(image, {}, limits);
        while (execution.advance().kind == nvm::Event::Kind::HostRequest) execution.complete(nvm::HostCompletion::ok());
        return execution.heap_snapshot();
    };
    const auto traced = nvm::write_trace(record(limited(nullptr, 0, {}, false, true)));
    std::map<Limits, Captured> expected;
    expected.emplace(Limits{}, whole);
    for (std::uint64_t at = 1; at < 8; ++at) {
        for (const auto& limits : {Limits{.steps = whole.result.steps * at / 8}, Limits{.cells = whole.result.peak_heap_cells * at / 8}}) {
            expected.emplace(limits, run(nullptr, 0, limits, false, true));
        }
    }
    // How a request ends whose time is up, or that is cancelled, once step
    // `at` is past and the clock is read.
    const auto ends = [&](nvm::TierCache* cache, std::uint32_t tier, std::uint64_t at, bool cancel, nvm::TierShadowHooks* shadow = nullptr) {
        std::atomic<bool> cancelled{false};
        const nvm::Execution* running = nullptr;
        const std::function<std::int64_t()> clock = [&] {
            const auto steps = running ? running->steps() : 0;
            if (steps >= at && cancel) cancelled = true;
            return cancel ? std::int64_t{0} : static_cast<std::int64_t>(steps);
        };
        auto limits = kernel_limits(cache);
        limits.tier = tier;
        limits.request_cancelled = &cancelled;
        limits.request_deadline = static_cast<std::int64_t>(at);
        limits.request_clock = &clock;
        limits.tier_shadow = shadow;
        nvm::Execution execution(image, {}, limits);
        running = &execution;
        std::string error;
        try {
            while (execution.advance().kind == nvm::Event::Kind::HostRequest) execution.complete(nvm::HostCompletion::ok());
        } catch (const std::exception& thrown) {
            error = thrown.what();
        }
        return std::pair{error, execution.steps()};
    };
    const auto compare = [&](nvm::TierCache* cache, std::uint32_t tier, const std::string& name) {
        check_clock_interval(image, cache, tier, t3::append_run_clock_interval - t3::clock_interval, name);
        for (const auto& [limits, loops] : expected) {
            for (const bool request : {false, true}) {
                const auto actual = run(cache, tier, limits, request, false);
                const auto label = name + (request ? ", a request, " : ", ") + std::to_string(limits.steps) + " steps, " +
                                   std::to_string(limits.cells) + " cells";
                check_same_run(actual.result, loops.result, label);
                check_equal(actual.output, loops.output, label + ": output");
            }
        }
        // A run that the clock divides leaves the lists as one in one piece.
        for (const auto& at : expected) {
            check(heap_of(limited(cache, tier, at.first, true, false)) == heap_of(limited(nullptr, 0, at.first, false, false)),
                  name + ", " + std::to_string(at.first.steps) + " steps, " + std::to_string(at.first.cells) + " cells: the heap");
        }
        const auto recorded = record(limited(cache, tier, {}, true, false));
        check_equal(nvm::write_trace(recorded), traced, name + ": the trace of a request");
        for (const auto& replayed : {nvm::replay(image, recorded, {}, limited(nullptr, 0, {}, false, true)),
                                     nvm::replay(image, nvm::read_trace(traced), {}, limited(cache, tier, {}, true, false))}) {
            check(replayed.matches, name + ": replay: " + replayed.difference);
            check_equal(replayed.trace.steps, whole.result.steps, name + ": replayed steps");
        }
        for (std::uint64_t part = 1; part < 12; ++part) {
            for (const bool cancel : {false, true}) {
                const auto at = whole.result.steps * part / 12;
                const auto [error, step] = ends(cache, tier, at, cancel);
                // The first reading past `at` cancels, the next one sees it.
                check(error == (cancel ? "request cancelled" : "request deadline passed") && step >= at &&
                          step <= at + (cancel ? 2 : 1) * t3::append_run_clock_interval,
                      name + ": a request that ends from step " + std::to_string(at) + ": " + error + " at " + std::to_string(step));
                if (tier < 2) continue;
                // The shadow has no request and stops its runs where these did.
                std::vector<std::string> reports;
                nvm::TierShadowHooks hooks;
                hooks.report = [&](const std::string& text) { reports.push_back(text); };
                hooks.notice = hooks.report;
                const auto watched = ends(cache, tier, at, cancel, &hooks);
                check(reports.empty() && hooks.syncs != 0 && watched.first == error,
                      name + ": the shadow of a request that ends from step " + std::to_string(at) +
                          (reports.empty() ? "" : ": " + reports.front()));
            }
        }
    };
    compare(nullptr, 0, "tier 0");
    for (const auto mode : {Tier3::Native, Tier3::Interp, Tier3::Off}) {
        nvm::TierCache cache(image, kernel_options(mode));
        for (int warm = 0; warm < 2; ++warm) run_captured(image, kernel_limits(&cache), std::nullopt, {});
        compare(&cache, 1, "tier 1" + mode_name(mode));
        compare(&cache, 2, "append runs" + mode_name(mode));
    }
}

nvr::Image text_kernels_image(const Environment& environment, bool tasks = false) {
    const auto dir = backend_dir(environment) / "tier3";
    return build_program({dir / (tasks ? "text-kernels-tasks.nra" : "text-kernels.nra"), dir / "text-kernel-work.nra"});
}

// `model` with each call of to_ascii_lower and to_ascii_upper as two
// kernels in the caller: a search of the text for itself, which machine code
// makes and counts, and the one that makes the text. The format allows it; the
// library keeps each kernel in a function of its own.
nvr::Image searches_before_texts(nvr::Image model) {
    const auto calls = [&](const nvr::Exit& exit, const char* kernel) {
        return exit.kind == nvr::ExitKind::State && exit.operation == nvr::StateOp::Kernel && model.kernels[exit.immediate].name == kernel;
    };
    std::optional<nvr::Exit> search;
    std::map<std::uint32_t, nvr::Exit> wrapped;
    for (std::uint32_t f = 0; f < model.functions.size(); ++f) {
        const auto& exit = model.functions[f].blocks.front().exits.front();
        if (calls(exit, "neura.text.last_index_of")) search = exit;
        if (calls(exit, "neura.text.ascii_lower") || calls(exit, "neura.text.ascii_upper")) wrapped.emplace(f, exit);
    }
    check(search && search->arguments.size() == 2 && wrapped.size() == 2, "the program has the three kernels");
    std::size_t replaced = 0;
    for (auto& function : model.functions) {
        const auto blocks = function.blocks.size();
        for (std::size_t b = 0; b < blocks; ++b) {
            auto& exits = function.blocks[b].exits;
            if (exits.front().kind != nvr::ExitKind::Call || !wrapped.contains(exits.front().target)) continue;
            const auto call = exits.front();
            // The text's block has no graph of its own, as a wrapper's return.
            auto text = model.functions[call.target].blocks.back();
            text.exits = {wrapped.at(call.target)};
            text.exits.front().arguments = call.arguments;
            text.exits.front().result_slot = call.result_slot;
            text.exits.front().resume = call.resume;
            auto& exit = exits.front();
            const auto assignments = exit.assignments;
            exit = *search;
            exit.arguments = {call.arguments.front(), call.arguments.front()};
            exit.assignments = assignments;
            exit.result_slot = static_cast<std::uint32_t>(function.frame_types.size());
            exit.resume = static_cast<std::uint32_t>(function.blocks.size());
            function.frame_types.push_back(model.kernels[search->immediate].result_type);
            function.blocks.push_back(std::move(text));
            ++replaced;
        }
    }
    check(replaced >= 3, "calls of the two functions were replaced");
    return nvr::load(nvr::encode(model));
}

// The calls that went to the helper in a run of 10 rounds and in one of 28.
// Machine code calls a kernel directly where the heap has native allocation.
// Elsewhere, as under AddressSanitizer, every round goes to the helper.
void check_helper_calls(const std::string& mode, std::uint64_t few, std::uint64_t many) {
    const auto counts = std::to_string(few) + " and " + std::to_string(many) + " times in the helper";
    if (nvm::Heap::native_allocation()) {
        check(few <= 6 && many <= few + 1, mode + ": the kernels are called directly, not " + counts);
    } else {
        check(few >= 10 && many >= few + 18, mode + ": every round calls the helper, not " + counts);
    }
}

// Kernels that make a text (text-kernels.nra): each mode with texts that are
// empty, short, up to a block's largest size, and past it.
NEURA_TEST(tier3, kernels_that_make_a_text_match_tier_0) {
    const auto image = text_kernels_image(environment);
    Kernels subject{image};
    for (const auto* mode : {"cases", "slice", "replaced", "encoded", "searched"}) {
        for (const auto* length : {"0", "1", "33", "300", "1019", "1020", "1024", "1025", "2020", "2048", "2100", "9000"}) {
            const Arguments arguments{mode, "12", length};
            const auto run = subject.compare(named(arguments), arguments);
            check(run.result.completed, named(arguments) + " completes");
        }
    }
    const auto tasks = text_kernels_image(environment, true);
    Kernels beside{tasks};
    for (const auto* length : {"1", "33", "300", "1024", "2100", "9000"}) {
        const Arguments arguments{"12", length};
        check(beside.compare("tasks " + named(arguments), arguments).result.completed, "tasks complete");
    }
    for (int again = 0; again < 3; ++again) subject.compare("growing", {"growing", "11", "33"});
    // From the first radix that the kernel refuses on, the run traps.
    for (int radix = 0; radix <= 8; ++radix) {
        const Arguments arguments{"formatted", "30", std::to_string(radix)};
        check_equal(subject.compare(named(arguments), arguments).result.completed, radix <= 5, named(arguments) + " completes");
    }
    if (!machine_code_runs()) return;
    // The first call of each kernel makes its plan in the helper; after that
    // only a text that does not fit before the next collection, or is the
    // first of its size, goes there.
    for (const auto* mode : {"cases", "replaced", "encoded", "searched", "formatted"}) {
        nvm::TierCache cache(image, kernel_options(Tier3::Native));
        const auto run = [&](const char* rounds) {
            const auto before = cache.statistics().native.kernel_helpers;
            const auto done = run_captured(image, kernel_limits(&cache), std::nullopt,
                                           {mode, rounds, std::string(mode) == "formatted" ? "0" : "40"});
            check(done.result.completed, std::string(mode) + " completes");
            return cache.statistics().native.kernel_helpers - before;
        };
        for (int warm = 0; warm < 3; ++warm) run("20");
        const auto few = run("10");
        const auto many = run("28");
        check(cache.statistics().native.steps > 0, std::string(mode) + ": machine code ran");
        check_helper_calls(mode, few, many);
    }
}

// `subject` with every step limit of its last steps, heap limit of its last
// cells and number of handles, and with quanta, a profile and concurrent
// collections.
static void check_stops_where_tier_0_does(Kernels& subject, const std::string& label, const Arguments& arguments) {
    subject.compare(label, arguments);
    const auto whole = subject.compare(label + " again", arguments).result;
    const auto from = [](std::uint64_t all, std::uint64_t last) { return all > last ? all - last : 1; };
    for (auto steps = from(whole.steps, 400); steps <= whole.steps + 1; ++steps) {
        subject.compare(label + " with " + std::to_string(steps) + " steps", arguments,
                        [&](nvm::RunLimits& limits) { limits.max_steps = steps; });
    }
    // Every way in which the heap can be full, or a collection be due, at
    // a call: the cells of the last texts.
    for (auto cells = from(whole.peak_heap_cells, 200); cells <= whole.peak_heap_cells + 1; ++cells) {
        subject.compare(label + " with " + std::to_string(cells) + " cells", arguments,
                        [&](nvm::RunLimits& limits) { limits.max_heap_cells = cells; });
    }
    for (std::uint64_t handles = 1; handles <= 160; ++handles) {
        subject.compare(label + " with " + std::to_string(handles) + " handles", arguments,
                        [&](nvm::RunLimits& limits) { limits.max_handles = handles; });
    }
    for (const std::uint64_t quantum : {1ULL, 2ULL, 3ULL, 7ULL, 64ULL, 1'024ULL}) {
        subject.compare(label + " with quantum " + std::to_string(quantum), arguments,
                        [&](nvm::RunLimits& limits) { limits.task_quantum = quantum; });
    }
    subject.compare(label + " profiled", arguments, [](nvm::RunLimits& limits) { limits.profile = true; });
    for (int i = 0; i < 2; ++i) {
        subject.compare(label + " with concurrent collections", arguments,
                        [](nvm::RunLimits& limits) { limits.gc = nvm::GCMode::Concurrent; });
    }
}

NEURA_TEST(tier3, kernels_that_make_a_text_stop_where_tier_0_does_at_every_limit) {
    const auto library = text_kernels_image(environment);
    const auto tasks = text_kernels_image(environment, true);
    const auto library_searched = searches_before_texts(library);
    const auto tasks_searched = searches_before_texts(tasks);
    struct Case {
        const nvr::Image& image;
        Arguments arguments;
    };
    for (const auto& [image, arguments] :
         std::vector<Case>{{library, {"cases", "4", "130"}}, {library, {"replaced", "3", "42"}}, {library, {"encoded", "4", "90"}},
                           {library, {"formatted", "6", "0"}}, {library, {"formatted", "4", "34"}}, {library, {"searched", "4", "700"}},
                           {library, {"cases", "3", "2100"}}, {tasks, {"3", "130"}},
                           {library_searched, {"cases", "4", "400"}}, {library_searched, {"searched", "4", "700"}},
                           {tasks_searched, {"3", "400"}}}) {
        Kernels subject{image};
        const auto label = named(arguments) + (&image == &library_searched || &image == &tasks_searched ? ", after a search" : "");
        check_stops_where_tier_0_does(subject, label, arguments);
    }
}

nvr::Image byte_kernels_image(const Environment& environment, bool tasks = false) {
    const auto dir = backend_dir(environment) / "tier3";
    return build_program({dir / (tasks ? "byte-kernels-tasks.nra" : "byte-kernels.nra"), dir / "byte-kernel-work.nra"});
}

// Kernels that make a byte list (byte-kernels.nra): each mode with lists that
// are empty, short, around a block's largest size, and past it.
NEURA_TEST(tier3, kernels_that_make_a_byte_list_match_tier_0) {
    const auto image = byte_kernels_image(environment);
    Kernels subject{image};
    for (const auto* mode : {"decoded", "refused", "digested"}) {
        for (const auto* length : {"0", "1", "2", "3", "33", "300", "1019", "1023", "1024", "1025", "2047", "2049", "5000"}) {
            const Arguments arguments{mode, "12", length};
            check(subject.compare(named(arguments), arguments).result.completed, named(arguments) + " completes");
        }
    }
    const auto tasks = byte_kernels_image(environment, true);
    Kernels beside{tasks};
    for (const auto* length : {"0", "1", "33", "300", "1024", "5000"}) {
        const Arguments arguments{"12", length};
        check(beside.compare("tasks " + named(arguments), arguments).result.completed, "tasks complete");
    }
    if (!machine_code_runs()) return;
    // As for the kernels that make a text.
    for (const auto* mode : {"decoded", "refused", "digested"}) {
        nvm::TierCache cache(image, kernel_options(Tier3::Native));
        const auto run = [&](const char* rounds) {
            const auto before = cache.statistics().native.kernel_helpers;
            const auto done = run_captured(image, kernel_limits(&cache), std::nullopt, {mode, rounds, "40"});
            check(done.result.completed, std::string(mode) + " completes");
            return cache.statistics().native.kernel_helpers - before;
        };
        for (int warm = 0; warm < 3; ++warm) run("20");
        const auto few = run("10");
        const auto many = run("28");
        check(cache.statistics().native.steps > 0, std::string(mode) + ": machine code ran");
        check_helper_calls(mode, few, many);
    }
}

NEURA_TEST(tier3, kernels_that_make_a_byte_list_stop_where_tier_0_does_at_every_limit) {
    const auto library = byte_kernels_image(environment);
    const auto tasks = byte_kernels_image(environment, true);
    struct Case {
        const nvr::Image& image;
        Arguments arguments;
    };
    for (const auto& [image, arguments] :
         std::vector<Case>{{library, {"decoded", "4", "40"}}, {library, {"decoded", "2", "0"}}, {library, {"refused", "3", "30"}},
                           {library, {"digested", "4", "40"}}, {tasks, {"3", "30"}}}) {
        Kernels subject{image};
        check_stops_where_tier_0_does(subject, named(arguments), arguments);
    }
}

// A request's clock is read at the steps it is read at without native code's
// direct calls: at most an interval apart, the kernels' steps counted, and a
// deadline stops the run there.
static void check_a_request_reads_its_clock_between_direct_kernel_calls(const nvr::Image& image) {
    const auto long_text = letters(5000);
    const Arguments arguments{"texts", "400", long_text, letters(5000, '~')};
    for (const auto mode : {Tier3::Native, Tier3::Interp}) {
        nvm::TierCache cache(image, kernel_options(mode));
        for (int warm = 0; warm < 2; ++warm) run_captured(image, kernel_limits(&cache), std::nullopt, arguments);
        for (const std::int64_t deadline : {std::int64_t{1}, std::int64_t{30'000}, std::int64_t{100'000}, std::numeric_limits<std::int64_t>::max()}) {
            std::vector<std::uint64_t> reads;
            std::atomic<bool> cancelled{false};
            const nvm::Execution* running = nullptr;
            const std::function<std::int64_t()> clock = [&] {
                reads.push_back(running ? running->steps() : 0);
                return static_cast<std::int64_t>(reads.back());
            };
            auto limits = kernel_limits(&cache);
            limits.request_cancelled = &cancelled;
            limits.request_deadline = deadline;
            limits.request_clock = &clock;
            nvm::Execution execution(image, arguments, limits);
            running = &execution;
            std::string error;
            try {
                while (execution.advance().kind == nvm::Event::Kind::HostRequest) execution.complete(nvm::HostCompletion::ok());
            } catch (const std::exception& thrown) {
                error = thrown.what();
            }
            const auto label = std::string(mode == Tier3::Native ? "machine code" : "the IR interpreter") + ", deadline " + std::to_string(deadline);
            check_equal(error, std::string(deadline == std::numeric_limits<std::int64_t>::max() ? "" : "request deadline passed"),
                        label + ": how the run ends");
            // The IR interpreter serves no requests: after a function's steps
            // it reads the clock only at the next place that asks for room.
            if (mode != Tier3::Native) continue;
            // The kernel that crosses the interval runs to its end.
            const std::uint64_t slack = 1 + 5000 / 16 + 64;
            for (std::size_t i = 1; i < reads.size(); ++i) {
                check(reads[i] - reads[i - 1] <= t3::clock_interval + slack,
                      label + ": the clock is read within an interval, not after " + std::to_string(reads[i] - reads[i - 1]));
            }
            if (!error.empty()) {
                check(execution.steps() <= static_cast<std::uint64_t>(deadline) + t3::clock_interval + slack,
                      label + ": the run stops within an interval, not at " + std::to_string(execution.steps()));
            }
        }
        check_native_form(image, cache, "requests");
    }
}

NEURA_TEST(tier3, a_request_reads_its_clock_between_direct_kernel_calls) {
    check_a_request_reads_its_clock_between_direct_kernel_calls(kernels_image(environment));
}

NEURA_TEST(tier3, a_request_reads_its_clock_between_direct_kernel_calls_without_tasks) {
    check_a_request_reads_its_clock_between_direct_kernel_calls(
        without_tasks(kernels_image(environment)));
}

NEURA_TEST(tier3, the_verifier_rejects_a_direct_kernel_call_that_is_not_the_tables) {
    for (const auto variant : {t3::Variant::Standard, t3::Variant::Tasks}) {
        const auto all = kernel_ir(environment, variant);
        // Rejects a corruption of the first program that calls `kernel`, for
        // the reason `says`: one corruption can break several rules.
        const auto rejects = [&](const std::string& kernel, const std::string& rule, const std::string& says, const std::string& what,
                                 const std::function<void(t3::Function&, std::uint32_t)>& corrupt) {
            for (const auto& program : all.programs) {
                const auto id = find_call(program->ir, kernel);
                if (id == t3::none) continue;
                const auto clean = t3::verify(all.image, program->ir);
                check(clean.empty(), what + ": the unmodified IR verifies" + (clean.empty() ? "" : ": " + clean.front()));
                auto copy = program->ir;
                corrupt(copy, id);
                const auto violations = t3::verify(all.image, copy);
                check(std::any_of(violations.begin(), violations.end(),
                                  [&](const std::string& v) { return v.rfind(rule + ":", 0) == 0 && v.find(says) != std::string::npos; }),
                      what + ": " + rule + " rejects the corrupted IR" +
                          (violations.empty() ? ": nothing was reported" : ": it reported " + violations.front()));
                return;
            }
            check(false, "a program calls " + kernel + " directly");
        };
        const auto before = [](t3::Function& ir, std::uint32_t id, t3::Inst in) {
            const auto made = static_cast<std::uint32_t>(ir.insts.size());
            in.origin_block = ir.insts[id].origin_block;
            in.origin_function = ir.insts[id].origin_function;
            ir.insts.push_back(std::move(in));
            for (auto& block : ir.blocks) {
                const auto place = std::find(block.insts.begin(), block.insts.end(), id);
                if (place != block.insts.end()) {
                    block.insts.insert(place, made);
                    return made;
                }
            }
            check(false, "the call is in a block");
            return made;
        };
        const auto constant = [](std::uint64_t bits) {
            t3::Inst in;
            in.op = t3::Op::Const;
            in.type = {t3::Type::Int, 64};
            in.imm = bits;
            return in;
        };
        const std::string compare = "neura.text.compare";
        const std::string search = "neura.text.index_of";
        rejects("neura.math.hypot", "V17", "the table does not allow", "a kernel that allocates or writes", [](t3::Function& ir, std::uint32_t id) {
            // One with as many operands, so that nothing but its row is wrong.
            for (std::uint32_t k = 0; k < kernels::kKernelCount; ++k) {
                const auto& info = kernels::kKernels[k];
                if (t3::detail::pure_kernel(info) || t3::detail::pure_kernel_operands(info) != ir.insts[id].count) continue;
                ir.insts[id].imm = k;
                return;
            }
            check(false, "the table has such a kernel");
        });
        rejects(compare, "V17", "the table does not allow", "no kernel of the table", [](t3::Function& ir, std::uint32_t id) {
            ir.insts[id].imm = kernels::kKernelCount;
        });
        rejects(compare, "V17", "the table does not allow", "an operand short", [](t3::Function& ir, std::uint32_t id) { --ir.insts[id].count; });
        rejects(compare, "V17", "not the one of its text", "the other text's length", [](t3::Function& ir, std::uint32_t id) {
            const auto& in = ir.insts[id];
            ir.extras[in.extra + 1] = ir.extras[in.extra + 3];
        });
        rejects(compare, "V17", "not the one of its text", "a length from nowhere", [&](t3::Function& ir, std::uint32_t id) {
            const auto length = before(ir, id, constant(8));
            ir.extras[ir.insts[id].extra + 3] = length;
        });
        rejects(compare, "V17", "does not charge", "no charge", [](t3::Function& ir, std::uint32_t id) {
            ir.insts[id].operands[2] = ir.states[ir.insts[id].state].kernel_steps;
        });
        rejects(compare, "V17", "does not charge", "a charge without the length", [&](t3::Function& ir, std::uint32_t id) {
            const auto one = before(ir, id, constant(1));
            t3::Inst sum;
            sum.op = t3::Op::Lift;
            sum.lifted.op = lift::Opcode::AddWrapping;
            sum.lifted.width = 64;
            sum.type = {t3::Type::Int, 64};
            sum.operands[0] = ir.states[ir.insts[id].state].kernel_steps;
            sum.operands[1] = one;
            ir.insts[id].operands[2] = before(ir, id, sum);
        });
        // starts_with charges by its prefix, ends_with takes the same operands
        // and does too; contains charges by the whole text.
        rejects("neura.text.starts_with", "V17", "does not charge", "another kernel's charge", [](t3::Function& ir, std::uint32_t id) {
            ir.insts[id].imm = kernel_index("neura.text.contains");
        });
        rejects("neura.math.sin", "V17", "does not charge", "a cheaper kernel's charge", [](t3::Function& ir, std::uint32_t id) {
            ir.insts[id].imm = kernel_index("neura.math.tanh");
        });
        rejects(search, "V17", "counts other blocks", "a charge from another block count", [&](t3::Function& ir, std::uint32_t id) {
            t3::Inst counted;
            counted.op = t3::Op::CounterAdd;
            counted.type = {t3::Type::Int, 64};
            counted.operands[0] = ir.insts[id].operands[0];
            counted.imm = 1;
            ir.insts[id].operands[0] = before(ir, id, counted);
        });
        rejects(compare, "V2", "not its kernel's", "a result of another type", [](t3::Function& ir, std::uint32_t id) {
            ir.insts[id].type = {t3::Type::Int, 64};
        });
        rejects("neura.math.hypot", "V2", "as a float64", "an integer as a float", [&](t3::Function& ir, std::uint32_t id) {
            t3::Inst sum;
            sum.op = t3::Op::Lift;
            sum.lifted.op = lift::Opcode::AddWrapping;
            sum.lifted.width = 64;
            sum.type = {t3::Type::Int, 64};
            sum.operands[0] = sum.operands[1] = before(ir, id, constant(1));
            const auto bits = before(ir, id, sum);
            ir.extras[ir.insts[id].extra] = bits;
        });
        // A kernel with an outcome: its words, and the object made of them.
        const std::string parse = "neura.integer.parse_i64";
        const auto next = [](const t3::Function& ir, std::uint32_t id, t3::Op op) {
            for (const auto& block : ir.blocks) {
                const auto place = std::find(block.insts.begin(), block.insts.end(), id);
                if (place == block.insts.end()) continue;
                const auto found = std::find_if(place, block.insts.end(), [&](std::uint32_t other) { return ir.insts[other].op == op; });
                if (found != block.insts.end()) return *found;
            }
            check(false, "the outcome's code follows its call");
            return id;
        };
        rejects(parse, "V2", "of a kernel's outcome", "a third word", [&](t3::Function& ir, std::uint32_t id) {
            ir.insts[next(ir, id, t3::Op::ResultWord)].imm = 3;
        });
        rejects(parse, "V2", "which may write the words", "a second call before the words are read", [&](t3::Function& ir, std::uint32_t id) {
            const auto again = ir.insts[id];
            before(ir, next(ir, id, t3::Op::ResultWord), again);
        });
        rejects(compare, "V2", "is not the word of a call", "a word of a kernel without an outcome", [&](t3::Function& ir, std::uint32_t id) {
            t3::Inst word;
            word.op = t3::Op::ResultWord;
            word.operands[0] = id;
            word.imm = 1;
            word.type = {t3::Type::Int, 64};
            for (auto& block : ir.blocks) {
                const auto place = std::find(block.insts.begin(), block.insts.end(), id);
                if (place == block.insts.end()) continue;
                ir.insts.push_back(word);
                block.insts.insert(place + 1, static_cast<std::uint32_t>(ir.insts.size() - 1));
                return;
            }
        });
        rejects(parse, "V2", "does not give every field a value", "an object with a field short", [&](t3::Function& ir, std::uint32_t id) {
            --ir.insts[next(ir, id, t3::Op::AllocObject)].count;
        });
        rejects(parse, "V2", "gives field 0 a", "the fields in another order", [&](t3::Function& ir, std::uint32_t id) {
            const auto& made = ir.insts[next(ir, id, t3::Op::AllocObject)];
            std::swap(ir.extras[made.extra], ir.extras[made.extra + 2]);
        });
        rejects(parse, "V17", "does not charge", "no charge for a parse", [](t3::Function& ir, std::uint32_t id) {
            ir.insts[id].operands[2] = ir.states[ir.insts[id].state].kernel_steps;
        });
        rejects(search, "V8", "(purekernel)", "a room for no block", [](t3::Function& ir, std::uint32_t id) { ir.insts[id].aux = 0; });
        rejects(compare, "V3", "(purekernel)", "no frame state", [](t3::Function& ir, std::uint32_t id) { ir.insts[id].state = t3::none; });
        rejects(compare, "V12", "(purekernel)", "a text whose kind nothing checked", [](t3::Function& ir, std::uint32_t id) {
            const auto entry = ir.extras[ir.insts[id].extra];
            for (auto& block : ir.blocks) {
                std::erase_if(block.insts, [&](std::uint32_t other) {
                    const auto& in = ir.insts[other];
                    return in.op == t3::Op::CheckKind && in.operands[0] == entry;
                });
            }
        });
    }
}

NEURA_TEST(tier3, the_verifier_rejects_a_text_kernel_that_is_not_its_exits) {
    const auto calls = [](const t3::Function& ir) {
        std::vector<std::uint32_t> found;
        for (const auto& block : ir.blocks) {
            for (const auto id : block.insts) {
                if (ir.insts[id].op == t3::Op::FastOp && t3::charges_steps(ir.insts[id].imm)) found.push_back(id);
            }
        }
        return found;
    };
    struct Case {
        nvr::Image image;
        std::vector<Arguments> arguments;
        std::size_t kernels;
    };
    // Lower, upper, replace, hex, base64 and the two formats; the two
    // decoders, hex and base64 for them, and the two digests.
    const std::vector<Case> cases{
        {text_kernels_image(environment),
         {{"cases", "3", "9"}, {"replaced", "3", "9"}, {"encoded", "3", "9"}, {"formatted", "3", "0"}, {"searched", "3", "9"}}, 7},
        {byte_kernels_image(environment), {{"decoded", "3", "9"}, {"refused", "3", "9"}, {"digested", "3", "9"}}, 6}};
    for (const auto variant : {t3::Variant::Standard, t3::Variant::Tasks}) for (const auto& subject : cases) {
        const auto all = ir_of(subject.image, variant, subject.arguments, [&](const t3::Function& ir) { return !calls(ir).empty(); });
        std::set<std::uint64_t> kernels;
        for (const auto& program : all.programs) {
            const auto clean = t3::verify(all.image, program->ir);
            check(clean.empty(), "the unmodified IR verifies" + (clean.empty() ? "" : ": " + clean.front()));
            for (const auto id : calls(program->ir)) kernels.insert((program->ir.insts[id].imm >> 40) & 0xFFU);
            const auto rejects = [&](const std::string& rule, const std::string& says, const std::string& what,
                                     const std::function<void(t3::Function&, std::uint32_t)>& corrupt) {
                auto copy = program->ir;
                corrupt(copy, calls(copy).front());
                const auto violations = t3::verify(all.image, copy);
                check(std::any_of(violations.begin(), violations.end(),
                                  [&](const std::string& v) { return v.rfind(rule + ":", 0) == 0 && v.find(says) != std::string::npos; }),
                      what + ": " + rule + " rejects the corrupted IR" +
                          (violations.empty() ? ": nothing was reported" : ": it reported " + violations.front()));
            };
            rejects("V17", "does not allow", "another kernel", [](t3::Function& ir, std::uint32_t id) { ir.insts[id].imm ^= std::uint64_t{1} << 40; });
            rejects("V17", "does not allow", "another type of its result", [](t3::Function& ir, std::uint32_t id) { ir.insts[id].imm ^= 1U << 8; });
            rejects("V17", "does not allow", "another type of its bytes", [](t3::Function& ir, std::uint32_t id) { ir.insts[id].imm ^= std::uint64_t{1} << 48; });
            rejects("V17", "does not allow", "an operand short", [](t3::Function& ir, std::uint32_t id) { --ir.insts[id].count; });
            rejects("V17", "in an inlined callee", "a frame inside another", [](t3::Function& ir, std::uint32_t id) {
                ir.states.push_back(ir.states[ir.insts[id].state]);
                ir.states[ir.insts[id].state].caller = static_cast<std::uint32_t>(ir.states.size() - 1);
            });
            rejects("V17", "counts other blocks", "another block count", [](t3::Function& ir, std::uint32_t id) {
                auto& in = ir.insts[id];
                in.operands[0] = ir.insts[in.operands[0]].operands[0];
            });
            rejects("V8", "charges steps", "no checkpoint after it", [](t3::Function& ir, std::uint32_t id) {
                for (auto& block : ir.blocks) {
                    if (std::ranges::find(block.insts, id) == block.insts.end()) continue;
                    for (const auto next : block.succs) {
                        std::erase_if(ir.blocks[next].insts, [&](std::uint32_t other) { return ir.insts[other].op == t3::Op::Budget; });
                    }
                }
            });
        }
        check_equal(kernels.size(), subject.kernels, "the kernels that are tried before their helper");
    }
}

} // namespace neura::testing
