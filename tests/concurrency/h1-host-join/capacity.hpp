// Actual configured external waits, at most one published readiness per
// host turn. No fixture thread receives managed handles or frame pointers.
#pragma once

#include <array>
#include <functional>
#include <string_view>

namespace {

void check_capacity(nvm::Execution& vm) {
    constexpr std::size_t first_wave = 5, total = 6;
    struct Request {
        std::uint64_t task = 0, scope = 0;
        std::shared_ptr<nvm::ExternalSignal> ready;
    };
    std::array<Request, total> requests{};
    nvm::SteadyTaskClock clock;
    nvm::PendingRequests pending(clock, nvm::IoBackend::Poll);
    const auto next = [&] {
        auto event = vm.advance();
        for (std::size_t i = 0; i < 256 && event.kind == nvm::Event::Kind::Poll; ++i) {
            need(pending.poll().empty(), "unknown pending wait became ready");
            event = vm.advance();
        }
        return event;
    };
    const auto start = [&](std::size_t i, nvm::Event event) {
        need(event.kind == nvm::Event::Kind::HostRequest && event.overlapping && !event.started &&
             event.task != 0 && event.request.sequence == i && event.request.import == 0 &&
             !event.request.callbacks && event.request.arguments.empty(),
             "expected the next genuine copied provider request");
        const auto scope = vm.scoped_host_request_scope(event.task, i);
        need(scope != 0 && !vm.scoped_host_request_scope(0, i), "ordinary route scope was not actionable");
        auto signal = std::make_shared<nvm::ExternalSignal>();
        requests[i] = {event.task, scope, signal};
        nvm::PendingOperation operation;
        operation.wait_source = nvm::ExternalWait{signal};
        operation.attempt = [i](bool cancel) {
            need(!cancel, "unexpected capability for cancellable provider");
            nvm::HostValue value, empty_list;
            value.elements.push_back({0, std::string(i + 1, 'A'), {}});
            value.elements.push_back(std::move(empty_list));
            value.elements.push_back({0, std::string("z"), {}});
            return nvm::HostCompletion::ok(std::move(value));
        };
        pending.add(i, std::move(operation), false);
        need(pending.poll().empty(), "new provider completed before its readiness");
    };
    const auto finish = [&](std::size_t i) {
        const auto& owned = requests[i];
        need(vm.scoped_host_request_scope(owned.task, i) == owned.scope,
             "different ordinary response consumed the ready request's scope");
        for (std::size_t wrong = 0; wrong < requests.size(); ++wrong) {
            if (wrong != i && requests[wrong].task)
                need(!vm.scoped_host_request_scope(requests[wrong].task, i), "other task borrowed exact sequence");
        }
        owned.ready->signal();
        auto done = pending.poll();
        need(done.size() == 1 && done.front().sequence == i, "provider owner order was not observed");
        vm.deliver(i, done.front().completion);
        need(!vm.scoped_host_request_scope(owned.task, i) &&
             rejects_delivery(vm, i, done.front().completion), "retired sequence was delivered twice");
        std::cout << ' ' << i;
    };

    for (std::size_t i = 0; i != first_wave; ++i) start(i, next());
    const auto first_before = vm.collections();
    need(next().kind == nvm::Event::Kind::Waiting && vm.collections() > first_before,
         "four registered packets and canonical fallback did not overlap with real GC");
    const auto first_collections = vm.collections() - first_before;

    std::cout << "exact provider order:";
    for (std::size_t i = first_wave; i-- > 0;) finish(i);
    need(pending.empty(), "first wave retained a stale provider");
    start(first_wave, next());
    const auto second_before = vm.collections();
    need(next().kind == nvm::Event::Kind::Waiting && vm.collections() > second_before,
         "reused packet slot did not overlap with real GC");
    const auto second_collections = vm.collections() - second_before;
    for (std::size_t i = 0; i < first_wave; ++i) {
        need(rejects_delivery(vm, i, nvm::HostCompletion::ok()) &&
             vm.scoped_host_request_scope(requests[first_wave].task, first_wave) != 0,
             "a stale response could change the reused slot's pending identity");
    }
    finish(first_wave);
    const auto done = next();
    need(done.kind == nvm::Event::Kind::Completed && done.status == 0 && pending.empty(),
         "a distinct frame-owned seed may have changed across collection or completion");
    std::cout << "; cuts=" << first_collections << ',' << second_collections
              << " steps=" << vm.steps() << " collections=" << vm.collections()
              << " peak=" << vm.peak_heap_cells() << '\n';
}
} // namespace
