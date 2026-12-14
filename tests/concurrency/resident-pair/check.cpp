#include "nvm/resident_pair_mailbox.hpp"
#include "nvm/machine.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <span>
#include <iostream>
#include <iterator>
#include <stdexcept>

namespace {
using namespace neura;
void require(bool result, const char* message) {
    if (!result) throw std::runtime_error(message);
}

// Obtain numeric input bytes from actual ordinary reference execution, not
// a guessed or constructed set of wires. Each packet replays the very same
// compiler-emitted checked graph on its own strictly leased slot.
std::array<std::vector<std::int64_t>, 2> captured_operands(
        const nvr::Image& image, std::array<std::uint32_t, 2> wanted) {
    std::array<std::optional<std::vector<std::int64_t>>, 2> seen;
    nvm::RunLimits limits;
    limits.tier = 0;
    limits.jit = jit::Mode::Off;
    limits.task_quantum = 1;
    nvm::Execution execution(image, std::span<const std::string>{}, limits);
    std::vector<std::int64_t> scratch;
    for (unsigned step = 0; step < 100'000; ++step) {
        nvm::Execution::GraphStep current;
        if (auto end = execution.begin_step(current)) {
            require(end->kind == nvm::Event::Kind::Completed, "resident input oracle trapped or asked for a provider");
            break;
        }
        const auto& graph = image.graphs[current.graph];
        for (unsigned i = 0; i < wanted.size(); ++i) {
            if (!seen[i] && wanted[i] == current.graph)
                seen[i] = std::vector<std::int64_t>(current.inputs.begin(), current.inputs.end());
        }
        std::vector<std::int64_t> outputs(current.output_count);
        require(!nvm::evaluate_outputs(graph, current.inputs, scratch, outputs),
                "ordinary source arithmetic oracle overflowed");
        if (const auto end = execution.finish_step(outputs)) {
            require(end->kind == nvm::Event::Kind::Completed, "real reference inputs did not reach normal completion");
            break;
        }
    }
    require(seen[0] && seen[1] && !seen[0]->empty() && !seen[1]->empty(),
            "unmodified ordinary run did not reach both actual numeric graphs");
    return {std::move(*seen[0]), std::move(*seen[1])};
}

void verified_mailboxes(const nvr::Image& image, const nvm::ResidentTurnPlan& first,
                        const nvm::ResidentTurnPlan& second, nvm::ResidentTurnIdentity a,
                        nvm::ResidentTurnIdentity b) {
    const auto input = captured_operands(image, {first.graph(), second.graph()});
    const std::array graphs{&image.graphs[first.graph()], &image.graphs[second.graph()]};
    const auto initialize = [&](unsigned i) {
        auto wires = input[i];
        wires.resize(std::size_t{graphs[i]->input_lanes} + graphs[i]->nodes.size());
        return wires;
    };
    std::array expected{initialize(0), initialize(1)};
    for (unsigned i = 0; i < graphs.size(); ++i)
        require(!nvm::evaluate_graph(*graphs[i], expected[i]), "real captured graph case overflowed unexpectedly");

    nvm::ParallelWorkers coordinator(2, 2, nvm::ParallelWorkers::Ownership::StrictClaims);
    const auto ta = coordinator.submit(a.task), tb = coordinator.submit(b.task);
    auto ca = coordinator.try_take_claim(0), cb = coordinator.try_take_claim(1);
    require(ta && tb && ca && cb && ca->task() == *ta && cb->task() == *tb,
            "test failed to claim the two independent prepared numeric tasks");
    nvm::ResidentPairMailbox pair(coordinator);
    require(pair.start(), "native pair mailbox failed to start both residents");
    std::array working{initialize(0), initialize(1)};
    std::array packets{
        nvm::ResidentPairMailbox::Packet{a, *ca, graphs[0], working[0]},
        nvm::ResidentPairMailbox::Packet{b, *cb, graphs[1], working[1]},
    };
    auto aliases = packets;
    std::vector<std::int64_t> shared(std::max(working[0].size(), working[1].size()));
    aliases[0].wires = std::span(shared).first(working[0].size());
    aliases[1].wires = std::span(shared).first(working[1].size());
    require(!pair.publish(aliases), "two-worker publication admitted aliasing output scratch");

    unsigned actual_pairs = 0;
    std::array<std::thread::id, 2> threads;
    for (unsigned wave = 0; wave < 8; ++wave) {
        for (unsigned i = 0; i < packets.size(); ++i) {
            std::ranges::copy(input[i], working[i].begin());
            packets[i].identity.root_generation = 1 + 2 * wave + i;
        }
        if (wave) {
            const auto old = *ca;
            require(coordinator.yield_global(0, old), "could not release the first native tenure");
            ca = coordinator.try_take_claim(0);
            require(ca && ca->immediately_after(old) && !pair.publish(packets),
                    "mailbox admitted a stale strict worker after reacquisition");
            packets[0].claim = *ca;
            ++packets[0].identity.claim_generation;
        }
        const auto batch = pair.publish(packets);
        require(batch && !pair.publish(packets) && !pair.drain({batch->generation - 1}),
                "mailbox accepted duplicate work or obsolete batch completion");
        if (wave == 7) pair.stop(); // Stop during a real submitted pair, preserving its drain.
        const auto result = pair.drain(*batch);
        require(result && result->both_entered_checked_graph && !pair.drain(*batch),
                "two residents did not both enter actual checked graph work, or duplicate drain succeeded");
        for (unsigned i = 0; i < packets.size(); ++i) {
            const auto& receipt = result->receipts[i];
            require(receipt.identity == packets[i].identity && receipt.claim == packets[i].claim &&
                    receipt.status == nvm::ResidentPairMailbox::Status::Evaluated && !receipt.failing_node &&
                    receipt.thread != std::this_thread::get_id() && working[i] == expected[i],
                    "real parallel graph wires, receipt or owner disagreed with the ordinary reference");
            if (wave == 0) threads[i] = receipt.thread;
            else require(threads[i] == receipt.thread, "mailbox silently replaced a resident worker");
        }
        ++actual_pairs;
    }
    require(!pair.publish(packets) && coordinator.complete_claim(0, *ca) && coordinator.complete_claim(1, *cb),
            "stopped mailbox accepted new work or lost strict completion ownership");
    std::cout << "actual_reference_input_pairs=" << actual_pairs
              << " graph_first_node_overlap=" << actual_pairs
              << " distinct_reused_native_threads=2 stale_claim_refusals=" << actual_pairs - 1 << '\n';
}
}

int main(int argc, char** argv) {
    try {
        require(argc == 2, "require the actual compiler-built resident scope fixture");
        std::ifstream source(argv[1], std::ios::binary);
        const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(source)), {});
        const auto image = nvr::load(bytes);
        const nvr::TypeSystem types(image);

        unsigned poll_or_trap = 0, valid_next = 0, unsupported_effects = 0;
        std::optional<nvm::ResidentTurnPlan> first, second;
        for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
            const auto& fn = image.functions[f];
            for (std::uint32_t block = 0; block < fn.blocks.size(); ++block) {
                const auto plan = nvm::ResidentTurnPlan::inspect(image, types, f, block);
                const auto& actual = fn.blocks[block];
                for (const auto& exit : actual.exits) {
                    if (exit.kind == nvr::ExitKind::Scheduler || exit.kind == nvr::ExitKind::State) {
                        require(!plan, "shared operation admitted to detached worker graph");
                        ++unsupported_effects;
                    }
                }
                if (!plan || plan->shape() != nvm::ResidentTurnPlan::ExitShape::PollOrTrap) continue;
                ++poll_or_trap;
                require(plan->guarantees_yield_if_successful(0, 1) &&
                        !plan->guarantees_yield_if_successful(0, 2) &&
                        plan->guarantees_yield_if_successful(1, 2) &&
                        !plan->guarantees_yield_if_successful(2, 2) &&
                        !plan->guarantees_yield_if_successful(0, 0),
                        "native admission mistook a continuing poll for a guaranteed turn boundary");
                for (const auto& exit : actual.exits) {
                    if (exit.kind != nvr::ExitKind::Continue) continue;
                    auto next = nvm::ResidentTurnPlan::inspect(image, types, f, exit.resume);
                    if (!next) continue;
                    ++valid_next;
                    first = plan;
                    second = next;
                }
            }
        }
        require(first && second && poll_or_trap && valid_next && unsupported_effects,
                "unmodified compiler output contained no genuine numeric poll boundary and numeric next block");
        const nvm::ResidentTurnIdentity a{17, 10, 41, 7, 1, first->function(), first->cursor(), 2};
        const nvm::ResidentTurnIdentity b{21, 11, 45, 8, 2, second->function(), second->cursor(), 3};
        auto reserve = nvm::ResidentPairRetirement::admit(a, b, 18, 200, 2, 2);
        require(reserve && !nvm::ResidentPairRetirement::admit(a, b, 18, 200, 1, 2) &&
                !nvm::ResidentPairRetirement::admit(a, b, 18, 200, 2, 1) &&
                !nvm::ResidentPairRetirement::admit(a, a, 18, 200, 2, 2),
                "full independent turn budgets were not required up front");
        auto late = b;
        ++late.claim_generation;
        auto wrong_frame = b;
        ++wrong_frame.frame_depth;
        auto expired_root = b;
        ++expired_root.root_generation;
        const auto refuse = [&](const auto& invalid) {
            auto fresh = nvm::ResidentPairRetirement::admit(a, b, 18, 200, 2, 2);
            require(fresh && !invalid(*fresh) && !fresh->settle_peer(a, b, 18, 201, b.task, true, false),
                    "refused pair retained a second use of its credit");
        };
        refuse([&](auto& pair) { return pair.settle_peer(a, b, 18, 200, b.task, true, false); });
        refuse([&](auto& pair) { return pair.settle_peer(a, b, 18, 201, b.task, false, false); });
        refuse([&](auto& pair) { return pair.settle_peer(a, b, 18, 201, b.task, true, true); });
        refuse([&](auto& pair) { return pair.settle_peer(a, b, 18, 201, a.task, true, false); });
        refuse([&](auto& pair) { return pair.settle_peer(a, late, 18, 201, b.task, true, false); });
        refuse([&](auto& pair) { return pair.settle_peer(a, wrong_frame, 18, 201, b.task, true, false); });
        refuse([&](auto& pair) { return pair.settle_peer(a, expired_root, 18, 201, b.task, true, false); });
        auto transferred = std::move(*reserve);
        require(!reserve->settle_peer(a, b, 18, 201, b.task, true, false) &&
                transferred.settle_peer(a, b, 18, 201, b.task, true, false) &&
                !transferred.settle_peer(a, b, 18, 201, b.task, true, false),
                "move-only receipt accepted duplicate authority settlement");
        auto revoked = nvm::ResidentPairRetirement::admit(a, b, 18, 200, 2, 2);
        revoked->revoke();
        require(!revoked->settle_peer(a, b, 18, 201, b.task, true, false),
                "revoked peer allowed a late result to spend credit");
        verified_mailboxes(image, *first, *second, a, b);
        std::cout << "verified_compiler_poll_or_trap=" << poll_or_trap
                  << " numeric_successors=" << valid_next
                  << " refused_authority_effect_boundaries=" << unsupported_effects << '\n';
        return 0;
    } catch (const std::exception& failure) {
        std::cerr << failure.what() << '\n';
        return 1;
    }
}
