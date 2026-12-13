#pragma once

#include "nvm/providers.hpp"
#include "nvm/schedule.hpp"

namespace {
void check_cancellation(const nvr::Image& image, bool deadline, bool ready_first) {
    std::vector<std::uint8_t> modes(image.imports.size());
    std::optional<std::uint32_t> witness, monotonic;
    for (std::uint32_t i = 0; i != image.imports.size(); ++i) {
        const auto& entry = image.imports[i];
        if (entry.name == "neura.test.h1.root_witness" && entry.interface_version == 1) {
            witness = i;
            modes[i] = 2;
        } else if (entry.name == "neura.clock.monotonic" && entry.interface_version == 1) {
            monotonic = i;
        } else throw std::logic_error("cancel fixture gained an external effect");
    }
    need(witness && monotonic, "cancel fixture is missing its exact providers");

    nvm::RunLimits limits;
    limits.tier = 0;
    limits.jit = jit::Mode::Off;
    limits.max_heap_cells = 5000;
    limits.task_quantum = 17;
    limits.host_modes = &modes;
    limits.host_scope_tracking = true;
    const std::array<std::string, 2> args{deadline ? "deadline" : "explicit",
                                          ready_first ? "ready" : "cancelled"};
    nvm::Execution vm(image, args, limits);
    nvm::VirtualTaskClock clock;
    clock.wait_until(10);
    nvm::PendingRequests pending(clock, nvm::IoBackend::Poll);

    const auto next = [&] {
        auto event = vm.advance();
        for (std::size_t i = 0; i != 512 && event.kind == nvm::Event::Kind::Poll; ++i)
            event = vm.advance();
        return event;
    };
    if (deadline) {
        const auto now = next();
        need(now.kind == nvm::Event::Kind::HostRequest && !now.overlapping && !now.started &&
             now.task == 0 && now.request.import == *monotonic && now.request.arguments.empty() &&
             !now.request.callbacks, "scope deadline consulted a nonvirtual clock");
        vm.complete(nvm::HostCompletion::ok({static_cast<std::uint64_t>(clock.now()), {}, {}}));
    }

    struct Held {
        std::uint64_t sequence;
        std::shared_ptr<nvm::ExternalSignal> signal;
        std::weak_ptr<const bool> live_operation;
    };
    const auto park = [&](const nvm::Event& request, std::size_t bytes) {
        need(request.kind == nvm::Event::Kind::HostRequest && request.overlapping && !request.started &&
             request.request.import == *witness && request.request.arguments.empty() &&
             !request.request.callbacks, "unexpected cancellable request boundary");
        auto token = std::make_shared<const bool>(true);
        auto signal = std::make_shared<nvm::ExternalSignal>();
        Held held{request.request.sequence, signal, token};
        nvm::PendingOperation operation;
        operation.wait_source = nvm::ExternalWait{signal};
        operation.attempt = [bytes, token = std::move(token)](bool cancelled) {
            need(*token, "provider lost its own operation storage");
            if (cancelled) return nvm::HostCompletion::failed({nvm::host_error::cancelled, {}, {}});
            nvm::HostValue value;
            value.elements = {{0, std::string(bytes, 'q'), {}}, {}, {0, std::string("z"), {}}};
            return nvm::HostCompletion::ok(std::move(value));
        };
        pending.add(request.request.sequence, std::move(operation), true);
        return held;
    };

    const auto controller = next();
    need(controller.task == 0, "controller must park before its child uses the provider");
    auto gate = park(controller, 2);
    const auto child = next();
    need(child.task != 0 && child.request.sequence != controller.request.sequence,
         "ordinary child did not park an independent request");
    auto work = park(child, 3);
    const auto scope = vm.scoped_host_request_scope(child.task, work.sequence);
    need(scope != 0 && !vm.scoped_host_request_scope(child.task, gate.sequence) && pending.poll().empty(),
         "wrong provider sequence acquired the child scope");

    const auto waiting = next();
    constexpr std::int64_t expiry = 110;
    need(waiting.kind == nvm::Event::Kind::Waiting && waiting.timer == deadline &&
         (!deadline || waiting.deadline == expiry), "scope wait did not expose the exact deadline state");
    const auto release_gate = [&] {
        gate.signal->signal();
        const auto ready = pending.poll();
        need(ready.size() == 1 && ready.front().sequence == gate.sequence &&
             ready.front().completion.success && gate.live_operation.expired(),
             "controller gate did not retire its independent provider resource");
        vm.deliver(gate.sequence, ready.front().completion);
    };
    if (deadline) {
        clock.wait_until(expiry - 1);
        need(vm.advance_clock(clock.now()) == 0 && vm.scoped_host_request_scope(child.task, work.sequence) == scope,
             "scope expired before the exact virtual clock cut");
        clock.wait_until(expiry);
        need(vm.advance_clock(clock.now()) == 1 && vm.advance_clock(clock.now()) == 0,
             "deadline did not expire exactly once");
    } else {
        release_gate();
    }
    const auto cancelled = next();
    need(cancelled.kind == nvm::Event::Kind::Cancel && cancelled.sequence == work.sequence &&
         !vm.scoped_host_request_scope(child.task, work.sequence) && !work.live_operation.expired(),
         "cancel failed to revoke App permission while keeping the exact provider request outstanding");

    if (ready_first) work.signal->signal();
    pending.cancel(work.sequence);
    pending.cancel(work.sequence);
    const auto ready = pending.poll();
    need(ready.size() == 1 && ready.front().sequence == work.sequence &&
         ready.front().completion.success == ready_first &&
         (ready_first || ready.front().completion.value.bits == nvm::host_error::cancelled) &&
         work.live_operation.expired(),
         "VM cancellation mishandled already-ready result or physical completion cleanup");
    work.signal->signal();
    pending.cancel(work.sequence);
    need(pending.poll().empty(), "retired provider signal created a duplicate completion");

    // A real driver normally delivers this response promptly. Hold only its
    // copied bytes across the next authority turn to prove the as-yet
    // unclaimed parked frame is kept alive even after external cleanup.
    const auto before = vm.collections();
    if (deadline) {
        release_gate();
        need(vm.advance_clock(expiry + 1) == 0, "retired deadline appeared twice");
    }
    need(next().kind == nvm::Event::Kind::Waiting && vm.collections() > before &&
         !vm.scoped_host_request_scope(child.task, work.sequence),
         "no serial collection while cancellation response was detached");
    const auto cuts = vm.collections() - before;
    need(rejects_delivery(vm, gate.sequence, ready.front().completion),
         "stale controller receipt could be used by cancelled child");
    vm.deliver(work.sequence, ready.front().completion);
    const auto done = next();
    need(done.kind == nvm::Event::Kind::Completed && done.status == 0 && pending.empty() &&
         rejects_delivery(vm, work.sequence, ready.front().completion),
         "cancelled continuation did not restore its actual typed result or retire once");
    std::cout << "exact HostWait cancellation: " << args[0] << ' ' << args[1]
              << " cuts=" << cuts << " steps=" << vm.steps()
              << " collections=" << vm.collections() << " peak=" << vm.peak_heap_cells() << '\n';
}
} // namespace
