#include "tier3.hpp"
#include "compile_observer.hpp"
#include "tier3_frame_liveness.hpp"
#include "environment.hpp"

#include "heap.hpp"
#include "nvr/format.hpp"
#include "tier1.hpp"
#include "tier3_passes.hpp"

#include "jit/tier3_native.hpp"
#include "kernels/kernel_binding.hpp"
#include "util/stack_bounds.hpp"
#include "tier3_kernels.hpp"

#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>
#endif

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <set>
#include <string_view>
#include <utility>

#ifdef NEURA_TEST_FRAME_HOOKS
#include <charconv>
#include "../../tests/bench-wall/frame-liveness-oracle.hpp"
#endif

namespace neura::nvm {
namespace {

std::int64_t thread_cpu_time() noexcept {
#ifdef CLOCK_THREAD_CPUTIME_ID
    std::timespec time{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &time) == 0)
        return static_cast<std::int64_t>(time.tv_sec) * 1'000'000'000 + time.tv_nsec;
#endif
    return -1;
}

class CompileScope {
public:
    CompileScope(CompileObserver* observer, const tier2::Region& program, tier3::Variant variant,
                 std::string_view kind, std::uint32_t entry = nvr::absent)
        : observer_(observer), event_{kind, "rejected", program.function, program.program_id,
                                      static_cast<std::uint32_t>(variant), entry, {}, {}, {}, -1} {
        if (!observer_) return;
        cpu_start_ = thread_cpu_time();
        event_.start = std::chrono::steady_clock::now();
    }

    ~CompileScope() { finish(event_.outcome); }

    void finish(std::string_view outcome) noexcept {
        if (!observer_) return;
        event_.end = std::chrono::steady_clock::now();
        const auto cpu_end = thread_cpu_time();
        if (cpu_start_ >= 0 && cpu_end >= cpu_start_) event_.cpu_nanoseconds = cpu_end - cpu_start_;
        event_.outcome = outcome;
        event_.thread = std::this_thread::get_id();
        observer_->compilation(event_);
        observer_ = nullptr;
    }

private:
    CompileObserver* observer_;
    CompileEvent event_;
    std::int64_t cpu_start_ = -1;
};

// Only diagnostic runs probe contention. Cache hits and wait intervals do
// not count as code generation. Acquire the lock before timing publication.
std::unique_lock<std::mutex> compile_lock(std::mutex& mutex, CompileObserver* observer,
                                         const tier2::Region& program, tier3::Variant variant,
                                         std::uint32_t entry = nvr::absent) {
    if (!observer) return std::unique_lock(mutex);
    std::unique_lock lock(mutex, std::try_to_lock);
    if (!lock.owns_lock()) {
        CompileScope wait(observer, program, variant, "lock_wait", entry);
        lock.lock();
        wait.finish("acquired");
    }
    return lock;
}

} // namespace
} // namespace neura::nvm

namespace neura::nvm::tier3 {

#ifdef NEURA_TEST_FRAME_HOOKS
std::optional<std::uint64_t> frame_replay_seed() {
    // Native code is cached within a process, so keep its test seed fixed.
    static const auto seed = []() -> std::optional<std::uint64_t> {
        const auto* text = std::getenv("NEURA_TIER3_TEST_FRAME_SEED");
        if (text == nullptr) return std::nullopt;
        const auto* end = text + std::strlen(text);
        std::uint64_t value = 0;
        const auto parsed = std::from_chars(text, end, value);
        if (parsed.ec != std::errc{} || parsed.ptr != end) return std::nullopt;
        return value;
    }();
    return seed;
}

KeepChecks keep_checks() {
    static const auto keep = [] {
        const auto* text = std::getenv("NEURA_TIER3_TEST_KEEP_CHECKS");
        if (text == nullptr) return KeepChecks::Off;
        if (std::strcmp(text, "unproved") == 0) return KeepChecks::Unproved;
        return std::strcmp(text, "1") == 0 ? KeepChecks::Proved : KeepChecks::Off;
    }();
    return keep;
}

std::atomic<std::uint64_t>& poisoned_slots() {
    static std::atomic<std::uint64_t> slots{0};
    return slots;
}

std::atomic<std::uint64_t>& handles_from() {
    static std::atomic<std::uint64_t> handle{0};
    return handle;
}

std::atomic<std::uint64_t>& extended_tables() {
    static std::atomic<std::uint64_t> tables{0};
    return tables;
}
#endif

namespace {

using tier2::Code;

// The failure and arity of a lifted instruction, as tier2.cpp defines them
// for the region compiler (instruction_can_fail, instruction_arity).
bool can_fail(const lift::Instruction& in) {
    switch (in.op) {
    case lift::Opcode::Add:
    case lift::Opcode::Subtract:
    case lift::Opcode::Negate:
    case lift::Opcode::Multiply:
    case lift::Opcode::Divide:
    case lift::Opcode::Remainder:
    case lift::Opcode::ShiftLeft:
    case lift::Opcode::ShiftRight:
    case lift::Opcode::Index:
    case lift::Opcode::ConvertInteger:
    case lift::Opcode::FloatToInteger:
        return true;
    default:
        return false;
    }
}

unsigned arity(const lift::Instruction& in) {
    switch (in.op) {
    case lift::Opcode::Constant:
        return 0;
    case lift::Opcode::Negate:
    case lift::Opcode::Not:
    case lift::Opcode::BitNot:
    case lift::Opcode::Index:
    case lift::Opcode::ConvertInteger:
    case lift::Opcode::ValueHash:
    case lift::Opcode::FloatNegate:
    case lift::Opcode::FloatFromInteger:
    case lift::Opcode::FloatToInteger:
    case lift::Opcode::FloatConvert:
        return 1;
    default:
        return 2;
    }
}

unsigned float_bits(lift::FloatType type) {
    switch (type) {
    case lift::FloatType::Binary16:
    case lift::FloatType::BFloat16: return 16;
    case lift::FloatType::Binary32: return 32;
    default: return 64;
    }
}

unsigned bits_of(std::uint64_t value) {
    unsigned bits = 0;
    while (bits < 64 && (value >> bits) != 0) ++bits;
    return bits;
}

ValueType integer(unsigned width) {
    return {Type::Int, static_cast<std::uint8_t>(std::clamp(width, 1U, 64U))};
}

ValueType float_type(lift::FloatType format) {
    if (format == lift::FloatType::Binary32) return {Type::F32, 32};
    if (format == lift::FloatType::Binary64) return {Type::F64, 64};
    return integer(float_bits(format));
}

// The type of a lifted instruction's result given its operands' widths
// (tier2.cpp, result_bits): floats from float arithmetic, an integer wide
// enough for the result otherwise.
ValueType result_type(const lift::Instruction& in, unsigned a, unsigned b) {
    using lift::Opcode;
    switch (in.op) {
    case Opcode::Constant: return integer(bits_of(in.immediate));
    case Opcode::Add:
    case Opcode::AddWrapping:
    case Opcode::Subtract:
    case Opcode::SubtractWrapping:
    case Opcode::Negate:
    case Opcode::Multiply:
    case Opcode::BitNot:
    case Opcode::ShiftLeft:
    case Opcode::ShiftRight: return integer(in.width);
    case Opcode::Divide:
    case Opcode::Remainder: return integer(in.is_signed ? in.width : a);
    case Opcode::Equal:
    case Opcode::NotEqual:
    case Opcode::Less:
    case Opcode::LessEqual:
    case Opcode::Greater:
    case Opcode::GreaterEqual:
    case Opcode::And:
    case Opcode::Or:
    case Opcode::Not:
    case Opcode::FloatEqual:
    case Opcode::FloatNotEqual:
    case Opcode::FloatLess:
    case Opcode::FloatLessEqual:
    case Opcode::FloatGreater:
    case Opcode::FloatGreaterEqual: return integer(1);
    case Opcode::BitAnd: return integer(std::min(a, b));
    case Opcode::BitOr:
    case Opcode::BitXor: return integer(std::max(a, b));
    case Opcode::Index: return integer(a);
    case Opcode::ValueHash: return integer(32);
    case Opcode::ConvertInteger:
    case Opcode::FloatToInteger: return integer(in.to_width);
    case Opcode::FloatAdd:
    case Opcode::FloatSubtract:
    case Opcode::FloatMultiply:
    case Opcode::FloatDivide: return float_type(in.format);
    case Opcode::FloatNegate: return in.format == lift::FloatType::Binary32 || in.format == lift::FloatType::Binary64
                                         ? float_type(in.format)
                                         : integer(std::max(a, float_bits(in.format)));
    case Opcode::FloatFromInteger:
    case Opcode::FloatConvert: return float_type(in.to_format);
    }
    return integer(64);
}

bool control(Code code) {
    switch (code) {
    case Code::Branch:
    case Code::Switch:
    case Code::Dispatch:
    case Code::Jump:
    case Code::Leave:
    case Code::Return:
    case Code::Deopt:
    case Code::Call:
    case Code::Helper:
    case Code::HostReady:
    case Code::Host: return true;
    default: return false;
    }
}

// The graph and its checks can run again when an exit replays its image block.
bool replayable_prefix(Code code) {
    switch (code) {
    case Code::Budget:
    case Code::Lift:
    case Code::Mask:
    case Code::Move:
    case Code::Gather:
    case Code::CheckRef: return true;
    default: return false;
    }
}

bool scalar_append(const nvr::Image& image, const nvr::Exit& exit) {
    return exit.operation == nvr::StateOp::AppendElement && exit.arguments.size() == 2 &&
           image.types[exit.arguments[0].type].kind == nvr::TypeKind::List &&
           nvr::collection_components(image, exit.arguments[0].type) == nullptr;
}

// An append of an aggregate element (NVR 1.7) of few enough words that native
// code writes them itself.
bool aggregate_append(const nvr::Image& image, const nvr::Exit& exit) {
    if (exit.operation != nvr::StateOp::AppendElement || exit.arguments.empty() ||
        image.types[exit.arguments[0].type].kind != nvr::TypeKind::List) {
        return false;
    }
    const auto* components = nvr::collection_components(image, exit.arguments[0].type);
    return components != nullptr && !components->empty() && components->size() <= max_append_words &&
           exit.arguments.size() == 1 + components->size();
}

// The words of an element that `exit` removes from a list, where native code
// may do it for the last one; else 0. A variant that records a reference
// before it is overwritten also records one before it is removed.
std::size_t removal_words(const nvr::Image& image, const nvr::Exit& exit, Variant variant) {
    if (exit.operation != nvr::StateOp::RemoveElement || exit.arguments.size() != 2) return 0;
    const auto list = exit.arguments[0].type;
    if (image.types[list].kind != nvr::TypeKind::List) return 0;
    if (appends_reference(image, list) && !inline_overwrites(variant)) return 0;
    const auto* components = nvr::collection_components(image, list);
    const auto words = components != nullptr ? components->size() : 1;
    return words <= max_remove_words ? words : 0;
}

// Whether `exit` is the kernel exit that native code computes itself (design
// 7.3): the KERN entry neura.math.sqrt at ABI version 1, whose kernel takes
// one binary64 argument, charges the constant formula 1 and returns a
// binary64, called with one binary64 argument. Its kernel is the correctly
// rounded square root with every NaN canonical (neura_math.c), which is
// Canon(Sqrt(x)) with the charge K + 1.
bool inline_sqrt(const nvr::Image& image, const nvr::Exit& exit) {
    if (exit.kind != nvr::ExitKind::State || exit.operation != nvr::StateOp::Kernel) return false;
    if (exit.immediate >= image.kernels.size()) return false;
    const auto& entry = image.kernels[exit.immediate];
    if (entry.name != "neura.math.sqrt" || entry.abi_version != 1) return false;
    const auto* info = kernels::find_kernel(entry.name, entry.abi_version);
    if (info == nullptr || info->param_count != 1 || info->params[0] != kernels::Kind::F64 ||
        info->result != kernels::Kind::F64 || info->buffer_count != 0 || info->cost.step_count != 1 ||
        info->cost.steps[0].op != kernels::Op::Const || info->cost.steps[0].value != 1) {
        return false;
    }
    const auto binary64 = [&](std::uint32_t type) {
        return type < image.types.size() && image.types[type].kind == nvr::TypeKind::Float &&
               image.types[type].width == 64;
    };
    return exit.arguments.size() == 1 && binary64(exit.arguments[0].type) && entry.parameter_types.size() == 1 &&
           binary64(entry.parameter_types[0]) && binary64(entry.result_type);
}

std::optional<TextKernelKind> inline_text_kernel(const nvr::Image& image, const nvr::Exit& exit) {
    if (exit.kind != nvr::ExitKind::State || exit.operation != nvr::StateOp::Kernel) return std::nullopt;
    if (exit.immediate >= image.kernels.size() || exit.arguments.size() != 1) return std::nullopt;
    const auto& entry = image.kernels[exit.immediate];
    if (entry.abi_version != 1 || entry.parameter_types.size() != 1) return std::nullopt;
    if (exit.arguments[0].type >= image.types.size() || image.types[exit.arguments[0].type].kind != nvr::TypeKind::Text)
        return std::nullopt;
    if (entry.parameter_types[0] >= image.types.size() ||
        image.types[entry.parameter_types[0]].kind != nvr::TypeKind::Text)
        return std::nullopt;
    if (entry.result_type >= image.types.size()) return std::nullopt;
    const auto* info = kernels::find_kernel(entry.name, entry.abi_version);
    if (!info || info->param_count != 1 || info->params[0] != kernels::Kind::Text || info->buffer_count != 0)
        return std::nullopt;
    const auto& rt = image.types[entry.result_type];
    if (entry.name == "neura.text.space_prefix_length" && rt.kind == nvr::TypeKind::Signed && rt.width == 64)
        return TextKernelKind::SpacePrefix;
    if (entry.name == "neura.text.space_suffix_start" && rt.kind == nvr::TypeKind::Signed && rt.width == 64)
        return TextKernelKind::SpaceSuffix;
    if (entry.name == "neura.text.blank_prefix_length" && rt.kind == nvr::TypeKind::Signed && rt.width == 64)
        return TextKernelKind::BlankPrefix;
    if (entry.name == "neura.text.blank_suffix_start" && rt.kind == nvr::TypeKind::Signed && rt.width == 64)
        return TextKernelKind::BlankSuffix;
    if (entry.name == "neura.hash.string" && rt.kind == nvr::TypeKind::Unsigned && rt.width == 32)
        return TextKernelKind::HashString;
    return std::nullopt;
}

// Most (assigned slot, flag) entries all frame states of a function may hold.
constexpr std::uint64_t max_state_entries = std::uint64_t{1} << 23;
constexpr std::size_t max_instructions = std::size_t{1} << 21;
// At most one MiB per builder for indexed block-entry values.
constexpr std::size_t max_dense_entries = std::size_t{1} << 18;

class Builder {
public:
    Builder(const nvr::Image& image, const tier2::Region& region, Variant variant, bool inline_callee = false,
            std::span<const std::uint32_t> cold_blocks = {}, const KeptTags* kept = nullptr)
        : image_(image), region_(region), variant_(variant), inline_callee_(inline_callee), cold_blocks_(cold_blocks),
          kept_(kept) {}

    BuildResult run(bool check, bool carry_kernel_steps) {
        BuildResult result;
        auto program = std::make_unique<Program>();
        f_ = &program->ir;
        f_->variant = variant_;
        f_->inline_kernels = f_->kernel_steps_ahead = carry_kernel_steps;
        if (!region_.program) return refuse("not a function program");
        // So that the blocks of no path, those of inlined callees among them,
        // carry into the polls (packed).
        if (task_variant(variant_) && image_.functions.at(region_.function).blocks.size() > packed::run_steps) {
            return refuse("too many blocks to count beside their polls");
        }
        prepare();
        if (!error_.empty()) return refuse(error_);
        analyse();
        if (!error_.empty()) return refuse(error_);
        find_loop_headers();
        for (std::uint32_t b = 0; b < f_->blocks.size() && error_.empty(); ++b) {
            if (f_->blocks[b].entry == none) fill(b);
        }
        if (!error_.empty()) return refuse(error_);
        finish();
        if (!error_.empty()) return refuse(error_);
        if (check) {
            const auto violations = verify(image_, *f_);
            if (!violations.empty()) {
                // A violation is a bug in the builder: it must not pass as a
                // refusal that only the statistics show.
                std::fprintf(stderr, "neura: NEURA_TIER3_VERIFY: the IR of function %u (program %u) is not well formed:\n",
                             region_.function, region_.program_id);
                for (const auto& violation : violations) std::fprintf(stderr, "  %s\n", violation.c_str());
                std::fprintf(stderr, "%s", describe(*f_).c_str());
                std::abort();
            }
        }
        result.program = std::move(program);
        return result;
    }

private:
    BuildResult refuse(std::string reason) {
        BuildResult result;
        result.reason = std::move(reason);
        return result;
    }

    // --- Variables -------------------------------------------------------------

    std::uint32_t slot_var(std::uint32_t r) const { return r; }
    std::uint32_t flag_var(std::uint32_t r) const { return slots_ + r; }
    std::uint32_t c_var() const { return 2 * slots_; }
    std::uint32_t k_var() const { return 2 * slots_ + 1; }
    std::uint32_t temp_var(std::uint32_t reg) const { return 2 * slots_ + 2 + (reg - slots_); }

    ValueType var_type(std::uint32_t var) const {
        if (var < slots_) return f_->slot_types[var];
        if (var < 2 * slots_) return integer(1);
        return integer(64);
    }

    void prepare() {
        const auto& fn = image_.functions.at(region_.function);
        slots_ = static_cast<std::uint32_t>(fn.frame_types.size());
        f_->region = &region_;
        f_->function = region_.function;
        f_->slot_count = slots_;
        f_->parameter_count = region_.parameter_count;
        f_->uses_float = region_.uses_float;
        f_->enters_region = region_.enters_region;
        f_->returns_open = region_.returns_open;
        if (task_variant(variant_)) {
            // A return with a scope open is tier 1's to refuse. Only a frame
            // that entered a scope can hold one.
            for (const auto& block : fn.blocks) {
                for (const auto& exit : block.exits) {
                    if (exit.kind != nvr::ExitKind::Scheduler || exit.scheduler != nvr::SchedulerOp::ScopeEnter) continue;
                    f_->enters_region = f_->returns_open = true;
                }
            }
        }
        // A function with an inline kernel keeps K as an SSA value, and its
        // native code depends on the floating-point environment.
        for (const auto& op : region_.code) {
            if (op.code == Code::Helper && op.index < region_.exits.size()) {
                if (inline_sqrt(image_, *region_.exits[op.index])) {
                    f_->inline_kernels = true;
                    f_->kernel_steps_ahead = false;
                    f_->uses_float = true;
                } else if (inline_text_kernel(image_, *region_.exits[op.index]) ||
                           direct_kernel(*region_.exits[op.index])) {
                    f_->inline_kernels = true;
                    f_->kernel_steps_ahead = false;
                }
            }
        }
        // The most words a Return hands over (Context::result_words).
        for (const auto& op : region_.code) {
            const auto words = op.code == Code::Return ? std::max<std::size_t>(op.width, 1)
                               : op.code == Code::Call ? 1 + image_.functions.at(op.a).more_results.size()
                                                       : 1;
            if (words > Context::max_result_words) {
                error_ = "a function with more than " + std::to_string(Context::max_result_words) + " result words";
                return;
            }
        }
        f_->programs.push_back(&region_);
        f_->exits = region_.exits;
        f_->dispatch_tables = region_.dispatch_tables;
        for (std::uint32_t table = 0; table < region_.dispatch_tables.size(); ++table) {
            f_->dispatch_origins.emplace_back(0, table);
        }
        keep_seen_targets();
        for (const auto type : fn.frame_types) {
            const auto& t = image_.types[type];
            ValueType v;
            if (nvr::is_reference(t.kind)) v = {Type::Ref, 64};
            else if (t.kind == nvr::TypeKind::Float && t.width == 32) v = {Type::F32, 32};
            else if (t.kind == nvr::TypeKind::Float && t.width == 64) v = {Type::F64, 64};
            else v = integer(std::min(nvr::lane_count(t), 64U));
            f_->slot_types.push_back(v);
        }
        // Value 0 is never used: a read that fails returns it.
        Inst placeholder;
        placeholder.op = Op::Const;
        placeholder.type = integer(1);
        make(std::move(placeholder));
        for (const auto& [reg, value] : region_.immediates) immediates_[reg] = value;
        for (const auto& constant : region_.constants) constants_[constant.reg] = constant;
        assigned_.assign(slots_, 0);
    }

    // Drops the targets a dispatch has not seen from its table. What selects
    // one then takes the arm of an unknown tag, which leaves native code with
    // the frame from before the block.
    void keep_seen_targets() {
        arms_.resize(region_.dispatch_tables.size());
        if (!kept_) return;
        for (const auto& op : region_.code) {
            if (op.code != Code::Dispatch || op.index >= kept_->size() || (*kept_)[op.index].empty()) continue;
            const auto& tags = (*kept_)[op.index];
            const auto& whole = region_.dispatch_tables[op.index];
            const auto fallback = region_.operands.at(op.other + whole.fallback);
            if (fallback >= region_.code.size() || region_.code[fallback].code != Code::Deopt) continue;
            tier2::Region::DispatchTable table;
            std::vector<std::uint32_t> arms;
            for (const auto& [tag, exit] : whole.exits) {
                if (std::ranges::find(tags, tag) == tags.end()) continue;
                const auto found = std::ranges::find(arms, exit);
                table.exits.emplace_back(tag, static_cast<std::uint32_t>(found - arms.begin()));
                if (found == arms.end()) arms.push_back(exit);
            }
            if (arms.empty() || std::ranges::find(arms, whole.fallback) != arms.end()) continue;
            table.fallback = static_cast<std::uint32_t>(arms.size());
            arms.push_back(whole.fallback);
            f_->dispatch_tables[op.index] = std::move(table);
            arms_[op.index] = std::move(arms);
            left_out_.emplace(&region_.code[fallback], &op);
        }
    }

    // Follow graph work to a selector or the terminal operation of an arm.
    const tier2::Op* after_replayable_prefix(std::size_t label, std::size_t end) const {
        for (auto pc = label; pc < end; ++pc) {
            if (!replayable_prefix(region_.code[pc].code)) return &region_.code[pc];
        }
        return nullptr;
    }

    bool outline_call(const tier2::Op& op) const {
        return std::ranges::find(cold_blocks_, op.block) != cold_blocks_.end();
    }

    bool outline_append_run(const tier2::Op& op) const {
        if (!inline_callee_ || op.index >= region_.exits.size()) return false;
        const auto& run = *region_.exits[op.index];
        if (run.kind != nvr::ExitKind::State || run.operation != nvr::StateOp::AppendRun ||
            run.arguments.size() < 4 || run.poll || !run.assignments.empty()) {
            return false;
        }
        const auto& blocks = image_.functions[region_.function].blocks;
        if (op.block >= blocks.size() || op.block >= region_.block_labels.size()) return false;
        const auto& block = blocks[op.block];
        if (block.exits.size() != 2) return false;
        const auto& first = block.exits.front();
        const auto& second = block.exits.back();
        if (&run != &first && &run != &second) return false;
        const auto& ordinary = &run == &first ? second : first;
        if (ordinary.kind != nvr::ExitKind::State || !scalar_append(image_, ordinary) ||
            ordinary.poll || !ordinary.assignments.empty() || ordinary.resume != run.resume ||
            ordinary.arguments[0] != run.arguments[0] || ordinary.arguments[1] != run.arguments[3]) {
            return false;
        }

        // Both helper arms must follow the actual selector from the original
        // image block's label, with only graph evaluation and checks before
        // the helpers. This excludes an earlier commit on either arm.
        const auto begin = region_.block_labels[op.block];
        const auto next_block = static_cast<std::size_t>(op.block) + 1;
        const auto end = next_block < region_.block_labels.size() ? region_.block_labels[next_block] : region_.code.size();
        if (begin >= end || end > region_.code.size()) return false;
        const auto* selector = after_replayable_prefix(begin, end);
        if (selector == nullptr || selector->block != op.block) return false;
        std::uint32_t left;
        std::uint32_t right;
        if (selector->code == Code::Branch) {
            left = selector->target;
            right = selector->other;
        } else if (selector->code == Code::Switch && selector->width == 2) {
            const std::size_t first_arm = selector->index;
            if (first_arm >= region_.operands.size() || region_.operands.size() - first_arm < 2) return false;
            left = region_.operands[first_arm];
            right = region_.operands[first_arm + 1];
        } else {
            return false;
        }
        const auto first_label = std::min(left, right);
        const auto second_label = std::max(left, right);
        const auto selector_pc = static_cast<std::size_t>(selector - region_.code.data());
        if (first_label <= selector_pc || first_label == second_label || second_label >= end) return false;
        const auto* earlier_arm = after_replayable_prefix(first_label, second_label);
        const auto* later_arm = after_replayable_prefix(second_label, end);
        if (earlier_arm != &op && later_arm != &op) return false;
        const auto* append = earlier_arm == &op ? later_arm : earlier_arm;
        return append != nullptr && append->code == Code::Helper && append->block == op.block &&
               append->target == op.target && append->index < region_.exits.size() &&
               region_.exits[append->index] == &ordinary;
    }

    // --- The control-flow graph of the program's code --------------------------

    std::vector<std::uint32_t> successors(std::uint32_t pc) const {
        const auto& op = region_.code[pc];
        switch (op.code) {
        case Code::Branch: return {op.target, op.other};
        case Code::Switch: {
            std::vector<std::uint32_t> next;
            for (unsigned i = 0; i < op.width; ++i) next.push_back(region_.operands[op.index + i]);
            return next;
        }
        case Code::Dispatch: {
            std::vector<std::uint32_t> next;
            if (const auto& arms = arms_[op.index]; !arms.empty()) {
                for (const auto arm : arms) next.push_back(region_.operands[op.other + arm]);
                return next;
            }
            for (unsigned i = 0; i < op.width; ++i) next.push_back(region_.operands[op.other + i]);
            return next;
        }
        case Code::Helper:
            if (outline_append_run(op)) return {};
            return {op.target};
        case Code::Call:
            if (outline_call(op)) return {};
            [[fallthrough]];
        case Code::Jump: return {op.target};
        case Code::HostReady:
            // An inlined callee has no frame for the request to be made
            // from: its host exits stay deoptimizations.
            if (inline_callee_) return {op.other};
            return {op.target, op.other};
        case Code::Host: return {op.target, op.b};
        case Code::Leave:
        case Code::Return:
        case Code::Deopt: return {};
        default: return {pc + 1};
        }
    }

    void analyse() {
        const auto& code = region_.code;
        const auto n = static_cast<std::uint32_t>(code.size());
        if (region_.entries.empty()) {
            error_ = "the program has no entry";
            return;
        }
        // Reachable ops.
        std::vector<std::uint8_t> reached(n, 0);
        std::vector<std::uint32_t> work;
        for (const auto& entry : region_.entries) {
            if (entry.label >= n) {
                error_ = "an entry label is outside the code";
                return;
            }
            if (!reached[entry.label]) {
                reached[entry.label] = 1;
                work.push_back(entry.label);
            }
        }
        std::vector<std::uint8_t> leader(n, 0);
        for (const auto& entry : region_.entries) leader[entry.label] = 1;
        while (!work.empty()) {
            const auto pc = work.back();
            work.pop_back();
            for (const auto next : successors(pc)) {
                if (next >= n) {
                    error_ = "a jump leaves the code";
                    return;
                }
                if (control(code[pc].code)) leader[next] = 1;
                if (!reached[next]) {
                    reached[next] = 1;
                    work.push_back(next);
                }
            }
        }
        // The slots the code assigns.
        for (std::uint32_t pc = 0; pc < n; ++pc) {
            if (!reached[pc]) continue;
            const auto& op = code[pc];
            std::uint32_t dst = none;
            switch (op.code) {
            case Code::Store: dst = op.dst; break;
            case Code::Lift:
                if (op.flags & tier2::defines) dst = op.dst;
                break;
            case Code::Call:
            case Code::Helper: dst = op.dst; break;
            default: break;
            }
            if (dst != none && dst < slots_) assigned_[dst] = 1;
            // The words after the first of a function with several result
            // words (NVR 1.7) land in the slots after the result slot.
            if (op.code == Code::Call && dst != none) {
                for (std::size_t word = 1; word <= image_.functions.at(op.a).more_results.size(); ++word) {
                    if (dst + word < slots_) assigned_[dst + word] = 1;
                }
            }
        }
        for (std::uint32_t pc = 1; pc < n; ++pc) {
            if (reached[pc] && control(code[pc - 1].code)) leader[pc] = 1;
        }
        // Blocks: the entries' blocks first, then one per leader in order.
        const auto entry_count = static_cast<std::uint32_t>(region_.entries.size());
        f_->blocks.resize(entry_count);
        for (std::uint32_t e = 0; e < entry_count; ++e) {
            f_->blocks[e].entry = e;
            f_->entries.push_back({region_.entries[e].block, e});
        }
        pc_block_.assign(n + 1, none);
        for (std::uint32_t pc = 0; pc < n; ++pc) {
            if (!reached[pc] || !leader[pc]) continue;
            pc_block_[pc] = static_cast<std::uint32_t>(f_->blocks.size());
            first_pc_.push_back(pc);
            f_->blocks.emplace_back();
        }
        // The end of each block's ops.
        block_end_.resize(f_->blocks.size(), 0);
        for (std::uint32_t b = entry_count; b < f_->blocks.size(); ++b) {
            auto pc = first_pc_[b - entry_count];
            for (;;) {
                if (control(code[pc].code)) {
                    block_end_[b] = pc + 1;
                    break;
                }
                if (pc + 1 >= n || pc_block_[pc + 1] != none) {
                    block_end_[b] = pc + 1;
                    break;
                }
                ++pc;
            }
        }
        // Edges.
        for (std::uint32_t e = 0; e < entry_count; ++e) add_edge(e, pc_block_[region_.entries[e].label]);
        for (std::uint32_t b = entry_count; b < f_->blocks.size(); ++b) {
            const auto last = block_end_[b] - 1;
            const auto& op = code[last];
            if (control(op.code)) {
                for (const auto next : successors(last)) add_edge(b, pc_block_[next]);
            } else if (last + 1 < n) {
                add_edge(b, pc_block_[last + 1]);
            }
        }
        // The image block of each IR block: a label's block, else the block
        // of the code that selects among its exits.
        std::map<std::uint32_t, std::uint32_t> label_block;
        for (std::uint32_t image_block = 0; image_block < region_.block_labels.size(); ++image_block) {
            label_block.emplace(region_.block_labels[image_block], image_block);
        }
        for (std::uint32_t b = entry_count; b < f_->blocks.size(); ++b) {
            auto& block = f_->blocks[b];
            block.origin_function = region_.function;
            const auto found = label_block.find(first_pc_[b - entry_count]);
            if (found != label_block.end()) {
                block.origin_block = found->second;
                block.image_start = true;
                label_of_[found->second] = b;
            }
        }
        for (std::uint32_t b = entry_count; b < f_->blocks.size(); ++b) {
            auto& block = f_->blocks[b];
            if (block.origin_block != none) continue;
            for (const auto pred : block.preds) {
                if (pred >= entry_count && f_->blocks[pred].origin_block != none) {
                    block.origin_block = f_->blocks[pred].origin_block;
                    break;
                }
            }
            if (block.origin_block == none) error_ = "a block of code belongs to no image block";
        }
        std::uint64_t assigned = 0;
        for (const auto a : assigned_) assigned += a;
        if (assigned * 2 * region_.block_labels.size() > max_state_entries) {
            error_ = "the function is too large";
            return;
        }
        def_.resize(f_->blocks.size());
        start_.resize(f_->blocks.size());
        // Frame states read values and flags for every assigned slot,
        // plus the counters. Keep temporaries and large graphs sparse.
        const auto width = static_cast<std::uint64_t>(slots_) * 2 + 2;
        if (f_->blocks.size() <= max_dense_entries / width) {
            start_stride_ = static_cast<std::uint32_t>(width);
            dense_start_.assign(start_stride_ * f_->blocks.size(), none);
        }
        incomplete_.resize(f_->blocks.size());
        phis_.resize(f_->blocks.size());
        entry_insts_.resize(f_->blocks.size());
        sealed_.assign(f_->blocks.size(), 0);
        filled_edges_.assign(f_->blocks.size(), 0);
        // Entry blocks have no predecessors: sealed, and filled now.
        for (std::uint32_t e = 0; e < entry_count; ++e) {
            sealed_[e] = 1;
            filled(e);
        }
    }

    void add_edge(std::uint32_t from, std::uint32_t to) {
        f_->blocks[from].succs.push_back(to);
        f_->blocks[to].preds.push_back(from);
    }

    // `block` is complete: its successors may now be sealed.
    void filled(std::uint32_t block) {
        for (const auto next : f_->blocks[block].succs) {
            if (++filled_edges_[next] == f_->blocks[next].preds.size()) seal(next);
        }
    }

    void seal(std::uint32_t block) {
        sealed_[block] = 1;
        auto pending = std::move(incomplete_[block]);
        incomplete_[block].clear();
        for (const auto& [var, phi] : pending) add_phi_operands(var, phi, block);
    }

    // --- SSA construction (Braun et al.) ---------------------------------------

    std::uint32_t make(Inst in) {
        const auto id = static_cast<std::uint32_t>(f_->insts.size());
        f_->insts.push_back(std::move(in));
        repl_.push_back(id);
        return id;
    }

    std::uint32_t find(std::uint32_t v) {
        while (repl_[v] != v) {
            repl_[v] = repl_[repl_[v]];
            v = repl_[v];
        }
        return v;
    }

    std::uint32_t read(std::uint32_t var, std::uint32_t block) {
        if (!error_.empty()) return 0;
        if (const auto it = def_[block].find(var); it != def_[block].end()) return it->second;
        return read_start(var, block);
    }

    // The value of `var` at the start of `block`.
    std::uint32_t read_start(std::uint32_t var, std::uint32_t block) {
        if (!error_.empty()) return 0;
        // Neither fixed storage nor map references move when a recursive
        // read publishes another phi before visiting its predecessors.
        auto& cached = var < start_stride_ ? dense_start_[start_stride_ * block + var]
                                           : start_[block].try_emplace(var, none).first->second;
        if (cached != none) return cached;
        std::uint32_t value = 0;
        const auto& b = f_->blocks[block];
        if (b.entry != none) {
            value = entry_value(var, block);
        } else if (!sealed_[block]) {
            value = new_phi(var, block);
            incomplete_[block].emplace_back(var, value);
        } else if (b.preds.size() == 1) {
            value = read(var, b.preds[0]);
        } else {
            value = new_phi(var, block);
            cached = value;
            add_phi_operands(var, value, block);
        }
        cached = value;
        return value;
    }

    std::uint32_t new_phi(std::uint32_t var, std::uint32_t block) {
        Inst in;
        in.op = Op::Phi;
        in.type = var_type(var);
        in.extra = static_cast<std::uint32_t>(f_->extras.size());
        in.count = static_cast<std::uint32_t>(f_->blocks[block].preds.size());
        in.origin_block = f_->blocks[block].origin_block;
        in.origin_function = region_.function;
        f_->extras.resize(f_->extras.size() + in.count, none);
        const auto id = make(std::move(in));
        phis_[block].push_back(id);
        phi_vars_.push_back(id);
        return id;
    }

    void add_phi_operands(std::uint32_t var, std::uint32_t phi, std::uint32_t block) {
        const auto& preds = f_->blocks[block].preds;
        for (std::size_t i = 0; i < preds.size(); ++i) {
            const auto value = read(var, preds[i]);
            f_->extras[f_->insts[phi].extra + i] = value;
        }
    }

    // What `var` holds when the activation enters at `block`.
    std::uint32_t entry_value(std::uint32_t var, std::uint32_t block) {
        Inst in;
        in.origin_function = region_.function;
        if (var < slots_) {
            in.op = Op::EntryLoad;
            in.imm = var;
        } else if (var < 2 * slots_) {
            in.op = Op::EntryFlag;
            in.imm = var - slots_;
        } else if (var == c_var() || var == k_var()) {
            in.op = Op::EntryCounter;
            in.imm = var == c_var() ? 0 : 1;
        } else {
            error_ = "a temporary is live across a block";
            return 0;
        }
        in.type = var_type(var);
        const auto id = make(std::move(in));
        entry_insts_[block].push_back(id);
        return id;
    }

    // --- Emission --------------------------------------------------------------

    std::uint32_t emit(Inst in) {
        in.origin_block = image_block_;
        in.origin_function = region_.function;
        in.origin_seq = seq_++;
        const auto id = make(std::move(in));
        f_->blocks[cur_].insts.push_back(id);
        return id;
    }

    std::uint32_t constant(std::uint64_t bits, ValueType type) {
        Inst in;
        in.op = Op::Const;
        in.type = type;
        in.imm = bits;
        return emit(std::move(in));
    }

    // Flag value One, once per block.
    std::uint32_t one() {
        const auto found = ones_.find(cur_);
        if (found != ones_.end()) return found->second;
        const auto id = constant(1, integer(1));
        ones_[cur_] = id;
        return id;
    }

    std::uint32_t value(std::uint32_t reg) {
        if (reg < slots_) return read(slot_var(reg), cur_);
        if (const auto it = immediates_.find(reg); it != immediates_.end()) {
            return constant(it->second, integer(bits_of(it->second)));
        }
        if (const auto it = constants_.find(reg); it != constants_.end()) {
            Inst in;
            in.op = Op::RunConst;
            in.imm = it->second.index;
            in.type = it->second.width >= 64 ? ValueType{Type::Ref, 64} : integer(it->second.width);
            return emit(std::move(in));
        }
        return read(temp_var(reg), cur_);
    }

    unsigned width_of(std::uint32_t v) { return f_->insts[v].type.width; }

    void write(std::uint32_t reg, std::uint32_t v, bool initializes) {
        if (reg < slots_) {
            def_[cur_][slot_var(reg)] = v;
            if (initializes) def_[cur_][flag_var(reg)] = one();
        } else {
            def_[cur_][temp_var(reg)] = v;
        }
    }

    std::uint32_t counter_add(std::uint32_t c, std::uint64_t amount) {
        Inst in;
        in.op = Op::CounterAdd;
        in.type = integer(64);
        in.operands[0] = c;
        in.imm = amount;
        return emit(std::move(in));
    }

    // One completed block and, in the Tasks variant, the poll its exit made.
    std::uint64_t block_charge(bool polls) const { return 1 + (polls && task_variant(variant_) ? packed::poll : 0); }

    void complete_block() {
        // The program's Poll stands right before the op that completes the
        // block, which nothing between them can leave.
        const auto c = counter_add(read(c_var(), cur_), block_charge(std::exchange(polled_, false)));
        def_[cur_][c_var()] = c;
    }

    // K here, in a function with inline kernels; none otherwise.
    std::uint32_t kernel_steps() { return f_->inline_kernels ? read(k_var(), cur_) : none; }

    // The state at the entry of image block `b`: tier 1 re-runs the block.
    std::uint32_t entry_state(std::uint32_t b) {
        if (const auto it = entry_states_.find(b); it != entry_states_.end()) return it->second;
        const auto found = label_of_.find(b);
        if (found == label_of_.end()) {
            error_ = "an op belongs to a block that has no code";
            return 0;
        }
        const auto label = found->second;
        FrameState state;
        state.function = region_.function;
        state.block = b;
        state.slots.resize(slots_);
        state.flags.resize(slots_);
        for (std::uint32_t r = 0; r < slots_ && error_.empty(); ++r) {
            if (!assigned_[r]) continue;
            state.slots[r] = {StateSlot::Kind::Value, read_start(slot_var(r), label)};
            state.flags[r] = {StateFlag::Kind::Value, read_start(flag_var(r), label)};
        }
        state.blocks = read_start(c_var(), label);
        if (f_->inline_kernels) state.kernel_steps = read_start(k_var(), label);
        const auto id = static_cast<std::uint32_t>(f_->states.size());
        f_->states.push_back(std::move(state));
        entry_states_[b] = id;
        return id;
    }

    // The state after the commit of image block `b`, with `blocks` completed.
    std::uint32_t commit_state(std::uint32_t b, std::uint32_t blocks) {
        FrameState state;
        state.function = region_.function;
        state.block = b;
        state.slots.resize(slots_);
        state.flags.resize(slots_);
        for (std::uint32_t r = 0; r < slots_ && error_.empty(); ++r) {
            if (!assigned_[r]) continue;
            state.slots[r] = {StateSlot::Kind::Value, read(slot_var(r), cur_)};
            state.flags[r] = {StateFlag::Kind::Value, read(flag_var(r), cur_)};
        }
        state.blocks = blocks;
        state.kernel_steps = kernel_steps();
        const auto id = static_cast<std::uint32_t>(f_->states.size());
        f_->states.push_back(std::move(state));
        return id;
    }

    ValueType slot_type_or(std::uint32_t slot, ValueType otherwise) const {
        return slot != none && slot < slots_ ? f_->slot_types[slot] : otherwise;
    }

    std::vector<std::uint32_t> values(std::uint32_t first, unsigned count) {
        std::vector<std::uint32_t> result;
        for (unsigned i = 0; i < count; ++i) result.push_back(value(region_.operands[first + i]));
        return result;
    }

    void set_extras(Inst& in, const std::vector<std::uint32_t>& list) {
        in.extra = static_cast<std::uint32_t>(f_->extras.size());
        in.count = static_cast<std::uint32_t>(list.size());
        f_->extras.insert(f_->extras.end(), list.begin(), list.end());
    }

    void terminate(Op op, std::uint32_t operand = none, std::uint64_t imm = 0) {
        Inst in;
        in.op = op;
        in.operands[0] = operand;
        in.imm = imm;
        emit(std::move(in));
    }

    // Tier 2 ends a path at a call, and starts another at the resume.
    // Follow those edges here as well, before inlining. A loop containing
    // a call then has a reconstructible checkpoint at its natural header
    // without adding an OSR entry or changing the warmup counts.
    void find_loop_headers() {
        const auto& blocks = f_->blocks;
        loop_headers_.resize(blocks.size());
        if (std::none_of(region_.code.begin(), region_.code.end(),
                         [](const auto& op) { return op.code == Code::Call; })) return;
        std::vector<std::uint8_t> seen(blocks.size());
        std::vector<std::pair<std::uint32_t, std::size_t>> stack;
        for (const auto& entry : f_->entries) {
            stack.emplace_back(entry.ir_block, 0);
            while (!stack.empty()) {
                auto& [b, next] = stack.back();
                seen[b] = 1;
                if (next == blocks[b].succs.size()) {
                    seen[b] = 2;
                    stack.pop_back();
                    continue;
                }
                const auto target = blocks[b].succs[next++];
                if (!seen[target]) stack.emplace_back(target, 0);
                else if (seen[target] == 1 && blocks[target].image_start) loop_headers_[target] = true;
            }
        }
    }

    void budget(std::uint32_t block) {
        Inst in;
        in.op = Op::Budget;
        in.operands[0] = read(c_var(), cur_);
        in.operands[1] = kernel_steps();
        in.flags = Checked;
        in.state = entry_state(block);
        emit(std::move(in));
    }

    // Fills IR block `b` from its ops.
    void fill(std::uint32_t b) {
        cur_ = b;
        image_block_ = f_->blocks[b].origin_block;
        const auto first = first_pc_[b - region_.entries.size()];
        if (loop_headers_[b] && region_.code[first].code != Code::Budget) budget(image_block_);
        bool terminated = false;
        for (std::uint32_t pc = first; pc < block_end_[b] && error_.empty(); ++pc) {
            terminated = translate(pc);
            // The turns of a copy loop at once, at its head.
            if (pc == first && region_.code[pc].code == Code::Budget && f_->blocks[b].image_start) {
                if (const auto loop = copy_loop(pc)) text_run(*loop);
            }
        }
        if (error_.empty() && !terminated) terminate(Op::Jump);
        filled(b);
    }

    // --- Copy loops --------------------------------------------------------------

    // What a register holds during one turn of a loop, in terms of the
    // values at the turn's start.
    struct TurnValue {
        enum class Kind : std::uint8_t {
            Unknown,
            Slot,      // slot `slot` plus `add` (`wide`: as a uint64 index)
            Const,     // the bits `add`
            Byte,      // the text's byte `add` places after the index
            Field,     // the list field read from the object in slot `slot`
            Below,     // slot `slot` plus `add` <= slot `other`
            Distance,  // slot `slot` minus slot `other`
            AtLeast,   // that distance >= `add`
        };
        Kind kind = Kind::Unknown;
        std::uint32_t slot = none;
        std::uint32_t other = none;
        std::int64_t add = 0;
        bool wide = false;
        bool operator==(const TurnValue&) const = default;
    };

    // A loop that does nothing but append the bytes [index, end) of a text to
    // a list, `group` of them a turn.
    struct CopyLoop {
        std::uint32_t index = none;   // slots (int32)
        std::uint32_t end = none;
        std::uint32_t source = none;  // slot of the text
        std::uint32_t source_type = none;
        TurnValue list;               // Slot or Field
        std::uint32_t list_type = none;
        const nvr::Exit* field = nullptr;  // the ReadField of a Field
        std::uint32_t group = 0;
        std::uint64_t charge = 0;
        // From this distance on the loop makes one append-run (0: never).
        std::uint64_t batch = 0;
        // The other slots a turn leaves changed, with what they hold after it.
        std::vector<std::pair<std::uint32_t, TurnValue>> writes;
    };

    bool int32_slot(std::uint32_t slot) const {
        return slot < slots_ && f_->slot_types[slot].type == Type::Int && f_->slot_types[slot].width == 32;
    }

    // Follows the code of one turn from the head's Budget at `head` back to
    // it, and says what the loop is when every op of the turn is one of a
    // copy loop's. An op that could do anything else ends the attempt, so a
    // turn that TextRun makes can fail nowhere but in what TextRun checks:
    // its arithmetic stays between 0 and the end, its reads in the text.
    std::optional<CopyLoop> copy_loop(std::uint32_t head) const {
        using Kind = TurnValue::Kind;
        using lift::Opcode;
        if (!inline_insertions(variant_)) return {};
        const auto& code = region_.code;
        CopyLoop loop;
        std::map<std::uint32_t, TurnValue> now;
        std::vector<std::pair<std::uint32_t, std::int64_t>> sums;
        const auto get = [&](std::uint32_t reg) -> TurnValue {
            if (const auto it = now.find(reg); it != now.end()) return it->second;
            if (reg < slots_) return {Kind::Slot, reg};
            if (const auto it = immediates_.find(reg); it != immediates_.end()) {
                return {Kind::Const, none, none, static_cast<std::int64_t>(it->second)};
            }
            return {};
        };
        const auto lifted = [&](const lift::Instruction& in, const TurnValue& a, const TurnValue& b) -> TurnValue {
            const bool int32 = in.width == 32 && in.is_signed && in.format == lift::FloatType::None;
            const auto variable = [&](const TurnValue& v) { return v.kind == Kind::Slot && !v.wide && int32_slot(v.slot); };
            if (!int32 || !variable(a)) {
                if (int32 && in.op == Opcode::GreaterEqual && a.kind == Kind::Distance && b.kind == Kind::Const) {
                    return {Kind::AtLeast, a.slot, a.other, b.add};
                }
                return {};
            }
            switch (in.op) {
            case Opcode::Add:
            case Opcode::AddWrapping:
            case Opcode::Subtract:
            case Opcode::SubtractWrapping: {
                const bool minus = in.op == Opcode::Subtract || in.op == Opcode::SubtractWrapping;
                if (b.kind == Kind::Const && b.add >= 0 && b.add <= 8) {
                    const TurnValue sum{Kind::Slot, a.slot, none, minus ? a.add - b.add : a.add + b.add};
                    sums.emplace_back(sum.slot, sum.add);
                    return sum;
                }
                if (in.op == Opcode::SubtractWrapping && variable(b) && a.add == 0 && b.add == 0) {
                    return {Kind::Distance, a.slot, b.slot};
                }
                return {};
            }
            case Opcode::Less:
            case Opcode::LessEqual:
                if (!variable(b)) return {};
                return {Kind::Below, a.slot, b.slot, a.add - b.add + (in.op == Opcode::Less ? 1 : 0)};
            case Opcode::Index: {
                auto index = a;
                index.wide = true;
                return index;
            }
            default: return {};
            }
        };
        // The element the append of `op` adds is the turn's next byte.
        std::uint32_t appended = 0;
        const auto append = [&](const tier2::Op& op) {
            const auto& exit = *region_.exits[op.index];
            if (exit.kind != nvr::ExitKind::State || op.width != 2 || op.dst != none || exit.poll ||
                !scalar_append(image_, exit)) {
                return false;
            }
            const auto type = exit.arguments[0].type;
            const auto& element = image_.types[image_.types[type].reference];
            if (element.kind != nvr::TypeKind::Unsigned || element.width != 8) return false;
            const auto list = get(region_.operands[op.other]);
            const auto byte = get(region_.operands[op.other + 1]);
            if (byte.kind != Kind::Byte || byte.add != appended) return false;
            if (!((list.kind == Kind::Slot && list.add == 0 && !list.wide) || list.kind == Kind::Field)) return false;
            if (appended != 0 && (!(list == loop.list) || type != loop.list_type)) return false;
            loop.list = list;
            loop.list_type = type;
            ++appended;
            return true;
        };
        // An append-run is the loop's own later turns: over the same list,
        // index, end, byte and text as the append of the other arm.
        std::optional<nvr::AppendRunKind> run_kind;
        const auto run_arm = [&](const tier2::Op& run, const tier2::Op& single) {
            if (run.code != Code::Helper || single.code != Code::Helper || run.target != single.target ||
                run.block != single.block || run.width != 5 || single.width != 2 || run.dst != loop.index) {
                return false;
            }
            const auto& exit = *region_.exits[run.index];
            if (exit.kind != nvr::ExitKind::State || exit.operation != nvr::StateOp::AppendRun || exit.poll) return false;
            const auto argument = [&](const tier2::Op& op, unsigned i) { return get(region_.operands[op.other + i]); };
            const TurnValue index{Kind::Slot, loop.index}, end{Kind::Slot, loop.end}, source{Kind::Slot, loop.source};
            if (!(argument(run, 0) == argument(single, 0)) || !(argument(run, 1) == index) || !(argument(run, 2) == end) ||
                !(argument(run, 3) == argument(single, 1)) || !(argument(run, 4) == source)) {
                return false;
            }
            run_kind = static_cast<nvr::AppendRunKind>(exit.immediate);
            return true;
        };
        bool polled = false;
        const auto label = head;
        auto pc = head + 1;
        for (unsigned count = 0;; ++count) {
            if (pc == label) break;
            if (count == 128 || pc >= code.size()) return {};
            const auto& op = code[pc];
            switch (op.code) {
            case Code::Budget: break;
            case Code::Lift: {
                const auto& in = region_.instructions[op.index];
                const auto n = arity(in);
                now[op.dst] = lifted(in, n >= 1 ? get(op.a) : TurnValue{}, n >= 2 ? get(op.b) : TurnValue{});
                // An instruction that can fail does so in no turn TextRun
                // makes only if it is one of those above.
                if (now[op.dst].kind == Kind::Unknown && can_fail(in)) return {};
                break;
            }
            case Code::Mask: {
                const auto from = get(op.a);
                const bool same = (from.kind == Kind::Byte && op.width >= 8) ||
                                  (from.kind == Kind::Slot && !from.wide && int32_slot(from.slot) && op.width >= 32);
                now[op.dst] = same ? from : TurnValue{};
                break;
            }
            case Code::Move:
            case Code::Store: now[op.dst] = get(op.a); break;
            case Code::Poll: polled = true; break;
            case Code::Complete:
            case Code::Jump:
                if (op.code == Code::Complete || (op.flags & tier2::completes) != 0) {
                    loop.charge += block_charge(std::exchange(polled, false));
                }
                if (op.code == Code::Jump) {
                    pc = op.target;
                    continue;
                }
                break;
            case Code::Branch: {
                const auto test = get(op.a);
                if (loop.index == none) {
                    // The loop's own test: a turn while index + group <= end.
                    if (test.kind != Kind::Below || test.slot == test.other || test.add < 1 || test.add > 8) return {};
                    loop.index = test.slot;
                    loop.end = test.other;
                    loop.group = static_cast<std::uint32_t>(test.add);
                    pc = op.target;
                    continue;
                }
                if (test.kind != Kind::AtLeast || test.slot != loop.end || test.other != loop.index || test.add <= 0 ||
                    test.add > 0xFFFF || op.target >= code.size() || op.other >= code.size() ||
                    !run_arm(code[op.target], code[op.other])) {
                    return {};
                }
                loop.batch = static_cast<std::uint64_t>(test.add);
                pc = op.other;
                continue;
            }
            case Code::State: {
                const auto& exit = *region_.exits[op.index];
                if (loop.index == none || exit.poll || exit.kind != nvr::ExitKind::State) return {};
                if (exit.operation == nvr::StateOp::ReadField && op.width == 1 && loop.field == nullptr) {
                    const auto object = get(region_.operands[op.other]);
                    if (object.kind != Kind::Slot || object.add != 0 || object.wide) return {};
                    loop.field = &exit;
                    now[op.dst] = {Kind::Field, object.slot};
                } else if (exit.operation == nvr::StateOp::ReadElement && op.width == 2) {
                    const auto text = get(region_.operands[op.other]);
                    const auto at = get(region_.operands[op.other + 1]);
                    const auto type = exit.arguments[0].type;
                    const auto kind = image_.types[type].kind;
                    if ((kind != nvr::TypeKind::Text && kind != nvr::TypeKind::Bytes) || text.kind != Kind::Slot ||
                        text.add != 0 || text.wide || at.kind != Kind::Slot || !at.wide || at.slot != loop.index ||
                        at.add < 0 || at.add >= loop.group || (loop.source != none && loop.source != text.slot) ||
                        (loop.source != none && loop.source_type != type)) {
                        return {};
                    }
                    loop.source = text.slot;
                    loop.source_type = type;
                    now[op.dst] = {Kind::Byte, none, none, at.add};
                } else {
                    return {};
                }
                break;
            }
            case Code::Helper:
                if (loop.index == none || !append(op)) return {};
                loop.charge += block_charge(false);
                pc = op.target;
                continue;
            default: return {};
            }
            ++pc;
        }
        if (loop.index == none || loop.source == none || appended != loop.group || polled) return {};
        if (loop.field != nullptr && loop.list.kind != Kind::Field) return {};
        // The turn's sums stay in range where 0 <= index and index + group <= end.
        const auto group = static_cast<std::int64_t>(loop.group);
        for (const auto& [slot, add] : sums) {
            const bool fits = slot == loop.index ? add >= 0 && add <= group : slot == loop.end ? add <= 0 && add >= -group : false;
            if (!fits) return {};
        }
        if (run_kind) {
            // The steps append_run charges are the turn's blocks.
            const auto kind = *run_kind;
            const std::uint64_t steps = kind == nvr::AppendRunKind::TextQuadRange    ? 10
                                        : kind == nvr::AppendRunKind::TextFieldRange ? 5
                                                                                     : 4;
            if (kind == nvr::AppendRunKind::Repeat || (loop.charge & packed::step_mask) != steps ||
                loop.group != (kind == nvr::AppendRunKind::TextQuadRange ? 4U : 1U)) {
                return {};
            }
            // Under a scheduler it makes one turn only.
            if (task_variant(variant_)) loop.batch = 0;
            // From that length on it is a run for every length of whole turns
            // (run_singles), and never one turn alone.
            if (loop.batch % loop.group != 0 || loop.batch == loop.group) return {};
        }
        // What the machine code takes (Emitter::text_run).
        if (loop.charge > 0x7FFFFFFFU) return {};
        for (const auto& [reg, value] : now) {
            if (reg >= slots_ || value == TurnValue{Kind::Slot, reg}) continue;
            if (reg == loop.index) {
                if (!(value == TurnValue{Kind::Slot, reg, none, group})) return {};
                continue;
            }
            if (reg == loop.end || reg == loop.source || reg == loop.list.slot) return {};
            const auto type = f_->slot_types[reg];
            switch (value.kind) {
            case Kind::Byte:
                if (type != integer(8)) return {};
                break;
            case Kind::Slot:
                // The index as the last turn had it, or a slot no turn changes.
                if (value.wide || type != f_->slot_types[value.slot]) return {};
                if (value.slot != loop.index && (value.add != 0 || now.contains(value.slot))) return {};
                break;
            case Kind::Const:
                if (type.type != Type::Int) return {};
                break;
            case Kind::Field:
                if (type.type != Type::Ref) return {};
                break;
            default: return {};
            }
            loop.writes.emplace_back(reg, value);
        }
        // An index that a turn does not advance is no loop's.
        if (!now.contains(loop.index) || now.at(loop.index).add != group) return {};
        return loop;
    }

    // TextRun for `loop` at its head, and the slots, flags and counter the
    // turns leave: what follows is a later arrival at the same head.
    void text_run(const CopyLoop& loop) {
        using Kind = TurnValue::Kind;
        const auto state = entry_state(image_block_);
        const auto index = value(loop.index);
        const auto end = value(loop.end);
        const auto source = typed_entry(value(loop.source), loop.source_type, state);
        auto handle = value(loop.list.slot);
        if (loop.list.kind == Kind::Field) {
            const auto type = loop.field->arguments[0].type;
            const auto object = typed_entry(handle, type, state, loop.field->receiver_non_nil);
            heap_check(Op::CheckInit, object, none, loop.field->immediate, state);
            handle = heap_op(Op::LoadField, {Type::Ref, 64}, object, none, none, none, loop.field->immediate,
                             f_->type_tests[type_test(type)].words);
        }
        const auto list = typed_entry(handle, loop.list_type, state);
        const auto before = read(c_var(), cur_);
        const auto spec = run_spec(static_cast<std::uint32_t>(loop.charge), loop.group, static_cast<std::uint32_t>(loop.batch));
        Inst in;
        in.op = Op::TextRun;
        in.type = integer(32);
        in.operands[0] = before;
        in.operands[1] = kernel_steps();
        in.operands[2] = index;
        in.operands[3] = end;
        in.imm = spec;
        in.aux = 0;
        in.flags = Effect;
        set_extras(in, {list, source});
        const auto run = emit(std::move(in));
        Inst count;
        count.op = Op::RunCounter;
        count.type = integer(64);
        count.operands[0] = before;
        count.operands[1] = run;
        count.operands[2] = index;
        count.imm = spec;
        def_[cur_][c_var()] = emit(std::move(count));
        def_[cur_][slot_var(loop.index)] = run;
        const auto pure = [&](lift::Opcode op, unsigned width, ValueType type, std::uint32_t a, std::uint32_t b) {
            Inst lift;
            lift.op = Op::Lift;
            lift.lifted.op = op;
            lift.lifted.width = static_cast<std::uint8_t>(width);
            lift.type = type;
            lift.operands[0] = a;
            lift.operands[1] = b;
            return emit(std::move(lift));
        };
        // Whether it made a turn, which writes the other slots.
        const auto ran = loop.writes.empty() ? none : pure(lift::Opcode::NotEqual, 32, integer(1), run, index);
        std::vector<std::pair<std::uint32_t, std::uint32_t>> values;
        for (const auto& [slot, after] : loop.writes) {
            const auto type = f_->slot_types[slot];
            const auto old = value(slot);
            std::uint32_t made = none;
            switch (after.kind) {
            case Kind::Byte: {
                Inst byte;
                byte.op = Op::RunByte;
                byte.type = type;
                byte.operands[0] = run;
                byte.operands[1] = index;
                byte.operands[2] = source;
                byte.operands[3] = old;
                byte.imm = byte_spec(static_cast<std::uint32_t>(after.add), loop.group, static_cast<std::uint32_t>(loop.batch));
                values.emplace_back(slot, emit(std::move(byte)));
                continue;
            }
            case Kind::Const: made = constant(static_cast<std::uint64_t>(after.add), type); break;
            case Kind::Field: made = handle; break;
            default:
                made = after.slot != loop.index
                           ? value(after.slot)
                           : after.add == loop.group
                                 ? run
                                 : pure(lift::Opcode::SubtractWrapping, 32, integer(32), run,
                                        constant(loop.group - static_cast<std::uint64_t>(after.add), integer(4)));
                break;
            }
            Inst select;
            select.op = Op::Select;
            select.type = type;
            select.operands[0] = ran;
            set_extras(select, {old, made});
            values.emplace_back(slot, emit(std::move(select)));
        }
        for (const auto& [slot, v] : values) {
            const auto flag = read(flag_var(slot), cur_);
            def_[cur_][flag_var(slot)] = pure(lift::Opcode::Or, 1, integer(1), flag, ran);
            def_[cur_][slot_var(slot)] = v;
        }
        entry_states_[image_block_] = commit_state(image_block_, def_[cur_][c_var()]);
    }

    // --- Heap access (the inline state operations) ------------------------------

    // The test of an entry of static type `type_index`: what typed_entry's
    // `compatible` accepts (machine.cpp), as a set of layouts or type indices.
    std::uint32_t type_test(std::uint32_t type_index) {
        const auto key = std::make_pair(std::uint32_t{0}, type_index);
        if (const auto found = tests_.find(key); found != tests_.end()) return found->second;
        TypeTest test;
        const auto& t = image_.types[type_index];
        switch (t.kind) {
        case nvr::TypeKind::Object: return class_test(t.reference, key);
        case nvr::TypeKind::Array:
        case nvr::TypeKind::List:
            test.kind = static_cast<std::uint8_t>(t.kind == nvr::TypeKind::Array ? EntryKind::Array : EntryKind::List);
            for (std::uint32_t other = 0; other < image_.types.size(); ++other) {
                if (types_.same(other, type_index)) test.types.push_back(other);
            }
            break;
        case nvr::TypeKind::Text:
        case nvr::TypeKind::Bytes:
            test.kind = static_cast<std::uint8_t>(t.kind == nvr::TypeKind::Text ? EntryKind::Text : EntryKind::Bytes);
            test.any_type = true;
            break;
        default:
            // No entry is compatible with a type that is not a reference.
            test.kind = 0xff;
            break;
        }
        return add_test(std::move(test), key);
    }

    // The objects whose layout derives from `layout` (TypeSystem::derives),
    // and the initialized-word count they share, if they all have one.
    std::uint32_t class_test(std::uint32_t layout, std::pair<std::uint32_t, std::uint32_t> key) {
        TypeTest test;
        test.kind = static_cast<std::uint8_t>(EntryKind::Object);
        std::uint32_t words = none;
        bool same = true;
        for (std::uint32_t l = 0; l < image_.layouts.size(); ++l) {
            if (!types_.derives(l, layout)) continue;
            test.types.push_back(l);
            const auto w = static_cast<std::uint32_t>((image_.layouts[l].fields.size() + 63) / 64);
            if (words == none) words = w;
            else if (w != words) same = false;
        }
        test.words = same ? words : none;
        return add_test(std::move(test), key);
    }

    std::uint32_t layout_test(std::uint32_t layout) {
        const auto key = std::make_pair(std::uint32_t{1}, layout);
        if (const auto found = tests_.find(key); found != tests_.end()) return found->second;
        return class_test(layout, key);
    }

    std::uint32_t add_test(TypeTest test, std::pair<std::uint32_t, std::uint32_t> key) {
        const auto id = static_cast<std::uint32_t>(f_->type_tests.size());
        f_->type_tests.push_back(std::move(test));
        tests_[key] = id;
        return id;
    }

    // A checked 64-bit unsigned operation of the builder's own (never part of
    // a block's graph): it deoptimizes to `state` as a lifted block's does.
    std::uint32_t arithmetic(lift::Opcode op, std::uint32_t a, std::uint32_t b, std::uint32_t state) {
        lift::Instruction lifted;
        lifted.op = op;
        lifted.width = 64;
        Inst in;
        in.op = Op::Lift;
        in.lifted = lifted;
        in.operands[0] = a;
        in.operands[1] = b;
        in.type = result_type(lifted, width_of(a), width_of(b));
        if (can_fail(lifted)) {
            in.flags = Checked;
            in.state = state;
        }
        return emit(std::move(in));
    }

    // A heap check (or, for Lookup, the entry it finds) on `a` and `b`.
    std::uint32_t heap_check(Op op, std::uint32_t a, std::uint32_t b, std::uint64_t imm, std::uint32_t state,
                             bool reference = false) {
        Inst in;
        in.op = op;
        in.operands[0] = a;
        in.operands[1] = b;
        in.imm = imm;
        in.flags = static_cast<std::uint16_t>(Checked | (reference ? ReferenceCheck : 0));
        in.state = state;
        if (op == Op::Lookup) in.type = {Type::Ptr, 0};
        return emit(std::move(in));
    }

    std::uint32_t heap_op(Op op, ValueType type, std::uint32_t a, std::uint32_t b = none, std::uint32_t c = none,
                          std::uint32_t d = none, std::uint64_t imm = 0, std::uint32_t aux = none,
                          std::uint32_t guard = none) {
        Inst in;
        in.op = op;
        in.type = type;
        in.operands[0] = a;
        in.operands[1] = b;
        in.operands[2] = c;
        in.operands[3] = d;
        in.imm = imm;
        in.aux = aux;
        in.guard = guard;
        if (op == Op::StoreField || op == Op::StoreElement || op == Op::StoreGlobal || op == Op::Widen) in.flags = Effect;
        return emit(std::move(in));
    }

    // typed_entry (machine.cpp): nil is a trap of its own for an object
    // type, then the handle must name a live entry of the type.
    std::uint32_t typed_entry(std::uint32_t handle, std::uint32_t type_index, std::uint32_t state,
                              bool non_nil = false) {
        if (!non_nil && image_.types[type_index].kind == nvr::TypeKind::Object && image_.minor_version >= 2) {
            heap_check(Op::CheckNotNil, handle, none, 0, state);
        }
        // Lookup still deoptimizes for nil. A replay reports the original trap.
        const auto entry = heap_check(Op::Lookup, handle, none, 0, state);
        heap_check(Op::CheckKind, entry, none, type_test(type_index), state);
        return entry;
    }

    std::uint32_t lift64(lift::Opcode code, std::uint32_t a, std::uint32_t b, unsigned width = 64, bool is_signed = false) {
        Inst in;
        in.op = Op::Lift;
        in.lifted.op = code;
        in.lifted.width = 64;
        in.lifted.is_signed = is_signed;
        in.operands[0] = a;
        in.operands[1] = b;
        in.type = integer(width);
        return emit(std::move(in));
    }

    // `yes` where the i1 `test` is 1, else `no`.
    std::uint32_t choose(std::uint32_t test, std::uint32_t yes, std::uint32_t no) {
        Inst in;
        in.op = Op::Select;
        in.operands[0] = test;
        in.type = integer(64);
        set_extras(in, {no, yes});
        return emit(std::move(in));
    }

    // The step charge of a kernel that pure_kernel_cost admits, from what its
    // formula sees of each parameter: a length, or an integer that counts as 0
    // when it is negative. pure_kernel_cost has shown that no sum wraps.
    std::uint32_t kernel_cost(const kernels::KernelInfo& info, const std::vector<std::uint32_t>& seen) {
        using lift::Opcode;
        std::vector<std::uint32_t> stack;
        for (std::size_t i = 0; i < info.cost.step_count; ++i) {
            const auto& step = info.cost.steps[i];
            if (step.op == kernels::Op::Const) {
                stack.push_back(constant(step.value, integer(64)));
                continue;
            }
            if (step.op == kernels::Op::Arg) {
                stack.push_back(seen[step.value]);
                continue;
            }
            const auto b = stack.back();
            stack.pop_back();
            const auto a = stack.back();
            switch (step.op) {
            case kernels::Op::Add: stack.back() = lift64(Opcode::AddWrapping, a, b); break;
            case kernels::Op::Min: stack.back() = choose(lift64(Opcode::Less, b, a, 1), b, a); break;
            case kernels::Op::Sub:
                stack.back() = lift64(Opcode::SubtractWrapping, choose(lift64(Opcode::Less, a, b, 1), b, a), b);
                break;
            default:  // Div, by a power of two
                stack.back() = lift64(Opcode::ShiftRight, a,
                                      constant(static_cast<std::uint64_t>(std::countr_zero(f_->insts[b].imm)), integer(6)));
                break;
            }
        }
        return stack.back();
    }

    // The object of a direct kernel call's status, error offset and value, as
    // nvm::detail::call_kernel makes it: an error has the value 0, a success
    // the offset 0. The call has happened and its charge is in `k`, so the
    // allocation's slow path only allocates, by an exit of its own that has
    // the fields as arguments.
    void outcome(const tier2::Op& op, const nvr::Exit& exit, std::uint32_t call, std::uint32_t c, std::uint32_t k) {
        const auto word = [&](std::uint64_t number) {
            Inst in;
            in.op = Op::ResultWord;
            in.operands[0] = call;
            in.imm = number;
            in.type = integer(64);
            return emit(std::move(in));
        };
        const auto raw_value = word(detail::outcome_value);
        const auto raw_offset = word(detail::outcome_offset);
        const auto zero = constant(0, integer(64));
        const auto good = lift64(lift::Opcode::Equal, call, zero, 1);
        const std::vector<std::uint32_t> fields{call, choose(good, zero, raw_offset), choose(good, raw_value, zero)};

        const auto result = image_.kernels[exit.immediate].result_type;
        auto made = std::make_shared<nvr::Exit>(exit);
        made->operation = nvr::StateOp::AllocateObject;
        made->immediate = image_.types[result].reference;
        made->arguments.clear();
        const auto charged = counter_add(c, 1);
        def_[cur_][c_var()] = charged;
        def_[cur_][k_var()] = k;
        Inst in;
        in.op = Op::AllocObject;
        in.operands[0] = charged;
        in.aux = static_cast<std::uint32_t>(f_->exits.size());
        in.imm = fields.size();
        in.flags = Effect;
        in.state = commit_state(op.block, charged);
        in.type = slot_type_or(exit.result_slot, ValueType{Type::Ref, 64});
        set_extras(in, fields);
        f_->exits.push_back(made.get());
        f_->own_exits.push_back(std::move(made));
        const auto object = emit(std::move(in));
        write(op.dst, object, true);
    }

    // The kernel native code calls directly for `exit`. An outcome is an
    // object that it allocates itself.
    std::optional<std::uint32_t> direct_kernel(const nvr::Exit& exit) const {
        const auto kernel = detail::pure_kernel_exit(image_, exit);
        if (kernel && detail::kernel_outcome(kernels::kKernels[*kernel]) &&
            !inline_insertions(variant_)) {
            return std::nullopt;
        }
        return kernel;
    }

    // The block of an exit that calls kernel `index` of the kernel table: its
    // step, the kernel's steps, and the call. Every check is one the block's
    // entry covers, so nothing is written back.
    void pure_kernel(const tier2::Op& op, const nvr::Exit& exit, std::uint32_t index,
                     const std::vector<std::uint32_t>& arguments) {
        const auto& info = kernels::kKernels[index];
        const auto state = entry_state(op.block);
        std::vector<std::uint32_t> operands;
        std::vector<std::uint32_t> seen;
        for (std::size_t p = 0; p < arguments.size(); ++p) {
            const auto kind = info.params[p];
            if (kind == kernels::Kind::Text) {
                const auto entry = typed_entry(arguments[p], exit.arguments[p].type, state);
                const auto length = heap_op(Op::LoadLength, integer(64), entry);
                operands.push_back(entry);
                operands.push_back(length);
                seen.push_back(length);
                continue;
            }
            operands.push_back(arguments[p]);
            // Only a scalar that the charge names is looked at.
            const auto named = std::any_of(info.cost.steps, info.cost.steps + info.cost.step_count, [&](const auto& step) {
                return step.op == kernels::Op::Arg && step.value == p;
            });
            auto value = arguments[p];
            if (named && kernels::signed_kind(kind)) {
                const auto zero = constant(0, integer(64));
                value = choose(lift64(lift::Opcode::Less, value, zero, 1, true), zero, value);
            }
            seen.push_back(value);
        }
        const auto c = read(c_var(), cur_);
        const auto k = lift64(lift::Opcode::AddWrapping, read(k_var(), cur_), kernel_cost(info, seen));
        Inst in;
        in.op = Op::PureKernel;
        in.operands[0] = c;
        in.operands[2] = k;
        in.imm = index;
        in.aux = 1;
        in.flags = Checked;
        in.state = state;
        const auto result = detail::pure_kernel_result(info);
        in.type = result == kernels::Kind::F64    ? ValueType{Type::F64, 64}
                  : result == kernels::Kind::Bool ? integer(1)
                                                  : integer(kernels::scalar_width(result));
        set_extras(in, operands);
        const auto id = emit(std::move(in));
        ++f_->pass_counts["build.pure_kernel"];
        if (detail::kernel_outcome(info)) {
            outcome(op, exit, id, c, k);
            terminate(Op::Jump);
            return;
        }
        def_[cur_][c_var()] = counter_add(c, 1);
        def_[cur_][k_var()] = k;
        if (op.dst != none) write(op.dst, id, true);
        terminate(Op::Jump);
    }

    // The declared element width, in bytes, of a collection of type
    // `type_index` (one for text and bytes).
    unsigned declared_bytes(std::uint32_t type_index) const {
        const auto& t = image_.types[type_index];
        if (t.kind != nvr::TypeKind::Array && t.kind != nvr::TypeKind::List) return 1;
        return static_cast<unsigned>(element_width(image_.types[t.reference]));
    }

    // Whether the producer of `v` guarantees a word that fits `bytes` bytes.
    bool fits(std::uint32_t v, unsigned bytes) const {
        const auto& in = f_->insts[v];
        if (bytes >= 8 || (in.type.type == Type::Int && in.type.width <= 8 * bytes)) return true;
        // An opaque binary32 word may require eight-byte storage.
        return bytes == 4 && detail::rounded_binary32(in);
    }

    // The inline form of a state operation (docs/runtime/NVM.md,
    // "Execution tiers"): state()'s reads and writes on the published layout,
    // its traps as checks that deoptimize to the block's entry. False for an
    // operation that stays a StateCall.
    bool inline_heap_operation(const tier2::Op& op, const nvr::Exit& exit) {
        using nvr::StateOp;
        // A collection of aggregates (NVR 1.7) holds `k` eight-byte words per
        // element: its length is the count word divided by k, and a component
        // is the word at element * k + component. The operations that build
        // or change one stay helpers (translate's Helper case).
        const auto* components =
            !exit.arguments.empty() ? nvr::collection_components(image_, exit.arguments[0].type) : nullptr;
        if (components != nullptr && exit.operation != StateOp::ReadLength && exit.operation != StateOp::ReadVersion &&
            exit.operation != StateOp::ReadComponent && exit.operation != StateOp::WriteComponent) {
            return false;
        }
        // Journal needs the typed old value before any overwrite. Like
        // Profile and Checkable, it leaves these stores to state().
        switch (exit.operation) {
        case StateOp::ReadTag:
        case StateOp::ReadField:
        case StateOp::ReadGlobal:
        case StateOp::ReadLength:
        case StateOp::ReadElement:
        case StateOp::ReadVersion:
        case StateOp::ReadComponent:
        case StateOp::TextEqual:
        case StateOp::ClassIs:
        case StateOp::ClassCast: break;
        case StateOp::WriteField:
        case StateOp::WriteGlobal:
        case StateOp::WriteElement:
        case StateOp::WriteComponent:
            if (!inline_overwrites(variant_)) return false;
            break;
        case StateOp::ScalarText:
            if (exit.arguments.size() < 2) return false;
            break;
        default: return false;
        }
        const auto args = values(op.other, op.width);
        const auto& types = exit.arguments;
        const auto state = entry_state(op.block);
        const auto result_type = slot_type_or(exit.result_slot, integer(64));
        std::uint32_t result = none;
        switch (exit.operation) {
        case StateOp::ReadTag: {
            const auto entry = typed_entry(args[0], types[0].type, state, exit.receiver_non_nil);
            // Lookup and CheckKind still deoptimize on a bad receiver. If
            // exactly one layout passes, its tag also resolves a subsequent
            // dispatch, even when this is the first call at that site.
            const auto& test = f_->type_tests[type_test(types[0].type)];
            result = !test.any_type && test.types.size() == 1 ? constant(test.types.front(), result_type)
                                                              : heap_op(Op::LoadTag, result_type, entry);
            break;
        }
        case StateOp::ReadField: {
            const auto entry = typed_entry(args[0], types[0].type, state, exit.receiver_non_nil);
            heap_check(Op::CheckInit, entry, none, exit.immediate, state);
            result = heap_op(Op::LoadField, result_type, entry, none, none, none, exit.immediate,
                             f_->type_tests[type_test(types[0].type)].words);
            break;
        }
        case StateOp::WriteField: {
            const auto entry = typed_entry(args[0], types[0].type, state, exit.receiver_non_nil);
            const auto id = heap_op(Op::StoreField, {}, entry, args[1], none, none, exit.immediate,
                                    f_->type_tests[type_test(types[0].type)].words);
            bool is_ref = true;
            const auto& obj_type = image_.types[types[0].type];
            if (obj_type.kind == nvr::TypeKind::Object && obj_type.reference < image_.layouts.size()) {
                const auto& fields = image_.layouts[obj_type.reference].fields;
                if (exit.immediate < fields.size()) {
                    is_ref = nvr::is_reference(image_.types[fields[exit.immediate]].kind);
                }
            }
            if (is_ref) f_->insts[id].flags |= RefWrite;
            break;
        }
        case StateOp::ReadGlobal:
            if (const auto bits = constant_global(exit.immediate)) {
                // Every run starts it at its initializer and nothing
                // writes it, so the load always reads these bits.
                result = constant(*bits, result_type);
                break;
            }
            heap_check(Op::CheckGlobalInit, none, none, exit.immediate, state);
            result = heap_op(Op::LoadGlobal, result_type, none, none, none, none, exit.immediate);
            break;
        case StateOp::WriteGlobal: heap_op(Op::StoreGlobal, {}, args[0], none, none, none, exit.immediate); break;
        case StateOp::ReadLength: {
            result = heap_op(Op::LoadLength, result_type, typed_entry(args[0], types[0].type, state));
            if (components != nullptr) {
                // Elements, not words.
                const auto k = static_cast<std::uint64_t>(components->size());
                result = arithmetic(lift::Opcode::Divide, result, constant(k, integer(bits_of(k))), state);
                if (result_type.type == Type::Int && result_type.width < 64) {
                    Inst mask;
                    mask.op = Op::Mask;
                    mask.operands[0] = result;
                    mask.imm = result_type.width;
                    mask.type = result_type;
                    result = emit(std::move(mask));
                }
            }
            break;
        }
        case StateOp::ReadComponent:
        case StateOp::WriteComponent: {
            // The bounds check of ReadElement and WriteElement against the
            // length in elements, then the word of the component (checked_
            // aggregate_index, machine.cpp). Storage is always eight bytes.
            const auto entry = typed_entry(args[0], types[0].type, state);
            const auto k = static_cast<std::uint64_t>(components->size());
            const auto words = heap_op(Op::LoadLength, integer(64), entry);
            const auto elements = arithmetic(lift::Opcode::Divide, words, constant(k, integer(bits_of(k))), state);
            const auto bounds = heap_check(Op::CheckIndex, args[1], elements, 0, state);
            const auto first = arithmetic(lift::Opcode::Multiply, args[1], constant(k, integer(bits_of(k))), state);
            const auto word = arithmetic(lift::Opcode::Add, first, constant(exit.immediate, integer(bits_of(exit.immediate))),
                                         state);
            const auto data = heap_op(Op::LoadData, {Type::Ptr, 0}, entry);
            const auto storage = constant(8, integer(8));
            // The component rides in aux: its own alias class (Memory).
            const auto component = static_cast<std::uint32_t>(exit.immediate);
            if (exit.operation == StateOp::ReadComponent) {
                result = heap_op(Op::LoadElement, result_type, data, word, storage, none, 8, component, bounds);
            } else {
                const auto id = heap_op(Op::StoreElement, {}, data, word, storage, args[2], 8, component, bounds);
                // A reference write unless the component is known to be a scalar.
                const bool scalar = exit.immediate < components->size() &&
                                    !nvr::is_reference(image_.types[(*components)[exit.immediate]].kind);
                if (!scalar) f_->insts[id].flags |= RefWrite;
            }
            break;
        }
        case StateOp::ReadElement:
        case StateOp::WriteElement: {
            const auto entry = typed_entry(args[0], types[0].type, state);
            const auto length = heap_op(Op::LoadLength, integer(64), entry);
            const auto bounds = heap_check(Op::CheckIndex, args[1], length, 0, state);
            const auto declared = declared_bytes(types[0].type);
            if (exit.operation == StateOp::WriteElement && !fits(args[2], declared)) {
                // A value that may not fit the declared width: the reference
                // store, which widens the storage when it does not. It names
                // its bounds check, as an element access does (V10).
                heap_op(Op::Widen, {}, args[0], args[1], args[2], none, 0, none, bounds);
                break;
            }
            const auto& col_type = image_.types[types[0].type];
            const auto data = heap_op(Op::LoadData, {Type::Ptr, 0}, entry);
            const auto storage = (col_type.kind == nvr::TypeKind::Text || col_type.kind == nvr::TypeKind::Bytes)
                                     ? constant(1, integer(8))
                                     : declared == 8 ? constant(8, integer(8))
                                                     : heap_op(Op::LoadStorage, integer(8), entry);
            if (exit.operation == StateOp::ReadElement) {
                result = heap_op(Op::LoadElement, result_type, data, args[1], storage, none, declared, none, bounds);
            } else {
                const auto id = heap_op(Op::StoreElement, {}, data, args[1], storage, args[2], declared, none, bounds);
                // A reference write unless the element is known to be a scalar.
                const bool scalar =
                    col_type.kind == nvr::TypeKind::Text || col_type.kind == nvr::TypeKind::Bytes ||
                    ((col_type.kind == nvr::TypeKind::Array || col_type.kind == nvr::TypeKind::List) &&
                     col_type.reference < image_.types.size() && !nvr::is_reference(image_.types[col_type.reference].kind));
                if (!scalar) f_->insts[id].flags |= RefWrite;
            }
            break;
        }
        case StateOp::ReadVersion: {
            const auto entry = typed_entry(args[0], types[0].type, state);
            result = image_.types[types[0].type].kind == nvr::TypeKind::List ? heap_op(Op::LoadVersion, result_type, entry)
                                                                             : constant(0, result_type);
            break;
        }
        case StateOp::TextEqual: {
            const auto left = typed_entry(args[0], types[0].type, state);
            const auto right = typed_entry(args[1], types[1].type, state);
            result = heap_op(Op::TextEqual, result_type, left, right);
            break;
        }
        case StateOp::ClassIs:
        case StateOp::ClassCast: {
            // Nil gives false, or itself, before any check.
            const auto entry = heap_check(Op::Lookup, args[0], none, 1, state);
            heap_check(Op::CheckKind, entry, none, type_test(types[0].type), state);
            const auto test = layout_test(static_cast<std::uint32_t>(exit.immediate));
            if (exit.operation == StateOp::ClassIs) {
                result = heap_op(Op::TestKind, result_type, entry, none, none, none, test);
            } else {
                heap_check(Op::CheckKind, entry, none, test, state);
                result = args[0];
            }
            break;
        }
        case StateOp::ScalarText: {
            const auto names = static_cast<std::uint32_t>(args.size() - 1);
            heap_check(Op::CheckIndex, args[0], constant(names, integer(bits_of(names))), 0, state);
            Inst in;
            in.op = Op::Select;
            in.type = result_type;
            in.operands[0] = args[0];
            set_extras(in, std::vector<std::uint32_t>(args.begin() + 1, args.end()));
            result = emit(std::move(in));
            break;
        }
        default: return false;
        }
        // An operation without a result gives 0, as state() returns it.
        if (op.dst != none) write(op.dst, result != none ? result : constant(0, result_type), false);
        return true;
    }

    // An allocation of an object, or an append, as an operation with an
    // inline fast path whose slow path is the helper (design 6.7, 6.8): the
    // block's step, then the op, which writes the frame back only on its slow
    // path. An append checks its list first, as the reference's typed_entry
    // does: a failure deoptimizes to the block's entry, and tier 1 traps
    // there. So does a removal of an element. False for any other helper.
    bool fast_path(const tier2::Op& op, const nvr::Exit& exit, const std::vector<std::uint32_t>& arguments) {
        // The state operation of any other exit says nothing.
        if (!inline_insertions(variant_) || exit.kind != nvr::ExitKind::State) return false;
        const bool allocates = exit.operation == nvr::StateOp::AllocateObject && arguments.empty() &&
                               exit.immediate < image_.layouts.size();
        const bool aggregate = aggregate_append(image_, exit) && arguments.size() == exit.arguments.size();
        const bool appends = aggregate || (arguments.size() == 2 && scalar_append(image_, exit));
        const auto removed = arguments.size() == 2 ? removal_words(image_, exit, variant_) : 0;
        std::uint64_t fast_spec = 0;
        if (removed != 0) {
            fast_spec = static_cast<std::uint64_t>(FastOpKind::RemoveLast) |
                        (std::uint64_t{exit.arguments[0].type} << 8) | (std::uint64_t{removed} << 40);
        } else if (!allocates && !appends) {
            const auto pack = [](FastOpKind kind, std::uint32_t result_type, std::uint64_t extra = 0) {
                return static_cast<std::uint64_t>(kind) | (std::uint64_t{result_type} << 8) | (extra << 40);
            };
            const auto& fn_types = image_.functions[region_.function].frame_types;
            if (exit.operation == nvr::StateOp::TextSlice && arguments.size() == 3 && !exit.arguments.empty()) {
                fast_spec = pack(FastOpKind::TextSlice, exit.arguments[0].type);
            } else if (exit.operation == nvr::StateOp::ScalarText && arguments.size() == 1 &&
                       !exit.arguments.empty() && exit.result_slot != none && exit.result_slot < fn_types.size()) {
                const auto& arg_t = image_.types[exit.arguments[0].type];
                if (arg_t.kind == nvr::TypeKind::Bool || arg_t.kind == nvr::TypeKind::Unsigned ||
                    arg_t.kind == nvr::TypeKind::Signed) {
                    const std::uint64_t k = arg_t.kind == nvr::TypeKind::Bool     ? 0U
                                            : arg_t.kind == nvr::TypeKind::Unsigned ? 1U
                                                                                    : 2U;
                    const std::uint64_t extra = k | (std::uint64_t{arg_t.width} << 8);
                    fast_spec = pack(FastOpKind::IntText, fn_types[exit.result_slot], extra);
                }
            } else if (exit.operation == nvr::StateOp::ConcatText && arguments.size() >= 2 &&
                       arguments.size() <= max_fast_concat && exit.result_slot != none && exit.result_slot < fn_types.size()) {
                fast_spec = pack(FastOpKind::ConcatText, fn_types[exit.result_slot]);
            } else if (exit.operation == nvr::StateOp::AllocateCollection && arguments.size() <= max_fast_elements &&
                       exit.immediate < image_.types.size()) {
                // Aggregate elements too: the arguments are their words, eight
                // bytes each, as the entry holds them.
                const auto& col_t = image_.types[exit.immediate];
                if (col_t.kind == nvr::TypeKind::Array || col_t.kind == nvr::TypeKind::List) {
                    const std::uint64_t is_list = col_t.kind == nvr::TypeKind::List ? 1U : 0U;
                    const std::uint64_t w = static_cast<std::uint64_t>(declared_bytes(exit.immediate));
                    fast_spec = pack(FastOpKind::AllocCollection, exit.immediate, is_list | (w << 1));
                }
            } else if (exit.operation == nvr::StateOp::TextFromUtf8 && arguments.size() == 1 &&
                       exit.arguments.size() == 1 && exit.arguments[0].type < (1U << 24) &&
                       exit.immediate < image_.layouts.size() && image_.layouts[exit.immediate].fields.size() == 2) {
                fast_spec = pack(FastOpKind::TextFromUtf8, exit.immediate, exit.arguments[0].type);
            } else if (exit.operation == nvr::StateOp::ConstructText && arguments.size() == 1 &&
                       !exit.arguments.empty() && exit.immediate < image_.types.size() &&
                       exit.arguments[0].type < (std::uint32_t{1} << 20)) {
                const auto& dst_t = image_.types[exit.immediate];
                const auto& src_t = image_.types[exit.arguments[0].type];
                if ((dst_t.kind == nvr::TypeKind::Text || dst_t.kind == nvr::TypeKind::Bytes) &&
                    (src_t.kind == nvr::TypeKind::Array || src_t.kind == nvr::TypeKind::List)) {
                    const std::uint64_t is_text = dst_t.kind == nvr::TypeKind::Text ? 1U : 0U;
                    const std::uint64_t src_list = src_t.kind == nvr::TypeKind::List ? 1U : 0U;
                    const std::uint64_t extra = is_text | (src_list << 1) | (std::uint64_t{exit.arguments[0].type} << 4);
                    fast_spec = pack(FastOpKind::ConstructText, exit.immediate, extra);
                }
            }
            if (exit.operation == nvr::StateOp::Kernel && exit.result_slot != none) {
                fast_spec = detail::text_kernel_spec(image_, exit).value_or(0);
            }
            if (fast_spec == 0) return false;
        }
        std::uint32_t entry = none;
        if (appends || removed != 0) entry = typed_entry(arguments[0], exit.arguments[0].type, entry_state(op.block));
        const auto charged = counter_add(read(c_var(), cur_), 1);
        def_[cur_][c_var()] = charged;
        Inst in;
        in.op = allocates ? Op::AllocObject : appends ? Op::Append : Op::FastOp;
        in.operands[0] = charged;
        if (appends) {
            in.operands[1] = entry;
            if (!aggregate) in.operands[2] = arguments[1];
        } else if (removed != 0) {
            in.operands[1] = entry;
        }
        in.aux = op.index;
        in.imm = allocates ? image_.layouts[exit.immediate].fields.size()
                           : aggregate ? 8
                           : appends ? declared_bytes(exit.arguments[0].type) : fast_spec;
        in.flags = Effect;
        if ((appends || removed != 0) && appends_reference(image_, exit.arguments[0].type)) in.flags |= RefWrite;
        in.state = commit_state(op.block, charged);
        const bool has_result = allocates || (fast_spec != 0 && removed == 0);
        in.type = removed != 0 ? integer(64) : has_result ? slot_type_or(exit.result_slot, ValueType{Type::Ref, 64}) : ValueType{};
        set_extras(in, arguments);
        const auto id = emit(std::move(in));
        if (op.dst != none) {
            write(op.dst, has_result ? id : constant(0, slot_type_or(exit.result_slot, integer(64))),
                  true);
        }
        terminate(Op::Jump);
        return true;
    }

    // Translates the op at `pc`; true when it ended the block.
    bool translate(std::uint32_t pc) {
        const auto& op = region_.code[pc];
        switch (op.code) {
        case Code::Budget:
            budget(op.block);
            return false;
        case Code::Lift: {
            const auto& lifted = region_.instructions[op.index];
            Inst in;
            in.op = Op::Lift;
            in.lifted = lifted;
            const auto n = arity(lifted);
            if (n >= 1) in.operands[0] = value(op.a);
            if (n >= 2) in.operands[1] = value(op.b);
            in.type = result_type(lifted, n >= 1 ? width_of(in.operands[0]) : 0, n >= 2 ? width_of(in.operands[1]) : 0);
            if (can_fail(lifted)) {
                in.flags = Checked;
                in.state = entry_state(op.block);
            }
            const auto id = emit(std::move(in));
            write(op.dst, id, (op.flags & tier2::defines) != 0);
            return false;
        }
        case Code::Mask: {
            Inst in;
            in.op = Op::Mask;
            in.operands[0] = value(op.a);
            in.imm = op.width;
            in.type = integer(op.width);
            write(op.dst, emit(std::move(in)), false);
            return false;
        }
        case Code::Move: write(op.dst, value(op.a), false); return false;
        case Code::Gather: {
            std::vector<std::uint32_t> list;
            const auto* bits = region_.gathers.data() + op.index;
            for (unsigned i = 0; i < op.width; ++i) {
                list.push_back(value(bits[i].reg));
                list.push_back(bits[i].bit);
            }
            Inst in;
            in.op = Op::Gather;
            in.imm = op.width;
            in.type = integer(op.width);
            set_extras(in, list);
            write(op.dst, emit(std::move(in)), false);
            return false;
        }
        case Code::Store: write(op.dst, value(op.a), true); return false;
        case Code::Branch: {
            auto condition = value(op.a);
            if (!(f_->insts[condition].type.type == Type::Int && f_->insts[condition].type.width == 1)) {
                Inst in;
                in.op = Op::Mask;
                in.operands[0] = condition;
                in.imm = 1;
                in.type = integer(1);
                condition = emit(std::move(in));
            }
            terminate(Op::Branch, condition);
            return true;
        }
        case Code::Switch: {
            const auto index = value(op.a);
            Inst check;
            check.op = Op::SwitchCheck;
            check.operands[0] = index;
            check.imm = op.width;
            check.flags = Checked;
            check.state = entry_state(op.block);
            emit(std::move(check));
            terminate(Op::Switch, index, op.width);
            return true;
        }
        case Code::Dispatch: terminate(Op::Dispatch, value(op.a), op.index); return true;
        case Code::Jump:
            if (op.flags & tier2::completes) complete_block();
            terminate(Op::Jump);
            return true;
        case Code::CheckRef: {
            // check_reference: nil passes for an object type (images 0.2 and
            // later), anything else must be a live entry of the type.
            const auto& type = image_.types[op.index];
            const bool nil = type.kind == nvr::TypeKind::Object && image_.minor_version >= 2;
            const auto state = entry_state(op.block);
            const auto entry = heap_check(Op::Lookup, value(op.a), none, nil ? 1 : 0, state, true);
            heap_check(Op::CheckKind, entry, none, type_test(op.index), state, true);
            return false;
        }
        case Code::State: {
            const auto& exit = *region_.exits[op.index];
            if (exit.kind == nvr::ExitKind::State && inline_heap_operation(op, exit)) return false;
            Inst in;
            in.op = Op::StateCall;
            in.aux = op.index;
            if (exit.kind == nvr::ExitKind::Scheduler && exit.scheduler == nvr::SchedulerOp::Take) {
                // An inlined function has no physical frame to inspect.
                // Pass the receiving slot's declared type from its own image.
                const auto type = image_.functions[region_.function].frame_types[exit.result_slot];
                set_extras(in, {constant(type, integer(32))});
            } else {
                set_extras(in, values(op.other, op.width));
            }
            in.flags = Checked | Effect;
            in.state = entry_state(op.block);
            in.type = op.dst == none ? ValueType{} : slot_type_or(exit.result_slot, integer(64));
            const auto id = emit(std::move(in));
            if (op.dst != none) write(op.dst, id, false);
            return false;
        }
        case Code::Poll: polled_ = true; return false;
        case Code::Complete: complete_block(); return false;
        case Code::Leave:
            if (op.flags & tier2::completes) complete_block();
            {
                // The frame is written before the activation ends outside
                // native code: the state after the block's commit, at the
                // block the run goes on at.
                const auto count = read(c_var(), cur_);
                Inst back;
                back.op = Op::WriteBack;
                back.flags = Effect;
                back.state = commit_state(op.target, count);
                emit(std::move(back));
                Inst leave;
                leave.op = Op::Leave;
                leave.operands[0] = count;
                leave.operands[1] = kernel_steps();
                leave.imm = op.target;
                emit(std::move(leave));
            }
            return true;
        case Code::Deopt: {
            Inst in;
            in.op = Op::Deopt;
            in.operands[0] = read(c_var(), cur_);
            in.flags = Effect;
            in.state = entry_state(op.block);
            if (const auto left = left_out_.find(&op); left != left_out_.end() && error_.empty()) {
                // The mark counts every exit with this state, so it is not
                // the one that other checks of the block use.
                auto state = f_->states[in.state];
                state.outlined_target = true;
                if (f_->blocks[cur_].preds.size() == 1) {
                    state.tag = value(left->second->a);
                    state.table = left->second->index;
                }
                in.state = static_cast<std::uint32_t>(f_->states.size());
                f_->states.push_back(std::move(state));
                in.flags |= Checked;
                ++f_->outlined_helper_exits;
            }
            emit(std::move(in));
            return true;
        }
        case Code::HostReady: {
            if (inline_callee_) {
                terminate(Op::Jump);
                return true;
            }
            Inst ready;
            ready.op = Op::HostReady;
            ready.type = integer(1);
            ready.imm = op.index;
            terminate(Op::Branch, emit(std::move(ready)));
            return true;
        }
        case Code::Host: {
            // As a Helper: the block's step, the commit and the frame the
            // reference sees at the request. The helper gives whether the
            // request succeeded, and leaves the answer or the error in the
            // context.
            const auto& exit = *region_.exits[op.index];
            const auto arguments = values(op.other, op.width);
            const auto charged = counter_add(read(c_var(), cur_), 1);
            def_[cur_][c_var()] = charged;
            const auto state = commit_state(op.block, charged);
            Inst back;
            back.op = Op::WriteBack;
            back.flags = Effect;
            back.state = state;
            emit(std::move(back));
            Inst in;
            in.op = Op::Helper;
            in.operands[0] = charged;
            in.operands[1] = kernel_steps();
            in.aux = op.index;
            in.flags = Effect;
            in.state = state;
            in.type = integer(1);
            set_extras(in, arguments);
            const auto succeeded = emit(std::move(in));
            const auto word = [&](std::uint32_t reg, std::uint32_t slot, std::uint64_t index) {
                if (reg == none) return;
                Inst result;
                result.op = Op::ResultWord;
                result.operands[0] = succeeded;
                result.imm = index;
                result.type = slot_type_or(slot, integer(64));
                write(reg, emit(std::move(result)), false);
            };
            word(op.dst, exit.result_slot, 1);
            word(op.a, exit.error_slot, 2);
            terminate(Op::Branch, succeeded);
            return true;
        }
        case Code::Call:
        case Code::Helper: {
            const bool call = op.code == Code::Call;
            if (call ? outline_call(op) : outline_append_run(op)) {
                Inst in;
                in.op = Op::Deopt;
                in.operands[0] = read(c_var(), cur_);
                in.flags = Effect | Checked;
                in.state = entry_state(op.block);
                if (call && error_.empty()) f_->states[in.state].outlined_call = true;
                emit(std::move(in));
                ++f_->outlined_helper_exits;
                return true;
            }
            const auto& exit = *region_.exits[op.index];
            const auto arguments = values(op.other, op.width);
            if (!call && inline_sqrt(image_, exit) && arguments.size() == 1) {
                // The block's step, the kernel's charge of one step, and the
                // square root: nothing can fail (the Budget before covers the
                // charge), so there is no write-back and no frame state.
                def_[cur_][c_var()] = counter_add(read(c_var(), cur_), 1);
                def_[cur_][k_var()] = counter_add(read(k_var(), cur_), 1);
                Inst root;
                root.op = Op::Sqrt;
                root.type = {Type::F64, 64};
                root.operands[0] = arguments[0];
                const auto id = emit(std::move(root));
                if (op.dst != none) write(op.dst, id, true);
                terminate(Op::Jump);
                return true;
            }
            if (!call && arguments.size() == 1) {
                if (const auto tk = inline_text_kernel(image_, exit)) {
                    const auto state = entry_state(op.block);
                    const auto entry = typed_entry(arguments[0], exit.arguments[0].type, state);
                    const auto len = heap_op(Op::LoadLength, integer(64), entry);
                    Inst shr;
                    shr.op = Op::Lift;
                    shr.lifted.op = lift::Opcode::ShiftRight;
                    shr.lifted.width = 64;
                    shr.operands[0] = len;
                    shr.operands[1] = constant(6, integer(3));
                    shr.type = integer(64);
                    const auto q = emit(std::move(shr));
                    Inst add1;
                    add1.op = Op::Lift;
                    add1.lifted.op = lift::Opcode::AddWrapping;
                    add1.lifted.width = 64;
                    add1.operands[0] = q;
                    add1.operands[1] = constant(1, integer(1));
                    add1.type = integer(64);
                    const auto cost = emit(std::move(add1));
                    Inst kadd;
                    kadd.op = Op::Lift;
                    kadd.lifted.op = lift::Opcode::AddWrapping;
                    kadd.lifted.width = 64;
                    kadd.operands[0] = read(k_var(), cur_);
                    kadd.operands[1] = cost;
                    kadd.type = integer(64);
                    const auto k_next = emit(std::move(kadd));
                    const auto c = read(c_var(), cur_);
                    Inst tk_inst;
                    tk_inst.op = Op::TextKernel;
                    tk_inst.operands[0] = c;
                    tk_inst.operands[1] = entry;
                    tk_inst.operands[2] = k_next;
                    tk_inst.imm = static_cast<std::uint64_t>(*tk);
                    tk_inst.aux = 1;
                    tk_inst.flags = Checked;
                    tk_inst.state = state;
                    tk_inst.type = *tk == TextKernelKind::HashString ? integer(32) : integer(64);
                    const auto id = emit(std::move(tk_inst));
                    def_[cur_][c_var()] = counter_add(c, 1);
                    def_[cur_][k_var()] = k_next;
                    if (op.dst != none) write(op.dst, id, true);
                    terminate(Op::Jump);
                    return true;
                }
            }
            if (!call) {
                if (const auto kernel = direct_kernel(exit)) {
                    pure_kernel(op, exit, *kernel, arguments);
                    return true;
                }
            }
            if (!call && fast_path(op, exit, arguments)) return true;
            if (call && task_variant(variant_)) {
                // Kept only where the call is inlined (Op::FrameEnter).
                Inst cells;
                cells.op = Op::FrameEnter;
                cells.imm = 1 + image_.functions.at(op.a).frame_types.size();
                cells.flags = Checked | Effect;
                cells.state = entry_state(op.block);
                emit(std::move(cells));
            }
            // The block's step, the commit, and the frame the reference sees.
            // A call polls after its push; the callee's counts follow it.
            const auto charged = counter_add(read(c_var(), cur_), block_charge(call && exit.poll));
            def_[cur_][c_var()] = charged;
            const auto state = commit_state(op.block, charged);
            Inst back;
            back.op = Op::WriteBack;
            back.flags = Effect;
            back.state = state;
            emit(std::move(back));
            Inst in;
            in.op = call ? Op::Call : Op::Helper;
            in.operands[0] = charged;
            in.operands[1] = kernel_steps();
            in.aux = op.index;
            in.imm = call ? op.a : 0;
            in.flags = Effect;
            in.state = state;
            in.type = slot_type_or(exit.result_slot, integer(64));
            set_extras(in, arguments);
            if (call) {
                const auto& callee = image_.functions.at(op.a);
                f_->call_frames[op.a] = static_cast<std::uint32_t>(callee.frame_types.size());
                f_->call_results[op.a] = static_cast<std::uint32_t>(1 + callee.more_results.size());
                std::vector<std::uint8_t> widths;
                for (std::uint32_t slot = 0; slot < callee.parameter_count && slot < callee.frame_types.size(); ++slot) {
                    widths.push_back(static_cast<std::uint8_t>(std::min(nvr::lane_count(image_.types[callee.frame_types[slot]]), 64U)));
                }
                f_->call_widths[op.a] = std::move(widths);
            }
            const auto id = emit(std::move(in));
            if (op.dst != none) write(op.dst, id, true);
            if (call && op.dst != none) {
                // The words after the first, which the callee's Return left in
                // the context: read before anything else runs.
                const auto words = image_.functions.at(op.a).more_results.size();
                for (std::size_t word = 1; word <= words; ++word) {
                    Inst result;
                    result.op = Op::ResultWord;
                    result.operands[0] = id;
                    result.imm = word;
                    result.type = f_->slot_types.at(op.dst + word);
                    write(op.dst + static_cast<std::uint32_t>(word), emit(std::move(result)), true);
                }
            }
            if (call) {
                // The callee's counts continue ours: the context holds them.
                Inst reload;
                reload.op = Op::EntryCounter;
                reload.type = integer(64);
                reload.imm = 0;
                def_[cur_][c_var()] = emit(std::move(reload));
                if (f_->inline_kernels) {
                    // And K: the callee's inline kernels may have charged.
                    Inst kernel;
                    kernel.op = Op::EntryCounter;
                    kernel.type = integer(64);
                    kernel.imm = 1;
                    def_[cur_][k_var()] = emit(std::move(kernel));
                }
            }
            terminate(Op::Jump);
            return true;
        }
        case Code::Return: {
            Inst in;
            in.op = Op::Return;
            in.operands[0] = read(c_var(), cur_);
            if (op.a != none) in.operands[1] = value(op.a);
            in.operands[2] = kernel_steps();
            if (op.width > 1) {
                // The words after the first (NVR 1.7), as extras.
                std::vector<std::uint32_t> rest;
                for (unsigned i = 1; i < op.width; ++i) rest.push_back(value(region_.operands[op.other + i]));
                set_extras(in, rest);
            }
            in.flags = Checked | Effect;
            in.state = entry_state(op.block);
            emit(std::move(in));
            return true;
        }
        }
        return false;
    }

    // --- Finishing ---------------------------------------------------------------

    void finish() {
        const auto entry_count = static_cast<std::uint32_t>(region_.entries.size());
        for (std::uint32_t e = 0; e < entry_count; ++e) {
            auto& block = f_->blocks[e];
            block.insts = entry_insts_[e];
            Inst in;
            in.op = Op::Jump;
            in.origin_function = region_.function;
            in.origin_block = region_.entries[e].block;
            block.origin_block = region_.entries[e].block;
            block.origin_function = region_.function;
            const auto id = make(std::move(in));
            block.insts.push_back(id);
        }
        // Phis come first in their blocks.
        for (std::uint32_t b = entry_count; b < f_->blocks.size(); ++b) {
            auto& insts = f_->blocks[b].insts;
            insts.insert(insts.begin(), phis_[b].begin(), phis_[b].end());
        }
        remove_trivial_phis();
        normalize_states();
        remove_dead();
        compact();
        compute_budgets();
    }

    void remove_trivial_phis() {
        // Users of each phi among the phis, for the worklist.
        std::vector<std::vector<std::uint32_t>> users(f_->insts.size());
        for (const auto phi : phi_vars_) {
            const auto& in = f_->insts[phi];
            for (std::uint32_t i = 0; i < in.count; ++i) {
                const auto operand = f_->extras[in.extra + i];
                if (operand != none) users[operand].push_back(phi);
            }
        }
        std::vector<std::uint32_t> work(phi_vars_.rbegin(), phi_vars_.rend());
        while (!work.empty()) {
            const auto phi = work.back();
            work.pop_back();
            if (find(phi) != phi) continue;
            const auto& in = f_->insts[phi];
            std::uint32_t same = none;
            bool trivial = true;
            for (std::uint32_t i = 0; i < in.count && trivial; ++i) {
                const auto operand = find(f_->extras[in.extra + i]);
                if (operand == phi || operand == same) continue;
                if (same != none) trivial = false;
                else same = operand;
            }
            if (!trivial) continue;
            if (same == none) {
                // A phi of itself only: unreachable code reads it.
                error_ = "a variable has no definition";
                return;
            }
            repl_[phi] = same;
            for (const auto user : users[phi]) {
                if (find(user) == user) work.push_back(user);
            }
            if (same < users.size()) {
                for (const auto user : users[phi]) users[same].push_back(user);
            }
        }
    }

    // For each value, the slot whose entry value it is when it is one: a load
    // of the slot at some entry, or a phi of only such loads of the same slot.
    // `load` is EntryLoad (slot values) or EntryFlag (flags). A phi that joins
    // loads of two entries is the slot's entry value too (the frame holds it
    // only while nothing has written the slot: normalize_states).
    std::vector<std::uint32_t> entry_slots(Op load) {
        constexpr std::uint32_t unset = none - 1;
        std::vector<std::uint32_t> slot_of(f_->insts.size(), none);
        std::vector<std::uint32_t> phis;
        for (std::uint32_t id = 0; id < f_->insts.size(); ++id) {
            if (find(id) != id) continue;
            const auto& in = f_->insts[id];
            if (in.op == load) slot_of[id] = static_cast<std::uint32_t>(in.imm);
            else if (in.op == Op::Phi) {
                slot_of[id] = unset;
                phis.push_back(id);
            }
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (const auto phi : phis) {
                const auto& in = f_->insts[phi];
                auto meet = unset;
                for (std::uint32_t i = 0; i < in.count && meet != none; ++i) {
                    const auto operand = find(f_->extras[in.extra + i]);
                    if (operand == phi) continue;
                    const auto s = slot_of[operand];
                    if (s == unset) continue;
                    if (s == none) meet = none;
                    else if (meet == unset) meet = s;
                    else if (meet != s) meet = none;
                }
                if (meet != slot_of[phi]) {
                    slot_of[phi] = meet;
                    changed = true;
                }
            }
        }
        for (auto& s : slot_of) {
            if (s == unset) s = none;
        }
        return slot_of;
    }

    // Resolves replaced values everywhere, then turns each state entry into
    // its kind: the frame's own value (Unchanged), a constant, or a value.
    void normalize_states() {
        const auto frame_values = entry_slots(Op::EntryLoad);
        const auto frame_flags = entry_slots(Op::EntryFlag);
        for (auto& in : f_->insts) {
            for (auto& operand : in.operands) {
                if (operand != none) operand = find(operand);
            }
            if (in.guard != none) in.guard = find(in.guard);
            for (std::uint32_t i = 0; i < in.count; ++i) {
                // Gather's odd entries are bit numbers, not values.
                if (in.op == Op::Gather && (i % 2) != 0) continue;
                auto& extra = f_->extras[in.extra + i];
                if (extra != none) extra = find(extra);
            }
        }
        // Each assigned entry as a value, or Unchanged when the value is the
        // slot's value at the entry, which the frame holds only while nothing
        // wrote the slot since: a write-back or a call's result can have
        // changed it, and then the slot is assigned its entry value again.
        const auto count = static_cast<std::uint32_t>(slots_);
        std::vector<std::vector<std::uint32_t>> slot_values(f_->states.size());
        std::vector<std::vector<std::uint32_t>> flag_values(f_->states.size());
        for (std::uint32_t s = 0; s < f_->states.size(); ++s) {
            auto& state = f_->states[s];
            if (state.blocks != none) state.blocks = find(state.blocks);
            if (state.kernel_steps != none) state.kernel_steps = find(state.kernel_steps);
            if (state.tag != none) state.tag = find(state.tag);
            slot_values[s].assign(count, none);
            flag_values[s].assign(count, none);
            for (std::uint32_t r = 0; r < count; ++r) {
                if (state.slots[r].kind != StateSlot::Kind::Value) continue;
                slot_values[s][r] = find(static_cast<std::uint32_t>(state.slots[r].value));
                flag_values[s][r] = find(state.flags[r].value);
            }
        }
        const auto settle = [&](std::uint32_t s, std::uint32_t r, bool slot_unchanged, bool flag_unchanged) {
            auto& state = f_->states[s];
            const auto v = slot_values[s][r];
            const auto& in = f_->insts[v];
            const auto fv = flag_values[s][r];
            const auto& fin = f_->insts[fv];
            const bool uninitialized = fin.op == Op::Const && (fin.imm & 1) == 0;
            if (slot_unchanged) state.slots[r] = {};
            else if (uninitialized) state.slots[r] = {StateSlot::Kind::Const, 0};
            else if (in.op == Op::Const) state.slots[r] = {StateSlot::Kind::Const, in.imm};
            else state.slots[r] = {StateSlot::Kind::Value, v};
            if (flag_unchanged) state.flags[r] = {};
            else if (fin.op == Op::Const && (fin.imm & 1) != 0) state.flags[r] = {StateFlag::Kind::One, 0};
            else state.flags[r] = {StateFlag::Kind::Value, fv};
        };
        for (std::uint32_t s = 0; s < f_->states.size(); ++s) {
            for (std::uint32_t r = 0; r < count; ++r) {
                if (slot_values[s][r] == none) continue;
                const auto& fin = f_->insts[flag_values[s][r]];
                const bool flag_zero = fin.op == Op::Const && (fin.imm & 1) == 0;
                settle(s, r, frame_values[slot_values[s][r]] == r || flag_zero,
                       frame_flags[flag_values[s][r]] == r || flag_zero);
            }
        }
        // Demote the Unchanged entries of states reached after a write of the
        // slot (or its flag); a demotion is itself a write at the next
        // write-back, so go on until nothing changes.
        const auto width = 2 * static_cast<std::size_t>(count);
        for (bool changed = true; changed;) {
            changed = false;
            const auto before = may_written(width);
            std::vector<std::vector<std::uint8_t>> point(f_->states.size(), std::vector<std::uint8_t>(width, 0));
            for (std::uint32_t b = 0; b < f_->blocks.size(); ++b) {
                auto current = before[b];
                for (const auto id : f_->blocks[b].insts) {
                    const auto& in = f_->insts[id];
                    if (find(id) != id) continue;
                    if (in.state != none) {
                        for (std::size_t i = 0; i < width; ++i) point[in.state][i] |= current[i];
                    }
                    apply_writes(in, current);
                }
            }
            for (std::uint32_t s = 0; s < f_->states.size(); ++s) {
                auto& state = f_->states[s];
                for (std::uint32_t r = 0; r < count; ++r) {
                    if (slot_values[s][r] == none) continue;
                    const bool slot_unchanged = state.slots[r].kind == StateSlot::Kind::Unchanged && !point[s][r];
                    const bool flag_unchanged = state.flags[r].kind == StateFlag::Kind::Unchanged && !point[s][count + r];
                    if (slot_unchanged != (state.slots[r].kind == StateSlot::Kind::Unchanged) ||
                        flag_unchanged != (state.flags[r].kind == StateFlag::Kind::Unchanged)) {
                        settle(s, r, slot_unchanged, flag_unchanged);
                        changed = true;
                    }
                }
            }
        }
    }

    // What an op writes into the frame: the slots and flags (the second half
    // of `written`) a write-back stores, and a call's result slot.
    void apply_writes(const Inst& in, std::vector<std::uint8_t>& written) const {
        const auto count = static_cast<std::size_t>(slots_);
        if (in.op == Op::WriteBack || in.op == Op::AllocObject || in.op == Op::Append || in.op == Op::FastOp) {
            const auto& state = f_->states[in.state];
            for (std::size_t r = 0; r < count; ++r) {
                if (state.slots[r].kind != StateSlot::Kind::Unchanged) written[r] = 1;
                if (state.flags[r].kind != StateFlag::Kind::Unchanged) written[count + r] = 1;
            }
        } else if (in.op == Op::Call) {
            const auto slot = f_->exits[in.aux]->result_slot;
            if (slot != none && slot < count) written[slot] = written[count + slot] = 1;
            if (slot != none) {
                const auto words = image_.functions.at(in.imm).more_results.size();
                for (std::size_t word = 1; word <= words && slot + word < count; ++word) {
                    written[slot + word] = written[count + slot + word] = 1;
                }
            }
        }
    }

    // The slots and flags that may have been written into the frame at the
    // start of each block: a forward union over the control-flow graph, the
    // entries' blocks starting with nothing.
    std::vector<std::vector<std::uint8_t>> may_written(std::size_t width) const {
        const auto n = f_->blocks.size();
        std::vector<std::vector<std::uint8_t>> in(n, std::vector<std::uint8_t>(width, 0));
        for (bool changed = true; changed;) {
            changed = false;
            for (std::uint32_t b = 0; b < n; ++b) {
                auto current = in[b];
                for (const auto id : f_->blocks[b].insts) apply_writes(f_->insts[id], current);
                for (const auto next : f_->blocks[b].succs) {
                    for (std::size_t i = 0; i < width; ++i) {
                        if (current[i] && !in[next][i]) {
                            in[next][i] = 1;
                            changed = true;
                        }
                    }
                }
            }
        }
        return in;
    }

    // Pure values nothing uses.
    void remove_dead() {
        const auto n = f_->insts.size();
        live_.assign(n, 0);
        std::vector<std::uint32_t> work;
        const auto mark = [&](std::uint32_t v) {
            if (v != none && !live_[v]) {
                live_[v] = 1;
                work.push_back(v);
            }
        };
        const auto pure = [&](const Inst& in) {
            switch (in.op) {
            case Op::Const:
            case Op::RunConst:
            case Op::EntryLoad:
            case Op::EntryFlag:
            case Op::EntryCounter:
            case Op::Phi:
            case Op::Mask:
            case Op::Gather:
            case Op::CounterAdd:
            case Op::HostReady:
            case Op::ResultWord:
            case Op::RunCounter:
            case Op::RunByte:
            case Op::Sqrt: return true;
            case Op::Lift: return (in.flags & Checked) == 0;
            default: return false;
            }
        };
        std::vector<std::uint8_t> state_used(f_->states.size(), 0);
        for (std::uint32_t b = 0; b < f_->blocks.size(); ++b) {
            for (const auto id : f_->blocks[b].insts) {
                if (!pure(f_->insts[id])) mark(id);
            }
        }
        const auto mark_state = [&](std::uint32_t s) {
            while (s != none && !state_used[s]) {
                state_used[s] = 1;
                const auto& state = f_->states[s];
                mark(state.blocks);
                mark(state.kernel_steps);
                mark(state.tag);
                for (const auto& slot : state.slots) {
                    if (slot.kind == StateSlot::Kind::Value) mark(static_cast<std::uint32_t>(slot.value));
                }
                for (const auto& flag : state.flags) {
                    if (flag.kind == StateFlag::Kind::Value) mark(flag.value);
                }
                s = state.caller;
            }
        };
        for (std::uint32_t id = 0; id < n; ++id) {
            if (live_[id] && f_->insts[id].state != none) mark_state(f_->insts[id].state);
        }
        while (!work.empty()) {
            const auto v = work.back();
            work.pop_back();
            const auto& in = f_->insts[v];
            for (const auto operand : in.operands) mark(operand);
            mark(in.guard);
            if (in.op == Op::Phi || in.op == Op::StateCall || in.op == Op::Helper || in.op == Op::Call ||
                in.op == Op::Select || in.op == Op::AllocObject || in.op == Op::Append || in.op == Op::FastOp ||
                in.op == Op::TextRun || in.op == Op::PureKernel || in.op == Op::Return) {
                for (std::uint32_t i = 0; i < in.count; ++i) mark(f_->extras[in.extra + i]);
            } else if (in.op == Op::Gather) {
                for (std::uint32_t i = 0; i < in.count; i += 2) mark(f_->extras[in.extra + i]);
            }
            if (in.state != none) mark_state(in.state);
        }
        used_states_ = std::move(state_used);
    }

    // Renumbers the surviving instructions and states densely.
    void compact() {
        const auto n = f_->insts.size();
        std::vector<std::uint32_t> renumber(n, none);
        std::vector<Inst> insts;
        for (std::uint32_t id = 0; id < n; ++id) {
            if (!live_[id] || find(id) != id) continue;
            renumber[id] = static_cast<std::uint32_t>(insts.size());
            insts.push_back(std::move(f_->insts[id]));
        }
        std::vector<std::uint32_t> state_number(f_->states.size(), none);
        std::vector<FrameState> states;
        for (std::uint32_t s = 0; s < f_->states.size(); ++s) {
            if (!used_states_[s]) continue;
            state_number[s] = static_cast<std::uint32_t>(states.size());
            states.push_back(std::move(f_->states[s]));
        }
        const auto map = [&](std::uint32_t v) { return v == none ? none : renumber[v]; };
        std::vector<std::uint32_t> extras;
        for (auto& in : insts) {
            for (auto& operand : in.operands) operand = map(operand);
            if (in.state != none) in.state = state_number[in.state];
            in.guard = map(in.guard);
            if (in.count != 0) {
                const auto old = in.extra;
                in.extra = static_cast<std::uint32_t>(extras.size());
                for (std::uint32_t i = 0; i < in.count; ++i) {
                    auto v = f_->extras[old + i];
                    // Gather's odd entries are bit numbers.
                    if (in.op != Op::Gather || (i % 2) == 0) v = map(v);
                    extras.push_back(v);
                }
            }
        }
        for (auto& state : states) {
            state.blocks = map(state.blocks);
            state.kernel_steps = map(state.kernel_steps);
            state.tag = map(state.tag);
            for (auto& slot : state.slots) {
                if (slot.kind == StateSlot::Kind::Value) slot.value = map(static_cast<std::uint32_t>(slot.value));
            }
            for (auto& flag : state.flags) {
                if (flag.kind == StateFlag::Kind::Value) flag.value = map(flag.value);
            }
            if (state.caller != none) state.caller = state_number[state.caller];
        }
        for (auto& block : f_->blocks) {
            std::vector<std::uint32_t> kept;
            for (const auto id : block.insts) {
                if (renumber[id] != none) kept.push_back(renumber[id]);
            }
            block.insts = std::move(kept);
        }
        f_->insts = std::move(insts);
        f_->states = std::move(states);
        f_->extras = std::move(extras);
        if (f_->insts.size() > max_instructions) error_ = "the function is too large";
    }

    // P of each Budget: the longest run of completed blocks from it to the
    // next Budget, or to the end of the activation. Back edges end at a
    // Budget, so every cycle without one is an error.
    void compute_budgets() {
        const bool tasks = task_variant(variant_);
        const auto n = f_->blocks.size();
        std::vector<std::uint64_t> weight(n, 0);
        std::vector<std::uint8_t> starts(n, 0);
        for (std::uint32_t b = 0; b < n; ++b) {
            for (const auto id : f_->blocks[b].insts) {
                const auto& in = f_->insts[id];
                if (in.op == Op::CounterAdd) weight[b] += in.imm;
                if (in.op == Op::Return) weight[b] += 1;
            }
            for (const auto id : f_->blocks[b].insts) {
                if (f_->insts[id].op == Op::Phi) continue;
                starts[b] = f_->insts[id].op == Op::Budget;
                break;
            }
        }
        std::vector<std::uint64_t> longest(n, 0);
        std::vector<std::uint8_t> state(n, 0);
        // Iterative depth-first search.
        for (std::uint32_t root = 0; root < n && error_.empty(); ++root) {
            if (state[root] != 0) continue;
            std::vector<std::pair<std::uint32_t, std::size_t>> stack{{root, 0}};
            state[root] = 1;
            while (!stack.empty() && error_.empty()) {
                auto& [b, next] = stack.back();
                const auto& succs = f_->blocks[b].succs;
                if (next == succs.size()) {
                    std::uint64_t best = 0;
                    for (const auto s : succs) {
                        if (!starts[s]) best = tasks ? packed::larger(best, longest[s]) : std::max(best, longest[s]);
                    }
                    longest[b] = tasks ? packed::run(weight[b], best) : weight[b] + best;
                    state[b] = 2;
                    stack.pop_back();
                    continue;
                }
                const auto s = succs[next++];
                if (starts[s]) continue;
                if (state[s] == 1) {
                    error_ = "a loop without a checkpoint";
                } else if (state[s] == 0) {
                    state[s] = 1;
                    stack.emplace_back(s, 0);
                }
            }
        }
        if (!error_.empty()) return;
        for (std::uint32_t b = 0; b < n; ++b) {
            for (const auto id : f_->blocks[b].insts) {
                if (f_->insts[id].op == Op::Budget) f_->insts[id].imm = longest[b];
                else if (f_->insts[id].op == Op::TextKernel || f_->insts[id].op == Op::PureKernel ||
                         f_->insts[id].op == Op::TextRun) {
                    f_->insts[id].aux = static_cast<std::uint32_t>(longest[b]);
                }
            }
        }
    }

    // The value of global `index` if it is a scalar that every run
    // initializes from a constant and no exit in the image writes: a
    // module `const`. Its load then always yields the initializer's bits,
    // the word initialize_globals() stores. References are left alone:
    // their handles differ between runs that share a TierCache.
    std::optional<std::uint64_t> constant_global(std::uint32_t index) {
        if (index >= image_.globals.size()) return {};
        const auto& global = image_.globals[index];
        if (global.initializer == nvr::absent || global.initializer >= image_.constants.size() ||
            global.type >= image_.types.size()) return {};
        const auto& value = image_.constants[global.initializer];
        const auto& type = image_.types[global.type];
        if (nvr::is_reference(type.kind) || value.type >= image_.types.size()) return {};
        const auto& stored = image_.types[value.type];
        if (nvr::is_reference(stored.kind) || stored.kind == nvr::TypeKind::Text ||
            stored.kind == nvr::TypeKind::Bytes || nvr::is_static_object_constant(stored, value) ||
            value.payload.size() > 8) return {};
        if (written_globals_.empty()) {
            written_globals_.assign(image_.globals.size() + 1, 0);
            written_globals_.back() = 1;
            for (const auto& function : image_.functions)
                for (const auto& block : function.blocks)
                    for (const auto& exit : block.exits) {
                        if (exit.kind != nvr::ExitKind::State || exit.operation != nvr::StateOp::WriteGlobal) continue;
                        const auto count = std::max<std::size_t>(exit.arguments.size(), 1);
                        for (std::size_t i = 0; i < count; ++i) {
                            const auto at = std::size_t{exit.immediate} + i;
                            if (at < image_.globals.size()) written_globals_[at] = 1;
                        }
                    }
        }
        if (written_globals_[index]) return {};
        std::uint64_t bits = 0;
        for (std::size_t b = 0; b < value.payload.size(); ++b) bits |= std::uint64_t{value.payload[b]} << (8 * b);
        return bits;
    }

    const nvr::Image& image_;
    const tier2::Region& region_;
    const Variant variant_;
    std::vector<std::uint8_t> written_globals_;
    const bool inline_callee_;
    const std::span<const std::uint32_t> cold_blocks_;
    const KeptTags* const kept_;
    // Per dispatch table the exits it keeps, its default last, and the
    // default arms that stand for a target left out, with their dispatch.
    std::vector<std::vector<std::uint32_t>> arms_;
    std::map<const tier2::Op*, const tier2::Op*> left_out_;
    nvr::TypeSystem types_{image_};
    Function* f_ = nullptr;
    std::string error_;
    std::uint32_t slots_ = 0;
    std::uint32_t cur_ = 0;
    std::uint32_t image_block_ = 0;
    std::uint32_t seq_ = 0;
    bool polled_ = false;
    std::map<std::uint32_t, std::uint64_t> immediates_;
    std::map<std::uint32_t, tier2::Region::Constant> constants_;
    std::vector<std::uint8_t> assigned_;
    std::vector<std::uint32_t> pc_block_;
    std::vector<std::uint32_t> first_pc_;
    std::vector<bool> loop_headers_;
    std::vector<std::uint32_t> block_end_;
    std::map<std::uint32_t, std::uint32_t> label_of_;
    std::map<std::uint32_t, std::uint32_t> entry_states_;
    std::map<std::uint32_t, std::uint32_t> ones_;
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> tests_;
    std::vector<std::map<std::uint32_t, std::uint32_t>> def_;
    std::vector<std::map<std::uint32_t, std::uint32_t>> start_;
    std::uint32_t start_stride_ = 0;
    std::vector<std::uint32_t> dense_start_;
    std::vector<std::vector<std::pair<std::uint32_t, std::uint32_t>>> incomplete_;
    std::vector<std::vector<std::uint32_t>> phis_;
    std::vector<std::vector<std::uint32_t>> entry_insts_;
    std::vector<std::uint8_t> sealed_;
    std::vector<std::uint32_t> filled_edges_;
    std::vector<std::uint32_t> phi_vars_;
    std::vector<std::uint32_t> repl_;
    std::vector<std::uint8_t> live_;
    std::vector<std::uint8_t> used_states_;
};

} // namespace

BuildResult build(const nvr::Image& image, const tier2::Region& program, bool check, Variant variant, bool carry_kernel_steps,
                  const KeptTags* kept) {
    return Builder(image, program, variant, false, {}, kept).run(check, carry_kernel_steps);
}

bool has_inline_kernel(const nvr::Image& image, const tier2::Region& program) {
    return std::ranges::any_of(program.code, [&](const auto& op) {
        return op.code == tier2::Code::Helper && op.index < program.exits.size() &&
               (inline_sqrt(image, *program.exits[op.index]) || inline_text_kernel(image, *program.exits[op.index]));
    });
}

BuildResult build_inline_callee(const nvr::Image& image, const tier2::Region& program, Variant variant,
                                bool carry_kernel_steps, std::span<const std::uint32_t> cold_blocks, const KeptTags* kept) {
    return Builder(image, program, variant, true, cold_blocks, kept).run(false, carry_kernel_steps);
}

namespace {

// The address of a lazy entry whose code could not be made.
const std::uint8_t* const lazy_failed = reinterpret_cast<const std::uint8_t*>(std::uintptr_t{1});

} // namespace

// The loops of the function as a call runs it, without the entries at loop
// heads, which would make every loop round such a head one with two ways in.
static std::vector<detail::Loop> function_loops(const Function& f) {
    Function whole;
    whole.entries.assign(f.entries.begin(), f.entries.begin() + 1);
    whole.blocks.resize(f.blocks.size());
    for (std::uint32_t b = 0; b < f.blocks.size(); ++b) {
        whole.blocks[b].preds = f.blocks[b].preds;
        whole.blocks[b].succs = f.blocks[b].succs;
    }
    whole.blocks[f.entries.front().ir_block].entry = 0;
    for (std::uint32_t i = 1; i < f.entries.size(); ++i) {
        const auto e = f.entries[i].ir_block;
        for (const auto s : whole.blocks[e].succs) std::erase(whole.blocks[s].preds, e);
        whole.blocks[e].succs.clear();
    }
    return detail::find_loops(whole, detail::Cfg(whole));
}

// The entry whose loader leads to block `head`, or none.
static std::uint32_t entry_of_head(const Function& f, std::uint32_t head) {
    for (std::uint32_t i = 1; i < f.entries.size(); ++i) {
        const auto& succs = f.blocks[f.entries[i].ir_block].succs;
        if (f.region->entries[i].loop_header && succs.size() == 1 && succs.front() == head) return i;
    }
    return none;
}

// Whether the graph of an inner loop's entry can end at the head of `loop`,
// so that the run goes on in the code of the entry there.
static bool can_end_at(const Function& f, const detail::Loop& loop) {
    if (entry_of_head(f, loop.header) == none) return false;
    const auto& block = f.blocks[loop.header];
    if (!block.image_start) return false;
    for (const auto id : block.insts) {
        const auto& in = f.insts[id];
        if (in.op == Op::Phi) continue;
        return in.op == Op::Budget && in.state != none && f.states[in.state].caller == none;
    }
    return false;
}

// The entry of the outermost loop round each entry's loop, for the nests
// whose outermost loop an inner graph can end at (Program::nest_of).
static std::vector<std::uint32_t> loop_nests(const Function& f) {
    std::vector<std::uint32_t> nest(f.entries.size(), none);
    bool any = false;
    // Outermost first.
    const auto loops = function_loops(f);
    for (auto outer = loops.rbegin(); outer != loops.rend(); ++outer) {
        if (!can_end_at(f, *outer)) continue;
        const auto entry = entry_of_head(f, outer->header);
        for (auto inner = loops.begin(); inner != loops.end(); ++inner) {
            if (inner->header == outer->header || !outer->in_body[inner->header]) continue;
            const auto i = entry_of_head(f, inner->header);
            if (i == none || nest[i] != none) continue;
            nest[i] = nest[entry] = entry;
            any = true;
        }
    }
    if (!any) nest.clear();
    return nest;
}

// Ends the graph at the head of the loop entry `outer`. In a graph entered
// at an inner loop the outer loop has its turn begin behind the inner one:
// no place in front of the inner loop is passed on every turn, and nothing
// can be moved there. Ended here, the run enters the outer loop's own graph
// at its head from the next turn on.
static void end_at_entry(Function& f, std::uint32_t outer) {
    const auto head = f.blocks[f.entries[outer].ir_block].succs.front();
    auto& block = f.blocks[head];
    const auto at = std::ranges::find_if(block.insts, [&](auto id) { return f.insts[id].op != Op::Phi; });
    const auto poll = f.insts[*at];
    block.insts.erase(at, block.insts.end());
    // The frame as the interpreter has it there, before the head's step.
    Inst back;
    back.op = Op::WriteBack;
    back.flags = Effect;
    back.state = poll.state;
    back.origin_block = poll.origin_block;
    back.origin_function = poll.origin_function;
    back.origin_seq = poll.origin_seq;
    Inst leave = back;
    leave.op = Op::Leave;
    leave.flags = 0;
    leave.state = none;
    leave.operands[0] = poll.operands[0];
    leave.operands[1] = poll.operands[1];
    leave.imm = f.states[poll.state].block;
    ++leave.origin_seq;
    for (const auto& in : {back, leave}) {
        block.insts.push_back(static_cast<std::uint32_t>(f.insts.size()));
        f.insts.push_back(in);
    }
    const auto succs = std::exchange(block.succs, {});
    for (const auto s : succs) detail::remove_edge_target(f, head, s);
}

// Both passes that tag a heap preflight need a CheckIndex in the reachable
// graph. A length operand can become a LoadLength after a phi simplifies,
// so leave that test and loop membership to the specialized graph.
static std::vector<std::uint32_t> osr_candidate_entries(const Function& f) {
    std::vector<std::uint32_t> entries;
    // A run that goes on outside all loops, as after a call that the entry
    // function makes once, has every later loop ahead and stays in the code
    // it enters there. In a large function that is too much for a graph that
    // is entered once a run.
    constexpr std::size_t max_operations_ahead = 4096;
    std::vector<std::uint8_t> in_a_loop(f.blocks.size(), f.insts.size() > max_operations_ahead ? 1 : 0);
    if (f.insts.size() <= max_operations_ahead) {
        for (const auto& loop : detail::find_loops(f, detail::Cfg(f))) {
            for (const auto block : loop.body) in_a_loop[block] = 1;
        }
    }
    for (std::uint32_t i = 1; i < f.entries.size(); ++i) {
        if (f.region->entries[i].loop_header || f.max_inline_depth > 0 || !in_a_loop[f.entries[i].ir_block]) {
            entries.push_back(i);
        }
    }
    if (entries.empty()) return entries;

    std::vector<std::uint32_t> work;
    for (std::uint32_t b = 0; b < f.blocks.size(); ++b) {
        if (std::ranges::any_of(f.blocks[b].insts, [&](auto id) { return f.insts[id].op == Op::CheckIndex; })) {
            work.push_back(b);
        }
    }
    if (work.empty()) return {};
    std::vector<std::uint8_t> reaches_check(f.blocks.size(), 0);
    for (const auto b : work) reaches_check[b] = 1;
    while (!work.empty()) {
        const auto block = work.back();
        work.pop_back();
        for (const auto p : f.blocks[block].preds) {
            if (!reaches_check[p]) {
                reaches_check[p] = 1;
                work.push_back(p);
            }
        }
    }
    std::erase_if(entries, [&](auto i) { return !reaches_check[f.entries[i].ir_block]; });
    return entries;
}

static std::string no_memory(const std::string& failure) {
    return failure == jit::no_code_room ? failure : "no executable memory: " + failure;
}

constexpr const char* budgets_do_not_fit = "a run of blocks between checkpoints is too long to count its polls";

// Leaves the dead slots out of the frame states before the passes run, so that
// no loop carries a value for them. Gives whether the passes are to be verified.
static bool prune_frames(const nvr::Image& image, Function& ir, bool verify) {
    [[maybe_unused]] const auto omitted = detail::prune_dead_frame_slots(image, ir);
#ifdef NEURA_TEST_FRAME_HOOKS
    if (sparse_frames(ir.variant)) {
        static const bool audit_liveness = [] {
            const auto* test = std::getenv("NEURA_TIER3_TEST_FRAME_AUDIT");
            return test != nullptr && std::strcmp(test, "1") == 0;
        }();
        if (audit_liveness) testing::audit_frame_liveness(image, ir, omitted);
    }
    verify = verify || (omitted != 0 && frame_replay_seed());
#endif
    return verify;
}

static std::unique_ptr<Program> specialize_entry(const nvr::Image& image, Function original,
                                                 std::uint32_t index, bool verify,
                                                 std::span<const LoopSite> checked_loops, std::uint32_t end = none) {
    auto entry = std::make_unique<Program>();
    auto& ir = entry->ir;
    if (end != none) end_at_entry(original, end);
    const auto selected = original.entries[index];
    ir = std::move(original);
    ir.entries.assign(1, selected);
    ir.blocks[ir.entries.front().ir_block].entry = 0;
    detail::remove_unreachable(ir);
    detail::compact(ir);
    if (detail::find_loops(ir, detail::Cfg(ir)).empty()) return nullptr;

    verify = prune_frames(image, ir, verify);
    optimize(image, ir, verify, checked_loops);
    place_canons(image, ir, verify);
    return entry;
}

const Program& Program::make_generic(const nvr::Image& image) const {
    if (!starts_apart()) return *this;
    if (generic_program) return *generic_program;
    auto generic = std::make_unique<Program>();
    generic->ir = ir;
    const bool check = prune_frames(image, generic->ir, verify);
    optimize(image, generic->ir, check, checked_loops);
    place_canons(image, generic->ir, check);
    generic->machine = machine;
    generic->trampoline = trampoline;
    generic->verify = verify;
    generic->generic_of = this;
    generic_program = std::move(generic);
    return *generic_program;
}

const Program& Program::generic(const nvr::Image& image) const {
    if (!starts_apart()) return *this;
    const std::lock_guard lock(lazy_mutex);
    return make_generic(image);
}

static std::atomic<EntryFailure> function_entry_failure{EntryFailure::None};
void set_function_entry_failure_for_testing(EntryFailure failure) { function_entry_failure.store(failure); }

static std::atomic<EntryBuild> throwing_build{EntryBuild::None};
static std::atomic<std::uint64_t> builds_thrown{0};
std::uint64_t throw_in_entry_builds_for_testing(EntryBuild kind) {
    throwing_build.store(kind);
    return builds_thrown.exchange(0);
}
static void entry_build_ends(EntryBuild kind) {
    if (throwing_build.load(std::memory_order_relaxed) != kind) return;
    builds_thrown.fetch_add(1);
    throw std::runtime_error("thrown for a test");
}

const Program* Program::make_start(const nvr::Image& image, EntryWork& work) const {
    const auto no_room = [&] {
        if (!code_room || !code_room->closed()) return false;
        work.failure = jit::no_code_room;
        return true;
    };
    if (no_room()) {
        work.refused = true;
        start.store(Start::Failed, std::memory_order_release);
        return nullptr;
    }
    CompileScope attempt(compile_observer, *ir.region, ir.variant, "function_entry", 0);
    const auto refusal = function_entry_failure.load(std::memory_order_relaxed);
    bool mapped = true; // Else the system refused the memory, as it would for the other graph.
    const auto make = [&](std::unique_ptr<Program> own, bool refused) {
        if (!own) return false;
        if (refused || !detail::budgets_fit(own->ir)) {
            work.failure = budgets_do_not_fit;
            return false;
        }
        auto generated = jit::native::generate(own->ir, verify);
        if (generated.failure.empty()) {
            own->machine = jit::Program::load(generated.code.bytes, generated.failure, code_room);
            mapped = own->machine != nullptr;
            if (!mapped) generated.failure = no_memory(generated.failure);
        }
        if (!own->machine) {
            work.failure = std::move(generated.failure);
            return false;
        }
        jit::native::profile(own->ir, 0, "entry", own->machine->address(), generated.code);
        own->trampoline = generated.code.trampoline;
        own->verify = verify;
        own->entry_code = std::move(generated.code.entries);
        work.failure.clear();
        work.bytes = generated.code.bytes.size();
        if (std::getenv("NEURA_TIER_DUMP")) {
            std::string text = "entry 0 of " + describe(own->ir);
            for (const auto& [name, count] : own->ir.pass_counts) {
                text += "entry 0 pass " + name + " " + std::to_string(count) + "\n";
            }
            std::fprintf(stderr, "tier 3 program %u of function %u, first entered at its start:\n%s", ir.region->program_id,
                         ir.function, text.c_str());
        }
        function_entry = std::move(own);
        return true;
    };
    bool made = false;
    try {
        if (refusal == EntryFailure::Throws) throw std::runtime_error("thrown for a test");
        made = make(specialize_entry(image, ir, 0, verify, checked_loops),
                    refusal == EntryFailure::Code || refusal == EntryFailure::Every || refusal == EntryFailure::EveryThrows);
        if (made) {
            work.pass_counts = &function_entry->ir.pass_counts;
        } else if (mapped) {
            // No loop is reached from the start, or its code was refused: the
            // graph with every entry serves it. Its passes count once, with
            // the first entry that needs it.
            if (refusal == EntryFailure::EveryThrows) throw std::runtime_error("thrown for a test");
            const bool first = !generic_program;
            auto whole = std::make_unique<Program>();
            whole->ir = make_generic(image).ir;
            if (first) work.pass_counts = &generic_program->ir.pass_counts;
            made = make(std::move(whole), refusal == EntryFailure::Every);
        }
    } catch (const std::exception& error) {
        // The run goes on without this code, as when the program's fails.
        work.failure = std::string("internal error: ") + error.what();
    }
    work.refused = !made;
    start.store(made ? Start::Made : Start::Failed, std::memory_order_release);
    if (!made) return nullptr;
    attempt.finish("published");
    return function_entry.get();
}

Program::EntryCode Program::entry(const nvr::Image& image, std::uint32_t index, EntryWork& work) const {
    if (index >= entry_code.size() || !machine) return {this, nullptr, index};
    if (entry_code[index] != jit::native::lazy) return {this, machine->address() + entry_code[index], index};
    if (index == 0 && starts_apart()) {
        const auto lock = compile_lock(lazy_mutex, compile_observer, *ir.region, ir.variant, index);
        const auto state = start.load(std::memory_order_relaxed);
        const auto* made = state == Start::Waits  ? make_start(image, work)
                           : state == Start::Made ? function_entry.get()
                                                  : nullptr;
        if (!made) return {this, nullptr, 0};
        return {made, made->machine->address() + made->entry_code.front(), 0};
    }
    auto& slot = lazy_entries[index];
    const auto cached = [&](const std::uint8_t* address) -> EntryCode {
        if (address == lazy_failed) return {this, nullptr, index};
        const bool osr = slot.program != this && slot.program->generic_of != this;
        return {slot.program, address, osr ? 0 : index, osr};
    };
    if (const auto* outward = slot.outward.load(std::memory_order_acquire)) {
        return {outward, outward->machine->address() + outward->entry_code.front(), 0, true};
    }
    if (nest_due(index) && !slot.outward_tried.exchange(true, std::memory_order_relaxed)) {
        if (const auto* outward = leave_nest(image, index, work.bytes)) {
            return {outward, outward->machine->address() + outward->entry_code.front(), 0, true};
        }
    }
    if (const auto* better = slot.replacement.load(std::memory_order_acquire)) {
        return {better, better->machine->address() + better->entry_code.front(), 0, true};
    }
    if (const auto* found = slot.address.load(std::memory_order_acquire)) {
        // One run makes the other code; the rest go on in this one.
        if (slot.waiting.load(std::memory_order_relaxed) &&
            slot.ran.load(std::memory_order_relaxed) >= osr_blocks * slot.program->ir.insts.size() &&
            slot.waiting.exchange(false, std::memory_order_relaxed)) {
            if (const auto* better = replace_entry(index, work.bytes)) {
                return {better, better->machine->address() + better->entry_code.front(), 0, true};
            }
        }
        return cached(found);
    }
    const auto lock = compile_lock(lazy_mutex, compile_observer, *ir.region, ir.variant, index);
    if (const auto* found = slot.address.load(std::memory_order_acquire)) return cached(found);

    // `ask`: whether the reason can hold for the whole program. Its start says
    // so then. A want of memory is no such reason, and would be the start's too.
    const auto refuse = [&](std::string reason, bool ask) -> EntryCode {
        work.failure = std::move(reason);
        slot.candidate.reset();
        slot.share.release();
        slot.address.store(lazy_failed, std::memory_order_release);
        if (ask && start.load(std::memory_order_relaxed) == Start::Waits) {
            work.start = std::make_unique<EntryWork>();
            make_start(image, *work.start);
        }
        return {this, nullptr, index};
    };
    // Said each time: this program may have been published again since, as
    // what a later one replaced.
    if (start.load(std::memory_order_relaxed) == Start::Failed) {
        work.refused = true;
        return refuse({}, false);
    }
    const auto no_room = [&] { return code_room && code_room->closed(); };
    if (no_room()) return refuse(std::string(jit::no_code_room), false);

    bool tried_osr = false;
    if (osr_attempts < max_osr_attempts && std::ranges::binary_search(osr_entries, index)) {
        CompileScope attempt(compile_observer, *ir.region, ir.variant, "osr", index);
        tried_osr = true;
        ++osr_attempts;
        std::unique_ptr<Program> osr;
        try {
            osr = specialize_entry(image, osr_template ? *osr_template : ir, index, verify, checked_loops);
            // A rebuilt loop can cost more to run even when its graph is
            // smaller: a value moved out of a loop holds a register in it. Only
            // a specialized loop that hoists a heap preflight is published at
            // once. Another one waits until the generic code has run for long.
            if (osr && !detail::budgets_fit(osr->ir)) osr.reset();
            if (osr && std::ranges::any_of(osr->ir.states, &FrameState::loop_preflight)) {
                auto generated = jit::native::generate(osr->ir, verify);
                if (generated.failure.empty()) osr->machine = jit::Program::load(generated.code.bytes, generated.failure, code_room);
                entry_build_ends(EntryBuild::Own);
                if (osr->machine) {
                    const auto* program = keep_osr(std::move(osr), index, generated.code);
                    const auto* address = program->machine->address() + program->entry_code.front();
                    work.bytes = generated.code.bytes.size();
                    slot.program = program;
                    slot.address.store(address, std::memory_order_release);
                    attempt.finish("published");
                    return {program, address, 0, true};
                }
                osr.reset();
            }
            if (osr) entry_build_ends(EntryBuild::Own);
            if (osr && !slot.share.take(waiting_graphs, osr->ir.insts.size())) osr.reset();
        } catch (const std::exception& error) {
            osr.reset();
            if (std::getenv("NEURA_TIER_DUMP")) {
                std::fprintf(stderr, "tier 3 OSR program %u entry %u: %s\n", ir.region->program_id, index, error.what());
            }
        }
        slot.candidate = std::move(osr);
        attempt.finish(slot.candidate ? "deferred" : "rejected");
    }

    if (no_room()) return refuse(std::string(jit::no_code_room), false);
    CompileScope lazy(compile_observer, *ir.region, ir.variant, tried_osr ? "osr_fallback" : "lazy_entry", index);
    try {
        const bool made = starts_apart() && !generic_program;
        const auto* generic = &make_generic(image);
        if (made) work.pass_counts = &generic->ir.pass_counts;
        if (!detail::budgets_fit(generic->ir)) return refuse(std::string(budgets_do_not_fit), true);
        auto generated = jit::native::generate_entry(generic->ir, index, verify);
        if (throwing_build.load(std::memory_order_relaxed) == EntryBuild::Refused) {
            generated.failure = "refused for a test";
            builds_thrown.fetch_add(1);
        }
        const bool generates = generated.failure.empty();
        std::unique_ptr<jit::Program> code;
        if (generates) {
            code = jit::Program::load(generated.code.bytes, generated.failure, code_room);
            if (!code) generated.failure = no_memory(generated.failure);
        }
        entry_build_ends(EntryBuild::Generic);
        if (!code) return refuse(std::move(generated.failure), !generates);
        const auto* address = code->address() + generated.code.entries.at(index);
        jit::native::profile(generic->ir, index, "lazy", code->address(), generated.code);
        lazy_code.push_back(std::move(code));
        work.bytes = generated.code.bytes.size();
        slot.program = generic;
        slot.generic_cost = generated.code.cost;
        if (slot.candidate) slot.waiting.store(true, std::memory_order_relaxed);
        slot.address.store(address, std::memory_order_release);
        lazy.finish("published");
        return {generic, address, index};
    } catch (const std::exception& error) {
        return refuse(std::string("internal error: ") + error.what(), true);
    }
}

bool Program::count_arrival(std::uint32_t index, std::uint64_t run) const {
    auto& slot = lazy_entries[index];
    std::uint64_t paid = 1;
    if (slot.last_run.load(std::memory_order_relaxed) != run && slot.last_run.exchange(run, std::memory_order_relaxed) != 0) {
        paid = std::max<std::uint64_t>(entry_arrivals / 4, 1);
    }
    return slot.arrivals.fetch_add(paid, std::memory_order_relaxed) >= entry_arrivals;
}

const Program* Program::leave_nest(const nvr::Image& image, std::uint32_t index, std::uint64_t& bytes) const {
    const auto lock = compile_lock(lazy_mutex, compile_observer, *ir.region, ir.variant, index);
    const auto make = [&](std::uint32_t entry, std::uint32_t end) -> const Program* {
        if (nest_attempts == max_nest_attempts || (code_room && code_room->closed())) return nullptr;
        ++nest_attempts;
        CompileScope attempt(compile_observer, *ir.region, ir.variant, end == none ? "nest" : "nest_end", entry);
        try {
            auto own = specialize_entry(image, osr_template ? *osr_template : ir, entry, verify, checked_loops, end);
            if (!own || !detail::budgets_fit(own->ir)) return nullptr;
            auto generated = jit::native::generate(own->ir, verify);
            if (generated.failure.empty()) own->machine = jit::Program::load(generated.code.bytes, generated.failure, code_room);
            entry_build_ends(EntryBuild::Nest);
            if (!own->machine) {
                if (std::getenv("NEURA_TIER_DUMP")) {
                    std::fprintf(stderr, "tier 3 nest %u entry %u: %s\n", ir.region->program_id, entry, generated.failure.c_str());
                }
                return nullptr;
            }
            const auto* program = keep_osr(std::move(own), entry, generated.code);
            // The entry's other code is not entered any more, and needs no better.
            auto& slot = lazy_entries[entry];
            slot.waiting.store(false, std::memory_order_relaxed);
            slot.candidate.reset();
            slot.share.release();
            bytes += generated.code.bytes.size();
            attempt.finish("published");
            return program;
        } catch (const std::exception& error) {
            if (std::getenv("NEURA_TIER_DUMP")) {
                std::fprintf(stderr, "tier 3 nest %u entry %u: %s\n", ir.region->program_id, entry, error.what());
            }
            return nullptr;
        }
    };
    // The outermost loop first: without code of its own a graph that ends
    // there would go back to the interpreter every turn.
    const auto outermost = nest_of[index];
    auto& outer = lazy_entries[outermost];
    if (!outer.outward_made) {
        // Another run may ask for the outermost loop at the same time. The
        // first of them to hold the lock makes the code for both.
        outer.outward_made = true;
        outer.outward_tried.store(true, std::memory_order_relaxed);
        if (const auto* program = make(outermost, none)) outer.outward.store(program, std::memory_order_release);
    }
    if (outer.outward.load(std::memory_order_relaxed) == nullptr) return nullptr;
    if (index == outermost) return outer.outward.load(std::memory_order_relaxed);
    const auto* program = make(index, outermost);
    if (program) lazy_entries[index].outward.store(program, std::memory_order_release);
    return program;
}

const Program* Program::keep_osr(std::unique_ptr<Program> osr, std::uint32_t index, jit::native::Code& code) const {
    jit::native::profile(osr->ir, index, "osr", osr->machine->address(), code);
    osr->verify = verify;
    osr->entry_code = std::move(code.entries);
    osr->trampoline = code.trampoline;
    if (std::getenv("NEURA_TIER_DUMP")) {
        std::fprintf(stderr, "tier 3 OSR program %u of function %u at block %u:\n",
                     ir.region->program_id, ir.function, osr->ir.entries.front().block);
        std::fputs(describe(osr->ir).c_str(), stderr);
        for (const auto& [name, count] : osr->ir.pass_counts)
            std::fprintf(stderr, "pass %s %llu\n", name.c_str(), static_cast<unsigned long long>(count));
    }
    return osr_programs.emplace_back(std::move(osr)).get();
}

const Program* Program::replace_entry(std::uint32_t index, std::uint64_t& bytes) const {
    const auto lock = compile_lock(lazy_mutex, compile_observer, *ir.region, ir.variant, index);
    auto& slot = lazy_entries[index];
    auto osr = std::move(slot.candidate);
    slot.share.release();
    if (!osr || (code_room && code_room->closed())) return nullptr;
    CompileScope attempt(compile_observer, *ir.region, ir.variant, "osr", index);
    try {
        auto generated = jit::native::generate(osr->ir, verify);
        if (!generated.failure.empty() || generated.code.cost >= slot.generic_cost) return nullptr;
        osr->machine = jit::Program::load(generated.code.bytes, generated.failure, code_room);
        if (!osr->machine) return nullptr;
        entry_build_ends(EntryBuild::Later);
        const auto* program = keep_osr(std::move(osr), index, generated.code);
        bytes = generated.code.bytes.size();
        slot.replacement.store(program, std::memory_order_release);
        attempt.finish("published");
        return program;
    } catch (const std::exception&) {
        return nullptr; // The generic code goes on serving the entry.
    }
}

// As in jit::Program::run, the generated trampoline has no Clang
// function-type prefix and may start at the mapping's first byte.
#if defined(__clang__)
[[clang::no_sanitize("function")]]
#endif
void Program::enter(Context& context, const std::uint8_t* address, std::uint64_t stack_floor) const {
    using Trampoline = void (*)(Context*, const void*);
    const auto* base = machine->address();
    const auto trampoline_code = reinterpret_cast<Trampoline>(const_cast<std::uint8_t*>(base + trampoline));
#if defined(__linux__) && defined(__x86_64__)
    // Reserve address space only if an eligible activation asks for it.
    // Anonymous pages are zero on first touch. A narrow working set need
    // touch only its own pages. A failed reservation disables this fast path.
    constexpr auto bytes = Context::trip_capacity * sizeof(std::uint16_t);
    context.reserve_trips = [](Context* c, std::uint64_t outer) -> std::uint16_t* {
        if (c->trips || outer < c->native_base) return nullptr;
        void* data = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
        if (data == MAP_FAILED) return nullptr;
        if (!data) {
            munmap(data, bytes);
            return nullptr;
        }
        c->trips = static_cast<std::uint16_t*>(data);
        return c->trips;
    };
#endif
    context.probe_failed = 0;
    context.stack_floor = stack_floor;
    // (This frame is above the trampoline's.)
    const auto room = call_room(context.max_frames, context.frames ? context.frames->size : 0);
    context.call_floor = std::max<std::uint64_t>(context.stack_floor, util::stack_bounds::here() - room);
    trampoline_code(&context, address);
#if defined(__linux__) && defined(__x86_64__)
    if (context.trips) {
        munmap(context.trips, bytes);
        context.trips = nullptr;
    }
#endif
}

bool native_frames_enabled() {
    static const bool enabled = [] {
        require_bound_environment("NEURA_TIER3_NATIVE_FRAMES");
        const char* text = std::getenv("NEURA_TIER3_NATIVE_FRAMES");
        return !text || std::strcmp(text, "0") != 0;
    }();
    return enabled;
}

namespace {

// NEURA_TIER3_VERIFY: "1" for every check, "code" for all but the heap's.
const char* verify_setting() {
    static const char* const setting = [] {
        require_bound_environment("NEURA_TIER3_VERIFY");
        const char* text = std::getenv("NEURA_TIER3_VERIFY");
        if (text && std::strcmp(text, "code") == 0) return "code";
        if (text && std::strcmp(text, "1") == 0) return "1";
#ifndef NDEBUG
        return "1";
#else
        return "";
#endif
    }();
    return setting;
}

} // namespace

bool verify_enabled() { return *verify_setting() != '\0'; }

bool verify_heap_enabled() { return std::strcmp(verify_setting(), "1") == 0; }

} // namespace neura::nvm::tier3

namespace neura::nvm {
namespace {

// The states of a program's slot in TierCache::native_programs_ besides the
// published program: being compiled by some thread, and failed.
const tier3::Program* const native_forming = reinterpret_cast<const tier3::Program*>(std::uintptr_t{1});
const tier3::Program* const native_failed = reinterpret_cast<const tier3::Program*>(std::uintptr_t{2});

bool leaves_out(const tier3::Program& program, tier3::LeftOut kind) {
    return std::ranges::any_of(program.ir.states, [&](const tier3::FrameState& state) {
        return kind == tier3::LeftOut::Call ? state.outlined_call : state.outlined_target;
    });
}

// The function that a dispatch of `program` calls at `tag`, where its arm goes
// straight to the call.
std::optional<std::uint32_t> dispatched_callee(const tier2::Region& program, std::uint32_t table, std::uint64_t tag) {
    const auto& exits = program.dispatch_tables.at(table).exits;
    const auto found = std::ranges::lower_bound(exits, tag, {}, [](const auto& entry) { return entry.first; });
    if (found == exits.end() || found->first != tag) return std::nullopt;
    const auto dispatch = std::ranges::find_if(program.code, [&](const tier2::Op& op) {
        return op.code == tier2::Code::Dispatch && op.index == table;
    });
    if (dispatch == program.code.end()) return std::nullopt;
    auto pc = program.operands.at(dispatch->other + found->second);
    for (std::size_t steps = 0; steps < program.code.size() && pc < program.code.size(); ++steps) {
        const auto& op = program.code[pc];
        switch (op.code) {
        case tier2::Code::Call: return op.a;
        case tier2::Code::Jump: pc = op.target; break;
        case tier2::Code::Branch:
        case tier2::Code::Switch:
        case tier2::Code::Dispatch:
        case tier2::Code::Helper:
        case tier2::Code::Leave:
        case tier2::Code::Return:
        case tier2::Code::Deopt:
        case tier2::Code::HostReady:
        case tier2::Code::Host: return std::nullopt;
        default: ++pc;
        }
    }
    return std::nullopt;
}

// The rare calls that `program` leaves out, as pairs of the callee and the
// function that calls it.
std::set<std::pair<std::uint32_t, std::uint32_t>> calls_left_out(const nvr::Image& image, const tier3::Program& program) {
    std::set<std::pair<std::uint32_t, std::uint32_t>> calls;
    for (const auto& state : program.ir.states) {
        if (!state.outlined_call) continue;
        for (const auto& exit : image.functions.at(state.function).blocks.at(state.block).exits) {
            if (exit.kind == nvr::ExitKind::Call) calls.emplace(exit.target, state.function);
        }
    }
    return calls;
}

} // namespace

std::uint64_t TierCache::count_native(std::uint32_t program_id) {
    if (program_id >= native_capacity_) return 0;
    return native_arrivals_[program_id].fetch_add(1, std::memory_order_relaxed) + 1;
}

void TierCache::credit_native(std::uint32_t program_id, std::uint64_t arrivals) {
    if (program_id >= native_capacity_) return;
    const std::uint64_t after = options_.native_after;
    const std::uint64_t period = std::max<std::uint64_t>(1, after / 8);
    auto& count = native_arrivals_[program_id];
    const auto now = count.load(std::memory_order_relaxed);
    // The count before the next one native_ready looks at: a sum past it
    // would be looked at a period later.
    const auto next = (now < after ? after : now + period - (now - after) % period) - 1;
    if (next > now) count.fetch_add(std::min(arrivals, next - now), std::memory_order_relaxed);
}

bool TierCache::native_ready(const tier2::Region& program, std::uint64_t arrivals) {
    const std::uint64_t after = options_.native_after;
    const std::uint64_t period = std::max<std::uint64_t>(1, after / 8);
    if (arrivals < after || (arrivals - after) % period != 0) return false;
    if (program.program_id >= native_capacity_) return true;
    const std::lock_guard lock(mutex_);
    std::uint64_t activity = 0;
    std::uint32_t last = std::numeric_limits<std::uint32_t>::max();
    bool pending = false;
    for (const auto& op : program.code) {
        if (op.code != tier2::Code::Call || op.a >= programs_.size() || op.a == last) continue;
        last = op.a;
        if (programs_[op.a].state == RegionEntry::State::Settled) continue;
        pending = true;
        const auto first = first_entry_[op.a];
        const auto blocks = image_.functions[op.a].blocks.size();
        for (std::size_t b = 0; b < blocks; ++b) {
            activity += count_of(first + b).load(std::memory_order_relaxed) +
                        region_count_of(first + b).load(std::memory_order_relaxed);
        }
    }
    if (!pending) return true;
    if (native_waiting_.size() != native_capacity_) native_waiting_.assign(native_capacity_, {});
    auto& waiting = native_waiting_[program.program_id];
    if (activity != waiting.activity) waiting = {activity, 0};
    else ++waiting.idle;
    return arrivals >= after * 16 || waiting.idle >= 2;
}

bool TierCache::called_outside_loops(std::uint32_t function) {
    auto& found = called_outside_loops_;
    if (!found.empty()) return found[function] != 0;
    // Every function that something but such a call enters is taken out, with
    // what it calls. A function that nothing calls stays, and never runs.
    const auto& functions = image_.functions;
    found.assign(functions.size(), 1);
    std::vector<std::uint32_t> work;
    const auto take_out = [&](std::uint32_t target) {
        if (target < found.size() && std::exchange(found[target], 0)) work.push_back(target);
    };
    const auto each_resume = [](const nvr::Exit& exit, const auto& visit) {
        if (exit.kind == nvr::ExitKind::Return || exit.kind == nvr::ExitKind::Trap ||
            exit.kind == nvr::ExitKind::MessageTrap) return;
        visit(exit.resume);
        if (exit.kind == nvr::ExitKind::Host) visit(exit.error_resume);
    };
    for (std::uint32_t f = 0; f < functions.size(); ++f) {
        const auto& blocks = functions[f].blocks;
        const auto on_cycle = [&](std::uint32_t block) {
            std::vector<std::uint8_t> seen(blocks.size(), 0);
            std::vector<std::uint32_t> next{block};
            while (!next.empty()) {
                const auto b = next.back();
                next.pop_back();
                for (const auto& exit : blocks[b].exits) {
                    each_resume(exit, [&](std::uint32_t to) {
                        if (to < blocks.size() && !std::exchange(seen[to], 1)) next.push_back(to);
                    });
                }
            }
            return seen[block] != 0;
        };
        for (std::uint32_t b = 0; b < blocks.size(); ++b) {
            for (const auto& exit : blocks[b].exits) {
                if (exit.kind == nvr::ExitKind::Scheduler && exit.scheduler == nvr::SchedulerOp::Spawn) take_out(exit.target);
                if (exit.kind == nvr::ExitKind::Call && exit.target < found.size() && found[exit.target] &&
                    (exit.target == f || on_cycle(b))) take_out(exit.target);
            }
        }
    }
    while (!work.empty()) {
        const auto f = work.back();
        work.pop_back();
        for (const auto& block : functions[f].blocks) {
            for (const auto& exit : block.exits) {
                if (exit.kind == nvr::ExitKind::Call) take_out(exit.target);
            }
        }
    }
    return found[function] != 0;
}

std::uint64_t TierCache::entry_activity(std::uint32_t function) const {
    const auto first = first_entry_[function];
    return count_of(first).load(std::memory_order_relaxed) + region_count_of(first).load(std::memory_order_relaxed);
}

// The most targets of a dispatch that its native code keeps alone.
constexpr std::size_t most_kept_targets = 2;
// The operations of the largest function whose code leaves targets out. A
// target that comes after all has the function built again, and that takes the
// longer the larger it is.
constexpr std::size_t most_ops_leaving_targets_out = 512;

bool TierCache::settled_in_part(const std::vector<std::pair<std::uint32_t, std::uint32_t>>& pending,
                                std::uint32_t root) {
    // A cold error path may never form a program. Don't let it block a
    // successor forever. Save the one rebuild for callees warming up
    // together and require at least one newly available inline candidate.
    // One that has not come half the way in all runs so far would take at
    // least as long again, and is not waited for.
    // As in native_ready(), the counters only guide compilation timing.
    const auto near = std::max(1U, options_.native_after / 2);
    bool available = false;
    for (const auto& [callee, within] : pending) {
        const auto& found = programs_[callee];
        // One that a run calls a few times is no reason to build again, nor to
        // wait: over many runs it warms up long after the others.
        if (called_outside_loops(callee)) continue;
        if (settled_for(callee, within, root)) {
            if (found.region) available = true;
        } else if (found.state == RegionEntry::State::Forming || entry_activity(callee) >= near) {
            return false;
        }
    }
    return available;
}

const tier3::Program* TierCache::native_code(const tier2::Region& program, tier3::Variant variant) const {
    if (program.program_id >= native_capacity_) return nullptr;
    const auto* found =
        native_programs_[program.program_id * tier3::variant_count + static_cast<unsigned>(variant)].load(
            std::memory_order_acquire);
    return found == nullptr || found == native_forming || found == native_failed ? nullptr : found;
}

std::pair<std::shared_ptr<jit::Program>, std::uint32_t> TierCache::native_stub(const std::shared_ptr<jit::CodeRoom>& room,
                                                                            std::string& failure) {
    const std::lock_guard lock(mutex_);
    if (!native_stub_) {
        const auto generated = jit::native::generate_trampoline();
        native_stub_ = jit::Program::load(generated.code.bytes, failure, room);
        native_stub_offset_ = generated.code.trampoline;
    }
    return {native_stub_, native_stub_offset_};
}

const tier3::Program* TierCache::compile_native(const tier2::Region& program, tier3::Variant variant) {
    return compile_native(program, variant, {}, nullptr);
}

const tier3::Program* TierCache::retire_call_exits(const tier2::Region& program, tier3::Variant variant,
                                                    tier3::LeftOut kind) {
    {
        const auto lock = compile_lock(mutex_, compile_observer_, program, variant);
        auto& entry = programs_[program.function];
        (kind == tier3::LeftOut::Call ? entry.keeps_rare_calls : entry.keeps_targets) = true;
    }
    return native_code(program, variant) ? compile_native(program, variant) : nullptr;
}

// Under mutex_.
bool TierCache::may_leave_targets_out() {
    if (!machine_code_) return true;
    if (!replacement_room_) {
        const auto share = options_.native_code_bytes / 8;
        if (share < least_replacement_room || !code_room_->set_aside(share)) return false;
        replacement_room_ = std::make_shared<jit::CodeRoom>(share);
    }
    return replaceable_bytes_ <= options_.native_code_bytes / 32;
}

bool TierCache::note_call_exit(std::uint32_t function, tier3::LeftOut kind) {
    auto& exits = call_exits_[2 * std::size_t{function} + static_cast<std::size_t>(kind)];
    const auto count = exits.count.fetch_add(1, std::memory_order_relaxed) % call_exits_for_rebuild;
    const auto steps = ended_run_steps_.load(std::memory_order_relaxed);
    if (count == 0) exits.steps_before.store(steps, std::memory_order_relaxed);
    if (count + 1 != call_exits_for_rebuild) return false;
    const auto before = exits.steps_before.load(std::memory_order_relaxed);
    return steps - std::min(before, steps) <= call_exits_for_rebuild * steps_per_call_exit;
}

bool TierCache::target_ready(const tier2::Region& program, std::uint32_t table, std::uint64_t tag) const {
    const auto callee = dispatched_callee(program, table, tag);
    if (!callee) return false;
    const std::lock_guard lock(mutex_);
    return programs_.at(*callee).state == RegionEntry::State::Settled;
}

bool TierCache::many_target_exits(std::uint32_t function) const {
    const auto& exits = call_exits_[2 * std::size_t{function} + static_cast<std::size_t>(tier3::LeftOut::Targets)];
    return exits.count.load(std::memory_order_relaxed) >= options_.native_after;
}

void TierCache::note_failed_loop(std::uint32_t function, tier3::LoopSite site) {
    const std::lock_guard lock(mutex_);
    auto& known = checked_sites_[function];
    if (std::ranges::find(known, site) == known.end()) known.push_back(site);
    checked_starts_[function].store(checked_start_runs, std::memory_order_relaxed);
}

const tier3::Program* TierCache::checked_start(const tier2::Region& program, tier3::Variant variant,
                                               std::vector<tier3::LoopSite>& sites) {
    auto& starts = checked_starts_[program.function];
    {
        const std::lock_guard lock(mutex_);
        if (starts.load(std::memory_order_relaxed) <= 1) {
            starts.store(0, std::memory_order_relaxed);
            return nullptr;
        }
        sites = checked_sites_[program.function];
    }
    const auto checked = checked_native(program, variant, sites);
    if (!checked.ready) return nullptr;
    const std::lock_guard lock(mutex_);
    const auto left = starts.load(std::memory_order_relaxed);
    if (checked.code == nullptr) starts.store(0, std::memory_order_relaxed);
    else if (left > 1) starts.store(left - 1, std::memory_order_relaxed);
    return checked.code;
}

TierCache::CheckedCode TierCache::checked_native(const tier2::Region& program, tier3::Variant variant,
                                                 std::span<const tier3::LoopSite> failed) {
    std::vector<tier3::LoopSite> sites;
    CheckedBuild* build = nullptr;
    std::size_t covers = 0;
    unsigned for_sites = 0;
    const auto* beside = native_code(program, variant);
    {
        const auto lock = compile_lock(mutex_, compile_observer_, program, variant);
        auto& known = checked_sites_[program.function];
        std::size_t needed = 0;
        for (const auto& site : failed) {
            auto found = std::ranges::find(known, site);
            if (found == known.end()) found = known.insert(known.end(), site);
            needed = std::max(needed, static_cast<std::size_t>(found - known.begin()) + 1);
        }
        build = &checked_builds_[{&program, variant}];
        const bool every = build->for_sites > checked_build_limit;
        const bool covered = every || build->sites >= needed;
        if (covered && (build->beside == beside || build->building)) return {build->versions.back().get(), true};
        if (build->building) return {nullptr, false};
        build->building = true;
        // What the build covers is said when it is done: until then the other
        // runs that need it wait in tier 1.
        for_sites = build->for_sites + (covered ? 0 : 1);
        covers = known.size();
        sites = known;
        if (for_sites > checked_build_limit) sites = {tier3::every_loop};
    }
    std::unique_ptr<tier3::Program> made;
    compile_native(program, variant, sites, &made);
    const auto lock = compile_lock(mutex_, compile_observer_, program, variant);
    build->versions.push_back(std::move(made));
    build->sites = covers;
    build->for_sites = for_sites;
    build->beside = beside;
    build->building = false;
    return {build->versions.back().get(), true};
}

const tier3::Program* TierCache::compile_native(const tier2::Region& program, tier3::Variant variant,
                                               std::span<const tier3::LoopSite> checked_loops,
                                               std::unique_ptr<tier3::Program>* replacement) {
    // A list, not nested calls: a caller compiled again may settle more, and
    // the machine stack may be the running program's.
    WaitingCallers waiting;
    const auto* result = compile_native(program, variant, checked_loops, replacement, waiting);
    for (std::size_t i = 0; i < waiting.size(); ++i) {
        const auto [caller, kind] = waiting[i];
        compile_native(*caller, kind, {}, nullptr, waiting);
    }
    return result;
}

const tier3::Program* TierCache::compile_native(const tier2::Region& program, tier3::Variant variant,
                                               std::span<const tier3::LoopSite> checked_loops,
                                               std::unique_ptr<tier3::Program>* replacement,
                                               WaitingCallers& waiting) {
    if (program.program_id >= native_capacity_) return nullptr;
    auto& slot = native_programs_[program.program_id * tier3::variant_count + static_cast<unsigned>(variant)];
    const tier3::Program* expected = nullptr;
    const tier3::Program* previous = nullptr;
    // Whether this build replaces code whose left-out calls run often. It
    // waits for callees as a first build does.
    // It is tried once. Where it is refused, the code before it stays, and
    // each such call goes on leaving native code, which costs time alone. As
    // a rule the limit on machine code does not refuse it where a dispatch
    // leaves targets out (may_leave_targets_out).
    bool retires = false;
    // Whether it is a second build that does not wait for all callees.
    bool early = false;
    // On the first build, the other runs go on interpreting. On a rebuild,
    // they keep using the published code until its replacement is ready.
    if (!replacement && !slot.compare_exchange_strong(expected, native_forming, std::memory_order_acq_rel)) {
        previous = native_code(program, variant);
        if (!previous || !tier3::fast_calls(variant)) return previous;
        const auto lock = compile_lock(mutex_, compile_observer_, program, variant);
        const auto& waits_for = previous->pending_callees;
        const auto& entry = programs_[program.function];
        retires = !previous->call_exits_retired &&
                  ((entry.keeps_rare_calls && leaves_out(*previous, tier3::LeftOut::Call)) ||
                   (entry.keeps_targets && leaves_out(*previous, tier3::LeftOut::Targets)));
        if (retires) {
            previous->call_exits_retired = true;
            // Never refused, as leaving native code each time costs more. The
            // builds that can wait then wait longer.
            early_rebuilt_operations_.fetch_add(previous->ir.insts.size(), std::memory_order_relaxed);
        } else {
            if (previous->rebuild_attempted) return previous;
            if (!nothing_to_wait_for(waits_for, program.function)) {
                if (previous->early_rebuild_failed) return previous;
                const auto operations = previous->ir.insts.size();
                if (!settled_in_part(waits_for, program.function) || !pays_for_early_rebuild(operations)) return previous;
                early_rebuilt_operations_.fetch_add(operations, std::memory_order_relaxed);
                early = true;
            }
            previous->rebuild_attempted = true;
            // This build costs what the first did: inlining calls that a run
            // makes a few times does not pay for it.
            if (std::none_of(waits_for.begin(), waits_for.end(), [&](const auto& call) {
                    return programs_[call.first].region != nullptr && !called_outside_loops(call.first);
                })) return previous;
        }
    }
    bool settles = false;
    if (!previous && !replacement) {
        // Compiled for its own arrivals: it settles for the callers that kept
        // a call of it while it was open.
        const auto lock = compile_lock(mutex_, compile_observer_, program, variant);
        settles = std::exchange(programs_[program.function].open, false);
    }
    const auto& set_aside = retires ? previous->replacement_room : nullptr;
    const auto& code_room = set_aside && !set_aside->closed() ? set_aside : code_room_;
    if (machine_code_ && code_room->closed()) {
        const auto lock = compile_lock(mutex_, compile_observer_, program, variant);
        ++statistics_.native_failed;
        ++statistics_.native_rejections[(previous || replacement ? "rebuild: " : "") + std::string(jit::no_code_room)];
        if (!previous && !replacement) slot.store(native_failed, std::memory_order_release);
        return previous;
    }
    CompileScope work(compile_observer_, program, variant,
                      replacement ? "backoff_rebuild" : retires ? "call_exit_rebuild" : previous ? "settlement_rebuild" : "initial");
    tier3::BuildResult built;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> pending;
    std::map<std::string, std::uint64_t> inline_refusals;
    std::uint64_t bytes = 0;
    const std::map<std::string, std::uint64_t>* start_passes = nullptr;
    std::optional<jit::native::Generated> generated;
    try {
        // Profile and Checkable retain every call and return.
        const bool inlines = tier3::fast_calls(variant) && options_.native_inlining;
        // Other runs record targets meanwhile: one answer for the whole build.
        std::map<const tier2::Region*, tier3::KeptTags> kept_tags;
        bool leaves_targets_out = inlines && !replacement && program.code.size() <= most_ops_leaving_targets_out;
        if (leaves_targets_out) {
            const auto lock = compile_lock(mutex_, compile_observer_, program, variant);
            leaves_targets_out = !programs_[program.function].keeps_targets;
        }
        // Asked once a dispatch could leave targets out.
        std::optional<bool> replaceable;
        // Code that keeps every target now goes on leaving out the calls that
        // the code before it did. Other code may have called these callees
        // often meanwhile, which says nothing about the calls here.
        std::set<std::pair<std::uint32_t, std::uint32_t>> rare_calls;
        if (previous) {
            const auto lock = compile_lock(mutex_, compile_observer_, program, variant);
            const auto& caller = programs_[program.function];
            if (caller.keeps_targets && !caller.keeps_rare_calls) rare_calls = calls_left_out(image_, *previous);
        }
        const tier3::InlineSource source{
            [this, &program, variant, replacement, &rare_calls](std::uint32_t function, std::uint32_t within)
                -> tier3::InlineSource::CalleeProgram {
                const auto lock = compile_lock(mutex_, compile_observer_, program, variant);
                const auto& found = programs_[function];
                if (rare_calls.contains({function, within})) return {nullptr, false, true};
                if (found.state == RegionEntry::State::Settled) {
                    return {found.region.get(), settled_for(function, within, program.function)};
                }
                // Counts guide speculation only. A target with no
                // sample may belong to a later phase of the program.
                if (replacement || programs_[program.function].keeps_rare_calls ||
                    found.state == RegionEntry::State::Forming) return {nullptr, false};
                const auto calls = entry_activity(function);
                return {nullptr, false, calls != 0 && calls < options_.native_after / 16};
            },
            [first = (!previous || retires) && !replacement, &pending](std::uint32_t function, std::uint32_t within) {
                if (first) pending.emplace_back(function, within);
            },
            [this](std::uint32_t function) { return can_form_open(function); },
            [this](std::uint32_t function) { return form_open(function); },
            [this](const tier2::Region& region, std::uint32_t table) { return dispatch_record(region, table); },
            inline_refusals,
            [this, &program, variant, leaves_targets_out, &replaceable, &kept_tags](const tier2::Region& region) -> const tier3::KeptTags* {
                if (!leaves_targets_out || region.dispatch_tables.empty()) return nullptr;
                const auto [found, inserted] = kept_tags.try_emplace(&region);
                if (inserted) {
                    found->second.resize(region.dispatch_tables.size());
                    for (std::uint32_t table = 0; table < region.dispatch_tables.size(); ++table) {
                        const auto* record = dispatch_record(region, table);
                        auto& tags = found->second[table];
                        // With more targets, a further one is likely.
                        if (!record || !record->read(tags) || tags.size() > most_kept_targets ||
                            tags.size() >= region.dispatch_tables[table].exits.size()) tags.clear();
                        if (tags.empty()) continue;
                        if (!replaceable) {
                            const auto lock = compile_lock(mutex_, compile_observer_, program, variant);
                            replaceable = may_leave_targets_out();
                        }
                        if (!*replaceable) tags.clear();
                    }
                }
                return &found->second;
            },
        };
        built = tier3::build(image_, program, tier3::verify_enabled(), variant,
                             inlines && tier3::expects_inline_kernel(image_, program, source), source.kept(program));
        if (built.program && inlines) {
            const auto failure = tier3::inline_calls(image_, built.program->ir, source, tier3::verify_enabled());
            if (!failure.empty()) {
                built.reason = "inlined graph " + failure;
                built.program.reset();
                // The inliner can have changed the graph before rejecting
                // it. A first build still needs a usable program, including
                // its pending callees so settlement can rebuild it later.
                // Rebuild from Tier 2 once, without running the inliner.
                // A rejected rebuild already has published code to keep.
                if (!previous) {
                    ++inline_refusals["verification"];
                    CompileScope fallback(compile_observer_, program, variant, "inline_fallback");
                    built = tier3::build(image_, program, tier3::verify_enabled(), variant);
                    fallback.finish(built.program ? "built" : "rejected");
                }
            }
        }
        if (built.program) {
            const auto& ir = built.program->ir;
            built.program->inlined_shape = {ir.inlined_calls, ir.class_tested_dispatches, ir.insts.size(), ir.blocks.size(),
                                            ir.states.size()};
            // The published code stays. It is right in any case, so a graph
            // that differs only inside its shape loses speed at most.
            if (previous && !retires && built.program->inlined_shape == previous->inlined_shape) {
                bool settled = false;
                {
                    const auto lock = compile_lock(mutex_, compile_observer_, program, variant);
                    for (const auto& [reason, count] : inline_refusals) statistics_.native_inline_refusals[reason] += count;
                    if (early) {
                        // A callee may be settled and still never inlined.
                        // The build for all of them stays open; the last may
                        // have settled during this one, which kept it back.
                        previous->early_rebuild_failed = true;
                        previous->rebuild_attempted = false;
                        settled = nothing_to_wait_for(previous->pending_callees, program.function);
                    }
                }
                work.finish("unchanged");
                return settled ? compile_native(program, variant, {}, nullptr, waiting) : previous;
            }
        }
        if (built.program) {
            auto& original = built.program->ir;
            const bool verify = tier3::verify_enabled();
            original.check_heap = tier3::verify_heap_enabled();
            original.check_peak = verify;
            if (machine_code_) original.count_native = options_.record_statistics;
            tier3::detail::drop_call_cells(original);
            // A bound counts turns against a room of steps alone.
            original.loop_bounds = !tier3::task_variant(variant) && (options_.loop_bounds || tier3::loop_bounds_enabled());
            // The graph with every entry, optimized in place.
            const auto finish_original = [&] {
                if (!built.program->osr_entries.empty() || !built.program->nest_of.empty()) {
                    built.program->osr_template = std::make_unique<tier3::Function>(original);
                }
                bool check = verify;
                if (options_.native_passes && tier3::passes_enabled()) {
                    if (!tier3::detail::find_loops(original, tier3::detail::Cfg(original)).empty()) {
                        check = tier3::prune_frames(image_, original, verify);
                    }
                    tier3::optimize(image_, original, check, checked_loops);
                }
                tier3::place_canons(image_, original, check);
            };
            if (options_.native_passes && tier3::passes_enabled()) {
                if (machine_code_ && tier3::inline_overwrites(variant) && original.entries.size() > 1) {
                    built.program->start.store(tier3::Program::Start::Waits, std::memory_order_relaxed);
                    built.program->osr_entries = tier3::osr_candidate_entries(original);
                    built.program->nest_of = tier3::loop_nests(original);
                    built.program->nest_steps = std::uint64_t{64} * options_.native_after * original.insts.size();
                    built.program->checked_loops.assign(checked_loops.begin(), checked_loops.end());
                    built.program->osr_blocks = std::uint64_t{4} * options_.native_after;
                }
            }
            // Where entry 0 has a graph of its own, that one and the graph with
            // every entry are optimized when a run first needs them
            // (Program::entry, Program::generic).
            if (tier3::function_entry_failure.load(std::memory_order_relaxed) == tier3::EntryFailure::Size ||
                !tier3::detail::budgets_fit(original)) {
                built.program->start.store(tier3::Program::Start::Shared, std::memory_order_relaxed);
            }
            if (!built.program->starts_apart()) {
                finish_original();
                if (machine_code_ && tier3::detail::budgets_fit(original)) generated = jit::native::generate(original, verify);
            }
            if (!tier3::detail::budgets_fit(original)) {
                built.reason = tier3::budgets_do_not_fit;
                built.program.reset();
            }
        }
        if (built.program && machine_code_) {
            auto& native = *built.program;
            native.compile_observer = compile_observer_;
            native.waiting_graphs = waiting_graphs_;
            native.code_room = code_room;
            // None where a program turns native at once.
            native.entry_arrivals = (std::max<std::uint64_t>(options_.native_after, 1) - 1) * native.ir.insts.size() / 1024;
            std::string failure;
            if (native.starts_apart()) {
                std::tie(native.machine, native.trampoline) = native_stub(code_room, failure);
            } else if (generated->failure.empty()) {
                native.machine = jit::Program::load(generated->code.bytes, failure, code_room);
                native.trampoline = generated->code.trampoline;
            } else {
                failure = generated->failure;
            }
            if (!native.machine) {
                built.reason = generated && !generated->failure.empty() ? failure : tier3::no_memory(failure);
                built.program.reset();
            } else {
                native.verify = tier3::verify_enabled();
                if (native.starts_apart()) {
                    native.entry_code.assign(native.ir.entries.size(), jit::native::lazy);
                } else {
                    jit::native::profile(native.ir, 0, "entry", native.machine->address(), generated->code);
                    native.entry_code = std::move(generated->code.entries);
                    bytes = generated->code.bytes.size();
                }
                native.lazy_entries = std::make_unique<tier3::Program::LazyEntry[]>(native.entry_code.size());
                if (replaceable.value_or(false)) native.replacement_room = replacement_room_;
                // A cache that serves a second run will serve more, and one of
                // them would only wait for this code in the middle of its work.
                // The code without preflights is for runs that start with it.
                // Code that replaces one with targets left out is built once:
                // were its start refused later, that one would come back.
                if (native.starts_apart() && (replacement || retires || runs_.load(std::memory_order_relaxed) > 1)) {
                    tier3::EntryWork work;
                    native.make_start(image_, work);
                    if (work.refused) {
                        built.reason = std::move(work.failure);
                        built.program.reset();
                    } else {
                        bytes = work.bytes;
                        start_passes = work.pass_counts;
                    }
                }
            }
        }
    } catch (const std::exception& error) {
        built.program.reset();
        built.reason = std::string("internal error: ") + error.what();
    }
    const tier3::Program* published = nullptr;
    if (std::getenv("NEURA_TIER_DUMP")) {
        std::string text = "no native program: " + built.reason + "\n";
        if (built.program) try {
            // Built only to be shown: without it the program is as good.
            const auto& ir = built.program->generic(image_).ir;
            text = tier3::describe(ir);
            for (const auto& [name, count] : ir.pass_counts) {
                text += "pass " + name + " " + std::to_string(count) + "\n";
            }
        } catch (const std::exception& error) {
            text = std::string("its graph cannot be shown: ") + error.what() + "\n";
        }
        const char* suffix = ":\n";
        if (replacement) {
            suffix = " (loop preflight back-off):\n";
        } else if (retires) {
            suffix = " (outlined call back-off):\n";
        } else if (previous) {
            suffix = " (callee settlement rebuild):\n";
        }
        std::fputs(("tier 3 program " + std::to_string(program.program_id) + " of function " +
                    std::to_string(program.function) + suffix + text).c_str(), stderr);
    }
    bool settled_during_build = false;
    {
        const auto lock = compile_lock(mutex_, compile_observer_, program, variant);
        for (const auto& [reason, count] : inline_refusals) statistics_.native_inline_refusals[reason] += count;
        if (built.program) {
            std::sort(pending.begin(), pending.end());
            pending.erase(std::unique(pending.begin(), pending.end()), pending.end());
            settled_during_build = nothing_to_wait_for(pending, program.function);
            built.program->pending_callees = std::move(pending);
            published = built.program.get();
            note_passes(built.program->ir.pass_counts);
            if (start_passes != nullptr) note_passes(*start_passes);
            note_replaceable(*built.program, bytes);
            statistics_.native_inlined += built.program->ir.inlined_calls;
            statistics_.native_class_tests += built.program->ir.class_tested_dispatches;
            built.program->replaces = previous;
            if (replacement) *replacement = std::move(built.program);
            else native_owned_.push_back(std::move(built.program));
            ++statistics_.native_programs;
            statistics_.native_bytes += bytes;
        } else {
            ++statistics_.native_failed;
            ++statistics_.native_rejections[previous || replacement ? "rebuild: " + built.reason : built.reason];
        }
        if (published && !replacement) {
            // An open callee that this code has inlined is settled for the
            // calls of it in this function's body, wherever that is inlined.
            const auto& inlined = published->ir.programs;
            for (std::size_t i = 1; i < inlined.size(); ++i) {
                auto& callee = programs_[inlined[i]->function];
                if (!callee.open || std::ranges::find(callee.inlined_in, program.function) != callee.inlined_in.end()) continue;
                callee.inlined_in.push_back(program.function);
                settles = true;
            }
        }
        if (settles && options_.native_inlining) {
            const auto callers = waiting_callers(program.function);
            waiting.insert(waiting.end(), callers.begin(), callers.end());
        }
        // Settlement observes the wait record and this slot under one lock.
        // Published code stays: another thread may have better code there by now.
        if (!replacement && (published || !previous)) slot.store(published ? published : native_failed, std::memory_order_release);
    }
    work.finish(published ? (replacement ? "built" : "published") : "rejected");
    if (settled_during_build) return compile_native(program, variant, {}, nullptr, waiting);
    return published ? published : previous;
}

void TierCache::withdraw_native(const tier3::Program& program) {
    const std::lock_guard lock(mutex_);
    const auto* earlier = program.replaces;
    // A full store says nothing about the program: its loops keep their code.
    if (earlier == nullptr && code_room_->closed()) return;
    auto& slot = native_programs_[program.ir.region->program_id * tier3::variant_count + static_cast<unsigned>(program.ir.variant)];
    const auto* expected = &program;
    if (slot.compare_exchange_strong(expected, earlier != nullptr ? earlier : native_failed, std::memory_order_acq_rel)) {
        ++statistics_.native_failed;
    }
}

tier3::DispatchRecord* TierCache::dispatch_record(const tier2::Region& program, std::uint32_t table) const {
    if (program.program_id >= native_capacity_ || table >= program.dispatch_tables.size()) return nullptr;
    auto* records = dispatch_records_[program.program_id].load(std::memory_order_acquire);
    return records == nullptr ? nullptr : records + table;
}

// Under the cache's mutex, when `program` is published.
void TierCache::make_dispatch_records(const tier2::Region& program) {
    if (!native_enabled() || program.dispatch_tables.empty() || program.program_id >= native_capacity_) return;
    dispatch_owned_.push_back(std::make_unique<tier3::DispatchRecord[]>(program.dispatch_tables.size()));
    dispatch_records_[program.program_id].store(dispatch_owned_.back().get(), std::memory_order_release);
}

void TierCache::note_native(bool machine, const std::string& off) {
    if (machine && off.empty() && native_noted_.load(std::memory_order_acquire)) return;
    const std::lock_guard lock(mutex_);
    if (machine) statistics_.native_mode = "native";
    else if (statistics_.native_mode.empty()) statistics_.native_mode = "interp";
    if (!off.empty()) statistics_.native_off = off;
    if (machine && off.empty()) native_noted_.store(true, std::memory_order_release);
}

// Under mutex_: adds what the passes of a graph did to the statistics.
void TierCache::note_passes(const std::map<std::string, std::uint64_t>& pass_counts) {
    for (const auto& [name, count] : pass_counts) {
        constexpr std::string_view skip = "licm.skip.";
        if (name == "chunk.loop") statistics_.native_loop_bounds += count;
        if (name.starts_with(skip)) {
            if (count != 0) statistics_.native_loop_refusals[name.substr(skip.size())] += count;
            continue;
        }
        for (const char* kind : {"nil", "lookup", "kind", "init", "bounds", "global"}) {
            if (name == std::string("gvn.") + kind || name == std::string("elim.") + kind) {
                statistics_.native_heap_checks[kind] += count;
            } else if (name == std::string("licm.") + kind) {
                statistics_.native_heap_hoisted += count;
            }
        }
    }
}

// Under mutex_.
void TierCache::note_replaceable(const tier3::Program& program, std::uint64_t bytes) {
    if (!program.replacement_room || bytes == 0 || std::exchange(program.replaceable_noted, true)) return;
    // Each entry can get code of its own later. The first is taken as the
    // measure of them all, though that of a loop says less than the start's.
    replaceable_bytes_ += bytes * program.ir.entries.size();
}

void TierCache::note_native_entry(const tier3::Program& program, const tier3::EntryWork& work, bool osr) {
    const std::lock_guard lock(mutex_);
    note_replaceable(program, work.bytes);
    statistics_.native_bytes += work.bytes;
    if (work.pass_counts != nullptr) note_passes(*work.pass_counts);
    ++native_lazy_entries_;
    if (osr) ++statistics_.native_osr_programs;
    if (!work.failure.empty()) ++statistics_.native_rejections["an entry: " + work.failure];
}

void TierCache::add_native_events(const NativeCounts& counts,
                                  const std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint64_t>& deopts,
                                  const NativeExits& exits) {
    if (!options_.record_statistics && exits.empty()) return;
    const std::lock_guard lock(mutex_);
    for (const auto& [key, value] : exits) {
        auto& exit = statistics_.native_exits[key];
        exit.times += value.times;
        exit.callers += value.callers;
    }
    if (!options_.record_statistics) return;
    auto& total = statistics_.native;
    total.entered += counts.entered;
    total.left += counts.left;
    total.refused += counts.refused;
    total.budget += counts.budget;
    total.checks += counts.checks;
    total.guards += counts.guards;
    total.loop_preflight_backoffs += counts.loop_preflight_backoffs;
    total.osr_entries += counts.osr_entries;
    total.selectors += counts.selectors;
    total.references += counts.references;
    total.state_traps += counts.state_traps;
    total.exits += counts.exits;
    total.traps += counts.traps;
    total.steps += counts.steps;
    total.kernel_helpers += counts.kernel_helpers;
    total.fast_allocations += counts.fast_allocations;
    total.fast_appends += counts.fast_appends;
    total.fast_growths += counts.fast_growths;
    total.slow_allocations += counts.slow_allocations;
    total.slow_appends += counts.slow_appends;
    total.fast_regions += counts.fast_regions;
    total.helper_entries += counts.helper_entries;
    total.helper_returns += counts.helper_returns;
    total.cell_entries += counts.cell_entries;
    total.native_calls += counts.native_calls;
    total.host_calls += counts.host_calls;
    total.host_views += counts.host_views;
    total.continued += counts.continued;
    total.finished += counts.finished;
    total.clock_reads += counts.clock_reads;
    for (const auto& [key, value] : deopts) statistics_.native_deopts[key] += value;
}

} // namespace neura::nvm
