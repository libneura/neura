#include "server/request_dispatcher.hpp"

#include "nvm/machine.hpp"
#include "nvr/format.hpp"

#include <atomic>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace {
using namespace neura;

void check(bool success, const char* message) {
    if (!success) throw std::runtime_error(message);
}

// Two executions of this same verified image both suspend at request
// sequence zero. Only execution identity distinguishes the completions.
nvr::Image request_image() {
    using namespace nvr;
    Image image;
    image.types = {{TypeKind::Void}, {TypeKind::Signed, 32}, {TypeKind::Text},
                   {TypeKind::Array, 0, 2}, {TypeKind::Unsigned, 32}};
    image.graphs = {Graph{}};
    image.imports = {{"neura.test.answer", 1, {}, 1, 4}};
    Exit host;
    host.kind = ExitKind::Host;
    host.target = 0;
    host.result_slot = 1;
    host.resume = 1;
    host.error_slot = 2;
    host.error_resume = 2;
    Exit result;
    result.kind = ExitKind::Return;
    result.arguments = {{ValueKind::Slot, 1, 1}};
    Exit trap;
    trap.kind = ExitKind::Trap;
    trap.reason = 3;
    Function entry;
    entry.parameter_count = 1;
    entry.result_type = 1;
    entry.frame_types = {3, 1, 4};
    entry.blocks.resize(3);
    entry.blocks[0].exits = {host};
    entry.blocks[1].exits = {result};
    entry.blocks[2].exits = {trap};
    image.functions = {entry};
    image.entry = 0;
    return load(encode(image));
}

void independent_executions() {
    using Dispatch = server::RequestDispatcher<nvm::Execution>;
    using Step = Dispatch::Step;
    const auto image = request_image();
    const auto make = [&] { return std::make_unique<nvm::Execution>(image, std::vector<std::string>{}); };
    constexpr auto queued = static_cast<std::size_t>(nvm::RetainedResource::QueuedWork);
    nvm::ResourceAmounts limit{};
    limit[queued] = 2;
    nvm::ResourceBudget budget(limit);
    Dispatch dispatcher(2, budget);
    Dispatch other(1, budget);
    auto first = make(), second = make(), third = make();
    const auto a = dispatcher.admit(first);
    const auto b = dispatcher.admit(second);
    check(a && b && a != b && !first && !second, "admission did not transfer ownership");
    check(!other.admit(third) && third, "sibling exceeded shared budget");
    Dispatch::Ticket ta{}, tb{};
    const auto suspend = [&](nvm::Execution& execution, Dispatch::Ticket ticket, bool cancelled) {
        const auto event = execution.advance();
        check(!cancelled && event.kind == nvm::Event::Kind::HostRequest && event.request.sequence == 0,
              "expected first request");
        (ticket.id == a ? ta : tb) = ticket;
        return Step::Park;
    };
    check(dispatcher.run_one(suspend) && dispatcher.run_one(suspend) && !dispatcher.run_one(suspend),
          "parked execution consumed a worker");
    check(dispatcher.active() == 2 && budget.snapshot().retained[queued] == 2, "parked execution lost its reservation");
    check(dispatcher.notify(tb) && !dispatcher.notify(tb) && dispatcher.notify(ta), "duplicate or lost wake");
    int done = 0;
    const auto answer = [&](nvm::Execution& execution, Dispatch::Ticket ticket, bool cancelled) {
        const bool is_b = done++ == 0;
        check(!cancelled && ticket.id == (is_b ? b : a), "wrong execution resumed");
        const auto value = is_b ? 42u : 17u;
        execution.complete(nvm::HostCompletion::ok({value, {}, {}}));
        const auto event = execution.advance();
        check(event.kind == nvm::Event::Kind::Completed && event.status == static_cast<int>(value),
              "completion reached the wrong execution");
        return Step::Finish;
    };
    check(dispatcher.run_one(answer) && dispatcher.run_one(answer) && !dispatcher.run_one(answer), "duplicate run");
    check(budget.snapshot().retained[queued] == 0, "finished execution still charged");
    const auto c = dispatcher.admit(third);
    check(c && dispatcher.run_one(suspend), "released slot not reusable");
    check(!dispatcher.notify(ta) && !dispatcher.cancel(a) && !other.notify(tb), "stale or foreign wake accepted");
    check(dispatcher.cancel(c) && !dispatcher.cancel(c), "parked cancellation lost or repeated");
    dispatcher.drain();
    auto extra = make();
    check(!dispatcher.admit(extra) && extra, "admitted while draining");
    check(dispatcher.run_one([&](auto&, auto ticket, bool cancelled) {
        check(ticket.id == c && cancelled, "cancelled the wrong request");
        return Step::Finish;
    }), "cancelled request remained parked");
    check(!dispatcher.active() && !dispatcher.notify(tb) && !dispatcher.run_one(suspend), "retired execution resumed");
    check(budget.snapshot().retained[queued] == 0 && budget.snapshot().reserved[queued] == 0, "budget leak");
}

void yield_and_failure() {
    using Dispatch = server::RequestDispatcher<int>;
    using Step = Dispatch::Step;
    nvm::ResourceBudget budget(nvm::ResourceBudget::unlimited());
    Dispatch dispatcher(2, budget);
    auto first = std::make_unique<int>(1), second = std::make_unique<int>(2);
    const auto id = dispatcher.admit(first);
    check(id && dispatcher.admit(second), "could not admit both requests");
    check(dispatcher.run_one([](int& value, auto, bool) {
        check(value == 1, "wrong first admission");
        return Step::Yield;
    }), "no first turn");
    struct Failure {};
    try {
        dispatcher.run_one([](int& value, auto, bool) -> Step {
            check(value == 2, "yielding execution overtook its peer");
            throw Failure{};
        });
        throw std::runtime_error("dispatcher swallowed worker failure");
    } catch (Failure&) {
        check(dispatcher.active() == 1, "failed execution not retired");
    }
    check(dispatcher.run_one([&](int& value, auto ticket, bool) {
        check(ticket.id == id && value == 1, "peer state lost after failure");
        return Step::Finish;
    }), "peer lost after failure");
    check(budget.snapshot().retained == nvm::ResourceAmounts{}, "retained credits after failure");
}

void notification_during_handoff() {
    using Dispatch = server::RequestDispatcher<int>;
    using Step = Dispatch::Step;
    Dispatch dispatcher(1, nvm::ResourceBudget(nvm::ResourceBudget::unlimited()));
    auto context = std::make_unique<int>(0);
    auto id = dispatcher.admit(context);
    auto refused = std::make_unique<int>(0);
    check(id && !dispatcher.admit(refused) && refused, "capacity overshoot");
    Dispatch::Ticket old{};
    check(dispatcher.run_one([&](int& value, auto ticket, bool) {
        old = ticket;
        std::atomic<int> wakes{0};
        std::atomic<int> owners{0};
        std::vector<std::jthread> workers;
        for (int i = 0; i < 8; ++i) {
            workers.emplace_back([&] {
                if (dispatcher.notify(ticket)) ++wakes;
                if (dispatcher.run_one([](auto&, auto, bool) { return Step::Finish; })) ++owners;
            });
        }
        workers.clear();
        check(wakes == 1 && owners == 0, "wake lost or a second worker took ownership");
        ++value;
        return Step::Park;
    }), "initial slice lost");
    check(dispatcher.run_one([&](int& value, auto, bool cancelled) {
        check(value == 1 && !cancelled && !dispatcher.notify(old), "prior turn woke a later wait");
        check(dispatcher.cancel(id), "cancellation during ownership lost");
        return Step::Park;
    }), "early notification lost");
    check(dispatcher.run_one([](int&, auto, bool cancelled) {
        check(cancelled, "cancellation did not survive handoff");
        return Step::Finish;
    }), "cancellation did not wake the parked context");
}

} // namespace

int main() {
    try {
        independent_executions();
        yield_and_failure();
        notification_during_handoff();
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << "\n";
        return 1;
    }
    std::cout << "request dispatcher checks passed\n";
}
