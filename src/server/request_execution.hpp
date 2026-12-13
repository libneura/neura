#pragma once

#include "nvm/driver.hpp"
#include "server/request_dispatcher.hpp"

#include <functional>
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

// Experimental named-provider profile: verified serial images only, one
// outstanding request, reference tier, no timers/background work/recording.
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
    };

    RequestExecution(std::shared_ptr<const nvr::Image> image, std::span<const std::string> arguments,
                     Services services, Limits limits, Done done,
                     std::unique_ptr<nvm::TaskDumpRequest> dumps = {})
        : image_(std::move(image)), services_(std::move(services)), limits_(limits), done_(std::move(done)),
          dumps_(std::move(dumps)), vm_(checked_image(), arguments, vm_limits()), pending_(clock_, nvm::IoBackend::Poll) {
        nvm::HostRegistry registry;
        for (const auto& service : services_) {
            if (!service || service->background()) throw std::invalid_argument("invalid async request provider");
            registry.add(*service);
        }
        for (auto* service : nvm::bind(*image_, registry).services)
            imports_.push_back(static_cast<AsyncRequestService*>(service));
    }

    ~RequestExecution() {
        if (readiness_) readiness_->arm({});
    }

    Dispatch::Step step(const Dispatch::Ticket& ticket, bool cancelled, std::weak_ptr<Dispatch> dispatcher) {
        using Step = Dispatch::Step;
        if (cancelled) {
            if (readiness_) {
                readiness_->arm({});
                pending_.cancel(sequence_);
                (void)pending_.poll();
            }
            done_(std::nullopt);
            return Step::Finish;
        }
        if (!readiness_) {
            auto event = vm_.advance_slice(limits_.steps_per_turn);
            if (!event) return Step::Yield;
            if (event->kind == nvm::Event::Kind::Completed || event->kind == nvm::Event::Kind::Trapped) {
                done_(std::move(event));
                return Step::Finish;
            }
            if (event->kind != nvm::Event::Kind::HostRequest || event->overlapping || event->started)
                throw std::logic_error("event unsupported by serial request driver");
            auto request = std::move(event->request);
            request.now = clock_.now();
            auto readiness = std::make_shared<RequestReadiness>();
            auto started = imports_.at(request.import)->begin_async(request, readiness);
            if (auto* answer = std::get_if<nvm::HostCompletion>(&started)) {
                vm_.complete(*answer);
                return Step::Yield;
            }
            auto& operation = std::get<nvm::PendingOperation>(started);
            if (!operation.attempt || !std::holds_alternative<std::monostate>(operation.wait_source) ||
                operation.deadline != nvm::PendingOperation::no_deadline || operation.expire || operation.wake_at)
                throw std::invalid_argument("async request needs external notification without an independent timer");
            operation.wait_source = nvm::ExternalWait{readiness->signal_};
            sequence_ = request.sequence;
            pending_.add(sequence_, std::move(started), /*cancellable=*/true);
            readiness_ = std::move(readiness);
        }
        readiness_->arm([dispatcher = std::move(dispatcher), ticket] {
            if (auto owner = dispatcher.lock()) owner->notify(ticket);
        });
        // A signal arriving before the ticket was armed is still in
        // PendingRequests, and a signal arriving after poll() wakes this
        // turn whether it has finished parking or not.
        auto done = pending_.poll();
        if (done.empty()) return Step::Park;
        if (done.size() != 1 || done.front().sequence != sequence_)
            throw std::logic_error("completion does not belong to the active request");
        readiness_->arm({});
        readiness_.reset();
        vm_.complete(done.front().completion);
        return Step::Yield;
    }

private:
    const nvr::Image& checked_image() const {
        if (!image_ || image_->transferable_layouts || image_->native_library || !image_->callbacks.empty())
            throw std::invalid_argument("async request needs a validated serial image without native callbacks");
        if (!limits_.steps_per_turn || !limits_.max_steps || !limits_.max_heap_cells || !done_ ||
            (dumps_ && dumps_->process_signal))
            throw std::invalid_argument("invalid asynchronous request limits or diagnostic owner");
        return *image_;
    }

    nvm::RunLimits vm_limits() const {
        nvm::RunLimits limits;
        limits.tier = 0;
        limits.jit = jit::Mode::Off;
        limits.tier_check_off = "serial request profile";
        limits.task_dump = dumps_.get();
        limits.max_steps = limits_.max_steps;
        limits.max_heap_cells = limits_.max_heap_cells;
        return limits;
    }

    const std::shared_ptr<const nvr::Image> image_;
    const Services services_;
    const Limits limits_;
    const Done done_;
    const std::unique_ptr<nvm::TaskDumpRequest> dumps_;
    std::vector<AsyncRequestService*> imports_;
    nvm::SteadyTaskClock clock_;
    nvm::Execution vm_;
    std::shared_ptr<RequestReadiness> readiness_;
    nvm::PendingRequests pending_;
    std::uint64_t sequence_ = 0;
};

} // namespace neura::server
