#include "nvm/local_scalar_turn.hpp"
#include "nvm/machine.hpp"
#include "nvm/owned_turn_mailboxes.hpp"

#include <fstream>
#include <iostream>
#include <iterator>
#include <latch>
#include <stdexcept>

namespace {
using namespace neura;
using Fragment = nvm::LocalScalarFragment;

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

struct Command {
    std::shared_ptr<const Fragment> fragment;
    Fragment::Arena arena;
    std::size_t credit = 1;
};

struct Expected {
    Command command;
    std::uint32_t function, site, exit, resume;
    std::array<std::optional<std::uint64_t>, Fragment::max_slots> before, words;
    bool poll;
};

struct Chain {
    Command command;
    std::array<Expected, 2> rows;
    std::array<std::optional<std::uint64_t>, Fragment::max_slots> final_words;
};

std::uint64_t bits_from(std::span<const std::int64_t> lanes) {
    require(lanes.size() <= 64, "unexpected scalar width");
    std::uint64_t bits = 0;
    for (std::size_t i = 0; i < lanes.size(); ++i) {
        require(lanes[i] == 0 || lanes[i] == 1, "reference scalar input/output was not binary");
        bits |= static_cast<std::uint64_t>(lanes[i]) << i;
    }
    return bits;
}

std::optional<Expected> capture(const nvr::Image& image, std::uint32_t function, std::uint32_t cursor,
        std::span<const std::int64_t> reference_inputs, std::span<const std::int64_t> reference_outputs) {
    const auto fragment = Fragment::verify(image, function, std::span(&cursor, 1));
    if (!fragment) return {};
    const auto& block = image.functions[function].blocks[cursor];
    const auto selector = nvr::selector_lanes(block.exits.size());
    const auto chosen = selector ? bits_from(reference_outputs.subspan(block.selector_start, selector)) : 0;
    if (chosen >= block.exits.size()) return {};
    const auto& exit = block.exits[chosen];
    if (exit.kind != nvr::ExitKind::Continue) return {};
    std::size_t lane = 0, count = 0;
    std::array<Fragment::Cell, Fragment::max_slots> cells{};
    std::array<std::optional<std::uint64_t>, Fragment::max_slots> words{};
    for (const auto& input : block.inputs) {
        const auto width = nvr::lane_count(image.types[input.type]);
        if (input.kind == nvr::ValueKind::Slot && !words[input.index]) {
            const auto bits = bits_from(reference_inputs.subspan(lane, width));
            words[input.index] = bits;
            cells[count++] = {input.index, bits};
        }
        lane += width;
    }
    const auto arena = fragment->capture(cursor, std::span(cells).first(count));
    if (!arena) return {};
    const auto before = words;
    for (const auto& assignment : exit.assignments) {
        const auto& value = assignment.value;
        auto& result = words[assignment.slot];
        if (value.kind == nvr::ValueKind::Slot) {
            if (!before[value.index]) return {};
            result = before[value.index];
        } else if (value.kind == nvr::ValueKind::Lanes) {
            result = bits_from(reference_outputs.subspan(value.index, nvr::lane_count(image.types[value.type])));
        } else {
            std::uint64_t bits = 0;
            const auto& payload = image.constants[value.index].payload;
            for (std::size_t i = 0; i < payload.size(); ++i) bits |= std::uint64_t{payload[i]} << (8 * i);
            result = bits;
        }
    }
    return Expected{{fragment, *arena}, function, cursor, static_cast<std::uint32_t>(chosen), exit.resume, before, words,
                    exit.poll};
}

std::optional<Chain> compose(const nvr::Image& image, const Expected& first, const Expected& second) {
    if (first.poll || first.site == first.resume || first.resume != second.site || first.function != second.function ||
        first.before == first.words) return {};
    const std::array cursors{first.site, second.site};
    const auto code = Fragment::verify(image, first.function, cursors);
    if (!code) return {};
    auto initial = first.before;
    auto final = first.words;
    for (std::size_t i = 0; i < initial.size(); ++i) {
        if (second.before[i]) {
            if (final[i] && final[i] != second.before[i]) return {};
            if (!final[i]) initial[i] = second.before[i];
        }
        if (second.words[i]) final[i] = second.words[i];
    }
    std::array<Fragment::Cell, Fragment::max_slots> cells{};
    std::size_t count = 0;
    for (std::size_t i = 0; i < initial.size(); ++i)
        if (initial[i]) cells[count++] = {static_cast<std::uint32_t>(i), *initial[i]};
    const auto arena = code->capture(first.site, std::span(cells).first(count));
    if (!arena) return {};
    return Chain{{code, *arena}, {first, second}, final};
}

// Source the complete scalar inputs from actual reference execution of
// ordinary compiler-produced task code, independently of the new executor.
struct ReferenceCases {
    std::array<Expected, 2> peers;
    Chain chain;
};

ReferenceCases ordinary_peers(const nvr::Image& image) {
    std::uint32_t function = nvr::absent, block = nvr::absent;
    std::array<std::optional<Expected>, 2> found;
    std::optional<Expected> immediately_before;
    std::optional<Chain> chain;
    nvm::RunLimits limits;
    limits.tier = 0;
    limits.jit = jit::Mode::Off;
    limits.task_quantum = 1;
    limits.block_observer = [&](auto f, auto b) { function = f; block = b; };
    nvm::Execution execution(image, std::span<const std::string>{}, limits);
    std::vector<std::int64_t> scratch;
    for (unsigned i = 0; i < 100'000; ++i) {
        nvm::Execution::GraphStep step;
        if (auto end = execution.begin_step(step)) {
            require(end->kind == nvm::Event::Kind::Completed && end->status == 0, "reference scope failed");
            break;
        }
        std::vector<std::int64_t> outputs(step.output_count);
        require(!nvm::evaluate_outputs(image.graphs[step.graph], step.inputs, scratch, outputs), "reference graph overflow");
        if (function != image.entry && (!chain || !found[1])) {
            auto candidate = capture(image, function, block, step.inputs, outputs);
            if (candidate && immediately_before && !chain) chain = compose(image, *immediately_before, *candidate);
            if (candidate && !found[1] && !candidate->poll && candidate->words != candidate->before &&
                (!found[0] || function != found[0]->function)) found[found[0] ? 1 : 0] = *candidate;
            immediately_before = std::move(candidate);
        } else immediately_before.reset();
        if (auto end = execution.finish_step(outputs)) {
            require(end->kind == nvm::Event::Kind::Completed && end->status == 0, "reference scope failed after graph");
            break;
        }
    }
    require(found[0] && found[1] && chain, "stock media lacks two verified bodies and an actual sequential write/branch");
    return {{*std::move(found[0]), *std::move(found[1])}, *std::move(chain)};
}

struct Work {
    Fragment::Outcome outcome;
    std::thread::id thread;
};

struct Hold {
    std::latch first_called{1}, second_called{1}, release_second{1};
    std::atomic_flag first_seen{}, second_seen{};
};

struct Runner {
    Hold* hold = nullptr; // test-only gate, never a runtime State or command borrow
    Work operator()(std::size_t lane, Command command) const noexcept {
        auto outcome = command.fragment->run(std::move(command.arena), command.credit);
        if (hold) {
            if (lane == 0) {
                if (!hold->first_seen.test_and_set()) hold->first_called.count_down();
            } else if (!hold->second_seen.test_and_set()) {
                hold->second_called.count_down();
                hold->release_second.wait();
            }
        }
        return {std::move(outcome), std::this_thread::get_id()};
    }
};
using Box = nvm::OwnedTurnMailboxes<Command, Work, Runner, 2>;

void matches(const Expected& expected, const Work& work) {
    const auto& r = work.outcome;
    require(r.stop == Fragment::Stop::Credit && r.attempts == 1 && r.rows[0].cursor == expected.site &&
            r.rows[0].exit == expected.exit && r.arena.cursor() == expected.resume &&
            work.thread != std::this_thread::get_id(), "actual detached interpreter selected a different ordinary exit");
    for (std::size_t i = 0; i < expected.words.size(); ++i)
        require(r.arena.cell(i) == expected.words[i], "actual detached slot differs from simultaneous oracle writes");
}

// Small independently checked shapes exercise atomic local writes,
// multiple changed cursors, and the report-only boundary/trap cases.
void check_local_continuation() {
    nvr::Image image;
    image.types = {{nvr::TypeKind::Unsigned, 1, 0}, {nvr::TypeKind::Object, 0, 0}};
    image.graphs.push_back({2, {{nvr::Activation::Identity, 0, {{0, 1}}}}, {2}});
    nvr::Function function;
    function.frame_types = {0, 0, 1};
    const auto block = [](std::uint32_t successor, bool poll) {
        nvr::Block result;
        result.inputs = {{nvr::ValueKind::Slot, 0, 0}, {nvr::ValueKind::Slot, 0, 1}};
        nvr::Exit exit;
        exit.resume = successor;
        exit.poll = poll;
        if (poll) exit.assignments = {{0, {nvr::ValueKind::Lanes, 0, 0}}};
        else exit.assignments = {{0, {nvr::ValueKind::Slot, 0, 1}}, {1, {nvr::ValueKind::Slot, 0, 0}}};
        result.exits.push_back(std::move(exit));
        return result;
    };
    function.blocks = {block(1, false), block(2, true), block(2, true)};
    image.functions.push_back(std::move(function));
    const std::array<std::uint32_t, 2> cursors{0, 1};
    const auto fragment = Fragment::verify(image, 0, cursors);
    require(fragment != nullptr, "valid two-block local program refused");
    const std::array<Fragment::Cell, 2> values{{{0, 1}, {1, 0}}};
    const auto arena = fragment->capture(0, values);
    require(arena.has_value(), "initialized scalar cells refused");
    const auto one = fragment->run(*arena, 1);
    require(one.stop == Fragment::Stop::Credit && one.attempts == 1 && one.arena.cursor() == 1 &&
            one.arena.cell(0) == 0 && one.arena.cell(1) == 1 && arena->cell(0) == 1 && arena->cell(1) == 0,
            "actual local assignments were not simultaneous or changed the source arena");
    const auto both = fragment->run(*arena, 2);
    require(both.stop == Fragment::Stop::Poll && both.attempts == 2 && both.arena.cursor() == 2 &&
            both.arena.cell(0) == 0 && both.arena.cell(1) == 1 &&
            both.rows[0].cursor == 0 && both.rows[1].cursor == 1,
            "second block did not use B-local state or report its exact poll");
    const auto managed = Fragment::Cell{2, 99};
    require(!fragment->capture(0, std::span(&managed, 1)), "capture accepted an opaque managed handle");
    const auto absent = fragment->capture(0, std::span(values).first(1));
    const auto uninitialized = fragment->run(*absent, 2);
    require(uninitialized.stop == Fragment::Stop::Uninitialized && uninitialized.arena.cursor() == 0 &&
            uninitialized.arena.cell(0) == 1 && !uninitialized.arena.cell(1),
            "uninitialized read partially advanced a local frame");

    const auto only_first = Fragment::verify(image, 0, std::span(cursors).first(1));
    const auto boundary = only_first->run(*only_first->capture(0, values), 2);
    require(boundary.stop == Fragment::Stop::Boundary && boundary.attempts == 1 && boundary.arena.cursor() == 1,
            "fragment crossed an undeclared boundary");
    image.graphs[0].nodes[0].bias = std::numeric_limits<std::int64_t>::max();
    const auto overflowing = Fragment::verify(image, 0, cursors);
    const auto overflow = overflowing->run(*overflowing->capture(0, values), 2);
    require(overflow.stop == Fragment::Stop::Overflow && overflow.rows[0].node == 0 &&
            overflow.arena.cursor() == 0 && overflow.arena.cell(0) == 1,
            "checked graph fault wrote a local cursor or scalar before stopping");
    image.functions[0].blocks[1].exits[0].kind = nvr::ExitKind::Scheduler;
    require(!Fragment::verify(image, 0, cursors), "verification accepted a scheduler operation");
}

void check_mailboxes(const std::array<Expected, 2>& cases) {
    Hold hold;
    Box box{Runner{&hold}};
    Box other{Runner{}};
    require(box.start() && other.start() && !box.start(), "fixed residents failed or started twice");
    const auto b = box.try_submit(1, {2, 1, 1}, cases[1].command);
    require(b.has_value(), "valid peer couldn't submit");
    hold.second_called.wait();
    const auto a = box.try_submit(0, {1, 1, 1}, cases[0].command);
    if (!a) {
        hold.release_second.count_down();
        require(false, "second busy lane blocked submission");
    }
    hold.first_called.wait();
    const auto first = a ? box.wait_take(*a) : std::nullopt;
    // Release the test gate before any assertion can unwind/resident joining.
    const bool peer_still_held = !box.try_take(*b);
    const bool duplicate_refused = !box.try_submit(0, {2, 1, 2}, cases[0].command);
    const auto foreign = other.try_submit(1, {2, 1, 1}, cases[1].command);
    const bool foreign_refused = foreign && !box.try_take(*foreign) && !box.cancel(*foreign);
    hold.release_second.count_down();
    require(first && first->result && peer_still_held && duplicate_refused && foreign_refused,
            "held unrelated lane blocked completion, double-booked a task, or accepted a foreign receipt");
    matches(cases[0], *first->result);
    const auto second = box.wait_take(*b);
    require(second && second->result && second->result->thread != first->result->thread, "peer did not return on its own resident");
    matches(cases[1], *second->result);
    require(!box.try_take(*b) && !box.cancel(*b), "retired slot could be used twice");
    const auto newer = box.try_submit(1, {2, 1, 2}, cases[1].command);
    require(newer && !box.try_take(*b) && !box.cancel(*b), "stale physical receipt touched a reused lane");
    const auto regenerated = box.wait_take(*newer);
    require(regenerated && regenerated->result && regenerated->result->thread == second->result->thread,
            "physical resident was not retained for the newer command");
    matches(cases[1], *regenerated->result);

    Hold held_close;
    Box closing{Runner{&held_close}};
    require(closing.start(), "stop fixture failed to start");
    const auto running = closing.try_submit(1, {2, 1, 1}, cases[1].command);
    require(running.has_value(), "stop fixture failed to submit");
    held_close.second_called.wait();
    const bool cancelled = closing.cancel(*running);
    const bool premature = closing.try_take(*running).has_value() || closing.cancel(*running) ||
        closing.try_submit(0, {2, 2, 1}, cases[1].command).has_value();
    closing.close_admission();
    const bool late = closing.try_submit(0, {3, 1, 1}, cases[0].command).has_value();
    std::jthread closer([&] { closing.close(); });
    held_close.release_second.count_down();
    const auto acknowledged = closing.wait_take(*running);
    closer.join();
    require(cancelled && !premature && !late && acknowledged && !acknowledged->result &&
            !closing.cancel(*running) && !closing.try_take(*running),
            "close/cancel leaked a running result or reused it before acknowledgment");
    Box partial{Runner{}};
    require(!partial.start(1) && !partial.start() && !partial.try_submit(0, {7, 1, 1}, cases[0].command),
            "partial startup did not stop the started resident and close admission");
}
} // namespace

int main(int argc, char** argv) try {
    require(argc == 2, "expected ordinary installed compiler NVR fixture");
    std::ifstream file(argv[1], std::ios::binary);
    const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(file), {}};
    const auto image = nvr::load(bytes);
    const auto reference = ordinary_peers(image);
    const auto& cases = reference.peers;
    check_mailboxes(cases);
    check_local_continuation();
    auto command = reference.chain.command;
    command.credit = 2;
    Box chain{Runner{}};
    require(chain.start(), "real decoded chain worker failed to start");
    const auto second_row = chain.try_submit(0, {7, 1, 1}, std::move(command));
    const auto receipt = second_row ? chain.wait_take(*second_row) : std::nullopt;
    require(receipt && receipt->result && receipt->result->thread != std::this_thread::get_id(),
            "two-real-block turn did not execute in the owning native lane");
    const auto& actual = receipt->result->outcome;
    const auto& oracle = reference.chain;
    require(actual.attempts == 2 && actual.arena.cursor() == oracle.rows[1].resume &&
            actual.stop == (oracle.rows[1].poll ? Fragment::Stop::Poll : Fragment::Stop::Credit) &&
            actual.rows[0].cursor == oracle.rows[0].site && actual.rows[0].exit == oracle.rows[0].exit &&
            actual.rows[1].cursor == oracle.rows[1].site && actual.rows[1].exit == oracle.rows[1].exit,
            "two-real-block turn changed the reference continuation, ordinal budget or stop reason");
    for (std::size_t i = 0; i < oracle.final_words.size(); ++i)
        require(actual.arena.cell(i) == oracle.final_words[i], "two-real-block turn changed an actual scalar write");
    for (const auto& test : cases) {
        const auto empty = test.command.fragment->capture(test.site, {});
        require(empty.has_value(), "could not capture an uninitialized debugger-independent arena");
        require(test.command.fragment->run(*empty, Fragment::max_credit + 1).stop == Fragment::Stop::Invalid,
                "over-credit fragment was admitted");
        auto invalid = image;
        const auto graph = invalid.functions[test.function].blocks[test.site].graph;
        invalid.graphs[graph].outputs.push_back(UINT32_MAX);
        require(!Fragment::verify(invalid, test.function, std::span(&test.site, 1)),
                "invalid graph topology entered the immutable fragment");
    }
    require(cases[0].command.fragment->run(cases[1].command.arena, 1).stop == Fragment::Stop::Invalid,
            "detached arena was reused under another code identity");
    std::cout << "real_numeric_function_bodies=2 owning_lanes=2 independent_held_completion=1 "
                 "duplicate_stale_foreign_refused=1 close_cancel_ack=1 partial_start_refusal=1 "
                 "verified_local_blocks=2 partial_writes_after_fault=0 effect_refused=1 "
              << "real_consecutive_blocks=2 ordinary_branch=" << oracle.rows[0].function << ':'
              << oracle.rows[0].site << "->" << oracle.rows[1].site << " stop="
              << (oracle.rows[1].poll ? "Poll" : "Credit") << '\n';
    return 0;
} catch (const std::exception& failure) {
    std::cerr << failure.what() << '\n';
    return 1;
}
