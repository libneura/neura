#include "driver.hpp"

#include <algorithm>
#include <optional>
#include <stdexcept>

namespace neura::nvm {

std::vector<std::uint8_t> host_modes_for(const nvr::Image& image, const Bindings& bindings) {
    std::vector<std::uint8_t> modes;
    if (!image.transferable_layouts) return modes;
    modes.reserve(bindings.services.size());
    for (const auto* service : bindings.services) {
        modes.push_back(service == nullptr || !service->overlapping() ? 0 : service->cancellable() ? 2 : 1);
    }
    return modes;
}

bool imports_background_work(const Bindings& bindings) {
    if (bindings.background_work) return *bindings.background_work;
    return std::any_of(bindings.services.begin(), bindings.services.end(),
                       [](const HostService* service) { return service && service->background(); });
}

Event drive(Execution& execution, const Bindings& bindings, TaskClock& clock, DriveHooks& hooks) {
    if (hooks.slice_steps == 0) throw std::invalid_argument("a driver slice needs a positive step count");
    PendingRequests pending(clock);
    for (const auto* service : bindings.services) {
        if (service) pending.add_background(service->background());
    }
    const auto deliver = [&](const Event& at, std::vector<PendingRequests::Done>& done) {
        for (auto& answer : done) {
            if (hooks.delivered) hooks.delivered(at.tick, answer.sequence, answer.cancelled, answer.completion);
            execution.deliver(answer.sequence, answer.completion);
        }
    };
    const auto read_clock = [&](const Event& at) -> std::size_t {
        const auto now = clock.now();
        const auto expired = execution.advance_clock(now);
        if (expired != 0 && hooks.clock_read) hooks.clock_read(at.tick, now);
        return expired;
    };
    for (;;) {
        // While background work is live, the run advances in slices and the
        // work runs between them. A slice ends at a block boundary and
        // changes no VM state, so the events below are those of advance().
        std::optional<Event> next;
        if (pending.background_live()) {
            next = execution.advance_slice(hooks.slice_steps);
            if (!next) {
                pending.service();
                continue;
            }
        } else {
            next = execution.advance();
        }
        const auto event = std::move(*next);
        switch (event.kind) {
        case Event::Kind::HostRequest: {
            if (!event.overlapping) {
                auto answer = hooks.serve(event);
                const auto& signature = bindings.services.at(event.request.import)->signature();
                pending.apply_service_selection(event.request, signature, answer);
                execution.complete(answer);
                break;
            }
            auto request = event.request;
            request.now = clock.now();
            auto& service = *bindings.services.at(request.import);
            const bool cancellable = service.cancellable();
            if (hooks.issued) hooks.issued(event, cancellable);
            pending.add(request.sequence, service.begin(request), cancellable);
            break;
        }
        case Event::Kind::Poll: {
            auto done = pending.poll();
            deliver(event, done);
            if (event.timer) read_clock(event);
            break;
        }
        case Event::Kind::Waiting: {
            if (pending.empty() && !event.timer) {
                throw std::logic_error("the run waits for a host request this driver never started");
            }
            for (;;) {
                auto deadline = event.timer ? std::optional(event.deadline) : std::nullopt;
                const auto end = execution.request_deadline();
                if (end != PendingOperation::no_deadline) {
                    if (clock.now() >= end) throw std::runtime_error("request deadline passed");
                    deadline = std::min(end, deadline.value_or(end));
                }
                auto done = pending.wait(deadline);
                deliver(event, done);
                const auto expired = event.timer ? read_clock(event) : 0;
                if (!done.empty() || expired != 0) break;
            }
            break;
        }
        case Event::Kind::Cancel:
            pending.cancel(event.sequence);
            break;
        case Event::Kind::Completed:
        case Event::Kind::Trapped:
            return event;
        }
    }
}

} // namespace neura::nvm
