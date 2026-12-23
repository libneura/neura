// A structure-aware mutation fuzzer for NVR images (docs/design/MemorySafety031.md,
// phase 2; tests/fuzz/README.md). It drives load -> run at tier 0 -> run at tier 2
// with tier 3 on its IR interpreter, under small limits, and reports a crash, a
// sanitizer report, an internal error, a hang or a difference between the tiers.
//
//   neura_image_fuzz replay <file-or-directory>...
//       Runs every .nvr once in this process, twice per tier, and fails on an
//       internal error or a difference. The CTest entry image-fuzz-corpus.
//   neura_image_fuzz clamps [--seed N] [--iterations N] [--keep DIR] <file-or-directory>...
//       Mutates the seeds with the append-run focus, in this process, and
//       checks that each loaded mutant ends the same at tier 1 with managed
//       list runs batched and taken element by element (a block observer),
//       under its limits and under step and heap limits swept through the run.
//       Fails on a difference or when no mutant batched a run. The CTest entry
//       image-fuzz-append-runs.
//   neura_image_fuzz run --seeds <directory> --out <directory> [--seed N]
//                        [--iterations N] [--hours H] [--focus NAME] [--native]
//       Mutates the seeds, each input in a child process with a time limit.
//       Findings go to <out>/findings with the child's log. A summary of the
//       executions and findings is printed at the end; no timing of the
//       product is printed.
//
// Everything a run does is a function of the seed and the iteration number.

#include "nvm/host.hpp"
#include "nvm/machine.hpp"
#include "nvm/tier1.hpp"
#include "nvr/format.hpp"
#include "nvr/image.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <string>
#include <tuple>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace neura;
using Bytes = std::vector<std::uint8_t>;

namespace {

// --- Running one image --------------------------------------------------------------------

// Answers a request of an import with no result (a console write) with
// success, so that programs run past their output, and every other request
// with an error completion of no payload: no capability is reachable.
class Refusing final : public nvm::HostService {
public:
    Refusing(nvm::HostSignature signature, bool succeeds) : signature_(std::move(signature)), succeeds_(succeeds) {}
    const nvm::HostSignature& signature() const override { return signature_; }
    nvm::HostCompletion invoke(const nvm::HostRequest&) override {
        return succeeds_ ? nvm::HostCompletion::ok() : nvm::HostCompletion::failed({1, {}, {}});
    }

private:
    nvm::HostSignature signature_;
    bool succeeds_;
};

struct Outcome {
    enum class Kind { Rejected, Completed, Trapped, Internal };
    Kind kind = Kind::Rejected;
    std::int32_t status = 0;
    nvm::TrapKind trap = nvm::TrapKind::Program;
    std::uint64_t steps = 0;
    std::string detail;
    // Set for an image with tasks: its peak heap cells, which hold the cells
    // of every frame, and its peak task count. The trap's text counts too.
    bool tasks = false;
    std::uint64_t peak_cells = 0;
    std::uint64_t peak_tasks = 0;

    bool same_as(const Outcome& other) const {
        return kind == other.kind && status == other.status && trap == other.trap && steps == other.steps &&
               peak_cells == other.peak_cells && peak_tasks == other.peak_tasks && (!tasks || detail == other.detail);
    }
    std::string describe() const {
        const auto cells = tasks ? ", " + std::to_string(peak_cells) + " cells, " + std::to_string(peak_tasks) + " tasks" : "";
        switch (kind) {
        case Kind::Rejected: return "rejected: " + detail;
        case Kind::Completed:
            return "completed with " + std::to_string(status) + " after " + std::to_string(steps) + " steps" + cells;
        case Kind::Trapped:
            return "trapped " + std::string(nvm::describe(trap)) + " (" + detail + ") after " + std::to_string(steps) +
                   " steps" + cells;
        case Kind::Internal: return "internal error: " + detail;
        }
        return "?";
    }
};

// --native: tier 3 as machine code (Linux x86-64 only) and the region JIT on,
// instead of tier 3's IR interpreter with the JIT off.
bool native_code = false;

nvm::RunLimits small_limits() {
    nvm::RunLimits limits;
    limits.max_steps = 4000;
    limits.max_frames = 64;
    limits.max_heap_cells = 1U << 16;
    limits.max_stack_cells = 1U << 14;
    limits.max_handles = 1U << 16;
    limits.max_tasks = 32;
    limits.max_queued_messages = 64;
    limits.max_pending_requests = 16;
    limits.jit = native_code ? jit::Mode::On : jit::Mode::Off;
    return limits;
}

nvm::TierOptions eager_tiers() {
    nvm::TierOptions options;
    options.hint_after = 1;
    options.search_after = 1;
    options.region_after = 1;
    options.programs = nvm::TierOptions::Programs::On;
    options.tier3 = native_code ? nvm::TierOptions::Tier3::Native : nvm::TierOptions::Tier3::Interp;
    options.native_after = 1;
    return options;
}

// The quantum and the heap limit an image with tasks runs under: a poll ends a
// turn, and a frame's cells reach the limit, at other places for each variant.
struct TaskLimits {
    std::uint64_t quantum = 1'024;
    std::uint64_t heap_cells = 1U << 16;
};

TaskLimits task_limits(std::uint64_t variant) {
    constexpr std::array<std::uint64_t, 7> quanta{1, 2, 3, 7, 16, 64, 1'024};
    constexpr std::array<std::uint64_t, 5> cells{1U << 16, 2'000, 700, 300, 1U << 16};
    return {quanta[variant / 2 % quanta.size()], cells[variant / 14 % cells.size()]};
}

Outcome run_once(const nvr::Image& image, std::uint8_t tier, std::uint32_t workers, const TaskLimits& tasks) {
    Outcome outcome;
    outcome.tasks = image.transferable_layouts.has_value();
    std::vector<std::unique_ptr<Refusing>> services;
    nvm::Bindings bindings;
    for (const auto& import : image.imports) {
        nvm::HostSignature signature;
        signature.name = import.name;
        signature.version = import.interface_version;
        const bool void_result = import.success_type < image.types.size() &&
                                 image.types[import.success_type].kind == nvr::TypeKind::Void &&
                                 import.name.rfind("neura.process.", 0) != 0;
        services.push_back(std::make_unique<Refusing>(std::move(signature), void_result));
        bindings.services.push_back(services.back().get());
    }
    auto limits = small_limits();
    limits.tier = tier;
    limits.parallel_workers = workers;
    if (outcome.tasks) {
        limits.task_quantum = tasks.quantum;
        limits.max_heap_cells = tasks.heap_cells;
    }
    std::unique_ptr<nvm::TierCache> cache;
    if (tier > 0) {
        cache = std::make_unique<nvm::TierCache>(image, eager_tiers());
        limits.tier_cache = cache.get();
    }
    const std::array<std::string, 2> arguments{"a", "7"};
    try {
        const auto result = nvm::run(image, bindings, arguments, limits);
        outcome.steps = result.steps;
        if (outcome.tasks) {
            outcome.peak_cells = result.peak_heap_cells;
            outcome.peak_tasks = result.peak_tasks;
        }
        if (result.completed) {
            outcome.kind = Outcome::Kind::Completed;
            outcome.status = result.status;
        } else {
            outcome.kind = Outcome::Kind::Trapped;
            outcome.trap = result.trap.kind;
            outcome.status = nvm::exit_status(result.trap);
            outcome.detail = result.trap.detail;
        }
    } catch (const std::exception& error) {
        outcome.kind = Outcome::Kind::Internal;
        outcome.detail = error.what();
    }
    return outcome;
}

// What one input does: loaded or rejected, then the same at tier 0 and tier 2.
// Returns a description of a finding, or nothing.
std::optional<std::string> examine(const Bytes& bytes, std::uint64_t variant, bool repeat, std::string* summary = nullptr) {
    nvr::Image image;
    try {
        image = nvr::load(bytes);
    } catch (const nvr::LoadError& error) {
        if (summary) *summary = std::string("rejected: ") + error.what();
        return std::nullopt;
    } catch (const std::exception& error) {
        return std::string("the loader threw something other than LoadError: ") + error.what();
    }
    const auto tasks = task_limits(variant);
    const auto reference = run_once(image, 0, 1, tasks);
    if (summary) *summary = reference.describe();
    if (reference.kind == Outcome::Kind::Internal) return "tier 0: " + reference.describe();
    const std::uint32_t workers = (variant & 1U) != 0 ? 2 : 1;
    const auto tiered = run_once(image, 2, workers, tasks);
    if (!tiered.same_as(reference)) {
        return "tier 0 " + reference.describe() + ", tier 2 (" + std::to_string(workers) + " workers) " + tiered.describe();
    }
    if (repeat) {
        const auto again = run_once(image, 2, workers, tasks);
        if (!again.same_as(tiered)) return "a repeated tier 2 run differs: " + tiered.describe() + " then " + again.describe();
    }
    return std::nullopt;
}

// --- Mutation -----------------------------------------------------------------------------

constexpr std::array<std::string_view, 67> kernel_names{
    "neura.digest.sha256", "neura.digest.sha256_init", "neura.digest.sha256_update", "neura.digest.sha256_finish",
    "neura.digest.crc32", "neura.digest.crc32_update", "neura.encoding.utf8_validate", "neura.encoding.utf8_check",
    "neura.encoding.utf8_scalar_count", "neura.encoding.base64_encode", "neura.encoding.base64_decode",
    "neura.encoding.hex_encode", "neura.encoding.hex_decode", "neura.hash.string", "neura.hash.combine",
    "neura.hash.spread", "neura.hash.i64", "neura.hash.u64", "neura.hash.f64", "neura.hash.list_u8",
    "neura.hash.list_i64", "neura.hash.list_u64", "neura.hash.list_f64", "neura.integer.format_i64",
    "neura.integer.format_u64", "neura.integer.parse_i64", "neura.integer.parse_u64", "neura.math.sqrt",
    "neura.math.cbrt", "neura.math.hypot", "neura.math.exp", "neura.math.expm1", "neura.math.log",
    "neura.math.log1p", "neura.math.log10", "neura.math.log2", "neura.math.pow", "neura.math.sin", "neura.math.cos",
    "neura.math.tan", "neura.math.asin", "neura.math.acos", "neura.math.atan", "neura.math.atan2", "neura.math.sinh",
    "neura.math.cosh", "neura.math.tanh", "neura.math.to_radians", "neura.math.to_degrees", "neura.sort.i64",
    "neura.sort.u64", "neura.sort.f64", "neura.text.index_of", "neura.text.last_index_of", "neura.text.contains",
    "neura.text.starts_with", "neura.text.ends_with", "neura.text.compare", "neura.text.count",
    "neura.text.ascii_lower", "neura.text.ascii_upper", "neura.text.space_prefix_length",
    "neura.text.space_suffix_start", "neura.text.blank_prefix_length", "neura.text.blank_suffix_start",
    "neura.text.replace", "neura.text.split"};

enum class Focus { None, AppendRun, Results, Kernels, Hooks };

class Mutator {
public:
    Mutator(std::uint64_t seed, Focus focus) : random_(seed), focus_(focus) {}

    // std::mt19937_64 is the same everywhere, but a standard distribution is
    // not, so the reduction is done here: every platform makes the same
    // mutants from the same seed (the bias of `%` is far below 2^-40 here).
    std::uint64_t below(std::uint64_t n) { return n == 0 ? 0 : random_() % n; }
    bool chance(unsigned percent) { return below(100) < percent; }

    // A value an index or a count is likely to break at.
    std::uint32_t interesting(std::uint32_t size) {
        switch (below(9)) {
        case 0: return 0;
        case 1: return 1;
        case 2: return size == 0 ? 0 : size - 1;
        case 3: return size;
        case 4: return size + 1;
        case 5: return nvr::absent;
        case 6: return 0x7fffffffU;
        case 7: return static_cast<std::uint32_t>(below(64));
        default: return static_cast<std::uint32_t>(random_());
        }
    }

    // The last input's seed, by index.
    std::size_t last_seed = 0;

    // The seeds that already hold an exit of the focus operation.
    std::vector<std::size_t> focus_seeds;

    void find_focus_seeds(const std::vector<Bytes>& seeds) {
        const auto wanted = focus_ == Focus::AppendRun ? nvr::StateOp::AppendRun
                          : focus_ == Focus::Kernels   ? nvr::StateOp::Kernel
                                                       : nvr::StateOp::HookEnter;
        if (focus_ == Focus::None || focus_ == Focus::Results) return;
        for (std::size_t i = 0; i < seeds.size(); ++i) {
            try {
                const auto image = nvr::load(seeds[i]);
                const bool has = std::any_of(image.functions.begin(), image.functions.end(), [&](const nvr::Function& f) {
                    return std::any_of(f.blocks.begin(), f.blocks.end(), [&](const nvr::Block& b) {
                        return std::any_of(b.exits.begin(), b.exits.end(), [&](const nvr::Exit& e) {
                            if (focus_ == Focus::Hooks)
                                return e.kind == nvr::ExitKind::State &&
                                       (nvr::is_hook_operation(e.operation) || nvr::extended_reference_state(e));
                            return e.kind == nvr::ExitKind::State && e.operation == wanted;
                        });
                    });
                });
                if (has) focus_seeds.push_back(i);
            } catch (const std::exception&) {
            }
        }
    }

    Bytes mutate(const std::vector<Bytes>& seeds) {
        const bool planting = focus_ != Focus::None && focus_ != Focus::Results && chance(50);
        last_seed = planting && !focus_seeds.empty() && chance(80) ? focus_seeds[below(focus_seeds.size())]
                                                                   : static_cast<std::size_t>(below(seeds.size()));
        const auto& seed = seeds[last_seed];
        // A focus operation planted with typed operands and nothing else, so
        // that it reaches the loader's checks of that operation and the run.
        if (planting) {
            try {
                auto image = nvr::load(seed);
                plant(image);
                if (chance(30)) edit(image, seeds);
                return nvr::encode(image);
            } catch (const std::exception&) {
            }
        }
        if (chance(55)) {
            try {
                auto image = nvr::load(seed);
                const auto edits = 1 + below(4);
                for (std::uint64_t i = 0; i < edits; ++i) edit(image, seeds);
                return nvr::encode(image);
            } catch (const std::exception&) {
                // Not loadable, or the writer refuses the edit: mutate bytes.
            }
        }
        auto bytes = seed;
        const auto edits = 1 + below(6);
        for (std::uint64_t i = 0; i < edits; ++i) bytes_edit(bytes, seeds);
        return bytes;
    }

private:
    // The span of the section tagged `tag` in an encoded image, if any.
    static std::optional<std::pair<std::size_t, std::size_t>> section(const Bytes& bytes, std::string_view tag) {
        if (bytes.size() < 24) return std::nullopt;
        const auto u = [&](std::size_t at, int width) {
            std::uint64_t v = 0;
            for (int k = 0; k < width; ++k) v |= std::uint64_t{bytes[at + static_cast<std::size_t>(k)]} << (8 * k);
            return v;
        };
        const auto count = u(12, 4);  // magic, major, minor, profile, then the section count
        for (std::uint64_t i = 0; i < count && 24 + (i + 1) * 24 <= bytes.size(); ++i) {
            const auto at = static_cast<std::size_t>(24 + i * 24);
            if (std::string_view(reinterpret_cast<const char*>(bytes.data() + at), 4) != tag) continue;
            const auto offset = u(at + 8, 8);
            const auto size = u(at + 16, 8);
            if (offset > bytes.size() || size > bytes.size() - offset) return std::nullopt;
            return std::make_pair(static_cast<std::size_t>(offset), static_cast<std::size_t>(size));
        }
        return std::nullopt;
    }

    void bytes_edit(Bytes& bytes, const std::vector<Bytes>& seeds) {
        if (bytes.empty()) {
            bytes.push_back(static_cast<std::uint8_t>(below(256)));
            return;
        }
        // Aim at the FUNC record's result types and words (focus Results), or
        // anywhere.
        std::size_t start = 0;
        std::size_t size = bytes.size();
        bool in_functions = false;
        if (focus_ == Focus::Results || chance(15)) {
            if (const auto found = section(bytes, "FUNC")) {
                std::tie(start, size) = *found;
                in_functions = true;
            }
            // The first function record: its result type at +8, then (1.7)
            // the count and types of its further result words, which the
            // writer never encodes out of range.
            if (in_functions && focus_ == Focus::Results && size >= 24 && chance(50)) {
                const auto at = start + 8 + 4 * static_cast<std::size_t>(below(4));
                const auto value = interesting(64);
                for (std::size_t k = 0; k < 4; ++k) bytes[at + k] = static_cast<std::uint8_t>(value >> (8 * k));
                return;
            }
        }
        if (size == 0) return;
        const auto at = start + static_cast<std::size_t>(below(size));
        // Most edits keep the size, so that the header and the directory
        // still describe the image and the edit reaches the record decoders.
        static constexpr std::array<int, 4> in_place{0, 1, 2, 5};
        static constexpr std::array<int, 3> resizing{3, 4, 6};
        const int op = chance(85) ? in_place[below(in_place.size())] : resizing[below(resizing.size())];
        switch (op) {
        case 0: bytes[at] ^= static_cast<std::uint8_t>(1U << below(8)); break;
        case 1: bytes[at] = static_cast<std::uint8_t>(below(256)); break;
        case 2: {
            const auto value = interesting(static_cast<std::uint32_t>(below(64)));
            for (std::size_t k = 0; k < 4 && at + k < bytes.size(); ++k) bytes[at + k] = static_cast<std::uint8_t>(value >> (8 * k));
            break;
        }
        case 3: bytes.erase(bytes.begin() + static_cast<std::ptrdiff_t>(at),
                            bytes.begin() + static_cast<std::ptrdiff_t>(std::min<std::size_t>(bytes.size(), at + 1 + static_cast<std::size_t>(below(16)))));
            break;
        case 4: bytes.insert(bytes.begin() + static_cast<std::ptrdiff_t>(at), static_cast<std::size_t>(1 + below(8)), static_cast<std::uint8_t>(below(256)));
            break;
        case 5: {
            const auto& other = seeds[below(seeds.size())];
            if (other.empty()) break;
            const auto from = static_cast<std::size_t>(below(other.size()));
            const auto length = std::min<std::size_t>(other.size() - from, static_cast<std::size_t>(1 + below(32)));
            for (std::size_t k = 0; k < length && at + k < bytes.size(); ++k) bytes[at + k] = other[from + k];
            break;
        }
        default: bytes.resize(std::max<std::size_t>(1, at)); break;
        }
    }

    nvr::Value value(const nvr::Image& image, const nvr::Function& function) {
        nvr::Value v;
        switch (below(3)) {
        case 0:
            v.kind = nvr::ValueKind::Slot;
            v.index = static_cast<std::uint32_t>(below(function.frame_types.size() + 1));
            v.type = v.index < function.frame_types.size() && chance(85) ? function.frame_types[v.index]
                                                                       : interesting(static_cast<std::uint32_t>(image.types.size()));
            break;
        case 1:
            v.kind = nvr::ValueKind::Constant;
            v.index = static_cast<std::uint32_t>(below(image.constants.size() + 1));
            v.type = v.index < image.constants.size() && chance(85) ? image.constants[v.index].type
                                                                  : interesting(static_cast<std::uint32_t>(image.types.size()));
            break;
        default:
            v.kind = nvr::ValueKind::Lanes;
            v.index = interesting(64);
            v.type = static_cast<std::uint32_t>(below(image.types.size()));
            break;
        }
        return v;
    }

    // A slot or constant whose type `wanted` accepts, or a random value.
    template <typename Wanted>
    nvr::Value typed(const nvr::Image& image, const nvr::Function& function, Wanted wanted) {
        std::vector<nvr::Value> choices;
        for (std::uint32_t i = 0; i < function.frame_types.size(); ++i) {
            const auto t = function.frame_types[i];
            if (t < image.types.size() && wanted(image.types[t])) choices.push_back({nvr::ValueKind::Slot, t, i});
        }
        for (std::uint32_t i = 0; i < image.constants.size(); ++i) {
            const auto t = image.constants[i].type;
            if (t < image.types.size() && wanted(image.types[t])) choices.push_back({nvr::ValueKind::Constant, t, i});
        }
        if (choices.empty() || chance(5)) return value(image, function);
        return choices[below(choices.size())];
    }

    static bool kind_is(const nvr::Type& t, nvr::TypeKind kind, std::uint8_t width = 0) {
        return t.kind == kind && (width == 0 || t.width == width);
    }

    nvr::Exit* pick_exit(nvr::Image& image, nvr::Function*& function) {
        if (image.functions.empty()) return nullptr;
        function = &image.functions[below(image.functions.size())];
        if (function->blocks.empty()) return nullptr;
        auto& block = function->blocks[below(function->blocks.size())];
        if (block.exits.empty()) return nullptr;
        return &block.exits[below(block.exits.size())];
    }

    // An exit of a focus operation with operands drawn from the frame and the constants.
    void plant(nvr::Image& image) {
        nvr::Function* function = nullptr;
        nvr::Exit* exit = nullptr;
        // Prefer a function with a frame slot of the kind the operation reads
        // first (a list for append-run, an object for a hook).
        const auto wanted = focus_ == Focus::AppendRun ? nvr::TypeKind::List : nvr::TypeKind::Object;
        for (int attempt = 0; attempt < 64; ++attempt) {
            exit = pick_exit(image, function);
            if (!exit || focus_ == Focus::Kernels) break;
            const auto has = [&](auto predicate) {
                return std::any_of(function->frame_types.begin(), function->frame_types.end(), [&](std::uint32_t t) {
                    return t < image.types.size() && predicate(image.types[t]);
                });
            };
            const bool lists = has([&](const nvr::Type& t) { return t.kind == wanted; });
            const bool counters = focus_ != Focus::AppendRun ||
                                  has([](const nvr::Type& t) { return kind_is(t, nvr::TypeKind::Signed, 32); });
            if (lists && counters) break;
        }
        if (!exit) return;
        const auto resume = exit->resume;
        nvr::Exit planted;
        planted.kind = nvr::ExitKind::State;
        planted.resume = resume;
        planted.result_slot = function->frame_types.empty() || chance(20) ? nvr::absent
                                                                           : static_cast<std::uint32_t>(below(function->frame_types.size()));
        std::size_t arity = 0;
        switch (focus_) {
        case Focus::AppendRun: {
            // Most of the time, an existing append-run with one operand
            // swapped for another value of its type (its bounds for other
            // int32s, its list or source for another), or another kind: the
            // run's clamps meet bounds the converter never writes.
            if (chance(70)) {
                std::vector<std::pair<nvr::Function*, nvr::Exit*>> runs;
                for (auto& f : image.functions) {
                    for (auto& b : f.blocks) {
                        for (auto& e : b.exits) {
                            if (e.kind == nvr::ExitKind::State && e.operation == nvr::StateOp::AppendRun) runs.emplace_back(&f, &e);
                        }
                    }
                }
                if (!runs.empty()) {
                    auto [f, e] = runs[below(runs.size())];
                    if (chance(15) || e->arguments.empty()) {
                        e->immediate = static_cast<std::uint32_t>(below(5));
                    } else {
                        auto& argument = e->arguments[below(e->arguments.size())];
                        const auto type = argument.type;
                        argument = typed(image, *f, [&](const nvr::Type& t) { return type < image.types.size() && t == image.types[type]; });
                    }
                    return;
                }
            }
            // list, first, last (int32), then the run's operands
            // (loader.cpp, AppendRun), most of them of the right types.
            planted.operation = nvr::StateOp::AppendRun;
            planted.immediate = chance(95) ? static_cast<std::uint32_t>(below(5)) : interesting(5);
            const bool bytes_run = planted.immediate != 0;
            const auto list = typed(image, *function, [&](const nvr::Type& t) {
                return t.kind == nvr::TypeKind::List &&
                       (!bytes_run || (t.reference < image.types.size() && kind_is(image.types[t.reference], nvr::TypeKind::Unsigned, 8)));
            });
            planted.arguments.push_back(list);
            const auto i32 = [](const nvr::Type& t) { return kind_is(t, nvr::TypeKind::Signed, 32); };
            planted.arguments.push_back(typed(image, *function, i32));
            planted.arguments.push_back(typed(image, *function, i32));
            if (planted.immediate == 0) {
                const auto element = list.type < image.types.size() ? image.types[list.type].reference : 0;
                planted.arguments.push_back(typed(image, *function, [&](const nvr::Type& t) {
                    return element < image.types.size() && t == image.types[element];
                }));
            } else {
                planted.arguments.push_back(typed(image, *function, [](const nvr::Type& t) { return kind_is(t, nvr::TypeKind::Unsigned, 8); }));
                planted.arguments.push_back(typed(image, *function, [&](const nvr::Type& t) {
                    return planted.immediate == 1 ? t.kind == nvr::TypeKind::List : t.kind == nvr::TypeKind::Text;
                }));
            }
            planted.result_slot = nvr::absent;
            for (std::uint32_t i = 0; i < function->frame_types.size(); ++i) {
                const auto t = function->frame_types[i];
                if (t < image.types.size() && i32(image.types[t]) && (planted.result_slot == nvr::absent || chance(30))) {
                    planted.result_slot = i;
                }
            }
            arity = chance(10) ? below(3) : 0;
            image.minor_version = std::max<std::uint16_t>(image.minor_version, nvr::append_run_minor_version);
            break;
        }
        case Focus::Hooks: {
            // The class hook operations and the reference state forms of
            // images before 1.16 (docs/runtime/NVR.md, Class hooks (1.8)).
            const auto u32 = [](const nvr::Type& t) { return kind_is(t, nvr::TypeKind::Unsigned, 32); };
            const auto object = [](const nvr::Type& t) { return t.kind == nvr::TypeKind::Object; };
            const auto any = [](const nvr::Type&) { return true; };
            const auto small = [&] { return chance(85) ? static_cast<std::uint32_t>(below(4)) : interesting(2); };
            const auto form = below(100);
            if (form < 40) {
                // A policy word, a class reference, and a policy name constant.
                planted.operation = nvr::StateOp::HookEnter;
                planted.immediate = chance(90) ? static_cast<std::uint32_t>(below(2)) : interesting(2);
                planted.arguments.push_back(typed(image, *function, u32));
                planted.arguments.push_back(typed(image, *function, object));
                if (chance(50)) planted.arguments.push_back(typed(image, *function, [](const nvr::Type& t) { return t.kind == nvr::TypeKind::Text; }));
                planted.result_slot = chance(90) ? nvr::absent : planted.result_slot;
            } else if (form < 55) {
                planted.operation = nvr::StateOp::HookLeave;
                planted.result_slot = chance(90) ? nvr::absent : planted.result_slot;
            } else if (form < 65) {
                // A field read with a typed fallback.
                planted.operation = nvr::StateOp::ReadField;
                planted.immediate = small();
                planted.arguments.push_back(typed(image, *function, object));
                planted.arguments.push_back(typed(image, *function, any));
            } else if (form < 72) {
                // A global read with a typed fallback.
                planted.operation = nvr::StateOp::ReadGlobal;
                planted.immediate = image.globals.empty() || chance(10) ? interesting(2) : static_cast<std::uint32_t>(below(image.globals.size()));
                planted.arguments.push_back(typed(image, *function, any));
            } else if (form < 80) {
                // A write of a whole destination: two or more words to a field.
                planted.operation = nvr::StateOp::WriteField;
                planted.immediate = small();
                planted.arguments.push_back(typed(image, *function, object));
                for (auto n = 2 + below(2); n > 0; --n) planted.arguments.push_back(typed(image, *function, any));
                planted.result_slot = nvr::absent;
            } else if (form < 87) {
                // Two or more words to consecutive globals.
                planted.operation = nvr::StateOp::WriteGlobal;
                planted.immediate = image.globals.empty() || chance(10) ? interesting(2) : static_cast<std::uint32_t>(below(image.globals.size()));
                for (auto n = 2 + below(2); n > 0; --n) planted.arguments.push_back(typed(image, *function, any));
                planted.result_slot = nvr::absent;
            } else if (form < 93) {
                // Two or more words to an aggregate element's components.
                planted.operation = nvr::StateOp::WriteComponent;
                planted.immediate = small();
                planted.arguments.push_back(typed(image, *function, [](const nvr::Type& t) {
                    return t.kind == nvr::TypeKind::List || t.kind == nvr::TypeKind::Array;
                }));
                planted.arguments.push_back(typed(image, *function, [](const nvr::Type& t) {
                    return t.kind == nvr::TypeKind::Signed || t.kind == nvr::TypeKind::Unsigned;
                }));
                for (auto n = 2 + below(2); n > 0; --n) planted.arguments.push_back(typed(image, *function, any));
                planted.result_slot = nvr::absent;
            } else {
                // A cast that checks a nil's policy word.
                planted.operation = nvr::StateOp::ClassCast;
                planted.immediate = image.layouts.empty() || chance(10) ? interesting(2) : static_cast<std::uint32_t>(below(image.layouts.size()));
                planted.arguments.push_back(typed(image, *function, object));
                planted.arguments.push_back(typed(image, *function, u32));
            }
            arity = chance(10) ? 1 : 0;
            // Hooks exist only in 1.8 and 1.9, the released minors that have
            // them, so a newer seed is declared 1.9.
            image.minor_version = std::clamp<std::uint16_t>(image.minor_version, nvr::hooks_minor_version,
                                                            nvr::released_minor_version);
            break;
        }
        case Focus::Kernels: {
            // Half the time, an existing kernel exit with one operand swapped
            // for another value of its type: the kernel runs on other entries.
            if (chance(50)) {
                std::vector<std::pair<nvr::Function*, nvr::Exit*>> kernels;
                for (auto& f : image.functions) {
                    for (auto& b : f.blocks) {
                        for (auto& e : b.exits) {
                            if (e.kind == nvr::ExitKind::State && e.operation == nvr::StateOp::Kernel && !e.arguments.empty()) {
                                kernels.emplace_back(&f, &e);
                            }
                        }
                    }
                }
                if (!kernels.empty()) {
                    auto [f, e] = kernels[below(kernels.size())];
                    auto& argument = e->arguments[below(e->arguments.size())];
                    const auto type = argument.type;
                    argument = typed(image, *f, [&](const nvr::Type& t) { return type < image.types.size() && t == image.types[type]; });
                    return;
                }
            }
            planted.operation = nvr::StateOp::Kernel;
            if (image.kernels.empty() || chance(40)) {
                nvr::KernelEntry entry;
                entry.name = std::string(kernel_names[below(kernel_names.size())]);
                entry.abi_version = chance(90) ? 1 : static_cast<std::uint32_t>(below(4));
                const auto parameters = below(5);
                for (std::uint64_t p = 0; p < parameters; ++p) entry.parameter_types.push_back(static_cast<std::uint32_t>(below(image.types.size())));
                entry.result_type = static_cast<std::uint32_t>(below(image.types.size()));
                image.kernels.push_back(std::move(entry));
            }
            planted.immediate = chance(90) ? static_cast<std::uint32_t>(below(image.kernels.size()))
                                           : interesting(static_cast<std::uint32_t>(image.kernels.size()));
            arity = below(5);
            image.minor_version = std::max<std::uint16_t>(image.minor_version, 6);
            break;
        }
        default: return;
        }
        for (std::size_t a = 0; a < arity; ++a) planted.arguments.push_back(value(image, *function));
        *exit = std::move(planted);
    }

    void edit(nvr::Image& image, const std::vector<Bytes>& seeds) {
        (void)seeds;
        if (focus_ != Focus::None && focus_ != Focus::Results && chance(60)) {
            plant(image);
            return;
        }
        nvr::Function* function = nullptr;
        switch (below(focus_ == Focus::Results ? 3 : 12)) {
        case 0: case 1: { // a function's result types and frame
            if (image.functions.empty()) return;
            auto& f = image.functions[below(image.functions.size())];
            switch (below(4)) {
            case 0: f.result_type = static_cast<std::uint32_t>(below(image.types.size())); break;
            case 1:
                image.minor_version = std::max<std::uint16_t>(image.minor_version, 7);
                if (f.more_results.empty() || chance(50)) f.more_results.push_back(static_cast<std::uint32_t>(below(image.types.size())));
                else f.more_results.pop_back();
                break;
            case 2: f.parameter_count = interesting(static_cast<std::uint32_t>(f.frame_types.size())); break;
            default:
                if (f.frame_types.empty() || chance(50)) f.frame_types.push_back(static_cast<std::uint32_t>(below(image.types.size())));
                else f.frame_types[below(f.frame_types.size())] = static_cast<std::uint32_t>(below(image.types.size()));
                break;
            }
            return;
        }
        case 2: { // a call's or return's arity, against the callee's result words
            auto* exit = pick_exit(image, function);
            if (!exit) return;
            if (chance(50)) exit->result_slot = interesting(static_cast<std::uint32_t>(function->frame_types.size()));
            else if (!exit->arguments.empty()) exit->arguments.pop_back();
            else exit->arguments.push_back(value(image, *function));
            return;
        }
        case 3: case 4: case 5: { // an exit's fields
            auto* exit = pick_exit(image, function);
            if (!exit) return;
            switch (below(9)) {
            case 0: exit->immediate = interesting(static_cast<std::uint32_t>(std::max(image.layouts.size(), image.types.size()))); break;
            case 1: exit->target = interesting(static_cast<std::uint32_t>(image.functions.size())); break;
            case 2: exit->resume = interesting(static_cast<std::uint32_t>(function->blocks.size())); break;
            case 3: exit->operation = static_cast<nvr::StateOp>(below(nvr::state_op_count)); break;
            case 4: exit->scheduler = static_cast<nvr::SchedulerOp>(below(nvr::scheduler_op_count)); break;
            case 5:
                if (!exit->arguments.empty()) exit->arguments[below(exit->arguments.size())] = value(image, *function);
                break;
            case 6: exit->arguments.push_back(value(image, *function)); break;
            case 7: exit->kind = static_cast<nvr::ExitKind>(below(8)); break;
            default: exit->error_slot = interesting(static_cast<std::uint32_t>(function->frame_types.size())); break;
            }
            return;
        }
        case 6: { // a type
            if (image.types.empty()) return;
            auto& t = image.types[below(image.types.size())];
            if (chance(50)) t.reference = interesting(static_cast<std::uint32_t>(std::max(image.types.size(), image.layouts.size())));
            else t.kind = static_cast<nvr::TypeKind>(below(12));
            return;
        }
        case 7: { // a layout
            if (image.layouts.empty()) return;
            auto& l = image.layouts[below(image.layouts.size())];
            switch (below(3)) {
            case 0: l.parent = chance(50) ? nvr::absent : static_cast<std::uint32_t>(below(image.layouts.size())); break;
            case 1: l.fields.push_back(static_cast<std::uint32_t>(below(image.types.size()))); break;
            default: if (!l.fields.empty()) l.fields.pop_back(); break;
            }
            return;
        }
        case 8: { // a constant
            if (image.constants.empty()) return;
            auto& c = image.constants[below(image.constants.size())];
            if (chance(50) && !c.payload.empty()) c.payload[below(c.payload.size())] = static_cast<std::uint8_t>(below(256));
            else c.type = static_cast<std::uint32_t>(below(image.types.size()));
            return;
        }
        case 9: { // a block's inputs or graph
            if (image.functions.empty()) return;
            auto& f = image.functions[below(image.functions.size())];
            if (f.blocks.empty()) return;
            auto& b = f.blocks[below(f.blocks.size())];
            if (chance(50)) b.graph = interesting(static_cast<std::uint32_t>(image.graphs.size()));
            else b.selector_start = interesting(64);
            return;
        }
        case 10: { // TRNS
            if (!image.transferable_layouts) image.transferable_layouts.emplace();
            auto& marks = *image.transferable_layouts;
            if (chance(50) && !image.layouts.empty()) {
                marks.push_back(static_cast<std::uint32_t>(below(image.layouts.size())));
                std::sort(marks.begin(), marks.end());
                marks.erase(std::unique(marks.begin(), marks.end()), marks.end());
            } else if (!marks.empty()) {
                marks.erase(marks.begin() + static_cast<std::ptrdiff_t>(below(marks.size())));
            }
            return;
        }
        default: // the declared version
            image.minor_version = static_cast<std::uint16_t>(below(13));
            return;
        }
    }

    std::mt19937_64 random_;
    Focus focus_;
};

// --- Files --------------------------------------------------------------------------------

Bytes read_file(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    Bytes bytes(static_cast<std::size_t>(fs::file_size(path)));
    file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    bytes.resize(static_cast<std::size_t>(file.gcount()));
    return bytes;
}

void write_file(const fs::path& path, const Bytes& bytes) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

std::vector<fs::path> images_in(const std::vector<std::string>& places) {
    std::vector<fs::path> files;
    for (const auto& place : places) {
        if (fs::is_directory(place)) {
            for (const auto& item : fs::directory_iterator(place)) {
                if (item.path().extension() == ".nvr") files.push_back(item.path());
            }
        } else {
            files.emplace_back(place);
        }
    }
    std::sort(files.begin(), files.end());
    return files;
}

int replay(const std::vector<std::string>& places) {
    const auto files = images_in(places);
    if (files.empty()) {
        std::cerr << "neura_image_fuzz: no .nvr files to replay\n";
        return 2;
    }
    int failures = 0;
    for (std::size_t i = 0; i < files.size(); ++i) {
        std::string summary;
        auto finding = examine(read_file(files[i]), i, true, &summary);
        // Every corpus image loads (corpus/MANIFEST.md): a rejection now is a
        // change in the loader to look at.
        if (!finding && summary.rfind("rejected", 0) == 0) finding = "a corpus image no longer loads: " + summary;
        std::cout << files[i].filename().string() << ": " << (finding ? "FINDING: " + *finding : summary) << "\n";
        if (finding) ++failures;
    }
    std::cout << files.size() << " images replayed, " << failures << " findings\n";
    return failures == 0 ? 0 : 1;
}

// --- Managed list runs ---------------------------------------------------------------------

// A tier 1 run with stub services, its managed-list-run steps, and its peak
// heap cells. `element_wise` sets a block observer, under which every
// append-run takes the element-wise path (docs/runtime/NVM.md).
struct ListRunOutcome {
    Outcome outcome;
    std::uint64_t batched = 0;
    std::uint64_t peak_heap_cells = 0;

    bool same_as(const ListRunOutcome& other) const {
        return outcome.same_as(other.outcome) && outcome.detail == other.outcome.detail &&
               peak_heap_cells == other.peak_heap_cells;
    }
    std::string describe() const {
        return outcome.describe() + ", peak heap cells " + std::to_string(peak_heap_cells) + ", batched steps " +
               std::to_string(batched);
    }
};

ListRunOutcome run_list_runs(const nvr::Image& image, nvm::RunLimits limits, bool element_wise) {
    std::vector<std::unique_ptr<Refusing>> services;
    nvm::Bindings bindings;
    for (const auto& import : image.imports) {
        nvm::HostSignature signature;
        signature.name = import.name;
        signature.version = import.interface_version;
        const bool void_result = import.success_type < image.types.size() &&
                                 image.types[import.success_type].kind == nvr::TypeKind::Void &&
                                 import.name.rfind("neura.process.", 0) != 0;
        services.push_back(std::make_unique<Refusing>(std::move(signature), void_result));
        bindings.services.push_back(services.back().get());
    }
    nvm::TierCache cache(image, {});
    limits.tier = 1;
    limits.tier_cache = &cache;
    if (element_wise) limits.block_observer = [](std::uint32_t, std::uint32_t) {};
    ListRunOutcome result;
    const std::array<std::string, 2> arguments{"a", "7"};
    try {
        const auto run = nvm::run(image, bindings, arguments, limits);
        result.outcome.steps = run.steps;
        result.peak_heap_cells = run.peak_heap_cells;
        if (run.completed) {
            result.outcome.kind = Outcome::Kind::Completed;
            result.outcome.status = run.status;
        } else {
            result.outcome.kind = Outcome::Kind::Trapped;
            result.outcome.trap = run.trap.kind;
            result.outcome.status = nvm::exit_status(run.trap);
            result.outcome.detail = run.trap.detail;
        }
    } catch (const std::exception& error) {
        result.outcome.kind = Outcome::Kind::Internal;
        result.outcome.detail = error.what();
    }
    result.batched = cache.statistics().steps.list_run;
    return result;
}

// Up to 200 values from 1 to `last`: all of them, or the first and last 50
// and 100 spread between.
std::vector<std::uint64_t> sweep_points(std::uint64_t last) {
    std::vector<std::uint64_t> values;
    if (last <= 200) {
        for (std::uint64_t v = 1; v <= last; ++v) values.push_back(v);
        return values;
    }
    for (std::uint64_t v = 1; v <= 50; ++v) values.push_back(v);
    for (std::uint64_t i = 1; i <= 100; ++i) values.push_back(50 + (last - 100) * i / 101);
    for (std::uint64_t v = last - 49; v <= last; ++v) values.push_back(v);
    return values;
}

// True when `mutant` keeps every loop that holds an append-run as `seed` has
// it: the same functions holding one, each equal to the seed's (blocks,
// exits, frames), and the same graphs, constants and types they index. Its
// mutations lie elsewhere (other functions, layouts, globals, a run's input
// data), so the element-wise loop is still the converter's.
bool keeps_list_run_loops(const nvr::Image& mutant, const nvr::Image& seed) {
    const auto holds_run = [](const nvr::Function& function) {
        return std::any_of(function.blocks.begin(), function.blocks.end(), [](const nvr::Block& block) {
            return std::any_of(block.exits.begin(), block.exits.end(), [](const nvr::Exit& exit) {
                return exit.kind == nvr::ExitKind::State && exit.operation == nvr::StateOp::AppendRun;
            });
        });
    };
    if (mutant.functions.size() != seed.functions.size() || mutant.graphs != seed.graphs ||
        mutant.constants != seed.constants || mutant.types != seed.types) {
        return false;
    }
    for (std::size_t f = 0; f < seed.functions.size(); ++f) {
        if ((holds_run(seed.functions[f]) || holds_run(mutant.functions[f])) && !(mutant.functions[f] == seed.functions[f])) {
            return false;
        }
    }
    return true;
}

int clamps(const std::vector<std::string>& places, std::uint64_t seed, std::uint64_t iterations, const fs::path& keep) {
    std::vector<Bytes> seeds;
    for (const auto& path : images_in(places)) seeds.push_back(read_file(path));
    if (seeds.empty()) {
        std::cerr << "neura_image_fuzz: no seeds\n";
        return 2;
    }
    Mutator mutator(seed, Focus::AppendRun);
    mutator.find_focus_seeds(seeds);
    std::uint64_t rejected = 0;
    std::uint64_t compared = 0;
    std::uint64_t batched_inputs = 0;
    std::uint64_t landed = 0;
    std::uint64_t differences = 0;
    std::uint64_t changed = 0;
    std::uint64_t changed_differences = 0;
    // The seeds themselves first, then the mutants.
    for (std::uint64_t i = 0; i < seeds.size() + iterations; ++i) {
        const auto input = i < seeds.size() ? seeds[i] : mutator.mutate(seeds);
        nvr::Image image;
        try {
            image = nvr::load(input);
        } catch (const std::exception&) {
            ++rejected;
            continue;
        }
        // A mutant that keeps its seed's loops around the append-run exits
        // (keeps_list_run_loops) must stop each batch where the loop stops.
        // One that changed such a loop or an exit's operands (its end, say)
        // can describe a run the loop does not make, and the two paths then
        // differ by design (MemorySafety031.md, gap 33): for it only a crash,
        // an internal error, or a batch under the observer counts.
        bool same_runs = true;
        if (i >= seeds.size()) {
            try {
                same_runs = keeps_list_run_loops(image, nvr::load(seeds[mutator.last_seed]));
            } catch (const std::exception&) {
                same_runs = false;
            }
        }
        if (!same_runs) ++changed;
        const auto label = i < seeds.size() ? "seed " + std::to_string(i) : "mutant " + std::to_string(i - seeds.size());
        bool batched_here = false;
        bool reported = false;
        bool kept = false;
        const auto compare = [&](const nvm::RunLimits& limits, const std::string& where) {
            const auto batched = run_list_runs(image, limits, false);
            const auto single = run_list_runs(image, limits, true);
            ++compared;
            if (batched.batched != 0) batched_here = true;
            const bool internal = batched.outcome.kind == Outcome::Kind::Internal || single.outcome.kind == Outcome::Kind::Internal;
            if (!batched.same_as(single) && !same_runs) {
                ++changed_differences;
                if (!keep.empty() && !kept) {
                    fs::create_directories(keep);
                    write_file(keep / ("changed-" + std::to_string(seed) + "-" + std::to_string(i) + ".nvr"), input);
                    kept = true;
                }
            }
            if (single.batched != 0 || internal || (same_runs && !batched.same_as(single))) {
                ++differences;
                std::cout << label << " (seed " << seed << ")" << where << ": batched " << batched.describe()
                          << "; element-wise " << single.describe() << "\n";
                // The mutant, for a reproduction with `clamps` on it alone.
                if (i >= seeds.size() && !reported) {
                    write_file("clamps-" + std::to_string(seed) + "-" + std::to_string(i) + ".nvr", input);
                    reported = true;
                }
            }
            return batched;
        };
        const auto whole = compare(small_limits(), "");
        for (const bool steps : {true, false}) {
            const auto total = steps ? whole.outcome.steps : whole.peak_heap_cells;
            for (const auto value : sweep_points(total + 2)) {
                auto limits = small_limits();
                (steps ? limits.max_steps : limits.max_heap_cells) = value;
                const auto where = (steps ? " --max-steps " : " --max-heap-cells ") + std::to_string(value);
                const auto batched = compare(limits, where);
                const auto kind = steps ? nvm::TrapKind::StepLimit : nvm::TrapKind::HeapLimit;
                if (batched.batched != 0 && batched.outcome.kind == Outcome::Kind::Trapped && batched.outcome.trap == kind) {
                    ++landed;
                }
            }
        }
        if (batched_here) ++batched_inputs;
    }
    std::cout << "clamps: " << seeds.size() << " seeds, " << iterations << " mutants, " << rejected << " rejected, "
              << batched_inputs << " inputs batched a run, " << compared << " comparisons, " << landed
              << " limit traps after a batch, " << differences << " findings; " << changed
              << " mutants changed a loop that holds a run, " << changed_differences << " of their comparisons differ\n";
    return differences == 0 && batched_inputs > seeds.size() && landed != 0 ? 0 : 1;
}

#ifndef _WIN32
int campaign(const fs::path& seeds_dir, const fs::path& out, std::uint64_t seed, std::uint64_t iterations, double hours,
             Focus focus) {
    std::vector<Bytes> seeds;
    for (const auto& path : images_in({seeds_dir.string()})) seeds.push_back(read_file(path));
    if (seeds.empty()) {
        std::cerr << "neura_image_fuzz: no seeds in " << seeds_dir << "\n";
        return 2;
    }
    fs::create_directories(out / "findings");
    const auto current = out / "current.nvr";
    const auto log = out / "current.log";
    Mutator mutator(seed, focus);
    mutator.find_focus_seeds(seeds);
    std::cout << "seeds " << seeds.size() << ", holding the focus operation " << mutator.focus_seeds.size() << "\n";
    std::map<std::string, std::uint64_t> counts;
    std::set<std::string> interesting;
    std::map<std::string, std::uint64_t> rejections;
    const auto start = std::chrono::steady_clock::now();
    // At most ten thousand hours, so that the deadline is representable.
    const auto limit = std::chrono::duration<double>(std::min(hours, 1e4) * 3600.0);
    const auto deadline = start + std::chrono::duration_cast<std::chrono::steady_clock::duration>(limit);
    std::uint64_t done = 0;
    for (; done < iterations && std::chrono::steady_clock::now() < deadline; ++done) {
        const auto input = mutator.mutate(seeds);
        write_file(current, input);
        std::cout.flush();
        const pid_t child = fork();
        if (child == 0) {
            // Half the inputs run with tier 3's verifier, which forces full frames.
            if ((done & 2U) != 0) setenv("NEURA_TIER3_VERIFY", "1", 1);
            else unsetenv("NEURA_TIER3_VERIFY");
            const int fd = open(log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd >= 0) {
                dup2(fd, 2);
                close(fd);
            }
            alarm(30);
            std::string summary;
            const auto finding = examine(input, done, false, &summary);
            if (finding) {
                std::fprintf(stderr, "%s\n", finding->c_str());
                std::fflush(stderr);
                _exit(3);
            }
            // The outcome's kind, without its counts, names the input's class.
            std::fprintf(stderr, "outcome: %s\n", summary.substr(0, summary.find(" after ")).c_str());
            std::fflush(stderr);
            _exit(summary.rfind("rejected", 0) == 0 ? 10 : 0);
        }
        int status = 0;
        waitpid(child, &status, 0);
        std::string kind;
        if (WIFEXITED(status) && WEXITSTATUS(status) == 10) {
            kind = "rejected";
            // Which loader check refused it, with its numbers taken out.
            std::ifstream in(log);
            std::string line;
            while (std::getline(in, line)) {
                if (line.rfind("outcome: rejected: ", 0) != 0) continue;
                std::string shape;
                for (const char c : line.substr(19)) {
                    if (c >= '0' && c <= '9') {
                        if (shape.empty() || shape.back() != '#') shape += '#';
                    } else {
                        shape += c;
                    }
                }
                ++rejections[shape];
            }
        }
        else if (WIFEXITED(status) && WEXITSTATUS(status) == 0) kind = "ran";
        else if (WIFEXITED(status) && WEXITSTATUS(status) == 3) kind = "difference-or-internal";
        else if (WIFSIGNALED(status) && WTERMSIG(status) == SIGALRM) kind = "hang";
        else kind = "crash";
        ++counts[kind];
        // A loaded run of an input mutated from a small seed, of an outcome
        // not kept yet: a candidate for the checked-in corpus (README.md).
        if (kind == "ran" && seeds[mutator.last_seed].size() <= 8192 && interesting.size() < 200) {
            std::ifstream in(log);
            std::string line;
            while (std::getline(in, line)) {
                if (line.rfind("outcome: ", 0) != 0) continue;
                if (interesting.insert(line).second) {
                    fs::create_directories(out / "interesting");
                    const auto name = "ran-" + std::to_string(seed) + "-" + std::to_string(done);
                    fs::copy_file(current, out / "interesting" / (name + ".nvr"), fs::copy_options::overwrite_existing);
                    std::ofstream(out / "interesting" / (name + ".txt")) << line.substr(9) << "\n";
                }
            }
        }
        if (kind != "rejected" && kind != "ran") {
            const auto name = kind + "-" + std::to_string(seed) + "-" + std::to_string(done);
            fs::copy_file(current, out / "findings" / (name + ".nvr"), fs::copy_options::overwrite_existing);
            fs::copy_file(log, out / "findings" / (name + ".log"), fs::copy_options::overwrite_existing);
            std::cout << "finding " << name << "\n";
        }
        if (done % 1000 == 999) {
            std::cout << "executions " << done + 1;
            for (const auto& [k, n] : counts) std::cout << ", " << k << " " << n;
            std::cout << "\n";
        }
    }
    {
        std::ofstream list(out / "rejections.txt");
        for (const auto& [shape, n] : rejections) list << n << "\t" << shape << "\n";
    }
    const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() / 3600.0;
    std::cout << "campaign seed " << seed << ": " << done << " executions over " << elapsed << " hours, "
              << rejections.size() << " distinct loader rejections, " << interesting.size() << " distinct run outcomes kept";
    for (const auto& [k, n] : counts) std::cout << ", " << k << " " << n;
    std::cout << "\n";
    return 0;
}
#endif

int usage() {
    std::cerr << "usage: neura_image_fuzz replay <file-or-directory>...\n"
                 "       neura_image_fuzz run --seeds DIR --out DIR [--seed N] [--iterations N] [--hours H]"
                 " [--focus none|append-run|results|kernels|hooks] [--native]\n"
                 "       neura_image_fuzz clamps [--seed N] [--iterations N] [--keep DIR] <file-or-directory>...\n";
    return 2;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) return usage();
    const std::string command = argv[1];
    if (command == "replay") {
        if (argc < 3) return usage();
        std::vector<std::string> places;
        for (int i = 2; i < argc; ++i) places.emplace_back(argv[i]);
        return replay(places);
    }
    if (command == "clamps") {
        std::uint64_t seed = 1;
        std::uint64_t iterations = 200;
        std::vector<std::string> places;
        fs::path keep;
        for (int i = 2; i < argc; ++i) {
            const std::string option = argv[i];
            if ((option == "--seed" || option == "--iterations") && i + 1 < argc) {
                (option == "--seed" ? seed : iterations) = std::stoull(argv[++i]);
            } else if (option == "--keep" && i + 1 < argc) {
                keep = argv[++i];
            } else {
                places.push_back(option);
            }
        }
        if (places.empty()) return usage();
        return clamps(places, seed, iterations, keep);
    }
    if (command != "run") return usage();
#ifdef _WIN32
    std::cerr << "neura_image_fuzz: campaigns need fork(); replay works on every platform\n";
    return 2;
#else
    fs::path seeds;
    fs::path out;
    std::uint64_t seed = 1;
    std::uint64_t iterations = UINT64_MAX;
    double hours = 1e4;
    Focus focus = Focus::None;
    for (int i = 2; i < argc; i += 2) {
        const std::string option = argv[i];
        if (option == "--native") {
#if defined(__linux__) && defined(__x86_64__)
            native_code = true;
            --i;
            continue;
#else
            std::cerr << "neura_image_fuzz: --native needs Linux x86-64, where tier 3 has a code generator\n";
            return 2;
#endif
        }
        if (i + 1 >= argc) return usage();
        const std::string value = argv[i + 1];
        if (option == "--seeds") seeds = value;
        else if (option == "--out") out = value;
        else if (option == "--seed") seed = std::stoull(value);
        else if (option == "--iterations") iterations = std::stoull(value);
        else if (option == "--hours") hours = std::stod(value);
        else if (option == "--focus") {
            if (value == "append-run") focus = Focus::AppendRun;
            else if (value == "results") focus = Focus::Results;
            else if (value == "kernels") focus = Focus::Kernels;
            else if (value == "hooks") focus = Focus::Hooks;
            else if (value != "none") return usage();
        } else {
            return usage();
        }
    }
    if (seeds.empty() || out.empty()) return usage();
    return campaign(seeds, out, seed, iterations, hours, focus);
#endif
}
