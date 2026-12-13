#pragma once

#include "nvm/driver.hpp"
#include "server/request_dispatcher.hpp"

#include <functional>
#include <map>
#include <span>
#include <variant>

namespace neura::server {

// A provider may retain this token in external work, but not any pointer
// into the VM. Readiness and the dispatcher wake are coalescing hints.
class RequestReadiness {
public:
    void signal() {
        signal_->signal();
        std::shared_ptr<const std::function<void()>> resume;
        {
            const std::lock_guard lock(mutex_);
            resume = resume_;
        }
        if (resume) (*resume)();
    }

private:
    friend class RequestExecution;
    void arm(std::function<void()> resume) {
        auto target = resume ? std::make_shared<const std::function<void()>>(std::move(resume)) : nullptr;
        const std::lock_guard lock(mutex_);
        resume_ = std::move(target);
    }

    const std::shared_ptr<nvm::ExternalSignal> signal_ = std::make_shared<nvm::ExternalSignal>();
    std::mutex mutex_;
    std::shared_ptr<const std::function<void()>> resume_;
};

// Explicit opt-in providers: calling a normal HostService::begin could
// fall through to blocking invoke(). This adapter never calls either one.
// begin_async and attempt must not block. Each operation owns its resources,
// honors attempt(true), and releases/detaches physical work safely.
class AsyncRequestService : public nvm::HostService {
public:
    using Started = std::variant<nvm::HostCompletion, nvm::PendingOperation>;

    virtual Started begin_async(const nvm::HostRequest& request, std::shared_ptr<RequestReadiness> readiness) = 0;

private:
    nvm::HostCompletion invoke(const nvm::HostRequest&) final {
        throw std::logic_error("request provider needs an asynchronous driver");
    }
};

// Experimental named-provider profile: verified reference-tier images
// with optional scoped tasks. No timers/background work/recording.
// Image metadata may be shared; every execution and provider is owned here.
class RequestExecution {
public:
    using Dispatch = RequestDispatcher<RequestExecution>;
    using Services = std::vector<std::unique_ptr<AsyncRequestService>>;
    // No event denotes logical cancellation, not physical provider rollback.
    using Done = std::function<void(std::optional<nvm::Event>)>;

    struct Limits {
        std::uint64_t steps_per_turn;
        std::uint64_t max_steps;
        std::uint64_t max_heap_cells;
        std::uint64_t max_pending = 8;
        std::uint64_t max_tasks = 65'536;
        std::uint64_t max_queued_messages = 1'048'576;
    };

    RequestExecution(std::shared_ptr<const nvr::Image> image, std::span<const std::string> arguments,
                     Services services, Limits limits, Done done,
                     std::unique_ptr<nvm::TaskDumpRequest> dumps = {})
        : image_(std::move(image)), services_(std::move(services)), limits_(limits), done_(std::move(done)),
          dumps_(std::move(dumps)), modes_(image_ ? image_->imports.size() : 0, 2),
          vm_(checked_image(), arguments, vm_limits()), pending_(clock_, nvm::IoBackend::Poll) {
        nvm::HostRegistry registry;
        for (const auto& service : services_) {
            if (!service || service->background()) throw std::invalid_argument("invalid async request provider");
            registry.add(*service);
        }
        for (auto* service : nvm::bind(*image_, registry).services)
            imports_.push_back(static_cast<AsyncRequestService*>(service));
    }

    ~RequestExecution() { disarm_all(); }

    Dispatch::Step step(const Dispatch::Ticket& ticket, bool cancelled, std::weak_ptr<Dispatch> dispatcher,
                        const std::function<void()>& pulse = {}) {
        using Step = Dispatch::Step;
        if (cancelled) {
            abandon_pending();
            done_(std::nullopt);
            return Step::Finish;
        }
        if (serial_wait_) return collect(ticket, std::move(dispatcher), /*park=*/true, pulse);

        auto event = vm_.advance_slice(limits_.steps_per_turn);
        if (!event) return Step::Yield;
        switch (event->kind) {
        case nvm::Event::Kind::Completed:
        case nvm::Event::Kind::Trapped:
            abandon_pending();
            done_(std::move(event));
            return Step::Finish;
        case nvm::Event::Kind::HostRequest:
            start(*event);
            return serial_wait_ ? collect(ticket, std::move(dispatcher), /*park=*/true, pulse) : Step::Yield;
        case nvm::Event::Kind::Poll:
        case nvm::Event::Kind::Waiting:
            if (event->timer) throw std::logic_error("timer reached asynchronous request driver");
            return collect(ticket, std::move(dispatcher), event->kind == nvm::Event::Kind::Waiting, pulse);
        case nvm::Event::Kind::Cancel:
            pending_.cancel(event->sequence);
            return Step::Yield;
        }
        throw std::logic_error("event unsupported by asynchronous request driver");
    }

private:
    // Only arm when the context may park. A ready signal that arrived
    // before the ticket was armed is already in PendingRequests.
    Dispatch::Step collect(const Dispatch::Ticket& ticket, std::weak_ptr<Dispatch> dispatcher, bool park,
                           const std::function<void()>& pulse) {
        using Step = Dispatch::Step;
        if (park) {
            if (pending_.empty()) throw std::logic_error("request waits with no pending provider work");
            for (const auto& [sequence, wait] : waits_) {
                wait->arm([dispatcher, ticket, pulse] {
                    if (auto owner = dispatcher.lock(); owner && owner->notify(ticket) && pulse) pulse();
                });
            }
        }
        auto done = pending_.poll();
        // Any signal that arrives after poll() retains readiness and wakes
        // the armed turn, whether or not it has finished parking yet.
        if (park && done.empty()) return Step::Park;
        disarm_all();
        for (auto& answer : done) {
            if (waits_.erase(answer.sequence) != 1)
                throw std::logic_error("completion has no matching provider registration");
            if (serial_wait_) {
                if (answer.sequence != *serial_wait_) throw std::logic_error("serial request completion mismatch");
                vm_.complete(answer.completion);
                serial_wait_.reset();
            } else {
                // The per-execution pending map orders these by sequence.
                // Running tasks see delivery only at Poll/Waiting.
                vm_.deliver(answer.sequence, answer.completion);
            }
        }
        return Step::Yield;
    }

    void start(nvm::Event& event) {
        auto request = std::move(event.request);
        request.now = clock_.now();
        if ((!event.overlapping && image_->transferable_layouts) || pending_.size() >= limits_.max_pending)
            throw std::logic_error("unexpected synchronous or excess request");
        auto readiness = std::make_shared<RequestReadiness>();
        auto started = imports_.at(request.import)->begin_async(request, readiness);
        if (!event.overlapping) {
            if (auto* answer = std::get_if<nvm::HostCompletion>(&started)) {
                vm_.complete(*answer);
                return;
            }
            serial_wait_ = request.sequence;
        }
        if (auto* operation = std::get_if<nvm::PendingOperation>(&started)) {
            if (!operation->attempt || !std::holds_alternative<std::monostate>(operation->wait_source) ||
                operation->deadline != nvm::PendingOperation::no_deadline || operation->expire || operation->wake_at)
                throw std::invalid_argument("async request needs external notification without an independent timer");
            operation->wait_source = nvm::ExternalWait{readiness->signal_};
        }
        pending_.add(request.sequence, std::move(started), /*cancellable=*/true);
        waits_.emplace(request.sequence, std::move(readiness));
    }

    void disarm_all() {
        for (const auto& [sequence, wait] : waits_) wait->arm({});
    }

    void abandon_pending() {
        disarm_all();
        for (const auto& [sequence, wait] : waits_) pending_.cancel(sequence);
        (void)pending_.poll();
        waits_.clear();
    }

    const nvr::Image& checked_image() const {
        if (!image_ || image_->native_library || !image_->callbacks.empty())
            throw std::invalid_argument("async request needs a validated image without native bindings or callbacks");
        if (!limits_.steps_per_turn || !limits_.max_steps || !limits_.max_heap_cells || !limits_.max_pending || !limits_.max_tasks ||
            !done_ || (dumps_ && dumps_->process_signal))
            throw std::invalid_argument("invalid asynchronous request limits or diagnostic owner");
        for (const auto& import : image_->imports) {
            if (import.name == "neura.runtime.event_loop")
                throw std::invalid_argument("event-loop selection unsupported in async requests");
        }
        using Op = nvr::SchedulerOp;
        for (const auto& function : image_->functions) {
            for (const auto& block : function.blocks) {
                for (const auto& exit : block.exits) {
                    if (exit.kind == nvr::ExitKind::Scheduler &&
                        (exit.scheduler == Op::TimerOpen || exit.scheduler == Op::TimerWait ||
                         exit.scheduler == Op::ScopeSetDeadline || exit.scheduler == Op::Select ||
                         exit.scheduler == Op::ParallelStart || exit.scheduler == Op::ParallelFinish))
                        throw std::invalid_argument("timer, select or nested parallel operation unsupported in async requests");
                }
            }
        }
        return *image_;
    }

    nvm::RunLimits vm_limits() const {
        nvm::RunLimits limits;
        limits.tier = 0;
        limits.jit = jit::Mode::Off;
        limits.tier_check_off = "asynchronous request profile";
        limits.host_modes = &modes_;
        limits.max_pending_requests = limits_.max_pending;
        limits.task_dump = dumps_.get();
        limits.max_steps = limits_.max_steps;
        limits.max_tasks = limits_.max_tasks;
        limits.max_queued_messages = limits_.max_queued_messages;
        limits.max_heap_cells = limits_.max_heap_cells;
        return limits;
    }

    const std::shared_ptr<const nvr::Image> image_;
    const Services services_;
    const Limits limits_;
    const Done done_;
    const std::unique_ptr<nvm::TaskDumpRequest> dumps_;
    std::vector<AsyncRequestService*> imports_;
    const std::vector<std::uint8_t> modes_;
    nvm::SteadyTaskClock clock_;
    nvm::Execution vm_;
    std::map<std::uint64_t, std::shared_ptr<RequestReadiness>> waits_;
    nvm::PendingRequests pending_;
    std::optional<std::uint64_t> serial_wait_;
};

} // namespace neura::server
