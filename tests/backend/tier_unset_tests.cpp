// Entries of function programs at which a slot is not set that some path of
// the graph reads (src/nvm/tier2.hpp, Region::Entry::unset): the analysis
// takes a slot out of an entry's reads only where no run reads it unset, and
// a run that does read one traps where tier 0 traps. Part of the `tier_unset` suite
// (backend-tier-unset), which runs again under NEURA_TIER3_VERIFY.
#include "graph_test_support.hpp"
#include "jit/tier3_lower.hpp"
#include "jit/tier3_native.hpp"

#include "decompiler/assembly.hpp"
#include "nvm/tier1.hpp"
#include "nvm/tier2.hpp"
#include "nvm/tier3.hpp"

#include <algorithm>
#include <array>
#include <random>
#include <set>

namespace neura::testing {
namespace {

using Region = nvm::tier2::Region;
using Tier3 = nvm::TierOptions::Tier3;

// Whether the native runs of the suite are machine code.
bool machine_code_runs() { return nvm::tier_ceiling() >= 2 && jit::native::supported(); }

nvm::TierOptions options_for(Tier3 mode) {
    nvm::TierOptions options;
    options.hint_after = 1;
    options.search_after = 1;
    options.minimum_proof_work = std::uint64_t{1} << 30;
    options.region_after = 1;
    options.programs = nvm::TierOptions::Programs::On;
    options.tier3 = mode;
    options.native_after = 1;
    return options;
}

nvm::RunLimits limits_for(std::uint8_t tier, nvm::TierCache* cache, std::uint64_t steps) {
    nvm::RunLimits limits;
    limits.max_steps = steps;
    limits.tier = tier;
    limits.tier_cache = cache;
    limits.soft_heap_window = 256;
    return limits;
}

// Slots 0 and 1 are the parameters of function 1, two choices; 2 to 4 are
// Booleans and 5 to 7 int64s that hold nothing when it is called. Function 2
// fills a frame with ones and returns: a frame pushed after it, in native
// code, finds them in the slots it has not set. Graph 1 is the branch on a
// Boolean: exit 0 for false, exit 1 for true.
std::string image_text(const std::string& blocks, bool first, bool second, int more_choices = 0) {
    std::string more;
    for (int i = 0; i < more_choices; ++i) more += " 1";
    const auto choice = [](bool value) { return value ? "constant:1:1" : "constant:1:0"; };
    std::string text = R"(nvr 1.9 profile 1
entry 0

type 0 text
type 1 bool
type 2 signed 32
type 3 signed 64
type 4 array 0
type 5 void
transferable-layouts [ ]
constant 0 type 1 bytes 00
constant 1 type 1 bytes 01
constant 2 type 3 bytes 0700000000000000
constant 3 type 3 bytes ffffffffffffffff
constant 4 type 2 bytes 00000000
)";
    // Requests that no provider serves: an image that makes one is only looked at.
    if (blocks.find("exit host") != std::string::npos) {
        text += R"(import 0 "neura.test.answer" version 1 parameters [ ] success 3 error 3
import 1 "neura.test.silent" version 1 parameters [ ] success 5 error 3
import 2 "neura.test.choice" version 1 parameters [ ] success 1 error 1
)";
    }
    text += R"(
graph 0 inputs 0 outputs [ ]
graph 1 inputs 1 outputs [ 0 ]

function 0 parameters 1 result 2 frame [ 4 3 ]
)";
    constexpr int rounds = 4;
    for (int i = 0; i < rounds; ++i) {
        text += "  block " + std::to_string(2 * i) + " graph 0 selector 0 inputs [ ]\n    exit call target 2 arguments [ constant:3:3 ] result 1 resume " +
                std::to_string(2 * i + 1) + " assign [ ]\n";
        text += "  block " + std::to_string(2 * i + 1) + " graph 0 selector 0 inputs [ ]\n    exit call target 1 arguments [ " +
                choice(first) + " " + choice(second) + " ] result 1 resume " + std::to_string(2 * i + 2) + " assign [ ]\n";
    }
    text += "  block " + std::to_string(2 * rounds) + R"( graph 0 selector 0 inputs [ ]
    exit return arguments [ constant:2:4 ] assign [ ]

function 1 parameters 2 result 3 frame [ 1 1 1 1 1 3 3 3)" + more + " ]\n" + blocks + R"(
function 2 parameters 1 result 3 frame [ 3 3 3 3 3 3 3 3 3 3 ]
  block 0 graph 0 selector 0 inputs [ ]
    exit continue resume 1 assign [ 1 = slot:3:0 2 = slot:3:0 3 = slot:3:0 4 = slot:3:0 5 = slot:3:0 6 = slot:3:0 7 = slot:3:0 8 = slot:3:0 9 = slot:3:0 ]
  block 1 graph 0 selector 0 inputs [ ]
    exit return arguments [ slot:3:9 ] assign [ ]
)";
    return text;
}

nvr::Image assemble(const std::string& blocks, bool first = false, bool second = false) {
    return nvr::load(nvr::encode(decompiler::assemble(image_text(blocks, first, second))));
}

std::string goes(int block, int target, const std::string& assignments = "") {
    return "  block " + std::to_string(block) + " graph 0 selector 0 inputs [ ]\n    exit continue resume " + std::to_string(target) +
           " assign [ " + assignments + " ]\n";
}
std::string branches(int block, const std::string& on, int if_false, int if_true, const std::string& false_assignments = "",
                     const std::string& true_assignments = "") {
    return "  block " + std::to_string(block) + " graph 1 selector 0 inputs [ " + on + " ]\n    exit continue resume " +
           std::to_string(if_false) + " assign [ " + false_assignments + " ]\n    exit continue resume " + std::to_string(if_true) +
           " assign [ " + true_assignments + " ]\n";
}
std::string returns(int block, const std::string& value) {
    return "  block " + std::to_string(block) + " graph 0 selector 0 inputs [ ]\n    exit return arguments [ " + value +
           " ] assign [ ]\n";
}
std::string calls(int block, const std::string& argument, int result, int resume) {
    return "  block " + std::to_string(block) + " graph 0 selector 0 inputs [ ]\n    exit call target 2 arguments [ " + argument +
           " ] result " + std::to_string(result) + " resume " + std::to_string(resume) + " assign [ ]\n";
}

// A request whose answer goes to `answer` (an int64 of import 0, a Boolean of
// import 2) or has no word (import 1), and whose failure goes to `failure`.
std::string asks(int block, int import, int answer, int resume, int failure, int failed) {
    return "  block " + std::to_string(block) + " graph 0 selector 0 inputs [ ]\n    exit host import " + std::to_string(import) +
           " arguments [ ] result " + (import != 1 ? std::to_string(answer) : "-") + " resume " + std::to_string(resume) + " error " +
           std::to_string(failure) + " error-resume " + std::to_string(failed) + " assign [ ]\n";
}

// An operation of the scheduler without arguments that a program runs itself:
// a question of the task about itself ("task-cancelled", a Boolean, or
// "task-deadline", an int64), or "take", of the value the task received.
std::string questions(int block, const std::string& operation, int answer, int resume, const std::string& assignments = "") {
    return "  block " + std::to_string(block) + " graph 0 selector 0 inputs [ ]\n    exit scheduler " + operation +
           " target 0 arguments [ ] result " + std::to_string(answer) + " resume " + std::to_string(resume) + " assign [ " +
           assignments + " ]\n";
}

std::shared_ptr<const Region> program_of(const nvr::Image& image, std::uint32_t function) {
    auto formation = nvm::tier2::form_program(image, function, [&](std::uint32_t block) {
        nvm::tier2::BlockForm form;
        const auto& decoded = image.functions[function].blocks[block];
        form.kind = image.graphs[decoded.graph].outputs.empty() ? nvm::tier2::BlockForm::Kind::Empty
                                                                : nvm::tier2::BlockForm::Kind::Wired;
        return form;
    }, false);
    check(formation.region != nullptr, "the function forms a program");
    return formation.region;
}

bool has(const std::vector<std::uint32_t>& slots, std::uint32_t slot) { return std::ranges::find(slots, slot) != slots.end(); }

std::string text_of(const std::vector<std::uint32_t>& slots) {
    std::string out;
    for (const auto slot : slots) out += " " + std::to_string(slot);
    return out;
}

// The same results, traps and steps at tier 0 and in each form a program runs
// in, whatever the parameters are.
void run_everywhere(const std::string& blocks, const std::string& label, std::uint64_t steps, std::size_t* unset_traps = nullptr,
                    std::uint64_t* entered = nullptr) {
    for (int choice = 0; choice < 4; ++choice) {
        const auto image = assemble(blocks, (choice & 1) != 0, (choice & 2) != 0);
        const auto expected = run_captured(image, limits_for(0, nullptr, steps));
        if (unset_traps && !expected.result.completed) {
            *unset_traps += expected.result.trap.kind == nvm::TrapKind::UninitializedSlot;
        }
        if (nvm::tier_ceiling() < 2) continue;
        for (const auto mode : {Tier3::Off, Tier3::Interp, Tier3::Native}) {
            nvm::TierCache cache(image, options_for(mode));
            const auto at = label + " with choice " + std::to_string(choice) + " in mode " + std::to_string(static_cast<int>(mode));
            for (int run = 0; run < 2; ++run) {
                check_same_run(run_captured(image, limits_for(2, &cache, steps)).result, expected.result, at);
            }
            if (entered && mode == Tier3::Native) *entered += cache.statistics().native.entered;
        }
    }
}

// Which entries a run passes with a slot unset, and for which of those the
// program goes on to read it: every choice of the parameters and of the
// answers of the host, block by block, until no new state comes.
struct Seen {
    std::set<std::pair<std::uint32_t, std::uint32_t>> refuted;  // (entry, slot)
    std::set<std::pair<std::uint32_t, std::uint32_t>> passed;
};
Seen run_all_choices(const nvr::Image& image, const Region& program) {
    Seen seen;
    const auto& function = image.functions[1];
    struct State {
        std::uint32_t block = 0;
        std::vector<std::optional<std::uint64_t>> frame;
        // By slot, the entries passed while it was unset.
        std::vector<std::set<std::uint32_t>> open;
        auto operator<=>(const State&) const = default;
    };
    std::set<State> before;
    std::vector<State> work;
    for (std::uint64_t choice = 0; choice < 4; ++choice) {
        State start{0, {}, {}};
        start.frame.resize(function.frame_types.size());
        start.open.resize(function.frame_types.size());
        start.frame[0] = choice & 1;
        start.frame[1] = choice >> 1;
        work.push_back(std::move(start));
    }
    while (!work.empty()) {
        auto state = std::move(work.back());
        work.pop_back();
        if (program.entry_at(state.block)) {
            for (std::uint32_t slot = 0; slot < state.frame.size(); ++slot) {
                if (state.frame[slot]) continue;
                state.open[slot].insert(state.block);
                seen.passed.emplace(state.block, slot);
            }
        }
        if (!before.insert(state).second) continue;
        bool trapped = false;
        const auto read = [&](const nvr::Value& value) -> std::uint64_t {
            if (value.kind == nvr::ValueKind::Constant) return image.constants[value.index].payload[0];
            if (state.frame[value.index]) return *state.frame[value.index];
            for (const auto entry : state.open[value.index]) seen.refuted.emplace(entry, value.index);
            trapped = true;
            return 0;
        };
        const auto& decoded = function.blocks[state.block];
        const auto selected = decoded.inputs.empty() ? 0 : read(decoded.inputs[0]);
        if (trapped) continue;
        const auto& exit = decoded.exits[selected];
        auto next = state;
        for (const auto& assignment : exit.assignments) next.frame[assignment.slot] = read(assignment.value);
        for (const auto& argument : exit.arguments) read(argument);
        if (trapped || exit.kind == nvr::ExitKind::Return) continue;
        next.block = exit.resume;
        if (exit.kind == nvr::ExitKind::Host) {
            auto failed = next;
            failed.block = exit.error_resume;
            failed.frame[exit.error_slot] = 0xee;
            work.push_back(std::move(failed));
        }
        if (exit.result_slot != nvr::absent) next.frame[exit.result_slot] = 0xff;
        work.push_back(std::move(next));
    }
    return seen;
}

} // namespace

// The binding is written with the number of its arm and read where the number
// says so: the function is entered without it, everywhere.
NEURA_TEST(tier_unset, a_binding_read_only_behind_its_arm_is_no_read_of_the_entry) {
    // 2: whether the arm was chosen, 5: its binding.
    const auto blocks = goes(0, 1, "2 = constant:1:0") + branches(1, "slot:1:0", 3, 2) +
                        goes(2, 3, "2 = constant:1:1 5 = constant:3:2") + branches(3, "slot:1:2", 5, 4) +
                        returns(4, "slot:3:5") + returns(5, "constant:3:3");
    const auto image = assemble(blocks);
    const auto program = program_of(image, 1);
    check_equal(text_of(program->entries.front().reads), std::string(" 0"), "the reads of the function's entry");
    check_equal(text_of(program->entries.front().unset), std::string(" 5"), "the slots that may be unset there");
    std::size_t traps = 0;
    std::uint64_t entered = 0;
    run_everywhere(blocks, "a binding behind its arm", 1000, &traps, &entered);
    check_equal(traps, std::size_t{0}, "no run traps");
    if (machine_code_runs()) check(entered > 0, "the program runs in machine code");
}

// The word of a slot that the entry finds unset is defined: the dispatcher
// writes zero where it enters, and the code of a function's entry 0, which a
// native call enters with whatever the stack held, takes it as zero.
NEURA_TEST(tier_unset, the_word_of_a_slot_that_is_unset_at_an_entry_is_zero) {
    Region::Entry entry;
    entry.reads = {0};
    entry.unset = {2, 3};
    std::vector<std::uint64_t> slots{5, 6, 7, 8};
    const std::vector<std::uint8_t> initialized{1, 0, 0, 1};
    nvm::tier2::clear_unset_slots(entry, slots.data(), initialized.data());
    check(slots == std::vector<std::uint64_t>{5, 6, 0, 8}, "only the listed slot that is not initialized is cleared");

    if (!machine_code_runs()) return;
    const auto blocks = goes(0, 1, "2 = constant:1:0") + branches(1, "slot:1:0", 3, 2) +
                        goes(2, 3, "2 = constant:1:1 5 = constant:3:2") + branches(3, "slot:1:2", 5, 4) +
                        returns(4, "slot:3:5") + returns(5, "constant:3:3");
    const auto image = assemble(blocks);
    auto region = std::make_shared<Region>(*program_of(image, 1));
    const auto loads = [&] {
        const auto built = nvm::tier3::build(image, *region, true);
        check(built.program != nullptr, "the program is built");
        const auto lowered = jit::native::lower(built.program->ir, {0});
        return std::ranges::count_if(lowered.steps, [](const auto& step) {
            return step.kind == jit::native::Kind::EntryLoad && step.index == 5;
        });
    };
    check_equal(loads(), std::ptrdiff_t{0}, "loads of the unset binding");
    region->entries.front().unset.clear();
    check(loads() > 0, "a slot that is not listed is loaded");
}

// A recursion deeper than the native depth of 256 returns into frames that
// native code pushed and that have no activation: the dispatcher's checks run
// there, at the block behind the call. The first of the two calls binds a
// value in every frame, and the second finds those words in the same slots
// and leaves them unset. Under NEURA_TIER3_VERIFY the entry asks for zero.
NEURA_TEST(tier_unset, a_deep_recursion_goes_on_where_its_bindings_are_unset) {
    std::string shift, ones;
    for (int lane = 1; lane <= 64; ++lane) shift += " " + std::to_string(lane);
    for (int byte = 0; byte < 8; ++byte) ones += "ff";
    // Function 1 calls itself once for each low bit of slot 0, and starts slot
    // 0 again for each low bit of slot 1. 3: the arm, 4: its binding.
    std::string text = R"(nvr 1.9 profile 1
entry 0

type 0 text
type 1 bool
type 2 signed 32
type 3 unsigned 64
type 4 array 0
transferable-layouts [ ]
constant 0 type 1 bytes 00
constant 1 type 1 bytes 01
constant 2 type 3 bytes )" + ones + R"(
constant 3 type 3 bytes 7f00000000000000
constant 4 type 3 bytes 0700000000000000
constant 5 type 2 bytes 00000000

graph 0 inputs 0 outputs [ ]
graph 1 inputs 1 outputs [ 0 ]
graph 2 inputs 64 outputs [ 0 ]
graph 3 inputs 65 outputs [)" + shift + R"( ]

function 0 parameters 1 result 2 frame [ 4 3 ]
)";
    for (int i = 0; i < 6; ++i) {
        text += calls(i, "", 1, i + 1);
        const std::string call = "call target 2 arguments [  ]";
        text.replace(text.rfind(call), call.size(),
                     "call target 1 arguments [ constant:3:2 constant:3:3 constant:1:" + std::to_string(1 - i % 2) + " ]");
    }
    text += returns(6, "constant:2:5") + "\nfunction 1 parameters 3 result 3 frame [ 3 3 1 1 3 3 ]\n" + goes(0, 1, "3 = constant:1:0") +
            branches(1, "slot:1:2", 3, 2) + goes(2, 3, "3 = constant:1:1 4 = constant:3:4") + R"(  block 3 graph 2 selector 0 inputs [ slot:3:0 ]
    exit continue resume 5 assign [ ]
    exit continue resume 4 assign [ ]
  block 4 graph 3 selector 0 inputs [ slot:3:0 constant:1:0 ]
    exit call target 1 arguments [ lanes:3:0 slot:3:1 slot:1:2 ] result 5 resume 7 assign [ ]
  block 5 graph 2 selector 0 inputs [ slot:3:1 ]
    exit continue resume 7 assign [ ]
    exit continue resume 6 assign [ ]
  block 6 graph 3 selector 0 inputs [ slot:3:1 constant:1:0 ]
    exit call target 1 arguments [ constant:3:2 lanes:3:0 slot:1:2 ] result 5 resume 7 assign [ ]
)" + branches(7, "slot:1:3", 9, 8) + returns(8, "slot:3:4") + returns(9, "constant:3:3");
    const auto image = nvr::load(nvr::encode(decompiler::assemble(text)));
    const auto program = program_of(image, 1);
    check_equal(text_of(program->entry_at(7)->unset), std::string(" 4"), "the binding may be unset behind the calls");
    const auto expected = run_captured(image, limits_for(0, nullptr, 1'000'000));
    check(expected.result.completed, "tier 0 completes");
    if (nvm::tier_ceiling() < 2) return;
    nvm::TierCache cache(image, options_for(Tier3::Native));
    for (int run = 0; run < 3; ++run) {
        check_same_run(run_captured(image, limits_for(2, &cache, 1'000'000)).result, expected.result, "a deep recursion");
    }
    if (machine_code_runs()) check(cache.statistics().native.entered > 0, "the recursion runs in machine code");
}

// Each of these reads a slot unset in some run. The entry keeps the read, and
// the run traps where tier 0 does.
NEURA_TEST(tier_unset, a_slot_some_run_reads_unset_stays_a_read_of_the_entry) {
    const std::vector<std::pair<std::string, std::string>> programs{
        {"the wrong arm reads the binding",
         goes(0, 1, "2 = constant:1:0") + branches(1, "slot:1:0", 3, 2) + goes(2, 3, "2 = constant:1:1 5 = constant:3:2") +
             branches(3, "slot:1:2", 4, 5) + returns(4, "slot:3:5") + returns(5, "constant:3:3")},
        {"two arms come to one block and one has the binding",
         goes(0, 1, "2 = constant:1:0") + branches(1, "slot:1:0", 6, 2) + goes(2, 3, "2 = constant:1:1 5 = constant:3:2") +
             branches(3, "slot:1:2", 5, 4) + returns(4, "slot:3:5") + returns(5, "constant:3:3") +
             goes(6, 3, "2 = constant:1:1")},
        {"the arm number is written over between the arm and the read",
         goes(0, 1, "2 = constant:1:0") + branches(1, "slot:1:0", 3, 2) + goes(2, 3, "2 = constant:1:1 5 = constant:3:2") +
             branches(3, "slot:1:1", 4, 6) + branches(4, "slot:1:2", 5, 7) + returns(5, "constant:3:3") +
             goes(6, 4, "2 = constant:1:1") + returns(7, "slot:3:5")},
        {"the arm number is a value the run computes",
         goes(0, 1, "2 = constant:1:0") + branches(1, "slot:1:0", 6, 2) + goes(2, 3, "2 = constant:1:1 5 = constant:3:2") +
             branches(3, "slot:1:2", 5, 4) + returns(4, "slot:3:5") + returns(5, "constant:3:3") + goes(6, 3, "2 = slot:1:1")},
        {"a branch tests a slot behind the wrong arm",
         goes(0, 1, "2 = constant:1:0") + branches(1, "slot:1:0", 3, 2) + goes(2, 3, "2 = constant:1:1 4 = constant:1:1 5 = constant:3:2") +
             branches(3, "slot:1:2", 4, 5) + branches(4, "slot:1:4", 5, 6) + returns(5, "constant:3:3") + returns(6, "slot:3:5")},
        {"a loop comes back with the arm of its last turn",
         goes(0, 1, "2 = constant:1:0 3 = constant:1:0") + branches(1, "slot:1:2", 2, 4) +
             branches(2, "slot:1:0", 3, 5) + goes(3, 1, "2 = constant:1:1") + returns(4, "slot:3:5") + returns(5, "constant:3:3")},
        // An exit reads its sources before it writes any slot.
        {"an exit copies a slot it also writes",
         goes(0, 1, "2 = constant:1:1 3 = constant:1:0") + goes(1, 2, "2 = constant:1:0 3 = slot:1:2") +
             branches(2, "slot:1:3", 4, 3) + branches(3, "slot:1:2", 5, 5) + returns(4, "constant:3:3") + returns(5, "slot:3:5")},
    };
    for (const auto& [label, blocks] : programs) {
        const auto image = assemble(blocks);
        const auto program = program_of(image, 1);
        const auto& entry = program->entries.front();
        // The branch above reads slot 4, and nobody gets to slot 5 without it.
        const auto slot = label.starts_with("a branch") ? 4U : 5U;
        check(has(entry.reads, slot) && !has(entry.unset, slot), label + ": the entry reads the slot");
        std::size_t traps = 0;
        run_everywhere(blocks, label, 1000, &traps);
        check(traps > 0, label + ": some choice traps at the slot");
    }
}

// The answer of a request takes the place of the constant the slot held.
NEURA_TEST(tier_unset, an_answer_in_a_deciding_slot_is_not_known) {
    for (const int failed : {2, 3}) {  // the block of the answer too, or another
        const auto blocks = goes(0, 1, "2 = constant:1:0") + asks(1, 2, 2, 2, 3, failed) + branches(2, "slot:1:2", 3, 4) +
                            returns(3, "constant:3:3") + returns(4, "slot:3:5");
        const auto program = program_of(assemble(blocks), 1);
        check(has(program->entries.front().reads, 5) && program->entries.front().unset.empty(),
              "with the failure at block " + std::to_string(failed) + ", the entry reads the slot behind the answer");
    }
}

// So does the result of a scheduler operation. This task is not cancelled, so
// every run goes on to the slot nothing wrote. The exit copies the constant, so
// that something reads it until there.
NEURA_TEST(tier_unset, a_scheduler_result_in_a_deciding_slot_is_not_known) {
    const auto blocks = goes(0, 1, "2 = constant:1:1") +
                        "  block 1 graph 0 selector 0 inputs [ ]\n"
                        "    exit scheduler task-cancelled target 0 arguments [ ] result 2 resume 2 assign [ 3 = slot:1:2 ]\n" +
                        branches(2, "slot:1:2", 4, 3) + returns(3, "constant:3:3") + returns(4, "slot:3:5");
    const auto program = program_of(assemble(blocks), 1);
    // The program goes on through the operation, so the read belongs to the
    // function's entry.
    check(program->entry_at(2) == nullptr, "the operation's resume block is no entry");
    const auto& entry = program->entries.front();
    check(has(entry.reads, 5) && entry.unset.empty(), "the entry reads the slot behind the result");
    std::size_t traps = 0;
    run_everywhere(blocks, "a scheduler result in a deciding slot", 1000, &traps);
    check_equal(std::to_string(traps), std::string("4"), "every choice traps at the slot");
}

// The second walk of NEURA_TIER3_VERIFY keeps the constants of every slot, also
// of those nothing reads, which the analysis drops: here it follows too many
// combinations, and says that it checked nothing.
NEURA_TEST(tier_unset, a_second_walk_that_gives_up_says_so) {
    for (const int choices : {2, 16}) {
        std::string blocks;
        for (int i = 0; i < choices; ++i) {
            const auto slot = std::to_string(8 + i);
            blocks += branches(i, "slot:1:1", i + 1, i + 1, slot + " = constant:1:0", slot + " = constant:1:1");
        }
        const int at = choices;
        blocks += goes(at, at + 1, "2 = constant:1:0") + branches(at + 1, "slot:1:0", at + 3, at + 2) +
                  goes(at + 2, at + 3, "2 = constant:1:1 5 = constant:3:2") + branches(at + 3, "slot:1:2", at + 5, at + 4) +
                  returns(at + 4, "slot:3:5") + returns(at + 5, "constant:3:3");
        const auto image = nvr::load(nvr::encode(decompiler::assemble(image_text(blocks, false, false, choices))));
        const auto program = program_of(image, 1);
        check_equal(text_of(program->entries.front().unset), std::string(" 5"), "the analysis follows either function");
        const bool gives_up = choices > 2;
        const auto found = nvm::tier2::check_unset_reads(image, *program, [](std::uint32_t, const nvr::Exit*) { return false; });
        check(!found.refuted && found.gave_up == gives_up, "the second walk, with " + std::to_string(choices) + " choices");
        using Check = Region::UnsetCheck;
        const auto expected = !nvm::tier3::verify_enabled() ? Check::None : gives_up ? Check::GaveUp : Check::Agreed;
        check(program->unset_check == expected, "the program holds what came of it, with " + std::to_string(choices) + " choices");
    }
}

// The program goes on behind a question of the task about itself with the
// answer and the exit's assignments written: neither is a read of the entry,
// which would keep the function out of native code for good.
NEURA_TEST(tier_unset, what_a_question_writes_is_no_read_of_the_entry) {
    const std::vector<std::pair<std::string, std::string>> programs{
        {"the answer decides", questions(0, "task-cancelled", 2, 1) + branches(1, "slot:1:2", 2, 3) + returns(2, "constant:3:3") +
                                   returns(3, "constant:3:2")},
        {"the answer is returned", questions(0, "task-deadline", 5, 1) + returns(1, "slot:3:5")},
        {"the exit assigns too", questions(0, "task-cancelled", 2, 1, "6 = constant:3:2") + returns(1, "slot:3:6")},
        {"a loop asks in each turn", goes(0, 1, "3 = constant:1:0") + questions(1, "task-cancelled", 2, 2, "4 = slot:1:3 3 = constant:1:1") +
                                         branches(2, "slot:1:2", 3, 4) + branches(3, "slot:1:4", 1, 4) + returns(4, "constant:3:3")},
    };
    for (const auto& [label, blocks] : programs) {
        const auto image = assemble(blocks);
        const auto program = program_of(image, 1);
        const auto& entry = program->entries.front();
        check_equal(text_of(entry.reads), std::string(), label + ": the reads of the function's entry");
        check_equal(text_of(entry.unset), std::string(), label + ": the slots that may be unset there");
        std::size_t traps = 0;
        std::uint64_t entered = 0;
        run_everywhere(blocks, label, 2000, &traps, &entered);
        check_equal(traps, std::size_t{0}, label + ": no run traps");
        if (machine_code_runs()) check(entered > 0, label + ": the program runs in machine code");
    }
}

// So with an operation on a channel, whose task may wait before it goes on.
// Nothing was received here: every run traps in the operation.
NEURA_TEST(tier_unset, what_a_channel_operation_writes_is_no_read_of_the_entry) {
    const auto blocks = questions(0, "take", 5, 1, "6 = constant:3:2") + branches(1, "slot:1:0", 2, 3) + returns(2, "slot:3:5") +
                        returns(3, "slot:3:6");
    const auto image = assemble(blocks);
    const auto program = program_of(image, 1);
    check_equal(text_of(program->entries.front().reads), std::string(" 0"), "the reads of the function's entry");
    check_equal(text_of(program->entries.front().unset), std::string(), "the slots that may be unset there");
    run_everywhere(blocks, "a take of nothing", 2000);
}

// A slot that a question does not write on every way to its reader is read
// unset by some run: the entry keeps the read, and the run traps as at tier 0.
NEURA_TEST(tier_unset, a_question_does_not_set_what_it_does_not_write) {
    const std::vector<std::pair<std::string, std::string>> programs{
        {"another slot is read", questions(0, "task-cancelled", 2, 1) + returns(1, "slot:3:5")},
        {"the slot behind the answer is read", questions(0, "task-cancelled", 4, 1) + returns(1, "slot:3:5")},
        {"the slot behind the answer of one arm is read",
         branches(0, "slot:1:0", 1, 1, "2 = constant:1:0", "2 = constant:1:1") +
             questions(1, "task-cancelled", 4, 2, "3 = constant:1:1") + branches(2, "slot:1:2", 3, 4) + returns(3, "constant:3:3") +
             returns(4, "slot:3:5")},
        {"one arm asks and the other does not", branches(0, "slot:1:0", 2, 1) + questions(1, "task-deadline", 5, 2) + returns(2, "slot:3:5")},
        {"one arm's question assigns", branches(0, "slot:1:0", 2, 1) + questions(1, "task-cancelled", 2, 2, "5 = constant:3:2") +
                                           returns(2, "slot:3:5")},
        {"the exit reads the slot it writes", questions(0, "task-cancelled", 2, 1, "5 = slot:3:5") + returns(1, "slot:3:5")},
        // The exit copies the slot, so that its old value counts until there.
        {"the answer takes the place of a known arm",
         goes(0, 1, "2 = constant:1:1") + questions(1, "task-cancelled", 2, 2, "3 = slot:1:2") + branches(2, "slot:1:2", 4, 3) +
             returns(3, "constant:3:3") + returns(4, "slot:3:5")},
    };
    for (const auto& [label, blocks] : programs) {
        const auto image = assemble(blocks);
        const auto program = program_of(image, 1);
        const auto& entry = program->entries.front();
        check(has(entry.reads, 5) && !has(entry.unset, 5), label + ": the entry reads the slot");
        std::size_t traps = 0;
        run_everywhere(blocks, label, 2000, &traps);
        check(traps > 0, label + ": some choice traps at the slot");
    }
}

// Every entry has the demand of the frames that arrive at its own block. The
// call's resume block here follows only the arm that has the binding, or both.
NEURA_TEST(tier_unset, an_entry_behind_a_call_has_its_own_reads) {
    const auto before = goes(0, 1, "2 = constant:1:0") + branches(1, "slot:1:0", 3, 2) +
                        goes(2, 3, "2 = constant:1:1 5 = constant:3:2");
    const auto both = before + calls(3, "constant:3:3", 6, 4) + branches(4, "slot:1:2", 6, 5) + returns(5, "slot:3:5") +
                      returns(6, "slot:3:6");
    const auto program = program_of(assemble(both), 1);
    const auto* resumed = program->entry_at(4);
    check(resumed != nullptr, "the call's resume block is an entry");
    check_equal(text_of(resumed->unset), std::string(" 5"), "the binding may be unset behind the call");
    run_everywhere(both, "a call before the arm is tested", 1000);

    const auto one = before + branches(3, "slot:1:2", 5, 4) + calls(4, "constant:3:3", 6, 6) + returns(5, "constant:3:3") +
                     returns(6, "slot:3:5");
    const auto behind = program_of(assemble(one), 1);
    const auto* arm = behind->entry_at(6);
    check(arm != nullptr, "the call's resume block is an entry");
    check_equal(text_of(arm->reads), std::string(" 5"), "every frame there has the binding, and the entry asks for it");
    check(arm->unset.empty(), "nothing is unset there");
    check_equal(text_of(behind->entries.front().unset), std::string(" 5"), "the function's entry does not have it");
    run_everywhere(one, "a call in the arm", 1000);

    // The resume block reads a slot nothing wrote; the function's entry
    // finds the read only behind the call, in the same program.
    const auto missing = before + calls(3, "constant:3:3", 6, 4) + returns(4, "slot:3:5");
    const auto refused = program_of(assemble(missing), 1);
    check(refused->entry_at(4)->unset.empty() && refused->entries.front().unset.empty(), "both entries read the slot");
    std::size_t traps = 0;
    run_everywhere(missing, "a read behind a call", 1000, &traps);
    check(traps > 0, "some choice traps behind the call");
}

// More combinations than the analysis follows: it proves nothing, and the
// entry asks for the slot as before.
NEURA_TEST(tier_unset, too_many_combinations_leave_the_reads_as_they_are) {
    for (const int choices : {3, 9}) {
        // Slot 2 says that no binding was made and slot 5 is read behind it.
        // Each choice doubles the combinations: the graph has one for either
        // value of a parameter it does not know, which a later test reads.
        std::string blocks = goes(0, 1, "2 = constant:1:0");
        int block = 1;
        for (int i = 0; i < choices; ++i, ++block) {
            const auto slot = std::to_string(8 + i);
            blocks += branches(block, "slot:1:0", block + 1, block + 1, slot + " = constant:1:0", slot + " = constant:1:1");
        }
        for (int i = 0; i < choices; ++i, ++block) blocks += branches(block, "slot:1:" + std::to_string(8 + i), block + 1, block + 1);
        blocks += branches(block, "slot:1:2", block + 2, block + 1) + returns(block + 1, "slot:3:5") + returns(block + 2, "constant:3:3");
        const auto image = nvr::load(nvr::encode(decompiler::assemble(image_text(blocks, false, false, choices))));
        const auto program = program_of(image, 1);
        const auto& entry = program->entries.front();
        check_equal(text_of(choices == 3 ? entry.unset : entry.reads), std::string(choices == 3 ? " 5" : " 0 5"),
                    std::to_string(choices) + " choices");
        check(choices == 3 || entry.unset.empty(), "nothing is proven for many choices");
    }
}

// Matches that follow each other: each binding is dead behind its own match, so
// the combinations of one do not multiply those of the next.
NEURA_TEST(tier_unset, a_match_that_is_over_adds_no_combinations) {
    constexpr int matches = 12;
    std::string blocks;
    std::vector<std::uint32_t> bindings;
    for (int i = 0; i < matches; ++i) {
        const int at = 5 * i;
        const auto binding = std::to_string(8 + i);
        bindings.push_back(8 + static_cast<std::uint32_t>(i));
        blocks += goes(at, at + 1, "2 = constant:1:0") + branches(at + 1, "slot:1:" + std::to_string(i % 2), at + 3, at + 2) +
                  goes(at + 2, at + 3, "2 = constant:1:1 " + binding + " = constant:1:" + std::to_string(i % 2)) +
                  branches(at + 3, "slot:1:2", at + 5, at + 4) + branches(at + 4, "slot:1:" + binding, at + 5, at + 5);
    }
    blocks += returns(5 * matches, "constant:3:3");
    const auto image = nvr::load(nvr::encode(decompiler::assemble(image_text(blocks, true, false, matches))));
    const auto program = program_of(image, 1);
    check_equal(text_of(program->entries.front().unset), text_of(bindings), "every binding may be unset at the entry");
}

// Random functions over constants, copies, calls, branches and, in one round of
// four, host requests (which nothing serves here: those are not run). A slot leaves
// the reads of an entry only if no run of any choice reads it unset, the
// independent check agrees, and every tier does what tier 0 does.
NEURA_TEST(tier_unset, random_functions_keep_every_read_some_run_makes_unset) {
    std::mt19937 random(20'611);
    const auto below = [&](int n) { return static_cast<int>(random() % static_cast<unsigned>(n)); };
    std::size_t dropped = 0, kept = 0, traps = 0, passed = 0, falsified = 0;
    std::uint64_t entered = 0;
    for (int round = 0; round < 400; ++round) {
        const int count = 5 + below(6);
        const auto word = [&] { return below(3) == 0 ? "slot:3:" + std::to_string(5 + below(3)) : "constant:3:" + std::to_string(2 + below(2)); };
        const auto assignments = [&] {
            std::string out;
            std::set<int> written;
            for (int i = below(4); i > 0; --i) {
                const int slot = 2 + below(6);
                if (!written.insert(slot).second) continue;
                if (!out.empty()) out += " ";
                out += std::to_string(slot) + " = ";
                if (slot >= 5) out += word();
                else if (below(6) == 0) out += "slot:1:" + std::to_string(below(5));
                else out += "constant:1:" + std::to_string(below(2));
            }
            return out;
        };
        const auto later = [&](int block) { return below(5) == 0 ? below(count) : std::min(count - 1, block + 1 + below(3)); };
        std::string blocks = goes(0, 1, "2 = constant:1:0 3 = constant:1:" + std::to_string(below(2)));
        for (int block = 1; block < count; ++block) {
            const int kind = block == count - 1 ? 9 : below(10);
            if (kind < 6) {
                blocks += branches(block, "slot:1:" + std::to_string(below(5)), later(block), later(block), assignments(), assignments());
            } else if (kind < 7) {
                blocks += goes(block, later(block), assignments());
            } else if (kind < 8) {
                if (round % 4 == 3) blocks += asks(block, below(2), 5 + below(3), later(block), 5 + below(3), later(block));
                else blocks += calls(block, word(), 5 + below(3), later(block));
            } else {
                blocks += returns(block, "slot:3:" + std::to_string(5 + below(3)));
            }
        }
        const auto label = "random function " + std::to_string(round);
        const auto image = assemble(blocks);
        auto program = program_of(image, 1);
        const auto seen = run_all_choices(image, *program);
        passed += seen.passed.size();
        for (const auto& entry : program->entries) {
            dropped += entry.unset.size();
            for (const auto slot : entry.unset) {
                check(!has(entry.reads, slot), label + ": a slot is in one list");
                check(!seen.refuted.contains({entry.block, slot}),
                      label + ": a run reads slot " + std::to_string(slot) + " unset after entry " + std::to_string(entry.block) + "\n" + blocks);
            }
        }
        const auto inside = [](std::uint32_t, const nvr::Exit*) { return false; };
        const auto agreed = nvm::tier2::check_unset_reads(image, *program, inside);
        check(!agreed.refuted && !agreed.gave_up, label + ": the independent check agrees");
        for (const auto& [block, slot] : seen.refuted) {
            const auto* entry = program->entry_at(block);
            check(has(entry->reads, slot), label + ": the entry keeps the read");
            ++kept;
            // The independent check finds the run when the entry is false.
            auto wrong = *program;
            for (auto& one : wrong.entries) {
                if (one.block == block) one.unset = {slot};
                else one.unset.clear();
            }
            const auto found = nvm::tier2::check_unset_reads(image, wrong, inside);
            check(found.refuted && found.entry == block && found.slot == slot, label + ": the independent check finds a planted slot");
            ++falsified;
        }
        if (round % 4 != 3) run_everywhere(blocks, label, 60, &traps, &entered);
    }
    check(dropped > 50 && kept > 50 && passed > dropped, "slots left the reads (" + std::to_string(dropped) + ") and stayed (" +
                                                             std::to_string(kept) + ")");
    check(traps > 20 && falsified == kept, "runs trap at an unset slot (" + std::to_string(traps) + ")");
    if (machine_code_runs()) check(entered > 100, "the functions run in machine code");
}

// The compiled form of match itself, with bindings the collector follows and
// with loops entered before any turn has bound a value.
NEURA_TEST(tier_unset, functions_that_match_with_bindings_enter_their_programs) {
    const auto image = build_program({backend_dir(environment) / "tier3" / "match-bindings.nra"});
    const auto expected = run_captured(image, limits_for(0, nullptr, 50'000'000));
    check(expected.result.completed, "tier 0 completes");
    if (nvm::tier_ceiling() < 2) return;
    for (const auto mode : {Tier3::Off, Tier3::Interp, Tier3::Native}) {
        nvm::TierCache cache(image, options_for(mode));
        for (int run = 0; run < 3; ++run) {
            const auto before = cache.statistics();
            const auto actual = run_captured(image, limits_for(2, &cache, 50'000'000));
            check_same_run(actual.result, expected.result, "match-bindings");
            check_equal(actual.output, expected.output, "match-bindings output");
            const auto after = cache.statistics();
            if (run < 2) continue;
            check_equal(after.region_counts.refused - before.region_counts.refused, std::uint64_t{0}, "refused regions");
            check_equal(after.native.refused - before.native.refused, std::uint64_t{0}, "refused native entries");
        }
        std::size_t unset = 0;
        for (std::uint32_t function = 0; function < image.functions.size(); ++function) {
            const auto resolved = cache.program(function, std::uint64_t{1} << 40);
            if (!resolved.region) continue;
            for (const auto slot : resolved.region->entries.front().reads) {
                check(slot < resolved.region->parameter_count, "function " + std::to_string(function) + " is entered with its parameters");
            }
            for (const auto& entry : resolved.region->entries) unset += entry.unset.size();
        }
        check(unset >= 4, "the matches leave bindings unset at entries");
    }
}

} // namespace neura::testing
